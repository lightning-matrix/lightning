import QtQuick
import QtQuick.Controls
import MatrixClient

// The workspace's pane row. With one pane it is a single TimelinePane in the
// shell's slot, with no pane chrome.
Item {
    id: root
    objectName: "workspacePanes"

    signal newConversationRequested(string mode, var options)
    signal searchAllRoomsRequested(string query)
    signal discoverRoomsRequested()
    signal discoverAddressRequested()
    signal replacePaneRequested(string paneId)

    readonly property int paneCount: app.panes ? app.panes.count : 0
    readonly property int narrowPaneThreshold: AppTheme.scaled(360)
    readonly property bool narrowPanes:
        paneCount > 1 && width < paneCount * narrowPaneThreshold
    property int slotGeneration: 0
    // Initial QML focus lands on the last delegate; do not let that replace
    // the focus restored with the workspace.
    property bool paneFocusArmed: false
    property string initialFocusId: ""
    readonly property Item focusedPaneItem: {
        const focusedId = app.panes.focusedPaneId
        if (slotGeneration < 0)
            return null
        for (var i = 0; i < paneRepeater.count; ++i) {
            var slot = paneRepeater.itemAt(i)
            if (slot && slot.paneId === focusedId)
                return slot.timeline
        }
        return null
    }
    readonly property bool composerShortcutAvailable:
        focusedPaneItem ? focusedPaneItem.composerShortcutAvailable : false
    readonly property bool selectionShortcutAvailable:
        focusedPaneItem ? focusedPaneItem.selectionShortcutAvailable : false
    readonly property var paneRegions: {
        var out = []
        if (slotGeneration < 0)
            return out
        for (var i = 0; i < paneRepeater.count; ++i) {
            var slot = paneRepeater.itemAt(i)
            if (slot && slot.visible && slot.width > 0 && slot.timeline)
                out.push(slot.timeline)
        }
        return out
    }

    function focusComposer() {
        return focusedPaneItem ? focusedPaneItem.focusComposer() : false
    }
    function focusPaneComposer(paneId) {
        for (var i = 0; i < paneRepeater.count; ++i) {
            var slot = paneRepeater.itemAt(i)
            if (slot && slot.paneId === paneId)
                return slot.timeline.focusComposer()
        }
        return false
    }
    function focusNextPane() {
        if (!app.panes.focusNextPane())
            return false
        return focusPaneComposer(app.panes.focusedPaneId)
    }
    function focusPreviousPane() {
        if (!app.panes.focusPreviousPane())
            return false
        return focusPaneComposer(app.panes.focusedPaneId)
    }
    function focusComposerShortcut() {
        return focusedPaneItem ? focusedPaneItem.focusComposerShortcut() : false
    }
    function focusTimelineShortcut() {
        return focusedPaneItem ? focusedPaneItem.focusTimelineShortcut() : false
    }
    function resumeTimelineShortcut() {
        return focusedPaneItem ? focusedPaneItem.resumeTimelineShortcut() : false
    }
    function openThreadRootInRoom(eventId) {
        return focusedPaneItem
            ? focusedPaneItem.openThreadRootInRoom(eventId) : false
    }
    function paneSizes() {
        var out = []
        for (var i = 0; i < paneRepeater.count; ++i) {
            var slot = paneRepeater.itemAt(i)
            if (slot)
                out.push(slot.size)
        }
        return out
    }

    property bool mirrored: false
    function applyDirection() {
        const rtl = app.localization.rightToLeft
        if (mirrored === rtl)
            return
        for (var i = 1; i < paneSplit.count; ++i)
            paneSplit.moveItem(i, 0)
        mirrored = rtl
    }
    Component.onCompleted: {
        applyDirection()
        initialFocusId = app.panes.focusedPaneId
        updateRenderedPanes()
        // Initial QML focus lands on the last delegate; put it back on the
        // pane whose focus the workspace saved.
        Qt.callLater(function() {
            root.paneFocusArmed = true
            root.focusSavedPane()
        })
    }
    Connections {
        target: app.localization
        function onLanguageChanged() { root.applyDirection() }
    }
    Connections {
        target: app.panes
        function onFocusedPaneChanged() { root.updateRenderedPanes() }
        function onCountChanged() { root.updateRenderedPanes() }
    }
    onWidthChanged: updateRenderedPanes()
    onPaneCountChanged: updateRenderedPanes()
    onNarrowPanesChanged: updateRenderedPanes()

    function focusSavedPane() {
        const wanted = initialFocusId !== ""
            ? initialFocusId : app.panes.focusedPaneId
        for (var i = 0; i < paneRepeater.count; ++i) {
            var slot = paneRepeater.itemAt(i)
            if (slot && slot.paneId === wanted && slot.timeline) {
                slot.timeline.forceActiveFocus()
                return
            }
        }
    }
    // The first frame can still hand focus to the last delegate.
    Timer {
        interval: 250
        running: true
        repeat: false
        onTriggered: root.paneFocusArmed = true, root.focusSavedPane()
    }

    function updateRenderedPanes() {
        if (!app.panes)
            return
        var ids = []
        if (narrowPanes) {
            ids.push(app.panes.focusedPaneId)
        } else {
            for (var i = 0; i < app.panes.count; ++i)
                ids.push(app.panes.paneIdAt(i))
        }
        app.panes.setRenderedPanes(ids)
    }

    function savePaneSizes() {
        if (paneRepeater.count <= 1 || narrowPanes)
            return
        var total = 0
        var widths = []
        for (var i = 0; i < paneRepeater.count; ++i) {
            var slot = paneRepeater.itemAt(i)
            const width = slot ? slot.width : 0
            widths.push(width)
            total += width
        }
        if (total <= 0)
            return
        var sizes = []
        for (var j = 0; j < paneRepeater.count; ++j) {
            var paneSlot = paneRepeater.itemAt(j)
            if (paneSlot)
                sizes[paneSlot.index] = widths[j] / total
        }
        app.workspaces.setPaneSizes(sizes)
        for (let i = 0; i < paneRepeater.count; ++i) {
            const slot = paneRepeater.itemAt(i)
            if (slot)
                slot.SplitView.preferredWidth =
                    Qt.binding(function() { return slot.preferredPaneWidth })
        }
    }

    SplitView {
        id: paneSplit
        anchors.fill: parent
        orientation: Qt.Horizontal

        handle: Item {
            id: paneHandle
            objectName: "paneSplitHandle"
            implicitWidth: 1
            visible: !root.narrowPanes
            Accessible.role: Accessible.Separator
            Accessible.name: qsTr("Resize panes")
            containmentMask: Item {
                x: -4
                width: 9
                height: paneHandle.height
            }
            SplitHandleLine {
                anchors.fill: parent
                pressed: paneHandle.SplitHandle.pressed
                hovered: paneHandle.SplitHandle.hovered
            }
            SplitHandle.onPressedChanged: {
                if (!paneHandle.SplitHandle.pressed)
                    Qt.callLater(root.savePaneSizes)
            }
        }

        Repeater {
            id: paneRepeater
            model: app.panes
            onItemAdded: (index, item) => {
                if (root.mirrored && paneSplit.count > 1)
                    paneSplit.moveItem(paneSplit.count - 1, 0)
                root.slotGeneration++
            }
            onItemRemoved: (index, item) => { root.slotGeneration++ }
            onModelChanged: root.slotGeneration++

            delegate: FocusScope {
                id: slot
                required property var pane
                required property string paneId
                required property real size
                required property bool focused
                required property bool rendered
                required property int index
                objectName: "paneSlot_" + slot.paneId

                SplitView.fillWidth: slot.index === 0
                SplitView.minimumWidth: AppTheme.scaled(320)
                readonly property real preferredPaneWidth:
                    Math.max(SplitView.minimumWidth,
                             size * Math.max(1, paneSplit.width))
                SplitView.preferredWidth: preferredPaneWidth
                visible: rendered

                readonly property Item timeline: paneItem
                readonly property string paneTitle:
                    paneItem && paneItem.currentRoomTitle
                        ? paneItem.currentRoomTitle : qsTr("Room")

                onActiveFocusChanged: if (activeFocus && root.paneFocusArmed
                                         && slot.pane) {
                    app.panes.focusPane(slot.paneId)
                    if (slot.pane.availability === ConversationPane.Unavailable)
                        paneItem.focusComposer()
                }

                Accessible.role: Accessible.Pane
                Accessible.name: qsTr("%1, pane %2 of %3")
                    .arg(slot.paneTitle)
                    .arg(slot.index + 1)
                    .arg(root.paneCount)
                Accessible.focused: slot.focused

                TapHandler {
                    acceptedButtons: Qt.AllButtons
                    gesturePolicy: TapHandler.DragThreshold
                    grabPermissions: PointerHandler.ApprovesTakeOverByAnything
                    onTapped: app.panes.focusPane(slot.paneId)
                }

                TimelinePane {
                    id: paneItem
                    objectName: slot.focused ? "timelinePane" : ""
                    anchors.fill: parent
                    pane: slot.pane
                    narrowPaneSwitcher: root.narrowPanes
                    onReplacePaneRequested:
                        (paneId) => root.replacePaneRequested(paneId)
                    onNewConversationRequested:
                        (mode, options) => root.newConversationRequested(mode, options)
                    onSearchAllRoomsRequested:
                        (query) => root.searchAllRoomsRequested(query)
                    onDiscoverRoomsRequested: root.discoverRoomsRequested()
                    onDiscoverAddressRequested: root.discoverAddressRequested()
                }

                Rectangle {
                    objectName: "paneFocusRing"
                    anchors.fill: parent
                    visible: root.paneCount > 1 && slot.focused
                    color: "transparent"
                    border.color: AppTheme.focusRing
                    border.width: AppTheme.scaled(2)
                    z: 10
                }
            }
        }
    }
}
