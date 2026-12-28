#include "ios_controller.h"

#include <QDebug>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>
#include <QEventLoop>

#include <algorithm>

#include "../protocols/vpnprotocol.h"
#import "ios_controller_wrapper.h"

const char* Action::start = "start";
const char* Action::restart = "restart";
const char* Action::stop = "stop";
const char* Action::getTunnelId = "getTunnelId";
const char* Action::getStatus = "status";
const char* Action::getServerCheck = "serverCheck";

const char* MessageKey::action = "action";
const char* MessageKey::tunnelId = "tunnelId";
const char* MessageKey::config = "config";
const char* MessageKey::errorCode = "errorCode";
const char* MessageKey::host = "host";
const char* MessageKey::port = "port";
const char* MessageKey::isOnDemand = "is-on-demand";
const char* MessageKey::SplitTunnelType = "SplitTunnelType";
const char* MessageKey::SplitTunnelSites = "SplitTunnelSites";

static UIViewController* getViewController() {
    NSArray *windows = [[UIApplication sharedApplication]windows];
    for (UIWindow *window in windows) {
        if (window.isKeyWindow) {
            return window.rootViewController;
        }
    }
    return nil;
}

Vpn::ConnectionState iosStatusToState(NEVPNStatus status) {
  switch (status) {
    case NEVPNStatusInvalid:
        return Vpn::ConnectionState::Unknown;
    case NEVPNStatusDisconnected:
        return Vpn::ConnectionState::Disconnected;
    case NEVPNStatusConnecting:
        return Vpn::ConnectionState::Connecting;
    case NEVPNStatusConnected:
        return Vpn::ConnectionState::Connected;
    case NEVPNStatusReasserting:
        return Vpn::ConnectionState::Reconnecting;
    case NEVPNStatusDisconnecting:
        return Vpn::ConnectionState::Disconnecting;
    default:
        return Vpn::ConnectionState::Unknown;
}
}

namespace {
IosController* s_instance = nullptr;

bool isStopped(NETunnelProviderManager *manager)
{
    NEVPNStatus status = manager.connection.status;
    return status == NEVPNStatusDisconnected || status == NEVPNStatusInvalid;
}

// All servers share one VPN configuration. iOS limits the total size of the saved ones, and each holds the whole Xray
// config, ZloVPN exclusions included. The app used to save one per server and never removed them, until iOS refused
// to save any more: "total NetworkExtension configuration size limit exceeded", shown as error 101.
NETunnelProviderManager *managerToKeep(NSArray<NETunnelProviderManager *> *managers)
{
    NETunnelProviderManager *kept = nil;
    for (NETunnelProviderManager *manager in managers) {
        if (!isStopped(manager)) {
            return manager;
        }
        if (!kept || (manager.enabled && !kept.enabled)) {
            kept = manager;
        }
    }
    return kept;
}

// "on" or "off", see TunnelState in PacketTunnelProvider.swift
NSURL *tunnelStateFile()
{
    NSURL *group = [[NSFileManager defaultManager]
        containerURLForSecurityApplicationGroupIdentifier:[NSString stringWithUTF8String:GROUP_ID]];
    return [group URLByAppendingPathComponent:@"vpn-state"];
}

// whether the tunnel has to be on: it was started and nobody has turned it off, neither here nor in the iOS settings
bool isTunnelWanted()
{
    NSString *state = [NSString stringWithContentsOfURL:tunnelStateFile() encoding:NSUTF8StringEncoding error:nil];
    return [state isEqualToString:@"on"];
}

void setTunnelNotWanted()
{
    NSError *error = nil;
    if (![@"off" writeToURL:tunnelStateFile() atomically:YES encoding:NSUTF8StringEncoding error:&error]) {
        qWarning() << "Failed to save the state of the VPN:" << error.localizedDescription.UTF8String;
    }
}

constexpr int64_t REMOVAL_TIMEOUT_SECONDS = 15;
constexpr int STOP_TIMEOUT_MS = 5000;
constexpr int STOP_CHECK_INTERVAL_MS = 50;
constexpr int64_t SAVE_TIMEOUT_SECONDS = 5;
constexpr int MAX_RESTART_DELAY_SECONDS = 30;
// a tunnel that works for less is started again with a growing delay
constexpr int64_t STABLE_CONNECTION_MS = 60000;
}

IosController::IosController() : QObject()
{
    s_instance = this;
    m_iosControllerWrapper = [[IosControllerWrapper alloc] initWithCppController:this];

    [[NSNotificationCenter defaultCenter]
        removeObserver: (__bridge NSObject *)m_iosControllerWrapper];
    [[NSNotificationCenter defaultCenter]
        addObserver: (__bridge NSObject *)m_iosControllerWrapper selector:@selector(vpnStatusDidChange:) name:NEVPNStatusDidChangeNotification object:nil];
    [[NSNotificationCenter defaultCenter]
        addObserver: (__bridge NSObject *)m_iosControllerWrapper selector:@selector(vpnConfigurationDidChange:) name:NEVPNConfigurationChangeNotification object:nil];

}

IosController* IosController::Instance() {
    if (!s_instance) {
        s_instance = new IosController();
    }

    return s_instance;
}

