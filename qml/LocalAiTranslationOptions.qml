import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "localAiTranslationOptions"

    property string capability: "translation"

    Layout.fillWidth: true
    spacing: AppTheme.spacing8

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    readonly property int revision: ai ? ai.revision : 0
    readonly property var installedPairs: {
        var pairs = []
        revision
        if (!ai || typeof ai.models !== "function")
            return pairs
        var models = ai.models("translation") || []
        for (var i = 0; i < models.length; ++i) {
            if (models[i].state !== "installed")
                continue
            var listed = models[i].languagePairs || []
            for (var j = 0; j < listed.length; ++j) {
                var pair = listed[j]
                if (pair && pair.source && pair.target)
                    pairs.push([String(pair.source), String(pair.target)])
                else if (pair && pair.length >= 2)
                    pairs.push([String(pair[0]), String(pair[1])])
            }
        }
        return pairs
    }
    readonly property var targetRows: {
        var codes = []
        for (var i = 0; i < installedPairs.length; ++i) {
            var code = installedPairs[i][1]
            if (code && codes.indexOf(code) < 0)
                codes.push(code)
        }
        codes.sort()
        var rows = [{ label: qsTr("Interface language"), value: "" }]
        for (var j = 0; j < codes.length; ++j)
            rows.push({ label: root.languageName(codes[j]), value: codes[j] })
        return rows
    }
    readonly property string currentTarget: {
        revision
        if (!ai || typeof ai.translationTarget !== "function")
            return ""
        return String(ai.translationTarget() || "")
    }

    function languageName(code) {
        var loc = null
        if (typeof app !== "undefined" && app && app.localization)
            loc = app.localization
        if (loc && typeof loc.endonymOf === "function") {
            var name = loc.endonymOf(code) || loc.englishNameOf(code)
            if (name)
                return name
        }
        return String(code).toUpperCase()
    }

    function syncTarget() {
        targetCombo.syncToValue(currentTarget)
    }

    Connections {
        target: root.ai
        function onRevisionChanged() { root.syncTarget() }
        function onSettingsChanged() { root.syncTarget() }
    }

    SettingsChoiceRow {
        label: qsTr("Default translation target")
        AppComboBox {
            id: targetCombo
            objectName: "translationDefaultTargetCombo"
            Layout.fillWidth: true
            enabled: root.installedPairs.length > 0
            textRole: "label"
            valueRole: "value"
            model: root.targetRows
            Accessible.name: qsTr("Default translation target")
            Component.onCompleted: root.syncTarget()
            onModelChanged: root.syncTarget()
            onActivated: {
                if (root.ai && typeof root.ai.setTranslationTarget === "function")
                    root.ai.setTranslationTarget(String(currentValue || ""))
            }
        }
    }

    Label {
        objectName: "translationNoModelLabel"
        Layout.fillWidth: true
        visible: root.ai && root.installedPairs.length === 0
        text: qsTr("No translation model is installed. Download or import one to translate messages on this device.")
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.settingsHintSize
        wrapMode: Text.WordWrap
    }

    Label {
        objectName: "translationTargetHint"
        Layout.fillWidth: true
        visible: root.installedPairs.length > 0
        text: qsTr("New translations use this target unless you choose another for a message.")
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.settingsHintSize
        wrapMode: Text.WordWrap
    }
}
