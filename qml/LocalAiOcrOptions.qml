import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    required property var card
    readonly property int limit: card.ai.maxSelectedModels("ocr")
    readonly property string selectionKey: card.selected.join("\n")
    readonly property var rows: card.modelList
        .filter(model => model.compatibility === "ok" && !card.selected.includes(model.id))
        .map(model => ({ label: card.summaryOf(model), value: model.id, name: card.nameOf(model) }))
        .sort((a, b) => a.name.localeCompare(b.name))

    spacing: AppTheme.spacing6

    Flow {
        Layout.fillWidth: true
        visible: root.selectionKey !== ""
        spacing: AppTheme.spacing4

        Repeater {
            model: root.selectionKey === "" ? [] : root.selectionKey.split("\n")
            delegate: AppButton {
                required property string modelData
                readonly property var info: root.card.modelById(modelData)
                objectName: "localAiUse_" + modelData
                width: Math.min(implicitWidth, parent.width)
                storm: true
                size: "sm"
                minWidth: 0
                iconName: "close"
                text: info ? root.card.nameOf(info) : ""
                Accessible.name: qsTr("Remove %1").arg(text)
                enabled: !root.card.busy
                onClicked: {
                    root.card.ai.setModelSelected("ocr", modelData, false)
                    languageCombo.forceActiveFocus(Qt.TabFocusReason)
                }
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.maximumWidth: AppTheme.settingsFieldMaxWidth
        spacing: AppTheme.spacing4

        SettingsComboBox {
            id: languageCombo

            objectName: "localAiAddLanguage"
            enabled: !root.card.busy && root.card.selected.length < root.limit && count > 0
            displayText: qsTr("Add language")
            Accessible.name: displayText
            filterable: true
            filterPlaceholder: qsTr("Search languages")
            textRole: "label"
            valueRole: "value"
            model: root.rows
            currentIndex: -1
            onActivated: index => {
                root.card.choose(valueAt(index))
                currentIndex = -1
            }
        }
        IconButton {
            id: importLanguage
            objectName: "localAiImport_ocr"
            iconName: "folder"
            size: "md"
            storm: true
            enabled: !root.card.busy && root.card.selected.length < root.limit
            Accessible.name: root.card.importText
            ToolTip.text: Accessible.name
            ToolTip.visible: hovered || visualFocus
            ToolTip.delay: 500
            onClicked: root.card.openImport()
        }
    }

    SettingsHint {
        objectName: "localAiMaxHint_ocr"
        visible: root.card.selected.length >= root.limit
        text: qsTr("Remove a language to add another.")
    }
}
