#include "xrayprotocol.h"

#include "containers/containers_defs.h"
#include "core/networkUtilities.h"
#include "utilities.h"

#include <QCryptographicHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>

namespace {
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

QJsonObject prepareDesktopXrayConfig(QJsonObject config, const QString &remoteHost, const QString &remoteAddress, int localPort) {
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
    m_routeGateway = NetworkUtilities::getGatewayAndIface();
    m_vpnGateway = amnezia::protocols::xray::defaultLocalAddr;
    m_vpnLocalAddress = amnezia::protocols::xray::defaultLocalAddr;
    m_t2sProcess = IpcClient::InterfaceTun2Socks();
}

XrayProtocol::~XrayProtocol() {
    XrayProtocol::stop();
    QThread::msleep(200);
    m_xrayProcess.close();
}

ErrorCode XrayProtocol::start() {
    qDebug().noquote() << "XrayProtocol xrayExecPath():" << xrayExecPath();

    if (!QFileInfo::exists(xrayExecPath())) {
        setLastError(ErrorCode::XrayExecutableMissing);
        return lastError();
    }

    const QJsonObject config = prepareDesktopXrayConfig(m_xrayConfig, m_remoteHost, m_remoteAddress, m_localPort);
    if (config.isEmpty()) {
        qWarning() << "Xray profile has no compatible SOCKS listener for tun2socks at 127.0.0.1:" << m_localPort;
        return ErrorCode::XraySocksInboundUnavailable;
    }

    if (Utils::processIsRunning(Utils::executable(xrayExecPath(), true))) {
        Utils::killProcessByName(Utils::executable(xrayExecPath(), true));
    }

#ifdef QT_DEBUG
    m_xrayCfgFile.setAutoRemove(false);
#endif
    m_xrayCfgFile.open();
    m_xrayCfgFile.write(QJsonDocument(config).toJson());
    m_xrayCfgFile.close();

    QStringList args = QStringList() << "-c" << m_xrayCfgFile.fileName() << "-format=json";

    qDebug().noquote() << "XrayProtocol::start()" << xrayExecPath() << args.join(" ");

    m_xrayProcess.setProcessChannelMode(QProcess::MergedChannels);

    m_xrayProcess.setProgram(xrayExecPath());
    m_xrayProcess.setArguments(args);

    connect(&m_xrayProcess, &QProcess::readyReadStandardOutput, this, [this]() {
#ifdef QT_DEBUG
        qDebug().noquote() << "xray:" << m_xrayProcess.readAllStandardOutput();
#endif
    });

    connect(&m_xrayProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int exitCode, QProcess::ExitStatus exitStatus) {
                qDebug().noquote() << "XrayProtocol finished, exitCode, exitStatus" << exitCode << exitStatus;
                setConnectionState(Vpn::ConnectionState::Disconnected);
                if (exitStatus != QProcess::NormalExit) {
                    emit protocolError(amnezia::ErrorCode::XrayExecutableCrashed);
                    stop();
                }
                if (exitCode != 0) {
                    emit protocolError(amnezia::ErrorCode::InternalError);
                    stop();
                }
            });

    m_xrayProcess.start();
    m_xrayProcess.waitForStarted();

    if (m_xrayProcess.state() == QProcess::ProcessState::Running) {
        setConnectionState(Vpn::ConnectionState::Connecting);
        QThread::msleep(1000);
        return startTun2Sock();
    } else
        return ErrorCode::XrayExecutableMissing;
}


