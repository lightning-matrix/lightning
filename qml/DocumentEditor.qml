import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "documentEditor"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.NoAutoClose
    parent: Overlay.overlay
    width: Math.min(720, parent ? parent.width - AppTheme.spacing24 * 2 : 720)
    height: Math.min(560, parent ? parent.height - AppTheme.spacing24 * 2 : 560)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property var controller: (typeof app !== "undefined" && app && app.document)
                             ? app.document : null
    property string titleText: ""
    property var versions: []
    property var returnFocusItem: null
    property bool versionsPanelOpen: false
    property bool confirmCloseVisible: false
    readonly property bool undoBlocked: true

    readonly property bool _canEdit: !!controller && controller.canEdit === true
    readonly property string _status: controller ? (controller.status || "") : "unavailable"
    readonly property string _error: controller ? (controller.error || "") : ""
    readonly property bool _appOffline: {
        if (typeof app === "undefined" || !app
                || app.connectionStatus === undefined || app.connectionStatus === "")
            return false
        return app.connectionStatus !== qsTr("Connected")
    }
    readonly property bool hasUnsavedChanges: !!controller
        && (controller.pendingLocalEdits || 0) > 0
    readonly property bool _busy: _status === "creating" || _status === "loading"
                                  || _status === "saving"
    property bool _syncing: false
    property bool _compositionActive: false
    property bool _syncPending: false
    property string _compositionBaseText: ""
    property string _compAreaStartText: ""
    property string _lastSyncedAreaText: ""

    signal saveVersionRequested(string label)

    function statusText() {
        switch (_status) {
        case "shared":
            return qsTr("Shared")
        case "saving":
            return _appOffline ? qsTr("Offline") : qsTr("Saving…")
        case "saved_locally":
            return _appOffline ? qsTr("Offline")
                                : qsTr("Saved on this device")
        case "creating":
            return qsTr("Creating…")
        case "loading":
            return qsTr("Loading…")
        case "failed":
            if (_appOffline
                    && (_error === "queue_write_failed" || _error === "send_failed"))
                return qsTr("Offline")
            return qsTr("Incomplete")
        default:
            return qsTr("Unavailable")
        }
    }

    function detailText() {
        switch (_error) {
        case "unsupported":
            return qsTr("Documents are not available in this build.")
        case "left_room":
            return qsTr("You are no longer a member of this room, so this document is read-only.")
        case "account_retired":
            return qsTr("This document belonged to another account session.")
        case "account_mismatch":
            return qsTr("This document belongs to another account.")
        case "queue_write_failed":
        case "send_failed":
            return qsTr("The last change was not accepted by the send queue.")
        case "change_too_large":
        case "text_too_large":
        case "buffer_full":
            return qsTr("This edit is too large to send.")
        case "invalid_edit":
            return qsTr("This edit was rejected.")
        case "invalid_patch":
            return qsTr("A remote change could not be applied.")
        case "no_root":
            return qsTr("This document has no shared version yet.")
        default:
            return ""
        }
    }

    function spanBetween(before, after) {
        var max = Math.min(before.length, after.length)
        var start = 0
        while (start < max && before.charAt(start) === after.charAt(start))
            ++start
        var suffix = 0
        while (suffix < max - start
               && before.charAt(before.length - 1 - suffix)
                  === after.charAt(after.length - 1 - suffix))
            ++suffix
        if (start > 0 && start < max
                && before.charAt(start - 1) >= "\uD800"
                && before.charAt(start - 1) <= "\uDBFF"
                && before.charAt(start) >= "\uDC00"
                && before.charAt(start) <= "\uDFFF") {
            --start
            if (suffix > 0)
                --suffix
        }
        return {
            start: start,
            deleteCount: before.length - start - suffix,
            inserted: after.substring(start, after.length - suffix)
        }
    }

    function syncFromController() {
        if (!controller)
            return
        if (area.inputMethodComposing || root._compositionActive) {
            root._syncPending = true
            return
        }
        root._syncing = true
        var wanted = controller.text || ""
        if (area.text !== wanted)
            area.text = wanted
        var selStart = Math.max(0, Math.min(controller.selectionStart || 0, area.length))
        var selEnd = Math.max(selStart,
                              Math.min(controller.selectionEnd || 0, area.length))
        if (area.selectionStart !== selStart || area.selectionEnd !== selEnd)
            area.select(selStart, selEnd)
        root._lastSyncedAreaText = wanted
        root._syncing = false
    }

    function reportSelection() {
        if (root._syncing || !root.controller || root._compositionActive
                || area.inputMethodComposing)
            return
        if (typeof root.controller.setSelection !== "function")
            return
        root.controller.setSelection(area.selectionStart, area.selectionEnd)
    }

    function beginCompositionCapture() {
        if (root._compositionActive)
            return
        root._compositionActive = true
        root._compositionBaseText = root.controller
                                    ? (root.controller.text || "")
                                    : root._lastSyncedAreaText
        root._compAreaStartText = root._lastSyncedAreaText
        root._syncPending = false
    }

    function finishComposition() {
        if (!root._compositionActive) {
            root.syncFromController()
            return
        }
        var base = root._compositionBaseText
        var areaStart = root._compAreaStartText
        root._compositionActive = false
        root._compositionBaseText = ""
        root._compAreaStartText = ""
        root._syncPending = false
        if (!root.controller)
            return
        var local = root.spanBetween(areaStart, area.text)
        if (local.deleteCount === 0 && local.inserted.length === 0) {
            root.syncFromController()
            return
        }
        var current = root.controller.text || ""
        var remote = root.spanBetween(base, current)
        var overlap = remote.start < local.start + local.deleteCount
                      && local.start < remote.start + remote.deleteCount
        if (remote.deleteCount === 0 && remote.inserted.length > 0
                && remote.start > local.start
                && remote.start < local.start + local.deleteCount)
            overlap = true
        if (overlap) {
            root.syncFromController()
            return
        }
        var newStart = remote.start + remote.deleteCount <= local.start
                       ? local.start + remote.inserted.length - remote.deleteCount
                       : local.start
        if (newStart < 0 || newStart + local.deleteCount > current.length) {
            root.syncFromController()
            return
        }
        root.controller.applyLocalEdit(newStart, local.deleteCount, local.inserted)
        root.syncFromController()
    }

    function openEditor() {
        root.confirmCloseVisible = false
        root.versionsPanelOpen = false
        open()
        root.syncFromController()
        Qt.callLater(function () {
            if (root.visible)
                area.forceActiveFocus()
        })
    }

    function finishClose() {
        root.confirmCloseVisible = false
        if (controller && typeof controller.close === "function")
            controller.close()
        root.close()
    }

    function requestClose() {
        if (!root.visible)
            return
        if (root.hasUnsavedChanges) {
            root.confirmCloseVisible = true
            Qt.callLater(function () { keepEditingButton.forceActiveFocus() })
            return
        }
        root.finishClose()
    }

    function saveAndClose() {
        if (controller && typeof controller.flush === "function")
            controller.flush()
        if (controller && controller.status === "failed") {
            root.confirmCloseVisible = true
            return
        }
        root.finishClose()
    }

    onClosed: {
        if (returnFocusItem && typeof returnFocusItem.forceActiveFocus === "function")
            returnFocusItem.forceActiveFocus()
    }
    onControllerChanged: root.syncFromController()

    Connections {
        target: root.controller
        ignoreUnknownSignals: true
        function onTextChanged() { root.syncFromController() }
        function onChanged() { root.syncFromController() }
    }

    Shortcut {
        sequence: "Escape"
        context: Qt.WindowShortcut
        enabled: root.visible
        onActivated: root.requestClose()
    }
    Shortcut {
        sequence: "Ctrl+Z"
        context: Qt.WindowShortcut
        enabled: root.visible
        onActivated: {}
    }
    Shortcut {
        sequence: "Ctrl+Shift+Z"
        context: Qt.WindowShortcut
        enabled: root.visible
        onActivated: {}
    }
    Shortcut {
        sequence: "Ctrl+Y"
        context: Qt.WindowShortcut
        enabled: root.visible
        onActivated: {}
    }

    contentItem: ColumnLayout {
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Document editor")
        spacing: AppTheme.spacing12

        Label {
            objectName: "documentEditorTitle"
            Layout.fillWidth: true
            text: root.titleText.length > 0 ? root.titleText : qsTr("Document")
            textFormat: Text.PlainText
            color: AppTheme.stormText
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightStrong
            elide: Label.ElideRight
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            AppBusyIndicator {
                visible: root._busy
                implicitWidth: 16
                implicitHeight: 16
            }
            Label {
                objectName: "documentStatusLabel"
                text: root.statusText()
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "documentVersionsButton"
                text: qsTr("Versions")
                kind: "ghost"
                storm: true
                Accessible.name: qsTr("Versions")
                onClicked: root.versionsPanelOpen = !root.versionsPanelOpen
            }
            AppButton {
                objectName: "documentCloseButton"
                text: qsTr("Close")
                kind: "ghost"
                storm: true
                Accessible.name: qsTr("Close document")
                onClicked: root.requestClose()
            }
        }
        Label {
            objectName: "documentDetailLabel"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: root.detailText()
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        TextArea {
            id: area
            objectName: "documentEditorArea"
            Layout.fillWidth: true
            Layout.fillHeight: true
            textFormat: TextEdit.PlainText
            wrapMode: TextArea.Wrap
            readOnly: !root._canEdit
            Accessible.name: qsTr("Document text")
            placeholderText: qsTr("Start writing…")
            color: AppTheme.stormText
            selectionColor: AppTheme.stormSelection
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textBody
            background: Rectangle {
                color: AppTheme.stormInset
                border.color: area.activeFocus ? AppTheme.stormBorderStrong
                                               : AppTheme.stormFieldBorder
                border.width: area.activeFocus ? 2 : 1
                radius: AppTheme.radiusMd
            }
            Keys.onShortcutOverride: (event) => {
                if ((event.modifiers & (Qt.ControlModifier | Qt.MetaModifier)) !== 0
                        && (event.key === Qt.Key_Z || event.key === Qt.Key_Y))
                    event.accepted = true
            }
            onCursorPositionChanged: root.reportSelection()
            onSelectionStartChanged: root.reportSelection()
            onSelectionEndChanged: root.reportSelection()
            onInputMethodComposingChanged: {
                if (area.inputMethodComposing)
                    root.beginCompositionCapture()
                else
                    root.finishComposition()
            }
            onTextChanged: {
                if (root._syncing || !root.controller)
                    return
                if (area.inputMethodComposing) {
                    root.beginCompositionCapture()
                    return
                }
                if (root._compositionActive) {
                    root._syncPending = true
                    return
                }
                if (!root._canEdit) {
                    root.syncFromController()
                    return
                }
                var span = root.spanBetween(root.controller.text || "", area.text)
                if (span.deleteCount === 0 && span.inserted.length === 0)
                    return
                if (!root.controller.applyLocalEdit(span.start, span.deleteCount,
                                                     span.inserted))
                    root.syncFromController()
            }
        }
        Label {
            objectName: "documentUndoHint"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Undo is unavailable for shared documents; use Versions to restore an earlier version.")
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        ColumnLayout {
            objectName: "documentVersionsPanel"
            visible: root.versionsPanelOpen
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                objectName: "documentVersionsEmpty"
                visible: !root.versions || root.versions.length === 0
                text: qsTr("No saved versions yet.")
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Repeater {
                model: root.versions || []
                delegate: RowLayout {
                    required property var modelData
                    objectName: "documentVersionRow"
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    Label {
                        objectName: "documentVersionLabel"
                        Layout.fillWidth: true
                        text: modelData.label || ""
                        textFormat: Text.PlainText
                        color: AppTheme.stormText
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textBody
                        elide: Label.ElideRight
                    }
                    Label {
                        visible: text.length > 0
                        text: modelData.sender || ""
                        textFormat: Text.PlainText
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                AppTextField {
                    id: versionLabelField
                    objectName: "documentVersionLabelField"
                    storm: true
                    Layout.fillWidth: true
                    maximumLength: 80
                    placeholderText: qsTr("Version label")
                    Accessible.name: qsTr("Version label")
                }
                AppButton {
                    objectName: "documentSaveVersionButton"
                    text: qsTr("Save version")
                    storm: true
                    enabled: root._canEdit
                             && root.controller
                             && (root.controller.heads || []).length > 0
                             && versionLabelField.text.trim().length > 0
                    Accessible.name: qsTr("Save version")
                    onClicked: {
                        root.saveVersionRequested(versionLabelField.text.trim())
                        versionLabelField.text = ""
                    }
                }
            }
        }
        ColumnLayout {
            objectName: "documentCloseConfirm"
            visible: root.confirmCloseVisible
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("You have unsaved changes that exist only in memory.")
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textBody
            }
            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    id: keepEditingButton
                    objectName: "documentKeepEditingButton"
                    text: qsTr("Keep editing")
                    storm: true
                    Accessible.name: qsTr("Keep editing")
                    onClicked: {
                        root.confirmCloseVisible = false
                        area.forceActiveFocus()
                    }
                }
                AppButton {
                    objectName: "documentSaveCloseButton"
                    text: qsTr("Save and close")
                    storm: true
                    enabled: !!root.controller
                    Accessible.name: qsTr("Save and close")
                    onClicked: root.saveAndClose()
                }
                AppButton {
                    id: discardButton
                    objectName: "documentDiscardButton"
                    text: qsTr("Discard changes")
                    kind: "dangerPrimary"
                    storm: true
                    Accessible.name: qsTr("Discard changes")
                    onClicked: root.finishClose()
                }
            }
        }
    }
}
