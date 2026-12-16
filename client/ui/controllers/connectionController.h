#ifndef CONNECTIONCONTROLLER_H
#define CONNECTIONCONTROLLER_H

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
    void connectionStateChanged();

    void connectionErrorOccurred(const QString &errorMessage);
    void connectionErrorOccurred(ErrorCode errorCode);
    void reconnectWithUpdatedContainer(const QString &message);

    void noInstalledContainers();

    void connectButtonClicked();
    void preparingConfig();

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

    // docs: design.md, section 7
    void requestConfig(const QString &regionId, quint64 attemptId);
    void requestInlineFallback(quint64 attemptId, const QString &regionId, const ConnectResult &baseResult);
    void connectFromCache(const QString &regionId, bool announce);
    bool connectNextCachedServer();
    void connectWithConfig(const QString &regionId, const QString &cacheUrl, const QString &connectUrl,
                           const QString &serverId, const std::optional<RoutingProfileRef> &routingProfileRef,
                           const std::optional<RoutingProfile> &appliedProfile, bool inlineFallback);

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
    // the config being connected, saved to ConfigCache once the VPN is up
    QString m_pendingRegionId;
    QString m_pendingUrl;
    QString m_pendingServerId;
    std::optional<RoutingProfileRef> m_pendingRoutingProfileRef;
    std::optional<RoutingProfile> m_pendingAppliedProfile;
    bool m_pendingInlineFallback = false;
    // saved servers of m_cachedRegionId still to try
    QString m_cachedRegionId;
    QList<ConfigCache::Server> m_cachedCandidates;
};

#endif // CONNECTIONCONTROLLER_H
