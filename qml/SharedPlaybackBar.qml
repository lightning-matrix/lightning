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
    readonly property bool compact: width < AppTheme.scaled(560)
    readonly property bool tight: width < AppTheme.scaled(380)
    readonly property real displayPosition: {
        if (player && player.loaded && player.position > 0)
            return player.position
        return controller ? controller.positionMs : 0
    }
    readonly property real durationMs:
        player && player.loaded && player.duration > 0 ? player.duration : 0

    readonly property string controllerUserId:
        controller ? (controller.controllerUserId || "") : ""
    readonly property string controllerName: {
        if (controllerUserId.length === 0)
            return ""
        const roomInfo = (typeof app !== "undefined" && app)
                         ? app.roomInfo : null
        const roster = roomInfo ? roomInfo.members : null
        if (roomInfo && roomInfo.memberFor) {
            const info = roomInfo.memberFor(controllerUserId,
                                            controller.roomId)
            const name = info && info.displayName ? info.displayName : ""
            if (name.length > 0)
                return name
        }
        if (roster) {
            for (var i = 0; i < roster.length; ++i) {
                const row = roster[i]
                if (row && row.userId === controllerUserId
                        && row.displayName)
                    return row.displayName
            }
        }
        return controllerUserId
    }
    readonly property string controllerText: {
        if (controllerUserId.length === 0)
            return ""
        if (controller && controllerUserId === controller.accountId)
            return qsTr("Last control from you")
        return qsTr("Last control from %1").arg(controllerName)
    }

    visible: root.shown && root.sessionActive
    implicitHeight: visible ? layout.implicitHeight + AppTheme.spacing8 : 0
    color: AppTheme.cardElevated
    border.color: AppTheme.border
    border.width: 1

    Accessible.role: Accessible.Grouping
    Accessible.name: qsTr("Shared playback controls")
    Accessible.description: {
        const parts = []
        if (root.title.length > 0)
            parts.push(root.title)
        if (root.statusText.length > 0)
            parts.push(root.statusText)
        if (root.controllerText.length > 0)
            parts.push(root.controllerText)
        return parts.join(", ")
    }

    function clock(ms) {
        if (!ms || ms < 0)
            ms = 0
        return AppTheme.clockText(Math.floor(ms / 1000))
    }

    function followText() {
        if (!following) {
            if (compact)
                return qsTr("Follow")
            return qsTr("Follow playback")
        }
        return pausedLocally ? qsTr("Resume following") : qsTr("Pause locally")
    }

    function playText() {
        return root.controller && root.controller.playing
            ? qsTr("Pause shared playback") : qsTr("Play shared playback")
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
        const restoreFocus = leaveButton.visualFocus
                             || leaveButton.activeFocus
        const leftSession = root.controller ? root.controller.sessionId : ""
        localError = ""
        if (root.controller)
            root.controller.leave()
        if (root.player)
            root.player.unload()
        if (restoreFocus)
            Qt.callLater(function () { root.focusJoinedCardJoin(leftSession) })
    }

    function findObjectByName(item, name) {
        if (!item)
            return null
        if (item.objectName === name)
            return item
        const children = item.children || []
        for (var i = 0; i < children.length; ++i) {
            const found = findObjectByName(children[i], name)
            if (found)
                return found
        }
        return null
    }

    function collectObjectsByName(item, name, out) {
        if (!item)
            return
        if (item.objectName === name)
            out.push(item)
        const children = item.children || []
        for (var i = 0; i < children.length; ++i)
            collectObjectsByName(children[i], name, out)
    }

    function focusJoinedCardJoin(leftSession) {
        if (!leftSession)
            return
        const win = root.Window.window
        if (!win || !win.contentItem)
            return
        const cards = []
        collectObjectsByName(win.contentItem, "sharedPlaybackCard", cards)
        for (var i = 0; i < cards.length; ++i) {
            if (cards[i].sessionId !== leftSession)
                continue
            const join = findObjectByName(cards[i],
                                          "sharedPlaybackJoinButton")
            if (join && join.visible && join.enabled) {
                join.forceActiveFocus(Qt.TabFocusReason)
                return
            }
        }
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
    readonly property string statusLine: {
        if (statusText.length === 0)
            return controllerText
        if (controllerText.length === 0)
            return statusText
        return statusText + " · " + controllerText
    }

    VideoViewerOverlay {
        id: videoOverlay
        objectName: "sharedPlaybackVideoOverlay"
    }

    ColumnLayout {
        id: layout
        anchors.fill: parent
        anchors.leftMargin: AppTheme.spacing12
        anchors.rightMargin: AppTheme.spacing12
        anchors.topMargin: AppTheme.spacing4
        anchors.bottomMargin: AppTheme.spacing4
        spacing: AppTheme.spacing2

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8

            Icon {
                objectName: "sharedPlaybackIcon"
                name: root.video ? "videocam" : "graphic_eq"
                size: AppTheme.scaled(18)
                color: AppTheme.accent
                Layout.alignment: Qt.AlignVCenter
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.maximumWidth: AppTheme.scaled(360)
                spacing: 0
                Label {
                    objectName: "sharedPlaybackTitleLabel"
                    text: root.title.length > 0 ? root.title
                                                : (root.video ? qsTr("Watch together")
                                                              : qsTr("Listen together"))
                    textFormat: Text.PlainText
                    color: AppTheme.text
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightStrong
                    elide: Label.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    objectName: "sharedPlaybackStatusText"
                    text: root.statusLine
                    textFormat: Text.PlainText
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMicro
                    elide: Label.ElideRight
                    Layout.fillWidth: true
                    Accessible.role: Accessible.StaticText
                    Accessible.name: root.statusLine
                }
            }

            IconButton {
                objectName: "sharedPlaybackExpand"
                size: "sm"
                focusPolicy: Qt.TabFocus
                implicitWidth: AppTheme.scaled(28)
                implicitHeight: AppTheme.scaled(28)
                iconName: "open_in_full"
                visible: root.video
                enabled: root.playerReady
                Accessible.name: qsTr("Expand the shared video")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 600
                onClicked: videoOverlay.openForShared(root.player)
            }

            IconButton {
                id: leaveButton
                objectName: "sharedPlaybackLeave"
                size: "sm"
                focusPolicy: Qt.TabFocus
                implicitWidth: AppTheme.scaled(28)
                implicitHeight: AppTheme.scaled(28)
                iconName: "close"
                enabled: root.sessionActive
                Accessible.name: qsTr("Leave shared playback")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 600
                onClicked: root.leave()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8

            AppButton {
                objectName: "sharedPlaybackFollowControl"
                size: "sm"
                kind: root.following ? "ghost" : "secondary"
                focusPolicy: Qt.TabFocus
                text: root.followText()
                enabled: root.followEnabled()
                visible: root.sessionActive
                Accessible.name: root.following
                    ? (root.pausedLocally ? qsTr("Resume following")
                                          : qsTr("Pause following on this device"))
                    : qsTr("Follow playback")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 600
                onClicked: root.toggleFollowLocal()
            }

            IconButton {
                objectName: "sharedPlaybackPlayPause"
                size: "sm"
                focusPolicy: Qt.TabFocus
                implicitWidth: AppTheme.scaled(28)
                implicitHeight: AppTheme.scaled(28)
                iconName: root.controller && root.controller.playing
                          ? "pause" : "play_arrow"
                enabled: root.playEnabled()
                visible: root.sessionActive
                Accessible.name: root.playText()
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 600
                onClicked: root.togglePlayPause()
            }

            Slider {
                objectName: "sharedPlaybackSeek"
                Layout.fillWidth: true
                Layout.minimumWidth: root.tight ? AppTheme.scaled(32)
                                                : AppTheme.scaled(72)
                from: 0
                to: Math.max(root.durationMs, 1)
                stepSize: 1000
                value: root.displayPosition
                focusPolicy: Qt.StrongFocus
                enabled: root.usable && root.playerReady && root.durationMs > 0
                Accessible.name: qsTr("Playback position")
                Accessible.description: root.clock(root.displayPosition)
                    + (root.durationMs > 0
                       ? " / " + root.clock(root.durationMs) : "")
                onMoved: root.seekTo(value)
            }

            Label {
                objectName: "sharedPlaybackTime"
                visible: !root.compact && root.playerReady
                text: root.clock(root.displayPosition)
                      + (root.durationMs > 0
                         ? " / " + root.clock(root.durationMs) : "")
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMicro
                Accessible.ignored: true
            }
        }
    }
}
