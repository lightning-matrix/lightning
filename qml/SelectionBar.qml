import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts
import MatrixClient

// The card shown while messages are selected or being deleted. It stands in the
// composer's place, or as a slim strip above it, and never takes layout height:
// that would move the timeline under the reader.
Item {
    id: root

    property bool shown: false
    // Another bar takes over in the same place: no fade between the two.
    property bool instant: false
    property bool slim: false
    property string text: ""
    property string errorText: ""
    property string statusObjectName: ""
    property string iconName: ""
    property color iconColor: AppTheme.textSecondary
    property bool busy: false
    property bool closable: true
    property string closeName: qsTr("Cancel")
    property string closeObjectName: ""
    property real minimumHeight: 0
    property color fill: slim ? AppTheme.cardElevated : AppTheme.composerField
    property color outline: slim ? AppTheme.border : AppTheme.composerBorder
    property alias actions: actionRow.data
    signal closeRequested()

    // 0: every label. 1: only the main action's label. 2: icons only.
    readonly property int compactness: {
        const room = width - _padStart - _padEnd - content.spacing
                     - (leading.visible ? leading.implicitWidth + content.spacing : 0)
                     - Math.ceil(statusMetrics.advanceWidth) - 1
        if (_actionsWidth(0) <= room)
            return 0
        return _actionsWidth(1) <= room ? 1 : 2
    }
    readonly property real _padStart: closable ? AppTheme.spacing8 : AppTheme.spacing12
    readonly property real _padEnd: slim ? AppTheme.spacing6 : AppTheme.spacing10
    // Slim, it covers the typing line and the timeline's margin, not a message.
    readonly property real _padV: slim ? AppTheme.spacing4 : AppTheme.spacing10
    function _actionsWidth(level) {
        let total = 0
        for (let i = 0; i < actionRow.children.length; ++i) {
            const action = actionRow.children[i]
            if (action.labelledWidth === undefined || !action.visible)
                continue
            const labelled = level === 0 || (level === 1 && (action.primary || action.dangerPrimary))
            total += (total > 0 ? actionRow.spacing : 0)
                     + (labelled ? action.labelledWidth : action.iconWidth)
        }
        return total
    }

    property real reveal: shown ? 1 : 0
    Behavior on reveal {
        enabled: !root.instant && !AppTheme.reducedMotion
        NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
    }
    visible: shown || reveal > 0
    implicitHeight: visible ? Math.max(minimumHeight,
                                       content.implicitHeight + _padV * 2)
                            : 0

    // Deduplicated: the count and the error change in the same turn.
    readonly property string announcement: !shown || busy ? ""
        : errorText.length > 0 ? text + " " + errorText : text
    onAnnouncementChanged: Qt.callLater(root._announce)
    function _announce() {
        if (root.announcement.length > 0)
            status.Accessible.announce(root.announcement)
    }

    Item {
        anchors.fill: parent
        opacity: root.reveal
        transform: Translate { y: (1 - root.reveal) * AppTheme.spacing6 }

        MultiEffect {
            source: card
            anchors.fill: card
            shadowEnabled: true
            shadowColor: AppTheme.shadow
            shadowBlur: 0.6
            shadowVerticalOffset: 2
            shadowHorizontalOffset: 0
        }
        Rectangle {
            id: card
            objectName: "selectionBarCard"
            anchors.fill: parent
            radius: AppTheme.radiusLg
            color: root.fill
            border.color: root.outline
            border.width: 1
        }
        // Clicks and the wheel must not reach the messages underneath.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onWheel: (wheel) => wheel.accepted = true
        }

        RowLayout {
            id: content
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: root._padStart
            anchors.rightMargin: root._padEnd
            anchors.verticalCenter: parent.verticalCenter
            spacing: AppTheme.spacing8
            enabled: root.shown
            // The text falls back to its idle wording once the selection ends.
            opacity: root.shown ? 1 : 0

            Item {
                id: leading
                visible: root.closable || root.busy || root.iconName.length > 0
                Layout.alignment: Qt.AlignVCenter
                implicitWidth: root.closable ? closeButton.implicitWidth : 18
                implicitHeight: root.closable ? closeButton.implicitHeight : 18

                IconButton {
                    id: closeButton
                    objectName: root.closeObjectName
                    visible: root.closable
                    iconName: "close"
                    Accessible.name: root.closeName
                    ToolTip.text: root.closeName
                    ToolTip.visible: hovered
                    ToolTip.delay: 500
                    onClicked: root.closeRequested()
                }
                AppBusyIndicator {
                    anchors.centerIn: parent
                    visible: !root.closable && root.busy
                    running: visible
                    size: 16
                }
                Icon {
                    anchors.centerIn: parent
                    visible: !root.closable && !root.busy
                    name: root.iconName
                    size: 18
                    color: root.iconColor
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignVCenter
                spacing: 0

                Label {
                    id: status
                    objectName: root.statusObjectName
                    Layout.fillWidth: true
                    text: root.text
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    horizontalAlignment: Text.AlignLeft
                    color: AppTheme.textPrimary
                    font.family: AppTheme.uiFont
                    font.pixelSize: root.slim ? AppTheme.textMeta : AppTheme.textBody
                    font.weight: AppTheme.weightMedium
                    TextMetrics {
                        id: statusMetrics
                        text: status.text
                        font: status.font
                    }
                }
                Label {
                    objectName: "selectionBarError"
                    Layout.fillWidth: true
                    visible: root.errorText.length > 0
                    text: root.errorText
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    horizontalAlignment: Text.AlignLeft
                    color: AppTheme.danger
                    font.family: AppTheme.uiFont
                    font.pixelSize: AppTheme.textMeta
                }
            }

            RowLayout {
                id: actionRow
                Layout.alignment: Qt.AlignVCenter
                spacing: root.slim ? AppTheme.spacing4 : AppTheme.spacing8
            }
        }
    }
}
