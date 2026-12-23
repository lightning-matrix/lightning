import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

PromptCard {
    id: root

    property bool suppressed: false

    signal detailsRequested()

    readonly property var um: app.updateManager

    readonly property bool shouldShow:
        um && um.updateAvailableWarning
        && !suppressed
        && app.currentScreen === 1

    // Re-arm for a different version, so dismissing one never silences the
    // next.
    readonly property string _version: um ? um.latestVersion : ""
    on_VersionChanged: suppressed = false

    objectName: "updateAvailablePrompt"
    shown: shouldShow
    iconName: "download"
    iconColor: AppTheme.warning
    title: qsTr("Lightning %1 is available").arg(root.um ? root.um.latestVersion : "")
    body: qsTr("You have %1.").arg(root.um ? root.um.currentVersion : "")

    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        AppButton {
            storm: true
            Layout.fillWidth: true
            objectName: "updatePromptDismissButton"
            text: qsTr("Not now")
            onClicked: {
                root.suppressed = true;
                if (root.um)
                    root.um.dismissVersion();
            }
        }
        AppButton {
            storm: true
            Layout.fillWidth: true
            kind: "primary"
            objectName: "updatePromptOpenButton"
            text: qsTr("Update")
            onClicked: {
                root.suppressed = true;
                root.detailsRequested();
            }
        }
    }
}
