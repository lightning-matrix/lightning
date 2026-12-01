import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Opt-in "Remove later": the switch, the limitation text and the jobs that
// are waiting for this account to be signed in and online.
ColumnLayout {
    id: root
    objectName: "labsMessageExpiryCard"
    Layout.fillWidth: true
    spacing: AppTheme.spacing8

    readonly property bool enabledSetting:
        typeof app !== "undefined" && !!app && !!app.settings
        && app.settings.labsMessageExpiry === true
    readonly property var jobs:
        (typeof app !== "undefined" && app && app.messageExpiry)
        ? app.messageExpiry.removals : []
    readonly property var pendingJobs:
        (typeof app !== "undefined" && app && app.messageExpiry)
        ? app.messageExpiry.pending : []
    readonly property bool hasPending: root.pendingJobs.length > 0

    ListModel { id: jobModel }
    readonly property int jobCount: jobModel.count
    onJobsChanged: root.syncJobs()
    Component.onCompleted: root.syncJobs()
    Connections {
        target: (typeof app !== "undefined" && app) ? app.messageExpiry : null
        function onChanged() { root.syncJobs() }
    }
    function syncJobs() {
        jobModel.clear()
        const list = root.jobs || []
        for (let i = 0; i < list.length; ++i) {
            const job = list[i]
            jobModel.append({
                "jobId": String(job["jobId"] || ""),
                "roomId": String(job["roomId"] || ""),
                "eventId": String(job["eventId"] || ""),
                "threadRootId": String(job["threadRootId"] || ""),
                "dueUtcMs": Number(job["dueUtcMs"] || 0),
                "nextRetryUtcMs": Number(job["nextRetryUtcMs"] || 0),
                "jobState": String(job["state"] || ""),
                "category": String(job["category"] || "")
            })
        }
    }

    component SettingsCard: Pane {
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
    }
    component SettingsGroupLabel: Label {
        Layout.topMargin: AppTheme.spacing8
        color: AppTheme.stormTextMuted
        font.family: AppTheme.menuSectionFont
        font.pixelSize: AppTheme.menuSectionSize
        font.weight: AppTheme.menuSectionWeight
        font.letterSpacing: AppTheme.menuSectionTracking
    }
    component NoteLabel: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textMeta
    }

    function formatDue(ms) {
        if (!(ms > 0))
            return ""
        return Qt.formatDateTime(new Date(ms),
                                 "d MMM yyyy "
                                 + (app.settings ? app.settings.clockTimeFormat
                                                 : "HH:mm"))
    }
    function statusText(state, nextRetryMs) {
        switch (state) {
        case "scheduled":
            return qsTr("Scheduled")
        case "waitingAccount":
            return qsTr("Waiting for this account")
        case "waitingConnection":
            return qsTr("Waiting for connection")
        case "requesting":
            return qsTr("Removal requested")
        case "retryWait":
            return qsTr("Retrying at %1").arg(root.formatDue(nextRetryMs))
        case "confirmed":
            return qsTr("Removed")
        case "failed":
            return qsTr("Failed – Retry")
        case "outcomeUnknown":
            return qsTr("Outcome unknown – Retry")
        }
        return ""
    }
    function canCancel(state) {
        return state === "scheduled" || state === "waitingAccount"
            || state === "waitingConnection" || state === "retryWait"
    }
    function canRetry(state) {
        return state === "failed" || state === "outcomeUnknown"
    }
    function cancelAll() {
        const count = app.messageExpiry.cancelAllPending()
        return count
    }

    SettingsGroupLabel {
        objectName: "labsMessageExpiryHeading"
        text: qsTr("Remove messages later")
    }

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing12
                Label {
                    Layout.fillWidth: true
                    text: qsTr("Remove messages later")
                    color: AppTheme.stormText
                    font.weight: AppTheme.weightStrong
                    wrapMode: Text.WordWrap
                }
                AppSwitch {
                    objectName: "labsMessageExpirySwitch"
                    checked: root.enabledSetting
                    enabled: !!app.settings && !!app.messageExpiry
                    Accessible.name: qsTr("Remove messages later")
                    onToggled: {
                        if (root.enabledSetting && root.hasPending) {
                            offDialog.open()
                            return
                        }
                        app.settings.labsMessageExpiry = !root.enabledSetting
                    }
                }
            }
            NoteLabel {
                objectName: "labsMessageExpiryHelp"
                text: app.messageExpiry ? app.messageExpiry.limitationText : ""
            }
            Label {
                objectName: "labsMessageExpiryError"
                Layout.fillWidth: true
                visible: !!app.messageExpiry
                         && app.messageExpiry.lastError.length > 0
                text: app.messageExpiry ? app.messageExpiry.lastError : ""
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
                Accessible.role: Accessible.AlertMessage
                Accessible.name: text
            }

            Rectangle {
                objectName: "labsMessageExpiryListSeparator"
                visible: root.jobs.length > 0
                Layout.fillWidth: true
                Layout.preferredHeight: 1
                color: AppTheme.stormBorder
            }
            Label {
                objectName: "labsMessageExpiryListHeading"
                visible: root.jobs.length > 0
                Layout.fillWidth: true
                text: qsTr("Scheduled removals")
                color: AppTheme.stormText
                font.weight: AppTheme.weightStrong
                Accessible.role: Accessible.Heading
            }
            Repeater {
                objectName: "labsMessageExpiryRows"
                model: jobModel
                delegate: ColumnLayout {
                    id: jobRow
                    required property string jobId
                    required property string roomId
                    required property string eventId
                    required property string threadRootId
                    required property double dueUtcMs
                    required property double nextRetryUtcMs
                    required property string jobState
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing4
                    objectName: "scheduledRemovalRow"
                    readonly property string scheduledEventId: eventId

                    Label {
                        objectName: "scheduledRemovalDue"
                        Layout.fillWidth: true
                        text: qsTr("Due %1").arg(root.formatDue(dueUtcMs))
                        textFormat: Text.PlainText
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                    }
                    Label {
                        objectName: "scheduledRemovalStatus"
                        Layout.fillWidth: true
                        text: root.statusText(jobState, nextRetryUtcMs)
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: jobState === "failed"
                               || jobState === "outcomeUnknown"
                               ? AppTheme.stormDanger : AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        AppButton {
                            objectName: "scheduledRemovalOpen"
                            text: qsTr("Open message")
                            kind: "ghost"
                            size: "sm"
                            Accessible.name: qsTr("Open the scheduled message")
                            onClicked: app.activity.openEvent(roomId, eventId,
                                                              threadRootId)
                        }
                        AppButton {
                            objectName: "scheduledRemovalCancel"
                            visible: root.canCancel(jobState)
                            text: qsTr("Cancel")
                            kind: "ghost"
                            size: "sm"
                            Accessible.name: qsTr("Cancel this scheduled removal")
                            onClicked: app.messageExpiry.cancel(jobId)
                        }
                        AppButton {
                            objectName: "scheduledRemovalRetry"
                            visible: root.canRetry(jobState)
                            text: qsTr("Retry")
                            kind: "secondary"
                            size: "sm"
                            Accessible.name: qsTr("Retry this removal")
                            onClicked: app.messageExpiry.retry(jobId)
                        }
                    }
                }
            }
        }
    }

    AppDialog {
        id: offDialog
        objectName: "labsMessageExpiryOffDialog"
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.NoButton
        title: qsTr("Turn off Remove later?")
        width: Math.min(440, parent ? parent.width - AppTheme.spacing24 * 2 : 440)
        onOpened: keepPausedButton.forceActiveFocus()
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("Pending removals stay paused while Remove later is "
                           + "off. Keep them for later, or cancel every one "
                           + "that has not been sent yet.")
                color: AppTheme.stormText
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Item { Layout.fillWidth: true }
                AppButton {
                    id: keepPausedButton
                    objectName: "labsMessageExpiryKeepPaused"
                    text: qsTr("Keep them paused")
                    kind: "secondary"
                    onClicked: {
                        app.settings.labsMessageExpiry = false
                        offDialog.close()
                    }
                }
                AppButton {
                    objectName: "labsMessageExpiryCancelAll"
                    text: qsTr("Cancel all pending")
                    kind: "dangerPrimary"
                    onClicked: {
                        app.settings.labsMessageExpiry = false
                        root.cancelAll()
                        offDialog.close()
                    }
                }
            }
        }
    }
}
