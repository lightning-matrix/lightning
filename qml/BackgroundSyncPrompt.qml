import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

PromptCard {
    id: root

    property bool blocked: false

    readonly property bool available: typeof app !== "undefined" && app
                                      && !!app.backdrops
    readonly property bool noticeShown: available
                                        && app.backdrops.migrationNoticeNeeded
    readonly property var conflict: available
                                    && app.backdrops.syncConflicts.length > 0
                                    ? app.backdrops.syncConflicts[0] : null
    readonly property bool syncedPreselected: !noticeShown && conflict !== null
                                              && conflict.looksSame === true
    readonly property bool shouldShow: available && !blocked
                                       && app.currentScreen === 1
                                       && (noticeShown || conflict !== null)

    objectName: "backgroundSyncPrompt"
    shown: shouldShow
    iconName: "image"
    title: root.noticeShown ? qsTr("Chat backgrounds on your homeserver")
                            : qsTr("Two different backgrounds")
    titleLabel.objectName: "backgroundSyncPromptTitle"
    body: {
        if (root.noticeShown)
            return qsTr("Lightning will now keep your chat backgrounds "
                        + "on your homeserver, encrypted, so they follow "
                        + "you to your other devices. The key to each "
                        + "picture is kept in your account data, which "
                        + "your homeserver's administrator can read.")
        if (!root.conflict)
            return ""
        // Room names are remote text: plain text only (textFormat).
        // Only a picture that really differs gets here: the same
        // picture coming back is recognised and adopted silently.
        const body = root.conflict.scope === ""
               ? qsTr("A different background for every room came "
                      + "from your other device.")
               : qsTr("A different background for %1 came from your "
                      + "other device.")
                 .arg(root.conflict.name !== "" ? root.conflict.name
                                                : qsTr("a room"))
        return root.syncedPreselected
               ? body + " " + qsTr("They look the same.")
               : body
    }
    bodyLabel.objectName: "backgroundSyncPromptBody"

    GridLayout {
        objectName: "backgroundSyncPromptButtons"
        Layout.fillWidth: true
        columns: root.noticeShown ? 1 : 2
        rowSpacing: AppTheme.spacing8
        columnSpacing: AppTheme.spacing8
        AppButton {
            objectName: "backgroundSyncPromptPrimary"
            storm: true
            kind: root.syncedPreselected ? "secondary" : "primary"
            Layout.fillWidth: true
            text: root.noticeShown ? qsTr("OK") : qsTr("Use this one")
            onClicked: {
                if (root.noticeShown)
                    app.backdrops.acknowledgeMigration(false)
                else if (root.conflict)
                    app.backdrops.resolveConflict(root.conflict.scope, true)
            }
        }
        AppButton {
            objectName: "backgroundSyncPromptSecondary"
            storm: true
            kind: root.syncedPreselected ? "primary" : "secondary"
            Layout.fillWidth: true
            text: root.noticeShown ? qsTr("Don't keep them on my homeserver")
                                   : qsTr("Use the synced one")
            onClicked: {
                if (root.noticeShown)
                    app.backdrops.acknowledgeMigration(true)
                else if (root.conflict)
                    app.backdrops.resolveConflict(root.conflict.scope, false)
            }
        }
    }
}
