import QtQuick
import QtQuick.Controls
import MatrixClient

// An action of a SelectionBar. Without room for its label it shows the icon and
// keeps the label as its accessible name and tooltip.
AppButton {
    id: root

    property string label: ""
    property bool iconOnly: false
    // Independent of iconOnly, so the bar can decide from it without a loop.
    readonly property real labelledWidth:
        Math.ceil(labelMetrics.advanceWidth) + 1 + _iconSize
        + AppTheme.buttonIconGap + _padH * 2
    readonly property real iconWidth: implicitHeight

    TextMetrics {
        id: labelMetrics
        text: root.label
        font.family: AppTheme.uiFont
        font.pixelSize: root.size === "sm" ? AppTheme.textMeta : AppTheme.textBody
        font.weight: AppTheme.weightStrong
    }

    text: iconOnly ? "" : label
    minWidth: iconWidth
    leftPadding: iconOnly ? (implicitHeight - _iconSize) / 2 : _padH
    rightPadding: leftPadding
    Accessible.name: label
    ToolTip.text: label
    ToolTip.visible: iconOnly && hovered
    ToolTip.delay: 500
}
