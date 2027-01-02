import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// The reactions, edits and removals that follow a message, one quiet line each.
ColumnLayout {
    id: root
    objectName: "hiddenEventLines"

    // Entries shaped like the room activity's.
    property var entries: []
    readonly property int maxLines: 30
    // The newest ones when there are too many.
    readonly property var shown: entries.length > maxLines
        ? entries.slice(entries.length - maxLines) : entries
    spacing: 1

    signal viewSourceRequested(string eventId)
    signal targetRequested(string eventId)
    signal copyRequested(string text)

    // Whether the point is on a line, whose own menu then opens.
    function openMenuAt(x, y) {
        for (var i = 0; i < lines.count; ++i) {
            const line = lines.itemAt(i)
            if (!line || !line.modelData.eventId)
                continue
            const p = line.mapFromItem(root, x, y)
            if (p.x < 0 || p.x > line.width || p.y < 0 || p.y > line.height)
                continue
            menuLoader.active = true
            menuLoader.item.entry = line.modelData
            const target = Overlay.overlay || root.Window.window.contentItem
            const at = root.mapToItem(target, x, y)
            menuLoader.item.popup(target, at.x, at.y)
            return true
        }
        return false
    }

    Label {
        objectName: "hiddenEventLinesMore"
        visible: root.entries.length > root.maxLines
        Layout.fillWidth: true
        text: qsTr("%n earlier hidden event(s)", "", root.entries.length - root.maxLines)
        textFormat: Text.PlainText
        color: AppTheme.textMuted
        font.pixelSize: AppTheme.textMeta
        font.italic: true
        elide: Text.ElideRight
    }

    Repeater {
        id: lines
        model: root.shown

        RowLayout {
            id: line
            objectName: "hiddenEventLine"
            required property var modelData
            readonly property string time: {
                const at = modelData.timestamp
                if (!at || typeof at.getTime !== "function" || isNaN(at.getTime()))
                    return ""
                return Qt.formatTime(at, app.settings.clockTimeFormat)
            }
            Layout.fillWidth: true
            spacing: AppTheme.spacing6
            Accessible.role: Accessible.StaticText
            Accessible.name: time.length > 0
                             ? qsTr("%1, %2").arg(modelData.description).arg(time)
                             : modelData.description

            Icon {
                name: "visibility_off"
                size: AppTheme.textMeta
                color: AppTheme.textMuted
                Accessible.ignored: true
            }
            Label {
                objectName: "hiddenEventLineText"
                Layout.fillWidth: true
                text: line.modelData.description
                // The sentence holds a remote name: markup must never load.
                textFormat: Text.PlainText
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
                font.italic: true
                elide: Text.ElideRight
                Accessible.ignored: true
            }
            Loader {
                active: line.time.length > 0
                visible: active
                sourceComponent: Label {
                    text: line.time
                    textFormat: Text.PlainText
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                    Accessible.ignored: true
                }
            }
        }
    }

    Loader {
        id: menuLoader
        active: false
        visible: false
        sourceComponent: AppMenu {
            id: lineMenu
            objectName: "hiddenEventLineMenu"
            property var entry: ({})
            menuWidth: AppTheme.menuWidthMessage
            contextLabel: qsTr("Hidden event")
            AppMenuItem {
                objectName: "hiddenLineGoToMessage"
                iconName: "arrow_forward"
                text: qsTr("Go to message")
                offered: (lineMenu.entry.targetId || "") !== ""
                onTriggered: root.targetRequested(lineMenu.entry.targetId)
            }
            AppMenuItem {
                objectName: "hiddenLineViewSource"
                iconName: "code"
                text: qsTr("View source")
                onTriggered: root.viewSourceRequested(lineMenu.entry.eventId)
            }
            AppMenuItem {
                objectName: "hiddenLineCopyEventId"
                iconName: "content_copy"
                text: qsTr("Copy event ID")
                onTriggered: root.copyRequested(lineMenu.entry.eventId)
            }
        }
    }
}
