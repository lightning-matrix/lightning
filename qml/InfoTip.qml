import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A settings explanation behind an "i" button. `text` is the explanation.
IconButton {
    id: tip

    property bool pinned: false
    property bool dismissed: false
    readonly property bool shown: !dismissed && text.length > 0
                                  && (pinned || hovered || visualFocus)

    iconName: "info"
    size: "sm"
    iconSize: AppTheme.settingsHintSize + 3
    storm: true
    Layout.alignment: Qt.AlignVCenter
    Accessible.name: qsTr("More information")
    Accessible.description: tip.text

    onClicked: {
        // Focus first, so that Escape reaches this button and not the screen.
        if (!activeFocus)
            forceActiveFocus(Qt.MouseFocusReason)
        if (dismissed) {
            dismissed = false
            pinned = true
        } else {
            pinned = !pinned
            dismissed = !pinned
        }
    }
    onHoveredChanged: {
        dismissed = false
        if (!hovered)
            pinned = false
    }
    onActiveFocusChanged: {
        dismissed = false
        if (!activeFocus)
            pinned = false
    }
    Keys.onShortcutOverride: (event) => {
        event.accepted = event.key === Qt.Key_Escape && bubble.visible
    }
    Keys.onEscapePressed: (event) => {
        event.accepted = bubble.visible
        tip.pinned = false
        tip.dismissed = true
    }

    PlainToolTip {
        id: bubble
        objectName: "infoTipBubble"
        visible: tip.shown
        text: tip.text
        delay: tip.pinned || tip.visualFocus ? 0 : 300
        timeout: -1
        margins: AppTheme.spacing8
        width: Math.min(implicitWidth, 340,
                        tip.Window.window
                        ? tip.Window.width - 2 * AppTheme.spacing8 : 340)
        font.pixelSize: AppTheme.settingsHintSize
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
        onClosed: {
            if (tip.shown) {
                tip.pinned = false
                tip.dismissed = true
            }
        }
    }
}
