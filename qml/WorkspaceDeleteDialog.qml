import MatrixClient

ConfirmDialog {
    id: root
    objectName: "workspaceDeleteDialog"
    property string workspaceId: ""
    property string workspaceName: ""
    title: qsTr("Delete workspace")
    message: qsTr("Delete workspace “%1”? Its panes are closed; the rooms are not affected.")
             .arg(root.workspaceName)
    messageName: "workspaceDeleteBody"
    confirmName: "workspaceDeleteConfirm"
    confirmText: qsTr("Delete")
    confirmKind: "dangerPrimary"

    function openFor(id, name) {
        workspaceId = id || ""
        workspaceName = name || ""
        open()
    }
    function apply() {
        if (workspaceId.length > 0)
            app.workspaces.deleteWorkspace(workspaceId)
    }
    onConfirmed: root.apply()
}
