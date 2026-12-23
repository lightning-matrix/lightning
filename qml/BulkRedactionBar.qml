import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Used by both room and thread timelines. The controller owns the selected
// model, so thread replies are redacted through their thread timeline.
SelectionBar {
    id: root
    required property var timelineModel
    objectName: "bulkRedactionBar"
    // Two panes can show the same timeline; only one of them answers for it.
    property bool hostActive: true
    readonly property bool ours: hostActive
        && app.bulkRedaction.timelineId === root.timelineModel.roomId
    readonly property int phase: !ours ? 0
        : app.bulkRedaction.running || app.bulkRedaction.total > 0 ? 2
        : app.bulkRedaction.selecting ? 1 : 0
    readonly property bool selecting: phase === 1
    // Kept while the bar fades out, or it would jump to its other place.
    function _placeForPhase() {
        if (phase !== 0)
            slim = phase === 2
    }
    onPhaseChanged: _placeForPhase()
    Component.onCompleted: _placeForPhase()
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
    shown: phase !== 0
    instant: app.forward.selecting === true
    closable: !slim
    closeObjectName: "bulkRedactionClose"
    onCloseRequested: app.bulkRedaction.cancel()
    busy: app.bulkRedaction.running
    iconName: app.bulkRedaction.failed > 0 ? "error"
            : app.bulkRedaction.cancelled ? "info" : "check_circle"
    iconColor: app.bulkRedaction.failed > 0 ? AppTheme.danger
             : app.bulkRedaction.cancelled ? AppTheme.textSecondary
             : AppTheme.success
    errorText: app.bulkRedaction.error
    statusObjectName: "bulkRedactionStatus"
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

    actions: [
        SelectionBarAction {
            objectName: "bulkRedactionLookFurther"
            visible: app.bulkRedaction.purge
                     && app.bulkRedaction.purgeCanLookFurther
            label: qsTr("Look further back")
            iconName: "search"
            iconOnly: root.compactness > 0
            kind: "secondary"
            size: "sm"
            onClicked: furtherDialog.openFurther()
        },
        SelectionBarAction {
            objectName: "bulkRedactionCancel"
            visible: !app.bulkRedaction.selecting
            label: app.bulkRedaction.running ? qsTr("Cancel") : qsTr("Dismiss")
            iconName: "close"
            iconOnly: root.compactness > 0
            kind: "ghost"
            size: "sm"
            onClicked: app.bulkRedaction.cancel()
        },
        SelectionBarAction {
            objectName: "bulkRedactionRemoveLater"
            visible: root.expiryEligible
            label: qsTr("Remove later…")
            iconName: "schedule"
            iconOnly: root.compactness > 0
            kind: "secondary"
            Accessible.name: qsTr("Schedule removal of the selected messages")
            onClicked: root.openExpiryDialog()
        },
        SelectionBarAction {
            objectName: "bulkRedactionDelete"
            visible: app.bulkRedaction.selecting
            enabled: app.bulkRedaction.selectedCount > 0
            label: qsTr("Delete…")
            iconName: "delete"
            iconOnly: root.compactness > 1
            kind: "dangerPrimary"
            onClicked: confirmation.open()
        }
    ]

    Shortcut {
        sequence: "Escape"
        enabled: root.shown && !app.appLock.locked
                 && (app.bulkRedaction.selecting || app.bulkRedaction.running)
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
                color: AppTheme.stormText
            }
            AppTextField {
                id: reason
                storm: true
                Layout.fillWidth: true
                placeholderText: qsTr("Reason (optional)")
                Accessible.name: qsTr("Reason for deleting messages")
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    text: qsTr("Cancel")
                    storm: true
                    onClicked: confirmation.close()
                }
                AppButton {
                    objectName: "bulkRedactionConfirmDelete"
                    text: qsTr("Delete %n messages", "",
                               app.bulkRedaction.selectedCount)
                    kind: "dangerPrimary"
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
