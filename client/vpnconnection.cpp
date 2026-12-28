#include "qtimer.h"

#include <QDebug>
#include <QEventLoop>
#include <QFile>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <configurators/cloak_configurator.h>
#include <configurators/openvpn_configurator.h>
#include <configurators/shadowsocks_configurator.h>
#include <configurators/wireguard_configurator.h>
#include "core/controllers/serverController.h"

#ifdef AMNEZIA_DESKTOP
#include <protocols/wireguardprotocol.h>
#include <protocols/xrayprotocol.h>
#include "core/ipcclient.h"
#include "ipc.h"
#endif

#ifdef Q_OS_ANDROID
#include "platforms/android/android_controller.h"
#endif

#ifdef Q_OS_IOS
#include "platforms/ios/ios_controller.h"
#endif

#ifdef Q_OS_MACOS
#include <QThread>
#include "core/controllers/firstSetupController.h"
#endif

#include "core/networkUtilities.h"
#include "core/routingProfile.h"
#include "core/splitTunnelPolicy.h"
#include "vpnconnection.h"

VpnConnection::VpnConnection(std::shared_ptr<Settings> settings, QObject *parent) :
    QObject(parent), m_settings(settings), m_checkTimer(new QTimer(this)) {
    m_checkTimer.setInterval(1000);
#ifdef Q_OS_IOS
    connect(IosController::Instance(), &IosController::connectionStateChanged, this,
            &VpnConnection::onConnectionStateChanged);
    connect(IosController::Instance(), &IosController::bytesChanged, this, &VpnConnection::onBytesChanged);
    IosController::Instance()->setAutoReconnect(m_settings->isAutoReconnect(), m_settings->isAlwaysOn());
    // iOS lets the extension only answer the app, so the app has to ask
    connect(&m_checkTimer, &QTimer::timeout, IosController::Instance(), &IosController::askServerCheck);
    connect(IosController::Instance(), &IosController::serverChecked, this, &VpnConnection::serverChecked);
#endif
#ifdef Q_OS_ANDROID
    connect(AndroidController::instance(), &AndroidController::serverChecked, this, &VpnConnection::serverChecked);
#endif
#ifdef AMNEZIA_DESKTOP
    connect(IpcClientEvents::Instance(), &IpcClientEvents::splitTunnelingFailed, this,
            [this]() { emit splitTunnelingFailed(); });
    connect(IpcClientEvents::Instance(), &IpcClientEvents::serviceLost, this, &VpnConnection::onServiceLost);
#endif
}

VpnConnection::~VpnConnection() {
#if defined AMNEZIA_DESKTOP
    disconnectFromVpn();
#endif
}

void VpnConnection::onBytesChanged(quint64 receivedBytes, quint64 sentBytes) {
    emit bytesChanged(receivedBytes, sentBytes);
}

