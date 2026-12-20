import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "savedMessagesDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    property int editingRows: 0
    closePolicy: root.editingRows > 0 ? Popup.CloseOnEscape : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)
    parent: Overlay.overlay
    width: Math.min(620, parent ? parent.width - AppTheme.spacing24 * 2 : 620)
    height: Math.min(640, parent ? parent.height - AppTheme.spacing24 * 2 : 640)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var saved: app.savedMessages
    readonly property bool hasFilters: !!saved
        && (saved.query !== "" || saved.roomFilter !== "" || saved.typeFilter !== "" || saved.collectionFilter !== "")
    readonly property string scopeText: {
        if (!saved)
            return ""
        var parts = []
        if (saved.roomFilter !== "") {
            var rooms = saved.rooms || []
            var roomName = ""
            for (var i = 0; i < rooms.length; ++i)
                if (rooms[i].roomId === saved.roomFilter)
                    roomName = rooms[i].name
            parts.push(qsTr("Room: %1").arg(roomName || saved.roomFilter))
        }
        if (saved.typeFilter === "text")
            parts.push(qsTr("Text only"))
        else if (saved.typeFilter === "media")
            parts.push(qsTr("Media only"))
        if (saved.collectionFilter !== "")
            parts.push(saved.collectionFilter)
        if (saved.query !== "")
            parts.push(qsTr("Search: %1").arg(saved.query))
        return parts.join(" \u2192 ")
    }
    function openPanel() {
        root.open()
    }
    onOpened: {
        if (saved) saved.refreshPreviews()
        root.scheduleResolve()
        searchField.forceActiveFocus(Qt.PopupFocusReason)
    }
    onClosed: if (saved) saved.pauseResolving()
    function scheduleResolve() {
        Qt.callLater(root.resolveShownRows)
    }
    function resolveShownRows() {
        if (!root.opened || !root.saved)
            return
        var top = savedList.contentY
        var bottom = top + Math.max(0, savedList.height - 1)
        var first = savedList.indexAt(0, top)
        if (first < 0)
            first = savedList.indexAt(0, top + savedList.spacing)
        var last = savedList.indexAt(0, bottom)
        if (last < 0)
            last = savedList.indexAt(0, bottom - savedList.spacing)
        if (last < 0 && savedList.contentHeight <= savedList.height)
            last = savedList.count - 1
        first = Math.max(0, first)
        last = Math.max(first, last)
        root.saved.resolveVisible(first, last)
    }
    Connections {
        target: root.saved
        function onChanged() {
            if (root.opened)
                root.scheduleResolve()
        }
    }
    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }
    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("Saved messages")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            Item { Layout.fillWidth: true }
            Label {
                text: root.saved ? String(root.saved.count) : ""
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
            }
            AppButton {
                objectName: "undoSavedMessageRemoval"
                storm: true
                kind: "ghost"
                size: "sm"
                text: qsTr("Undo remove")
                visible: root.saved && root.saved.undoAvailable
                onClicked: root.saved.undoRemove()
            }
            IconButton {
                storm: true
                iconName: "close"
                size: "sm"
                Accessible.name: qsTr("Close")
                onClicked: root.close()
            }
        }
        Label {
            Layout.fillWidth: true
            text: root.saved ? root.saved.capacityNotice : ""
            visible: text.length > 0
            wrapMode: Text.Wrap
            color: AppTheme.stormTextMuted
        }
        TextField {
            id: searchField
            objectName: "savedMessagesSearch"
            Layout.fillWidth: true
            placeholderText: qsTr("Filter saved messages")
            text: root.saved ? root.saved.query : ""
            onTextEdited: if (root.saved) root.saved.query = text
            Keys.onPressed: (event) => {
                if (!event.matches(StandardKey.Copy)
                        && !event.matches(StandardKey.Cut))
                    return
                if (searchField.selectedText.length > 0) {
                    if (event.matches(StandardKey.Cut))
                        searchField.cut()
                    else
                        searchField.copy()
                    if (typeof app !== "undefined"
                            && typeof app.noteClipboardCopy === "function")
                        app.noteClipboardCopy()
                    event.accepted = true
                }
            }
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            AppComboBox {
                objectName: "savedMessagesRoomFilter"
                Layout.fillWidth: true
                textRole: "name"
                valueRole: "roomId"
                model: [{ roomId: "", name: qsTr("All rooms") }]
                       .concat(root.saved ? root.saved.rooms : [])
                currentIndex: {
                    var selected = root.saved ? root.saved.roomFilter : ""
                    for (var i = 0; i < count; ++i)
                        if (valueAt(i) === selected) return i
                    return 0
                }
                onActivated: if (root.saved)
                    root.saved.roomFilter = currentValue
            }
            SegmentedControl {
                objectName: "savedMessagesTypeFilter"
                storm: true
                dense: true
                model: [
                    { value: "", label: qsTr("All") },
                    { value: "text", label: qsTr("Text") },
                    { value: "media", label: qsTr("Media") },
                    { value: "links", label: qsTr("Links") }
                ]
                current: root.saved ? root.saved.typeFilter : ""
                onActivated: (value) => {
                    if (root.saved) root.saved.typeFilter = value
                }
            }
        }
        RowLayout {
            Layout.fillWidth: true
            visible: root.saved && root.saved.collectionNames.length > 0
            AppComboBox {
                objectName: "savedMessagesCollectionFilter"
                Layout.fillWidth: true
                storm: true
                model: [qsTr("All collections")]
                       .concat(root.saved ? root.saved.collectionNames : [])
                currentIndex: {
                    var selected = root.saved ? root.saved.collectionFilter : ""
                    for (var i = 1; i < count; ++i)
                        if (textAt(i) === selected) return i
                    return 0
                }
                onActivated: if (root.saved)
                    root.saved.collectionFilter = currentIndex === 0
                        ? "" : textAt(currentIndex)
            }
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.hasFilters
            Label {
                objectName: "savedMessagesScope"
                Layout.fillWidth: true
                text: root.scopeText
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
            }
            AppButton {
                objectName: "savedMessagesResetFilters"
                storm: true
                kind: "ghost"
                size: "sm"
                text: qsTr("Reset filters")
                onClicked: if (root.saved) root.saved.clearFilters()
            }
        }
        Label {
            objectName: "savedMessagesError"
            visible: root.saved && root.saved.error !== ""
            text: root.saved ? root.saved.error : ""
            color: AppTheme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            objectName: "savedMessagesMetaError"
            visible: text.length > 0
            text: root.saved ? root.saved.metaError : ""
            color: AppTheme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        AppButton {
            visible: root.saved && root.saved.supported
                     && !root.saved.loaded && root.saved.error !== ""
            storm: true
            kind: "secondary"
            size: "sm"
            text: qsTr("Retry loading")
            onClicked: root.saved.refresh()
        }
        Label {
            visible: root.saved && root.saved.supported
                     && !root.saved.loaded && root.saved.error === ""
            text: qsTr("Loading saved messages…")
            color: AppTheme.stormTextMuted
        }
        Label {
            visible: root.saved && !root.saved.supported
            text: qsTr("Saved messages are unavailable on this backend.")
            color: AppTheme.stormTextMuted
            wrapMode: Text.WordWrap
        }
        Label {
            visible: root.saved && root.saved.loaded && savedList.count === 0
            Layout.fillWidth: true
            Layout.topMargin: AppTheme.spacing24
            horizontalAlignment: Text.AlignHCenter
            color: AppTheme.stormTextMuted
            wrapMode: Text.WordWrap
            text: root.saved && root.saved.count > 0
                  ? (root.hasFilters
                     ? qsTr("No saved messages match these filters. %n saved message(s) are hidden by them.", "",
                            root.saved.count)
                     : qsTr("No saved messages match these filters."))
                  : qsTr("No saved messages yet. Use Save message on a message to add one.")
        }
        RowLayout {
            Layout.fillWidth: true
            visible: root.saved && (root.saved.query !== "" || root.saved.typeFilter !== "")
                     && root.saved.unsearchedCount > 0
            Label {
                objectName: "savedMessagesSearchCoverage"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: !root.saved ? ""
                      : root.saved.searchLoading
                        ? qsTr("Loading %n more saved message(s) to search…", "",
                               root.saved.unsearchedCount)
                        : qsTr("%n saved message(s) not loaded, so this filter cannot search them.",
                               "", root.saved.unsearchedCount)
            }
            AppButton {
                objectName: "savedMessagesSearchLoadToggle"
                visible: root.saved && (root.saved.searchLoading || root.saved.searchPaused)
                storm: true
                kind: "ghost"
                size: "sm"
                text: root.saved && root.saved.searchLoading ? qsTr("Stop") : qsTr("Load all")
                onClicked: root.saved.searchPaused = root.saved.searchLoading
            }
        }
        AppButton {
            objectName: "savedMessagesClearFilters"
            visible: root.saved && root.saved.loaded && root.saved.count > 0
                     && savedList.count === 0
            Layout.alignment: Qt.AlignHCenter
            storm: true
            kind: "secondary"
            size: "sm"
            text: qsTr("Clear filters")
            onClicked: root.saved.clearFilters()
        }
        ListView {
            id: savedList
            objectName: "savedMessagesList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: AppTheme.spacing4
            model: root.saved ? root.saved.entries : []
            activeFocusOnTab: true
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Saved messages")
            Keys.onReturnPressed: openCurrent()
            Keys.onEnterPressed: openCurrent()
            function openCurrent() {
                if (currentItem) currentItem.openEvent()
            }
            ScrollBar.vertical: ScrollBar { }
            onContentYChanged: root.scheduleResolve()
            onHeightChanged: root.scheduleResolve()
            delegate: Rectangle {
                id: savedRow
                required property int index
                required property var modelData
                property bool editing: false
                onEditingChanged: root.editingRows += editing ? 1 : -1
                Component.onDestruction: if (editing) root.editingRows -= 1
                width: savedList.width
                implicitHeight: savedContent.implicitHeight + AppTheme.spacing12 * 2
                radius: AppTheme.radiusTile
                color: AppTheme.stormInset
                border.width: savedRow.ListView.isCurrentItem && savedList.activeFocus ? 2 : 1
                border.color: AppTheme.stormBorder
                function openEvent() {
                    if (!root.saved) return
                    savedList.currentIndex = index
                    root.saved.open(modelData.roomId, modelData.eventId)
                    root.close()
                }
                Accessible.role: Accessible.Grouping
                Accessible.name: modelData.roomName + ", "
                    + (modelData.available ? modelData.preview
                       : modelData.failed ? qsTr("Message could not be loaded")
                       : modelData.resolved ? qsTr("Message unavailable or redacted")
                                            : qsTr("Loading message"))
                RowLayout {
                    id: savedContent
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing12
                    spacing: AppTheme.spacing8
                    Icon { name: "bookmark"; size: 18; color: AppTheme.stormText }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing2
                        RowLayout {
                            Layout.fillWidth: true
                            Label {
                                text: modelData.roomName
                                textFormat: Text.PlainText
                                color: AppTheme.stormText
                                font.weight: AppTheme.weightStrong
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                            }
                            Label {
                                text: Qt.locale(AppLocale.name).toString(
                                    new Date(modelData.savedAtMs), Locale.ShortFormat)
                                textFormat: Text.PlainText
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                            }
                        }
                        Label {
                            text: modelData.available
                                  ? (modelData.senderName
                                      ? modelData.senderName + ": " : "")
                                    + modelData.preview
                                  : modelData.failed
                                    ? qsTr("Message could not be loaded")
                                  : modelData.resolved
                                    ? qsTr("Message unavailable or redacted")
                                    : qsTr("Loading message…")
                            textFormat: Text.PlainText
                            color: AppTheme.stormTextMuted
                            Layout.fillWidth: true
                            elide: Text.ElideRight
                            maximumLineCount: 2
                        }
                        Label {
                            visible: modelData.threadRootId !== ""
                            text: qsTr("In a thread")
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            visible: (modelData.collections
                                      && modelData.collections.length > 0)
                                     || modelData.note.length > 0
                            spacing: AppTheme.spacing4
                            Repeater {
                                model: modelData.collections || []
                                Rectangle {
                                    implicitWidth: tagLabel.implicitWidth
                                                   + AppTheme.spacing4 * 2
                                    implicitHeight: tagLabel.implicitHeight
                                                    + AppTheme.spacing4 * 2
                                    radius: AppTheme.radiusSm
                                    color: AppTheme.stormSelection
                                    Label {
                                        id: tagLabel
                                        anchors.centerIn: parent
                                        text: modelData
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.textMeta
                                    }
                                }
                            }
                            Label {
                                visible: modelData.note.length > 0
                                text: modelData.note
                                textFormat: Text.PlainText
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                                elide: Text.ElideRight
                                maximumLineCount: 2
                                Layout.fillWidth: true
                            }
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            visible: savedRow.editing
                            spacing: AppTheme.spacing4
                            AppTextField {
                                id: collectionsField
                                objectName: "savedMessageCollectionsField"
                                Layout.fillWidth: true
                                storm: true
                                placeholderText: qsTr("Collections, separated by commas")
                            }
                            AppTextField {
                                id: noteField
                                objectName: "savedMessageNoteField"
                                Layout.fillWidth: true
                                storm: true
                                placeholderText: qsTr("Note (stored on this device)")
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                Item { Layout.fillWidth: true }
                                AppButton {
                                    storm: true
                                    kind: "ghost"
                                    size: "sm"
                                    text: qsTr("Cancel")
                                    onClicked: savedRow.editing = false
                                }
                                AppButton {
                                    objectName: "savedMessageMetaSave"
                                    storm: true
                                    kind: "primary"
                                    size: "sm"
                                    text: qsTr("Save")
                                    onClicked: {
                                        // setCollectionsFor can rebuild the list and destroy this delegate mid-handler
                                        var store = root.saved
                                        var roomId = modelData.roomId
                                        var eventId = modelData.eventId
                                        var tags = collectionsField.text.split(",")
                                        var note = noteField.text
                                        savedRow.editing = false
                                        store.setNoteFor(roomId, eventId, note)
                                        store.setCollectionsFor(roomId, eventId, tags)
                                    }
                                }
                            }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing8
                            visible: (modelData.linkUrl || "").length > 0
                            Label {
                                objectName: "savedMessageLinkState"
                                text: modelData.linkRead
                                      ? qsTr("Read") : qsTr("Unread")
                                color: modelData.linkRead
                                       ? AppTheme.stormTextMuted : AppTheme.link
                                font.pixelSize: AppTheme.textMeta
                            }
                            Label {
                                text: modelData.linkUrl || ""
                                textFormat: Text.PlainText
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            AppButton {
                                objectName: "savedMessageToggleLinkRead"
                                storm: true
                                kind: "ghost"
                                size: "sm"
                                text: modelData.linkRead
                                      ? qsTr("Mark unread") : qsTr("Mark read")
                                Accessible.name: text
                                onClicked: root.saved.setLinkRead(
                                               modelData.roomId,
                                               modelData.eventId,
                                               !modelData.linkRead)
                            }
                            AppButton {
                                objectName: "savedMessageOpenLink"
                                storm: true
                                kind: "ghost"
                                size: "sm"
                                text: qsTr("Open link")
                                Accessible.name: qsTr("Open link in browser")
                                onClicked: root.saved.openLink(modelData.roomId,
                                                               modelData.eventId)
                            }
                        }
                    }
                    AppButton {
                        objectName: "savedMessageRetryPreview"
                        visible: modelData.failed === true
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: qsTr("Retry")
                        Accessible.name: qsTr("Retry loading saved message")
                        onClicked: root.saved.retryPreview(modelData.roomId,
                                                           modelData.eventId)
                    }
                    AppButton {
                        objectName: "savedMessageMetaButton"
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: qsTr("Tags & note")
                        Accessible.name: qsTr("Edit tags and note")
                        onClicked: {
                            if (!savedRow.editing) {
                                collectionsField.text =
                                    (modelData.collections || []).join(", ")
                                noteField.text = modelData.note || ""
                            }
                            savedRow.editing = !savedRow.editing
                        }
                    }
                    AppButton {
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: qsTr("Open")
                        Accessible.name: qsTr("Open saved message")
                        onClicked: savedRow.openEvent()
                    }
                    IconButton {
                        storm: true
                        iconName: "forum"
                        size: "sm"
                        visible: modelData.threadRootId !== ""
                        Accessible.name: qsTr("Open thread root in room")
                        ToolTip.text: qsTr("Open thread root in room")
                        ToolTip.visible: hovered
                        onClicked: {
                            root.saved.openRoot(modelData.roomId, modelData.eventId)
                            root.close()
                        }
                    }
                    IconButton {
                        storm: true
                        iconName: "home"
                        size: "sm"
                        Accessible.name: qsTr("Open room")
                        ToolTip.text: qsTr("Open room")
                        ToolTip.visible: hovered
                        onClicked: {
                            root.saved.openRoom(modelData.roomId)
                            root.close()
                        }
                    }
                    IconButton {
                        storm: true
                        iconName: "close"
                        size: "sm"
                        enabled: root.saved && !root.saved.busy
                        Accessible.name: qsTr("Remove saved message")
                        onClicked: root.saved.remove(modelData.roomId, modelData.eventId)
                    }
                }
            }
        }
    }
}
