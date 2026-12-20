import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    property ConversationPane pane: app.focusedPane
    objectName: "sendLaterDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var scheduler: app.scheduledSends
    property var message: ({})
    property string choice: "30m"
    property string repeatChoice: "none"
    property string editingId: ""
    property string scheduleError: ""
    property ConversationPane openerPane: null
    property var openerTarget: null
    property bool openerCaptured: false
    property string openedRoomId: ""
    property string openedAccountId: ""
    property double clockMs: Date.now()
    Timer {
        interval: 15000
        repeat: true
        triggeredOnStart: true
        running: root.visible
        onTriggered: root.clockMs = Date.now()
    }

    function openFor(snapshot) {
        openerPane = pane
        openerTarget = pane ? pane.composer : null
        openerCaptured = true
        message = snapshot || ({})
        openedRoomId = pane ? pane.roomId : ""
        openedAccountId = app.accounts ? app.accounts.activeUserId : ""
        clockMs = Date.now()
        choice = "30m"
        repeatChoice = "none"
        editingId = ""
        scheduleError = ""
        // Date and time come from ONE instant (now + 1 h): taking the date
        // from now and the time from now + 1 h opened a PAST time after 23:00.
        var suggested = new Date(Date.now() + 60 * 60 * 1000)
        customDate.text = Qt.formatDate(suggested, "yyyy-MM-dd")
        customTime.text = Qt.formatTime(suggested, "HH:mm")
        if (scheduler)
            scheduler.probeSupport()
        open()
    }
    readonly property bool hasMessage: !!message
                                       && ((!!message.body && message.body.length > 0)
                                           || message.withAttachments === true)
    readonly property string roomId: hasMessage ? message.roomId : pane.roomId

    function targetStillOpen() {
        return root.openerCaptured && !!root.openerPane
            && root.openerPane === pane
            && !!root.openerTarget && root.openerTarget === pane.composer
            && root.openedRoomId === pane.roomId
            && root.openedAccountId
               === (app.accounts ? app.accounts.activeUserId : "")
    }

    function submit() {
        root.clockMs = Date.now()
        if (!root.hasMessage || root.customInvalid || !root.targetStillOpen())
            return
        var at = root.sendAtMs()
        if (at < 0)
            return
        var message = root.message
        if (message.withAttachments === true) {
            // Checked before anything uploads: past this point nothing is refused.
            if (!root.scheduler.hasRoomFor(
                    root.openerPane.composer.attachments.rowCount() + 1))
                return
            message = Object.assign({}, root.message)
            var prepared = root.openerPane.composer.prepareAttachmentsForSchedule(
                message.roomId,
                message.captionable === true ? message.body : "",
                message.mentionIds || [],
                message.threadRootId || "",
                message.replyToEventId || "")
            if (prepared.error && prepared.error.length > 0) {
                root.scheduleError = prepared.error
                return
            }
            if (!prepared.ready)
                return
            root.scheduleError = ""
            message.media = prepared.media
            if (prepared.captioned)
                message.body = ""
        }
        if (root.repeatChoice !== "none"
            && message.withAttachments !== true)
            message.repeat = root.repeatChoice
        message.timeZone = root.scheduler.localTimeZone()
        var id = root.scheduler.schedule(message, at)
        if (id.length > 0) {
            root.openerPane.composer.clear()
            root.close()
        }
    }

    function commitEdit(entryId, text) {
        var body = text.trim()
        root.editingId = ""
        if (body.length > 0)
            root.scheduler.updateText(entryId, text, "")
    }

    function sendAtMs() {
        var now = new Date(root.clockMs)
        switch (root.choice) {
        case "30m": return now.getTime() + 30 * 60 * 1000
        case "tonight": {
            var t = new Date(now.getFullYear(), now.getMonth(), now.getDate(), 20, 0, 0, 0)
            if (t.getTime() <= now.getTime())
                t = new Date(t.getTime() + 24 * 60 * 60 * 1000)
            return t.getTime()
        }
        case "tomorrow": {
            var m = new Date(now.getFullYear(), now.getMonth(), now.getDate() + 1, 9, 0, 0, 0)
            return m.getTime()
        }
        case "custom": {
            var parsed = Date.fromLocaleString(Qt.locale(AppLocale.name),
                                               customDate.text + " " + customTime.text,
                                               "yyyy-MM-dd HH:mm")
            if (isNaN(parsed.getTime()) || parsed.getTime() <= now.getTime())
                return -1
            return parsed.getTime()
        }
        }
        return -1
    }
    readonly property bool customInvalid: root.choice === "custom" && root.sendAtMs() < 0
    readonly property double repeatNextMs: {
        if (!scheduler || root.repeatChoice === "none" || root.sendAtMs() < 0)
            return -1
        return scheduler.nextOccurrenceFor(root.sendAtMs(), root.repeatChoice,
                                           scheduler.localTimeZone())
    }
    readonly property bool serverMode: {
        if (!scheduler || !hasMessage || root.repeatChoice !== "none")
            return false
        var support = scheduler.serverScheduling
        return scheduler.wouldUseServer(message.roomId,
                                        message.threadRootId || "",
                                        message.replyToEventId || "")
    }
    property bool encryptedRoom: false
    function refreshEncryptedRoom() {
        encryptedRoom = !!scheduler && root.roomId !== ""
                        && scheduler.roomIsEncrypted(root.roomId)
    }
    onOpened: refreshEncryptedRoom()
    onRoomIdChanged: refreshEncryptedRoom()
    readonly property var listedPending: {
        if (!scheduler)
            return []
        if (root.hasMessage)
            return root.roomPending
        return scheduler.pending
    }
    readonly property var roomPending: {
        if (!scheduler)
            return []
        var all = scheduler.pending
        var out = []
        for (var i = 0; i < all.length; ++i)
            if (all[i].roomId === root.roomId)
                out.push(all[i])
        return out
    }
    function whenLabel(ms) {
        return Qt.locale(AppLocale.name).toString(new Date(ms),
                                                  "ddd d MMM "
                                                  + app.settings.clockTimeFormat
                                                  + " t")
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        Label {
            text: root.hasMessage ? qsTr("Send later") : qsTr("Scheduled messages")
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: root.hasMessage
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                visible: text.length > 0
                text: root.message.body || ""
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textBody
                elide: Text.ElideRight
                maximumLineCount: 2
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            Label {
                visible: root.message.withAttachments === true
                Layout.fillWidth: true
                text: qsTr("With the attachments in the composer. They are uploaded now.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                wrapMode: Text.WordWrap
            }
            SegmentedControl {
                objectName: "sendLaterPresets"
                storm: true
                dense: true
                fitWidth: true
                Layout.fillWidth: true
                model: [
                    { value: "30m", label: qsTr("In 30 minutes") },
                    { value: "tonight", label: qsTr("Tonight") },
                    { value: "tomorrow", label: qsTr("Tomorrow morning") },
                    { value: "custom", label: qsTr("Pick date & time") }
                ]
                current: root.choice
                onActivated: (value) => root.choice = value
            }
            RowLayout {
                Layout.fillWidth: true
                visible: root.choice === "custom"
                spacing: AppTheme.spacing8
                AppTextField {
                    id: customDate
                    objectName: "sendLaterDate"
                    storm: true
                    Layout.fillWidth: true
                    placeholderText: qsTr("yyyy-mm-dd")
                    inputMask: "9999-99-99"
                    onAccepted: root.submit()
                }
                AppTextField {
                    id: customTime
                    objectName: "sendLaterTime"
                    storm: true
                    Layout.preferredWidth: 90
                    placeholderText: qsTr("hh:mm")
                    inputMask: "99:99"
                    onAccepted: root.submit()
                }
            }
            Label {
                visible: root.customInvalid
                text: qsTr("Pick a date and time in the future.")
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
            }
            Label {
                objectName: "sendLaterError"
                Layout.fillWidth: true
                visible: root.scheduleError.length > 0
                text: root.scheduleError
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
                wrapMode: Text.WordWrap
            }
            Label {
                Layout.fillWidth: true
                visible: !root.customInvalid
                text: qsTr("Sends %1 (%2).").arg(root.whenLabel(root.sendAtMs()))
                                          .arg(root.scheduler
                                               ? root.scheduler.localTimeZone()
                                               : "")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
            }
            RowLayout {
                Layout.fillWidth: true
                visible: root.message.withAttachments !== true
                spacing: AppTheme.spacing8
                Label {
                    text: qsTr("Repeat")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textMeta
                }
                AppComboBox {
                    id: repeatCombo
                    objectName: "sendLaterRepeat"
                    storm: true
                    Layout.fillWidth: true
                    textRole: "label"
                    valueRole: "value"
                    model: [
                        { label: qsTr("Once"), value: "none" },
                        { label: qsTr("Every day"), value: "daily" },
                        { label: qsTr("Every week"), value: "weekly" }
                    ]
                    Component.onCompleted: syncToValue(root.repeatChoice)
                    Connections {
                        target: root
                        function onRepeatChoiceChanged() {
                            repeatCombo.syncToValue(root.repeatChoice)
                        }
                    }
                    onActivated: root.repeatChoice = currentValue
                    Accessible.name: qsTr("Repeat this message")
                }
            }
            Label {
                Layout.fillWidth: true
                visible: root.repeatChoice !== "none"
                         && root.message.withAttachments !== true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("Repeats in Lightning's own queue at the same local "
                           + "time; a missed occurrence is skipped, not sent late.")
            }
            Label {
                Layout.fillWidth: true
                visible: root.repeatNextMs >= 0
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("Next occurrence: %1 (%2).")
                      .arg(root.whenLabel(root.repeatNextMs))
                      .arg(root.scheduler ? root.scheduler.localTimeZone() : "")
            }
            Label {
                objectName: "sendLaterModeLine"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: root.serverMode ? AppTheme.stormTextMuted : AppTheme.stormText
                font.pixelSize: AppTheme.textMeta
                text: root.serverMode
                      ? qsTr("Your homeserver will hold this message and send it at that time, even if Lightning is closed.")
                      : root.encryptedRoom
                        ? qsTr("Lightning will keep this message and send it at that time. Lightning must be running and connected then — and because this room is encrypted, the message is kept only in memory: closing Lightning discards it.")
                        : qsTr("Lightning will keep this message and send it at that time. Lightning must be running and connected then.")
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    text: qsTr("Cancel")
                    kind: "ghost"
                    onClicked: root.close()
                }
                AppButton {
                    objectName: "sendLaterConfirm"
                    text: qsTr("Schedule")
                    kind: "primary"
                    enabled: !root.customInvalid
                    onClicked: root.submit()
                }
            }
        }

        Label {
            visible: pendingRepeater.count > 0
            text: qsTr("Pending in this room")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }
        Label {
            visible: !root.hasMessage && pendingRepeater.count === 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Nothing is scheduled for this room.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
        }
        Label {
            Layout.fillWidth: true
            visible: pendingRepeater.count > 0
            wrapMode: Text.WordWrap
            text: qsTr("Times are shown in your local time zone. Lightning "
                       + "must be running and connected for its own schedule; "
                       + "a repeating message never uses the server.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }
        Repeater {
            id: pendingRepeater
            objectName: "sendLaterPendingList"
            model: root.listedPending
            delegate: Rectangle {
                required property var modelData
                Layout.fillWidth: true
                radius: AppTheme.radiusTile
                color: AppTheme.stormInset
                border.width: 1
                border.color: AppTheme.stormBorder
                implicitHeight: pendingCol.implicitHeight + AppTheme.spacing12 * 2
                ColumnLayout {
                    id: pendingCol
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing12
                    spacing: AppTheme.spacing6
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        Label {
                            text: root.whenLabel(modelData.sendAtMs)
                            color: AppTheme.stormText
                            font.family: AppTheme.monoFont
                            font.pixelSize: AppTheme.textMeta
                        }
                        Label {
                            visible: !root.hasMessage && modelData.roomId !== root.roomId
                            text: qsTr("in %1").arg(modelData.roomName || modelData.roomId)
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                            elide: Text.ElideRight
                            Layout.maximumWidth: 160
                        }
                        StatusChip {
                            storm: true
                            label: modelData.mode === "server" ? qsTr("Server") : qsTr("Lightning")
                            tone: modelData.mode === "server" ? "success" : "neutral"
                        }
                        StatusChip {
                            storm: true
                            visible: modelData.status === "failed"
                            label: qsTr("Failed")
                            tone: "danger"
                        }
                        StatusChip {
                            storm: true
                            visible: modelData.volatile === true
                            label: qsTr("Memory only")
                            tone: "neutral"
                        }
                        StatusChip {
                            storm: true
                            visible: modelData.repeat === "daily"
                                     || modelData.repeat === "weekly"
                            label: modelData.repeat === "weekly"
                                   ? qsTr("Weekly") : qsTr("Daily")
                            tone: "neutral"
                        }
                        Label {
                            visible: (modelData.timeZone || "").length > 0
                                     && (modelData.repeat === "daily"
                                         || modelData.repeat === "weekly")
                            text: qsTr("Next in %1").arg(modelData.timeZone || "")
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                            elide: Text.ElideRight
                            Layout.maximumWidth: 220
                        }
                        Item { Layout.fillWidth: true }
                    }
                    Label {
                        visible: (modelData.media || "").length > 0
                        Layout.fillWidth: true
                        text: modelData.uploading
                              ? qsTr("Uploading %1…").arg(modelData.media)
                              : qsTr("Attachment: %1").arg(modelData.media)
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textMeta
                        elide: Text.ElideMiddle
                        textFormat: Text.PlainText
                    }
                    Label {
                        visible: root.editingId !== modelData.id
                                 && (modelData.body || "").length > 0
                        Layout.fillWidth: true
                        text: modelData.body
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                        maximumLineCount: 3
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    AppTextField {
                        id: editField
                        objectName: "sendLaterEditField"
                        visible: root.editingId === modelData.id
                        storm: true
                        Layout.fillWidth: true
                        text: modelData.body
                        onAccepted: root.commitEdit(modelData.id, text)
                    }
                    Label {
                        visible: (modelData.error || "").length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: modelData.error || ""
                        color: AppTheme.stormDanger
                        font.pixelSize: AppTheme.textMeta
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing6
                        AppButton {
                            storm: true
                            kind: "secondary"
                            size: "sm"
                            text: qsTr("Send now")
                            enabled: !modelData.busy
                            onClicked: root.scheduler.sendNow(modelData.id)
                        }
                        AppButton {
                            storm: true
                            kind: "ghost"
                            size: "sm"
                            objectName: "sendLaterEditToggle"
                            visible: (modelData.media || "").length === 0
                            text: root.editingId === modelData.id ? qsTr("Done") : qsTr("Edit text")
                            enabled: !modelData.busy
                            onClicked: {
                                if (root.editingId === modelData.id) {
                                    root.commitEdit(modelData.id, editField.text)
                                } else {
                                    root.editingId = modelData.id
                                }
                            }
                        }
                        AppButton {
                            storm: true
                            kind: "ghost"
                            size: "sm"
                            text: qsTr("+1 hour")
                            enabled: !modelData.busy
                            onClicked: root.scheduler.reschedule(
                                           modelData.id,
                                           Math.max(modelData.sendAtMs, Date.now())
                                               + 60 * 60 * 1000)
                        }
                        AppButton {
                            storm: true
                            kind: "danger"
                            size: "sm"
                            text: qsTr("Cancel")
                            enabled: !modelData.busy || modelData.uploading === true
                            onClicked: root.scheduler.cancel(modelData.id)
                        }
                    }
                }
            }
        }
        RowLayout {
            visible: !root.hasMessage
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                text: qsTr("Close")
                kind: "primary"
                onClicked: root.close()
            }
        }
    }
}
