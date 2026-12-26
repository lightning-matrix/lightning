pragma Singleton
import QtQuick

// The names the reader gave other people, for showing only. Text that is sent,
// copied, exported or filled into an editable field keeps the public name.
QtObject {
    readonly property var source:
        (typeof app !== "undefined" && app && app.personalNames)
        ? app.personalNames : null
    // Read in every function so a binding that calls one re-runs on a change.
    readonly property int revision: source ? source.revision : 0

    function own(userId) {
        return revision > 0 && source && userId ? source.nameFor(userId) : ""
    }
    function shown(userId, publicName) {
        return own(userId) || publicName || ""
    }
    function roomTitle(roomId, title) {
        return revision > 0 && source && roomId
               ? source.roomTitle(roomId, title || "") : (title || "")
    }
    // Who a shown personal name stands for; empty when the public name shows.
    function who(userId, publicName) {
        if (own(userId).length === 0)
            return ""
        return publicName && publicName !== userId
               ? qsTr("Public name: %1 · %2").arg(publicName).arg(userId)
               : userId
    }
    // Text a personal name matches is not sent to a server.
    function matches(text) {
        return revision > 0 && source && text ? source.matches(text) : false
    }
}
