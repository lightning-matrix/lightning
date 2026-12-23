import QtQuick
import QtQuick.Layouts
import MatrixClient

AppComboBox {
    id: root

    storm: true
    Layout.fillWidth: true
    Layout.maximumWidth: AppTheme.settingsFieldMaxWidth
    implicitHeight: AppTheme.settingsButtonHeight

    background: Rectangle {
        radius: AppTheme.radiusMd
        color: root.enabled ? AppTheme.settingsPage : AppTheme.stormInset
        border.width: 1
        border.color: !root.enabled ? AppTheme.stormBorderStrong
                    : root.popup.visible ? AppTheme.bolt
                    : root.hovered ? AppTheme.stormText
                                   : AppTheme.settingsControlEdge

        SettingsFocusRing {
            visible: root.visualFocus
            cornerRadius: parent.radius
        }
    }
}