void VpnConnection::onConnectionStateChanged(Vpn::ConnectionState state) {

#ifdef AMNEZIA_DESKTOP
    QString proto = m_settings->defaultContainerName(m_settings->defaultServerIndex());

    if (IpcClient::Interface()) {
        if (state == Vpn::ConnectionState::Connected) {
            IpcClient::Interface()->resetIpStack();
            IpcClient::Interface()->flushDns();

            if (!m_vpnConfiguration.value(config_key::configVersion).toInt()) {
                QString dns1 = m_vpnConfiguration.value(config_key::dns1).toString();
                QString dns2 = m_vpnConfiguration.value(config_key::dns2).toString();

                IpcClient::Interface()->routeAddList(m_vpnProtocol->vpnGateway(), QStringList() << dns1 << dns2, false);

                // what goes around the TUN in this connection: the user's sites, unless Xray sorts them out itself,
                // and local networks
                const auto splitTunnelType =
                        static_cast<Settings::RouteMode>(m_vpnConfiguration.value(config_key::splitTunnelType).toInt());
                const bool userSitesExcluded = !m_sitesInXray && m_settings->isSitesSplitTunnelingEnabled()
                        && m_settings->routeMode() == Settings::VpnAllExceptSites;

                if (splitTunnelType != Settings::VpnAllSites) {
                    IpcClient::Interface()->routeDeleteList(m_vpnProtocol->vpnGateway(), QStringList() << "0.0.0.0");
                    // qDebug() << "VpnConnection::onConnectionStateChanged :: adding custom routes, count:" <<
                    // forwardIps.size();
                    if (splitTunnelType == Settings::VpnOnlyForwardSites) {
                        QTimer::singleShot(1000, m_vpnProtocol.data(), [this]() {
                            addSitesRoutes(m_vpnProtocol->vpnGateway(), Settings::VpnOnlyForwardSites);
                        });
                    } else if (splitTunnelType == Settings::VpnAllExceptSites) {
                        // The service detects the gateway by the best route to the address, and after the two TUN routes
                        // below (they stay when Xray is moved to another network) that is the TUN. So name the physical
                        // gateway, and add the routes around the TUN first
                        const DefaultRoute physical = NetworkUtilities::getDefaultRoute();
                        const QString gateway = physical.isValid() ? physical.gateway : m_vpnProtocol->routeGateway();
                        IpcClient::logWhenDone("the route to the server",
                                               IpcClient::Interface()->routeAddList(
                                                       gateway, QStringList() << remoteAddress(), !physical.isValid()));
                        if (m_localNetworksRouted) {
                            const QStringList &networks = SplitTunnelPolicy::localUnicastNetworks();
                            IpcClient::logWhenDone(
                                    "the routes to local networks",
                                    IpcClient::Interface()->routeAddList(gateway, networks, !physical.isValid()),
                                    networks.size());
                        }

                        const QStringList &routes = NetworkUtilities::allTrafficRoutes();
                        IpcClient::logWhenDone(
                                "the routes to the TUN",
                                IpcClient::Interface()->routeAddList(m_vpnProtocol->vpnGateway(), routes, false),
                                routes.size());

                        if (userSitesExcluded)
                            addSitesRoutes(m_vpnProtocol->routeGateway(), Settings::VpnAllExceptSites);
                    }
                }
                setLocalDomainsResolver(true);
            }

        } else if (state == Vpn::ConnectionState::Error) {
            IpcClient::Interface()->flushDns();
            setLocalDomainsResolver(false);

            if (m_settings->isSitesSplitTunnelingEnabled()) {
                if (m_settings->routeMode() == Settings::VpnOnlyForwardSites) {
                    IpcClient::Interface()->clearSavedRoutes();
                }
            }
        } else if (state == Vpn::ConnectionState::Connecting) {

        } else if (state == Vpn::ConnectionState::Disconnected) {
            setLocalDomainsResolver(false);
        }
    }
#endif

#ifdef Q_OS_IOS
    if (state == Vpn::ConnectionState::Connected) {
        m_checkTimer.start();
    } else {
        m_checkTimer.stop();
    }
#endif
    emit connectionStateChanged(state);
}

const QString &VpnConnection::remoteAddress() const { return m_remoteAddress; }

void VpnConnection::addSitesRoutes(const QString &gw, Settings::RouteMode mode, bool autoDetectGateway) {
#ifdef AMNEZIA_DESKTOP
    QStringList ips;
    QStringList sites;
    const QVariantMap &m = m_settings->vpnSites(mode);
    for (auto i = m.constBegin(); i != m.constEnd(); ++i) {
        if (NetworkUtilities::checkIpSubnetFormat(i.key())) {
            ips.append(i.key());
        } else {
            if (NetworkUtilities::checkIpSubnetFormat(i.value().toString())) {
                ips.append(i.value().toString());
            }
            sites.append(i.key());
        }
    }
    ips.removeDuplicates();

    // add all IPs immediately
    IpcClient::Interface()->routeAddList(gw, ips, autoDetectGateway);

    // re-resolve domains
    for (const QString &site: sites) {
        const auto &cbResolv = [this, site, gw, mode, ips, autoDetectGateway](const QHostInfo &hostInfo) {
            const QList<QHostAddress> &addresses = hostInfo.addresses();
            QString ipv4Addr;
            for (const QHostAddress &addr: hostInfo.addresses()) {
                if (addr.protocol() == QAbstractSocket::NetworkLayerProtocol::IPv4Protocol) {
                    const QString &ip = addr.toString();
                    // qDebug() << "VpnConnection::addSitesRoutes updating site" << site << ip;
                    if (!ips.contains(ip)) {
                        IpcClient::Interface()->routeAddList(gw, QStringList() << ip, autoDetectGateway);
                        m_settings->addVpnSite(mode, site, ip);
                    }
                    flushDns();
                    break;
                }
            }
        };
        QHostInfo::lookupHost(site, this, cbResolv);
    }
#endif
}

