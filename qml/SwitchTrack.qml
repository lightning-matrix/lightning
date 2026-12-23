import QtQuick
import MatrixClient

// The drawing shared by AppSwitch and SettingsSwitch; it takes no input.
Item {
    id: root

    property bool checked: false
    property bool hot: false
    property bool pressed: false
    property bool focusRing: false
    property bool mirrored: false

    readonly property bool _thumbAtEnd: root.checked !== root.mirrored
    readonly property real _inset: Math.max(3, Math.round(root.height / 6))
    readonly property real _thumb: root.height - 2 * root._inset
    readonly property real _stroke: Math.max(2, Math.round(root.height / 12))
    readonly property real _markHeight: 2 * Math.round(root.height / 5)
    // Centre of the part of the track the thumb leaves free.
    readonly property real _markCentre: {
        var free = root.width - root._thumb - root._inset
        var fromEdge = (free + root._stroke / 2) / 2
        return root._thumbAtEnd ? fromEdge : root.width - fromEdge
    }
    readonly property color _offInk: root.hot ? AppTheme.stormText
                                              : AppTheme.settingsControlEdge

    objectName: "switchTrack"
    implicitWidth: AppTheme.scaled(40)
    implicitHeight: AppTheme.scaled(24)

    Rectangle {
        objectName: "switchPill"
        anchors.fill: parent
        radius: height / 2
        opacity: root.enabled ? 1.0 : 0.45
        color: root.checked ? (root.hot ? AppTheme.accentHover : AppTheme.bolt)
                            : Qt.alpha(AppTheme.bolt, 0)
        border.width: root._stroke
        border.color: root.checked ? AppTheme.switchOnEdge : root._offInk
        Behavior on color {
            enabled: !AppTheme.reducedMotion
            ColorAnimation { duration: 120 }
        }

        Rectangle {
            objectName: "switchMarkOn"
            visible: root.checked
            width: root._stroke
            height: root._markHeight
            radius: width / 2
            x: Math.round(root._markCentre - width / 2)
            y: Math.round((root.height - height) / 2)
            color: AppTheme.switchOnInk
        }
        Rectangle {
            objectName: "switchMarkOff"
            visible: !root.checked
            width: root._markHeight
            height: root._markHeight
            radius: width / 2
            x: Math.round(root._markCentre - width / 2)
            y: Math.round((root.height - height) / 2)
            color: "transparent"
            border.width: root._stroke
            border.color: root._offInk
        }
        Rectangle {
            objectName: "switchThumb"
            width: root._thumb
            height: root._thumb
            radius: width / 2
            x: root._thumbAtEnd ? root.width - width - root._inset : root._inset
            y: root._inset
            color: root.checked ? AppTheme.switchOnInk : root._offInk
            scale: root.pressed && root.enabled ? 1.12 : 1.0
            Behavior on x {
                enabled: !AppTheme.reducedMotion
                NumberAnimation { duration: 150 }
            }
            Behavior on scale {
                enabled: !AppTheme.reducedMotion
                NumberAnimation { duration: 90 }
            }
        }
    }

    Rectangle {
        objectName: "switchFocusRing"
        anchors.fill: parent
        anchors.margins: -4
        radius: height / 2
        color: "transparent"
        border.width: 2
        border.color: AppTheme.switchOnEdge
        visible: root.focusRing
    }
}
