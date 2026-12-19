#ifndef EXITPINGER_H
#define EXITPINGER_H

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>

#include "core/localXray.h"
#include "core/serverList.h"

// Measures the delay through VPN servers, up to their exit and a site next to it, like "real delay" in v2rayNG.
// Unlike a TCP connection to the entry it shows the whole way of a cascade and notices servers
// that accept connections while the VPN protocol is blocked.
//
// One local Xray gets all the servers, each with its own local port that leads to the test site through that server only.
// The time of the first request includes all the handshakes, so requests that follow on the same connection are measured:
// one round trip each. Lives in its own thread: starting Xray blocks it for a while.
class ExitPinger : public QObject {
    Q_OBJECT

public:
    static constexpr double NO_ANSWER = -1;

    explicit ExitPinger(QObject *parent = nullptr) : QObject(parent) {}

public slots:
    // Replaces the running batch. Nothing is started until the first server is asked for; batchId is never 0
    void start(quint64 batchId, const QList<ServerInfo> &servers);
    void measure(quint64 batchId, const QString &serverId);
    void cancel();

signals:
    void measured(quint64 batchId, const QString &serverId, double milliseconds);
    // Xray does not work here, the batch is over
    void failed(quint64 batchId);

private:
    enum class State { Idle, Resolving, Running };

    void prepare();
    void launch();
    void fail();
    void startNext();
    void probe(const QString &serverId);

    quint64 m_batchId{};
    State m_state{State::Idle};
    // owns sockets and lookups of the batch
    QObject *m_batch{};

    QHash<QString, ServerInfo> m_servers;
    QHash<QString, QString> m_addresses; // host name -> address, where Xray can't resolve names itself
    int m_pendingLookups{};
    QHash<QString, quint16> m_ports; // only of servers Xray can work with
    LocalXray m_xray;
    QElapsedTimer m_sinceLaunch;

    QStringList m_queue;
    QSet<QString> m_busyNames;
    int m_active{};
};

#endif // EXITPINGER_H
