#ifndef CONNECTIONCONTROLLER_H
#define CONNECTIONCONTROLLER_H

#include <QElapsedTimer>
#include <QTimer>

#include "protocols/vpnprotocol.h"
#include "ui/controllers/authController.h"
#include "ui/controllers/importController.h"
#include "ui/controllers/routingProfileController.h"
#include "ui/models/clientManagementModel.h"
#include "ui/models/containers_model.h"
#include "ui/models/regionsModel.h"
#include "ui/models/servers_model.h"
#include "vpnconnection.h"

class ConnectionController : public QObject {
    Q_OBJECT

public:
    Q_PROPERTY(bool isConnected READ isConnected NOTIFY connectionStateChanged)
    Q_PROPERTY(bool isConnectionInProgress READ isConnectionInProgress NOTIFY connectionStateChanged)
    Q_PROPERTY(QString connectionStateText READ connectionStateText NOTIFY connectionStateChanged)

    explicit ConnectionController(const QSharedPointer<ImportController> importController,
                                  const QSharedPointer<AuthController> authController,
                                  const QSharedPointer<RoutingProfileController> &routingProfileController,
                                  const QSharedPointer<RegionsModel> regionsModel,
                                  const QSharedPointer<ServersModel> &serversModel,
                                  const QSharedPointer<ContainersModel> &containersModel,
                                  const QSharedPointer<ClientManagementModel> &clientManagementModel,
                                  const QSharedPointer<VpnConnection> &vpnConnection,
                                  const std::shared_ptr<Settings> &settings, QObject *parent = nullptr);

    ~ConnectionController() = default;

    bool isConnected() const;
    bool isConnectionInProgress() const;
    // the VPN has stopped by itself and is being brought back: the user didn't ask for anything, so no error messages
    bool isAutoReconnecting() const;
    QString connectionStateText() const;

public slots:
    void toggleConnection();

    void openConnection();
    void closeConnection();
    void reconnect();

    ErrorCode getLastConnectionError();
    void onConnectionStateChanged(Vpn::ConnectionState state, bool getLastError = true);

    void onCurrentContainerUpdated();

    void onTranslationsUpdated();

    ErrorCode updateProtocolConfig(const DockerContainer container, const ServerCredentials &credentials,
                                   QJsonObject &containerConfig,
                                   QSharedPointer<ServerController> serverController = nullptr);

signals:
    void connectToVpn(int serverIndex, const ServerCredentials &credentials, DockerContainer container,
                      const QJsonObject &vpnConfiguration);
    void disconnectFromVpn();
    // the VPN is off and nobody is going to bring it back
    void connectionAbandoned();
    void connectionStateChanged();

    void connectionErrorOccurred(const QString &errorMessage);
    void connectionErrorOccurred(ErrorCode errorCode);
    void reconnectWithUpdatedContainer(const QString &message);

    void noInstalledContainers();

    void connectButtonClicked();

    void updateApiConfigFromGateway();
    void updateApiConfigFromTelegram();
    void configFromApiUpdated();

    void splitTunnelingFailed();

    // something the user should know that is not an error, e.g. connecting with saved settings
    void connectionNoticeOccurred(const QString &message);

private:
    Vpn::ConnectionState getCurrentConnectionState();
    bool isProtocolConfigExists(const QJsonObject &containerConfig, const DockerContainer container);

    void continueConnection();

    void startConnection();
    void onServerChecked(const QString &serverId, ServerCheck::State state);
    void rememberConnectedServer();
    QString connectedStateText() const;

    bool isUnexpectedStop(Vpn::ConnectionState state) const;
    void scheduleAutoReconnect();
    void autoReconnect();
    void stopAutoReconnect();

    // docs: design.md, section 7
    void requestConfig(const QString &regionId, quint64 attemptId);
    void requestInlineFallback(quint64 attemptId, const QString &regionId, const ConnectResult &baseResult);
    void connectFromCache(const QString &regionId, bool announce);
    bool connectNextCachedServer();
    void connectWithConfig(const QString &regionId, const QString &cacheUrl, const QString &connectUrl,
                           const QString &serverId, const std::optional<RoutingProfileRef> &routingProfileRef,
                           const std::optional<RoutingProfile> &appliedProfile, bool inlineFallback);
    void clearPendingConfig();

    QSharedPointer<ImportController> m_importController;
    QSharedPointer<AuthController> m_authController;
    QSharedPointer<RoutingProfileController> m_routingProfileController;
    QSharedPointer<RegionsModel> m_regionsModel;

    QSharedPointer<ServersModel> m_serversModel;
    QSharedPointer<ContainersModel> m_containersModel;
    QSharedPointer<ClientManagementModel> m_clientManagementModel;

    QSharedPointer<VpnConnection> m_vpnConnection;

    std::shared_ptr<Settings> m_settings;

    bool m_isFirstStart = true;
    bool m_isConnected = false;
    bool m_isConnectionInProgress = false;
    QString m_connectionStateText = tr("Connect");

    Vpn::ConnectionState m_state;

    static constexpr int MAX_API_ATTEMPTS = 3;
    int m_apiAttempts = 0;
    quint64 m_connectionAttemptId = 0;
    bool m_reconnectPending = false;
    // the config being connected, becomes m_activeConfig once the VPN is up
    QString m_pendingRegionId;
    QString m_pendingUrl;
    QString m_pendingServerId;
    std::optional<RoutingProfileRef> m_pendingRoutingProfileRef;
    std::optional<RoutingProfile> m_pendingAppliedProfile;
    bool m_pendingInlineFallback = false;
    // saved servers of m_cachedRegionId still to try
    QString m_cachedRegionId;
    QList<ConfigCache::Server> m_cachedCandidates;

    // Connected to by this run of the app. On desktop also used to bring the VPN back. On mobile platforms the system or the
    // VPN service does that, with the app closed too
    struct ActiveConfig {
        QString regionId;
        QString cacheUrl;
        QString connectUrl;
        QString serverId;
        std::optional<RoutingProfileRef> routingProfileRef;
        std::optional<RoutingProfile> appliedProfile;
        bool inlineFallback = false;
        // the tunnel checks whether the server answers, and the config is saved to ConfigCache only after that
        bool isServerChecked = false;
    };
    QString m_pendingConnectUrl;
    bool m_isPendingServerChecked = false;
    // the config of the current connection, set while the user wants the VPN to be on
    std::optional<ActiveConfig> m_activeConfig;
    bool m_isAutoReconnecting = false;
    int m_autoReconnectAttempts = 0;
    QTimer m_autoReconnectTimer;
    QTimer m_connectingTimer;
    QElapsedTimer m_connectedTimer;

    ServerCheck::State m_serverCheck = ServerCheck::State::Unknown;
    // from "connected" to the first result of the check
    QTimer m_serverCheckTimer;
};

#endif // CONNECTIONCONTROLLER_H
