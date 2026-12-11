import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// The joined session's minimal controls. It owns no player and never starts
// sound by itself: every action goes through the controller's consent, lease
// and loading state.
Rectangle {
    id: root
    objectName: "sharedPlaybackBar"

    property var controller: null
    property var player: null
    property var timelineModel: null
    property bool shown: true
    property bool video: false
    property string title: ""
    property string localError: ""

    readonly property bool sessionActive:
        controller !== null && controller.sessionId.length > 0
    readonly property string stateName:
        controller ? controller.stateName : ""
    readonly property bool terminal:
        stateName === "ended" || stateName === "error"
    readonly property bool usable: sessionActive && stateName !== "loading"
        && !terminal && !(controller && controller.disconnected === true)
    readonly property bool playerReady: player !== null && player.loaded === true
    readonly property bool following: controller && controller.followArmed === true
    readonly property bool pausedLocally: stateName === "paused-locally"
    readonly property real displayPosition: {
        if (player && player.loaded && player.position > 0)
            return player.position
        return controller ? controller.positionMs : 0
    }
    readonly property real durationMs:
        player && player.loaded && player.duration > 0 ? player.duration : 0

    visible: root.shown && root.sessionActive
    implicitHeight: visible ? AppTheme.scaled(48) : 0
    color: AppTheme.cardElevated
    border.color: AppTheme.border
    border.width: 1

    function clock(ms) {
        if (!ms || ms < 0)
            ms = 0
        return AppTheme.clockText(Math.floor(ms / 1000))
    }

    function followText() {
        if (!following)
            return qsTr("Follow playback")
        return pausedLocally ? qsTr("Resume following") : qsTr("Pause locally")
    }

    function followEnabled() {
        return root.usable && root.playerReady && player.seekable === true
               && controller.sourceSeekable === true
    }

    function playEnabled() {
        return root.usable && root.playerReady
    }

    function togglePlayPause() {
        if (!root.playEnabled() || !root.controller)
            return false
        return root.controller.playing ? root.controller.publishPause()
                                       : root.controller.publishPlay()
    }

    function toggleFollowLocal() {
        if (!root.followEnabled() || !root.controller)
            return false
        if (!root.following)
            return root.controller.armFollow()
        if (root.pausedLocally)
            return root.controller.resumeFollowing()
        root.controller.pauseLocally()
        return true
    }

    function seekTo(positionMs) {
        if (!root.usable || !root.controller || positionMs < 0)
            return false
        if (!root.controller.publishSeek(positionMs))
            return false
        if (!root.controller.playing && root.player)
            root.player.seek(positionMs)
        return true
    }

    function leave() {
        localError = ""
        if (root.controller)
            root.controller.leave()
        if (root.player)
            root.player.unload()
    }

    function stateText(name) {
        switch (name) {
        case "loading":
            return qsTr("Loading the source…")
        case "joined-paused":
            return qsTr("Joined. Playback is paused.")
        case "following":
            return qsTr("Following playback.")
        case "paused-locally":
            return qsTr("Following is paused on this device.")
        case "disconnected":
            return qsTr("Disconnected. Following is paused.")
        case "ended":
            return qsTr("The session ended.")
        case "error":
            return qsTr("The source could not be played.")
        }
        return ""
    }

    readonly property string statusText: {
        if (localError.length > 0)
            return localError
        if (following && !pausedLocally && controller
                && controller.leaseLive !== true)
            return qsTr("Waiting for a fresh playback sample…")
        return stateText(stateName)
    }

    VideoViewerOverlay {
        id: videoOverlay
        objectName: "sharedPlaybackVideoOverlay"
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: AppTheme.spacing12
        anchors.rightMargin: AppTheme.spacing12
        spacing: AppTheme.spacing8

        Icon {
            objectName: "sharedPlaybackIcon"
            name: root.video ? "videocam" : "graphic_eq"
            size: 18
            color: AppTheme.accent
            Layout.alignment: Qt.AlignVCenter
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.maximumWidth: AppTheme.scaled(220)
            spacing: 0
            Label {
                objectName: "sharedPlaybackTitleLabel"
                text: root.title.length > 0 ? root.title
                                            : (root.video ? qsTr("Watch together")
                                                          : qsTr("Listen together"))
                color: AppTheme.text
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
                elide: Label.ElideRight
                Layout.fillWidth: true
            }
            Label {
                objectName: "sharedPlaybackStatusText"
                text: root.statusText
                textFormat: Text.PlainText
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMicro
                elide: Label.ElideRight
                Layout.fillWidth: true
            }
        }

        AppButton {
            objectName: "sharedPlaybackFollowControl"
            size: "sm"
            kind: root.following ? "ghost" : "secondary"
            text: root.followText()
            enabled: root.followEnabled()
            visible: root.usable
            onClicked: root.toggleFollowLocal()
        }

        AppButton {
            objectName: "sharedPlaybackPlayPause"
            size: "sm"
            kind: "secondary"
            iconName: root.controller && root.controller.playing
                      ? "pause" : "play_arrow"
            text: root.controller && root.controller.playing
                  ? qsTr("Pause") : qsTr("Play")
            enabled: root.playEnabled()
            visible: root.playerReady && root.usable
            onClicked: root.togglePlayPause()
        }

        Slider {
            objectName: "sharedPlaybackSeek"
            Layout.fillWidth: true
            Layout.minimumWidth: AppTheme.scaled(72)
            from: 0
            to: Math.max(root.durationMs, 1)
            value: root.displayPosition
            enabled: root.usable && root.playerReady && root.durationMs > 0
            Accessible.name: qsTr("Playback position")
            onMoved: root.seekTo(value)
        }

        Label {
            objectName: "sharedPlaybackTime"
            text: root.clock(root.displayPosition)
                  + (root.durationMs > 0
                     ? " / " + root.clock(root.durationMs) : "")
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.textMicro
            visible: root.playerReady
        }

        AppButton {
            objectName: "sharedPlaybackExpand"
            size: "sm"
            kind: "ghost"
            iconName: "open_in_full"
            text: qsTr("Expand")
            visible: root.video && root.playerReady
            enabled: visible
            onClicked: videoOverlay.openForShared(root.player)
        }

        AppButton {
            objectName: "sharedPlaybackLeave"
            size: "sm"
            kind: "ghost"
            text: qsTr("Leave")
            enabled: root.sessionActive
            onClicked: root.leave()
        }
    }
}
