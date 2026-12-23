import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// One choice of a few, drawn as a list. Same model, `current`, activated()
// and per-option object names as SegmentedControl. The group is one Tab stop;
// the arrow keys move and select.
ColumnLayout {
    id: root

    property var model: []
    property var current
    signal activated(var value)

    readonly property bool hasSelection: {
        for (var i = 0; i < optionCount; ++i) {
            if (_valueOf(root.model[i]) === root.current)
                return true
        }
        return false
    }
    readonly property int optionCount: root.model ? root.model.length : 0

    function _valueOf(entry) {
        return typeof entry === "string" ? entry : entry.value
    }
    function _step(from, delta) {
        for (var i = 1; i < optionCount; ++i) {
            var next = options.itemAt((from + delta * i + optionCount * i) % optionCount)
            if (next && next.enabled) {
                next.forceActiveFocus(Qt.TabFocusReason)
                root.activated(next.value)
                return
            }
        }
    }

    Layout.fillWidth: true
    Layout.bottomMargin: AppTheme.settingsHeadingGap
    spacing: 0

    Repeater {
        id: options
        model: root.model
        delegate: AbstractButton {
            id: option

            required property var modelData
            required property int index
            readonly property var value: root._valueOf(modelData)
            readonly property bool selected: root.current === value
            readonly property string label:
                typeof modelData === "string" ? modelData : (modelData.label || "")
            readonly property string tip:
                typeof modelData === "string" ? "" : (modelData.tip || "")
            readonly property bool tipShown: tip.length > 0 && tip.length <= 100
            readonly property real circle: AppTheme.scaled(18)
            readonly property bool hot: enabled && (hovered || down)

            objectName: root.objectName.length > 0
                        ? root.objectName + "_" + String(value) : ""
            enabled: typeof modelData === "string"
                     || modelData.enabled === undefined
                     || modelData.enabled === true
            Layout.fillWidth: true
            Layout.maximumWidth: Math.ceil(implicitWidth) + 1
            implicitHeight: Math.max(AppTheme.settingsControlMinHeight,
                                     implicitContentHeight)
            leftPadding: mirrored ? 0 : circle + AppTheme.spacing12
            rightPadding: mirrored ? circle + AppTheme.spacing12 : 0
            hoverEnabled: true
            focusPolicy: selected || (!root.hasSelection && index === 0)
                         ? Qt.StrongFocus : Qt.ClickFocus
            opacity: enabled && root.enabled ? 1.0 : 0.6
            Accessible.role: Accessible.RadioButton
            Accessible.name: label
            Accessible.description: tip
            Accessible.checkable: true
            Accessible.checked: selected
            Accessible.focusable: true
            ToolTip.text: tipShown ? "" : tip
            ToolTip.visible: enabled && hovered && ToolTip.text.length > 0
            ToolTip.delay: 400
            onClicked: root.activated(value)
            Keys.onPressed: (event) => {
                if ((event.modifiers & ~Qt.KeypadModifier) !== Qt.NoModifier)
                    return
                switch (event.key) {
                case Qt.Key_Return:
                case Qt.Key_Enter:
                    if (!event.isAutoRepeat)
                        option.click()
                    break
                case Qt.Key_Up:
                    root._step(index, -1)
                    break
                case Qt.Key_Down:
                    root._step(index, 1)
                    break
                case Qt.Key_Left:
                    root._step(index, option.mirrored ? 1 : -1)
                    break
                case Qt.Key_Right:
                    root._step(index, option.mirrored ? -1 : 1)
                    break
                default:
                    return
                }
                event.accepted = true
            }

            HoverHandler { cursorShape: Qt.PointingHandCursor }

            background: Item {
                Rectangle {
                    objectName: "radioCircle"
                    x: option.mirrored ? parent.width - width : 0
                    // Beside the first line of the label.
                    y: (AppTheme.settingsControlMinHeight - height) / 2
                    width: option.circle
                    height: width
                    radius: width / 2
                    color: !option.selected ? "transparent"
                         : option.hot ? AppTheme.accentHover : AppTheme.bolt
                    border.width: 1
                    border.color: option.selected || option.hot
                                  ? AppTheme.switchOnEdge
                                  : AppTheme.settingsControlEdge

                    Rectangle {
                        objectName: "radioDot"
                        anchors.centerIn: parent
                        width: 2 * Math.round(parent.width * 0.2)
                        height: width
                        radius: width / 2
                        visible: option.selected
                        color: AppTheme.switchOnInk
                    }
                    SettingsFocusRing {
                        visible: option.visualFocus
                        cornerRadius: parent.radius
                    }
                }
            }
            contentItem: Column {
                topPadding: (AppTheme.settingsControlMinHeight - optionLabel.lineHeightPx) / 2
                bottomPadding: option.tipShown ? AppTheme.spacing4 : topPadding
                spacing: AppTheme.spacing2
                Label {
                    id: optionLabel
                    readonly property real lineHeightPx:
                        lineCount > 0 ? contentHeight / lineCount : contentHeight
                    width: Math.min(implicitWidth, option.availableWidth)
                    text: option.label
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.settingsOptionSize
                    font.weight: AppTheme.weightMedium
                }
                SettingsHint {
                    width: Math.min(implicitWidth, option.availableWidth)
                    visible: option.tipShown
                    text: option.tipShown ? option.tip : ""
                }
            }
        }
    }
}
