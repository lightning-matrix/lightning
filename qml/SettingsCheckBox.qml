import QtQuick
import QtQuick.Controls
import MatrixClient

// A Settings tick box: label at the app's reading size and a row at least a
// comfortable pointer target tall. For an on/off option use SettingsSwitch.
CheckBox {
    id: control

    // False for a box that only mirrors its clickable row.
    property bool dimmed: !enabled

    palette.windowText: AppTheme.stormText
    palette.mid: AppTheme.settingsControlEdge
    font.pixelSize: AppTheme.settingsOptionSize
    font.weight: AppTheme.weightMedium
    spacing: AppTheme.spacing12
    padding: 0
    verticalPadding: AppTheme.spacing4
    // 28 is the stock indicator's height: the drawn box is smaller, the target is not.
    implicitHeight: Math.max(implicitContentHeight + topPadding + bottomPadding,
                             28 + topPadding + bottomPadding,
                             implicitIndicatorHeight + topPadding + bottomPadding,
                             AppTheme.settingsControlMinHeight)
    implicitWidth: Math.max(implicitContentWidth + leftPadding + rightPadding,
                            28 + leftPadding + rightPadding)

    indicator: Rectangle {
        readonly property bool filled: control.checkState !== Qt.Unchecked
        readonly property bool hot: control.enabled && (control.hovered || control.down)

        objectName: "tickBox"
        implicitWidth: AppTheme.scaled(20)
        implicitHeight: AppTheme.scaled(20)
        x: !control.text ? control.leftPadding + (control.availableWidth - width) / 2
           : control.mirrored ? control.width - width - control.rightPadding
                              : control.leftPadding
        y: control.topPadding + (control.availableHeight - height) / 2
        radius: AppTheme.radiusSm
        opacity: control.dimmed ? (filled ? 0.45 : 0.6) : 1.0
        color: filled ? (hot ? AppTheme.accentHover : AppTheme.bolt)
                      : Qt.alpha(AppTheme.bolt, hot ? 0.12 : 0)
        border.width: 1
        border.color: filled || hot ? AppTheme.switchOnEdge : control.palette.mid

        Icon {
            objectName: "tickMark"
            anchors.centerIn: parent
            visible: control.checkState === Qt.Checked
            name: "check"
            size: parent.height - 2
            color: AppTheme.switchOnInk
        }
        Rectangle {
            anchors.centerIn: parent
            visible: control.checkState === Qt.PartiallyChecked
            width: Math.round(parent.width / 2)
            height: 2
            radius: 1
            color: AppTheme.switchOnInk
        }
        Rectangle {
            objectName: "tickFocusRing"
            anchors.fill: parent
            anchors.margins: -(AppTheme.focusRingWidth + 1)
            radius: parent.radius + AppTheme.focusRingWidth + 1
            color: "transparent"
            border.width: AppTheme.focusRingWidth
            border.color: AppTheme.switchOnEdge
            visible: control.visualFocus
        }
    }
}
