import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// SettingsCheckBox's API drawn as an on/off switch. It is a CheckBox and not a
// Switch because a Switch can be dragged, which leaves `position` and `checked`
// disagreeing mid-gesture and emits clicked() for a drag that changed nothing.
CheckBox {
    id: control

    palette.windowText: AppTheme.stormText
    font.pixelSize: AppTheme.settingsOptionSize
    font.weight: AppTheme.weightMedium
    padding: 0
    verticalPadding: AppTheme.spacing4
    spacing: AppTheme.spacing12
    implicitHeight: Math.max(implicitContentHeight + topPadding + bottomPadding,
                             28 + topPadding + bottomPadding,
                             implicitIndicatorHeight + topPadding + bottomPadding,
                             AppTheme.settingsControlMinHeight)

    // Shrinks and wraps in a narrow layout, never wider than its own label.
    Layout.fillWidth: true
    Layout.maximumWidth: Math.ceil(implicitWidth) + 1

    indicator: SwitchTrack {
        x: !control.text ? (control.width - width) / 2
           : control.mirrored ? control.width - width - control.rightPadding
                              : control.leftPadding
        // On a wrapped label the switch sits beside the first line.
        y: label.lineCount > 1
           ? Math.max(0, control.topPadding
                         + (label.contentHeight / label.lineCount - height) / 2)
           : control.topPadding + (control.availableHeight - height) / 2
        checked: control.checked
        hot: control.enabled && (control.hovered || control.down)
        pressed: control.down
        focusRing: control.visualFocus
        mirrored: control.mirrored
    }

    contentItem: Text {
        id: label
        leftPadding: control.mirrored ? 0 : control.indicator.width + control.spacing
        rightPadding: control.mirrored ? control.indicator.width + control.spacing : 0
        text: control.text
        textFormat: Text.PlainText
        font: control.font
        color: control.enabled ? control.palette.windowText : AppTheme.stormTextMuted
        horizontalAlignment: Text.AlignLeft
        verticalAlignment: Text.AlignVCenter
        wrapMode: Text.Wrap
        visible: control.text.length > 0
    }

    HoverHandler {
        enabled: control.enabled
        cursorShape: Qt.PointingHandCursor
    }
}
