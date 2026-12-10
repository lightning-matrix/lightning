import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "roomPackCreateRow"

    property string roomId: ""
    property string roomName: ""
    property bool creating: false
    property string notice: ""
    property bool noticeIsError: false

    readonly property var stickers: typeof app !== "undefined" && app
                                    ? app.stickers : null

    spacing: AppTheme.spacing8
    visible: !!stickers && stickers.available && root.roomId !== ""
             && stickers.revision >= 0
             && stickers.canCreateRoomPack(root.roomId)

    Label {
        Layout.fillWidth: true
        text: qsTr("Shared sticker pack")
        color: AppTheme.textSecondary
        font.pixelSize: AppTheme.textBody
        font.weight: AppTheme.weightStrong
        elide: Label.ElideRight
    }
    Label {
        objectName: "roomPackCreateWarning"
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        color: AppTheme.textMuted
        font.pixelSize: AppTheme.textMeta
        text: qsTr("Every member of %1 can see and use this pack, and each "
                   + "change to it appears in the room's history. For a "
                   + "pack only you can use, add a sticker from the sticker "
                   + "picker instead.")
              .arg(root.roomName.length > 0 ? root.roomName : qsTr("this room"))
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        AppTextField {
            id: newPackName
            objectName: "roomPackNewName"
            Layout.fillWidth: true
            placeholderText: qsTr("New pack name")
            Accessible.name: qsTr("New pack name")
        }
        AppComboBox {
            id: newPackUsage
            objectName: "roomPackNewUsage"
            implicitWidth: 150
            textRole: "label"
            valueRole: "value"
            model: [ { label: qsTr("Emoji and stickers"), value: "both" },
                     { label: qsTr("Emoji only"), value: "emoticon" },
                     { label: qsTr("Stickers only"), value: "sticker" } ]
            Accessible.name: qsTr("What the pack is for")
        }
        AppButton {
            objectName: "roomPackCreateButton"
            text: qsTr("Create shared pack")
            kind: "primary"
            size: "sm"
            enabled: !!root.stickers && !root.stickers.editing
                     && newPackName.text.trim().length > 0
            onClicked: {
                root.creating = true
                root.stickers.createRoomPack(root.roomId, newPackName.text,
                                             newPackUsage.currentValue
                                                 || "both")
            }
        }
    }
    Label {
        objectName: "roomPackCreateNotice"
        Layout.fillWidth: true
        visible: root.notice.length > 0
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        text: root.notice
        color: root.noticeIsError ? AppTheme.danger : AppTheme.textMuted
        font.pixelSize: AppTheme.textMeta
    }

    Connections {
        target: root.stickers
        function onEditFinished(ok, category, shortcode) {
            if (!root.creating)
                return
            root.creating = false
            root.noticeIsError = !ok
            if (ok) {
                newPackName.text = ""
                root.notice = qsTr("Pack created. Add images from the "
                                   + "sticker picker or Manage in Settings.")
            } else if (category === "forbidden") {
                root.notice = qsTr("You do not have permission to add "
                                   + "packs to this room.")
            } else if (category === "pack_exists") {
                root.notice = qsTr("A pack with that key already exists. "
                                   + "Try again.")
            } else {
                root.notice = qsTr("The pack could not be created.")
            }
        }
    }
}
