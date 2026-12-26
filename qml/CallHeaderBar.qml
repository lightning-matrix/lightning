import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    objectName: "callHeaderBar"
    signal participantsRequested()

    property bool previewMode: false

    property string placement: "header"
    readonly property bool dock: root.placement === "dock"
    readonly property bool otherRoomBar: root.placement === "otherRoom"
    property bool compact: false
    readonly property bool stageOwnsControls:
        app.groupCall.active && app.groupCall.roomId === app.currentRoomId
    property bool narrow: false
    property real fullNeed: 0
    readonly property bool tight: root.compact || root.narrow
    function reassessRoom() {
        if (root.dock || !root.visible || root.width <= 0)
            return;
        if (!root.narrow) {
            root.fullNeed = bar.implicitWidth + AppTheme.spacing16 * 2;
            if (root.width + 0.5 < root.fullNeed)
                root.narrow = true;
        } else if (root.width + 0.5 >= root.fullNeed) {
            root.narrow = false;
        }
    }
    onWidthChanged: reassessRoom()
    onVisibleChanged: reassessRoom()
    Connections {
        target: bar
        function onImplicitWidthChanged() { root.reassessRoom(); }
    }
    readonly property int controlDiameter:
        root.dock ? (root.compact ? 32 : 48) : 40
    readonly property int controlGlyph:
        root.dock ? (root.compact ? 17 : 22) : 19

    readonly property bool legacyLive:
        app.calls.state === CallController.Inviting
        || app.calls.state === CallController.Connecting
        || app.calls.state === CallController.Active
    readonly property bool groupLive: app.groupCall.active
    readonly property bool live: previewMode || legacyLive || groupLive
    readonly property bool otherRoomLive:
        root.legacyLive && !root.groupLive
        && app.calls.activeRoomId !== ""
        && app.calls.activeRoomId !== app.currentRoomId

    readonly property string callRoomId: groupLive ? app.groupCall.roomId
                                                   : app.calls.activeRoomId
    readonly property string otherRoomLabel: {
        if (!root.otherRoomBar || !app.roomList)
            return "";
        var room = app.roomList.findRoom(app.calls.activeRoomId);
        return room && room.name
            ? ShownNames.roomTitle(app.calls.activeRoomId, room.name) : "";
    }
    readonly property real otherRoomLabelWidth:
        Math.max(80, Math.min(280, root.width - 180))

    property int ownDeviceTick: 0
    readonly property bool otherOwnDeviceInCall: {
        var _ = root.ownDeviceTick;
        // A room switch need not emit RtcController::sessionChanged.
        return !previewMode && root.groupLive && root.callRoomId.length > 0
                && root.callRoomId === app.currentRoomId
                && app.rtc.ownOtherDeviceCandidates(root.callRoomId).length > 0;
    }
    readonly property bool expandedOtherDeviceNotice:
        root.otherOwnDeviceInCall && !root.compact
    readonly property string otherDeviceNoticeText:
        qsTr("You're in this call on another device")
    readonly property string otherDeviceLocalActionsText:
        qsTr("Mute and leave here only affect this device")
    Connections {
        target: app.rtc
        function onSessionChanged(changedRoomId) {
            if (changedRoomId === root.callRoomId)
                root.ownDeviceTick++;
        }
        function onAvailabilityChanged() {
            root.ownDeviceTick++;
        }
    }

    readonly property bool micMuted: groupLive ? app.groupCall.microphoneMuted
                                               : app.calls.microphoneMuted
    readonly property bool deafened: groupLive ? app.groupCall.deafened
                                               : app.calls.deafened
    readonly property bool audioControlAvailable:
        previewMode || (groupLive ? true : app.calls.muteControlAvailable)
    readonly property bool richMedia:
        !root.otherRoomBar && (previewMode || groupLive)
    readonly property bool legacyCamera:
        !root.otherRoomBar && !previewMode && !groupLive && legacyLive
        && app.calls.videoSupported
    readonly property string cameraSwitchPhase: app.callDevices.cameraSwitchPhase
    // The capture is gone between retiring the old camera and the new one
    // producing frames.
    readonly property bool legacyCameraCapture: app.calls.cameraOn
        && cameraSwitchPhase !== "switching"
    readonly property bool groupCameraCapture: app.groupCall.cameraOn
        && cameraSwitchPhase !== "switching"
    readonly property string cameraSwitchTooltip:
        cameraSwitchPhase === "switching"
          ? qsTr("Switching camera…") : ""
    readonly property string cameraSwitchFailureTooltip:
        qsTr("Camera off: the switch failed. Choose a camera to try again.")
    readonly property string legacyCameraTooltip:
        cameraSwitchTooltip.length > 0 ? cameraSwitchTooltip
        : cameraSwitchPhase === "failed" && !app.calls.cameraOn
          ? cameraSwitchFailureTooltip
        : app.calls.cameraOn ? qsTr("Turn off camera") : qsTr("Turn on camera")
    readonly property string groupCameraTooltip:
        cameraSwitchTooltip.length > 0 ? cameraSwitchTooltip
        : cameraSwitchPhase === "failed" && !app.groupCall.cameraOn
          ? cameraSwitchFailureTooltip
        : app.groupCall.cameraPermissionPending
          ? qsTr("Waiting for desktop camera permission. Click to cancel.")
        : app.groupCall.cameraOn ? qsTr("Turn off camera")
        : app.groupCall.cameraPermissionCancelled
          ? qsTr("Camera request cancelled. Click to try again.")
          : qsTr("Turn on camera")
    readonly property string formatText: root.groupLive ? qsTr("MatrixRTC")
                                                   : root.otherRoomBar
                                                     ? root.otherRoomLabel
                                                     : qsTr("Direct")
    readonly property string formatTooltip: groupLive
        ? qsTr("MatrixRTC call: media goes through a call server")
        : qsTr("Direct call (m.call): media goes straight to the other person")

    readonly property string stateText: {
        if (root.groupLive) {
            switch (app.groupCall.state) {
            case SfuCallController.Preparing:
            case SfuCallController.Authorizing:
            case SfuCallController.Connecting:
                return qsTr("Connecting…")
            case SfuCallController.Reconnecting:
                return qsTr("Reconnecting…")
            default:
                return qsTr("Voice call")
            }
        }
        if (app.calls.state === CallController.Inviting)
            return qsTr("Calling…")
        if (app.calls.state === CallController.Connecting)
            return qsTr("Connecting…")
        return app.calls.videoCall ? qsTr("Video call") : qsTr("Voice call")
    }

    visible: previewMode
             || (root.otherRoomBar
                 ? root.otherRoomLive
                 : (live && callRoomId === app.currentRoomId
                    && (root.dock || !root.stageOwnsControls)))
    readonly property int ownDeviceNoticeHeight: root.expandedOtherDeviceNotice
        ? ownDeviceNotice.implicitHeight + AppTheme.spacing4 : 0

    implicitHeight: visible
                    ? bar.implicitHeight + root.ownDeviceNoticeHeight
                      + (root.compact ? AppTheme.spacing4 : AppTheme.spacing12) * 2
                    : 0
    height: implicitHeight
    // Needed: the collapsed strip and the full-screen window host this bar in
    // Loaders that adopt its implicit size. With a 0 implicit width the next
    // row item would be placed over the centred controls.
    implicitWidth: visible
                   ? Math.max(bar.implicitWidth,
                              root.expandedOtherDeviceNotice
                              ? ownDeviceNotice.implicitWidth : 0)
                     + (root.compact ? 0 : AppTheme.spacing16 * 2)
                   : 0
    color: root.dock ? "transparent" : AppTheme.stormInset
    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: AppTheme.stormBorder
        visible: root.visible && !root.dock
    }

    Rectangle {
        anchors.centerIn: bar
        width: bar.implicitWidth + AppTheme.spacing16 * 2
        height: bar.implicitHeight + AppTheme.spacing8 * 2
        radius: height / 2
        visible: root.dock && root.visible && !root.compact
        color: AppTheme.stormPanel
        border.width: 1
        border.color: AppTheme.stormBorder
    }

    RowLayout {
        id: ownDeviceNotice
        objectName: "callBarOtherDeviceNotice"
        visible: root.expandedOtherDeviceNotice
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: bar.top
        anchors.bottomMargin: AppTheme.spacing4
        width: Math.min(implicitWidth, Math.max(0, root.width
            - (root.compact ? AppTheme.spacing8
                            : AppTheme.spacing16 * 2)))
        spacing: AppTheme.spacing6

        Icon {
            name: "devices"
            size: 14
            color: AppTheme.stormTextMuted
            Layout.alignment: Qt.AlignVCenter
        }
        ColumnLayout {
            spacing: 0
            Text {
                objectName: "callBarOtherDeviceNoticeText"
                Layout.fillWidth: true
                text: root.otherDeviceNoticeText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.scaled(12)
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
            Text {
                Layout.fillWidth: true
                text: root.otherDeviceLocalActionsText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.scaled(11)
                elide: Text.ElideRight
            }
        }
    }

    RowLayout {
        id: bar
        objectName: "callHeaderBarRow"
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: root.ownDeviceNoticeHeight / 2
        x: Math.min(Math.round((parent.width - width) / 2),
                    parent.width - width)
        spacing: AppTheme.spacing8

        // The collapsed stage has a fixed height; keep its notice in the row.
        Item {
            id: compactNotice
            objectName: "callBarCompactOtherDeviceNotice"
            visible: root.otherOwnDeviceInCall && root.compact
            implicitWidth: 22
            implicitHeight: root.controlDiameter
            Layout.alignment: Qt.AlignVCenter
            activeFocusOnTab: visible
            Accessible.role: Accessible.StaticText
            Accessible.name: root.otherDeviceNoticeText
            Accessible.description: root.otherDeviceLocalActionsText
            Accessible.focusable: true

            Icon {
                anchors.centerIn: parent
                name: "devices"
                size: 16
                color: AppTheme.stormText
                Accessible.ignored: true
            }
            Rectangle {
                anchors.fill: parent
                radius: AppTheme.radiusSm
                color: "transparent"
                border.color: AppTheme.focusRing
                border.width: 2
                visible: compactNotice.activeFocus
            }
            HoverHandler { id: compactNoticeHover }
            ToolTip.visible: compactNotice.visible
                             && (compactNoticeHover.hovered
                                 || compactNotice.activeFocus)
            ToolTip.delay: 350
            ToolTip.text: root.otherDeviceNoticeText + "\n"
                          + root.otherDeviceLocalActionsText
        }

        RowLayout {
            spacing: 6
            visible: !root.dock
            Layout.rightMargin: root.dock ? 0 : AppTheme.spacing8
            Layout.preferredWidth: visible ? implicitWidth : 0
            Icon {
                name: "call"
                size: 16
                color: root.groupLive
                       && app.groupCall.state === SfuCallController.Reconnecting
                       ? AppTheme.warning : AppTheme.accent
            }
            Text {
                visible: !root.narrow
                text: root.stateText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.scaled(13)
                font.weight: Font.Medium
            }
            Text {
                id: formatLabel
                objectName: "callBarFormatLabel"
                visible: !root.narrow || root.otherRoomBar
                text: root.formatText
                textFormat: Text.PlainText
                elide: Text.ElideRight
                Layout.preferredWidth: root.otherRoomBar
                                        ? root.otherRoomLabelWidth : -1
                Layout.maximumWidth: root.otherRoomBar
                                     ? root.otherRoomLabelWidth
                                     : Number.POSITIVE_INFINITY
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                HoverHandler { id: formatHover }
                PlainToolTip {
                    objectName: "callBarFormatTooltip"
                    parent: formatLabel
                    text: root.otherRoomBar ? root.otherRoomLabel
                                            : root.formatTooltip
                    visible: formatHover.hovered
                    delay: 500
                }
            }
        }

        RowLayout {
            spacing: 0
            visible: !root.otherRoomBar
            CallControlButton {
                objectName: "callBarMicButton"
                toggle: true
                iconName: root.micMuted ? "mic_off" : "mic"
                role: root.micMuted ? "active" : "neutral"
                diameter: root.controlDiameter
                glyphSize: root.controlGlyph
                tooltip: root.otherOwnDeviceInCall
                         ? (root.micMuted ? qsTr("Unmute here")
                                          : qsTr("Mute here"))
                         : (root.micMuted ? qsTr("Unmute microphone")
                                          : qsTr("Mute microphone"))
                enabled: root.audioControlAvailable
                onClicked: {
                    if (root.groupLive)
                        app.groupCall.toggleMicrophoneMuted()
                    else
                        app.calls.toggleMicrophoneMuted()
                }
            }
            CallDeviceChevron {
                objectName: "callBarMicChevron"
                visible: !root.tight
                Layout.preferredWidth: visible ? implicitWidth : 0
                kind: "microphone"
                accessibleName: qsTr("Choose microphone")
                Layout.alignment: Qt.AlignVCenter
                Layout.leftMargin: 2
                warn: app.callDevices.preferredMicrophoneMissing
                      || app.callDevices.preferredMicrophoneUnusable
                warnText: app.callDevices.preferredMicrophoneMissing
                          ? qsTr("The chosen device isn't connected")
                          : qsTr("The chosen microphone couldn't be opened")
            }
        }

        RowLayout {
            spacing: 0
            visible: !root.otherRoomBar
            CallControlButton {
                objectName: "callBarDeafenButton"
                toggle: true
                iconName: root.deafened ? "headset_off" : "headset_mic"
                role: root.deafened ? "active" : "neutral"
                diameter: root.controlDiameter
                glyphSize: root.controlGlyph
                tooltip: root.deafened ? qsTr("Undeafen") : qsTr("Deafen")
                enabled: root.audioControlAvailable
                onClicked: {
                    if (root.groupLive)
                        app.groupCall.toggleDeafened()
                    else
                        app.calls.toggleDeafened()
                }
            }
            CallDeviceChevron {
                objectName: "callBarSpeakerChevron"
                visible: !root.tight
                Layout.preferredWidth: visible ? implicitWidth : 0
                kind: "speaker"
                warn: app.callDevices.preferredSpeakerMissing
                accessibleName: qsTr("Choose output device")
                Layout.alignment: Qt.AlignVCenter
                Layout.leftMargin: 2
            }
        }

        Loader {
            active: root.legacyCamera
            visible: active
            sourceComponent: RowLayout {
                spacing: 0
                CallControlButton {
                    objectName: "callBarLegacyCameraButton"
                    toggle: true
                    iconName: root.legacyCameraCapture ? "videocam"
                                                       : "videocam_off"
                    role: root.legacyCameraCapture ? "active" : "neutral"
                    diameter: root.controlDiameter
                    glyphSize: root.controlGlyph
                    enabled: app.calls.videoCall
                             || app.calls.state === CallController.Connecting
                             || app.calls.state === CallController.Active
                    tooltip: root.legacyCameraTooltip
                    onClicked: app.calls.toggleCamera()
                }
                CallDeviceChevron {
                    objectName: "callBarLegacyCameraChevron"
                    visible: !root.tight
                    Layout.preferredWidth: visible ? implicitWidth : 0
                    kind: "camera"
                    accessibleName: qsTr("Choose camera")
                    Layout.alignment: Qt.AlignVCenter
                    Layout.leftMargin: 2
                }
            }
        }

        Loader {
            active: root.richMedia
            visible: active
            sourceComponent: RowLayout {
                spacing: 0
                CallControlButton {
                    objectName: "callBarCameraButton"
                    toggle: true
                    iconName: root.groupCameraCapture ? "videocam"
                                                      : "videocam_off"
                    role: root.groupCameraCapture ? "active" : "neutral"
                    diameter: root.controlDiameter
                    glyphSize: root.controlGlyph
                    tooltip: root.groupCameraTooltip
                    onClicked: app.groupCall.toggleCamera()
                }
                CallDeviceChevron {
                    objectName: "callBarCameraChevron"
                    visible: !root.tight
                    Layout.preferredWidth: visible ? implicitWidth : 0
                    kind: "camera"
                    accessibleName: qsTr("Choose camera")
                    Layout.alignment: Qt.AlignVCenter
                    Layout.leftMargin: 2
                }
            }
        }

        Loader {
            active: root.richMedia
            visible: active
            sourceComponent: RowLayout {
                spacing: 0
                CallControlButton {
                    objectName: "callBarScreenShareButton"
                    toggle: true
                    readonly property bool engaged: app.groupCall.screenSharing
                                                    || app.groupCall.screenShareStarting
                    iconName: engaged ? "stop_screen_share" : "screen_share"
                    role: engaged ? "active" : "neutral"
                    diameter: root.controlDiameter
                    glyphSize: root.controlGlyph
                    tooltip: app.groupCall.screenSharing
                             ? qsTr("Stop sharing your screen")
                             : app.groupCall.screenShareStarting
                               ? qsTr("Waiting for desktop screen sharing permission. Click to cancel.")
                               : app.groupCall.sharePermissionCancelled
                                 ? qsTr("Screen sharing request cancelled. Click to try again.")
                               : qsTr("Share your screen")
                    // requestScreenShare() cancels a share that is still starting.
                    onClicked: {
                        if (app.groupCall.screenSharing)
                            app.groupCall.stopScreenShare()
                        else
                            app.groupCall.requestScreenShare()
                    }
                }
                CallControlButton {
                    objectName: "callBarSharePauseButton"
                    visible: app.groupCall.screenSharing
                    iconName: app.groupCall.screenSharePaused
                              ? "play_arrow" : "pause"
                    role: app.groupCall.screenSharePaused
                          ? "active" : "neutral"
                    diameter: root.controlDiameter
                    glyphSize: root.controlGlyph
                    tooltip: app.groupCall.screenSharePaused
                             ? qsTr("Resume sharing the screen")
                             : qsTr("Pause sharing the screen")
                    onClicked: app.groupCall.toggleScreenSharePaused()
                }
                AbstractButton {
                    id: shareChevron
                    objectName: "callBarShareOptionsChevron"
                    Layout.preferredWidth: implicitWidth
                    Layout.alignment: Qt.AlignVCenter
                    Layout.leftMargin: 2
                    implicitWidth: 20
                    implicitHeight: 26
                    hoverEnabled: true
                    focusPolicy: Qt.StrongFocus
                    Accessible.role: Accessible.ButtonMenu
                    Accessible.name: qsTr("Screen share options")
                    background: Rectangle {
                        radius: AppTheme.radiusSm
                        color: shareChevron.pressed
                               ? AppTheme.selectedHover
                               : (shareChevron.hovered
                                  || shareChevron.activeFocus
                                  ? AppTheme.hover
                                  : AppTheme.surfaceElevated)
                        border.width: shareChevron.activeFocus ? 2 : 1
                        border.color: shareChevron.activeFocus
                                      ? AppTheme.focusRing
                                      : AppTheme.borderSubtle
                        Behavior on color { ColorAnimation { duration: 90 } }
                    }
                    contentItem: Icon {
                        name: "expand_more"
                        size: 14
                        color: AppTheme.textSecondary
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    ToolTip.visible: shareChevron.hovered
                                     || shareChevron.activeFocus
                    ToolTip.delay: 400
                    ToolTip.text: qsTr("Sound, resolution and frame rate")
                    onClicked: {
                        var gap = AppTheme.spacing4
                        var win = shareChevron.Window.window
                        var below = true
                        if (win) {
                            var at = shareChevron.mapToItem(null, 0, 0)
                            below = at.y + shareChevron.height / 2
                                    <= win.height / 2
                        }
                        shareOptions.flipsUp = !below
                        shareOptions.popup(shareChevron, 0, below
                                           ? shareChevron.height + gap
                                           : -Math.max(shareOptions.height,
                                                       shareOptions.implicitHeight)
                                             - gap)
                    }
                    CallShareOptionsMenu {
                        id: shareOptions
                        property bool flipsUp: false
                        onOpened: if (flipsUp) y = -height - AppTheme.spacing4
                        onHeightChanged: if (visible && flipsUp)
                                             y = -height - AppTheme.spacing4
                        onChooseAppsRequested: shareAudioApps.open()
                    }
                    ShareAudioAppsDialog {
                        id: shareAudioApps
                    }
                }
            }
        }

        Loader {
            active: root.richMedia && !root.tight
            visible: active
            sourceComponent: CallControlButton {
                objectName: "callBarHandButton"
                toggle: true
                iconName: "front_hand"
                role: app.groupCall.handRaised ? "active" : "neutral"
                diameter: root.controlDiameter
                glyphSize: root.controlGlyph
                tooltip: app.groupCall.handRaised ? qsTr("Lower your hand")
                                                  : qsTr("Raise your hand")
                onClicked: app.groupCall.toggleHandRaised()
            }
        }

        Loader {
            active: root.richMedia && !root.tight
            visible: active
            sourceComponent: CallControlButton {
                id: reactButton
                objectName: "callBarReactButton"
                iconName: "add_reaction"
                role: "neutral"
                diameter: root.controlDiameter
                glyphSize: root.controlGlyph
                tooltip: qsTr("Send a reaction")
                onClicked: reactionPopup.opened ? reactionPopup.close()
                                                : reactionPopup.open()

                EmojiPicker {
                    id: callEmojiPicker
                    objectName: "callEmojiPicker"
                    mode: "reaction"
                    openExpanded: true
                    allowCustomEmoji: false
                    allowTextReaction: false
                    onEmojiChosen: (emoji) => app.groupCall.sendCallReaction(emoji, "")
                }

                Popup {
                    id: reactionPopup
                    objectName: "callBarReactionPopup"
                    x: (reactButton.width - width) / 2
                    y: root.dock ? -height - 8 : reactButton.height + 8
                    padding: 6
                    // Modal without dim, so handlers beneath the popup stay
                    // inactive.
                    modal: true
                    // Required for CloseOnEscape: Qt routes Escape only to a
                    // popup with active focus.
                    focus: true
                    dim: false
                    closePolicy: Popup.CloseOnEscape
                                 | Popup.CloseOnPressOutside
                    background: Rectangle {
                        radius: AppTheme.radiusMd
                        color: AppTheme.surfaceElevated
                        border.width: 1
                        border.color: AppTheme.borderSubtle
                    }

                    contentItem: Row {
                        spacing: 2
                        Repeater {
                            model: [
                                { emoji: "👍", name: "thumbsup",
                                  label: qsTr("Thumbs up") },
                                { emoji: "🎉", name: "party",
                                  label: qsTr("Party") },
                                { emoji: "👏", name: "clapping",
                                  label: qsTr("Applause") },
                                { emoji: "🐶", name: "dog",
                                  label: qsTr("Dog") },
                                { emoji: "🐱", name: "cat",
                                  label: qsTr("Cat") }
                            ]
                            delegate: AbstractButton {
                                id: reactionChoice
                                required property var modelData
                                objectName: "callReactionChoice"
                                implicitWidth: 36
                                implicitHeight: 36
                                hoverEnabled: true
                                focusPolicy: Qt.StrongFocus
                                Accessible.role: Accessible.Button
                                Accessible.name: reactionChoice.modelData.label
                                background: Rectangle {
                                    radius: AppTheme.radiusSm
                                    color: reactionChoice.pressed
                                           ? AppTheme.selectedHover
                                           : (reactionChoice.hovered
                                              || reactionChoice.activeFocus
                                              ? AppTheme.hover
                                              : "transparent")
                                    border.width: reactionChoice.activeFocus
                                                  ? 2 : 0
                                    border.color: AppTheme.focusRing
                                }
                                contentItem: Text {
                                    // Emoji text. The family is resolved in C++
                                    // (QML has no `font.families`; Qt's
                                    // fallback may pick a monochrome face).
                                    textFormat: Text.PlainText
                                    text: reactionChoice.modelData.emoji
                                    font.pixelSize: AppTheme.scaled(20)
                                    font.family:
                                        (typeof app !== "undefined" && app
                                         && app.emojiFontFamily) || ""
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                                ToolTip.visible: reactionChoice.hovered
                                ToolTip.delay: 400
                                ToolTip.text: reactionChoice.modelData.label
                                onClicked: {
                                    app.groupCall.sendCallReaction(
                                        reactionChoice.modelData.emoji,
                                        reactionChoice.modelData.name)
                                    reactionPopup.close()
                                }
                            }
                        }
                        AbstractButton {
                            objectName: "callReactionMore"
                            implicitWidth: 36
                            implicitHeight: 36
                            hoverEnabled: true
                            focusPolicy: Qt.StrongFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("More reactions")
                            ToolTip.visible: hovered
                            ToolTip.delay: 400
                            ToolTip.text: qsTr("More reactions")
                            background: Rectangle {
                                radius: AppTheme.radiusSm
                                color: parent.pressed ? AppTheme.selectedHover
                                       : (parent.hovered || parent.activeFocus
                                          ? AppTheme.hover : "transparent")
                                border.width: parent.activeFocus ? 2 : 0
                                border.color: AppTheme.focusRing
                            }
                            contentItem: Icon {
                                name: "add_reaction"
                                size: 20
                                color: AppTheme.textPrimary
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            onClicked: {
                                callEmojiPicker.openExpanded = true
                                callEmojiPicker.anchorPoint = reactButton.mapToItem(
                                    Overlay.overlay, reactButton.width / 2,
                                    root.dock ? 0 : reactButton.height)
                                reactionPopup.close()
                                callEmojiPicker.open()
                            }
                        }
                    }
                }
            }
        }

        Loader {
            active: root.richMedia && !root.tight
            visible: active
            sourceComponent: CallControlButton {
                objectName: "callBarParticipantsButton"
                iconName: "group"
                role: "neutral"
                diameter: root.controlDiameter
                glyphSize: root.controlGlyph
                tooltip: app.groupCall.participantCount > 0
                         ? qsTr("Show who's in the call (%1)")
                           .arg(app.groupCall.participantCount)
                         : qsTr("Show who's in the call")
                onClicked: root.participantsRequested()
            }
        }

        Loader {
            active: root.live && !root.tight && !root.otherRoomBar
            visible: active
            sourceComponent: CallControlButton {
                objectName: "callBarPipButton"
                iconName: "close_fullscreen"
                role: "neutral"
                diameter: root.controlDiameter
                glyphSize: root.controlGlyph
                tooltip: qsTr("Pop the call out into a floating window")
                onClicked: {
                    if (app.groupCall && app.groupCall.stageState)
                        app.groupCall.stageState.setPictureInPicture(true)
                }
            }
        }

        CallControlButton {
            objectName: "callBarReturnButton"
            visible: root.otherRoomBar
            iconName: "open_in_full"
            diameter: root.controlDiameter
            glyphSize: root.controlGlyph
            tooltip: qsTr("Return to call")
            onClicked: {
                if (!root.otherRoomLive)
                    return;
                var roomId = app.calls.activeRoomId;
                if (roomId !== "" && roomId !== app.currentRoomId)
                    app.openRoom(roomId);
            }
        }

        Rectangle {
            visible: !root.otherRoomBar
            Layout.preferredWidth: 1
            Layout.preferredHeight: 22
            Layout.alignment: Qt.AlignVCenter
            Layout.leftMargin: 2
            Layout.rightMargin: 2
            color: AppTheme.stormBorder
        }

        CallControlButton {
            objectName: "callBarHangUpButton"
            iconName: "call_end"
            role: "danger"
            diameter: root.controlDiameter
            implicitWidth: root.dock ? (root.compact ? 46 : 70) : 58
            glyphSize: root.controlGlyph
            tooltip: root.otherOwnDeviceInCall ? qsTr("Leave here")
                                               : qsTr("Leave call")
            onClicked: {
                if (root.groupLive)
                    app.groupCall.leave()
                else
                    app.calls.hangup()
            }
        }
    }
}
