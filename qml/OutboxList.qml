import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// The account-wide SDK send queue. Rows the composer is still preparing or
// handing to the SDK stay in the composer tray.
ListView {
    id: list
    objectName: "outboxList"
    SmoothWheelArea {}

    property var outbox: (typeof app !== "undefined" && app && app.outbox)
                         ? app.outbox : null
    property string mediaKeepState: (typeof app !== "undefined" && app
                                     && app.mediaKeepState !== undefined)
                                    ? app.mediaKeepState : ""
    signal conversationOpened(string roomId, string threadRoot)

    function queueDurable() {
        return !!outbox && outbox.health === "healthy"
    }
    function mediaDurable() {
        // Partial retention cannot guarantee the bytes of this attachment.
        return mediaKeepState === "kept"
    }
    function durable(row) {
        return queueDurable() && (!row.attachment || mediaDurable())
    }
    function progressLabel(row) {
        var p = row.progress
        if (!p || typeof p !== "object")
            return ""
        var current = Number(p.current)
        var total = Number(p.total)
        if (!isFinite(current) || !isFinite(total) || total <= 0)
            return ""
        var percent = Math.max(0, Math.min(100, Math.floor(current * 100 / total)))
        return qsTr("Uploading %1%").arg(percent)
    }
    function stateLabel(row) {
        switch (row.state) {
        case "queued":
            if (row.progressRestarted)
                return qsTr("Retrying from the start")
            return durable(row) ? qsTr("Queued (kept across restarts)")
                                : qsTr("Queued for this session only")
        case "uploading":
        case "sending":
            if (row.progressRestarted)
                return qsTr("Retrying from the start")
            return progressLabel(row) || qsTr("Sending")
        case "uploaded":
            return qsTr("Uploaded, waiting for the server to accept the message")
        case "waiting_retry": {
            var hint = Number(row.retryAfterMs)
            if (isFinite(hint) && hint > 0) {
                var seconds = Math.max(1, Math.ceil(hint / 1000))
                return qsTr("Waiting to retry (about %1 s)").arg(seconds)
            }
            return qsTr("Waiting to retry")
        }
        case "action_needed":
            return qsTr("Needs attention")
        case "cancelling":
            return qsTr("Cancelling")
        case "sent":
            return qsTr("Sent")
        default:
            // An unrecognised state is never evidence of delivery.
            return qsTr("Outcome unknown")
        }
    }
    function retryRelevant(state) {
        return state === "waiting_retry" || state === "action_needed"
    }
    function cancelRelevant(state) {
        return state === "queued" || state === "sending"
            || state === "uploading" || state === "uploaded"
            || state === "waiting_retry" || state === "action_needed"
    }
    function retryExplanation(row) {
        return row.retryable ? "" : qsTr("This message cannot be retried.")
    }
    function cancelExplanation(row) {
        return row.cancelable ? "" : qsTr("This message can no longer be cancelled.")
    }
    function isolate(name) {
        var n = String(name === undefined || name === null ? "" : name)
        n = n.replace(/[\u202A-\u202E\u2066-\u2069]/g, "")
        return "\u2068" + n + "\u2069"
    }
    function rowAccessibleName(row) {
        return stateLabel(row) + ", " + isolate(row.roomName)
    }
    function openRow(row) {
        if (!outbox || !row)
            return
        outbox.openConversation(row.roomId, row.threadRoot || "")
        list.conversationOpened(row.roomId, row.threadRoot || "")
    }
    function openCurrent() {
        if (currentItem)
            openRow(currentItem)
    }
    function retryRow(row) {
        if (outbox)
            outbox.retry(row.roomId, row.transactionId)
    }
    function cancelRow(row) {
        if (outbox)
            outbox.cancel(row.roomId, row.transactionId)
    }

    clip: true
    spacing: AppTheme.spacing4
    model: outbox
    activeFocusOnTab: true
    keyNavigationEnabled: true
    currentIndex: 0
    Accessible.role: Accessible.List
    Accessible.name: qsTr("Unsent messages")
    Keys.onReturnPressed: if (currentItem) list.openRow(currentItem)
    Keys.onEnterPressed: if (currentItem) list.openRow(currentItem)
    Keys.onSpacePressed: if (currentItem) list.openRow(currentItem)
    ScrollBar.vertical: ScrollBar { }

    header: Label {
        width: list.width
        visible: !!list.outbox && list.outbox.health !== "healthy"
        wrapMode: Text.WordWrap
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textMeta
        text: !!list.outbox && list.outbox.health === "unavailable"
              ? qsTr("The send queue cannot be read right now. Showing the last known items.")
              : qsTr("Some rooms could not be read, so this list may be incomplete.")
    }

    delegate: Rectangle {
        id: row
        required property int index
        required property string roomId
        required property string roomName
        required property string transactionId
        required property string threadRoot
        required property string preview
        required property var attachment
        required property string state
        required property var progress
        required property bool progressRestarted
        required property bool retryable
        required property bool cancelable
        required property string errorCategory
        required property real retryAfterMs
        objectName: "outboxRow"
        width: ListView.view.width
        implicitHeight: rowContent.implicitHeight + AppTheme.spacing12 * 2
        radius: AppTheme.radiusTile
        color: rowHover.hovered ? AppTheme.stormSelection : AppTheme.stormInset
        border.width: row.ListView.isCurrentItem && list.activeFocus ? 2 : 1
        border.color: AppTheme.stormBorder
        Accessible.role: Accessible.Button
        Accessible.name: list.rowAccessibleName(row)
        Accessible.description: list.stateLabel(row)
        Accessible.onPressAction: list.openRow(row)
        HoverHandler { id: rowHover }
        TapHandler {
            gesturePolicy: TapHandler.WithinBounds
            onTapped: {
                list.currentIndex = row.index
                list.openRow(row)
            }
        }
        RowLayout {
            id: rowContent
            anchors.fill: parent
            anchors.margins: AppTheme.spacing12
            spacing: AppTheme.spacing8
            Icon {
                Layout.alignment: Qt.AlignTop
                name: row.state === "sent" ? "check"
                      : row.state === "action_needed"
                        || row.state === "waiting_retry" ? "error"
                      : row.state === "unknown" ? "info" : "schedule"
                size: 18
                color: row.state === "action_needed"
                       || row.state === "waiting_retry"
                       ? AppTheme.danger : AppTheme.stormText
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing2
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing6
                    Label {
                        Layout.fillWidth: true
                        text: row.roomName
                        textFormat: Text.PlainText
                        color: AppTheme.stormText
                        font.weight: AppTheme.weightStrong
                        font.pixelSize: AppTheme.textBody
                        elide: Text.ElideRight
                    }
                    Label {
                        objectName: "outboxStateLabel"
                        text: list.stateLabel(row)
                        textFormat: Text.PlainText
                        color: row.state === "action_needed"
                               || row.state === "waiting_retry"
                               ? AppTheme.danger : AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                        elide: Text.ElideRight
                    }
                }
                Label {
                    visible: row.preview.length > 0
                    Layout.fillWidth: true
                    text: row.preview
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }
                Label {
                    visible: !!row.attachment
                    Layout.fillWidth: true
                    text: row.attachment
                          ? (row.attachment.filename || "") : ""
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textMeta
                    elide: Text.ElideRight
                }
            }
            ColumnLayout {
                spacing: AppTheme.spacing4
                AppButton {
                    objectName: "outboxOpen"
                    storm: true
                    kind: "secondary"
                    size: "sm"
                    text: qsTr("Open conversation")
                    onClicked: list.openRow(row)
                }
                RowLayout {
                    spacing: AppTheme.spacing4
                    AppButton {
                        objectName: "outboxRetry"
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: qsTr("Retry")
                        readonly property string disabledReason: list.retryExplanation(row)
                        visible: row.retryable || list.retryRelevant(row.state)
                        enabled: row.retryable
                        Accessible.description: disabledReason
                        ToolTip.text: disabledReason
                        ToolTip.visible: hovered && ToolTip.text.length > 0
                        onClicked: list.retryRow(row)
                    }
                    AppButton {
                        objectName: "outboxCancel"
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: qsTr("Cancel")
                        readonly property string disabledReason: list.cancelExplanation(row)
                        visible: row.cancelable || list.cancelRelevant(row.state)
                        enabled: row.cancelable
                        Accessible.description: disabledReason
                        ToolTip.text: disabledReason
                        ToolTip.visible: hovered && ToolTip.text.length > 0
                        onClicked: list.cancelRow(row)
                    }
                }
            }
        }
    }
}
