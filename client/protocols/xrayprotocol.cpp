#include "xrayprotocol.h"

#include "containers/containers_defs.h"
#include "core/networkUtilities.h"
#include "core/routingProfile.h"
#include "settings.h"
#include "utilities.h"

#include <QCryptographicHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QTcpSocket>

namespace {
constexpr int kReadinessCheckInterval = 25;
constexpr int kXrayStartLimit = 1000;
constexpr int kTunStartLimitWindows = 8000;
constexpr int kTunStartLimitMac = 5000;
constexpr int kNetworkCheckInterval = 1000;
constexpr int kRestartDelay = 1000;
constexpr int kMaxRestartDelay = 10000;
constexpr int kFirstTrafficReport = 30 * 1000;
constexpr int kTrafficReportInterval = 5 * 60 * 1000;

// Blocks until the condition holds. After the limit the connection goes on anyway: these used to be fixed delays of that
// length, so it's no worse than with them
template <typename Condition>
void waitUntilReady(const QString &what, int limit, Condition isReady) {
    QElapsedTimer timer;
    timer.start();
    QString reason;
    while (!isReady(reason)) {
        const qint64 left = limit - timer.elapsed();
        if (left <= 0) {
            qWarning().noquote() << "Connecting:" << what << "is not ready after" << timer.elapsed()
                                 << "ms, going on without it:" << reason;
            return;
        }
        QThread::msleep(qMin<qint64>(left, kReadinessCheckInterval));
    }
    qInfo().noquote() << "Connecting:" << what << "is ready in" << timer.elapsed() << "ms";
}

bool acceptsConnections(int localPort, QString &reason) {
    QTcpSocket socket;
    socket.setProxy(QNetworkProxy::NoProxy);
    socket.connectToHost(QHostAddress(QHostAddress::LocalHost), static_cast<quint16>(localPort));
    // Windows keeps retrying a closed port for a couple of seconds before it reports a failure
    const bool connected = socket.waitForConnected(50);
    if (!connected) {
        reason = socket.errorString();
    }
    socket.abort();
    return connected;
}

bool includesPort(const QJsonValue &value, int port) {
    if (value.isDouble()) {
        return value.toInt() == port;
    }

    for (QString range : value.toString().split(',')) {
        range = range.trimmed();
        if (range.startsWith("env:")) {
            const QString name = range.mid(4);
            const QByteArray key = name.toUtf8();
            const QByteArray alternateKey = name.trimmed().toUpper().replace('.', '_').toUtf8();
            range = qEnvironmentVariable(key.constData(), qEnvironmentVariable(alternateKey.constData()));
        }
        const qsizetype separator = range.indexOf('-');
        bool validStart = false;
        bool validEnd = false;
        if (separator < 0) {
            if (range.toUShort(&validStart) == port && validStart) {
                return true;
            }
        } else {
            const auto first = range.left(separator).toUShort(&validStart);
            const auto last = range.mid(separator + 1).toUShort(&validEnd);
            if (validStart && validEnd && first <= port && port <= last) {
                return true;
            }
        }
    }
    return false;
}

bool isUdpOnlyInbound(const QString &protocol, const QJsonObject &settings) {
    if (protocol != "dokodemo-door" && protocol != "tunnel" && protocol != "shadowsocks") {
        return false;
    }
    const QJsonValue network = settings.value("network");
    if (network.isArray()) {
        const QJsonArray networks = network.toArray();
        return networks.size() == 1 && networks.first().toString().compare("udp", Qt::CaseInsensitive) == 0;
    }
    return network.toString().compare("udp", Qt::CaseInsensitive) == 0;
}

bool prepareDesktopSocksInbound(QJsonObject &config, int localPort) {
    QJsonArray inbounds = config.value("inbounds").toArray();
    qsizetype candidate = -1;
    bool candidateIsIPv4 = false;
    bool hasDesktopInbound = false;
    for (qsizetype i = 0; i < inbounds.size(); ++i) {
        const QJsonObject inbound = inbounds.at(i).toObject();
        const QString protocol = inbound.value("protocol").toString().toLower();
        const QJsonObject settings = inbound.value("settings").toObject();
        if (isUdpOnlyInbound(protocol, settings)) {
            continue;
        }
        const QJsonObject stream = inbound.value("streamSettings").toObject();
        const QString transport = stream.value("network").toString().toLower();
        const QString security = stream.value("security").toString().toLower();
        const bool plainTcp = (transport.isEmpty() || transport == "tcp" || transport == "raw") &&
                              (security.isEmpty() || security == "none");
        const bool acceptsTun2Socks = (protocol == "socks" || protocol == "mixed") &&
                                      settings.value("auth").toString() != "password" && plainTcp;
        const QString listen = inbound.value("listen").toString();
        const QHostAddress address(listen);
        const bool wildcard = listen.isEmpty() || address == QHostAddress::AnyIPv4 || address == QHostAddress::AnyIPv6;
        const bool listensOnDesktopIPv4 = wildcard || listen == "localhost" ||
                address.isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4);
        const bool usesDesktopPort = includesPort(inbound.value("port"), localPort);

        if (usesDesktopPort && listensOnDesktopIPv4) {
            if (!acceptsTun2Socks || hasDesktopInbound) {
                return false;
            }
            hasDesktopInbound = true;
        } else if (acceptsTun2Socks && (listensOnDesktopIPv4 || address.isLoopback()) &&
                   (candidate < 0 || (listensOnDesktopIPv4 && !candidateIsIPv4))) {
            candidate = i;
            candidateIsIPv4 = listensOnDesktopIPv4;
        }
    }
    if (hasDesktopInbound) {
        return true;
    }
    if (candidate < 0) {
        return false;
    }

