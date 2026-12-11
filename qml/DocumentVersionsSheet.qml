import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "documentVersionsSheet"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
    height: Math.min(implicitHeight,
                     parent ? Math.max(200, parent.height - AppTheme.spacing24 * 2)
                            : 720)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property var controller: (typeof app !== "undefined" && app && app.document)
                             ? app.document : null
    property var versions: []
    property var returnFocusItem: null
    property var _versionList: []
    property bool _previewScrollArmed: false
    readonly property var _versionsModel: {
        var source = root.versions
        return (source && typeof source === "object"
                && typeof source.get === "function") ? source : null
    }

    readonly property bool _canEdit: !!controller && controller.canEdit === true
    readonly property bool _hasPreview: !!controller
                                        && controller.hasRestorePreview === true
    readonly property bool _stale: !!controller
                                   && controller.restoreStale === true
    readonly property string _restoreError: controller
        ? (controller.restoreError || "") : ""

    signal saveVersionRequested(string label)

    function _refreshVersionList() {
        var out = []
        var src = root.versions
        if (src) {
            if (typeof src.get === "function" && src.count !== undefined) {
                for (var i = 0; i < src.count; ++i) {
                    var entry = src.get(i)
                    out.push({
                                 "eventId": entry.eventId || "",
                                 "label": entry.label || "",
                                 "sender": entry.sender || ""
                             })
                }
            } else if (src.length !== undefined) {
                for (var j = 0; j < src.length; ++j)
                    out.push(src[j])
            }
        }
        root._versionList = out
    }

    function _consumePreviewScroll() {
        if (!_previewScrollArmed || !_hasPreview)
            return
        if (flickable.height <= 0 || flickable.contentHeight <= 0)
            return
        flickable.contentY = Math.max(0, flickable.contentHeight - flickable.height)
        _previewScrollArmed = false
    }

    function openSheet() {
        root._refreshVersionList()
        open()
        Qt.callLater(function () {
            if (root.visible) {
                if (root._hasPreview)
                    root._previewScrollArmed = true
                versionLabelField.forceActiveFocus()
            }
        })
    }

    onVersionsChanged: root._refreshVersionList()
    on_HasPreviewChanged: {
        if (_hasPreview)
            _previewScrollArmed = true
    }
    Component.onCompleted: root._refreshVersionList()

    Connections {
        target: root._versionsModel
        function onRowsInserted() { root._refreshVersionList() }
        function onRowsRemoved() { root._refreshVersionList() }
        function onDataChanged() { root._refreshVersionList() }
        function onCountChanged() { root._refreshVersionList() }
        function onModelReset() { root._refreshVersionList() }
    }

    function restoreErrorText() {
        switch (_restoreError) {
        case "invalid_label":
            return qsTr("That checkpoint label is not valid.")
        case "unknown_version":
            return qsTr("That version is no longer available.")
        case "unknown_head":
            return qsTr("That version text is no longer available.")
        case "no_heads":
            return qsTr("The current document has no shared version yet.")
        case "unavailable":
            return qsTr("Restoring is not available right now.")
        case "invalid_edit":
            return qsTr("This version could not be restored.")
        default:
            return ""
        }
    }

    onClosed: {
        checkpointField.text = ""
        if (root.controller
                && typeof root.controller.cancelRestore === "function"
                && root.controller.hasRestorePreview === true)
            root.controller.cancelRestore()
        if (returnFocusItem && typeof returnFocusItem.forceActiveFocus === "function")
            returnFocusItem.forceActiveFocus()
    }

    contentItem: Flickable {
        id: flickable
        objectName: "documentVersionsFlickable"
        clip: true
        implicitHeight: contentHeight
        contentWidth: width
        contentHeight: column.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        onContentHeightChanged: root._consumePreviewScroll()
        onHeightChanged: root._consumePreviewScroll()
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

    ColumnLayout {
        id: column
        width: flickable.width
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Versions")
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            Label {
                objectName: "documentVersionsTitle"
                text: qsTr("Versions")
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightStrong
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "documentVersionsCloseButton"
                text: qsTr("Close")
                kind: "ghost"
                storm: true
                Accessible.name: qsTr("Close versions")
                onClicked: root.close()
            }
        }
        Label {
            objectName: "documentVersionsEmpty"
            visible: !root._versionList || root._versionList.length === 0
            Layout.fillWidth: true
            text: qsTr("No saved versions yet.")
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        Repeater {
            model: root._versionList || []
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
                AppButton {
                    objectName: "documentVersionRestoreButton"
                    text: qsTr("Restore")
                    kind: "ghost"
                    storm: true
                    enabled: root._canEdit
                             && ((modelData.eventId || "").length > 0)
                             && !!root.controller
                             && typeof root.controller.prepareRestore === "function"
                    Accessible.name: qsTr("Restore this version")
                    onClicked: root.controller.prepareRestore(modelData.eventId || "")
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
        Label {
            objectName: "documentRestoreError"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: root.restoreErrorText()
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        ColumnLayout {
            objectName: "documentRestorePreview"
            visible: root._hasPreview
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: 1
                color: AppTheme.stormBorder
            }
            Label {
                objectName: "documentRestoreHeading"
                text: qsTr("Restore this version?")
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("This replaces the current text with the saved version as a new edit. Earlier versions stay available.")
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Label {
                objectName: "documentRestoreStaleWarning"
                visible: root._stale || root._restoreError === "stale_heads"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("The document changed since this preview. Review the updated current text, then confirm again.")
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Label {
                text: qsTr("Current text")
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Label {
                objectName: "documentRestoreCurrentText"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: root.controller ? (root.controller.restoreCurrentText || "") : ""
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textBody
            }
            Label {
                text: qsTr("Saved version")
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Label {
                objectName: "documentRestoreVersionText"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: root.controller ? (root.controller.restoreVersionText || "") : ""
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textBody
            }
            AppTextField {
                id: checkpointField
                objectName: "documentRestoreCheckpointField"
                storm: true
                Layout.fillWidth: true
                maximumLength: 80
                placeholderText: qsTr("Checkpoint label (optional)")
                Accessible.name: qsTr("Checkpoint label (optional)")
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                AppButton {
                    objectName: "documentRestoreCancelButton"
                    text: qsTr("Cancel")
                    kind: "ghost"
                    storm: true
                    Accessible.name: qsTr("Cancel restore")
                    onClicked: {
                        if (root.controller
                                && typeof root.controller.cancelRestore === "function")
                            root.controller.cancelRestore()
                        checkpointField.text = ""
                    }
                }
                Item { Layout.fillWidth: true }
                AppButton {
                    objectName: "documentRestoreConfirmButton"
                    text: qsTr("Restore version")
                    kind: "dangerPrimary"
                    storm: true
                    enabled: !!root.controller
                             && typeof root.controller.confirmRestore === "function"
                    Accessible.name: qsTr("Restore version")
                    onClicked: {
                        var ok = root.controller.confirmRestore(
                            checkpointField.text.trim())
                        if (ok) {
                            checkpointField.text = ""
                            root.close()
                        }
                    }
                }
            }
        }
    }
    }
}
