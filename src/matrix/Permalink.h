#pragma once

#include "matrix/RoomInfo.h"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace matrix::permalink {

inline QString encodeId(const QString &id)
{
    return QString::fromLatin1(
        QUrl::toPercentEncoding(id, QByteArrayLiteral("!$:@")));
}

inline bool isIpLiteral(const QString &server)
{
    QString host = server;
    if (host.startsWith(QLatin1Char('[')))
        return true;
    const int colon = host.indexOf(QLatin1Char(':'));
    if (colon > 0 && host.lastIndexOf(QLatin1Char(':')) == colon)
        host = host.left(colon);
    bool digits = !host.isEmpty();
    int dots = 0;
    for (const QChar c : host) {
        if (c == QLatin1Char('.'))
            ++dots;
        else if (!c.isDigit()) {
            digits = false;
            break;
        }
    }
    return digits && dots == 3;
}

// The ordered servers a room-id link should name. A loaded roster already
// answered with an ACL-filtered, capped list; otherwise the room id's own
// server is all that is known.
inline QStringList serversFor(const RoomInfo &room, const QString &roomId,
                              const QString &fallbackServer = QString())
{
    if (room.viaServersKnown) {
        QStringList capped = room.viaServers;
        if (capped.size() > 3)
            capped = capped.mid(0, 3);
        return capped;
    }
    const QString id = room.id.isEmpty() ? roomId : room.id;
    const int colon = id.indexOf(QLatin1Char(':'));
    const QString server = colon > 0 ? id.mid(colon + 1) : fallbackServer;
    if (server.isEmpty() || isIpLiteral(server))
        return {};
    return { server };
}

inline QString withVia(const QString &link, const QStringList &servers)
{
    QString out = link;
    QStringList added;
    for (const QString &server : servers) {
        if (added.size() >= 3)
            break;
        if (server.isEmpty() || added.contains(server))
            continue;
        added.append(server);
        out += (added.size() == 1) ? QStringLiteral("?via=")
                                   : QStringLiteral("&via=");
        out += QString::fromUtf8(QUrl::toPercentEncoding(server));
    }
    return out;
}

inline QString roomLink(const QString &roomId, const QStringList &servers)
{
    return withVia(QStringLiteral("https://matrix.to/#/") + encodeId(roomId),
                   servers);
}

inline QString eventLink(const QString &roomId, const QString &eventId,
                         const QStringList &servers)
{
    return withVia(QStringLiteral("https://matrix.to/#/%1/%2")
                       .arg(encodeId(roomId), encodeId(eventId)),
                   servers);
}

}
