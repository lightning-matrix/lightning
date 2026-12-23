import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A side panel's header band: the panel's own content, then the close button
// on the same rail as the room header's last action.
Rectangle {
    id: root

    // In order: leading, title, subtitle, content, close button.
    property alias leading: leadingRow.data
    property string title: ""
    property string subtitle: ""
    property alias titleItem: titleLabel
    default property alias content: contentRow.data
    property alias closeButton: closeButton
    property string closeLabel: ""
    property int leadingInset: AppTheme.spacing16
    signal closeClicked()

    Layout.fillWidth: true
    implicitHeight: AppTheme.headerBandHeight
    color: "transparent"

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: root.leadingInset
        anchors.rightMargin: AppTheme.headerActionGutter
        spacing: AppTheme.headerActionSpacing

        RowLayout {
            id: leadingRow
            visible: children.length > 0
            Layout.fillHeight: true
            spacing: AppTheme.headerActionSpacing
        }
        Label {
            id: titleLabel
            objectName: "panelHeaderTitle"
            visible: root.title.length > 0
            Layout.fillWidth: root.subtitle.length === 0
            // Gives way to nothing but its own fill.
            Layout.maximumWidth: root.subtitle.length === 0 ? Number.POSITIVE_INFINITY
                                                            : Math.ceil(implicitWidth) + 1
            text: root.title
            textFormat: Text.PlainText
            color: AppTheme.settingsHeading
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsHeadingSize
            font.weight: AppTheme.weightStrong
            elide: Label.ElideRight
            Accessible.role: Accessible.Heading
            Accessible.name: text
        }
        Label {
            id: subtitleLabel
            objectName: "panelHeaderSubtitle"
            visible: root.subtitle.length > 0
            Layout.fillWidth: true
            text: root.subtitle
            textFormat: Text.PlainText
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.settingsHintSize
            elide: Label.ElideRight
            HoverHandler { id: subtitleHover }
            ToolTip.visible: subtitleHover.hovered && truncated
            ToolTip.delay: 500
            ToolTip.text: text
        }
        RowLayout {
            id: contentRow
            visible: children.length > 0
            Layout.fillWidth: root.title.length === 0
            Layout.fillHeight: true
            spacing: AppTheme.headerActionSpacing
        }
        IconButton {
            id: closeButton
            iconName: "close"
            Accessible.name: root.closeLabel
            ToolTip.text: root.closeLabel
            ToolTip.visible: hovered
            ToolTip.delay: 500
            onClicked: root.closeClicked()
        }
    }
}
