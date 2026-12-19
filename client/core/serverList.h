#ifndef SERVERLIST_H
#define SERVERLIST_H

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QMetaType>
#include <QString>

#include "core/configCache.h"

// A VPN server of a region as the app shows it and pings
struct ServerInfo {
    QString id;
    QString regionId;
    // where the client connects to; for a cascade it is the entry, not the exit
    QString host;
    // 0 when a TCP connection says nothing about the server (UDP transports, unknown config)
    quint16 port{};
    // Xray outbound of the server. Holds the user's VPN key: keep it in memory only and out of the logs
    QJsonObject outbound;

    bool operator==(const ServerInfo &other) const {
        return id == other.id && regionId == other.regionId && host == other.host && port == other.port &&
               outbound == other.outbound;
    }
    bool operator!=(const ServerInfo &other) const { return !(*this == other); }
};
Q_DECLARE_METATYPE(ServerInfo)

namespace ServerList {
    // Answer of POST /api/v1/vpn/keys with {"type": "xray"}, sorted by name
    QList<ServerInfo> fromApi(const QByteArray &response);
    // Servers with a saved config, for the offline mode
    QList<ServerInfo> fromCache(const QString &regionId, const QList<ConfigCache::Server> &servers);
}

#endif // SERVERLIST_H
