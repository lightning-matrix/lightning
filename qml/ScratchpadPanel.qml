import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Private account-scoped notes. The editor is deliberately not the composer:
// Enter makes a newline and nothing here has a send path; the only way out is
// an explicit move, which stages the text as a room's draft for review.
Dialog {
    id: root
    objectName: "scratchpadDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
    height: Math.min(620, parent ? parent.height - AppTheme.spacing24 * 2 : 620)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property string moveNotice: ""

    function openPanel() {
        root.open()
    }
    onOpened: {
        root.moveNotice = ""
        if (app.scratchpad
                && editor.text !== app.scratchpad.scratchpadText)
            editor.text = app.scratchpad.scratchpadText
        editor.forceActiveFocus(Qt.PopupFocusReason)
    }

    function moveTo(roomId, roomName) {
        if (!app.scratchpad || roomId.length === 0)
            return
        if (app.scratchpad.moveToRoomDraft(roomId)) {
            root.moveNotice = app.scratchpad.lastMoveDraftPersisted
                ? qsTr("Moved to the draft in %1. Review it there before sending.")
                    .arg(roomName)
                : qsTr("Moved to the draft in %1. This room's draft is not kept after Lightning quits.")
                    .arg(roomName)
            return
        }
        if (app.scratchpad.moveRefusal === "target-has-draft")
            root.moveNotice = qsTr("That room already has a draft. Send or clear it first, then move.")
        else if (app.scratchpad.moveRefusal === "composer-busy")
            root.moveNotice = qsTr("That room's message box is not empty. Send or clear it first, then move.")
        else
            root.moveNotice = qsTr("The note could not be moved.")
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }
    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("Private scratchpad")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            Item { Layout.fillWidth: true }
            IconButton {
                storm: true
                iconName: "close"
                size: "sm"
                Accessible.name: qsTr("Close")
                onClicked: root.close()
            }
        }
        Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            text: qsTr("Notes here are never sent and stay on this device, in plain text, for this account.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }
        Label {
            objectName: "scratchpadNotice"
            Layout.fillWidth: true
            visible: root.moveNotice.length > 0
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            text: root.moveNotice
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
        }
        TextArea {
            id: editor
            objectName: "scratchpadEditor"
            Accessible.name: qsTr("Private scratchpad")
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: 180
            wrapMode: TextArea.Wrap
            color: AppTheme.stormText
            placeholderText: qsTr("Half-thoughts, context for later…")
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textBody
            selectionColor: AppTheme.stormSelection
            onTextChanged: {
                root.moveNotice = ""
                if (app.scratchpad && text !== app.scratchpad.scratchpadText)
                    app.scratchpad.scratchpadText = text
            }
            Connections {
                target: app.scratchpad
                function onScratchpadTextChanged() {
                    if (editor.text !== app.scratchpad.scratchpadText)
                        editor.text = app.scratchpad.scratchpadText
                }
            }
        }
        AppTextField {
            id: searchField
            objectName: "scratchpadRoomSearch"
            storm: true
            searchIcon: true
            clearButton: true
            Layout.fillWidth: true
            placeholderText: qsTr("Search rooms…")
            Accessible.name: qsTr("Search rooms")
        }
        ListView {
            id: targetList
            objectName: "scratchpadRoomList"
            readonly property int rowHeight: Math.max(36, AppTheme.buttonHeight)
                                              + AppTheme.spacing8 * 2
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: 180
            Layout.minimumHeight: rowHeight
            clip: true
            spacing: AppTheme.spacing4
            model: RoomPickerModel {
                sourceModel: app.allRooms
                query: searchField.text
                onQueryChanged: targetList.positionViewAtBeginning()
            }
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            delegate: Rectangle {
                id: row
                required property string roomId
                required property string name
                required property string avatarUrl
                readonly property string visibleName:
                    name.length > 0 ? name : roomId
                width: targetList.width
                height: targetList.rowHeight
                radius: AppTheme.radiusMd
                color: rowHover.hovered ? AppTheme.stormSelection
                                        : "transparent"
                HoverHandler { id: rowHover }
                RowLayout {
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing8
                    spacing: AppTheme.spacing8
                    Avatar {
                        mxc: row.avatarUrl
                        name: row.visibleName
                        size: 36
                    }
                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: row.visibleName
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        elide: Label.ElideRight
                    }
                    AppButton {
                        objectName: "scratchpadMoveButton"
                        storm: true
                        text: qsTr("Move to draft")
                        enabled: app.scratchpad
                                 && !app.scratchpad.scratchpadEmpty
                        Accessible.name:
                            qsTr("Move the note to the draft in %1")
                                .arg(row.visibleName)
                        onClicked: root.moveTo(row.roomId, row.visibleName)
                    }
                }
            }
        }
    }
}
