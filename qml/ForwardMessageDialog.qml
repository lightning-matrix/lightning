import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    property bool lockPreserveDraft: false
    property bool lockHidden: false
    objectName: "forwardMessageDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    readonly property int wantedHeight: AppTheme.scaled(600)
    width: Math.min(480, parent ? parent.width - AppTheme.spacing24 * 2 : 480)
    height: Math.min(wantedHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2 : wantedHeight)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property string searchText: ""
    onOpened: searchField.forceActiveFocus()

    function sendTo(roomId) {
        if (root.visible && root.active && !app.forward.busy
                && targetList.model.canForwardTo(roomId))
            app.forward.forwardTo(roomId)
    }

    ForwardRoomPickerKeys {
        id: pickerKeys
        parent: root.background
        list: targetList
        searchField: searchField
        ready: root.visible && root.active && !app.forward.busy
        handlesDismiss: root.visible
        onDismissRequested: if (!app.forward.busy) root.close()
        onActivated: (roomId) => root.sendTo(roomId)
    }

    readonly property bool active: app.forward.active
    readonly property bool lockRequestActive: active
    readonly property var activeAccount:
        app.accounts && app.accounts.activeUserId
        && app.accounts.activeUserId.length > 0
        ? app.accounts.account(app.accounts.activeUserId) : null
    readonly property string sendingAsLabel: {
        var a = root.activeAccount
        if (!a)
            return ""
        return (a.displayName && a.displayName.length > 0
                    ? a.displayName : "")
               + (a.displayName && a.displayName.length > 0 ? " · " : "")
               + (app.accounts.activeUserId || "")
    }
    onActiveChanged: {
        if (active) {
            lockHidden = false
            root.searchText = ""
            pickerKeys.resetHighlight()
            open()
        } else if (lockHidden) {
            lockHidden = false
            root.searchText = ""
        } else if (opened) {
            close()
        }
    }
    onClosed: {
        if (lockHidden)
            return
        root.searchText = ""
        if (app.forward.active)
            app.forward.cancel()
    }

    ForwardRoomLabels {
        id: roomLabels
        rooms: targetList.model
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        Keys.onShortcutOverride: (event) => {
            if (pickerKeys.claims(event, false))
                event.accepted = true
        }
        Keys.onPressed: (event) => pickerKeys.handle(event, false)
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                text: qsTr("Forward message")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
                Layout.fillWidth: true
            }
            IconButton {
                storm: true
                iconName: "close"
                iconSize: 18
                implicitWidth: 28; implicitHeight: 28
                Accessible.name: qsTr("Close")
                onClicked: root.close()
            }
        }

        RowLayout {
            objectName: "forwardIdentityRow"
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.activeAccount !== null
            Avatar {
                mxc: root.activeAccount
                     ? (root.activeAccount.avatarUrl || "") : ""
                name: root.activeAccount
                      ? (root.activeAccount.displayName || "") : ""
                size: 18
            }
            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: root.activeAccount === null
                          ? "" : qsTr("Forwarding from your account: %1")
                                     .arg(root.sendingAsLabel)
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideMiddle
                Accessible.name: text
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: previewRow.implicitHeight + AppTheme.spacing8 * 2
            visible: app.forward.previewText.length > 0
            radius: AppTheme.radiusMd
            color: AppTheme.stormInset

            RowLayout {
                id: previewRow
                anchors.fill: parent
                anchors.margins: AppTheme.spacing8
                spacing: AppTheme.spacing8
                Rectangle {
                    Layout.fillHeight: true
                    implicitWidth: 3
                    radius: AppTheme.radiusPill
                    color: AppTheme.bolt
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "forwardPreviewLabel"
                    Layout.fillWidth: true
                    text: app.forward.previewText
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textMeta
                    horizontalAlignment: Text.AlignLeft
                    wrapMode: Text.Wrap
                    elide: Text.ElideRight
                    maximumLineCount: 2
                    Accessible.name: qsTr("Forwarding: %1").arg(text)
                }
            }
        }

        Label {
            objectName: "forwardErrorLabel"
            Layout.fillWidth: true
            visible: app.forward.error.length > 0
            text: app.forward.error
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.textMeta
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            wrapMode: Text.Wrap
            Accessible.name: text
        }

        AppTextField {
            id: searchField
            objectName: "forwardRoomSearchField"
            Keys.forwardTo: [pickerKeys]
            Layout.fillWidth: true
            storm: true
            searchIcon: true
            clearButton: true
            enabled: !app.forward.busy
            placeholderText: qsTr("Search rooms…")
            text: root.searchText
            onTextChanged: root.searchText = text
            Accessible.name: qsTr("Search rooms")
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            ListView {
                id: targetList
                objectName: "forwardTargetRoomList"
                anchors.fill: parent
                clip: true
                keyNavigationEnabled: false
                currentIndex: -1
                Keys.forwardTo: [pickerKeys]
                model: RoomPickerModel {
                    sourceModel: app.allRooms
                    query: root.searchText
                    onQueryChanged: pickerKeys.resetHighlight()
                }
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }

                delegate: ForwardRoomRow {
                    id: targetRow
                    labels: roomLabels
                    width: targetList.width
                    focusPolicy: Qt.NoFocus
                    pointed: pickerKeys.pointerIsOn(index, roomId)
                    highlighted: pickerKeys.highlightedRoomId === roomId
                    Accessible.role: Accessible.ListItem
                    Accessible.onPressAction: root.sendTo(roomId)

                    AppButton {
                        objectName: "forwardToRoomButton"
                        storm: true
                        size: "sm"
                        kind: targetRow.highlighted || targetRow.pointed
                              ? "primary" : "secondary"
                        enabled: !app.forward.busy
                        text: qsTr("Send")
                        Accessible.name: qsTr("Forward to %1")
                                        .arg(roomLabels.fullName(targetRow.name, targetRow.detail))
                        Keys.forwardTo: [pickerKeys]
                        onClicked: root.sendTo(targetRow.roomId)
                        onActiveFocusChanged: {
                            if (activeFocus) {
                                pickerKeys.highlight(index)
                                targetList.positionViewAtIndex(index, ListView.Contain)
                            }
                        }
                    }
                }

                Label {
                    anchors.centerIn: parent
                    visible: targetList.count === 0
                    text: root.searchText.trim().length === 0
                          ? qsTr("No rooms") : qsTr("No rooms match")
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textBody
                }
            }
            MiddleClickScroller {
                objectName: "forwardMiddleClickScroller"
                anchors.fill: parent
                view: targetList
            }
        }
    }

    Connections {
        target: app.forward
        function onForwarded() { root.close() }
    }
}
