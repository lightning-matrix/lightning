import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "musicActivitySettings"
    spacing: AppTheme.settingsRowGap

    readonly property bool sharing: !!app.settings && app.settings.sharePresence
    readonly property bool featureOn: !!app.settings && app.settings.musicActivityEnabled
    readonly property var activity: app.musicActivity ? app.musicActivity : null
    readonly property bool supported: !!activity && activity.supported
    readonly property bool listening: !!activity && activity.listening
    readonly property bool presenceWorks: !!app.presence && app.presence.active

    RowLayout {
        spacing: AppTheme.spacing8
        SettingsSwitch {
            objectName: "musicActivityCheck"
            text: qsTr("Show what I'm listening to on Spotify")
            checked: root.featureOn
            onToggled: app.settings.musicActivityEnabled = checked
        }
        InfoTip {
            objectName: "musicActivityPriorityNote"
            text: qsTr("An experiment. While Spotify is playing on this computer, "
                       + "your status reads “Listening to <song> by <artist>” for "
                       + "the people who can see your online status. Only the song "
                       + "and the artist are sent. A new song shows, and a paused "
                       + "one goes away, within about half a minute. Music played "
                       + "on your phone or another device is not seen. The last "
                       + "song can stay in your status until this account is next "
                       + "used in Lightning if Lightning crashes, is closed by force, "
                       + "is quit just after your status changed, or switches to "
                       + "another account at a busy moment.")
                + "\n\n" + qsTr("A game you are playing, or a status you set yourself, is "
                           + "shown instead while there is one.")
                + "\n\n" + qsTr("Spotify's Private Session is not detected. Turn this "
                                + "off to keep a song to yourself.")
        }
    }
    SettingsHint {
        objectName: "musicActivityDisclosure"
        underSwitch: true
        text: qsTr("Shares the song and artist with people who can see your online status.")
    }
    SettingsHint {
        objectName: "musicActivityPrivateSessionNote"
        visible: root.featureOn
        text: qsTr("Spotify's Private Session is not detected: songs are still shown.")
    }
    SettingsHint {
        objectName: "musicActivitySharingNote"
        visible: root.featureOn && !root.sharing
        text: qsTr("Nothing is sent while “Share my online status” is off.")
    }
    SettingsHint {
        objectName: "musicActivityServerNote"
        visible: root.featureOn && root.sharing && root.supported && !root.presenceWorks
        text: qsTr("Your server does not share online status, so nothing is shown.")
    }
    SettingsHint {
        objectName: "musicActivityUnsupportedNote"
        visible: !!root.activity && !root.supported
        text: qsTr("This build cannot see what Spotify is playing, so nothing "
                   + "will be shown.")
    }

    Rectangle {
        objectName: "musicActivityPreview"
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing4
        visible: root.featureOn && root.sharing && root.supported && root.presenceWorks
        implicitHeight: previewColumn.implicitHeight + 2 * AppTheme.spacing8
        radius: AppTheme.radiusSm
        color: "transparent"
        border.width: 1
        border.color: AppTheme.stormBorder

        ColumnLayout {
            id: previewColumn
            anchors.fill: parent
            anchors.margins: AppTheme.spacing8
            spacing: AppTheme.spacing4

            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.settingsHintSize
                font.weight: AppTheme.weightStrong
                text: root.listening ? qsTr("Listening to Spotify")
                                     : qsTr("Spotify is not playing right now.")
            }
            Label {
                objectName: "musicActivityPreviewTitle"
                Layout.fillWidth: true
                visible: root.listening
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
                text: root.listening ? root.activity.title : ""
            }
            Label {
                Layout.fillWidth: true
                visible: root.listening && root.activity.artist.length > 0
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.settingsHintSize
                text: root.listening ? qsTr("by %1").arg(root.activity.artist) : ""
            }
            Label {
                Layout.fillWidth: true
                visible: root.listening && root.activity.album.length > 0
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: root.listening ? qsTr("on %1").arg(root.activity.album) : ""
            }
            SettingsHint {
                objectName: "musicActivityPreviewLine"
                Layout.topMargin: AppTheme.spacing4
                visible: root.listening
                text: !root.listening ? ""
                      : root.activity.shownAsStatus
                        ? qsTr("Your status will show: %1").arg(root.activity.statusLine)
                        : qsTr("Not shown right now: your game or your own status "
                               + "takes the line.")
            }
        }
    }
}
