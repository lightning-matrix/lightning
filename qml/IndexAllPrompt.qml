import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

PromptCard {
    id: root

    property bool blocked: false

    readonly property bool shouldShow:
        app.messageSearch.indexAllOffered
        && !blocked
        && !app.verificationActive
        && app.verificationState === ""
        && app.currentScreen === 1

    objectName: "indexAllPrompt"
    shown: shouldShow
    iconName: "search"
    title: qsTr("Index encrypted messages now?")
    titleLabel.objectName: "indexAllPromptTitle"
    body: qsTr("So search can find older messages in encrypted "
               + "rooms later. It can take a while, uses "
               + "bandwidth, and stores the decrypted text on this "
               + "device. You can also do it later in Settings.")
    bodyLabel.objectName: "indexAllPromptBody"

    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        AppButton {
            objectName: "indexAllPromptYes"
            storm: true
            kind: "primary"
            Layout.fillWidth: true
            text: qsTr("Index now")
            onClicked: app.messageSearch.answerIndexAllOffer("yes")
        }
        AppButton {
            objectName: "indexAllPromptNo"
            storm: true
            Layout.fillWidth: true
            text: qsTr("Not now")
            onClicked: app.messageSearch.answerIndexAllOffer("no")
        }
    }
}
