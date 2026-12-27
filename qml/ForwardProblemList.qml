import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Messages that cannot be, or were not, forwarded: which one, and why. With
// `labels` set each row also names the room the copy was meant for.
ListView {
    id: root

    property ForwardRoomLabels labels: null
    property color messageColor: AppTheme.stormTextMuted
    property real maximumHeight: 200

    // Above zero before the first row exists: an empty viewport builds none.
    Layout.preferredHeight: Math.max(40, Math.min(contentHeight, maximumHeight))
    implicitHeight: Layout.preferredHeight
    clip: true
    spacing: AppTheme.spacing6
    boundsBehavior: Flickable.StopAtBounds
    keyNavigationEnabled: false
    ScrollBar.vertical: AppScrollBar {}
    SmoothWheelArea {}

    delegate: ColumnLayout {
        id: problem
        required property var modelData
        readonly property var room:
            root.labels && root.labels.rooms.revision >= 0
            ? root.labels.rooms.room(modelData.roomId || "") : ({})
        readonly property bool named: room.roomId !== undefined
        readonly property string preview: modelData.preview || ""
        width: ListView.view.width
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing6
            visible: problem.named || problem.preview !== ""
            Label {
                objectName: "forwardProblemRoom"
                Layout.maximumWidth: problem.preview !== "" ? problem.width * 0.45
                                                              : problem.width
                visible: problem.named
                textFormat: Text.PlainText
                text: root.labels
                      ? root.labels.title(problem.modelData.roomId || "", problem.room.name) : ""
                horizontalAlignment: Text.AlignLeft
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightMedium
                elide: Label.ElideRight
                maximumLineCount: 1
            }
            Label {
                objectName: "forwardProblemPreview"
                Layout.fillWidth: true
                visible: problem.preview !== ""
                textFormat: Text.PlainText
                text: problem.preview
                horizontalAlignment: Text.AlignLeft
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideRight
                maximumLineCount: 1
            }
        }
        Label {
            objectName: "forwardProblemReason"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: problem.modelData.message
            horizontalAlignment: Text.AlignLeft
            color: root.messageColor
            font.pixelSize: AppTheme.textMeta
        }
    }
}
