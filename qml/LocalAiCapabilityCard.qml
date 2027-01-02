import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

SettingsCard {
    id: root

    required property string capability

    readonly property var ai: (typeof app !== "undefined" && app) ? app.ai ?? null : null
    readonly property int revision: ai ? ai.revision : 0
    readonly property var engines: {
        revision
        return ai ? ai.engines(capability) : []
    }
    readonly property bool capabilityOn: {
        revision
        return ai && ai.capabilityEnabled(capability)
    }
    readonly property bool hasOptions: capabilityOn && engines.length > 0
    readonly property var modelList: {
        revision
        return hasOptions ? ai.models(capability) : []
    }
    readonly property var selected: {
        revision
        return hasOptions ? ai.selectedModels(capability) : []
    }
    readonly property var importStatus: {
        revision
        return hasOptions ? ai.importStatus(capability) : ({})
    }
    readonly property var pending: {
        revision
        return modelById(hasOptions ? ai.pendingModel(capability) : "")
    }
    readonly property bool downloading: pending && pending.state === "downloading"
    readonly property bool busy: downloading || importStatus.running === true
    readonly property bool folder: capability === "translation"
    readonly property string importText: folder ? qsTr("Use your own folder…")
                                                : qsTr("Use your own file…")
    readonly property var labels: ({
        transcription: [qsTr("Transcription"), qsTr("Write out voice messages")],
        ocr: [qsTr("Text in pictures"), qsTr("Read the text in pictures")],
        translation: [qsTr("Translation"), qsTr("Translate messages")],
        dictation: [qsTr("Dictation"), qsTr("Speak instead of typing")],
        summarization: [qsTr("Summarization"), qsTr("Sum up a conversation")]
    })

    separated: false
    objectName: "localAiCard_" + capability

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing4

        GridLayout {
            id: featureRow
            Layout.fillWidth: true
            columns: width >= 480 ? 2 : 1
            columnSpacing: AppTheme.spacing12
            rowSpacing: 0

            SettingsSwitch {
                objectName: "localAiSwitch_" + root.capability
                text: root.labels[root.capability][0]
                checked: enabled && root.capabilityOn
                enabled: root.engines.length > 0
                Accessible.description: description.text
                onToggled: root.ai.setCapabilityEnabled(root.capability, checked)
            }

            SettingsHint {
                id: description
                objectName: "localAiAvailability_" + root.capability
                Layout.leftMargin: featureRow.columns === 1 ? AppTheme.settingsSwitchIndent : 0
                horizontalAlignment: Text.AlignLeft
                text: root.engines.length > 0 ? root.labels[root.capability][1]
                    : qsTr("Not included in this version of Lightning")
            }
        }

        Loader {
            id: options
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.settingsSwitchIndent
            Layout.bottomMargin: AppTheme.spacing8
            active: root.hasOptions
            visible: active
            sourceComponent: ColumnLayout {
                spacing: AppTheme.spacing6

                Loader {
                    Layout.fillWidth: true
                    sourceComponent: root.folder ? translationOptions
                                   : root.capability === "ocr" ? ocrOptions : modelOptions
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.maximumWidth: AppTheme.settingsFieldMaxWidth
                    visible: root.downloading
                    SettingsHint {
                        text: {
                            if (!root.downloading)
                                return ""
                            if (root.pending.downloadState === "held")
                                return qsTr("Waiting to download %1…").arg(root.nameOf(root.pending))
                            return qsTr("Downloading %1 · %2%").arg(root.nameOf(root.pending))
                                .arg(Math.round(downloadProgress.value * 100))
                        }
                    }
                    SettingsButton {
                        id: cancelDownload
                        objectName: "localAiCancel_" + (root.pending ? root.pending.id : "")
                        text: qsTr("Cancel")
                        kind: "ghost"
                        size: "sm"
                        onClicked: root.ai.cancelModelDownload(root.pending.id)
                    }
                }

                AppProgressBar {
                    id: downloadProgress
                    Layout.fillWidth: true
                    Layout.maximumWidth: AppTheme.settingsFieldMaxWidth
                    visible: root.downloading
                    indeterminate: root.downloading && root.pending.downloadState === "held"
                    value: {
                        root.revision
                        return root.downloading ? root.ai.modelProgress(root.pending.id) : 0
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.maximumWidth: AppTheme.settingsFieldMaxWidth
                    visible: !!root.pending && !root.downloading
                    SettingsHint {
                        objectName: "localAiDownloadError_" + root.capability
                        color: AppTheme.stormDanger
                        text: !root.pending ? "" : root.pending.downloadState === "paused"
                            ? qsTr("Download paused. Try again.")
                            : (root.pending.downloadError || qsTr("Could not download %1.")
                               .arg(root.nameOf(root.pending)))
                    }
                    SettingsButton {
                        id: retryDownload
                        objectName: "localAiRetry_" + (root.pending ? root.pending.id : "")
                        text: qsTr("Retry")
                        kind: "ghost"
                        size: "sm"
                        onClicked: root.choose(root.pending.id)
                    }
                }

                SettingsHint {
                    visible: root.importStatus.running === true
                    text: qsTr("Checking your model…")
                }

                SettingsHint {
                    objectName: "localAiImportError_" + root.capability
                    visible: text.length > 0
                    text: root.importStatus.error || ""
                    color: AppTheme.stormDanger
                }

                Loader {
                    Layout.fillWidth: true
                    active: root.capability === "dictation" && root.selected.length > 0
                    visible: active
                    sourceComponent: LocalAiDictationOptions { card: root }
                }

                NativeFileDialog {
                    id: importDialog
                    title: root.folder ? qsTr("Choose a translation model folder")
                                       : qsTr("Choose a model file")
                    fileMode: root.folder ? "folder" : "open"
                    onAccepted: root.ai.importModel(selectedFile, root.capability)
                }

                ConfirmDialog {
                    id: removeDialog
                    property var modelInfo: null
                    objectName: "localAiRemoveDialog_" + (modelInfo ? modelInfo.id : "")
                    title: qsTr("Remove this model?")
                    parent: Overlay.overlay
                    message: qsTr("Lightning will delete %1 from this device.")
                               .arg(modelInfo ? root.nameOf(modelInfo) : "")
                    confirmName: "localAiRemoveConfirm_" + (modelInfo ? modelInfo.id : "")
                    confirmText: qsTr("Remove")
                    confirmKind: "dangerPrimary"
                    onAccepted: root.ai.removeModel(modelInfo.id)
                }

                Component {
                    id: translationOptions
                    LocalAiTranslationOptions { card: root }
                }
                Component {
                    id: ocrOptions
                    LocalAiOcrOptions { card: root }
                }
                Component {
                    id: modelOptions
                    LocalAiTranscriptionOptions { card: root }
                }

                function focusDownloadAction() {
                    if (cancelDownload.visible)
                        cancelDownload.forceActiveFocus(Qt.TabFocusReason)
                    else if (retryDownload.visible)
                        retryDownload.forceActiveFocus(Qt.TabFocusReason)
                }
                function openImport() { importDialog.open() }
                function confirmRemoval(model) {
                    removeDialog.modelInfo = model
                    removeDialog.open()
                }
            }
        }
    }

    function modelById(id) {
        return modelList.find(model => model.id === id) || null
    }

    function languageName(code) {
        if (!code)
            return ""
        const effective = app.localization ? app.localization.effectiveLanguage : AppLocale.name
        return ai.languageName(code, effective || AppLocale.name)
    }

    function nameOf(model) {
        if (capability === "translation" && model.pairs && model.pairs.length) {
            return model.pairs.map(pair => {
                const source = languageName(pair.source)
                const target = languageName(pair.target)
                return root.mirrored
                    ? qsTr("\u200f%1 ← %2").arg("\u2068" + source + "\u2069")
                                           .arg("\u2068" + target + "\u2069")
                    : qsTr("%1 → %2").arg(source).arg(target)
            }).join(", ")
        }
        if (capability === "ocr" && model.languages && model.languages.length)
            return model.languages.map(code => languageName(code)).join(", ")
        switch (model.id) {
        case "whisper-tiny-q5_1": return qsTr("Tiny")
        case "whisper-base-q5_1": return qsTr("Base")
        case "whisper-small-q5_1": return qsTr("Small")
        case "qwen2.5-1.5b-instruct-q4_k_m": return qsTr("Qwen 2.5 1.5B")
        default: return model.displayName || model.id
        }
    }

    function summaryOf(model) {
        const name = nameOf(model)
        const size = sizeOf(model.sizeBytes)
        const detail = model.compatibility !== "ok" ? qsTr("Unavailable")
            : model.imported ? qsTr("Your own")
            : model.state === "installed" ? qsTr("On this device")
            : model.recommended ? qsTr("Recommended")
            : model.id === "whisper-small-q5_1" ? qsTr("More accurate")
            : model.id === "whisper-tiny-q5_1" ? qsTr("Fastest")
            : ""
        if (!size)
            return detail ? qsTr("%1, %2").arg(name).arg(detail) : name
        return detail ? qsTr("%1, %2, %3").arg(name).arg(size).arg(detail)
                      : qsTr("%1, %2").arg(name).arg(size)
    }

    function sizeOf(bytes) {
        const locale = Qt.locale(AppLocale.name)
        if (bytes >= 1024 * 1024 * 1024)
            return qsTr("%1 GB").arg((bytes / (1024 * 1024 * 1024)).toLocaleString(locale, "f", 1))
        if (bytes >= 1024 * 1024)
            return qsTr("%1 MB").arg((bytes / (1024 * 1024)).toLocaleString(locale, "f", 0))
        if (bytes >= 1024)
            return qsTr("%1 KB").arg((bytes / 1024).toLocaleString(locale, "f", 0))
        return bytes > 0 ? qsTr("%1 B").arg(bytes.toLocaleString(locale, "f", 0)) : ""
    }

    function choose(id) {
        ai.chooseModel(capability, id)
        if (pending && options.item)
            Qt.callLater(options.item.focusDownloadAction)
    }
    function openImport() { options.item.openImport() }
    function confirmRemoval(model) { options.item.confirmRemoval(model) }
}