    // The desktop tun2socks service connects to this local endpoint.
    QJsonObject inbound = inbounds.at(candidate).toObject();
    inbound.insert("listen", "127.0.0.1");
    inbound.insert("port", localPort);
    inbounds.replace(candidate, inbound);
    config.insert("inbounds", inbounds);
    return true;
}

QJsonObject prepareDesktopXrayConfig(QJsonObject config, const QString &remoteHost, const QString &remoteAddress, int localPort,
                                     const DefaultRoute &defaultRoute) {
    if (defaultRoute.isValid() && XrayRouting::hasDirectOutbound(config)) {
        config = XrayRouting::bindDirectOutbound(config, defaultRoute.interfaceName, defaultRoute.localAddress);
    }

    if (!remoteHost.isEmpty() && !remoteAddress.isEmpty() && remoteHost != remoteAddress) {
        QJsonArray outbounds = config.value("outbounds").toArray();
        for (qsizetype i = 0; i < outbounds.size(); ++i) {
            QJsonObject outbound = outbounds.at(i).toObject();
            QJsonObject settings = outbound.value("settings").toObject();
            bool changed = settings.value("address").toString() == remoteHost;
            if (changed) {
                settings.insert("address", remoteAddress);
            }
            for (const QString &key : {QStringLiteral("vnext"), QStringLiteral("servers")}) {
                QJsonArray servers = settings.value(key).toArray();
                for (qsizetype j = 0; j < servers.size(); ++j) {
                    QJsonObject server = servers.at(j).toObject();
                    if (server.value("address").toString() != remoteHost) {
                        continue;
                    }
                    server.insert("address", remoteAddress);
                    servers.replace(j, server);
                    settings.insert(key, servers);
                    changed = true;
                }
            }
            if (changed) {
                outbound.insert("settings", settings);
                outbounds.replace(i, outbound);
            }
        }
        config.insert("outbounds", outbounds);
    }

    if (!prepareDesktopSocksInbound(config, localPort)) {
        return {};
    }
    return config;
}
}

