import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "attachmentRenameDialog"
    property var queue
    property int row: -1
    property string extension: ""
    property string originalBase: ""
    property string errorText: ""

    title: qsTr("Rename before sending")
    modal: true
    focus: true
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(460, parent ? parent.width - AppTheme.spacing24 * 2 : 460)
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    padding: AppTheme.spacing16

    function openFor(model, index, currentName) {
        if (queue) queue.modelAboutToBeReset.disconnect(trayReset)
        queue = model
        row = index
        queue.modelAboutToBeReset.connect(trayReset)
        errorText = ""
        const dot = currentName.lastIndexOf(".")
        extension = dot > 0 ? currentName.slice(dot + 1) : ""
        nameField.text = extension ? currentName.slice(0, dot) : currentName
        originalBase = model.originalBaseNameAt(index)
        open()
        nameField.forceActiveFocus()
        nameField.selectAll()
    }
    // A room or thread switch swaps the tray out; the row would then name
    // another tray's entry.
    function trayReset() {
        row = -1
        close()
    }
    function save() {
        if (!queue || row < 0) {
            close()
            return
        }
        const error = queue.renameAt(row, nameField.text)
        if (error.length > 0) {
            errorText = error
            return
        }
        close()
    }
    function resetName() {
        nameField.text = originalBase
        errorText = ""
        nameField.forceActiveFocus()
    }

    onClosed: {
        if (queue) queue.modelAboutToBeReset.disconnect(trayReset)
        queue = null
        row = -1
        errorText = ""
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        Label {
            Layout.fillWidth: true
            text: qsTr("The file keeps its name on this device; only what "
                       + "the room sees changes.")
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            wrapMode: Text.WordWrap
        }

        RowLayout {
            spacing: 0
            AppTextField {
                id: nameField
                objectName: "attachmentRenameField"
                storm: true
                Layout.fillWidth: true
                Layout.minimumWidth: 120
                Accessible.name: qsTr("File name")
                onAccepted: root.save()
            }
            Label {
                visible: root.extension.length > 0
                text: "." + root.extension
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
                Layout.alignment: Qt.AlignVCenter
                Layout.leftMargin: AppTheme.spacing6
            }
        }

        Label {
            id: renameError
            objectName: "attachmentRenameError"
            Layout.fillWidth: true
            visible: root.errorText.length > 0
            text: root.errorText
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            wrapMode: Text.Wrap
        }

        RowLayout {
            spacing: AppTheme.spacing8
            AppButton {
                storm: true
                objectName: "attachmentRenameResetButton"
                text: qsTr("Reset")
                enabled: root.originalBase.length > 0
                         && nameField.text !== root.originalBase
                onClicked: root.resetName()
            }
            Item { Layout.fillWidth: true }
            AppButton {
                storm: true
                text: qsTr("Cancel")
                onClicked: root.close()
            }
            AppButton {
                storm: true
                objectName: "attachmentRenameSaveButton"
                kind: "primary"
                text: qsTr("Rename")
                onClicked: root.save()
            }
        }
    }
}
