import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "automationDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(640, parent ? parent.width - AppTheme.spacing24 * 2 : 640)
    height: Math.min(700, parent ? parent.height - AppTheme.spacing24 * 2 : 700)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var automation:
        typeof app !== "undefined" && app ? app.automation : null
    property string action: "reply"
    function openPanel() { root.open() }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("Automation rules")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            Item { Layout.fillWidth: true }
            Label {
                text: qsTr("Paused")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
            }
            AppSwitch {
                objectName: "automationPausedSwitch"
                checked: root.automation ? root.automation.paused : false
                onToggled: if (root.automation)
                    root.automation.paused = !root.automation.paused
                Accessible.name: qsTr("Pause automation rules")
            }
            IconButton {
                storm: true
                iconName: "close"
                size: "sm"
                Accessible.name: qsTr("Close")
                onClicked: root.close()
            }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
            text: qsTr("Rules only add a local mark to a message you received. They cannot send, redact, invite or contact another service. Everything here stays on this device.")
        }
        Label {
            Layout.fillWidth: true
            visible: root.automation && root.automation.error !== ""
            text: root.automation ? root.automation.error : ""
            color: AppTheme.danger
            wrapMode: Text.WordWrap
        }
        GridLayout {
            Layout.fillWidth: true
            columns: 3
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            Label { text: qsTr("Name"); color: AppTheme.stormText }
            TextField {
                id: ruleName
                objectName: "automationRuleName"
                Layout.fillWidth: true
                placeholderText: qsTr("Bugs to follow up")
            }
            Item { Layout.preferredWidth: 0 }
            Label { text: qsTr("Look for"); color: AppTheme.stormText }
            TextField {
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
        }
        RowLayout {
            Layout.fillWidth: true
            AppButton {
                objectName: "automationAddRule"
                storm: true
                text: qsTr("Add rule")
                enabled: root.automation
                         && ruleName.text.trim().length > 0
                         && ruleContains.text.trim().length > 0
                onClicked: {
                    if (!root.automation) return
                    if (root.automation.addRule(ruleName.text, ruleContains.text,
                                                "", root.action) !== "") {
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
                font.pixelSize: AppTheme.textMeta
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
            ScrollBar.vertical: ScrollBar { }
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
                            font.pixelSize: AppTheme.textMeta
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
            TextField {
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
                enabled: ruleContains.text.trim().length > 0
                         && sampleBody.text.length > 0
                onClicked: {
                    if (!root.automation) return
                    var answer = root.automation.previewRule(
                        ruleContains.text, "", root.action, "", sampleBody.text)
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
            font.pixelSize: AppTheme.textMeta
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
            ScrollBar.vertical: ScrollBar { }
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
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideRight
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.automation && root.automation.runLog.length === 0
            text: qsTr("No rule has run yet.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }
    }
}