XrayProtocol::XrayProtocol(const QJsonObject &configuration, QObject *parent) : VpnProtocol(configuration, parent) {
    readXrayConfiguration(configuration);
    m_defaultRoute = NetworkUtilities::getDefaultRoute();
    m_routeGateway = m_defaultRoute.isValid() ? m_defaultRoute.gateway : NetworkUtilities::getGatewayAndIface();
    m_vpnGateway = amnezia::protocols::xray::defaultLocalAddr;
    m_vpnLocalAddress = amnezia::protocols::xray::defaultLocalAddr;
    m_t2sProcess = IpcClient::InterfaceTun2Socks();

    m_networkTimer.setInterval(kNetworkCheckInterval);
    connect(&m_networkTimer, &QTimer::timeout, this, [this]() { checkNetwork(); });
    m_xrayRestartTimer.setSingleShot(true);
    connect(&m_xrayRestartTimer, &QTimer::timeout, this, [this]() { restartXray(); });
    m_tun2SocksRestartTimer.setSingleShot(true);
    connect(&m_tun2SocksRestartTimer, &QTimer::timeout, this, [this]() {
        qInfo() << "Restarting tun2socks";
        m_connectTimer.start();
        launchTun2Socks();
    });
    connect(&m_trafficLogTimer, &QTimer::timeout, this, [this]() {
        m_trafficLog.report();
        m_trafficLogTimer.start(kTrafficReportInterval);
    });
}

XrayProtocol::~XrayProtocol() {
    XrayProtocol::stop();
    QThread::msleep(200);
    m_xrayProcess.close();
}

ErrorCode XrayProtocol::start() {
    m_connectTimer.start();
    const QString xrayPath = Utils::xrayPath();
    qDebug().noquote() << "XrayProtocol xrayPath():" << xrayPath;

    if (!QFileInfo::exists(xrayPath)) {
        setLastError(ErrorCode::XrayExecutableMissing);
        return lastError();
    }

    m_xrayDirect = XrayRouting::hasDirectOutbound(m_xrayConfig);
    if (m_xrayDirect) {
        if (!m_defaultRoute.isValid()) {
            // canSendDirect() has just seen it, so the network went down in between. Unbound traffic would loop in the TUN
            qWarning() << "The physical interface is gone";
            return ErrorCode::InternalError;
        }
        qInfo() << "Direct traffic goes via" << m_defaultRoute.interfaceName << m_defaultRoute.localAddress << "gateway"
                << m_defaultRoute.gateway;
    }
    m_logTraffic = m_xrayDirect && XrayTrafficLog::isEnabled(m_xrayConfig);

    // left by a crashed app: it holds the port
    Utils::killProcessByName(xrayPath);
    QString unused;
    const bool portTaken = acceptsConnections(m_localPort, unused);

    m_xrayProcess.setProcessChannelMode(QProcess::MergedChannels);

    connect(&m_xrayProcess, &QProcess::readyReadStandardOutput, this, [this]() {
        // read in any case, or it piles up in memory
        const QByteArray output = m_xrayProcess.readAllStandardOutput();
#ifdef QT_DEBUG
        qDebug().noquote() << "xray:" << output;
#endif
        if (m_logTraffic) {
            m_trafficLog.addOutput(output);
        }
    });

    connect(&m_xrayProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int exitCode, QProcess::ExitStatus exitStatus) { onXrayFinished(exitCode, exitStatus); });

    const ErrorCode errorCode = launchXray();
    if (errorCode != ErrorCode::NoError) {
        return errorCode;
    }

    qInfo() << "Connecting: the Xray process has started in" << m_connectTimer.elapsed() << "ms";

    setConnectionState(Vpn::ConnectionState::Connecting);
    if (portTaken) {
        // the check would take that program for Xray, and Xray needs the time to report the failure
        qWarning() << "Connecting: another program listens at port" << m_localPort;
        QThread::msleep(kXrayStartLimit);
    } else {
        // tun2socks sends everything there
        waitUntilReady("Xray", kXrayStartLimit,
                       [this](QString &reason) { return acceptsConnections(m_localPort, reason); });
    }
    return startTun2Sock();
}

bool XrayProtocol::isKillSwitchEnabled() const {
    return QVariant(m_configData.value(config_key::killSwitchOption).toString()).toBool();
}

bool XrayProtocol::prepareXrayDirect() {
    if (!IpcClient::Interface()) {
        return false;
    }
    QRemoteObjectPendingReply<bool> reply = IpcClient::Interface()->prepareXrayDirect();
    return reply.waitForFinished(5000) && reply.returnValue();
}

