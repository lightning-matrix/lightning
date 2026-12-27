import QtQuick
import QtQuick.Controls
import MatrixClient
import "ImageGroupLayout.js" as ImageGroup

// Over the last picture of a collapsed group: "+N". Under an expanded one:
// "Show less". The collapsed one leaves the mouse to the tile below it, which
// keeps that message's own menu and drag.
Rectangle {
    id: toggle
    objectName: "imageGroupToggle"
    // An item with `pictures`, `expanded` and `grid` (ImageGroup.layout()).
    property var group: null
    property bool rtl: false
    property bool interactive: true
    property bool highlighted: false
    signal toggled()
    signal menuRequested()

    readonly property bool expanded: !!group && group.expanded
    readonly property int total: group ? group.pictures.length : 0
    readonly property var cell: group && !expanded
        ? group.grid.tiles[ImageGroup.collapsedCount - 1] || null : null
    readonly property int corners: cell ? cell.corners : 0

    // Not taken from the row inside, which only learns its height when polished.
    implicitHeight: AppTheme.textMeta * 2
    x: cell ? cell.x : group && rtl ? group.grid.width - width : 0
    y: cell ? cell.y : group ? group.grid.height + ImageGroup.gap : 0
    width: cell ? cell.width : content.implicitWidth + AppTheme.spacing8 * 2
    height: cell ? cell.height : implicitHeight
    radius: expanded ? AppTheme.radiusSm : 0
    topLeftRadius: corners & 1 ? AppTheme.radiusMd : radius
    topRightRadius: corners & 2 ? AppTheme.radiusMd : radius
    bottomRightRadius: corners & 4 ? AppTheme.radiusMd : radius
    bottomLeftRadius: corners & 8 ? AppTheme.radiusMd : radius
    color: expanded ? (hover.hovered ? AppTheme.cardElevated : AppTheme.embedSurface)
                    : (hover.hovered ? "#80000000" : "#99000000")
    border.width: activeFocus || highlighted ? 2 : expanded ? 1 : 0
    border.color: activeFocus ? AppTheme.focusRing
                  : highlighted ? AppTheme.accent : AppTheme.border

    activeFocusOnTab: interactive
    Accessible.role: Accessible.Button
    Accessible.name: expanded ? qsTr("Show less") : qsTr("Show all %1").arg(total)
    Accessible.onPressAction: if (interactive) toggle.toggled()
    Keys.onPressed: (event) => {
        const activates = event.key === Qt.Key_Return
            || event.key === Qt.Key_Enter || event.key === Qt.Key_Space
        const opensMenu = event.key === Qt.Key_Menu
            || (event.key === Qt.Key_F10
                && (event.modifiers & Qt.ShiftModifier))
        if (!activates && (!opensMenu || expanded))
            return
        event.accepted = true
        if (!interactive)
            return
        if (activates)
            toggle.toggled()
        else
            toggle.menuRequested()
    }

    HoverHandler { id: hover }
    MouseArea {
        anchors.fill: parent
        visible: toggle.expanded
        enabled: visible && toggle.interactive
        cursorShape: Qt.PointingHandCursor
        onClicked: toggle.toggled()
    }
    Row {
        id: content
        anchors.centerIn: parent
        spacing: AppTheme.spacing4
        Icon {
            visible: toggle.expanded
            anchors.verticalCenter: parent.verticalCenter
            name: "expand_less"
            size: 16
            color: AppTheme.text
        }
        Label {
            objectName: "imageGroupToggleLabel"
            anchors.verticalCenter: parent.verticalCenter
            text: toggle.expanded ? qsTr("Show less")
                                  : "+" + (toggle.total - ImageGroup.collapsedCount)
            textFormat: Text.PlainText
            color: toggle.expanded ? AppTheme.text : AppTheme.scrimInk
            font.family: AppTheme.uiFont
            font.pixelSize: toggle.expanded ? AppTheme.textMeta : AppTheme.textDisplay
            font.weight: toggle.expanded ? AppTheme.weightMedium : AppTheme.weightBold
        }
    }
}
