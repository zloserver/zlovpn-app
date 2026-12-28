#include "configCache.h"

#include <QJsonDocument>
#include <QSet>

#include "settings.h"

namespace {
    constexpr int CACHE_VERSION = 1;
    constexpr int SERVERS_PER_REGION = 3;
    // a server may change its keys, so very old configs are not worth trying
    constexpr int SERVER_TTL_DAYS = 30;

    // outbound protocols the bundled Xray core can run
    const QSet<QString> SUPPORTED_XRAY_PROTOCOLS = {
        "vless", "vmess", "trojan", "shadowsocks", "socks", "http", "freedom", "blackhole", "dns",
    };
}

ConfigCache::ConfigCache(std::shared_ptr<Settings> settings) : m_settings(settings) {}

QJsonObject ConfigCache::load() const {
    const QByteArray data = m_settings->getConfigCache();
    if (data != m_parsedData) {
        m_parsed = QJsonDocument::fromJson(data).object();
        if (m_parsed.value("version").toInt() != CACHE_VERSION)
            m_parsed = {};
        m_parsedData = data;
    }
    return m_parsed;
}

void ConfigCache::store(const QJsonObject &cache) {
    QJsonObject versioned = cache;
    versioned["version"] = CACHE_VERSION;
    m_settings->setConfigCache(QJsonDocument(versioned).toJson(QJsonDocument::Compact));
}

void ConfigCache::setOwner(qint64 userId) {
    QJsonObject cache = load();
    if (cache.contains("userId")) {
        if (cache.value("userId").toInteger() == userId)
            return;
        cache = {};
    }
    cache["userId"] = userId;
    store(cache);
}

void ConfigCache::saveRegions(const QJsonArray &regions) {
    QJsonObject cache = load();
    cache["regions"] = regions;
    store(cache);
}

QJsonArray ConfigCache::regions() const { return load().value("regions").toArray(); }

