#include "ui/controllers/serverPingController.h"

#include <QDebug>

#include <algorithm>

namespace {
    // every measurement is a handshake with each server, so not too often; the button works at any time
    constexpr int FRESH_FOR_SECONDS = 180;
    // Answers this fast are trusted only once the whole batch confirms that they did not come from a local tunnel
    constexpr double SUSPICIOUS_MS = 5;
    constexpr int MIN_SERVERS_TO_JUDGE = 3;

    // A tunnel of a VPN app accepts every connection at once, blocked and dead servers included.
    // Without one some servers are always far away or silent, so "almost all answered, and almost all at once"
    // does not happen. "Almost" leaves room for names that can't be resolved and for a slow first answer.
    bool isAnsweredByTunnel(const QHash<QString, double> &results) {
        QList<double> answers;
        for (double milliseconds : results) {
            if (milliseconds >= 0)
                answers.append(milliseconds);
        }
        if (answers.size() < MIN_SERVERS_TO_JUDGE || answers.size() * 4 < results.size() * 3)
            return false;
        const auto fast = std::count_if(answers.cbegin(), answers.cend(),
                                        [](double milliseconds) { return milliseconds < SUSPICIOUS_MS; });
        return fast * 10 >= answers.size() * 9;
    }
}

ServerPingController::ServerPingController(const QSharedPointer<AuthController> &authController, QObject *parent) :
    QObject(parent), m_authController(authController) {
    m_entryPinger = new ServerPinger;
    m_entryPinger->moveToThread(&m_entryThread);
    connect(&m_entryThread, &QThread::finished, m_entryPinger, &QObject::deleteLater);
    connect(this, &ServerPingController::startRequested, m_entryPinger, &ServerPinger::start);
    connect(this, &ServerPingController::cancelRequested, m_entryPinger, &ServerPinger::cancel);
    connect(m_entryPinger, &ServerPinger::measured, this, &ServerPingController::onEntryMeasured);
    connect(m_entryPinger, &ServerPinger::finished, this, &ServerPingController::onEntriesFinished);

    m_exitPinger = new ExitPinger;
    m_exitPinger->moveToThread(&m_exitThread);
    connect(&m_exitThread, &QThread::finished, m_exitPinger, &QObject::deleteLater);
    connect(this, &ServerPingController::exitStartRequested, m_exitPinger, &ExitPinger::start);
    connect(this, &ServerPingController::exitRequested, m_exitPinger, &ExitPinger::measure);
    connect(this, &ServerPingController::exitStopRequested, m_exitPinger, &ExitPinger::cancel);
    connect(m_exitPinger, &ExitPinger::measured, this, &ServerPingController::onExitMeasured);
    connect(m_exitPinger, &ExitPinger::failed, this, &ServerPingController::onExitFailed);
    m_entryThread.start();
    m_exitThread.start();

    connect(m_authController.get(), &AuthController::serversUpdated, this, &ServerPingController::onServersUpdated);
    onServersUpdated();
}

ServerPingController::~ServerPingController() {
    for (QThread *thread : {&m_entryThread, &m_exitThread})
        thread->quit();
    for (QThread *thread : {&m_entryThread, &m_exitThread})
        thread->wait(3000);
}

void ServerPingController::setWatched(bool isWatched) {
    if (m_isWatched == isWatched)
        return;
    m_isWatched = isWatched;
    if (m_isWatched)
        qInfo() << "Server list opened:" << m_servers.size() << "servers, VPN active:" << m_isVpnActive;
    emit stateChanged();
    if (m_isWatched && m_authController->isServerListMissing())
        m_authController->loadMissingServerList();
    refreshIfStale();
}

void ServerPingController::onVpnActiveChanged(bool isVpnActive) {
    if (m_isVpnActive == isVpnActive)
        return;
    m_isVpnActive = isVpnActive;
    if (m_isVpnActive)
        cancel();
    emit stateChanged();
    refreshIfStale();
}

void ServerPingController::onServersUpdated() {
    const QList<ServerInfo> servers = m_authController->getServers();
    if (servers == m_servers)
        return;
    cancel();

    // a server that moved to another address has to be measured again
    for (const ServerInfo &old : std::as_const(m_servers)) {
        const bool isKept = std::any_of(servers.begin(), servers.end(), [&old](const ServerInfo &server) {
            return server.id == old.id && server.host == old.host && server.port == old.port;
        });
        if (!isKept)
            m_pings.remove(old.id);
    }
    m_servers = servers;
    updateRegionPings();
    emit stateChanged();
    refreshIfStale();
}

void ServerPingController::refreshIfStale() {
    if (!m_isWatched || isMeasuring())
        return;

    const bool isEverythingKnown = std::all_of(m_servers.begin(), m_servers.end(), [this](const ServerInfo &server) {
        return server.port == 0 || m_pings.contains(server.id);
    });
    const bool isFresh =
            m_measuredAt.isValid() && m_measuredAt.secsTo(QDateTime::currentDateTimeUtc()) < FRESH_FOR_SECONDS;
    if (!isFresh || (!isEverythingKnown && !m_isBehindOtherVpn))
        refresh();
}

