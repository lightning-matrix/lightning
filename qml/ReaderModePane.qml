import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A focused reading surface over the loaded timeline rows. It never changes
// the timeline's position, so closing returns to the same anchor.
FocusScope {
    id: root
    objectName: "readerModePane"

    property var timeline: null
    property string roomId: ""
    property string roomName: ""
    readonly property string shownRoomName:
        ShownNames.roomTitle(root.roomId, root.roomName)
    property var rows: []
    property real textWidth: 680
    property real lineHeight: 1.5

    signal closed()
    signal spoilerToggleRequested(string eventId)
    signal linkActivated(string url)

    function reload() {
        rows = root.timeline ? root.timeline.readerRows() : []
    }
    function setReaderWidth(value) {
        textWidth = Math.max(320, Math.min(1200, value))
    }
    function setReaderLineHeight(value) {
        lineHeight = Math.max(1.1, Math.min(2.2, value))
    }
    function scrollBy(delta) {
        list.contentY = Math.max(list.originY,
                                 Math.min(list.originY + list.contentHeight
                                          - list.height,
                                          list.contentY + delta))
    }
    onRoomIdChanged: {
        if (visible)
            root.closed()
    }
    onVisibleChanged: {
        if (!visible)
            return
        reload()
        forceActiveFocus()
        list.positionViewAtBeginning()
    }
    Component.onCompleted: reload()

    Rectangle {
        anchors.fill: parent
        color: AppTheme.background
    }
    ColumnLayout {
        anchors.fill: parent
        anchors.margins: AppTheme.spacing16
        spacing: AppTheme.spacing8

        RowLayout {
            Layout.fillWidth: true
            Label {
                Layout.fillWidth: true
                text: root.shownRoomName.length > 0
                      ? qsTr("Reader mode — %1").arg(root.shownRoomName)
                      : qsTr("Reader mode")
                textFormat: Text.PlainText
                color: AppTheme.textPrimary
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightStrong
                elide: Label.ElideRight
            }
            Label {
                text: qsTr("Width")
                color: AppTheme.textSecondary
                font.pixelSize: AppTheme.textMeta
            }
            Slider {
                objectName: "readerWidthSlider"
                Layout.preferredWidth: 110
                from: 320
                to: 1200
                stepSize: 20
                value: root.textWidth
                focusPolicy: Qt.TabFocus
                Accessible.name: qsTr("Reader text width")
                onMoved: root.setReaderWidth(value)
            }
            Label {
                text: qsTr("Line height")
                color: AppTheme.textSecondary
                font.pixelSize: AppTheme.textMeta
            }
            Slider {
                objectName: "readerLineHeightSlider"
                Layout.preferredWidth: 90
                from: 1.1
                to: 2.2
                stepSize: 0.1
                value: root.lineHeight
                focusPolicy: Qt.TabFocus
                Accessible.name: qsTr("Reader line height")
                onMoved: root.setReaderLineHeight(value)
            }
            AppButton {
                objectName: "readerModeClose"
                text: qsTr("Close reader")
                onClicked: root.closed()
            }
        }

        Label {
            Layout.fillWidth: true
            text: root.rows.length === 0
                  ? qsTr("There are no loaded messages to read in this conversation.")
                  : qsTr("Loaded messages only. Scrolling this view does not change the conversation's reading position.")
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.WordWrap
        }

        ListView {
            id: list
            objectName: "readerModeList"
            SmoothWheelArea {}
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: root.rows
            spacing: AppTheme.spacing12
            focus: true
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }

            delegate: Item {
                required property var modelData
                required property int index
                readonly property string shownSender:
                    ShownNames.shown(modelData.senderId, modelData.sender)
                width: list.width
                height: messageColumn.implicitHeight

                Column {
                    id: messageColumn
                    width: Math.min(root.textWidth, list.width - AppTheme.spacing16 * 2)
                    x: Math.max(0, (list.width - width) / 2)
                    spacing: 2

                    Row {
                        spacing: AppTheme.spacing8
                        Label {
                            text: shownSender
                            textFormat: Text.PlainText
                            color: AppTheme.textPrimary
                            font.pixelSize: AppTheme.textBody
                            font.weight: AppTheme.weightStrong
                        }
                        Label {
                            text: Qt.formatDateTime(
                                      new Date(modelData.timestampMs),
                                      "d MMM yyyy HH:mm")
                                  + (modelData.edited ? " · " + qsTr("edited") : "")
                            color: AppTheme.textMuted
                            font.pixelSize: AppTheme.textMeta
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                    Text {
                        width: parent.width
                        visible: (modelData.formattedBody || "").length === 0
                        text: modelData.body
                        textFormat: Text.PlainText
                        color: modelData.redacted ? AppTheme.textMuted
                                                  : AppTheme.textPrimary
                        font.pixelSize: AppTheme.textBody
                        font.italic: modelData.redacted === true
                        wrapMode: Text.Wrap
                        lineHeight: root.lineHeight
                        lineHeightMode: Text.ProportionalHeight
                        Accessible.name: qsTr("Message from %1").arg(shownSender)
                    }
                    Text {
                        width: parent.width
                        visible: (modelData.formattedBody || "").length > 0
                        text: modelData.formattedBody
                        textFormat: Text.RichText
                        color: AppTheme.textPrimary
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                        lineHeight: root.lineHeight
                        lineHeightMode: Text.ProportionalHeight
                        Accessible.name: qsTr("Message from %1").arg(shownSender)
                        onLinkActivated: (link) => {
                            if (link === "spoiler:toggle")
                                root.spoilerToggleRequested(modelData.eventId)
                            else
                                root.linkActivated(link)
                        }
                    }
                }
            }
        }
    }

    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_Escape) {
            event.accepted = true
            root.closed()
        } else if (event.key === Qt.Key_Down) {
            event.accepted = true
            root.scrollBy(80)
        } else if (event.key === Qt.Key_Up) {
            event.accepted = true
            root.scrollBy(-80)
        } else if (event.key === Qt.Key_PageDown) {
            event.accepted = true
            root.scrollBy(list.height)
        } else if (event.key === Qt.Key_PageUp) {
            event.accepted = true
            root.scrollBy(-list.height)
        } else if (event.key === Qt.Key_Home) {
            event.accepted = true
            list.positionViewAtBeginning()
        } else if (event.key === Qt.Key_End) {
            event.accepted = true
            list.positionViewAtEnd()
        }
    }
}
