import QtQuick
import QtQuick.Layouts
import MatrixClient

SettingsChoiceRow {
    id: root

    required property var card
    readonly property var dictation: card.ai.dictation
    readonly property var languageRows: {
        const model = card.modelById(card.selected[0] || "")
        const codes = model ? Array.from(model.languages || []) : []
        const current = dictation.language
        if (current !== "auto" && !codes.includes(current))
            codes.push(current)
        const rows = codes.map(code => ({ label: card.languageName(code), value: code }))
                          .sort((a, b) => a.label.localeCompare(b.label))
        rows.unshift({ label: qsTr("Automatic"), value: "auto" })
        return rows
    }

    label: qsTr("Spoken language")
    Layout.topMargin: 0

    SettingsComboBox {
        id: languageCombo
        objectName: "dictationLanguageCombo"
        textRole: "label"
        valueRole: "value"
        model: root.languageRows
        Accessible.name: qsTr("Spoken language")
        Component.onCompleted: syncToValue(root.dictation.language)
        onActivated: root.dictation.language = currentValue
        Connections {
            target: root.dictation
            function onLanguageChanged() { languageCombo.syncToValue(root.dictation.language) }
        }
    }
}