bool IosController::initialize()
{
    __block bool ok = true;
    [NETunnelProviderManager loadAllFromPreferencesWithCompletionHandler:^(NSArray<NETunnelProviderManager *> * _Nullable managers, NSError * _Nullable error) {
        @try {
            if (error) {
                qDebug() << "IosController::initialize : Error:" << [error.localizedDescription UTF8String];
                emit connectionStateChanged(Vpn::ConnectionState::Error);
                ok = false;
                return;
            }

            NSInteger managerCount = managers.count;
            qDebug() << "IosController::initialize : We have received managers:" << (long)managerCount;

            // also when it is only connecting or stopped: the user must be able to turn it off
            NETunnelProviderManager *manager = managerToKeep(managers);
            setCurrentTunnel(manager);
            if (manager && !isStopped(manager)) {
                const Vpn::ConnectionState state = iosStatusToState(manager.connection.status);
                qInfo() << "VPN is already on with" << manager.localizedDescription << state;
                emit connectionStateChanged(state);
            } else if (manager && m_autoReconnect && isTunnelWanted()) {
                qWarning() << "The VPN has dropped while the app was closed";
                emit connectionStateChanged(Vpn::ConnectionState::Reconnecting);
                scheduleRestart();
            }
            updateRestartBySystem();
        }
        @catch (NSException *exception) {
            qDebug() << "IosController::setTunnel : exception" << QString::fromNSString(exception.reason);
            ok = false;
        }
    }];

    return ok;
}

bool IosController::connectVpn(amnezia::Proto proto, const QJsonObject& configuration)
{
    m_proto = proto;
    m_rawConfig = configuration;
    m_serverAddress = configuration.value(config_key::hostName).toString().toNSString();

    QString tunnelName;
    if (configuration.value(config_key::description).toString().isEmpty()) {
        tunnelName = QString("%1 %2")
          .arg(configuration.value(config_key::hostName).toString())
          .arg(ProtocolProps::protoToString(proto));
    }
    else {
        tunnelName = QString("%1 (%2) %3")
          .arg(configuration.value(config_key::description).toString())
          .arg(configuration.value(config_key::hostName).toString())
          .arg(ProtocolProps::protoToString(proto));
    }

    qDebug() << "IosController::connectVpn" << tunnelName;

    setTunnelNotWanted();
    setCurrentTunnel(nil);
    m_restartRequested = false;
    m_restartAttempts = 0;

    // before old configurations are removed: their last status is not about this connection
    [[NSNotificationCenter defaultCenter]
        removeObserver:(__bridge NSObject *)m_iosControllerWrapper];

    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    dispatch_group_t removals = dispatch_group_create();
    __block bool ok = true;
    __block int removedCount = 0;

    [NETunnelProviderManager loadAllFromPreferencesWithCompletionHandler:^(NSArray<NETunnelProviderManager *> * _Nullable managers, NSError * _Nullable error) {
        @try {
            if (error) {
                qDebug() << "IosController::connectVpn : VPNC: loadAllFromPreferences error:" << [error.localizedDescription UTF8String];
                emit connectionStateChanged(Vpn::ConnectionState::Error);
                ok = false;
                return;
            }

            NSInteger managerCount = managers.count;
            qDebug() << "IosController::connectVpn : We have received managers:" << (long)managerCount;


            setCurrentTunnel(managerToKeep(managers));
            if (m_currentTunnel) {
                qDebug() << "IosController::connectVpn : Using existing tunnel:" << m_currentTunnel.localizedDescription;
            } else {
                NETunnelProviderManager *created = [[NETunnelProviderManager alloc] init];
                setCurrentTunnel(created);
                [created release];
                qDebug() << "IosController::connectVpn : Creating new tunnel";
            }

            for (NETunnelProviderManager *manager in managers) {
                if (manager == m_currentTunnel) {
                    continue;
                }
                ++removedCount;
                dispatch_group_enter(removals);
                [manager removeFromPreferencesWithCompletionHandler:^(NSError *removeError) {
                    if (removeError) {
                        qWarning() << "Failed to remove an old VPN configuration:" << removeError.localizedDescription.UTF8String;
                    }
                    dispatch_group_leave(removals);
                }];
            }

        }
        @catch (NSException *exception) {
            qDebug() << "IosController::connectVpn : exception" << QString::fromNSString(exception.reason);
            ok = false;
            setCurrentTunnel(nil);
        }
        @finally {
            dispatch_semaphore_signal(semaphore);
        }
    }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    if (!ok) return false;

    if (removedCount > 0) {
        qInfo() << "Removing old VPN configurations:" << removedCount;
        if (dispatch_group_wait(removals, dispatch_time(DISPATCH_TIME_NOW, REMOVAL_TIMEOUT_SECONDS * NSEC_PER_SEC)) != 0) {
            qWarning() << "Old VPN configurations are still being removed";
        }

        // iOS may refuse to save a configuration that was loaded before the others changed
        [m_currentTunnel loadFromPreferencesWithCompletionHandler:^(NSError *loadError) {
            if (loadError) {
                qWarning() << "Failed to reload the VPN configuration:" << loadError.localizedDescription.UTF8String;
            }
            dispatch_semaphore_signal(semaphore);
        }];
        dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    }

    // or iOS would start the previous server again right after the stop below
    turnOffRestartBySystem();

    // a running tunnel would stay with the server it was started with
    if (!isStopped(m_currentTunnel)) {
        [m_currentTunnel.connection stopVPNTunnel];
        for (int waited = 0; waited < STOP_TIMEOUT_MS && !isStopped(m_currentTunnel); waited += STOP_CHECK_INTERVAL_MS) {
            QThread::msleep(STOP_CHECK_INTERVAL_MS);
        }
    }

    // shown in the iOS settings
    m_currentTunnel.localizedDescription = tunnelName.toNSString();

    [[NSNotificationCenter defaultCenter]
        addObserver:(__bridge NSObject *)m_iosControllerWrapper
            selector:@selector(vpnStatusDidChange:)
            name:NEVPNStatusDidChangeNotification
            object:m_currentTunnel.connection];


    if (proto == amnezia::Proto::OpenVpn) {
        return setupOpenVPN();
    }
    if (proto == amnezia::Proto::Cloak) {
        return setupCloak();
    }
    if (proto == amnezia::Proto::WireGuard) {
        return setupWireGuard();
    }
    if (proto == amnezia::Proto::Awg) {
        return setupAwg();
    }
    if (proto == amnezia::Proto::Xray) {
        return setupXray();
    }
    if (proto == amnezia::Proto::SSXray) {
        return setupSSXray();
    }

    return false;
}

void IosController::setCurrentTunnel(NETunnelProviderManager *manager)
{
    // no ARC in this file
    [manager retain];
    [m_currentTunnel release];
    m_currentTunnel = manager;
}

bool IosController::isRestartedBySystem() const
{
    return m_currentTunnel && m_currentTunnel.onDemandEnabled;
}

void IosController::setAutoReconnect(bool enabled, bool alwaysOn)
{
    m_autoReconnect = enabled;
    m_alwaysOn = alwaysOn;
    m_restartRequested = false;
    updateRestartBySystem();
}

// only for a working tunnel: a server that can't be connected to must not be tried again and again by iOS
void IosController::updateRestartBySystem()
{
    if (!m_currentTunnel) {
        return;
    }
    const bool isNeeded = m_autoReconnect && m_alwaysOn;
    if (!isNeeded && isRestartedBySystem()) {
        saveRestartBySystem(false);
    } else if (isNeeded && !isRestartedBySystem() && !m_restartRequested
               && m_currentTunnel.connection.status == NEVPNStatusConnected) {
        m_restartRequested = true;
        saveRestartBySystem(true);
    }
}

// "Connect On Demand" of iOS. It starts the tunnel again whenever it has stopped, for any reason and with the app
// suspended, which nothing else can do. The price: turned off in the iOS settings, the VPN comes back as well, only the
// app can turn it off for good. The network extension is not allowed to change this. So it is on only if the user asks.
void IosController::saveRestartBySystem(bool enabled, std::function<void()> done)
{
    NETunnelProviderManager *manager = m_currentTunnel;
    if (enabled) {
        NEOnDemandRuleConnect *always = [[NEOnDemandRuleConnect alloc] init];
        always.interfaceTypeMatch = NEOnDemandRuleInterfaceTypeAny;
        manager.onDemandRules = @[always];
        [always release];
    }
    manager.onDemandEnabled = enabled;

    [manager saveToPreferencesWithCompletionHandler:^(NSError *saveError) {
        if (saveError) {
            qWarning() << "Failed to turn the restart of the VPN by iOS" << (enabled ? "on:" : "off:")
                       << saveError.localizedDescription.UTF8String;
        } else {
            qInfo() << "Restart of the VPN by iOS is" << (enabled ? "on" : "off");
        }
        // iOS stops reporting the status of a tunnel that was saved and not loaded again
        [manager loadFromPreferencesWithCompletionHandler:^(NSError *loadError) {
            if (loadError) {
                qWarning() << "Failed to reload the VPN configuration:" << loadError.localizedDescription.UTF8String;
            }
            if (done) {
                done();
            }
        }];
    }];
}

void IosController::turnOffRestartBySystem()
{
    if (!isRestartedBySystem()) {
        return;
    }
    dispatch_semaphore_t saved = dispatch_semaphore_create(0);
    saveRestartBySystem(false, [saved]() { dispatch_semaphore_signal(saved); });
    if (dispatch_semaphore_wait(saved, dispatch_time(DISPATCH_TIME_NOW, SAVE_TIMEOUT_SECONDS * NSEC_PER_SEC)) != 0) {
        qWarning() << "No answer from iOS about the restart of the VPN";
    }
}

void IosController::scheduleRestart()
{
    const int delay = std::min(MAX_RESTART_DELAY_SECONDS, m_restartAttempts == 0 ? 0 : 1 << std::min(m_restartAttempts, 5));
    ++m_restartAttempts;
    qWarning() << "The VPN has stopped by itself, starting it again in" << delay << "s, attempt" << m_restartAttempts;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        // turned off or started in the meantime
        if (!m_currentTunnel || !isStopped(m_currentTunnel) || !(isTunnelWanted() || isRestartedBySystem())) {
            return;
        }
        NSError *startError = nil;
        if (![m_currentTunnel.connection startVPNTunnelWithOptions:nil andReturnError:&startError]) {
            qWarning() << "Failed to start the VPN again:" << startError.localizedDescription.UTF8String;
            scheduleRestart();
        }
    });
}

