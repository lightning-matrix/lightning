import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Used by both room and thread timelines. The controller owns the selected
// model, so thread replies are redacted through their thread timeline.
Rectangle {
    id: root
    required property var timelineModel
    objectName: "bulkRedactionBar"
    readonly property bool ours:
        app.bulkRedaction.timelineId === root.timelineModel.roomId
    readonly property var expiryIds: app.bulkRedaction.selectedIds || []
    readonly property bool inThreadContext:
        !!app.thread && app.thread.active && app.thread.model === root.timelineModel
    readonly property bool expiryEligible: {
        if (!app.messageExpiry || !app.settings
                || app.settings.labsMessageExpiry !== true)
            return false
        app.messageExpiry.revision
        const ids = root.expiryIds
        if (!ids || ids.length === 0)
            return false
        let roomId = ""
        for (let i = 0; i < ids.length; ++i) {
            const id = ids[i]
            const idRoom = root.timelineModel.realRoomIdForEvent(id)
            if (idRoom === "")
                return false
            if (roomId === "")
                roomId = idRoom
            else if (roomId !== idRoom)
                return false
            const threadRoot = root.inThreadContext
                  ? (app.thread.rootEventId || "")
                  : (root.timelineModel.messageDetails(id).threadRootId || "")
            if (!app.messageExpiry.canSchedule(idRoom, id, threadRoot))
                return false
        }
        return true
    }
    function threadRootFor(eventId) {
        if (root.inThreadContext)
            return app.thread.rootEventId || ""
        return root.timelineModel.messageDetails(eventId).threadRootId || ""
    }
    function openExpiryDialog() {
        const ids = (root.expiryIds || []).slice()
        if (ids.length === 0)
            return
        if (!expiryDialogItem)
            expiryDialogItem = expiryDialogComponent.createObject(root)
        const account = app.accounts && app.accounts.activeUserId
                        ? app.accounts.activeUserId
                        : (app.messageExpiry ? app.messageExpiry.accountUserId
                                             : "")
        const explicitRoot = root.inThreadContext
                             ? (app.thread.rootEventId || "") : ""
        expiryDialogItem.openFor(
            root.timelineModel.realRoomIdForEvent(ids[0]), ids,
            explicitRoot, account)
    }
    property var expiryDialogItem: null
    visible: ours && (app.bulkRedaction.selecting
                      || app.bulkRedaction.running
                      || app.bulkRedaction.total > 0)
    implicitHeight: visible ? body.implicitHeight + AppTheme.spacing8 * 2 : 0
    color: AppTheme.surface
    border.color: AppTheme.borderStrong
    border.width: 1

    RowLayout {
        id: body
        anchors.fill: parent
        anchors.margins: AppTheme.spacing8
        spacing: AppTheme.spacing8
        Label {
            objectName: "bulkRedactionStatus"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            readonly property int removed:
                app.bulkRedaction.completed - app.bulkRedaction.failed
            text: app.bulkRedaction.purge
                  ? (app.bulkRedaction.running
                     ? qsTr("Removed %1 of %2").arg(removed)
                           .arg(app.bulkRedaction.total)
                     : app.bulkRedaction.failed > 0
                       ? (app.bulkRedaction.cancelled
                          ? qsTr("Stopped. Removed %1 of %2; %3 couldn't be removed.")
                          : qsTr("Removed %1 of %2; %3 couldn't be removed."))
                             .arg(removed).arg(app.bulkRedaction.total)
                             .arg(app.bulkRedaction.failed)
                       : (app.bulkRedaction.cancelled
                          ? qsTr("Stopped. Removed %1 of %2.")
                          : qsTr("Removed %1 of %2."))
                             .arg(removed).arg(app.bulkRedaction.total))
                  : app.bulkRedaction.running
                  ? qsTr("Deleting %1 of %n message(s)…", "", app.bulkRedaction.total)
                        .arg(app.bulkRedaction.completed)
                  : app.bulkRedaction.selecting
                    ? qsTr("%n message(s) selected", "",
                           app.bulkRedaction.selectedCount)
                    : app.bulkRedaction.cancelled
                      ? (app.bulkRedaction.failed > 0
                         ? qsTr("Stopped after %1 of %n message(s); %2 failed.", "",
                                app.bulkRedaction.total)
                               .arg(app.bulkRedaction.completed)
                               .arg(app.bulkRedaction.failed)
                         : qsTr("Stopped after %1 of %n message(s).", "",
                                app.bulkRedaction.total)
                               .arg(app.bulkRedaction.completed))
                      : app.bulkRedaction.failed > 0
                        ? qsTr("Deleted %n message(s); %1 failed.", "",
                               app.bulkRedaction.completed
                               - app.bulkRedaction.failed)
                              .arg(app.bulkRedaction.failed)
                        : qsTr("Deleted %n message(s).", "",
                               app.bulkRedaction.completed)
            color: AppTheme.textPrimary
        }
        AppButton {
            objectName: "bulkRedactionLookFurther"
            visible: app.bulkRedaction.purge
                     && app.bulkRedaction.purgeCanLookFurther
            text: qsTr("Look further back")
            kind: "secondary"
            size: "sm"
            onClicked: furtherDialog.openFurther()
        }
        AppButton {
            objectName: "bulkRedactionCancel"
            text: app.bulkRedaction.selecting || app.bulkRedaction.running
                  ? qsTr("Cancel") : qsTr("Dismiss")
            kind: "ghost"
            size: "sm"
            onClicked: app.bulkRedaction.cancel()
        }
        AppButton {
            objectName: "bulkRedactionRemoveLater"
            visible: root.expiryEligible
            text: qsTr("Remove later…")
            kind: "secondary"
            size: "sm"
            Accessible.name: qsTr("Schedule removal of the selected messages")
            onClicked: root.openExpiryDialog()
        }
        AppButton {
            objectName: "bulkRedactionDelete"
            visible: app.bulkRedaction.selecting
            enabled: app.bulkRedaction.selectedCount > 0
            text: qsTr("Delete %n messages…", "",
                       app.bulkRedaction.selectedCount)
            kind: "primary"
            size: "sm"
            onClicked: confirmation.open()
        }
    }
    Label {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.top
        visible: app.bulkRedaction.error.length > 0
        text: app.bulkRedaction.error
        textFormat: Text.PlainText
        wrapMode: Text.WordWrap
        color: AppTheme.danger
        font.pixelSize: AppTheme.textMeta
    }
    Shortcut {
        sequence: "Escape"
        enabled: root.visible && (app.bulkRedaction.selecting
                                  || app.bulkRedaction.running)
        onActivated: app.bulkRedaction.cancel()
    }
    RemoveRecentMessagesDialog {
        id: furtherDialog
    }
    Component {
        id: expiryDialogComponent
        MessageExpiryDialog {}
    }
    AppDialog {
        id: confirmation
        objectName: "bulkRedactionConfirm"
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(420, parent ? parent.width - 64 : 420)
        modal: true
        title: qsTr("Delete %n messages?", "", app.bulkRedaction.selectedCount)
        standardButtons: Dialog.NoButton
        ColumnLayout {
            width: parent ? parent.width : 0
            spacing: AppTheme.spacing12
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("These messages will be removed for everyone in this room. This cannot be undone.")
                color: AppTheme.textPrimary
            }
            AppTextField {
                id: reason
                Layout.fillWidth: true
                placeholderText: qsTr("Reason (optional)")
                Accessible.name: qsTr("Reason for deleting messages")
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    text: qsTr("Cancel")
                    kind: "ghost"
                    onClicked: confirmation.close()
                }
                AppButton {
                    objectName: "bulkRedactionConfirmDelete"
                    text: qsTr("Delete %n messages", "",
                               app.bulkRedaction.selectedCount)
                    kind: "primary"
                    enabled: app.bulkRedaction.selectedCount > 0
                    onClicked: {
                        app.bulkRedaction.start(reason.text.trim())
                        reason.text = ""
                        confirmation.close()
                    }
                }
            }
        }
    }
}
