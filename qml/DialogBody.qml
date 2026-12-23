import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A dialog's body: as tall as its content, scrolling when the window is not.
Flickable {
    id: root

    default property alias content: column.data
    property alias spacing: column.spacing
    readonly property bool overflowing: contentHeight > height + 0.5

    implicitHeight: column.implicitHeight
    contentWidth: width
    contentHeight: column.implicitHeight
    clip: overflowing
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: AppScrollBar {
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
        // Room for the scroll bar is always kept: making it only when the body
        // overflows changes the wrapping, and with it whether it overflows.
        x: root.LayoutMirroring.enabled ? root.width - width : 0
        width: Math.max(0, root.width - AppTheme.spacing12)
        spacing: AppTheme.spacing12
    }
}
