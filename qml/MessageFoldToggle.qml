import QtQuick
import QtQuick.Controls
import MatrixClient

// Under a long message: opens it and folds it again, with the fade over the
// last lines a folded one shows.
Item {
    id: toggle
    objectName: "messageFoldToggle"

    property bool folded: true
    property bool interactive: true
    property bool rtl: false
    property color ink: AppTheme.link
    // Transparent when what lies behind the text is not one colour.
    property color fadeColor: "transparent"
    property real fadeWidth: 0
    property real fadeGap: 0
    // Asks each count only as something new happens, so folding a message
    // again stays folded.
    property bool jumpedTo: false
    property int selectionTick: 0
    property bool selecting: false
    property var hidesTarget: function() { return true }
    property var hidesSelection: function() { return false }
    signal toggled()
    signal openRequested()

    property bool jumpPending: false
    property bool selectionPending: false
    onJumpedToChanged: jumpPending = jumpedTo
    onSelectionTickChanged: selectionPending = true
    onFoldedChanged: if (!folded) jumpPending = selectionPending = false
    Component.onCompleted: jumpPending = jumpedTo
    readonly property bool openWanted: folded
        && (jumpPending || (selectionPending && !selecting))
    Timer {
        interval: 0
        running: toggle.openWanted
        onTriggered: {
            const wanted = (toggle.jumpPending && toggle.hidesTarget())
                         || (toggle.selectionPending && !toggle.selecting
                             && toggle.hidesSelection())
            toggle.jumpPending = false
            if (!toggle.selecting)
                toggle.selectionPending = false
            if (wanted)
                toggle.openRequested()
        }
    }
    function activate() {
        if (!interactive)
            return
        jumpPending = false
        selectionPending = false
        toggled()
    }

    implicitWidth: content.implicitWidth + AppTheme.spacing4 * 2
    // Not taken from the row inside, which only learns its height when polished.
    implicitHeight: AppTheme.textMeta * 2

    activeFocusOnTab: interactive
    Accessible.role: Accessible.Button
    Accessible.name: label.text
    Accessible.onPressAction: toggle.activate()
    Keys.onPressed: (event) => {
        if (event.key !== Qt.Key_Return && event.key !== Qt.Key_Enter
                && event.key !== Qt.Key_Space)
            return
        event.accepted = true
        if (!event.isAutoRepeat)
            toggle.activate()
    }

    Rectangle {
        objectName: "messageFoldFade"
        visible: toggle.folded && toggle.fadeColor.a > 0
        x: toggle.rtl ? toggle.width - width : 0
        width: toggle.fadeWidth
        height: AppTheme.textBody * 4
        anchors.bottom: parent.top
        anchors.bottomMargin: toggle.fadeGap
        gradient: Gradient {
            GradientStop { position: 0; color: Qt.alpha(toggle.fadeColor, 0) }
            GradientStop { position: 1; color: toggle.fadeColor }
        }
    }
    Row {
        id: content
        anchors.centerIn: parent
        spacing: AppTheme.spacing4
        Icon {
            anchors.verticalCenter: parent.verticalCenter
            name: toggle.folded ? "expand_more" : "expand_less"
            size: 16
            color: toggle.ink
        }
        Label {
            id: label
            objectName: "messageFoldToggleLabel"
            anchors.verticalCenter: parent.verticalCenter
            text: toggle.folded ? qsTranslate("RoomInfoPanel", "Show more")
                                : qsTranslate("RoomInfoPanel", "Show less")
            textFormat: Text.PlainText
            color: toggle.ink
            font.pixelSize: AppTheme.textMeta
            font.weight: AppTheme.weightStrong
            font.underline: hover.hovered
        }
    }
    Rectangle {
        anchors.fill: parent
        visible: toggle.activeFocus
        color: "transparent"
        radius: AppTheme.radiusSm
        border.width: 2
        border.color: AppTheme.focusRing
    }
    HoverHandler { id: hover }
    MouseArea {
        objectName: "messageFoldToggleMouse"
        anchors.fill: parent
        enabled: toggle.interactive
        cursorShape: Qt.PointingHandCursor
        onClicked: toggle.activate()
    }
}