void ServerPingController::refresh() {
    if (!canMeasure() || isMeasuring())
        return;
    if (m_servers.isEmpty()) {
        // measured once the list arrives, see onServersUpdated()
        m_authController->loadMissingServerList();
        return;
    }

    QList<ServerInfo> targets;
    for (const ServerInfo &server : std::as_const(m_servers)) {
        if (server.port != 0)
            targets.append(server);
    }
    if (targets.isEmpty())
        return;

    m_batchId = ++m_lastBatchId;
    m_entryResults.clear();
    m_areEntriesFinished = false;
    m_pendingExits.clear();
    m_exitsAnswered = 0;
    m_isExitUnavailable = false;
    emit stateChanged();
    emit exitStartRequested(m_batchId, targets);
    emit startRequested(m_batchId, targets);
}

void ServerPingController::cancel() {
    if (!isMeasuring())
        return;
    m_batchId = 0;
    qInfo() << "Server pings cancelled";
    emit cancelRequested();
    emit exitStopRequested();
    emit stateChanged();
}

void ServerPingController::onEntryMeasured(quint64 batchId, const QString &serverId, double milliseconds) {
    if (batchId != m_batchId)
        return;
    m_entryResults.insert(serverId, milliseconds);
    if (milliseconds < 0)
        setPing(serverId, milliseconds);
    else if (milliseconds >= SUSPICIOUS_MS)
        measureExit(serverId);
}

void ServerPingController::onEntriesFinished(quint64 batchId) {
    if (batchId != m_batchId)
        return;
    m_areEntriesFinished = true;

    m_isBehindOtherVpn = isAnsweredByTunnel(m_entryResults);
    if (m_isBehindOtherVpn) {
        qInfo() << "Server pings dropped: all" << m_entryResults.size() << "servers answered at once, another VPN is on";
        m_pings.clear();
        m_pendingExits.clear();
    } else {
        for (auto it = m_entryResults.cbegin(); it != m_entryResults.cend(); ++it) {
            if (it.value() >= 0 && it.value() < SUSPICIOUS_MS)
                measureExit(it.key());
        }
    }
    finishIfDone();
}

void ServerPingController::measureExit(const QString &serverId) {
    if (m_isExitUnavailable) {
        setPing(serverId, m_entryResults.value(serverId));
        return;
    }
    m_pendingExits.insert(serverId);
    emit exitRequested(m_batchId, serverId);
}

void ServerPingController::onExitMeasured(quint64 batchId, const QString &serverId, double milliseconds) {
    if (batchId != m_batchId || !m_pendingExits.remove(serverId))
        return;
    if (milliseconds >= 0)
        ++m_exitsAnswered;
    setPing(serverId, milliseconds);
    finishIfDone();
}

void ServerPingController::onExitFailed(quint64 batchId) {
    if (batchId != m_batchId)
        return;
    qWarning() << "Delays through the servers can't be measured, showing the delays to their entries";
    m_isExitUnavailable = true;
    m_pendingExits.clear();
    for (auto it = m_entryResults.cbegin(); it != m_entryResults.cend(); ++it) {
        if (m_areEntriesFinished || it.value() >= SUSPICIOUS_MS)
            setPing(it.key(), it.value());
    }
    finishIfDone();
}

void ServerPingController::finishIfDone() {
    if (!m_areEntriesFinished || !m_pendingExits.isEmpty())
        return;

    if (!m_isBehindOtherVpn) {
        const auto entriesAnswered = std::count_if(m_entryResults.cbegin(), m_entryResults.cend(),
                                                   [](double milliseconds) { return milliseconds >= 0; });
        qInfo() << "Server pings measured:" << m_entryResults.size() << "servers," << entriesAnswered
                << "entries answered," << m_exitsAnswered << "exits answered";
    }
    m_batchId = 0;
    m_measuredAt = QDateTime::currentDateTimeUtc();
    updateRegionPings();
    emit exitStopRequested();
    emit stateChanged();
}

void ServerPingController::setPing(const QString &serverId, double milliseconds) {
    m_pings.insert(serverId, milliseconds < 0 ? -1 : std::max(1, qRound(milliseconds)));
    updateRegionPings();
}

void ServerPingController::updateRegionPings() {
    m_regionPings.clear();
    QHash<QString, bool> hasUnknown;
    for (const ServerInfo &server : std::as_const(m_servers)) {
        const auto ping = m_pings.constFind(server.id);
        if (ping == m_pings.constEnd()) {
            hasUnknown[server.regionId] = true;
            continue;
        }
        const int value = ping->toInt();
        const auto best = m_regionPings.constFind(server.regionId);
        if (best == m_regionPings.constEnd() || (value >= 0 && (best->toInt() < 0 || value < best->toInt())))
            m_regionPings.insert(server.regionId, value);
    }
    // "no answer" for a region only when every server of it was asked
    for (auto it = hasUnknown.cbegin(); it != hasUnknown.cend(); ++it) {
        if (m_regionPings.value(it.key(), 0).toInt() < 0)
            m_regionPings.remove(it.key());
    }
    emit pingsChanged();
}
