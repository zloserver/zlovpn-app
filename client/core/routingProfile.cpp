#include "routingProfile.h"

#include <QCoreApplication>
#include <QRegularExpression>
#include <QUrl>

#include <algorithm>

namespace {
    QStringList parseStringList(const QJsonArray &arr) {
        QStringList result;
        result.reserve(arr.size());
        for (const QJsonValue &val : arr) {
            const QString s = val.toString().trimmed();
            if (!s.isEmpty())
                result.append(s);
        }
        return result;
    }

    QString decodeAceDomain(const QString &domain) {
        if (!domain.contains(QStringLiteral("xn--"), Qt::CaseInsensitive))
            return domain;
        const QString decoded = QUrl::fromAce(domain.toUtf8());
        return decoded.isEmpty() ? domain : decoded;
    }

    bool isDirectOutbound(const QJsonObject &outbound) {
        return outbound.value(QStringLiteral("tag")).toString() == QStringLiteral("direct") &&
               outbound.value(QStringLiteral("protocol")).toString() == QStringLiteral("freedom");
    }

    bool isProviderDirectRouting(const QJsonObject &routing) {
        const QJsonArray rules = routing.value(QStringLiteral("rules")).toArray();
        if (rules.isEmpty())
            return true;
        for (const QJsonValue &val : rules) {
            const QJsonObject rule = val.toObject();
            if (rule.value(QStringLiteral("outboundTag")).toString() != QStringLiteral("direct"))
                return false;
        }
        return true;
    }
} // namespace

QJsonObject RoutingProfileRef::toJson() const {
    return QJsonObject{
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("version"), version},
        {QStringLiteral("defaultEnabled"), defaultEnabled},
    };
}

RoutingProfileRef RoutingProfileRef::fromJson(const QJsonObject &obj) {
    RoutingProfileRef ref;
    ref.id = obj.value(QStringLiteral("id")).toString().trimmed();
    ref.name = obj.value(QStringLiteral("name")).toString().trimmed();
    ref.version = obj.value(QStringLiteral("version")).toInt(0);
    ref.defaultEnabled = obj.value(QStringLiteral("defaultEnabled")).toBool(true);
    return ref;
}

QJsonObject RoutingProfile::toJson() const {
    return QJsonObject{
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("version"), version},
        {QStringLiteral("defaultEnabled"), defaultEnabled},
        {QStringLiteral("domains"), QJsonArray::fromStringList(domains)},
        {QStringLiteral("ips"), QJsonArray::fromStringList(ips)},
        {QStringLiteral("domainStrategy"), domainStrategy.isEmpty() ? QStringLiteral("AsIs") : domainStrategy},
    };
}

RoutingProfile RoutingProfile::fromJson(const QJsonObject &obj) {
    RoutingProfile profile;
    profile.id = obj.value(QStringLiteral("id")).toString().trimmed();
    profile.name = obj.value(QStringLiteral("name")).toString().trimmed();
    profile.version = obj.value(QStringLiteral("version")).toInt(0);
    profile.defaultEnabled = obj.value(QStringLiteral("defaultEnabled")).toBool(true);
    profile.domains = parseStringList(obj.value(QStringLiteral("domains")).toArray());
    profile.ips = parseStringList(obj.value(QStringLiteral("ips")).toArray());
    const QString strategy = obj.value(QStringLiteral("domainStrategy")).toString().trimmed();
    profile.domainStrategy =
            (strategy == QStringLiteral("IPIfNonMatch") || strategy == QStringLiteral("AsIs")) ? strategy : QStringLiteral("AsIs");
    return profile;
}

namespace XrayRouting {

bool isPlatformSupported() {
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS) || defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    return true;
#else
    return false;
#endif
}

