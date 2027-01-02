import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "translationResultBar"

    property string roomId: ""
    property string eventId: ""
    property string paneId: ""
    property string viewRootId: ""
    readonly property bool showTranslation: !showOriginalToggle.checked

    Layout.fillWidth: true
    spacing: AppTheme.spacing8

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    property int revisionTick: 0
    readonly property var state: {
        if (!ai)
            return ({ state: "none" })
        revisionTick
        if (typeof ai.resultForPane === "function")
            return ai.resultForPane(paneId, eventId, "translation", viewRootId)
        if (typeof ai.result === "function")
            return ai.result(eventId, "translation")
        return ({ state: "none" })
    }
    readonly property var routes: {
        revisionTick
        return ai ? ai.translationRoutes() : ({})
    }
    readonly property var resultParams: state.params || ({})
    readonly property string resultSource: String(resultParams.source || "")
    readonly property string resultTarget: String(
        resultParams.target || state.language || "")
    readonly property bool targetRightToLeft: root.isRtlCode(resultTarget)
    readonly property var sourceRows: {
        var codes = Object.keys(routes)
        if (resultSource && codes.indexOf(resultSource) < 0)
            codes.push(resultSource)
        codes.sort()
        return root.rowsFor(codes)
    }
    readonly property var targetRows: {
        var source = String(sourceCombo.currentValue || resultSource || "")
        var rows = root.targetRowsFor(source)
        if (resultTarget && !root.rowsContain(rows, resultTarget))
            rows.push({ label: root.languageName(resultTarget),
                        value: resultTarget })
        return rows
    }
    readonly property string statusText: {
        var code = resultTarget
        var source = resultSource
        if (!(source && code) || source === code)
            return ""
        if (state.state === "done")
            return qsTr("Translated from %1 to %2 on this device · may be inaccurate")
                .arg(languageName(source)).arg(languageName(code))
        if (state.state === "queued" || state.state === "running")
            return qsTr("Translating from %1 to %2 on this device")
                .arg(languageName(source)).arg(languageName(code))
        return ""
    }

    Connections {
        target: root.ai
        function onRevisionChanged() { root.revisionTick++ }
    }

    function isRtlCode(code) {
        var base = String(code || "").toLowerCase().split(/[-_]/)[0]
        return base === "ar" || base === "he" || base === "fa" || base === "ur"
    }

    function languageName(code) {
        if (ai && typeof ai.languageName === "function" && typeof app !== "undefined") {
            var shown = app.localization ? app.localization.effectiveLanguage : ""
            return ai.languageName(code, shown || AppLocale.name)
        }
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

    function rowsFor(codes) {
        var rows = []
        for (var i = 0; i < codes.length; ++i)
            rows.push({ label: languageName(codes[i]), value: codes[i] })
        return rows
    }

    function rowsContain(rows, code) {
        for (var i = 0; i < rows.length; ++i) {
            if (rows[i].value === code)
                return true
        }
        return false
    }

    function targetRowsFor(source) {
        return root.rowsFor(routes[source] || [])
    }

    function preferredTarget(source) {
        var current = String(targetCombo.currentValue || "")
        var rows = targetRowsFor(source)
        if (rowsContain(rows, current))
            return current
        return rows.length > 0 ? String(rows[0].value) : ""
    }

    function syncPickers() {
        if (resultSource)
            sourceCombo.syncToValue(resultSource)
        if (resultTarget)
            targetCombo.syncToValue(resultTarget)
    }

    function rerunWith(source, target) {
        if (!ai || !rowsContain(targetRowsFor(source), target)
                || roomId.length === 0 || eventId.length === 0)
            return
        var params = { source: source, target: target }
        if (paneId.length > 0 && typeof ai.runForEventInView === "function")
            ai.runForEventInView(paneId, viewRootId, "translation", roomId,
                                 eventId, params)
        else if (typeof ai.runForEvent === "function")
            ai.runForEvent("translation", roomId, eventId, params)
        sourceCombo.syncToValue(source)
        targetCombo.syncToValue(target)
    }

    onResultSourceChanged: root.syncPickers()
    onResultTargetChanged: root.syncPickers()
    onRoutesChanged: root.syncPickers()
    onEventIdChanged: showOriginalToggle.checked = false
    onRoomIdChanged: showOriginalToggle.checked = false
    onPaneIdChanged: showOriginalToggle.checked = false
    onViewRootIdChanged: showOriginalToggle.checked = false

    Label {
        objectName: "translationLabel"
        Layout.fillWidth: true
        text: root.statusText
        textFormat: Text.PlainText
        visible: text.length > 0
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.settingsHintSize
        wrapMode: Text.WordWrap
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8

        AppComboBox {
            id: sourceCombo
            objectName: "translationSourceCombo"
            Layout.fillWidth: true
            storm: true
            enabled: Object.keys(root.routes).length > 0
            textRole: "label"
            valueRole: "value"
            model: root.sourceRows
            Accessible.name: qsTr("Source language")
            Component.onCompleted: root.syncPickers()
            onActivated: root.rerunWith(String(currentValue || ""),
                                         root.preferredTarget(
                                             String(currentValue || "")))
        }
        AppComboBox {
            id: targetCombo
            objectName: "translationTargetCombo"
            Layout.fillWidth: true
            storm: true
            enabled: root.targetRowsFor(String(sourceCombo.currentValue
                                               || root.resultSource)).length > 0
            textRole: "label"
            valueRole: "value"
            model: root.targetRows
            Accessible.name: qsTr("Target language")
            Component.onCompleted: root.syncPickers()
            onActivated: root.rerunWith(
                             String(sourceCombo.currentValue
                                    || root.resultSource || ""),
                             String(currentValue || ""))
        }
    }

    AppButton {
        id: showOriginalToggle
        objectName: "translationShowOriginalOnly"
        checkable: true
        text: qsTr("Show original only")
        Accessible.name: qsTr("Show original only")
    }
}
