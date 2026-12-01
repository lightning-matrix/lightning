import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Guided report: one dialog, C++ owns the draft. Nothing is sent before the
// review step's Send.
Dialog {
    id: root
    objectName: "reportDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    height: Math.min(620, parent ? parent.height - AppTheme.spacing24 * 2 : 620)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var draft: app.moderation.reportDraft
    readonly property bool active: !!draft && (draft.kind || "").length > 0
    readonly property string state: active ? draft.state : ""
    readonly property string kind: active ? draft.kind : ""
    readonly property var evidence: active && draft.evidence ? draft.evidence : []
    // The controller owns the request fields; the last row is the reason.
    readonly property var requestRows: {
        if (!active || !draft.request || draft.request.length === 0)
            return []
        return draft.request.slice(0, draft.request.length - 1)
    }
    readonly property string reasonLabel: {
        if (!active || !draft.request || draft.request.length === 0)
            return ""
        return draft.request[draft.request.length - 1].label || ""
    }
    readonly property string reasonText: {
        if (!active || !draft.request || draft.request.length === 0)
            return ""
        return draft.request[draft.request.length - 1].value || ""
    }
    property int step: 0
    property bool closeAccepted: false
    property bool closedWhileSending: false
    property bool sendAttempted: false

    readonly property bool dirty: {
        if (!active)
            return false
        if ((draft.category || "").length > 0)
            return true
        if ((draft.note || "").length > 0)
            return true
        if (draft.includeText === true)
            return true
        const rows = evidence
        for (var i = 0; i < rows.length; ++i) {
            if (rows[i].included === true && rows[i].eventId !== draft.eventId)
                return true
        }
        return false
    }

    readonly property var categories: [
        { id: "spam", label: qsTr("Spam"),
          help: qsTr("Bulk messages, advertising or scams.") },
        { id: "harassment", label: qsTr("Harassment"),
          help: qsTr("Abuse, threats or targeted unwanted contact.") },
        { id: "illegal", label: qsTr("Illegal content"),
          help: qsTr("Content that breaks the law.") },
        { id: "impersonation", label: qsTr("Impersonation"),
          help: qsTr("Pretending to be someone else.") },
        { id: "other", label: qsTr("Other"),
          help: qsTr("Anything else the server's administrators should see.") }
    ]

    function reasonTextFor(reason) {
        if (reason === "removed")
            return qsTr("removed")
        if (reason === "not_decrypted")
            return qsTr("not decrypted")
        if (reason === "not_sent")
            return qsTr("not sent yet")
        return ""
    }

    function kindText() {
        if (kind === "room")
            return qsTr("Room report")
        if (kind === "user")
            return qsTr("User report")
        return qsTr("Message report")
    }

    function targetText() {
        if (!active)
            return ""
        if (kind === "room")
            return qsTr("Room %1").arg(draft.roomId)
        if (kind === "user")
            return qsTr("User %1").arg(draft.userId)
        return qsTr("Message from %1").arg(draft.target)
    }

    function sentText() {
        if (!active)
            return ""
        if ((draft.recipient || "").length === 0)
            return qsTr("Report sent to the administrators of your homeserver.")
        return qsTr("Report sent to the administrators of %1.").arg(draft.recipient)
    }

    function toggleEvidence(eventId, on) {
        var ids = []
        for (var i = 0; i < root.evidence.length; ++i) {
            var item = root.evidence[i]
            if (item.eventId === eventId)
                continue
            if (item.included)
                ids.push(item.eventId)
        }
        if (on)
            ids.push(eventId)
        app.moderation.setEvidence(ids)
    }

    function requestClose() {
        if (!active)
            return
        if (state === "sending") {
            // Closing here must not cancel the request; its outcome still
            // reaches the toast through reportFinished.
            closeAccepted = true
            closedWhileSending = true
            close()
            return
        }
        if (state === "sent") {
            closeAccepted = true
            app.moderation.cancelReport()
            return
        }
        if (dirty) {
            discardDialog.open()
            return
        }
        closeAccepted = true
        app.moderation.cancelReport()
    }

    onActiveChanged: {
        if (active) {
            step = 0
            closeAccepted = false
            closedWhileSending = false
            sendAttempted = false
            if (!opened)
                open()
        } else {
            closeAccepted = true
            if (opened)
                close()
        }
    }
    onClosed: {
        if (active && !closeAccepted) {
            if (dirty)
                discardDialog.open()
            else
                app.moderation.cancelReport()
        }
        closeAccepted = false
    }
    onStateChanged: {
        if (closedWhileSending && (state === "sent" || state === "failed")) {
            closedWhileSending = false
            closeAccepted = true
            app.moderation.cancelReport()
        }
    }
    onStepChanged: {
        if (step === 3 && noteField)
            noteField.text = draft.note
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        Keys.onEscapePressed: root.requestClose()

        Label {
            objectName: "reportStepTitle"
            Layout.fillWidth: true
            text: {
                if (root.state === "sending")
                    return qsTr("Sending report…")
                if (root.state === "sent")
                    return qsTr("Report sent")
                if (root.step === 0)
                    return qsTr("What are you reporting?")
                if (root.step === 1)
                    return qsTr("Evidence")
                if (root.step === 2)
                    return qsTr("Message text")
                if (root.step === 3)
                    return qsTr("Note")
                return qsTr("Review")
            }
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            wrapMode: Text.Wrap
            Accessible.name: text
        }

        Label {
            objectName: "reportRecipientNotice"
            Layout.fillWidth: true
            visible: root.active && root.step === 0
            text: qsTr("This report goes to the administrators of %1. It is "
                       + "not sent to the person you report or to room "
                       + "moderators.").arg(root.active ? root.draft.recipient : "")
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textBody
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }

        Label {
            Layout.fillWidth: true
            visible: root.active && root.state !== "sent" && root.state !== "sending"
            text: root.targetText()
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }

        ScrollView {
            id: bodyScroll
            objectName: "reportBodyScroll"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 40
            clip: true
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            ColumnLayout {
                width: bodyScroll.availableWidth
                spacing: AppTheme.spacing12

                StackLayout {
                    Layout.fillWidth: true
                    currentIndex: root.step
                    visible: root.state === "editing" || root.state === "failed"

                    ColumnLayout {
                        spacing: AppTheme.spacing8
                        Repeater {
                            id: categoryList
                            objectName: "reportCategoryList"
                            model: root.categories
                            delegate: ColumnLayout {
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: 0
                                RadioButton {
                                    Layout.fillWidth: true
                                    text: modelData.label
                                    checked: root.active && root.draft.category === modelData.id
                                    font.pixelSize: AppTheme.textBody
                                    palette.windowText: AppTheme.stormText
                                    Accessible.name: modelData.label
                                    Accessible.description: modelData.help
                                    onClicked: {
                                        app.moderation.setCategory(modelData.id)
                                        forceActiveFocus()
                                    }
                                }
                                Label {
                                    Layout.leftMargin: AppTheme.spacing24
                                    Layout.fillWidth: true
                                    text: modelData.help
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.textMeta
                                    wrapMode: Text.Wrap
                                    textFormat: Text.PlainText
                                }
                            }
                        }
                    }

                    ColumnLayout {
                        spacing: AppTheme.spacing8
                        Label {
                            Layout.fillWidth: true
                            text: qsTr("The reported message is always included. You "
                                       + "may add up to four messages already loaded "
                                       + "around it.")
                            color: AppTheme.stormTextSecondary
                            font.pixelSize: AppTheme.textBody
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                        }
                        Repeater {
                            id: evidenceList
                            objectName: "reportEvidenceList"
                            model: root.evidence
                            delegate: SettingsCheckBox {
                                required property var modelData
                                Layout.fillWidth: true
                                checked: modelData.included === true
                                enabled: modelData.includable === true
                                text: modelData.preview
                                      + (modelData.includable === true
                                         ? ""
                                         : " — " + root.reasonTextFor(modelData.reason))
                                Accessible.name: text
                                Accessible.description:
                                    modelData.includable === true ? ""
                                    : root.reasonTextFor(modelData.reason)
                                onClicked: root.toggleEvidence(modelData.eventId, checked)
                            }
                        }
                    }

                    ColumnLayout {
                        spacing: AppTheme.spacing8
                        SettingsCheckBox {
                            id: includeTextCheck
                            objectName: "reportIncludeText"
                            Layout.fillWidth: true
                            text: qsTr("Include the text of the selected messages")
                            checked: root.active && root.draft.includeText === true
                            Accessible.name: text
                            onClicked: app.moderation.setIncludeText(checked)
                        }
                        Label {
                            objectName: "reportEncryptedWarning"
                            Layout.fillWidth: true
                            visible: root.active && root.draft.encrypted === true
                            text: qsTr("Your server's administrators will be able to "
                                       + "read this text.")
                            color: AppTheme.stormTextSecondary
                            font.pixelSize: AppTheme.textBody
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                        }
                    }

                    ColumnLayout {
                        spacing: AppTheme.spacing8
                        TextArea {
                            id: noteField
                            objectName: "reportNoteField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: 120
                            font.pixelSize: AppTheme.textBody
                            color: AppTheme.stormFieldText
                            placeholderText: qsTr("Optional note (up to 1000 characters)")
                            placeholderTextColor: AppTheme.placeholderInk
                            wrapMode: TextArea.Wrap
                            background: Rectangle {
                                radius: AppTheme.radiusMd
                                color: AppTheme.stormInset
                                border.width: noteField.activeFocus ? 2 : 1
                                border.color: noteField.activeFocus ? AppTheme.bolt
                                                                    : AppTheme.stormFieldBorder
                            }
                            Accessible.name: qsTr("Report note")
                            onTextChanged: {
                                if (text.length > 1000) {
                                    var cut = text.substring(0, 1000)
                                    text = cut
                                    return
                                }
                                app.moderation.setNote(text)
                            }
                        }
                    }

                    ColumnLayout {
                        spacing: AppTheme.spacing8
                        Label {
                            Layout.fillWidth: true
                            text: root.kindText()
                            color: AppTheme.stormTextSecondary
                            font.pixelSize: AppTheme.textBody
                            textFormat: Text.PlainText
                        }
                        Repeater {
                            id: requestList
                            objectName: "reportRequestList"
                            model: root.requestRows
                            delegate: ColumnLayout {
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: 2
                                Label {
                                    objectName: "reportRequestLabel"
                                    Layout.fillWidth: true
                                    text: modelData.label || ""
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.textMeta
                                    font.weight: AppTheme.weightStrong
                                    textFormat: Text.PlainText
                                }
                                TextEdit {
                                    objectName: "reportRequestValue"
                                    Layout.fillWidth: true
                                    readOnly: true
                                    selectByMouse: true
                                    activeFocusOnTab: true
                                    text: modelData.value || ""
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.textBody
                                    wrapMode: TextEdit.Wrap
                                    textFormat: TextEdit.PlainText
                                    Accessible.name: modelData.value || ""
                                }
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            text: root.reasonLabel
                            color: AppTheme.stormTextSecondary
                            font.pixelSize: AppTheme.textMeta
                            font.weight: AppTheme.weightStrong
                            textFormat: Text.PlainText
                        }
                        ScrollView {
                            objectName: "reportReasonScroll"
                            Layout.fillWidth: true
                            Layout.preferredHeight: 200
                            clip: true
                            TextArea {
                                id: reasonArea
                                objectName: "reportReasonText"
                                width: parent ? parent.width : 0
                                text: root.reasonText
                                readOnly: true
                                selectByMouse: true
                                textFormat: TextEdit.PlainText
                                wrapMode: TextEdit.Wrap
                                color: AppTheme.stormText
                                font.pixelSize: AppTheme.textBody
                                background: Rectangle {
                                    radius: AppTheme.radiusMd
                                    color: AppTheme.stormInset
                                    border.width: 1
                                    border.color: AppTheme.stormFieldBorder
                                }
                                Accessible.name: qsTr("Exactly what will be sent")
                            }
                        }
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.state === "sending" || root.state === "sent"
                                      || root.state === "failed"
                    spacing: AppTheme.spacing8
                    BusyIndicator {
                        objectName: "reportBusyIndicator"
                        Layout.alignment: Qt.AlignHCenter
                        visible: root.state === "sending"
                        running: visible
                    }
                    Label {
                        objectName: "reportErrorLabel"
                        Layout.fillWidth: true
                        visible: root.state === "failed"
                        text: root.active ? root.draft.error : ""
                        color: AppTheme.stormDanger
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                    Label {
                        objectName: "reportSendingLabel"
                        Layout.fillWidth: true
                        visible: root.state === "sending"
                        text: qsTr("Waiting for the server…")
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                    }
                    Label {
                        objectName: "reportSentLabel"
                        Layout.fillWidth: true
                        visible: root.state === "sent"
                        text: root.sentText()
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                }
            }
        }

        GridLayout {
            id: actionGrid
            objectName: "reportActionGrid"
            Layout.fillWidth: true
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            // Large text on a narrow window cannot fit the buttons on one row.
            readonly property bool stacked:
                cancelButton.implicitWidth + backButton.implicitWidth
                + nextButton.implicitWidth + sendButton.implicitWidth
                + doneButton.implicitWidth + columnSpacing * 4 > width
            columns: stacked ? 1 : 6
            Item { Layout.fillWidth: true; visible: !actionGrid.stacked }
            AppButton {
                id: cancelButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportCancelButton"
                storm: true
                text: qsTr("Cancel")
                Accessible.name: text
                visible: root.state === "editing" || root.state === "failed"
                         || root.state === "sending"
                onClicked: root.requestClose()
            }
            AppButton {
                id: backButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportBackButton"
                storm: true
                text: qsTr("Back")
                Accessible.name: text
                enabled: root.state !== "sending"
                visible: root.step > 0
                         && (root.state === "editing"
                             || root.state === "failed"
                             || root.state === "sending")
                onClicked: root.step--
            }
            AppButton {
                id: nextButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportNextButton"
                storm: true
                kind: "primary"
                text: qsTr("Next")
                Accessible.name: text
                visible: (root.state === "editing" || root.state === "failed")
                         && root.step < 4
                enabled: root.step !== 0
                         || (root.active && (root.draft.category || "").length > 0)
                onClicked: root.step++
            }
            AppButton {
                id: sendButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportSendButton"
                storm: true
                kind: "dangerPrimary"
                text: root.state === "failed" ? qsTr("Retry") : qsTr("Send")
                Accessible.name: text
                visible: (root.state === "editing" || root.state === "failed"
                          || root.state === "sending")
                         && root.step === 4
                enabled: (root.state === "editing" || root.state === "failed")
                         && root.active && (root.draft.category || "").length > 0
                onClicked: {
                    root.sendAttempted = true
                    app.moderation.submitReportDraft()
                }
            }
            AppButton {
                id: doneButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportDoneButton"
                storm: true
                kind: "primary"
                text: qsTr("Done")
                Accessible.name: text
                visible: root.state === "sent"
                onClicked: root.requestClose()
            }
        }
    }

    Popup {
        id: discardDialog
        objectName: "reportDiscardDialog"
        modal: true
        focus: true
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(420, parent ? parent.width - AppTheme.spacing24 * 2 : 420)
        padding: AppTheme.spacing16
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: AppTheme.stormPanel
            radius: AppTheme.radiusMd
            border.color: AppTheme.stormBorderStrong
            border.width: 1
        }
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                Layout.fillWidth: true
                text: qsTr("Discard this report?")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textSubtitle
                font.weight: AppTheme.weightStrong
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            Label {
                objectName: "reportDiscardMessage"
                Layout.fillWidth: true
                text: root.sendAttempted
                      ? qsTr("The server may still have received this report.")
                      : qsTr("Nothing has been sent.")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    storm: true
                    text: qsTr("Keep editing")
                    onClicked: discardDialog.close()
                }
                AppButton {
                    objectName: "reportDiscardButton"
                    storm: true
                    kind: "danger"
                    text: qsTr("Discard")
                    onClicked: {
                        root.closeAccepted = true
                        discardDialog.close()
                        app.moderation.cancelReport()
                    }
                }
            }
        }
    }

    closePolicy: root.dirty ? Popup.NoAutoClose
                            : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)
}
