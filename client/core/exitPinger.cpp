#include "core/exitPinger.h"

#include <QDebug>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

namespace {
    // Answers with an empty page and has servers near any exit. It must not be among the sites that cascade entries
    // send out directly, or the delay would end at the entry.
    const QString TEST_HOST = QStringLiteral("www.gstatic.com");
    constexpr int TEST_PORT = 80;
    const QByteArray REQUEST = "HEAD /generate_204 HTTP/1.1\r\nHost: www.gstatic.com\r\nConnection: keep-alive\r\n\r\n";
    constexpr int REQUESTS = 3; // the first one only opens the way

    // Russian DPI freezes connections to one TLS name for minutes after several handshakes in a row,
    // so servers with the same name are asked one by one, and not too many servers at a time
    constexpr int PARALLEL_SERVERS = 6;

    constexpr int ANSWER_TIMEOUT_MS = 5000;
    constexpr int CHECK_TIMEOUT_MS = 5000;
    constexpr int LAUNCH_TIMEOUT_MS = 3000;
    constexpr int LAUNCH_POLL_MS = 50;

#ifdef Q_OS_ANDROID
    // Go has no system resolver on Android
    constexpr bool RESOLVE_NAMES = true;
#else
    constexpr bool RESOLVE_NAMES = false;
#endif

    QString tlsName(const ServerInfo &server) {
        const QJsonObject stream = server.outbound.value("streamSettings").toObject();
        for (const char *key : {"realitySettings", "tlsSettings"}) {
            const QString name = stream.value(QLatin1String(key)).toObject().value("serverName").toString();
            if (!name.isEmpty())
                return name;
        }
        return server.host;
    }

    QJsonObject withAddress(QJsonObject outbound, const QString &address) {
        QJsonObject settings = outbound.value("settings").toObject();
        for (const char *key : {"vnext", "servers"}) {
            QJsonArray servers = settings.value(QLatin1String(key)).toArray();
            if (servers.isEmpty())
                continue;
            QJsonObject server = servers.first().toObject();
            server["address"] = address;
            servers.replace(0, server);
            settings[QLatin1String(key)] = servers;
        }
        if (settings.contains("address"))
            settings["address"] = address;
        outbound["settings"] = settings;
        return outbound;
    }

    QList<quint16> freePorts(qsizetype count) {
        // all of them are held until the last one is found, so that they differ
        std::vector<std::unique_ptr<QTcpServer>> holders;
        QList<quint16> ports;
        for (qsizetype i = 0; i < count; ++i) {
            auto holder = std::make_unique<QTcpServer>();
            if (!holder->listen(QHostAddress::LocalHost))
                return {};
            ports.append(holder->serverPort());
            holders.push_back(std::move(holder));
        }
        return ports;
    }

    QByteArray makeConfig(const QList<ServerInfo> &servers, const QList<quint16> &ports) {
        QJsonArray inbounds, outbounds, rules;
        for (qsizetype i = 0; i < servers.size(); ++i) {
            const QString inTag = QStringLiteral("in-%1").arg(i), outTag = QStringLiteral("out-%1").arg(i);
            // not a proxy: whatever connects to the port gets to the test site and nowhere else
            inbounds.append(QJsonObject{
                    {"tag", inTag},
                    {"listen", "127.0.0.1"},
                    {"port", ports.value(i, static_cast<quint16>(10000 + i))},
                    {"protocol", "dokodemo-door"},
                    {"settings", QJsonObject{{"address", TEST_HOST}, {"port", TEST_PORT}, {"network", "tcp"}}},
            });
            QJsonObject outbound = servers.at(i).outbound;
            outbound["tag"] = outTag;
            outbounds.append(outbound);
            rules.append(QJsonObject{{"type", "field"}, {"inboundTag", QJsonArray{inTag}}, {"outboundTag", outTag}});
        }
        const QJsonObject config{
                {"log", QJsonObject{{"loglevel", "none"}, {"access", "none"}}},
                {"inbounds", inbounds},
                {"outbounds", outbounds},
                {"routing", QJsonObject{{"rules", rules}}},
        };
        return QJsonDocument(config).toJson(QJsonDocument::Compact);
    }

