import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Label {
    // 1 page title, 2 section, 3 group inside a section.
    property int level: 2

    Layout.fillWidth: true
    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
    textFormat: Text.PlainText
    wrapMode: Text.WordWrap
    color: level === 3 ? AppTheme.stormText : AppTheme.settingsHeading
    font.family: AppTheme.menuFont
    font.pixelSize: level === 1 ? AppTheme.settingsTitleSize
                  : level === 2 ? AppTheme.settingsHeadingSize
                                : AppTheme.settingsOptionSize
    font.weight: AppTheme.weightStrong
    Accessible.role: Accessible.Heading
    Accessible.name: text
}
