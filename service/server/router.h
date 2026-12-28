#ifndef ROUTER_H
#define ROUTER_H

#include <QDebug>
#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QTimer>

/**
 * @brief The Router class - General class for handling ip routing
 */
class Router : public QObject {
    Q_OBJECT
public:
    static int routeAddList(const QString &gw, const QStringList &ips, bool autoDetectGateway);
    static bool clearSavedRoutes();
    // At the start of the service: what the previous one may have left if it has crashed. Only Windows needs this
    static void cleanUpAfterCrash();
    static int routeDeleteList(const QString &gw, const QStringList &ips);
    static void flushDns();
    static void resetIpStack();
    static bool createTun(const QString &dev, const QString &subnet);
    static bool deleteTun(const QString &dev);
    static void StartRoutingIpv6();
    static void StopRoutingIpv6();
    static bool updateResolvers(const QString &ifname, const QList<QHostAddress> &resolvers);
    // "Exclude local networks": SplitTunnelPolicy::localDomains() are resolved by the local DNS servers of the main
    // interface instead of the tunnel DNS. Returns the servers in use, none when there is no rule (macOS, Windows)
    static QList<QHostAddress> setLocalDomainsResolver(bool enabled);
};

#endif // ROUTER_H
