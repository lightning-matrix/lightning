import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    property string roomId: ""

    // Every binding that calls into RtcController must read `refreshTick`: a
    // C++ function call is not a tracked dependency, and without it `visible`
    // would never become true.
    readonly property int participantCount: {
        var _ = root.refreshTick;
        return roomId.length > 0 ? app.rtc.participantCount(roomId) : 0;
    }
    readonly property bool hasCall: participantCount > 0
    readonly property bool endedSession: {
        var _ = root.refreshTick;
        return roomId.length > 0 && app.rtc
                && typeof app.rtc.hasEndedSession === "function"
                && app.rtc.hasEndedSession(roomId);
    }
    readonly property bool ownUserPresent: {
        var _ = root.refreshTick;
        return roomId.length > 0 && app.rtc.ownUserInSession(roomId);
    }
    readonly property bool ownDeviceElsewhere: {
        var _ = root.refreshTick;
        return roomId.length > 0
                && app.rtc.ownOtherDeviceCandidates(roomId).length > 0;
    }
    readonly property string capability: {
        var _ = root.refreshTick;
        if (roomId.length === 0 || !app.rtc
                || typeof app.rtc.capabilityReason !== "function")
            return "unsupported";
        return app.rtc.capabilityReason(roomId);
    }
    readonly property string blockReason: {
        var _ = root.refreshTick;
        return roomId.length > 0 ? app.rtc.joinBlockReason(roomId) : "unsupported";
    }

    readonly property string blockText: {
        switch (root.capability) {
        case "legacy_available":
            return "";
        case "stable_available":
            return qsTr("Stable MatrixRTC call");
        case "unresolved_trust":
            return qsTr("Joining is paused until the identities here are verified");
        case "unsupported":
            return qsTr("This build can't join Matrix calls");
        case "undiscovered":
            return qsTr("Checking whether calling is available…");
        case "no_transport":
            return qsTr("No MatrixRTC service on this homeserver");
        case "discovery_failed":
            return qsTr("Couldn't reach this homeserver's call service, "
                        + "so calling isn't available");
        case "closed_slot":
        case "session_closed":
            return qsTr("This call has ended");
        case "no_media_transport":
            return qsTr("Joining calls isn't supported yet in this build");
        case "no_permission":
            return qsTr("You can't start or join calls in this room");
        case "network_route":
            return qsTr("Calls aren't available while this account uses a proxy");
        case "media_encryption_unavailable":
            return qsTr("This room is encrypted, and encrypted calls "
                        + "aren't available in this build");
        default:
            return qsTr("Joining isn't available");
        }
    }

    readonly property var faces: {
        var _ = root.refreshTick;
        return roomId.length > 0 ? app.rtc.participantFaces(roomId, 4) : [];
    }

    readonly property bool locallyInCall: app.groupCall.active && app.groupCall.roomId === root.roomId

    readonly property var moveCandidates: {
        var _ = root.refreshTick;
        if (roomId.length === 0)
            return [];
        var all = app.rtc.ownOtherDeviceCandidates(roomId);
        var out = [];
        for (var i = 0; i < all.length; ++i) {
            if (all[i].trusted === true)
                out.push(all[i]);
        }
        return out;
    }
    readonly property var handoffCandidate: root.moveCandidates.length > 0
                                             ? root.moveCandidates[0] : null
    readonly property string handoffCandidateLabel: {
        if (!root.handoffCandidate)
            return "";
        return root.handoffCandidate.displayName.length > 0
            ? root.handoffCandidate.displayName
            : root.handoffCandidate.deviceId;
    }
    property bool moveChooserOpen: false
    property bool moveMicrophone: true
    property bool moveCamera: false
    readonly property string handoffState: app.groupCall.handoffState
    readonly property string handoffReason: app.groupCall.handoffReason
    readonly property string handoffRoom: app.groupCall.handoffRoom
    readonly property bool handoffJoinAnywayAvailable: app.groupCall.handoffJoinAnywayAvailable
    readonly property string handoffFailureText: {
        switch (root.handoffReason) {
        case "untrusted":
        case "trust_changed":
            return qsTr("That device is not verified for moving calls, so the call stayed where it is.");
        case "busy":
            return qsTr("Another device is already moving this call.");
        case "already_moved":
            return qsTr("This call has already moved to another device.");
        case "cancelled":
            return qsTr("Move cancelled. Nothing is transmitting from this device.");
        case "join_failed":
            return qsTr("This device could not join the call to take it over.");
        case "publish_failed":
            return qsTr("This device could not start publishing, so the move did not happen.");
        case "quiescence_timeout":
        case "activation_timeout":
        case "expired":
            return qsTr("The other device did not answer in time, so the move did not happen.");
        case "invalid":
        case "rejected":
            return qsTr("The other device refused the move.");
        default:
            return qsTr("The move did not happen.");
        }
    }

    objectName: "roomCallBanner"
    visible: (hasCall || endedSession) && !locallyInCall
    implicitHeight: visible ? content.implicitHeight + AppTheme.spacing12 * 2 : 0
    height: implicitHeight
    color: AppTheme.callBanner
    radius: AppTheme.radiusMd
    border.width: 1
    border.color: AppTheme.accentBorder

    Connections {
        target: app.rtc
        function onSessionChanged(changedRoomId) {
            if (changedRoomId === root.roomId) {
                root.refresh();
            }
        }
        function onAvailabilityChanged() {
            root.refresh();
        }
    }

    property int refreshTick: 0
    function refresh() {
        refreshTick = refreshTick + 1;
    }

    onRoomIdChanged: {
        if (roomId.length > 0)
            app.rtc.refresh(roomId);
    }

    ColumnLayout {
        id: content
        anchors.fill: parent
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing8

    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing12

        Icon {
            name: "call"
            size: 18
            color: AppTheme.accent
            Layout.alignment: Qt.AlignVCenter
        }

        RowLayout {
            spacing: -8
            Layout.alignment: Qt.AlignVCenter
            visible: root.width >= 420
            Repeater {
                model: root.faces
                delegate: Item {
                    required property var modelData
                    implicitWidth: 26
                    implicitHeight: 26
                    Rectangle {
                        anchors.fill: parent
                        radius: width / 2
                        color: AppTheme.accentSoft
                    }
                    Avatar {
                        anchors.centerIn: parent
                        size: 22
                        mxc: parent.modelData ? parent.modelData.avatarMxc : ""
                        name: parent.modelData
                              ? (ShownNames.shown(parent.modelData.userId,
                                                  parent.modelData.displayName)
                                 || parent.modelData.userId) : ""
                        colorKey: parent.modelData ? parent.modelData.userId : ""
                    }
                }
            }
        }

        Loader {
            Layout.fillWidth: true
            Layout.preferredWidth: 1
            Layout.minimumWidth: 0
            active: root.participantCount > 0
            visible: active
            sourceComponent: Text {
                objectName: "roomCallBannerTitle"
                text: {
                    var _ = root.refreshTick;
                    var n = root.participantCount;
                    if (n <= 0)
                        return "";
                    if (root.ownDeviceElsewhere)
                        return qsTr("You're in this call on another device");
                    if (root.ownUserPresent && n === 1)
                        return qsTr("You are in a call");
                    return n === 1 ? qsTr("1 person in call") : qsTr("%1 people in call").arg(n);
                }
                color: AppTheme.callBannerText
                font.pixelSize: AppTheme.scaled(13)
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
        }

        // The block reason is inline, not a tooltip: a disabled button receives
        // no hover events.
        Text {
            objectName: "roomCallBlockText"
            Layout.fillWidth: true
            Layout.preferredWidth: Math.min(implicitWidth, 220)
            Layout.maximumWidth: 220
            Layout.minimumWidth: 0
            visible: text.length > 0
            text: root.blockText
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.scaled(12)
            wrapMode: Text.WordWrap
            maximumLineCount: 2
            elide: Text.ElideRight
            ToolTip.visible: hoverHandler.hovered && text.length > 0
            ToolTip.text: root.blockText
            HoverHandler {
                id: hoverHandler
            }
        }

        AppButton {
            objectName: "roomCallRetryButton"
            text: qsTr("Try again")
            size: "sm"
            Layout.minimumWidth: implicitWidth
            visible: root.capability === "discovery_failed"
                     || root.capability === "unresolved_trust"
            onClicked: {
                app.rtc.refreshFromServer(root.roomId);
                app.rtc.discover(root.roomId);
            }
        }

        AppButton {
            objectName: "roomCallSettingsButton"
            text: qsTr("Call settings")
            size: "sm"
            Layout.minimumWidth: implicitWidth
            visible: root.capability === "unsupported"
                     || root.capability === "no_media_transport"
                     || root.capability === "media_encryption_unavailable"
            onClicked: {
                if (app.showSettingsSection)
                    app.showSettingsSection("sound");
            }
        }

        AppButton {
            objectName: "roomCallJoinButton"
            text: qsTr("Join")
            Layout.minimumWidth: implicitWidth
            visible: root.capability === "legacy_available"
                     || root.capability === "stable_available"
            enabled: visible
            onClicked: app.groupCall.join(root.roomId, false)
        }

        AppButton {
            objectName: "roomCallMoveButton"
            text: qsTr("Move call here")
            Layout.minimumWidth: implicitWidth
            visible: (root.capability === "legacy_available"
                      || root.capability === "stable_available")
                     && root.handoffCandidate !== null
                     && !root.moveChooserOpen
                     && !(root.handoffState === "failed"
                          && root.handoffRoom === root.roomId
                          && root.roomId.length > 0)
            enabled: visible
            onClicked: root.moveChooserOpen = true
        }
    }

    RowLayout {
        objectName: "roomCallMoveChooser"
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        visible: root.moveChooserOpen && root.handoffCandidate !== null

        Text {
            text: root.handoffCandidateLabel.length > 0
                  ? qsTr("Move this call here from %1?").arg(root.handoffCandidateLabel)
                  : qsTr("Move this call here?")
            color: AppTheme.callBannerText
            font.pixelSize: AppTheme.scaled(12)
            font.weight: Font.Medium
            elide: Text.ElideRight
            Layout.minimumWidth: 0
        }
        AppButton {
            objectName: "roomCallMoveMicrophoneButton"
            text: qsTr("Microphone")
            size: "sm"
            checkable: true
            checked: root.moveMicrophone
            onToggled: root.moveMicrophone = checked
        }
        AppButton {
            objectName: "roomCallMoveCameraButton"
            text: qsTr("Camera")
            size: "sm"
            checkable: true
            checked: root.moveCamera
            onToggled: root.moveCamera = checked
        }
        AppButton {
            objectName: "roomCallMoveConfirmButton"
            text: qsTr("Move call here")
            size: "sm"
            kind: "primary"
            enabled: visible && root.handoffCandidate !== null
            onClicked: {
                if (app.groupCall.moveCallHere(root.roomId,
                                               root.handoffCandidate.deviceId,
                                               root.moveMicrophone,
                                               root.moveCamera))
                    root.moveChooserOpen = false;
            }
        }
        AppButton {
            objectName: "roomCallMoveCancelButton"
            text: qsTr("Cancel")
            size: "sm"
            onClicked: root.moveChooserOpen = false
        }
    }

    RowLayout {
        objectName: "roomCallHandoffFailure"
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        visible: root.handoffState === "failed"
                 && root.handoffRoom === root.roomId
                 && root.roomId.length > 0

        Icon {
            name: "warning"
            size: 16
            color: AppTheme.warning
            Layout.alignment: Qt.AlignVCenter
        }
        Text {
            objectName: "roomCallHandoffFailureText"
            Layout.fillWidth: true
            text: root.handoffFailureText
                  + (root.handoffJoinAnywayAvailable
                     ? " " + qsTr("Join here anyway? The other device may still be transmitting, so this attempt would create a second participant. You would start muted with the camera off.")
                     : "")
            color: AppTheme.callBannerText
            font.pixelSize: AppTheme.scaled(12)
            wrapMode: Text.WordWrap
        }
        AppButton {
            objectName: "roomCallJoinAnywayButton"
            text: qsTr("Join here anyway")
            size: "sm"
            kind: "primary"
            Layout.minimumWidth: implicitWidth
            visible: root.handoffJoinAnywayAvailable
            enabled: visible
            onClicked: app.groupCall.joinHereAnyway()
        }
        AppButton {
            objectName: "roomCallHandoffDismissButton"
            text: qsTr("Dismiss")
            size: "sm"
            Layout.minimumWidth: implicitWidth
            onClicked: app.groupCall.dismissHandoff()
        }
        AppButton {
            objectName: "roomCallMoveRetryButton"
            text: qsTr("Try move again")
            size: "sm"
            Layout.minimumWidth: implicitWidth
            visible: root.handoffCandidate !== null
            enabled: visible
            onClicked: root.moveChooserOpen = true
        }
    }
    }
}
