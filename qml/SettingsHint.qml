import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Label {
    // Set for help under a switch: lines the text up with the switch's label.
    property bool underSwitch: false

    Layout.fillWidth: true
    Layout.leftMargin: underSwitch ? AppTheme.settingsSwitchIndent : 0
    Layout.topMargin: underSwitch ? -AppTheme.settingsRowGap : 0
    wrapMode: Text.WordWrap
    lineHeight: AppTheme.lineHeightCompact
    lineHeightMode: Text.ProportionalHeight
    color: AppTheme.settingsText
    font.pixelSize: AppTheme.settingsHintSize
    textFormat: Text.PlainText
}