void IosController::disconnectVpn()
{
    if (!m_currentTunnel) {
        emit connectionStateChanged(Vpn::ConnectionState::Disconnected);
        return;
    }

    ++m_startId;
    setTunnelNotWanted();
    turnOffRestartBySystem();

    if ([m_currentTunnel.connection isKindOfClass:[NETunnelProviderSession class]]) {
        NEVPNStatus status = m_currentTunnel.connection.status;
        if (status == NEVPNStatusDisconnected || status == NEVPNStatusInvalid) {
            emit connectionStateChanged(Vpn::ConnectionState::Disconnected);
            return;
        }
        [(NETunnelProviderSession *)m_currentTunnel.connection stopTunnel];
    } else {
        emit connectionStateChanged(Vpn::ConnectionState::Disconnected);
    }
}


void IosController::checkStatus()
{
    NSString *actionKey = [NSString stringWithUTF8String:MessageKey::action];
    NSString *actionValue = [NSString stringWithUTF8String:Action::getStatus];
    NSString *tunnelIdKey = [NSString stringWithUTF8String:MessageKey::tunnelId];
    NSString *tunnelIdValue = !m_tunnelId.isEmpty() ? m_tunnelId.toNSString() : @"";

    NSDictionary* message = @{actionKey: actionValue, tunnelIdKey: tunnelIdValue};
    sendVpnExtensionMessage(message, [&](NSDictionary* response){
        uint64_t txBytes = [response[@"tx_bytes"] intValue];
        uint64_t rxBytes = [response[@"rx_bytes"] intValue];
        emit bytesChanged(rxBytes - m_rxBytes, txBytes - m_txBytes);
        m_rxBytes = rxBytes;
        m_txBytes = txBytes;
    });
}