QJsonObject stripProviderRouting(QJsonObject xrayConfig) {
    if (xrayConfig.isEmpty())
        return xrayConfig;

    const QJsonValue routingVal = xrayConfig.value(QStringLiteral("routing"));
    const bool hadProviderRouting = routingVal.isObject() && isProviderDirectRouting(routingVal.toObject());
    if (hadProviderRouting) {
        xrayConfig.remove(QStringLiteral("routing"));
    }

    QJsonArray outbounds = xrayConfig.value(QStringLiteral("outbounds")).toArray();
    if (!outbounds.isEmpty()) {
        QJsonArray cleanedOutbounds;
        bool removedDirect = false;
        for (const QJsonValue &val : outbounds) {
            if (isDirectOutbound(val.toObject())) {
                removedDirect = true;
                continue;
            }
            cleanedOutbounds.append(val);
        }
        if (removedDirect && !cleanedOutbounds.isEmpty()) {
            xrayConfig.insert(QStringLiteral("outbounds"), cleanedOutbounds);
        }
    }

    if (hadProviderRouting) {
        QJsonArray inbounds = xrayConfig.value(QStringLiteral("inbounds")).toArray();
        if (!inbounds.isEmpty()) {
            QJsonObject firstInbound = inbounds.at(0).toObject();
            if (firstInbound.contains(QStringLiteral("sniffing"))) {
                firstInbound.remove(QStringLiteral("sniffing"));
                inbounds.replace(0, firstInbound);
                xrayConfig.insert(QStringLiteral("inbounds"), inbounds);
            }
        }
    }

    return xrayConfig;
}

QJsonObject applyProviderRouting(QJsonObject xrayConfig, const RoutingProfile &profile) {
    xrayConfig = stripProviderRouting(std::move(xrayConfig));
    if (xrayConfig.isEmpty() || !profile.isValid())
        return xrayConfig;

    QJsonArray outbounds = xrayConfig.value(QStringLiteral("outbounds")).toArray();
    if (outbounds.isEmpty())
        return xrayConfig;

    QJsonObject proxyOutbound = outbounds.at(0).toObject();
    proxyOutbound.insert(QStringLiteral("tag"), QStringLiteral("proxy"));
    outbounds.replace(0, proxyOutbound);
    outbounds.append(QJsonObject{
        {QStringLiteral("tag"), QStringLiteral("direct")},
        {QStringLiteral("protocol"), QStringLiteral("freedom")},
    });
    xrayConfig.insert(QStringLiteral("outbounds"), outbounds);

    QJsonArray inbounds = xrayConfig.value(QStringLiteral("inbounds")).toArray();
    if (!inbounds.isEmpty()) {
        QJsonObject firstInbound = inbounds.at(0).toObject();
        firstInbound.insert(QStringLiteral("sniffing"), QJsonObject{
            {QStringLiteral("enabled"), true},
            {QStringLiteral("destOverride"), QJsonArray{QStringLiteral("http"), QStringLiteral("tls"), QStringLiteral("quic")}},
            {QStringLiteral("routeOnly"), true},
        });
        inbounds.replace(0, firstInbound);
        xrayConfig.insert(QStringLiteral("inbounds"), inbounds);
    }

    QJsonArray rules;
    if (!profile.domains.isEmpty()) {
        rules.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("field")},
            {QStringLiteral("domain"), QJsonArray::fromStringList(profile.domains)},
            {QStringLiteral("outboundTag"), QStringLiteral("direct")},
        });
    }
    if (!profile.ips.isEmpty()) {
        rules.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("field")},
            {QStringLiteral("ip"), QJsonArray::fromStringList(profile.ips)},
            {QStringLiteral("outboundTag"), QStringLiteral("direct")},
        });
    }

    xrayConfig.insert(QStringLiteral("routing"), QJsonObject{
        {QStringLiteral("domainStrategy"), profile.domainStrategy.isEmpty() ? QStringLiteral("AsIs") : profile.domainStrategy},
        {QStringLiteral("rules"), rules},
    });

    return xrayConfig;
}

