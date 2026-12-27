import QtQuick
import MatrixClient

// How the forward pickers name a room. A room id never appears: a room is
// described by its address, person or Space, and two rooms that would still
// read the same each get a short code.
QtObject {
    id: root

    required property var rooms

    function visibleName(name) {
        return name && name.length > 0 ? name : qsTr("Unnamed room")
    }

    // Shown only: a forward sends the room id and public names.
    function title(roomId, name) {
        return visibleName(ShownNames.roomTitle(roomId, name || ""))
    }

    function _spaceName(roomId) {
        const spaces = app.spaces
        if (!spaces || spaces.count < 1)
            return ""
        const parents = spaces.directParentSpaceIds(roomId)
        for (let i = 0; i < parents.length; ++i) {
            const name = spaces.spaceName(parents[i])
            if (name.length > 0)
                return name
        }
        return ""
    }

    function _description(room) {
        const text = room.isDirect && room.directUserId ? room.directUserId
                   : room.canonicalAlias ? room.canonicalAlias
                   : _spaceName(room.roomId || "")
        return text === room.name ? "" : text
    }

    // As much of the opaque id as separates it from the rooms it could be
    // mistaken for.
    function _shortCode(roomId, others) {
        const id = roomId.slice(1)
        const local = id.split(":")[0]
        for (let n = Math.min(4, local.length); n < id.length; ++n) {
            const code = id.slice(0, n)
            if (!others.some(other => other.slice(1, n + 1) === code))
                return code
        }
        return id
    }

    function detail(roomId) {
        if (!rooms || rooms.revision < 0)
            return ""
        const text = _description(rooms.room(roomId))
        const namesakes = rooms.roomsNamedLike(roomId)
        const lookalikes = text === "" ? namesakes
            : namesakes.filter(other => _description(rooms.room(other)) === text)
        if (lookalikes.length === 0)
            return text
        const code = qsTr("ID %1").arg(_shortCode(roomId, lookalikes))
        return text === "" ? code : text + " · " + code
    }

    function fullName(name, detail) {
        return detail === "" ? visibleName(name)
                             : qsTr("%1 (%2)").arg(visibleName(name)).arg(detail)
    }
}
