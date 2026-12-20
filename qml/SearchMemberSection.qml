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
    property var members: []

    signal toggleExpanded()
    signal needleChangedByUser(string value)
    signal userToggled(string userId)

    spacing: AppTheme.spacing6
    Layout.leftMargin: AppTheme.spacing12
    Layout.rightMargin: AppTheme.spacing12

    Label {
        text: root.title
        color: AppTheme.textPrimary
        font.weight: AppTheme.weightBold
    }
    Label {
        Layout.fillWidth: true
        text: root.description
        color: AppTheme.textMuted
        font.pixelSize: AppTheme.textMeta
        wrapMode: Text.Wrap
    }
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
        searchIcon: true
        clearButton: true
        placeholderText: qsTr("Search room members…")
        text: root.needle
        onTextEdited: root.needleChangedByUser(text)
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
            required property var modelData
            width: memberList.width
            height: memberList.rowHeight
            topPadding: 0
            bottomPadding: 0
            hoverEnabled: true
            onClicked: root.userToggled(modelData.userId || "")
            Accessible.name: modelData.displayName
                             ? qsTr("%1, %2").arg(modelData.displayName)
                                                .arg(modelData.userId)
                             : modelData.userId
            background: Rectangle {
                radius: AppTheme.radiusSm
                color: memberRow.hovered ? AppTheme.hover : "transparent"
            }
            contentItem: RowLayout {
                spacing: AppTheme.spacing8
                Avatar {
                    size: 28
                    mxc: memberRow.modelData.avatarUrl || ""
                    name: memberRow.modelData.displayName
                          || memberRow.modelData.userId
                    colorKey: memberRow.modelData.userId || ""
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 0
                    Label {
                        Layout.fillWidth: true
                        text: memberRow.modelData.displayName
                              || memberRow.modelData.userId
                        textFormat: Text.PlainText
                        color: AppTheme.userColor(
                                   memberRow.modelData.userId || "")
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightStrong
                        elide: Label.ElideRight
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: memberRow.modelData.displayName
                                 && memberRow.modelData.displayName.length > 0
                        Layout.fillWidth: true
                        text: memberRow.modelData.userId
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        elide: Label.ElideMiddle
                    }
                }
                CheckBox {
                    topPadding: 0
                    bottomPadding: 0
                    palette.windowText: AppTheme.textPrimary
                    checked: root.selectedValues.indexOf(
                                 memberRow.modelData.userId) >= 0
                    Accessible.name: qsTr("Select %1")
                        .arg(memberRow.modelData.displayName
                             || memberRow.modelData.userId)
                    onClicked: root.userToggled(memberRow.modelData.userId)
                }
            }
        }
    }
}