bool XrayProtocol::canSendDirect(bool killSwitch) {
    const DefaultRoute route = NetworkUtilities::getDefaultRoute();
    if (!route.isValid()) {
        qWarning() << "No physical interface for direct traffic";
        return false;
    }
    if (killSwitch && !prepareXrayDirect()) {
        qWarning() << "The kill switch can't let direct traffic through";
        return false;
    }
    return true;
}

ErrorCode XrayProtocol::launchXray() {
    const QJsonObject config =
            prepareDesktopXrayConfig(m_xrayConfig, m_remoteHost, m_remoteAddress, m_localPort, m_defaultRoute);
    if (config.isEmpty()) {
        qWarning() << "Xray profile has no compatible SOCKS listener for tun2socks at 127.0.0.1:" << m_localPort;
        return ErrorCode::XraySocksInboundUnavailable;
    }

#ifdef QT_DEBUG
    m_xrayCfgFile.setAutoRemove(false);
#endif
    m_xrayCfgFile.open();
    m_xrayCfgFile.resize(0); // the same file is used again after a restart
    m_xrayCfgFile.write(QJsonDocument(config).toJson());
    m_xrayCfgFile.close();

    const QString xrayPath = Utils::xrayPath();
    const QStringList args = QStringList() << "-c" << m_xrayCfgFile.fileName() << "-format=json";

    qDebug().noquote() << "XrayProtocol::launchXray()" << xrayPath << args.join(" ");

    m_xrayProcess.setProgram(xrayPath);
    m_xrayProcess.setArguments(args);
    m_xrayProcess.start();
    if (!m_xrayProcess.waitForStarted()) {
        qWarning() << "Failed to start Xray:" << xrayPath << m_xrayProcess.error() << m_xrayProcess.errorString();
    }
#ifdef Q_OS_WIN
    Utils::endWithThisProcess(m_xrayProcess.processId());
#endif

    return m_xrayProcess.state() == QProcess::ProcessState::Running ? ErrorCode::NoError : ErrorCode::XrayExecutableMissing;
}

void XrayProtocol::onXrayFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    qDebug().noquote() << "XrayProtocol finished, exitCode, exitStatus" << exitCode << exitStatus;
    if (m_stoppingXray) {
        return;
    }
    if (m_stopped) {
        setConnectionState(Vpn::ConnectionState::Disconnected);
        return;
    }
    if (m_established) {
        // the TUN and the kill switch stay: without Xray the traffic waits instead of going around the tunnel
        setConnectionState(Vpn::ConnectionState::Reconnecting);
        scheduleXrayRestart();
        return;
    }

    setConnectionState(Vpn::ConnectionState::Disconnected);
    if (exitStatus != QProcess::NormalExit) {
        emit protocolError(amnezia::ErrorCode::XrayExecutableCrashed);
        stop();
    }
    if (exitCode != 0) {
        emit protocolError(amnezia::ErrorCode::InternalError);
        stop();
    }
}

void XrayProtocol::stopXrayProcess() {
    m_xrayRestartTimer.stop();
    if (m_xrayProcess.state() == QProcess::NotRunning) {
        return;
    }
    m_stoppingXray = true;
    m_xrayProcess.kill();
    m_xrayProcess.waitForFinished(3000);
    m_stoppingXray = false;
}

void XrayProtocol::scheduleXrayRestart() {
    const int delay = qMin(kMaxRestartDelay, kRestartDelay << qMin(m_xrayRestarts, 4));
    ++m_xrayRestarts;
    qInfo() << "Restarting Xray in" << delay << "ms";
    m_xrayRestartTimer.start(delay);
}

