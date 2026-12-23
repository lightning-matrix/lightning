import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Item {
    id: root

    property Item anchorItem: null
    property bool opened: false
    property real popoverWidth: 340
    property bool alignRight: false
    property string accessibleTitle: ""
    property Item initialFocus: null
    // False for content that scrolls itself and fills the height it is given.
    property bool scrollBody: true
    default property alias content: body.data

    signal dismissRequested()

    visible: root.opened
    z: 40

    function reposition() {
        if (!root.anchorItem || root.width <= 0)
            return
        var p = root.anchorItem.mapToItem(root, 0, root.anchorItem.height + 6)
        var x = root.alignRight ? p.x + root.anchorItem.width - panel.width : p.x
        panel.x = Math.max(8, Math.min(x, root.width - panel.width - 8))
        panel.y = p.y
    }
    function focusInside() {
        const w = root.Window.window
        for (let i = w ? w.activeFocusItem : null; i; i = i.parent) {
            if (i === root)
                return true
        }
        return false
    }
    onOpenedChanged: {
        if (!root.opened) {
            // Hiding an item does not release its active focus: the closed
            // panel's Name field kept every keystroke and typing renamed the
            // theme. Hand focus back to the control the panel hung from.
            if (root.focusInside()) {
                const w = root.Window.window
                if (root.anchorItem && root.anchorItem.visible)
                    root.anchorItem.forceActiveFocus(Qt.OtherFocusReason)
                else if (w && w.activeFocusItem)
                    w.activeFocusItem.focus = false
            }
        } else {
            root.reposition()
            Qt.callLater(function () {
                if (root.opened && root.initialFocus)
                    root.initialFocus.forceActiveFocus()
            })
        }
    }
    onWidthChanged: if (root.opened) root.reposition()
    onHeightChanged: if (root.opened) root.reposition()

    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.AllButtons
        onClicked: root.dismissRequested()
        onWheel: (wheel) => wheel.accepted = true
    }

    Rectangle {
        id: panel
        objectName: "themePopoverPanel"
        readonly property int pad: AppTheme.spacing12
        width: Math.min(root.popoverWidth, Math.max(0, root.width - 16))
        height: Math.min(body.implicitHeight + panel.pad * 2,
                         Math.max(0, root.height - panel.y - 12))
        radius: AppTheme.radiusLg
        color: AppTheme.editorPanel
        border.width: 1
        border.color: AppTheme.editorBorderStrong
        Accessible.role: Accessible.Pane
        Accessible.name: root.accessibleTitle

        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            onWheel: (wheel) => wheel.accepted = true
        }

        Flickable {
            id: bodyScroll
            objectName: "themePopoverScroll"
            // The rings around focused controls are drawn outside them.
            readonly property int slack: 4
            readonly property bool overflows:
                root.scrollBody && contentHeight > height + 1
            anchors.fill: parent
            anchors.margins: panel.pad - slack
            contentWidth: width
            contentHeight: root.scrollBody ? body.implicitHeight + slack * 2 : height
            interactive: overflows
            clip: overflows
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ThemeEditorScrollBar { visible: bodyScroll.overflows }

            function reveal(item) {
                let inside = false
                for (let i = item; i && !inside; i = i.parent)
                    inside = i === body
                if (!inside || !bodyScroll.overflows)
                    return
                const top = item.mapToItem(bodyScroll.contentItem, 0, 0).y - slack
                const bottom = top + item.height + slack * 2
                if (top < contentY)
                    contentY = Math.max(0, top)
                else if (bottom > contentY + height)
                    contentY = Math.min(contentHeight - height, bottom - height)
            }
            Connections {
                target: root.opened ? root.Window.window : null
                function onActiveFocusItemChanged() {
                    bodyScroll.reveal(root.Window.window.activeFocusItem)
                }
            }

            ColumnLayout {
                id: body
                x: bodyScroll.slack
                y: bodyScroll.slack
                width: bodyScroll.width - bodyScroll.slack * 2
                       - (bodyScroll.overflows ? AppTheme.scrollbarWidth : 0)
                height: root.scrollBody ? implicitHeight
                                        : bodyScroll.height - bodyScroll.slack * 2
                spacing: AppTheme.spacing8
            }
        }
    }
}
