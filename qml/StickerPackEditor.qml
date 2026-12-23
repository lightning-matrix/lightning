import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "stickerPackEditor"
    title: qsTr("Manage pack")

    property var stickers: null
    property string packId: ""
    property string packName: ""
    property bool canManage: false
    property Item restoreTo: null

    property string notice: ""
    property bool noticeIsError: false

    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    readonly property real nominalHeight: 520
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.max(AppTheme.spacing24,
                         Math.round((parent.height - nominalHeight) / 2)) : 0
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)

    function openFor(id, name, manageable) {
        if (root.stickers)
            root.stickers.editorPackId = id
        root.info = root.stickers ? root.stickers.packInfo(id) : ({})
        root.base = root.stickers ? root.stickers.packImageMap(id) : ({})
        root.packId = id
        root.packName = name
        root.canManage = manageable
        root.notice = ""
        root.noticeIsError = false
        nameField.text = name
        renamingKey = null
        describingKey = null
        confirmingMigrate = false
        confirmingDelete = false
        confirmingRemove = false
        removeRequested = false
        removingKey = null
        open()
    }

    onClosed: {
        if (root.stickers)
            root.stickers.editorPackId = ""
        if (restoreTo)
            restoreTo.forceActiveFocus(Qt.TabFocusReason)
    }

    /// The image whose Remove was pressed once, by its EXACT key (`null` when
    /// none: "" is itself a key a malformed pack can hold); the second press
    /// removes it.
    property var removingKey: null

    property var renamingKey: null
    property var describingKey: null
    property var info: ({})
    property var base: ({})
    readonly property var remoteChange: root.visible && root.stickers
        && root.stickers.revision >= 0 && !root.ownEditPending
        && !root.transferring
        ? root.stickers.comparePack(root.packId, root.base) : ({ any: false })
    property bool ownEditPending: false
    readonly property bool isStable: !!root.info && root.info.namespace === "stable"
                                     && root.packId !== "user"
    property string renameProblem: ""
    /// Deleting a pack takes two clicks and the second says what is destroyed.
    /// Not undoable: Matrix has no delete verb for either store, so the pack is
    /// emptied and its name dropped.
    property bool confirmingDelete: false
    property bool confirmingRemove: false
    property bool removeRequested: false
    property bool confirmingMigrate: false
    property bool homeUnavailable: false

    readonly property bool isRoomPack: !!root.info && root.info.source === "room"
    readonly property int stagedCount: root.stickers && root.isRoomPack
        && root.stickers.revision >= 0
        ? root.stickers.roomPackEditCount(root.packId) : 0
    readonly property string sharedRoomName: {
        var id = root.info ? root.info.roomId : ""
        var room = id && typeof app !== "undefined" && app && app.roomList
                   ? app.roomList.findRoom(id) : null
        return room && room.name ? room.name : qsTr("this room")
    }

    function applyPackName(name) {
        if (root.isRoomPack)
            root.stickers.stageRoomPackEdit(root.packId, "set_name", name, "")
        else
            root.stickers.renamePack(root.packId, name)
    }
    function applyPackUsage(usage) {
        if (root.isRoomPack)
            root.stickers.stageRoomPackEdit(root.packId, "set_usage", usage, "")
        else
            root.stickers.setPackUsage(root.packId, usage)
    }
    function applyRenameImage(from, to) {
        if (root.isRoomPack) {
            root.stickers.stageRoomPackEdit(root.packId, "rename_image", from, to)
            root.renamingKey = null
        } else {
            root.stickers.renameImageInPack(root.packId, from, to)
        }
    }
    function applyImageDescription(key, body) {
        if (root.isRoomPack) {
            root.stickers.stageRoomPackEdit(root.packId, "set_body", key, body)
            root.describingKey = null
        } else {
            root.stickers.setImageDescription(root.packId, key, body)
        }
    }
    function applyRemoveImage(key) {
        if (root.isRoomPack) {
            root.stickers.stageRoomPackEdit(root.packId, "remove_image", key, "")
            root.removingKey = null
        } else {
            root.stickers.removeImageFromPack(root.packId, key)
        }
    }
    function applyUploads(selectedFiles) {
        if (root.isRoomPack)
            root.stickers.stageRoomPackUploads(root.packId, selectedFiles)
        else
            root.stickers.uploadImagesToPack(root.packId, selectedFiles)
    }

    Connections {
        target: root.stickers
        function onTransferFinished(kind, ok, category, added, skipped, failed, name,
                                    unconfirmed, cancelled) {
            if (kind === "emoji" || !root.visible)
                return
            // Our own "Add images" wrote the pack once per image: like an own
            // edit, it is not "changed elsewhere" (live run 2026-10-26 showed
            // "changed elsewhere (4 added)" for the user's own upload).
            if (kind === "upload") {
                root.ownEditPending = true
                rebaseTimer.restart()
            }
            root.noticeIsError = !ok && category !== "cancelled"
            root.notice = root.stickers.transferMessage(
                kind, ok, category, added, skipped, failed, name, unconfirmed || 0,
                cancelled || 0)
        }
    }

    NativeFileDialog {
        id: exportDialog
        purpose: "stickerpack"
        fileMode: "save"
        title: qsTr("Export pack")
        currentFolder: app.defaultFileDialogFolder()
        nameFilters: [qsTr("Sticker pack (*.zip)")]
        onAccepted: {
            root.notice = ""
            root.stickers.exportPack(root.packId, selectedFile)
        }
    }
    NativeFileDialog {
        id: addImagesDialog
        purpose: "stickerpack"
        fileMode: "openMany"
        title: qsTr("Add images to this pack")
        currentFolder: app.defaultFileDialogFolder()
        nameFilters: [ImageFormats.nameFilter(qsTr("Images (*.png *.jpg *.jpeg *.webp *.gif)"))]
        onAccepted: root.applyUploads(selectedFiles)
    }
    NativeFileDialog {
        id: importDialog
        purpose: "stickerpack"
        fileMode: "open"
        title: qsTr("Import a sticker pack")
        currentFolder: app.defaultFileDialogFolder()
        nameFilters: [qsTr("Sticker pack (*.zip)")]
        onAccepted: root.stickers.importPack(selectedFile)
    }

    Connections {
        target: root.stickers
        function onMigrationFinished(ok, category, detail) {
            root.noticeIsError = !ok
            root.homeUnavailable = !ok && category === "home_unavailable"
            if (ok)
                root.notice = qsTr("Copied into %n standard pack(s) and turned "
                                   + "on everywhere. Your older pack is still "
                                   + "here.", "", detail.packs)
            else if (detail && detail.packs > 0)
                root.notice = qsTr("Partly done: %n pack(s) were written but "
                                   + "not all steps finished. Try again to "
                                   + "complete it; nothing is copied twice.",
                                   "", detail.packs)
            else if (category === "forbidden")
                root.notice = qsTr("Your server did not allow creating the "
                                   + "room. Your older pack still works.")
            else if (category === "home_unavailable")
                root.notice = qsTr("You left the room that held your "
                                   + "standard packs. Rejoin it to keep "
                                   + "using it, or start a new pack room.")
            else if (category === "no_images")
                root.notice = qsTr("There is nothing to copy yet.")
            else
                root.notice = qsTr("That did not work. Your older pack is "
                                   + "unchanged; try again later.")
        }
        function onEditFinished(ok, category, shortcode) {
            const removed = root.removeRequested
            root.removeRequested = false
            root.ownEditPending = ok
            if (ok)
                rebaseTimer.restart()
            root.renamingKey = null
            root.describingKey = null
            root.removingKey = null
            root.confirmingDelete = false
            root.confirmingRemove = false
            root.noticeIsError = !ok
            if (ok && removed) {
                root.close()
                return
            }
            if (ok) {
                root.notice = qsTr("Saved.")
                return
            }
            if (category === "shortcode_taken")
                root.notice = qsTr("That name is already used in this pack.")
            else if (category === "invalid_shortcode")
                root.notice = qsTr("That name cannot be used.")
            else if (category === "not_found")
                root.notice = qsTr("That is no longer in the pack.")
            else if (category === "forbidden")
                root.notice = qsTr("You do not have permission to change "
                                   + "this room's pack.")
            else
                root.notice = qsTr("That change could not be saved.")
        }
    }


    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.canManage
            AppTextField {
                storm: true
                id: nameField
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                placeholderText: qsTr("Pack name")
                enabled: !root.busy
            }
            AppButton {
                storm: true
                text: qsTr("Rename")
                size: "sm"
                enabled: !root.busy && nameField.text !== root.packName
                onClicked: root.applyPackName(nameField.text)
            }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: root.canManage && root.packId !== "user"
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Leave the name empty to use the default — for a "
                       + "room's pack that is the room's own name.")
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.canManage && root.isStable
            Label {
                text: qsTr("Use as")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
            }
            AppComboBox {
                storm: true
                id: usageBox
                objectName: "stickerPackUsageBox"
                implicitWidth: 180
                textRole: "label"
                valueRole: "value"
                model: [ { label: qsTr("Emoji and stickers"), value: "both" },
                         { label: qsTr("Emoji only"), value: "emoticon" },
                         { label: qsTr("Stickers only"), value: "sticker" } ]
                Accessible.name: qsTr("What the pack is for")
                enabled: !root.busy
                onActivated: root.applyPackUsage(currentValue)
            }
        }
        Label {
            objectName: "stickerPackFormatNote"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: !!root.info && root.info.namespace === "legacy"
                     && root.packId !== "user"
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("This pack uses an older format. Changes are saved in "
                       + "that format so older apps keep working.")
        }

        ColumnLayout {
            objectName: "stickerPackMigrateBox"
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            visible: root.packId === "user"
            readonly property var preview: root.stickers && root.packId === "user"
                && root.stickers.revision >= 0
                ? root.stickers.userPackMigrationPreview() : ({})
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("This is your older-format pack. You can copy it "
                           + "into standard packs that other apps and your "
                           + "other devices understand. The first time, this "
                           + "creates a private room named \"My emoji and "
                           + "stickers\" to hold them. This pack is kept.")
            }
            Label {
                objectName: "stickerPackMigratePreview"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                visible: root.confirmingMigrate
                color: AppTheme.stormText
                font.pixelSize: AppTheme.settingsHintSize
                text: {
                    var p = parent.preview || {}
                    var parts = []
                    if (p.emoji > 0)
                        parts.push(qsTr("%n emoji-only image(s)", "", p.emoji))
                    if (p.stickers > 0)
                        parts.push(qsTr("%n sticker-only image(s)", "", p.stickers))
                    if (p.both > 0)
                        parts.push(qsTr("%n image(s) used as both", "", p.both))
                    var text = qsTr("New packs: %1.").arg(parts.join(", "))
                    if (p.invalid > 0)
                        text += " " + qsTr("%n image(s) with invalid names stay "
                                           + "here until renamed.", "", p.invalid)
                    return text
                }
            }
            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    storm: true
                    objectName: "stickerPackMigrateButton"
                    text: root.confirmingMigrate ? qsTr("Copy into standard packs")
                                                 : qsTr("Move to standard packs…")
                    kind: root.confirmingMigrate ? "primary" : "ghost"
                    size: "sm"
                    enabled: !root.busy && !root.transferring
                             && root.stickers && !root.stickers.migrating
                    onClicked: {
                        if (root.confirmingMigrate) {
                            root.confirmingMigrate = false
                            root.stickers.migrateUserPack()
                        } else {
                            root.confirmingMigrate = true
                        }
                    }
                }
                AppButton {
                    storm: true
                    objectName: "stickerPackStartNewHomeButton"
                    visible: root.homeUnavailable && !root.confirmingMigrate
                    text: qsTr("Start a new pack room")
                    kind: "ghost"
                    size: "sm"
                    enabled: !root.busy && root.stickers && !root.stickers.migrating
                    onClicked: {
                        root.homeUnavailable = false
                        root.stickers.migrateUserPack(true)
                    }
                }
                AppButton {
                    storm: true
                    visible: root.confirmingMigrate
                    text: qsTr("Cancel")
                    size: "sm"
                    onClicked: root.confirmingMigrate = false
                }
            }
        }

        Rectangle {
            objectName: "stickerPackChangedElsewhere"
            Layout.fillWidth: true
            visible: !!root.remoteChange && root.remoteChange.any === true
            color: AppTheme.hover
            radius: AppTheme.radiusControl
            implicitHeight: changedRow.implicitHeight + AppTheme.spacing8 * 2
            RowLayout {
                id: changedRow
                anchors.fill: parent
                anchors.margins: AppTheme.spacing8
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.settingsHintSize
                    text: {
                        var c = root.remoteChange || {}
                        var parts = []
                        if (c.added && c.added.length > 0)
                            parts.push(qsTr("%n added", "", c.added.length))
                        if (c.removed && c.removed.length > 0)
                            parts.push(qsTr("%n removed", "", c.removed.length))
                        if (c.changed && c.changed.length > 0)
                            parts.push(qsTr("%n changed", "", c.changed.length))
                        return qsTr("This pack was changed elsewhere while you "
                                    + "had it open (%1). The list shows the "
                                    + "latest version; your next change applies "
                                    + "to it.").arg(parts.join(", "))
                    }
                }
                AppButton {
                    storm: true
                    objectName: "stickerPackChangedOk"
                    text: qsTr("Got it")
                    kind: "ghost"
                    size: "sm"
                    onClicked: root.base = root.stickers.packImageMap(root.packId)
                }
            }
        }

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: !root.canManage
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
            text: qsTr("This pack belongs to a room, and you do not have "
                       + "permission to change it here.")
        }

        Label {
            objectName: "stickerPackEditorNotice"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            visible: root.notice.length > 0
            text: root.notice
            color: root.noticeIsError ? AppTheme.danger : AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }

        RowLayout {
            objectName: "stickerPackRoomSaveRow"
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.isRoomPack && root.canManage

            Label {
                objectName: "stickerPackRoomSaveState"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.noticeIsError ? AppTheme.danger : AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: root.busy
                      ? qsTr("Saving to %1…").arg(root.sharedRoomName)
                      : root.stagedCount > 0
                      ? qsTr("%n unsaved change(s)", "", root.stagedCount)
                      : qsTr("Changes are saved to %1 when you press Save.")
                            .arg(root.sharedRoomName)
            }
            AppButton {
                storm: true
                objectName: "stickerPackRoomSaveButton"
                text: qsTr("Save")
                kind: "primary"
                size: "sm"
                enabled: !root.busy && root.stagedCount > 0
                onClicked: root.stickers.saveRoomPackEdits(root.packId)
            }
            AppButton {
                storm: true
                objectName: "stickerPackRoomCancelButton"
                text: qsTr("Cancel")
                size: "sm"
                visible: !root.busy && root.stagedCount > 0
                onClicked: {
                    root.stickers.discardRoomPackEdits(root.packId)
                    root.notice = ""
                    root.noticeIsError = false
                }
            }
        }

        Label {
            objectName: "stickerRenameProblem"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            visible: root.renamingKey !== null
                     && root.renameProblem.length > 0
            text: root.renameProblem
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
        }

        Item {
        Layout.fillWidth: true
        Layout.preferredHeight: 280
        ListView {
            id: imageList
            objectName: "stickerPackEditorList"
            anchors.fill: parent
            clip: true
            model: root.stickers ? root.stickers.editorImages : null
            keyNavigationEnabled: false
            Keys.onPressed: (event) => {
                var page = Math.max(44, imageList.height - 44)
                var maxY = Math.max(0, imageList.contentHeight - imageList.height)
                if (event.key === Qt.Key_PageDown)
                    imageList.contentY = Math.min(maxY, imageList.contentY + page)
                else if (event.key === Qt.Key_PageUp)
                    imageList.contentY = Math.max(0, imageList.contentY - page)
                else if (event.key === Qt.Key_Home)
                    imageList.contentY = 0
                else if (event.key === Qt.Key_End)
                    imageList.contentY = maxY
                else
                    return
                event.accepted = true
            }
            ScrollBar.vertical: AppScrollBar {}
            SmoothWheelArea {}

            delegate: ItemDelegate {
                id: imageRow
                required property int index
                required property string shortcode
                required property string key
                required property bool keyValid
                required property string body
                required property string url
                required property bool isEmoticon
                required property bool isSticker

                function reveal() {
                    ListView.view.positionViewAtIndex(index, ListView.Contain)
                }

                width: ListView.view.width
                height: 44
                hoverEnabled: false
                background: null

                contentItem: RowLayout {
                    spacing: AppTheme.spacing8

                    Image {
                        id: packRowImage
                        Layout.preferredWidth: 28
                        Layout.preferredHeight: 28
                        fillMode: Image.PreserveAspectFit
                        asynchronous: true
                        sourceSize.width: 56
                        // Re-asked when the bytes land (see
                        // EmojiCompletionPopup): mxcImageSource returns empty
                        // on a miss.
                        property int resolveTick: 0
                        source: {
                            var _tick = resolveTick
                            return app.mediaBridge.supported && imageRow.url
                                ? app.mediaBridge.mxcImageSource(imageRow.url, 56)
                                : ""
                        }
                        Connections {
                            target: app.mediaBridge
                            function onMediaCached(cacheKey) {
                                if (cacheKey.endsWith(":" + imageRow.url))
                                    packRowImage.resolveTick++
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 56
                        visible: root.renamingKey !== imageRow.key
                        textFormat: Text.PlainText
                        text: ":" + imageRow.shortcode + ":"
                        color: AppTheme.stormText
                        elide: Label.ElideRight
                    }
                    Label {
                        objectName: "stickerInvalidKeyBadge"
                        visible: !imageRow.keyValid
                                 && root.renamingKey !== imageRow.key
                        textFormat: Text.PlainText
                        text: qsTr("Invalid name")
                        color: AppTheme.stormDanger
                        font.pixelSize: AppTheme.settingsHintSize
                        Accessible.description: qsTr(
                            "This name cannot be typed as a shortcode. "
                            + "Rename it to repair it.")
                    }
                    AppTextField {
                        storm: true
                        id: renameField
                        objectName: "stickerRenameField"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.renamingKey === imageRow.key
                        enabled: visible && !root.busy
                        readonly property string problem:
                            visible && root.stickers
                                ? root.stickers.shortcodeError(
                                      root.packId, imageRow.key, text)
                                : ""
                        color: problem.length > 0 ? AppTheme.danger
                                                  : AppTheme.stormText
                        Accessible.description: problem
                        Binding {
                            target: root
                            property: "renameProblem"
                            value: renameField.problem
                            when: renameField.visible
                        }
                        Keys.onEscapePressed: (event) => {
                            root.renamingKey = null
                            event.accepted = true
                        }
                        onActiveFocusChanged: if (activeFocus) imageRow.reveal()
                        onVisibleChanged: {
                            if (visible) {
                                text = imageRow.keyValid
                                    ? imageRow.key
                                    : root.stickers.sanitizeShortcode(imageRow.key)
                                forceActiveFocus()
                                selectAll()
                            }
                        }
                        onAccepted: if (problem.length === 0)
                            root.applyRenameImage(imageRow.key, text)
                    }

                    AppTextField {
                        storm: true
                        id: describeField
                        objectName: "stickerDescribeField"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.describingKey === imageRow.key
                        enabled: visible && !root.busy
                        placeholderText: qsTr("Describe the image")
                        Accessible.name: qsTr("Image description")
                        Keys.onEscapePressed: (event) => {
                            root.describingKey = null
                            event.accepted = true
                        }
                        onVisibleChanged: {
                            if (visible) {
                                text = imageRow.body === imageRow.key ? "" : imageRow.body
                                forceActiveFocus()
                            }
                        }
                        onAccepted: root.applyImageDescription(
                            imageRow.key, text)
                    }

                    Label {
                        textFormat: Text.PlainText
                        text: imageRow.isEmoticon
                              ? (imageRow.isSticker ? qsTr("Sticker and emoji")
                                                    : qsTr("Emoji"))
                              : qsTr("Sticker")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsHintSize
                    }

                    AppButton {
                        storm: true
                        onActiveFocusChanged: if (activeFocus) imageRow.reveal()
                        text: root.renamingKey === imageRow.key
                              ? qsTr("Save") : qsTr("Rename")
                        kind: "ghost"
                        size: "sm"
                        visible: root.canManage
                        enabled: !root.busy
                                 && (root.renamingKey !== imageRow.key
                                     || renameField.problem.length === 0)
                        onClicked: {
                            if (root.renamingKey === imageRow.key)
                                root.applyRenameImage(
                                    imageRow.key, renameField.text)
                            else
                                root.renamingKey = imageRow.key
                        }
                    }
                    AppButton {
                        storm: true
                        objectName: "stickerDescribeButton"
                        onActiveFocusChanged: if (activeFocus) imageRow.reveal()
                        text: root.describingKey === imageRow.key
                              ? qsTr("Save") : qsTr("Describe")
                        kind: "ghost"
                        size: "sm"
                        visible: root.canManage && root.renamingKey !== imageRow.key
                        enabled: !root.busy
                        Accessible.description: qsTr(
                            "What screen readers and other apps say for this image")
                        onClicked: {
                            if (root.describingKey === imageRow.key)
                                root.applyImageDescription(
                                    imageRow.key, describeField.text)
                            else
                                root.describingKey = imageRow.key
                        }
                    }
                    AppButton {
                        storm: true
                        objectName: "stickerRemoveButton"
                        onActiveFocusChanged: if (activeFocus) imageRow.reveal()
                        readonly property bool armed:
                            root.removingKey === imageRow.key
                        text: armed ? qsTr("Confirm remove") : qsTr("Remove")
                        kind: armed ? "danger" : "ghost"
                        size: "sm"
                        visible: root.canManage
                        enabled: !root.busy
                        onClicked: {
                            if (armed)
                                root.applyRemoveImage(imageRow.key)
                            else
                                root.removingKey = imageRow.key
                        }
                    }
                }
            }
        }

        Label {
            objectName: "stickerPackEditorEmpty"
            anchors.centerIn: parent
            visible: imageList.count === 0
            text: qsTr("This pack has no images.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
        }
        }

        Flow {
            objectName: "stickerPackActions"
            Layout.fillWidth: true
            spacing: AppTheme.spacing8

            AppButton {
                storm: true
                objectName: "stickerPackDeleteButton"
                visible: root.canManage
                text: root.confirmingDelete
                      ? qsTr("Confirm empty")
                      : qsTr("Empty pack")
                kind: root.confirmingDelete ? "danger" : "ghost"
                size: "sm"
                enabled: !root.busy
                onClicked: {
                    root.confirmingRemove = false
                    if (root.confirmingDelete)
                        root.stickers.deletePack(root.packId)
                    else
                        root.confirmingDelete = true
                }
            }
            AppButton {
                storm: true
                objectName: "stickerPackRemoveButton"
                visible: root.canManage && root.packId !== "user"
                text: root.confirmingRemove
                      ? qsTr("Confirm remove")
                      : qsTr("Remove pack")
                kind: root.confirmingRemove ? "danger" : "ghost"
                size: "sm"
                enabled: !root.busy
                onClicked: {
                    root.confirmingDelete = false
                    if (root.confirmingRemove) {
                        root.stickers.removePack(root.packId)
                        root.removeRequested = root.stickers.editing
                    } else {
                        root.confirmingRemove = true
                    }
                }
            }
            AppButton {
                storm: true
                objectName: "stickerPackAddImagesButton"
                visible: root.canManage && root.packId !== "user"
                text: qsTr("Add images…")
                kind: "ghost"
                size: "sm"
                enabled: !root.busy && !root.transferring
                onClicked: addImagesDialog.open()
            }
            AppButton {
                storm: true
                objectName: "stickerPackRetryUploadsButton"
                visible: root.canManage && root.stickers
                         && root.stickers.revision >= 0
                         && root.stickers.failedUploadCount() > 0
                text: qsTr("Retry")
                kind: "ghost"
                size: "sm"
                enabled: !root.busy && !root.transferring
                onClicked: root.stickers.retryFailedUploads()
            }
            AppButton {
                storm: true
                objectName: "stickerPackShareButton"
                visible: root.stickers && root.packId !== "user"
                         && root.stickers.shareLink(root.packId).length > 0
                text: root.shareCopied ? qsTr("Copied") : qsTr("Copy link")
                kind: "ghost"
                size: "sm"
                Accessible.description: qsTr("Copies the pack's room link and "
                                             + "name to share with someone")
                onClicked: {
                    root.shareCopied = root.stickers.copyShareText(root.packId)
                    if (root.shareCopied && typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
                        app.noteClipboardCopy()
                    shareCopiedTimer.restart()
                }
            }
            AppButton {
                storm: true
                objectName: "stickerPackExportButton"
                text: qsTr("Export…")
                kind: "ghost"
                size: "sm"
                enabled: !root.busy && !root.transferring
                         && imageList.count > 0
                onClicked: {
                    exportDialog.currentName =
                        (root.packName.length > 0 ? root.packName : qsTr("sticker-pack"))
                        + ".zip"
                    exportDialog.open()
                }
            }
            AppButton {
                storm: true
                objectName: "stickerPackImportButton"
                visible: root.packId === "user"
                text: qsTr("Import…")
                kind: "ghost"
                size: "sm"
                enabled: !root.busy && !root.transferring
                onClicked: importDialog.open()
            }
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing4
                visible: root.cancellable
                Label {
                    id: exportStatus
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: root.exporting
                          ? qsTr("Exporting pack (%1 of %2)")
                                .arg(root.stickers.transferDone)
                                .arg(root.stickers.transferTotal)
                          : root.uploading
                          ? qsTr("Adding images (%1 of %2)")
                                .arg(root.stickers.transferDone)
                                .arg(root.stickers.transferTotal)
                          : ""
                }
                AppProgressBar {
                    objectName: "stickerPackExportProgress"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    to: root.cancellable ? root.stickers.transferTotal : 1
                    value: root.cancellable ? root.stickers.transferDone : 0
                    Accessible.name: exportStatus.text
                }
            }
            Item {
                Layout.fillWidth: true
                visible: !root.cancellable
            }
            AppBusyIndicator {
                visible: !root.cancellable && (root.busy || root.transferring)
                implicitWidth: 18
                implicitHeight: 18
            }
            AppButton {
                storm: true
                objectName: "stickerPackCancelExportButton"
                visible: root.cancellable
                text: qsTr("Cancel")
                size: "sm"
                onClicked: root.stickers.cancelTransfer()
            }
            AppButton {
                storm: true
                text: qsTr("Done")
                onClicked: root.close()
            }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: root.confirmingDelete
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
            text: root.isStable
                  ? qsTr("This removes every image from the pack for "
                         + "everyone who uses it. Messages already sent keep "
                         + "their images, and the images themselves are not "
                         + "deleted from the server.")
                  : qsTr("This removes every image and the pack's name. It "
                         + "cannot be undone, and for a room's pack everyone "
                         + "in the room loses it.")
        }
        Label {
            objectName: "stickerPackRemoveWarning"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: root.confirmingRemove
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("This deletes the pack from the room for everyone and "
                       + "turns it off for you. Messages already sent keep "
                       + "their images, and the images themselves are not "
                       + "deleted from the server.")
        }
    }

    Timer {
        id: rebaseTimer
        interval: 3000
        onTriggered: {
            if (root.stickers)
                root.base = root.stickers.packImageMap(root.packId)
            root.ownEditPending = false
        }
    }

    property bool shareCopied: false
    Timer {
        id: shareCopiedTimer
        interval: 1500
        onTriggered: root.shareCopied = false
    }

    readonly property bool busy: root.stickers ? root.stickers.editing : false
    readonly property bool transferring:
        root.stickers ? root.stickers.transferring : false
    readonly property bool exporting: root.transferring && root.stickers.transferKind === "export"
    readonly property bool uploading: root.transferring && root.stickers.transferKind === "upload"
    readonly property bool cancellable: root.exporting || root.uploading
}
