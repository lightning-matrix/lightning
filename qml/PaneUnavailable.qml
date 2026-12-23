import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Placeholder for a saved pane whose room or thread this account cannot show.
Item {
    id: root
    property ConversationPane pane: app.focusedPane

    signal chooseRequested()
    signal removeRequested()

    readonly property bool roomKnown: {
        if (!pane || pane.roomId === "")
            return false
        const room = app.roomList.findRoom(pane.roomId)
        const name = room.name || ""
        return name.length > 0 && name !== pane.roomId
               && name.indexOf("\u001f") < 0
    }
    readonly property string roomName: roomKnown
        ? app.roomList.findRoom(pane.roomId).name : ""
    readonly property string reasonText: {
        switch (pane ? pane.unavailableReason : "") {
        case "left":
            return qsTr("You left this room.")
        case "banned":
            return qsTr("You were banned from this room.")
        case "invited":
            return qsTr("You have an invitation to this room; join it first.")
        case "thread_failed":
            return qsTr("This thread could not be loaded.")
        default:
            return qsTr("This room is not known to this account.")
        }
    }

    function focusFirst() {
        chooseButton.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    Accessible.role: Accessible.Pane
    Accessible.name: titleLabel.text

    Rectangle {
        anchors.fill: parent
        color: AppTheme.background
    }

    ColumnLayout {
        anchors.centerIn: parent
        width: Math.min(parent.width - AppTheme.spacing24 * 2,
                        AppTheme.scaled(360))
        spacing: AppTheme.spacing12

        Label {
            id: titleLabel
            objectName: "paneUnavailableTitle"
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            text: qsTr("This conversation is not available")
            textFormat: Text.PlainText
            color: AppTheme.text
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightStrong
            wrapMode: Text.WordWrap
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            visible: root.roomKnown
            text: root.roomName
            textFormat: Text.PlainText
            color: AppTheme.textMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textSubtitle
            elide: Label.ElideRight
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        Label {
            objectName: "paneUnavailableReason"
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            text: root.reasonText
            textFormat: Text.PlainText
            color: AppTheme.textSecondary
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textBody
            wrapMode: Text.WordWrap
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        AppButton {
            id: chooseButton
            objectName: "paneUnavailableChoose"
            Layout.alignment: Qt.AlignHCenter
            kind: "primary"
            text: qsTr("Choose another conversation")
            onClicked: root.chooseRequested()
        }
        AppButton {
            objectName: "paneUnavailableRemove"
            Layout.alignment: Qt.AlignHCenter
            visible: app.panes && app.panes.count > 1
            kind: "ghost"
            text: qsTr("Remove pane")
            onClicked: root.removeRequested()
        }
    }
}
