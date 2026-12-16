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
