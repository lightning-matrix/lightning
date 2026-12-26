import QtQuick
import QtQuick.Controls
import MatrixClient

// A count in a round badge, centred by its visible digits: the text box carries
// uneven side bearings and room for descenders.
Label {
    id: number

    property int count: 0
    // What the badge's width needs beyond the digits is the badge's own.
    readonly property real inkWidth: Math.ceil(ink.tightBoundingRect.width)

    text: count > 99 ? "99+" : count.toString()
    textFormat: Text.PlainText
    font.pixelSize: AppTheme.textMicro
    font.weight: AppTheme.weightBold
    x: !parent ? 0 : (parent.width - ink.tightBoundingRect.width) / 2
       - ink.tightBoundingRect.x
    // Every number shares the height of a zero, so none sits higher.
    y: !parent ? 0 : parent.height / 2 - baselineOffset - zero.tightBoundingRect.y
       - zero.tightBoundingRect.height / 2

    TextMetrics {
        id: ink
        font: number.font
        text: number.text
    }
    TextMetrics {
        id: zero
        font: number.font
        text: "0"
    }
}
