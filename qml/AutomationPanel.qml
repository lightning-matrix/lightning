import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "automationDialog"
    title: qsTr("Automation rules")
    showClose: true
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(640, parent ? parent.width - AppTheme.spacing24 * 2 : 640)
    height: Math.min(700, parent ? parent.height - AppTheme.spacing24 * 2 : 700)

    readonly property var automation:
        typeof app !== "undefined" && app ? app.automation : null
    property string action: "reply"
    property string roomScope: "any"
    readonly property string currentRoomId:
        typeof app !== "undefined" && app ? (app.currentRoomId || "") : ""
    readonly property string scopedRoomId:
        root.roomScope === "current" ? root.currentRoomId : ""
    readonly property bool scopeAvailable:
        root.roomScope !== "current" || root.currentRoomId !== ""
    // findRoom() is a Q_INVOKABLE invisible to bindings; bump a revision on
    // room-list changes so name-dependent bindings re-evaluate.
    property int roomListRevision: 0
    Connections {
        target: typeof app !== "undefined" && app ? (app.roomList || null) : null
        function onDataChanged() { root.roomListRevision++ }
        function onModelReset() { root.roomListRevision++ }
        function onRowsInserted() { root.roomListRevision++ }
    }
    function openPanel() { root.roomScope = "any"; root.open() }
    function roomNameFor(roomId) {
        if (!roomId)
            return qsTr("Any room")
        if (typeof app !== "undefined" && app && app.roomList
                && typeof app.roomList.findRoom === "function") {
            var room = app.roomList.findRoom(roomId)
            if (room && room.name)
                return room.name
        }
        return roomId
    }


    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            AppSwitch {
                objectName: "automationPausedSwitch"
                checked: root.automation ? root.automation.paused : false
                onToggled: if (root.automation)
                    root.automation.paused = !root.automation.paused
                Accessible.name: qsTr("Pause automation rules")
            }
            Label {
                text: qsTr("Paused")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.settingsOptionSize
            }
            Item { Layout.fillWidth: true }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Rules only add a local mark to a message you received. They cannot send, redact, invite or contact another service. Everything here stays on this device.")
        }
        Label {
            Layout.fillWidth: true
            visible: root.automation && root.automation.error !== ""
            text: root.automation ? root.automation.error : ""
            color: AppTheme.stormDanger
            wrapMode: Text.WordWrap
        }
        GridLayout {
            Layout.fillWidth: true
            columns: 3
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            Label { text: qsTr("Name"); color: AppTheme.stormText }
            AppTextField {
                storm: true
                id: ruleName
                objectName: "automationRuleName"
                Layout.fillWidth: true
                placeholderText: qsTr("Bugs to follow up")
            }
            Item { Layout.preferredWidth: 0 }
            Label { text: qsTr("Look for"); color: AppTheme.stormText }
            AppTextField {
                storm: true
                id: ruleContains
                objectName: "automationRuleContains"
                Layout.fillWidth: true
                placeholderText: qsTr("Text every matching message contains")
            }
            Item { Layout.preferredWidth: 0 }
            Label { text: qsTr("Mark as"); color: AppTheme.stormText }
            SegmentedControl {
                objectName: "automationRuleAction"
                storm: true
                dense: true
                Layout.fillWidth: true
                model: [
                    { value: "reply", label: qsTr("Needs reply") },
                    { value: "waiting", label: qsTr("Waiting") }
                ]
                current: root.action
                onActivated: (value) => { root.action = value }
            }
            Item { Layout.preferredWidth: 0 }
            Label { text: qsTr("Room"); color: AppTheme.stormText }
            SegmentedControl {
                objectName: "automationRuleRoomScope"
                storm: true
                dense: true
                Layout.fillWidth: true
                model: {
                    var _rev = root.roomListRevision
                    return [
                        { value: "any", label: qsTr("Any room") },
                        { value: "current",
                          label: root.currentRoomId !== ""
                                 ? qsTr("This room (%1)")
                                       .arg(root.roomNameFor(root.currentRoomId))
                                 : qsTr("This room"),
                          enabled: root.currentRoomId !== "" }
                    ]
                }
                current: root.roomScope
                onActivated: (value) => { root.roomScope = value }
            }
            Item { Layout.preferredWidth: 0 }
        }
        RowLayout {
            Layout.fillWidth: true
            AppButton {
                objectName: "automationAddRule"
                storm: true
                text: qsTr("Add rule")
                enabled: root.automation
                         && root.scopeAvailable
                         && ruleName.text.trim().length > 0
                         && ruleContains.text.trim().length > 0
                onClicked: {
                    if (!root.automation) return
                    if (root.automation.addRule(ruleName.text, ruleContains.text,
                                                root.scopedRoomId, root.action) !== "") {
                        ruleName.text = ""
                        ruleContains.text = ""
                    }
                }
            }
            Item { Layout.fillWidth: true }
            Label {
                text: root.automation
                      ? qsTr("%1 of 50 rules").arg(root.automation.rules.length)
                      : ""
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
            }
        }
        Label {
            text: qsTr("Rules")
            color: AppTheme.stormText
            font.weight: AppTheme.weightStrong
        }
        ListView {
            id: rulesList
            objectName: "automationRulesList"
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(150, contentHeight)
            clip: true
            spacing: AppTheme.spacing4
            model: root.automation ? root.automation.rules : []
            ScrollBar.vertical: AppScrollBar { }
            delegate: Rectangle {
                required property var modelData
                width: rulesList.width
                implicitHeight: ruleRow.implicitHeight + AppTheme.spacing8 * 2
                radius: AppTheme.radiusTile
                color: AppTheme.stormInset
                RowLayout {
                    id: ruleRow
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing8
                    spacing: AppTheme.spacing8
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0
                        Label {
                            text: modelData.name
                            textFormat: Text.PlainText
                            color: AppTheme.stormText
                            font.weight: AppTheme.weightStrong
                            elide: Label.ElideRight
                            Layout.fillWidth: true
                        }
                        Label {
                            text: qsTr("Contains “%1”").arg(modelData.contains)
                            textFormat: Text.PlainText
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            elide: Label.ElideRight
                            Layout.fillWidth: true
                        }
                        Label {
                            text: {
                                var _rev = root.roomListRevision
                                return root.roomNameFor(modelData.roomId)
                            }
                            textFormat: Text.PlainText
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            elide: Label.ElideRight
                            Layout.fillWidth: true
                        }
                    }
                    AppButton {
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: modelData.enabled ? qsTr("Disable") : qsTr("Enable")
                        Accessible.name: text + " " + modelData.name
                        onClicked: if (root.automation)
                            root.automation.setRuleEnabled(modelData.id,
                                                           !modelData.enabled)
                    }
                    AppButton {
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        text: qsTr("Remove")
                        Accessible.name: qsTr("Remove rule %1").arg(modelData.name)
                        onClicked: if (root.automation)
                            root.automation.removeRule(modelData.id)
                    }
                }
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.automation && root.automation.rules.length === 0
            text: qsTr("No rules yet. Preview one against a sample message before adding it.")
            color: AppTheme.stormTextMuted
            wrapMode: Text.WordWrap
        }
        Label {
            text: qsTr("Preview against a sample")
            color: AppTheme.stormText
            font.weight: AppTheme.weightStrong
        }
        RowLayout {
            Layout.fillWidth: true
            AppTextField {
                storm: true
                id: sampleBody
                objectName: "automationSampleBody"
                Layout.fillWidth: true
                placeholderText: qsTr("Paste a message to test the text above")
            }
            AppButton {
                objectName: "automationPreviewRule"
                storm: true
                kind: "secondary"
                text: qsTr("Preview")
                enabled: root.scopeAvailable
                         && ruleContains.text.trim().length > 0
                         && sampleBody.text.length > 0
                onClicked: {
                    if (!root.automation) return
                    var answer = root.automation.previewRule(
                        ruleContains.text, root.scopedRoomId, root.action,
                        root.scopedRoomId, sampleBody.text)
                    previewResult.text = answer.reason || ""
                    previewResult.visible = true
                }
            }
        }
        Label {
            id: previewResult
            objectName: "automationPreviewResult"
            visible: false
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }
        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("Run log")
                color: AppTheme.stormText
                font.weight: AppTheme.weightStrong
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "automationClearLog"
                storm: true
                kind: "ghost"
                size: "sm"
                text: qsTr("Clear log")
                visible: root.automation && root.automation.runLog.length > 0
                onClicked: if (root.automation) root.automation.clearLog()
            }
        }
        ListView {
            objectName: "automationRunLog"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 2
            model: root.automation ? root.automation.runLog : []
            ScrollBar.vertical: AppScrollBar { }
            delegate: Label {
                required property var modelData
                width: ListView.view ? ListView.view.width : 0
                text: qsTr("%1: %2 (%3)")
                      .arg(modelData.ruleName)
                      .arg(modelData.action === "waiting"
                           ? qsTr("Waiting") : qsTr("Needs reply"))
                      .arg(modelData.roomId)
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                elide: Label.ElideRight
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.automation && root.automation.runLog.length === 0
            text: qsTr("No rule has run yet.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }
    }
}
