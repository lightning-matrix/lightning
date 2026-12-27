import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ItemDelegate {
    id: root

    required property int index
    required property string roomId
    required property string name
    required property string avatarUrl
    required property string identityColorKey
    required property bool isDirect
    required property bool encrypted

    required property ForwardRoomLabels labels
    readonly property string visibleName: labels.title(roomId, name)
    readonly property string detail: labels.detail(roomId)

    property bool pointed: false
    property bool selectable: false
    property bool chosen: false
    default property alias trailing: trailingSlot.data

    // The same for every row, with or without a second line.
    height: Math.max(44, Math.ceil(nameMetrics.lineSpacing + detailMetrics.lineSpacing)
                         + AppTheme.spacing4 * 2)
    topPadding: 0
    bottomPadding: 0
    leftPadding: AppTheme.spacing8
    rightPadding: AppTheme.spacing8

    Accessible.name: labels.fullName(visibleName, detail)
    Accessible.description: encrypted ? qsTr("Encrypted") : ""
    Accessible.checkable: selectable
    Accessible.checked: chosen

    FontMetrics {
        id: nameMetrics
        font.family: AppTheme.menuFont
        font.pixelSize: AppTheme.textBody
        font.weight: AppTheme.weightMedium
    }
    FontMetrics {
        id: detailMetrics
        font.family: AppTheme.menuFont
        font.pixelSize: AppTheme.textMeta
    }

    background: Rectangle {
        objectName: "forwardDestinationBackground"
        radius: AppTheme.radiusMd
        color: root.highlighted ? AppTheme.stormSelection
               : root.pointed ? AppTheme.hover
               : root.chosen ? Qt.alpha(AppTheme.bolt, 0.08) : "transparent"
    }

    contentItem: RowLayout {
        spacing: AppTheme.spacing10

        Avatar {
            size: 30
            mxc: root.avatarUrl
            name: root.visibleName
            colorKey: root.identityColorKey || root.roomId
            circle: root.isDirect
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            spacing: 0

            // Explicit alignment: a Latin name must still follow a mirrored row.
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing4
                Label {
                    objectName: "forwardDestinationName"
                    Layout.fillWidth: true
                    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                    textFormat: Text.PlainText
                    text: root.visibleName
                    horizontalAlignment: Text.AlignLeft
                    color: AppTheme.stormText
                    font.family: AppTheme.menuFont
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightMedium
                    elide: Label.ElideRight
                }
                Icon {
                    objectName: "forwardDestinationEncrypted"
                    visible: root.encrypted
                    name: "lock"
                    size: 12
                    color: AppTheme.stormTextMuted
                }
                Item { Layout.fillWidth: true }
            }
            Label {
                objectName: "forwardDestinationAddress"
                Layout.fillWidth: true
                visible: root.detail !== ""
                textFormat: Text.PlainText
                text: root.detail
                horizontalAlignment: Text.AlignLeft
                color: AppTheme.stormTextMuted
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideMiddle
            }
        }

        RowLayout {
            id: trailingSlot
            visible: children.length > 0
        }

        Rectangle {
            objectName: "forwardDestinationCheck"
            visible: root.selectable
            implicitWidth: 18
            implicitHeight: 18
            radius: AppTheme.radiusPill
            color: root.chosen ? AppTheme.bolt : "transparent"
            border.width: root.chosen ? 0 : 1
            border.color: AppTheme.stormTextMuted
            Icon {
                anchors.centerIn: parent
                visible: root.chosen
                name: "check"
                size: 14
                color: AppTheme.boltInk
            }
        }
    }
}
