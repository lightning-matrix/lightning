import QtQuick
import QtQuick.Controls
import MatrixClient

// The quick switcher's shortcut as a button, for people who don't know the key.
AbstractButton {
    id: root

    readonly property string keys: {
        app.shortcuts.bindingRevision
        return app.shortcuts.displayText(
            app.shortcuts.sequenceFor("nav.quickSwitcher"))
    }
    property bool compact: false

    padding: 0
    implicitWidth: compact || keys === "" ? AppTheme.scaled(24)
                                          : keycap.implicitWidth
    implicitHeight: Math.max(AppTheme.scaled(24), keycap.implicitHeight)
    Accessible.name: qsTr("Quick search")
    ToolTip.text: keys === "" ? qsTr("Quick search")
                              : qsTr("Quick search (%1)").arg(keys)
    ToolTip.visible: hovered || visualFocus
    ToolTip.delay: 500
    onClicked: app.requestQuickSwitcher()
    HoverHandler { cursorShape: Qt.PointingHandCursor }

    background: Rectangle {
        radius: AppTheme.radiusSm
        color: root.hovered ? AppTheme.hover : "transparent"
        border.width: root.visualFocus ? 1 : 0
        border.color: AppTheme.focusRing
    }
    contentItem: Item {
        MenuKeycap {
            id: keycap
            anchors.centerIn: parent
            visible: !root.compact && root.keys !== ""
            keys: root.keys
            storm: false
        }
        Icon {
            anchors.centerIn: parent
            visible: !keycap.visible
            name: "bolt"
            size: 16
            color: AppTheme.textMuted
        }
    }
}