QSharedPointer<VpnProtocol> VpnConnection::vpnProtocol() const { return m_vpnProtocol; }

void VpnConnection::addRoutes(const QStringList &ips) {
#ifdef AMNEZIA_DESKTOP
    if (m_sitesInXray)
        return; // the rules are set when connecting

    if (connectionState() == Vpn::ConnectionState::Connected && IpcClient::Interface()) {
        if (m_settings->routeMode() == Settings::VpnOnlyForwardSites) {
            IpcClient::Interface()->routeAddList(m_vpnProtocol->vpnGateway(), ips, false);
        } else if (m_settings->routeMode() == Settings::VpnAllExceptSites) {
            IpcClient::Interface()->routeAddList(m_vpnProtocol->routeGateway(), ips, true);
        }
    }
#endif
}

void VpnConnection::deleteRoutes(const QStringList &ips) {
#ifdef AMNEZIA_DESKTOP
    if (m_sitesInXray)
        return; // the rules are set when connecting

    if (connectionState() == Vpn::ConnectionState::Connected && IpcClient::Interface()) {
        if (m_settings->routeMode() == Settings::VpnOnlyForwardSites) {
            IpcClient::Interface()->routeDeleteList(vpnProtocol()->vpnGateway(), ips);
        } else if (m_settings->routeMode() == Settings::VpnAllExceptSites) {
            IpcClient::Interface()->routeDeleteList(m_vpnProtocol->routeGateway(), ips);
        }
    }
#endif
}

void VpnConnection::flushDns() {
#ifdef AMNEZIA_DESKTOP
    if (IpcClient::Interface())
        IpcClient::Interface()->flushDns();
#endif
}

// "Exclude local networks" on desktop: local names (router.lan, nas.home.arpa) go to the router's DNS instead of the
// tunnel DNS. Set whenever the switch keeps local networks out of the tunnel, i.e. the connection splits traffic.
void VpnConnection::setLocalDomainsResolver(bool connected) {
#ifdef AMNEZIA_DESKTOP
    const bool enabled = connected && m_settings->isExcludeLocalNetworks()
            && m_vpnConfiguration.value(config_key::splitTunnelType).toInt() != Settings::VpnAllSites;
    if (connected)
        qInfo() << "Local domains via the router's DNS:" << enabled;
    if (IpcClient::Interface())
        IpcClient::Interface()->setLocalDomainsResolver(enabled);
#else
    Q_UNUSED(connected);
#endif
}

ErrorCode VpnConnection::lastError() const {
#ifdef Q_OS_ANDROID
    return ErrorCode::AndroidError;
#endif

    if (m_connectError != ErrorCode::NoError) {
        return m_connectError;
    }

    if (!m_vpnProtocol.data()) {
        return ErrorCode::InternalError;
    }

    return m_vpnProtocol.data()->lastError();
}

