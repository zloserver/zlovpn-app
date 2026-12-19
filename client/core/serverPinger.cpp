#include "core/serverPinger.h"

#include <QElapsedTimer>
#include <QHostInfo>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <memory>

namespace {
    constexpr int PARALLEL_SERVERS = 16;
    constexpr int ATTEMPTS = 2;
    constexpr int TIMEOUT_MS = 3000;
}

void ServerPinger::start(quint64 batchId, const QList<ServerInfo> &servers) {
    cancel();
    m_batchId = batchId;
    m_batch = new QObject(this);
    for (const ServerInfo &server : servers)
        m_queue.enqueue(server);
    startNext();
}

void ServerPinger::cancel() {
    // callbacks of the old batch see another id and do nothing
    m_batchId = 0;
    m_queue.clear();
    m_active = 0;
    if (m_batch) {
        m_batch->deleteLater();
        m_batch = nullptr;
    }
}

void ServerPinger::startNext() {
    while (m_active < PARALLEL_SERVERS && !m_queue.isEmpty()) {
        ++m_active;
        resolve(m_queue.dequeue());
    }
    if (m_active == 0 && m_batchId != 0) {
        const quint64 batchId = m_batchId;
        cancel();
        emit finished(batchId);
    }
}

void ServerPinger::resolve(const ServerInfo &server) {
    const QHostAddress address(server.host);
    if (!address.isNull()) {
        connectOnce(server, address, ATTEMPTS, NO_ANSWER);
        return;
    }

    // the name is resolved beforehand, so that DNS is not counted as the server's delay
    QHostInfo::lookupHost(server.host, m_batch, [this, server, batchId = m_batchId](const QHostInfo &info) {
        if (batchId != m_batchId)
            return;
        const QList<QHostAddress> addresses = info.addresses();
        if (addresses.isEmpty()) {
            complete(server, NO_ANSWER);
            return;
        }
        const auto ipv4 = std::find_if(addresses.begin(), addresses.end(), [](const QHostAddress &candidate) {
            return candidate.protocol() == QAbstractSocket::IPv4Protocol;
        });
        connectOnce(server, ipv4 != addresses.end() ? *ipv4 : addresses.first(), ATTEMPTS, NO_ANSWER);
    });
}

void ServerPinger::connectOnce(const ServerInfo &server, const QHostAddress &address, int attemptsLeft, double best) {
    auto *socket = new QTcpSocket(m_batch);
    socket->setProxy(QNetworkProxy::NoProxy);
    auto *timeout = new QTimer(socket);
    timeout->setSingleShot(true);

    // the socket reports once: an error is delivered through the event loop and may meet the timeout there
    auto isReported = std::make_shared<bool>(false);
    auto onResult = [this, server, address, attemptsLeft, best, socket, timeout, isReported,
                     batchId = m_batchId](double milliseconds) {
        if (batchId != m_batchId || *isReported)
            return;
        *isReported = true;
        timeout->stop();
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();

        // a server that did not answer once is not asked again: it would only hold the queue
        if (milliseconds < 0) {
            complete(server, best);
            return;
        }
        const double newBest = best < 0 ? milliseconds : std::min(best, milliseconds);
        if (attemptsLeft > 1)
            connectOnce(server, address, attemptsLeft - 1, newBest);
        else
            complete(server, newBest);
    };

    QElapsedTimer elapsed;
    elapsed.start();
    connect(socket, &QTcpSocket::connected, this,
            [onResult, elapsed]() { onResult(static_cast<double>(elapsed.nsecsElapsed()) / 1e6); });
    // queued: connectToHost() may fail before it returns
    connect(socket, &QTcpSocket::errorOccurred, this, [onResult]() { onResult(NO_ANSWER); }, Qt::QueuedConnection);
    connect(timeout, &QTimer::timeout, this, [onResult]() { onResult(NO_ANSWER); });

    timeout->start(TIMEOUT_MS);
    socket->connectToHost(address, server.port);
}

void ServerPinger::complete(const ServerInfo &server, double milliseconds) {
    --m_active;
    emit measured(m_batchId, server.id, milliseconds);
    startNext();
}
