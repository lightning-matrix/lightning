import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

PromptCard {
    id: root

    // Session-only suppression, re-armed on any login change: a persisted
    // dismissal would silence a permanent fault on every later launch.
    property bool suppressed: false

    readonly property bool shouldShow:
        app.encryptionIdentityBroken
        && !suppressed
        && app.currentScreen === 1

    Connections {
        target: app
        function onLoggedInChanged() { root.suppressed = false }
    }

    objectName: "encryptionBrokenPrompt"
    shown: shouldShow
    iconName: "warning"
    iconColor: AppTheme.stormDanger
    border.color: AppTheme.stormDanger
    title: qsTr("Encrypted messages can't be opened")
    titleLabel.objectName: "encryptionBrokenPromptTitle"
    body: qsTr("The encryption keys this session published no longer "
               + "match the ones it holds, so nothing sent to it can "
               + "be unlocked. Encrypted messages stay on "
               + "\"Waiting for keys\", and in a call others hear you "
               + "while you hear nothing. Sending is unaffected, so "
               + "everything looks normal from your side.\n\n"
               + "Signing out and signing in again is the only fix.")
    bodyLabel.objectName: "encryptionBrokenPromptBody"
    Accessible.name: qsTr("This session cannot read encrypted messages")

    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        AppButton {
            objectName: "encryptionBrokenPromptFix"
            storm: true
            kind: "danger"
            Layout.fillWidth: true
            text: qsTr("Sign out and back in")
            onClicked: signOutConfirm.open()
        }
        AppButton {
            objectName: "encryptionBrokenPromptDismiss"
            storm: true
            Layout.fillWidth: true
            text: qsTr("Not now")
            onClicked: root.suppressed = true
        }
    }

    Dialog {
        id: signOutConfirm
        objectName: "encryptionBrokenSignOutDialog"
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.max(240, Math.min(460, parent ? parent.width - 32 : 460))
        modal: true
        title: qsTr("Sign out and sign in again?")
        standardButtons: Dialog.NoButton
        closePolicy: Popup.CloseOnEscape

        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            radius: AppTheme.radiusLg
        }

        header: Label {
            text: signOutConfirm.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            elide: Label.ElideRight
            leftPadding: AppTheme.spacing16
            rightPadding: AppTheme.spacing16
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }

        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                objectName: "encryptionBrokenSignOutConsequences"
                Layout.fillWidth: true
                readonly property bool backupUsable:
                    app.cryptoHealth && app.cryptoHealth.keyBackupUsable
                text: qsTr("Signing in again creates a NEW session with new "
                           + "keys, which is what repairs this. Be aware of "
                           + "the cost:\n\n")
                      + (backupUsable
                         ? qsTr("• Encrypted messages you have already "
                                + "received come back only if they are in "
                                + "your key backup. Anything not backed up "
                                + "is not recoverable on this computer.\n")
                         : qsTr("• KEY BACKUP IS NOT SET UP on this account, "
                                + "so encrypted messages already on this "
                                + "computer will NOT come back. This is not "
                                + "reversible.\n"))
                      + qsTr(""
                           + "• The new session starts unverified, so you "
                           + "will need to verify it from another device or "
                           + "with your recovery key.\n"
                           + "• Lightning's local data for this account on "
                           + "this computer is removed. Your messages stay on "
                           + "the server.")
                lineHeight: AppTheme.lineHeightCompact
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.WordWrap
                color: AppTheme.stormText
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    objectName: "encryptionBrokenSignOutCancel"
                    storm: true
                    text: qsTr("Cancel")
                    focus: true
                    onClicked: signOutConfirm.close()
                }
                AppButton {
                    objectName: "encryptionBrokenSignOutConfirm"
                    storm: true
                    kind: "danger"
                    text: qsTr("Sign out")
                    Accessible.name: qsTr("Confirm sign out")
                    onClicked: {
                        signOutConfirm.close()
                        app.auth.logout()
                    }
                }
            }
        }
    }
}