void VpnConnection::connectToVpn(int serverIndex, const ServerCredentials &credentials, DockerContainer container,
                                 const QJsonObject &vpnConfiguration) {
    qDebug() << QString("ConnectToVpn, Server index is %1, container is %2, route mode is")
                        .arg(serverIndex)
                        .arg(ContainerProps::containerToString(container))
             << m_settings->routeMode();
    m_connectError = ErrorCode::NoError;
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // Without a network there is neither the address of the server nor the way to it
    if (!NetworkUtilities::getDefaultRoute().isValid()) {
        qWarning() << "There is no network to connect through";
        m_connectError = ErrorCode::NoNetworkError;
        emit connectionStateChanged(Vpn::ConnectionState::Error);
        return;
    }
#endif
#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    bool isServiceReady = IpcClient::Reinitialize(this) != nullptr;
    if (!isServiceReady) {
#ifdef Q_OS_MACOS
        // the service quits when its launcher is restarted, ask the launcher for a new one
        qWarning() << "VPN service is not reachable, asking the launcher to start it";
        if (FirstSetupController::startService()) {
            for (int attempt = 0; attempt < 5 && !isServiceReady; attempt++) {
                isServiceReady = IpcClient::Reinitialize(this) != nullptr;
                if (!isServiceReady)
                    QThread::msleep(500);
            }
        }
#endif
    }
#endif

    emit connectionStateChanged(Vpn::ConnectionState::Connecting);

    m_vpnConfiguration = vpnConfiguration;

#ifdef AMNEZIA_DESKTOP
    dropProtocol();
    if (isServiceReady) {
        // the kill switch of the old connection doesn't let the lookup below through
        QRemoteObjectPendingReply<bool> reply = IpcClient::Interface()->disableKillSwitch();
        reply.waitForFinished(5000);
    }
    // Only for the routes, which mobile platforms don't have. The lookup blocks this thread while there is no network
    m_remoteAddress = NetworkUtilities::getIPAddress(credentials.hostName);
    appendKillSwitchConfig();
#endif

    appendXrayRouting();
    appendSplitTunnelingConfig();

#ifdef ZLOVPN_DEV_BUILD
    // Local testing of the connection flow without a tunnel: ZLOVPN_DEV_FAKE_VPN=ok|fail reports the result at once
    const QString fakeVpn = qEnvironmentVariable("ZLOVPN_DEV_FAKE_VPN");
    if (!fakeVpn.isEmpty()) {
        qInfo().noquote() << "ZLOVPN_DEV_FAKE_VPN:" << fakeVpn << "for" << credentials.hostName << "split tunneling"
                          << m_vpnConfiguration.value(config_key::splitTunnelType).toInt()
                          << QJsonDocument(m_vpnConfiguration.value(config_key::splitTunnelSites).toArray()).toJson(QJsonDocument::Compact);
        qInfo().noquote() << "ZLOVPN_DEV_FAKE_VPN: Xray routing"
                          << QJsonDocument(m_vpnConfiguration.value(ProtocolProps::key_proto_config_data(Proto::Xray))
                                                   .toObject().value("routing").toObject()).toJson(QJsonDocument::Compact);
        // with the dev service running (sudo) the local domains rule is really set: a check without a tunnel
        setLocalDomainsResolver(fakeVpn == "ok");
        emit connectionStateChanged(fakeVpn == "ok" ? Vpn::ConnectionState::Connected : Vpn::ConnectionState::Error, false);
        return;
    }
#endif

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    if (!isServiceReady) {
        qCritical() << "No connection to the VPN service";
        m_connectError = ErrorCode::AmneziaServiceConnectionFailed;
        emit connectionStateChanged(Vpn::ConnectionState::Error);
        return;
    }
    if (m_remoteAddress.isEmpty()) {
        qWarning() << "The address of the server is unknown";
        m_connectError = ErrorCode::NoNetworkError;
        emit connectionStateChanged(Vpn::ConnectionState::Error);
        return;
    }
    m_vpnProtocol.reset(VpnProtocol::factory(container, m_vpnConfiguration));
    if (!m_vpnProtocol) {
        emit connectionStateChanged(Vpn::ConnectionState::Error);
        return;
    }
    m_vpnProtocol->prepare();
#elif defined Q_OS_ANDROID
    androidVpnProtocol = createDefaultAndroidVpnProtocol();
    createAndroidConnections();

    m_vpnProtocol.reset(androidVpnProtocol);
#elif defined Q_OS_IOS
    Proto proto = ContainerProps::defaultProtocol(container);
    IosController::Instance()->connectVpn(proto, m_vpnConfiguration);
    // counters, Xray has none
    if (proto != Proto::Xray && proto != Proto::SSXray)
        connect(&m_checkTimer, &QTimer::timeout, IosController::Instance(), &IosController::checkStatus,
                Qt::UniqueConnection);
    return;
#endif

    createProtocolConnections();

    const ErrorCode errorCode = m_vpnProtocol->start();
    if (errorCode != ErrorCode::NoError && m_vpnProtocol->connectionState() != Vpn::ConnectionState::Error) {
        m_vpnProtocol->setLastError(errorCode);
    }
}

