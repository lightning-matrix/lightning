import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A card in the window's corner: icon and title, a sentence, then its actions.
Rectangle {
    id: card

    property bool shown: false
    property string iconName: ""
    property color iconColor: AppTheme.stormTextMuted
    property string title: ""
    property string body: ""
    property alias titleLabel: titleText
    property alias bodyLabel: bodyText
    property alias headerActions: headerRow.data
    default property alias content: column.data

    visible: opacity > 0
    opacity: shown ? 1 : 0
    Behavior on opacity { NumberAnimation { duration: 140 } }

    width: 316
    implicitHeight: column.implicitHeight + AppTheme.spacing12 * 2
    height: implicitHeight
    radius: AppTheme.radiusMd
    color: AppTheme.stormPanel
    border.color: AppTheme.settingsDivider
    border.width: 1

    Accessible.role: Accessible.AlertMessage
    Accessible.name: title

    ColumnLayout {
        id: column
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing8

        RowLayout {
            id: headerRow
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Icon {
                name: card.iconName
                size: 18
                color: card.iconColor
                Layout.alignment: Qt.AlignVCenter
            }
            Label {
                id: titleText
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: card.title
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
                wrapMode: Text.WordWrap
            }
        }
        SettingsHint {
            id: bodyText
            visible: text.length > 0
            textFormat: Text.PlainText
            text: card.body
        }
    }
}
