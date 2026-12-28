#ifndef SERVERPINGCONTROLLER_H
#define SERVERPINGCONTROLLER_H

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QSharedPointer>
#include <QThread>
#include <QVariantMap>

#include "core/exitPinger.h"
#include "core/serverPinger.h"
#include "ui/controllers/authController.h"

// Delays of the VPN servers for the region list: through the server, up to its exit. A TCP connection to the entry
// goes first, it is cheap and rules out dead servers; its time is shown only when Xray can't be used.
//
// With a VPN on, its tunnel answers TCP connections itself and every server looks to be under a millisecond away,
// so nothing is measured then: the last known values stay, and the server can't be changed at that moment anyway.
class ServerPingController : public QObject {
    Q_OBJECT

    // The server list is on the screen: fresh delays are needed now and after changes
    Q_PROPERTY(bool isWatched READ isWatched WRITE setWatched NOTIFY stateChanged)
    // server id -> milliseconds, negative when the server did not answer; no key when it was not measured
    Q_PROPERTY(QVariantMap pings READ pings NOTIFY pingsChanged)
    // region id -> the best delay among its servers, same rules
    Q_PROPERTY(QVariantMap regionPings READ regionPings NOTIFY pingsChanged)
    Q_PROPERTY(bool isMeasuring READ isMeasuring NOTIFY stateChanged)
    Q_PROPERTY(bool canMeasure READ canMeasure NOTIFY stateChanged)
    // the last results came from the tunnel of another VPN app and were dropped
    Q_PROPERTY(bool isBehindOtherVpn READ isBehindOtherVpn NOTIFY stateChanged)

public:
    explicit ServerPingController(const QSharedPointer<AuthController> &authController, QObject *parent = nullptr);
    ~ServerPingController() override;

    bool isWatched() const { return m_isWatched; }
    void setWatched(bool isWatched);

    QVariantMap pings() const { return m_pings; }
    QVariantMap regionPings() const { return m_regionPings; }
    bool isMeasuring() const { return m_batchId != 0; }
    bool canMeasure() const {
        return !m_isVpnActive && (!m_servers.isEmpty() || m_authController->isServerListMissing());
    }
    bool isBehindOtherVpn() const { return m_isBehindOtherVpn; }

public slots:
    void refresh();

    void onVpnActiveChanged(bool isVpnActive);

signals:
    void pingsChanged();
    void stateChanged();

    void startRequested(quint64 batchId, const QList<ServerInfo> &servers);
    void exitStartRequested(quint64 batchId, const QList<ServerInfo> &servers);
    void exitRequested(quint64 batchId, const QString &serverId);
    void exitStopRequested();
    void cancelRequested();

private:
    void onServersUpdated();
    void onEntryMeasured(quint64 batchId, const QString &serverId, double milliseconds);
    void onEntriesFinished(quint64 batchId);
    void onExitMeasured(quint64 batchId, const QString &serverId, double milliseconds);
    void onExitFailed(quint64 batchId);

    void refreshIfStale();
    void cancel();
    void measureExit(const QString &serverId);
    void finishIfDone();
    void setPing(const QString &serverId, double milliseconds);
    void updateRegionPings();

    QSharedPointer<AuthController> m_authController;

    QThread m_entryThread;
    QThread m_exitThread;
    ServerPinger *m_entryPinger{};
    ExitPinger *m_exitPinger{};

    QList<ServerInfo> m_servers;
    QVariantMap m_pings;
    QVariantMap m_regionPings;

    quint64 m_batchId{}; // 0 when nothing is being measured
    quint64 m_lastBatchId{};
    QHash<QString, double> m_entryResults;
    bool m_areEntriesFinished{};
    QSet<QString> m_pendingExits;
    int m_exitsAnswered{};
    bool m_isExitUnavailable{}; // in this batch
    QDateTime m_measuredAt;

    bool m_isWatched{};
    bool m_isVpnActive{};
    bool m_isBehindOtherVpn{};
};

#endif // SERVERPINGCONTROLLER_H
