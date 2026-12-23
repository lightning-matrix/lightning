import QtQuick
import QtQuick.Controls
import MatrixClient

// Sets a composer aside while a selection bar stands in its place. It only turns
// invisible and disabled, so its height, draft and caret stay as they were; the
// keyboard moves to the messages and comes back when the bar goes.
Item {
    id: root

    property bool covered: false
    property Item host: null
    property Item composer: null
    property Item list: null
    property var editor: null
    // False while the keyboard belongs elsewhere (lock, another pane).
    property bool mayRestoreFocus: true
    // A message picked with the keyboard keeps the keyboard.
    property bool messageSelected: false

    readonly property bool parked: _parked
    readonly property real composerOpacity: _shade
    property bool _parked: false
    property bool _returnFocus: false
    property bool _awaitingReturn: false
    property bool _ready: false
    property real _shade: _parked ? 0 : 1
    Behavior on _shade {
        enabled: !AppTheme.reducedMotion
        NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
    }

    function _within(item, ancestor) {
        for (let it = item; it; it = it.parent) {
            if (it === ancestor)
                return true
        }
        return false
    }
    function _focusList() {
        if (root.list.takeSelectionFocus)
            root.list.takeSelectionFocus()
        else
            root.list.forceActiveFocus()
        if (root.list.focusedByClick !== undefined)
            root.list.focusedByClick = true
    }
    function _loose(focused) {
        return !focused || root._within(root.host, focused)
    }
    function _cover() {
        const field = root.editor()
        const typing = root._within(activeItem, root.composer)
        root._awaitingReturn = false
        root._returnFocus = typing || (field && field.focus)
        // Before the composer is disabled, which would drop the keyboard to the
        // window.
        if (typing)
            root._focusList()
        root._parked = true
    }
    function _uncover() {
        root._parked = false
        if (root._loose(activeItem) || root._within(activeItem, root.list)) {
            root._return()
        } else {
            // In a dialog, or on a button of the bar that is about to go.
            root._awaitingReturn = true
            Qt.callLater(root._settle)
        }
    }
    function _return() {
        const back = root._returnFocus && !root.messageSelected
        root._returnFocus = false
        root._awaitingReturn = false
        if (!root.mayRestoreFocus)
            return
        const field = root.editor()
        const loose = root._loose(activeItem)
        if (back && field && field.visible && field.enabled
                && (loose || root._within(activeItem, root.list)))
            field.forceActiveFocus()
        else if (loose)
            root._focusList()
    }
    // A closing menu or dialog hands the keyboard back to what had it before,
    // which may be the covered editor or a button of a bar that is gone.
    readonly property Item activeItem: root.Window.activeFocusItem
    onActiveItemChanged: if (_parked || _awaitingReturn) Qt.callLater(_settle)
    function _settle() {
        if (root._within(activeItem, root.Overlay.overlay))
            return
        if (root._awaitingReturn) {
            root._return()
        } else if (root._parked && root.mayRestoreFocus) {
            const field = root.editor()
            const covered = root._within(activeItem, root.composer)
            if (covered || (field && field.focus))
                root._returnFocus = true
            if (covered || root._loose(activeItem))
                root._focusList()
        }
    }
    onCoveredChanged: {
        if (_ready)
            covered ? _cover() : _uncover()
    }
    Component.onCompleted: {
        _ready = true
        if (covered)
            _cover()
    }
}
