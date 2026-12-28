#ifndef NETWORKUTILITIES_H
#define NETWORKUTILITIES_H

#include <QRegularExpression>
#include <QRegExp>
#include <QString>
#include <QHostAddress>


// The IPv4 default route of the machine, i.e. the physical network under the tunnel
struct DefaultRoute
{
    QString gateway;
    QString interfaceName; // as the OS and Xray call it: "en0", on Windows the connection name ("Ethernet")
    QString localAddress;

    bool isValid() const { return !gateway.isEmpty() && !interfaceName.isEmpty() && !localAddress.isEmpty(); }
    bool operator==(const DefaultRoute &other) const
    {
        return gateway == other.gateway && interfaceName == other.interfaceName && localAddress == other.localAddress;
    }
    bool operator!=(const DefaultRoute &other) const { return !(*this == other); }
};

class NetworkUtilities : public QObject
{
    Q_OBJECT
public:
    static QString getIPAddress(const QString &host);
    static QString getStringBetween(const QString &s, const QString &a, const QString &b);
    static bool checkIPv4Format(const QString &ip);
    static bool checkIpSubnetFormat(const QString &ip);
    static QString getGatewayAndIface();
    // Returns the Interface Index that could Route to dst
    static int AdapterIndexTo(const QHostAddress& dst);
    // The routes that send all the IPv4 traffic to a tunnel and leave the default route of the system as it is.
    static const QStringList &allTrafficRoutes();
    // Invalid when there is no network. The routes of our tunnels (allTrafficRoutes) don't count, so it also
    // works while connected. macOS and Windows only.
    static DefaultRoute getDefaultRoute();
    // Is there a route to this very address via the gateway. macOS and Windows only.
    static bool hasHostRoute(const QString &address, const QString &gateway);
    // Can the address of the tunnel be used, i.e. can routes go through it. Not the same as being set: Windows first
    // checks that nobody else has it, that takes about three seconds. If not, tells why. Windows only.
    static bool isTunnelAddressReady(const QString &interfaceName, const QString &address, QString &reason);

    static QRegularExpression ipAddressRegExp();
    static QRegularExpression ipAddressPortRegExp();
    static QRegExp ipAddressWithSubnetRegExp();
    static QRegExp ipNetwork24RegExp();
    static QRegExp ipPortRegExp();
    static QRegExp domainRegExp();

    static QString netMaskFromIpWithSubnet(const QString ip);
    static QString ipAddressFromIpWithSubnet(const QString ip);

    static QStringList summarizeRoutes(const QStringList &ips, const QString cidr);

};

#endif // NETWORKUTILITIES_H
