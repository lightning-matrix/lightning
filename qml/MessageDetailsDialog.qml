import QtQuick
import QtQuick.Controls
import MatrixClient

// Labels and values come from the owner so their translations keep the owner's context.
AppDialog {
    id: root

    property var details: ({})
    property var labels: []
    property var values: []
    // The label column fits the longest label, capped at 40% of the dialog.
    readonly property real labelColumnWidth: Math.min(root.availableWidth * 0.4, longestLabel)
    readonly property real longestLabel: {
        var widest = 0
        for (var i = 0; i < measure.count; ++i)
            widest = Math.max(widest, measure.itemAt(i).implicitWidth)
        return widest
    }

    objectName: "messageDetailsDialog"
    modal: true
    standardButtons: Dialog.Ok
    storm: false
    width: Math.min(520, parent ? parent.width - 32 : 520)

    Repeater {
        id: measure
        model: root.labels
        Label {
            required property string modelData
            visible: false
            font.pixelSize: AppTheme.textBody
            text: modelData
        }
    }

    contentItem: Flickable {
        id: bodyScroll
        clip: true
        contentWidth: width
        contentHeight: rows.height
        implicitHeight: Math.min(rows.height, root.parent ? root.parent.height * 0.7 : rows.height)
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: AppScrollBar {}

        // Plain Column, not a Layout: a Layout's implicit height ignores wrapping, which clipped the rows.
        Column {
            id: rows
            width: bodyScroll.width
            spacing: AppTheme.spacingS
            Repeater {
                model: root.labels.length
                Item {
                    id: detailRow
                    required property int index
                    readonly property string value: root.values[index] || ""
                    // A label wider than its column gets its own full-width line above the value.
                    readonly property bool stacked: measure.itemAt(index).implicitWidth > root.labelColumnWidth
                    visible: value !== ""
                    width: parent.width
                    height: stacked ? labelText.implicitHeight + AppTheme.spacingS + valueText.implicitHeight
                                    : Math.max(labelText.implicitHeight, valueText.implicitHeight)
                    Label {
                        id: labelText
                        font.pixelSize: AppTheme.textBody
                        text: root.labels[detailRow.index]
                        color: AppTheme.textMuted
                        wrapMode: Text.WordWrap
                        width: detailRow.stacked ? detailRow.width : root.labelColumnWidth
                    }
                    Label {
                        id: valueText
                        x: detailRow.stacked ? 0 : root.labelColumnWidth + AppTheme.spacingS
                        y: detailRow.stacked ? labelText.implicitHeight + AppTheme.spacingS : 0
                        width: detailRow.width - x
                        font.pixelSize: AppTheme.textBody
                        text: detailRow.value
                        color: AppTheme.text
                        wrapMode: Text.WrapAnywhere
                        textFormat: Text.PlainText
                    }
                }
            }
        }
    }
}