ErrorCode XrayProtocol::startTun2Sock() {
    m_t2sProcess->start();

#ifdef Q_OS_WIN
    m_configData.insert("inetAdapterIndex", NetworkUtilities::AdapterIndexTo(QHostAddress(m_remoteAddress)));
#endif

    connect(m_t2sProcess.data(), &IpcProcessTun2SocksReplica::stateChanged, this,
            [&](QProcess::ProcessState newState) { qDebug() << "PrivilegedProcess stateChanged" << newState; });

    connect(m_t2sProcess.data(), &IpcProcessTun2SocksReplica::setConnectionState, this, [&](int vpnState) {
        qDebug() << "PrivilegedProcess setConnectionState " << vpnState;
        if (vpnState == Vpn::ConnectionState::Connected) {
            setConnectionState(Vpn::ConnectionState::Connecting);
            QList<QHostAddress> dnsAddr;
            dnsAddr.push_back(QHostAddress(m_configData.value(config_key::dns1).toString()));
            dnsAddr.push_back(QHostAddress(m_configData.value(config_key::dns2).toString()));
#ifdef Q_OS_WIN
            QThread::msleep(8000);
#endif
#ifdef Q_OS_MACOS
            QThread::msleep(5000);
            IpcClient::Interface()->createTun("utun22", amnezia::protocols::xray::defaultLocalAddr);
            IpcClient::Interface()->updateResolvers("utun22", dnsAddr);
#endif
#ifdef Q_OS_LINUX
            QThread::msleep(1000);
            IpcClient::Interface()->createTun("tun3", amnezia::protocols::xray::defaultLocalAddr);
            IpcClient::Interface()->updateResolvers("tun3", dnsAddr);
#endif
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
            // killSwitch toggle
            if (QVariant(m_configData.value(config_key::killSwitchOption).toString()).toBool()) {
                m_configData.insert("vpnServer", m_remoteAddress);
                IpcClient::Interface()->enableKillSwitch(m_configData, 0);
            }
#endif
            if (m_routeMode == 0) {
                IpcClient::Interface()->routeAddList(m_routeGateway, QStringList() << m_remoteAddress, true);
                IpcClient::Interface()->routeAddList(m_vpnGateway, QStringList() << "0.0.0.0/1", false);
                IpcClient::Interface()->routeAddList(m_vpnGateway, QStringList() << "128.0.0.0/1", false);
            }
            IpcClient::Interface()->StopRoutingIpv6();
#ifdef Q_OS_WIN
            IpcClient::Interface()->updateResolvers("tun3", dnsAddr);
            QList<QNetworkInterface> netInterfaces = QNetworkInterface::allInterfaces();
            for (int i = 0; i < netInterfaces.size(); i++) {
                for (int j = 0; j < netInterfaces.at(i).addressEntries().size(); j++) {
                    // killSwitch toggle
                    if (m_vpnLocalAddress == netInterfaces.at(i).addressEntries().at(j).ip().toString()) {
                        if (QVariant(m_configData.value(config_key::killSwitchOption).toString()).toBool()) {
                            IpcClient::Interface()->enableKillSwitch(QJsonObject(), netInterfaces.at(i).index());
                        }
                        m_configData.insert("vpnAdapterIndex", netInterfaces.at(i).index());
                        m_configData.insert("vpnGateway", m_vpnGateway);
                        m_configData.insert("vpnServer", m_remoteAddress);
                        IpcClient::Interface()->enablePeerTraffic(m_configData);
                    }
                }
            }
#endif
            setConnectionState(Vpn::ConnectionState::Connected);
        }
#if !defined(Q_OS_MACOS)
        if (vpnState == Vpn::ConnectionState::Disconnected) {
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
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
    IpcClient::Interface()->disableKillSwitch();
    IpcClient::Interface()->StartRoutingIpv6();
#endif
    qDebug() << "XrayProtocol::stop()";
    m_xrayProcess.terminate();
    if (m_t2sProcess) {
        m_t2sProcess->stop();
    }

#ifdef Q_OS_WIN
    Utils::signalCtrl(m_xrayProcess.processId(), CTRL_C_EVENT);
#endif
}

QString XrayProtocol::xrayExecPath() {
#ifdef Q_OS_WIN
    return Utils::executable(QString("xray/xray"), true);
#else
    return Utils::executable(QString("xray"), true);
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