    // Xray refuses the whole config because of a single server it does not understand, so such servers are found by
    // halving the list and left out
    QList<ServerInfo> usableServers(const QList<ServerInfo> &servers, const QElapsedTimer &sinceCheck) {
        if (servers.isEmpty() || sinceCheck.hasExpired(CHECK_TIMEOUT_MS))
            return {};
        if (LocalXray::isValid(makeConfig(servers, {})))
            return servers;
        if (servers.size() == 1) {
            qWarning() << "Xray does not accept the config of" << servers.first().id;
            return {};
        }
        const qsizetype half = servers.size() / 2;
        return usableServers(servers.first(half), sinceCheck) + usableServers(servers.sliced(half), sinceCheck);
    }

    // One server: connects to its local port and times the answers of the test site
    class Probe : public QObject {
    public:
        enum class Result { Measured, NoAnswer, XrayDown };
        using OnDone = std::function<void(Result, double)>;
        using IsXrayAlive = std::function<bool()>;

        Probe(quint16 port, IsXrayAlive isXrayAlive, OnDone onDone, QObject *parent) :
            QObject(parent), m_port(port), m_isXrayAlive(std::move(isXrayAlive)), m_onDone(std::move(onDone)) {
            m_socket.setProxy(QNetworkProxy::NoProxy);
            m_timeout.setSingleShot(true);
            connect(&m_timeout, &QTimer::timeout, this, [this]() { finish(); });
            connect(&m_socket, &QTcpSocket::connected, this, [this]() { ask(); });
            connect(&m_socket, &QTcpSocket::readyRead, this, [this]() { onData(); });
            // queued: connectToHost() may fail before it returns
            connect(&m_socket, &QTcpSocket::errorOccurred, this, [this]() { onError(); }, Qt::QueuedConnection);
            connectToXray();
        }

    private:
        void connectToXray() { m_socket.connectToHost(QHostAddress(QHostAddress::LocalHost), m_port); }

        void ask() {
            m_isConnected = true;
            m_answer.clear();
            m_timeout.start(ANSWER_TIMEOUT_MS);
            m_elapsed.start();
            m_socket.write(REQUEST);
        }

        void onData() {
            m_answer += m_socket.readAll();
            if (!m_answer.contains("\r\n\r\n"))
                return;
            const double milliseconds = static_cast<double>(m_elapsed.nsecsElapsed()) / 1e6;
            if (!m_answer.startsWith("HTTP/")) {
                finish();
                return;
            }
            // the first answer counts only if the site closes the connection after it
            m_best = m_answers <= 1 ? milliseconds : std::min(m_best, milliseconds);
            if (++m_answers < REQUESTS)
                ask();
            else
                finish();
        }

        void onError() {
            if (m_isDone)
                return;
            if (m_isConnected) {
                finish();
                return;
            }
            // Xray opens its ports a moment after the start
            if (m_isXrayAlive()) {
                m_socket.abort();
                QTimer::singleShot(LAUNCH_POLL_MS, this, [this]() { connectToXray(); });
            } else {
                done(Result::XrayDown, NO_ANSWER_MS);
            }
        }

        void finish() { done(m_answers > 0 ? Result::Measured : Result::NoAnswer, m_answers > 0 ? m_best : NO_ANSWER_MS); }

        void done(Result result, double milliseconds) {
            if (m_isDone)
                return;
            m_isDone = true;
            m_timeout.stop();
            m_socket.abort();
            deleteLater();
            m_onDone(result, milliseconds);
        }

        static constexpr double NO_ANSWER_MS = ExitPinger::NO_ANSWER;

        quint16 m_port;
        IsXrayAlive m_isXrayAlive;
        OnDone m_onDone;
        QTcpSocket m_socket;
        QTimer m_timeout;
        QElapsedTimer m_elapsed;
        QByteArray m_answer;
        double m_best{};
        int m_answers{};
        bool m_isConnected{};
        bool m_isDone{};
    };
}

