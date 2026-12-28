#ifndef ROUTINGPROFILE_H
#define ROUTINGPROFILE_H

#include <QJsonArray>
#include <QJsonObject>
#include <QMetaType>
#include <QString>
#include <QStringList>

struct RoutingProfileRef {
    QString id;
    QString name;
    int version{0};
    bool defaultEnabled{true};

    bool isValid() const { return !id.isEmpty() && version > 0; }
    QString etag() const { return QStringLiteral("W/\"%1-%2\"").arg(id).arg(version); }

    QJsonObject toJson() const;
    static RoutingProfileRef fromJson(const QJsonObject &obj);

    bool operator==(const RoutingProfileRef &other) const {
        return id == other.id && name == other.name && version == other.version &&
               defaultEnabled == other.defaultEnabled;
    }
    bool operator!=(const RoutingProfileRef &other) const { return !(*this == other); }
};

struct RoutingProfile {
    QString id;
    QString name;
    int version{0};
    bool defaultEnabled{true};
    QStringList domains;
    QStringList ips;
    QString domainStrategy{QStringLiteral("AsIs")};

    bool isValid() const { return !id.isEmpty() && version > 0 && (!domains.isEmpty() || !ips.isEmpty()); }
    int totalRulesCount() const { return domains.size() + ips.size(); }
    RoutingProfileRef ref() const { return RoutingProfileRef{id, name, version, defaultEnabled}; }

    QJsonObject toJson() const;
    static RoutingProfile fromJson(const QJsonObject &obj);

    bool operator==(const RoutingProfile &other) const {
        return id == other.id && name == other.name && version == other.version &&
               defaultEnabled == other.defaultEnabled && domains == other.domains && ips == other.ips &&
               domainStrategy == other.domainStrategy;
    }
    bool operator!=(const RoutingProfile &other) const { return !(*this == other); }
};

namespace XrayRouting {

    // Provider Xray "direct" exclusions work only where Xray's own sockets go around the TUN: VpnService.protect on
    // Android, NEPacketTunnelProvider on iOS, bindDirectOutbound() and an exception in the Kill Switch on macOS and
    // Windows. Nothing of that is done on Linux.
    bool isPlatformSupported();

    // Returns a copy of xrayConfig with provider direct routing stripped (routing, direct/freedom outbound,
    // and inbound sniffing added for routing). Safe on configs that do not contain provider routing.
    QJsonObject stripProviderRouting(QJsonObject xrayConfig);

    // Returns a copy of xrayConfig with the provider routing profile applied (never mutates the caller's saved config).
    QJsonObject applyProviderRouting(QJsonObject xrayConfig, const RoutingProfile &profile);

    // The user's split tunneling list as Xray rules: a domain with its subdomains, an IPv4 address or network
    struct UserSites {
        QStringList domains;
        QStringList ips;

        bool isEmpty() const { return domains.isEmpty() && ips.isEmpty(); }
    };

    // Entries Xray can't match are skipped: one bad rule, and it doesn't start at all
    UserSites parseUserSites(const QStringList &entries);

    // Whether the list can be applied by Xray. False on Linux (see isPlatformSupported) and for imported configs with
    // routing of their own: there the list is turned into routes to the IPs of the sites, like for other protocols.
    bool canApplyUserRouting(const QJsonObject &xrayConfig);

    // "All except": the sites go around the tunnel, together with the provider exclusions if they are there
    QJsonObject applyUserExclusions(QJsonObject xrayConfig, const UserSites &sites);

    // "Only listed": the sites and DNS go through the tunnel, the rest goes directly, without the provider exclusions
    QJsonObject applyOnlyUserSites(QJsonObject xrayConfig, const UserSites &sites, const QStringList &dnsServers);

    // The check of the server (core/serverCheck.h) has to go through it whatever the other rules say, or an exclusion
    // that matches the test sites would make a dead server look alive. Call after all the other rules are added.
    QJsonObject routeServerCheck(QJsonObject xrayConfig);

    // Is there a "direct" freedom outbound: its traffic leaves the tunnel
    bool hasDirectOutbound(const QJsonObject &xrayConfig);

    // Desktop: ties the "direct" outbound to the physical network, or its connections would return to the TUN and loop.
    // Both are needed: Xray 24.11.5 applies sockopt.interface only to TCP, and on macOS silently skips it when the
    // interface is gone. The source address covers UDP (QUIC), and a stale one gives an error instead of a loop.
    QJsonObject bindDirectOutbound(QJsonObject xrayConfig, const QString &interfaceName, const QString &localAddress);

    // Human-readable formatting for displaying provider rules in the UI and matching search queries.
    struct FormattedRule {
        QString label;
        QString subtitle;
        QString raw;
        QString searchText;
    };

    FormattedRule formatDomainRule(const QString &rawRule);
    FormattedRule formatIpRule(const QString &rawRule);

} // namespace XrayRouting

Q_DECLARE_METATYPE(RoutingProfileRef)
Q_DECLARE_METATYPE(RoutingProfile)

#endif // ROUTINGPROFILE_H