void VpnConnection::createProtocolConnections() {
    connect(m_vpnProtocol.data(), &VpnProtocol::protocolError, this, &VpnConnection::vpnProtocolError);
    connect(m_vpnProtocol.data(), SIGNAL(connectionStateChanged(Vpn::ConnectionState)), this,
            SLOT(onConnectionStateChanged(Vpn::ConnectionState)));
    connect(m_vpnProtocol.data(), SIGNAL(bytesChanged(quint64, quint64)), this, SLOT(onBytesChanged(quint64, quint64)));
    connect(m_vpnProtocol.data(), &VpnProtocol::routeGatewayChanged, this, &VpnConnection::removeExcludedRoutes);
}

// The network changed: the excluded sites and local networks still go to the gateway of the old one. They are added via
// the new gateway when the protocol reports Connected again, see onConnectionStateChanged
void VpnConnection::removeExcludedRoutes(const QString &gateway) {
#ifdef AMNEZIA_DESKTOP
    if (m_vpnConfiguration.value(config_key::splitTunnelType).toInt() != Settings::VpnAllExceptSites)
        return;

    QStringList networks;
    if (!m_sitesInXray && m_settings->isSitesSplitTunnelingEnabled()
        && m_settings->routeMode() == Settings::VpnAllExceptSites)
        networks += m_settings->getVpnIps(Settings::VpnAllExceptSites);
    if (m_localNetworksRouted)
        networks += SplitTunnelPolicy::localUnicastNetworks();
    if (!networks.isEmpty())
        IpcClient::Interface()->routeDeleteList(gateway, networks);
#else
    Q_UNUSED(gateway);
#endif
}

void VpnConnection::appendKillSwitchConfig() {
    m_vpnConfiguration.insert(config_key::killSwitchOption, QVariant(m_settings->isKillSwitchEnabled()).toString());
}

// Whether Xray can send traffic around the TUN in this connection
bool VpnConnection::canXraySendDirect() const {
    if (!XrayRouting::isPlatformSupported())
        return false;
#ifdef AMNEZIA_DESKTOP
    return XrayProtocol::canSendDirect(m_settings->isKillSwitchEnabled());
#else
    return true;
#endif
}

