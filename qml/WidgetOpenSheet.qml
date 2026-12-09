import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "widgetOpenSheet"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
    x: parent ? (parent.width - width) / 2 : 0
    y: actionBottom >= 0
       ? Math.min(actionBottom, parent ? parent.height - AppTheme.spacing24
                                       : actionBottom) - height
       : (parent ? (parent.height - height) / 2 : 0)
    padding: AppTheme.spacing16

    property var prepared: ({})
    property string ticket: ""
    property string notice: ""
    property bool reviewing: false
    property real actionBottom: -1
    property Item returnFocusItem: null
    onClosed: {
        app.widgets.cancelOpen()
        Qt.callLater(function() {
            if (root.returnFocusItem && root.returnFocusItem.visible)
                root.returnFocusItem.forceActiveFocus(Qt.PopupFocusReason)
        })
    }
    readonly property bool canConfirm:
        !root.reviewing && root.ticket.length > 0
    readonly property string widgetName:
        prepared && prepared.name ? prepared.name : ""
    readonly property string widgetCreator:
        prepared && prepared.creator ? prepared.creator : ""
    readonly property string origin:
        prepared && prepared.origin ? prepared.origin : ""
    readonly property bool openable:
        prepared && prepared.openable === true
    readonly property var discloses:
        prepared && prepared.discloses ? prepared.discloses : []
    readonly property string adaptedNotice:
        prepared && prepared.adaptedNotice ? prepared.adaptedNotice : ""
    readonly property string refusal:
        prepared && prepared.refusal ? prepared.refusal : ""
    readonly property string refusalText:
        root.refusal.length > 0 ? app.widgets.refusalText(root.refusal) : ""

    function review(snapshot) {
        prepared = snapshot || ({})
        ticket = prepared.ticket !== undefined ? String(prepared.ticket) : ""
    }

    function openFor(index) {
        actionBottom = -1
        notice = ""
        reviewing = false
        review(app.widgets.prepareOpen(index))
        open()
    }

    function submitOpen() {
        if (!root.canConfirm)
            return
        // Content changes must not move either action under the old pointer.
        if (root.actionBottom < 0)
            root.actionBottom = root.y + root.height
        var outcome = app.widgets.confirmOpen(root.ticket)
        if (outcome === "opened") {
            root.close()
            return
        }
        root.notice = app.widgets.openOutcomeText(outcome)
        if (outcome === "changed") {
            var preview = app.widgets.previewOpen()
            if (!preview || Object.keys(preview).length === 0) {
                root.ticket = ""
                root.notice = app.widgets.openOutcomeText("stale")
                root.close()
                return
            }
            root.review(preview)
            root.reviewing = preview.openable === true
            return
        }
        root.ticket = ""
    }

    function reviewChanged() {
        var next = app.widgets.reprepareOpen()
        if (!next || Object.keys(next).length === 0) {
            root.ticket = ""
            root.notice = app.widgets.openOutcomeText("stale")
            root.close()
            return
        }
        root.review(next)
        root.reviewing = false
        if (root.ticket.length > 0)
            root.notice = ""
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        Label {
            text: qsTr("Open this widget?")
            color: AppTheme.stormText
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightStrong
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            // Remote text: Label's AutoText would render tags, and an <img>
            // would beacon as soon as the sheet opened.
            textFormat: Text.PlainText
            text: qsTr("Lightning opens widgets in your browser rather than "
                       + "inside the app, so the page cannot reach your "
                       + "account, your keys, or your messages.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: addressCol.implicitHeight + AppTheme.spacing12 * 2
            radius: AppTheme.radiusMd
            color: AppTheme.stormInset
            border.width: 1
            border.color: AppTheme.stormBorderStrong
            ColumnLayout {
                id: addressCol
                anchors.fill: parent
                anchors.margins: AppTheme.spacing12
                spacing: AppTheme.spacing4
                Label {
                    objectName: "widgetSheetName"
                    text: root.widgetName
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightStrong
                    elide: Label.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    objectName: "widgetSheetUrl"
                    Layout.fillWidth: true
                    wrapMode: Text.WrapAnywhere
                    textFormat: Text.PlainText
                    text: root.origin
                    color: AppTheme.stormTextSecondary
                    font.family: AppTheme.monoFont
                    font.pixelSize: AppTheme.textMeta
                }
                Label {
                    objectName: "widgetSheetCreator"
                    Layout.fillWidth: true
                    visible: root.widgetCreator.length > 0
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    text: qsTr("Added by %1").arg(root.widgetCreator)
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                }
            }
        }

        Label {
            text: qsTr("The site will receive:")
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textMeta
            font.weight: AppTheme.weightStrong
        }
        Repeater {
            model: root.discloses
            Label {
                objectName: "widgetSheetDisclosure"
                required property var modelData
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing8
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: "•  " + app.widgets.disclosureText(modelData)
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textMeta
            }
        }

        Label {
            objectName: "widgetSheetAdapted"
            Layout.fillWidth: true
            visible: root.adaptedNotice.length > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.adaptedNotice
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textMeta
        }

        Label {
            objectName: "widgetSheetRefusal"
            Layout.fillWidth: true
            visible: root.refusalText.length > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.refusalText
            color: AppTheme.danger
            font.pixelSize: AppTheme.textMeta
        }

        Label {
            objectName: "widgetSheetNotice"
            Layout.fillWidth: true
            visible: root.notice.length > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.notice
            color: AppTheme.danger
            font.pixelSize: AppTheme.textMeta
            Accessible.name: root.notice
        }

        // The review row keeps its space while hidden, so the confirm
        // control cannot move under a repeated click when it disappears.
        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: reviewButton.implicitHeight
            Item { Layout.fillWidth: true }
            AppButton {
                id: reviewButton
                objectName: "widgetSheetReview"
                text: qsTr("Review again")
                kind: "primary"
                visible: root.reviewing
                onClicked: root.reviewChanged()
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "widgetSheetCancel"
                text: qsTr("Cancel")
                kind: "ghost"
                onClicked: {
                    app.widgets.cancelOpen()
                    root.close()
                }
            }
            // The confirm slot stays while hidden, so Cancel cannot slide
            // under a repeated click at the confirm position.
            Item {
                Layout.preferredWidth: openButton.implicitWidth
                Layout.preferredHeight: openButton.implicitHeight
                AppButton {
                    id: openButton
                    anchors.fill: parent
                    objectName: "widgetSheetOpen"
                    text: qsTr("Open in browser")
                    kind: "primary"
                    visible: root.openable && root.canConfirm
                    enabled: root.canConfirm
                    onClicked: root.submitOpen()
                }
            }
        }
    }
}
