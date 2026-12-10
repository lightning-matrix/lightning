import QtQuick
import MatrixClient
import "DialogEditorKeys.js" as DialogEditorKeys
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
    property int pointerRow: -1
    property string pointerRoomId: ""
    property point lastPointerPosition: Qt.point(NaN, NaN)

    onReadyChanged: {
        if (!ready) {
            clearPointer()
            lastPointerPosition = Qt.point(NaN, NaN)
        }
    }

    WindowMouseMoveObserver {
        enabled: root.ready
        onMoved: (scenePosition) => root.pointerMoved(scenePosition)
        onExited: {
            root.clearPointer()
            root.lastPointerPosition = Qt.point(NaN, NaN)
        }
    }

    Connections {
        target: root.list
        function onContentYChanged() { root.clearPointer() }
        function onWidthChanged() { root.clearPointer() }
        function onHeightChanged() { root.clearPointer() }
    }

    function clearPointer() {
        pointerRow = -1
        pointerRoomId = ""
    }

    function rowAtPointer(position) {
        if (!list.contains(list.mapFromItem(null, position.x, position.y)))
            return -1
        const local = list.contentItem.mapFromItem(null, position.x, position.y)
        return list.indexAt(local.x, local.y)
    }

    function pointerMoved(position) {
        if (position.x === lastPointerPosition.x && position.y === lastPointerPosition.y)
            return
        lastPointerPosition = position
        const row = rowAtPointer(position)
        const roomId = list.model.roomIdAt(row)
        if (roomId === "" || list.activeFocus) {
            clearPointer()
            return
        }
        highlight(-1)
        pointerRow = row
        pointerRoomId = roomId
    }

    function pointerIsOn(row, roomId) {
        return pointerRow === row && pointerRoomId === roomId
    }

    function dialogAction(event) {
        const action = app.shortcuts?.dialogActionForKey(event.key, event.modifiers, false) || ""
        if (DialogEditorKeys.ownsKey(searchField, event, action)
                || (action === "dialog.submit" && DialogEditorKeys.ownsSubmitKey(searchField, event)))
            return ""
        return action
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
        clearPointer()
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
                          || action === "dialog.submit" || stepFor(event, action, nativeKeys) !== 0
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
                const initialRow = action === "dialog.previousItem" ? list.count - 1 : 0
                const from = pointerRow >= 0 && rowAtPointer(lastPointerPosition) === pointerRow
                          && list.model.roomIdAt(pointerRow) === pointerRoomId
                    ? pointerRow : currentRoomId() !== "" ? list.currentIndex : -1
                const row = from < 0 ? initialRow : from + step
                highlight(Math.max(0, Math.min(list.count - 1, row)))
                list.positionViewAtIndex(list.currentIndex, ListView.Contain)
                searchField.forceActiveFocus()
            }
        } else if (action === "dialog.focusInput") {
            event.accepted = true
            searchField.forceActiveFocus(Qt.ShortcutFocusReason)
        } else if (nativeKeys && root.isToggle(event)) {
            event.accepted = true
            if (event.isAutoRepeat)
                return
            const roomId = root.visibleRoomId()
            if (roomId !== "")
                root.toggleRequested(roomId)
        } else if (action === "dialog.activate" || action === "dialog.submit"
                   || (nativeKeys && root.isConfirm(event))) {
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
        }
    }

    Keys.onShortcutOverride: (event) => {
        if (root.claims(event, true))
            event.accepted = true
    }
    Keys.onPressed: (event) => root.handle(event, true)
}
