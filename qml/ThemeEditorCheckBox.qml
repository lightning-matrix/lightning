import QtQuick
import QtQuick.Controls
import MatrixClient

// SettingsCheckBox's geometry in the editor's own colours.
CheckBox {
    id: control

    padding: 0
    spacing: AppTheme.spacing8
    font.family: AppTheme.uiFont
    font.pixelSize: AppTheme.textMeta
    implicitHeight: Math.max(implicitContentHeight, AppTheme.settingsControlMinHeight)

    indicator: Rectangle {
        implicitWidth: AppTheme.scaled(18)
        implicitHeight: AppTheme.scaled(18)
        x: !control.text ? (control.width - width) / 2
           : control.mirrored ? control.width - width : 0
        y: (control.height - height) / 2
        radius: AppTheme.radiusSm
        color: control.checked ? AppTheme.editorAccent : "transparent"
        border.width: 1
        border.color: control.checked ? AppTheme.editorAccent
                                      : AppTheme.editorTextSecondary
        Icon {
            anchors.centerIn: parent
            visible: control.checked
            name: "check"
            size: parent.height - 2
            color: AppTheme.editorAccentInk
        }
        Rectangle {
            anchors.fill: parent
            anchors.margins: -(AppTheme.focusRingWidth + 1)
            visible: control.visualFocus
            radius: parent.radius + AppTheme.focusRingWidth + 1
            color: "transparent"
            border.width: AppTheme.focusRingWidth
            border.color: AppTheme.editorAccent
        }
    }
    contentItem: Text {
        visible: control.text.length > 0
        leftPadding: control.mirrored ? 0 : control.indicator.width + control.spacing
        rightPadding: control.mirrored ? control.indicator.width + control.spacing : 0
        text: control.text
        textFormat: Text.PlainText
        font: control.font
        color: AppTheme.editorText
        verticalAlignment: Text.AlignVCenter
        horizontalAlignment: Text.AlignLeft
        wrapMode: Text.Wrap
    }
}
