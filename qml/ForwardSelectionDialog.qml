import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "forwardSelectionDialog"
    title: qsTr("Forward %n message(s)", "", app.forward.selectedCount)

    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: sending && !stopping ? Popup.NoAutoClose : Popup.CloseOnEscape
    property bool rangeSelection: false
    property bool submitted: false
    // The screen lock hides this dialog and brings it back, so a forward that
    // is still running can be stopped afterwards (AppController).
    property bool lockPreserveDraft: true
    property bool lockHidden: false
    readonly property bool lockRequestActive: !closesItself
        && (sending || finished || app.forward.selectedCount > 0)
    onLockHiddenChanged: if (!lockHidden && !visible) leave()
    onOpened: (picking ? filterField : sending ? stopButton : dismissButton)
              .forceActiveFocus()
    onClosed: if (!lockHidden) leave()
    function leave() {
        submitted = false
        const ended = finished || sending
        if (sending)
            app.forward.settleInBackground()
        if (rangeSelection || ended) {
            rangeSelection = false
            app.forward.cancelSelecting()
        }
    }
    parent: Overlay.overlay
    // Fixed while picking, so choosing a room never moves the rows under the pointer.
    readonly property real wantedHeight: picking ? AppTheme.scaled(620) : implicitHeight
    width: Math.min(480, parent ? parent.width - AppTheme.spacing24 * 2 : 480)
    height: Math.min(wantedHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : wantedHeight)

    property var targets: []
    property string filter: ""

    readonly property bool sending: app.forward.busy
    readonly property bool finished:
        app.forward.progressTotal > 0
        && app.forward.progressDone >= app.forward.progressTotal
    readonly property bool picking: !sending && !finished
    readonly property bool closesItself: submitted && !sending && finished
        && app.settings?.autoCloseSuccessfulForward === true
        && app.forward.failureCount === 0 && app.forward.unconfirmedCount === 0
    property bool stopping: false
    onSendingChanged: if (!sending) stopping = false
    readonly property var blocked: visible && picking ? app.forward.blockedMessages : []
    readonly property bool nothingToSend:
        blocked.length > 0 && blocked.length >= app.forward.selectedCount
    property bool blockedOpen: false
    readonly property bool shortPanel:
        picking && parent !== null && parent.height > 0 && parent.height < 470
    // A short window has no room for both lists.
    readonly property bool roomsHidden:
        shortPanel && blockedOpen && blocked.length > 0

    function openDialog() {
        targets = []
        filter = ""
        filterField.text = ""
        submitted = false
        pickerKeys.resetHighlight()
        app.forward.setForwardMode(app.settings?.forwardWithSenderByDefault === true
                                   ? "context" : "content")
        open()
        blockedOpen = nothingToSend
    }

    function sendTo(destinations) {
        if (!root.visible || submitted || sending || finished
                || nothingToSend || !app.forward.selectionActive || destinations.length === 0)
            return
        if (destinations.some(target => !destList.model.canForwardTo(target.roomId)))
            return
        submitted = true
        app.forward.sendSelection(destinations)
    }

    function stop() {
        if (!sending || stopping)
            return
        stopping = true
        app.forward.cancelSending()
    }

    function dismiss() {
        if (!sending || stopping)
            root.close()
    }

    Connections {
        target: app.forward
        ignoreUnknownSignals: true
        function onChanged() {
            if (root.visible && root.closesItself)
                root.close()
        }
    }

    ForwardRoomPickerKeys {
        id: pickerKeys
        parent: root.background
        list: destList
        searchField: filterField
        ready: root.visible && !root.submitted && !root.sending && !root.finished
        canToggle: true
        hasCheckedRecipients: root.targets.length > 0
        handlesDismiss: root.visible
        onDismissRequested: root.dismiss()
        onToggleRequested: (roomId) => root.toggleTarget(roomId)
        onActivated: (roomId) => {
            if (root.targets.length > 0)
                root.sendTo(root.targets)
            else if (roomId !== "")
                root.sendTo([{ roomId: roomId, threadRootId: "" }])
        }
    }

    function isChosen(roomId) {
        for (var i = 0; i < targets.length; ++i) {
            if (targets[i].roomId === roomId)
                return true
        }
        return false
    }
    function toggleTarget(roomId) {
        var next = []
        var removed = false
        for (var i = 0; i < targets.length; ++i) {
            if (targets[i].roomId === roomId) {
                removed = true
                continue
            }
            next.push(targets[i])
        }
        if (!removed)
            next.push({ roomId: roomId, threadRootId: "" })
        targets = next
    }

    ForwardRoomLabels {
        id: roomLabels
        rooms: destList.model
    }


    contentItem: ColumnLayout {
        Keys.onShortcutOverride: (event) => {
            if (pickerKeys.claims(event, false))
                event.accepted = true
        }
        Keys.onPressed: (event) => pickerKeys.handle(event, false)
        spacing: root.shortPanel ? AppTheme.spacing8 : AppTheme.spacing12

        Label {
            Layout.fillWidth: true
            visible: root.rangeSelection && !app.forward.selectionActive
                     && app.forward.error.length > 0
            text: visible ? app.forward.error : ""
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
        }

        ColumnLayout {
            objectName: "forwardBlockedNotice"
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            visible: root.blocked.length > 0

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing6
                Icon {
                    name: "info"
                    size: 16
                    color: AppTheme.stormTextMuted
                }
                Label {
                    id: blockedLabel
                    objectName: "forwardBlockedLabel"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: root.nothingToSend
                          ? qsTr("None of these messages can be forwarded")
                          : qsTr("%n message(s) can't be forwarded", "",
                                 root.blocked.length)
                    color: root.nothingToSend ? AppTheme.stormText
                                              : AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                }
                AppButton {
                    objectName: "forwardBlockedToggle"
                    storm: true
                    size: "sm"
                    minWidth: 0
                    kind: "ghost"
                    text: root.blockedOpen ? qsTr("Hide") : qsTr("Show")
                    Accessible.description: blockedLabel.text
                    onClicked: root.blockedOpen = !root.blockedOpen
                }
            }
            ForwardProblemList {
                objectName: "forwardBlockedList"
                Layout.fillWidth: true
                visible: root.blockedOpen
                maximumHeight: root.shortPanel ? 80 : 150
                model: root.blockedOpen ? root.blocked : []
            }
        }

        // Including context is an explicit choice that says what it discloses:
        // the sender and source room name go to recipients who may not be in
        // that room.
        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            visible: root.picking
            SegmentedControl {
                objectName: "forwardModeControl"
                Layout.fillWidth: true
                storm: true
                dense: true
                fitWidth: true
                wrap: true
                model: [
                    { value: "content", label: qsTr("Just the message") },
                    { value: "context", label: qsTr("With original sender") },
                ]
                current: app.forward.forwardMode
                onActivated: (value) => app.forward.setForwardMode(value)
            }
            Label {
                objectName: "forwardModeHint"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: app.forward.forwardMode === "context"
                      ? (app.forward.sourceAllowsLink
                         ? qsTr("Everyone in the rooms you pick will see the "
                                + "sender, this room, the time and a link to "
                                + "the original message.")
                         : qsTr("Everyone in the rooms you pick will see the "
                                + "sender, this room and the time."))
                      : qsTr("A clean copy, with nothing identifying where it "
                             + "came from.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
            }
        }

        AppTextField {
            id: filterField
            objectName: "forwardDestinationSearchField"
            Keys.forwardTo: [pickerKeys]
            storm: true
            searchIcon: true
            clearButton: true
            Layout.fillWidth: true
            visible: root.picking
            placeholderText: qsTr("Search rooms…")
            Accessible.name: qsTr("Search rooms")
            onTextChanged: root.filter = text
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: 240
            Layout.minimumHeight: root.shortPanel ? 36 : 80
            visible: root.picking && !root.roomsHidden

            ListView {
                id: destList
                objectName: "forwardDestinationList"
                anchors.fill: parent
                clip: true
                keyNavigationEnabled: false
                currentIndex: -1
                Keys.forwardTo: [pickerKeys]
                model: RoomPickerModel {
                    sourceModel: app.allRooms
                    query: root.filter
                    onQueryChanged: pickerKeys.resetHighlight()
                }
                ScrollBar.vertical: AppScrollBar {}
                SmoothWheelArea {}
                delegate: ForwardRoomRow {
                    labels: roomLabels
                    width: ListView.view.width
                    activeFocusOnTab: visible
                    Keys.forwardTo: [pickerKeys]
                    selectable: true
                    chosen: root.isChosen(roomId)
                    pointed: pickerKeys.pointerIsOn(index, roomId)
                    highlighted: visualFocus || pickerKeys.highlightedRoomId === roomId
                    onActiveFocusChanged: {
                        if (activeFocus) {
                            pickerKeys.highlight(index)
                            destList.positionViewAtIndex(index, ListView.Contain)
                        }
                    }
                    onClicked: root.toggleTarget(roomId)
                }
            }

            Label {
                objectName: "forwardNoMatchLabel"
                anchors.centerIn: parent
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                visible: destList.contentHeight <= 0
                         && (root.filter !== "" || destList.count > 0)
                text: qsTr("No rooms match")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing6
            visible: root.picking && !root.roomsHidden && root.targets.length > 0

            Rectangle {
                Layout.fillWidth: true
                implicitHeight: 1
                color: AppTheme.stormBorder
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Label {
                    objectName: "forwardChosenCount"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    wrapMode: Text.Wrap
                    text: qsTr("%n room(s) selected", "", root.targets.length)
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                }
                AppButton {
                    objectName: "forwardClearSelection"
                    storm: true
                    size: "sm"
                    text: qsTr("Clear selection")
                    kind: "ghost"
                    onClicked: root.targets = []
                }
            }

            Flickable {
                id: chipFlick
                objectName: "forwardChipArea"
                Layout.fillWidth: true
                // Two rows of chips; more scroll.
                Layout.preferredHeight: Math.min(chipFlow.implicitHeight,
                                                 2 * chipFlow.chipHeight + chipFlow.spacing)
                visible: !root.shortPanel
                contentWidth: width
                contentHeight: chipFlow.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: AppScrollBar {}
                SmoothWheelArea {}
                onContentHeightChanged: contentY = Math.max(0, contentHeight - height)
                onHeightChanged: contentY = Math.max(0, contentHeight - height)

                Flow {
                    id: chipFlow
                    width: chipFlick.width
                    spacing: AppTheme.spacing6
                    readonly property int chipHeight:
                        Math.max(26, Math.ceil(chipMetrics.lineSpacing) + AppTheme.spacing8)
                    FontMetrics {
                        id: chipMetrics
                        font.family: AppTheme.menuFont
                        font.pixelSize: AppTheme.settingsHintSize
                    }
                    Repeater {
                        model: root.targets
                        delegate: Rectangle {
                            id: chip
                            required property var modelData
                            required property int index
                            objectName: "forwardChip_" + index
                            readonly property string roomId: modelData.roomId
                            readonly property var room:
                                destList.model.revision >= 0
                                ? destList.model.room(roomId) : ({})
                            // Left or removed since it was picked: Send refuses it.
                            readonly property bool gone: room.roomId === undefined
                            readonly property string detail: roomLabels.detail(roomId)
                            readonly property string title:
                                roomLabels.title(roomId, room.name)
                            readonly property string label:
                                gone ? qsTr("Room unavailable")
                                : destList.model.roomsNamedLike(roomId).length > 0
                                  ? roomLabels.fullName(title, detail) : title
                            radius: AppTheme.radiusPill
                            color: AppTheme.stormSelection
                            border.width: 1
                            border.color: gone ? AppTheme.stormDangerBorder
                                               : AppTheme.stormBorderStrong
                            width: Math.min(chipRow.implicitWidth + AppTheme.spacing4 * 2,
                                            chipFlow.width)
                            height: chipFlow.chipHeight
                            RowLayout {
                                id: chipRow
                                anchors.fill: parent
                                anchors.leftMargin: AppTheme.spacing4
                                anchors.rightMargin: AppTheme.spacing4
                                spacing: AppTheme.spacing4
                                Avatar {
                                    size: 18
                                    mxc: chip.room.avatarUrl || ""
                                    name: chip.title
                                    colorKey: chip.room.identityColorKey || chip.roomId
                                    circle: chip.room.isDirect === true
                                    squareRadius: AppTheme.radiusSm
                                }
                                Label {
                                    objectName: "forwardChipLabel"
                                    Layout.fillWidth: true
                                    Layout.maximumWidth: 200
                                    textFormat: Text.PlainText
                                    text: chip.label
                                    horizontalAlignment: Text.AlignLeft
                                    color: chip.gone ? AppTheme.stormDanger : AppTheme.stormText
                                    font.family: AppTheme.menuFont
                                    font.pixelSize: AppTheme.settingsHintSize
                                    font.weight: AppTheme.weightMedium
                                    elide: Label.ElideRight
                                }
                                IconButton {
                                    objectName: "forwardChipRemove_" + chip.index
                                    storm: true
                                    implicitWidth: 18
                                    implicitHeight: 18
                                    radius: AppTheme.radiusPill
                                    iconName: "close"
                                    iconSize: 12
                                    Accessible.name:
                                        qsTr("Remove %1").arg(chip.gone ? chip.label
                                            : roomLabels.fullName(chip.title, chip.detail))
                                    onClicked: {
                                        filterField.forceActiveFocus()
                                        root.toggleTarget(chip.roomId)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: !root.picking

            AppProgressBar {
                objectName: "forwardProgress"
                Layout.fillWidth: true
                visible: root.sending
                to: Math.max(1, app.forward.progressTotal)
                value: app.forward.progressDone
                Accessible.name: progressLabel.text
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Icon {
                    visible: root.finished
                    Layout.alignment: Qt.AlignTop
                    name: app.forward.failureCount > 0 ? "error"
                        : app.forward.unconfirmedCount > 0 ? "warning" : "check_circle"
                    size: 18
                    color: app.forward.failureCount > 0 ? AppTheme.stormDanger
                         : app.forward.unconfirmedCount > 0 ? AppTheme.warning
                         : AppTheme.stormSuccess
                }
                Label {
                    id: progressLabel
                    Layout.fillWidth: true
                    text: root.stopping
                          ? qsTr("Finishing the copies already on their way…")
                          : root.sending
                          ? qsTr("Sending %1 of %2…").arg(app.forward.progressDone)
                                .arg(app.forward.progressTotal)
                          : (app.forward.failureCount === 0
                             && app.forward.unconfirmedCount === 0
                             ? qsTr("Sent %n copy(ies).", "",
                                    app.forward.progressTotal)
                             : app.forward.failureCount === 0
                             ? qsTr("%1 of %2 sent.")
                                   .arg(app.forward.progressTotal
                                        - app.forward.unconfirmedCount)
                                   .arg(app.forward.progressTotal)
                             : qsTr("%1 of %2 sent — %n failed.", "",
                                    app.forward.failureCount)
                                   .arg(app.forward.progressTotal
                                        - app.forward.failureCount
                                        - app.forward.unconfirmedCount)
                                   .arg(app.forward.progressTotal))
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    wrapMode: Text.WordWrap
                }
            }
            Label {
                objectName: "forwardUnconfirmedLabel"
                Layout.fillWidth: true
                visible: root.finished && app.forward.unconfirmedCount > 0
                text: qsTr("%n copy(ies) not confirmed — check the room before "
                           + "sending again.", "", app.forward.unconfirmedCount)
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                wrapMode: Text.WordWrap
            }
            ForwardProblemList {
                objectName: "forwardFailureList"
                Layout.fillWidth: true
                Layout.fillHeight: true
                visible: count > 0
                labels: roomLabels
                messageColor: AppTheme.stormDanger
                // A long run settles copies one by one; list them once it ends.
                model: root.finished ? app.forward.failures : []
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                id: dismissButton
                objectName: "forwardDismissButton"
                storm: true
                visible: !root.sending || root.stopping
                text: root.stopping ? qsTr("Close")
                    : root.finished ? qsTr("Done") : qsTr("Cancel")
                onClicked: root.dismiss()
            }
            AppButton {
                id: stopButton
                objectName: "forwardStopButton"
                storm: true
                visible: root.sending
                enabled: !root.stopping
                text: root.stopping ? qsTr("Stopping…") : qsTr("Stop")
                onClicked: root.stop()
            }
            AppButton {
                objectName: "forwardRetryButton"
                storm: true
                visible: root.finished && app.forward.selectionActive
                         && app.forward.retryableCount > 0
                text: qsTr("Retry failed")
                kind: "primary"
                onClicked: app.forward.retryFailures()
            }
            AppButton {
                storm: true
                objectName: "forwardSendButton"
                visible: root.picking
                text: qsTr("Send")
                kind: "primary"
                enabled: root.targets.length > 0 && !root.nothingToSend
                         && app.forward.selectedCount > 0
                onClicked: root.sendTo(root.targets)
            }
        }
    }
}
