import QtQuick
import QtQuick.Controls.Basic
import MatrixClient

Label {
    // Set in a menu: lines the text up with the rows' own.
    property bool inMenu: false

    // A menu keeps the height of a hidden row. Not a binding: a Text's
    // implicitHeight follows its height, so that loops.
    function _fitMenu() {
        if (inMenu)
            height = visible ? undefined : 0
    }
    onVisibleChanged: _fitMenu()
    Component.onCompleted: _fitMenu()
    leftPadding: inMenu ? AppTheme.menuItemPadding + 6 : 0
    rightPadding: leftPadding
    topPadding: inMenu ? AppTheme.spacing4 : 0
    bottomPadding: topPadding
    font.family: AppTheme.menuSectionFont
    font.pixelSize: AppTheme.menuSectionSize
    font.weight: AppTheme.menuSectionWeight
    font.letterSpacing: AppTheme.menuSectionTracking
    color: AppTheme.stormTextMuted
    elide: Label.ElideRight
}
