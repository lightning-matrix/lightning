import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

SettingsCard {
    objectName: "recoveryBundleCard"

    ColumnLayout {
        width: parent.width
        spacing: AppTheme.settingsRowGap
        RowLayout {
            Layout.bottomMargin: AppTheme.settingsHeadingGap
            spacing: AppTheme.spacing8
            SettingsHeading {
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                text: qsTr("Recovery bundle")
            }
            InfoTip {
                objectName: "recoveryBundleInfo"
                text: qsTr("Back up your room keys, encrypted with a passphrase "
                           + "you choose, and optionally your portable settings, "
                           + "in one file. This is not a full offline archive: "
                           + "message history and media are not in the bundle and "
                           + "come from your homeserver. Only the room keys are "
                           + "encrypted; the manifest and any portable settings "
                           + "are readable without the passphrase.")
            }
        }
        SettingsHint {
            objectName: "recoveryBundleHint"
            text: qsTr("Only the room keys are encrypted; settings are readable. No messages or media.")
        }
        RowLayout {
            spacing: AppTheme.spacing8
            SettingsButton {
                kind: "primary"
                objectName: "recoveryBundleBackupButton"
                text: qsTr("Back up this account…")
                enabled: (typeof app !== "undefined" && app) ? app.loggedIn : false
                onClicked: recoveryDialog.openExport()
            }
            SettingsButton {
                objectName: "recoveryBundleRestoreButton"
                text: qsTr("Restore recovery bundle…")
                enabled: (typeof app !== "undefined" && app) ? app.loggedIn : false
                onClicked: recoveryDialog.openRestore()
            }
        }
    }

    RecoveryBundleDialog {
        id: recoveryDialog
        objectName: "settingsRecoveryBundleDialog"
    }
}
