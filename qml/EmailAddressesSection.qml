import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "emailAddressesSection"
    spacing: AppTheme.spacing8

    readonly property var ctl: (typeof app !== "undefined" && app)
                               ? app.accountManagement : null
    readonly property string mode: ctl ? ctl.emailsMode : "form"
    readonly property bool busy: ctl ? ctl.busy : false
    readonly property bool awaiting: ctl ? ctl.awaitingVerification : false

    function wipe() {
        emailField.text = ""
    }

    function submitRequest() {
        if (!ctl || addButton.enabled === false)
            return
        ctl.requestEmail(emailField.text)
    }

    function submitVerified() {
        if (!ctl || !awaiting || busy)
            return
        if (ctl.confirmEmailVerified())
            wipe()
    }

    onVisibleChanged: {
        if (visible) {
            if (ctl)
                ctl.refresh()
        } else {
            wipe()
            if (ctl)
                ctl.cancelAddEmail()
        }
    }
    Component.onCompleted: if (visible && ctl) ctl.refresh()

    Connections {
        target: (typeof app !== "undefined" && app) ? app.accounts : null
        ignoreUnknownSignals: true
        function onActiveUserIdChanged() {
            root.wipe()
            if (root.ctl) {
                root.ctl.cancelAddEmail()
                root.ctl.clearResults()
                root.ctl.refresh()
            }
        }
    }

    Label {
        text: qsTr("Email addresses")
        color: AppTheme.stormTextSecondary
        font.pixelSize: AppTheme.textBody
        font.weight: AppTheme.weightStrong
    }

    ColumnLayout {
        objectName: "emailAddressesForm"
        Layout.fillWidth: true
        visible: root.mode === "form"
        spacing: AppTheme.spacing8

        Repeater {
            model: root.ctl ? root.ctl.emails : []
            delegate: RowLayout {
                required property var modelData
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: modelData.address
                    textFormat: Text.PlainText
                }
                Label {
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    text: modelData.validated ? qsTr("Verified")
                                               : qsTr("Not verified")
                }
                AppButton {
                    objectName: "removeEmailButton"
                    storm: true
                    text: qsTr("Remove")
                    enabled: !root.busy && !root.awaiting
                    onClicked: if (root.ctl) root.ctl.removeEmail(modelData.address)
                }
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.mode === "form" && !root.awaiting
                     && (!root.ctl || root.ctl.emails.length === 0)
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
            text: qsTr("No email addresses are linked to this account.")
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: !root.awaiting
            spacing: AppTheme.spacing8
            AppTextField {
                id: emailField
                objectName: "emailAddressField"
                storm: true
                Layout.fillWidth: true
                inputMethodHints: Qt.ImhEmailCharacters
                placeholderText: qsTr("Email address")
                Accessible.name: qsTr("Email address")
                enabled: !root.busy
                onTextEdited: if (root.ctl) root.ctl.clearResults()
                onAccepted: root.submitRequest()
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("To change your email address, add the new one "
                           + "here, then remove the old one.")
            }
            AppButton {
                id: addButton
                objectName: "addEmailButton"
                storm: true
                kind: "primary"
                Layout.alignment: Qt.AlignLeft
                text: root.busy ? qsTr("Sending…") : qsTr("Add email address")
                enabled: !root.busy && root.ctl !== null
                         && emailField.text.trim().length > 0
                onClicked: root.submitRequest()
            }
        }

        ColumnLayout {
            objectName: "emailVerificationStep"
            Layout.fillWidth: true
            visible: root.awaiting
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: qsTr("We sent a verification link to %1. Open it "
                           + "in your email, then choose I've verified.")
                        .arg(emailField.text.trim())
            }
            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    objectName: "emailVerifiedButton"
                    storm: true
                    kind: "primary"
                    text: root.busy ? qsTr("Adding…") : qsTr("I've verified")
                    enabled: !root.busy && root.ctl !== null
                    onClicked: root.submitVerified()
                }
                AppButton {
                    objectName: "cancelAddEmailButton"
                    storm: true
                    text: qsTr("Cancel")
                    enabled: !root.busy
                    onClicked: {
                        root.wipe()
                        if (root.ctl)
                            root.ctl.cancelAddEmail()
                    }
                }
            }
        }
    }

    Label {
        objectName: "emailAddressesExternalText"
        Layout.fillWidth: true
        visible: root.mode !== "form"
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textBody
        text: {
            if (root.mode === "unavailable")
                return qsTr("Your server does not allow changing email "
                            + "addresses here.")
            if (root.ctl && root.ctl.managementUrl.length > 0)
                return qsTr("Your email addresses are managed by your "
                            + "account provider.")
            return qsTr("Your email addresses are managed by your account "
                        + "provider. Change them on its account page.")
        }
    }
    AppButton {
        objectName: "emailManageAccountButton"
        visible: root.mode === "external" && root.ctl !== null
                 && root.ctl.managementUrl.length > 0
        storm: true
        Layout.alignment: Qt.AlignLeft
        text: qsTr("Manage account")
        onClicked: app.media.openWebUrl(root.ctl.managementUrl)
    }

    Label {
        objectName: "emailResultLabel"
        Layout.fillWidth: true
        visible: text.length > 0
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: root.ctl && root.ctl.emailResultOk ? AppTheme.stormSuccess
                                                    : AppTheme.stormDanger
        font.pixelSize: AppTheme.textBody
        textFormat: Text.PlainText
        text: root.ctl ? root.ctl.emailResultMessage : ""
        Accessible.name: text
    }
}
