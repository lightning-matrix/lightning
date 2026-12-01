import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Schedules an ordinary server redaction of this account's own messages.
// The absolute time is local; the limitation text never promises erasure.
AppDialog {
    id: root
    objectName: "messageExpiryDialog"
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    standardButtons: Dialog.NoButton
    width: Math.min(460, parent ? parent.width - AppTheme.spacing24 * 2 : 460)

    property string roomId: ""
    property var eventIds: []
    property string threadRootId: ""
    property string accountLabel: ""
    property string choice: "1h"
    property real referenceNowMs: 0
    property real lastDueMs: 0
    property string resultStatus: ""
    property string resultText: ""
    onOpened: presetControl.forceActiveFocus()

    readonly property int messageCount: root.eventIds ? root.eventIds.length : 0
    readonly property bool submitted: root.resultStatus.length > 0
    readonly property real dueMs: root.chosenDueMs()
    readonly property bool customInvalid:
        root.choice === "custom" && root.dueMs <= Date.now()
    readonly property bool canSubmit:
        !root.submitted && root.messageCount > 0 && root.dueMs > Date.now()
    readonly property string limitation:
        app.messageExpiry ? app.messageExpiry.limitationText : ""

    function clockFormat() {
        return app.settings ? app.settings.clockTimeFormat : "HH:mm"
    }
    function formatDue(ms) {
        if (!(ms > 0))
            return ""
        return Qt.formatDateTime(new Date(ms),
                                 "d MMM yyyy " + root.clockFormat())
    }
    function chosenDueMs() {
        const base = root.referenceNowMs
        switch (root.choice) {
        case "1h":
            return base + 60 * 60 * 1000
        case "1d":
            return base + 24 * 60 * 60 * 1000
        case "1w":
            return base + 7 * 24 * 60 * 60 * 1000
        case "custom":
            return root.customDueMs()
        }
        return -1
    }
    function customDueMs() {
        const dateText = root.customDateText()
        const timeText = root.customTimeText()
        const dp = dateText.split("-")
        const tp = timeText.split(":")
        if (dp.length !== 3 || tp.length !== 2)
            return -1
        const y = parseInt(dp[0], 10)
        const mo = parseInt(dp[1], 10)
        const d = parseInt(dp[2], 10)
        const h = parseInt(tp[0], 10)
        const mi = parseInt(tp[1], 10)
        if (!(y >= 1970 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31
              && h >= 0 && h <= 23 && mi >= 0 && mi <= 59))
            return -1
        const picked = new Date(y, mo - 1, d, h, mi, 0, 0)
        if (picked.getFullYear() !== y || picked.getMonth() !== mo - 1
                || picked.getDate() !== d || picked.getHours() !== h
                || picked.getMinutes() !== mi)
            return -1
        return picked.getTime()
    }
    function customDateText() { return customDate.text.trim() }
    function customTimeText() { return customTime.text.trim() }

    function selectPreset(value) {
        root.choice = value
        root.resultStatus = ""
        root.resultText = ""
    }

    function resultTextFor(result) {
        const scheduled = result.scheduled !== undefined
                          ? Number(result.scheduled) : 0
        const refused = result.refused !== undefined
                        ? Number(result.refused) : 0
        switch (result.status) {
        case "ok":
            return qsTr("Scheduled %1 of %2 messages for %3.")
                .arg(scheduled).arg(root.messageCount)
                .arg(root.formatDue(root.lastDueMs))
        case "partial":
            return qsTr("Scheduled %1 of %2 messages; %3 could not be scheduled.")
                .arg(scheduled).arg(root.messageCount).arg(refused)
        case "full":
            return scheduled > 0
                ? qsTr("Scheduled %1 of %2 messages; the remove-later "
                       + "schedule is now full.")
                    .arg(scheduled).arg(root.messageCount)
                : qsTr("The remove-later schedule is full. Nothing was added.")
        case "persistFailed":
            return scheduled > 0
                ? qsTr("Scheduled %1 of %2 messages, but the schedule could "
                       + "not be saved. The removals saved so far stay "
                       + "scheduled.")
                    .arg(scheduled).arg(root.messageCount)
                : qsTr("The remove-later schedule could not be saved. "
                       + "Nothing was scheduled.")
        case "featureOff":
            return qsTr("Remove later is turned off in Labs.")
        default:
            return qsTr("Nothing could be scheduled.")
        }
    }

    function submit() {
        if (!root.canSubmit)
            return
        const due = root.dueMs
        root.lastDueMs = due
        const result = app.messageExpiry.schedule(
            root.roomId, root.eventIds, root.threadRootId, due)
        root.resultStatus = result.status !== undefined
                            ? String(result.status) : "invalid"
        root.resultText = root.resultTextFor(result)
    }

    function openFor(roomId, eventIds, threadRootId, accountLabel) {
        root.roomId = roomId || ""
        root.eventIds = eventIds || []
        root.threadRootId = threadRootId || ""
        root.accountLabel = accountLabel || ""
        root.choice = "1h"
        root.resultStatus = ""
        root.resultText = ""
        root.lastDueMs = 0
        root.referenceNowMs = Date.now()
        const suggested = new Date(root.referenceNowMs + 60 * 60 * 1000)
        customDate.text = Qt.formatDate(suggested, "yyyy-MM-dd")
        customTime.text = Qt.formatTime(suggested, "HH:mm")
        root.open()
    }

    contentItem: ColumnLayout {
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Remove later")
        spacing: AppTheme.spacing12

        Label {
            objectName: "messageExpiryAccount"
            Layout.fillWidth: true
            text: qsTr("Account: %1").arg(root.accountLabel)
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
        }
        Label {
            objectName: "messageExpiryCount"
            Layout.fillWidth: true
            text: qsTr("%n selected message(s) will be removed.", "",
                       root.messageCount)
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
        }
        SegmentedControl {
            id: presetControl
            objectName: "messageExpiryPresets"
            storm: true
            fitWidth: true
            Layout.fillWidth: true
            model: [
                { value: "1h", label: qsTr("1 hour") },
                { value: "1d", label: qsTr("1 day") },
                { value: "1w", label: qsTr("1 week") },
                { value: "custom", label: qsTr("Custom") }
            ]
            current: root.choice
            onActivated: (value) => root.selectPreset(value)
        }
        RowLayout {
            Layout.fillWidth: true
            visible: root.choice === "custom"
            spacing: AppTheme.spacing8
            AppTextField {
                id: customDate
                objectName: "messageExpiryCustomDate"
                storm: true
                Layout.fillWidth: true
                placeholderText: qsTr("yyyy-mm-dd")
                Accessible.name: qsTr("Date to remove the messages")
                onTextChanged: root.resultStatus = ""
                onAccepted: root.submit()
            }
            AppTextField {
                id: customTime
                objectName: "messageExpiryCustomTime"
                storm: true
                Layout.preferredWidth: 96
                placeholderText: qsTr("hh:mm")
                Accessible.name: qsTr("Time to remove the messages")
                onTextChanged: root.resultStatus = ""
                onAccepted: root.submit()
            }
        }
        Label {
            objectName: "messageExpiryCustomInvalid"
            Layout.fillWidth: true
            visible: root.customInvalid
            text: qsTr("Pick a real future date and time.")
            wrapMode: Text.WordWrap
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.textMeta
        }
        Label {
            objectName: "messageExpiryAbsolute"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.customInvalid ? ""
                  : qsTr("Removal due %1, your local time.")
                    .arg(root.formatDue(root.dueMs))
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
        }
        Label {
            objectName: "messageExpiryLimitation"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.limitation
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }
        Label {
            objectName: "messageExpiryResult"
            Layout.fillWidth: true
            visible: root.resultStatus.length > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.resultText
            color: root.resultStatus === "ok" || root.resultStatus === "partial"
                   ? AppTheme.stormText : AppTheme.stormDanger
            font.pixelSize: AppTheme.textBody
            Accessible.role: Accessible.AlertMessage
            Accessible.name: text
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "messageExpiryCancel"
                visible: !root.submitted
                text: qsTr("Cancel")
                kind: "ghost"
                onClicked: root.close()
            }
            AppButton {
                objectName: "messageExpirySchedule"
                visible: !root.submitted
                text: qsTr("Schedule")
                kind: "primary"
                enabled: root.canSubmit
                Accessible.name: qsTr("Schedule these removals")
                onClicked: root.submit()
            }
            AppButton {
                objectName: "messageExpiryClose"
                visible: root.submitted
                text: qsTr("Close")
                kind: "primary"
                onClicked: root.close()
            }
        }
    }
}
