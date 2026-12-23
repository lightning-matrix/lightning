import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Slider {
    id: control

    property string fillName: ""
    readonly property real _thumb: AppTheme.scaled(20)

    Layout.fillWidth: true
    Layout.maximumWidth: 480
    // The background and handle have no implicit height of their own: without
    // this the slider is zero pixels tall and cannot be pressed.
    implicitHeight: Math.max(24, _thumb + 4)
    implicitWidth: 200
    padding: 0
    snapMode: Slider.SnapAlways
    hoverEnabled: true

    background: Rectangle {
        x: control.leftPadding
        y: control.topPadding + (control.availableHeight - height) / 2
        width: control.availableWidth
        height: 4
        radius: 2
        color: AppTheme.stormInset
        border.width: 1
        border.color: AppTheme.settingsDivider

        Rectangle {
            objectName: control.fillName
            x: control.mirrored ? parent.width - width : 0
            width: (control.mirrored ? 1 - control.visualPosition
                                     : control.visualPosition) * parent.width
            height: parent.height
            radius: 2
            color: control.enabled ? AppTheme.bolt : AppTheme.stormBorderStrong
        }
    }

    handle: Rectangle {
        x: control.leftPadding
           + control.visualPosition * (control.availableWidth - width)
        y: control.topPadding + (control.availableHeight - height) / 2
        width: control._thumb
        height: width
        radius: width / 2
        color: control.pressed ? AppTheme.stormSelection : AppTheme.settingsPage
        border.width: 1
        border.color: !control.enabled ? AppTheme.stormBorderStrong
                    : control.hovered || control.pressed ? AppTheme.stormText
                                                         : AppTheme.settingsControlEdge

        SettingsFocusRing {
            visible: control.visualFocus
            cornerRadius: parent.radius
        }
    }
}
