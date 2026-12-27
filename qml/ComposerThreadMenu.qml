import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient
import "DialogEditorKeys.js" as DialogEditorKeys

// Where the room box sends the next message: the room, or a thread of it.
// Choosing sends nothing and opens nothing.
Popup {
    id: root
    objectName: "composerThreadTargetMenu"

    property ConversationPane pane: app.focusedPane
    property var threads: pane.thread.threadList
    signal targetChosen(string rootId)

    // By identity, so a list that changes while it is open cannot move the
    // choice to another row: "room", "more" or a thread's root id.
    property string highlightedKey: ""
    readonly property string query: search.text.trim()
    readonly property var foundThreads: {
        const names = ShownNames.revision
        return pane.thread.searchList(threads, query)
    }
    readonly property bool canLoadMore: !pane.thread.listFailed
        && !pane.thread.listEndReached && threads.length > 0
    readonly property var entries: {
        const rows = [{ key: "room" }]
        for (var i = 0; i < foundThreads.length; ++i)
            rows.push({ key: foundThreads[i].rootEventId || "", thread: foundThreads[i] })
        if (canLoadMore)
            rows.push({ key: "more" })
        return rows
    }

    readonly property Item _overlay: Overlay.overlay
    readonly property real _roomHeight: _overlay ? _overlay.height : 600
    width: Math.round(Math.max(200, Math.min(AppTheme.scaled(440),
        _overlay ? _overlay.width - AppTheme.spacing12 * 2 : 440)))
    margins: AppTheme.spacing12
    padding: AppTheme.menuPadding
    y: -height - AppTheme.spacing4
    // Modal, so a click on a row does not reach the message under it.
    modal: true
    dim: false
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    onAboutToShow: {
        search.text = ""
        highlightedKey = pane.composer.sendThreadRootId || "room"
        pane.requestComposerThreadList()
    }
    onOpened: {
        search.forceActiveFocus(Qt.PopupFocusReason)
        reveal()
    }
    // Asked here again: foundThreads may still hold the previous results.
    onQueryChanged: highlightBest(pane.thread.searchList(threads, query))
    onEntriesChanged: {
        const hadResults = _hadResults
        _hadResults = foundThreads.length > 0
        if (query !== "" && (rowOf(highlightedKey) < 0 || (_hadResults && !hadResults)))
            highlightBest(foundThreads)
        else if (highlightedKey === "more" && rowOf("more") < 0)
            highlightedKey = entries[entries.length - 1].key
        // A new model starts at its top.
        if (opened)
            Qt.callLater(reveal)
    }
    property bool _hadResults: false

    // Never the room while searching: Enter would send a thread's text there.
    function highlightBest(found) {
        highlightedKey = query === "" ? pane.composer.sendThreadRootId || "room"
            : found.length > 0 ? found[0].rootEventId || ""
            : canLoadMore ? "more" : ""
    }

    function rowOf(key) {
        for (var i = 0; key !== "" && i < entries.length; ++i)
            if (entries[i].key === key)
                return i
        return -1
    }
    function describe(key) {
        const row = rowOf(key)
        if (row < 0)
            return ""
        const thread = entries[row].thread
        return thread ? oneLine(thread.rootPreview) || qsTr("Message")
             : key === "room" ? qsTr("Room") : qsTr("Load more threads")
    }
    function reveal() {
        const row = rowOf(highlightedKey)
        if (row >= 0)
            list.positionViewAtIndex(row, ListView.Contain)
    }
    function step(delta) {
        const from = rowOf(highlightedKey)
        const row = from < 0 ? (delta > 0 ? 0 : entries.length - 1) : from + delta
        highlightedKey = entries[Math.max(0, Math.min(entries.length - 1, row))].key
        reveal()
    }
    function activate(key) {
        if (rowOf(key) < 0)
            return
        if (key === "more") {
            pane.thread.paginateList()
            return
        }
        close()
        targetChosen(key === "room" ? "" : key)
    }

    function activityLabel(when) {
        if (!when || isNaN(when.getTime()) || when.getTime() <= 0)
            return ""
        var now = new Date(AppLocale.dayStartMs)
        var days = Math.round((now - new Date(when.getFullYear(), when.getMonth(),
                                              when.getDate())) / 86400000)
        if (days <= 0)
            return Qt.formatTime(when, app.settings.clockTimeFormat)
        if (days === 1) return qsTr("Yesterday")
        if (days < 7) return Qt.locale(AppLocale.name).toString(when, "ddd")
        if (when.getFullYear() === now.getFullYear())
            return Qt.locale(AppLocale.name).toString(when, "d MMM")
        return Qt.locale(AppLocale.name).toString(when, "MMM yyyy")
    }
    function oneLine(value) {
        return String(value || "").slice(0, 320).replace(/\s+/g, " ").trim()
    }

    background: Rectangle {
        color: AppTheme.popoverSurface
        border.color: AppTheme.menuBorder
        border.width: 1
        radius: AppTheme.menuRadius
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing6

        AppTextField {
            id: search
            objectName: "composerThreadSearch"
            storm: true
            Layout.fillWidth: true
            searchIcon: true
            clearButton: true
            placeholderText: qsTr("Search threads")
            Accessible.name: qsTr("Search threads to send to")
            Accessible.description: root.describe(root.highlightedKey)
            Keys.forwardTo: [pickerKeys]

            Item {
                id: pickerKeys
                function actionFor(event) {
                    const action = app.shortcuts
                        ? app.shortcuts.dialogActionForKey(event.key, event.modifiers, false) || ""
                        : ""
                    if (DialogEditorKeys.ownsKey(search, event, action)
                            || ((action === "dialog.activate" || action === "dialog.submit")
                                && DialogEditorKeys.ownsSubmitKey(search, event)))
                        return ""
                    return action
                }
                function stepFor(event, action) {
                    if (action === "dialog.nextItem")
                        return 1
                    if (action === "dialog.previousItem")
                        return -1
                    if (event.modifiers !== Qt.NoModifier || search.inputMethodComposing)
                        return 0
                    return event.key === Qt.Key_Down ? 1 : event.key === Qt.Key_Up ? -1 : 0
                }
                function confirms(event, action) {
                    return action === "dialog.activate" || action === "dialog.submit"
                        || ((event.modifiers & ~Qt.KeypadModifier) === Qt.NoModifier
                            && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                            && !search.inputMethodComposing)
                }
                Keys.onShortcutOverride: (event) => {
                    const action = pickerKeys.actionFor(event)
                    if (action === "dialog.close" || action === "dialog.focusInput"
                            || pickerKeys.stepFor(event, action) !== 0
                            || pickerKeys.confirms(event, action))
                        event.accepted = true
                }
                Keys.onPressed: (event) => {
                    const action = pickerKeys.actionFor(event)
                    const delta = pickerKeys.stepFor(event, action)
                    if (delta !== 0) {
                        event.accepted = true
                        root.step(delta)
                    } else if (action === "dialog.close") {
                        event.accepted = true
                        if (!event.isAutoRepeat)
                            root.close()
                    } else if (action === "dialog.focusInput") {
                        event.accepted = true
                        search.forceActiveFocus(Qt.ShortcutFocusReason)
                    } else if (pickerKeys.confirms(event, action)) {
                        event.accepted = true
                        if (!event.isAutoRepeat)
                            root.activate(root.highlightedKey)
                    }
                }
            }
        }

        ListView {
            id: list
            objectName: "composerThreadTargetList"
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(
                Math.max(120, Math.min(AppTheme.scaled(360), root._roomHeight - 200)),
                Math.max(contentHeight, count * AppTheme.menuItemHeight))
            clip: true
            keyNavigationEnabled: false
            boundsBehavior: Flickable.StopAtBounds
            // Closed, it would load every starter's avatar.
            model: root.visible ? root.entries : []
            delegate: AbstractButton {
                id: row
                required property var modelData
                readonly property string key: modelData.key
                readonly property var entry: modelData.thread || null
                readonly property string targetRootId: entry ? key : ""
                readonly property bool radioSelected: key !== "more"
                    && (root.pane.composer.sendThreadRootId || "room") === key
                readonly property bool current: key === root.highlightedKey
                readonly property color ink: current ? AppTheme.menuItemActiveText
                                                     : AppTheme.menuItemText
                readonly property color quietInk: current ? ink : AppTheme.stormTextMuted
                readonly property string senderName: entry
                    ? root.oneLine(ShownNames.shown(entry.rootSender, entry.rootSenderName)
                                   || entry.rootSender) : ""
                readonly property string preview: entry
                    ? root.oneLine(entry.rootPreview) || qsTr("Message") : ""
                readonly property string activity: !entry ? ""
                    : root.activityLabel(entry.latestTimestamp)
                      || root.activityLabel(entry.rootTimestamp)
                readonly property string replies: entry && entry.replyCount >= 0
                    ? qsTr("%n reply(s)", "", entry.replyCount) : ""
                signal triggered()

                objectName: entry ? "composerThreadTargetEntry"
                          : key === "room" ? "composerThreadTargetRoom"
                                           : "composerThreadLoadMore"
                width: ListView.view ? ListView.view.width : 0
                // The search field keeps the keyboard.
                focusPolicy: Qt.NoFocus
                hoverEnabled: true
                enabled: key !== "more" || !root.pane.thread.listLoading
                leftPadding: AppTheme.menuItemPadding + 6
                rightPadding: AppTheme.menuItemPadding
                topPadding: AppTheme.spacing6
                bottomPadding: AppTheme.spacing6
                implicitHeight: Math.max(AppTheme.menuItemHeight,
                                         implicitContentHeight + topPadding + bottomPadding)
                text: entry ? qsTr("Thread: %1").arg(preview)
                      : key === "room" ? qsTr("Room")
                      : root.pane.thread.listLoading ? qsTr("Loading…") : qsTr("Load more threads")
                Accessible.role: key === "more" ? Accessible.Button : Accessible.RadioButton
                Accessible.checked: radioSelected
                Accessible.name: entry
                    ? [senderName, preview, replies, activity]
                          .filter(part => part.length > 0).join(", ")
                    : text
                onClicked: {
                    triggered()
                    root.activate(key)
                }
                background: Rectangle {
                    radius: AppTheme.menuItemRadius
                    color: row.current ? AppTheme.menuHighlight
                         : row.hovered && row.enabled ? AppTheme.hover : "transparent"
                }
                contentItem: RowLayout {
                    spacing: AppTheme.menuIconGap
                    StormNode {
                        visible: row.key !== "more"
                        Layout.alignment: row.entry ? Qt.AlignTop : Qt.AlignVCenter
                        size: 16
                        complete: row.radioSelected
                        iconName: row.radioSelected ? "check" : ""
                    }
                    Label {
                        visible: !row.entry
                        Layout.fillWidth: true
                        text: row.text
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightMedium
                        color: row.enabled ? row.ink : AppTheme.stormTextFaint
                    }
                    Avatar {
                        visible: row.entry !== null
                        Layout.alignment: Qt.AlignTop
                        size: AppTheme.scaled(24)
                        mxc: row.entry ? row.entry.rootSenderAvatarMxc || "" : ""
                        name: row.senderName
                        colorKey: row.entry ? row.entry.rootSender || "" : ""
                    }
                    ColumnLayout {
                        visible: row.entry !== null
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: 1
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing6
                            Label {
                                objectName: "composerThreadRowSender"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: row.senderName
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                font.pixelSize: AppTheme.textBody
                                font.weight: AppTheme.weightStrong
                                color: row.ink
                            }
                            Label {
                                objectName: "composerThreadRowTime"
                                text: row.activity
                                textFormat: Text.PlainText
                                font.pixelSize: AppTheme.textMeta
                                color: row.quietInk
                            }
                        }
                        Label {
                            objectName: "composerThreadRowPreview"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: row.preview
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            elide: Text.ElideRight
                            maximumLineCount: 2
                            font.pixelSize: AppTheme.textBody
                            color: row.ink
                        }
                        Label {
                            objectName: "composerThreadRowReplies"
                            visible: text.length > 0
                            text: row.replies
                            textFormat: Text.PlainText
                            font.pixelSize: AppTheme.textMeta
                            color: row.quietInk
                        }
                    }
                }
            }
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            SmoothWheelArea {}
        }

        Label {
            objectName: "composerThreadListState"
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.menuItemPadding + 6
            Layout.rightMargin: AppTheme.menuItemPadding
            Layout.bottomMargin: AppTheme.spacing6
            visible: text.length > 0
            text: root.pane.thread.listFailed ? qsTr("Could not load threads.")
                : root.threads.length === 0
                  ? (root.pane.thread.listLoading ? qsTr("Loading threads…")
                                                  : qsTr("No recent threads"))
                : root.query !== "" && root.canLoadMore
                  ? qsTr("Older threads are not loaded yet.")
                : root.foundThreads.length === 0 ? qsTr("No threads match your search.") : ""
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            font.pixelSize: AppTheme.textMeta
            color: AppTheme.stormTextMuted
        }
    }
}
