import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "storeProtectionDialog"
    parent: Overlay.overlay
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : implicitHeight)
    title: qsTr("Protect storage")

    property var migration: (typeof app !== "undefined" && app && app.storeMigration)
                            ? app.storeMigration : null

    readonly property string phase: migration !== null ? migration.phase : "none"
    readonly property bool busy: migration !== null && migration.busy

    function phaseText() {
        switch (phase) {
        case "planned": return qsTr("Preparing…")
        case "copied": return qsTr("Copying encrypted stores…")
        case "verified": return qsTr("Verifying the encrypted copy…")
        case "activated": return qsTr("Encrypted storage is active.")
        case "cleanup_pending": return qsTr("Encrypted storage is active; cleanup is pending.")
        case "complete": return qsTr("Protected. The old plaintext copy is gone.")
        default: return qsTr("This account is not protected yet.")
        }
    }

    ColumnLayout {
        width: parent.width
        spacing: AppTheme.spacing12

        Label {
            objectName: "storeMigrationPhase"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormText
            font.pixelSize: AppTheme.settingsOptionSize
            text: root.phaseText()
            Accessible.name: text
        }
        Label {
            objectName: "storeMigrationSpace"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            visible: root.migration !== null && root.migration.requiredBytes > 0
                     && (root.phase === "none" || root.phase === "planned")
            text: root.migration !== null
                  ? qsTr("About %1 is needed free while the encrypted copy is made.")
                        .arg(Number(root.migration.requiredBytes / 1048576).toFixed(0) + " MiB")
                  : ""
            Accessible.name: text
        }
        Label {
            objectName: "storeMigrationResidual"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
            visible: root.migration !== null && root.migration.residualPlaintextCopy
            text: qsTr("The old unprotected copy is still on this device. "
                       + "Storage is not fully protected until it is removed. "
                       + "Removal cannot promise secure erasure.")
            Accessible.name: text
        }
        Label {
            objectName: "storeMigrationBlocker"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
            visible: root.migration !== null && root.migration.blocker.length > 0
            text: root.migration !== null ? root.migration.blocker : ""
            Accessible.name: text
        }
        Label {
            objectName: "storeMigrationLockedNote"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            visible: root.migration !== null
                     && (typeof app !== "undefined" && app && app.storeUnlock
                         && app.storeUnlock.available && !app.storeUnlock.unlocked
                         && app.storeUnlock.vaultExists)
            text: qsTr("Unlock with your passphrase first, then protect storage. "
                       + "You do not need to sign in again.")
            Accessible.name: text
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8

            AppButton {
                objectName: "storeMigrationStartButton"
                storm: true
                kind: "primary"
                visible: root.phase === "none" || root.phase === "planned"
                enabled: root.migration !== null && root.migration.available
                         && !root.busy
                text: qsTr("Protect storage")
                Accessible.name: text
                onClicked: if (root.migration) root.migration.startMigration()
            }
            AppButton {
                objectName: "storeMigrationCancelButton"
                storm: true
                visible: root.migration !== null && root.migration.canCancel
                enabled: !root.busy
                text: qsTr("Cancel migration")
                Accessible.name: text
                onClicked: if (root.migration) root.migration.cancelMigration()
            }
            AppButton {
                objectName: "storeMigrationCleanupButton"
                storm: true
                kind: "primary"
                visible: root.migration !== null && root.migration.canCleanup
                enabled: !root.busy
                text: qsTr("Remove the old unprotected copy…")
                Accessible.name: text
                onClicked: if (root.migration) root.migration.finishCleanup()
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "storeMigrationCloseButton"
                storm: true
                text: qsTr("Close")
                Accessible.name: text
                onClicked: root.close()
            }
        }
    }
}
