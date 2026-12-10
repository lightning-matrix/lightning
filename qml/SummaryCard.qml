import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A contextual summary over app.summaries. Never a permanent surface: the
// host Loader unloads it when the controller is idle or the result belongs to
// another conversation.
Rectangle {
    id: root
    objectName: "summaryCard"

    property real maximumHeight: 0
    property string viewThreadRootId: ""
    property var pane: null

    readonly property var summaries:
        (typeof app !== "undefined" && app && app.summaries) ? app.summaries : null
    readonly property var result: {
        if (!summaries)
            return ({})
        summaries.revision
        return summaries.result
    }
    readonly property string state: summaries ? summaries.state : "idle"
    readonly property var claims: result.claims || []
    readonly property string scopeText: {
        switch (result.scopeKind) {
        case 0: return qsTr("Selected messages")
        case 1: return qsTr("From here")
        case 2: return qsTr("Unread")
        case 3: return qsTr("Thread")
        }
        return ""
    }
    property bool citationMissing: false

    readonly property real contentHeight:
        cardLayout.implicitHeight + AppTheme.spacing12 * 2
    implicitHeight: maximumHeight > 0
                    ? Math.min(contentHeight, maximumHeight) : contentHeight
    color: AppTheme.stormPanel
    radius: AppTheme.radiusMd
    border.width: 1
    border.color: AppTheme.stormBorder
    clip: true
    activeFocusOnTab: true
    Accessible.name: qsTr("Summary")
    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    onStateChanged: citationMissing = false
    onResultChanged: citationMissing = false

    function activateCitation(claimIndex, citationIndex) {
        if (!summaries)
            return
        var t = summaries.citationTarget(claimIndex, citationIndex)
        if (!t || t.valid !== true) {
            citationMissing = true
            return
        }
        citationMissing = false
        var navigation = root.pane || null
        if (viewThreadRootId !== "") {
            if (navigation && navigation.thread)
                navigation.thread.openThreadAt(t.roomId, t.threadRootId, t.eventId)
            else
                app.thread.openThreadAt(t.roomId, t.threadRootId, t.eventId)
        } else {
            if (navigation && navigation.pagination)
                navigation.pagination.jumpToEvent(t.eventId)
            else
                app.pagination.jumpToEvent(t.eventId)
        }
    }
    function dismiss() {
        if (summaries)
            summaries.dismiss()
    }
    function copySummary() {
        if (!summaries)
            return
        var value = summaries.copyText()
        if (!value || value.length === 0)
            return
        var helper = Qt.createQmlObject(
                    "import QtQuick; TextEdit { visible: false }", root)
        helper.text = value
        helper.selectAll()
        helper.copy()
        helper.destroy()
        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
            app.noteClipboardCopy()
    }
    Keys.onEscapePressed: (event) => {
        event.accepted = true
        root.dismiss()
    }

    ColumnLayout {
        id: cardLayout
        anchors.fill: parent
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing8

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                text: qsTr("Summary · experimental")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
                wrapMode: Text.WordWrap
            }
            Label {
                visible: root.scopeText !== ""
                text: root.scopeText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideRight
            }
            IconButton {
                objectName: "summaryDismissButton"
                iconName: "close"
                iconSize: 18
                Accessible.name: qsTr("Dismiss summary")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                onClicked: root.dismiss()
            }
        }

        Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            text: qsTr("Generated on this device by %1. It may be wrong or incomplete; check the cited messages.")
                  .arg(root.result.modelLabel || "")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.WordWrap
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
        }

        RowLayout {
            Layout.fillWidth: true
            visible: root.state === "running"
            spacing: AppTheme.spacing8
            AppBusyIndicator {
                objectName: "summaryBusy"
                running: parent.visible
                size: 22
            }
            Label {
                Layout.fillWidth: true
                text: qsTr("Summarizing…")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
            }
            AppButton {
                objectName: "summaryCancelButton"
                text: qsTr("Cancel")
                onClicked: if (root.summaries) root.summaries.cancel()
            }
        }

        Label {
            objectName: "summaryCitationMissing"
            Layout.fillWidth: true
            visible: root.citationMissing
            text: qsTr("That message is no longer available.")
            color: AppTheme.warning
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.WordWrap
        }

        ScrollView {
            id: summaryScroll
            objectName: "summaryScroll"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.state !== "running"
            clip: true
            contentWidth: availableWidth
            ScrollBar.vertical.policy: ScrollBar.AsNeeded

            ColumnLayout {
                width: summaryScroll.availableWidth
                spacing: AppTheme.spacing8

                Repeater {
                    objectName: "summaryClaims"
                    model: root.claims
                    delegate: ColumnLayout {
                        id: claimColumn
                        required property var modelData
                        required property int index
                        readonly property int claimIndex: index
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing4

                        TextEdit {
                            objectName: "summaryClaimText_" + claimColumn.claimIndex
                            Layout.fillWidth: true
                            text: claimColumn.modelData.text || ""
                            textFormat: Text.PlainText
                            readOnly: true
                            selectByMouse: true
                            selectByKeyboard: true
                            wrapMode: Text.Wrap
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.textBody
                            horizontalAlignment: Text.AlignLeft
                            Accessible.name: text
                        }
                        Flow {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing4
                            Repeater {
                                objectName: "summaryCitations"
                                model: claimColumn.modelData.citations || []
                                delegate: AppButton {
                                    id: citationChip
                                    required property var modelData
                                    required property int index
                                    objectName: "summaryCitation_"
                                                + claimColumn.claimIndex + "_" + index
                                    size: "sm"
                                    minWidth: 0
                                    text: "[" + modelData.n + "]"
                                    Accessible.name: qsTr("Source %1").arg(modelData.n)
                                    onClicked: root.activateCitation(
                                                   claimColumn.claimIndex, index)
                                }
                            }
                        }
                    }
                }

                Label {
                    objectName: "summaryCoverage"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    textFormat: Text.PlainText
                    text: root.result.coverageText || ""
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightBody
                    lineHeightMode: Text.ProportionalHeight
                }
                Label {
                    objectName: "summaryNotice"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    textFormat: Text.PlainText
                    text: root.result.notice || ""
                    color: AppTheme.warning
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                }
                Label {
                    objectName: "summaryError"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    textFormat: Text.PlainText
                    text: root.result.error || ""
                    color: AppTheme.danger
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                }
            }
        }

        Flow {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state !== "running"
            AppButton {
                objectName: "summaryRegenerateButton"
                text: qsTr("Regenerate")
                visible: root.state === "done" || root.state === "failed"
                         || root.state === "invalidated"
                onClicked: if (root.summaries) root.summaries.regenerate()
            }
            AppButton {
                objectName: "summaryCopyButton"
                text: qsTr("Copy")
                visible: root.claims.length > 0
                onClicked: root.copySummary()
            }
            AppButton {
                objectName: "summaryChangeModelButton"
                text: qsTr("Change model…")
                onClicked: if (root.summaries) root.summaries.openModelSettings()
            }
        }
    }
}
