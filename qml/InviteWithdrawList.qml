import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "inviteWithdrawList"

    required property QtObject controller
    property string roomId: ""
    property string filter: ""
    property int invitedCount: 0
    property bool loading: false
    signal memberMenuRequested(var member, Item anchor, real x, real y)
    signal identityReviewRequested(string userId)

    readonly property var rows: {
        const revision = controller.revision
        return visible ? controller.rows(filter) : []
    }
    readonly property bool allSelected: {
        const revision = controller.selectionRevision
        const roster = controller.revision
        return visible && controller.allSelected(filter)
    }
    readonly property bool someSelected: {
        const revision = controller.selectionRevision
        return rows.some(row => controller.isSelected(row.userId))
    }
    readonly property bool hasSelectableRows: rows.some(row => row.canWithdraw)
    readonly property bool running: controller.running
    readonly property int oldInviteDays: 30
    readonly property int oldInvites: {
        const revision = controller.revision
        const clock = clockRevision
        return visible ? controller.olderCount(filter, oldInviteDays) : 0
    }
    property int clockRevision: 0
    spacing: AppTheme.spacing4

    Timer {
        interval: 60000
        repeat: true
        running: root.visible && inviteList.count > 0
        onTriggered: root.clockRevision++
    }

    function ago(ms) {
        const minutes = Math.max(0, Math.floor((Date.now() - ms) / 60000))
        if (minutes < 1)
            return qsTr("just now")
        if (minutes < 60)
            return qsTr("%n minute(s) ago", "", minutes)
        const hours = Math.floor(minutes / 60)
        if (hours < 24)
            return qsTr("%n hour(s) ago", "", hours)
        return qsTr("%n day(s) ago", "", Math.floor(hours / 24))
    }

    function confirm(retry) {
        confirmation.retry = retry
        confirmation.count = retry ? controller.retryCount : controller.selectedCount
        confirmation.revision = retry ? controller.revision : controller.selectionRevision
        if (confirmation.count > 0)
            confirmation.open()
    }

    onRoomIdChanged: confirmation.close()
    onVisibleChanged: if (!visible) confirmation.close()

    onRunningChanged: {
        if (running && visible)
            stopButton.forceActiveFocus(Qt.TabFocusReason)
        else if (stopButton.activeFocus && visible)
            (retryButton.visible ? retryButton : selectAllBox).forceActiveFocus(Qt.TabFocusReason)
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        spacing: AppTheme.spacing8
        visible: root.controller.available || root.running

        SettingsCheckBox {
            id: selectAllBox
            objectName: "inviteWithdrawSelectAll"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: root.controller.selectedCount > 0
                  ? qsTr("%n selected", "", root.controller.selectedCount)
                  : qsTr("Select all")
            Accessible.name: qsTr("Select all matching invites")
            Accessible.description: text
            contentItem: Label {
                leftPadding: selectAllBox.mirrored ? 0
                             : selectAllBox.indicator.width + selectAllBox.spacing
                rightPadding: selectAllBox.mirrored
                              ? selectAllBox.indicator.width + selectAllBox.spacing : 0
                text: selectAllBox.text
                font: selectAllBox.font
                color: AppTheme.textPrimary
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
            }
            enabled: !root.running && root.hasSelectableRows
            checkState: root.allSelected ? Qt.Checked
                        : root.someSelected ? Qt.PartiallyChecked : Qt.Unchecked
            nextCheckState: () => root.allSelected ? Qt.Unchecked : Qt.Checked
            onClicked: root.controller.selectAll(root.filter, checkState === Qt.Checked)
        }

        AppButton {
            id: withdrawButton
            objectName: "inviteWithdrawOpenConfirm"
            Layout.preferredWidth: implicitWidth + AppTheme.spacing4
            size: "sm"
            storm: true
            text: qsTr("Withdraw…")
            enabled: !root.running && root.controller.selectedCount > 0
            contentItem: Label {
                text: withdrawButton.text
                color: withdrawButton._ink
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
            onClicked: root.confirm(false)
        }
    }

    AppButton {
        objectName: "inviteWithdrawSelectOld"
        visible: root.oldInvites > 0 && !root.running
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        Layout.maximumWidth: root.width - AppTheme.spacing12 * 2
        size: "sm"
        storm: true
        text: qsTr("Select older than %1 days (%2)")
              .arg(root.oldInviteDays).arg(root.oldInvites)
        Accessible.name: text
        onClicked: root.controller.selectOlder(root.filter, root.oldInviteDays)
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        spacing: AppTheme.spacing8
        visible: root.running

        Label {
            objectName: "inviteWithdrawProgressText"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            text: root.controller.stopping ? qsTr("Stopping…")
                  : qsTr("Withdrawing %1 of %2…")
                      .arg(root.controller.done).arg(root.controller.total)
            textFormat: Text.PlainText
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.textMeta
        }

        AppButton {
            id: stopButton
            objectName: "inviteWithdrawStop"
            size: "sm"
            storm: true
            text: qsTr("Stop")
            enabled: !root.controller.stopping
            onClicked: root.controller.stop()
        }
    }

    AppProgressBar {
        objectName: "inviteWithdrawProgress"
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        visible: root.running
        value: root.controller.total > 0 ? root.controller.done / root.controller.total : 0
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        spacing: AppTheme.spacing8
        visible: !root.running && root.controller.outcome !== ""

        Label {
            objectName: "inviteWithdrawOutcome"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            text: {
                if (root.controller.outcome === "unknown")
                    return qsTr("Result unknown. Check the invite list.")
                let counts = qsTr("%1 withdrawn · %2 skipped · %3 failed")
                    .arg(root.controller.withdrawnCount).arg(root.controller.skippedCount)
                    .arg(root.controller.failedCount)
                if (root.controller.uncertainCount)
                    counts += qsTr(" · %1 not sure").arg(root.controller.uncertainCount)
                if (root.controller.untriedCount)
                    counts += qsTr(" · %1 not tried").arg(root.controller.untriedCount)
                return root.controller.outcome === "stopped"
                       ? qsTr("Stopped. %1").arg(counts) : counts
            }
            textFormat: Text.PlainText
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.textMeta
        }

        AppButton {
            id: retryButton
            objectName: "inviteWithdrawRetry"
            visible: root.controller.retryCount > 0
            size: "sm"
            storm: true
            text: qsTr("Retry")
            onClicked: root.confirm(true)
        }
    }

    SettingsHint {
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        visible: root.invitedCount > 2000
        text: qsTr("Showing the newest and the oldest %1 invites.").arg(1000)
    }

    SettingsHint {
        Layout.fillWidth: true
        Layout.leftMargin: AppTheme.spacing12
        Layout.rightMargin: AppTheme.spacing12
        visible: !root.loading && inviteList.count === 0
        text: root.filter.trim().length > 0
              ? qsTr("No invites match this search.") : qsTr("No invited members.")
    }

    ListView {
        id: inviteList
        objectName: "inviteWithdrawRows"
        Layout.fillWidth: true
        Layout.fillHeight: true
        clip: true
        spacing: 3
        reuseItems: true
        keyNavigationEnabled: false
        model: root.rows

        ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
        SmoothWheelArea {}

        delegate: ItemDelegate {
            id: inviteRow
            objectName: "inviteWithdrawRow"
            required property var modelData
            required property int index
            readonly property string name: modelData.displayName || modelData.userId
            readonly property string inviter: modelData.invitedByName || modelData.invitedBy || ""
            readonly property string detail: {
                const clock = root.clockRevision
                if (!inviter && !modelData.invitedAtMs)
                    return qsTr("Invite details unavailable")
                if (!inviter)
                    return qsTr("Invited %1").arg(root.ago(modelData.invitedAtMs))
                if (!modelData.invitedAtMs)
                    return qsTr("Invited by %1").arg(inviter)
                return qsTr("Invited by %1 · %2").arg(inviter).arg(root.ago(modelData.invitedAtMs))
            }
            readonly property bool selected: {
                const revision = root.controller.selectionRevision
                return root.controller.isSelected(modelData.userId)
            }
            readonly property bool canSelect: modelData.canWithdraw && !root.running
            width: inviteList.width
            height: Math.max(44, AppTheme.textTitle + AppTheme.textMeta + 16)
            padding: 0
            hoverEnabled: true
            focusPolicy: Qt.StrongFocus
            Accessible.role: modelData.canWithdraw ? Accessible.CheckBox : Accessible.ListItem
            Accessible.checked: selected
            readonly property string ids: modelData.userId + (modelData.invitedBy
                ? "\n" + qsTr("Invited by %1").arg(modelData.invitedBy) : "")
            Accessible.name: name + "\n" + detail + "\n" + ids
            PlainToolTip {
                visible: inviteRow.hovered
                delay: 500
                text: inviteRow.ids
            }
            Accessible.description: modelData.canWithdraw ? "" : qsTr("Cannot withdraw this invite")

            function toggleSelection() {
                if (canSelect)
                    root.controller.toggle(modelData.userId)
            }

            function openMenu(x, y) {
                root.memberMenuRequested(modelData, inviteRow, x, y)
            }

            function moveFocus(offset) {
                inviteList.currentIndex = Math.max(0, Math.min(inviteList.count - 1, index + offset))
                if (inviteList.currentItem)
                    inviteList.currentItem.forceActiveFocus(Qt.TabFocusReason)
            }

            onClicked: toggleSelection()
            onActiveFocusChanged: if (activeFocus) inviteList.positionViewAtIndex(index, ListView.Contain)
            Keys.onReturnPressed: toggleSelection()
            Keys.onEnterPressed: toggleSelection()
            Keys.onUpPressed: moveFocus(-1)
            Keys.onDownPressed: moveFocus(1)
            Keys.onMenuPressed: openMenu(width / 2, height / 2)
            Keys.onPressed: event => {
                if (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier)) {
                    openMenu(width / 2, height / 2)
                    event.accepted = true
                }
            }

            TapHandler {
                acceptedButtons: Qt.RightButton
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                onTapped: point => inviteRow.openMenu(point.position.x, point.position.y)
            }

            background: Rectangle {
                anchors.fill: parent
                anchors.leftMargin: AppTheme.spacing8
                anchors.rightMargin: AppTheme.spacing8
                radius: AppTheme.radiusSm
                color: inviteRow.hovered ? AppTheme.memberRowHover : "transparent"
                border.width: inviteRow.visualFocus ? AppTheme.focusRingWidth : 0
                border.color: AppTheme.focusRing
            }

            contentItem: RowLayout {
                anchors.fill: parent
                anchors.leftMargin: AppTheme.spacing12
                anchors.rightMargin: AppTheme.spacing12
                spacing: AppTheme.spacing8

                SettingsCheckBox {
                    enabled: false
                    dimmed: !inviteRow.canSelect
                    checked: inviteRow.selected
                    Accessible.ignored: true
                    Layout.preferredWidth: indicator.width
                }

                Avatar {
                    size: Math.max(24, AppTheme.textTitle + 8)
                    name: inviteRow.name
                    mxc: inviteRow.modelData.avatarUrl || ""
                    colorKey: inviteRow.modelData.userId
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 0

                    Label {
                        Layout.fillWidth: true
                        text: inviteRow.name
                        textFormat: Text.PlainText
                        color: AppTheme.textPrimary
                        font.pixelSize: AppTheme.textTitle
                        elide: Text.ElideRight
                    }

                    Label {
                        Layout.fillWidth: true
                        text: inviteRow.detail
                        textFormat: Text.PlainText
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        elide: Text.ElideMiddle
                    }
                }

                IdentityWarningChip {
                    roomId: root.roomId
                    userId: inviteRow.modelData.userId
                    onReviewRequested: userId => root.identityReviewRequested(userId)
                }
            }
        }
    }

    ConfirmDialog {
        id: confirmation
        objectName: "inviteWithdrawConfirm"
        parent: Overlay.overlay
        title: qsTr("Withdraw invites?")
        confirmText: qsTr("Withdraw")
        confirmKind: "dangerPrimary"

        property bool retry: false
        property int count: 0
        property int revision: 0

        message: qsTr("%n selected", "", count) + "\n\n"
                 + qsTr("People the server shows as joined are skipped. Leaving this room stops the rest.")
        confirmEnabled: root.visible && !root.running && count > 0
                        && (retry ? count === root.controller.retryCount
                                    && revision === root.controller.revision
                                  : count === root.controller.selectedCount
                                    && revision === root.controller.selectionRevision)
        onConfirmed: {
            if (!confirmEnabled) return
            if (retry)
                root.controller.retryFailed()
            else
                root.controller.withdrawSelected()
            if (root.running)
                Qt.callLater(() => stopButton.forceActiveFocus(Qt.TabFocusReason))
        }
    }
}
