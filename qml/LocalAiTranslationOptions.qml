import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    required property var card
    readonly property var installed: card.modelList.filter(model => model.state === "installed")
    readonly property var available: card.modelList
        .filter(model => model.state !== "installed" && model.compatibility === "ok")
        .map(model => ({ label: card.summaryOf(model), value: model.id, name: card.nameOf(model) }))
        .sort((a, b) => a.name.localeCompare(b.name))
    readonly property var targets: {
        card.revision
        const routes = card.ai.translationRoutes()
        const codes = []
        for (const source in routes) {
            for (const target of routes[source]) {
                if (!codes.includes(target))
                    codes.push(target)
            }
        }
        const rows = codes.map(code => ({ label: card.languageName(code), value: code }))
                          .sort((a, b) => a.label.localeCompare(b.label))
        rows.unshift({ label: qsTr("Interface language"), value: "" })
        return rows
    }
    readonly property string target: {
        card.revision
        return card.ai.translationTarget()
    }

    spacing: AppTheme.spacing6

    SettingsChoiceRow {
        label: qsTr("Target language")
        Layout.topMargin: 0
        visible: root.installed.length > 0

        SettingsComboBox {
            id: targetCombo
            objectName: "translationDefaultTargetCombo"
            enabled: root.targets.length > 1
            textRole: "label"
            valueRole: "value"
            model: root.targets
            Accessible.name: qsTr("Target language")
            Component.onCompleted: syncTarget()
            onModelChanged: syncTarget()
            onActivated: root.card.ai.setTranslationTarget(currentValue)

            function syncTarget() {
                if (count > 0)
                    syncToValue(indexOfValue(root.target) >= 0 ? root.target : "")
            }

            Connections {
                target: root
                function onTargetChanged() { targetCombo.syncTarget() }
            }
        }
    }

    Repeater {
        model: root.installed
        delegate: RowLayout {
            required property var modelData

            Layout.fillWidth: true
            Layout.maximumWidth: AppTheme.settingsFieldMaxWidth
            spacing: AppTheme.spacing8

            SettingsHint {
                text: root.card.nameOf(modelData)
            }
            SettingsButton {
                objectName: "localAiRemove_" + modelData.id
                text: qsTr("Remove")
                Accessible.name: qsTr("Remove %1").arg(root.card.nameOf(modelData))
                kind: "ghost"
                size: "sm"
                onClicked: root.card.confirmRemoval(modelData)
            }
        }
    }

    SettingsHint {
        objectName: "translationNoModelLabel"
        visible: root.installed.length === 0 && root.available.length === 0
        text: qsTr("No translation model is installed.")
    }

    SettingsButton {
        objectName: "translationAddPair"
        visible: root.available.length > 0
        enabled: !root.card.busy
        kind: "ghost"
        Layout.maximumWidth: parent.width
        text: root.installed.length === 0 ? qsTr("Add a language pair to translate messages.")
                                         : qsTr("Add a language pair…")
        onClicked: pairDialog.open()
    }

    SettingsButton {
        objectName: "localAiImport_translation"
        enabled: !root.card.busy
        text: root.card.importText
        onClicked: root.card.openImport()
    }

    AppDialog {
        id: pairDialog
        parent: Overlay.overlay
        width: Math.min(420, parent ? parent.width - AppTheme.spacing16 * 2 : 420)
        title: qsTr("Add a language pair")
        showClose: true
        onOpened: pairCombo.forceActiveFocus(Qt.TabFocusReason)

        contentItem: ColumnLayout {
            SettingsComboBox {
                id: pairCombo
                objectName: "translationAddPairCombo"
                displayText: qsTr("Choose a language pair")
                Accessible.name: displayText
                filterable: true
                filterPlaceholder: qsTr("Search language pairs")
                textRole: "label"
                valueRole: "value"
                model: root.available
                currentIndex: -1
                onActivated: index => {
                    const value = valueAt(index)
                    pairDialog.close()
                    root.card.choose(value)
                    currentIndex = -1
                }
            }
        }
    }
}
