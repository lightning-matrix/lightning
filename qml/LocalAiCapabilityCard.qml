import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    property string capability: ""

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    readonly property int revision: ai ? ai.revision : 0
    readonly property var engineList: {
        revision
        return ai ? ai.engines(capability) : []
    }
    readonly property var modelList: {
        revision
        return ai ? ai.models(capability) : []
    }
    readonly property bool capabilityOn: {
        revision
        return ai ? ai.capabilityEnabled(capability) : false
    }
    readonly property string availabilityText: {
        revision
        return ai ? ai.availabilityText(capability) : ""
    }
    readonly property int maximumSelected: ai
        ? ai.maxSelectedModels(capability) : 1
    readonly property string title: capability === "transcription"
        ? qsTr("Transcription") : capability === "ocr" ? qsTr("Text in images")
        : capability === "translation" ? qsTr("Translation")
        : capability === "dictation" ? qsTr("Dictation")
        : capability === "summarization" ? qsTr("Summarization")
        : capability

    objectName: "localAiCard_" + capability
    Layout.fillWidth: true
    color: AppTheme.stormPanel
    radius: AppTheme.radiusMd
    border.color: AppTheme.stormBorder
    implicitHeight: cardLayout.implicitHeight + AppTheme.spacing16

    ColumnLayout {
        id: cardLayout
        anchors.fill: parent
        anchors.margins: AppTheme.spacing16
        spacing: AppTheme.spacing8

        RowLayout {
            Layout.fillWidth: true
            Label {
                Layout.fillWidth: true
                text: root.title
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
                wrapMode: Text.WordWrap
            }
            SettingsSwitch {
                objectName: "localAiSwitch_" + root.capability
                Layout.fillWidth: false
                text: qsTr("On")
                checked: root.capabilityOn
                onToggled: if (root.ai)
                    root.ai.setCapabilityEnabled(root.capability, checked)
            }
        }

        Label {
            objectName: "localAiAvailability_" + root.capability
            Layout.fillWidth: true
            text: root.availabilityText
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.WordWrap
        }

        RowLayout {
            Layout.fillWidth: true
            visible: root.engineList.length > 0
            Label {
                text: qsTr("Engine")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsOptionSize
            }
            AppComboBox {
                id: engineCombo
                Layout.fillWidth: true
                visible: root.engineList.length > 1
                model: {
                    var names = []
                    for (var i = 0; i < root.engineList.length; ++i)
                        names.push(root.engineList[i].id + " " + root.engineList[i].version)
                    return names
                }
                onActivated: {
                    var rows = root.engineList
                    if (index >= 0 && index < rows.length && root.ai)
                        root.ai.selectEngine(root.capability, rows[index].id)
                }
            }
            Label {
                Layout.fillWidth: true
                visible: root.engineList.length === 1
                text: root.engineList.length === 1
                      ? root.engineList[0].id + " " + root.engineList[0].version
                      : ""
                color: AppTheme.stormText
                font.pixelSize: AppTheme.settingsOptionSize
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.engineList.length === 0
            text: qsTr("Not installed in this build. The package lacks the engine for this capability.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.WordWrap
        }

        Repeater {
            model: root.modelList
            delegate: ColumnLayout {
                id: modelRow
                required property var modelData
                Layout.fillWidth: true
                spacing: AppTheme.spacing4
                objectName: "localAiModelRow_" + modelData.id

                RowLayout {
                    Layout.fillWidth: true
                    Label {
                        Layout.fillWidth: true
                        text: modelData.displayName || modelData.id
                        textFormat: Text.PlainText
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                    }
                    Label {
                        text: modelData.state === "installed"
                              ? qsTr("Installed")
                              : modelData.state === "downloading"
                                ? (modelData.downloadState === "held"
                                   ? qsTr("Waiting for resources")
                                   : qsTr("Downloading"))
                                : modelData.state === "failed"
                                  ? (modelData.downloadState === "paused"
                                     ? qsTr("Paused · restart required")
                                     : qsTr("Failed"))
                                  : qsTr("Not downloaded")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsHintSize
                    }
                }

                Label {
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: qsTr("%1 · %2 · %3")
                          .arg(modelData.publisher || qsTr("Unknown publisher"))
                          .arg(modelData.license || qsTr("Unknown licence"))
                          .arg(root.humanSize(modelData.sizeBytes))
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    wrapMode: Text.WordWrap
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    Label {
                        visible: modelData.licenseUrl.length > 0
                        text: qsTr("Licence")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsHintSize
                    }
                    AppButton {
                        visible: modelData.licenseUrl.length > 0
                        kind: "ghost"
                        text: qsTr("Open licence")
                        onClicked: Qt.openUrlExternally(modelData.licenseUrl)
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: modelData.languages.length > 0
                        text: root.languageText(modelData.languages)
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsHintSize
                        wrapMode: Text.WordWrap
                    }
                }

                Label {
                    Layout.fillWidth: true
                    visible: modelData.compatibility !== "ok"
                    text: modelData.compatibility === "needs_engine"
                          ? qsTr("Needs an engine that is not installed.")
                          : modelData.compatibility === "engine_too_old"
                            ? qsTr("The installed engine is too old for this model.")
                            : modelData.compatibility === "format_unknown"
                              ? qsTr("The installed engine does not support this format.")
                              : ""
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    wrapMode: Text.WordWrap
                }

                AppProgressBar {
                    Layout.fillWidth: true
                    visible: modelData.state === "downloading"
                             && modelData.downloadState !== "held"
                    value: root.ai ? root.ai.modelProgress(modelData.id) : 0
                }

                Flow {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    AppButton {
                        objectName: "localAiDownload_" + modelData.id
                        visible: modelData.state === "available"
                        text: qsTr("Download")
                        onClicked: if (root.ai) root.ai.downloadModel(modelData.id)
                    }
                    AppButton {
                        objectName: "localAiCancel_" + modelData.id
                        visible: modelData.state === "downloading"
                        text: qsTr("Cancel")
                        onClicked: if (root.ai) root.ai.cancelModelDownload(modelData.id)
                    }
                    AppButton {
                        objectName: "localAiRetry_" + modelData.id
                        visible: modelData.state === "failed"
                        text: qsTr("Retry")
                        onClicked: if (root.ai) root.ai.downloadModel(modelData.id)
                    }
                    AppButton {
                        objectName: "localAiRemove_" + modelData.id
                        visible: modelData.state === "installed"
                        text: qsTr("Remove")
                        onClicked: removeDialog.open()
                    }
                    SettingsCheckBox {
                        objectName: "localAiUse_" + modelData.id
                        visible: modelData.state === "installed"
                        text: qsTr("Use")
                        enabled: {
                            root.revision
                            if (modelData.state !== "installed")
                                return false
                            if (root.maximumSelected <= 1)
                                return true
                            return root.isSelected(modelData.id)
                                   || root.selectedCount() < root.maximumSelected
                        }
                        checked: {
                            root.revision
                            return root.isSelected(modelData.id)
                        }
                        Accessible.role: root.maximumSelected <= 1
                                         ? Accessible.RadioButton
                                         : Accessible.CheckBox
                        Accessible.checked: checked
                        Accessible.name: qsTr("Use %1").arg(modelData.displayName)
                        onClicked: {
                            if (!root.ai)
                                return
                            if (root.maximumSelected <= 1) {
                                root.ai.setModelSelected(root.capability,
                                                         modelData.id, true)
                                return
                            }
                            const want = !root.isSelected(modelData.id)
                            if (!root.ai.setModelSelected(root.capability,
                                                          modelData.id, want))
                                checked = root.isSelected(modelData.id)
                        }
                    }
                }

                Dialog {
                    id: removeDialog
                    objectName: "localAiRemoveDialog_" + modelData.id
                    title: qsTr("Remove this model?")
                    modal: true
                    width: Math.max(280, Math.min(420, root.width - AppTheme.spacing16 * 2))
                    anchors.centerIn: parent
                    contentItem: ColumnLayout {
                        Label {
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            text: qsTr("The downloaded files are deleted from this device.")
                            color: AppTheme.stormText
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            Item { Layout.fillWidth: true }
                            AppButton {
                                text: qsTr("Cancel")
                                onClicked: removeDialog.reject()
                            }
                            AppButton {
                                objectName: "localAiRemoveConfirm_" + modelData.id
                                text: qsTr("Remove")
                                onClicked: {
                                    removeDialog.accept()
                                    if (root.ai)
                                        root.ai.removeModel(modelData.id)
                                }
                            }
                        }
                    }
                }
            }
        }

        Label {
            Layout.fillWidth: true
            objectName: "localAiMaxHint_" + root.capability
            visible: {
                root.revision
                return root.maximumSelected > 1
                    && root.selectedCount() >= root.maximumSelected
            }
            text: qsTr("Up to %1 models run together. Remove one to choose another.")
                      .arg(root.maximumSelected)
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.WordWrap
        }

        Loader {
            Layout.fillWidth: true
            active: root.capability === "transcription"
            visible: active
            source: "LocalAiTranscriptionOptions.qml"
            onLoaded: if (item) item.capability = root.capability
        }
        Loader {
            Layout.fillWidth: true
            active: root.capability === "ocr"
            visible: active
            source: "LocalAiOcrOptions.qml"
            onLoaded: if (item) item.capability = root.capability
        }
        Loader {
            Layout.fillWidth: true
            active: root.capability === "translation"
            visible: active
            source: "LocalAiTranslationOptions.qml"
            onLoaded: if (item) item.capability = root.capability
        }
        Loader {
            Layout.fillWidth: true
            active: root.capability === "dictation"
            visible: active
            source: "LocalAiDictationOptions.qml"
            onLoaded: if (item) item.capability = root.capability
        }

        NativeFileDialog {
            id: importDialog
            title: qsTr("Import a model file")
            fileMode: "open"
            onAccepted: if (root.ai)
                root.ai.importModel(selectedFile, root.capability)
        }
        AppButton {
            objectName: "localAiImport_" + root.capability
            text: qsTr("Import model file…")
            onClicked: importDialog.open()
        }
    }

    function humanSize(bytes) {
        if (!bytes || bytes <= 0)
            return qsTr("unknown size")
        if (bytes >= 1024 * 1024 * 1024)
            return (bytes / (1024 * 1024 * 1024)).toFixed(1) + " GiB"
        if (bytes >= 1024 * 1024)
            return (bytes / (1024 * 1024)).toFixed(1) + " MiB"
        return (bytes / 1024).toFixed(1) + " KiB"
    }

    function languageText(languages) {
        var shown = []
        for (var i = 0; i < languages.length && i < 6; ++i)
            shown.push(languages[i])
        var text = shown.join(", ")
        if (languages.length > 6)
            text += qsTr(" +%1").arg(languages.length - 6)
        return text
    }

    function isSelected(id) {
        if (!root.ai)
            return false
        var selected = root.ai.selectedModels(root.capability)
        return selected.indexOf(id) >= 0
    }

    function selectedCount() {
        return root.ai ? root.ai.selectedModels(root.capability).length : 0
    }

    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true
}
