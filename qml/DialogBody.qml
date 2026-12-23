import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A dialog's contentItem: as tall as its content, scrolling when the window
// is not. The scroll bar stands in the dialog's padding.
Flickable {
    id: root

    default property alias content: column.data
    property alias spacing: column.spacing
    readonly property bool overflowing: contentHeight > height + 0.5

    implicitHeight: column.implicitHeight
    contentWidth: width
    contentHeight: column.implicitHeight
    clip: overflowing
    interactive: overflowing
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: AppScrollBar {
        parent: root.parent
        x: root.LayoutMirroring.enabled ? root.x - width - 1 : root.x + root.width + 1
        y: root.y
        height: root.height
        policy: root.overflowing ? ScrollBar.AlwaysOn : ScrollBar.AsNeeded
    }
    SmoothWheelArea { enabled: root.overflowing }

    function ensureVisible(item) {
        for (var p = item; p && p !== column; p = p.parent) {}
        if (!p || !root.overflowing)
            return
        var top = item.mapToItem(column, 0, 0).y
        var bottom = top + item.height
        var y = root.contentY
        if (top < y)
            y = top
        else if (bottom > y + root.height)
            y = bottom - root.height
        root.contentY = Math.max(0, Math.min(y, root.contentHeight - root.height))
    }
    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() {
            root.ensureVisible(root.Window.window.activeFocusItem)
        }
    }

    ColumnLayout {
        id: column
        width: root.width
        spacing: AppTheme.spacing12
    }
}
