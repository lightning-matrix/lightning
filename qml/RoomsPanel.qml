import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root
    color: AppTheme.roomList
    readonly property bool compact: width < app.settings.roomListExpandedMinWidth
    // The filter the list actually applies; Reset/Show it may differ from the
    // saved default until the next chip click or settings change.
    property int roomFilterMode: app.settings.roomFilterMode
    function applyRoomFilterMode(mode) {
        if (app.roomList && app.roomList.filterMode !== mode)
            app.roomList.filterMode = mode
    }
    Component.onCompleted: root.applyRoomFilterMode(root.roomFilterMode)
    readonly property string compactShortcutHint: {
        var _rev = app.shortcuts.bindingRevision
        var sequence = app.shortcuts.sequenceFor("shell.toggleRoomListCompact")
        return sequence.length > 0 ? " (" + app.shortcuts.displayText(sequence) + ")" : ""
    }
    function focusNavigation() {
        if (compact)
            compactRoomSearch.forceActiveFocus()
        else
            roomSearch.forceActiveFocus()
    }
    onCompactChanged: if (compact && app.roomBatch) app.roomBatch.exitSelection()
    Connections {
        target: app.settings
        function onRoomNavigationLayoutChanged() {
            if (app.roomBatch) app.roomBatch.exitSelection()
        }
        function onCompactRoomListChanged() {
            if (app.roomBatch) app.roomBatch.exitSelection()
        }
        function onRoomFilterModeChanged() {
            root.roomFilterMode = app.settings.roomFilterMode
            root.applyRoomFilterMode(root.roomFilterMode)
        }
    }
    Connections {
        target: app.roomList
        function onFilterModeChanged() {
            if (app.roomList && root.roomFilterMode !== app.roomList.filterMode)
                root.roomFilterMode = app.roomList.filterMode
        }
        function onSearchQueryChanged() {
            if (roomSearch && roomSearch.text !== app.roomList.searchQuery)
                roomSearch.text = app.roomList.searchQuery
        }
    }
    Shortcut {
        sequence: "Escape"
        enabled: root.visible && app.roomBatch.selecting
                 && !app.roomBatch.awaitingLeaveConfirmation
        onActivated: app.roomBatch.exitSelection()
    }
    function knownLastAdminCount() {
        if (!app.roomInfo || app.roomInfo.truncated || app.roomInfo.loading
            || app.roomInfo.ownPowerLevel < 100 || app.roomInfo.roomId.length === 0
            || !app.roomBatch.isSelected(app.roomInfo.roomId)) return 0
        var admins = 0
        const members = app.roomInfo.joinedMembers
        for (var i = 0; i < members.length; ++i)
            if (members[i].powerLevel !== undefined && members[i].powerLevel >= 100)
                ++admins
        return admins === 1 ? 1 : 0
    }
    function collapse() {
        if (!compact)
            app.settings.setRoomListExpandedWidth(Math.round(width))
        app.settings.roomListWidth = app.settings.roomListMinWidth
        // A handle press can replace SplitView's preferredWidth binding.
        // A click clears the drag saver, so reattach it here as well.
        root.SplitView.preferredWidth = Qt.binding(
            function() { return app.settings.roomListWidth })
    }
    function copyRoomLink(roomId) {
        var row = app.roomList.findRoom(roomId)
        var link = app.roomList.roomPermalink(roomId, (row && row.canonicalAlias) || "")
        if (link.length > 0) {
            roomLinkClipboard.text = link
            roomLinkClipboard.selectAll()
            roomLinkClipboard.copy()
            if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function") app.noteClipboardCopy()
            roomLinkClipboard.text = ""
        }
    }
    function expand() {
        app.settings.roomListWidth = app.settings.roomListExpandedWidth()
        root.SplitView.preferredWidth = Qt.binding(
            function() { return app.settings.roomListWidth })
    }

    ThemedSurface {
        id: sidebarGround
        anchors.fill: parent
        role: "roomList"
        flatFill: false
        innerShadowEdge: "left"
    }

    function startConversation(mode, options) {
        newConversationDialog.openDialog(mode, options)
    }

    function openActivityCenter() {
        activityPanel.openPanel()
    }

    function openThreadsActivity() {
        activityPanel.openThreads()
    }

    function openDiscover(startMode) {
        discoverJoinDialog.openDialog(startMode)
    }

    function releaseHeldOrder() {
        if (app.roomList)
            app.roomList.releaseOrder()
        if (app.spaceChannels)
            app.spaceChannels.releaseOrder()
    }
    readonly property bool orderHeld:
        (app.roomList && app.roomList.orderHeld)
        || (app.spaceChannels && app.spaceChannels.orderHeld)
    Connections {
        target: Qt.application
        function onStateChanged() {
            if (Qt.application.state === Qt.ApplicationActive)
                root.releaseHeldOrder()
        }
    }

    signal messageSearchRequested()

    function openDiscoverForLink(link, request) {
        var userId = app.userIdFromMatrixLink(link)
        if (userId.length > 0) {
            inviterProfilePopover.openFor({ userId: userId, roomScoped: false },
                                          null)
            return
        }
        discoverJoinDialog.openForLink(link, request)
    }

    function findDemoDescendant(obj, name) {
        if (!obj) return null
        if (obj.objectName === name) return obj
        if (obj.contentItem) {
            var viaContent = findDemoDescendant(obj.contentItem, name)
            if (viaContent) return viaContent
        }
        var kids = obj.children || []
        for (var i = 0; i < kids.length; ++i) {
            var found = findDemoDescendant(kids[i], name)
            if (found) return found
        }
        var data = obj.data || []
        for (var j = 0; j < data.length; ++j) {
            var found2 = findDemoDescendant(data[j], name)
            if (found2) return found2
        }
        return null
    }

    Connections {
        target: app.demo
        enabled: app.screenshotDemoActive
        function onDemoOpenRoomContextMenu() {
            if (!roomList.contentItem) return
            var kids = roomList.contentItem.children
            for (var i = 0; i < kids.length; ++i) {
                if (kids[i] && kids[i].selected === true) {
                    var menu = root.findDemoDescendant(kids[i], "roomContextMenu")
                    if (menu && menu.popup) menu.popup()
                    return
                }
            }
        }
        function onDemoOpenNewConversation() {
            newConversationDialog.openDialog()
            Qt.callLater(function() {
                var picker = root.findDemoDescendant(newConversationDialog, "dmUserPicker")
                if (picker)
                    picker.searchText = "launch-crew"
            })
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        visible: !root.compact

        Rectangle {
            Layout.fillWidth: true
            color: sidebarGround.hasGradient ? "transparent" : AppTheme.roomList
            implicitHeight: Math.max(AppTheme.headerBandHeight,
                headerRow.implicitHeight + AppTheme.spacing12 * 2)

            RowLayout {
                id: headerRow
                anchors {
                    left: parent.left
                    verticalCenter: parent.verticalCenter
                    leftMargin: AppTheme.spacing12
                }
                spacing: AppTheme.spacing6

                Label {
                    id: workspaceLabel
                    objectName: "workspaceLabel"
                    Layout.alignment: Qt.AlignVCenter
                    Layout.maximumWidth: Math.max(0, root.width
                        - AppTheme.spacing12 * 2 - headerRow.spacing
                        - wordmarkBolt.implicitWidth
                        - collapseRoomListButton.width - (railHiddenActions.visible ? railHiddenActions.implicitWidth + AppTheme.headerActionSpacing : 0) - AppTheme.spacing8
                        - AppTheme.headerActionGutter + AppTheme.spacing12)
                    readonly property bool channelsLayout:
                        app.settings && app.settings.roomNavigationLayout === 1
                    property int spacesRevision: 0
                    Connections {
                        target: app.spaces
                        function onSpacesChanged() {
                            workspaceLabel.spacesRevision++
                        }
                    }
                    text: {
                        void spacesRevision
                        if (!app.spaces)
                            return qsTr("Lightning")
                        var id = app.spaces.activeSpaceId
                        if (id === "" || id === undefined)
                            return channelsLayout ? qsTr("Home") : qsTr("Lightning")
                        if (id === "@people")
                            return qsTr("Direct Messages")
                        if (id === "@orphans")
                            return qsTr("Other rooms")
                        return app.spaces.spaceName(id) || qsTr("Lightning")
                    }
                    color: AppTheme.roomListTitle
                    font.pixelSize: AppTheme.textTitle
                    font.weight: AppTheme.weightStrong
                    elide: Label.ElideRight

                    readonly property bool spaceLink:
                        app.spaces !== null
                        && app.spaces.activeSpaceId.length > 0
                        && app.spaces.activeSpaceId.charAt(0) === "!"
                    HoverHandler {
                        id: workspaceHover
                        enabled: workspaceLabel.spaceLink
                        cursorShape: Qt.PointingHandCursor
                    }
                    TapHandler {
                        enabled: workspaceLabel.spaceLink
                        onTapped: app.openSpaceHome(app.spaces.activeSpaceId)
                    }
                    ToolTip.visible: workspaceHover.hovered
                    ToolTip.text: qsTr("Open Space overview")
                    ToolTip.delay: 500
                }

                Icon {
                    id: wordmarkBolt
                    objectName: "workspaceBoltMark"
                    Layout.alignment: Qt.AlignVCenter
                    name: "bolt"
                    size: 15
                    color: AppTheme.wordmarkBolt
                    Accessible.ignored: true
                }
            }

            IconButton {
                id: collapseRoomListButton
                objectName: "collapseRoomListButton"
                anchors {
                    right: railHiddenActions.visible ? railHiddenActions.left : parent.right
                    verticalCenter: parent.verticalCenter
                    rightMargin: railHiddenActions.visible ? AppTheme.headerActionSpacing
                                                           : AppTheme.headerActionGutter
                }
                iconSize: 18
                iconName: "chevron_left"
                Accessible.name: qsTr("Collapse room list")
                ToolTip.text: Accessible.name + root.compactShortcutHint
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: root.collapse()
            }

            RailHiddenActions {
                id: railHiddenActions
                chooserHost: !root.compact
                anchors {
                    right: parent.right
                    verticalCenter: parent.verticalCenter
                    rightMargin: AppTheme.headerActionGutter
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.headerDivider
        }

        Rectangle {
            id: searchHeader
            Layout.fillWidth: true
            color: sidebarGround.hasGradient ? "transparent" : AppTheme.roomList
            implicitHeight: searchRow.implicitHeight + AppTheme.spacing8 * 2

            readonly property real headerOneRowFloor:
                AppTheme.spacing12 * 2 + AppTheme.spacing8
                + searchCard.Layout.minimumWidth + headerActions.implicitWidth
            readonly property bool headerStacked: width < headerOneRowFloor

            GridLayout {
                id: searchRow
                anchors {
                    left: parent.left; right: parent.right
                    verticalCenter: parent.verticalCenter
                    leftMargin: AppTheme.spacing12
                    rightMargin: AppTheme.spacing12
                }
                columns: searchHeader.headerStacked ? 1 : 2
                columnSpacing: AppTheme.spacing8
                rowSpacing: AppTheme.spacing8

                Rectangle {
                    id: searchCard
                    objectName: "roomSearchCard"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 120
                    implicitHeight: 34
                    radius: AppTheme.radiusMd
                    color: AppTheme.searchField
                    border.width: roomSearch.activeFocus ? 2 : 1
                    border.color: roomSearch.activeFocus ? AppTheme.focusRing
                                  : searchCardHover.hovered ? AppTheme.borderStrong
                                  : AppTheme.searchFieldBorder
                    HoverHandler { id: searchCardHover }
                    TapHandler {
                        // Focusing the field hides the button before its click lands.
                        onTapped: (eventPoint) => {
                            if (!quickSwitcherButton.visible
                                    || !quickSwitcherButton.contains(
                                        quickSwitcherButton.mapFromItem(
                                            searchCard, eventPoint.position)))
                                roomSearch.forceActiveFocus()
                        }
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: AppTheme.spacing8 + 2
                        anchors.rightMargin: AppTheme.spacing6
                        spacing: AppTheme.spacing6

                        Icon {
                            name: "search"
                            size: 16
                            color: AppTheme.textMuted
                        }
                        TextField {
                            id: roomSearch
                            objectName: "roomSearchField"
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            placeholderText: qsTr("Search")
                            Accessible.name: qsTr("Search rooms")
                            Keys.onPressed: (event) => {
                                if (!event.matches(StandardKey.Copy)
                                        && !event.matches(StandardKey.Cut))
                                    return
                                if (roomSearch.selectedText.length > 0) {
                                    if (event.matches(StandardKey.Cut))
                                        roomSearch.cut()
                                    else
                                        roomSearch.copy()
                                    if (typeof app !== "undefined"
                                            && typeof app.noteClipboardCopy === "function")
                                        app.noteClipboardCopy()
                                    event.accepted = true
                                }
                            }
                            Keys.onShortcutOverride: (event) => {
                                if (event.key === Qt.Key_Escape && roomSearch.text.length > 0)
                                    event.accepted = true
                            }
                            Keys.onEscapePressed: (event) => {
                                if (roomSearch.text.length > 0)
                                    roomSearch.clear()
                                else
                                    root.forceActiveFocus(Qt.OtherFocusReason)
                                event.accepted = true
                            }
                            onTextChanged: app.roomList.searchQuery = text
                            font.pixelSize: AppTheme.textBody
                            color: AppTheme.textPrimary
                            placeholderTextColor: AppTheme.placeholderInk
                            selectionColor: AppTheme.accentSoft
                            selectedTextColor: AppTheme.textPrimary
                            verticalAlignment: TextInput.AlignVCenter
                            padding: 0
                            leftPadding: 0
                            rightPadding: 0
                            background: null
                        }
                        IconButton {
                            objectName: "roomSearchClear"
                            visible: roomSearch.text.length > 0
                            size: "sm"
                            iconName: "close"
                            iconSize: 14
                            Accessible.name: qsTr("Clear search")
                            ToolTip.text: qsTr("Clear search")
                            ToolTip.visible: hovered
                            onClicked: {
                                roomSearch.clear()
                                roomSearch.forceActiveFocus()
                            }
                        }
                        QuickSwitcherKey {
                            id: quickSwitcherButton
                            objectName: "quickSwitcherButton"
                            compact: searchCard.width < 220
                            visible: !roomSearch.activeFocus
                                     && roomSearch.text.length === 0
                        }
                    }
                }

                RowLayout {
                    id: headerActions
                    spacing: AppTheme.spacing8
                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter

                    IconButton {
                        objectName: "favouritesShortcut"
                        visible: app.loggedIn && app.roomList
                                 && app.roomList.roomFavouritesSupported
                        implicitWidth: 30; implicitHeight: 30
                        radius: AppTheme.radiusMd
                        iconName: "star"
                        iconSize: 18
                        active: root.roomFilterMode === 4
                        Accessible.name: qsTr("Favourites")
                        ToolTip.text: qsTr("Favourites")
                        ToolTip.visible: hovered
                        onClicked: {
                            const mode = active ? 0 : 4
                            app.settings.roomFilterMode = mode
                            root.applyRoomFilterMode(mode)
                        }
                    }

                    IconButton {
                        id: sortBtn
                        objectName: "roomListOptionsButton"
                        visible: app.loggedIn
                        implicitWidth: 30; implicitHeight: 30
                        radius: AppTheme.radiusMd
                        iconName: "more_horiz"
                        iconSize: 18
                        active: roomListSortMenu.opened
                        Accessible.name: qsTr("Room list options")
                        ToolTip.text: qsTr("Room list options")
                        ToolTip.visible: hovered && !roomListSortMenu.opened
                        ToolTip.delay: 500
                        Keys.onMenuPressed: (event) => { sortBtn.clicked(); event.accepted = true }
                        Keys.onPressed: (event) => {
                            if (event.key === Qt.Key_F10
                                    && (event.modifiers & Qt.ShiftModifier)) {
                                sortBtn.clicked()
                                event.accepted = true
                            }
                        }
                        property bool openedByKeyboard: false
                        onClicked: {
                            openedByKeyboard = visualFocus
                            roomListSortMenu.open()
                        }
                        RoomListSortMenu {
                            id: roomListSortMenu
                            parent: sortBtn
                            x: sortBtn.width - width
                            y: sortBtn.height + 4
                            onShowArchivedRequested: {
                                if (app.settings.roomNavigationLayout === 1)
                                    app.spaceChannels.filterMode = 5
                                else
                                    root.applyRoomFilterMode(5)
                            }
                            onClosed: if (sortBtn.openedByKeyboard) {
                                // forceActiveFocus() is a no-op on an item the
                                // popup already refocused, so the reason is set
                                // directly: visualFocus reads it.
                                sortBtn.focusReason = Qt.TabFocusReason
                                Qt.callLater(function() {
                                    if (!sortBtn.activeFocus)
                                        sortBtn.forceActiveFocus(Qt.TabFocusReason)
                                    sortBtn.focusReason = Qt.TabFocusReason
                                })
                            }
                        }
                    }
                    IconButton {
                        id: newConversationBtn
                        objectName: "roomListAddButton"
                        visible: app.loggedIn
                                 && (app.conversations.supported
                                     || app.discovery.supported)
                        implicitWidth: 30; implicitHeight: 30
                        radius: AppTheme.radiusMd
                        iconName: "add"
                        iconSize: 18
                        active: roomListAddMenu.opened
                        Accessible.name: qsTr("Start or join a conversation")
                        ToolTip.text: qsTr("New message, room or Space")
                        ToolTip.visible: hovered && !roomListAddMenu.opened
                        ToolTip.delay: 500
                        Keys.onMenuPressed: (event) => { newConversationBtn.clicked(); event.accepted = true }
                        Keys.onPressed: (event) => {
                            if (event.key === Qt.Key_F10
                                    && (event.modifiers & Qt.ShiftModifier)) {
                                newConversationBtn.clicked()
                                event.accepted = true
                            }
                        }
                        property bool openedByKeyboard: false
                        onClicked: {
                            openedByKeyboard = visualFocus
                            roomListAddMenu.popup(
                                newConversationBtn, 0,
                                newConversationBtn.height + AppTheme.spacing4)
                        }
                        AppMenu {
                            id: roomListAddMenu
                            objectName: "roomListAddMenu"
                            onClosed: if (newConversationBtn.openedByKeyboard) {
                                newConversationBtn.focusReason = Qt.TabFocusReason
                                Qt.callLater(function() {
                                    if (!newConversationBtn.activeFocus)
                                        newConversationBtn.forceActiveFocus(Qt.TabFocusReason)
                                    newConversationBtn.focusReason = Qt.TabFocusReason
                                })
                            }
                            AppMenuItem {
                                objectName: "roomListAddMessage"
                                visible: app.conversations.supported
                                iconName: "chat_bubble"
                                text: qsTr("New message")
                                onTriggered: newConversationDialog.openDialog("dm")
                            }
                            AppMenuItem {
                                objectName: "roomListAddRoom"
                                visible: app.conversations.supported
                                iconName: "group_add"
                                text: qsTr("New room")
                                onTriggered: newConversationDialog.openDialog("room")
                            }
                            AppMenuItem {
                                objectName: "roomListAddSpace"
                                visible: app.conversations.supported
                                iconName: "workspaces"
                                text: qsTr("New Space")
                                onTriggered: newConversationDialog.openDialog("space")
                            }
                            AppMenuSeparator {
                                visible: app.conversations.supported
                                         && app.discovery.supported
                            }
                            AppMenuItem {
                                objectName: "roomListAddExplore"
                                visible: app.discovery.supported
                                iconName: "explore"
                                text: qsTr("Explore public rooms")
                                onTriggered: discoverJoinDialog.openDialog("browse")
                            }
                            AppMenuItem {
                                objectName: "roomListAddJoin"
                                visible: app.discovery.supported
                                iconName: "tag"
                                text: qsTr("Join by address…")
                                onTriggered: discoverJoinDialog.openDialog("address")
                            }
                        }
                    }
                    IconButton {
                        id: activityBtn
                        objectName: "activityCenterButton"
                        visible: app.loggedIn && !!app.activity
                        implicitWidth: 30; implicitHeight: 30
                        radius: AppTheme.radiusMd
                        iconName: "notifications"
                        iconSize: 18
                        active: !!app.activity && app.activity.unseenCount > 0
                        Accessible.name: (!!app.activity && app.activity.unseenCount > 0)
                                         ? qsTr("Activity, %n unseen", "", app.activity.unseenCount)
                                         : qsTr("Activity")
                        ToolTip.text: qsTr("Activity")
                        ToolTip.visible: hovered
                        ToolTip.delay: 500
                        onClicked: activityPanel.openPanel()
                        Rectangle {
                            objectName: "activityCenterBadge"
                            visible: !!app.activity && app.activity.unseenCount > 0
                            anchors.top: parent.top
                            anchors.right: parent.right
                            anchors.topMargin: -3
                            anchors.rightMargin: -5
                            height: 14
                            width: Math.max(14, activityBadgeLabel.implicitWidth + 6)
                            radius: 7
                            color: AppTheme.bolt
                            Label {
                                id: activityBadgeLabel
                                anchors.centerIn: parent
                                text: !!app.activity
                                      ? (app.activity.unseenCount > 99
                                         ? "99+" : String(app.activity.unseenCount))
                                      : ""
                                color: AppTheme.stormDeep
                                font.pixelSize: AppTheme.scaled(9)
                                font.weight: AppTheme.weightBold
                            }
                        }
                    }
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            color: sidebarGround.hasGradient ? "transparent" : AppTheme.roomList
            implicitHeight: filterChips.implicitHeight + AppTheme.spacing6 * 2
            Flickable {
                id: chipsFlick
                objectName: "roomFilterChipsFlick"
                // Overflowing, the strip gives up gutters for the arrows so they never sit on a label.
                readonly property bool overflowing:
                    filterChips.implicitWidth > parent.width - AppTheme.spacing12 * 2
                readonly property real gutter: overflowing ? AppTheme.spacing20 : 0
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: AppTheme.spacing12 + gutter
                anchors.rightMargin: AppTheme.spacing12 + gutter
                anchors.verticalCenter: parent.verticalCenter
                height: filterChips.implicitHeight
                contentWidth: Math.max(filterChips.implicitWidth, width)
                contentHeight: height
                flickableDirection: Flickable.HorizontalFlick
                boundsBehavior: Flickable.StopAtBounds
                clip: true
                function revealSelected() {
                    for (let i = 0; i < filterChips.children.length; ++i) {
                        const c = filterChips.children[i]
                        if (c.selected === true) {
                            // Clear the edge fade too, or it dims the chip's edge.
                            const edge = AppTheme.spacing16
                            if (c.x - edge < contentX)
                                contentX = Math.max(0, c.x - edge)
                            else if (c.x + c.width + edge > contentX + width)
                                contentX = Math.min(Math.max(0, contentWidth - width),
                                                    c.x + c.width + edge - width)
                            return
                        }
                    }
                }
                function showStart() {
                    contentX = app.localization.rightToLeft
                             ? Math.max(0, contentWidth - width) : 0
                    Qt.callLater(revealSelected)
                }
                onWidthChanged: showStart()
                onContentWidthChanged: showStart()
                Connections {
                    target: app.localization
                    function onLanguageChanged() {
                        chipsFlick.showStart()
                    }
                }
                WheelHandler {
                    acceptedDevices: PointerDevice.Mouse
                    onWheel: (event) => {
                        const d = event.angleDelta.x !== 0 ? event.angleDelta.x
                                                           : event.angleDelta.y
                        chipsFlick.contentX = Math.max(0, Math.min(
                            chipsFlick.contentWidth - chipsFlick.width,
                            chipsFlick.contentX - d / 2))
                    }
                }
            SegmentedControl {
                id: filterChips
                objectName: "roomFilterChips"
                width: chipsFlick.contentWidth
                dense: true
                onCurrentChanged: Qt.callLater(chipsFlick.revealSelected)
                readonly property bool channelsLayout:
                    app.settings && app.settings.roomNavigationLayout === 1
                readonly property bool spaceView:
                    app.spaceChannels
                    && app.spaceChannels.viewKind === "space"
                readonly property bool homeView:
                    app.spaceChannels
                    && app.spaceChannels.viewKind === "home"
                readonly property int archivedCount: channelsLayout
                    ? app.spaceChannels.archivedCount
                    : app.roomList.archivedCount
                readonly property int archivedUnread: channelsLayout
                    ? app.spaceChannels.archivedUnreadCount
                    : app.roomList.archivedUnreadCount
                // Only while selected: a sixth chip overflows the strip at
                // the default width; the options menu is the way in.
                readonly property bool archivedShown: current === 5
                readonly property var archivedChip: ({
                    label: qsTr("Archived (%1)").arg(archivedCount)
                           + (archivedUnread > 0 ? " \u2022" : ""),
                    value: 5,
                    tip: archivedUnread > 0
                         ? qsTr("%n archived chat(s) with unread messages", "", archivedUnread)
                         : qsTr("Archived chats stay joined and keep notifying as usual")
                })
                readonly property int channelsFilterMode: {
                    const stored = app.settings.roomFilterMode
                    if (stored === 3 || stored === 4 || stored === 5)
                        return stored
                    if (stored === 1 && (filterChips.spaceView || filterChips.homeView))
                        return 1
                    return 0
                }
                model: channelsLayout
                       ? ((spaceView || homeView)
                          ? [ { label: qsTr("All"), value: 0 },
                              { label: qsTr("People"), value: 1 },
                              { label: qsTr("Favourites"), value: 4 },
                              { label: qsTr("Unreads"), value: 3 } ].concat(
                              filterChips.archivedShown ? [ filterChips.archivedChip ] : [])
                          : [ { label: qsTr("All"), value: 0 },
                              { label: qsTr("Favourites"), value: 4 },
                              { label: qsTr("Unreads"), value: 3 } ].concat(
                              filterChips.archivedShown ? [ filterChips.archivedChip ] : []))
                       : [ { label: qsTr("All"), value: 0 },
                           { label: qsTr("People"), value: 1 },
                           { label: qsTr("Rooms"), value: 2 },
                           { label: qsTr("Favourites"), value: 4 },
                           { label: qsTr("Unreads"), value: 3 } ].concat(
                           filterChips.archivedShown ? [ filterChips.archivedChip ] : [])
                current: channelsLayout
                         ? filterChips.channelsFilterMode
                         : root.roomFilterMode
                onActivated: (value) => {
                    app.settings.roomFilterMode = value
                    root.applyRoomFilterMode(value)
                }
            }
            }
            Repeater {
                model: [ { side: "left" }, { side: "right" } ]
                delegate: Item {
                    id: chipEdge
                    required property var modelData
                    readonly property bool leftEdge: modelData.side === "left"
                    objectName: leftEdge ? "roomFilterChipsMoreLeft"
                                         : "roomFilterChipsMoreRight"
                    readonly property bool more: leftEdge
                        ? chipsFlick.contentX > 1
                        : chipsFlick.contentX + chipsFlick.width < chipsFlick.contentWidth - 1
                    visible: chipsFlick.overflowing
                    width: chipsFlick.gutter
                    height: chipsFlick.height
                    anchors.verticalCenter: chipsFlick.verticalCenter
                    x: leftEdge ? chipsFlick.x - width : chipsFlick.x + chipsFlick.width
                    z: 2
                    Rectangle {
                        objectName: "roomFilterChipsFade"
                        visible: chipEdge.more
                        width: AppTheme.spacing16
                        height: parent.height
                        x: chipEdge.leftEdge ? parent.width : -width
                        gradient: Gradient {
                            orientation: Gradient.Horizontal
                            GradientStop {
                                position: 0.0
                                color: chipEdge.leftEdge ? AppTheme.roomList : "transparent"
                            }
                            GradientStop {
                                position: 1.0
                                color: chipEdge.leftEdge ? "transparent" : AppTheme.roomList
                            }
                        }
                    }
                    Icon {
                        anchors.centerIn: parent
                        opacity: chipEdge.more ? 1 : 0.35
                        // The glyph is mirrored in RTL text, so pick the
                        // opposite one there to keep pointing outwards.
                        name: chipEdge.leftEdge !== app.localization.rightToLeft
                              ? "chevron_left" : "chevron_right"
                        size: 16
                        color: AppTheme.textSecondary
                    }
                    TapHandler {
                        onTapped: chipsFlick.contentX = Math.max(0, Math.min(
                            chipsFlick.contentWidth - chipsFlick.width,
                            chipsFlick.contentX
                            + (chipEdge.leftEdge ? -1 : 1) * chipsFlick.width / 2))
                    }
                }
            }
        }
        Binding {
            target: app.spaceChannels
            property: "filterMode"
            value: filterChips.channelsFilterMode
        }
        Binding {
            target: app.spaceChannels
            property: "searchQuery"
            value: roomSearch.text
        }
        Binding {
            target: app.spaceChannels
            property: "messageSearchSupported"
            value: app.loggedIn && app.messageSearch.supported
        }
        Binding {
            target: app.spaceChannels
            property: "scopeSpaceId"
            value: app.spaces ? app.spaces.activeSpaceId : ""
        }

        NewConversationDialog {
            id: newConversationDialog
            parent: Overlay.overlay
        }

        ActivityCenterPanel { id: activityPanel }
        MemberProfilePopover {
            id: inviterProfilePopover
            objectName: "inviterProfilePopover"
            parent: Overlay.overlay
        }
        InvitePeopleDialog {
            id: roomInviteDialog
            objectName: "roomListInviteDialog"
            parent: Overlay.overlay
        }

        ChatBackgroundDialog {
            id: roomChatBackgroundDialog
            objectName: "roomListChatBackgroundDialog"
        }
        DiscoverJoinDialog {
            id: discoverJoinDialog
            parent: Overlay.overlay
        }

        TextEdit {
            id: roomLinkClipboard
            visible: false
            width: 0
            height: 0
        }

        LeaveRoomConfirmDialog {
            id: leaveRoomConfirm
            objectName: "leaveRoomConfirmDialog"
            onConfirmed: (roomId) => app.roomInfo.leaveRoom(roomId)

            function openForRoom(roomId, name) {
                var members = -1
                var rule = ""
                var invited = -1
                var soleAdmin = false
                if (app.roomInfo && app.roomInfo.roomId === roomId) {
                    soleAdmin = soleAdminOf(app.roomInfo, roomId)
                    members = app.roomInfo.joinedCount
                    rule = app.roomInfo.joinRule
                    invited = app.roomInfo.invitedCount
                } else {
                    var row = app.roomList.findRoom(roomId)
                    // RoomInfo.members holds only the member events seen so
                    // far, so the list's own count is never a head count;
                    // only the SDK's joined count may say "only member".
                    // findRoom omits each key the SDK has not reported.
                    if (row && row.joinedMemberCount !== undefined)
                        members = row.joinedMemberCount
                    if (row && row.joinRule !== undefined)
                        rule = row.joinRule
                    if (row && row.invitedCount !== undefined)
                        invited = row.invitedCount
                }
                openFor(roomId, name, members, rule, invited, soleAdmin)
            }
        }

        AppDialog {
            id: leaveRoomFailedDialog
            objectName: "leaveRoomFailedDialog"
            parent: Overlay.overlay
            width: Math.max(240, Math.min(400, parent ? parent.width - 32 : 400))
            standardButtons: Dialog.NoButton
            closePolicy: Popup.CloseOnEscape
            property string roomLabel: ""
            property string messageText: ""
            title: qsTr("Couldn't leave \"%1\"").arg(leaveRoomFailedDialog.roomLabel)

            contentItem: ColumnLayout {
                spacing: AppTheme.spacing12
                Label {
                    font.pixelSize: AppTheme.textBody
                    Layout.fillWidth: true
                    text: leaveRoomFailedDialog.messageText
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormText
                }
                RowLayout {
                    Layout.fillWidth: true
                    Item { Layout.fillWidth: true }
                    AppButton {
                        storm: true
                        text: qsTr("Close")
                        focus: true
                        onClicked: leaveRoomFailedDialog.close()
                    }
                }
            }
        }
        Connections {
            target: app.roomInfo
            function onRoomLeaveFailed(roomId, message) {
                var info = app.roomList.findRoom(roomId)
                leaveRoomFailedDialog.roomLabel =
                    (info && info.name) ? info.name : roomId
                leaveRoomFailedDialog.messageText = message
                leaveRoomFailedDialog.open()
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorderStrong
        }

        AppDialog {
            id: batchLeaveDialog
            objectName: "batchLeaveConfirmDialog"
            title: qsTr("Leave %n room(s)?", "", app.roomBatch.selectionCount)
            parent: Overlay.overlay
            visible: app.roomBatch.awaitingLeaveConfirmation
            width: Math.min(400, root.width - 20)
            onOpened: batchLeaveCancel.forceActiveFocus(Qt.TabFocusReason)
            onRejected: app.roomBatch.cancelLeave()
            onClosed: if (app.roomBatch.awaitingLeaveConfirmation)
                app.roomBatch.cancelLeave()
            contentItem: ColumnLayout {
                spacing: AppTheme.spacing12
                Label {
                    font.pixelSize: AppTheme.textBody
                    Layout.fillWidth: true
                    color: AppTheme.stormText
                    wrapMode: Text.WordWrap
                    text: qsTr("You will leave all selected rooms. You may need an invitation to rejoin private rooms.")
                }
                Label {
                    font.pixelSize: AppTheme.textBody
                    Layout.fillWidth: true
                    visible: root.knownLastAdminCount() > 0
                    color: AppTheme.stormText
                    wrapMode: Text.WordWrap
                    text: qsTr("You are the last known admin in one selected room. Assign another admin before leaving if the room needs one.")
                }
                RowLayout {
                    Item { Layout.fillWidth: true }
                    AppButton { id: batchLeaveCancel; text: qsTr("Cancel"); storm: true; onClicked: app.roomBatch.cancelLeave() }
                    AppButton { text: qsTr("Leave rooms"); storm: true; kind: "dangerPrimary"; onClicked: app.roomBatch.confirmLeave() }
                }
            }
        }

        Item {
            id: listBody
            Layout.fillWidth: true
            Layout.fillHeight: true

            Rectangle {
                id: batchOverlay
                z: 40
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: batchOverlayContent.implicitHeight
                visible: !root.compact && (app.roomBatch.selecting
                                           || app.roomBatch.outcomes.length > 0)
                color: AppTheme.roomList
                Column {
                    id: batchOverlayContent
                    anchors.fill: parent
                    Rectangle {
                        visible: app.roomBatch.selecting
                        width: parent.width
                        height: visible ? batchActions.implicitHeight + AppTheme.spacing8 * 2 : 0
                        color: AppTheme.roomList
                        Flow {
                            id: batchActions
                            objectName: "roomBatchActionBar"
                            width: parent.width - AppTheme.spacing8 * 2
                            x: AppTheme.spacing8
                            spacing: AppTheme.spacingXS
                            readonly property bool ready:
                                app.roomBatch.selectionCount > 0 && !app.roomBatch.busy
                            readonly property bool canTag:
                                ready && app.roomList.roomFavouritesSupported
                            component BatchButton: AppButton {
                                size: "sm"
                                minWidth: 0
                            }
                            RowLayout {
                                width: parent.width
                                Label {
                                    objectName: "roomBatchCount"
                                    Layout.fillWidth: true
                                    text: qsTr("%n selected", "", app.roomBatch.selectionCount)
                                    color: AppTheme.textPrimary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    font.weight: AppTheme.weightStrong
                                    elide: Label.ElideRight
                                }
                                BatchButton { text: qsTr("Done"); onClicked: app.roomBatch.exitSelection() }
                            }
                            BatchButton { text: qsTr("Read"); enabled: batchActions.ready && app.roomBatch.markReadSupported; onClicked: app.roomBatch.run("read") }
                            BatchButton { text: qsTr("Favourite"); enabled: batchActions.canTag; onClicked: app.roomBatch.run("favourite", 1) }
                            BatchButton {
                                id: batchMore
                                objectName: "roomBatchMore"
                                text: qsTr("More")
                                enabled: batchActions.ready
                                onClicked: batchMenu.popup(batchMore, 0, -batchMenu.height - AppTheme.spacing4)
                            }
                            BatchButton { text: qsTr("Leave…"); kind: "danger"; enabled: batchActions.ready; onClicked: app.roomBatch.requestLeave() }
                            BatchButton { text: qsTr("Retry failed"); visible: app.roomBatch.canRetry; enabled: !app.roomBatch.busy; onClicked: app.roomBatch.retryFailed() }
                            AppMenu {
                                id: batchMenu
                                objectName: "roomBatchMenu"
                                AppMenuItem { text: qsTr("Unfavourite"); enabled: batchActions.canTag; onTriggered: app.roomBatch.run("favourite", 0) }
                                AppMenuItem { text: qsTr("Low priority"); enabled: batchActions.canTag; onTriggered: app.roomBatch.run("low_priority", 1) }
                                AppMenuItem { text: qsTr("Remove low priority"); enabled: batchActions.canTag; onTriggered: app.roomBatch.run("low_priority", 0) }
                                AppMenuItem { text: qsTr("Archive"); enabled: batchActions.canTag; onTriggered: app.roomBatch.run("archive", 1) }
                                AppMenuItem { text: qsTr("Unarchive"); enabled: batchActions.canTag; onTriggered: app.roomBatch.run("archive", 0) }
                                AppMenuSeparator {}
                                MenuSectionLabel {
                                    text: qsTr("Notifications")
                                    leftPadding: AppTheme.spacing12
                                    rightPadding: AppTheme.spacing12
                                    topPadding: AppTheme.spacing4
                                    bottomPadding: AppTheme.spacing4
                                }
                                AppMenuItem { text: qsTr("Notify all"); onTriggered: app.roomBatch.run("notification", 0) }
                                AppMenuItem { text: qsTr("Mentions"); onTriggered: app.roomBatch.run("notification", 1) }
                                AppMenuItem { text: qsTr("Mute"); onTriggered: app.roomBatch.run("notification", 2) }
                                AppMenuItem { text: qsTr("Default"); onTriggered: app.roomBatch.run("notification", 3) }
                            }
                            property bool summaryDismissed: false
                            readonly property bool allDone:
                                app.roomBatch.outcomes.length > 0
                                && app.roomBatch.failed === 0
                                && app.roomBatch.pending === 0
                            onAllDoneChanged: {
                                summaryDismissed = false
                                if (allDone)
                                    summaryTimer.restart()
                            }
                            Timer {
                                id: summaryTimer
                                interval: 4000
                                onTriggered: batchActions.summaryDismissed = true
                            }
                            Label {
                                font.pixelSize: AppTheme.textBody
                                objectName: "roomBatchSummary"
                                visible: app.roomBatch.outcomes.length > 0
                                         && !batchActions.summaryDismissed
                                text: batchActions.allDone
                                      ? qsTr("%n room(s) updated", "", app.roomBatch.succeeded)
                                      : qsTr("%1 succeeded · %2 failed · %3 pending")
                                        .arg(app.roomBatch.succeeded).arg(app.roomBatch.failed).arg(app.roomBatch.pending)
                                color: app.roomBatch.failed > 0 ? AppTheme.error : AppTheme.textMuted
                            }
                        }
                    }
                    ListView {
                        objectName: "roomBatchOutcomes"
                        x: AppTheme.spacing8
                        width: parent.width - AppTheme.spacing8 * 2
                        height: Math.min(contentHeight, 96)
                        visible: model.length > 0
                        clip: true
                        model: app.roomBatch.outcomes.filter(
                                   (o) => o.status === "failed")
                        delegate: Label {
                            font.pixelSize: AppTheme.textBody
                            required property var modelData
                            width: ListView.view.width
                            leftPadding: AppTheme.spacing8
                            color: modelData.status === "failed" ? AppTheme.error : AppTheme.textMuted
                            text: qsTr("%1: %2").arg(modelData.name || modelData.roomId)
                                  .arg(modelData.status === "succeeded" ? qsTr("Succeeded")
                                       : modelData.status === "failed" ? qsTr("Failed")
                                       : qsTr("Pending"))
                            elide: Text.ElideRight
                        }
                    }

                    AppButton {
                        visible: !app.roomBatch.selecting && app.roomBatch.outcomes.length > 0
                        text: qsTr("Done")
                        onClicked: app.roomBatch.exitSelection()
                    }
                }
            }

            readonly property bool channelsChosen:
                app.settings && app.settings.roomNavigationLayout === 1
            readonly property bool channelsUsable: channelsChosen

            Loader {
                id: classicLoader
                anchors.fill: parent
                anchors.bottomMargin: batchOverlay.visible ? batchOverlay.height : 0
                active: !root.compact && !parent.channelsUsable
                visible: active
                sourceComponent: RoomListClassicPresenter {
                    currentRoomId: app.currentRoomId
                    onRoomActivated: (roomId) => app.openRoom(roomId, false)
                    onRoomOpenedByPointer: (roomId) => app.requestComposerFocus(roomId)
                    onCreateRequested: newConversationDialog.openDialog()
                    onDiscoverRequested: discoverJoinDialog.openDialog()
                    onClearSearchRequested: roomSearch.clear()
                    onRoomLinkCopyRequested: (roomId) => root.copyRoomLink(roomId)
                    onLeaveRoomRequested: (roomId, roomName) =>
                        leaveRoomConfirm.openForRoom(roomId, roomName)
                    onChatBackgroundRequested: (roomId, roomName) =>
                        roomChatBackgroundDialog.openForRoom(roomId, roomName)
                    onInviteRequested: (roomId) =>
                        roomInviteDialog.openFor(roomId)
                    onInviterProfileRequested: (member, anchor) =>
                        inviterProfilePopover.openFor(member, anchor)
                }
            }

            Loader {
                id: channelsLoader
                anchors.fill: parent
                anchors.bottomMargin: batchOverlay.visible ? batchOverlay.height : 0
                active: !root.compact && parent.channelsUsable
                visible: active
                sourceComponent: RoomChannelsPresenter {
                    currentRoomId: app.currentRoomId
                    onRoomActivated: (roomId) => app.openRoom(roomId, false)
                    onRoomOpenedByPointer: (roomId) => app.requestComposerFocus(roomId)
                    onLobbyActivated: app.openLobby()
                    onMessageSearchRequested: root.messageSearchRequested()
                    onCreateRoomRequested: newConversationDialog.openDialog("room")
                    onCreateChatRequested: newConversationDialog.openDialog("dm")
                    onJoinAddressRequested: discoverJoinDialog.openDialog("address")
                    onExploreSpacesRequested: discoverJoinDialog.openDialog("browse")
                    onRoomLinkCopyRequested: (roomId) => root.copyRoomLink(roomId)
                    onLeaveRoomRequested: (roomId, roomName) =>
                        leaveRoomConfirm.openForRoom(roomId, roomName)
                    onChatBackgroundRequested: (roomId, roomName) =>
                        roomChatBackgroundDialog.openForRoom(roomId, roomName)
                    onInviteRequested: (roomId) =>
                        roomInviteDialog.openFor(roomId)
                }
            }
        }

        VoiceConnectedBar {
            objectName: "roomsPanelVoiceBar"
            Layout.fillWidth: true
            Layout.margins: visible ? AppTheme.spacing8 : 0
            onReturnToCallRequested: {
                if (app.groupCall.roomId.length > 0)
                    // openRoom(), not a currentRoomId write: the write only
                    // selects, and openRoom() is the only caller of
                    // openRoomTimeline(). Its alreadyOpen guard would then skip
                    // the real open.
                    app.openRoom(app.groupCall.roomId)
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        visible: root.compact
        spacing: 0
        IconButton {
            objectName: "compactRoomListHeader"
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: AppTheme.spacing8
            iconName: app.spaces && app.spaces.activeSpaceId ? "workspaces" : "home"
            Accessible.name: qsTr("Expand %1 room list").arg(workspaceLabel.text)
            ToolTip.text: qsTr("Expand room list") + root.compactShortcutHint
            ToolTip.visible: hovered
            onClicked: root.expand()
        }
        RailHiddenActions {
            objectName: "compactRailHiddenActions"
            chooserHost: root.compact
            Layout.alignment: Qt.AlignHCenter
            vertical: true
        }
        IconButton {
            id: compactRoomSearch
            objectName: "compactRoomListSearch"
            Layout.alignment: Qt.AlignHCenter
            iconName: "search"
            Accessible.name: qsTr("Search rooms")
            ToolTip.text: qsTr("Search rooms")
            ToolTip.visible: hovered
            onClicked: {
                root.expand()
                Qt.callLater(function() { roomSearch.forceActiveFocus() })
            }
        }
        IconButton {
            objectName: "compactRoomListFilter"
            Layout.alignment: Qt.AlignHCenter
            iconName: "format_list_bulleted"
            Accessible.name: root.roomFilterMode === 3
                             ? qsTr("Show all rooms") : qsTr("Show unread rooms")
            ToolTip.text: Accessible.name
            ToolTip.visible: hovered
            onClicked: {
                const mode = root.roomFilterMode === 3 ? 0 : 3
                app.settings.roomFilterMode = mode
                root.applyRoomFilterMode(mode)
            }
        }
        IconButton {
            objectName: "compactRoomListArchived"
            Layout.alignment: Qt.AlignHCenter
            visible: filterChips.archivedCount > 0 || filterChips.current === 5
            active: root.roomFilterMode === 5
            iconName: "archive"
            Accessible.name: active ? qsTr("Show all rooms")
                                    : filterChips.archivedChip.label
            ToolTip.text: active ? Accessible.name : filterChips.archivedChip.tip
            ToolTip.visible: hovered
            onClicked: {
                const mode = active ? 0 : 5
                app.settings.roomFilterMode = mode
                root.applyRoomFilterMode(mode)
            }
            Rectangle {
                objectName: "compactRoomListArchivedDot"
                visible: filterChips.archivedUnread > 0
                width: 8
                height: 8
                radius: 4
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.topMargin: AppTheme.spacing4
                anchors.rightMargin: AppTheme.spacing4
                color: AppTheme.unreadDot
                border.width: AppTheme.badgeDotRingWidth
                border.color: AppTheme.unreadDotRing
            }
        }
        IconButton {
            objectName: "compactActivityCenterButton"
            Layout.alignment: Qt.AlignHCenter
            visible: app.loggedIn && !!app.activity
            iconName: "notifications"
            active: !!app.activity && app.activity.unseenCount > 0
            Accessible.name: active
                             ? qsTr("Activity, %n unseen", "", app.activity.unseenCount)
                             : qsTr("Activity")
            ToolTip.text: Accessible.name
            ToolTip.visible: hovered
            onClicked: activityPanel.openPanel()
            Rectangle {
                objectName: "compactActivityCenterBadge"
                visible: parent.active
                height: 14
                width: Math.max(14, compactActivityLabel.implicitWidth + 6)
                radius: 7
                anchors.top: parent.top
                anchors.right: parent.right
                color: AppTheme.bolt
                Label {
                    id: compactActivityLabel
                    anchors.centerIn: parent
                    text: !app.activity ? ""
                          : app.activity.unseenCount > 99
                            ? "99+" : String(app.activity.unseenCount)
                    color: AppTheme.stormDeep
                    font.pixelSize: AppTheme.scaled(9)
                    font.weight: AppTheme.weightBold
                }
            }
        }
        Rectangle {
            Layout.fillWidth: true
            Layout.topMargin: AppTheme.spacing8
            height: 1
            color: AppTheme.headerDivider
        }
        Loader {
            active: root.compact
            Layout.fillWidth: true
            Layout.fillHeight: true
            sourceComponent: RoomListCompactPresenter {
                onRoomActivated: (roomId) => app.openRoom(roomId, false)
                onRoomOpenedByPointer: (roomId) => app.requestComposerFocus(roomId)
                onLobbyActivated: app.openLobby()
                onMessageSearchRequested: root.messageSearchRequested()
                onExpandRequested: root.expand()
                onRoomLinkCopyRequested: (roomId) => root.copyRoomLink(roomId)
                onLeaveRoomRequested: (roomId, roomName) =>
                    leaveRoomConfirm.openForRoom(roomId, roomName)
                onChatBackgroundRequested: (roomId, roomName) =>
                    roomChatBackgroundDialog.openForRoom(roomId, roomName)
                onInviteRequested: (roomId) => roomInviteDialog.openFor(roomId)
                onActionRequested: (actionId) => {
                    if (actionId === "@new-room")
                        newConversationDialog.openDialog("room")
                    else if (actionId === "@new-chat")
                        newConversationDialog.openDialog("dm")
                    else if (actionId === "@join-address")
                        discoverJoinDialog.openDialog("address")
                    else if (actionId === "@explore")
                        discoverJoinDialog.openDialog("browse")
                }
            }
        }
    }
}
