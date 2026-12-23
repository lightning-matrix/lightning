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
    spacing: AppTheme.settingsRowGap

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

    SettingsSeparator { }
    SettingsHeading {
        objectName: "labsMessageExpiryHeading"
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        text: qsTr("Remove messages later")
    }

    SettingsCard {
        separated: false
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap

            SettingsSwitchRow {
                switchName: "labsMessageExpirySwitch"
                text: qsTr("Remove messages later")
                checked: root.enabledSetting
                switchEnabled: !!app.settings && !!app.messageExpiry
                onToggled: {
                    if (root.enabledSetting && root.hasPending) {
                        offDialog.open()
                        return
                    }
                    app.settings.labsMessageExpiry = !root.enabledSetting
                }
            }
            SettingsHint {
                objectName: "labsMessageExpiryHelp"
                text: app.messageExpiry ? app.messageExpiry.limitationText : ""
            }
            SettingsHint {
                objectName: "labsMessageExpiryError"
                visible: !!app.messageExpiry
                         && app.messageExpiry.lastError.length > 0
                text: app.messageExpiry ? app.messageExpiry.lastError : ""
                color: AppTheme.stormDanger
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
            SettingsHeading {
                objectName: "labsMessageExpiryListHeading"
                visible: root.jobs.length > 0
                level: 3
                Layout.topMargin: AppTheme.settingsGroupGap
                text: qsTr("Scheduled removals")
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
                    SettingsHint {
                        objectName: "scheduledRemovalStatus"
                        text: root.statusText(jobState, nextRetryUtcMs)
                        color: jobState === "failed"
                               || jobState === "outcomeUnknown"
                               ? AppTheme.stormDanger : AppTheme.stormTextMuted
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        SettingsButton {
                            objectName: "scheduledRemovalOpen"
                            text: qsTr("Open message")
                            kind: "ghost"
                            size: "sm"
                            Accessible.name: qsTr("Open the scheduled message")
                            onClicked: app.activity.openEvent(roomId, eventId,
                                                              threadRootId)
                        }
                        SettingsButton {
                            objectName: "scheduledRemovalCancel"
                            visible: root.canCancel(jobState)
                            text: qsTr("Cancel")
                            kind: "ghost"
                            size: "sm"
                            Accessible.name: qsTr("Cancel this scheduled removal")
                            onClicked: app.messageExpiry.cancel(jobId)
                        }
                        SettingsButton {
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
            spacing: AppTheme.settingsRowGap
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
                SettingsButton {
                    id: keepPausedButton
                    objectName: "labsMessageExpiryKeepPaused"
                    text: qsTr("Keep them paused")
                    kind: "secondary"
                    onClicked: {
                        app.settings.labsMessageExpiry = false
                        offDialog.close()
                    }
                }
                SettingsButton {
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