void ConfigCache::saveTimeLeft(qint64 timeLeftMs) {
    QJsonObject cache = load();
    cache["userInfo"] = QJsonObject{
            {"timeLeft", timeLeftMs},
            {"fetchedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
    };
    store(cache);
}

std::optional<qint64> ConfigCache::estimatedTimeLeft() const {
    QJsonObject userInfo = load().value("userInfo").toObject();
    if (userInfo.isEmpty())
        return std::nullopt;

    qint64 timeLeft = userInfo.value("timeLeft").toInteger();
    if (timeLeft < 0) // unlimited
        return timeLeft;

    qint64 elapsed = timeLeftFetchedAt().msecsTo(QDateTime::currentDateTimeUtc());
    return qMax<qint64>(0, timeLeft - elapsed);
}

QDateTime ConfigCache::timeLeftFetchedAt() const {
    return QDateTime::fromString(load().value("userInfo").toObject().value("fetchedAt").toString(), Qt::ISODate);
}

void ConfigCache::rememberServer(const QString &regionId, const QString &url, const QString &serverId,
                                 const std::optional<RoutingProfileRef> &routingProfile) {
    QJsonObject cache = load();
    QJsonObject servers = cache.value("servers").toObject();
    const QString host = hostOf(url);

    QJsonObject entry{
            {"host", host},
            {"url", url},
            {"lastConnectedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
    };
    if (!serverId.isEmpty())
        entry["serverId"] = serverId;
    if (routingProfile && routingProfile->isValid())
        entry["routingProfile"] = routingProfile->toJson();

    QJsonArray updated{entry};
    for (const QJsonValue &server : servers.value(regionId).toArray()) {
        if (updated.size() >= SERVERS_PER_REGION)
            break;
        if (server.toObject().value("host").toString() != host)
            updated.append(server);
    }

    servers[regionId] = updated;
    cache["servers"] = servers;
    store(cache);
}

void ConfigCache::moveServerToEnd(const QString &regionId, const QString &url) {
    QJsonObject cache = load();
    QJsonObject servers = cache.value("servers").toObject();
    QJsonArray regionServers = servers.value(regionId).toArray();
    const QString host = hostOf(url);

    for (qsizetype i = 0; i + 1 < regionServers.size(); ++i) {
        if (regionServers.at(i).toObject().value("host").toString() != host)
            continue;
        regionServers.append(regionServers.takeAt(i));
        servers[regionId] = regionServers;
        cache["servers"] = servers;
        store(cache);
        return;
    }
}

QList<ConfigCache::Server> ConfigCache::servers(const QString &regionId) const {
    QList<Server> result;
    const QDateTime oldest = QDateTime::currentDateTimeUtc().addDays(-SERVER_TTL_DAYS);

    for (const QJsonValue &value : load().value("servers").toObject().value(regionId).toArray()) {
        QJsonObject server = value.toObject();
        QDateTime lastConnectedAt = QDateTime::fromString(server.value("lastConnectedAt").toString(), Qt::ISODate);
        if (!lastConnectedAt.isValid() || lastConnectedAt < oldest)
            continue;
        std::optional<RoutingProfileRef> profileRef;
        if (server.value("routingProfile").isObject()) {
            const RoutingProfileRef parsed = RoutingProfileRef::fromJson(server.value("routingProfile").toObject());
            if (parsed.isValid())
                profileRef = parsed;
        }
        result.append(Server{
                server.value("host").toString(),
                server.value("url").toString(),
                lastConnectedAt,
                server.value("serverId").toString(),
                profileRef,
        });
    }
    return result;
}

bool ConfigCache::hasServers() const {
    const QJsonObject servers = load().value("servers").toObject();
    for (auto it = servers.constBegin(); it != servers.constEnd(); ++it) {
        if (!this->servers(it.key()).isEmpty())
            return true;
    }
    return false;
}

void ConfigCache::saveRoutingProfile(const RoutingProfile &profile) {
    if (!profile.isValid())
        return;
    QJsonObject cache = load();
    QJsonObject profiles = cache.value("routingProfiles").toObject();
    profiles[profile.id] = profile.toJson();
    cache["routingProfiles"] = profiles;
    store(cache);
}

std::optional<RoutingProfile> ConfigCache::routingProfile(const QString &profileId) const {
    if (profileId.isEmpty())
        return std::nullopt;
    const QJsonObject profiles = load().value("routingProfiles").toObject();
    const QJsonValue val = profiles.value(profileId);
    if (!val.isObject())
        return std::nullopt;
    const RoutingProfile profile = RoutingProfile::fromJson(val.toObject());
    if (!profile.isValid())
        return std::nullopt;
    return profile;
}

std::optional<RoutingProfile> ConfigCache::routingProfile(const QString &profileId, int version) const {
    auto cached = routingProfile(profileId);
    if (!cached || cached->version != version)
        return std::nullopt;
    return cached;
}

void ConfigCache::forgetRoutingProfile(const QString &profileId) {
    if (profileId.isEmpty())
        return;

    QJsonObject cache = load();
    bool changed = false;

    QJsonObject profiles = cache.value("routingProfiles").toObject();
    if (profiles.contains(profileId)) {
        profiles.remove(profileId);
        cache["routingProfiles"] = profiles;
        changed = true;
    }

    QJsonObject servers = cache.value("servers").toObject();
    bool serversChanged = false;
    for (auto it = servers.begin(); it != servers.end(); ++it) {
        QJsonArray regionServers = it.value().toArray();
        bool regionChanged = false;
        for (qsizetype i = 0; i < regionServers.size(); ++i) {
            QJsonObject server = regionServers.at(i).toObject();
            if (server.value("routingProfile").toObject().value("id").toString() == profileId) {
                server.remove("routingProfile");
                regionServers.replace(i, server);
                regionChanged = true;
            }
        }
        if (regionChanged) {
            it.value() = regionServers;
            serversChanged = true;
        }
    }
    if (serversChanged) {
        cache["servers"] = servers;
        changed = true;
    }

    QJsonArray regions = cache.value("regions").toArray();
    bool regionsChanged = false;
    for (qsizetype i = 0; i < regions.size(); ++i) {
        QJsonObject region = regions.at(i).toObject();
        const QJsonArray regionProfiles = region.value("routingProfiles").toArray();
        if (regionProfiles.isEmpty())
            continue;
        QJsonArray filtered;
        bool filteredAny = false;
        for (const QJsonValue &rp : regionProfiles) {
            if (rp.toObject().value("id").toString() == profileId) {
                filteredAny = true;
                continue;
            }
            filtered.append(rp);
        }
        if (filteredAny) {
            if (filtered.isEmpty())
                region.remove("routingProfiles");
            else
                region["routingProfiles"] = filtered;
            regions.replace(i, region);
            regionsChanged = true;
        }
    }
    if (regionsChanged) {
        cache["regions"] = regions;
        changed = true;
    }

    if (changed)
        store(cache);
}

void ConfigCache::clear() { m_settings->setConfigCache({}); }

QJsonObject ConfigCache::decode(const QString &url) {
    if (!url.startsWith("vpn://"))
        return {};
    QByteArray packed = QByteArray::fromBase64(url.mid(6).toUtf8(),
                                               QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    return QJsonDocument::fromJson(qUncompress(packed)).object();
}

QString ConfigCache::hostOf(const QString &url) { return decode(url).value("hostName").toString(); }

bool ConfigCache::isSupported(const QString &url) {
    const QJsonObject config = decode(url);
    if (config.isEmpty()) // not ours to judge, the regular import reports broken strings
        return true;

    for (const QJsonValue &container : config.value("containers").toArray()) {
        const QJsonObject xray = container.toObject().value("xray").toObject();
        if (xray.isEmpty())
            continue;

        const QJsonObject lastConfig = QJsonDocument::fromJson(xray.value("last_config").toString().toUtf8()).object();
        for (const QJsonValue &outbound : lastConfig.value("outbounds").toArray()) {
            if (!SUPPORTED_XRAY_PROTOCOLS.contains(outbound.toObject().value("protocol").toString()))
                return false;
        }
    }
    return true;
}
