import QtQuick
import MatrixClient

// The background of a text area, as AppTextField draws its own.
Rectangle {
    required property Item control

    radius: AppTheme.radiusMd
    color: control.enabled ? AppTheme.settingsPage : AppTheme.stormInset
    border.width: control.activeFocus ? AppTheme.focusRingWidth : 1
    border.color: control.activeFocus ? AppTheme.switchOnEdge
                : !control.enabled ? AppTheme.stormBorderStrong
                                   : AppTheme.settingsControlEdge
}
