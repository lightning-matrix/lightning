import QtQuick
import QtQuick.Layouts
import MatrixClient

// The line above a section heading that stands outside a SettingsCard.
Item {
    objectName: "settingsSeparator"
    Layout.fillWidth: true
    implicitHeight: AppTheme.spacing16 * 2 + 1

    Rectangle {
        y: AppTheme.spacing16
        width: parent.width
        height: 1
        color: AppTheme.settingsDivider
    }
}
