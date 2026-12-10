import QtQuick
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    property string capability: "dictation"

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    readonly property var dictation: ai ? ai.dictation : null
    readonly property var languageCodes: {
        var revision = ai ? ai.revision : 0
        if (!ai || !dictation)
            return []
        var selected = ai.selectedModels("dictation")
        var models = ai.models("dictation")
        var codes = []
        for (var i = 0; i < models.length; ++i) {
            var model = models[i]
            if (selected.length > 0 && selected.indexOf(model.id) < 0)
                continue
            var languages = model.languages || []
            for (var j = 0; j < languages.length; ++j) {
                if (codes.indexOf(languages[j]) < 0)
                    codes.push(languages[j])
            }
        }
        var current = dictation.language
        if (current !== "auto" && codes.indexOf(current) < 0)
            codes.push(current)
        codes.sort()
        return codes
    }
    readonly property var languageRows: {
        var rows = [ { label: qsTr("Automatic"), value: "auto" } ]
        var codes = root.languageCodes
        for (var i = 0; i < codes.length; ++i)
            rows.push({ label: codes[i], value: codes[i] })
        return rows
    }

    SettingsChoiceRow {
        label: qsTr("Spoken language")
        AppComboBox {
            id: languageCombo
            objectName: "dictationLanguageCombo"
            Layout.fillWidth: true
            textRole: "label"
            valueRole: "value"
            model: root.languageRows
            Accessible.name: qsTr("Dictation language")
            function syncFromSetting() {
                if (root.dictation)
                    syncToValue(root.dictation.language)
            }
            Component.onCompleted: syncFromSetting()
            onModelChanged: syncFromSetting()
            Connections {
                target: root.dictation
                function onLanguageChanged() { languageCombo.syncFromSetting() }
            }
            onActivated: if (root.dictation)
                root.dictation.language = currentValue
        }
    }
}