void IosController::askServerCheck()
{
    NSDictionary *message = @{[NSString stringWithUTF8String:MessageKey::action]: [NSString stringWithUTF8String:Action::getServerCheck]};
    sendVpnExtensionMessage(message, [this](NSDictionary *response) {
        NSNumber *state = response[@"state"];
        NSString *server = response[@"server"];
        // protocols without the check don't answer
        if ([state isKindOfClass:[NSNumber class]] && [server isKindOfClass:[NSString class]]) {
            emit serverChecked(QString::fromNSString(server), ServerCheck::fromCode(state.intValue));
        }
    });
}

void IosController::vpnStatusDidChange(void *pNotification)
{
    NETunnelProviderSession *session = (NETunnelProviderSession *)pNotification;

    if (session /* && session == TunnelManager.session */ ) {
        qDebug() << "IosController::vpnStatusDidChange" << iosStatusToState(session.status) << session;

        if (session.status == NEVPNStatusDisconnected) {
            if (@available(iOS 16.0, *)) {
                [session fetchLastDisconnectErrorWithCompletionHandler:^(NSError * _Nullable error) {
                    if (error != nil) {
                        qWarning() << "Disconnect error" << error.domain << error.code << error.localizedDescription;

                        if ([error.domain isEqualToString:NEVPNConnectionErrorDomain]) {
                            switch (error.code) {
                                case NEVPNConnectionErrorOverslept:
                                    qDebug() << "Disconnect error info" << "The VPN connection was terminated because the system slept for an extended period of time.";
                                    break;
                                case NEVPNConnectionErrorNoNetworkAvailable:
                                    qDebug() << "Disconnect error info" << "The VPN connection could not be established because the system is not connected to a network.";
                                    break;
                                case NEVPNConnectionErrorUnrecoverableNetworkChange:
                                    qDebug() << "Disconnect error info" << "The VPN connection was terminated because the network conditions changed in such a way that the VPN connection could not be maintained.";
                                    break;
                                case NEVPNConnectionErrorConfigurationFailed:
                                    qDebug() << "Disconnect error info" << "The VPN connection could not be established because the configuration is invalid. ";
                                    break;
                                case NEVPNConnectionErrorServerAddressResolutionFailed:
                                    qDebug() << "Disconnect error info" << "The address of the VPN server could not be determined.";
                                    break;
                                case NEVPNConnectionErrorServerNotResponding:
                                    qDebug() << "Disconnect error info" << "Network communication with the VPN server has failed.";
                                    break;
                                case NEVPNConnectionErrorServerDead:
                                    qDebug() << "Disconnect error info" << "The VPN server is no longer functioning.";
                                    break;
                                case NEVPNConnectionErrorAuthenticationFailed:
                                    qDebug() << "Disconnect error info" << "The user credentials were rejected by the VPN server.";
                                    break;
                                case NEVPNConnectionErrorClientCertificateInvalid:
                                    qDebug() << "Disconnect error info" << "The client certificate is invalid.";
                                    break;
                                case NEVPNConnectionErrorClientCertificateNotYetValid:
                                    qDebug() << "Disconnect error info" << "The client certificate will not be valid until some future point in time.";
                                    break;
                                case NEVPNConnectionErrorClientCertificateExpired:
                                    qDebug() << "Disconnect error info" << "The validity period of the client certificate has passed.";
                                    break;
                                case NEVPNConnectionErrorPluginFailed:
                                    qDebug() << "Disconnect error info" << "The VPN plugin died unexpectedly.";
                                    break;
                                case NEVPNConnectionErrorConfigurationNotFound:
                                    qDebug() << "Disconnect error info" << "The VPN configuration could not be found.";
                                    break;
                                case NEVPNConnectionErrorPluginDisabled:
                                    qDebug() << "Disconnect error info" << "The VPN plugin could not be found or needed to be updated.";
                                    break;
                                case NEVPNConnectionErrorNegotiationFailed:
                                    qDebug() << "Disconnect error info" << "The VPN protocol negotiation failed.";
                                    break;
                                case NEVPNConnectionErrorServerDisconnected:
                                    qDebug() << "Disconnect error info" << "The VPN server terminated the connection.";
                                    break;
                                case NEVPNConnectionErrorServerCertificateInvalid:
                                    qDebug() << "Disconnect error info" << "The server certificate is invalid.";
                                    break;
                                case NEVPNConnectionErrorServerCertificateNotYetValid:
                                    qDebug() << "Disconnect error info" << "The server certificate will not be valid until some future point in time.";
                                    break;
                                case NEVPNConnectionErrorServerCertificateExpired:
                                    qDebug() << "Disconnect error info" << "The validity period of the server certificate has passed.";
                                    break;
                                default:
                                    qDebug() << "Disconnect error info" << "Unknown code.";
                                    break;
                            }
                        }

                        NSError *underlyingError = error.userInfo[@"NSUnderlyingError"];
                        if (underlyingError != nil) {
                            qDebug() << "Disconnect underlying error" << underlyingError.domain << underlyingError.code << underlyingError.localizedDescription;

                            if ([underlyingError.domain isEqualToString:@"NEAgentErrorDomain"]) {
                                switch (underlyingError.code) {
                                    case 1:
                                        qDebug() << "Disconnect underlying error" << "General. Use sysdiagnose.";
                                        break;
                                    case 2:
                                        qDebug() << "Disconnect underlying error" << "Plug-in unavailable. Use sysdiagnose.";
                                        break;
                                    default:
                                        qDebug() << "Disconnect underlying error" << "Unknown code. Use sysdiagnose.";
                                        break;
                                }
                            }
                        }
                    }
                }];
            } else {
                qDebug() << "Disconnect error is unavailable on iOS < 16.0";
            }
        }

        const bool isCurrent = m_currentTunnel && session == m_currentTunnel.connection;
        if (isCurrent && session.status == NEVPNStatusConnected) {
            m_connectedTimer.start();
            updateRestartBySystem();
        }
        if (isCurrent && session.status == NEVPNStatusDisconnected && m_autoReconnect
            && (isTunnelWanted() || isRestartedBySystem())) {
            if (m_connectedTimer.isValid() && m_connectedTimer.elapsed() > STABLE_CONNECTION_MS) {
                m_restartAttempts = 0;
            }
            m_connectedTimer.invalidate();
            emit connectionStateChanged(Vpn::ConnectionState::Reconnecting);
            scheduleRestart();
            return;
        }

        emit connectionStateChanged(iosStatusToState(session.status));
    }
}

