import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    property ConversationPane pane: app.focusedPane
    objectName: "createPollDialog"

    readonly property int maxAnswers: 20
    // pane.composer for the room, pane.thread for the open thread.
    property var target: pane.composer
    property var targetAtOpen: null
    property string openedRoomId: ""
    property string openedAccountId: ""
    property var answerModel: ListModel {}
    property int answerRevision: 0
    function bumpAnswerRevision() { answerRevision = answerRevision + 1 }
    // Removal lives here, not in the delegate: a statement after remove() in
    // the delegate's handler runs in a destroyed context ("root is not
    // defined"), so the revision bump must not be written there.
    function removeAnswer(i) {
        answerModel.remove(i)
        bumpAnswerRevision()
    }
    function focusAnswer(i) {
        var item = answerRepeater.itemAt(i)
        if (item && item.answerField) item.answerField.forceActiveFocus()
    }

    function openDialog() {
        targetAtOpen = target
        openedRoomId = pane ? pane.roomId : ""
        openedAccountId = app.accounts ? app.accounts.activeUserId : ""
        resetAll()
        open()
        questionField.forceActiveFocus()
    }
    function targetStillOpen() {
        return !!root.targetAtOpen && root.target === root.targetAtOpen
            && !!root.pane && root.pane.roomId === root.openedRoomId
            && root.openedAccountId
               === (app.accounts ? app.accounts.activeUserId : "")
    }
    function resetAll() {
        questionField.text = ""
        answerModel.clear()
        answerModel.append({ answerText: "" })
        answerModel.append({ answerText: "" })
        undisclosedSwitch.checked = false
        multipleSwitch.checked = false
        answerRevision = 0
        sending = false
        sendFailed = false
    }
    function answerTexts() {
        var texts = []
        for (var i = 0; i < answerModel.count; ++i) {
            var t = (answerModel.get(i).answerText || "").trim()
            if (t.length > 0) texts.push(t)
        }
        return texts
    }
    readonly property var previewAnswers: { answerRevision; return answerTexts() }
    readonly property bool formValid: {
        answerRevision
        return questionField.text.trim().length > 0
               && answerTexts().length >= 2
    }

    // The draft is retired only once the send queue holds the poll.
    property bool sending: false
    property bool sendFailed: false
    function submit() {
        if (!formValid || sending || !targetStillOpen()) return
        var answers = answerTexts()
        sendFailed = !root.target.createPoll(
            questionField.text.trim(), answers,
            undisclosedSwitch.checked,
            multipleSwitch.checked ? answers.length : 1)
        sending = !sendFailed
    }
    Connections {
        target: root.target
        function onPollCreateFinished(ok) {
            if (!root.sending) return
            root.sending = false
            if (ok) root.close()
            else root.sendFailed = true
        }
    }

    readonly property bool dirty: {
        answerRevision
        return questionField.text.trim().length > 0
               || answerTexts().length > 0
    }
    // A queued poll cannot be withdrawn, so it is not dismissable while pending.
    function maybeClose() {
        if (sending)
            return
        if (dirty)
            discardConfirm.open()
        else
            close()
    }

    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    focus: true
    // Dirty: Escape reaches contentItem's handler, which asks like Cancel does.
    closePolicy: dirty ? Popup.NoAutoClose
                       : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)
    width: Math.min(680, (parent ? parent.width : 680) - AppTheme.spacing24 * 2)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2 : implicitHeight)
    padding: AppTheme.spacing20

    Popup {
        id: discardConfirm
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        focus: true
        padding: AppTheme.spacing16
        background: Rectangle {
            color: AppTheme.stormPanel
            radius: AppTheme.radiusMd
            border.color: AppTheme.stormBorderStrong
            border.width: 1
        }
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                text: qsTr("Discard this poll draft?")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textSubtitle
                font.weight: AppTheme.weightStrong
            }
            RowLayout {
                spacing: AppTheme.spacing8
                Item { Layout.fillWidth: true }
                AppButton {
                    storm: true
                    objectName: "pollDiscardKeepButton"
                    text: qsTr("Keep editing")
                    onClicked: discardConfirm.close()
                }
                AppButton {
                    storm: true
                    objectName: "pollDiscardConfirmButton"
                    kind: "danger"
                    text: qsTr("Discard")
                    onClicked: {
                        discardConfirm.close()
                        root.close()
                    }
                }
            }
        }
    }

    background: Rectangle {
        color: AppTheme.stormPanel
        radius: AppTheme.radiusLg
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    onClosed: resetAll()

    Connections {
        target: pane
        function onTargetChanged() {
            if (root.visible) root.close()
        }
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        Keys.onEscapePressed: root.maybeClose()

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                objectName: "pollDialogTitle"
                text: qsTr("Create a poll")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
                Layout.fillWidth: true
                elide: Label.ElideRight
            }
            IconButton {
                storm: true
                objectName: "createPollCloseButton"
                enabled: !root.sending
                iconName: "close"
                iconSize: 18
                implicitWidth: 28; implicitHeight: 28
                Accessible.name: qsTr("Close poll creation")
                onClicked: root.maybeClose()
            }
        }

        Flickable {
            id: pollBodyFlick
            objectName: "pollBodyFlick"
            Layout.fillWidth: true
            Layout.fillHeight: true
            implicitHeight: pollBody.implicitHeight
            contentWidth: width
            contentHeight: pollBody.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            SmoothWheelArea {}

            function ensureVisible(item) {
                if (!item || !pollBody.visible) return
                for (var p = item; p; p = p.parent) {
                    if (p === pollBody) break
                }
                if (!p) return
                var top = item.mapToItem(contentItem, 0, 0).y
                var bottom = top + item.height
                var maxY = Math.max(0, contentHeight - height)
                if (top < contentY)
                    contentY = Math.max(0, top - AppTheme.spacing8)
                else if (bottom > contentY + height)
                    contentY = Math.min(maxY, bottom - height + AppTheme.spacing8)
            }
            // A row created by the same handler that focuses it has no
            // geometry yet (layout polish is deferred), so measuring at the
            // focus change would read y=0 and jump the body to the top. The
            // measurement waits for layout, and runs again whenever the
            // content height moves while that item still holds focus.
            Timer {
                id: ensureTimer
                interval: 0
                onTriggered: pollBodyFlick.ensureFocusedVisible()
            }
            function ensureFocusedVisible() {
                var w = pollBodyFlick.Window.window
                if (w) ensureVisible(w.activeFocusItem)
            }
            onContentHeightChanged: ensureTimer.restart()
            Connections {
                target: pollBodyFlick.Window.window
                ignoreUnknownSignals: true
                function onActiveFocusItemChanged() { ensureTimer.restart() }
            }
            Keys.onPressed: (event) => {
                var maxY = Math.max(0, contentHeight - height)
                if (event.key === Qt.Key_PageDown) {
                    contentY = Math.min(maxY, contentY + height * 0.9)
                    event.accepted = true
                } else if (event.key === Qt.Key_PageUp) {
                    contentY = Math.max(0, contentY - height * 0.9)
                    event.accepted = true
                }
            }

            GridLayout {
                id: pollBody
                readonly property int editorWidth: 320
                readonly property int previewWidth: 260
                // The preview stacks under the editor once the two columns no
                // longer fit side by side, so no field is ever squeezed.
                readonly property bool stacked:
                    width < editorWidth + previewWidth + columnSpacing
                columns: stacked ? 1 : 2
                width: pollBodyFlick.width
                columnSpacing: AppTheme.spacing16
                rowSpacing: AppTheme.spacing16

                ColumnLayout {
                    objectName: "pollEditorColumn"
                    Layout.preferredWidth: pollBody.editorWidth
                    Layout.fillWidth: pollBody.stacked
                    Layout.alignment: Qt.AlignTop
                    spacing: AppTheme.spacing8

                    MenuSectionLabel { text: qsTr("Question") }
                    AppTextField {
                        storm: true
                        id: questionField
                        objectName: "pollQuestionField"
                        Layout.fillWidth: true
                        placeholderText: qsTr("Ask a question…")
                        Accessible.name: qsTr("Poll question")
                        onAccepted: if (root.formValid) root.submit()
                    }

                    MenuSectionLabel {
                        text: qsTr("Options")
                        Layout.topMargin: AppTheme.spacing8
                    }
                    Repeater {
                        id: answerRepeater
                        model: root.answerModel
                        delegate: Rectangle {
                            id: answerDelegate
                            readonly property alias answerField: answerFieldItem
                            Layout.fillWidth: true
                            radius: AppTheme.radiusTile
                            color: "transparent"
                            border.width: 1
                            border.color: AppTheme.stormBorder
                            implicitHeight: answerRow.implicitHeight + AppTheme.spacing8

                            RowLayout {
                                id: answerRow
                                anchors.fill: parent
                                anchors.margins: AppTheme.spacing4
                                spacing: AppTheme.spacing8
                                AppTextField {
                                    id: answerFieldItem
                                    storm: true
                                    objectName: "pollAnswerField"
                                    Layout.fillWidth: true
                                    placeholderText: qsTr("Answer %1").arg(index + 1)
                                    text: model.answerText
                                    Accessible.name: qsTr("Poll answer %1").arg(index + 1)
                                    onTextEdited: {
                                        root.answerModel.setProperty(
                                            index, "answerText", text)
                                        root.bumpAnswerRevision()
                                    }
                                    onAccepted: {
                                        var last = root.answerModel.count - 1
                                        if (index < last) {
                                            root.focusAnswer(index + 1)
                                        } else if (root.answerModel.count < root.maxAnswers) {
                                            root.answerModel.append({ answerText: "" })
                                            root.focusAnswer(index + 1)
                                        } else if (root.formValid) {
                                            root.submit()
                                        }
                                    }
                                }
                                IconButton {
                                    storm: true
                                    objectName: "pollAnswerRemoveButton"
                                    iconName: "close"
                                    iconSize: 14
                                    implicitWidth: 24; implicitHeight: 24
                                    enabled: root.answerModel.count > 2
                                    Accessible.name: qsTr("Remove answer %1").arg(index + 1)
                                    onClicked: root.removeAnswer(index)
                                }
                            }
                        }
                    }

                    Rectangle {
                        id: addAnswerRow
                        objectName: "pollAddAnswerButton"
                        Layout.fillWidth: true
                        radius: AppTheme.radiusTile
                        color: addAnswerHover.hovered && enabled
                               ? AppTheme.stormSelection : "transparent"
                        border.width: 1
                        border.color: AppTheme.stormBorder
                        implicitHeight: addAnswerContent.implicitHeight
                                        + AppTheme.spacing8 * 2
                        enabled: root.answerModel.count < root.maxAnswers
                        opacity: enabled ? 1.0 : 0.5
                        activeFocusOnTab: enabled
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Add another poll answer")
                        function activateAdd() {
                            if (enabled) root.answerModel.append({ answerText: "" })
                        }
                        Keys.onReturnPressed: activateAdd()
                        Keys.onSpacePressed: activateAdd()
                        RowLayout {
                            id: addAnswerContent
                            anchors.centerIn: parent
                            spacing: AppTheme.spacing6
                            Icon { name: "add"; size: 16; color: AppTheme.stormLink }
                            Label {
                                text: qsTr("Add answer")
                                color: AppTheme.stormLink
                                font.pixelSize: AppTheme.textBody
                                font.weight: AppTheme.weightStrong
                            }
                        }
                        TapHandler {
                            enabled: addAnswerRow.enabled
                            onTapped: addAnswerRow.activateAdd()
                        }
                        HoverHandler {
                            id: addAnswerHover
                            cursorShape: addAnswerRow.enabled
                                ? Qt.PointingHandCursor : Qt.ArrowCursor
                        }
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: -3
                            radius: parent.radius + 3
                            color: "transparent"
                            border.width: 2
                            border.color: AppTheme.bolt
                            visible: addAnswerRow.activeFocus
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.topMargin: AppTheme.spacing8
                        spacing: AppTheme.spacing8

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing12
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 1
                                Label {
                                    objectName: "pollUndisclosedLabel"
                                    text: qsTr("Hide results until the poll ends")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    wrapMode: Text.Wrap
                                }
                                Label {
                                    text: qsTr("Voters see the tallies only after you end the poll.")
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                    Layout.fillWidth: true
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    wrapMode: Text.Wrap
                                }
                            }
                            AppSwitch {
                                id: undisclosedSwitch
                                objectName: "pollUndisclosedSwitch"
                                Accessible.name: qsTr("Hide results until the poll ends")
                                onToggled: checked = !checked
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing12
                            Label {
                                objectName: "pollMultipleLabel"
                                text: qsTr("Allow choosing multiple answers")
                                color: AppTheme.stormText
                                font.pixelSize: AppTheme.textBody
                                Layout.fillWidth: true
                                lineHeight: AppTheme.lineHeightBody
                                lineHeightMode: Text.ProportionalHeight
                                wrapMode: Text.Wrap
                            }
                            AppSwitch {
                                id: multipleSwitch
                                objectName: "pollMultipleSwitch"
                                Accessible.name: qsTr("Allow choosing multiple answers")
                                onToggled: checked = !checked
                            }
                        }
                    }
                }

                ColumnLayout {
                    Layout.preferredWidth: pollBody.previewWidth
                    Layout.fillWidth: pollBody.stacked
                    Layout.fillHeight: true
                    Layout.alignment: Qt.AlignTop
                    spacing: AppTheme.spacing8

                    MenuSectionLabel { text: qsTr("Preview · as sent") }

                    Rectangle {
                        objectName: "pollPreviewPanel"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: 220
                        implicitHeight: pollPreviewContent.implicitHeight
                                        + AppTheme.spacing12 * 2
                        radius: AppTheme.radiusLg
                        color: AppTheme.stormInset
                        border.width: 1
                        border.color: AppTheme.stormBorder

                        ColumnLayout {
                            id: pollPreviewContent
                            anchors.fill: parent
                            anchors.margins: AppTheme.spacing12
                            spacing: AppTheme.spacing8

                            Label {
                                objectName: "pollPreviewQuestion"
                                Layout.fillWidth: true
                                text: questionField.text.trim().length > 0
                                      ? questionField.text
                                      : qsTr("Ask a question…")
                                textFormat: Text.PlainText
                                color: questionField.text.trim().length > 0
                                       ? AppTheme.stormText : AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textSubtitle
                                font.weight: AppTheme.weightBold
                                lineHeight: AppTheme.lineHeightBody
                                lineHeightMode: Text.ProportionalHeight
                                wrapMode: Text.Wrap
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing6
                                Repeater {
                                    model: root.previewAnswers
                                    delegate: Rectangle {
                                        id: previewOption
                                        required property string modelData
                                        required property int index
                                        readonly property bool first: index === 0
                                        Layout.fillWidth: true
                                        radius: AppTheme.radiusTile
                                        color: first ? AppTheme.stormSelection : AppTheme.stormPanel
                                        border.width: 1
                                        border.color: first ? AppTheme.stormBorderStrong
                                                            : AppTheme.stormBorder
                                        implicitHeight: previewOptionLabel.implicitHeight
                                                        + AppTheme.spacing8 * 2
                                        Label {
                                            id: previewOptionLabel
                                            objectName: "pollPreviewAnswer"
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.top: parent.top
                                            anchors.margins: AppTheme.spacing8
                                            text: previewOption.modelData
                                            textFormat: Text.PlainText
                                            color: previewOption.first
                                                   ? AppTheme.stormText : AppTheme.stormTextSecondary
                                            font.pixelSize: AppTheme.textBody
                                            wrapMode: Text.Wrap
                                        }
                                    }
                                }
                                Label {
                                    objectName: "pollPreviewPlaceholder"
                                    visible: root.previewAnswers.length === 0
                                    text: qsTr("Options appear here as you type them.")
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    wrapMode: Text.WordWrap
                                    Layout.fillWidth: true
                                }
                            }

                            Item { Layout.fillHeight: true }

                            Label {
                                objectName: "pollPreviewVoteLine"
                                text: undisclosedSwitch.checked
                                      ? qsTr("0 votes · anonymous")
                                      : qsTr("0 votes")
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                            }
                        }
                    }
                }
            }
        }

        Label {
            objectName: "pollSendError"
            Layout.fillWidth: true
            visible: root.sendFailed
            text: qsTr("The poll was not sent. Your question and answers are "
                       + "still here, so you can try again.")
            color: AppTheme.stormDanger
            wrapMode: Text.Wrap
        }

        GridLayout {
            id: pollActions
            Layout.fillWidth: true
            Layout.topMargin: AppTheme.spacing8
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            // Large text on a narrow window cannot fit both buttons on one row.
            readonly property bool stacked: cancelPollButton.implicitWidth + submitPollButton.implicitWidth
                                            + columnSpacing > width
            columns: stacked ? 1 : 3
            Item { Layout.fillWidth: true; visible: !pollActions.stacked }
            AppButton {
                id: cancelPollButton
                Layout.fillWidth: pollActions.stacked
                storm: true
                objectName: "createPollCancelButton"
                text: qsTr("Cancel")
                enabled: !root.sending
                onClicked: root.maybeClose()
            }
            AppButton {
                id: submitPollButton
                Layout.fillWidth: pollActions.stacked
                storm: true
                objectName: "createPollSubmitButton"
                kind: "primary"
                text: root.sending ? qsTr("Sending…") : qsTr("Send poll")
                enabled: root.formValid && !root.sending
                Accessible.name: qsTr("Send poll")
                onClicked: root.submit()
            }
        }
    }
}