bool hasDirectOutbound(const QJsonObject &xrayConfig) {
    const QJsonArray outbounds = xrayConfig.value(QStringLiteral("outbounds")).toArray();
    return std::any_of(outbounds.begin(), outbounds.end(),
                       [](const QJsonValue &outbound) { return isDirectOutbound(outbound.toObject()); });
}

QJsonObject bindDirectOutbound(QJsonObject xrayConfig, const QString &interfaceName, const QString &localAddress) {
    QJsonArray outbounds = xrayConfig.value(QStringLiteral("outbounds")).toArray();
    for (qsizetype i = 0; i < outbounds.size(); ++i) {
        QJsonObject outbound = outbounds.at(i).toObject();
        if (!isDirectOutbound(outbound))
            continue;

        outbound.insert(QStringLiteral("sendThrough"), localAddress);
        QJsonObject stream = outbound.value(QStringLiteral("streamSettings")).toObject();
        QJsonObject sockopt = stream.value(QStringLiteral("sockopt")).toObject();
        sockopt.insert(QStringLiteral("interface"), interfaceName);
        stream.insert(QStringLiteral("sockopt"), sockopt);
        outbound.insert(QStringLiteral("streamSettings"), stream);
        outbounds.replace(i, outbound);
    }
    xrayConfig.insert(QStringLiteral("outbounds"), outbounds);
    return xrayConfig;
}

FormattedRule formatDomainRule(const QString &rawRule) {
    FormattedRule result;
    result.raw = rawRule;

    // Simple TLD regex like "regexp:[.]ru$" or "regexp:[.]xn--p1ai$" or "regexp:\\.ru$"
    static const QRegularExpression tldRegex(QStringLiteral(R"(^regexp:(?:\[\.\]|\\\.)([a-zA-Z0-9-]+)\$$)"));
    const QRegularExpressionMatch tldMatch = tldRegex.match(rawRule);
    if (tldMatch.hasMatch()) {
        const QString rawTld = tldMatch.captured(1);
        const QString decodedTld = decodeAceDomain(rawTld);
        result.label = QStringLiteral(".") + decodedTld;
        result.subtitle = QCoreApplication::translate("RoutingProfile", "Domain zone");
        result.searchText = QStringLiteral("%1 .%2 %2 %3 %4")
                                    .arg(result.label, rawTld, decodedTld, rawRule)
                                    .toLower();
        return result;
    }

    if (rawRule.startsWith(QStringLiteral("domain:"))) {
        const QString body = rawRule.mid(7);
        const QString decoded = decodeAceDomain(body);
        result.label = decoded;
        result.searchText = QStringLiteral("%1 %2 %3").arg(decoded, body, rawRule).toLower();
        return result;
    }

    if (rawRule.startsWith(QStringLiteral("full:"))) {
        const QString body = rawRule.mid(5);
        const QString decoded = decodeAceDomain(body);
        result.label = decoded;
        result.subtitle = QCoreApplication::translate("RoutingProfile", "Exact domain");
        result.searchText = QStringLiteral("%1 %2 %3").arg(decoded, body, rawRule).toLower();
        return result;
    }

    if (rawRule.startsWith(QStringLiteral("regexp:"))) {
        result.label = rawRule.mid(7);
        result.subtitle = QCoreApplication::translate("RoutingProfile", "Pattern");
        result.searchText = QStringLiteral("%1 %2").arg(result.label, rawRule).toLower();
        return result;
    }

    result.label = decodeAceDomain(rawRule);
    result.searchText = QStringLiteral("%1 %2").arg(result.label, rawRule).toLower();
    return result;
}

FormattedRule formatIpRule(const QString &rawRule) {
    FormattedRule result;
    result.raw = rawRule;
    result.label = rawRule;
    if (rawRule.contains(QLatin1Char('/'))) {
        result.subtitle = QCoreApplication::translate("RoutingProfile", "Subnet");
    }
    result.searchText = rawRule.toLower();
    return result;
}

} // namespace XrayRouting
