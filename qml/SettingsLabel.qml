import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// The name of the control below it.
Label {
    Layout.fillWidth: true
    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
    textFormat: Text.PlainText
    wrapMode: Text.WordWrap
    color: enabled ? AppTheme.stormText : AppTheme.stormTextMuted
    font.pixelSize: AppTheme.settingsOptionSize
    font.weight: AppTheme.weightMedium
}
