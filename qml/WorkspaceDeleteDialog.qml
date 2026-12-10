import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "workspaceDeleteDialog"
    property string workspaceId: ""
    property string workspaceName: ""
    focus: true
    title: qsTr("Delete workspace…")
    standardButtons: Dialog.NoButton

    function openFor(id, name) {
        workspaceId = id || ""
        workspaceName = name || ""
        open()
    }
    function apply() {
        if (workspaceId.length > 0)
            app.workspaces.deleteWorkspace(workspaceId)
        close()
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        Label {
            objectName: "workspaceDeleteBody"
            Layout.fillWidth: true
            textFormat: Text.PlainText
            text: qsTr("Delete workspace “%1”? Its panes are closed; the rooms are not affected.")
                .arg(root.workspaceName)
            wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            color: AppTheme.stormText
        }
        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                storm: true
                text: qsTr("Cancel")
                focus: true
                onClicked: root.close()
            }
            AppButton {
                objectName: "workspaceDeleteConfirm"
                storm: true
                kind: "danger"
                text: qsTr("Delete")
                onClicked: root.apply()
            }
        }
    }
}
