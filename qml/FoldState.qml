pragma Singleton
import QtQuick

// Long messages the reader opened this session, by event id. Forgotten when
// the active account changes, sign-out included.
QtObject {
    property var opened: ({})
    property int revision: 0
    readonly property string owner:
        (typeof app !== "undefined" && app && app.accounts)
        ? app.accounts.activeUserId : ""
    onOwnerChanged: {
        opened = ({})
        revision++
    }

    function isOpen(key) {
        return !!key && opened[key] === true
    }
    function setOpen(key, open) {
        if (!key || isOpen(key) === open)
            return
        if (open)
            opened[key] = true
        else
            delete opened[key]
        revision++
    }
}
