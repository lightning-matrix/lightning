import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Pane {
    objectName: "recoveryBundleCard"
    Layout.fillWidth: true
    background: Rectangle {
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        radius: AppTheme.radiusMd
    }

    component CardTitle: Label {
        color: AppTheme.stormTextSecondary
        font.pixelSize: AppTheme.textBody
        font.weight: AppTheme.weightStrong
    }
    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textMeta
    }
    ColumnLayout {
        width: parent.width
        spacing: AppTheme.spacing8
        RowLayout {
            spacing: AppTheme.spacing8
            CardTitle {
                Layout.fillWidth: true
                Layout.maximumWidth: implicitWidth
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
        Hint {
            objectName: "recoveryBundleHint"
            text: qsTr("Backs up encrypted room keys and optional settings; "
                       + "messages and media stay on the server.")
        }
        RowLayout {
            spacing: AppTheme.spacing8
            AppButton {
                storm: true
                kind: "primary"
                objectName: "recoveryBundleBackupButton"
                text: qsTr("Back up this account…")
                enabled: (typeof app !== "undefined" && app) ? app.loggedIn : false
                onClicked: recoveryDialog.openExport()
            }
            AppButton {
                storm: true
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
