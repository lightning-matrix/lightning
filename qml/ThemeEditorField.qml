import QtQuick
import QtQuick.Controls
import MatrixClient

// SettingsTextField's geometry in the editor's own colours.
TextField {
    id: field

    property string iconName: ""
    property bool invalid: false

    implicitWidth: 120
    implicitHeight: AppTheme.settingsFieldHeight
    readonly property real _iconPad: iconName.length > 0 ? AppTheme.spacing8 * 2 + 16
                                                         : AppTheme.spacing10
    leftPadding: LayoutMirroring.enabled ? AppTheme.spacing10 : _iconPad
    rightPadding: LayoutMirroring.enabled ? _iconPad : AppTheme.spacing10
    topPadding: 0
    bottomPadding: 0
    verticalAlignment: TextInput.AlignVCenter
    selectByMouse: true
    color: AppTheme.editorText
    placeholderTextColor: AppTheme.editorTextMuted
    selectionColor: AppTheme.editorAccent
    selectedTextColor: AppTheme.editorAccentInk
    font.family: AppTheme.uiFont
    font.pixelSize: AppTheme.settingsHintSize
    Accessible.name: placeholderText

    background: Rectangle {
        radius: AppTheme.radiusMd
        color: AppTheme.editorInset
        border.width: field.activeFocus ? AppTheme.focusRingWidth : 1
        border.color: field.invalid ? AppTheme.editorDanger
                    : field.activeFocus ? AppTheme.editorAccent
                    : field.hovered ? AppTheme.editorTextSecondary
                                    : AppTheme.editorBorderStrong
        Icon {
            visible: field.iconName.length > 0
            anchors.left: parent.left
            anchors.leftMargin: AppTheme.spacing8
            anchors.verticalCenter: parent.verticalCenter
            name: field.iconName
            size: 16
            color: AppTheme.editorTextMuted
        }
    }
}
