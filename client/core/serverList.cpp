#include "core/serverList.h"

#include <QCollator>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>

namespace {
    const QStringList UDP_NETWORKS = {"kcp", "mkcp", "quic", "hysteria"};

    bool isUdpOnly(const QJsonObject &outbound) {
        const QJsonObject stream = outbound.value("streamSettings").toObject();
        if (UDP_NETWORKS.contains(stream.value("network").toString()))
            return true;
        const QJsonArray alpn = stream.value("tlsSettings").toObject().value("alpn").toArray();
        return alpn.size() == 1 && alpn.first().toString() == "h3";
    }

    // The first proxy outbound of an Xray config and where it connects to
    void setEndpoint(ServerInfo &server, const QJsonObject &xrayConfig) {
        for (const QJsonValue &value : xrayConfig.value("outbounds").toArray()) {
            const QJsonObject outbound = value.toObject();
            const QJsonObject settings = outbound.value("settings").toObject();

            QJsonObject endpoint = settings;
            for (const char *key : {"vnext", "servers"}) {
                const QJsonArray servers = settings.value(QLatin1String(key)).toArray();
                if (!servers.isEmpty())
                    endpoint = servers.first().toObject();
            }

            const QString host = endpoint.value("address").toString();
            if (host.isEmpty())
                continue;

            const int port = endpoint.value("port").toInt();
            server.host = host;
            server.outbound = outbound;
            server.port = port > 0 && port <= 65535 && !isUdpOnly(outbound) ? static_cast<quint16>(port) : 0;
            return;
        }
    }

    void sortByName(QList<ServerInfo> &servers) {
        QCollator collator(QLocale::c());
        collator.setNumericMode(true); // TEST-2 goes before TEST-10
        std::stable_sort(servers.begin(), servers.end(), [&collator](const ServerInfo &a, const ServerInfo &b) {
            return collator.compare(a.id, b.id) < 0;
        });
    }
}

QList<ServerInfo> ServerList::fromApi(const QByteArray &response) {
    QList<ServerInfo> result;
    for (const QJsonValue &value : QJsonDocument::fromJson(response).object().value("servers").toArray()) {
        const QJsonObject object = value.toObject();
        ServerInfo server{object.value("id").toString(), object.value("region").toString(), {}, 0, {}};
        if (server.id.isEmpty() || server.regionId.isEmpty())
            continue;
        setEndpoint(server, QJsonDocument::fromJson(object.value("url").toString().toUtf8()).object());
        result.append(server);
    }
    sortByName(result);
    return result;
}

QList<ServerInfo> ServerList::fromCache(const QString &regionId, const QList<ConfigCache::Server> &servers) {
    QList<ServerInfo> result;
    for (const ConfigCache::Server &cached : servers) {
        if (cached.serverId.isEmpty()) // saved by an app version that did not know server ids
            continue;
        ServerInfo server{cached.serverId, regionId, {}, 0, {}};
        for (const QJsonValue &container : ConfigCache::decode(cached.url).value("containers").toArray()) {
            const QString config = container.toObject().value("xray").toObject().value("last_config").toString();
            if (!config.isEmpty())
                setEndpoint(server, QJsonDocument::fromJson(config.toUtf8()).object());
        }
        result.append(server);
    }
    sortByName(result);
    return result;
}