void XrayProtocol::restartXray() {
    stopXrayProcess();
    if (m_networkLost) {
        return; // checkNetwork() starts it when there is a network
    }
    // the app may have been updated meanwhile, then it's another executable
    if (m_xrayDirect && isKillSwitchEnabled() && !prepareXrayDirect()) {
        qWarning() << "The kill switch can't let direct traffic through, the exclusions won't open";
    }
    if (launchXray() != ErrorCode::NoError) {
        scheduleXrayRestart();
        return;
    }

    // it quits at once if the port is taken or the config is wrong
    QTimer::singleShot(1000, this, [this, pid = m_xrayProcess.processId()]() {
        if (m_stopped || m_xrayProcess.state() != QProcess::Running || m_xrayProcess.processId() != pid) {
            return;
        }
        m_xrayRestarts = 0;
        if (m_tunnelUp) {
            setConnectionState(Vpn::ConnectionState::Connected);
        }
    });
}

// Wi-Fi to Ethernet, another Wi-Fi, waking up. The TUN survives that, but not the route to the server, and the "direct"
// outbound is tied to an address of the old network
void XrayProtocol::checkNetwork() {
    const DefaultRoute route = NetworkUtilities::getDefaultRoute();
    if (!route.isValid()) {
        m_pendingRoute = {};
        if (!m_networkLost) {
            qInfo() << "The network is lost";
            m_networkLost = true;
            setConnectionState(Vpn::ConnectionState::Reconnecting);
            // the route to the server went away with the interface, so Xray's own connections would loop in the TUN
            stopXrayProcess();
        }
        return;
    }

    // it may also vanish unnoticed, when the network was lost for less than a check. Counts only if it was there:
    // a route that can't be added is no reason to restart Xray over and over
    const bool hasServerRoute = NetworkUtilities::hasHostRoute(m_remoteAddress, route.gateway);
    m_serverRouteSeen = m_serverRouteSeen || hasServerRoute;
    const bool serverRouteLost = m_serverRouteSeen && !hasServerRoute;

    if (route == m_defaultRoute && !m_networkLost && !serverRouteLost) {
        m_pendingRoute = {};
        return;
    }
    // a new network settles in several steps, wait until two checks agree
    if (route != m_pendingRoute) {
        m_pendingRoute = route;
        return;
    }
    m_pendingRoute = {};
    m_networkLost = false;
    moveToNetwork(route);
}

void XrayProtocol::moveToNetwork(const DefaultRoute &route) {
    qInfo() << "Moving Xray from" << m_defaultRoute.interfaceName << m_defaultRoute.localAddress << "to"
            << route.interfaceName << route.localAddress;
    setConnectionState(Vpn::ConnectionState::Reconnecting);
    stopXrayProcess();

    const QString previousGateway = m_routeGateway;
    m_defaultRoute = route;
    m_routeGateway = route.gateway;
    m_serverRouteSeen = false;

    if (m_routeMode != Settings::RouteMode::VpnOnlyForwardSites) {
        IpcClient::Interface()->routeDeleteList(previousGateway, QStringList() << m_remoteAddress);
        // the gateway is known, and the detection would find the TUN
        QRemoteObjectPendingReply<int> reply =
                IpcClient::Interface()->routeAddList(m_routeGateway, QStringList() << m_remoteAddress, false);
        reply.waitForFinished(5000);
    }
    emit routeGatewayChanged(previousGateway);
#ifdef Q_OS_MACOS
    // the new interface may have its own DNS
    IpcClient::Interface()->updateResolvers("utun22", tunnelDns());
#endif

    m_xrayRestarts = 0;
    restartXray();
}

QList<QHostAddress> XrayProtocol::tunnelDns() const {
    return { QHostAddress(m_configData.value(config_key::dns1).toString()),
             QHostAddress(m_configData.value(config_key::dns2).toString()) };
}

void XrayProtocol::launchTun2Socks() {
    m_tun2SocksTimer.start();
    m_t2sProcess->start();
}

