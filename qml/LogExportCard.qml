import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "logExportSection"

    Layout.fillWidth: true
    spacing: AppTheme.settingsRowGap

    readonly property var exporter: (typeof app !== "undefined" && app)
                                    ? app.logExport : null
    readonly property var discovery: (typeof app !== "undefined" && app)
                                     ? app.about : null
    property var featureTip: ({})
    readonly property var preview: root.exporter ? root.exporter.preview : ({})
    readonly property bool ready: root.preview.ready === true
    readonly property bool preparing: root.preview.preparing === true
    property string statusText: ""
    readonly property bool keepLog: root.exporter ? root.exporter.keepLog : false
    readonly property bool forcedOff: root.exporter ? root.exporter.keepLogForcedOff : false

    // SettingsScreen's SettingsCard and SettingsGroupLabel are inline
    // components there and are not visible from this file; same plane and
    // the same heading ink, as AboutToolsSection does.
    function sizeText(bytes) {
        if (bytes < 1024)
            return qsTr("%1 B").arg(bytes)
        if (bytes < 1024 * 1024)
            return qsTr("%1 KB").arg(Math.round(bytes / 1024))
        return qsTr("%1 MB").arg(Number(bytes / (1024 * 1024)).toLocaleString(Qt.locale(AppLocale.name), "f", 1))
    }

    function refresh() {
        if (root.exporter)
            root.exporter.prepare()
    }
    function refreshFeatureTip() {
        if (root.discovery && !root.featureTip.id)
            root.featureTip = root.discovery.tipForTask("support")
    }
    onVisibleChanged: {
        if (visible) {
            root.statusText = ""
            refresh()
            refreshFeatureTip()
        }
    }
    Timer {
        objectName: "logExportRefreshTimer"
        interval: 30000
        repeat: true
        running: root.visible && root.keepLog && !!root.exporter
        onTriggered: {
            if (!(root.exporter.preview && root.exporter.preview.preparing))
                root.refresh()
        }
    }
    Component.onCompleted: if (visible) {
        refresh()
        refreshFeatureTip()
    }

    RecoveryCard {}

    SettingsSeparator { }
    SettingsHeading {
        objectName: "logExportHeading"
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        text: qsTr("Troubleshooting")
    }

    ColumnLayout {
        objectName: "logExportFeatureTip"
        Layout.fillWidth: true
        visible: !!root.featureTip.id
        spacing: 2
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.weight: AppTheme.weightStrong
                text: root.featureTip.title || ""
            }
            SettingsButton {
                objectName: "logExportFeatureTipDismiss"
                text: qsTr("Dismiss")
                onClicked: {
                    if (root.discovery)
                        root.discovery.dismissTip(root.featureTip.id)
                    root.featureTip = ({})
                }
            }
        }
        SettingsHint {
            text: root.featureTip.body || ""
        }
        SettingsHint {
            text: root.featureTip.where || ""
        }
    }

    SettingsCard {
        separated: false
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap

            RowLayout {
                spacing: AppTheme.spacing8
                SettingsHeading {
                    level: 3
                    text: qsTr("Export logs")
                }
                InfoTip {
                    text: qsTr("Save Lightning's recent log, with basic facts about "
                               + "this build and computer, as a .zip you can attach "
                               + "to a bug report. Nothing is uploaded.")
                }
            }
            SettingsSwitchRow {
                switchName: "logExportKeepLog"
                text: qsTr("Keep a diagnostic log")
                checked: root.keepLog
                switchEnabled: !!root.exporter && !root.forcedOff
                onToggled: root.exporter.keepLog = !root.keepLog
                InfoTip {
                    visible: !root.forcedOff
                    text: qsTr("Keeps up to about 8 MB of recent log on this "
                               + "computer, so there is something to export "
                               + "after a problem. Nothing is uploaded. "
                               + "Not synced to your other devices.")
                }
            }
            SettingsHint {
                underSwitch: true
                visible: root.forcedOff
                text: qsTr("Disabled by the LIGHTNING_NO_ROLLING_LOG environment variable.")
            }
            SettingsHint {
                objectName: "logExportPromise"
                color: AppTheme.stormText
                text: qsTr("This file has no messages, passwords or keys; user "
                           + "and room ids are replaced with codes.")
            }
            SettingsHint {
                objectName: "logExportPreviewText"
                text: {
                    if (!root.ready)
                        return qsTr("Preparing…")
                    if (root.preview.available !== true)
                        return root.keepLog
                            ? qsTr("Nothing has been logged yet.")
                            : qsTr("No log has been kept. Turn on \u201cKeep a "
                                   + "diagnostic log\u201d, reproduce the problem, "
                                   + "then export.")
                    return qsTr("About %1, %2, from %3.")
                        .arg(root.sizeText(root.preview.zipBytes))
                        .arg(qsTr("%n line(s)", "", root.preview.lines))
                        .arg(qsTr("%n log file(s)", "", root.preview.sessionFiles))
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                SettingsButton {
                    objectName: "logExportSave"
                    text: qsTr("Export logs…")
                    enabled: !!root.exporter && !logSaveDialog.busy
                    onClicked: {
                        root.statusText = ""
                        logSaveDialog.currentName = root.exporter.suggestedFileName()
                        logSaveDialog.open()
                    }
                }
                SettingsButton {
                    objectName: "logExportCopy"
                    text: qsTr("Copy last 200 lines")
                    enabled: root.ready && root.preview.available === true
                    onClicked: {
                        root.exporter.copyRecentLines(200)
                        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
                            app.noteClipboardCopy()
                    }
                }
                SettingsButton {
                    objectName: "logExportReviewButton"
                    text: qsTr("Review files…")
                    enabled: root.ready && root.preview.available === true
                           && (root.preview.entries || []).length > 0
                    onClicked: {
                        reviewList.currentIndex = 0
                        reviewDialog.open()
                    }
                }
            }
            SettingsButton {
                objectName: "logExportDelete"
                visible: root.preview.available === true
                text: qsTr("Delete saved logs")
                onClicked: logDeleteConfirm.open()
            }
            SettingsHint {
                objectName: "logExportStatus"
                visible: root.statusText !== ""
                text: root.statusText
            }
        }
    }

    Dialog {
        id: reviewDialog
        objectName: "logExportReviewDialog"
        title: qsTr("Review the bundle")
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        width: Math.min(760, parent ? parent.width - AppTheme.spacing24 * 2 : 760)
        padding: AppTheme.spacing20
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            border.width: 1
            radius: AppTheme.radiusLg
        }
        header: Label {
            text: reviewDialog.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            leftPadding: AppTheme.spacing20
            rightPadding: AppTheme.spacing20
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }
        contentItem: ColumnLayout {
            spacing: AppTheme.settingsRowGap
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: qsTr("These are the exact files the export will contain. "
                           + "Nothing is sent or shared until you choose "
                           + "Export logs… and pick a file.")
            }
            SettingsHint {
                objectName: "logExportReviewRedactions"
                text: {
                    const removed = root.preview.redactions
                        ? root.preview.redactions.removedLines : 0
                    const ids = root.preview.redactions
                        ? root.preview.redactions.idsReplaced : 0
                    let line = qsTr("%n line(s) were removed before export.",
                                    "", removed)
                    if (ids > 0)
                        line += " " + qsTr("Identifiers replaced: %1.").arg(ids)
                    return line
                }
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.preferredHeight: 320
                spacing: AppTheme.spacing12
                ListView {
                    id: reviewList
                    objectName: "logExportReviewList"
                    Layout.preferredWidth: 220
                    Layout.fillHeight: true
                    clip: true
                    ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                    model: root.preview.entries || []
                    delegate: SettingsHint {
                        required property int index
                        required property var modelData
                        width: ListView.view.width
                        color: ListView.isCurrentItem ? AppTheme.stormText
                                                      : AppTheme.stormTextMuted
                        text: modelData.name + " (" + root.sizeText(modelData.bytes) + ")"
                        TapHandler {
                            onTapped: reviewList.currentIndex = index
                        }
                    }
                }
                ScrollView {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                TextArea {
                    id: reviewContent
                    objectName: "logExportReviewContent"
                    readOnly: true
                    wrapMode: TextArea.WrapAnywhere
                    textFormat: TextEdit.PlainText
                    font.family: AppTheme.monoFont
                    font.pixelSize: AppTheme.settingsHintSize
                    text: reviewList.currentIndex >= 0
                          && (root.preview.entries || [])[reviewList.currentIndex]
                          ? root.exporter.previewEntry(
                                root.preview.entries[reviewList.currentIndex].name)
                          : ""
                }
                }
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: AppTheme.spacing8
                SettingsButton {
                    objectName: "logExportReviewClose"
                    text: qsTr("Close")
                    onClicked: reviewDialog.close()
                }
            }
        }
    }

    Dialog {
        id: logDeleteConfirm
        objectName: "logExportDeleteConfirm"
        title: qsTr("Delete saved logs?")
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        width: 360
        padding: AppTheme.spacing20
        closePolicy: Popup.CloseOnEscape
        onAccepted: {
            var n = root.exporter.deleteSavedLogs()
            root.statusText = qsTr("Deleted %n log file(s).", "", n)
        }
        onOpened: logDeleteCancel.forceActiveFocus(Qt.TabFocusReason)
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            border.width: 1
            radius: AppTheme.radiusLg
        }
        header: Label {
            text: logDeleteConfirm.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            elide: Label.ElideRight
            leftPadding: AppTheme.spacing20
            rightPadding: AppTheme.spacing20
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }
        footer: Item {
            implicitHeight: deleteFooter.implicitHeight + AppTheme.spacing20 * 2
            RowLayout {
                id: deleteFooter
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing20
                anchors.verticalCenter: parent.verticalCenter
                spacing: AppTheme.spacing8
                SettingsButton {
                    id: logDeleteCancel
                    objectName: "logExportDeleteCancel"
                    text: qsTr("Cancel")
                    onClicked: logDeleteConfirm.reject()
                }
                SettingsButton {
                    objectName: "logExportDeleteConfirmButton"
                    kind: "dangerPrimary"
                    text: qsTr("Delete")
                    onClicked: logDeleteConfirm.accept()
                }
            }
        }
        Label {
            width: 300
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textBody
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            text: qsTr("This removes every diagnostic log Lightning has kept on "
                       + "this computer. It cannot be undone.")
        }
    }

    NativeFileDialog {
        id: logSaveDialog
        purpose: "logs"
        fileMode: "save"
        currentFolder: (typeof app !== "undefined" && app)
                       ? app.defaultFileDialogFolder() : ""
        title: qsTr("Save logs")
        nameFilters: [qsTr("Zip archive (*.zip)")]
        onAccepted: root.exporter.exportTo(selectedFile)
    }

    Connections {
        target: root.exporter
        function onExportFinished(ok, message) {
            root.statusText = ok ? qsTr("Saved.")
                                 : qsTr("Could not save the file: %1").arg(message)
        }
        function onCopied(lines) {
            root.statusText = qsTr("Copied %n line(s).", "", lines)
        }
    }
}
