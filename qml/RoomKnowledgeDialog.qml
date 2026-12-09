import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "roomKnowledgeDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(680, parent ? parent.width - AppTheme.spacing24 * 2 : 680)
    height: Math.min(620, parent ? parent.height - AppTheme.spacing24 * 2 : 620)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property string roomId: ""
    property string mode: "decisions"
    property string editingDecisionId: ""
    property string expandedDecisionId: ""
    property string selectedPageId: ""
    property string editingEntryId: ""
    property string expandedEntryId: ""
    readonly property var knowledge: app.roomKnowledge
    readonly property int revisionTick: knowledge ? knowledge.revision : 0
    readonly property var decisions: {
        root.revisionTick
        return root.roomId.length > 0 && root.knowledge
            ? root.knowledge.decisionsFor(root.roomId) : []
    }
    readonly property var pages: {
        root.revisionTick
        return root.roomId.length > 0 && root.knowledge
            ? root.knowledge.pagesFor(root.roomId) : []
    }
    readonly property var selectedPage: {
        root.revisionTick
        return root.selectedPageId.length > 0 && root.knowledge
            ? root.knowledge.page(root.selectedPageId) : ({})
    }

    function openForRoom(id) {
        roomId = id
        mode = "decisions"
        resetDecisionForm()
        resetPageForm()
        open()
    }
    function resetDecisionForm() {
        editingDecisionId = ""
        decisionSource.text = ""
        decisionTitle.text = ""
        decisionOwner.text = ""
        decisionDate.text = today()
        decisionSupersedes.text = ""
    }
    function resetPageForm() {
        selectedPageId = ""
        editingEntryId = ""
        pageTitle.text = ""
        pageVisibility.current = "local"
        entrySource.text = ""
        entryNote.text = ""
    }
    function today() {
        var d = new Date()
        var m = String(d.getMonth() + 1)
        var day = String(d.getDate())
        return d.getFullYear() + "-" + (m.length < 2 ? "0" + m : m)
                + "-" + (day.length < 2 ? "0" + day : day)
    }
    function dateMs(text) {
        var m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(text.trim())
        if (!m)
            return 0
        var value = new Date(Number(m[1]), Number(m[2]) - 1, Number(m[3]))
        return isNaN(value.getTime()) ? 0 : value.getTime()
    }
    function editDecision(d) {
        editingDecisionId = d.id
        decisionSource.text = d.sourceEventId
        decisionTitle.text = d.title
        decisionOwner.text = d.owner
        decisionDate.text = d.decidedDate
        decisionSupersedes.text = d.supersedesEventId || ""
    }
    function saveDecision(publish) {
        var decided = root.dateMs(decisionDate.text)
        if (root.editingDecisionId.length > 0) {
            root.knowledge.reviseDecision(root.editingDecisionId,
                                          decisionTitle.text,
                                          decisionOwner.text, decided,
                                          decisionSupersedes.text.trim())
            root.resetDecisionForm()
            return
        }
        var id = root.knowledge.captureDecision(root.roomId,
                                                decisionSource.text.trim(),
                                                decisionTitle.text,
                                                decisionOwner.text, decided,
                                                decisionSupersedes.text.trim())
        if (id.length === 0)
            return
        if (publish)
            root.knowledge.publishDecision(id)
        root.resetDecisionForm()
    }
    function removeDecision(id) {
        root.knowledge.removeDecision(id)
        if (root.editingDecisionId === id)
            root.resetDecisionForm()
    }
    function createPage() {
        var id = root.knowledge.createPage(root.roomId, pageTitle.text,
                                           pageVisibility.current)
        if (id.length === 0)
            return
        root.selectedPageId = id
        pageTitle.text = ""
    }
    function addEntry() {
        if (root.selectedPageId.length === 0)
            return
        root.knowledge.addPageEntry(root.selectedPageId,
                                    entrySource.text.trim(), entryNote.text)
        entrySource.text = ""
        entryNote.text = ""
    }
    function copyPageText() {
        var text = root.knowledge.pageText(root.selectedPageId)
        if (text.length === 0)
            return
        var helper = Qt.createQmlObject(
                    "import QtQuick; TextEdit { visible: false }", root)
        helper.text = text
        helper.selectAll()
        helper.copy()
        helper.destroy()
    }
    function historyText(id) {
        var rows = root.knowledge.decisionRevisions(id)
        var out = []
        for (var i = 0; i < rows.length; ++i) {
            var row = rows[i]
            out.push(Qt.formatDateTime(new Date(row.atMs), "d MMM yyyy HH:mm")
                     + " — " + row.title + " · " + row.owner)
        }
        return out.join("\n")
    }
    function entryHistoryText(pageId, entryId) {
        var rows = root.knowledge.pageEntryRevisions(pageId, entryId)
        var out = []
        for (var i = 0; i < rows.length; ++i)
            out.push(Qt.formatDateTime(new Date(rows[i].atMs),
                                       "d MMM yyyy HH:mm") + " — "
                     + rows[i].note)
        return out.join("\n")
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing8

        RowLayout {
            Layout.fillWidth: true
            Label {
                Layout.fillWidth: true
                text: qsTr("Room knowledge")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            AppButton {
                objectName: "roomKnowledgeClose"
                storm: true
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
        Label {
            Layout.fillWidth: true
            text: qsTr("Stored only on this device. Nothing is sent to the room unless you publish it.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.WordWrap
        }
        Label {
            Layout.fillWidth: true
            visible: text.length > 0
            text: root.knowledge ? root.knowledge.error : ""
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.textMeta
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
        }
        SegmentedControl {
            objectName: "roomKnowledgeMode"
            storm: true
            dense: true
            fitWidth: true
            Layout.fillWidth: true
            model: [
                { label: qsTr("Decisions"), value: "decisions" },
                { label: qsTr("Knowledge pages"), value: "pages" },
            ]
            current: root.mode
            onActivated: (value) => root.mode = value
        }

        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            ScrollBar.vertical.policy: ScrollBar.AsNeeded

            ColumnLayout {
                width: root.width - AppTheme.spacing16 * 2 - 12
                spacing: AppTheme.spacing8

                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.mode === "decisions"
                    spacing: AppTheme.spacing4
                    AppTextField {
                        id: decisionSource
                        objectName: "decisionSource"
                        storm: true
                        Layout.fillWidth: true
                        placeholderText: qsTr("Source event id or matrix.to link")
                        Accessible.name: qsTr("Decision source event")
                    }
                    AppTextField {
                        id: decisionTitle
                        objectName: "decisionTitle"
                        storm: true
                        Layout.fillWidth: true
                        placeholderText: qsTr("What was decided")
                        maximumLength: 200
                        Accessible.name: qsTr("Decision title")
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        AppTextField {
                            id: decisionOwner
                            objectName: "decisionOwner"
                            storm: true
                            Layout.fillWidth: true
                            placeholderText: qsTr("Owner")
                            maximumLength: 100
                            Accessible.name: qsTr("Decision owner")
                        }
                        AppTextField {
                            id: decisionDate
                            objectName: "decisionDate"
                            storm: true
                            Layout.preferredWidth: 130
                            placeholderText: qsTr("yyyy-mm-dd")
                            Accessible.name: qsTr("Decision date")
                        }
                    }
                    AppTextField {
                        id: decisionSupersedes
                        objectName: "decisionSupersedes"
                        storm: true
                        Layout.fillWidth: true
                        placeholderText: qsTr("Superseded event id (optional)")
                        Accessible.name: qsTr("Superseded decision source")
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        AppButton {
                            objectName: "decisionSavePrivate"
                            storm: true
                            text: root.editingDecisionId.length > 0
                                  ? qsTr("Save changes") : qsTr("Save privately")
                            onClicked: root.saveDecision(false)
                        }
                        AppButton {
                            objectName: "decisionSavePublish"
                            storm: true
                            enabled: root.editingDecisionId.length === 0
                            text: qsTr("Save and publish as a message")
                            onClicked: root.saveDecision(true)
                        }
                        Item { Layout.fillWidth: true }
                        AppButton {
                            objectName: "decisionCancelEdit"
                            storm: true
                            visible: root.editingDecisionId.length > 0
                            text: qsTr("Cancel")
                            onClicked: root.resetDecisionForm()
                        }
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: root.decisions.length === 0
                        text: qsTr("No decisions are recorded for this room yet.")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                        wrapMode: Text.WordWrap
                    }
                    Repeater {
                        model: root.decisions
                        delegate: Rectangle {
                            required property var modelData
                            required property int index
                            Layout.fillWidth: true
                            implicitHeight: rowContent.implicitHeight
                                            + AppTheme.spacing8
                            radius: AppTheme.radiusSm
                            color: AppTheme.stormCanvas
                            border.width: 1
                            border.color: AppTheme.stormBorder
                            ColumnLayout {
                                id: rowContent
                                anchors.fill: parent
                                anchors.margins: AppTheme.spacing8
                                spacing: 2
                                Label {
                                    Layout.fillWidth: true
                                    text: modelData.title
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormText
                                    font.weight: AppTheme.weightStrong
                                    wrapMode: Text.WordWrap
                                }
                                Label {
                                    Layout.fillWidth: true
                                    text: qsTr("Owner: %1 · Decided: %2 · %3 revision(s)")
                                        .arg(modelData.owner)
                                        .arg(modelData.decidedDate)
                                        .arg(modelData.revisionCount)
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                    wrapMode: Text.WordWrap
                                }
                                Label {
                                    Layout.fillWidth: true
                                    text: modelData.published
                                          ? qsTr("Published as a plain message.")
                                          : qsTr("Private")
                                    color: modelData.published
                                           ? AppTheme.accent : AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    AppButton {
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Open source")
                                        onClicked: app.openMatrixLink(
                                                       modelData.sourceUrl)
                                    }
                                    AppButton {
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Edit")
                                        onClicked: root.editDecision(modelData)
                                    }
                                    AppButton {
                                        storm: true
                                        size: "sm"
                                        visible: !modelData.published
                                        text: qsTr("Publish")
                                        onClicked: root.knowledge.publishDecision(
                                                       modelData.id)
                                    }
                                    AppButton {
                                        storm: true
                                        size: "sm"
                                        text: root.expandedDecisionId === modelData.id
                                              ? qsTr("Hide history")
                                              : qsTr("History")
                                        onClicked: root.expandedDecisionId =
                                            root.expandedDecisionId === modelData.id
                                            ? "" : modelData.id
                                    }
                                    AppButton {
                                        storm: true
                                        size: "sm"
                                        kind: "danger"
                                        text: qsTr("Delete")
                                        onClicked: root.removeDecision(modelData.id)
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    visible: root.expandedDecisionId === modelData.id
                                    text: root.historyText(modelData.id)
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                    wrapMode: Text.WordWrap
                                }
                            }
                        }
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.mode === "pages"
                    spacing: AppTheme.spacing4
                    RowLayout {
                        Layout.fillWidth: true
                        AppTextField {
                            id: pageTitle
                            objectName: "knowledgePageTitle"
                            storm: true
                            Layout.fillWidth: true
                            placeholderText: qsTr("Page title")
                            maximumLength: 200
                            Accessible.name: qsTr("Knowledge page title")
                        }
                        SegmentedControl {
                            id: pageVisibility
                            objectName: "knowledgePageVisibility"
                            storm: true
                            dense: true
                            model: [
                                { label: qsTr("Local only"), value: "local" },
                                { label: qsTr("Prepare for sharing"),
                                  value: "shared" },
                            ]
                            current: "local"
                        }
                        AppButton {
                            objectName: "knowledgeCreatePage"
                            storm: true
                            text: qsTr("Create page")
                            onClicked: root.createPage()
                        }
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: root.pages.length === 0
                        text: qsTr("No knowledge pages for this room yet.")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                    }
                    Repeater {
                        model: root.pages
                        delegate: Rectangle {
                            required property var modelData
                            required property int index
                            Layout.fillWidth: true
                            implicitHeight: pageRow.implicitHeight
                                            + AppTheme.spacing8
                            radius: AppTheme.radiusSm
                            color: root.selectedPageId === modelData.id
                                   ? AppTheme.stormCanvas
                                   : AppTheme.stormPanel
                            border.width: 1
                            border.color: root.selectedPageId === modelData.id
                                          ? AppTheme.accent : AppTheme.stormBorder
                            RowLayout {
                                id: pageRow
                                anchors.fill: parent
                                anchors.margins: AppTheme.spacing8
                                Label {
                                    Layout.fillWidth: true
                                    text: modelData.title + " · "
                                          + (modelData.visibility === "shared"
                                             ? qsTr("announced for sharing")
                                             : qsTr("local only"))
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormText
                                    wrapMode: Text.WordWrap
                                }
                                AppButton {
                                    storm: true
                                    size: "sm"
                                    text: qsTr("Open")
                                    onClicked: root.selectedPageId = modelData.id
                                }
                                AppButton {
                                    storm: true
                                    size: "sm"
                                    kind: "danger"
                                    text: qsTr("Delete")
                                    onClicked: {
                                        root.knowledge.removePage(modelData.id)
                                        if (root.selectedPageId === modelData.id)
                                            root.selectedPageId = ""
                                    }
                                }
                            }
                        }
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        visible: root.selectedPageId.length > 0
                        spacing: AppTheme.spacing4
                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Entries keep a source link and an edit history. Nothing is sent to the room.")
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                            wrapMode: Text.WordWrap
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            AppTextField {
                                id: entrySource
                                objectName: "knowledgeEntrySource"
                                storm: true
                                Layout.fillWidth: true
                                placeholderText: qsTr("Source event id or matrix.to link")
                                Accessible.name: qsTr("Entry source event")
                            }
                            AppTextField {
                                id: entryNote
                                objectName: "knowledgeEntryNote"
                                storm: true
                                Layout.fillWidth: true
                                placeholderText: qsTr("Note")
                                maximumLength: 500
                                Accessible.name: qsTr("Entry note")
                            }
                            AppButton {
                                objectName: "knowledgeAddEntry"
                                storm: true
                                text: qsTr("Add entry")
                                onClicked: root.addEntry()
                            }
                        }
                        AppButton {
                            objectName: "knowledgeCopyPage"
                            storm: true
                            text: qsTr("Copy page text with links")
                            onClicked: root.copyPageText()
                        }
                        Repeater {
                            model: root.selectedPage.entries || []
                            delegate: Rectangle {
                                required property var modelData
                                required property int index
                                Layout.fillWidth: true
                                implicitHeight: entryRow.implicitHeight
                                                + AppTheme.spacing8
                                radius: AppTheme.radiusSm
                                color: AppTheme.stormPanel
                                border.width: 1
                                border.color: AppTheme.stormBorder
                                ColumnLayout {
                                    id: entryRow
                                    anchors.fill: parent
                                    anchors.margins: AppTheme.spacing8
                                    spacing: 2
                                    Label {
                                        Layout.fillWidth: true
                                        text: modelData.note.length > 0
                                              ? modelData.note : qsTr("(no note)")
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormText
                                        wrapMode: Text.WordWrap
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("%1 revision(s)").arg(
                                                  modelData.revisionCount)
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.textMeta
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        AppButton {
                                            storm: true
                                            size: "sm"
                                            text: qsTr("Open source")
                                            onClicked: app.openMatrixLink(
                                                           modelData.sourceUrl)
                                        }
                                        AppButton {
                                            storm: true
                                            size: "sm"
                                            text: root.expandedEntryId === modelData.id
                                                  ? qsTr("Hide history")
                                                  : qsTr("History")
                                            onClicked: root.expandedEntryId =
                                                root.expandedEntryId === modelData.id
                                                ? "" : modelData.id
                                        }
                                        AppButton {
                                            storm: true
                                            size: "sm"
                                            kind: "danger"
                                            text: qsTr("Remove")
                                            onClicked: root.knowledge.removePageEntry(
                                                           root.selectedPageId,
                                                           modelData.id)
                                        }
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        visible: root.expandedEntryId === modelData.id
                                        text: root.entryHistoryText(
                                                  root.selectedPageId,
                                                  modelData.id)
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.textMeta
                                        wrapMode: Text.WordWrap
                                    }
                                }
                            }
                        }
                    }
                }
                Item { Layout.fillHeight: true }
            }
        }
    }
}