void IosController::vpnConfigurationDidChange(void *pNotification)
{
    qDebug() << "IosController::vpnConfigurationDidChange" << pNotification;
}

bool IosController::setupOpenVPN()
{
    QJsonObject ovpn = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::OpenVpn)].toObject();
    QString ovpnConfig = ovpn[config_key::config].toString();

    QJsonObject openVPNConfig {};
    openVPNConfig.insert(config_key::config, ovpnConfig);

    if (ovpn.contains(config_key::mtu)) {
        openVPNConfig.insert(config_key::mtu, ovpn[config_key::mtu]);
    } else {
        openVPNConfig.insert(config_key::mtu, protocols::openvpn::defaultMtu);
    }

    openVPNConfig.insert(config_key::splitTunnelType, m_rawConfig[config_key::splitTunnelType]);

    QJsonArray splitTunnelSites = m_rawConfig[config_key::splitTunnelSites].toArray();

    for(int index = 0; index < splitTunnelSites.count(); index++) {
        splitTunnelSites[index] = splitTunnelSites[index].toString().remove(" ");
    }

    openVPNConfig.insert(config_key::splitTunnelSites, splitTunnelSites);

    QJsonDocument openVPNConfigDoc(openVPNConfig);
    QString openVPNConfigStr(openVPNConfigDoc.toJson(QJsonDocument::Compact));

    return startOpenVPN(openVPNConfigStr);
}

bool IosController::setupCloak()
{
    m_serverAddress = @"127.0.0.1";
    QJsonObject ovpn = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::OpenVpn)].toObject();
    QString ovpnConfig = ovpn[config_key::config].toString();

    QJsonObject cloak = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::Cloak)].toObject();

    cloak["NumConn"] = 1;
    if (cloak.contains("remote")) {
        cloak["RemoteHost"] = cloak["remote"].toString();
     }
    if (cloak.contains("port")) {
        cloak["RemotePort"] = cloak["port"].toString();
    }
    cloak.remove("remote");
    cloak.remove("port");
    cloak.remove("transport_proto");

    QJsonObject jsonObject {};
    foreach(const QString& key, cloak.keys()) {
        if(key == "NumConn" or key == "StreamTimeout"){
            jsonObject.insert(key, cloak.value(key).toInt());
        }else{
            jsonObject.insert(key, cloak.value(key).toString());
        }
    }
    QJsonDocument doc(jsonObject);
    QString strJson(doc.toJson(QJsonDocument::Compact));
    QString cloakBase64 = strJson.toUtf8().toBase64();
    ovpnConfig.append("\n<cloak>\n");
    ovpnConfig.append(cloakBase64);
    ovpnConfig.append("\n</cloak>\n");

    QJsonObject openVPNConfig {};
    openVPNConfig.insert(config_key::config, ovpnConfig);

    if (ovpn.contains(config_key::mtu)) {
        openVPNConfig.insert(config_key::mtu, ovpn[config_key::mtu]);
    } else {
        openVPNConfig.insert(config_key::mtu, protocols::openvpn::defaultMtu);
    }

    openVPNConfig.insert(config_key::splitTunnelType, m_rawConfig[config_key::splitTunnelType]);

    QJsonArray splitTunnelSites = m_rawConfig[config_key::splitTunnelSites].toArray();

    for(int index = 0; index < splitTunnelSites.count(); index++) {
        splitTunnelSites[index] = splitTunnelSites[index].toString().remove(" ");
    }

    openVPNConfig.insert(config_key::splitTunnelSites, splitTunnelSites);

    QJsonDocument openVPNConfigDoc(openVPNConfig);
    QString openVPNConfigStr(openVPNConfigDoc.toJson(QJsonDocument::Compact));

    return startOpenVPN(openVPNConfigStr);
}

