#ifndef IOS_CONTROLLER_H
#define IOS_CONTROLLER_H

#include <QElapsedTimer>

#include <atomic>

#include "core/serverCheck.h"
#include "protocols/vpnprotocol.h"

#ifdef __OBJC__
    #import <Foundation/Foundation.h>
@class NETunnelProviderManager;
#endif

using namespace amnezia;

struct Action
{
    static const char *start;
    static const char *restart;
    static const char *stop;
    static const char *getTunnelId;
    static const char *getStatus;
    static const char *getServerCheck;
};

struct MessageKey
{
    static const char *action;
    static const char *tunnelId;
    static const char *config;
    static const char *errorCode;
    static const char *host;
    static const char *port;
    static const char *isOnDemand;
    static const char *SplitTunnelType;
    static const char *SplitTunnelSites;
};

class IosController : public QObject
{
    Q_OBJECT

public:
    static IosController *Instance();

    virtual ~IosController() override = default;

    bool initialize();
    bool connectVpn(amnezia::Proto proto, const QJsonObject &configuration);
    void disconnectVpn();
    // Whether the VPN has to come back by itself after it stopped without the user asking for it. With alwaysOn iOS brings
    // it back even if the app is closed, but then also after the user has turned it off in the iOS settings
    void setAutoReconnect(bool enabled, bool alwaysOn);

    void vpnStatusDidChange(void *pNotification);
    void vpnConfigurationDidChange(void *pNotification);

    void getBackendLogs(std::function<void(const QString &)> &&callback);
    void checkStatus();
    void askServerCheck();

    bool shareText(const QStringList &filesToSend);
    QString openFile();

    void requestInetAccess();
signals:
    void connectionStateChanged(Vpn::ConnectionState state);
    void bytesChanged(quint64 receivedBytes, quint64 sentBytes);
    void serverChecked(const QString &serverId, ServerCheck::State state);
    void importConfigFromOutside(const QString);
    void importBackupFromOutside(const QString);

    void finished();

protected slots:

private:
    explicit IosController();

    bool setupOpenVPN();
    bool setupCloak();
    bool setupWireGuard();
    bool setupAwg();
    bool setupXray();
    bool setupSSXray();

    bool startOpenVPN(const QString &config);
    bool startWireGuard(const QString &jsonConfig);
    bool startXray(const QString &jsonConfig);

    void startTunnel();
    bool isRestartedBySystem() const;
    void updateRestartBySystem();
    void turnOffRestartBySystem();
    void scheduleRestart();

private:
    void *m_iosControllerWrapper {};
#ifdef __OBJC__
    NETunnelProviderManager *m_currentTunnel {};
    void setCurrentTunnel(NETunnelProviderManager *manager);
    void saveRestartBySystem(bool enabled, std::function<void()> done = nullptr);
    NSString *m_serverAddress {};
    bool isOurManager(NETunnelProviderManager *manager);
    void sendVpnExtensionMessage(NSDictionary *message, std::function<void(NSDictionary *)> callback = nullptr);
#endif

    amnezia::Proto m_proto;
    QJsonObject m_rawConfig;
    QString m_tunnelId;
    uint64_t m_txBytes;
    uint64_t m_rxBytes;

    bool m_autoReconnect = false;
    bool m_alwaysOn = false;
    // asked for once per connection: saving may fail
    bool m_restartRequested = false;
    int m_restartAttempts = 0;
    // a start takes several steps, the user may turn the VPN off in between
    std::atomic<int> m_startId { 0 };
    QElapsedTimer m_connectedTimer;
};

#endif // IOS_CONTROLLER_H
