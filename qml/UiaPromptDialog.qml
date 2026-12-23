import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    title: qsTr("Confirm it's you")
    property bool lockPreserveDraft: false
    property bool lockHidden: false
    objectName: "uiaPromptDialog"
    focus: true
    standardButtons: Dialog.NoButton
    // No click-outside dismissal: an auth prompt ends in an answer or an
    // explicit cancel.
    closePolicy: Popup.CloseOnEscape
    width: Math.min(420, parent ? parent.width - AppTheme.spacing24 * 2 : 420)

    readonly property bool challengeActive: app.uia.challengeActive
    readonly property bool lockRequestActive: challengeActive
    onChallengeActiveChanged: {
        if (challengeActive) {
            lockHidden = false
            open()
            passwordField.text = ""
            Qt.callLater(function() { passwordField.forceActiveFocus() })
        } else if (lockHidden) {
            lockHidden = false
            passwordField.text = ""
        } else if (opened) {
            passwordField.text = ""
            close()
        }
    }
    onClosed: {
        if (lockHidden)
            return
        passwordField.text = ""
        if (app.uia.challengeActive)
            app.uia.cancel()
    }


    contentItem: DialogBody {
        spacing: AppTheme.spacing12

        Label {
            Layout.fillWidth: true
            text: app.uia.passwordStage
                  ? qsTr("The server requires your account password to "
                         + "continue.")
                  : qsTr("The server requires an authentication step "
                         + "Lightning does not support yet (%1). Use "
                         + "another client or the server's account page "
                         + "for this action.")
                        .arg(app.uia.stages.join(", "))
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textBody
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            wrapMode: Text.Wrap
        }
        Label {
            Layout.fillWidth: true
            visible: app.uia.wrongPassword
            text: qsTr("That password was not accepted. Try again.")
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.Wrap
            Accessible.name: text
        }
        AppTextField {
            id: passwordField
            objectName: "uiaPasswordField"
            Layout.fillWidth: true
            visible: app.uia.passwordStage
            storm: true
            echoMode: TextInput.Password
            placeholderText: qsTr("Account password")
            Accessible.name: qsTr("Account password")
            onAccepted: submitButton.clicked()
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                storm: true
                text: qsTr("Cancel")
                onClicked: {
                    passwordField.text = ""
                    app.uia.cancel()
                }
            }
            AppButton {
                id: submitButton
                objectName: "uiaSubmitButton"
                visible: app.uia.passwordStage
                storm: true
                kind: "primary"
                enabled: passwordField.text.length > 0
                text: qsTr("Confirm")
                onClicked: {
                    app.uia.submitPassword(passwordField.text)
                    passwordField.text = ""
                }
            }
        }
    }
}