// Split tunneling by sites and the provider exclusions as Xray rules. It sees the name of a site, so subdomains and
// changing IPs are covered, while routes know only one IP per site. Decided before the rest of the config is built:
// without Xray's help the same list becomes routes, see appendSplitTunnelingConfig
void VpnConnection::appendXrayRouting() {
    m_sitesInXray = false;

    QString key;
    for (const Proto proto : {Proto::Xray, Proto::SSXray}) {
        if (m_vpnConfiguration.contains(ProtocolProps::key_proto_config_data(proto))) {
            key = ProtocolProps::key_proto_config_data(proto);
            break;
        }
    }
    if (key.isEmpty())
        return;

    QJsonObject xrayConfig = m_vpnConfiguration.value(key).toObject();
    const bool sitesEnabled = m_settings->isSitesSplitTunnelingEnabled() && m_settings->routeMode() != Settings::VpnAllSites;
    const bool onlyListed = sitesEnabled && m_settings->routeMode() == Settings::VpnOnlyForwardSites;
    if (onlyListed)
        xrayConfig = XrayRouting::stripProviderRouting(xrayConfig);

    const bool hasProviderRules = XrayRouting::hasDirectOutbound(xrayConfig);
    const bool canAddRules = XrayRouting::canApplyUserRouting(xrayConfig);
    const bool useForSites = sitesEnabled && canAddRules;
    XrayRouting::UserSites sites;
    if (sitesEnabled)
        sites = XrayRouting::parseUserSites(m_settings->vpnSites(m_settings->routeMode()).keys());
    if (hasProviderRules || useForSites) {
        if (!canXraySendDirect()) {
            xrayConfig = XrayRouting::stripProviderRouting(xrayConfig);
            if (hasProviderRules)
                emit providerRoutingUnavailable();
        } else if (useForSites) {
            if (onlyListed) {
                xrayConfig = XrayRouting::applyOnlyUserSites(xrayConfig, sites,
                                                             { m_vpnConfiguration.value(config_key::dns1).toString(),
                                                               m_vpnConfiguration.value(config_key::dns2).toString() });
            } else {
                xrayConfig = XrayRouting::applyUserExclusions(xrayConfig, sites);
            }
            m_sitesInXray = true;
        }
    }
    const bool splitByXray = XrayRouting::hasDirectOutbound(xrayConfig);
    if (sitesEnabled) {
        qInfo().noquote() << "Split tunneling:" << (onlyListed ? "only" : "all except") << sites.domains.size() << "domains and"
                          << sites.ips.size() << "networks of the user through the VPN, by"
                          << (m_sitesInXray ? "Xray rules"
                              : useForSites ? "routes: Xray can't send traffic directly"
                                            : "routes: not possible with this config or platform");
    } else {
        qInfo() << "Split tunneling: no sites of the user";
    }
    qInfo().noquote() << "Split tunneling: ZloVPN exclusions"
                      << (!hasProviderRules ? "off" : splitByXray ? "on" : "dropped, Xray can't send traffic directly")
                      << "| kill switch" << (m_settings->isKillSwitchEnabled() ? "on" : "off") << "| local networks"
                      << (m_settings->isExcludeLocalNetworks() ? "directly" : "through the VPN");

#ifdef AMNEZIA_DESKTOP
    if (splitByXray && m_settings->isSaveLogs())
        xrayConfig = XrayTrafficLog::enable(xrayConfig);
#else
    if (canAddRules)
        xrayConfig = XrayRouting::routeServerCheck(xrayConfig);
#endif

    m_vpnConfiguration.insert(key, xrayConfig);
}

