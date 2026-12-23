import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "documentEditor"
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.NoAutoClose
    parent: Overlay.overlay
    width: Math.min(720, parent ? parent.width - AppTheme.spacing24 * 2 : 720)
    height: Math.min(560, parent ? parent.height - AppTheme.spacing24 * 2 : 560)

    property var controller: (typeof app !== "undefined" && app && app.document)
                             ? app.document : null
    property var _capturedController: null
    readonly property var _activeController: _capturedController !== null
                                             && _capturedController !== undefined
                                             ? _capturedController : controller
    property string titleText: ""
    property var versions: _activeController && root.scopeMatches()
                           && _activeController.versions !== undefined
                           ? _activeController.versions : []
    property var returnFocusItem: null
    property bool confirmCloseVisible: false
    readonly property bool undoBlocked: true

    readonly property bool _canEdit: !!_activeController && root.scopeMatches()
                                     && _activeController.canEdit === true
    readonly property string _status: _activeController && root.scopeMatches()
                                      ? (_activeController.status || "") : "unavailable"
    readonly property string _error: _activeController && root.scopeMatches()
                                     ? (_activeController.error || "") : ""
    readonly property bool _rtl: (typeof app !== "undefined" && app && app.localization)
                                 ? app.localization.rightToLeft : false
    readonly property bool _appOffline: {
        if (typeof app === "undefined" || !app
                || app.connectionStatus === undefined || app.connectionStatus === "")
            return false
        return app.connectionStatus !== qsTr("Connected")
    }
    readonly property bool hasUnsavedChanges: !!_activeController && root.scopeMatches()
        && (_activeController.pendingLocalEdits || 0) > 0
    readonly property bool _busy: _status === "creating" || _status === "loading"
                                  || _status === "saving"
    property bool _syncing: false
    property bool _compositionActive: false
    property bool _compositionAborted: false
    property string lastAnnouncement: ""
    property bool _syncPending: false
    property string _compositionBaseText: ""
    property string _compAreaStartText: ""
    property string _lastSyncedAreaText: ""
    property string _lastControllerText: ""
    property var _bufferedRemote: []
    property bool _bufferOverflow: false
    property int _finishSeq: 0
    property bool _openedHere: false
    property bool _closeReleased: false
    property bool _releasing: false
    property string _openedAccountId: ""
    property string _openedRoomId: ""
    property string _openedDocumentId: ""
    property string _openedDocUuid: ""
    property var _openedGeneration: 0
    readonly property int _maxBufferedRemote: 64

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
        case "blocked":
            return qsTr("Read-only")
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
        if (_bufferOverflow)
            return qsTr("Too many remote changes arrived while composing, so the composed text was not applied.")
        switch (_error) {
        case "unsupported":
            return qsTr("Documents are not available in this build.")
        case "left_room":
        case "left":
        case "not_joined":
        case "kicked":
        case "banned":
        case "gone":
            return qsTr("You are no longer a member of this room, so this document is read-only.")
        case "forbidden":
            return qsTr("You do not have permission to edit this document, so it is read-only.")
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

    function announceStatus() {
        if (!root.visible || root._releasing || !root.scopeMatches())
            return
        var text = statusText()
        var detail = detailText()
        if (detail.length > 0)
            text += ". " + detail
        if (text === root.lastAnnouncement)
            return
        root.lastAnnouncement = text
        // Accessible.announce needs Qt 6.8.
        if (typeof statusLabel.Accessible.announce === "function")
            statusLabel.Accessible.announce(text)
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

    function scopeMatches() {
        var c = _activeController
        if (!c)
            return false
        var hasGeneration = root._openedGeneration !== 0
                && root._openedGeneration !== undefined
                && root._openedGeneration !== null
        if (root._openedHere && root._openedAccountId.length === 0
                && root._openedRoomId.length === 0
                && root._openedDocumentId.length === 0
                && root._openedDocUuid.length === 0 && !hasGeneration)
            return false
        if (root._openedAccountId.length > 0
                && (c.accountId || "") !== root._openedAccountId)
            return false
        if (root._openedRoomId.length > 0
                && (c.roomId || "") !== root._openedRoomId)
            return false
        if (root._openedDocumentId.length > 0
                && (c.documentId || "") !== root._openedDocumentId)
            return false
        if (root._openedDocUuid.length > 0
                && (c.docUuid || "") !== root._openedDocUuid)
            return false
        if (hasGeneration
                && c.viewGeneration !== undefined && c.viewGeneration !== null
                && Number(c.viewGeneration) !== Number(root._openedGeneration))
            return false
        return true
    }

    function syncFromController() {
        if (!_activeController || !root.scopeMatches())
            return
        var wanted = _activeController.text || ""
        if (root._compositionActive && !root._canEdit) {
            root._compositionAborted = true
            ++root._finishSeq
            root.finishComposition()
            return
        }
        if (root._compositionAborted && !root._canEdit)
            return
        if (!root._compositionAborted
                && (area.inputMethodComposing || root._compositionActive)) {
            var span = root.spanBetween(root._lastControllerText, wanted)
            if ((span.deleteCount > 0 || span.inserted.length > 0)
                    && !root._bufferOverflow) {
                if (root._bufferedRemote.length >= root._maxBufferedRemote) {
                    root._bufferOverflow = true
                    root._bufferedRemote = []
                    root.announceStatus()
                } else {
                    root._bufferedRemote.push({
                        start: span.start,
                        deleteCount: span.deleteCount,
                        insertedLength: span.inserted.length
                    })
                }
            }
            root._lastControllerText = wanted
            root._syncPending = true
            return
        }
        root._syncing = true
        if (area.text !== wanted)
            area.text = wanted
        var selStart = Math.max(0, Math.min(_activeController.selectionStart || 0, area.length))
        var selEnd = Math.max(selStart,
                              Math.min(_activeController.selectionEnd || 0, area.length))
        if (area.selectionStart !== selStart || area.selectionEnd !== selEnd)
            area.select(selStart, selEnd)
        root._lastSyncedAreaText = wanted
        root._lastControllerText = wanted
        root._syncing = false
    }

    function reportSelection() {
        if (root._syncing || !_activeController || !root.scopeMatches()
                || root._compositionActive || area.inputMethodComposing)
            return
        if (typeof _activeController.setSelection !== "function")
            return
        _activeController.setSelection(area.selectionStart, area.selectionEnd)
    }

    function beginCompositionCapture() {
        if (root._compositionActive)
            return
        root._compositionActive = true
        root._compositionAborted = false
        root._bufferedRemote = []
        root._bufferOverflow = false
        root._lastControllerText = _activeController
                                    ? (_activeController.text || "")
                                    : root._lastSyncedAreaText
        root._compositionBaseText = root._lastControllerText
        root._compAreaStartText = root._lastSyncedAreaText
        root._syncPending = false
    }

    function finishComposition() {
        if (!root._compositionActive) {
            root._compositionAborted = false
            root.syncFromController()
            return
        }
        var areaStart = root._compAreaStartText
        var buffered = root._bufferedRemote
        var overflow = root._bufferOverflow
        root._compositionActive = false
        root._compositionBaseText = ""
        root._compAreaStartText = ""
        root._bufferedRemote = []
        root._syncPending = false
        if (!_activeController || !root.scopeMatches()) {
            root._bufferOverflow = false
            root.lastAnnouncement = ""
            return
        }
        var local = root.spanBetween(areaStart, area.text)
        if (local.deleteCount === 0 && local.inserted.length === 0) {
            root.syncFromController()
            if (overflow) {
                root._bufferOverflow = false
                root.lastAnnouncement = ""
            }
            return
        }
        if (overflow || !root._canEdit) {
            if (!root._compositionAborted)
                root.syncFromController()
            if (overflow) {
                root._bufferOverflow = false
                root.lastAnnouncement = ""
            }
            return
        }
        var current = _activeController.text || ""
        var start = local.start
        var deleteCount = local.deleteCount
        var conflict = false
        for (var i = 0; i < buffered.length; ++i) {
            var remote = buffered[i]
            var remoteEnd = remote.start + remote.deleteCount
            if (remoteEnd <= start) {
                start += remote.insertedLength - remote.deleteCount
            } else if (!conflict && remote.start >= start + deleteCount) {
                // Remote edit lands after the composed span.
            } else if (!conflict) {
                // Same-region edits: keep both sides by inserting at the seam.
                conflict = true
                deleteCount = 0
                start = remote.start + remote.insertedLength
            } else if (remote.start < start) {
                start = remote.start + remote.insertedLength
            }
        }
        if (start < 0 || start > current.length
                || start + deleteCount > current.length) {
            root.syncFromController()
            return
        }
        if (!_activeController.applyLocalEdit(start, deleteCount, local.inserted))
            root.syncFromController()
    }

    function releaseController() {
        if (!root._openedHere || root._closeReleased)
            return
        root._closeReleased = true
        var stillMine = root.scopeMatches()
        root._openedHere = false
        root._compositionActive = false
        root._compositionAborted = false
        root._bufferedRemote = []
        root._compAreaStartText = ""
        root._compositionBaseText = ""
        root._lastControllerText = ""
        root._syncPending = false
        root._bufferOverflow = false
        root._openedAccountId = ""
        root._openedRoomId = ""
        root._openedDocumentId = ""
        root._openedDocUuid = ""
        root._openedGeneration = 0
        root.lastAnnouncement = ""
        root._releasing = true
        var captured = _activeController
        root._capturedController = null
        if (stillMine && captured && typeof captured.close === "function")
            captured.close()
    }

    function openEditor() {
        root.confirmCloseVisible = false
        root._bufferOverflow = false
        root._compositionActive = false
        root._compositionAborted = true
        root._bufferedRemote = []
        root._compAreaStartText = ""
        root._compositionBaseText = ""
        root._lastControllerText = ""
        root._syncPending = false
        root.lastAnnouncement = ""
        root._releasing = false
        root._capturedController = controller
        root._openedHere = true
        root._closeReleased = false
        root._openedAccountId = (controller && controller.accountId) || ""
        root._openedRoomId = (controller && controller.roomId) || ""
        root._openedDocumentId = (controller && controller.documentId) || ""
        root._openedDocUuid = (controller && controller.docUuid) || ""
        root._openedGeneration = controller && controller.viewGeneration !== undefined
                                 ? controller.viewGeneration : 0
        open()
        root.syncFromController()
        Qt.callLater(function () {
            if (root.visible)
                area.forceActiveFocus()
        })
    }

    function finishClose() {
        root.confirmCloseVisible = false
        root.releaseController()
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
        if (!root.scopeMatches()) {
            root.finishClose()
            return
        }
        if (_activeController && typeof _activeController.flush === "function")
            _activeController.flush()
        if (_activeController && _activeController.status === "failed") {
            root.confirmCloseVisible = true
            return
        }
        root.finishClose()
    }

    onClosed: {
        versionsSheet.close()
        root.releaseController()
        if (returnFocusItem && typeof returnFocusItem.forceActiveFocus === "function")
            returnFocusItem.forceActiveFocus()
    }
    onControllerChanged: root.syncFromController()
    Component.onDestruction: root.releaseController()

    Connections {
        target: root._activeController
        ignoreUnknownSignals: true
        function onTextChanged() { root.syncFromController() }
        function onChanged() {
            root.syncFromController()
            root.announceStatus()
        }
    }

    Shortcut {
        sequence: "Escape"
        context: Qt.WindowShortcut
        enabled: root.visible && !versionsSheet.visible
                 && !area.inputMethodComposing
                 && (!root._compositionActive || !root._canEdit)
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
        LayoutMirroring.enabled: root._rtl
        LayoutMirroring.childrenInherit: true
        spacing: AppTheme.spacing12

        Label {
            objectName: "documentEditorTitle"
            Layout.fillWidth: true
            text: root.titleText.length > 0 ? root.titleText : qsTr("Document")
            horizontalAlignment: Text.AlignLeft
            textFormat: Text.PlainText
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsHeadingSize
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
                id: statusLabel
                objectName: "documentStatusLabel"
                text: root.statusText()
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.settingsHintSize
                Layout.minimumWidth: 0
                elide: Text.ElideRight
                Accessible.role: Accessible.StaticText
                Accessible.name: root.statusText()
                                 + (root.detailText().length > 0
                                    ? ". " + root.detailText() : "")
            }
            Item { Layout.fillWidth: true }
            AppButton {
                id: versionsButton
                objectName: "documentVersionsButton"
                Layout.minimumWidth: 0
                enabled: !!root._activeController && root.scopeMatches()
                text: qsTr("Versions")
                kind: "ghost"
                storm: true
                Accessible.name: qsTr("Versions")
                onClicked: versionsSheet.openSheet()
            }
            IconButton {
                objectName: "documentCloseButton"
                storm: true
                size: "sm"
                iconName: "close"
                Accessible.name: qsTr("Close document")
                onClicked: root.requestClose()
            }
        }
        Label {
            objectName: "documentDetailLabel"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignLeft
            text: root.detailText()
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsHintSize
        }
        TextArea {
            id: area
            objectName: "documentEditorArea"
            Layout.fillWidth: true
            Layout.fillHeight: true
            textFormat: TextEdit.PlainText
            horizontalAlignment: Text.AlignLeft
            wrapMode: TextArea.Wrap
            readOnly: !root._canEdit
            Accessible.name: qsTr("Document text")
            placeholderText: qsTr("Start writing…")
            color: AppTheme.stormText
            selectionColor: AppTheme.stormSelection
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textBody
            background: FieldFrame { control: area }
            Keys.onShortcutOverride: (event) => {
                if ((event.modifiers & (Qt.ControlModifier | Qt.MetaModifier)) !== 0
                        && (event.key === Qt.Key_Z || event.key === Qt.Key_Y))
                    event.accepted = true
            }
            onCursorPositionChanged: root.reportSelection()
            onSelectionStartChanged: root.reportSelection()
            onSelectionEndChanged: root.reportSelection()
            onInputMethodComposingChanged: {
                if (area.inputMethodComposing) {
                    root.beginCompositionCapture()
                } else if (root._compositionActive && root._syncPending
                           && area.text === root._compAreaStartText) {
                    // Programmatic text resets deliver the new text after this signal.
                    var seq = root._finishSeq
                    Qt.callLater(function () {
                        if (seq === root._finishSeq)
                            root.finishComposition()
                    })
                } else {
                    root.finishComposition()
                }
            }
            onTextChanged: {
                if (root._syncing || !_activeController || root._closeReleased
                        || !root.scopeMatches())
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
                var span = root.spanBetween(_activeController.text || "", area.text)
                if (span.deleteCount === 0 && span.inserted.length === 0)
                    return
                if (!_activeController.applyLocalEdit(span.start, span.deleteCount,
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
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsHintSize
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
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textBody
            }
            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    id: keepEditingButton
                    objectName: "documentKeepEditingButton"
                    Layout.minimumWidth: 0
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
                    Layout.minimumWidth: 0
                    text: qsTr("Save and close")
                    storm: true
                    enabled: !!root._activeController && root.scopeMatches()
                    Accessible.name: qsTr("Save and close")
                    onClicked: root.saveAndClose()
                }
                AppButton {
                    id: discardButton
                    objectName: "documentDiscardButton"
                    Layout.minimumWidth: 0
                    text: qsTr("Discard changes")
                    kind: "dangerPrimary"
                    storm: true
                    Accessible.name: qsTr("Discard changes")
                    onClicked: root.finishClose()
                }
            }
        }
    }
    DocumentVersionsSheet {
        id: versionsSheet
        objectName: "documentVersionsSheetHost"
        parent: Overlay.overlay
        controller: (root._activeController && root.scopeMatches())
                    ? root._activeController : null
        versions: root.versions
        returnFocusItem: versionsButton
        onSaveVersionRequested: (label) => root.saveVersionRequested(label)
    }

}
