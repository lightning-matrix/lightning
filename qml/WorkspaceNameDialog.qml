import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "workspaceNameDialog"
    property string workspaceId: ""
    focus: true
    title: qsTr("Workspace name")
    standardButtons: Dialog.Save | Dialog.Cancel

    function openFor(id, name) {
        workspaceId = id || ""
        nameField.text = name || ""
        open()
        Qt.callLater(function() { nameField.forceActiveFocus() })
    }
    function apply() {
        if (workspaceId.length > 0)
            app.workspaces.renameWorkspace(workspaceId, nameField.text)
    }
    onAccepted: root.apply()

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        AppTextField {
            storm: true
            id: nameField
            objectName: "workspaceNameField"
            Layout.fillWidth: true
            maximumLength: 64
            placeholderText: qsTr("Workspace name")
            onAccepted: root.accept()
        }
    }
}
