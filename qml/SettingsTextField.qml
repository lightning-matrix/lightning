import QtQuick
import QtQuick.Layouts
import MatrixClient

AppTextField {
    id: root

    property bool invalid: false
    property real cornerRadius: AppTheme.radiusMd

    storm: true
    Layout.fillWidth: true
    Layout.maximumWidth: 480
    implicitHeight: AppTheme.settingsFieldHeight

    background: Rectangle {
        radius: root.cornerRadius
        color: root.enabled ? AppTheme.settingsPage : AppTheme.stormInset
        border.width: root.activeFocus ? AppTheme.focusRingWidth : 1
        border.color: root.invalid ? AppTheme.stormDanger
                    : root.activeFocus ? AppTheme.switchOnEdge
                    : !root.enabled ? AppTheme.stormBorderStrong
                    : root.hovered ? AppTheme.stormText
                                   : AppTheme.settingsControlEdge
    }
}
