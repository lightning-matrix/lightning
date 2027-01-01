import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    property string message: ""
    property string actionText: ""
    property string actionHint: ""
    property int duration: 6000
    property int actionDuration: 10000
    property int maxDuration: 30000
    // True while the pointer or the keyboard focus is on a button: the timer
    // does not run then (WCAG 2.2.1), up to maxDuration, and restarts after.
    readonly property bool paused: actionHover.containsMouse
                                   || actionButton.activeFocus
                                   || closeButton.hovered
                                   || closeButton.activeFocus
    readonly property bool dismissTimerRunning: hideTimer.running
    property bool shown: false
    signal actionTriggered()

    function show(text, action) {
        root.message = text
        root.actionText = action === undefined ? "" : action
        root.shown = true
        limitTimer.restart()
        if (!root.paused)
            hideTimer.restart()
    }
    onPausedChanged: {
        if (root.paused)
            hideTimer.stop()
        else if (root.shown)
            hideTimer.restart()
    }
    function dismiss() {
        root.shown = false
        hideTimer.stop()
        limitTimer.stop()
        // An invisible item keeps the focus, and would pause the next notice.
        actionButton.focus = false
        closeButton.focus = false
    }

    objectName: "themeToast"
    visible: root.shown && root.message.length > 0
    implicitWidth: Math.min(AppTheme.scaled(480), toastRow.implicitWidth + AppTheme.spacing16 * 2)
    implicitHeight: 40
    radius: height / 2
    color: AppTheme.editorPanel
    border.width: 1
    border.color: AppTheme.editorBorderStrong
    Accessible.role: Accessible.AlertMessage
    Accessible.name: root.message

    Timer {
        id: hideTimer
        interval: root.actionText.length > 0
                  ? Math.max(root.duration, root.actionDuration)
                  : root.duration
        onTriggered: root.dismiss()
    }
    Timer {
        id: limitTimer
        interval: root.maxDuration
        onTriggered: root.dismiss()
    }

    RowLayout {
        id: toastRow
        anchors.fill: parent
        anchors.leftMargin: AppTheme.spacing16
        anchors.rightMargin: AppTheme.spacing8
        spacing: AppTheme.spacing12

        Label {
            objectName: "themeToastText"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            textFormat: Text.PlainText
            text: root.message
            color: AppTheme.editorText
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
            elide: Label.ElideRight
        }
        Rectangle {
            id: actionButton
            objectName: "themeToastAction"
            visible: root.actionText.length > 0
            implicitWidth: actionLabel.implicitWidth + AppTheme.spacing12 * 2
            implicitHeight: AppTheme.settingsButtonHeightSm
            radius: height / 2
            color: actionHover.containsMouse ? AppTheme.editorSelection
                                             : "transparent"
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.name: root.actionHint.length > 0 ? root.actionHint
                                                         : root.actionText
            Keys.onPressed: (e) => {
                if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter
                        || e.key === Qt.Key_Space) {
                    root.dismiss()
                    root.actionTriggered()
                    e.accepted = true
                }
            }
            Rectangle {
                anchors.fill: parent
                visible: actionButton.activeFocus
                radius: height / 2
                color: "transparent"
                border.width: 2
                border.color: AppTheme.editorAccent
            }
            Label {
                id: actionLabel
                anchors.centerIn: parent
                text: root.actionText
                color: AppTheme.editorAccent
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
            }
            MouseArea {
                id: actionHover
                anchors.fill: parent
                hoverEnabled: true
                ToolTip.visible: containsMouse && root.actionHint.length > 0
                ToolTip.delay: 400
                ToolTip.text: root.actionHint
                cursorShape: Qt.PointingHandCursor
                onClicked: {
                    root.dismiss()
                    root.actionTriggered()
                }
            }
        }
        IconButton {
            id: closeButton
            objectName: "themeToastClose"
            size: "sm"
            iconName: "close"
            iconColorOverride: AppTheme.editorText
            Accessible.name: qsTr("Dismiss")
            onClicked: root.dismiss()
        }
    }
}
