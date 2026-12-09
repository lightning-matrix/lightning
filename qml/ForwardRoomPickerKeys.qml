import QtQuick

Item {
    id: root
    required property ListView list
    required property Item searchField
    required property bool ready
    property bool canToggle: false
    property bool confirmWithoutHighlight: false
    property bool handlesDismiss: false
    signal dismissRequested()
    signal activated(string roomId)
    signal toggleRequested(string roomId)
    property string highlightedRoomId: ""

    function dialogAction(event) {
        const copying = searchField.activeFocus && searchField.selectedText.length > 0
                        && event.matches(StandardKey.Copy)
        return app.shortcuts?.dialogActionForKey(event.key, event.modifiers, copying)
    }

    function isDismiss(event) {
        return handlesDismiss && dialogAction(event) === "dialog.close"
    }

    function handleDismiss(event) {
        if (!isDismiss(event))
            return false
        event.accepted = true
        if (!event.isAutoRepeat)
            dismissRequested()
        return true
    }

    function stepFor(event) {
        if (event.modifiers === Qt.NoModifier) {
            if (event.key === Qt.Key_Down)
                return 1
            if (event.key === Qt.Key_Up)
                return -1
        }
        const action = dialogAction(event)
        return action === "dialog.nextItem" ? 1 : action === "dialog.previousItem" ? -1 : 0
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

    function highlight(row) {
        highlightedRoomId = list.model.roomIdAt(row)
        list.currentIndex = highlightedRoomId !== "" ? row : -1
    }

    function resetHighlight() {
        highlight(list.model.query.trim() !== "" ? 0 : -1)
        list.positionViewAtBeginning()
    }

    function claims(event) {
        return isDismiss(event) || (ready && (stepFor(event) !== 0
                                           || isConfirm(event) || isToggle(event)))
    }

    Keys.onShortcutOverride: (event) => {
        if (root.claims(event))
            event.accepted = true
    }
    Keys.onPressed: (event) => {
        if (root.handleDismiss(event) || !root.ready)
            return
        const step = root.stepFor(event)
        if (step !== 0) {
            event.accepted = true
            if (list.count > 0) {
                highlight(Math.max(0, Math.min(list.count - 1,
                    list.currentIndex < 0 ? 0 : list.currentIndex + step)))
                list.positionViewAtIndex(list.currentIndex, ListView.Contain)
                searchField.forceActiveFocus()
            }
        } else if (root.isToggle(event)) {
            event.accepted = true
            const roomId = root.currentRoomId()
            if (!event.isAutoRepeat && roomId !== "")
                root.toggleRequested(roomId)
        } else if (root.isConfirm(event)) {
            event.accepted = true
            const roomId = root.currentRoomId()
            if (!event.isAutoRepeat && (roomId !== "" || root.confirmWithoutHighlight))
                root.activated(roomId)
        }
    }
}
