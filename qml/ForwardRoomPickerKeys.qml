import QtQuick
import "DialogListKeys.js" as DialogListKeys

Item {
    id: root
    required property ListView list
    required property Item searchField
    required property bool ready
    property bool canToggle: false
    property bool hasCheckedRecipients: false
    property bool handlesDismiss: false
    signal dismissRequested()
    signal activated(string roomId)
    signal toggleRequested(string roomId)
    property string highlightedRoomId: ""
    readonly property bool showPointerHover: highlightedRoomId === ""

    function dialogAction(event) {
        if (searchField.activeFocus && searchField.inputMethodComposing)
            return ""
        const copying = searchField.activeFocus && searchField.selectedText.length > 0
                        && (event.matches(StandardKey.Copy) || event.matches(StandardKey.Cut))
        return app.shortcuts?.dialogActionForKey(event.key, event.modifiers, copying) || ""
    }

    function stepFor(event, action, nativeKeys) {
        if (action === "dialog.nextItem")
            return 1
        if (action === "dialog.previousItem")
            return -1
        if (nativeKeys && event.modifiers === Qt.NoModifier) {
            if (event.key === Qt.Key_Down)
                return 1
            if (event.key === Qt.Key_Up)
                return -1
        }
        return 0
    }

    function isConfirm(event) {
        return (event.modifiers & ~Qt.KeypadModifier) === Qt.NoModifier
            && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
            && !searchField.inputMethodComposing
    }

    function isToggle(event) {
        return canToggle && event.modifiers === Qt.ControlModifier
            && event.key === Qt.Key_Space && !searchField.inputMethodComposing
    }

    function currentRoomId() {
        const roomId = list.model.roomIdAt(list.currentIndex)
        return roomId === highlightedRoomId ? roomId : ""
    }

    function visibleRoomId() {
        if (root.currentRoomId() === "" || !DialogListKeys.visibleOrRevealCurrent(list, true))
            return ""
        return root.currentRoomId()
    }

    function highlight(row) {
        highlightedRoomId = list.model.roomIdAt(row)
        list.currentIndex = highlightedRoomId !== "" ? row : -1
    }

    function resetHighlight() {
        highlight(list.model.query.trim() !== "" ? 0 : -1)
        list.positionViewAtBeginning()
    }

    function claims(event, nativeKeys) {
        const action = dialogAction(event)
        return (handlesDismiss && action === "dialog.close")
            || (ready && (action === "dialog.focusInput" || action === "dialog.activate"
                          || stepFor(event, action, nativeKeys) !== 0
                          || (nativeKeys && (isConfirm(event) || isToggle(event)))))
    }

    function handle(event, nativeKeys) {
        const action = root.dialogAction(event)
        if (root.handlesDismiss && action === "dialog.close") {
            event.accepted = true
            if (!event.isAutoRepeat)
                root.dismissRequested()
            return
        }
        if (!root.ready)
            return
        const step = root.stepFor(event, action, nativeKeys)
        if (step !== 0) {
            event.accepted = true
            if (list.count > 0) {
                highlight(Math.max(0, Math.min(list.count - 1,
                    list.currentIndex < 0 ? 0 : list.currentIndex + step)))
                list.positionViewAtIndex(list.currentIndex, ListView.Contain)
                searchField.forceActiveFocus()
            }
        } else if (action === "dialog.focusInput") {
            event.accepted = true
            searchField.forceActiveFocus(Qt.ShortcutFocusReason)
        } else if (action === "dialog.activate" || (nativeKeys && root.isConfirm(event))) {
            event.accepted = true
            if (event.isAutoRepeat)
                return
            if (root.hasCheckedRecipients) {
                root.activated("")
            } else {
                const roomId = root.visibleRoomId()
                if (roomId !== "")
                    root.activated(roomId)
            }
        } else if (nativeKeys && root.isToggle(event)) {
            event.accepted = true
            if (event.isAutoRepeat)
                return
            const roomId = root.visibleRoomId()
            if (roomId !== "")
                root.toggleRequested(roomId)
        }
    }

    Keys.onShortcutOverride: (event) => {
        if (root.claims(event, true))
            event.accepted = true
    }
    Keys.onPressed: (event) => root.handle(event, true)
}
