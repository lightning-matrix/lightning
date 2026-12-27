import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    required property string title
    required property string description
    required property string sectionKey
    property var selectedValues: []
    property bool expanded: false
    property string needle: ""
    property var members: null

    signal toggleExpanded()
    signal needleChangedByUser(string value)
    signal userToggled(string userId)

    spacing: AppTheme.spacing4
    Layout.leftMargin: AppTheme.spacing12
    Layout.rightMargin: AppTheme.spacing12

    SettingsLabel { text: root.title }
    SettingsHint { text: root.description }
    AppButton {
        Layout.fillWidth: true
        text: root.selectedValues.length > 0
              ? qsTr("%1 selected").arg(root.selectedValues.length)
              : qsTr("Select room members")
        onClicked: root.toggleExpanded()
    }
    AppTextField {
        visible: root.expanded
        Layout.fillWidth: true
        storm: true
        searchIcon: true
        clearButton: true
        placeholderText: qsTr("Search room members…")
        text: root.needle
        onTextEdited: root.needleChangedByUser(text)
    }
    SettingsHint {
        Layout.fillWidth: true
        visible: root.expanded && !!root.members
                 && (app.roomInfo.rosterPartial || root.members.searching)
        text: app.roomInfo.rosterLoading || (root.members && root.members.searching)
              ? qsTr("Loading members…")
              : qsTr("Showing %1 of %2 members.").arg(app.roomInfo.rosterShown)
                                                     .arg(app.roomInfo.rosterTotal)
    }
    ListView {
        id: memberList
        visible: root.expanded
        Layout.fillWidth: true
        // Height from the model, never contentHeight: contentHeight depends on
        // how many delegates the view creates, which depends on its height, so
        // it settles early and clips the last row.
        readonly property int rowHeight: Math.max(42, AppTheme.scaled(42))
        readonly property int visibleRows: Math.min(count, 4)
        Layout.preferredHeight: visible
            ? visibleRows * rowHeight + Math.max(0, visibleRows - 1) * spacing
            : 0
        clip: true
        spacing: 2
        model: root.members
        ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
        delegate: ItemDelegate {
            id: memberRow
            required property var entry
            width: memberList.width
            height: memberList.rowHeight
            topPadding: 0
            bottomPadding: 0
            hoverEnabled: true
            readonly property string shownName: ShownNames.shown(
                entry.userId || "", entry.displayName || "")
            onClicked: root.userToggled(entry.userId || "")
            Accessible.name: shownName.length > 0
                             ? qsTr("%1, %2").arg(shownName)
                                                .arg(entry.userId)
                             : entry.userId
            background: Rectangle {
                radius: AppTheme.radiusSm
                color: memberRow.hovered ? AppTheme.hover : "transparent"
            }
            contentItem: RowLayout {
                spacing: AppTheme.spacing8
                Avatar {
                    size: 28
                    mxc: memberRow.entry.avatarUrl || ""
                    name: memberRow.shownName
                          || memberRow.entry.userId
                    colorKey: memberRow.entry.userId || ""
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 0
                    Label {
                        Layout.fillWidth: true
                        text: memberRow.shownName
                              || memberRow.entry.userId
                        textFormat: Text.PlainText
                        color: AppTheme.userColor(
                                   memberRow.entry.userId || "")
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightStrong
                        elide: Label.ElideRight
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: memberRow.shownName.length > 0
                        Layout.fillWidth: true
                        text: memberRow.entry.userId
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        elide: Label.ElideMiddle
                    }
                }
                SettingsCheckBox {
                    topPadding: 0
                    bottomPadding: 0
                    implicitHeight: 28
                    checked: root.selectedValues.indexOf(
                                 memberRow.entry.userId) >= 0
                    Accessible.name: qsTr("Select %1")
                        .arg(memberRow.shownName
                             || memberRow.entry.userId)
                    onClicked: root.userToggled(memberRow.entry.userId)
                }
            }
        }
    }
}