void VpnConnection::appendSplitTunnelingConfig() {
    bool allowSiteBasedSplitTunneling = true;

    // this block is for old native configs and for old self-hosted configs
    auto protocolName = m_vpnConfiguration.value(config_key::vpnproto).toString();
    if (protocolName == ProtocolProps::protoToString(Proto::Awg) ||
        protocolName == ProtocolProps::protoToString(Proto::WireGuard)) {
        allowSiteBasedSplitTunneling = false;
        auto configData = m_vpnConfiguration.value(protocolName + "_config_data").toObject();
        if (configData.value(config_key::allowed_ips).isString()) {
            QJsonArray allowedIpsJsonArray =
                    QJsonArray::fromStringList(configData.value(config_key::allowed_ips).toString().split(", "));
            configData.insert(config_key::allowed_ips, allowedIpsJsonArray);
            m_vpnConfiguration.insert(protocolName + "_config_data", configData);
        } else if (configData.value(config_key::allowed_ips).isUndefined()) {
            auto nativeConfig = configData.value(config_key::config).toString();
            auto nativeConfigLines = nativeConfig.split("\n");
            for (auto &line: nativeConfigLines) {
                if (line.contains("AllowedIPs")) {
                    auto allowedIpsString = line.split(" = ");
                    if (allowedIpsString.size() < 1) {
                        break;
                    }
                    QJsonArray allowedIpsJsonArray = QJsonArray::fromStringList(allowedIpsString.at(1).split(", "));
                    configData.insert(config_key::allowed_ips, allowedIpsJsonArray);
                    m_vpnConfiguration.insert(protocolName + "_config_data", configData);
                    break;
                }
            }
        }

        if (configData.value(config_key::persistent_keep_alive).isUndefined()) {
            auto nativeConfig = configData.value(config_key::config).toString();
            auto nativeConfigLines = nativeConfig.split("\n");
            for (auto &line: nativeConfigLines) {
                if (line.contains("PersistentKeepalive")) {
                    auto persistentKeepaliveString = line.split(" = ");
                    if (persistentKeepaliveString.size() < 1) {
                        break;
                    }
                    configData.insert(config_key::persistent_keep_alive, persistentKeepaliveString.at(1));
                    m_vpnConfiguration.insert(protocolName + "_config_data", configData);
                    break;
                }
            }
        }

        QJsonArray allowedIpsJsonArray = configData.value(config_key::allowed_ips).toArray();
        if (allowedIpsJsonArray.contains("0.0.0.0/0") && allowedIpsJsonArray.contains("::/0")) {
            allowSiteBasedSplitTunneling = true;
        }
    }

    Settings::RouteMode routeMode = Settings::RouteMode::VpnAllSites;
    QJsonArray sitesJsonArray;
    // With Xray rules everything goes to the TUN. "Only listed" has always left local networks alone, keep it that way
    bool excludeLocalNetworks = m_settings->isExcludeLocalNetworks();
    if (m_sitesInXray) {
        excludeLocalNetworks = excludeLocalNetworks || m_settings->routeMode() == Settings::VpnOnlyForwardSites;
    } else if (m_settings->isSitesSplitTunnelingEnabled()) {
        routeMode = m_settings->routeMode();

        if (allowSiteBasedSplitTunneling) {
            auto sites = m_settings->getVpnIps(routeMode);
            for (const auto &site: sites) {
                sitesJsonArray.append(site);
            }

            // Allow traffic to Amnezia DNS
            if (routeMode == Settings::VpnOnlyForwardSites) {
                sitesJsonArray.append(m_vpnConfiguration.value(config_key::dns1).toString());
                sitesJsonArray.append(m_vpnConfiguration.value(config_key::dns2).toString());
            }
        }
    }

    // "Exclude local networks": they bypass the VPN like "all except" sites; with "only listed sites" they already do
    const bool localNetworksExcluded =
            excludeLocalNetworks && allowSiteBasedSplitTunneling && routeMode != Settings::VpnOnlyForwardSites;
    // On desktop the networks of this computer have routes of their own, more specific than the TUN's. Routes to the rest
    // only on request: another VPN may own them
    m_localNetworksRouted = localNetworksExcluded && m_settings->isExcludeLocalNetworks();
    if (localNetworksExcluded) {
        routeMode = Settings::VpnAllExceptSites;
        for (const QString &network : SplitTunnelPolicy::localNetworks())
            sitesJsonArray.append(network);
    }

    m_vpnConfiguration.insert(config_key::splitTunnelType, routeMode);
    m_vpnConfiguration.insert(config_key::splitTunnelSites, sitesJsonArray);

    Settings::AppsRouteMode appsRouteMode = Settings::AppsRouteMode::VpnAllApps;
    QJsonArray appsJsonArray;
    if (m_settings->isAppsSplitTunnelingEnabled()) {
        appsRouteMode = m_settings->getAppsRouteMode();

        auto apps = m_settings->getVpnApps(appsRouteMode);
        for (const auto &app: apps) {
            appsJsonArray.append(app.appPath.isEmpty() ? app.packageName : app.appPath);
        }
    }

    m_vpnConfiguration.insert(config_key::appSplitTunnelType, appsRouteMode);
    m_vpnConfiguration.insert(config_key::splitTunnelApps, appsJsonArray);
}

#ifdef Q_OS_ANDROID
void VpnConnection::restoreConnection() {
    createAndroidConnections();

    m_vpnProtocol.reset(androidVpnProtocol);

    createProtocolConnections();
}

void VpnConnection::createAndroidConnections() {
    androidVpnProtocol = createDefaultAndroidVpnProtocol();

    connect(AndroidController::instance(), &AndroidController::connectionStateChanged, androidVpnProtocol,
            &AndroidVpnProtocol::setConnectionState);
    connect(AndroidController::instance(), &AndroidController::statisticsUpdated, androidVpnProtocol,
            &AndroidVpnProtocol::setBytesChanged);
}

