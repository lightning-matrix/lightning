import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

SettingsChoiceRow {
    id: root

    required property var card
    readonly property string sharedValue: ":voice"
    readonly property string importValue: ":import"
    readonly property var currentModel: card.modelById(card.selected[0] || "")
    readonly property bool sharing: {
        card.revision
        return card.capability === "dictation" && card.ai.usesTranscriptionModel()
    }
    readonly property bool canShare: {
        card.revision
        if (card.capability !== "dictation" || !card.ai.capabilityEnabled("transcription"))
            return false
        const model = card.modelById(card.ai.selectedModel("transcription"))
        return model && model.compatibility === "ok"
    }
    readonly property string selectedValue: sharing ? sharedValue : currentModel?.id ?? ""
    readonly property var rows: {
        const entries = []
        if (canShare)
            entries.push({ label: qsTr("Same model as voice messages"), value: sharedValue })
        for (const model of card.modelList) {
            if (model.compatibility === "ok")
                entries.push({ label: card.summaryOf(model), value: model.id })
        }
        entries.push({ label: card.importText, value: importValue })
        return entries
    }

    label: qsTr("Model")
    Layout.topMargin: 0

    RowLayout {
        Layout.fillWidth: true
        Layout.maximumWidth: AppTheme.settingsFieldMaxWidth + actions.implicitWidth + spacing
        spacing: AppTheme.spacing4

        SettingsComboBox {
            id: modelCombo
            objectName: "localAiModelCombo_" + root.card.capability
            Accessible.name: qsTr("Model")
            enabled: !root.card.busy
            textRole: "label"
            valueRole: "value"
            model: root.rows
            restoreAfterModelReset: false
            displayText: root.sharing ? qsTr("Same model as voice messages")
                        : root.currentModel ? root.card.summaryOf(root.currentModel)
                        : qsTr("Choose a model")
            Component.onCompleted: syncToValue(root.selectedValue)
            Connections {
                target: root
                function onSelectedValueChanged() { modelCombo.syncToValue(root.selectedValue) }
            }
            onActivated: index => {
                const value = valueAt(index)
                if (value === root.importValue)
                    root.card.openImport()
                else
                    root.card.choose(value === root.sharedValue ? "" : value)
                if (!syncToValue(root.selectedValue))
                    currentIndex = -1
            }
        }

        IconButton {
            id: actions
            objectName: "localAiModelMenu_" + root.card.capability
            iconName: "more_vert"
            size: "md"
            storm: true
            enabled: !!root.currentModel
            Accessible.name: qsTr("Model options")
            ToolTip.text: Accessible.name
            ToolTip.visible: hovered || visualFocus
            ToolTip.delay: 500
            onClicked: modelMenu.popup(actions, actions.mirrored ? 0 : actions.width - modelMenu.width,
                                          actions.height)

            AppMenu {
                id: modelMenu

                AppMenuItem {
                    objectName: "localAiRemove_" + (root.currentModel?.id ?? "")
                    text: qsTr("Remove from this device")
                    iconName: "delete"
                    enabled: !root.card.busy
                    onTriggered: root.card.confirmRemoval(root.currentModel)
                }
                AppMenuItem {
                    objectName: "localAiModelAbout"
                    text: qsTr("About this model")
                    iconName: "info"
                    onTriggered: {
                        details.modelInfo = root.currentModel
                        details.open()
                    }
                }
            }
        }
    }

    AppDialog {
        id: details
        objectName: "localAiModelDetails"

        property var modelInfo: null
        readonly property string engineVersion: modelInfo
            ? root.card.engines.find(engine => engine.id === modelInfo.engine)?.version ?? ""
            : ""

        parent: Overlay.overlay
        width: Math.min(420, parent ? parent.width - AppTheme.spacing16 * 2 : 420)
        title: modelInfo ? root.card.nameOf(modelInfo) : ""
        showClose: true

        contentItem: DialogBody {
            spacing: AppTheme.spacing8

            SettingsHint {
                text: qsTr("Publisher: %1").arg(details.modelInfo?.publisher || qsTr("Unknown"))
            }

            SettingsHint {
                text: qsTr("Licence: %1").arg(details.modelInfo?.license || qsTr("Unknown"))
            }

            SettingsButton {
                text: qsTr("Open licence")
                kind: "ghost"
                visible: /^https:\/\//i.test(details.modelInfo?.licenseUrl || "")
                onClicked: Qt.openUrlExternally(details.modelInfo.licenseUrl)
            }

            SettingsHint {
                text: qsTr("Engine: %1").arg(details.modelInfo
                    ? [details.modelInfo.engine, details.engineVersion].filter(Boolean).join(" ")
                    : "")
            }

            SettingsHint {
                text: qsTr("Languages: %1").arg(details.modelInfo?.languages?.length
                    ? details.modelInfo.languages.map(code => root.card.languageName(code)).join(", ")
                    : qsTr("Unknown"))
            }
        }
    }
}
