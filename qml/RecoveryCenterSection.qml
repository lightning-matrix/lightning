import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "recoveryCenterSection"

    Layout.fillWidth: true
    spacing: AppTheme.spacing8

    readonly property var center: (typeof app !== "undefined" && app)
                                  ? app.recoveryCenter : null
    readonly property var readiness: root.center ? root.center.readiness : null
    property bool guideOpen: false
    readonly property var readinessRows: [
        { key: "sessionVerified",
          label: qsTr("This session verified") },
        { key: "backupUsable",
          label: qsTr("Backup exists and is usable here") },
        { key: "upload",
          label: qsTr("Local key upload") },
        { key: "otherVerifiedDevice",
          label: qsTr("Another verified session known") }
    ]
    readonly property var actionTargets: ({
        "openVerification": { section: "sessions", anchor: "verificationStatusCard" },
        "openRecoveryKeyEntry": { section: "privacy", anchor: "recoveryEntry" },
        "openBackupSetup": { section: "sessions", anchor: "backupManagementCard" },
        "openBackupProgress": { section: "sessions", anchor: "backupManagementCard" },
        "openCredentialHelp": { section: "privacy", anchor: "privacyStorageFactsCard" }
    })

    // SettingsScreen's SettingsCard is an inline component there and is not
    // visible from this file.
    component SettingsCard: Pane {
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
    }

    signal navigateRequested(string section, string anchor)

    function refresh() {
        if (root.center)
            root.center.refresh()
    }
    function severityTone(severity) {
        return severity === "critical" ? "danger"
             : severity === "warning" ? "warning"
             : "neutral"
    }
    function severityIcon(severity) {
        return severity === "critical" ? "error"
             : severity === "warning" ? "warning"
             : ""
    }
    function knowledgeText(knowledge) {
        if (knowledge === "checking") return qsTr("Checking")
        if (knowledge === "known") return qsTr("Known")
        if (knowledge === "unsupported") return qsTr("Unavailable")
        return qsTr("Unknown")
    }
    function actionText(actionId) {
        if (actionId === "refresh") return qsTr("Check again")
        if (actionId === "openVerification") return qsTr("Verify this session")
        if (actionId === "openRecoveryKeyEntry") return qsTr("Use recovery key")
        if (actionId === "openBackupSetup") return qsTr("Set up key backup")
        if (actionId === "openBackupProgress") return qsTr("View backup progress")
        if (actionId === "openCredentialHelp") return qsTr("Credential help")
        return qsTr("Open")
    }
    function readinessValueText(key, entry) {
        if (!entry)
            return qsTr("Unknown")
        if (key === "upload") {
            if (entry.state === "unknown") return qsTr("Unknown")
            if (entry.state === "nothing") return qsTr("Nothing to back up")
            return qsTr("%1 of %2 keys").arg(entry.backedUp).arg(entry.total)
        }
        if (entry.state === "yes") return qsTr("Yes")
        if (entry.state === "no") return qsTr("No")
        return qsTr("Unknown")
    }
    function checkedText(observedAt) {
        if (!observedAt)
            return ""
        var when = (observedAt instanceof Date) ? observedAt : new Date(observedAt)
        if (isNaN(when.getTime()))
            return ""
        return qsTr("Checked %1").arg(
            Qt.formatDateTime(when, Qt.DefaultLocaleShortDate))
    }
    function activate(actionId) {
        if (actionId === "refresh") {
            root.refresh()
            return
        }
        var target = root.actionTargets[actionId]
        if (target)
            root.navigateRequested(target.section, target.anchor)
    }

    Component.onCompleted: if (visible) root.refresh()
    onVisibleChanged: if (visible && root.center && !root.center.refreshing)
                          root.refresh()

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8

            RowLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: 0
                    text: qsTr("Recovery center")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.settingsOptionSize
                    font.weight: AppTheme.weightStrong
                    Accessible.role: Accessible.StaticText
                    Accessible.name: text
                }
                AppButton {
                    objectName: "recoveryCenterRefresh"
                    Layout.minimumWidth: implicitWidth
                    storm: true
                    size: "sm"
                    text: root.center && root.center.refreshing
                          ? qsTr("Checking…")
                          : qsTr("Check again")
                    Accessible.name: qsTr("Check the recovery state again")
                    onClicked: root.refresh()
                }
            }

            Label {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                wrapMode: Text.WordWrap
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("What this session can check and use for "
                           + "encrypted history. Checking changes nothing; "
                           + "each action opens the existing control.")
            }

            Repeater {
                model: root.center ? root.center : []

                delegate: ColumnLayout {
                    id: issueRow
                    objectName: "recoveryCenterRow_" + issueId
                    required property string issueId
                    required property string severity
                    required property string knowledge
                    required property string label
                    required property string explanation
                    required property string actionId
                    required property var observedAt

                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    spacing: AppTheme.spacing4
                    Accessible.role: Accessible.Grouping
                    Accessible.name: issueRow.label

                    RowLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: AppTheme.spacing8
                        Label {
                            objectName: "recoveryCenterLabel_" + issueRow.issueId
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: 0
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.settingsOptionSize
                            font.weight: AppTheme.weightStrong
                            text: issueRow.label
                            textFormat: Text.PlainText
                            Accessible.role: Accessible.StaticText
                            Accessible.name: text
                        }
                        StatusChip {
                            objectName: "recoveryCenterIndicator_" + issueRow.issueId
                            Layout.minimumWidth: implicitWidth
                            storm: true
                            label: root.knowledgeText(issueRow.knowledge)
                            iconName: root.severityIcon(issueRow.severity)
                            tone: root.severityTone(issueRow.severity)
                        }
                    }
                    Label {
                        objectName: "recoveryCenterExplanation_" + issueRow.issueId
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsHintSize
                        text: issueRow.explanation
                        textFormat: Text.PlainText
                        Accessible.role: Accessible.StaticText
                        Accessible.name: text
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: AppTheme.spacing8
                        Label {
                            objectName: "recoveryCenterChecked_" + issueRow.issueId
                            visible: text.length > 0
                                     && issueRow.knowledge !== "checking"
                                     && issueRow.issueId !== "checkFailed"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: 0
                            wrapMode: Text.WordWrap
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                            text: root.checkedText(issueRow.observedAt)
                        }
                        AppButton {
                            objectName: "recoveryCenterAction_" + issueRow.issueId
                            Layout.minimumWidth: implicitWidth
                            storm: true
                            size: "sm"
                            visible: issueRow.actionId.length > 0
                            text: root.actionText(issueRow.actionId)
                            Accessible.name: text
                            onClicked: root.activate(issueRow.actionId)
                        }
                    }
                }
            }

            ColumnLayout {
                id: readinessGroup
                objectName: "recoveryReadinessGroup"
                visible: root.readiness !== null
                         && root.readiness.observed === true
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: AppTheme.spacing8

                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Readiness")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.settingsOptionSize
                    font.weight: AppTheme.weightStrong
                    Accessible.role: Accessible.StaticText
                    Accessible.name: text
                }

                Repeater {
                    model: root.readinessRows

                    delegate: ColumnLayout {
                        id: readinessRow
                        readonly property var row: modelData
                        readonly property var entry:
                            root.readiness ? root.readiness[row.key] : null
                        objectName: "recoveryReadinessRow_" + row.key

                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: AppTheme.spacing4
                        Accessible.role: Accessible.Grouping
                        Accessible.name: row.label + " "
                                         + root.readinessValueText(
                                               row.key, readinessRow.entry)

                        RowLayout {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            spacing: AppTheme.spacing8
                            Label {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: 0
                                wrapMode: Text.WordWrap
                                color: AppTheme.stormText
                                font.pixelSize: AppTheme.settingsHintSize
                                text: readinessRow.row.label
                                textFormat: Text.PlainText
                                Accessible.role: Accessible.StaticText
                                Accessible.name: text
                            }
                            Label {
                                objectName: "recoveryReadinessValue_"
                                            + readinessRow.row.key
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: 0
                                wrapMode: Text.WordWrap
                                color: AppTheme.stormText
                                font.pixelSize: AppTheme.settingsHintSize
                                font.weight: AppTheme.weightStrong
                                text: root.readinessValueText(
                                          readinessRow.row.key,
                                          readinessRow.entry)
                                textFormat: Text.PlainText
                                Accessible.role: Accessible.StaticText
                                Accessible.name: text
                            }
                        }
                        Label {
                            objectName: "recoveryReadinessObserved_"
                                        + readinessRow.row.key
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: 0
                            wrapMode: Text.WordWrap
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                            visible: text.length > 0
                            text: readinessRow.entry
                                  ? root.checkedText(readinessRow.entry.observedAt)
                                  : ""
                            textFormat: Text.PlainText
                        }
                    }
                }

                Label {
                    objectName: "recoveryReadinessReminder"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: 0
                    wrapMode: Text.WordWrap
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("Keep your recovery key somewhere you can reach "
                               + "it if this device is lost.")
                    textFormat: Text.PlainText
                }

                AppButton {
                    objectName: "recoveryReadinessGuide"
                    Layout.minimumWidth: implicitWidth
                    storm: true
                    size: "sm"
                    text: root.guideOpen ? qsTr("Hide how to test recovery")
                                         : qsTr("How to test recovery")
                    Accessible.name: text
                    onClicked: root.guideOpen = !root.guideOpen
                }

                Label {
                    objectName: "recoveryReadinessGuideText"
                    visible: root.guideOpen
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: 0
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightBody
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("Lightning has not tested a restore. This page "
                               + "only shows what this installation observes. "
                               + "To test recovery yourself, use a separate "
                               + "device or profile: sign in there, enter your "
                               + "recovery key in the normal recovery flow, "
                               + "check that an old encrypted message decrypts, "
                               + "then sign that test session out.")
                    textFormat: Text.PlainText
                }
            }
        }
    }
}
