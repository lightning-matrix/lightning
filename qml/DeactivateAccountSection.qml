import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "deactivateAccountSection"
    spacing: AppTheme.settingsRowGap

    readonly property var ctl: (typeof app !== "undefined" && app)
                               ? app.accountManagement : null
    readonly property string mode: ctl ? ctl.deactivateMode : "form"
    readonly property bool busy: ctl ? ctl.busy : false
    readonly property string consequence:
        qsTr("Permanent: signs out every device, cannot be undone, "
             + "and your user ID can't be reused.")

    // Closing the dialog throws away what was typed in it.
    function wipe() {
        dialogLoader.active = false
    }
    function openDialog() {
        if (ctl)
            ctl.clearResults()
        dialogLoader.active = true
        dialogLoader.item.open()
    }

    onVisibleChanged: {
        if (visible) {
            if (ctl)
                ctl.refresh()
        } else {
            wipe()
        }
    }
    Component.onCompleted: if (visible && ctl) ctl.refresh()

    Connections {
        target: (typeof app !== "undefined" && app) ? app.accounts : null
        ignoreUnknownSignals: true
        function onActiveUserIdChanged() {
            root.wipe()
            if (root.ctl) {
                root.ctl.clearResults()
                root.ctl.refresh()
            }
        }
    }

    RowLayout {
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        spacing: AppTheme.spacing8
        SettingsHeading {
            text: qsTr("Deactivate account")
        }
        InfoTip {
            objectName: "deactivateAccountInfo"
            text: qsTr("Deactivating your account is permanent. You will "
                       + "be signed out of every device, and your user ID "
                       + "cannot be reused. This cannot be undone.")
                + "\n\n"
                + qsTr("Erasing messages asks the server to erase your messages "
                       + "where it can. The server decides what can be erased, "
                       + "so this is not a guarantee that everything will be "
                       + "removed.")
        }
    }

    Label {
        Layout.fillWidth: true
        visible: root.mode === "form"
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightCompact
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormText
        font.pixelSize: AppTheme.settingsOptionSize
        text: root.consequence
    }
    SettingsButton {
        objectName: "openDeactivateAccountButton"
        visible: root.mode === "form"
        kind: "danger"
        text: root.busy ? qsTr("Deactivating…") : qsTr("Deactivate account")
        enabled: !root.busy && root.ctl !== null
        onClicked: root.openDialog()
    }

    Loader {
        id: dialogLoader
        objectName: "deactivateAccountDialogLoader"
        active: false
        visible: false
        sourceComponent: SettingsConfirmDialog {
            id: dialog
            objectName: "deactivateAccountDialog"

            readonly property string resultText:
                root.ctl ? root.ctl.deactivateResultMessage : ""

            function submit() {
                if (!root.ctl || !dialog.confirmEnabled)
                    return
                var sent = root.ctl.deactivateAccount(confirmationField.text,
                                                      eraseCheck.checked)
                confirmationField.text = ""
                if (sent)
                    eraseCheck.checked = false
            }

            parent: Overlay.overlay
            width: Math.min(480, (parent ? parent.width : 480) - 32)
            title: qsTr("Deactivate account")
            cancelName: "deactivateCancelButton"
            confirmName: "deactivateAccountButton"
            confirmKind: "dangerPrimary"
            confirmText: root.busy ? qsTr("Deactivating…") : qsTr("Deactivate account")
            confirmEnabled: !root.busy && root.ctl !== null
                            && confirmationField.text.trim().toLowerCase() === "deactivate"
            // The server decides first; the password prompt opens on top.
            closeOnConfirm: false
            closePolicy: root.busy ? Popup.NoAutoClose : Popup.CloseOnEscape
            onConfirmed: dialog.submit()
            onClosed: Qt.callLater(root.wipe)

            contentItem: ColumnLayout {
                spacing: AppTheme.settingsRowGap
                Label {
                    Layout.fillWidth: true
                    Layout.preferredWidth: 1
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.settingsOptionSize
                    text: root.consequence
                }
                SettingsCheckBox {
                    id: eraseCheck
                    objectName: "eraseMessagesCheck"
                    enabled: !root.busy
                    text: qsTr("Also erase my messages for new members")
                }
                SettingsHint {
                    visible: eraseCheck.checked
                    Layout.preferredWidth: 1
                    text: qsTr("Asks the server to erase your messages where it can; "
                               + "removal is not guaranteed.")
                }
                SettingsTextField {
                    id: confirmationField
                    objectName: "deactivateConfirmationField"
                    Layout.topMargin: AppTheme.settingsLabelGap
                    placeholderText: qsTr("Type deactivate to confirm")
                    Accessible.name: qsTr("Type deactivate to confirm")
                    enabled: !root.busy
                    onTextEdited: if (root.ctl) root.ctl.clearResults()
                    onAccepted: dialog.submit()
                }
                SettingsHint {
                    objectName: "deactivateDialogResult"
                    visible: dialog.resultText.length > 0
                    Layout.preferredWidth: 1
                    color: root.ctl && root.ctl.deactivateResultOk
                           ? AppTheme.stormSuccess : AppTheme.stormDanger
                    text: dialog.resultText
                    Accessible.role: Accessible.AlertMessage
                    Accessible.name: text
                }
            }
        }
    }

    Label {
        objectName: "deactivateExternalText"
        Layout.fillWidth: true
        visible: root.mode !== "form"
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightCompact
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textBody
        text: {
            if (root.ctl && root.ctl.managementUrl.length > 0)
                return qsTr("Your account is managed by your account "
                            + "provider. Deactivate it on its account page.")
            return qsTr("Your account is managed by your account provider.")
        }
    }
    SettingsButton {
        objectName: "deactivateManageAccountButton"
        visible: root.mode === "external" && root.ctl !== null
                 && root.ctl.managementUrl.length > 0
        Layout.alignment: Qt.AlignLeft
        text: qsTr("Manage account")
        onClicked: app.media.openWebUrl(root.ctl.managementUrl)
    }

    Label {
        objectName: "deactivateResultLabel"
        Layout.fillWidth: true
        visible: text.length > 0
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightCompact
        lineHeightMode: Text.ProportionalHeight
        color: root.ctl && root.ctl.deactivateResultOk ? AppTheme.stormSuccess
                                                         : AppTheme.stormDanger
        font.pixelSize: AppTheme.textBody
        textFormat: Text.PlainText
        text: root.ctl ? root.ctl.deactivateResultMessage : ""
        Accessible.name: text
    }
}
