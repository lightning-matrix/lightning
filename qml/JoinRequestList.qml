import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "joinRequestList"

    property string roomId: ""
    property string filter: ""
    signal profileRequested(var person, Item anchor)

    readonly property var rows: {
        const revision = app.joinRequests.revision
        if (!visible)
            return []
        const needle = filter.trim().toLowerCase()
        const all = app.joinRequests.rowsFor(roomId)
        if (needle.length === 0)
            return all
        return all.filter(row => row.userId.toLowerCase().includes(needle)
            || row.displayName.toLowerCase().includes(needle)
            || ShownNames.shown(row.userId, row.displayName).toLowerCase().includes(needle)
            || row.reason.toLowerCase().includes(needle))
    }
    spacing: AppTheme.spacing4

    // Every answer replaces the rows; the scroll position and the keyboard
    // focus must survive that.
    onRowsChanged: {
        if (!requestList)
            return
        const y = requestList.contentY
        let focused = -1
        let focusedEvent = ""
        for (let i = 0; i < requestList.count; ++i) {
            const item = requestList.itemAtIndex(i)
            if (item && item.holdsFocus) {
                focused = i
                focusedEvent = item.modelData.eventId
                break
            }
        }
        requestList.model = rows
        requestList.forceLayout()
        requestList.contentY = Math.max(requestList.originY, Math.min(
            y, requestList.originY + requestList.contentHeight - requestList.height))
        if (focused >= 0 && requestList.count > 0) {
            const same = rows.findIndex(row => row.eventId === focusedEvent)
            const index = same >= 0 ? same : Math.min(focused, requestList.count - 1)
            requestList.positionViewAtIndex(index, ListView.Contain)
            const item = requestList.itemAtIndex(index)
            if (item)
                item.takeFocus()
        }
    }

    SettingsHint {
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        visible: requestList.count === 0
        text: root.filter.trim().length > 0
              ? qsTr("No requests match this search.") : qsTr("Nobody is asking to join.")
    }

    ListView {
        id: requestList
        objectName: "joinRequestRows"
        Component.onCompleted: model = root.rows
        Layout.fillWidth: true
        Layout.fillHeight: true
        clip: true
        spacing: AppTheme.spacing4
        ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
        SmoothWheelArea {}

        delegate: Item {
            id: requestRow
            objectName: "joinRequestRow"
            required property var modelData
            required property int index
            readonly property bool holdsFocus: person.activeFocus
                || acceptButton.activeFocus || refuseButton.activeFocus
            function takeFocus() { person.forceActiveFocus(Qt.TabFocusReason) }
            readonly property string shownName:
                ShownNames.shown(modelData.userId, modelData.displayName) || modelData.userId
            width: requestList.width
            height: requestColumn.implicitHeight + AppTheme.spacing8

            ColumnLayout {
                id: requestColumn
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: AppTheme.spacing12
                anchors.rightMargin: AppTheme.spacing12
                spacing: AppTheme.spacing4

                AbstractButton {
                    id: person
                    objectName: "joinRequestPerson"
                    Layout.fillWidth: true
                    implicitHeight: personRow.implicitHeight
                    focusPolicy: Qt.StrongFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("%1 (%2) asks to join").arg(requestRow.shownName)
                                         .arg(requestRow.modelData.userId)
                    Accessible.description: requestRow.modelData.reason
                    onClicked: root.profileRequested({
                        userId: requestRow.modelData.userId,
                        displayName: requestRow.modelData.displayName,
                        avatarUrl: requestRow.modelData.avatarUrl || ""
                    }, person)
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onActiveFocusChanged: if (activeFocus)
                        requestList.positionViewAtIndex(requestRow.index, ListView.Contain)
                    background: Rectangle {
                        radius: AppTheme.radiusSm
                        color: person.hovered ? AppTheme.memberRowHover : "transparent"
                        border.width: person.visualFocus ? AppTheme.focusRingWidth : 0
                        border.color: AppTheme.focusRing
                    }
                    contentItem: RowLayout {
                        id: personRow
                        spacing: AppTheme.spacing8
                        Avatar {
                            size: Math.max(24, AppTheme.textTitle + 8)
                            name: requestRow.shownName
                            mxc: requestRow.modelData.avatarUrl || ""
                            colorKey: requestRow.modelData.userId
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            Label {
                                Layout.fillWidth: true
                                text: requestRow.shownName
                                textFormat: Text.PlainText
                                color: AppTheme.textPrimary
                                font.pixelSize: AppTheme.textTitle
                                elide: Text.ElideRight
                            }
                            Label {
                                Layout.fillWidth: true
                                text: requestRow.modelData.userId
                                textFormat: Text.PlainText
                                color: AppTheme.textMuted
                                font.pixelSize: AppTheme.textMeta
                                elide: Text.ElideMiddle
                            }
                        }
                    }
                }

                Label {
                    objectName: "joinRequestReason"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: requestRow.modelData.reason
                    textFormat: Text.PlainText
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textBody
                    wrapMode: Text.Wrap
                    maximumLineCount: 6
                    elide: Text.ElideRight
                }

                Label {
                    objectName: "joinRequestError"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: requestRow.modelData.error
                    textFormat: Text.PlainText
                    color: AppTheme.danger
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.Wrap
                }

                RowLayout {
                    spacing: AppTheme.spacing8
                    AppButton {
                        id: acceptButton
                        objectName: "joinRequestAccept"
                        visible: requestRow.modelData.canAccept
                        enabled: !requestRow.modelData.busy
                        size: "sm"
                        kind: "primary"
                        text: qsTr("Accept")
                        Accessible.name: qsTr("Accept %1").arg(requestRow.shownName)
                        onClicked: app.joinRequests.accept(root.roomId,
                                                           requestRow.modelData.userId,
                                                           requestRow.modelData.eventId)
                    }
                    AppButton {
                        id: refuseButton
                        objectName: "joinRequestRefuse"
                        visible: requestRow.modelData.canRefuse
                        enabled: !requestRow.modelData.busy
                        size: "sm"
                        text: qsTr("Refuse")
                        Accessible.name: qsTr("Refuse %1").arg(requestRow.shownName)
                        onClicked: app.joinRequests.refuse(root.roomId,
                                                           requestRow.modelData.userId,
                                                           requestRow.modelData.eventId)
                    }
                }
            }
        }
    }
}
