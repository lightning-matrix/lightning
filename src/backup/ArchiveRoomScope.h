#pragma once

#include "matrix/RoomInfo.h"

#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <QVariantList>

namespace archivebackup {

inline bool archiveRoomInScope(const RoomInfo &info)
{
    return info.membership == RoomInfo::Joined && !info.isSpace;
}

inline bool selectArchiveRooms(const QList<RoomInfo> &rooms, bool allRooms,
                               const QVariantList &selectedRoomIds,
                               QList<QPair<QString, QString>> *out)
{
    out->clear();
    if (allRooms) {
        for (const RoomInfo &info : rooms) {
            if (archiveRoomInScope(info))
                out->append({ info.id, info.name });
        }
        return true;
    }
    QHash<QString, RoomInfo> byId;
    for (const RoomInfo &info : rooms)
        byId.insert(info.id, info);
    for (const QVariant &value : selectedRoomIds) {
        const QString roomId = value.toString();
        const auto found = byId.constFind(roomId);
        if (found == byId.constEnd() || !archiveRoomInScope(*found))
            return false;
        out->append({ roomId, found->name });
    }
    return true;
}

} // namespace archivebackup
