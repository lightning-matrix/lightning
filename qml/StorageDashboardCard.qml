import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "storageDashboardCard"
    Layout.fillWidth: true
    spacing: AppTheme.spacing8

    readonly property var storageController:
        typeof storage !== "undefined" && storage ? storage
        : ((typeof app !== "undefined" && app && app.storage)
           ? app.storage : null)

    function fmt(bytes) {
        if (!isFinite(bytes) || bytes <= 0)
            return qsTr("0 B")
        if (bytes < 1024)
            return bytes + " B"
        if (bytes < 1024 * 1024)
            return (bytes / 1024).toFixed(1) + qsTr(" KiB")
        if (bytes < 1024 * 1024 * 1024)
            return (bytes / (1024 * 1024)).toFixed(1) + qsTr(" MiB")
        return (bytes / (1024 * 1024 * 1024)).toFixed(1) + qsTr(" GiB")
    }

    function label(key) {
        switch (key) {
        case "scratch": return qsTr("Media scratch space")
        case "cache": return qsTr("App cache")
        case "updates": return qsTr("Staged app updates")
        case "logs": return qsTr("Saved logs")
        case "account": return qsTr("Account data")
        case "downloads": return qsTr("Downloaded files")
        }
        return key
    }
    function description(key) {
        switch (key) {
        case "scratch": return qsTr("Temporary copies of media being viewed or "
            + "sent; leftovers can be cleaned.")
        case "cache": return qsTr("Regenerable QML and shader caches; cleaning "
            + "leaves updates and logs.")
        case "updates": return qsTr("Staged app updates managed by the updater; "
            + "not removed here.")
        case "logs": return qsTr("Kept for diagnostics. Delete them from log "
            + "settings, not here.")
        case "account": return qsTr("This account's keys, history and files; "
            + "never removed here.")
        case "downloads": return qsTr("Files you chose to save; Lightning never "
            + "deletes them.")
        }
        return ""
    }
    function detail(key) {
        switch (key) {
        case "scratch": return qsTr("Temporary plaintext copies of media being "
            + "viewed or sent, removed when used or when Lightning exits. "
            + "Cleaning removes leftovers only: anything a running view or "
            + "send still holds, and anything younger than an hour, stays. "
            + "The media itself can be fetched again.")
        case "cache": return qsTr("Working files Lightning regenerates: QML "
            + "and shader caches and similar. Cleaning removes everything "
            + "except staged updates and the saved logs.")
        case "updates": return qsTr("Staged app updates, owned by the updater, "
            + "which sweeps its own stale files. Not removed here so an update "
            + "in progress is never lost.")
        case "account": return qsTr("This account's encryption keys, room "
            + "history and account files. Locally unique — never removed here.")
        }
        return ""
    }

    RowLayout {
        Layout.topMargin: AppTheme.spacing8
        spacing: AppTheme.spacing8
        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: Math.ceil(implicitWidth) + 1
            text: qsTr("Storage on this device")
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightStrong
        }
        InfoTip {
            text: qsTr("Where Lightning keeps data on this computer, and what "
                       + "cleaning each category is allowed to remove. The account "
                       + "data and your download folder are never touched here.")
        }
    }
    Pane {
        objectName: "storageDashboardPane"
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing10

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    text: root.storageController && root.storageController.scanning
                          ? qsTr("Measuring…")
                          : qsTr("Sizes are measured on request; press Scan "
                                 + "again after using media.")
                    Layout.preferredHeight: implicitHeight
                }
                AppButton {
                    objectName: "storageScanButton"
                    storm: true
                    text: qsTr("Scan")
                    enabled: !!root.storageController && !root.storageController.scanning
                    onClicked: root.storageController.scan()
                    Accessible.name: qsTr("Measure storage again")
                }
            }

            Repeater {
                model: root.storageController ? root.storageController.categories : []
                delegate: RowLayout {
                    required property var modelData
                    width: parent.width
                    spacing: AppTheme.spacing8
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        RowLayout {
                            spacing: AppTheme.spacing4
                            Label {
                                Layout.fillWidth: true
                                Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                                text: root.label(modelData.key)
                                textFormat: Text.PlainText
                                color: AppTheme.stormText
                                font.pixelSize: AppTheme.textBody
                            }
                            InfoTip {
                                objectName: "storageInfo_" + modelData.key
                                visible: root.detail(modelData.key).length > 0
                                text: root.detail(modelData.key)
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            textFormat: Text.PlainText
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                            text: root.description(modelData.key)
                        }
                    }
                    Label {
                        objectName: "storageBytes_" + modelData.key
                        text: root.fmt(modelData.bytes)
                        textFormat: Text.PlainText
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.textBody
                        horizontalAlignment: Text.AlignRight
                    }
                    AppButton {
                        objectName: "storageCleanButton_" + modelData.key
                        kind: "ghost"
                        size: "sm"
                        visible: modelData.cleanable
                        enabled: !!root.storageController && !root.storageController.scanning
                        text: qsTr("Clean")
                        onClicked: root.storageController.cleanup(modelData.key)
                        Accessible.name: qsTr("Clean %1").arg(root.label(modelData.key))
                    }
                }
            }

            Label {
                objectName: "storageCleanResult"
                Layout.fillWidth: true
                visible: root.resultText.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.resultIsError ? AppTheme.stormDanger
                                           : AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: root.resultText
            }
        }
    }

    property string resultText: ""
    property bool resultIsError: false
    Connections {
        target: root.storageController
        ignoreUnknownSignals: true
        function onCleaned(key, freedBytes, error) {
            root.resultIsError = error.length > 0
            root.resultText = error.length > 0
                ? qsTr("Nothing was removed.")
                : (freedBytes > 0
                   ? qsTr("Removed %1.").arg(root.fmt(freedBytes))
                   : qsTr("Nothing needed removing."))
        }
    }

    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textMeta
    }
}