ErrorCode XrayProtocol::startTun2Sock() {
    launchTun2Socks();

#ifdef Q_OS_WIN
    m_configData.insert("inetAdapterIndex", NetworkUtilities::AdapterIndexTo(QHostAddress(m_remoteAddress)));
#endif

    connect(m_t2sProcess.data(), &IpcProcessTun2SocksReplica::stateChanged, this,
            [this](QProcess::ProcessState newState) {
                qDebug() << "PrivilegedProcess stateChanged" << newState;
                m_tun2SocksStarted = m_tun2SocksStarted || newState == QProcess::Starting;
            });

    connect(m_t2sProcess.data(), &IpcProcessTun2SocksReplica::setConnectionState, this, [&](int vpnState) {
        qDebug() << "PrivilegedProcess setConnectionState " << vpnState;
        if (vpnState == Vpn::ConnectionState::Connected) {
            qInfo() << "Connecting: tun2socks has created the TUN in" << m_tun2SocksTimer.elapsed() << "ms";
            setConnectionState(Vpn::ConnectionState::Connecting);
            const QList<QHostAddress> dnsAddr = tunnelDns();
#ifdef Q_OS_WIN
            // tun2socks starts netsh to set the address only after it has reported the TUN, and then Windows checks the
            // address. The routes and the kill switch below are tied to the interface by this address
            waitUntilReady("the TUN", kTunStartLimitWindows, [](QString &reason) {
                return NetworkUtilities::isTunnelAddressReady("tun3", amnezia::protocols::xray::defaultLocalAddr, reason);
            });
#endif
#ifdef Q_OS_MACOS
            // here the address is set by createTun, it needs only the interface. The service takes the calls in order
            waitUntilReady("the TUN", kTunStartLimitMac, [](QString &reason) {
                reason = "no interface";
                return QNetworkInterface::interfaceIndexFromName("utun22") != 0;
            });
            IpcClient::logWhenDone("the address of the TUN",
                                   IpcClient::Interface()->createTun("utun22", amnezia::protocols::xray::defaultLocalAddr));
            IpcClient::logWhenDone("DNS", IpcClient::Interface()->updateResolvers("utun22", dnsAddr));
#endif
#ifdef Q_OS_LINUX
            QThread::msleep(1000);
            IpcClient::Interface()->createTun("tun3", amnezia::protocols::xray::defaultLocalAddr);
            IpcClient::Interface()->updateResolvers("tun3", dnsAddr);
#endif
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
            // killSwitch toggle
            if (isKillSwitchEnabled()) {
                m_configData.insert("vpnServer", m_remoteAddress);
                m_configData.insert("xrayDirect", m_xrayDirect);
                IpcClient::logWhenDone("the kill switch", IpcClient::Interface()->enableKillSwitch(m_configData, 0));
            }
#endif
            if (m_routeMode == 0) {
                IpcClient::logWhenDone("the route to the server",
                                       IpcClient::Interface()->routeAddList(m_routeGateway, QStringList() << m_remoteAddress, true));
                const QStringList &routes = NetworkUtilities::allTrafficRoutes();
                IpcClient::logWhenDone("the routes to the TUN",
                                       IpcClient::Interface()->routeAddList(m_vpnGateway, routes, false), routes.size());
            }
            IpcClient::Interface()->StopRoutingIpv6();
#ifdef Q_OS_WIN
            IpcClient::logWhenDone("DNS", IpcClient::Interface()->updateResolvers("tun3", dnsAddr));
            bool hasTun = false;
            QList<QNetworkInterface> netInterfaces = QNetworkInterface::allInterfaces();
            for (int i = 0; i < netInterfaces.size(); i++) {
                for (int j = 0; j < netInterfaces.at(i).addressEntries().size(); j++) {
                    // killSwitch toggle
                    if (m_vpnLocalAddress == netInterfaces.at(i).addressEntries().at(j).ip().toString()) {
                        hasTun = true;
                        if (isKillSwitchEnabled()) {
                            IpcClient::logWhenDone("the kill switch",
                                                   IpcClient::Interface()->enableKillSwitch(
                                                           QJsonObject { { "xrayDirect", m_xrayDirect } },
                                                           netInterfaces.at(i).index()));
                        }
                        m_configData.insert("vpnAdapterIndex", netInterfaces.at(i).index());
                        m_configData.insert("vpnGateway", m_vpnGateway);
                        m_configData.insert("vpnServer", m_remoteAddress);
                        IpcClient::logWhenDone("the split tunneling of apps",
                                               IpcClient::Interface()->enablePeerTraffic(m_configData));
                    }
                }
            }
            if (!hasTun) {
                qWarning() << "Connecting: no interface has the address of the TUN, the kill switch is not set";
            }
#endif
            m_established = true;
            m_tunnelUp = true;
            if (m_logTraffic) {
                m_trafficLogTimer.start(kFirstTrafficReport);
            }
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
            if (m_defaultRoute.isValid()) {
                m_networkTimer.start();
            }
#endif
            if (m_xrayProcess.state() == QProcess::Running) {
                qInfo() << "Connecting: connected in" << m_connectTimer.elapsed() << "ms";
                setConnectionState(Vpn::ConnectionState::Connected);
            }
        }
#if defined(Q_OS_MACOS)
        // Comes after stop() as well, also from the previous connection, hence the checks. The TUN and its routes are
        // gone with tun2socks: until the new one only the kill switch, if it is on, keeps the traffic from going directly
        if (vpnState == Vpn::ConnectionState::Disconnected && m_established && !m_stopped) {
            m_tunnelUp = false;
            m_networkTimer.stop();
            setConnectionState(Vpn::ConnectionState::Reconnecting);
            if (!m_tun2SocksRestartTimer.isActive()) {
                m_tun2SocksRestartTimer.start(kRestartDelay);
            }
        }
#else
        // before the start it's about tun2socks of the previous connection
        if (vpnState == Vpn::ConnectionState::Disconnected && m_tun2SocksStarted) {
            m_established = false;
            m_tunnelUp = false;
            m_networkTimer.stop();
            m_xrayRestartTimer.stop();
            setConnectionState(Vpn::ConnectionState::Disconnected);
            IpcClient::Interface()->deleteTun("tun3");
            IpcClient::Interface()->StartRoutingIpv6();
            IpcClient::Interface()->clearSavedRoutes();
        }
#endif
    });

    return ErrorCode::NoError;
}