bool IosController::setupWireGuard()
{
    QJsonObject config = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::WireGuard)].toObject();

    QJsonObject wgConfig {};
    wgConfig.insert(config_key::dns1, m_rawConfig[config_key::dns1]);
    wgConfig.insert(config_key::dns2, m_rawConfig[config_key::dns2]);

    if (config.contains(config_key::mtu)) {
        wgConfig.insert(config_key::mtu, config[config_key::mtu]);
    } else {
        wgConfig.insert(config_key::mtu, protocols::wireguard::defaultMtu);
    }

    wgConfig.insert(config_key::hostName, config[config_key::hostName]);
    wgConfig.insert(config_key::port, config[config_key::port]);
    wgConfig.insert(config_key::client_ip, config[config_key::client_ip]);
    wgConfig.insert(config_key::client_priv_key, config[config_key::client_priv_key]);
    wgConfig.insert(config_key::server_pub_key, config[config_key::server_pub_key]);
    wgConfig.insert(config_key::psk_key, config[config_key::psk_key]);
    wgConfig.insert(config_key::splitTunnelType, m_rawConfig[config_key::splitTunnelType]);

    QJsonArray splitTunnelSites = m_rawConfig[config_key::splitTunnelSites].toArray();

    for(int index = 0; index < splitTunnelSites.count(); index++) {
        splitTunnelSites[index] = splitTunnelSites[index].toString().remove(" ");
    }

    wgConfig.insert(config_key::splitTunnelSites, splitTunnelSites);

    if (config.contains(config_key::allowed_ips) && config[config_key::allowed_ips].isArray()) {
        wgConfig.insert(config_key::allowed_ips, config[config_key::allowed_ips]);
    } else {
        QJsonArray allowed_ips { "0.0.0.0/0", "::/0" };
        wgConfig.insert(config_key::allowed_ips, allowed_ips);
    }

    if (config.contains(config_key::persistent_keep_alive)) {
        wgConfig.insert(config_key::persistent_keep_alive, config[config_key::persistent_keep_alive]);
    } else {
        wgConfig.insert(config_key::persistent_keep_alive, "25");
    }

    if (config.contains(config_key::isObfuscationEnabled) && config.value(config_key::isObfuscationEnabled).toBool()) {
        wgConfig.insert(config_key::initPacketMagicHeader, config[config_key::initPacketMagicHeader]);
        wgConfig.insert(config_key::responsePacketMagicHeader, config[config_key::responsePacketMagicHeader]);
        wgConfig.insert(config_key::underloadPacketMagicHeader, config[config_key::underloadPacketMagicHeader]);
        wgConfig.insert(config_key::transportPacketMagicHeader, config[config_key::transportPacketMagicHeader]);

        wgConfig.insert(config_key::initPacketJunkSize, config[config_key::initPacketJunkSize]);
        wgConfig.insert(config_key::responsePacketJunkSize, config[config_key::responsePacketJunkSize]);

        wgConfig.insert(config_key::junkPacketCount, config[config_key::junkPacketCount]);
        wgConfig.insert(config_key::junkPacketMinSize, config[config_key::junkPacketMinSize]);
        wgConfig.insert(config_key::junkPacketMaxSize, config[config_key::junkPacketMaxSize]);
    }

    QJsonDocument wgConfigDoc(wgConfig);
    QString wgConfigDocStr(wgConfigDoc.toJson(QJsonDocument::Compact));

    return startWireGuard(wgConfigDocStr);
}

bool IosController::setupXray()
{
    QJsonObject config = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::Xray)].toObject();
    QJsonDocument xrayConfigDoc(config);

    QString xrayConfigStr(xrayConfigDoc.toJson(QJsonDocument::Compact));

    QJsonObject finalConfig;
    finalConfig.insert(config_key::dns1, m_rawConfig[config_key::dns1].toString());
    finalConfig.insert(config_key::dns2, m_rawConfig[config_key::dns2].toString());
    finalConfig.insert(config_key::config, xrayConfigStr);
    // split tunneling of this connection, "Exclude local networks" included (docs: design.md, section 8)
    finalConfig.insert(config_key::splitTunnelType, m_rawConfig[config_key::splitTunnelType]);
    finalConfig.insert(config_key::splitTunnelSites, m_rawConfig[config_key::splitTunnelSites]);
    finalConfig.insert(config_key::serverId, m_rawConfig[config_key::serverId]);

    QJsonDocument finalConfigDoc(finalConfig);
    QString finalConfigStr(finalConfigDoc.toJson(QJsonDocument::Compact));

    return startXray(finalConfigStr);
}

bool IosController::setupSSXray()
{
    QJsonObject config = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::SSXray)].toObject();
    QJsonDocument ssXrayConfigDoc(config);

    QString ssXrayConfigStr(ssXrayConfigDoc.toJson(QJsonDocument::Compact));

    QJsonObject finalConfig;
    finalConfig.insert(config_key::dns1, m_rawConfig[config_key::dns1]);
    finalConfig.insert(config_key::dns2, m_rawConfig[config_key::dns2]);
    finalConfig.insert(config_key::config, ssXrayConfigStr);
    finalConfig.insert(config_key::serverId, m_rawConfig[config_key::serverId]);

    QJsonDocument finalConfigDoc(finalConfig);
    QString finalConfigStr(finalConfigDoc.toJson(QJsonDocument::Compact));

    return startXray(finalConfigStr);
}

bool IosController::setupAwg()
{
    QJsonObject config = m_rawConfig[ProtocolProps::key_proto_config_data(amnezia::Proto::Awg)].toObject();

    QJsonObject wgConfig {};
    wgConfig.insert(config_key::dns1, m_rawConfig[config_key::dns1]);
    wgConfig.insert(config_key::dns2, m_rawConfig[config_key::dns2]);

    if (config.contains(config_key::mtu)) {
        wgConfig.insert(config_key::mtu, config[config_key::mtu]);
    } else {
        wgConfig.insert(config_key::mtu, protocols::awg::defaultMtu);
    }

    wgConfig.insert(config_key::hostName, config[config_key::hostName]);
    wgConfig.insert(config_key::port, config[config_key::port]);
    wgConfig.insert(config_key::client_ip, config[config_key::client_ip]);
    wgConfig.insert(config_key::client_priv_key, config[config_key::client_priv_key]);
    wgConfig.insert(config_key::server_pub_key, config[config_key::server_pub_key]);
    wgConfig.insert(config_key::psk_key, config[config_key::psk_key]);
    wgConfig.insert(config_key::splitTunnelType, m_rawConfig[config_key::splitTunnelType]);

    QJsonArray splitTunnelSites = m_rawConfig[config_key::splitTunnelSites].toArray();

    for(int index = 0; index < splitTunnelSites.count(); index++) {
        splitTunnelSites[index] = splitTunnelSites[index].toString().remove(" ");
    }

    wgConfig.insert(config_key::splitTunnelSites, splitTunnelSites);

    if (config.contains(config_key::allowed_ips) && config[config_key::allowed_ips].isArray()) {
        wgConfig.insert(config_key::allowed_ips, config[config_key::allowed_ips]);
    } else {
        QJsonArray allowed_ips { "0.0.0.0/0", "::/0" };
        wgConfig.insert(config_key::allowed_ips, allowed_ips);
    }

    if (config.contains(config_key::persistent_keep_alive)) {
        wgConfig.insert(config_key::persistent_keep_alive, config[config_key::persistent_keep_alive]);
    } else {
        wgConfig.insert(config_key::persistent_keep_alive, "25");
    }

    wgConfig.insert(config_key::initPacketMagicHeader, config[config_key::initPacketMagicHeader]);
    wgConfig.insert(config_key::responsePacketMagicHeader, config[config_key::responsePacketMagicHeader]);
    wgConfig.insert(config_key::underloadPacketMagicHeader, config[config_key::underloadPacketMagicHeader]);
    wgConfig.insert(config_key::transportPacketMagicHeader, config[config_key::transportPacketMagicHeader]);

    wgConfig.insert(config_key::initPacketJunkSize, config[config_key::initPacketJunkSize]);
    wgConfig.insert(config_key::responsePacketJunkSize, config[config_key::responsePacketJunkSize]);

    wgConfig.insert(config_key::junkPacketCount, config[config_key::junkPacketCount]);
    wgConfig.insert(config_key::junkPacketMinSize, config[config_key::junkPacketMinSize]);
    wgConfig.insert(config_key::junkPacketMaxSize, config[config_key::junkPacketMaxSize]);

    QJsonDocument wgConfigDoc(wgConfig);
    QString wgConfigDocStr(wgConfigDoc.toJson(QJsonDocument::Compact));

    return startWireGuard(wgConfigDocStr);
}

