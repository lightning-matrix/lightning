import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// One section of a settings page. It draws no box: its top edge is the line
// that separates it from the section above, and it hides with the section.
// The page column adds settingsRowGap above the line.
Pane {
    id: card

    property bool separated: true
    property bool danger: false

    readonly property int _line: danger ? 2 : 1
    readonly property int _above: AppTheme.settingsSectionGap - AppTheme.settingsRowGap
                                  + (danger ? 6 : 0)
    readonly property int _below: AppTheme.settingsSectionGap + (danger ? 6 : 0)

    Layout.fillWidth: true
    padding: 0
    topPadding: separated ? _above + _line + _below : 0

    background: Rectangle {
        objectName: "settingsCardSurface"
        visible: card.separated
        y: card._above
        height: card._line
        color: AppTheme.settingsDivider
    }
}
