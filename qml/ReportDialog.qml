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
    closePolicy: Popup.CloseOnEscape
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var draft: app.moderation.reportDraft
    readonly property bool active: !!draft && (draft.kind || "").length > 0
    readonly property string state: active ? draft.state : ""
    readonly property string kind: active ? draft.kind : ""
    readonly property var evidence: active ? draft.evidence : []
    property int step: 0
    property bool closeAccepted: false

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

    function reasonText(reason) {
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
        if (state === "sending")
            return
        if (state === "sent") {
            closeAccepted = true
            app.moderation.cancelReport()
            return
        }
        discardDialog.open()
    }

    onActiveChanged: {
        if (active) {
            step = 0
            if (!opened)
                open()
        } else {
            closeAccepted = true
            if (opened)
                close()
        }
    }
    onClosed: {
        if (active && !closeAccepted)
            discardDialog.open()
        closeAccepted = false
    }
    onStepChanged: {
        if (step === 3)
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
            Layout.fillWidth: true
            visible: root.active && root.step === 0
            text: qsTr("Reports go to the administrators of %1. They are "
                       + "not sent to the reported person or to room "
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
                            font.pixelSize: AppTheme.textCaption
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
                                 : " — " + root.reasonText(modelData.reason))
                        Accessible.name: text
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
                Label {
                    Layout.fillWidth: true
                    text: qsTr("To: the administrators of %1").arg(root.active ? root.draft.recipient : "")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textBody
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
                ScrollView {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 220
                    clip: true
                    Label {
                        objectName: "reportPreviewText"
                        width: parent ? parent.width : 0
                        text: root.active ? root.draft.previewText : ""
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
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
                Layout.fillWidth: true
                visible: root.state === "sending"
                text: qsTr("Waiting for the server…")
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
            }
            Label {
                Layout.fillWidth: true
                visible: root.state === "sent"
                text: qsTr("The report reached the server.")
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "reportCancelButton"
                storm: true
                text: qsTr("Cancel")
                visible: root.state === "editing" || root.state === "failed"
                onClicked: root.requestClose()
            }
            AppButton {
                objectName: "reportBackButton"
                storm: true
                text: qsTr("Back")
                visible: (root.state === "editing" || root.state === "failed")
                         && root.step > 0 && root.step < 4
                onClicked: root.step--
            }
            AppButton {
                id: nextButton
                objectName: "reportNextButton"
                storm: true
                kind: "primary"
                text: qsTr("Next")
                visible: (root.state === "editing" || root.state === "failed")
                         && root.step < 4
                enabled: root.step !== 0
                         || (root.active && (root.draft.category || "").length > 0)
                onClicked: root.step++
            }
            AppButton {
                objectName: "reportSendButton"
                storm: true
                kind: "dangerPrimary"
                text: root.state === "failed" ? qsTr("Retry") : qsTr("Send")
                visible: (root.state === "editing" || root.state === "failed")
                         && root.step === 4
                enabled: root.active && (root.draft.category || "").length > 0
                onClicked: app.moderation.submitReportDraft()
            }
            AppButton {
                objectName: "reportDoneButton"
                storm: true
                kind: "primary"
                text: qsTr("Done")
                visible: root.state === "sent"
                onClicked: root.requestClose()
            }
        }
    }

    Dialog {
        id: discardDialog
        objectName: "reportDiscardDialog"
        modal: true
        title: qsTr("Discard report?")
        parent: Overlay.overlay
        anchors.centerIn: parent
        standardButtons: Dialog.NoButton
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                Layout.fillWidth: true
                text: qsTr("Discard this report draft? Nothing has been sent.")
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
                        discardDialog.close()
                        app.moderation.cancelReport()
                    }
                }
            }
        }
    }
}
