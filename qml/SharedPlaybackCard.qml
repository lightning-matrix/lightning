import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A paused shared-playback invitation. Join loads the session-owned player
// without starting it; sound starts only after an explicit Follow and the
// controller's nonce-bound lease.
Rectangle {
    id: root
    objectName: "sharedPlaybackCard"

    property var controller: null
    property var player: null
    property var timelineModel: null
    property var source: ({})
    property string sessionId: ""
    property string roomId: ""
    property string inviterName: ""
    property real invitationAgeMs: -1
    property int maxDurationMs: 4 * 60 * 60 * 1000
    property string localError: ""
    property bool pendingFollowFocus: false

    readonly property string kind: source && source.kind ? source.kind : ""
    readonly property bool video: kind === "video"
    readonly property bool eligible: source && source.eligible === true
    readonly property string category: source && source.category
                                       ? source.category : ""
    readonly property string reason: source && source.reason
                                     ? source.reason : ""
    readonly property string actionLabel: video ? qsTr("Watch together")
                                                : qsTr("Listen together")
    readonly property string sourceTitle: {
        if (!source)
            return ""
        if (source.filename && source.filename.length > 0)
            return source.filename
        if (source.isVoice === true)
            return qsTr("Voice message")
        return video ? qsTr("Video") : qsTr("Audio")
    }
    readonly property string joinedSession:
        controller && controller.sessionId ? controller.sessionId : ""
    readonly property bool joinedHere: sessionId.length > 0
                                       && joinedSession === sessionId
    readonly property bool expired: invitationAgeMs > maxDurationMs
    readonly property bool busy: controller && controller.stateName === "loading"
    readonly property bool canJoin: controller !== null && !busy && !expired
        && !joinedHere && sessionId.startsWith("$")
        && !!(source && source.eventId && source.mediaKey
              && source.revision)
    readonly property bool followEnabled: joinedHere && player !== null
        && player.loaded === true && player.seekable === true
        && controller !== null && controller.sourceSeekable === true && !busy
        && controller.stateName !== "ended"
        && controller.stateName !== "error"
        && controller.stateName !== "disconnected"
    readonly property bool unavailableVisible: expired
        || (!eligible && !canJoin && !joinedHere)
    onFollowEnabledChanged: {
        if (followEnabled)
            maybeFocusFollow()
    }

    implicitWidth: Math.min(360, AppTheme.scaled(320))
    implicitHeight: column.implicitHeight + AppTheme.spacing12 * 2
    radius: AppTheme.radiusSm
    color: AppTheme.cardElevated
    border.color: AppTheme.border
    border.width: 1
    Accessible.role: Accessible.Grouping
    Accessible.name: root.actionLabel + ", " + root.sourceTitle
    Accessible.description: {
        const parts = []
        if (root.inviterName.length > 0)
            parts.push(qsTr("Invited by %1").arg(root.inviterName))
        if (root.expired)
            parts.push(qsTr("This invitation has expired."))
        else if (!root.eligible)
            parts.push(root.reasonFor(root.source))
        if (root.localError.length > 0)
            parts.push(root.localError)
        else if (root.statusText.length > 0)
            parts.push(root.statusText)
        return parts.join(", ")
    }

    function isVideoSource(sourceMap) {
        return !!sourceMap && sourceMap.kind === "video"
    }

    function actionFor(sourceMap) {
        return isVideoSource(sourceMap) ? qsTr("Watch together")
                                        : qsTr("Listen together")
    }

    function reasonFor(sourceMap) {
        if (!sourceMap || !sourceMap.category)
            return qsTr("Shared playback is not available for this message.")
        switch (sourceMap.reason || "") {
        case "image":
            return qsTr("Images cannot be played together.")
        case "sticker":
            return qsTr("Stickers cannot be played together.")
        case "unknown_file":
            return qsTr("This file type cannot be played together.")
        case "not_media":
            return qsTr("This message has no playable media.")
        case "nonseekable":
            return qsTr("This source cannot be seeked, so it cannot be followed.")
        case "spoiler":
            return qsTr("Reveal the spoiler before starting shared playback.")
        case "redacted":
            return qsTr("This message was deleted.")
        case "undecryptable":
            return qsTr("This message could not be decrypted.")
        case "local_echo":
            return qsTr("Wait until the message has finished sending.")
        case "identity":
            return qsTr("This source is no longer available in this account and room.")
        case "unknown_event":
            return qsTr("The source is no longer available.")
        case "seekability_pending":
            return qsTr("This source is still being checked.")
        }
        return qsTr("Shared playback is not available for this message.")
    }

    function menuEntry(sourceMap) {
        const visible = !!sourceMap && (sourceMap.category || "").length > 0
        const active = controller !== null && joinedSession.length > 0
        const pending = !!sourceMap && sourceMap.category === "not_ready"
                        && sourceMap.reason === "seekability_pending"
        var enabled = visible && (sourceMap.eligible === true || pending)
                      && !active
        var reason = ""
        if (active && (sourceMap.eligible === true || pending))
            reason = qsTr("Leave the current shared session first.")
        else if (!enabled)
            reason = reasonFor(sourceMap)
        return {
            visible: visible,
            enabled: enabled,
            action: actionFor(sourceMap),
            reason: reason,
            video: isVideoSource(sourceMap)
        }
    }

    function menuAction(sourceMap) {
        return actionFor(sourceMap)
    }

    function menuReason(sourceMap) {
        return reasonFor(sourceMap)
    }

    function joinBlockedReason() {
        if (expired)
            return qsTr("This invitation has expired.")
        if (sessionId.length === 0 || !source || !source.mediaKey)
            return qsTr("This invitation cannot be joined.")
        if (joinedHere)
            return qsTr("You have already joined this session.")
        return qsTr("This invitation cannot be joined yet.")
    }

    function join() {
        const restoreFocus = joinButton.visualFocus || joinButton.activeFocus
        pendingFollowFocus = restoreFocus
        localError = ""
        if (!canJoin) {
            localError = joinBlockedReason()
            return false
        }
        const generation = controller.join(
            source.roomId || roomId, sessionId, source.eventId,
            source.revision, maxDurationMs)
        if (!generation) {
            localError = controller.lastError === "session-active"
                ? qsTr("Leave the current shared session first.")
                : qsTr("This invitation cannot be joined.")
            return false
        }
        var loadFailed = false
        if (player) {
            const load = player.load(generation, source.mediaKey)
            if (!load) {
                loadFailed = true
                localError = qsTr("The source could not be loaded.")
            }
        }
        if (loadFailed)
            pendingFollowFocus = false
        if (pendingFollowFocus)
            Qt.callLater(root.focusFollow)
        return true
    }

    function focusFollow() {
        maybeFocusFollow()
    }

    function maybeFocusFollow() {
        if (!pendingFollowFocus)
            return
        if (!joinedHere || (controller
                && (controller.stateName === "ended"
                    || controller.stateName === "error"))) {
            pendingFollowFocus = false
            return
        }
        if (followButton.visible && followButton.enabled) {
            pendingFollowFocus = false
            followButton.forceActiveFocus(Qt.TabFocusReason)
        }
    }

    function follow() {
        localError = ""
        if (!controller)
            return false
        if (!controller.armFollow()) {
            localError = controller.lastError === "nonseekable"
                ? qsTr("This source cannot be seeked, so it cannot be followed.")
                : qsTr("Following is not available yet.")
            return false
        }
        return true
    }

    function leave() {
        const restoreFocus = leaveButton.visualFocus || leaveButton.activeFocus
        pendingFollowFocus = false
        localError = ""
        if (controller)
            controller.leave()
        if (player)
            player.unload()
        if (restoreFocus)
            Qt.callLater(root.focusJoin)
    }

    function focusJoin() {
        if (joinButton.visible && joinButton.enabled)
            joinButton.forceActiveFocus(Qt.TabFocusReason)
    }

    function recordSeekability() {
        if (!source || !player || !player.loaded || player.duration <= 0)
            return
        if (controller) {
            controller.setSourceDuration(player.duration)
            controller.setSourceSeekable(player.seekable === true)
        }
        if (!timelineModel || !source.operationId)
            return
        timelineModel.recordSharedPlaybackSeekability(
            source.eventId || "", source.operationId,
            player.seekable === true)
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

    readonly property string statusText:
        controller ? stateText(controller.stateName) : ""

    Connections {
        target: root.player
        enabled: root.player !== null
        function onLoadedChanged() {
            root.recordSeekability()
            root.maybeFocusFollow()
        }
        function onSeekableChanged() {
            root.recordSeekability()
            root.maybeFocusFollow()
        }
        function onDurationChanged() {
            root.recordSeekability()
            root.maybeFocusFollow()
        }
    }

    Connections {
        target: root.controller
        enabled: root.controller !== null
        function onStateChanged() {
            if (root.controller.stateName === "ended"
                    || root.controller.stateName === "error")
                root.pendingFollowFocus = false
            root.maybeFocusFollow()
        }
        function onSessionChanged() {
            if (!root.joinedHere)
                root.pendingFollowFocus = false
        }
    }

    ColumnLayout {
        id: column
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing6

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Icon {
                objectName: "sharedPlaybackCardIcon"
                name: root.video ? "videocam" : "graphic_eq"
                size: 20
                color: AppTheme.accent
                Layout.alignment: Qt.AlignVCenter
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1
                Label {
                    objectName: "sharedPlaybackCardTitle"
                    text: root.actionLabel
                    color: AppTheme.text
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightStrong
                    elide: Label.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    objectName: "sharedPlaybackCardSource"
                    text: root.sourceTitle + (root.inviterName.length > 0
                        ? " · " + root.inviterName : "")
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                    textFormat: Text.PlainText
                    elide: Label.ElideRight
                    Layout.fillWidth: true
                }
            }
        }

        Label {
            objectName: "sharedPlaybackUnavailableLabel"
            visible: root.unavailableVisible
            text: root.expired ? qsTr("This invitation has expired.")
                               : root.reasonFor(root.source)
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }

        Label {
            objectName: "sharedPlaybackStatusLabel"
            visible: text.length > 0
            text: root.localError.length > 0 ? root.localError : root.statusText
            textFormat: Text.PlainText
            color: root.localError.length > 0 ? AppTheme.danger
                                              : AppTheme.textSecondary
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing6
            AppButton {
                id: joinButton
                objectName: "sharedPlaybackJoinButton"
                size: "sm"
                kind: "primary"
                text: qsTr("Join")
                enabled: root.canJoin
                visible: !root.joinedHere
                Accessible.name: qsTr("Join shared playback")
                onClicked: root.join()
            }
            AppButton {
                id: followButton
                objectName: "sharedPlaybackFollowButton"
                size: "sm"
                kind: "secondary"
                text: qsTr("Follow playback")
                enabled: root.followEnabled
                visible: root.joinedHere
                Accessible.name: qsTr("Follow playback")
                onClicked: root.follow()
            }
            Item { Layout.fillWidth: true }
            AppButton {
                id: leaveButton
                objectName: "sharedPlaybackLeaveButton"
                size: "sm"
                kind: "ghost"
                text: qsTr("Leave")
                enabled: root.joinedHere && !root.busy
                visible: root.joinedHere
                Accessible.name: qsTr("Leave shared playback")
                onClicked: root.leave()
            }
        }
    }
}
