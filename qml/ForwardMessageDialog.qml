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
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    width: Math.min(440, parent ? parent.width - AppTheme.spacing24 * 2 : 440)
    height: Math.min(520, parent ? parent.height - AppTheme.spacing24 * 2 : 520)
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
                size: 22
            }
            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: root.activeAccount === null
                          ? "" : qsTr("Forwarding from your account: %1")
                                     .arg(root.sendingAsLabel)
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideMiddle
                Accessible.name: text
            }
        }

        Label {
            textFormat: Text.PlainText
            objectName: "forwardPreviewLabel"
            Layout.fillWidth: true
            text: app.forward.previewText
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textMeta
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            wrapMode: Text.Wrap
            elide: Text.ElideRight
            maximumLineCount: 2
            Accessible.name: qsTr("Forwarding: %1").arg(text)
        }

        Label {
            objectName: "forwardErrorLabel"
            Layout.fillWidth: true
            visible: app.forward.error.length > 0
            text: app.forward.error
            color: AppTheme.danger
            font.pixelSize: AppTheme.textMeta
            lineHeight: AppTheme.lineHeightBody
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
                spacing: AppTheme.spacing4
                model: RoomPickerModel {
                    sourceModel: app.allRooms
                    query: root.searchText
                    onQueryChanged: pickerKeys.resetHighlight()
                }
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }

                delegate: Rectangle {
                    id: targetRow
                    required property string roomId
                    required property string name
                    required property string avatarUrl
                    required property string canonicalAlias
                    required property bool encrypted
                    required property bool isSpace
                    required property string membership
                    required property int index

                    readonly property string visibleName:
                        name.length > 0 ? name : roomId
                    // Two rooms can share a display name; the alias or the
                    // room's own id tells them apart.
                    readonly property string addressLine:
                        (canonicalAlias || "").length > 0
                        ? canonicalAlias : roomId

                    width: targetList.width
                    height: 64
                    radius: AppTheme.radiusMd
                    color: pickerKeys.highlightedRoomId === roomId
                           || (pickerKeys.showPointerHover && rowHover.hovered)
                           ? AppTheme.stormSelection : "transparent"
                    HoverHandler { id: rowHover; enabled: !app.forward.busy }

                    Accessible.role: Accessible.ListItem
                    Accessible.name:
                        targetRow.addressLine === targetRow.visibleName
                        ? targetRow.visibleName
                        : qsTr("%1 (%2)")
                              .arg(targetRow.visibleName)
                              .arg(targetRow.addressLine)
                    Accessible.onPressAction: root.sendTo(targetRow.roomId)

                    RowLayout {
                        anchors.fill: parent
                        anchors.margins: AppTheme.spacing8
                        spacing: AppTheme.spacing8

                        Avatar {
                            mxc: targetRow.avatarUrl
                            name: targetRow.visibleName
                            size: 40
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label {
                                textFormat: Text.PlainText
                                text: targetRow.visibleName
                                color: AppTheme.stormText
                                font.family: AppTheme.menuFont
                                font.pixelSize: AppTheme.textBody
                                font.weight: AppTheme.weightStrong
                                elide: Label.ElideRight
                                Layout.fillWidth: true
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "forwardTargetAddress"
                                text: targetRow.addressLine
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                                elide: Label.ElideMiddle
                                Layout.fillWidth: true
                            }
                            RowLayout {
                                visible: targetRow.encrypted
                                spacing: AppTheme.spacing4
                                Icon {
                                    name: "lock"
                                    size: 12
                                    color: AppTheme.stormSuccess
                                }
                                Label {
                                    text: qsTr("Encrypted")
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                }
                            }
                        }
                        AppButton {
                            id: forwardButton
                            objectName: "forwardToRoomButton"
                            storm: true
                            kind: "primary"
                            enabled: !app.forward.busy
                            text: qsTr("Send")
                            Accessible.name: qsTr("Forward to %1")
                                            .arg(targetRow.visibleName)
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
                }

                Label {
                    anchors.centerIn: parent
                    visible: targetList.count === 0
                             && root.searchText.trim().length === 0
                    text: qsTr("No rooms")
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
