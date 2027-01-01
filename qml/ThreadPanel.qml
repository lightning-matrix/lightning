import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient
import "ComposerBehavior.js" as ComposerBehavior
import "VimEditing.js" as VimEditing
import "LinkMenuLogic.js" as LinkLogic

Rectangle {
    id: panel
    property ConversationPane pane: app.focusedPane
    AttachmentImageEditDialog { id: threadImageEditor }
    AttachmentRenameDialog { id: threadRenameDialog }
    property bool composerExpanded: false
    // Forum view state: this panel only, never stored or shared; a room change clears it.
    property string forumSort: "activity"
    property string forumFilter: "all"
    property string forumTag: ""
    property string listSearch: ""
    property bool _listSearchChanging: false
    readonly property var forumThreads: {
        const names = ShownNames.revision
        return pane.thread.searchList(
            pane.thread.forumList(pane.thread.threadList, forumSort, forumFilter, forumTag),
            listSearch)
    }
    readonly property var forumTagList: pane.thread.forumTags(pane.thread.threadList)
    property var forumDisplayThreads: []
    property string _forumAnchorRootId: ""
    property string _forumAnchorRoomId: ""
    property real _forumAnchorOffset: 0
    property bool _forumRestorePending: false
    function cancelForumAnchor() {
        _forumRestorePending = false
        _forumAnchorRootId = ""
        _forumAnchorRoomId = ""
        _forumAnchorOffset = 0
        forumAnchorTimer.stop()
    }
    function forumAnchorStale() {
        return _forumAnchorRootId === ""
               || _forumAnchorRoomId !== panelRoomId
               || !pane.thread.listOpen || pane.thread.active
    }
    function forumAnchorRow() {
        for (var i = 0; i < forumDisplayThreads.length; ++i)
            if ((forumDisplayThreads[i].rootEventId || "") === _forumAnchorRootId)
                return i
        return -1
    }
    // The best place after typing is the top, not the thread that was there.
    function searchThreadList(text) {
        _listSearchChanging = true
        listSearch = text
        _listSearchChanging = false
        threadListView.positionViewAtBeginning()
    }
    function focusThreadRow(row) {
        if (row < 0) {
            threadListSearch.forceActiveFocus(Qt.TabFocusReason)
            return
        }
        if (row >= threadListView.count)
            return
        threadListView.positionViewAtIndex(row, ListView.Contain)
        const target = threadListView.itemAtIndex(row)
        if (target)
            target.forceActiveFocus(Qt.TabFocusReason)
    }
    onForumThreadsChanged: {
        if (_listSearchChanging) {
            cancelForumAnchor()
            forumDisplayThreads = forumThreads
            return
        }
        if (!_forumRestorePending) {
            _forumAnchorRootId = ""
            _forumAnchorRoomId = ""
            _forumAnchorOffset = 0
            if (pane.thread.listOpen && !pane.thread.active
                    && threadListView.count > 0) {
                var row = threadListView.indexAt(threadListView.width / 2,
                                                 threadListView.contentY + 1)
                if (row >= 0 && row < threadListView.model.length) {
                    var it = threadListView.itemAtIndex(row)
                    if (it) {
                        _forumAnchorRootId = threadListView.model[row].rootEventId || ""
                        _forumAnchorRoomId = panelRoomId
                        _forumAnchorOffset = Math.max(0, threadListView.contentY - it.y)
                    }
                }
            }
        } else if (forumAnchorStale()) {
            cancelForumAnchor()
        }
        if (_keyboardThreadRootId === "")
            _keyboardThreadRootId = keyboardThreadRow
        forumDisplayThreads = forumThreads
        if (_forumAnchorRootId !== "") {
            _forumRestorePending = true
            Qt.callLater(panel.restoreForumAnchor)
        }
        if (_keyboardThreadRootId !== "")
            Qt.callLater(panel.restoreKeyboardThread)
    }
    // A new list puts the keyboard on its first row, so it is taken back to its thread.
    property string keyboardThreadRow: ""
    property string _keyboardThreadRootId: ""
    function restoreKeyboardThread() {
        const root = _keyboardThreadRootId
        _keyboardThreadRootId = ""
        const inList = threadListView.activeFocus || !panel.Window.activeFocusItem
        if (root === "" || !inList || !pane.thread.listOpen || pane.thread.active)
            return
        const row = forumDisplayThreads.findIndex(t => (t.rootEventId || "") === root)
        const target = row >= 0 ? threadListView.itemAtIndex(row) : null
        if (target)
            target.forceActiveFocus(Qt.OtherFocusReason)
        else
            focusThreadRow(row)
    }
    function restoreForumAnchor() {
        if (forumAnchorStale() || forumAnchorRow() < 0) {
            cancelForumAnchor()
            return
        }
        threadListView.positionViewAtIndex(forumAnchorRow(), ListView.Beginning)
        forumAnchorTimer.tries = 0
        forumAnchorTimer.settled = 0
        forumAnchorTimer.restart()
    }
    readonly property bool forumNarrowed: forumFilter !== "all" || forumTag !== ""
    property string threadSearchQuery: ""
    property bool threadSearchOpen: false
    function toggleThreadSearch() {
        threadSearchOpen = !threadSearchOpen
        if (threadSearchOpen)
            threadSearchField.forceActiveFocus(Qt.ShortcutFocusReason)
        else {
            threadSearchField.text = ""
            panel.focusComposer()
        }
    }
    readonly property bool openPostFactsAreOurs:
        !!pane.openRoomPermissions
        && pane.openRoomPermissions.roomId === panel.panelRoomId
        && pane.openRoomPermissions.sendKnown === true
    readonly property bool roomInfoPostFactsAreOurs:
        app.roomInfo.roomId === panel.panelRoomId
    readonly property var threadPostFacts: openPostFactsAreOurs
        ? pane.openRoomPermissions
        : (roomInfoPostFactsAreOurs ? app.roomInfo : null)
    readonly property bool threadPostBlocked:
        (app.roomUpgrade.upgraded === true
         && panel.panelRoomId === pane.roomId)
        || (!!threadPostFacts && threadPostFacts.canSendMessages === false)
    readonly property string threadPostBlockedReason: {
        if (app.roomUpgrade.upgraded === true
                && panel.panelRoomId === pane.roomId)
            return qsTr("This room has been replaced.")
        var why = threadPostFacts ? threadPostFacts.sendBlockedReason : ""
        return (typeof why === "string" && why.length > 0)
            ? why : qsTr("You do not have permission to post in this room.")
    }
    function toggleComposerHeight() { composerExpanded = !composerExpanded }
    function openThreadInNewPane() {
        if (!pane.thread.active || !app.workspaces.canOpenPane
                || app.settings.roomTabsEnabled)
            return
        app.workspaces.openInNewPane(pane.thread.roomId,
                                     pane.thread.rootEventId)
        pane.thread.close()
    }
    readonly property int editorCornerReserve: 26
    // Too narrow for the text box beside its buttons: it gets its own line.
    readonly property bool composerStacked:
        width > 0 && width < AppTheme.scaled(400)
    property string richTextAtLeave: ""
    // Vim-style editing: same keymap and Esc order as MessageComposerBar,
    // except that a final Esc in Normal still closes the panel.
    readonly property bool vimEnabled: !!app.settings
                                       && app.settings.vimComposer === true
    readonly property bool vimNormal: panel.vimEnabled
                                      && pane.composer.threadVim.normal
    onVimEnabledChanged: if (!panel.vimEnabled) pane.composer.threadVim.enterInsert()
    property bool vimLeaderArmed: false
    property int vimLeaderStart: 0
    property int vimLeaderLength: 0
    Timer {
        id: vimLeaderTimer
        interval: 500
        onTriggered: {
            panel.vimLeaderArmed = false
            panel.vimLeaderLength = 0
        }
    }
    function vimInsertEscape(event, editor) {
        if (!panel.vimEnabled || panel.vimNormal)
            return false
        var step = VimEditing.entryStep(app, "composer.vimInsertEscape", event,
                                        panel.vimLeaderArmed, panel.vimLeaderStart,
                                        editor.cursorPosition)
        if (step.matched) {
            var start = panel.vimLeaderStart
            var remove = panel.vimLeaderLength
            if (panel.vimLeaderArmed
                    && editor.cursorPosition !== start + remove) {
                vimLeaderTimer.stop()
                panel.vimLeaderArmed = false
                panel.vimLeaderLength = 0
                return false
            }
            vimLeaderTimer.stop()
            panel.vimLeaderArmed = false
            panel.vimLeaderLength = 0
            if (remove > 0)
                editor.remove(start, start + remove)
            VimEditing.enterNormal(pane.composer.threadVim, editor)
            event.accepted = true
            return true
        }
        if (step.armed) {
            var inserted = (event.modifiers
                            & (Qt.ControlModifier | Qt.AltModifier
                               | Qt.MetaModifier)) === 0
                           ? event.text.length : 0
            if (!panel.vimLeaderArmed) {
                panel.vimLeaderArmed = true
                panel.vimLeaderStart = step.start
                panel.vimLeaderLength = inserted
            } else {
                panel.vimLeaderLength += inserted
            }
            vimLeaderTimer.restart()
            return false
        }
        vimLeaderTimer.stop()
        panel.vimLeaderArmed = false
        panel.vimLeaderLength = 0
        return false
    }
    function vimNormalEscape(event) {
        if (!panel.vimEnabled || !panel.vimNormal
                || !VimEditing.actionMatches(app, "composer.vimNormalEscape",
                                             event))
            return false
        if (pane.thread.inEdit)
            pane.thread.cancelEdit()
        else if (pane.thread.inReply)
            pane.thread.cancelReply()
        else
            panel.closeRequested()
        event.accepted = true
        return true
    }
    function vimClaimsKey(event) {
        if (event.key === Qt.Key_Escape && event.modifiers === Qt.NoModifier
                && (pane.thread.inEdit || pane.thread.inReply
                    || threadMentionPopup.visible
                    || threadEmojiPopup.visible))
            return true
        var pressed = VimEditing.pressedSequence(app, event)
        if (!panel.vimEnabled || pressed.length === 0)
            return false
        if (!panel.vimNormal) {
            var chords = VimEditing.actionChords(app, "composer.vimInsertEscape")
            if (chords.length === 1 && pressed === chords[0])
                return true
            if (chords.length > 1) {
                var chord = event.modifiers & (Qt.ControlModifier | Qt.AltModifier
                                               | Qt.MetaModifier)
                if ((panel.vimLeaderArmed && pressed === chords[1])
                        || (pressed === chords[0] && chord !== 0))
                    return true
            }
        }
        return panel.vimNormal
            && VimEditing.actionMatches(app, "composer.vimNormalEscape", event)
    }
    function vimKey(event, editor) {
        if (!panel.vimNormal)
            return false
        var step = VimEditing.selectionStepAction(pane.composer.threadVim, event)
        if (step !== "") {
            replyList.outlineWithoutFocus = true
            replyList.runNavigationAction(step)
            event.accepted = true
            return true
        }
        var r = VimEditing.handleKey(pane.composer.threadVim, event, editor,
                                     editor === threadRichInput)
        if (!r)
            return false
        if (r.send) {
            panel.sendComposerText()
            editor.forceActiveFocus()
        }
        return true
    }
    function returnShouldSend(modifiers) {
        return ComposerBehavior.returnShouldSend(
            modifiers, app.settings.enterInsertsNewline,
            Qt.ControlModifier, Qt.ShiftModifier)
    }
    color: AppTheme.sidePanel
    ThemedSurface {
        anchors.fill: parent
        role: "sidePanel"
        flatFill: false
    }
    // The room's selection bar stands in this panel while it covers the room.
    property bool forwardBarShown: false
    property bool answersForRoom: true
    property bool mayRestoreComposerFocus: true
    readonly property int composerCardInset: AppTheme.spacing12
    readonly property real composerSpan: !pane.thread.active ? 0
        : panel.threadPostBlocked ? postingBlockedReason.height + AppTheme.spacing12 * 2
                                  : threadComposerSlot.height
    readonly property bool coversComposer:
        !panel.voiceActive && !panel.dictationActive && !panel.dictationProcessing
    readonly property real barMinimumHeight:
        threadComposerSlot.visible
        && threadMiniComposer.height <= AppTheme.scaled(64)
        ? threadMiniComposer.height : 0
    function barY(barHeight, covering) {
        return panel.height - barHeight
            - (covering ? AppTheme.spacing12 : composerSpan + AppTheme.spacing4)
    }
    BulkRedactionBar {
        id: threadRedactionBar
        x: panel.composerCardInset
        y: panel.barY(height, !slim && panel.coversComposer)
        width: Math.max(0, parent.width - x * 2)
        height: implicitHeight
        minimumHeight: slim ? 0 : panel.barMinimumHeight
        z: 100
        hostActive: panel.answersForRoom
        timelineModel: pane.thread.model
    }
    ComposerCover {
        id: threadComposerCover
        covered: panel.coversComposer
                 && (panel.forwardBarShown || threadRedactionBar.selecting)
        host: panel
        composer: threadComposerSlot
        list: replyList
        editor: panel.activeThreadEditor
        mayRestoreFocus: panel.mayRestoreComposerFocus
        messageSelected: replyList.selectedEventId !== ""
    }

    signal closeRequested()
    property bool inMainView: false
    function traceLayout() {
        if (!replyList || !pane.thread || !pane.thread.traceEnabled
            || !app.settings)
            return
        pane.thread.tracePresentation(app.settings.layoutPreset, inMainView,
                                     visible, Math.round(replyList.width),
                                     Math.round(replyList.height),
                                     Math.round(replyList.contentY))
    }
    onVisibleChanged: traceLayout()
    onInMainViewChanged: traceLayout()
    Timer {
        id: layoutTraceDebounce
        interval: 200
        onTriggered: panel.traceLayout()
    }
    property var openImage: function(mediaKey, httpUrl) {}
    property var openReceiptList: null
    property var openArtwork: function(source, title) {}
    property var saveMedia: function(mediaKey, filename, mime, ask, msgtype) {}
    property var copySelectedMessages: function(event) { return false }

    property var rootData: ({})
    readonly property string rootShownSender: ShownNames.shown(
        rootData.sender || "", rootData.senderDisplayName || "")
    function senderIdOf(eventId) {
        return eventId
               ? pane.thread.model.messageDetails(eventId).senderId || "" : ""
    }
    function refreshRoot() { rootData = pane.thread.rootInfo() }
    readonly property bool rootCollapsed: app.settings.threadRootCollapsed === true
    // A long root grows to this, then scrolls: it must never be cut off unreadable.
    // 260px is the header, a one-line composer and a minimal reply list.
    readonly property real rootBodyReplyBound:
        Math.max(AppTheme.scaled(60), height - AppTheme.scaled(260)
                 - Math.max(0, composerRow.implicitHeight - AppTheme.scaled(40)))
    readonly property real rootBodyContentHeight: rootBody.implicitHeight
    readonly property real rootBodyHeightFloor:
        Math.min(rootBodyContentHeight,
                 Math.min(AppTheme.scaled(120), rootBodyReplyBound))
    readonly property real rootBodyHeightCeiling:
        Math.min(rootBodyContentHeight, rootBodyReplyBound)
    readonly property real rootBodyMaxHeight: {
        if (height <= 0)
            return 0
        var wanted = Math.round(height * app.settings.threadRootBodyHeight / 1000)
        return Math.max(rootBodyHeightFloor,
                        Math.min(wanted, rootBodyHeightCeiling))
    }
    // The height the body is drawn at, so a drag starts where the user sees it.
    readonly property real rootBodyDrawnHeight:
        Math.min(rootBodyContentHeight, rootBodyMaxHeight)
    // An action that cannot show growth must not lower the global setting.
    function applyRootBodyHeight(px) {
        if (height <= 0)
            return
        var low = Math.min(AppTheme.scaled(120), rootBodyReplyBound)
        var wanted = Math.max(low, Math.min(px, rootBodyReplyBound))
        var share = Math.round(wanted / height * 1000)
        if (px >= rootBodyHeightCeiling)
            share = Math.max(share, app.settings.threadRootBodyHeight)
        app.settings.threadRootBodyHeight = share
    }
    function setRootCollapsed(collapsed) {
        app.settings.threadRootCollapsed = collapsed
    }
    readonly property bool rootIsPlaceholder: rootData.redacted === true
                                              || rootData.undecryptable === true
    readonly property string rootBodyText: rootData.redacted === true
        ? qsTr("Message deleted")
        : rootData.undecryptable === true
          ? qsTr("Unable to decrypt this message")
          : (rootData.body || "")
    // Sanitised by the model, as in the timeline; a plain body is escaped and
    // linkified the same way MessageDelegate does it.
    readonly property string rootBodyHtml: rootIsPlaceholder ? ""
        : (rootData.formattedBody || "") !== "" ? rootData.formattedBody
        : app.linkPreviews.linkifiedBody(rootData.body || "", "" + AppTheme.link)
    readonly property bool rootHasHiddenSpoiler:
        /spoiler:toggle[^>]*><span[^>]*;color:/.test(rootBodyHtml)
    signal openInRoomRequested(string eventId)
    signal forwardRangeRequested(var ids)
    function openRootLink(link) {
        if (link === "spoiler:toggle") {
            pane.thread.model.toggleSpoilers(rootData.eventId || "")
            return
        }
        if (link.indexOf("copycode:") === 0) {
            panel.copyInlineCode(decodeURIComponent(link.substring(9)))
            return
        }
        var linkUser = link.indexOf("mention:") === 0
            ? link.substring(8) : app.userIdFromMatrixLink(link)
        if (linkUser.length > 0) {
            threadSenderProfile.openFor({ userId: linkUser, displayName: "",
                                          avatarUrl: "" }, rootBody)
            return
        }
        var lower = link.toLowerCase()
        var isMatrixLink = link.indexOf("matrix:") === 0
            || link.indexOf("matrix.to/#/") !== -1
        var isUserLink = link.indexOf("#/@") !== -1
            || lower.indexOf("#/%40") !== -1 || link.indexOf("matrix:u/") === 0
        if (isMatrixLink && !isUserLink) {
            app.openMatrixLink(link)
            return
        }
        var mxcKey = app.linkPreviews && app.linkPreviews.activateMxcLink
            ? app.linkPreviews.activateMxcLink(link) : ""
        if (mxcKey.length > 0) {
            panel.openImage(mxcKey, "")
            return
        }
        app.media.openWebUrl(link)
    }
    function copyInlineCode(code) {
        if (!code || code.length === 0) return
        clipboardRelay.text = code
        clipboardRelay.selectAll()
        clipboardRelay.copy()
        clipboardRelay.text = ""
        app.noticeReported(qsTr("Copied"))
    }
    TextEdit {
        id: clipboardRelay
        visible: false
        width: 0
        height: 0
    }

    readonly property string panelRoomId:
        pane.thread.active ? pane.thread.roomId : pane.roomId
    /// The panel's room, re-read when the room list changes: findRoom() is a
    /// Q_INVOKABLE, so a binding calling it would keep its first answer. Matters
    /// for roomEncrypted, which picks the link-preview wording and auto-load
    /// policy.
    property var panelRoom: ({})
    function refreshPanelRoom() {
        panelRoom = panelRoomId === "" ? ({})
                                       : app.roomList.findRoom(panelRoomId)
    }
    onPanelRoomIdChanged: {
        cancelForumAnchor()
        refreshPanelRoom()
        threadListSearch.text = ""
        forumSort = "activity"
        forumFilter = "all"
        forumTag = ""
    }
    Connections {
        target: app.roomList
        function onDataChanged() { panel.refreshPanelRoom() }
        function onModelReset() { panel.refreshPanelRoom() }
        function onUnlistedRoomsRefreshed() { panel.refreshPanelRoom() }
    }
    readonly property string panelRoomName:
        panelRoom && panelRoom.name ? panelRoom.name : ""

    function previewLine(text) {
        if (!text)
            return ""
        return String(text)
            .replace(/\[([^\]\n]{1,120})\]\(https:\/\/matrix\.to\/#\/[^)\s]{1,512}\)/g,
                     "$1")
            .replace(/[\u2028\u2029]/g, " ")
            .replace(/\s+/g, " ")
            .trim()
    }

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

    property var savedScrollPositions: ({})
    function saveThreadScrollPosition() {
        var key = pane.thread.model.roomId
        if (key === "" || !pane.thread.active)
            return
        var positions = savedScrollPositions
        positions[key] = { offset: replyList.contentY - replyList.originY,
                           follow: replyList.followLatest }
        savedScrollPositions = positions
    }
    function restoreThreadScrollPosition() {
        var key = pane.thread.model.roomId
        var saved = savedScrollPositions[key]
        replyList.landedSinceRestore = false
        if (saved === undefined) {
            replyList.followLatest = true
            replyList.scrollToEndDeferredIfFollowing()
            return
        }
        replyList.followLatest = saved.follow
        if (saved.follow) {
            replyList.scrollToEndDeferredIfFollowing()
        } else {
            Qt.callLater(function() {
                if (replyList.landedSinceRestore)
                    return
                var lo = replyList.originY
                var hi = Math.max(lo, replyList.originY
                                      + replyList.contentHeight
                                      - replyList.height)
                replyList.contentY =
                    Math.max(lo, Math.min(hi, lo + saved.offset))
            })
        }
    }

    Connections {
        target: pane.thread
        function onStateChanged() {
            panel.threadSearchOpen = false
            panel.threadSearchQuery = ""
            threadSearchField.text = ""
            panel.traceLayout()
            panel.refreshRoot()
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
            pane.threadScroll.cancel()
            replyList.newestSeenId = ""
            replyList.unseenReplies = 0
            if (pane.thread.state === ThreadController.Ready) {
                replyList.noteNewestReply()
                panel.restoreThreadScrollPosition()
                Qt.callLater(function() {
                    if (pane.thread.active && panel.pane === app.focusedPane)
                        panel.activeThreadEditor().forceActiveFocus()
                })
            }
        }
    }
    Connections {
        target: pane.thread.model
        function onCountChanged() {
            panel.refreshRoot()
            replyList.noteNewestReply()
            replyList.scrollToEndDeferredIfFollowing()
        }
    }
    Binding {
        target: pane.thread
        property: "viewerAtLatest"
        value: pane.thread.active && panel.visible
               && panel.Window.active === true && replyList.followLatest
    }
    property bool _focusListPending: false
    Timer {
        id: focusListWindow
        interval: 3000
        running: panel._focusListPending
        onTriggered: panel._focusListPending = false
    }
    Connections {
        target: pane.thread
        function onListStateChanged() {
            if (!pane.thread.listLoading && threadListView.count === 0)
                panel._focusListPending = false
            if (pane.thread.listOpen && !pane.thread.active) {
                if (!panel._focusListPending && !panel._listWasOpen)
                    panel._focusListPending = true
                panel._listWasOpen = true
                Qt.callLater(panel.focusFirstThreadRow)
            } else {
                panel._listWasOpen = false
                panel._focusListPending = false
                if (!pane.thread.listOpen)
                    threadListSearch.text = ""
            }
        }
        function onStateChanged() {
            if (pane.thread.active) {
                panel._listWasOpen = false
                panel._focusListPending = false
            } else if (pane.thread.listOpen && !panel._listWasOpen) {
                panel._listWasOpen = true
                panel._focusListPending = true
                Qt.callLater(panel.focusFirstThreadRow)
            }
        }
    }
    property bool _listWasOpen: false
    function focusFirstThreadRow() {
        if (!panel._focusListPending)
            return
        if (!panel.visible || pane.thread.active || !pane.thread.listOpen) {
            panel._focusListPending = false
            return
        }
        var first = threadListView.itemAtIndex(0)
        if (first) {
            panel._focusListPending = false
            first.forceActiveFocus(Qt.TabFocusReason)
        }
    }

    Connections {
        target: pane.thread
        function onReplyStateChanged() {
            if (pane.thread.active && pane.thread.inReply)
                Qt.callLater(function () {
                    panel.activeThreadEditor().forceActiveFocus()
                })
        }
        function onEditStateChanged() {
            if (pane.thread.active && pane.thread.inEdit)
                Qt.callLater(function () {
                    panel.activeThreadEditor().forceActiveFocus()
                })
        }
    }
    Connections {
        target: pane.thread
        // The root card is a snapshot. Late decryption, edits, redactions and
        // profile resolution arrive as in-place changes with no row-count
        // change, so the controller signals them explicitly.
        function onRootInfoChanged() { panel.refreshRoot() }
        function onQuoteInsertRequested(text) { panel.insertQuoteText(text) }
    }
    Connections {
        target: pane.thread
        function onNavigationTargetLocated(row) {
            replyList.positionAtNavigationRow(row)
            if (replyList.replySelectionTarget !== ""
                    && replyList.replySelectionTarget === pane.thread.model.eventIdAt(row)) {
                replyList.replySelectionTarget = ""
                replyList.rangeAnchorEventId = ""
                replyList.selectedEventId = pane.thread.model.eventIdAt(row)
                replyList.takeSelectionFocus()
            }
        }
        function onStateChanged() {
            if (pane.thread.state !== ThreadController.Ready)
                replyList.replySelectionTarget = ""
        }
        function onNavigationChanged() {
            if (pane.thread.navigationMessage !== "")
                replyList.replySelectionTarget = ""
        }
    }
    Component.onCompleted: {
        voiceThread = threadKey()
        forumDisplayThreads = forumThreads
        refreshRoot()
        refreshPanelRoom()
        traceLayout()
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        PanelHeader {
            id: threadHeader
            color: panel.color
            closeLabel: qsTr("Close thread")
            closeButton.objectName: "threadCloseButton"
            onCloseClicked: panel.closeRequested()
            readonly property bool canOpenInNewPane: pane.thread.active
                && app.workspaces.canOpenPane
                && !app.settings.roomTabsEnabled
            readonly property real backWidth:
                backToRoomButton.visible ? backToRoomButton.implicitWidth
                : backToListButton.visible ? backToListButton.implicitWidth
                : 0
            readonly property real searchAndMoreWidth: leadingInset
                + AppTheme.headerActionGutter + backWidth + titleItem.implicitWidth
                + 3 * AppTheme.headerActionSize
                + (backWidth > 0 ? 4 : 3) * AppTheme.headerActionSpacing
                + (subtitle.length > 0 ? AppTheme.headerActionSpacing : 0)
            readonly property bool keepSearchInline: !foldActions
                || panel.width >= searchAndMoreWidth
            // Every visible part at its own width, the room name at none.
            readonly property real inlineWidth: leadingInset
                + AppTheme.headerActionGutter + AppTheme.headerActionSize
                + (backWidth > 0 ? backWidth + AppTheme.headerActionSpacing : 0)
                + threadGlyph.implicitWidth + titleItem.implicitWidth
                + 3 * AppTheme.headerActionSpacing
                + (canOpenInNewPane ? openInNewPaneButton.implicitWidth + AppTheme.headerActionSpacing : 0)
                + (pane.thread.followSupported ? followButton.implicitWidth + AppTheme.headerActionSpacing : 0)
                + 3 * (AppTheme.headerActionSize + AppTheme.headerActionSpacing)
                + (app.summaries && app.summaries.available
                   ? AppTheme.headerActionSize + AppTheme.headerActionSpacing : 0)
            readonly property bool foldActions: pane.thread.active
                                                && panel.width < inlineWidth
            title: pane.thread.active ? qsTr("Thread") : qsTr("Threads")
            subtitle: panel.panelRoomName
            leading: [
                IconButton {
                    id: backToRoomButton
                    objectName: "threadBackToRoomButton"
                    visible: panel.inMainView && pane.thread.active
                             && !pane.thread.listOpen
                    iconName: "arrow_back"
                    iconSize: 18
                    Accessible.name: qsTr("Back to the room")
                    ToolTip.text: qsTr("Back to the room")
                    ToolTip.visible: hovered
                    ToolTip.delay: 500
                    onClicked: panel.closeRequested()
                },
                IconButton {
                    id: backToListButton
                    objectName: "threadBackToListButton"
                    visible: pane.thread.active && pane.thread.listOpen
                    iconName: "arrow_back"
                    iconSize: 18
                    Accessible.name: qsTr("Back to threads")
                    onClicked: pane.thread.close()
                },
                Icon {
                    id: threadGlyph
                    objectName: "threadHeaderGlyph"
                    visible: !threadHeader.foldActions || !threadHeader.keepSearchInline
                             || panel.width >= threadHeader.searchAndMoreWidth + implicitWidth
                                + AppTheme.headerActionSpacing
                    name: "forum"
                    size: 20
                    color: AppTheme.accent
                }
            ]
            IconButton {
                id: openInNewPaneButton
                objectName: "threadOpenInNewPaneButton"
                visible: threadHeader.canOpenInNewPane && !threadHeader.foldActions
                iconName: "open_in_full"
                iconSize: 18
                Accessible.name: qsTr("Open in new pane")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: panel.openThreadInNewPane()
            }
            AppButton {
                id: followButton
                objectName: "threadFollowButton"
                visible: pane.thread.active && pane.thread.followSupported
                         && !threadHeader.foldActions
                enabled: !pane.thread.followBusy
                size: "sm"
                minWidth: 0
                text: pane.thread.followed ? qsTr("Unfollow")
                                          : qsTr("Follow")
                ToolTip.text: pane.thread.followed
                              ? qsTr("Stop following this thread")
                              : qsTr("Follow this thread")
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: pane.thread.setFollowed(!pane.thread.followed)
            }
            IconButton {
                id: threadSearchButton
                objectName: "threadSearchButton"
                visible: pane.thread.active && threadHeader.keepSearchInline
                enabled: pane.thread.state === ThreadController.Ready
                iconName: "search"
                iconSize: 18
                active: panel.threadSearchOpen
                Accessible.name: qsTr("Search replies in this thread")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: panel.toggleThreadSearch()
            }
            IconButton {
                objectName: "threadMarkReadButton"
                visible: pane.thread.active && !threadHeader.foldActions
                iconName: "done_all"
                iconSize: 18
                Accessible.name: qsTr("Mark this thread read")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: pane.thread.markReadNow()
            }
            IconButton {
                id: placementButton
                objectName: "threadPlacementButton"
                visible: pane.thread.active && !threadHeader.foldActions
                iconName: panel.inMainView ? "close_fullscreen"
                                           : "open_in_full"
                iconSize: 18
                Accessible.name: panel.inMainView
                                 ? qsTr("Show the thread in the side panel")
                                 : qsTr("Show the thread in the main view")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: app.settings.threadPlacement =
                               panel.inMainView ? 0 : 1
            }
            IconButton {
                id: overflowButton
                objectName: "threadHeaderOverflowButton"
                visible: threadHeader.foldActions
                         || (pane.thread.active && !!app.summaries
                             && app.summaries.available)
                iconName: "more_vert"
                active: overflowMenu.opened
                Accessible.name: qsTr("More actions")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered && !overflowMenu.opened
                ToolTip.delay: 500
                onClicked: overflowMenu.popup(
                    overflowButton, overflowButton.width - overflowMenu.width,
                    overflowButton.height + AppTheme.spacing4)
                AppMenu {
                    id: overflowMenu
                    objectName: "threadHeaderOverflowMenu"
                    AppMenuItem {
                        objectName: "threadFollowButtonItem"
                        visible: threadHeader.foldActions
                                 && pane.thread.followSupported
                        enabled: !pane.thread.followBusy
                        text: followButton.text
                        onTriggered: pane.thread.setFollowed(!pane.thread.followed)
                    }
                    AppMenuItem {
                        objectName: "threadSearchButtonItem"
                        visible: threadHeader.foldActions && !threadHeader.keepSearchInline
                        enabled: threadSearchButton.enabled
                        iconName: "search"
                        text: threadSearchButton.Accessible.name
                        onTriggered: panel.toggleThreadSearch()
                    }
                    AppMenuItem {
                        objectName: "threadMarkReadButtonItem"
                        visible: threadHeader.foldActions
                        iconName: "done_all"
                        text: qsTr("Mark this thread read")
                        onTriggered: pane.thread.markReadNow()
                    }
                    AppMenuItem {
                        objectName: "summarizeThreadMenuItem"
                        iconName: "description"
                        text: qsTr("Summarize thread… (experimental)")
                        visible: !!app.summaries && app.summaries.available
                                 && pane.thread.active
                        enabled: visible
                        onTriggered: app.summaries.summarizeThread(
                                         pane.thread.roomId, pane.thread.rootEventId)
                    }
                    AppMenuItem {
                        objectName: "threadPlacementButtonItem"
                        visible: threadHeader.foldActions
                        iconName: placementButton.iconName
                        text: placementButton.Accessible.name
                        onTriggered: app.settings.threadPlacement =
                                         panel.inMainView ? 0 : 1
                    }
                    AppMenuItem {
                        objectName: "threadOpenInNewPaneItem"
                        visible: threadHeader.foldActions
                                 && app.workspaces.canOpenPane
                                 && !app.settings.roomTabsEnabled
                        iconName: "open_in_full"
                        text: qsTr("Open in new pane")
                        onTriggered: panel.openThreadInNewPane()
                    }
                }
            }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: AppTheme.headerDivider }

        Loader {
            id: threadSummaryCardLoader
            objectName: "threadSummaryCardLoader"
            Layout.fillWidth: true
            Layout.preferredHeight: active && item ? item.implicitHeight : 0
            active: {
                if (!app.summaries)
                    return false
                var revision = app.summaries.revision
                return app.summaries.available && app.summaries.state !== "idle"
                    && pane.thread.active
                    && app.summaries.result.roomId === pane.thread.roomId
                    && (app.summaries.result.threadRootId || "")
                       === (pane.thread.rootEventId || "")
                    && (pane.thread.rootEventId || "") !== ""
            }
            visible: active
            sourceComponent: SummaryCard {
                maximumHeight: panel.height * 0.45
                viewThreadRootId: panel.pane.thread.rootEventId || ""
                pane: panel.pane
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: !pane.thread.active && pane.thread.listOpen

            Column {
                anchors.centerIn: parent
                spacing: AppTheme.spacingS
                visible: pane.thread.listLoading && threadListView.count === 0
                AppBusyIndicator {
                    size: 22
                    running: visible
                    anchors.horizontalCenter: parent.horizontalCenter
                }
                Label {
                    text: qsTr("Loading threads…")
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                }
            }
            ColumnLayout {
                anchors.centerIn: parent
                width: Math.min(parent.width - AppTheme.spacing24 * 2, 260)
                visible: !pane.thread.listLoading && threadListView.count === 0
                spacing: AppTheme.spacing8
                Icon {
                    Layout.alignment: Qt.AlignHCenter
                    name: pane.thread.listFailed ? "error" : "forum"
                    size: 28
                    color: AppTheme.textDisabled
                }
                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    text: pane.thread.listFailed
                          ? qsTr("Threads could not be loaded.")
                          : panel.listSearch.trim().length > 0
                            ? qsTr("No threads match your search.")
                          : panel.forumNarrowed && pane.thread.threadList.length > 0
                            ? qsTr("No threads match this filter.")
                            : qsTr("No threads in this room yet.")
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textSubtitle
                    font.weight: AppTheme.weightStrong
                    wrapMode: Text.Wrap
                }
                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    visible: !pane.thread.listFailed
                             && pane.thread.threadList.length === 0
                    text: qsTr("Reply in a thread from a message's menu to "
                               + "start one.")
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.Wrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                }
            }

            Timer {
                id: forumAnchorTimer
                interval: 25
                repeat: true
                property int tries: 0
                property int settled: 0
                onTriggered: {
                    if (!panel._forumRestorePending
                            || panel.forumAnchorStale()
                            || threadListView.dragging) {
                        panel.cancelForumAnchor()
                        return
                    }
                    var idx = panel.forumAnchorRow()
                    if (idx < 0) {
                        panel.cancelForumAnchor()
                        return
                    }
                    threadListView.forceLayout()
                    var it = threadListView.itemAtIndex(idx)
                    if (!it) {
                        settled = 0
                        if (++tries >= 40)
                            panel.cancelForumAnchor()
                        return
                    }
                    var maxY = Math.max(threadListView.originY,
                                        threadListView.originY
                                        + threadListView.contentHeight
                                        - threadListView.height)
                    var target = it.y + panel._forumAnchorOffset
                    if (target > maxY + 1 || target < threadListView.originY - 1) {
                        threadListView.contentY =
                            Math.max(threadListView.originY, Math.min(maxY, target))
                        panel.cancelForumAnchor()
                        return
                    }
                    if (Math.abs(threadListView.contentY - target) > 1)
                        threadListView.contentY = target
                    if (Math.abs(threadListView.contentY - target) <= 1) {
                        if (++settled >= 5 || ++tries >= 40)
                            panel.cancelForumAnchor()
                    } else {
                        settled = 0
                        if (++tries >= 40)
                            panel.cancelForumAnchor()
                    }
                }
            }

            AppTextField {
                id: threadListSearch
                objectName: "threadListSearchField"
                storm: true
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: AppTheme.spacing8
                visible: pane.thread.threadList.length > 0 || text.length > 0
                searchIcon: true
                clearButton: true
                placeholderText: qsTr("Search threads")
                Accessible.name: qsTr("Search threads in this room")
                onTextChanged: panel.searchThreadList(text)
                onAccepted: {
                    if (threadListView.count > 0 && text.trim().length > 0)
                        pane.thread.openThread(
                            pane.roomId,
                            panel.forumDisplayThreads[0].rootEventId || "")
                }
                Keys.onDownPressed: panel.focusThreadRow(0)
                // The window's Escape would close the whole panel.
                Keys.onShortcutOverride: (event) => {
                    event.accepted = event.key === Qt.Key_Escape && text.length > 0
                }
                Keys.onEscapePressed: (event) => {
                    event.accepted = text.length > 0
                    clear()
                }
            }

            ListView {
                id: threadListView
                objectName: "threadListView"
                SmoothWheelArea { onWheel: panel.cancelForumAnchor() }
                anchors.fill: parent
                anchors.topMargin: threadListSearch.visible
                    ? threadListSearch.height + AppTheme.spacing8 : 0
                clip: true
                model: panel.forumDisplayThreads
                spacing: 1
                onCountChanged: if (count > 0 && panel._focusListPending)
                    Qt.callLater(panel.focusFirstThreadRow)
                onMovementStarted: panel.cancelForumAnchor()
                header: Flow {
                    objectName: "forumToolbar"
                    width: threadListView.width
                    padding: AppTheme.spacing8
                    spacing: AppTheme.spacing6
                    visible: pane.thread.threadList.length > 0
                    height: visible ? implicitHeight : 0
                    AppComboBox {
                        storm: true
                        objectName: "forumSortBox"
                        textRole: "label"
                        valueRole: "value"
                        model: [
                            { label: qsTr("Latest activity"), value: "activity" },
                            { label: qsTr("Newest"), value: "newest" },
                            { label: qsTr("Most replies"), value: "replies" }
                        ]
                        currentIndex: Math.max(0, ["activity", "newest", "replies"].indexOf(panel.forumSort))
                        onActivated: panel.forumSort = currentValue
                        Accessible.name: qsTr("Sort threads")
                    }
                    AppComboBox {
                        storm: true
                        objectName: "forumFilterBox"
                        textRole: "label"
                        valueRole: "value"
                        model: [
                            { label: qsTr("All threads"), value: "all" },
                            { label: qsTr("Unread"), value: "unread" },
                            { label: qsTr("No replies yet"), value: "unanswered" }
                        ]
                        currentIndex: Math.max(0, ["all", "unread", "unanswered"].indexOf(panel.forumFilter))
                        onActivated: panel.forumFilter = currentValue
                        Accessible.name: qsTr("Filter threads")
                    }
                    Repeater {
                        model: panel.forumTagList
                        delegate: AppButton {
                            required property string modelData
                            size: "sm"
                            kind: panel.forumTag === modelData ? "primary" : "ghost"
                            text: "#" + modelData
                            Accessible.name: panel.forumTag === modelData
                                ? qsTr("Stop filtering by #%1").arg(modelData)
                                : qsTr("Show threads tagged #%1").arg(modelData)
                            onClicked: panel.forumTag = panel.forumTag === modelData ? "" : modelData
                        }
                    }
                    AppButton {
                        visible: panel.forumNarrowed
                        size: "sm"
                        kind: "ghost"
                        text: qsTr("Show all")
                        onClicked: { panel.forumFilter = "all"; panel.forumTag = "" }
                    }
                }
                delegate: Item {
                    id: threadRow
                    width: threadListView.width
                    height: listEntry.implicitHeight + AppTheme.spacing10 * 2

                    readonly property string rowSender: ShownNames.shown(
                        modelData.rootSender || "", modelData.rootSenderName || "")
                    readonly property string rowSenderId:
                        modelData.rootSender || ""
                    readonly property bool rowUnread: modelData.unread === true

                    function open() {
                        pane.thread.openThread(pane.roomId,
                                               modelData.rootEventId || "")
                    }

                    activeFocusOnTab: true
                    readonly property string rootId: modelData.rootEventId || ""
                    onActiveFocusChanged: {
                        if (activeFocus)
                            panel.keyboardThreadRow = rootId
                        else if (panel.keyboardThreadRow === rootId)
                            panel.keyboardThreadRow = ""
                    }
                    Accessible.role: Accessible.Button
                    Accessible.name: {
                        var parts = [threadRow.rowSender,
                                     modelData.rootPreview || "",
                                     modelData.replyCount >= 0
                                         ? qsTr("%n reply(s)", "",
                                                modelData.replyCount)
                                         : qsTr("Replies")]
                        if (threadRow.rowUnread)
                            parts.push(qsTr("Unread"))
                        return parts.filter(function(x) { return x.length > 0 })
                                    .join(", ")
                    }
                    Accessible.onPressAction: threadRow.open()
                    Keys.onReturnPressed: threadRow.open()
                    Keys.onEnterPressed: threadRow.open()
                    Keys.onSpacePressed: threadRow.open()
                    Keys.onUpPressed: panel.focusThreadRow(index - 1)
                    Keys.onDownPressed: panel.focusThreadRow(index + 1)

                    Rectangle {
                        anchors.fill: parent
                        anchors.leftMargin: AppTheme.spacing4
                        anchors.rightMargin: AppTheme.spacing4
                        radius: AppTheme.radiusMd
                        color: rowHover.hovered ? AppTheme.hover : "transparent"
                        border.width: threadRow.activeFocus ? 2 : 0
                        border.color: AppTheme.focusRing
                        HoverHandler { id: rowHover }
                        TapHandler { onTapped: threadRow.open() }
                    }

                    RowLayout {
                        id: listEntry
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: AppTheme.spacing12
                        anchors.rightMargin: AppTheme.spacing12
                        spacing: AppTheme.spacing10

                        Avatar {
                            Layout.alignment: Qt.AlignTop
                            size: 30
                            mxc: modelData.rootSenderAvatarMxc || ""
                            name: threadRow.rowSender
                            colorKey: threadRow.rowSenderId
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 1
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing6
                                Label {
                                    textFormat: Text.PlainText
                                    Layout.fillWidth: true
                                    text: threadRow.rowSender
                                    color: AppTheme.userColor(
                                        threadRow.rowSenderId)
                                    font.pixelSize:
                                        AppTheme.textBody
                                    font.weight: AppTheme.weightStrong
                                    elide: Label.ElideRight
                                }
                                Label {
                                    text: panel.activityLabel(
                                        modelData.latestTimestamp)
                                    color: AppTheme.textMuted
                                    font.pixelSize:
                                        AppTheme.textMeta
                                }
                                Rectangle {
                                    visible: threadRow.rowUnread
                                    Layout.preferredWidth: 8
                                    Layout.preferredHeight: 8
                                    Layout.alignment: Qt.AlignVCenter
                                    radius: 4
                                    color: AppTheme.unreadDot
                                    border.width: AppTheme.badgeDotRingWidth
                                    border.color: AppTheme.unreadDotRing
                                }
                            }
                            Label {
                                objectName: "forumThreadTitle"
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                text: modelData.title || modelData.rootPreview || ""
                                color: threadRow.rowUnread
                                       ? AppTheme.textPrimary
                                       : AppTheme.textSecondary
                                font.pixelSize:
                                    AppTheme.textBody
                                font.weight: threadRow.rowUnread
                                             ? AppTheme.weightStrong : Font.Normal
                                elide: Label.ElideRight
                                maximumLineCount: 1
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                visible: text.length > 0
                                text: modelData.preview || ""
                                color: AppTheme.textMuted
                                font.pixelSize:
                                    AppTheme.textMeta
                                elide: Label.ElideRight
                                maximumLineCount: 1
                            }
                            Label {
                                objectName: "forumThreadTags"
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                visible: (modelData.tags || []).length > 0
                                         || modelData.unanswered === true
                                text: (modelData.tags || []).map(function(t) { return "#" + t })
                                      .concat(modelData.unanswered === true
                                              ? [qsTr("No replies yet")] : [])
                                      .join(" · ")
                                color: AppTheme.accent
                                font.pixelSize:
                                    AppTheme.textMeta
                                elide: Label.ElideRight
                                maximumLineCount: 1
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                text: (modelData.replyCount >= 0
                                       ? qsTr("%n reply(s)", "",
                                              modelData.replyCount)
                                       : qsTr("Replies"))
                                      + ((modelData.latestPreview || "").length > 0
                                         ? " · " + ShownNames.shown(
                                               modelData.latestSender || "",
                                               modelData.latestSenderName || "")
                                           + ": " + modelData.latestPreview
                                         : "")
                                color: AppTheme.textMuted
                                font.pixelSize:
                                    AppTheme.textMeta
                                elide: Label.ElideRight
                                maximumLineCount: 1
                            }
                        }
                    }
                }
                footer: Column {
                    width: threadListView.width
                    height: !pane.thread.listEndReached ? implicitHeight : 0
                    topPadding: AppTheme.spacing6
                    bottomPadding: AppTheme.spacing6
                    spacing: AppTheme.spacing4
                    Label {
                        objectName: "threadSearchPartial"
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        visible: !pane.thread.listEndReached
                                 && panel.listSearch.trim().length > 0
                        text: qsTr("Older threads are not loaded yet.")
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        wrapMode: Text.Wrap
                    }
                    AppButton {
                        objectName: "threadListLoadMore"
                        anchors.horizontalCenter: parent.horizontalCenter
                        visible: !pane.thread.listEndReached
                        enabled: !pane.thread.listLoading
                        kind: "ghost"
                        size: "sm"
                        text: pane.thread.listLoading
                              ? qsTr("Loading…") : qsTr("Load more threads")
                        onClicked: pane.thread.paginateList()
                    }
                }
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            }
        }

        Rectangle {
            objectName: "threadRootHeader"
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.topMargin: AppTheme.spacing12
            visible: pane.thread.active
                     && pane.thread.state !== ThreadController.Failed
            implicitHeight: rootColumn.implicitHeight + AppTheme.spacing12 * 2
            clip: true
            radius: AppTheme.radiusMd
            readonly property bool navigationHighlighted:
                pane.thread.navigationHighlightEventId !== ""
                && pane.thread.navigationHighlightEventId
                   === (panel.rootData.eventId || "")
            // Colour, not width: animating the border width nudged the card's
            // content.
            border.color: navigationHighlighted ? AppTheme.accent
                                                : AppTheme.settingsDivider
            border.width: 1
            Behavior on border.color { ColorAnimation { duration: 120 } }
            color: AppTheme.surface
            ColumnLayout {
                id: rootColumn
                objectName: "threadRootColumn"
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: AppTheme.spacing12
                spacing: 4
                RowLayout {
                    id: rootHeaderRow
                    objectName: "threadRootHeaderRow"
                    Layout.fillWidth: true
                    Layout.maximumWidth: rootColumn.width
                    spacing: AppTheme.spacingS
                    visible: panel.rootData.loaded === true && !panel.rootCollapsed

                    readonly property real nameNatural:
                        Math.ceil(rootSenderName.implicitWidth) + 1
                    readonly property real coreWidth: 32 + nameNatural
                        + (panel.rootData.isEncrypted === true
                           ? rootLock.implicitWidth + spacing : 0)
                        + rootCollapseButton.implicitWidth
                        + 4 * spacing
                    readonly property bool showDate: rootColumn.width
                        >= coreWidth + openInRoomMeasure.implicitWidth
                           + rootDate.implicitWidth + spacing
                    readonly property bool compactOpen: rootColumn.width
                        < coreWidth + openInRoomMeasure.implicitWidth
                    AppButton {
                        id: openInRoomMeasure
                        visible: false
                        kind: "ghost"
                        size: "sm"
                        minWidth: 0
                        text: qsTr("Open in room")
                    }
                    Avatar {
                        size: 32
                        name: panel.rootShownSender
                        mxc: panel.rootData.senderAvatarMxc || ""
                        colorKey: panel.rootData.sender || ""
                    }
                    Label {
                        id: rootSenderName
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                        objectName: "threadRootSenderName"
                        elide: Text.ElideRight
                        text: panel.rootShownSender
                        color: AppTheme.userColor(panel.rootData.sender || "")
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        id: rootDate
                        objectName: "threadRootDate"
                        visible: rootHeaderRow.showDate
                        text: panel.rootData.timestamp
                              ? Qt.locale(AppLocale.name).toString(panel.rootData.timestamp, "d MMM")
                                + " " + Qt.formatTime(panel.rootData.timestamp,
                                                      app.settings.clockTimeFormat)
                              : ""
                        textFormat: Text.PlainText
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                    }
                    Icon {
                        id: rootLock
                        visible: panel.rootData.isEncrypted === true
                        name: "lock"
                        size: 12
                        color: AppTheme.textMuted
                    }
                    Item { Layout.fillWidth: true }
                    AppButton {
                        objectName: "threadOpenInRoomButton"
                        Layout.alignment: Qt.AlignVCenter
                        kind: "ghost"
                        size: "sm"
                        minWidth: 0
                        text: rootHeaderRow.compactOpen ? ""
                                                        : qsTr("Open in room")
                        iconName: rootHeaderRow.compactOpen ? "arrow_forward"
                                                            : ""
                        Accessible.name: qsTr("Open in room")
                        ToolTip.text: qsTr("Open in room")
                        ToolTip.visible: rootHeaderRow.compactOpen
                                         && (hovered || visualFocus)
                        ToolTip.delay: 500
                        onClicked: panel.openInRoomRequested(
                            panel.rootData.eventId || "")
                    }
                    IconButton {
                        id: rootCollapseButton
                        objectName: "threadRootCollapseButton"
                        Layout.alignment: Qt.AlignVCenter
                        size: "sm"
                        iconName: "expand_less"
                        Accessible.name: qsTr("Collapse thread root")
                        ToolTip.text: qsTr("Collapse thread root")
                        ToolTip.visible: hovered || visualFocus
                        ToolTip.delay: 500
                        onClicked: panel.setRootCollapsed(true)
                    }
                }
                RowLayout {
                    id: rootCollapsedRow
                    objectName: "threadRootCollapsedRow"
                    Layout.fillWidth: true
                    Layout.maximumWidth: rootColumn.width
                    spacing: AppTheme.spacingS
                    visible: panel.rootData.loaded === true && panel.rootCollapsed
                    Item {
                        objectName: "threadRootCollapsedLine"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        implicitHeight: collapsedLineRow.implicitHeight
                        HoverHandler { cursorShape: Qt.PointingHandCursor }
                        TapHandler {
                            gesturePolicy: TapHandler.WithinBounds
                            onTapped: panel.setRootCollapsed(false)
                        }
                        RowLayout {
                            id: collapsedLineRow
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: AppTheme.spacingS
                            Avatar {
                                size: 20
                                name: panel.rootShownSender
                                mxc: panel.rootData.senderAvatarMxc || ""
                                colorKey: panel.rootData.sender || ""
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "threadRootCollapsedSender"
                                Layout.minimumWidth: 0
                                Layout.maximumWidth: Math.min(Math.ceil(implicitWidth) + 1,
                                                              collapsedLineRow.width * 0.6)
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                                text: panel.rootShownSender
                                color: AppTheme.userColor(panel.rootData.sender || "")
                                font.pixelSize: AppTheme.textBody
                                font.weight: AppTheme.weightBold
                            }
                            // The rendered root with hidden spoilers masked,
                            // for the one-line view and the root's accessible name.
                            TextEdit {
                                id: rootLineSource
                                visible: false
                                textFormat: panel.rootIsPlaceholder
                                            ? Text.PlainText : Text.RichText
                                text: panel.rootIsPlaceholder
                                      ? panel.rootBodyText
                                      : panel.rootBodyHtml.replace(
                                            /(spoiler:toggle[^>]*><span[^>]*;color:[^>]*>)[\s\S]*?(<\/span><\/a>)/g,
                                            "$1\u2588\u2588\u2588$2")
                            }
                            Label {
                                objectName: "threadRootCollapsedBody"
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                // The body takes what the name leaves, not a share of it.
                                Layout.preferredWidth: 0
                                // Reading rootLineSource.text re-runs this
                                // when the document changes.
                                text: (rootLineSource.text, rootLineSource
                                       .getText(0, rootLineSource.length)
                                       .split(/[\n\u2028\u2029]/)[0])
                                font.italic: panel.rootData.redacted === true
                                             || panel.rootData.undecryptable === true
                                color: AppTheme.textMuted
                                font.pixelSize: AppTheme.textBody
                                wrapMode: Text.NoWrap
                                maximumLineCount: 1
                                elide: Text.ElideRight
                            }
                        }
                    }
                    IconButton {
                        objectName: "threadRootExpandButton"
                        Layout.alignment: Qt.AlignVCenter
                        size: "sm"
                        iconName: "expand_more"
                        Accessible.name: qsTr("Expand thread root")
                        ToolTip.text: qsTr("Expand thread root")
                        ToolTip.visible: hovered || visualFocus
                        ToolTip.delay: 500
                        onClicked: panel.setRootCollapsed(false)
                    }
                }
                Flickable {
                    id: rootBodyFlick
                    objectName: "threadRootBodyScroll"
                    Layout.fillWidth: true
                    Layout.maximumWidth: rootColumn.width
                    Layout.preferredHeight: Math.min(rootBody.implicitHeight,
                                                     panel.rootBodyMaxHeight)
                    visible: panel.rootData.loaded === true && !panel.rootCollapsed
                    contentWidth: width
                    contentHeight: rootBody.implicitHeight
                    // Not interactive: a Flickable steals the mouse drag the
                    // TextEdit needs for selection. Wheel and the bar still scroll.
                    interactive: false
                    boundsBehavior: Flickable.StopAtBounds
                    clip: true
                    DragHandler {
                        id: rootBodyTouchDrag
                        target: null
                        acceptedDevices: PointerDevice.TouchScreen
                        enabled: rootBodyFlick.contentHeight > rootBodyFlick.height
                        property real lastY: 0
                        onActiveChanged: lastY = 0
                        onTranslationChanged: {
                            var maxY = rootBodyFlick.contentHeight - rootBodyFlick.height
                            rootBodyFlick.contentY = Math.max(0, Math.min(
                                maxY, rootBodyFlick.contentY - (translation.y - lastY)))
                            lastY = translation.y
                        }
                    }
                    WheelHandler {
                        target: null
                        acceptedDevices: PointerDevice.AllDevices
                        enabled: rootBodyFlick.contentHeight > rootBodyFlick.height
                        onWheel: (event) => {
                            var dy = event.pixelDelta.y !== 0
                                     ? event.pixelDelta.y : event.angleDelta.y / 2
                            var maxY = rootBodyFlick.contentHeight - rootBodyFlick.height
                            rootBodyFlick.contentY = Math.max(
                                0, Math.min(maxY, rootBodyFlick.contentY - dy))
                        }
                    }
                    readonly property string shownRootId: panel.rootData.eventId || ""
                    onShownRootIdChanged: contentY = 0
                    TextEdit {
                        id: rootBody
                        objectName: "threadRootBody"
                        readOnly: true
                        selectByMouse: !panel.rootHasHiddenSpoiler
                        // Read-only TextEdit defaults this off; without it Shift+arrows cannot select.
                        selectByKeyboard: !panel.rootHasHiddenSpoiler
                        selectionColor: AppTheme.textSelection
                        selectedTextColor: AppTheme.text
                        textFormat: panel.rootIsPlaceholder ? Text.PlainText
                                                            : Text.RichText
                        width: rootBodyFlick.width
                        text: panel.rootIsPlaceholder ? panel.rootBodyText
                                                      : panel.rootBodyHtml
                        font.italic: panel.rootData.redacted === true
                                     || panel.rootData.undecryptable === true
                        color: (panel.rootData.redacted === true
                                || panel.rootData.undecryptable === true)
                               ? AppTheme.textMuted : AppTheme.text
                        font.pixelSize: AppTheme.textBody
                        wrapMode: Text.Wrap
                        Keys.onPressed: (event) => {
                            if (!event.matches(StandardKey.Copy))
                                return
                            if (rootBody.selectedText.length > 0) {
                                rootBody.copy()
                                if (typeof app !== "undefined"
                                        && typeof app.noteClipboardCopy === "function")
                                    app.noteClipboardCopy()
                                event.accepted = true
                            } else {
                                event.accepted = panel.copySelectedMessages(event)
                            }
                        }
                        // The masked rendering, so a hidden spoiler is not read aloud.
                        Accessible.name: panel.rootIsPlaceholder ? panel.rootBodyText
                            : (rootLineSource.text, rootLineSource
                               .getText(0, rootLineSource.length)
                               .replace(/\u2588\u2588\u2588/g, qsTr("[spoiler]")))
                        // Qt shows the pointing hand only while linkHovered
                        // is connected.
                        onLinkHovered: function(link) {}
                        onLinkActivated: function(link) {
                            panel.openRootLink(link)
                        }
                        TapHandler {
                            acceptedButtons: Qt.RightButton
                            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                            onTapped: (eventPoint) => {
                                var pos = eventPoint.position
                                var link = rootBody.linkAt(pos.x, pos.y)
                                if (LinkLogic.target(link) === "")
                                    return
                                rootLinkMenu.link = link
                                rootLinkMenu.linkText = LinkLogic.textAt(
                                    rootBody, pos.x, pos.y)
                                var p = rootBody.mapToItem(
                                    Overlay.overlay, pos.x, pos.y)
                                rootLinkMenu.popup(Overlay.overlay, p.x, p.y)
                            }
                        }
                        MessageLinkMenu {
                            id: rootLinkMenu
                            onOpenRequested: (link) => panel.openRootLink(link)
                            onCopyRequested: (text) => panel.copyInlineCode(text)
                        }
                        QuoteBars {
                            id: rootQuotes
                            document: rootBody.textDocument
                        }
                        Repeater {
                            model: rootQuotes.bars
                            Rectangle {
                                x: modelData.x
                                y: modelData.y
                                width: 3
                                height: modelData.height
                                color: modelData.color
                            }
                        }
                    }
                    ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                }
                Label {
                    objectName: "threadRootMissing"
                    visible: panel.rootData.loaded !== true
                    text: panel.rootData.pending === true
                          ? qsTr("Loading the original message…")
                          : qsTr("The original message is unavailable.")
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                    font.italic: true
                }
            }
        }

        // Vertical splitter between the root card and the replies.
        Item {
            id: rootResizeHandle
            objectName: "threadRootResizeHandle"
            Layout.fillWidth: true
            Layout.preferredHeight: AppTheme.scaled(10)
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            visible: pane.thread.active
                     && pane.thread.state === ThreadController.Ready
                     && panel.rootData.loaded === true && !panel.rootCollapsed
            activeFocusOnTab: visible
            Accessible.role: Accessible.Separator
            Accessible.name: qsTr("Resize the thread root")
            HoverHandler {
                id: rootResizeHover
                cursorShape: Qt.SplitVCursor
            }
            DragHandler {
                id: rootResizeDrag
                target: null
                grabPermissions: PointerHandler.CanTakeOverFromItems
                                 | PointerHandler.CanTakeOverFromHandlersOfDifferentType
                property real pressHeight: -1
                onActiveChanged:
                    pressHeight = active ? panel.rootBodyDrawnHeight : -1
                onTranslationChanged: {
                    if (!active || pressHeight < 0)
                        return
                    panel.applyRootBodyHeight(pressHeight + activeTranslation.y)
                }
            }
            TapHandler {
                acceptedButtons: Qt.LeftButton
                onDoubleTapped:
                    app.settings.threadRootBodyHeight =
                        app.settings.threadRootBodyHeightDefault
            }
            Keys.onPressed: (event) => {
                var step = AppTheme.scaled(24)
                if (event.key === Qt.Key_Up) {
                    panel.applyRootBodyHeight(panel.rootBodyDrawnHeight - step)
                } else if (event.key === Qt.Key_Down) {
                    panel.applyRootBodyHeight(panel.rootBodyDrawnHeight + step)
                } else if (event.key === Qt.Key_Home) {
                    panel.applyRootBodyHeight(panel.rootBodyHeightFloor)
                } else if (event.key === Qt.Key_End) {
                    panel.applyRootBodyHeight(panel.rootBodyHeightCeiling)
                } else {
                    return
                }
                event.accepted = true
            }
            Rectangle {
                objectName: "threadRootResizeLine"
                y: (parent.height - height) / 2
                width: parent.width
                height: 1
                color: rootResizeDrag.active ? AppTheme.accent
                     : rootResizeHover.hovered ? AppTheme.borderStrong
                                               : AppTheme.border
                Behavior on color { ColorAnimation { duration: 90 } }
            }
            Rectangle {
                objectName: "threadRootResizeFocusRing"
                visible: rootResizeHandle.activeFocus
                anchors.fill: parent
                color: "transparent"
                border.width: 1
                border.color: AppTheme.focusRing
            }
        }

        RowLayout {
            objectName: "threadReplyDivider"
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing16
            Layout.rightMargin: AppTheme.spacing16
            Layout.topMargin: AppTheme.spacing8
            Layout.bottomMargin: AppTheme.spacing4
            visible: pane.thread.active
                     && pane.thread.state === ThreadController.Ready
                     && pane.thread.replyCount > 0
            spacing: AppTheme.spacing8
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: 1
                color: AppTheme.border
            }
            Label {
                objectName: "threadReplyCountLabel"
                readonly property int replies: pane.thread.exactReplyCount >= 0
                    ? pane.thread.replyCount : -1
                text: replies >= 0
                    ? qsTr("%n reply(s)", "replies in the open thread", replies)
                    : qsTr("Replies")
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
            }
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: 1
                color: AppTheme.border
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: pane.thread.active

            Column {
                anchors.centerIn: parent
                spacing: AppTheme.spacingS
                visible: pane.thread.state === ThreadController.Opening
                AppBusyIndicator {
                    size: 22
                    running: visible
                    anchors.horizontalCenter: parent.horizontalCenter
                }
                Label {
                    text: qsTr("Loading thread…")
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                }
            }

            Column {
                anchors.centerIn: parent
                spacing: AppTheme.spacingS
                visible: pane.thread.state === ThreadController.Failed
                width: parent.width - AppTheme.spacingM * 4
                Label {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: pane.thread.failureCategory === "unknown_root"
                          ? qsTr("This thread's first message is no longer available.")
                          : qsTr("The thread could not be loaded.")
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textSubtitle
                    font.weight: AppTheme.weightStrong
                    wrapMode: Text.Wrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                }
                AppButton {
                    objectName: "threadRetryButton"
                    anchors.horizontalCenter: parent.horizontalCenter
                    size: "sm"
                    minWidth: 0
                    text: qsTr("Retry")
                    onClicked: pane.thread.openThread(pane.thread.roomId,
                                                     pane.thread.rootEventId)
                }
            }

            RowLayout {
                id: threadSearchRow
                objectName: "threadReplySearchRow"
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: AppTheme.spacing12
                anchors.rightMargin: AppTheme.spacing12
                visible: panel.threadSearchOpen
                         && pane.thread.state === ThreadController.Ready
                height: visible ? implicitHeight : 0
                AppTextField {
                    id: threadSearchField
                    storm: true
                    objectName: "threadReplySearchField"
                    Layout.fillWidth: true
                    searchIcon: true
                    clearButton: true
                    placeholderText: qsTr("Search replies")
                    Accessible.name: qsTr("Search replies in this thread")
                    onTextChanged: panel.threadSearchQuery = text
                    // The window's Escape would close the whole thread.
                    Keys.onShortcutOverride: (event) => {
                        event.accepted = event.key === Qt.Key_Escape
                    }
                    Keys.onEscapePressed: panel.toggleThreadSearch()
                }
                IconButton {
                    iconName: "close"
                    Accessible.name: qsTr("Clear thread search")
                    onClicked: panel.toggleThreadSearch()
                }
            }

            Label {
                anchors.centerIn: parent
                visible: pane.thread.state === ThreadController.Ready
                         && replyList.count <= 1
                text: qsTr("No replies yet. Start the conversation below.")
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
            }

            ListView {
                id: replyList
                objectName: "threadReplyList"
                onWidthChanged: if (pane.thread.traceEnabled)
                                    layoutTraceDebounce.restart()
                onHeightChanged: {
                    if (pane.thread.traceEnabled)
                        layoutTraceDebounce.restart()
                    // A banner opening below the list shrinks it from the
                    // bottom; a reader at the end stays at the end.
                    if (followLatest && count > 0 && !moving)
                        queueEndPin()
                }
                anchors.top: threadSearchRow.bottom
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                visible: pane.thread.state === ThreadController.Ready
                clip: true
                spacing: 0
                model: pane.thread.model
                topMargin: AppTheme.spacingS
                bottomMargin: AppTheme.spacingS
                leftMargin: AppTheme.spacing12
                rightMargin: AppTheme.spacing12

                property var timelineModel: pane.thread.model
                property string suppressRootEventId: pane.thread.rootEventId
                property string threadSearchQuery: panel.threadSearchQuery
                property bool readOnlyContext: panel.threadPostBlocked
                property bool threadContext: true
                property string pinnedActionsKey: ""
                property bool emojiPickerOpen: false
                // Required by MessageDelegate, which writes and reads
                // timelineView.hoveredActionsKey; without it the hover toolbar
                // never appears here.
                property string hoveredActionsKey: ""
                readonly property bool rowHoverSuspended:
                    threadDragSelection.dragging && threadDragSelection.active
                onRowHoverSuspendedChanged: {
                    if (rowHoverSuspended)
                        hoveredActionsKey = ""
                }
                property var openRowMenu: null
                property string transientInteractionOwner: ""
                function claimTransientInteraction(owner) {
                    if (!owner || owner.length === 0)
                        return
                    hoveredActionsKey = ""
                    pinnedActionsKey = ""
                    transientInteractionOwner = owner
                }
                function releaseTransientInteraction(owner, fallback) {
                    if (transientInteractionOwner !== owner)
                        return
                    transientInteractionOwner = fallback ? fallback : ""
                }
                onHoveredActionsKeyChanged: {
                    if (transientInteractionOwner !== ""
                        && hoveredActionsKey !== "")
                        hoveredActionsKey = ""
                }
                property bool roomEncrypted:
                    panel.panelRoom && panel.panelRoom.encrypted === true
                property string roomJoinRule:
                    panel.panelRoom ? (panel.panelRoom.joinRule || "") : ""
                function stateGroupExpanded(groupId) { return true }
                function toggleStateGroup(groupId) {}
                // Keeps the row's top edge where the reader sees it while
                // `change` resizes the row, or brings it back on screen.
                // `opening` leaves a top edge above the screen where it is; a row
                // that ends above the screen keeps its bottom edge instead.
                function resizeRow(item, change, opening) {
                    pane.threadScroll.cancel()
                    threadSelectionHold.cancel()
                    var recapture = anchorStableId !== ""
                    var gone = opening === true && item.y + item.height <= contentY
                    var below = gone ? item.y + item.height - contentY
                              : opening ? item.y - contentY
                              : Math.max(0, item.y - contentY)
                    followLatest = false
                    change()
                    forceLayout()
                    contentY = Math.max(wheelMinY(), Math.min(wheelMaxY(),
                        (gone ? item.y + item.height : item.y) - below))
                    followLatest = atBottomEdge()
                    if (recapture)
                        captureAnchor()
                    panel.saveThreadScrollPosition()
                }
                property var openImage: panel.openImage
                property var openArtwork: panel.openArtwork
                property var saveMedia: panel.saveMedia
                property string downloadSurface: "thread"
                property var openReactionPicker: function(eventId, point, expanded) {
                    if (!eventId || eventId.length === 0)
                        return
                    threadReactionPicker.targetEventId = eventId
                    threadReactionPicker.targetTimelineId = pane.thread.model.roomId
                    threadReactionPicker.anchorPoint = point
                    threadReactionPicker.openExpanded = expanded === true
                    threadReactionPicker.open()
                }
                property var openSenderProfile: function(member, anchor) {
                    threadSenderProfile.openFor(member, anchor)
                }
                property var copySelectedMessages: panel.copySelectedMessages
                property var openReceiptList: function(readers, totalOthers,
                                                       point, eventId) {
                    if (panel.openReceiptList)
                        panel.openReceiptList(pane.thread.model, readers,
                                              totalOthers, point, eventId)
                }
                property string navigationHighlightEventId:
                    pane.thread.navigationHighlightEventId
                property string replySelectionTarget: ""
                property var navigateToEvent: function(eventId, selectTarget) {
                    replySelectionTarget = selectTarget === true && eventId !== pane.thread.rootEventId
                        ? eventId : ""
                    pane.thread.navigateToEvent(eventId || "")
                }
                property bool landedSinceRestore: false
                function positionAtNavigationRow(row) {
                    if (row < 0 || row >= count)
                        return
                    landedSinceRestore = true
                    followLatest = false
                    pane.threadScroll.cancel()
                    anchorStableId = ""
                    if (!itemAtIndex(row))
                        positionViewAtIndex(row, ListView.Center)
                    var item = itemAtIndex(row)
                    if (item && item.foldable) {
                        item.openFoldForJump(false)
                        forceLayout()
                        positionViewAtIndex(row, ListView.Beginning)
                    } else {
                        positionViewAtIndex(row, ListView.Center)
                    }
                    followLatest = atBottomEdge()
                    panel.saveThreadScrollPosition()
                }

                function wheelMinY() { return originY - topMargin }
                function wheelMaxY() {
                    var maxY = originY + contentHeight + bottomMargin - height
                    var minY = wheelMinY()
                    return maxY < minY ? minY : maxY
                }
                property bool wheelTowardsOlder: false
                function afterWheelSettled(towardsOlder) {
                    // An upward move that stops inside the follow slack has still left the end.
                    followLatest = towardsOlder === true ? contentY >= wheelMaxY() - 0.5
                                                         : atBottomEdge()
                    if (followLatest)
                        pane.thread.markRead()
                    if (contentY - originY < height * 0.5)
                        pane.thread.model.requestOlder()
                    panel.saveThreadScrollPosition()
                }
                WheelHandler {
                    objectName: "threadWheelHandler"
                    target: null
                    acceptedDevices: PointerDevice.Mouse
                                     | PointerDevice.TouchPad
                    onWheel: (event) => {
                        threadSelectionHold.cancel()
                        var minY = replyList.wheelMinY()
                        var maxY = replyList.wheelMaxY()
                        if (maxY <= minY
                                && (event.angleDelta.y > 0
                                    || event.pixelDelta.y > 0))
                            pane.thread.model.requestOlder()
                        var continuousSource = event.phase !== Qt.NoScrollPhase
                        if (event.pixelDelta.y !== 0
                                || (continuousSource && event.angleDelta.y !== 0)) {
                            pane.threadScroll.cancel()
                            var upward = event.pixelDelta.y > 0
                                    || (continuousSource && event.angleDelta.y > 0)
                            if (upward)
                                replyList.followLatest = false
                            replyList.contentY = pane.threadScroll.pixelTargetY(
                                event.pixelDelta.y, replyList.contentY,
                                minY, maxY)
                            replyList.afterWheelSettled(upward)
                        } else if (event.angleDelta.y !== 0) {
                            replyList.wheelTowardsOlder = event.angleDelta.y > 0
                            if (event.angleDelta.y > 0)
                                replyList.followLatest = false
                            pane.threadScroll.wheelNotch(
                                event.angleDelta.y, replyList.contentY,
                                minY, maxY, replyList.height)
                        }
                        event.accepted = true
                    }
                }
                Connections {
                    target: pane.threadScroll
                    function onWheelPositionChanged(y) {
                        var lo = replyList.wheelMinY()
                        var hi = replyList.wheelMaxY()
                        var clamped = y < lo ? lo : (y > hi ? hi : y)
                        replyList.contentY = clamped
                        if (clamped !== y)
                            pane.threadScroll.notifyBoundReached(clamped)
                    }
                    function onWheelMotionSettled() {
                        replyList.afterWheelSettled(replyList.wheelTowardsOlder)
                    }
                }
                Component.onDestruction: pane.threadScroll.cancel()

                function keyboardPage(direction) {
                    var lo = wheelMinY()
                    var hi = wheelMaxY()
                    var target = contentY + direction * height * 0.9
                    target = target < lo ? lo : (target > hi ? hi : target)
                    wheelTowardsOlder = direction < 0
                    pane.threadScroll.animateTo(target, contentY, lo, hi, height)
                    if (direction < 0) {
                        followLatest = false
                        if (hi <= lo)
                            pane.thread.model.requestOlder()
                    }
                }
                function runKeyAction(actionId) {
                    switch (actionId) {
                    case "timeline.pageUp":      keyboardPage(-1); return true
                    case "timeline.pageDown":    keyboardPage(1); return true
                    case "timeline.jumpToStart":
                        pane.threadScroll.cancel()
                        followLatest = false
                        contentY = wheelMinY()
                        afterWheelSettled()
                        return true
                    case "timeline.jumpToEnd":
                        pane.threadScroll.cancel()
                        contentY = wheelMaxY()
                        afterWheelSettled()
                        return true
                    }
                    return false
                }
                activeFocusOnTab: true

                property string selectedEventId: ""
                property string rangeAnchorEventId: ""
                property bool extendingRange: false
                onSelectedEventIdChanged: {
                    replySelectionTarget = ""
                    if (!extendingRange)
                        rangeAnchorEventId = ""
                }
                property Item dragSelection: threadDragSelection
                readonly property color rowGround: panel.color
                readonly property real foldViewHeight:
                    panel.height - AppTheme.headerBandHeight - AppTheme.scaled(64)
                property Item selectionHold: threadSelectionHold
                interactive: !threadDragSelection.holdsView
                function dragRowAt(scenePoint, towardDown) {
                    if (count <= 0)
                        return null
                    var p = contentItem.mapFromItem(null, scenePoint.x, scenePoint.y)
                    var row = indexAt(width / 2, p.y)
                    var item = row >= 0 ? itemAtIndex(row) : null
                    if (item && item.visible && item.height > 0) {
                        if (towardDown === false && item.messageTopSpacing > 0) {
                            var localY = item.mapFromItem(null, scenePoint.x,
                                                          scenePoint.y).y
                            if (localY >= 0 && localY < item.messageTopSpacing) {
                                for (var prev = row - 1; prev >= 0; --prev) {
                                    var prevItem = itemAtIndex(prev)
                                    if (!prevItem)
                                        break
                                    if (prevItem.visible && prevItem.height > 0)
                                        return { item: prevItem, row: prev }
                                }
                            }
                        }
                        return { item: item, row: row }
                    }
                    var above = null
                    var below = null
                    var children = contentItem.children
                    for (var i = 0; i < children.length; ++i) {
                        var child = children[i]
                        if (!child || !child.visible || child.height <= 0
                                || typeof child.applyDragSelection !== "function")
                            continue
                        if (p.y >= child.y && p.y < child.y + child.height) {
                            var directRow = indexAt(child.x + child.width / 2,
                                                    child.y + child.height / 2)
                            if (directRow >= 0)
                                return { item: child, row: directRow }
                        }
                        if (child.y + child.height <= p.y) {
                            if (!above
                                    || child.y + child.height
                                       > above.y + above.height)
                                above = child
                        } else if (child.y >= p.y) {
                            if (!below || child.y < below.y)
                                below = child
                        }
                    }
                    var chosen = null
                    if (above && below) {
                        if (towardDown === true)
                            chosen = below
                        else if (towardDown === false)
                            chosen = above
                        else
                            chosen = (below.y - p.y)
                                     < (p.y - (above.y + above.height))
                                     ? below : above
                    } else {
                        chosen = below || above
                    }
                    if (!chosen)
                        return null
                    var chosenRow = indexAt(chosen.x + chosen.width / 2,
                                            chosen.y + chosen.height / 2)
                    return chosenRow >= 0
                           ? { item: chosen, row: chosenRow } : null
                }
                function dragScrollBy(dy, starting) {
                    if (starting)
                        pane.threadScroll.cancel()
                    var lo = originY - topMargin
                    var hi = originY + contentHeight + bottomMargin - height
                    if (hi <= lo)
                        return
                    contentY = Math.max(lo, Math.min(hi, contentY + dy))
                    followLatest = atBottomEdge()
                    if (contentY - originY < height * 0.5)
                        pane.thread.model.requestOlder()
                }
                readonly property var messageRangeIds:
                    rangeAnchorEventId !== "" && selectedEventId !== ""
                    ? pane.thread.model.messageIdsBetween(rangeAnchorEventId,
                                                         selectedEventId)
                    : []
                function setRangeEnd(move) {
                    var anchor = rangeAnchorEventId !== ""
                               ? rangeAnchorEventId : selectedEventId
                    extendingRange = true
                    move()
                    extendingRange = false
                    rangeAnchorEventId = selectedEventId !== "" ? anchor : ""
                }
                // The view is a focus scope and hands its focus to the current
                // row, which would then draw its own focus ring beside the
                // selection outline.
                function takeSelectionFocus() {
                    forceActiveFocus()
                    var held = Window.activeFocusItem
                    if (held && held !== replyList)
                        held.focus = false
                }
                function extendMessageRangeTo(eventId) {
                    if (navigableEventAt(rowForEvent(eventId)) === "")
                        return
                    takeSelectionFocus()
                    setRangeEnd(function() { selectedEventId = eventId })
                }
                function leaveTextSelection() {
                    threadDragSelection.clear()
                    panel.focusComposer()
                }
                property bool outlineWithoutFocus: false
                onActiveFocusChanged: outlineWithoutFocus = false
                readonly property string keyboardSelectedEventId:
                    activeFocus || outlineWithoutFocus ? selectedEventId : ""
                function navigableEventAt(row) {
                    var item = row >= 0 ? itemAtIndex(row) : null
                    if (!item || item.height <= 0 || !item.replyEligible)
                        return ""
                    return pane.thread.model.eventIdAt(row)
                }
                function rowForEvent(eventId) {
                    if (eventId === "")
                        return -1
                    for (var row = 0; row < count; ++row)
                        if (pane.thread.model.eventIdAt(row) === eventId)
                            return row
                    return -1
                }
                function selectVisibleMessage(newest) {
                    var first = Math.max(0, indexAt(width / 2, contentY + 1))
                    var last = indexAt(width / 2, contentY + height - 1)
                    if (last < 0)
                        last = count - 1
                    var candidate = ""
                    for (var row = first; row <= last; ++row) {
                        var id = navigableEventAt(row)
                        if (id === "")
                            continue
                        candidate = id
                        if (!newest)
                            break
                    }
                    selectedEventId = candidate
                    return candidate !== ""
                }
                function stepSelectedMessage(direction) {
                    var row = rowForEvent(selectedEventId)
                    if (row < 0)
                        return selectVisibleMessage(direction > 0)
                    for (var next = row + direction;
                         next >= 0 && next < count; next += direction) {
                        positionViewAtIndex(next, ListView.Contain)
                        var id = navigableEventAt(next)
                        if (id !== "") {
                            selectedEventId = id
                            return true
                        }
                    }
                    if (direction < 0 && pane.thread.model.canPaginate)
                        pane.thread.model.requestOlder()
                    return false
                }
                function enterMessageSelection(latest) {
                    takeSelectionFocus()
                    if (latest) {
                        positionViewAtEnd()
                        return selectVisibleMessage(true)
                    }
                    var row = rowForEvent(selectedEventId)
                    if (row >= 0) {
                        positionViewAtIndex(row, ListView.Contain)
                        return true
                    }
                    return selectVisibleMessage(true)
                }
                function runNavigationAction(action) {
                    switch (action) {
                    case "timeline.olderMessage":
                        if (selectedEventId === "") {
                            positionViewAtEnd()
                            selectVisibleMessage(true)
                        } else
                            stepSelectedMessage(-1)
                        break
                    case "timeline.newerMessage": stepSelectedMessage(1); break
                    case "timeline.extendSelectionOlder":
                        setRangeEnd(function() { stepSelectedMessage(-1) })
                        break
                    case "timeline.extendSelectionNewer":
                        setRangeEnd(function() { stepSelectedMessage(1) })
                        break
                    case "timeline.halfPageUp":
                        contentY = Math.max(originY - topMargin,
                                            contentY - height * 0.5)
                        break
                    case "timeline.halfPageDown":
                        contentY = Math.min(
                            originY + contentHeight + bottomMargin - height,
                            contentY + height * 0.5)
                        break
                    case "timeline.reply":
                        if (navigableEventAt(rowForEvent(selectedEventId)) === ""
                                || panel.threadPostBlocked)
                            return true
                        pane.thread.beginReply(selectedEventId)
                        panel.focusComposer()
                        break
                    case "timeline.forwardMessage":
                    case "timeline.jumpToRepliedMessage":
                    case "timeline.showReplies":
                    case "timeline.deleteMessage":
                    case "timeline.saveMessage":
                    case "timeline.reactToMessage":
                    case "timeline.copyMessageText":
                    case "timeline.copyMessageLink":
                    case "timeline.quoteMessage":
                    case "timeline.copyMessages":
                        if (action === "timeline.forwardMessage") {
                            const ids = pane.thread.model.forwardIdsBetween(
                                rangeAnchorEventId, selectedEventId)
                            if (ids.length > 1) {
                                panel.forwardRangeRequested(ids)
                                break
                            }
                        }
                        var selected = rowForEvent(selectedEventId)
                        var rowItem = selected >= 0 ? itemAtIndex(selected) : null
                        if (rowItem && rowItem.runSelectionAction)
                            rowItem.runSelectionAction(action)
                        break
                    default: return false
                    }
                    return true
                }
                Keys.onShortcutOverride: (event) => {
                    if (app.forward.selecting && app.forward.selectedCount > 0
                            && app.forward.sourceRoomId === pane.roomId
                            && event.matches(StandardKey.Copy))
                        return
                    var action = activeFocus
                                 ? app.shortcuts.messageSelectionActionForKey(
                                       event.key, event.modifiers) : ""
                    // With nothing selected, Ctrl+C is not this view's copy
                    // key: leave it for a window shortcut such as thread.close.
                    if ((action !== ""
                            && action !== "thread.targetSelectedMessage"
                            && !(action === "timeline.copyMessageText"
                                 && selectedEventId === ""))
                            || (threadDragSelection.active
                                && (event.matches(StandardKey.Copy)
                                    || event.key === Qt.Key_Escape)))
                        event.accepted = true
                }
                Keys.onPressed: (event) => {
                    if (app.forward.selecting && app.forward.selectedCount > 0
                            && app.forward.sourceRoomId === pane.roomId
                            && event.matches(StandardKey.Copy)) {
                        event.accepted = false
                        return
                    }
                    if (threadDragSelection.active && event.matches(StandardKey.Copy)) {
                        threadDragSelection.copy(app.settings.clockTimeFormat)
                        event.accepted = true
                        return
                    }
                    if (threadDragSelection.active && event.key === Qt.Key_Escape) {
                        threadDragSelection.clear()
                        event.accepted = true
                        return
                    }
                    var action = app.shortcuts.messageSelectionActionForKey(
                        event.key, event.modifiers)
                    if (action !== "" && runNavigationAction(action)) {
                        event.accepted = true
                        return
                    }
                    var keyAction = app.shortcuts.timelineActionForKey(
                        event.key, event.modifiers)
                    if (keyAction !== "" && runKeyAction(keyAction))
                        event.accepted = true
                    else
                        event.accepted = false
                }

                property string anchorStableId: ""
                property real anchorOffset: 0
                property real anchorContentHeight: 0
                property real anchorItemY: 0
                function captureAnchor() {
                    var row = indexAt(width / 2, contentY + topMargin + 1)
                    if (row < 0) { anchorStableId = ""; return }
                    var it = itemAtIndex(row)
                    for (var probe = row; probe < count; ++probe) {
                        var candidate = itemAtIndex(probe)
                        if (!candidate)
                            break
                        if (!candidate.isStateActivity
                                && !candidate.isVirtualRow) {
                            row = probe
                            it = candidate
                            break
                        }
                    }
                    anchorStableId = pane.thread.model.stableIdAt(row)
                    anchorOffset = it ? (contentY - it.y) : 0
                    anchorContentHeight = contentHeight
                    anchorItemY = it ? it.y : 0
                }
                function restoreCapturedAnchor() {
                    if (anchorStableId === "" || followLatest) {
                        anchorStableId = ""
                        return
                    }
                    var beforeY = contentY
                    var gliding = pane.threadScroll.motionActive
                    var newRow = pane.thread.model.rowForStableId(anchorStableId)
                    if (newRow < 0) {
                        var delta = contentHeight - anchorContentHeight
                        if (delta > 0) {
                            contentY += delta
                            if (gliding)
                                pane.threadScroll.translateActiveMotion(delta)
                        }
                        anchorStableId = ""
                        return
                    }
                    positionViewAtIndex(newRow, ListView.Beginning)
                    var it = itemAtIndex(newRow)
                    if (it) {
                        var shift = it.y - anchorItemY
                        contentY = beforeY + shift
                        if (gliding)
                            pane.threadScroll.translateActiveMotion(shift)
                    } else {
                        contentY = beforeY
                    }
                    anchorStableId = ""
                }
                Connections {
                    target: pane.thread.model
                    property bool wasPaginating: false
                    function onPaginationChanged() {
                        var busy = pane.thread.model.paginating
                        if (busy && !wasPaginating && !replyList.followLatest)
                            replyList.captureAnchor()
                        if (wasPaginating && !busy) {
                            if (pane.thread.model.paginationFailed)
                                replyList.anchorStableId = ""
                            else
                                Qt.callLater(replyList.restoreCapturedAnchor)
                        }
                        wasPaginating = busy
                    }
                }

                property bool followLatest: true
                readonly property real bottomFollowSlack: 8
                function atBottomEdge() {
                    return atYEnd
                           || (contentY + height
                               >= originY + contentHeight - bottomFollowSlack)
                }
                function scrollToEndDeferredIfFollowing() {
                    if (followLatest && count > 0) {
                        Qt.callLater(function() {
                            if (replyList.followLatest)
                                replyList.positionViewAtEnd()
                        })
                        pane.thread.markRead()
                    }
                }
                onContentYChanged: {
                    if (openRowMenu) {
                        var stale = openRowMenu
                        openRowMenu = null
                        stale.close()
                    }
                }
                onMovementEnded: {
                    followLatest = atBottomEdge()
                    if (followLatest)
                        pane.thread.markRead()
                    if (contentY - originY < height * 0.5)
                        pane.thread.model.requestOlder()
                    panel.saveThreadScrollPosition()
                }
                Component.onCompleted: scrollToEndDeferredIfFollowing()
                property int unseenReplies: 0
                property string newestSeenId: ""
                function noteNewestReply() {
                    var n = pane.thread.model.count
                    var id = n > 0 ? pane.thread.model.stableIdAt(n - 1) : ""
                    if (followLatest || newestSeenId === "") {
                        newestSeenId = id
                        unseenReplies = 0
                        return
                    }
                    if (id === "" || id === newestSeenId)
                        return
                    var seenRow = pane.thread.model.rowForStableId(newestSeenId)
                    unseenReplies += seenRow >= 0 ? Math.max(1, n - 1 - seenRow) : 1
                    newestSeenId = id
                }
                onFollowLatestChanged: noteNewestReply()
                property bool endPinQueued: false
                property real lastContentHeight: 0
                onContentHeightChanged: {
                    var previous = lastContentHeight
                    lastContentHeight = contentHeight
                    var wasAtEnd = contentY + height
                                   >= originY + previous - bottomFollowSlack
                    if (!followLatest || !wasAtEnd || count <= 0 || moving
                            || dragging || flicking
                            || pane.threadScroll.motionActive)
                        return
                    queueEndPin()
                }
                function queueEndPin() {
                    if (endPinQueued)
                        return
                    endPinQueued = true
                    Qt.callLater(function() {
                        replyList.endPinQueued = false
                        if (replyList.followLatest && !replyList.moving
                                && !pane.threadScroll.motionActive)
                            replyList.pinToEnd()
                    })
                }
                property int endSettleTries: 0
                property int endStableTicks: 0
                // Not positionViewAtEnd(): it rebuilds every delegate while the last is unbuilt,
                // and rows that size themselves after creation then move the end on every re-pin.
                function followEnd() {
                    if (count <= 0)
                        return
                    if (itemAtIndex(count - 1)) {
                        contentY = wheelMaxY()
                        return
                    }
                    for (var i = count - 2; i >= 0; --i) {
                        var built = itemAtIndex(i)
                        if (built) {
                            contentY = Math.max(contentY, built.y + built.height - height)
                            return
                        }
                    }
                    positionViewAtEnd()
                }
                // ListView keeps the first built row's top when it resizes. A row built tall
                // above the end then shrinks, drags the rows below out of the cache buffer and
                // is rebuilt tall. Moving the first row keeps the rows below where they are.
                function holdRowsBelow(row, index, shrank) {
                    if (height <= 0 || itemAtIndex(index) !== row)
                        return
                    var atEnd = followLatest && !moving && !pane.threadScroll.motionActive
                                && itemAtIndex(count - 1) !== null && atBottomEdge()
                    if (!atEnd && (!shrank || row.y >= contentY))
                        return
                    var total = row.height
                    var item = null
                    for (var below = index + 1;
                         (item = itemAtIndex(below)) !== null
                         && (atEnd || item.y < contentY); ++below)
                        total += item.height
                    if (!atEnd && item === null)
                        return
                    var edge = atEnd ? contentY + height - bottomMargin : item.y
                    var first = row
                    var above = index - 1
                    for (; (item = itemAtIndex(above)) !== null; --above) {
                        total += item.height
                        first = item
                    }
                    if (atEnd && above < 0 && total + topMargin + bottomMargin <= height)
                        return
                    first.y = edge - total
                }
                function pinToEnd() {
                    followEnd()
                    endSettleTries = 0
                    endStableTicks = 0
                    endSettle.restart()
                }
                Timer {
                    id: endSettle
                    objectName: "threadEndSettleTimer"
                    interval: 16
                    repeat: true
                    onTriggered: {
                        if (!replyList.followLatest || replyList.moving
                                || pane.threadScroll.motionActive
                                || replyList.count <= 0) {
                            stop()
                            return
                        }
                        if (replyList.atBottomEdge()) {
                            replyList.endStableTicks += 1
                            if (replyList.endStableTicks >= 2)
                                stop()
                            return
                        }
                        replyList.endStableTicks = 0
                        replyList.followEnd()
                        replyList.endSettleTries += 1
                        if (replyList.endSettleTries >= 12)
                            stop()
                    }
                }

                delegate: MessageDelegate {
                    id: replyRow
                    pane: panel.pane
                    property real lastRowHeight: 0
                    onHeightChanged: {
                        var shrank = height < lastRowHeight
                        lastRowHeight = height
                        replyList.holdRowsBelow(replyRow, index, shrank)
                    }
                    width: {
                        var available = ListView.view
                                      ? ListView.view.width
                                        - AppTheme.spacing12 * 2 : 0
                        return available > 0 ? available : 316
                    }
                }

                header: Item {
                    width: replyList.width
                    height: pane.thread.model.paginating ? 28 : 0
                    Row {
                        anchors.centerIn: parent
                        spacing: 6
                        visible: pane.thread.model.paginating
                        AppBusyIndicator {
                            size: 14
                            running: visible
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Label {
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Loading older replies…")
                            color: AppTheme.textMuted
                            font.pixelSize: AppTheme.textMeta
                        }
                    }
                }

                ScrollBar.vertical: AppScrollBar {
                    objectName: "threadReplyScrollBar"
                    policy: ScrollBar.AsNeeded
                    onPressedChanged: {
                        if (pressed)
                            pane.threadScroll.cancel()
                        else
                            replyList.afterWheelSettled()
                    }
                    onPositionChanged: {
                        if (!pressed)
                            return
                        replyList.followLatest = replyList.atBottomEdge()
                        if (replyList.contentY - replyList.originY
                                < replyList.height * 0.5)
                            pane.thread.model.requestOlder()
                    }
                }
            }

            RowGeometryTrace {
                objectName: "threadRowGeometryTrace"
                surface: "thread"
                view: replyList
                running: pane.timelineScroll.scrollTraceEnabled && replyList.visible
                rows: function() {
                    var out = []
                    for (var row = 0; row < replyList.count; ++row) {
                        var item = replyList.itemAtIndex(row)
                        if (item)
                            out.push({ row: row, item: item })
                    }
                    return out
                }
            }

            SelectionHold {
                id: threadSelectionHold
                objectName: "threadSelectionHold"
                timelineModel: pane.thread.model
                listView: replyList
                ready: replyList.visible
                onStarted: {
                    pane.threadScroll.cancel()
                    replyList.followLatest = false
                }
                onReleased: {
                    replyList.followLatest = replyList.atBottomEdge()
                    panel.saveThreadScrollPosition()
                }
            }

            MessageDragSelection {
                id: threadDragSelection
                objectName: "threadDragSelection"
                anchors.fill: replyList
                enabled: replyList.visible && !app.forward.selecting
                         && app.bulkRedaction.selecting !== true
                model: pane.thread.model
                takeFocus: replyList.takeSelectionFocus
                rowAt: replyList.dragRowAt
                itemForRow: function(row) { return replyList.itemAtIndex(row) }
                scrollBy: replyList.dragScrollBy
                scrollBar: replyList.ScrollBar.vertical
                timeFormat: app.settings.clockTimeFormat
                onReleased: (modifiers) => {
                    for (var it = replyList.Window.activeFocusItem; it;
                         it = it.parent) {
                        if (it === replyList.Overlay.overlay)
                            return
                    }
                    if (!(modifiers & Qt.ShiftModifier))
                        replyList.selectedEventId = ""
                    var focused = replyList.Window.activeFocusItem
                    if (focused && (focused.objectName === "messageBody"
                                    || focused.objectName === "messageSegmentText"
                                    || focused.objectName === "codeBlockText")
                            && focused.selectedText === "") {
                        replyList.takeSelectionFocus()
                    }
                }
            }

            AbstractButton {
                id: threadJumpToLatest
                objectName: "threadJumpToLatestButton"
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.rightMargin: AppTheme.spacing12
                anchors.bottomMargin: AppTheme.spacing8
                visible: replyList.visible && !replyList.followLatest
                         && replyList.count > 0 && !threadSelectionHold.active
                z: 20
                focusPolicy: Qt.StrongFocus
                hoverEnabled: true
                implicitHeight: 32
                implicitWidth: threadJumpRow.implicitWidth + 20
                Accessible.role: Accessible.Button
                Accessible.name: replyList.unseenReplies > 0
                    ? qsTr("Jump to the newest reply, %n new", "",
                           replyList.unseenReplies)
                    : qsTr("Jump to the newest reply")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: panel.jumpToNewestReply()
                Rectangle {
                    anchors.fill: parent
                    radius: height / 2
                    color: threadJumpToLatest.down ? AppTheme.buttonPrimaryPressed
                         : threadJumpToLatest.hovered ? AppTheme.buttonPrimaryHover
                         : AppTheme.buttonPrimaryFill
                }
                Row {
                    id: threadJumpRow
                    anchors.centerIn: parent
                    spacing: AppTheme.spacingXS
                    ControlIcon {
                        anchors.verticalCenter: parent.verticalCenter
                        name: "expand_more"
                        centreIn: threadJumpToLatest
                        size: 20
                        color: AppTheme.buttonPrimaryInk
                    }
                    ControlLabel {
                        objectName: "threadUnseenReplies"
                        centreIn: threadJumpToLatest
                        anchors.verticalCenter: parent.verticalCenter
                        visible: replyList.unseenReplies > 0
                        text: replyList.unseenReplies > 99
                              ? "99+" : replyList.unseenReplies
                        color: AppTheme.buttonPrimaryInk
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightBold
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -3
                    radius: (parent.height + 6) / 2
                    color: "transparent"
                    border.color: AppTheme.focusRing
                    border.width: 2
                    visible: threadJumpToLatest.visualFocus
                }
            }

            MiddleClickScroller {
                id: threadMiddleClickScroller
                objectName: "threadMiddleClickScroller"
                anchors.fill: parent
                z: threadMiddleClickScroller.latched ? 30 : 2
                visible: pane.thread.state === ThreadController.Ready
                view: replyList
                minYFunc: function() { return replyList.wheelMinY() }
                maxYFunc: function() { return replyList.wheelMaxY() }
                onActiveChanged: {
                    if (active) {
                        pane.threadScroll.cancel()
                        replyList.followLatest = false
                    } else {
                        replyList.afterWheelSettled()
                    }
                }
                onScrolled: {
                    if (replyList.contentY - replyList.originY
                            < replyList.height * 0.5)
                        pane.thread.model.requestOlder()
                }
                Connections {
                    target: pane.thread
                    function onStateChanged() {
                        threadMiddleClickScroller.stop("thread")
                    }
                }
            }

            Label {
                objectName: "threadNavigationNotice"
                visible: pane.thread.navigationMessage.length > 0
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: AppTheme.spacing12
                width: Math.min(implicitWidth,
                                parent.width - AppTheme.spacing12 * 2)
                text: pane.thread.navigationMessage
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                topPadding: AppTheme.spacingS
                bottomPadding: AppTheme.spacingS
                leftPadding: AppTheme.spacing12
                rightPadding: AppTheme.spacing12
                z: 5
                background: Rectangle {
                    radius: AppTheme.radiusSm
                    color: AppTheme.surface
                    border.color: AppTheme.border
                    border.width: 1
                }
            }
        }

        Item {
            id: threadReplyBanner
            objectName: "threadReplyBanner"
            visible: pane.thread.inReply
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12 + 4
            Layout.rightMargin: AppTheme.spacing12
            Layout.topMargin: AppTheme.spacing4
            implicitHeight: threadReplyLayout.implicitHeight

            readonly property bool jumpable:
                (pane.thread.replyToEventId || "").length > 0
            readonly property string bodyText:
                panel.previewLine(pane.thread.replyToPreview)
            function jumpToTarget() {
                if (threadReplyBanner.jumpable)
                    pane.thread.navigateToEvent(pane.thread.replyToEventId)
            }

            activeFocusOnTab: visible && jumpable
            Accessible.role: Accessible.Button
            readonly property string shownTarget: ShownNames.shown(
                panel.senderIdOf(pane.thread.replyToEventId),
                pane.thread.replyToSender)
            Accessible.name: qsTr("Replying to %1").arg(shownTarget)
                             + (bodyText.length > 0 ? ": " + bodyText : "")
            Accessible.onPressAction: threadReplyBanner.jumpToTarget()
            Keys.onReturnPressed: threadReplyBanner.jumpToTarget()
            Keys.onEnterPressed: threadReplyBanner.jumpToTarget()
            Keys.onSpacePressed: threadReplyBanner.jumpToTarget()

            TapHandler {
                enabled: threadReplyBanner.jumpable
                onTapped: threadReplyBanner.jumpToTarget()
            }
            HoverHandler {
                id: threadReplyHover
                enabled: threadReplyBanner.jumpable
                cursorShape: Qt.PointingHandCursor
            }
            Rectangle {
                anchors.fill: parent
                anchors.margins: -3
                radius: AppTheme.radiusSm
                color: "transparent"
                border.color: AppTheme.focusRing
                border.width: 2
                visible: threadReplyBanner.activeFocus
            }

            RowLayout {
                id: threadReplyLayout
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                spacing: AppTheme.spacing8

                Rectangle {
                    Layout.fillHeight: true
                    Layout.preferredWidth: 2
                    radius: 1
                    color: threadReplyHover.hovered ? AppTheme.accentHover
                                                    : AppTheme.accent
                    Behavior on color { ColorAnimation { duration: 90 } }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 0
                    Label {
                        Layout.fillWidth: true
                        text: qsTr("Replying to %1")
                                  .arg(threadReplyBanner.shownTarget
                                       || qsTr("someone"))
                        textFormat: Text.PlainText
                        color: AppTheme.textPrimary
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightStrong
                        elide: Label.ElideRight
                        maximumLineCount: 1
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: threadReplyBanner.bodyText.length > 0
                        text: threadReplyBanner.bodyText
                        textFormat: Text.PlainText
                        color: AppTheme.textSecondary
                        font.pixelSize: AppTheme.textMeta
                        elide: Label.ElideRight
                        maximumLineCount: 1
                    }
                }
                IconButton {
                    objectName: "threadReplyCancelButton"
                    Layout.alignment: Qt.AlignVCenter
                    implicitWidth: 24; implicitHeight: 24
                    radius: AppTheme.radiusControl
                    iconName: "close"
                    iconSize: 16
                    Accessible.name: qsTr("Cancel reply")
                    ToolTip.text: Accessible.name
                    ToolTip.visible: hovered
                    ToolTip.delay: 500
                    onClicked: pane.thread.cancelReply()
                }
            }
        }

        RowLayout {
            id: threadEditBanner
            objectName: "threadEditBanner"
            visible: pane.thread.inEdit
            Layout.fillWidth: true
            // A layout inside a layout fills the height by itself.
            Layout.fillHeight: false
            Layout.leftMargin: AppTheme.spacing12 + 4
            Layout.rightMargin: AppTheme.spacing12
            Layout.topMargin: AppTheme.spacing4
            spacing: AppTheme.spacing8
            Accessible.role: Accessible.StaticText
            Accessible.name: pane.thread.inCaptionEdit
                             ? qsTr("Editing caption")
                             : qsTr("Editing message")

            Rectangle {
                Layout.fillHeight: true
                Layout.preferredWidth: 2
                radius: 1
                color: AppTheme.accent
            }
            ColumnLayout {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignVCenter
                spacing: 0
                Label {
                    Layout.fillWidth: true
                    text: pane.thread.inCaptionEdit
                          ? qsTr("Editing caption")
                          : qsTr("Editing message")
                    textFormat: Text.PlainText
                    color: AppTheme.textPrimary
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightStrong
                    elide: Label.ElideRight
                    maximumLineCount: 1
                }
                Label {
                    objectName: "threadEditPreview"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: panel.previewLine(pane.thread.editPreview)
                    textFormat: Text.PlainText
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textMeta
                    elide: Label.ElideRight
                    maximumLineCount: 1
                }
            }
            IconButton {
                objectName: "threadEditCancelButton"
                Layout.alignment: Qt.AlignVCenter
                implicitWidth: 24; implicitHeight: 24
                radius: AppTheme.radiusControl
                iconName: "close"
                iconSize: 16
                Accessible.name: qsTr("Cancel editing")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: pane.thread.cancelEdit()
            }
        }

        Label {
            id: postingBlockedReason
            objectName: "threadPostingBlockedReason"
            opacity: threadComposerCover.composerOpacity
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing12
            visible: pane.thread.active && panel.threadPostBlocked
            text: panel.threadPostBlockedReason
            color: AppTheme.textMuted
            wrapMode: Text.WordWrap
        }
        Item {
            id: threadComposerSlot
            Layout.fillWidth: true
            enabled: !threadComposerCover.parked
            opacity: threadComposerCover.composerOpacity
            visible: pane.thread.active && !panel.threadPostBlocked
            implicitHeight: threadComposerCol.implicitHeight
                            + AppTheme.spacing12

            DropArea {
                id: threadDropArea
                anchors.fill: parent
                enabled: pane.thread.attachmentsSupported
                         && !panel.threadPostBlocked
                keys: ["text/uri-list", "application/vnd.portal.filetransfer",
                       "application/vnd.portal.files"]
                function portalKey(drop) {
                    var formats = ["application/vnd.portal.filetransfer",
                                   "application/vnd.portal.files"]
                    for (var i = 0; i < formats.length; ++i) {
                        if (drop.formats.indexOf(formats[i]) >= 0)
                            return drop.getDataAsString(formats[i])
                    }
                    return ""
                }
                onDropped: (drop) => {
                    var key = portalKey(drop)
                    if (!drop.hasUrls && key === "") return
                    pane.thread.addDroppedAttachments(
                        drop.hasUrls ? drop.urls : [], key)
                    drop.accept(Qt.CopyAction)
                }
            }
            Rectangle {
                anchors.fill: parent
                visible: threadDropArea.containsDrag
                color: "transparent"
                border.color: AppTheme.accent
                border.width: 2
                radius: AppTheme.radiusSm
                z: 10
            }

            ColumnLayout {
                id: threadComposerCol
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.leftMargin: AppTheme.spacing12
                anchors.rightMargin: AppTheme.spacing12
                anchors.bottomMargin: AppTheme.spacing12
                spacing: AppTheme.spacingXS

                RowLayout {
                    objectName: "threadDictationStatus"
                    visible: panel.dictationActive || panel.dictationProcessing
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing6

                    Rectangle {
                        objectName: "threadDictationDot"
                        Layout.alignment: Qt.AlignVCenter
                        width: 8; height: 8; radius: 4
                        color: AppTheme.dangerFill
                    }
                    Label {
                        objectName: "threadDictationStatusLabel"
                        Layout.alignment: Qt.AlignVCenter
                        text: panel.dictationProcessing
                              ? qsTr("Processing…") : qsTr("Listening…")
                        color: AppTheme.textPrimary
                        font.pixelSize: AppTheme.textMeta
                    }
                    AudioLevelBar {
                        objectName: "threadDictationLevel"
                        Layout.alignment: Qt.AlignVCenter
                        Layout.preferredWidth: 100
                        implicitHeight: 8
                        level: panel.dictation ? panel.dictation.level : 0
                        active: panel.dictationActive
                    }
                }

                Label {
                    visible: panel.attachmentNotice.length > 0
                    Layout.fillWidth: true
                    text: panel.attachmentNotice
                    color: AppTheme.warning
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                }

                Flow {
                    visible: pane.thread.hasAttachments
                    Layout.fillWidth: true
                    spacing: AppTheme.spacingXS
                    Repeater {
                        model: pane.thread.attachments
                        Rectangle {
                            radius: AppTheme.radiusSm
                            color: AppTheme.cardElevated
                            border.color: model.state === "failed"
                                          ? AppTheme.danger : AppTheme.border
                            border.width: 1
                            implicitWidth: Math.min(
                                threadChipRow.implicitWidth
                                + AppTheme.spacingS * 2, 240)
                            implicitHeight: threadChipRow.implicitHeight
                                            + AppTheme.spacingS
                            RowLayout {
                                id: threadChipRow
                                anchors.centerIn: parent
                                spacing: AppTheme.spacingXS
                                readonly property string previewSource:
                                    model.previewSource || ""
                                Rectangle {
                                    visible: threadChipRow.previewSource.length > 0
                                    implicitWidth: 28
                                    implicitHeight: 28
                                    radius: AppTheme.radiusSm
                                    color: AppTheme.surface
                                    clip: true
                                    Image {
                                        objectName: "threadAttachmentChipImage"
                                        anchors.fill: parent
                                        source: parent.visible
                                                ? threadChipRow.previewSource : ""
                                        sourceSize.width: 56
                                        autoTransform: true
                                        fillMode: Image.PreserveAspectCrop
                                        asynchronous: true
                                    }
                                    AttachmentViewAction {
                                        source: model.isImage
                                                ? threadChipRow.previewSource : ""
                                        title: model.fileName
                                    }
                                }
                                Icon {
                                    visible: threadChipRow.previewSource.length === 0
                                    name: model.isImage ? "image" : "attach_file"
                                    size: 15
                                }
                                ColumnLayout {
                                    spacing: 0
                                    Label {
                                        textFormat: Text.PlainText
                                        text: model.fileName
                                        color: AppTheme.text
                                        font.pixelSize:
                                            AppTheme.textMeta
                                        font.weight: AppTheme.weightMedium
                                        elide: Label.ElideMiddle
                                        Layout.maximumWidth: 120
                                    }
                                    Label {
                                        text: model.state === "unresolved"
                                              ? model.error
                                              : model.state === "failed"
                                              ? (model.error || qsTr("Failed"))
                                              : (model.state === "dispatching"
                                                 ? qsTr("Sending…")
                                                 : (model.state === "sent"
                                                    ? qsTr("Sent")
                                                    : model.sizeLabel))
                                        color: model.state === "failed"
                                               ? AppTheme.danger
                                               : AppTheme.textMuted
                                        font.pixelSize:
                                            AppTheme.textMeta
                                        elide: Label.ElideRight
                                        Layout.maximumWidth: 120
                                        HoverHandler { id: threadChipErrorHover }
                                        ToolTip.text: text
                                        ToolTip.visible: (model.state === "failed"
                                                          || model.state === "unresolved")
                                                         && threadChipErrorHover.hovered
                                        ToolTip.delay: 300
                                    }
                                }
                                IconButton {
                                    visible: model.state !== "dispatching"
                                             && model.state !== "sent"
                                             && model.state !== "unresolved"
                                    implicitWidth: 20; implicitHeight: 20
                                    radius: AppTheme.radiusSm
                                    iconName: "edit_square"
                                    iconSize: 14
                                    Accessible.name: qsTr("Rename %1").arg(model.fileName)
                                    ToolTip.text: Accessible.name
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: threadRenameDialog.openFor(
                                                   pane.thread.attachments, index,
                                                   model.fileName)
                                }
                                IconButton {
                                    visible: model.isImage && model.state !== "dispatching"
                                             && model.state !== "sent"
                                             && model.state !== "unresolved"
                                             && model.previewSource
                                             && (model.mime || "") !== "image/svg+xml"
                                    implicitWidth: 20; implicitHeight: 20
                                    radius: AppTheme.radiusSm
                                    iconName: "palette"
                                    iconSize: 14
                                    Accessible.name: qsTr("Edit image %1").arg(model.fileName)
                                    ToolTip.text: Accessible.name
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: threadImageEditor.openFor(pane.thread.attachments, index)
                                }
                                IconButton {
                                    id: threadSizeButton
                                    objectName: "threadSizeVariantButton"
                                    visible: model.isImage && model.state === "queued"
                                             && (model.mime || "").indexOf("image/") === 0
                                             && (model.mime || "") !== "image/gif"
                                             && (model.mime || "") !== "image/svg+xml"
                                    implicitWidth: 20; implicitHeight: 20
                                    radius: AppTheme.radiusSm
                                    iconName: "fit_screen"
                                    iconSize: 14
                                    Accessible.name:
                                        qsTr("Choose a send size for %1").arg(model.fileName)
                                    ToolTip.text: Accessible.name
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: threadSizeVariantMenu.openFor(
                                                   index, model.previewSource,
                                                   threadSizeButton)
                                }
                                IconButton {
                                    objectName: "threadSpoilerToggle"
                                    visible: model.spoilerAllowed === true
                                             && model.state !== "dispatching"
                                             && model.state !== "sent"
                                             && model.state !== "unresolved"
                                    implicitWidth: 20; implicitHeight: 20
                                    radius: AppTheme.radiusSm
                                    iconName: "visibility_off"
                                    iconSize: 14
                                    active: model.spoiler === true
                                    Accessible.role: Accessible.CheckBox
                                    Accessible.checkable: true
                                    Accessible.checked: model.spoiler === true
                                    Accessible.name: qsTr("Mark %1 as spoiler").arg(model.fileName)
                                    ToolTip.text: model.spoiler === true
                                                  ? qsTr("Marked as spoiler") : qsTr("Mark as spoiler")
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: pane.thread.attachments.setSpoilerAt(
                                                   index, model.spoiler !== true)
                                }
                                IconButton {
                                    visible: model.state === "failed"
                                             && model.retryable !== false
                                    implicitWidth: 20; implicitHeight: 20
                                    radius: AppTheme.radiusSm
                                    iconName: "refresh"
                                    iconSize: 14
                                    Accessible.name:
                                        qsTr("Retry sending %1").arg(model.fileName)
                                    onClicked: {
                                        pane.thread.attachments.retryAt(index)
                                        pane.thread.sendText("")
                                    }
                                }
                                IconButton {
                                    enabled: model.state !== "dispatching"
                                    implicitWidth: 20; implicitHeight: 20
                                    radius: AppTheme.radiusSm
                                    iconName: "close"
                                    iconSize: 13
                                    Accessible.name:
                                        qsTr("Remove attachment %1").arg(model.fileName)
                                    onClicked: pane.thread.attachments.removeAt(index)
                                }
                            }
                        }
                    }
                }

                Rectangle {
                    id: threadMiniComposer
                    objectName: "threadMiniComposer"
                    Layout.fillWidth: true
                    implicitHeight: composerRow.implicitHeight
                                    + AppTheme.spacing8 * 2
                                    + (threadVimBadge.visible
                                       ? threadVimBadge.height + AppTheme.spacing4 : 0)
                                    + (threadFormatBar.visible
                                       ? threadFormatBar.height + AppTheme.spacing8 : 0)
                    radius: AppTheme.radiusLg
                    color: AppTheme.surface
                    border.color: AppTheme.border
                    border.width: 1

                    // Above the row, not in it: the panel is narrow and the
                    // badge's width would come out of the text field.
                    VimModeBadge {
                        id: threadVimBadge
                        objectName: "threadVimMode"
                        labelObjectName: "threadVimModeLabel"
                        visible: panel.vimEnabled
                                 && (!app.settings || app.settings.vimShowModeBadge)
                        anchors.top: parent.top
                        anchors.left: parent.left
                        anchors.topMargin: AppTheme.spacing8
                        anchors.leftMargin: AppTheme.spacing12
                        normal: panel.vimNormal
                        pending: pane.composer.threadVim.pending
                    }

                    ThreadFormatBar {
                        id: threadFormatBar
                        objectName: "threadFormatBar"
                        visible: panel.formatBarOpen && threadFormatToggle.shown
                        anchors.top: parent.top
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.topMargin: AppTheme.spacing8
                            + (threadVimBadge.visible
                               ? threadVimBadge.height + AppTheme.spacing4 : 0)
                        anchors.leftMargin: AppTheme.spacing8
                        anchors.rightMargin: AppTheme.spacing8
                        richMode: panel.richMode
                        flags: panel.threadFormatFlags
                        linkAvailable: !panel.richMode || flags["link"] === true
                            || (threadRichInput.selectedText.length > 0
                                && pane.richComposer.isSafeLinkTarget(threadRichInput.selectedText))
                        onFormatRequested: (format) => panel.applyThreadFormat(format)
                        onModeToggleRequested: {
                            if (app.settings)
                                app.settings.composerMode = panel.richMode ? "markdown" : "rich"
                        }
                    }

                    GridLayout {
                        id: composerRow
                        objectName: "threadComposerRow"
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: AppTheme.spacing8
                        anchors.leftMargin: AppTheme.spacing12
                        anchors.rightMargin: AppTheme.spacing8
                        rowSpacing: AppTheme.spacing8
                        columnSpacing: AppTheme.spacing8

                        IconButton {
                            objectName: "threadAttachButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: 0
                            implicitWidth: 24; implicitHeight: 24
                            radius: AppTheme.radiusControl
                            iconName: "add_circle"
                            iconSize: 18
                            enabled: pane.thread.attachmentsSupported
                            Accessible.name: pane.thread.attachmentsSupported && pane.thread.pollsSupported()
                                             ? qsTr("Attach files or create a poll")
                                             : qsTr("Attach files")
                            ToolTip.text: qsTr("Attach")
                            ToolTip.visible: hovered && !threadAttachMenu.visible
                            ToolTip.delay: 500
                            onClicked: {
                                if (pane.thread.pollsSupported())
                                    threadAttachMenu.open()
                                else
                                    threadAttachDialog.open()
                            }

                            AppMenu {
                                id: threadAttachMenu
                                objectName: "threadAttachMenu"
                                y: -height - 4
                                AppMenuItem {
                                    iconName: "attach_file"
                                    text: qsTr("Attach files…")
                                    onTriggered: threadAttachDialog.open()
                                }
                                AppMenuItem {
                                    objectName: "threadCreatePollMenuItem"
                                    iconName: "check_circle"
                                    text: qsTr("Create poll…")
                                    enabled: !panel.threadPostBlocked
                                    onTriggered: threadCreatePollDialog.openDialog()
                                }
                            }
                        }
                        Flickable {
                            id: threadRichFlick
                            onContentYChanged: threadRichSpellTimer.restart()
                            objectName: "threadRichInputFlick"
                            visible: panel.richMode
                            Layout.row: 0
                            Layout.column: panel.composerStacked ? 0 : 1
                            Layout.columnSpan: panel.composerStacked ? 11 : 1
                            Layout.fillWidth: true
                            Layout.maximumHeight: ComposerBehavior.editorHeight(
                                panel.composerExpanded, AppTheme.scaled(140),
                                AppTheme.scaled(300))
                            implicitHeight: panel.composerExpanded
                                ? Math.max(threadRichInput.implicitHeight,
                                           AppTheme.scaled(220))
                                : threadRichInput.implicitHeight
                            clip: true
                            boundsBehavior: Flickable.StopAtBounds
                            flickableDirection: Flickable.VerticalFlick
                            ScrollBar.vertical: AppScrollBar { thin: true }
                            ToolTip.visible: panel.richMode
                                             && pane.thread.commandError.length > 0
                            ToolTip.text: pane.thread.commandError + " "
                                          + qsTr("Press Enter again to send it as a message.")

                            TextArea.flickable: TextArea {
                                id: threadRichInput
                                objectName: "threadRichInput"
                                onWidthChanged: threadRichSpellTimer.restart()
                                Timer {
                                    id: threadRichSpellTimer
                                    objectName: "threadRichSpellTimer"
                                    interval: 150
                                    repeat: false
                                    onTriggered: panel.refreshThreadRichSpellUnderlines()
                                }
                                Repeater {
                                    objectName: "threadRichSpellUnderlines"
                                    model: panel.threadRichSpellUnderlines
                                    delegate: Rectangle {
                                        objectName: "threadRichSpellUnderline"
                                        required property var modelData
                                        x: modelData.x
                                        y: modelData.y
                                        width: modelData.w
                                        height: 2
                                        radius: 1
                                        color: Qt.alpha(AppTheme.danger, 0.85)
                                    }
                                }
                                ParagraphDirection {
                                    document: threadRichInput.textDocument
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    acceptedButtons: Qt.RightButton
                                    cursorShape: Qt.IBeamCursor
                                    onClicked: (mouse) => {
                                        threadRichInput.forceActiveFocus()
                                        panel.prepareThreadSpellMenu(mouse.x,
                                                                     mouse.y)
                                        threadComposerEditMenu.popup()
                                    }
                                }
                                textFormat: TextEdit.RichText
                                placeholderText: !panel.threadRichBlank ? ""
                                                 : pane.thread.inCaptionEdit
                                                   ? (pane.thread.canRemoveCaption
                                                      ? qsTr("Edit caption (leave empty to remove)…")
                                                      : qsTr("Add a caption…"))
                                                   : pane.thread.inEdit
                                                     ? qsTr("Edit message…")
                                                     : qsTr("Reply in thread")
                                placeholderTextColor: AppTheme.placeholderInk
                                inputMethodHints: Qt.ImhNone
                                wrapMode: TextArea.Wrap
                                enabled: pane.thread.state === ThreadController.Ready
                            rightPadding: panel.editorCornerReserve
                                background: Rectangle { color: "transparent" }
                                color: AppTheme.text
                                font.pixelSize: AppTheme.scaled(13)
                                onTextChanged: {
                                    threadRichSpellTimer.restart()
                                    panel.refreshThreadRichBlank()
                                    if (panel.richSyncing || !panel.richMode) {
                                        threadRichAutocorrect.reset()
                                        return
                                    }
                                    threadRichAutocorrect.edited()
                                    panel.richSyncing = true
                                    pane.thread.text =
                                        pane.richComposer.toMarkdown(textDocument)
                                    panel.richSyncing = false
                                    panel.updateThreadRichMentionState()
                                    panel.threadEmojiPopupDismissed = false
                                    panel.updateThreadEmojiState()
                                    panel.checkThreadEmojiAutoConvert(
                                        threadRichInput)
                                }
                                onCursorPositionChanged: {
                                    panel.updateThreadRichMentionState()
                                    panel.updateThreadEmojiState()
                                    threadRichAutocorrect.cursorMoved()
                                    threadRichSpellTimer.restart()
                                }
                                readOnly: panel.vimNormal
                                cursorDelegate: threadRichInputCaret.item ? threadRichInputCaret.item.delegate : null
                                Loader {
                                    id: threadRichInputCaret
                                    active: panel.vimEnabled
                                    sourceComponent: IdleCaret {
                                        objectName: "threadRichIdleCaret"
                                        block: panel.vimNormal
                                        accent: panel.vimNormal && !!app.settings
                                                && !app.settings.vimShowModeBadge
                                        field: threadRichInput
                                    }
                                }
                                Keys.forwardTo: [threadEmojiPopup.dialogKeyTarget]
                                Keys.onShortcutOverride: (event) => {
                                    if (VimEditing.shortcutOverride(panel.vimNormal, event)
                                            || threadEmojiPopup.claimsShortcut(event))
                                        event.accepted = true
                                    if (panel.vimClaimsKey(event))
                                        event.accepted = true
                                    if (app.shortcuts.editorOverrideFor(
                                            event.key, event.modifiers,
                                            panel.activeThreadEditor().selectionStart
                                            !== panel.activeThreadEditor().selectionEnd) !== "")
                                        event.accepted = true
                                }
                                Keys.onPressed: (event) => {
                                    if (event.key === Qt.Key_Escape
                                            && (panel.dictationActive
                                                || panel.dictationProcessing)) {
                                        panel.stopThreadDictation()
                                        event.accepted = true
                                        return
                                    }
                                    if (event.key !== Qt.Key_Escape
                                            && panel.vimInsertEscape(event, threadRichInput))
                                        return
                                    if (panel.vimKey(event, threadRichInput))
                                        return
                                    if (threadRichInput.preeditText !== "")
                                        return
                                    if (panel.undoThreadEmojiAutoConvert(
                                            threadRichInput, event))
                                        return
                                    if (threadRichAutocorrect.handleKey(event))
                                        return
                                    var richTimelineAction =
                                        app.shortcuts.timelineActionForKey(
                                            event.key, event.modifiers)
                                    if (richTimelineAction !== ""
                                            && panel.forwardTimelineKey(
                                                richTimelineAction)) {
                                        event.accepted = true; return
                                    }
                                    if (threadMentionPopup.visible) {
                                        if (event.key === Qt.Key_Down) {
                                            threadMentionPopup.moveDown()
                                            event.accepted = true; return
                                        }
                                        if (event.key === Qt.Key_Up) {
                                            threadMentionPopup.moveUp()
                                            event.accepted = true; return
                                        }
                                        if (event.key === Qt.Key_Tab
                                            || event.key === Qt.Key_Return
                                            || event.key === Qt.Key_Enter) {
                                            threadMentionPopup.accept()
                                            event.accepted = true; return
                                        }
                                        if (event.key === Qt.Key_Escape) {
                                            threadMentionPopup.tokenActive = false
                                            threadMentionPopup.close()
                                            event.accepted = true; return
                                        }
                                    }
                                    if (panel.handleThreadEmojiKey(event))
                                        return
                                    if (event.key === Qt.Key_Tab
                                            && event.modifiers === Qt.NoModifier) {
                                        panel.leaveComposerForward(
                                            threadRichInput)
                                        event.accepted = true; return
                                    }
                                    if (event.key === Qt.Key_Up
                                            && !(event.modifiers
                                                 & ~Qt.KeypadModifier)
                                            && panel.editLastOwnThreadMessage()) {
                                        event.accepted = true; return
                                    }
                                    var richFormatAction =
                                        app.shortcuts.editorActionForKey(
                                            event.key, event.modifiers)
                                    if (richFormatAction !== "" && !panel.vimNormal) {
                                        event.accepted = true
                                        if (richFormatAction === "composer.toggleHeight")
                                            panel.toggleComposerHeight()
                                        else
                                            panel.applyThreadFormat(
                                                richFormatAction.substring(
                                                    "composer.".length))
                                        return
                                    }
                                    if ((event.key === Qt.Key_Return
                                         || event.key === Qt.Key_Enter)
                                        && panel.returnShouldSend(event.modifiers)) {
                                        panel.sendComposerText()
                                        event.accepted = true
                                    } else if ((event.key === Qt.Key_Escape
                                                && panel.vimInsertEscape(event, threadRichInput))
                                               || panel.vimNormalEscape(event)) {
                                    } else if (event.key === Qt.Key_Escape
                                               && (!panel.vimEnabled
                                                   || panel.vimNormal)) {
                                        if (pane.thread.inEdit)
                                            pane.thread.cancelEdit()
                                        else if (pane.thread.inReply)
                                            pane.thread.cancelReply()
                                        else
                                            panel.closeRequested()
                                        event.accepted = true
                                    } else if (event.matches(StandardKey.Paste)
                                               && pane.thread.pasteFromClipboard()) {
                                        event.accepted = true
                                    }
                                }
                            }
                        }
                        Flickable {
                            id: threadInputFlick
                            visible: !panel.richMode
                            onContentYChanged: threadSpellTimer.restart()
                            Layout.row: panel.composerStacked ? 1 : 0
                            Layout.column: panel.composerStacked ? 0 : 2
                            Layout.columnSpan: panel.composerStacked ? 11 : 1
                            Layout.fillWidth: true
                            ToolTip.visible: !panel.richMode
                                             && pane.thread.commandError.length > 0
                            ToolTip.text: pane.thread.commandError + " "
                                          + qsTr("Press Enter again to send it as a message.")
                            Layout.maximumHeight: ComposerBehavior.editorHeight(
                                panel.composerExpanded, AppTheme.scaled(140),
                                AppTheme.scaled(300))
                            implicitHeight: panel.composerExpanded
                                ? Math.max(threadComposerInput.implicitHeight,
                                           AppTheme.scaled(220))
                                : threadComposerInput.implicitHeight
                            clip: true
                            boundsBehavior: Flickable.StopAtBounds
                            flickableDirection: Flickable.VerticalFlick
                            ScrollBar.vertical: AppScrollBar { thin: true }

                            TextArea.flickable: TextArea {
                            id: threadComposerInput
                            objectName: "threadComposerInput"
                            placeholderText: pane.thread.inCaptionEdit
                                             ? (pane.thread.canRemoveCaption
                                                ? qsTr("Edit caption (leave empty to remove)…")
                                                : qsTr("Add a caption…"))
                                             : pane.thread.inEdit
                                               ? qsTr("Edit message…")
                                               : width < AppTheme.scaled(210)
                                                 ? qsTr("Reply…")
                                                 : qsTr("Reply in thread")
                            placeholderTextColor: AppTheme.placeholderInk
                            inputMethodHints: Qt.ImhNone
                            wrapMode: TextArea.Wrap
                            enabled: pane.thread.state === ThreadController.Ready
                            rightPadding: panel.editorCornerReserve
                            background: Rectangle { color: "transparent" }
                            color: AppTheme.text
                            font.pixelSize: AppTheme.scaled(13)
                            text: pane.thread.text
                            onTextChanged: {
                                if (pane.thread.text !== text)
                                    pane.thread.text = text
                                panel.updateThreadMentionState()
                                threadPlainAutocorrect.edited()
                                threadSpellTimer.restart()
                                panel.threadEmojiPopupDismissed = false
                                panel.updateThreadEmojiState()
                                panel.checkThreadEmojiAutoConvert(
                                    threadComposerInput)
                            }
                            onCursorPositionChanged: {
                                panel.updateThreadMentionState()
                                panel.updateThreadEmojiState()
                                threadPlainAutocorrect.cursorMoved()
                                threadSpellTimer.restart()
                            }
                            onWidthChanged: threadSpellTimer.restart()

                            Timer {
                                id: threadSpellTimer
                                objectName: "threadSpellTimer"
                                interval: 150
                                repeat: false
                                onTriggered: panel.refreshThreadSpellUnderlines()
                            }
                            Repeater {
                                objectName: "threadSpellUnderlines"
                                model: panel.threadSpellUnderlines
                                delegate: Rectangle {
                                    objectName: "threadSpellUnderline"
                                    required property var modelData
                                    x: modelData.x
                                    y: modelData.y
                                    width: modelData.w
                                    height: 2
                                    radius: 1
                                    color: Qt.alpha(AppTheme.danger, 0.85)
                                }
                            }

                            ParagraphDirection {
                                document: threadComposerInput.textDocument
                            }
                            MouseArea {
                                anchors.fill: parent
                                acceptedButtons: Qt.RightButton
                                cursorShape: Qt.IBeamCursor
                                onClicked: (mouse) => {
                                    threadComposerInput.forceActiveFocus()
                                    panel.prepareThreadSpellMenu(mouse.x,
                                                                 mouse.y)
                                    threadComposerEditMenu.popup()
                                }
                            }
                            AppMenu {
                                id: threadComposerEditMenu
                                objectName: "threadComposerEditMenu"
                                menuWidth: AppTheme.menuWidthFlyout
                                AppMenuItem {
                                    objectName: "threadSpellSuggestion0"
                                    visible: panel.threadSpellMenuSuggestions.length > 0
                                    text: visible
                                          ? panel.threadSpellMenuSuggestions[0] : ""
                                    onTriggered: panel.applyThreadSpellSuggestion(
                                                     panel.threadSpellMenuSuggestions[0])
                                }
                                AppMenuItem {
                                    objectName: "threadSpellSuggestion1"
                                    visible: panel.threadSpellMenuSuggestions.length > 1
                                    text: visible
                                          ? panel.threadSpellMenuSuggestions[1] : ""
                                    onTriggered: panel.applyThreadSpellSuggestion(
                                                     panel.threadSpellMenuSuggestions[1])
                                }
                                AppMenuItem {
                                    objectName: "threadSpellSuggestion2"
                                    visible: panel.threadSpellMenuSuggestions.length > 2
                                    text: visible
                                          ? panel.threadSpellMenuSuggestions[2] : ""
                                    onTriggered: panel.applyThreadSpellSuggestion(
                                                     panel.threadSpellMenuSuggestions[2])
                                }
                                AppMenuItem {
                                    objectName: "threadSpellSuggestion3"
                                    visible: panel.threadSpellMenuSuggestions.length > 3
                                    text: visible
                                          ? panel.threadSpellMenuSuggestions[3] : ""
                                    onTriggered: panel.applyThreadSpellSuggestion(
                                                     panel.threadSpellMenuSuggestions[3])
                                }
                                AppMenuItem {
                                    objectName: "threadSpellSuggestion4"
                                    visible: panel.threadSpellMenuSuggestions.length > 4
                                    text: visible
                                          ? panel.threadSpellMenuSuggestions[4] : ""
                                    onTriggered: panel.applyThreadSpellSuggestion(
                                                     panel.threadSpellMenuSuggestions[4])
                                }
                                AppMenuItem {
                                    objectName: "threadSpellAdd"
                                    visible: panel.threadSpellMenuWord !== ""
                                    text: qsTr("Add to dictionary")
                                    onTriggered: app.spell.addToDictionary(
                                                     panel.threadSpellMenuWord)
                                }
                                AppMenuItem {
                                    objectName: "threadSpellIgnore"
                                    visible: panel.threadSpellMenuWord !== ""
                                    text: qsTr("Ignore")
                                    onTriggered: app.spell.ignoreWord(
                                                     panel.threadSpellMenuWord)
                                }
                                AppMenuSeparator {
                                    visible: panel.threadSpellMenuWord !== ""
                                }
                                AppMenuItem {
                                    text: qsTr("Cut")
                                    enabled: panel.activeThreadEditor().selectedText.length > 0
                                    onTriggered: {
                                        panel.activeThreadEditor().cut()
                                        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
                                            app.noteClipboardCopy()
                                    }
                                }
                                AppMenuItem {
                                    text: qsTr("Copy")
                                    enabled: panel.activeThreadEditor().selectedText.length > 0
                                    onTriggered: {
                                        panel.activeThreadEditor().copy()
                                        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
                                            app.noteClipboardCopy()
                                    }
                                }
                                AppMenuItem {
                                    objectName: "threadComposerPasteItem"
                                    text: qsTr("Paste")
                                    onTriggered: {
                                        if (!pane.thread.pasteFromClipboard())
                                            panel.activeThreadEditor().paste()
                                    }
                                }
                                AppMenuSeparator {}
                                AppMenuItem {
                                    text: qsTr("Select all")
                                    enabled: panel.activeThreadEditor().length > 0
                                    onTriggered: panel.activeThreadEditor().selectAll()
                                }
                            }
                            readOnly: panel.vimNormal
                            cursorDelegate: threadComposerInputCaret.item ? threadComposerInputCaret.item.delegate : null
                            Loader {
                                id: threadComposerInputCaret
                                active: panel.vimEnabled
                                sourceComponent: IdleCaret {
                                    objectName: "threadIdleCaret"
                                    block: panel.vimNormal
                                    accent: panel.vimNormal && !!app.settings
                                            && !app.settings.vimShowModeBadge
                                    field: threadComposerInput
                                }
                            }
                            // Accept ShortcutOverride only for keys this box
                            // handles, so the key arrives here as a plain
                            // press; Ctrl+K and Ctrl+Q still reach the window.
                            Keys.forwardTo: [threadEmojiPopup.dialogKeyTarget]
                            Keys.onShortcutOverride: (event) => {
                                if (VimEditing.shortcutOverride(panel.vimNormal, event)
                                        || threadEmojiPopup.claimsShortcut(event))
                                    event.accepted = true
                                if (panel.vimClaimsKey(event))
                                    event.accepted = true
                                if (app.shortcuts.editorOverrideFor(
                                        event.key, event.modifiers,
                                        panel.activeThreadEditor().selectionStart
                                        !== panel.activeThreadEditor().selectionEnd) !== "")
                                    event.accepted = true
                            }
                            Keys.onPressed: (event) => {
                                if (event.key === Qt.Key_Escape
                                        && (panel.dictationActive
                                            || panel.dictationProcessing)) {
                                    panel.stopThreadDictation()
                                    event.accepted = true
                                    return
                                }
                                if (event.key !== Qt.Key_Escape
                                        && panel.vimInsertEscape(event, threadComposerInput))
                                    return
                                if (panel.vimKey(event, threadComposerInput))
                                    return
                                if (event.matches(StandardKey.Copy)
                                        || event.matches(StandardKey.Cut)) {
                                    if (threadComposerInput.selectedText.length > 0) {
                                        if (event.matches(StandardKey.Cut))
                                            threadComposerInput.cut()
                                        else
                                            threadComposerInput.copy()
                                        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
                                            app.noteClipboardCopy()
                                        event.accepted = true
                                    }
                                    return
                                }
                                if (threadComposerInput.preeditText !== "")
                                    return
                                if (panel.undoThreadEmojiAutoConvert(
                                        threadComposerInput, event))
                                    return
                                if (threadPlainAutocorrect.handleKey(event))
                                    return
                                var threadTimelineAction =
                                    app.shortcuts.timelineActionForKey(
                                        event.key, event.modifiers)
                                if (threadTimelineAction !== ""
                                        && panel.forwardTimelineKey(
                                            threadTimelineAction)) {
                                    event.accepted = true; return
                                }
                                if (threadMentionPopup.visible) {
                                    if (event.key === Qt.Key_Down) {
                                        threadMentionPopup.moveDown()
                                        event.accepted = true; return
                                    }
                                    if (event.key === Qt.Key_Up) {
                                        threadMentionPopup.moveUp()
                                        event.accepted = true; return
                                    }
                                    if (event.key === Qt.Key_Tab
                                        || event.key === Qt.Key_Return
                                        || event.key === Qt.Key_Enter) {
                                        threadMentionPopup.accept()
                                        event.accepted = true; return
                                    }
                                    if (event.key === Qt.Key_Escape) {
                                        threadMentionPopup.tokenActive = false
                                        threadMentionPopup.close()
                                        event.accepted = true; return
                                    }
                                }
                                if (panel.handleThreadEmojiKey(event))
                                    return
                                if (event.key === Qt.Key_Tab
                                        && event.modifiers === Qt.NoModifier) {
                                    panel.leaveComposerForward(
                                        threadComposerInput)
                                    event.accepted = true; return
                                }
                                if (event.key === Qt.Key_Up
                                        && !(event.modifiers
                                             & ~Qt.KeypadModifier)
                                        && panel.editLastOwnThreadMessage()) {
                                    event.accepted = true; return
                                }
                                var threadFormatAction =
                                    app.shortcuts.editorActionForKey(
                                        event.key, event.modifiers)
                                if (threadFormatAction !== "" && !panel.vimNormal) {
                                    event.accepted = true
                                    if (threadFormatAction === "composer.toggleHeight")
                                        panel.toggleComposerHeight()
                                    else
                                        panel.applyThreadFormat(
                                            threadFormatAction.substring(
                                                "composer.".length))
                                    return
                                }
                                if ((event.key === Qt.Key_Return
                                     || event.key === Qt.Key_Enter)
                                    && panel.returnShouldSend(event.modifiers)) {
                                    panel.sendComposerText()
                                    event.accepted = true
                                } else if ((event.key === Qt.Key_Escape
                                            && panel.vimInsertEscape(event, threadComposerInput))
                                           || panel.vimNormalEscape(event)) {
                                } else if (event.key === Qt.Key_Escape
                                           && (!panel.vimEnabled
                                               || panel.vimNormal)) {
                                    if (pane.thread.inEdit)
                                        pane.thread.cancelEdit()
                                    else if (pane.thread.inReply)
                                        pane.thread.cancelReply()
                                    else
                                        panel.closeRequested()
                                    event.accepted = true
                                } else if (event.matches(StandardKey.Paste)
                                           && pane.thread.pasteFromClipboard()) {
                                    event.accepted = true
                                } else if ((event.key === Qt.Key_Backspace
                                            || event.key === Qt.Key_Delete)
                                           && threadComposerInput.selectionStart
                                              === threadComposerInput.selectionEnd) {
                                    var ranges = pane.thread.mentionRanges
                                    for (var i = 0; i < ranges.length; ++i) {
                                        var r = ranges[i]
                                        var hit = event.key === Qt.Key_Backspace
                                            ? threadComposerInput.cursorPosition
                                              === r.start + r.length
                                            : threadComposerInput.cursorPosition
                                              === r.start
                                        if (hit) {
                                            threadComposerInput.remove(
                                                r.start, r.start + r.length)
                                            event.accepted = true
                                            return
                                        }
                                    }
                                }
                            }

                            MentionHighlighter {
                                document: threadComposerInput.textDocument
                                ranges: panel.threadMentionHighlightRanges
                                accentColor: AppTheme.accentInk
                                // Named, because Qt 6.8 picks a monochrome
                                // emoji face; per-range, so the surrounding
                                // words keep the UI face.
                                emojiFontFamily: app.emojiFontFamily || ""
                            }
                            }
                        }
                        Item {
                            objectName: "threadComposerSpacer"
                            visible: panel.composerStacked
                            Layout.fillWidth: true
                            Layout.preferredWidth: 10000
                            Layout.row: 2
                            Layout.column: 1
                        }
                        IconButton {
                            id: threadFormatToggle
                            objectName: "threadFormatToggleButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            readonly property bool shown: panel.composerButtonShown("formatting")
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked
                                ? threadEmojiButton.stackedColumn - (threadEmojiButton.shown ? 1 : 0)
                                : 3
                            implicitWidth: 24; implicitHeight: 24
                            radius: AppTheme.radiusControl
                            iconName: ""
                            visible: shown
                            active: panel.formatBarOpen
                            contentItem: Label {
                                text: qsTr("Aa", "text-formatting button mark")
                                textFormat: Text.PlainText
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                                font.family: AppTheme.uiFont
                                font.pixelSize: AppTheme.scaled(13)
                                font.weight: AppTheme.weightStrong
                                color: threadFormatToggle.active ? AppTheme.accent
                                     : threadFormatToggle.hovered ? AppTheme.textPrimary
                                                                  : AppTheme.icon
                            }
                            Accessible.name: qsTr("Formatting")
                            ToolTip.text: panel.formatBarOpen ? qsTr("Hide formatting")
                                                              : qsTr("Show formatting")
                            ToolTip.visible: hovered
                            ToolTip.delay: 500
                            onClicked: {
                                panel.formatBarOpen = !panel.formatBarOpen
                                panel.focusComposer()
                            }
                        }
                        IconButton {
                            id: threadEmojiButton
                            objectName: "threadEmojiButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            readonly property int stackedColumn: threadMediaButton.stackedColumn
                                                 - (threadMediaButton.shown ? 1 : 0)
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked ? stackedColumn : 4
                            implicitWidth: 24; implicitHeight: 24
                            radius: AppTheme.radiusControl
                            iconName: "mood"
                            iconSize: 18
                            readonly property bool shown: panel.composerButtonShown("emoji")
                            visible: shown
                            enabled: pane.thread.state === ThreadController.Ready
                            Accessible.name: qsTr("Insert emoji")
                            onClicked: {
                                threadEmojiPicker.anchorItem = threadMiniComposer
                                threadEmojiPicker.open()
                            }
                        }
                        IconButton {
                            id: threadMediaButton
                            objectName: "threadMediaButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            readonly property bool shown: panel.composerButtonShown("media")
                            readonly property int stackedColumn: threadDictationButton.stackedColumn
                                                 - (threadDictationButton.shown ? 1 : 0)
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked ? stackedColumn : 5
                            implicitWidth: 24; implicitHeight: 24
                            radius: AppTheme.radiusControl
                            iconName: "gif_box"
                            iconSize: 18
                            visible: shown
                            enabled: pane.thread.state === ThreadController.Ready
                                     && (app.gif.available
                                         || app.stickers.available)
                            Accessible.name: qsTr("Insert a GIF or sticker")
                            ToolTip.text: !app.gif.available && !app.stickers.available
                                          ? qsTr("GIFs and stickers are unavailable "
                                                 + "on this backend")
                                          : panel.mediaPickerBothKinds
                                            ? qsTr("GIFs and stickers")
                                            : (app.gif.available ? qsTr("GIF")
                                                                 : qsTr("Sticker"))
                            ToolTip.visible: hovered
                            ToolTip.delay: 500
                            onClicked: panel.openThreadMediaPicker()
                        }
                        IconButton {
                            id: threadDictationButton
                            objectName: "threadDictationButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            readonly property bool shown: panel.dictationAvailable && !panel.voiceActive
                            readonly property int stackedColumn: threadMicButton.stackedColumn
                                                 - (threadMicButton.shown ? 1 : 0)
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked ? stackedColumn : 6
                            implicitWidth: 24; implicitHeight: 24
                            radius: AppTheme.radiusControl
                            iconName: "graphic_eq"
                            iconSize: 18
                            visible: shown
                            enabled: pane.thread.state === ThreadController.Ready
                            checkable: true
                            active: panel.dictationActive
                                    || panel.dictationProcessing
                            Accessible.name: qsTr("Dictate (on this device)")
                            Accessible.checkable: true
                            Accessible.checked: panel.dictationActive
                            ToolTip.text: panel.dictationActive
                                          || panel.dictationProcessing
                                          ? qsTr("Stop dictation")
                                          : qsTr("Dictate")
                            ToolTip.visible: hovered
                            ToolTip.delay: 500
                            Binding {
                                target: threadDictationButton
                                property: "checked"
                                value: panel.dictationActive
                            }
                            onClicked: panel.toggleThreadDictation()
                        }
                        IconButton {
                            id: threadMicButton
                            objectName: "threadMicButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            readonly property bool shown: !panel.voiceActive
                                                          && panel.composerButtonShown("voice")
                            readonly property int stackedColumn: threadVoicePill.stackedColumn
                                                 - (panel.voiceActive ? 1 : 0)
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked ? stackedColumn : 7
                            implicitWidth: 24; implicitHeight: 24
                            radius: AppTheme.radiusControl
                            iconName: "mic"
                            iconSize: 18
                            visible: shown
                            enabled: pane.thread.state === ThreadController.Ready
                                     && pane.thread.attachmentsSupported
                            Accessible.name: qsTr("Record a voice message")
                            ToolTip.text: qsTr("Record a voice message")
                            ToolTip.visible: hovered
                            ToolTip.delay: 500
                            onClicked: {
                                if (!app.startVoiceRecording("thread", panel.pane)) {
                                    panel.attachmentNotice =
                                        app.voiceRecordingBusy()
                                        ? qsTr("A recording is already in "
                                               + "progress.")
                                        : qsTr("Voice recording is "
                                               + "unavailable.")
                                    threadNoticeTimer.restart()
                                }
                            }
                        }
                        Rectangle {
                            id: threadVoicePill
                            objectName: "threadVoicePill"
                            readonly property var rec:
                                panel.voiceActive ? app.voiceRecorder : null
                            visible: panel.voiceActive
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            readonly property int stackedColumn: panel.pendingVoice !== null ? 7 : 8
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked ? stackedColumn : 8
                            implicitHeight: 24
                            implicitWidth: threadVoiceRow.implicitWidth + 14
                            radius: AppTheme.radiusPill
                            color: AppTheme.accentSoft
                            border.color: AppTheme.accent
                            border.width: 1
                            RowLayout {
                                id: threadVoiceRow
                                anchors.centerIn: parent
                                spacing: AppTheme.spacing6
                                Rectangle {
                                    id: threadVoiceDot
                                    width: 7; height: 7; radius: 3.5
                                    color: AppTheme.dangerFill
                                    property real t: 0
                                    opacity: (threadVoicePill.rec
                                              && threadVoicePill.rec.processing)
                                             || AppTheme.reducedMotion
                                             ? 1.0 : 0.35 + 0.65 * threadVoiceDot.t
                                    SequentialAnimation on t {
                                        running: panel.voiceActive
                                                 && !MotionPolicy.suspended
                                                 && !AppTheme.reducedMotion
                                        loops: Animation.Infinite
                                        NumberAnimation { from: 0; to: 1; duration: 700 }
                                        NumberAnimation { from: 1; to: 0; duration: 700 }
                                    }
                                }
                                Label {
                                    text: {
                                        var ms = threadVoicePill.rec
                                                 ? threadVoicePill.rec.durationMs : 0
                                        var total = Math.floor(ms / 1000)
                                        var m = Math.floor(total / 60)
                                        var s = total % 60
                                        return m + ":" + (s < 10 ? "0" : "") + s
                                    }
                                    color: AppTheme.text
                                    font.pixelSize:
                                        AppTheme.textMeta
                                    font.weight: AppTheme.weightStrong
                                }
                                IconButton {
                                    objectName: "threadVoicePauseButton"
                                    implicitWidth: 22; implicitHeight: 22
                                    iconName: threadVoicePill.rec
                                              && threadVoicePill.rec.paused
                                              ? "play_arrow" : "pause"
                                    iconSize: 14
                                    enabled: threadVoicePill.rec
                                             && threadVoicePill.rec.recording
                                    Accessible.name:
                                        threadVoicePill.rec
                                        && threadVoicePill.rec.paused
                                        ? qsTr("Resume recording")
                                        : qsTr("Pause recording")
                                    ToolTip.text: Accessible.name
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: {
                                        if (!threadVoicePill.rec)
                                            return
                                        if (threadVoicePill.rec.paused)
                                            threadVoicePill.rec.resume()
                                        else
                                            threadVoicePill.rec.pause()
                                    }
                                }
                                IconButton {
                                    objectName: "threadVoiceCancelButton"
                                    implicitWidth: 22; implicitHeight: 22
                                    iconName: "close"
                                    iconSize: 14
                                    Accessible.name: qsTr("Discard the recording")
                                    ToolTip.text: qsTr("Discard")
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: {
                                        panel.endVoiceSend()
                                        app.cancelVoiceRecording()
                                    }
                                }
                                IconButton {
                                    objectName: "threadVoiceDoneButton"
                                    implicitWidth: 22; implicitHeight: 22
                                    iconName: "check"
                                    iconSize: 14
                                    enabled: threadVoicePill.rec
                                             && threadVoicePill.rec.recording
                                    Accessible.name: qsTr("Finish and review")
                                    ToolTip.text: qsTr("Done")
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: {
                                        panel.voiceWantsPreview = true
                                        app.voiceRecorder.stop()
                                    }
                                }
                                IconButton {
                                    objectName: "threadVoiceSendButton"
                                    implicitWidth: 22; implicitHeight: 22
                                    fill: true
                                    iconName: "send"
                                    iconSize: 13
                                    enabled: threadVoicePill.rec
                                             && threadVoicePill.rec.recording
                                    Accessible.name: qsTr("Send the voice message")
                                    ToolTip.text: qsTr("Send")
                                    ToolTip.visible: hovered
                                    ToolTip.delay: 500
                                    onClicked: {
                                        pane.thread.reserveVoicePlace()
                                        app.voiceRecorder.stop()
                                    }
                                }
                            }
                        }
                        VoicePreviewBar {
                            objectName: "threadVoicePreview"
                            compact: true
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: panel.composerStacked ? 8 : 9
                            visible: panel.pendingVoice !== null
                            filePath: panel.pendingVoice
                                      ? panel.pendingVoice.filePath : ""
                            mime: panel.pendingVoice
                                  ? panel.pendingVoice.mime : ""
                            durationMs: panel.pendingVoice
                                        ? panel.pendingVoice.durationMs : 0
                            waveform: panel.pendingVoice
                                      ? panel.pendingVoice.waveform : []
                            onSendRequested: panel.sendPendingVoice()
                            onDiscardRequested: panel.discardPendingVoice()
                        }

                        IconButton {
                            objectName: "threadSendButton"
                            Layout.alignment: panel.composerExpanded ? Qt.AlignBottom : Qt.AlignVCenter
                            Layout.row: panel.composerStacked ? 2 : 0
                            Layout.column: 10
                            implicitWidth: 28; implicitHeight: 28
                            radius: AppTheme.radiusControl
                            fill: true
                            readonly property bool removingCaption:
                                pane.thread.canRemoveCaption
                                && (panel.richMode ? panel.threadRichBlank
                                                   : pane.thread.text.trim().length === 0)
                            iconName: pane.thread.inEdit ? "check" : "send"
                            iconSize: 16
                            enabled: pane.thread.state === ThreadController.Ready
                                     && (pane.thread.text.trim().length > 0
                                         || pane.thread.hasAttachments
                                         || pane.thread.canRemoveCaption)
                            Accessible.name: !pane.thread.inEdit
                                             ? qsTr("Send thread reply")
                                             : !pane.thread.inCaptionEdit
                                               ? qsTr("Save edit")
                                               : removingCaption
                                                 ? qsTr("Remove caption")
                                                 : qsTr("Save caption")
                            ToolTip.text: !pane.thread.inEdit
                                          ? qsTr("Send")
                                          : (pane.thread.inCaptionEdit
                                             && removingCaption)
                                            ? qsTr("Remove caption")
                                            : qsTr("Save")
                            ToolTip.visible: hovered
                            ToolTip.delay: 500
                            onClicked: panel.sendComposerText()
                        }
                    }

                    IconButton {
                        objectName: "threadComposerHeightButton"
                        readonly property Item editor: panel.richMode
                                                       ? threadRichFlick
                                                       : threadInputFlick
                        visible: panel.composerExpanded
                                 || (panel.richMode ? threadRichInput.lineCount
                                                    : threadComposerInput.lineCount) > 1
                        x: composerRow.x + editor.x + editor.width - width
                        y: composerRow.y + editor.y + 2
                        z: 1
                        width: 22; height: 22
                        radius: AppTheme.radiusControl
                        iconName: panel.composerExpanded ? "unfold_less" : "unfold_more"
                        iconSize: 16
                        Accessible.name: panel.composerExpanded
                                         ? qsTr("Collapse message box")
                                         : qsTr("Expand message box")
                        ToolTip.text: Accessible.name
                        ToolTip.visible: hovered
                        onClicked: {
                            panel.toggleComposerHeight()
                            Qt.callLater(function() { panel.focusComposer() })
                        }
                    }
                }
            }
        }
    }

    CreatePollDialog {
        id: threadCreatePollDialog
        objectName: "threadCreatePollDialog"
        pane: panel.pane
        target: panel.pane.thread
    }

    NativeFileDialog {
        id: threadAttachDialog
        purpose: "attach"
        title: qsTr("Attach files")
        currentFolder: app.defaultFileDialogFolder()
        fileMode: "openMany"
        onAccepted: {
            if (panel.threadPostBlocked) return
            pane.thread.addAttachments(selectedFiles)
        }
    }

    property string attachmentNotice: ""
    property int sizeVariantRequest: 0
    property int sizeVariantApplyRequest: 0
    property var sizeVariantAttachmentId: 0
    property string sizeVariantRendition: ""
    property var sizeVariantCounts: ({})
    property int sizeVariantPreviewRequest: 0
    property string paneId: pane ? pane.paneId : ""
    readonly property var dictation: (typeof app !== "undefined" && app
                                      && app.ai) ? app.ai.dictation : null
    readonly property bool dictationAvailable: {
        if (!panel.dictation || !app.ai || app.ai.revision < 0)
            return false
        return app.ai.availability("dictation") === "ready"
    }
    property bool dictationStartedHere: false
    readonly property bool dictationActive: panel.dictationStartedHere
                                            && panel.dictation
                                            ? panel.dictation.active : false
    readonly property bool dictationProcessing: panel.dictationStartedHere
                                                && panel.dictation
                                                ? panel.dictation.processing
                                                : false
    property int dictationSelectionStart: 0
    property int dictationSelectionEnd: 0
    property int dictationCursorPosition: 0
    Timer {
        id: threadNoticeTimer
        interval: 6000
        onTriggered: panel.attachmentNotice = ""
    }
    Shortcut {
        sequence: "Escape"
        enabled: panel.dictationActive || panel.dictationProcessing
        onActivated: panel.stopThreadDictation()
    }
    Connections {
        target: panel.dictation
        function onStateChanged() {
            if (panel.dictationStartedHere && panel.dictation
                    && !panel.dictation.active && !panel.dictation.processing)
                panel.dictationStartedHere = false
        }
        function onStopped(reasonId) {
            panel.dictationStartedHere = false
        }
        function onUtteranceReady(owner, text) {
            panel.insertThreadDictation(owner, text)
        }
        function onErrorChanged() {
            if (!panel.dictation || panel.dictation.errorText.length === 0)
                return
            panel.attachmentNotice = panel.dictation.errorText
            threadNoticeTimer.restart()
        }
    }
    Connections {
        target: pane.thread
        function onAttachmentRejected(reason) {
            panel.attachmentNotice = reason
            threadNoticeTimer.restart()
        }
    }
    AppMenu {
        id: threadSizeVariantMenu
        objectName: "threadSizeVariantMenu"
        property int row: -1
        property string previewSource: ""
        property var counts: ({})
        property string previewVariant: "original"
        function openFor(index, source, button) {
            sizeVariantRequest = 0
            sizeVariantPreviewRequest = 0
            row = index
            previewSource = source || ""
            counts = ({})
            previewVariant = "original"
            previewImage.source = ""
            previewLabel.text = ""
            var v = pane.thread.attachments.sizeVariants(index)
            sizeVariantAttachmentId = v.attachmentId || 0
            sizeVariantRendition = v.rendition || ""
            if (v.pending === true) {
                sizeVariantRequest = v.request
                panel.attachmentNotice = qsTr("Preparing the size choices…")
                threadNoticeTimer.restart()
                return
            }
            showCounts(v, button)
        }
        function sizeText(name, label, width, height) {
            if (width > 0 && height > 0)
                return qsTr("%1 (%2, %3×%4)")
                    .arg(name).arg(label || "").arg(width).arg(height)
            return qsTr("%1 (%2)").arg(name).arg(label || "")
        }
        function showCounts(v, button) {
            panel.attachmentNotice = ""
            if (!v || v.available !== true) {
                if (v && v.error && v.error.length > 0) {
                    panel.attachmentNotice = v.error
                    threadNoticeTimer.restart()
                }
                return
            }
            counts = v
            originalItem.text = sizeText(qsTr("Original"), v.originalLabel,
                                         v.originalWidth, v.originalHeight)
            balancedItem.visible = !!v.balanced
            balancedItem.text = v.balanced
                ? sizeText(qsTr("Balanced"), v.balanced.label,
                           v.balanced.width, v.balanced.height) : ""
            balancedItem.enabled = !!v.balanced && v.balanced.over !== true
            smallerItem.visible = !!v.smaller
            smallerItem.text = v.smaller
                ? sizeText(qsTr("Smaller"), v.smaller.label,
                           v.smaller.width, v.smaller.height) : ""
            smallerItem.enabled = !!v.smaller && v.smaller.over !== true
            previewChoice("original")
            if (button)
                popup(button, 0, button.height + AppTheme.spacing4)
            else
                popup()
        }
        function previewChoice(variant) {
            previewVariant = variant
            previewImage.source = ""
            previewLabel.text = ""
            if (!counts || counts.available !== true)
                return
            var r = pane.thread.attachments.previewSizeVariant(row, variant)
            if (r.pending === true) {
                sizeVariantPreviewRequest = r.request
                previewLabel.text = qsTr("Preparing the preview…")
                return
            }
            showPreview(r)
        }
        function showPreview(r) {
            if (!r || !r.image || r.error)
                return
            if ((r.attachmentId || 0) !== sizeVariantAttachmentId
                || (r.rendition || "") !== sizeVariantRendition
                || (r.variant || "") !== previewVariant)
                return
            previewImage.source = r.image
            previewLabel.text = qsTr("Preview %1 × %2").arg(r.width).arg(r.height)
        }
        function applyChoice(variant) {
            var result =
                pane.thread.attachments.applySizeVariantById(
                    sizeVariantAttachmentId, variant, sizeVariantRendition)
            if (result.pending === true) {
                sizeVariantApplyRequest = result.request
                panel.attachmentNotice = qsTr("Preparing the new copy…")
                threadNoticeTimer.restart()
                return
            }
            if (result.error && result.error.length > 0) {
                panel.attachmentNotice = result.error
                threadNoticeTimer.restart()
            }
        }
        MenuItem {
            objectName: "threadSizePreview"
            enabled: false
            implicitHeight: AppTheme.scaled(48)
            contentItem: RowLayout {
                spacing: AppTheme.spacing8
                Image {
                    id: previewImage
                    objectName: "threadSizePreviewImage"
                    Layout.preferredWidth: AppTheme.scaled(40)
                    Layout.preferredHeight: AppTheme.scaled(40)
                    fillMode: Image.PreserveAspectFit
                    asynchronous: true
                    cache: false
                    sourceSize.width: AppTheme.scaled(40)
                    sourceSize.height: AppTheme.scaled(40)
                }
                Label {
                    id: previewLabel
                    objectName: "threadSizePreviewLabel"
                    Layout.fillWidth: true
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    elide: Label.ElideRight
                }
            }
        }
        AppMenuItem {
            id: originalItem
            objectName: "threadSizeOriginalItem"
            iconName: "image"
            onHoveredChanged: if (hovered) threadSizeVariantMenu.previewChoice("original")
            onTriggered: threadSizeVariantMenu.applyChoice("original")
        }
        AppMenuItem {
            id: balancedItem
            objectName: "threadSizeBalancedItem"
            iconName: "fit_screen"
            onHoveredChanged: if (hovered) threadSizeVariantMenu.previewChoice("balanced")
            onTriggered: threadSizeVariantMenu.applyChoice("balanced")
        }
        AppMenuItem {
            id: smallerItem
            objectName: "threadSizeSmallerItem"
            iconName: "fit_screen"
            onHoveredChanged: if (hovered) threadSizeVariantMenu.previewChoice("smaller")
            onTriggered: threadSizeVariantMenu.applyChoice("smaller")
        }
    }
    Connections {
        target: pane.thread.attachments
        function onSizeVariantsReady(request, variants) {
            if (request === 0 || request !== panel.sizeVariantRequest)
                return
            if ((variants.attachmentId || 0) !== panel.sizeVariantAttachmentId
                || (variants.rendition || "") !== panel.sizeVariantRendition)
                return
            panel.sizeVariantRequest = 0
            panel.sizeVariantCounts = variants
            threadSizeVariantMenu.showCounts(variants, null)
        }
        function onSizeVariantPreviewReady(request, preview) {
            if (request === 0 || request !== panel.sizeVariantPreviewRequest)
                return
            panel.sizeVariantPreviewRequest = 0
            threadSizeVariantMenu.showPreview(preview)
        }
        function onSizeVariantApplied(request, error) {
            if (request !== panel.sizeVariantApplyRequest)
                return
            panel.sizeVariantApplyRequest = 0
            if (error && error.length > 0) {
                panel.attachmentNotice = error
                threadNoticeTimer.restart()
            } else {
                panel.attachmentNotice = ""
            }
        }
    }

    readonly property bool voiceActive:
        app.voiceOwner === "thread" && app.voiceOwnerPane === panel.pane
    Connections {
        target: pane.thread
        // A reload or an error of the same thread keeps the recording.
        function onStateChanged() {
            var key = panel.threadKey()
            if (key === panel.voiceThread)
                return
            panel.voiceThread = key
            panel.leaveVoiceTarget()
        }
    }
    Connections {
        target: pane
        function onTargetChanged() {
            panel.leaveVoiceTarget()
        }
    }
    Connections {
        target: panel.voiceActive ? app.voiceRecorder : null
        function onReady(filePath, mime, durationMs, waveform) {
            var capped = app.voiceRecorder.endedByCap === true
            if (panel.threadPostBlocked) {
                panel.endVoiceSend()
                app.endVoiceRecording()
                panel.voiceWantsPreview = false
                app.discardPreparedVoice(filePath)
                return
            }
            var canSend = panel.voiceSending
                          || pane.thread.state === ThreadController.Ready
            if (panel.voiceWantsPreview || !canSend
                    || (capped && !panel.voiceSending)) {
                app.keepVoiceForReview(filePath)
                panel.endVoiceSend()
                app.endVoiceRecording()
                panel.voiceWantsPreview = false
                panel.discardPendingVoice()
                panel.pendingVoice = { filePath: filePath, mime: mime,
                                       durationMs: durationMs,
                                       waveform: waveform }
                if (capped) {
                    panel.attachmentNotice =
                        qsTr("The recording reached the maximum length. "
                             + "Listen to it, then send or discard it.")
                    threadNoticeTimer.restart()
                }
                return
            }
            panel.voiceWantsPreview = false
            app.sendRecordedVoice(pane, "thread", filePath, mime, durationMs,
                                  waveform)
        }
        function onRecovered(filePath, mime, durationMs, waveform, reason) {
            panel.endVoiceSend()
            panel.voiceWantsPreview = false
            if (panel.threadPostBlocked) {
                app.endVoiceRecording()
                app.discardPreparedVoice(filePath)
                return
            }
            app.keepVoiceForReview(filePath)
            app.endVoiceRecording()
            panel.discardPendingVoice()
            panel.pendingVoice = { filePath: filePath, mime: mime,
                                   durationMs: durationMs,
                                   waveform: waveform }
            panel.attachmentNotice = reason === "disconnect"
                ? qsTr("The microphone was disconnected. The recording was kept — review it below.")
                : qsTr("The recording reached the maximum length and was kept — review it below.")
            threadNoticeTimer.restart()
        }
        function onCapApproaching() {
            panel.attachmentNotice =
                qsTr("Approaching the %1-minute recording limit; the recording will stop and be kept for review.")
                    .arg(Math.round(app.voiceRecorder.maxDurationMs / 60000))
            threadNoticeTimer.restart()
        }
        function onFailed(message) {
            panel.endVoiceSend()
            app.endVoiceRecording()
            panel.voiceWantsPreview = false
            panel.attachmentNotice = message
            threadNoticeTimer.restart()
        }
    }

    property var pendingVoice: null
    property bool voiceWantsPreview: false
    property string voiceThread: ""
    function threadKey() {
        return pane && pane.thread
            ? pane.thread.roomId + "\n" + pane.thread.rootEventId : ""
    }
    readonly property bool voiceSending:
        pane && pane.thread ? pane.thread.voiceSending : false
    function endVoiceSend() {
        if (panel.voiceActive && pane && pane.thread)
            pane.thread.releaseVoicePlace()
    }
    function leaveVoiceTarget() {
        panel.voiceWantsPreview = false
        panel.discardPendingVoice()
    }
    function sendPendingVoice() {
        if (!panel.pendingVoice || panel.threadPostBlocked
                || pane.thread.state !== ThreadController.Ready)
            return
        var v = panel.pendingVoice
        panel.pendingVoice = null
        app.sendRecordedVoice(pane, "thread", v.filePath, v.mime, v.durationMs,
                              v.waveform)
    }
    function discardPendingVoice() {
        if (!panel.pendingVoice)
            return
        var v = panel.pendingVoice
        panel.pendingVoice = null
        if (typeof app !== "undefined" && app)
            app.discardPreparedVoice(v.filePath)
    }
    Component.onDestruction: panel.discardPendingVoice()

    EmojiPicker {
        id: threadEmojiPicker
        objectName: "threadEmojiPicker"
        mode: "composer"
        closeAfterSelection: false
        onEmojiChosen: (emoji) => panel.insertPickedEmoji(emoji)
        // Sending looks the name up again.
        onCustomChosen: (row) => panel.insertPickedEmoji(
            ":" + (row.key || row.shortcode) + ": ")
        onClosed: Qt.callLater(function () {
            panel.activeThreadEditor().forceActiveFocus()
        })
    }

    property bool threadEmojiPopupDismissed: false
    property bool threadEmojiAutoConverting: false
    EmojiCompletionPopup {
        id: threadEmojiPopup
        objectName: "threadEmojiCompletionPopup"
        shortcutEditor: panel.activeThreadEditor()
        sharedShortcutsEnabled: !panel.vimNormal && !threadMentionPopup.visible
        onDismissRequested: {
            panel.threadEmojiPopupDismissed = true
            threadEmojiPopup.close()
        }
        onChosen: (entry) => panel.acceptThreadEmoji(entry)
    }
    function applyThreadEmojiEdit(editor, edit) {
        if (!edit || edit.start === undefined)
            return false
        panel.threadEmojiAutoConverting = true
        editor.remove(edit.start, edit.start + edit.length)
        editor.insert(edit.start, edit.replacement)
        editor.cursorPosition = edit.cursor
        panel.threadEmojiAutoConverting = false
        return true
    }
    function acceptThreadEmoji(entry) {
        var editor = panel.activeThreadEditor()
        panel.applyThreadEmojiEdit(editor, pane.composer.emojiCompletionEdit(
            editor.getText(0, editor.length), editor.cursorPosition, entry))
        threadEmojiPopup.close()
    }
    property var threadEmojiUndo: null
    function checkThreadEmojiAutoConvert(editor) {
        if (panel.threadEmojiAutoConverting || panel.richSyncing)
            return
        var text = editor.getText(0, editor.length)
        var edit = pane.composer.shortcodeAutoConvertEdit(text, editor.cursorPosition)
        if (panel.applyThreadEmojiEdit(editor, edit))
            panel.threadEmojiUndo = {
                start: edit.start, emoji: edit.replacement, cursor: edit.cursor,
                original: text.substr(edit.start, edit.length)
            }
    }
    // Backspace or Undo right after an auto-conversion puts the shortcode back for good.
    function undoThreadEmojiAutoConvert(editor, event) {
        var u = panel.threadEmojiUndo
        panel.threadEmojiUndo = null
        if (!u || !((event.key === Qt.Key_Backspace && event.modifiers === Qt.NoModifier)
                    || event.matches(StandardKey.Undo))
                || editor.cursorPosition !== u.cursor
                || editor.getText(u.start, u.start + u.emoji.length) !== u.emoji)
            return false
        pane.composer.keepShortcodeLiteral(u.original.slice(1, -1))
        panel.applyThreadEmojiEdit(editor, {
            start: u.start, length: u.emoji.length, replacement: u.original,
            cursor: u.start + u.original.length + 1
        })
        event.accepted = true
        return true
    }
    function updateThreadEmojiState() {
        var editor = panel.activeThreadEditor()
        if (threadMentionPopup.visible || !editor || !editor.activeFocus
                || !pane.thread.active || panel.threadEmojiPopupDismissed
                || panel.vimNormal) {
            threadEmojiPopup.close()
            return
        }
        var comps = pane.composer.emojiCompletionsForText(
            editor.getText(0, editor.length), editor.cursorPosition)
        if (comps.length > 0) {
            threadEmojiPopup.completions = comps
            var flick = panel.richMode ? threadRichFlick : threadInputFlick
            var p = flick.mapToItem(Overlay.overlay, 0, 0)
            threadEmojiPopup.anchorInputTop = Qt.point(p.x, p.y)
            threadEmojiPopup.anchorWidth = flick.width
            if (!threadEmojiPopup.visible)
                threadEmojiPopup.open()
        } else if (threadEmojiPopup.visible) {
            threadEmojiPopup.close()
        }
    }
    function handleThreadEmojiKey(event) {
        if (!threadEmojiPopup.visible)
            return false
        switch (event.key) {
        case Qt.Key_Down: threadEmojiPopup.moveDown(); break
        case Qt.Key_Up: threadEmojiPopup.moveUp(); break
        case Qt.Key_Tab:
        case Qt.Key_Return:
        case Qt.Key_Enter: threadEmojiPopup.accept(); break
        case Qt.Key_Escape:
            panel.threadEmojiPopupDismissed = true
            threadEmojiPopup.close()
            break
        default: return false
        }
        event.accepted = true
        return true
    }

    property int threadMentionTokenStart: -1
    MentionPopup {
        id: threadMentionPopup
        objectName: "threadMentionPopup"
        suggestions: pane.mentionSuggestions
        onChosen: (userId, displayName) =>
            panel.insertThreadMention(userId, displayName)
        onVisibleChanged: panel.refreshThreadMentionHighlight()
    }
    property string lastThreadMentionScanText: ""
    property int lastThreadMentionScanCursor: -1
    function updateThreadMentionState() {
        if (panel.richMode)
            return
        if (threadComposerInput.text === panel.lastThreadMentionScanText
            && threadComposerInput.cursorPosition
               === panel.lastThreadMentionScanCursor)
            return
        panel.lastThreadMentionScanText = threadComposerInput.text
        panel.lastThreadMentionScanCursor = threadComposerInput.cursorPosition
        if (!pane.thread.active || panel.vimNormal) {
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
            panel.refreshThreadMentionHighlight()
            return
        }
        var tok = pane.thread.mentionTokenAt(threadComposerInput.text,
                                            threadComposerInput.cursorPosition)
        if (tok && tok.active === true) {
            panel.threadMentionTokenStart = tok.start
            pane.mentionSuggestions.roomId = pane.thread.roomId
            pane.mentionSuggestions.query = tok.query
            threadMentionPopup.query = tok.query
            var p = threadInputFlick.mapToItem(Overlay.overlay, 0, 0)
            threadMentionPopup.anchorInputTop = Qt.point(p.x, p.y)
            threadMentionPopup.anchorWidth = threadInputFlick.width
            threadMentionPopup.tokenActive = true
            if (threadMentionPopup.shouldShow && !threadMentionPopup.visible)
                threadMentionPopup.open()
        } else {
            panel.threadMentionTokenStart = -1
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
        }
        panel.refreshThreadMentionHighlight()
    }
    property var threadMentionHighlightRanges: []
    function refreshThreadMentionHighlight() {
        var ranges = []
        var live = pane.thread.mentionRanges
        for (var k = 0; k < live.length; ++k)
            ranges.push({ start: live[k].start, length: live[k].length })
        var current = panel.threadMentionHighlightRanges
        if (current.length === ranges.length) {
            var same = true
            for (var i = 0; i < ranges.length; ++i) {
                if (current[i].start !== ranges[i].start
                    || current[i].length !== ranges[i].length) {
                    same = false
                    break
                }
            }
            if (same)
                return
        }
        panel.threadMentionHighlightRanges = ranges
    }
    Connections {
        target: pane.thread
        function onMentionRangesChanged() {
            panel.refreshThreadMentionHighlight()
        }
    }

    readonly property bool threadSpellActive: app.spell !== null
                                              && app.spell !== undefined
                                              && app.spell.available
                                              && app.spell.enabled
    property var threadSpellUnderlines: []
    property string threadSpellMenuWord: ""
    property int threadSpellMenuStart: -1
    property int threadSpellMenuLength: 0
    property var threadSpellMenuSuggestions: []

    property var threadRichSpellUnderlines: []
    property bool threadRichBlank: true
    function refreshThreadRichBlank() {
        panel.threadRichBlank =
            !pane.richComposer
            || pane.richComposer.documentIsBlank(threadRichInput.textDocument)
    }

    function forwardTimelineKey(actionId) {
        if (!replyList.visible || threadMentionPopup.visible)
            return false
        if (actionId === "timeline.pageUp" || actionId === "timeline.pageDown") {
            var ed = panel.activeThreadEditor()
            var r = ed.cursorRectangle
            var first = ed.positionToRectangle(0)
            var last = ed.positionToRectangle(ed.length)
            var slack = r.height * 0.5
            var canMove = actionId === "timeline.pageUp"
                ? r.y > first.y + slack
                : r.y < last.y - slack
            if (canMove)
                return false
        }
        return replyList.runKeyAction(actionId)
    }

    function leaveComposerForward(editor) {
        var next = editor.nextItemInFocusChain(true)
        if (next && next !== editor)
            next.forceActiveFocus(Qt.TabFocusReason)
    }

    function insertPickedEmoji(text) {
        var editor = panel.activeThreadEditor()
        editor.insert(editor.cursorPosition, text)
    }
    function activeThreadEditor() {
        return panel.richMode ? threadRichInput : threadComposerInput
    }
    function insertQuoteText(text) {
        if (!pane.thread.active)
            return false
        if (panel.richMode) {
            var current = pane.richComposer.toMarkdown(threadRichInput.textDocument)
            var separator = current === "" || current.endsWith("\n") ? "" : "\n"
            pane.thread.text = current + separator + text
            panel.activeThreadEditor().forceActiveFocus()
            return true
        }
        var editor = panel.activeThreadEditor()
        if (!editor)
            return false
        if (editor.selectionStart !== editor.selectionEnd)
            editor.remove(editor.selectionStart, editor.selectionEnd)
        editor.insert(editor.cursorPosition, text)
        editor.forceActiveFocus()
        return true
    }
    function captureThreadDictationCursor() {
        var editor = panel.activeThreadEditor()
        panel.dictationSelectionStart = editor.selectionStart
        panel.dictationSelectionEnd = editor.selectionEnd
        panel.dictationCursorPosition = editor.cursorPosition
    }
    function threadDictationOwnerMatches(owner) {
        if (!panel.dictation || !owner
                || typeof app.dictationOwner !== "function")
            return false
        if (String(owner.threadRootId || "").length === 0)
            return false
        var expected = app.dictationOwner("thread", panel.paneId)
        return String(owner.accountId || "") === String(expected.accountId || "")
            && String(owner.roomId || "") === String(expected.roomId || "")
            && String(owner.paneId || "") === String(expected.paneId || "")
            && String(owner.threadRootId || "")
               === String(expected.threadRootId || "")
            && Number(owner.composerGeneration || 0)
               === Number(expected.composerGeneration || 0)
    }
    function startThreadDictation() {
        if (!panel.dictation || !panel.dictationAvailable
                || pane.thread.state !== ThreadController.Ready)
            return
        panel.captureThreadDictationCursor()
        if (panel.dictation.start(app.dictationOwner("thread", panel.paneId)))
            panel.dictationStartedHere = true
    }
    function stopThreadDictation() {
        if (panel.dictation)
            panel.dictation.stop()
    }
    function toggleThreadDictation() {
        if (!panel.dictation)
            return
        if (panel.dictationActive || panel.dictationProcessing)
            panel.stopThreadDictation()
        else
            panel.startThreadDictation()
    }
    function insertThreadDictation(owner, text) {
        if (!panel.threadDictationOwnerMatches(owner))
            return
        var editor = panel.activeThreadEditor()
        var start = Math.min(panel.dictationSelectionStart,
                             panel.dictationSelectionEnd)
        var end = Math.max(panel.dictationSelectionStart,
                           panel.dictationSelectionEnd)
        if (start === end)
            start = end = panel.dictationCursorPosition
        start = Math.max(0, Math.min(start, editor.length))
        end = Math.max(start, Math.min(end, editor.length))
        var body = String(text || "").trim()
        if (body.length === 0)
            return
        var before = start > 0 ? editor.getText(start - 1, start) : ""
        var after = end < editor.length ? editor.getText(end, end + 1) : ""
        if (before.length > 0 && !/\s/.test(before)
                && ".,!?;:%)]}".indexOf(body.charAt(0)) < 0)
            body = " " + body
        if (after.length > 0 && !/\s/.test(after)
                && ".,!?;:%)]}".indexOf(after) < 0)
            body += " "
        if (panel.richMode)
            pane.richComposer.replaceRange(editor.textDocument, start,
                                          end - start, body)
        else {
            editor.remove(start, end)
            editor.insert(start, body)
        }
        var caret = start + body.length
        editor.cursorPosition = caret
        panel.dictationSelectionStart = caret
        panel.dictationSelectionEnd = caret
        panel.dictationCursorPosition = caret
        if (!panel.richMode)
            pane.thread.text = threadComposerInput.text
        editor.forceActiveFocus()
    }
    function holdsKeyboard() {
        for (var it = panel.Window.activeFocusItem; it; it = it.parent) {
            if (it === panel)
                return true
        }
        return threadEmojiPicker.opened || threadGifPicker.opened
                || threadStickerPicker.opened
    }
    // True when this shortcut belongs to the thread, so the room's box must
    // not answer it: the keyboard is in the thread, or it covers the room.
    function takeComposerShortcut(action, coversRoom) {
        if (!panel.visible || !(coversRoom || panel.holdsKeyboard()))
            return false
        if (!panel.composerFocusable || panel.threadPostBlocked)
            return true
        if (action === "attach") {
            if (pane.thread.attachmentsSupported)
                threadAttachDialog.open()
        } else if (action === "emoji") {
            if (threadEmojiPicker.opened) {
                threadEmojiPicker.close()
            } else {
                threadGifPicker.close()
                threadStickerPicker.close()
                threadEmojiPicker.anchorItem = threadMiniComposer
                threadEmojiPicker.open()
            }
        } else if (action === "media") {
            panel.openThreadMediaPicker()
        }
        return true
    }
    readonly property bool composerFocusable:
        pane.thread.state === ThreadController.Ready
        && panel.activeThreadEditor().enabled
    readonly property bool selectionFocusable:
        pane.thread.state === ThreadController.Ready && replyList.visible
        && replyList.count > 0
    function focusComposer() {
        if (!panel.composerFocusable)
            return false
        replyList.selectedEventId = ""
        panel.activeThreadEditor().forceActiveFocus()
        return true
    }
    function jumpToNewestReply() {
        pane.threadScroll.cancel()
        replyList.followLatest = true
        replyList.positionViewAtEnd()
        pane.thread.markRead()
        panel.saveThreadScrollPosition()
    }
    function jumpToNewestReplyAndCompose() {
        if (panel.selectionFocusable)
            panel.jumpToNewestReply()
        return panel.focusComposer()
    }
    function focusMessageSelection(latest) {
        if (!panel.selectionFocusable)
            return false
        return replyList.enterMessageSelection(latest)
    }
    function threadSpellEditorText() {
        return panel.richMode ? threadRichInput.getText(0, threadRichInput.length)
                              : threadComposerInput.text
    }
    function threadSpellSkipRanges() {
        if (panel.richMode)
            return pane.richComposer.spellSkipRanges(threadRichInput.textDocument)
        return pane.thread.mentionRanges
    }
    readonly property bool threadAutocorrectActive: panel.threadSpellActive
                                                    && app.spell.autocorrectEnabled
    SpellAutocorrect {
        id: threadPlainAutocorrect
        objectName: "threadPlainAutocorrect"
        editor: threadComposerInput
        active: panel.threadAutocorrectActive && !panel.richMode
        textFn: function () { return threadComposerInput.text }
        skipFn: function () { return pane.thread.mentionRanges }
    }
    SpellAutocorrect {
        id: threadRichAutocorrect
        objectName: "threadRichAutocorrect"
        editor: threadRichInput
        active: panel.threadAutocorrectActive && panel.richMode
        textFn: function () {
            return threadRichInput.getText(0, threadRichInput.length)
        }
        skipFn: function () {
            return pane.richComposer.spellSkipRanges(threadRichInput.textDocument)
        }
        replaceFn: function (start, length, text) {
            pane.richComposer.replaceRange(threadRichInput.textDocument, start,
                                          length, text)
        }
    }
    function threadSpellWindow(editor, flick) {
        var top = Math.max(0, flick.contentY - flick.height)
        var bottom = flick.contentY + 2 * Math.max(flick.height, 1)
        var from = editor.positionAt(0, top)
        var to = editor.positionAt(editor.width, bottom)
        return { from: from, to: Math.max(from + 1, to + 1) }
    }

    function threadSpellUnderlineRects(editor, ranges) {
        var out = []
        for (var i = 0; i < ranges.length; ++i) {
            var start = ranges[i].start
            var end = start + ranges[i].length
            var p = start
            var guard = 0
            while (p < end && guard++ < 64) {
                var head = editor.positionToRectangle(p)
                var q = end
                var tail = editor.positionToRectangle(q)
                if (tail.y !== head.y) {
                    while (q > p + 1
                           && editor.positionToRectangle(q).y !== head.y)
                        --q
                    tail = editor.positionToRectangle(q)
                }
                var w = tail.x - head.x
                if (w > 0)
                    out.push({ x: head.x,
                               y: head.y + head.height - 2,
                               w: w })
                p = q
            }
        }
        return out
    }

    function refreshThreadSpellUnderlines() {
        if (!panel.threadSpellActive || panel.richMode
            || threadComposerInput.text.length === 0) {
            if (panel.threadSpellUnderlines.length > 0)
                panel.threadSpellUnderlines = []
            return
        }
        var w = panel.threadSpellWindow(threadComposerInput, threadInputFlick)
        var ranges = app.spell.misspelledRanges(
            threadComposerInput.text,
            threadComposerInput.cursorPosition,
            pane.thread.mentionRanges, w.from, w.to)
        panel.threadSpellUnderlines =
            panel.threadSpellUnderlineRects(threadComposerInput, ranges)
    }

    function refreshThreadRichSpellUnderlines() {
        if (!panel.threadSpellActive || !panel.richMode
            || threadRichInput.length === 0) {
            if (panel.threadRichSpellUnderlines.length > 0)
                panel.threadRichSpellUnderlines = []
            return
        }
        var w = panel.threadSpellWindow(threadRichInput, threadRichFlick)
        var ranges = app.spell.misspelledRanges(panel.threadSpellEditorText(),
                                                threadRichInput.cursorPosition,
                                                panel.threadSpellSkipRanges(),
                                                w.from, w.to)
        panel.threadRichSpellUnderlines =
            panel.threadSpellUnderlineRects(threadRichInput, ranges)
    }

    function prepareThreadSpellMenu(mx, my) {
        panel.threadSpellMenuWord = ""
        panel.threadSpellMenuStart = -1
        panel.threadSpellMenuLength = 0
        panel.threadSpellMenuSuggestions = []
        if (!panel.threadSpellActive)
            return
        var editor = panel.activeThreadEditor()
        var text = panel.threadSpellEditorText()
        var hit = app.spell.wordAt(text, editor.positionAt(mx, my))
        if (!hit || hit.word === "")
            return
        var wrong = app.spell.misspelledRanges(text, -1,
                                               panel.threadSpellSkipRanges(),
                                               hit.start, hit.start + hit.length)
        var rejected = false
        for (var i = 0; i < wrong.length; ++i) {
            if (wrong[i].start === hit.start) {
                rejected = true
                break
            }
        }
        if (!rejected)
            return
        panel.threadSpellMenuWord = hit.word
        panel.threadSpellMenuStart = hit.start
        panel.threadSpellMenuLength = hit.length
        panel.threadSpellMenuSuggestions =
            app.spell.suggestions(hit.word).slice(0, 5)
    }

    function applyThreadSpellSuggestion(replacement) {
        if (panel.threadSpellMenuStart < 0 || replacement === undefined
            || replacement === "")
            return
        var at = panel.threadSpellMenuStart
        if (panel.richMode) {
            pane.richComposer.replaceRange(threadRichInput.textDocument, at,
                                          panel.threadSpellMenuLength, replacement)
            threadRichInput.cursorPosition = at + replacement.length
            threadRichInput.forceActiveFocus()
        } else {
            threadComposerInput.remove(at, at + panel.threadSpellMenuLength)
            threadComposerInput.insert(at, replacement)
            threadComposerInput.cursorPosition = at + replacement.length
            threadComposerInput.forceActiveFocus()
        }
    }

    Connections {
        target: app.spell
        function onDictionaryChanged() {
            panel.refreshThreadSpellUnderlines()
            panel.refreshThreadRichSpellUnderlines()
        }
        function onEnabledChanged() {
            panel.refreshThreadSpellUnderlines()
            panel.refreshThreadRichSpellUnderlines()
        }
    }

    function insertThreadMention(userId, displayName) {
        if (panel.richMode) {
            panel.insertThreadRichMention(userId, displayName)
            return
        }
        var newCursor = pane.thread.insertMention(
            userId, displayName, panel.threadMentionTokenStart,
            threadComposerInput.cursorPosition)
        if (threadComposerInput.text !== pane.thread.text)
            threadComposerInput.text = pane.thread.text
        threadComposerInput.cursorPosition = newCursor
        threadMentionPopup.close()
        threadComposerInput.forceActiveFocus()
    }
    Connections {
        target: pane.thread
        function onTextChanged() {
            if (threadComposerInput.text !== pane.thread.text)
                threadComposerInput.text = pane.thread.text
            if (!panel.richMode || panel.richSyncing)
                return
            var current = pane.richComposer.toMarkdown(threadRichInput.textDocument)
            if (current.trim() === pane.thread.text.trim())
                return
            panel.richSyncing = true
            pane.richComposer.loadMarkdown(threadRichInput.textDocument,
                                          pane.thread.text)
            panel.richSyncing = false
        }
    }

    EmojiPicker {
        id: threadReactionPicker
        objectName: "threadReactionPicker"
        mode: "reaction"
        property string targetEventId: ""
        property string targetTimelineId: ""
        onOpened: {
            replyList.emojiPickerOpen = true
            replyList.claimTransientInteraction("picker")
        }
        onClosed: {
            replyList.emojiPickerOpen = false
            replyList.releaseTransientInteraction("tone", "")
            replyList.releaseTransientInteraction("picker", "")
            targetEventId = ""
            targetTimelineId = ""
        }
        onToneOpened: replyList.claimTransientInteraction("tone")
        onToneClosed: replyList.releaseTransientInteraction("tone", "picker")
        onEmojiChosen: (emoji) => {
            // Through the thread model, never pane.composer: the room timeline
            // hides threaded events, so the reaction would be a no-op there.
            // The model passes its composite id, decomposed before the FFI.
            if (targetEventId !== "" && targetTimelineId === pane.thread.model.roomId
                    && !app.accountSwitching)
                pane.thread.model.toggleReaction(targetEventId, emoji)
        }
    }
    MemberProfilePopover {
        id: threadSenderProfile
        pane: panel.pane
        parent: Overlay.overlay
        onOpened: replyList.claimTransientInteraction("profile")
        onClosed: replyList.releaseTransientInteraction("profile")
    }
    Connections {
        target: pane
        function onTargetChanged() {
            threadReactionPicker.close()
            threadSenderProfile.close()
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
            replyList.transientInteractionOwner = ""
        }
    }

    readonly property var hiddenComposerButtons:
        app.settings ? app.settings.hiddenComposerButtons : []
    function composerButtonShown(key) {
        return panel.hiddenComposerButtons.indexOf(key) < 0
    }
    readonly property bool mediaPickerBothKinds:
        app.gif.available && app.stickers.available
    property string mediaPickerKind: "gif"
    function effectiveMediaKind() {
        if (panel.mediaPickerKind === "sticker" && app.stickers.available)
            return "sticker"
        if (app.gif.available)
            return "gif"
        return app.stickers.available ? "sticker" : "gif"
    }
    function openThreadMediaPicker() {
        if (threadGifPicker.opened || threadStickerPicker.opened) {
            threadGifPicker.close()
            threadStickerPicker.close()
            return
        }
        panel.swapThreadMediaPicker(panel.effectiveMediaKind())
    }
    function swapThreadMediaPicker(kind) {
        panel.mediaPickerKind = kind
        threadEmojiPicker.close()
        if (kind === "sticker") {
            threadGifPicker.close()
            threadStickerPicker.anchorItem = threadMiniComposer
            threadStickerPicker.open()
        } else {
            threadStickerPicker.close()
            threadGifPicker.anchorItem = threadMiniComposer
            threadGifPicker.open()
        }
    }

    GifPicker {
        id: threadGifPicker
        target: "thread"
        offerKindTabs: panel.mediaPickerBothKinds
        onKindRequested: (kind) => panel.swapThreadMediaPicker(kind)
        onGifChosen: (result) => panel.onThreadGifPicked(result)
        onClosed: Qt.callLater(function () {
            panel.activeThreadEditor().forceActiveFocus()
        })
    }

    function onThreadGifPicked(result) {
        if (panel.threadPostBlocked) return
        app.gifSend.sendToThread(pane.thread.roomId, pane.thread.rootEventId,
                                 result, pane.thread.replyToEventId)
        pane.thread.cancelReply()
    }

    StickerPicker {
        id: threadStickerPicker
        target: "thread"
        offerKindTabs: panel.mediaPickerBothKinds
        onKindRequested: (kind) => panel.swapThreadMediaPicker(kind)
        onStickerChosen: (image) => panel.onThreadStickerPicked(image)
        onClosed: Qt.callLater(function () {
            panel.activeThreadEditor().forceActiveFocus()
        })
    }

    function onThreadStickerPicked(image) {
        if (panel.threadPostBlocked) return
        app.stickers.sendToThread(pane.thread.roomId, pane.thread.rootEventId,
                                  image, pane.thread.replyToEventId)
        pane.thread.cancelReply()
    }

    property bool formatBarOpen: false
    property int threadFormatTick: 0
    readonly property var threadFormatFlags: {
        var _tick = panel.threadFormatTick
        if (!panel.formatBarOpen)
            return ({})
        var field = panel.richMode ? threadRichInput : threadComposerInput
        var _at = field.cursorPosition + field.length
        return panel.richMode
            ? pane.richComposer.formatState(threadRichInput.textDocument,
                                            field.selectionStart, field.selectionEnd)
            : pane.composer.formatState(field.text, field.selectionStart,
                                        field.selectionEnd)
    }
    function applyThreadFormat(format) {
        if (panel.richMode) {
            panel.applyThreadRichFormat(format)
            return
        }
        if (format === "underline")
            return
        var result = pane.composer.toggleFormat(format,
                                               threadComposerInput.text,
                                               threadComposerInput.selectionStart,
                                               threadComposerInput.selectionEnd)
        threadComposerInput.text = result.text
        pane.thread.text = result.text
        threadComposerInput.select(result.selectionStart, result.selectionEnd)
        threadComposerInput.forceActiveFocus()
    }

    readonly property bool richMode: app.settings
                                     && app.settings.composerMode === "rich"
    property bool richSyncing: false
    property string commandErrorText: ""
    onRichModeChanged: {
        panel.threadSpellUnderlines = []
        panel.threadRichSpellUnderlines = []
        threadPlainAutocorrect.reset()
        threadRichAutocorrect.reset()
        panel.refreshThreadRichBlank()
        if (panel.richMode)
            threadRichSpellTimer.restart()
        else
            threadSpellTimer.restart()
        if (panel.richMode) {
            panel.richSyncing = true
            if (pane.thread.text !== panel.richTextAtLeave)
                pane.richComposer.loadMarkdownLines(threadRichInput.textDocument,
                                                   pane.thread.text)
            panel.richSyncing = false
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
            Qt.callLater(function () { threadRichInput.forceActiveFocus() })
        } else {
            if (pane.richComposer.toMarkdown(threadRichInput.textDocument).trim()
                    === pane.thread.text.trim())
                pane.thread.text = pane.richComposer.markdownForPlainBox(
                    threadRichInput.textDocument)
            panel.richTextAtLeave = pane.thread.text
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
            Qt.callLater(function () { threadComposerInput.forceActiveFocus() })
        }
    }
    readonly property int editLastThreadScanRows: 200
    function editLastOwnThreadMessage() {
        if (pane.thread.state !== ThreadController.Ready
                || pane.thread.hasAttachments || pane.thread.inEdit
                || pane.thread.text.length > 0)
            return false
        var empty = panel.richMode
            ? threadRichInput.getText(0, threadRichInput.length).trim().length === 0
            : threadComposerInput.text.length === 0
        if (!empty)
            return false
        var m = pane.thread.model
        if (!m)
            return false
        var oldest = Math.max(0, m.count - panel.editLastThreadScanRows)
        for (var row = m.count - 1; row >= oldest; --row) {
            var id = m.eventIdAt(row)
            if (id === "" || !m.canEditEvent(id))
                continue
            var p = typeof m.editPayloadForEvent === "function"
                ? m.editPayloadForEvent(id) : null
            if (p && p.isMediaCaption !== undefined) {
                pane.thread.beginEdit(id, p.body || "", p.sanitizedHtml || "",
                                      m.roomId, p.isMediaCaption === true,
                                      p.label || "")
            } else {
                pane.thread.beginEdit(id, m.visibleTextForEvent(id),
                                      m.sanitizedHtmlForEvent(id), m.roomId)
            }
            return true
        }
        return false
    }
    function sendComposerText() {
        if (pane.thread.state !== ThreadController.Ready
                || panel.threadPostBlocked)
            return
        if (panel.richMode) {
            var plain = threadRichInput.getText(0, threadRichInput.length).trim()
            if (plain.length === 0 && !pane.thread.hasAttachments
                    && !pane.thread.canRemoveCaption)
                return
            if (pane.thread.commandError.length > 0
                    && panel.commandErrorText === plain) {
                pane.thread.sendTextBypassingCommands(plain)
            } else {
                pane.richComposer.sendDocumentToThread(threadRichInput.textDocument)
            }
            panel.commandErrorText = pane.thread.commandError.length > 0 ? plain : ""
            if (pane.thread.commandError.length === 0) {
                panel.composerExpanded = false
                replyList.followLatest = true
                replyList.scrollToEndDeferredIfFollowing()
            }
            return
        }
        var body = threadComposerInput.text.trim()
        if (body.length === 0 && !pane.thread.hasAttachments
                && !pane.thread.canRemoveCaption)
            return
        if (pane.thread.commandError.length > 0 && panel.commandErrorText === body)
            pane.thread.sendTextBypassingCommands(body)
        else
            pane.thread.sendText(body)
        if (pane.thread.commandError.length > 0) {
            panel.commandErrorText = body
            return
        }
        panel.composerExpanded = false
        panel.commandErrorText = ""
        threadComposerInput.text = ""
        replyList.followLatest = true
        replyList.scrollToEndDeferredIfFollowing()
    }
    function applyThreadRichFormat(format) {
        var argument = ""
        if (format === "link") {
            var selected = threadRichInput.selectedText
            if (selected.length > 0
                    && pane.richComposer.isSafeLinkTarget(selected))
                argument = selected
            else if (!pane.richComposer.formatState(
                         threadRichInput.textDocument,
                         threadRichInput.selectionStart,
                         threadRichInput.selectionEnd)["link"])
                return
        }
        pane.richComposer.toggleFormat(threadRichInput.textDocument,
                                      threadRichInput.selectionStart,
                                      threadRichInput.selectionEnd, format,
                                      argument)
        threadRichInput.forceActiveFocus()
        panel.reseatCaret(threadRichInput)
        panel.refreshThreadRichBlank()
        panel.threadFormatTick++
    }
    function reseatCaret(field) {
        var start = field.selectionStart
        var end = field.selectionEnd
        var at = field.cursorPosition
        field.cursorPosition = at > 0 ? at - 1 : at + 1
        if (end === start)
            field.cursorPosition = at
        else if (at === start)
            field.select(end, start)
        else
            field.select(start, end)
    }
    function updateThreadRichMentionState() {
        if (!panel.richMode)
            return
        if (!pane.thread.active || panel.vimNormal) {
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
            return
        }
        var plain = threadRichInput.getText(0, threadRichInput.length)
        var tok = pane.thread.mentionTokenAt(plain, threadRichInput.cursorPosition)
        if (tok && tok.active === true) {
            panel.threadMentionTokenStart = tok.start
            pane.mentionSuggestions.roomId = pane.thread.roomId
            pane.mentionSuggestions.query = tok.query
            threadMentionPopup.query = tok.query
            var p = threadRichFlick.mapToItem(Overlay.overlay, 0, 0)
            threadMentionPopup.anchorInputTop = Qt.point(p.x, p.y)
            threadMentionPopup.anchorWidth = threadRichFlick.width
            threadMentionPopup.tokenActive = true
            if (threadMentionPopup.shouldShow && !threadMentionPopup.visible)
                threadMentionPopup.open()
        } else {
            panel.threadMentionTokenStart = -1
            threadMentionPopup.tokenActive = false
            threadMentionPopup.close()
        }
    }
    function escapeHtmlText(s) {
        return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;")
                        .replace(/>/g, "&gt;").replace(/"/g, "&quot;")
    }
    function insertThreadRichMention(userId, displayName) {
        var start = panel.threadMentionTokenStart
        var end = threadRichInput.cursorPosition
        if (start < 0 || end < start)
            return
        var name = displayName && displayName.length > 0
                   ? displayName : String(userId).substring(1)
        threadRichInput.remove(start, end)
        if (userId === "@room") {
            threadRichInput.insert(start, "@room ")
            threadRichInput.cursorPosition = start + 6
        } else {
            threadRichInput.insert(start, "<a href=\"https://matrix.to/#/"
                                   + encodeURIComponent(userId) + "\">@"
                                   + panel.escapeHtmlText(name) + "</a> ")
            threadRichInput.cursorPosition = start + name.length + 2
        }
        threadMentionPopup.close()
        threadRichInput.forceActiveFocus()
    }
}
