import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root

    property string accountId: ""
    property string spaceId: ""
    property string currentKey: ""
    readonly property var colourNames: ({
        accent: qsTr("Accent"),
        success: qsTr("Green"),
        warning: qsTr("Amber"),
        danger: qsTr("Red"),
        link: qsTr("Blue"),
        neutral: qsTr("Grey")
    })

    objectName: "spaceColourDialog"
    title: qsTr("Space colour")
    standardButtons: Dialog.Close

    function openFor(accountId, spaceId, key) {
        root.accountId = accountId || ""
        root.spaceId = spaceId
        root.currentKey = key || ""
        open()
    }

    function spaceIsKnown() {
        return root.spaceId.length > 0 && app.spaces
            && app.spaces.spaceInfo(root.spaceId).roomId === root.spaceId
    }

    function applyColour(key) {
        app.spaceChannels.setSpaceColour(root.accountId, root.spaceId, key)
        root.close()
    }

    Connections {
        target: app.accounts
        enabled: !!app.accounts
        function onActiveUserIdChanged() {
            if (root.opened && app.accounts.activeUserId !== root.accountId)
                root.close()
        }
    }
    Connections {
        target: app.spaces
        enabled: !!app.spaces
        function onSpacesChanged() {
            if (root.opened && !root.spaceIsKnown())
                root.close()
        }
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        GridLayout {
            columns: 4
            rowSpacing: AppTheme.spacing8
            columnSpacing: AppTheme.spacing8

            Repeater {
                model: AppTheme.spaceColourKeys

                delegate: Rectangle {
                    id: swatch
                    required property string modelData
                    readonly property bool current: root.currentKey === modelData

                    objectName: "spaceColourSwatch"
                    implicitWidth: 44
                    implicitHeight: 44
                    radius: AppTheme.radiusMd
                    color: AppTheme.spaceColourFor(modelData)
                    border.width: current || activeFocus || hover.hovered ? 2 : 1
                    border.color: current ? AppTheme.accent
                                : activeFocus || hover.hovered
                                  ? AppTheme.focusRing
                                  : AppTheme.borderStrong
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: root.colourNames[modelData] || modelData
                    Keys.onPressed: (event) => {
                        if (event.key === Qt.Key_Return
                                || event.key === Qt.Key_Enter
                                || event.key === Qt.Key_Space) {
                            root.applyColour(modelData)
                            event.accepted = true
                        }
                    }
                    HoverHandler { id: hover }
                    TapHandler {
                        gesturePolicy: TapHandler.WithinBounds
                        onTapped: root.applyColour(modelData)
                    }
                }
            }
        }

        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: 280
            wrapMode: Text.WordWrap
            text: qsTr("The colour marks this Space's row in the room list.")
            color: AppTheme.stormTextSecondary
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.settingsHintSize
        }
    }
}