bool IosController::startOpenVPN(const QString &config)
{
    qDebug() << "IosController::startOpenVPN";

    NETunnelProviderProtocol *tunnelProtocol = [[NETunnelProviderProtocol alloc] init];
    tunnelProtocol.providerBundleIdentifier = [NSString stringWithUTF8String:VPN_NE_BUNDLEID];
    tunnelProtocol.providerConfiguration = @{@"ovpn": [[NSString stringWithUTF8String:config.toStdString().c_str()] dataUsingEncoding:NSUTF8StringEncoding]};
    tunnelProtocol.serverAddress = m_serverAddress;

    m_currentTunnel.protocolConfiguration = tunnelProtocol;

    startTunnel();
}

bool IosController::startWireGuard(const QString &config)
{
    qDebug() << "IosController::startWireGuard";

    NETunnelProviderProtocol *tunnelProtocol = [[NETunnelProviderProtocol alloc] init];
    tunnelProtocol.providerBundleIdentifier = [NSString stringWithUTF8String:VPN_NE_BUNDLEID];
    tunnelProtocol.providerConfiguration = @{@"wireguard": [[NSString stringWithUTF8String:config.toStdString().c_str()] dataUsingEncoding:NSUTF8StringEncoding]};
    tunnelProtocol.serverAddress = m_serverAddress;

    m_currentTunnel.protocolConfiguration = tunnelProtocol;

    startTunnel();
}

bool IosController::startXray(const QString &config)
{
    qDebug() << "IosController::startXray" << "configuration size:" << config.size() / 1024 << "KB";

    NETunnelProviderProtocol *tunnelProtocol = [[NETunnelProviderProtocol alloc] init];
    tunnelProtocol.providerBundleIdentifier = [NSString stringWithUTF8String:VPN_NE_BUNDLEID];
    tunnelProtocol.providerConfiguration = @{@"xray": [[NSString stringWithUTF8String:config.toStdString().c_str()] dataUsingEncoding:NSUTF8StringEncoding]};
    tunnelProtocol.serverAddress = m_serverAddress;

    m_currentTunnel.protocolConfiguration = tunnelProtocol;

    startTunnel();
}

void IosController::startTunnel()
{
    NSString *protocolName = @"Unknown";

    NETunnelProviderProtocol *tunnelProtocol = (NETunnelProviderProtocol *)m_currentTunnel.protocolConfiguration;
    if (tunnelProtocol.providerConfiguration[@"wireguard"] != nil) {
        protocolName = @"WireGuard";
    } else if (tunnelProtocol.providerConfiguration[@"ovpn"] != nil) {
        protocolName = @"OpenVPN";
    }

    m_rxBytes = 0;
    m_txBytes = 0;

    [m_currentTunnel setEnabled:YES];

    const int startId = ++m_startId;
    [m_currentTunnel saveToPreferencesWithCompletionHandler:^(NSError *saveError) {
        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{

            if (saveError) {
                qDebug().nospace() << "IosController::startTunnel" << protocolName << ": Connect " << protocolName << " Tunnel Save Error" << saveError.localizedDescription.UTF8String;
                emit connectionStateChanged(Vpn::ConnectionState::Error);
                return;
            }

            [m_currentTunnel loadFromPreferencesWithCompletionHandler:^(NSError *loadError) {
                    if (loadError) {
                        qDebug().nospace() << "IosController::startTunnel :" << m_currentTunnel.localizedDescription << protocolName << ": Connect " << protocolName << " Tunnel Load Error" << loadError.localizedDescription.UTF8String;
                        emit connectionStateChanged(Vpn::ConnectionState::Error);
                        return;
                    }

                    if (startId != m_startId) {
                        qInfo() << "The VPN was turned off before it has started";
                        return;
                    }

                    NSError *startError = nil;
                    qDebug() << iosStatusToState(m_currentTunnel.connection.status);

                    BOOL started = [m_currentTunnel.connection startVPNTunnelWithOptions:nil andReturnError:&startError];

                    if (!started || startError) {
                        qDebug().nospace() << "IosController::startTunnel :" << m_currentTunnel.localizedDescription << protocolName << " : Connect " << protocolName << " Tunnel Start Error"
                            << (startError ? startError.localizedDescription.UTF8String : "");
                        emit connectionStateChanged(Vpn::ConnectionState::Error);
                    } else {
                        qDebug().nospace() << "IosController::startTunnel :" << m_currentTunnel.localizedDescription << protocolName << " : Starting the tunnel succeeded";
                        // turned off right after the check above
                        if (startId != m_startId)
                            [m_currentTunnel.connection stopVPNTunnel];
                    }
            }];
        });
    }];
}