void ExitPinger::start(quint64 batchId, const QList<ServerInfo> &servers) {
    cancel();
    m_batchId = batchId;
    m_batch = new QObject(this);
    for (const ServerInfo &server : servers) {
        if (!server.outbound.isEmpty())
            m_servers.insert(server.id, server);
    }
}

void ExitPinger::cancel() {
    // callbacks of the old batch see another id and do nothing
    m_batchId = 0;
    m_state = State::Idle;
    if (m_batch) {
        m_batch->deleteLater();
        m_batch = nullptr;
    }
    m_servers.clear();
    m_addresses.clear();
    m_pendingLookups = 0;
    m_ports.clear();
    m_queue.clear();
    m_busyNames.clear();
    m_active = 0;
    m_xray.stop();
}

void ExitPinger::measure(quint64 batchId, const QString &serverId) {
    if (batchId != m_batchId)
        return;
    m_queue.append(serverId);
    if (m_state == State::Idle)
        prepare();
    else if (m_state == State::Running)
        startNext();
}

void ExitPinger::prepare() {
    m_state = State::Resolving;

    QSet<QString> names;
    if (RESOLVE_NAMES) {
        for (const ServerInfo &server : std::as_const(m_servers)) {
            if (QHostAddress(server.host).isNull())
                names.insert(server.host);
        }
    }
    if (names.isEmpty()) {
        launch();
        return;
    }

    m_pendingLookups = static_cast<int>(names.size());
    for (const QString &name : std::as_const(names)) {
        QHostInfo::lookupHost(name, m_batch, [this, name, batchId = m_batchId](const QHostInfo &info) {
            if (batchId != m_batchId)
                return;
            for (const QHostAddress &address : info.addresses()) {
                if (address.protocol() == QAbstractSocket::IPv4Protocol) {
                    m_addresses.insert(name, address.toString());
                    break;
                }
            }
            if (--m_pendingLookups == 0)
                launch();
        });
    }
}

void ExitPinger::launch() {
    QList<ServerInfo> servers = m_servers.values();
    for (ServerInfo &server : servers) {
        const QString address = m_addresses.value(server.host);
        if (!address.isEmpty())
            server.outbound = withAddress(server.outbound, address);
    }

    QElapsedTimer sinceCheck;
    sinceCheck.start();
    servers = usableServers(servers, sinceCheck);

    const QList<quint16> ports = freePorts(servers.size());
    if (servers.isEmpty() || ports.size() != servers.size() || !m_xray.start(makeConfig(servers, ports))) {
        fail();
        return;
    }
    for (qsizetype i = 0; i < servers.size(); ++i)
        m_ports.insert(servers.at(i).id, ports.at(i));
    m_sinceLaunch.start();
    m_state = State::Running;
    startNext();
}

void ExitPinger::fail() {
    const quint64 batchId = m_batchId;
    cancel();
    emit failed(batchId);
}

void ExitPinger::startNext() {
    for (qsizetype i = 0; i < m_queue.size() && m_active < PARALLEL_SERVERS;) {
        const QString serverId = m_queue.at(i);
        if (m_busyNames.contains(tlsName(m_servers.value(serverId)))) {
            ++i;
            continue;
        }
        m_queue.removeAt(i);
        if (m_ports.contains(serverId))
            probe(serverId);
        else // the VPN would not start with such a config either
            emit measured(m_batchId, serverId, NO_ANSWER);
    }
}

void ExitPinger::probe(const QString &serverId) {
    const QString name = tlsName(m_servers.value(serverId));
    m_busyNames.insert(name);
    ++m_active;

    new Probe(
            m_ports.value(serverId),
            [this, batchId = m_batchId]() {
                return batchId == m_batchId && m_xray.isRunning() && !m_sinceLaunch.hasExpired(LAUNCH_TIMEOUT_MS);
            },
            [this, serverId, name, batchId = m_batchId](Probe::Result result, double milliseconds) {
                if (batchId != m_batchId)
                    return;
                if (result == Probe::Result::XrayDown) {
                    qWarning() << "Xray for pings does not accept connections";
                    fail();
                    return;
                }
                m_busyNames.remove(name);
                --m_active;
                emit measured(batchId, serverId, milliseconds);
                startNext();
            },
            m_batch);
}
