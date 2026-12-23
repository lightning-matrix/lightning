import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

PromptCard {
    id: root

    property bool suppressed: false

    readonly property bool shouldShow:
        app.sessionVerificationWarning
        && !app.verificationActive
        && app.verificationState === ""
        && !suppressed
        && app.currentScreen === 1

    Connections {
        target: app
        function onLoggedInChanged() { root.suppressed = false }
    }

    objectName: "verifySessionPrompt"

    signal regionCycleRequested(bool backward)
    // F6 inside the card goes up through the overlay, never through
    // MainScreen, so the card hands it to the shell's cycle.
    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_F6
                && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier
                                        | Qt.MetaModifier))) {
            root.regionCycleRequested(!!(event.modifiers & Qt.ShiftModifier))
            event.accepted = true
        }
    }
    shown: shouldShow
    iconName: "warning"
    iconColor: AppTheme.stormDanger
    border.color: AppTheme.stormDanger
    title: qsTr("Verify this session")
    body: qsTr("Until you do, your other sessions won't share "
               + "encryption keys with this one, so some encrypted "
               + "messages may stay unreadable here.")
    Accessible.name: qsTr("This session is not verified")

    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        AppButton {
            id: verifyButton
            objectName: "verifySessionPromptVerify"
            Keys.onEscapePressed: app.dismissVerificationWarning()
            storm: true
            kind: "primary"
            Layout.fillWidth: true
            text: qsTr("Verify")
            onClicked: {
                root.suppressed = true
                app.startOwnVerification()
            }
        }
        AppButton {
            objectName: "verifySessionPromptDismiss"
            Keys.onEscapePressed: app.dismissVerificationWarning()
            storm: true
            Layout.fillWidth: true
            text: qsTr("Not now")
            onClicked: app.dismissVerificationWarning()
        }
    }

    SettingsButton {
        objectName: "verifySessionPromptRecoveryToggle"
        kind: "ghost"
        size: "sm"
        visible: app.backendName === "rust"
        Layout.alignment: Qt.AlignLeft
        text: recoveryEntry.visible ? qsTr("Hide recovery key")
                                    : qsTr("Use recovery key instead")
        Accessible.name: text
        onClicked: recoveryEntry.visible = !recoveryEntry.visible
    }
    RecoveryKeyEntry {
        id: recoveryEntry
        objectName: "verifySessionPromptRecoveryEntry"
        Layout.fillWidth: true
        visible: false
        fieldObjectName: "verifySessionPromptRecoveryField"
        buttonText: qsTr("Use key")
    }
}
