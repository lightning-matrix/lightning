import QtQuick
import MatrixClient

Item {
    id: root

    // Owner-driven state; the control only requests a change via toggled().
    property bool checked: false
    signal toggled()

    readonly property bool _hot: root.enabled
                                 && (hoverHandler.hovered || tapHandler.pressed)

    implicitWidth: AppTheme.scaled(40)
    implicitHeight: AppTheme.scaled(24)
    readonly property real hitHeight: Math.max(height,
                                               AppTheme.settingsControlMinHeight)
    activeFocusOnTab: true
    property bool _mouseFocus: false
    onActiveFocusChanged: if (!activeFocus) _mouseFocus = false
    function focusFromPointer() {
        root._mouseFocus = true
        root.forceActiveFocus(Qt.MouseFocusReason)
    }

    Accessible.role: Accessible.CheckBox
    Accessible.checkable: true
    Accessible.checked: root.checked
    Accessible.onToggleAction: if (root.enabled) root.toggled()

    Keys.onSpacePressed: (event) => {
        root._mouseFocus = false
        if (root.enabled) {
            root.toggled()
            event.accepted = true
        }
    }
    Keys.onReturnPressed: (event) => {
        root._mouseFocus = false
        if (root.enabled) {
            root.toggled()
            event.accepted = true
        }
    }
    Keys.onEnterPressed: (event) => {
        root._mouseFocus = false
        if (root.enabled) {
            root.toggled()
            event.accepted = true
        }
    }

    TapHandler {
        id: tapHandler
        enabled: root.enabled
        margin: (root.hitHeight - root.height) / 2
        onTapped: {
            root._mouseFocus = true
            root.forceActiveFocus(Qt.MouseFocusReason)
            root.toggled()
        }
    }
    HoverHandler {
        id: hoverHandler
        enabled: root.enabled
        margin: (root.hitHeight - root.height) / 2
        cursorShape: Qt.PointingHandCursor
    }

    SwitchTrack {
        anchors.fill: parent
        checked: root.checked
        hot: root._hot
        pressed: tapHandler.pressed
        focusRing: root.activeFocus && root.enabled && !root._mouseFocus
        mirrored: root.LayoutMirroring.enabled
    }
}