AndroidVpnProtocol *VpnConnection::createDefaultAndroidVpnProtocol() {
    return new AndroidVpnProtocol(m_vpnConfiguration);
}
#endif

QString VpnConnection::bytesPerSecToText(quint64 bytes) {
    double mbps = bytes * 8 / 1e6;
    return QString("%1 %2").arg(QString::number(mbps, 'f', 2)).arg(tr("Mbps")); // Mbit/s
}

// The service has crashed or was restarted, and the tunnel is gone with it. Nobody else tells about this: the protocol
// only waits for signals of the service
void VpnConnection::onServiceLost() {
    if (!m_vpnProtocol || m_vpnProtocol->isDisconnected())
        return;
    qCritical() << "The connection to the VPN service is lost";
    dropProtocol();
    emit connectionStateChanged(Vpn::ConnectionState::Disconnected);
}

// The VPN has stopped by itself and stays off. What is left of it, the kill switch first of all, must not keep the
// computer without a network
void VpnConnection::releaseStoppedConnection() {
#ifdef AMNEZIA_DESKTOP
    const Vpn::ConnectionState state = connectionState();
    if (state == Vpn::ConnectionState::Disconnected || state == Vpn::ConnectionState::Error)
        dropProtocol();
#endif
}

void VpnConnection::dropProtocol() {
#ifdef AMNEZIA_DESKTOP
    if (!m_vpnProtocol)
        return;
    // all of its signals: Disconnected of the old connection would be taken for the new one's
    disconnect(m_vpnProtocol.data(), nullptr, this, nullptr);
    m_vpnProtocol->stop();
    setLocalDomainsResolver(false);
    m_vpnProtocol.reset();
#endif
}

void VpnConnection::disconnectFromVpn() {
#ifdef AMNEZIA_DESKTOP
    QString proto = m_settings->defaultContainerName(m_settings->defaultServerIndex());
    if (IpcClient::Interface()) {
        IpcClient::Interface()->flushDns();
        // before the wait below, so that it reaches the service even when the app is quitting
        setLocalDomainsResolver(false);

        // delete cached routes
        QRemoteObjectPendingReply<bool> response = IpcClient::Interface()->clearSavedRoutes();
        response.waitForFinished(1000);
    }
#endif

#ifdef Q_OS_ANDROID
    if (m_vpnProtocol && m_vpnProtocol.data()) {
        auto *const connection = new QMetaObject::Connection;
        *connection = connect(AndroidController::instance(), &AndroidController::vpnStateChanged, this,
                              [this, connection](AndroidController::ConnectionState state) {
                                  if (state == AndroidController::ConnectionState::DISCONNECTED) {
                                      onConnectionStateChanged(Vpn::ConnectionState::Disconnected);
                                      disconnect(*connection);
                                      delete connection;
                                  }
                              });
        m_vpnProtocol.data()->stop();
    }
#endif

#ifdef Q_OS_IOS
    IosController::Instance()->disconnectVpn();
    disconnect(&m_checkTimer, &QTimer::timeout, IosController::Instance(), &IosController::checkStatus);
    return;
#endif

    if (!m_vpnProtocol.data()) {
        emit connectionStateChanged(Vpn::ConnectionState::Disconnected);
        return;
    }

#ifndef Q_OS_ANDROID
    if (m_vpnProtocol) {
        m_vpnProtocol->deleteLater();
    }
    m_vpnProtocol = nullptr;
#endif
}

Vpn::ConnectionState VpnConnection::connectionState() {
    if (!m_vpnProtocol)
        return Vpn::ConnectionState::Disconnected;
    return m_vpnProtocol->connectionState();
}

bool VpnConnection::isConnected() const {
    if (!m_vpnProtocol.data()) {
        return false;
    }

    return m_vpnProtocol.data()->isConnected();
}

bool VpnConnection::isDisconnected() const {
    if (!m_vpnProtocol.data()) {
        return true;
    }

    return m_vpnProtocol.data()->isDisconnected();
}
