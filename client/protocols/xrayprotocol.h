#ifndef XRAYPROTOCOL_H
#define XRAYPROTOCOL_H

#include "openvpnprotocol.h"
#include "QProcess"
#include "containers/containers_defs.h"
#include "core/networkUtilities.h"
#include "core/xrayTrafficLog.h"

#include <QDir>
#include <QElapsedTimer>
#include <QTemporaryFile>
#include <QTimer>

class XrayProtocol : public VpnProtocol
{
public:
    XrayProtocol(const QJsonObject& configuration, QObject* parent = nullptr);
    virtual ~XrayProtocol() override;

    ErrorCode start() override;
    ErrorCode startTun2Sock();
    void stop() override;

    // Whether the "direct" outbound can get out: otherwise its traffic would loop in the TUN or be dropped by the kill
    // switch. With the kill switch on also prepares the Xray executable for it, so call before every connection that
    // has this outbound.
    static bool canSendDirect(bool killSwitch);

protected:
    void readXrayConfiguration(const QJsonObject &configuration);

protected:
    QJsonObject m_xrayConfig;

private:
    static QString tun2SocksExecPath();

    bool isKillSwitchEnabled() const;
    QList<QHostAddress> tunnelDns() const;
    static bool prepareXrayDirect();

    ErrorCode launchXray();
    void onXrayFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void stopXrayProcess();
    void restartXray();
    void scheduleXrayRestart();
    void launchTun2Socks();

    void checkNetwork();
    void moveToNetwork(const DefaultRoute &route);
private:
    int m_localPort;
    QString m_remoteHost;
    QString m_remoteAddress;
    int m_routeMode;
    QJsonObject m_configData;
    QString m_primaryDNS;
    QString m_secondaryDNS;
#ifndef Q_OS_IOS
    QProcess m_xrayProcess;
    QSharedPointer<IpcProcessTun2SocksReplica> m_t2sProcess;
#endif
    // Xray 26 takes a config only with a known extension, whatever -format says
    QTemporaryFile m_xrayCfgFile { QDir::temp().filePath(QStringLiteral("zlovpn-xray-XXXXXX.json")) };

    // the network the server route and the "direct" outbound are tied to
    DefaultRoute m_defaultRoute;
    DefaultRoute m_pendingRoute;
    bool m_networkLost = false;
    bool m_serverRouteSeen = false;
    QTimer m_networkTimer;

    // "direct" outbound is in use and the kill switch has to let it through
    bool m_xrayDirect = false;

    // whether split tunneling works, only with the logs on
    bool m_logTraffic = false;
    XrayTrafficLog m_trafficLog;
    QTimer m_trafficLogTimer;

    // The tunnel has been up. From now on a failed Xray or tun2socks is restarted, with the kill switch on all along
    bool m_established = false;
    bool m_tunnelUp = false;
    bool m_tun2SocksStarted = false;
    bool m_stopped = false;
    bool m_stoppingXray = false;
    int m_xrayRestarts = 0;
    QTimer m_xrayRestartTimer;
    QTimer m_tun2SocksRestartTimer;

    // for the log
    QElapsedTimer m_connectTimer;
    QElapsedTimer m_tun2SocksTimer;
};

#endif // XRAYPROTOCOL_H
