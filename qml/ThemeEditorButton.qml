import QtQuick
import QtQuick.Controls
import MatrixClient

// SettingsButton's geometry in the editor's own colours: the theme being edited
// must never be able to hide the controls that fix it.
AbstractButton {
    id: btn

    property bool primary: false
    property bool danger: false
    // No box, underlined.
    property bool link: false
    property bool small: false
    // Icon only: `text` stays the accessible name and the tooltip.
    property string iconName: ""
    property bool mirrorIcon: false
    property bool selected: false
    property string tip: ""

    readonly property bool _icon: iconName.length > 0
    readonly property int _padH: _icon || link ? 0
                               : small ? AppTheme.spacing12 : AppTheme.spacing16

    hoverEnabled: true
    focusPolicy: Qt.TabFocus
    padding: 0
    leftPadding: _padH
    rightPadding: _padH
    leftInset: link ? -AppTheme.spacing6 : 0
    rightInset: leftInset
    implicitHeight: small ? AppTheme.settingsButtonHeightSm
                          : AppTheme.settingsButtonHeight
    implicitWidth: _icon ? implicitHeight
                         : Math.ceil(label.implicitWidth) + 1 + _padH * 2
    Accessible.role: Accessible.Button
    Accessible.name: text
    ToolTip.visible: hovered && ToolTip.text.length > 0
    ToolTip.delay: 500
    ToolTip.text: tip.length > 0 ? tip : _icon ? text : ""

    Keys.onReturnPressed: (e) => { if (!e.isAutoRepeat) btn.click(); e.accepted = true }
    Keys.onEnterPressed: (e) => { if (!e.isAutoRepeat) btn.click(); e.accepted = true }
    HoverHandler {
        enabled: btn.enabled
        cursorShape: Qt.PointingHandCursor
    }

    readonly property color _ink: btn.primary ? AppTheme.editorAccentInk
                                : btn.danger ? AppTheme.editorDanger
                                             : AppTheme.editorText

    background: Rectangle {
        radius: height / 2
        opacity: btn.enabled ? 1.0 : 0.45
        color: btn.primary
               ? (btn.down || btn.hovered ? Qt.lighter(AppTheme.editorAccent, 1.08)
                                          : AppTheme.editorAccent)
               : btn.down || btn.selected ? AppTheme.editorSelection
               : btn.hovered ? AppTheme.editorInset : "transparent"
        border.width: btn.primary || btn.link || (btn._icon && !btn.selected) ? 0 : 1
        border.color: btn.selected ? AppTheme.editorAccent
                    : btn.danger ? AppTheme.editorDanger
                                 : AppTheme.editorBorderStrong
        Rectangle {
            anchors.fill: parent
            anchors.margins: -(AppTheme.focusRingWidth + 1)
            visible: btn.visualFocus
            radius: height / 2
            color: "transparent"
            border.width: AppTheme.focusRingWidth
            border.color: AppTheme.editorAccent
        }
    }
    contentItem: Item {
        implicitWidth: label.implicitWidth
        opacity: btn.enabled ? 1.0 : 0.45
        ControlLabel {
            id: label
            visible: !btn._icon
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width
            text: btn.text
            textFormat: Text.PlainText
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            color: btn._ink
            font.family: AppTheme.uiFont
            font.pixelSize: btn.small ? AppTheme.textMeta : AppTheme.textBody
            font.weight: AppTheme.weightStrong
            font.underline: btn.link
        }
        Item {
            visible: btn._icon
            anchors.fill: parent
            transform: Scale {
                origin.x: btn.width / 2
                xScale: btn.mirrorIcon ? -1 : 1
            }
            ControlIcon {
                anchors.centerIn: parent
                name: btn.iconName
                size: btn.small ? 15 : 17
                color: btn.selected ? AppTheme.editorAccent : btn._ink
            }
        }
    }
}
