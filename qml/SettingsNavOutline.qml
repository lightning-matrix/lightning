import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Item {
    id: outline

    property var entries: []
    property int activeIndex: -1
    property bool shown: false
    // Under the label of the row above: its padding, icon and gap.
    readonly property int textInset: AppTheme.spacing10 + 18 + AppTheme.spacing10
    readonly property int dotCentre: AppTheme.spacing10 + 9

    function focusEntry(index) {
        var entry = outlineRepeater.itemAt(index)
        if (entry)
            entry.forceActiveFocus(Qt.ShortcutFocusReason)
    }

    function entryItems() {
        var items = []
        for (var i = 0; i < outlineRepeater.count; ++i)
            items.push(outlineRepeater.itemAt(i))
        return items
    }

    signal entryActivated(int index)
    signal entryFocused(Item entry)
    signal parentRequested()

    objectName: "settingsNavOutline"
    visible: shown && entries.length > 0
    Layout.fillWidth: true
    implicitHeight: visible ? column.implicitHeight + AppTheme.spacing4 : 0

    Accessible.role: Accessible.List
    Accessible.name: qsTr("On this page")

    Column {
        id: column
        width: parent.width
        spacing: 0

        Label {
            id: heading
            width: parent.width
            leftPadding: outline.textInset
            topPadding: AppTheme.spacing2
            bottomPadding: AppTheme.spacing2
            text: qsTr("On this page")
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.family: AppTheme.menuSectionFont
            font.pixelSize: AppTheme.menuSectionSize
            font.weight: AppTheme.menuSectionWeight
            font.letterSpacing: AppTheme.menuSectionTracking
            elide: Label.ElideRight
        }

        Repeater {
            id: outlineRepeater
            model: outline.entries
            delegate: AbstractButton {
                id: entryRow
                required property var modelData
                required property int index
                readonly property bool current: outline.activeIndex === index
                objectName: "settingsNavOutlineEntry_" + index
                width: column.width
                implicitHeight: Math.max(AppTheme.scaled(26), entryLabel.implicitHeight + AppTheme.spacing4)
                hoverEnabled: true
                // Reached with the arrow keys: the sidebar is one Tab stop.
                focusPolicy: Qt.NoFocus
                // Paddings are physical, so under RTL they swap.
                readonly property real startInset: outline.textInset
                leftPadding: entryRow.mirrored ? AppTheme.spacing8 : entryRow.startInset
                rightPadding: entryRow.mirrored ? entryRow.startInset : AppTheme.spacing8
                Accessible.role: Accessible.Button
                Accessible.name: modelData.label
                Accessible.selected: entryRow.current
                onClicked: outline.entryActivated(entryRow.index)
                Keys.onPressed: (event) => {
                    if (event.modifiers !== Qt.NoModifier)
                        return
                    if (event.key === (entryRow.mirrored ? Qt.Key_Right : Qt.Key_Left)) {
                        outline.parentRequested()
                        event.accepted = true
                    } else if (event.key === Qt.Key_Return
                               || event.key === Qt.Key_Enter) {
                        entryRow.click()
                        event.accepted = true
                    }
                }
                onActiveFocusChanged: if (activeFocus) outline.entryFocused(entryRow)

                background: Rectangle {
                    radius: height / 2
                    color: entryRow.hovered ? Qt.alpha(AppTheme.settingsNavSelected, 0.55)
                                            : "transparent"
                    border.width: entryRow.visualFocus ? AppTheme.focusRingWidth : 0
                    border.color: AppTheme.switchOnEdge
                }
                // In the icon column of the row above, level with the text.
                Rectangle {
                    objectName: "settingsNavOutlineDot"
                    width: AppTheme.scaled(5)
                    height: width
                    radius: width / 2
                    x: (entryRow.mirrored ? entryRow.width - outline.dotCentre
                                          : outline.dotCentre) - width / 2
                    anchors.verticalCenter: parent.verticalCenter
                    color: entryRow.current ? AppTheme.settingsNavSelectedMark
                                            : AppTheme.stormTextMuted
                }
                contentItem: ControlLabel {
                    id: entryLabel
                    text: entryRow.modelData.label
                    textFormat: Text.PlainText
                    verticalAlignment: Text.AlignVCenter
                    wrapMode: Text.WordWrap
                    color: entryRow.current ? AppTheme.stormText
                                            : AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.settingsNavSubsectionSize
                    font.weight: entryRow.current ? AppTheme.weightStrong
                                                  : AppTheme.weightMedium
                }
            }
        }
    }
}
