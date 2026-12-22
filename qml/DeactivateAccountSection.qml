import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "deactivateAccountSection"
    spacing: AppTheme.spacing8

    readonly property var ctl: (typeof app !== "undefined" && app)
                               ? app.accountManagement : null
    readonly property string mode: ctl ? ctl.deactivateMode : "form"
    readonly property bool busy: ctl ? ctl.busy : false

    function wipe() {
        confirmationField.text = ""
        eraseCheck.checked = false
    }

    function submit() {
        if (!ctl || !deactivateButton.enabled)
            return
        var sent = ctl.deactivateAccount(confirmationField.text,
                                         eraseCheck.checked)
        confirmationField.text = ""
        if (sent)
            eraseCheck.checked = false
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
        spacing: AppTheme.spacing8
        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: Math.ceil(implicitWidth) + 1
            text: qsTr("Deactivate account")
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.textBody
            font.weight: AppTheme.weightStrong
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

    ColumnLayout {
        objectName: "deactivateAccountForm"
        Layout.fillWidth: true
        visible: root.mode === "form"
        spacing: AppTheme.spacing8

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            text: qsTr("Permanent: signs out every device, cannot be undone, "
                       + "and your user ID can't be reused.")
        }
        SettingsCheckBox {
            id: eraseCheck
            objectName: "eraseMessagesCheck"
            palette.windowText: AppTheme.stormText
            enabled: !root.busy
            text: qsTr("Also erase my messages for new members")
        }
        Label {
            Layout.fillWidth: true
            visible: eraseCheck.checked
            wrapMode: Text.WordWrap
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
            text: qsTr("Asks the server to erase your messages where it can; "
                       + "removal is not guaranteed.")
        }
        AppTextField {
            id: confirmationField
            objectName: "deactivateConfirmationField"
            storm: true
            Layout.fillWidth: true
            placeholderText: qsTr("Type deactivate to confirm")
            Accessible.name: qsTr("Type deactivate to confirm")
            enabled: !root.busy
            onTextEdited: if (root.ctl) root.ctl.clearResults()
            onAccepted: root.submit()
        }
        AppButton {
            id: deactivateButton
            objectName: "deactivateAccountButton"
            storm: true
            kind: "danger"
            Layout.alignment: Qt.AlignLeft
            text: root.busy ? qsTr("Deactivating…") : qsTr("Deactivate account")
            enabled: !root.busy && root.ctl !== null
                     && confirmationField.text.trim().toLowerCase() === "deactivate"
            onClicked: root.submit()
        }
    }

    Label {
        objectName: "deactivateExternalText"
        Layout.fillWidth: true
        visible: root.mode !== "form"
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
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
    AppButton {
        objectName: "deactivateManageAccountButton"
        visible: root.mode === "external" && root.ctl !== null
                 && root.ctl.managementUrl.length > 0
        storm: true
        Layout.alignment: Qt.AlignLeft
        text: qsTr("Manage account")
        onClicked: app.media.openWebUrl(root.ctl.managementUrl)
    }

    Label {
        objectName: "deactivateResultLabel"
        Layout.fillWidth: true
        visible: text.length > 0
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: root.ctl && root.ctl.deactivateResultOk ? AppTheme.stormSuccess
                                                         : AppTheme.stormDanger
        font.pixelSize: AppTheme.textBody
        textFormat: Text.PlainText
        text: root.ctl ? root.ctl.deactivateResultMessage : ""
        Accessible.name: text
    }
}
