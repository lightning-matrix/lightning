import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "identityReviewDialog"

    property string roomId: ""
    property string focusUserId: ""
    property var reviewRevision: 0
    property bool changedSinceOpen: false
    property bool awaitingOutcomeUpdate: false
    property string confirmingUser: ""
    property string actionError: ""
    property string actionUser: ""
    property var reviewedWarnings: []

    title: qsTr("Identity warnings")
    modal: true
    focus: true
    parent: Overlay.overlay
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : implicitHeight)
    standardButtons: Dialog.NoButton

    readonly property int warningsRevision:
        app.identityChanges.warningsRevision
    readonly property var entries:
        warningsRevision >= 0 && roomId.length > 0
        ? app.identityChanges.warnings(roomId) : []
    readonly property bool actionsEnabled: !changedSinceOpen && !actionUser

    function openFor(roomId, userId) {
        if (!roomId || roomId.length === 0)
            return
        root.roomId = roomId
        root.focusUserId = userId || ""
        root.awaitingOutcomeUpdate = false
        root.confirmingUser = ""
        root.actionUser = ""
        reviewAgain()
        if (opened)
            Qt.callLater(focusReviewedMember)
        else
            open()
    }

    function reviewAgain() {
        root.reviewRevision = app.identityChanges.warningRevision(root.roomId)
        root.reviewedWarnings = app.identityChanges.warnings(root.roomId)
        root.changedSinceOpen = false
        root.confirmingUser = ""
        root.actionError = ""
    }

    function matchesActionRefresh() {
        const current = app.identityChanges.warnings(root.roomId)
        const previous = root.reviewedWarnings
        return current.every(entry => previous.some(old => old.userId === entry.userId
                                                     && old.kind === entry.kind
                                                     && old.fingerprint === entry.fingerprint))
            && previous.every(old => old.userId === root.actionUser
                              || current.some(entry => entry.userId === old.userId))
    }

    function finishActionRefresh() {
        root.awaitingOutcomeUpdate = false
        root.actionUser = ""
        if (!root.changedSinceOpen)
            root.reviewAgain()
    }

    function focusReviewedMember() {
        if (!opened)
            return
        for (let index = 0; index < warningRows.count; ++index) {
            const row = warningRows.itemAt(index)
            if (row && row.userId === root.focusUserId) {
                row.focusAction()
                break
            }
        }
    }

    onOpened: Qt.callLater(focusReviewedMember)

    onClosed: {
        roomId = ""
        focusUserId = ""
        confirmingUser = ""
        actionError = ""
        actionUser = ""
        reviewedWarnings = []
    }

    Connections {
        target: app.identityChanges
        function onWarningsChanged(roomId) {
            if (!root.opened || roomId !== root.roomId)
                return
            if (app.identityChanges.warningRevision(roomId) === root.reviewRevision)
                return
            if (!root.actionUser || !root.matchesActionRefresh())
                root.changedSinceOpen = true
            if (root.awaitingOutcomeUpdate)
                root.finishActionRefresh()
        }
        function onIdentityActionFinished(roomId, userId, action, ok, category) {
            if (!root.opened || roomId !== root.roomId || userId !== root.actionUser)
                return
            if (ok) {
                root.confirmingUser = ""
                root.actionError = ""
                root.awaitingOutcomeUpdate = true
                if (app.identityChanges.warningRevision(roomId) !== root.reviewRevision)
                    root.finishActionRefresh()
            } else {
                root.actionUser = ""
                if (app.identityChanges.warningRevision(roomId) !== root.reviewRevision)
                    root.changedSinceOpen = true
                root.actionError = category === "invalid"
                    ? qsTr("That identity changed after you opened this review. Review it again before acting.")
                    : qsTr("The action could not be started. Nothing was changed.")
            }
        }
    }

    Connections {
        target: scroller.Window.window
        function onActiveFocusItemChanged() {
            const item = scroller.Window.window.activeFocusItem
            let ancestor = item
            while (ancestor && ancestor !== body)
                ancestor = ancestor.parent
            if (!ancestor)
                return
            const flick = scroller.contentItem
            const top = item.mapToItem(body, 0, 0).y
            const bottom = top + item.height
            if (top < flick.contentY)
                flick.contentY = top
            else if (bottom > flick.contentY + flick.height)
                flick.contentY = Math.max(0, bottom - flick.height)
        }
    }

    contentItem: ScrollView {
        id: scroller
        contentWidth: availableWidth
        implicitHeight: body.implicitHeight
        clip: true

        ColumnLayout {
            id: body
            width: scroller.availableWidth
            spacing: AppTheme.spacing12

            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
                text: qsTr("A changed identity needs your review before encryption can be trusted. Acknowledging a pin or forgetting a verification is not the same as verifying the person.")
            }

            Rectangle {
                objectName: "identityReviewChangedNotice"
                Layout.fillWidth: true
                visible: root.changedSinceOpen
                radius: AppTheme.radiusSm
                color: AppTheme.chipWarningFill
                border.color: AppTheme.chipWarningBorder
                border.width: 1
                implicitHeight: changedRow.implicitHeight + AppTheme.spacing8 * 2
                RowLayout {
                    id: changedRow
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing8
                    spacing: AppTheme.spacing8
                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: AppTheme.textPrimary
                        font.pixelSize: AppTheme.textBody
                        text: qsTr("The identity changed while this review was open. Review it again before acting.")
                    }
                    AppButton {
                        objectName: "identityReviewAgainButton"
                        storm: true
                        text: qsTr("Review again")
                        kind: "primary"
                        enabled: !root.actionUser
                        onClicked: root.reviewAgain()
                        Accessible.name: qsTr("Review the changed identity")
                    }
                }
            }

            Label {
                objectName: "identityReviewEmpty"
                Layout.fillWidth: true
                visible: root.entries.length === 0
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                text: qsTr("No identity warnings in this room.")
            }

            ColumnLayout {
                id: warningList
                objectName: "identityReviewList"
                Layout.fillWidth: true
                visible: root.entries.length > 0
                spacing: AppTheme.spacing8

                Repeater {
                    id: warningRows
                    model: root.entries

                    delegate: Rectangle {
                        id: warningRow
                        required property var modelData
                        Layout.fillWidth: true
                        radius: AppTheme.radiusSm
                        color: AppTheme.stormCanvas
                        border.color: AppTheme.stormBorder
                        border.width: 1
                        implicitHeight: warningColumn.implicitHeight
                                        + AppTheme.spacing8 * 2

                        readonly property string userId: modelData.userId || ""
                        readonly property string kind: modelData.kind || ""
                        readonly property string fingerprint: modelData.fingerprint || ""
                        readonly property bool pending: {
                            var _ = app.identityChanges.pendingRevision
                            return app.identityChanges.isActionPending(
                                        root.roomId, userId)
                        }
                        readonly property bool isPin: kind === "pin_violation"

                        function focusAction() {
                            verifyButton.forceActiveFocus(Qt.TabFocusReason)
                        }

                        ColumnLayout {
                            id: warningColumn
                            anchors.fill: parent
                            anchors.margins: AppTheme.spacing8
                            spacing: AppTheme.spacing8

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing8
                                Avatar {
                                    objectName: "identityReviewAvatar"
                                    readonly property int px: Math.max(24, AppTheme.textTitle + 8)
                                    width: px
                                    height: px
                                    size: px
                                    name: warningRow.modelData.displayName
                                          || warningRow.userId
                                    mxc: warningRow.modelData.avatarUrl || ""
                                    colorKey: warningRow.userId
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 2
                                    Label {
                                        objectName: "identityReviewName"
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        elide: Label.ElideRight
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.textTitle
                                        text: warningRow.modelData.displayName
                                              || warningRow.userId
                                    }
                                    Label {
                                        objectName: "identityReviewKind"
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        wrapMode: Text.WordWrap
                                        color: AppTheme.chipWarningInk
                                        font.pixelSize: AppTheme.textMeta
                                        text: warningRow.isPin
                                            ? qsTr("Their identity no longer matches the one you pinned.")
                                            : qsTr("Their identity changed after you verified it.")
                                    }
                                    Label {
                                        objectName: "identityReviewFingerprint"
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        elide: Label.ElideMiddle
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.textMicro
                                        text: qsTr("Reviewed key: %1").arg(warningRow.fingerprint)
                                        visible: warningRow.fingerprint.length > 0
                                    }
                                }
                                StatusChip {
                                    objectName: "identityReviewChip"
                                    tone: "warning"
                                    storm: true
                                    label: warningRow.isPin ? qsTr("Pin changed")
                                                            : qsTr("Verification changed")
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing8
                                visible: root.confirmingUser !== warningRow.userId

                                AppButton {
                                    objectName: "identityPinButton"
                                    storm: true
                                    text: qsTr("Acknowledge pin")
                                    kind: "secondary"
                                    visible: warningRow.isPin
                                    enabled: root.actionsEnabled && !warningRow.pending
                                    onClicked: {
                                        root.actionUser = warningRow.userId
                                        if (app.identityChanges.acknowledgePin(
                                                root.roomId, warningRow.userId,
                                                warningRow.fingerprint,
                                                app.identityChanges.warningLifecycle(
                                                    root.roomId)))
                                            warningRow.forceActiveFocus()
                                        else
                                            root.actionUser = ""
                                    }
                                    Accessible.name: qsTr("Acknowledge the new identity and pin it")
                                }
                                AppButton {
                                    id: verifyButton
                                    objectName: "identityVerifyButton"
                                    storm: true
                                    text: qsTr("Verify…")
                                    kind: "primary"
                                    enabled: root.actionsEnabled && !warningRow.pending
                                    onClicked: {
                                        app.beginUserVerification(
                                            warningRow.userId,
                                            warningRow.modelData.displayName || "")
                                        root.close()
                                    }
                                    Accessible.name: qsTr("Verify this person")
                                }
                                AppButton {
                                    objectName: "identityWithdrawButton"
                                    storm: true
                                    text: qsTr("Forget verification…")
                                    kind: "secondary"
                                    visible: !warningRow.isPin
                                    enabled: root.actionsEnabled && !warningRow.pending
                                    onClicked: root.confirmingUser = warningRow.userId
                                    Accessible.name: qsTr("Forget that this identity was verified")
                                }
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing8
                                visible: root.confirmingUser === warningRow.userId

                                Label {
                                    objectName: "identityWithdrawConfirmText"
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    wrapMode: Text.WordWrap
                                    color: AppTheme.stormText
                                    text: qsTr("Forget that you verified %1? They will need to be verified again.")
                                              .arg(warningRow.modelData.displayName
                                                   || warningRow.userId)
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        objectName: "identityWithdrawCancelButton"
                                        storm: true
                                        text: qsTr("Cancel")
                                        kind: "secondary"
                                        onClicked: root.confirmingUser = ""
                                        Accessible.name: qsTr("Keep the current verification")
                                    }
                                    AppButton {
                                        objectName: "identityWithdrawConfirmButton"
                                        storm: true
                                        text: qsTr("Forget verification")
                                        kind: "dangerPrimary"
                                        enabled: root.actionsEnabled && !warningRow.pending
                                        onClicked: {
                                            root.actionUser = warningRow.userId
                                            if (!app.identityChanges.withdrawVerification(
                                                root.roomId, warningRow.userId,
                                                warningRow.fingerprint,
                                                app.identityChanges.warningLifecycle(
                                                    root.roomId)))
                                                root.actionUser = ""
                                        }
                                        Accessible.name: qsTr("Confirm forgetting this verification")
                                    }
                                }
                            }
                        }
                    }
                }
            }

            Label {
                objectName: "identityReviewError"
                Layout.fillWidth: true
                visible: root.actionError.length > 0
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textBody
                text: root.actionError
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Item { Layout.fillWidth: true }
                AppButton {
                    objectName: "identityReviewCloseButton"
                    storm: true
                    text: qsTr("Close")
                    kind: "secondary"
                    onClicked: root.close()
                    Accessible.name: qsTr("Close identity review")
                }
            }
        }
    }
}
