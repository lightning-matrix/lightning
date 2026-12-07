import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root

    objectName: "callPreflightPanel"
    // The room whose call lane is being checked. A check never joins it.
    property string roomId: ""

    title: qsTr("Check your call setup")
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : implicitHeight)
    standardButtons: Dialog.Close

    readonly property var formats: {
        var _ = app.callGateRevision
        return root.roomId.length > 0 && app.callFormats
               ? app.callFormats(root.roomId) : ({})
    }
    readonly property string lane: root.formats.lane || ""
    readonly property string block: {
        var _ = app.callGateRevision
        return app.rtc ? app.rtc.joinBlockReason(root.roomId) : "unsupported"
    }
    readonly property string laneName: root.lane === "matrixrtc"
                                        ? qsTr("MatrixRTC")
                                        : (root.lane === "legacy"
                                           ? qsTr("Direct")
                                           : qsTr("not available here"))

    readonly property string statusText: {
        switch (root.block) {
        case "":
            return root.formats.video === true
                    ? qsTr("Ready for a %1 call with video.").arg(root.laneName)
                    : qsTr("Ready for a %1 voice call.").arg(root.laneName)
        case "undiscovered":
            return qsTr("Checking whether this room can take a call…")
        case "no_transport":
            return qsTr("This homeserver has no MatrixRTC call service.")
        case "discovery_failed":
            return qsTr("The homeserver's call service did not answer. Check "
                        + "your connection and try again.")
        case "no_permission":
            return qsTr("You can't start calls in this room.")
        case "media_encryption_unavailable":
            return qsTr("Encrypted calls aren't available in this build.")
        case "no_media_transport":
            return qsTr("This build can't carry call media.")
        case "network_route":
            return qsTr("Calls aren't available while this account uses a "
                        + "proxy.")
        case "session_closed":
            return qsTr("The call session in this room has ended.")
        case "unsupported":
            return qsTr("Calling isn't available in this account.")
        default:
            return qsTr("Calling isn't available here.")
        }
    }

    function checkConnection() {
        if (root.roomId.length === 0 || !app.rtc)
            return
        app.rtc.refreshFromServer(root.roomId)
        app.rtc.discover(root.roomId)
    }

    onOpened: root.checkConnection()
    onClosed: app.audioTester.stop()
    Component.onDestruction: {
        if (typeof app !== "undefined" && app && app.audioTester)
            app.audioTester.stop()
    }

    contentItem: ScrollView {
        id: scroller
        objectName: "callPreflightScroller"
        contentWidth: availableWidth
        implicitHeight: Math.min(body.implicitHeight, 520)
        clip: true
        ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

        ColumnLayout {
            id: body
            width: scroller.availableWidth
            spacing: AppTheme.spacing16

            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("Test your microphone, speakers and camera here. "
                           + "Nothing is sent to the room until you join a "
                           + "call, and closing this panel turns the tests "
                           + "off.")
            }

            ColumnLayout {
                objectName: "callPreflightConnection"
                Layout.fillWidth: true
                spacing: 6

                Label {
                    text: qsTr("Connection")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightMedium
                }
                Label {
                    objectName: "callPreflightStatus"
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: root.block.length === 0 ? AppTheme.stormText
                                                   : AppTheme.warning
                    font.pixelSize: AppTheme.textBody
                    text: root.statusText
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8

                    AppButton {
                        objectName: "callPreflightCheckConnection"
                        storm: true
                        kind: "secondary"
                        text: qsTr("Check connection")
                        onClicked: root.checkConnection()
                    }
                    Item {
                        Layout.fillWidth: true
                    }
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    text: qsTr("The check only asks the homeserver whether "
                               + "this room can take a call.")
                }
            }

            CallDeviceSettings {
                objectName: "callPreflightDevices"
                Layout.fillWidth: true
                activated: root.opened
                settingsOnly: false
            }
        }
    }
}
