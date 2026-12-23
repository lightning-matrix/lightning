import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Shapes
import MatrixClient

ColumnLayout {
    id: editor
    objectName: "gradientEditor"

    property string role: "background"
    property color baseColor: AppTheme.surfaceFlat(role)
    property var gradedPalette: AppTheme.paletteForTheme(12)
    property int selectedStop: -1
    signal stopSelected(int index)
    readonly property int minStops: 2
    readonly property int maxStops: 3

    spacing: AppTheme.spacing8

    readonly property bool available: typeof app !== "undefined" && app
                                      && !!app.customTheme
                                      && app.customTheme.isGradientRole(role)
    readonly property var stored: {
        if (!editor.available)
            return null
        var all = app.customTheme.gradients
        return all && all[editor.role] ? all[editor.role] : null
    }
    readonly property bool hasGradient: !!editor.stored
    readonly property bool radial: editor.hasGradient && editor.stored.type === "radial"
    readonly property int stopCount: editor.hasGradient ? editor.stored.stops.length : 0

    onHasGradientChanged: {
        if (!editor.hasGradient && editor.selectedStop >= 0)
            editor.stopSelected(-1)
        else if (editor.hasGradient && editor.selectedStop < 0 && editor.available
                 && editor.autoSelect)
            editor.stopSelected(0)
    }
    property bool autoSelect: true

    function stopAt(i) {
        if (!editor.hasGradient)
            return editor.baseColor
        return editor.stored.stops[Math.max(0, Math.min(editor.stopCount - 1, i))]
    }
    function hexOf(c) {
        return Qt.color(String(c)).toString().toUpperCase()
    }
    function stepped(c, amount) {
        var q = Qt.color(String(c))
        var l = q.hslLightness
        var nl = l < 0.5 ? Math.min(1, l + amount) : Math.max(0, l - amount)
        return editor.hexOf(Qt.hsla(Math.max(0, q.hslHue), q.hslSaturation, nl, 1))
    }
    function mixed(a, b, t) {
        var x = Qt.color(String(a))
        var y = Qt.color(String(b))
        return editor.hexOf(Qt.rgba(x.r + (y.r - x.r) * t,
                                    x.g + (y.g - x.g) * t,
                                    x.b + (y.b - x.b) * t, 1))
    }
    readonly property string baseHex: editor.hexOf(editor.baseColor)
    readonly property string accentHex: {
        var pal = editor.gradedPalette
        if (pal && pal.accent !== undefined)
            return editor.hexOf(pal.accent)
        return editor.baseHex
    }

    readonly property var presets: [
        { key: "soft", label: qsTr("Soft fade"),
          spec: { type: "linear", angle: 180,
                  stops: [editor.baseHex, editor.stepped(editor.baseColor, 0.07)] } },
        { key: "strong", label: qsTr("Strong fade"),
          spec: { type: "linear", angle: 180,
                  stops: [editor.baseHex, editor.stepped(editor.baseColor, 0.16)] } },
        { key: "diagonal", label: qsTr("Diagonal"),
          spec: { type: "linear", angle: 135,
                  stops: [editor.stepped(editor.baseColor, 0.12), editor.baseHex] } },
        { key: "glow", label: qsTr("Glow"),
          spec: { type: "radial", angle: 180,
                  stops: [editor.stepped(editor.baseColor, 0.12), editor.baseHex] } },
        { key: "accent", label: qsTr("Accent wash"),
          spec: { type: "linear", angle: 180,
                  stops: [editor.baseHex,
                          editor.mixed(editor.baseHex, editor.accentHex, 0.3)] } },
    ]

    function positionsOf() {
        var n = editor.stopCount
        var p = editor.hasGradient ? editor.stored.positions : undefined
        var out = []
        for (var i = 0; i < n; ++i)
            out.push(p && p.length === n ? p[i] : (n > 1 ? i / (n - 1) : 0))
        return out
    }
    function colourAtPosition(position) {
        var stops = editor.hasGradient ? editor.stored.stops : []
        var pos = editor.positionsOf()
        if (stops.length === 0)
            return editor.baseHex
        if (position <= pos[0])
            return editor.hexOf(stops[0])
        for (var i = 0; i < stops.length - 1; ++i) {
            if (position <= pos[i + 1]) {
                var span = pos[i + 1] - pos[i]
                return editor.mixed(stops[i], stops[i + 1],
                                    span > 0 ? (position - pos[i]) / span : 1)
            }
        }
        return editor.hexOf(stops[stops.length - 1])
    }

    function specWith(changes) {
        var spec = {
            type: editor.hasGradient ? editor.stored.type : "linear",
            angle: editor.hasGradient ? editor.stored.angle : 180,
            stops: editor.hasGradient ? editor.stored.stops.slice(0)
                                      : [editor.baseHex,
                                         editor.stepped(editor.baseColor, 0.10)]
        }
        // Positions travel with the stops they belong to: a caller that
        // changes the stop list passes the matching positions (or none).
        if (editor.hasGradient && !("stops" in changes))
            spec.positions = editor.positionsOf()
        for (var k in changes)
            spec[k] = changes[k]
        if (spec.positions === undefined)
            delete spec.positions
        return spec
    }
    function moveStop(i, position) {
        if (!editor.hasGradient || i < 0 || i >= editor.stopCount)
            return false
        var pos = editor.positionsOf()
        var lo = i > 0 ? pos[i - 1] : 0
        var hi = i < pos.length - 1 ? pos[i + 1] : 1
        pos[i] = Math.round(Math.max(lo, Math.min(hi, position)) * 100) / 100
        return editor.write(editor.specWith({ positions: pos }), true)
    }
    function addStopAt(position) {
        if (!editor.hasGradient || editor.stopCount >= editor.maxStops)
            return -1
        var p = Math.round(Math.max(0, Math.min(1, position)) * 100) / 100
        var pos = editor.positionsOf()
        var stops = editor.stored.stops.slice(0)
        var at = 0
        while (at < pos.length && pos[at] <= p)
            ++at
        var colour = editor.colourAtPosition(p)
        stops.splice(at, 0, colour)
        pos.splice(at, 0, p)
        if (!editor.write(editor.specWith({ stops: stops, positions: pos })))
            return -1
        return at
    }
    function removeStopAt(i) {
        if (!editor.hasGradient || editor.stopCount <= editor.minStops
                || i < 0 || i >= editor.stopCount)
            return false
        var stops = editor.stored.stops.slice(0)
        var pos = editor.positionsOf()
        stops.splice(i, 1)
        pos.splice(i, 1)
        return editor.write(editor.specWith({ stops: stops, positions: pos }))
    }
    // `drag`: one sample of a gesture (a stop dragged, the angle slider, the
    // picker); those merge into one undo step. Any other write is a step of
    // its own.
    function write(spec, drag) {
        if (drag !== true)
            app.customTheme.sealUndoStep()
        for (var i = 0; i < spec.stops.length; ++i) {
            if (!app.customTheme.isValidColor(spec.stops[i]))
                return false
        }
        return app.customTheme.setGradient(editor.role, spec)
    }
    function setStop(i, text) {
        var hex = String(text).trim().toUpperCase()
        if (hex.length > 0 && hex.charAt(0) !== "#")
            hex = "#" + hex
        if (!app.customTheme.isValidColor(hex))
            return false
        var stops = editor.specWith({}).stops
        stops[i] = hex
        return editor.write(editor.specWith({ stops: stops }), true)
    }
    // 0 solid, 1 linear, 2 radial.
    function chooseFill(index) {
        if (index === 0) {
            if (editor.hasGradient) {
                app.customTheme.sealUndoStep()
                app.customTheme.resetGradient(editor.role)
            }
            return
        }
        var type = index === 2 ? "radial" : "linear"
        if (editor.hasGradient) {
            if (editor.stored.type !== type)
                editor.write(editor.specWith({ type: type }))
            return
        }
        var lifted = editor.stepped(editor.baseColor, 0.10)
        editor.write({ type: type, angle: 180,
                       stops: index === 2 ? [lifted, editor.baseHex]
                                          : [editor.baseHex, lifted] })
    }
    function applyPreset(spec) {
        if (!editor.write({ type: spec.type, angle: spec.angle,
                            stops: spec.stops.slice(0) }))
            return false
        if (editor.selectedStop >= spec.stops.length)
            editor.stopSelected(-1)
        return true
    }
    function reverseStops() {
        var stops = editor.specWith({}).stops
        var pos = editor.positionsOf()
        stops.reverse()
        pos.reverse()
        for (var i = 0; i < pos.length; ++i)
            pos[i] = Math.round((1 - pos[i]) * 100) / 100
        if (!editor.write(editor.specWith({ stops: stops, positions: pos })))
            return
        if (editor.selectedStop >= 0)
            editor.stopSelected(stops.length - 1 - editor.selectedStop)
    }
    function stopName(i) {
        if (i === 0)
            return editor.radial ? qsTr("Centre") : qsTr("Start")
        if (i === editor.stopCount - 1)
            return editor.radial ? qsTr("Edge") : qsTr("End")
        return qsTr("Middle")
    }

    readonly property var failures: {
        if (!editor.available || !editor.hasGradient)
            return []
        return app.customTheme.auditWithGradients(editor.gradedPalette,
                                                  app.customTheme.gradients)
    }

    component SectionLabel: Label {
        Layout.fillWidth: true
        color: AppTheme.editorText
        font.family: AppTheme.uiFont
        font.pixelSize: AppTheme.settingsHintSize
        font.weight: AppTheme.weightStrong
    }

    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        color: AppTheme.editorTextSecondary
        font.family: AppTheme.uiFont
        font.pixelSize: AppTheme.textMeta
    }

    SectionLabel {
        objectName: "gradientFillHeading"
        text: qsTr("Fill")
    }

    ThemeEditorSegments {
        Layout.fillWidth: true
        enabled: editor.available
        title: qsTr("Fill")
        options: [
            { text: qsTr("Solid"), name: qsTr("Solid colour"),
              objectName: "gradientFlatButton" },
            { text: qsTr("Linear"), name: qsTr("Linear gradient"),
              objectName: "gradientLinearButton" },
            { text: qsTr("Radial"), name: qsTr("Radial gradient"),
              objectName: "gradientRadialButton" }
        ]
        current: !editor.hasGradient ? 0 : editor.radial ? 2 : 1
        onChosen: (index) => editor.chooseFill(index)
    }

    Flow {
        id: presetFlow
        objectName: "gradientPresets"
        Layout.fillWidth: true
        spacing: AppTheme.spacing6
        visible: editor.available
        readonly property real tileWidth:
            Math.max(30, Math.floor((presetFlow.width - presetFlow.spacing * 4) / 5))
        Repeater {
            model: editor.presets
            delegate: AbstractButton {
                id: preset
                required property var modelData
                objectName: "gradientPreset_" + modelData.key
                width: presetFlow.tileWidth
                height: 28
                hoverEnabled: true
                focusPolicy: Qt.TabFocus
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Use the %1 gradient").arg(modelData.label)
                onClicked: editor.applyPreset(modelData.spec)
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: modelData.label
                Rectangle {
                    anchors.fill: parent
                    radius: AppTheme.radiusSm
                    color: AppTheme.editorInset
                    border.width: preset.hovered || preset.visualFocus ? 2 : 1
                    border.color: preset.hovered || preset.visualFocus
                                  ? AppTheme.editorAccent
                                  : AppTheme.editorBorderStrong
                    ThemedSurface {
                        anchors.fill: parent
                        anchors.margins: 2
                        role: editor.role
                        flatFill: false
                        specOverride: preset.modelData.spec
                    }
                }
            }
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        visible: editor.hasGradient
        spacing: AppTheme.spacing6

        RowLayout {
            Layout.fillWidth: true
            visible: !editor.radial
            spacing: AppTheme.spacing8
            Label {
                text: qsTr("Direction")
                color: AppTheme.editorTextSecondary
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
            Slider {
                id: angleSlider
                objectName: "gradientAngleSlider"
                Layout.fillWidth: true
                from: 0
                to: 345
                stepSize: 15
                padding: 0
                hoverEnabled: true
                implicitHeight: Math.max(24, AppTheme.scaled(18) + 4)
                snapMode: Slider.SnapAlways
                value: editor.hasGradient ? editor.stored.angle : 180
                Accessible.name: qsTr("Gradient angle")
                onMoved: editor.write(editor.specWith({ angle: Math.round(value) }), true)
                background: Rectangle {
                    x: angleSlider.leftPadding
                    y: angleSlider.topPadding + angleSlider.availableHeight / 2 - 2
                    width: angleSlider.availableWidth
                    height: 4
                    radius: AppTheme.radiusPill
                    color: AppTheme.editorInset
                    Rectangle {
                        x: angleSlider.mirrored ? parent.width - width : 0
                        width: (angleSlider.mirrored ? 1 - angleSlider.visualPosition : angleSlider.visualPosition)
                               * parent.width
                        height: parent.height
                        radius: AppTheme.radiusPill
                        color: AppTheme.editorAccent
                    }
                }
                handle: Rectangle {
                    x: angleSlider.leftPadding
                       + angleSlider.visualPosition * (angleSlider.availableWidth - width)
                    y: angleSlider.topPadding + angleSlider.availableHeight / 2 - height / 2
                    width: AppTheme.scaled(18)
                    height: width
                    radius: width / 2
                    color: AppTheme.editorPanel
                    border.width: 1
                    border.color: angleSlider.hovered || angleSlider.pressed
                                  ? AppTheme.editorText
                                  : AppTheme.editorTextSecondary
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: -(AppTheme.focusRingWidth + 1)
                        visible: angleSlider.visualFocus
                        radius: height / 2
                        color: "transparent"
                        border.width: AppTheme.focusRingWidth
                        border.color: AppTheme.editorAccent
                    }
                }
            }
            Label {
                Layout.preferredWidth: 36
                horizontalAlignment: Text.AlignRight
                text: qsTr("%1°").arg(Math.round(angleSlider.value))
                color: AppTheme.editorTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
        }

        SectionLabel {
            objectName: "gradientBarHeading"
            text: qsTr("Gradient colours")
        }

        GradientBar {
            id: stopBar
            Layout.fillWidth: true
            spec: editor.stored
            selectedStop: editor.selectedStop
            maxStops: editor.maxStops
            minStops: editor.minStops
            stopNamer: editor.stopName
            onStopSelected: (index) => editor.stopSelected(index)
            onStopMoved: (index, position) => editor.moveStop(index, position)
            onStopAddRequested: (position) => {
                var at = editor.addStopAt(position)
                if (at >= 0)
                    editor.stopSelected(at)
            }
            onStopRemoveRequested: (index) => {
                if (editor.removeStopAt(index))
                    editor.stopSelected(Math.max(0, Math.min(
                        index, editor.stopCount - 1)))
            }
        }

        Hint {
            objectName: "gradientBarHint"
            text: editor.stopCount < editor.maxStops
                  ? qsTr("Drag to move a colour, click the bar to add one.")
                  : qsTr("Drag to move a colour. Three is the most a gradient holds.")
        }

        Repeater {
            model: editor.stopCount
            delegate: Rectangle {
                id: stopRow
                required property int index
                readonly property bool selected: editor.selectedStop === stopRow.index
                objectName: "gradientStopRow_" + stopRow.index
                Layout.fillWidth: true
                implicitHeight: AppTheme.settingsControlMinHeight + 4
                radius: AppTheme.radiusMd
                color: stopRow.selected ? AppTheme.editorSelection
                     : stopHover.hovered ? AppTheme.editorInset : "transparent"
                border.width: stopRow.selected ? 2 : 0
                border.color: AppTheme.editorAccent

                HoverHandler { id: stopHover }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: AppTheme.spacing6
                    anchors.rightMargin: AppTheme.spacing4
                    spacing: AppTheme.spacing8

                    AbstractButton {
                        id: stopPick
                        objectName: "gradientStopSwatch_" + stopRow.index
                        Layout.preferredWidth: 20 + AppTheme.spacing6
                                               + stopNameLabel.implicitWidth
                        Layout.fillHeight: true
                        hoverEnabled: true
                        focusPolicy: Qt.TabFocus
                        Accessible.role: Accessible.Button
                        Accessible.name: stopRow.selected
                            ? qsTr("Stop editing the %1 colour")
                              .arg(editor.stopName(stopRow.index))
                            : qsTr("Edit the %1 colour with the picker")
                              .arg(editor.stopName(stopRow.index))
                        onClicked: editor.stopSelected(stopRow.selected ? -1
                                                                        : stopRow.index)
                        Rectangle {
                            id: stopSwatch
                            anchors.left: parent.left
                            anchors.verticalCenter: parent.verticalCenter
                            width: 20
                            height: 20
                            radius: AppTheme.radiusSm
                            border.color: stopPick.hovered || stopPick.visualFocus
                                          ? AppTheme.editorAccent
                                          : AppTheme.editorBorderStrong
                            border.width: stopPick.hovered || stopPick.visualFocus ? 2 : 1
                            color: editor.stopAt(stopRow.index)
                        }
                        Label {
                            id: stopNameLabel
                            anchors.left: stopSwatch.right
                            anchors.leftMargin: AppTheme.spacing6
                            anchors.verticalCenter: parent.verticalCenter
                            text: editor.stopName(stopRow.index)
                            color: AppTheme.editorText
                            font.family: AppTheme.uiFont
                            font.pixelSize: AppTheme.textMeta
                            font.weight: stopRow.selected ? AppTheme.weightStrong
                                                          : AppTheme.weightMedium
                        }
                    }
                    Rectangle {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 64
                        implicitHeight: AppTheme.settingsButtonHeightSm
                        radius: AppTheme.radiusSm
                        color: AppTheme.editorInset
                        border.width: 1
                        border.color: stopField.activeFocus ? AppTheme.editorAccent
                                                            : AppTheme.editorBorder
                        TextInput {
                            id: stopField
                            objectName: "gradientStopField"
                            anchors.fill: parent
                            anchors.leftMargin: AppTheme.spacing8
                            anchors.rightMargin: AppTheme.spacing8
                            verticalAlignment: TextInput.AlignVCenter
                            clip: true
                            color: AppTheme.editorText
                            selectionColor: AppTheme.editorSelection
                            selectedTextColor: AppTheme.editorText
                            font.family: AppTheme.monoFont
                            font.pixelSize: AppTheme.textMeta
                            maximumLength: 7
                            selectByMouse: true
                            Accessible.name: qsTr("Gradient colour %1").arg(stopRow.index + 1)
                            // A Binding, not `text:` plus an assignment on a bad
                            // entry: that assignment destroyed the binding, and
                            // afterwards the field showed whatever was typed and
                            // never the stop again (picker edits, undo, presets).
                            Binding {
                                target: stopField
                                property: "text"
                                value: String(editor.stopAt(stopRow.index)).toUpperCase()
                                when: !stopField.activeFocus
                            }
                            onEditingFinished: {
                                app.customTheme.sealUndoStep()
                                if (!editor.setStop(stopRow.index, text))
                                    text = String(editor.stopAt(stopRow.index)).toUpperCase()
                            }
                        }
                    }
                    ThemeEditorButton {
                        objectName: "gradientStopRemove_" + stopRow.index
                        small: true
                        iconName: "close"
                        text: qsTr("Remove")
                        Accessible.name: qsTr("Remove the %1 colour")
                                         .arg(editor.stopName(stopRow.index))
                        visible: editor.stopCount > editor.minStops
                        onClicked: {
                            var removed = stopRow.index
                            var ed = editor
                            if (ed.removeStopAt(removed))
                                ed.stopSelected(Math.max(0, Math.min(
                                    removed, ed.stopCount - 1)))
                        }
                    }
                }
            }
        }

        Flow {
            Layout.fillWidth: true
            spacing: AppTheme.spacing16
            ThemeEditorButton {
                small: true
                link: true
                objectName: "gradientAddMiddleButton"
                text: qsTr("Add a colour")
                visible: editor.stopCount < editor.maxStops
                onClicked: {
                    var at = editor.addStopAt(stopBar.widestGapMiddle())
                    if (at >= 0)
                        editor.stopSelected(at)
                }
            }
            ThemeEditorButton {
                small: true
                link: true
                objectName: "gradientBaseColourButton"
                visible: editor.selectedStop >= 0
                text: qsTr("Edit solid colour")
                Accessible.name: qsTr("Edit the solid colour underneath the gradient")
                tip: qsTr("The solid colour underneath is what parts that follow this one use")
                onClicked: editor.stopSelected(-1)
            }
            ThemeEditorButton {
                small: true
                link: true
                objectName: "gradientReverseButton"
                text: qsTr("Reverse")
                Accessible.name: qsTr("Reverse the gradient")
                onClicked: editor.reverseStops()
            }
        }

        Label {
            objectName: "gradientReadability"
            visible: editor.failures.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
            color: AppTheme.editorDanger
            text: {
                var labels = []
                for (var i = 0; i < editor.failures.length && i < 3; ++i)
                    labels.push(editor.failures[i].label)
                return qsTr("Hard to read where the gradient is at its worst: %1")
                       .arg(labels.join("; "))
            }
        }
    }

    Rectangle {
        Layout.fillWidth: true
        Layout.topMargin: AppTheme.spacing4
        implicitHeight: 1
        color: AppTheme.editorBorder
    }
}
