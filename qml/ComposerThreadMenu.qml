import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// The composer's thread picker. Its rows are a fixed pool of declared items,
// since rows inserted into a Menu at runtime overlap when rebuilt on Qt 6.8.
AppMenu {
    id: root
    objectName: "composerThreadTargetMenu"

    property ConversationPane pane: app.focusedPane
    property var threads: pane.thread.threadList
    signal targetChosen(string rootId)

    readonly property Item _overlay: Overlay.overlay
    menuWidth: Math.round(Math.max(200, Math.min(AppTheme.scaled(440),
        _overlay ? _overlay.width - AppTheme.spacing12 * 2 : 440)))
    menuWidthMax: menuWidth
    height: _overlay ? Math.min(implicitHeight,
                                _overlay.height - AppTheme.spacing12 * 2)
                     : implicitHeight
    y: -height
    onAboutToShow: pane.requestComposerThreadList()

    function activityLabel(when) {
        if (!when || isNaN(when.getTime()) || when.getTime() <= 0)
            return ""
        var now = new Date(AppLocale.dayStartMs)
        var days = Math.round((now - new Date(when.getFullYear(), when.getMonth(),
                                              when.getDate())) / 86400000)
        if (days <= 0)
            return Qt.formatTime(when, app.settings.clockTimeFormat)
        if (days === 1) return qsTr("Yesterday")
        if (days < 7) return Qt.locale(AppLocale.name).toString(when, "ddd")
        if (when.getFullYear() === now.getFullYear())
            return Qt.locale(AppLocale.name).toString(when, "d MMM")
        return Qt.locale(AppLocale.name).toString(when, "MMM yyyy")
    }
    function oneLine(value) {
        return String(value || "").slice(0, 320).replace(/\s+/g, " ").trim()
    }

    component ThreadTargetRow: AppMenuItem {
        id: row
        required property int slot
        required property var owner
        readonly property var entry: slot < row.owner.threads.length
                                     ? row.owner.threads[slot] : null
        readonly property string targetRootId: entry ? entry.rootEventId : ""
        readonly property string senderName: entry
            ? row.owner.oneLine(ShownNames.shown(entry.rootSender, entry.rootSenderName)
                                || entry.rootSender) : ""
        readonly property string preview: entry
            ? row.owner.oneLine(entry.rootPreview) || qsTr("Message") : ""
        readonly property string activity: !entry ? ""
            : row.owner.activityLabel(entry.latestTimestamp)
              || row.owner.activityLabel(entry.rootTimestamp)
        readonly property string replies: entry && entry.replyCount >= 0
            ? qsTr("%n reply(s)", "", entry.replyCount) : ""

        objectName: entry ? "composerThreadTargetEntry" : ""
        visible: entry !== null
        topPadding: AppTheme.spacing6
        bottomPadding: AppTheme.spacing6
        implicitHeight: visible
            ? Math.max(AppTheme.menuItemHeight,
                       implicitContentHeight + topPadding + bottomPadding)
            : 0
        height: implicitHeight
        text: entry ? qsTr("Thread: %1").arg(preview) : ""
        radio: true
        radioSelected: entry !== null
                       && row.owner.pane.composer.sendThreadRootId === targetRootId
        Accessible.name: [senderName, preview, replies, activity]
                         .filter(part => part.length > 0).join(", ")
        onTriggered: if (entry) row.owner.targetChosen(targetRootId)

        contentItem: RowLayout {
            spacing: AppTheme.menuIconGap
            StormNode {
                Layout.alignment: Qt.AlignTop
                size: 16
                complete: row.radioSelected
                iconName: row.radioSelected ? "check" : ""
            }
            Avatar {
                Layout.alignment: Qt.AlignTop
                size: AppTheme.scaled(24)
                mxc: row.owner.visible && row.entry
                     ? row.entry.rootSenderAvatarMxc || "" : ""
                name: row.senderName
                colorKey: row.entry ? row.entry.rootSender || "" : ""
            }
            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: 1
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing6
                    Label {
                        objectName: "composerThreadRowSender"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: row.senderName
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightStrong
                        color: row._ink
                    }
                    Label {
                        objectName: "composerThreadRowTime"
                        text: row.activity
                        textFormat: Text.PlainText
                        font.pixelSize: AppTheme.textMeta
                        color: row._active ? row._ink : AppTheme.stormTextMuted
                    }
                }
                Label {
                    objectName: "composerThreadRowPreview"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: row.preview
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    elide: Text.ElideRight
                    maximumLineCount: 2
                    font.pixelSize: AppTheme.textBody
                    color: row._ink
                }
                Label {
                    objectName: "composerThreadRowReplies"
                    visible: text.length > 0
                    text: row.replies
                    textFormat: Text.PlainText
                    font.pixelSize: AppTheme.textMeta
                    color: row._active ? row._ink : AppTheme.stormTextMuted
                }
            }
        }
    }

    AppMenuItem {
        objectName: "composerThreadTargetRoom"
        text: qsTr("Room")
        radio: true
        radioSelected: root.pane.composer.sendThreadRootId === ""
        onTriggered: root.targetChosen("")
    }
    ThreadTargetRow { slot: 0; owner: root }
    ThreadTargetRow { slot: 1; owner: root }
    ThreadTargetRow { slot: 2; owner: root }
    ThreadTargetRow { slot: 3; owner: root }
    ThreadTargetRow { slot: 4; owner: root }
    ThreadTargetRow { slot: 5; owner: root }
    ThreadTargetRow { slot: 6; owner: root }
    ThreadTargetRow { slot: 7; owner: root }
    ThreadTargetRow { slot: 8; owner: root }
    ThreadTargetRow { slot: 9; owner: root }
    AppMenuItem {
        visible: root.pane.thread.listLoading || root.pane.thread.listFailed
                 || root.pane.thread.threadList.length === 0
        enabled: false
        text: root.pane.thread.listLoading ? qsTr("Loading threads…")
              : root.pane.thread.listFailed ? qsTr("Could not load threads.")
              : qsTr("No recent threads")
    }
}
