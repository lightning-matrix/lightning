import QtQuick
import QtQuick.Layouts
import MatrixClient

// The line above a section heading that stands outside a SettingsCard.
Item {
    objectName: "settingsSeparator"
    Layout.fillWidth: true
    readonly property int _pad: AppTheme.settingsSectionGap - AppTheme.settingsRowGap
    implicitHeight: _pad * 2 + 1

    Rectangle {
        y: parent._pad
        width: parent.width
        height: 1
        color: AppTheme.settingsDivider
    }
}