void XrayProtocol::stop() {
    m_stopped = true;
    m_networkTimer.stop();
    m_xrayRestartTimer.stop();
    m_tun2SocksRestartTimer.stop();
    m_trafficLogTimer.stop();
    m_trafficLog.report();

#if defined(Q_OS_WIN) || defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
    // the service may be gone, that is one of the reasons to stop
    if (IpcClient::Interface()) {
        IpcClient::Interface()->disableKillSwitch();
        IpcClient::Interface()->StartRoutingIpv6();
    }
#endif
    qDebug() << "XrayProtocol::stop()";
    if (m_xrayProcess.state() == QProcess::NotRunning) {
        // it was waiting for a restart or for the network, so onXrayFinished() won't report this
        setConnectionState(Vpn::ConnectionState::Disconnected);
    }
    m_xrayProcess.terminate();
    // Not m_t2sProcess: it belongs to the previous connection to the service, and this has to arrive before the start of
    // the next tunnel, which goes through the current one
    if (const auto tun2Socks = IpcClient::InterfaceTun2Socks()) {
        tun2Socks->stop();
    }

#ifdef Q_OS_WIN
    Utils::signalCtrl(m_xrayProcess.processId(), CTRL_C_EVENT);
#endif
}

void XrayProtocol::readXrayConfiguration(const QJsonObject &configuration) {
    m_configData = configuration;
    QJsonObject xrayConfiguration = configuration.value(ProtocolProps::key_proto_config_data(Proto::Xray)).toObject();
    if (xrayConfiguration.isEmpty()) {
        xrayConfiguration = configuration.value(ProtocolProps::key_proto_config_data(Proto::SSXray)).toObject();
    }
    m_xrayConfig = xrayConfiguration;
    m_localPort = QString(amnezia::protocols::xray::defaultLocalProxyPort).toInt();
    m_remoteHost = configuration.value(amnezia::config_key::hostName).toString();
    m_remoteAddress = NetworkUtilities::getIPAddress(m_remoteHost);
    m_routeMode = configuration.value(amnezia::config_key::splitTunnelType).toInt();
    m_primaryDNS = configuration.value(amnezia::config_key::dns1).toString();
    m_secondaryDNS = configuration.value(amnezia::config_key::dns2).toString();
}
