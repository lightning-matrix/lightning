import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "draftShelfDialog"
    title: qsTr("Draft shelf")
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)

    property var selected: null

    function openShelf() {
        selected = null
        open()
    }

    function openDraft(row) {
        if (!row)
            return
        if (app.composer && app.composer.preserveDraft)
            app.composer.preserveDraft()
        if (row.roomId)
            app.currentRoomId = row.roomId
        if (row.threadRootId && app.thread)
            app.thread.openThread(row.roomId, row.threadRootId)
        else if (app.thread && app.thread.active)
            app.thread.close()
        close()
    }

    function whenLabel(ms) {
        if (!ms || ms <= 0)
            return ""
        return Qt.locale(AppLocale.name).toString(new Date(ms),
                                                  "d MMM " + app.settings.clockTimeFormat)
    }

    readonly property var drafts: app.drafts ? app.drafts.shelf : []
    readonly property var history: {
        // Reading shelf() carries the changed notification into versions().
        var _revision = app.drafts ? app.drafts.shelf : []
        return selected ? app.drafts.versions(selected.draftKey) : []
    }


    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Messages you started, most recently edited first. "
                       + "Replaced text can be restored from its history.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }

        ListView {
            id: shelfList
            objectName: "draftShelfList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: Math.min(48, contentHeight)
            Layout.preferredHeight: Math.min(160, contentHeight)
            clip: true
            model: root.drafts
            focus: true
            Accessible.name: qsTr("Draft shelf")
            Keys.onReturnPressed: {
                if (currentIndex >= 0 && currentIndex < count)
                    root.openDraft(root.drafts[currentIndex])
            }
            delegate: Rectangle {
                required property var modelData
                required property int index
                width: ListView.view ? ListView.view.width : 0
                height: 52
                radius: AppTheme.radiusTile
                color: root.selected
                       && root.selected.draftKey === modelData.draftKey
                       ? AppTheme.selectedBg : "transparent"
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        shelfList.currentIndex = index
                        root.selected = modelData
                    }
                }
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing8
                    spacing: 2
                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: (modelData.preview || "").length > 0
                              ? modelData.preview
                              : qsTr("Reply draft")
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        elide: Text.ElideRight
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        Label {
                            Layout.fillWidth: true
                            text: root.whenLabel(modelData.updatedAt)
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                        }
                        AppButton {
                            objectName: "draftShelfOpen"
                            storm: true
                            kind: "ghost"
                            size: "sm"
                            text: qsTr("Open")
                            Accessible.name: qsTr("Open")
                            onClicked: root.openDraft(modelData)
                        }
                    }
                }
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.drafts.length === 0
            text: qsTr("No drafts are saved for this account.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: !!root.selected
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                text: qsTr("Earlier versions")
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.settingsHintSize
            }
            Label {
                Layout.fillWidth: true
                visible: root.history.length === 0
                text: qsTr("This draft has not replaced any text yet.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
            }
            Repeater {
                model: root.history
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    Layout.fillWidth: true
                    radius: AppTheme.radiusTile
                    color: AppTheme.stormInset
                    implicitHeight: versionLayout.implicitHeight
                                    + AppTheme.spacing8 * 2
                    ColumnLayout {
                        id: versionLayout
                        anchors.fill: parent
                        anchors.margins: AppTheme.spacing8
                        spacing: AppTheme.spacing4
                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: modelData.text
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.textBody
                            wrapMode: Text.Wrap
                            maximumLineCount: 2
                            elide: Text.ElideRight
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            Label {
                                text: root.whenLabel(modelData.updatedAt)
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.settingsHintSize
                            }
                            Item { Layout.fillWidth: true }
                            AppButton {
                                storm: true
                                kind: "secondary"
                                size: "sm"
                                text: qsTr("Restore")
                                Accessible.name: qsTr("Restore this draft version")
                                onClicked: app.composer.restoreDraftVersion(
                                               root.selected.draftKey, index)
                            }
                        }
                    }
                }
            }
            AppButton {
                storm: true
                kind: "danger"
                size: "sm"
                Layout.alignment: Qt.AlignRight
                text: qsTr("Clear history")
                enabled: root.history.length > 0
                Accessible.name: qsTr("Delete this draft's earlier versions")
                onClicked: app.drafts.clearVersions(root.selected.draftKey)
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                storm: true
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
    }
}
