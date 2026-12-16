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

    // Provider Xray "direct" exclusions are supported only where Xray sockets bypass the TUN automatically
    // (VpnService.protect on Android, NEPacketTunnelProvider on iOS). Desktop XrayProtocol routes 0.0.0.0/1 +
    // 128.0.0.0/1 into TUN without binding freedom sockets to the physical interface and conflicts with Kill Switch.
    bool isPlatformSupported();

    // Returns a copy of xrayConfig with provider direct routing stripped (routing, direct/freedom outbound,
    // and inbound sniffing added for routing). Safe on configs that do not contain provider routing.
    QJsonObject stripProviderRouting(QJsonObject xrayConfig);

    // Returns a copy of xrayConfig with the provider routing profile applied (never mutates the caller's saved config).
    QJsonObject applyProviderRouting(QJsonObject xrayConfig, const RoutingProfile &profile);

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
