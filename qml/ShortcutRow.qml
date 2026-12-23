import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

GridLayout {
    id: row

    property bool compact: false

    columns: row.compact ? 1 : 2
    rowSpacing: AppTheme.spacing4
    columnSpacing: AppTheme.spacing12

    property string actionId: ""
    property string description: ""
    property string currentSequence: ""
    property string defaultSequence: ""
    property bool isDefault: true
    property string conflictsWith: ""
    property string shadowNote: ""
    property string overlapNote: ""
    readonly property string usageHelp: {
        switch (actionId) {
        case "timeline.jumpToRepliedMessage":
            return qsTr("Works only when the selected message is a reply. Jumps to the message it quotes.")
        case "timeline.showReplies":
            return qsTr("Opens the loaded replies to the selected message. In Settings → Chat → Replying, you can skip the popup for a single reply or select the destination after jumping.")
        case "call.pushToTalk":
            return app.globalShortcuts && app.globalShortcuts.desktopOwnsKeys
                ? qsTr("From other windows, a key without Ctrl, Alt or Super works best.")
                : ""
        default:
            return ""
        }
    }

    property bool capturing: false
    property string captureError: ""
    property string captureChord: ""
    property bool captureArmed: false
    readonly property bool twoChordCapture: !!app.shortcuts
        && app.shortcuts.allowsTwoChordSequence(row.actionId)

    readonly property bool canBeGlobal: !!app.globalShortcuts
        && app.globalShortcuts.available
        && app.globalShortcuts.eligible(row.actionId)
    readonly property bool isGlobal: {
        if (!row.canBeGlobal)
            return false
        var _rev = app.globalShortcuts.revision
        return app.globalShortcuts.isGlobal(row.actionId)
    }
    readonly property string globalNote: {
        if (!row.canBeGlobal)
            return ""
        var _rev = app.globalShortcuts.revision
        return app.globalShortcuts.noteFor(row.actionId)
    }

    readonly property string desktopKey: {
        if (!row.canBeGlobal)
            return ""
        var _rev = app.globalShortcuts.revision
        return app.globalShortcuts.desktopKeyFor(row.actionId)
    }
    readonly property bool offersDesktopSettings: {
        if (!row.canBeGlobal)
            return false
        var _rev = app.globalShortcuts.revision
        return app.globalShortcuts.canConfigure
            && app.globalShortcuts.needsDesktopKey(row.actionId)
    }

    readonly property string globalHint: {
        if (!row.canBeGlobal)
            return ""
        var _rev = app.globalShortcuts.revision
        return app.globalShortcuts.hintFor(row.actionId)
    }

    objectName: "shortcutRow_" + actionId

    onCapturingChanged: {
        if (app.globalShortcuts)
            app.globalShortcuts.setCapturing(row, row.capturing)
    }

    function beginCapture() {
        row.captureError = ""
        row.captureChord = ""
        row.captureArmed = false
        row.capturing = true
        captureSink.forceActiveFocus()
        row.revealInFlickable(chip)
    }
    function endCapture() {
        captureChordTimer.stop()
        row.capturing = false
        row.captureError = ""
        row.captureChord = ""
        row.captureArmed = false
    }
    function commitCapture(sequence) {
        var err = app.shortcuts.setBinding(row.actionId, sequence)
        if (err !== "") {
            row.captureError = err
            return false
        }
        row.captureError = ""
        row.finishCapture()
        return true
    }
    Timer {
        id: captureChordTimer
        interval: 500
        onTriggered: {
            var pending = row.captureChord
            row.captureArmed = false
            row.captureChord = ""
            if (pending !== "")
                row.commitCapture(pending)
        }
    }

    // A capture that ends by the user's own act (Escape, a stored chord,
    // Cancel) hands focus back to the Change button; the zero-size sink must
    // not keep it, or the next Tab presses land on nothing visible. Focus
    // loss and leaving the page use endCapture() alone and never steal focus.
    function finishCapture() {
        row.endCapture()
        changeButton.forceActiveFocus()
    }

    function revealInFlickable(item) {
        var f = item.parent
        while (f && !(f.contentItem !== undefined && f.contentY !== undefined
                      && f.contentHeight !== undefined))
            f = f.parent
        if (!f)
            return
        var m = AppTheme.spacing12
        var top = item.mapToItem(f.contentItem, 0, 0).y
        var bottom = top + item.height
        if (top - m < f.contentY)
            f.contentY = top - m
        else if (bottom + m > f.contentY + f.height)
            f.contentY = bottom + m - f.height
        f.returnToBounds()
    }

    // A click anywhere outside this row's controls abandons a capture: blank
    // space and sidebar buttons take no focus, so onActiveFocusChanged alone
    // never sees them. A TapHandler on the window does NOT work for this: it
    // never fires when the click lands on an item that accepts the press (an
    // ItemDelegate, a Flickable's content), which is most of Settings. So,
    // while capturing, a window-sized MouseArea sits above everything, ends
    // the capture on the press and then declines it, letting the click reach
    // whatever was under it. A press inside this row's own controls is left
    // alone, or Cancel would end the capture and then re-arm it. Leaving the
    // page hides the row, which ends it too.
    onVisibleChanged: if (!visible && row.capturing) row.endCapture()
    MouseArea {
        id: outsideCatcher
        objectName: "shortcutOutsideCatcher_" + row.actionId
        parent: row.Window.window ? row.Window.window.contentItem : row
        width: parent ? parent.width : 0
        height: parent ? parent.height : 0
        z: 1000000
        visible: row.capturing
        enabled: row.capturing
        acceptedButtons: Qt.AllButtons
        onPressed: (mouse) => {
            var p = mapToItem(controlGroup, mouse.x, mouse.y)
            var inside = controlGroup.contains(p)
            if (!inside)
                row.endCapture()
            mouse.accepted = false
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        Layout.fillHeight: false
        Layout.topMargin: AppTheme.spacing4
        Layout.bottomMargin: AppTheme.spacing4
        spacing: 2
        Label {
            objectName: "shortcutName_" + row.actionId
            Layout.fillWidth: true
            text: row.description
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            wrapMode: Text.WordWrap
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
        }
        Loader {
            Layout.fillWidth: true
            active: row.usageHelp !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutUsageHelp_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                text: row.usageHelp
                color: AppTheme.settingsText
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.conflictsWith !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutConflict_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                text: row.conflictsWith
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.conflictsWith === "" && row.overlapNote !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutOverlap_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                text: row.overlapNote
                color: AppTheme.warning
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.conflictsWith === "" && row.shadowNote !== ""
            visible: active
            sourceComponent: Label {
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                objectName: "shortcutShadow_" + row.actionId
                text: row.shadowNote
                color: AppTheme.settingsText
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.conflictsWith === "" && row.currentSequence !== ""
                    && app.shortcuts.yieldsToTyping(row.currentSequence)
            visible: active
            sourceComponent: Label {
                objectName: "shortcutTypingHint_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                text: qsTr("Works only while you are not typing in a text field.")
                color: AppTheme.settingsText
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.globalNote !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutGlobalNote_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: row.globalNote
                color: AppTheme.warning
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.globalHint !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutGlobalHint_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: row.globalHint
                color: AppTheme.settingsText
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            active: row.offersDesktopSettings
            visible: active
            sourceComponent: SettingsButton {
                objectName: "shortcutDesktopSettings_" + row.actionId
                size: "sm"
                text: qsTr("Open your desktop's shortcut settings")
                onClicked: app.globalShortcuts.configure()
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.desktopKey !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutDesktopKey_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: qsTr("From other windows your desktop uses: %1").arg(row.desktopKey)
                color: AppTheme.settingsText
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Loader {
            Layout.fillWidth: true
            active: row.captureError !== ""
            visible: active
            sourceComponent: Label {
                objectName: "shortcutCaptureError_" + row.actionId
                width: parent ? parent.width : implicitWidth
                wrapMode: Text.WordWrap
                text: row.captureError
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
    }

    RowLayout {
        id: controlGroup
        spacing: AppTheme.spacing12
        Layout.minimumHeight: AppTheme.scaled(36)
        Layout.alignment: row.compact ? Qt.AlignLeft | Qt.AlignVCenter
                                      : Qt.AlignRight | Qt.AlignVCenter

        Loader {
            active: row.canBeGlobal
            visible: active
            sourceComponent: SettingsSwitch {
                objectName: "shortcutGlobal_" + row.actionId
                text: qsTr("Global")
                font.pixelSize: AppTheme.textMeta
                checked: row.isGlobal
                onToggled: app.globalShortcuts.setGlobal(row.actionId, checked)
                Accessible.description:
                    qsTr("Use %1 from any window").arg(row.description)
            }
        }

        Rectangle {
            id: chip
            objectName: "shortcutChip_" + row.actionId
            Layout.preferredWidth: Math.max(AppTheme.scaled(32), chipLabel.implicitWidth
                                            + AppTheme.spacing8 * 2)
            Layout.preferredHeight: AppTheme.scaled(28)
            radius: AppTheme.radiusSm
            color: row.capturing ? AppTheme.stormSelection : "transparent"
            border.width: row.capturing ? 2
                        : row.currentSequence !== "" || row.conflictsWith !== "" ? 1 : 0
            border.color: row.capturing ? AppTheme.switchOnEdge
                        : row.conflictsWith !== "" ? AppTheme.stormDanger
                                                   : AppTheme.settingsControlEdge
            Label {
                id: chipLabel
                objectName: "shortcutChipLabel_" + row.actionId
                anchors.centerIn: parent
                text: row.capturing
                      ? (row.captureArmed
                         ? app.shortcuts.displayText(row.captureChord) + "…"
                         : qsTr("Press a key or combination…"))
                      : (row.currentSequence !== ""
                         ? app.shortcuts.displayText(row.currentSequence)
                         : qsTr("Not set"))
                color: row.capturing || row.currentSequence !== ""
                       ? AppTheme.stormText : AppTheme.settingsText
                font.pixelSize: AppTheme.textMeta
                font.family: AppTheme.monoFont
            }
        }

        Item {
            id: captureSink
            objectName: "shortcutCaptureSink_" + row.actionId
            width: 0
            height: 0
            focus: false
            activeFocusOnTab: false

            Keys.onShortcutOverride: (event) => {
                if (row.capturing)
                    event.accepted = true
            }
            Keys.onPressed: (event) => {
                if (!row.capturing) {
                    event.accepted = false
                    return
                }
                event.accepted = true
                if (event.isAutoRepeat)
                    return
                if (event.key === Qt.Key_Escape
                        && !(event.modifiers === Qt.NoModifier
                             && app.shortcuts.allowsEscape(row.actionId))) {
                    row.finishCapture()
                    return
                }
                var seq = app.shortcuts.sequenceFromKeyEvent(event.key,
                                                             event.modifiers)
                if (seq === "")
                    return
                if (row.twoChordCapture) {
                    if (row.captureArmed) {
                        var full = row.captureChord + ", " + seq
                        captureChordTimer.stop()
                        row.captureArmed = false
                        row.captureChord = ""
                        row.commitCapture(full)
                        return
                    }
                    row.captureChord = seq
                    row.captureArmed = true
                    captureChordTimer.restart()
                    return
                }
                row.commitCapture(seq)
            }
            onActiveFocusChanged: {
                if (!activeFocus)
                    row.endCapture()
            }
        }

        SettingsButton {
            id: changeButton
            kind: "ghost"
            size: "sm"
            objectName: "shortcutChange_" + row.actionId
            text: row.capturing ? qsTr("Cancel") : qsTr("Change")
            onClicked: row.capturing ? row.finishCapture() : row.beginCapture()
            onActiveFocusChanged: if (activeFocus) row.revealInFlickable(changeButton)
            Accessible.description: row.capturing
                ? qsTr("Cancel capturing a new shortcut for %1").arg(row.description)
                : qsTr("Capture a new shortcut for %1").arg(row.description)
        }
        SettingsButton {
            size: "sm"
            id: resetButton
            kind: "ghost"
            objectName: "shortcutReset_" + row.actionId
            visible: !row.isDefault
            onActiveFocusChanged: if (activeFocus) row.revealInFlickable(resetButton)
            text: qsTr("Reset")
            onClicked: {
                row.captureError = ""
                row.endCapture()
                row.captureError = app.shortcuts.resetToDefault(row.actionId)
            }
            Accessible.description: qsTr("Reset %1 to %2")
                .arg(row.description).arg(app.shortcuts.displayText(row.defaultSequence))
        }
    }
}
