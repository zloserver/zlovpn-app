#ifndef SERVERPINGER_H
#define SERVERPINGER_H

#include <QHostAddress>
#include <QObject>
#include <QQueue>

#include "core/serverList.h"

// Measures the time of a TCP connection to VPN servers, like "tcping" in v2rayNG: one round trip to the address the
// client connects to. ICMP is not used: it needs extra rights on some platforms and is often filtered.
// Lives in its own thread, a busy UI would add to the measured time.
class ServerPinger : public QObject {
    Q_OBJECT

public:
    static constexpr double NO_ANSWER = -1;

    explicit ServerPinger(QObject *parent = nullptr) : QObject(parent) {}

public slots:
    // Replaces the running batch; batchId is never 0
    void start(quint64 batchId, const QList<ServerInfo> &servers);
    void cancel();

signals:
    void measured(quint64 batchId, const QString &serverId, double milliseconds);
    void finished(quint64 batchId);

private:
    void startNext();
    void resolve(const ServerInfo &server);
    void connectOnce(const ServerInfo &server, const QHostAddress &address, int attemptsLeft, double best);
    void complete(const ServerInfo &server, double milliseconds);

    quint64 m_batchId{};
    QQueue<ServerInfo> m_queue;
    int m_active{};
    // owns sockets of the batch
    QObject *m_batch{};
};

#endif // SERVERPINGER_H