bool IosController::isOurManager(NETunnelProviderManager* manager) {
    NETunnelProviderProtocol* tunnelProto = (NETunnelProviderProtocol*)manager.protocolConfiguration;

    if (!tunnelProto) {
        qDebug() << "Ignoring manager because the proto is invalid";
        return false;
    }

    if (!tunnelProto.providerBundleIdentifier) {
        qDebug() << "Ignoring manager because the bundle identifier is null";
        return false;
    }

    if (![tunnelProto.providerBundleIdentifier isEqualToString:[NSString stringWithUTF8String:VPN_NE_BUNDLEID]]) {
        qDebug() << "Ignoring manager because the bundle identifier doesn't match";
        return false;
    }

    qDebug() << "Found the manager with the correct bundle identifier:" << QString::fromNSString(tunnelProto.providerBundleIdentifier);

    return true;
}

void IosController::sendVpnExtensionMessage(NSDictionary* message, std::function<void(NSDictionary*)> callback)
{
    if (!m_currentTunnel) {
        qDebug() << "Cannot set an extension callback without a tunnel manager";
        return;
    }

    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:message options:0 error:&error];

    if (!data || error) {
        qDebug() << "Failed to serialize message to VpnExtension as JSON. Error:"
                 << [error.localizedDescription UTF8String];
        return;
    }

    void (^completionHandler)(NSData *) = ^(NSData *responseData) {
        if (!responseData) {
            if (callback) callback(nil);
            return;
        }

        NSError *deserializeError = nil;
        NSDictionary *response = [NSJSONSerialization JSONObjectWithData:responseData options:0 error:&deserializeError];

        if (response && [response isKindOfClass:[NSDictionary class]]) {
            if (callback) callback(response);
            return;
        } else if (deserializeError) {
            qDebug() << "Failed to deserialize the VpnExtension response";
        }

        if (callback) callback(nil);
    };

    NETunnelProviderSession *session = (NETunnelProviderSession *)m_currentTunnel.connection;

    NSError *sendError = nil;

    if ([session respondsToSelector:@selector(sendProviderMessage:returnError:responseHandler:)]) {
        [session sendProviderMessage:data returnError:&sendError responseHandler:completionHandler];
    } else {
        qDebug() << "Method sendProviderMessage:responseHandler:error: does not exist";
    }

    if (sendError) {
        qDebug() << "Failed to send message to VpnExtension. Error:"
                 << [sendError.localizedDescription UTF8String];
    }

}

bool IosController::shareText(const QStringList& filesToSend) {
    NSMutableArray *sharingItems = [NSMutableArray new];

    for (int i = 0; i < filesToSend.size(); i++) {
        NSURL *logFileUrl = [[NSURL alloc] initFileURLWithPath:filesToSend[i].toNSString()];
        [sharingItems addObject:logFileUrl];
    }

    UIViewController *qtController = getViewController();
    if (!qtController) return;

    UIActivityViewController *activityController = [[UIActivityViewController alloc] initWithActivityItems:sharingItems applicationActivities:nil];
    
    __block bool isAccepted = false;
    
    [activityController setCompletionWithItemsHandler:^(NSString *activityType, BOOL completed, NSArray *returnedItems, NSError *activityError) {
        isAccepted = completed;
        emit finished();
    }];

    [qtController presentViewController:activityController animated:YES completion:nil];
    UIPopoverPresentationController *popController = activityController.popoverPresentationController;
    if (popController) {
        popController.sourceView = qtController.view;
        popController.sourceRect = CGRectMake(100, 100, 100, 100);
    }
    
    QEventLoop wait;
    QObject::connect(this, &IosController::finished, &wait, &QEventLoop::quit);
    wait.exec();
    
    return isAccepted;
}

QString IosController::openFile() {
    UIDocumentPickerViewController *documentPicker = [[UIDocumentPickerViewController alloc] initWithDocumentTypes:@[@"public.item"] inMode:UIDocumentPickerModeOpen];

    DocumentPickerDelegate *documentPickerDelegate = [[DocumentPickerDelegate alloc] init];
    documentPicker.delegate = documentPickerDelegate;

    UIViewController *qtController = getViewController();
    if (!qtController) return;

    [qtController presentViewController:documentPicker animated:YES completion:nil];
    
    __block QString filePath;

    documentPickerDelegate.documentPickerClosedCallback = ^(NSString *path) {
        if (path) {
            filePath = QString::fromUtf8(path.UTF8String);
        } else {
            filePath = QString();
        }
        emit finished();
    };

    QEventLoop wait;
    QObject::connect(this, &IosController::finished, &wait, &QEventLoop::quit);
    wait.exec();
    
    return filePath;
}

void IosController::requestInetAccess() {
    NSURL *url = [NSURL URLWithString:@"http://captive.apple.com/generate_204"];
    if (!url) {
        qDebug() << "IosController::requestInetAccess URL error";
        return;
    }

    NSURLSession *session = [NSURLSession sharedSession];
    NSURLSessionDataTask *task = [session dataTaskWithURL:url completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        if (error) {
            qDebug() << "IosController::requestInetAccess error:" << error.localizedDescription;
        } else {
            NSHTTPURLResponse *httpResponse = (NSHTTPURLResponse *)response;
            QString responseBody = QString::fromUtf8((const char*)data.bytes, data.length);
        }
    }];
    [task resume];
}
