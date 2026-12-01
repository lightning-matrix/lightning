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
        { key: "backupExists",
          label: qsTr("Backup exists on the server") },
        { key: "backupUsable",
          label: qsTr("This session can use the backup") },
        { key: "upload",
          label: qsTr("Local key upload") },
        { key: "otherVerifiedDevice",
          label: qsTr("Another verified session known") }
    ]
    readonly property string clockTimeFormat: {
        if (typeof app === "undefined" || !app || !app.settings)
            return ""
        return app.settings.clockTimeFormat || ""
    }
    readonly property bool recoverySupported: {
        if (typeof app === "undefined" || !app || !app.cryptoHealth)
            return true
        return app.cryptoHealth.cryptoSupported === true
    }
    readonly property string crossSigningSetup: {
        if (typeof app === "undefined" || !app || !app.cryptoHealth)
            return ""
        return app.cryptoHealth.crossSigningSetup || ""
    }
    readonly property bool crossSigningGuidanceAvailable:
        root.crossSigningSetup === "not_set_up"
        || root.crossSigningSetup === "unconfirmed"
    readonly property bool verificationControlAvailable: {
        if (typeof app === "undefined" || !app || !app.cryptoHealth)
            return true
        if (root.crossSigningGuidanceAvailable)
            return false
        if (app.verificationActive === true)
            return false
        if (typeof app.verificationState === "string"
                && app.verificationState !== "")
            return false
        if (app.sessionTrustState === "Verified")
            return false
        return true
    }
    readonly property var actionTargets: ({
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
        if (root.recoverySupported && root.center)
            root.center.refresh()
    }
    function actionAvailable(actionId) {
        if (actionId === "openVerification")
            return root.verificationControlAvailable
                   || root.crossSigningGuidanceAvailable
        return true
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
        if (actionId === "openVerification") {
            if (root.verificationControlAvailable)
                return qsTr("Verify this session")
            if (root.crossSigningSetup === "unconfirmed")
                return qsTr("Finish cross-signing setup")
            return qsTr("Set up cross-signing")
        }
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
        const time = root.clockTimeFormat.length > 0
                   ? Qt.formatTime(when, root.clockTimeFormat)
                   : Qt.formatDateTime(when, Qt.DefaultLocaleShortDate)
        return qsTr("Checked %1").arg(time)
    }
    function activate(actionId) {
        if (actionId === "refresh") {
            root.refresh()
            return
        }
        if (actionId === "openVerification") {
            if (root.verificationControlAvailable) {
                root.navigateRequested("sessions", "sessionsTrustCard")
            } else if (root.crossSigningGuidanceAvailable) {
                root.navigateRequested("privacy", "crossSigningSetupCard")
            }
            return
        }
        var target = root.actionTargets[actionId]
        if (target)
            root.navigateRequested(target.section, target.anchor)
    }

    Component.onCompleted: if (visible && root.recoverySupported) root.refresh()
    onVisibleChanged: if (visible && root.recoverySupported
                          && root.center && !root.center.refreshing)
                          root.refresh()

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8

            GridLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                columns: root.width < 480 ? 1 : 2
                columnSpacing: AppTheme.spacing8
                rowSpacing: AppTheme.spacing4
                Label {
                    objectName: "recoveryCenterHeading"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: 0
                    wrapMode: Text.WordWrap
                    text: qsTr("Recovery center")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.settingsOptionSize
                    font.weight: AppTheme.weightStrong
                    Accessible.role: Accessible.StaticText
                    Accessible.name: text
                }
                AppButton {
                    id: refreshButton
                    objectName: "recoveryCenterRefresh"
                    Layout.minimumWidth: Math.min(
                        Math.max(AppTheme.buttonMinWidth,
                                 Math.ceil(refreshMetrics.advanceWidth) + 1
                                     + 2 * AppTheme.buttonPaddingHSm),
                        parent ? parent.width : 1e9)
                    Layout.maximumWidth: parent ? parent.width : 1e9
                    Layout.alignment: Qt.AlignRight
                    storm: true
                    size: "sm"
                    visible: root.recoverySupported
                    enabled: root.recoverySupported
                    text: root.center && root.center.refreshing
                          ? qsTr("Checking…")
                          : qsTr("Check again")
                    Accessible.name: qsTr("Check the recovery state again")
                    onClicked: root.refresh()
                    TextMetrics {
                        id: refreshMetrics
                        font.family: AppTheme.menuFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightStrong
                        text: refreshButton.text
                    }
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

                    GridLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        columns: root.width < 480 ? 1 : 2
                        columnSpacing: AppTheme.spacing8
                        rowSpacing: AppTheme.spacing4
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
                            Layout.minimumWidth: Math.min(
                                Math.max(AppTheme.chipHeight,
                                         Math.ceil(chipMetrics.advanceWidth) + 1
                                             + (root.severityIcon(issueRow.severity).length > 0
                                                ? AppTheme.textMicro + 1
                                                    + AppTheme.spacing2 : 0)
                                             + 2 * AppTheme.chipPaddingH),
                                parent ? parent.width : 1e9)
                            Layout.maximumWidth: parent ? parent.width : 1e9
                            Layout.alignment: Qt.AlignRight
                            storm: true
                            label: root.knowledgeText(issueRow.knowledge)
                            iconName: root.severityIcon(issueRow.severity)
                            tone: root.severityTone(issueRow.severity)
                            TextMetrics {
                                id: chipMetrics
                                font.family: AppTheme.uiFont
                                font.pixelSize: AppTheme.textMicro
                                font.weight: AppTheme.weightBold
                                text: root.knowledgeText(issueRow.knowledge)
                            }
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
                    GridLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        columns: root.width < 480 ? 1 : 2
                        columnSpacing: AppTheme.spacing8
                        rowSpacing: AppTheme.spacing4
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
                            Layout.minimumWidth: Math.min(
                                Math.max(AppTheme.buttonMinWidth,
                                         Math.ceil(actionMetrics.advanceWidth) + 1
                                             + 2 * AppTheme.buttonPaddingHSm),
                                parent ? parent.width : 1e9)
                            Layout.maximumWidth: parent ? parent.width : 1e9
                            Layout.alignment: Qt.AlignRight
                            storm: true
                            size: "sm"
                            visible: issueRow.actionId.length > 0
                                     && root.actionAvailable(issueRow.actionId)
                            text: actionMetrics.text
                            Accessible.name: text
                            onClicked: root.activate(issueRow.actionId)
                            TextMetrics {
                                id: actionMetrics
                                font.family: AppTheme.menuFont
                                font.pixelSize: AppTheme.textMeta
                                font.weight: AppTheme.weightStrong
                                text: root.actionText(issueRow.actionId)
                            }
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

                        GridLayout {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            columns: root.width < 480 ? 1 : 2
                            columnSpacing: AppTheme.spacing8
                            rowSpacing: AppTheme.spacing4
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
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: 0
                    Layout.maximumWidth: parent ? parent.width : 1e9
                    storm: true
                    size: "sm"
                    text: guideMetrics.text
                    Accessible.name: text
                    onClicked: root.guideOpen = !root.guideOpen
                    TextMetrics {
                        id: guideMetrics
                        font.family: AppTheme.menuFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightStrong
                        text: root.guideOpen ? qsTr("Hide how to test recovery")
                                             : qsTr("How to test recovery")
                    }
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
