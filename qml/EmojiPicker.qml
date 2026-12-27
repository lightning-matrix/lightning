import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts
import MatrixClient
import "DialogEditorKeys.js" as DialogEditorKeys
import "DialogListKeys.js" as DialogListKeys

AnchoredPopup {
    id: picker
    property string mode: "composer"
    property bool closeAfterSelection: true
    property bool allowCustomEmoji: true
    property bool allowTextReaction: true

    readonly property bool reactionMode: mode === "reaction"
    readonly property bool textReactionOffered: reactionMode && allowTextReaction
    property bool expanded: false
    property bool openExpanded: false
    readonly property bool compact: reactionMode && !expanded
    property string activeTab: "emoji"
    signal emojiChosen(string emoji)
    signal customChosen(var row)
    signal toneOpened()
    signal toneClosed()

    property string previewEmoji: ""
    property string previewCustomMxc: ""
    property string previewName: ""
    property Item previewCell: null

    readonly property var _categoryIcons: ({
        "Recently Used": "schedule",
        "Smileys & Emotion": "mood",
        "People & Body": "group",
        "Animals & Nature": "pets",
        "Food & Drink": "restaurant",
        "Travel & Places": "flight",
        "Activities": "sports_esports",
        "Objects": "lightbulb",
        "Symbols": "emoji_symbols",
        "Flags": "flag",
    })

    readonly property string sectionHeading:
        search.text.length > 0 ? qsTr("Search results")
        : app.emojiCatalog.category === "Recently Used" ? qsTr("Recently used")
        : app.emojiCatalog.category

    widthFraction: 0.36
    heightFraction: 0.58
    autoWidth: reactionMode ? 360 + gripBandX : 0
    autoHeight: reactionMode ? 420 + gripBandY : 0
    // Guarded: contentItem (where quickBar lives) is deferred.
    fixedWidth: compact && quickBar ? quickBar.implicitWidth : 0
    fixedHeight: compact && quickBar ? quickBar.implicitHeight : 0
    minWidth: 324 + gripBandX
    minHeight: 320 + gripBandY
    sizeSettingsKey: reactionMode ? "reaction" : "picker"

    readonly property real gripGrab: 8
    readonly property bool gripShown: !compact
    readonly property bool gripOnRight: gripCorner === "topRight"
                                        || gripCorner === "bottomRight"
    readonly property bool gripOnBottom: gripCorner === "bottomLeft"
                                         || gripCorner === "bottomRight"
    readonly property real gripBandX: gripShown ? gripGrab : 0
    readonly property real gripBandY: gripShown ? gripGrab : 0
    padding: 0
    leftInset: gripShown && !gripOnRight ? gripGrab : 0
    rightInset: gripShown && gripOnRight ? gripGrab : 0
    topInset: gripShown && !gripOnBottom ? gripGrab : 0
    bottomInset: gripShown && gripOnBottom ? gripGrab : 0
    leftPadding: leftInset
    rightPadding: rightInset
    topPadding: topInset
    bottomPadding: bottomInset

    // The composer picker is not modal: a Popup doesn't consume presses inside
    // it anyway, and a grabbed overlay would stop the timeline scrolling while
    // it is open. Grid cells consume their own presses and the background sink
    // catches the chrome. The reaction picker IS modal: it is placed at a
    // point in a scrolling row, so scrolling under it would leave it pointing
    // at another message, and a press outside must only dismiss it, never
    // also land on (and drag) the timeline.
    modal: reactionMode
    dim: false
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    function expand(initialText) {
        if (!reactionMode || expanded)
            return
        expanded = true
        if (!anchorItem)
            placeAtPoint()
        if (initialText && initialText.length > 0) {
            search.text = initialText
            app.emojiCatalog.searchText = initialText
        }
        search.forceActiveFocus()
    }

    function sharedAction(event) {
        if (!reactionMode || !opened || tonePopup.visible || app.appLock.locked)
            return ""
        const action = app.shortcuts.dialogActionForKey(event.key, event.modifiers)
        if (DialogEditorKeys.ownsKey(search, event, action)
                || (action === "dialog.activate" && DialogEditorKeys.ownsSubmitKey(search, event)))
            return ""
        return action === "dialog.previousItem" || action === "dialog.nextItem"
            || action === "dialog.activate" || action === "dialog.close"
            || (action === "dialog.focusInput" && !compact) ? action : ""
    }

    function activeGrid() {
        if (activeTab === "custom")
            return customEmojiGrid
        if (activeTab === "stickers")
            return stickerReactionGrid
        return emojiGrid
    }

    function moveSharedGridHighlight(delta) {
        if (!opened || compact || tonePopup.visible)
            return
        var grid = activeGrid()
        if (!grid || grid.count === 0) {
            if (picker.textReactionActive && textReactionButton)
                textReactionButton.forceActiveFocus(Qt.ShortcutFocusReason)
            return
        }
        const index = grid.activeFocus
            ? Math.max(0, Math.min(grid.count - 1, grid.currentIndex + delta))
            : (delta > 0 ? 0 : grid.count - 1)
        grid.currentIndex = index
        grid.positionViewAtIndex(index, GridView.Contain)
        grid.forceActiveFocus(Qt.ShortcutFocusReason)
    }

    function handleSharedKey(event) {
        const action = sharedAction(event)
        if (action === "")
            return
        event.accepted = true
        switch (action) {
        case "dialog.close":
            if (!event.isAutoRepeat)
                close()
            return
        case "dialog.focusInput":
            search.forceActiveFocus(Qt.ShortcutFocusReason)
            return
        case "dialog.activate":
            if (!event.isAutoRepeat) {
                if (compact) {
                    if (quickBar.keyboardActive && quickBar.activeFocus) {
                        quickBar.activate(quickBar.focusIndex)
                    } else {
                        quickBar.keyboardActive = true
                        quickBar.forceActiveFocus(Qt.ShortcutFocusReason)
                    }
                } else if (textReactionButton && textReactionButton.activeFocus
                        && picker.textReactionActive) {
                    picker.chooseTextReaction()
                } else if (picker.activeTab === "emoji" && emojiGrid.activeFocus
                        && !searchTimer.running
                        && DialogListKeys.visibleOrRevealCurrent(emojiGrid, true, GridView.Contain)) {
                    choose(emojiGrid.currentItem.emoji)
                } else if (picker.activeTab === "custom" && customEmojiGrid.activeFocus
                        && DialogListKeys.visibleOrRevealCurrent(customEmojiGrid, true, GridView.Contain)) {
                    var cRow = customEmojiGrid.currentItem.modelData
                    chooseCustom(cRow.url, cRow)
                } else if (picker.activeTab === "stickers" && stickerReactionGrid.activeFocus
                        && DialogListKeys.visibleOrRevealCurrent(stickerReactionGrid, true, GridView.Contain)) {
                    var sRow = stickerReactionGrid.currentItem.modelData
                    chooseCustom(sRow.url, sRow)
                }
            }
            return
        }
        const delta = action === "dialog.nextItem" ? 1 : -1
        if (compact) {
            quickBar.focusIndex = Math.max(0, Math.min(quickBar.quickCount, quickBar.focusIndex + delta))
            quickBar.keyboardActive = true
            quickBar.forceActiveFocus(Qt.ShortcutFocusReason)
        } else if (searchTimer.running) {
            searchTimer.stop()
            app.emojiCatalog.searchText = search.text
            Qt.callLater(picker.moveSharedGridHighlight, delta)
        } else {
            moveSharedGridHighlight(delta)
        }
    }

    function canNativeActivate(event) {
        return !reactionMode || (!event.isAutoRepeat
            && (event.modifiers & ~Qt.KeypadModifier) === Qt.NoModifier)
    }

    readonly property string activeSearchQuery:
        search ? search.text.trim().toLowerCase() : ""
    readonly property string textReactionCandidate: {
        if (!picker.textReactionOffered || !search || search.text.length === 0)
            return ""
        if (typeof app.emojiCatalog.sanitizeTextReaction === "function")
            return app.emojiCatalog.sanitizeTextReaction(search.text)
        return ""
    }
    readonly property bool textReactionActive:
        picker.textReactionOffered && picker.textReactionCandidate.length > 0
    readonly property bool activeTabHasMatches:
        picker.activeTab === "custom" ? picker.filteredCustomEmoji.length > 0
        : picker.activeTab === "stickers" ? picker.filteredReactionStickers.length > 0
        : (app.emojiCatalog.count > 0
           || (search && (searchTimer.running || app.emojiCatalog.searchText !== search.text)))

    function chooseFirstResult() {
        if (search.text.length > 0 && picker.activeSearchQuery.length === 0)
            return
        if (searchTimer.running || app.emojiCatalog.searchText !== search.text) {
            searchTimer.stop()
            app.emojiCatalog.searchText = search.text
        }
        if (picker.activeTab === "custom") {
            if (picker.filteredCustomEmoji.length > 0) {
                var customRow = picker.filteredCustomEmoji[0]
                picker.chooseCustom(customRow.url, customRow)
            } else if (picker.textReactionActive) {
                picker.chooseTextReaction()
            }
            return
        }
        if (picker.activeTab === "stickers") {
            if (picker.filteredReactionStickers.length > 0) {
                var stickerRow = picker.filteredReactionStickers[0]
                picker.chooseCustom(stickerRow.url, stickerRow)
            } else if (picker.textReactionActive) {
                picker.chooseTextReaction()
            }
            return
        }
        // Read row 0 from the MODEL, not a delegate: the reset above clears
        // the grid's delegates and they are recreated on the next layout
        // pass, so itemAtIndex(0) is null (or stale) right after a flush.
        // 257 is EmojiCatalog::EmojiRole (Qt.UserRole + 1), which is exactly
        // the `emoji` the delegate would have shown.
        var m = app.emojiCatalog
        if (m.rowCount() <= 0) {
            if (picker.textReactionActive)
                picker.chooseTextReaction()
            return
        }
        var first = m.data(m.index(0, 0), Qt.UserRole + 1)
        if (first)
            picker.choose(first)
    }

    function choose(emoji) {
        if (!emoji || emoji.length === 0) return
        app.emojiCatalog.recordUse(emoji)
        emojiChosen(emoji)
        if (closeAfterSelection) close()
    }

    function chooseTextReaction() {
        var key = picker.textReactionCandidate
        if (!key || key.length === 0)
            return
        emojiChosen(key)
        if (closeAfterSelection)
            close()
    }

    // Custom emoji from the image packs, in both modes. A custom-emoji
    // reaction is an m.reaction whose key is the pack image's mxc URI (the
    // Cinny/Sable convention, an ecosystem extension rather than part of the
    // image-pack standard); MessageDelegate renders such a key as an image. In
    // the composer a pick inserts the shortcode text, bound to that exact image.
    // Doesn't call recordUse(): recents are the Unicode catalogue's.
    readonly property bool customEmojiOffered: allowCustomEmoji && app.stickers.available
    // Empty: every pack, favourites and recents first.
    property string customPackId: ""
    readonly property var customEmoji: {
        var _live = app.stickers.revision
        if (!(picker.customEmojiOffered && picker.visible && !picker.compact))
            return []
        var packId = picker.customPackId || ""
        if (packId.length > 0) {
            var rows = app.stickers.packEmoticons(packId)
            if (rows.length > 0)
                return rows
        }
        return app.stickers.reactionEmoticons()
    }
    readonly property bool hasCustomEmoji: {
        var _live = app.stickers.revision
        if (!(picker.customEmojiOffered && picker.visible && !picker.compact))
            return false
        if (typeof app.stickers.hasReactionEmoticons === "function")
            return app.stickers.hasReactionEmoticons()
        return picker.customEmoji.length > 0
    }
    readonly property bool reactionStickersOffered:
        reactionMode && customEmojiOffered
    property string stickerPackId: ""
    readonly property bool hasReactionStickers: {
        var _live = app.stickers.revision
        if (!(picker.reactionStickersOffered && picker.visible && !picker.compact))
            return false
        if (typeof app.stickers.hasReactionStickers === "function")
            return app.stickers.hasReactionStickers()
        return false
    }
    readonly property var reactionStickers: {
        var _live = app.stickers.revision
        if (!(picker.reactionStickersOffered && picker.visible && !picker.compact
              && picker.activeTab === "stickers"))
            return []
        if (typeof app.stickers.reactionStickers !== "function")
            return []
        var packId = picker.stickerPackId || ""
        if (packId.length > 0 && picker.activeSearchQuery.length === 0
                && typeof app.stickers.packStickers === "function") {
            var rows = app.stickers.packStickers(packId)
            if (rows.length > 0)
                return rows
        }
        return app.stickers.reactionStickers()
    }
    function filterPackRows(rows, query) {
        if (!rows || rows.length === 0)
            return []
        if (!query || query.length === 0)
            return rows
        var words = query.split(/\s+/)
        var out = []
        for (var i = 0; i < rows.length; ++i) {
            var row = rows[i]
            var hay = ((row.shortcode || "") + " " + (row.body || "") + " "
                       + (row.packName || "")).toLowerCase()
            var ok = true
            for (var w = 0; w < words.length; ++w) {
                if (words[w].length > 0 && hay.indexOf(words[w]) < 0) {
                    ok = false
                    break
                }
            }
            if (ok)
                out.push(row)
        }
        return out
    }
    readonly property var filteredCustomEmoji: {
        var _live = app.stickers.revision
        if (!(picker.customEmojiOffered && picker.visible && !picker.compact
              && picker.activeTab === "custom"))
            return []
        var base = picker.activeSearchQuery.length > 0
            ? app.stickers.reactionEmoticons()
            : picker.customEmoji
        return picker.filterPackRows(base, picker.activeSearchQuery)
    }
    readonly property var filteredReactionStickers:
        picker.activeTab === "stickers"
        ? picker.filterPackRows(picker.reactionStickers, picker.activeSearchQuery)
        : []
    readonly property bool showTabs:
        picker.hasCustomEmoji || picker.hasReactionStickers
    readonly property var tabModel: {
        var tabs = [{ label: qsTr("Emoji"), value: "emoji", enabled: true }]
        if (picker.hasCustomEmoji)
            tabs.push({ label: qsTr("Custom emoji"), value: "custom", enabled: true })
        if (picker.hasReactionStickers)
            tabs.push({ label: qsTr("Stickers"), value: "stickers", enabled: true })
        return tabs
    }
    onHasCustomEmojiChanged: if (activeTab === "custom" && !hasCustomEmoji) activeTab = "emoji"
    onHasReactionStickersChanged: if (activeTab === "stickers" && !hasReactionStickers) activeTab = "emoji"
    onActiveTabChanged: {
        previewEmoji = ""
        previewCustomMxc = ""
        previewName = ""
        previewCell = null
    }
    function chooseCustom(url, row) {
        if (!url || url.indexOf("mxc://") !== 0) return
        if (reactionMode) {
            if (row)
                app.stickers.recordCustomUse(row)
            emojiChosen(url)
        }
        else if (row)
            customChosen(row)
        if (closeAfterSelection) close()
    }

    function openTonePopupFor(cellItem, baseEmoji) {
        tonePopup.variants = app.emojiCatalog.variantsFor(baseEmoji)
        if (tonePopup.variants.length === 0)
            return
        var p = cellItem.mapToItem(picker.contentItem, 0, cellItem.height)
        tonePopup.originCell = cellItem
        tonePopup.x = Math.max(0, Math.min(p.x,
                                           picker.contentItem.width
                                           - tonePopup.width))
        tonePopup.y = Math.max(0, Math.min(p.y,
                                           picker.contentItem.height
                                           - tonePopup.height))
        tonePopup.open()
    }

    Shortcut {
        sequences: ["Alt+V"]
        enabled: picker.visible && !picker.compact && picker.activeTab === "emoji"
        onActivated: picker.openTonesForCurrentCell()
    }
    function openTonesForCurrentCell() {
        var cell = picker.previewCell
        if (!cell || !cell.hasSkinTones)
            cell = emojiGrid.currentItem
        if (!cell || !cell.hasSkinTones)
            return
        picker.openTonePopupFor(cell, cell.baseEmoji)
    }

    onAboutToShow: {
        expanded = openExpanded
        openExpanded = false
        activeTab = "emoji"
        if (!anchorItem)
            placeAtPoint()
        search.text = ""
        if (reactionMode) {
            app.emojiCatalog.prepareForPickerOpen("Recently Used")
            if (app.emojiCatalog.count === 0)
                app.emojiCatalog.category = "Smileys & Emotion"
        } else {
            app.emojiCatalog.prepareForPickerOpen("")
        }
        previewEmoji = ""
        previewCustomMxc = ""
        previewName = ""
        previewCell = null
        customPackId = ""
        stickerPackId = ""
        quickBar.focusIndex = 0
        if (picker.customEmojiOffered)
            app.stickers.refreshIfStale()
        Qt.callLater(function() {
            if (picker.compact)
                quickBar.forceActiveFocus()
            else
                search.forceActiveFocus()
        })
    }

    background: Item {
        Rectangle {
            id: pickerPanel
            objectName: "emojiPickerPanel"
            anchors.fill: parent
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            border.width: 2
            radius: picker.compact ? height / 2 : AppTheme.menuRadius + 6

            MouseArea {
                anchors.fill: parent
                anchors.leftMargin: -picker.leftInset
                anchors.rightMargin: -picker.rightInset
                anchors.topMargin: -picker.topInset
                anchors.bottomMargin: -picker.bottomInset
                acceptedButtons: Qt.AllButtons
            }
        }
        MultiEffect {
            source: pickerPanel
            anchors.fill: pickerPanel
            z: -1
            shadowEnabled: true
            shadowColor: AppTheme.shadow
            shadowBlur: 0.6
            shadowVerticalOffset: 2
            shadowHorizontalOffset: 0
        }
    }

    contentItem: Item {
        Keys.onShortcutOverride: (event) => {
            if (picker.sharedAction(event) !== "")
                event.accepted = true
        }
        Keys.onPressed: (event) => picker.handleSharedKey(event)
        Item {
            id: reactionDialogKeySink
            Keys.onPressed: (event) => picker.handleSharedKey(event)
        }

    Item {
        id: quickBar
        Keys.forwardTo: [reactionDialogKeySink]
        objectName: "reactionQuickBar"
        visible: picker.compact
        anchors.fill: parent
        readonly property int cellSize: 38
        readonly property int pad: 6
        readonly property var _defaults:
            ["👍", "❤️", "😂", "😮", "😢", "🙏", "🎉", "🔥"]
        readonly property var quickEmoji: {
            var out = []
            var recents = app.emojiCatalog.recentEmoji || []
            for (var i = 0; i < recents.length && out.length < 8; ++i) {
                if (recents[i] && out.indexOf(recents[i]) < 0)
                    out.push(recents[i])
            }
            for (var j = 0; j < _defaults.length && out.length < 8; ++j) {
                if (out.indexOf(_defaults[j]) < 0)
                    out.push(_defaults[j])
            }
            return out
        }
        readonly property int quickCount: quickEmoji.length
        property int focusIndex: 0
        property bool keyboardActive: false
        implicitWidth: 2 * pad + (quickCount + 1) * cellSize
                       + quickSeparator.width
        implicitHeight: 2 * pad + cellSize
        activeFocusOnTab: true
        Accessible.role: Accessible.ToolBar
        Accessible.name: qsTr("Quick reactions")
        onVisibleChanged: keyboardActive = false

        function activate(index) {
            if (index >= quickCount)
                picker.expand()
            else
                picker.choose(quickEmoji[index])
        }
        Keys.onPressed: (event) => {
            var plain = !(event.modifiers & (Qt.ControlModifier
                                             | Qt.AltModifier
                                             | Qt.MetaModifier))
            switch (event.key) {
            case Qt.Key_Left:
                focusIndex = Math.max(0, focusIndex - 1)
                keyboardActive = true
                event.accepted = true
                return
            case Qt.Key_Right:
                focusIndex = Math.min(quickCount, focusIndex + 1)
                keyboardActive = true
                event.accepted = true
                return
            case Qt.Key_Home:
                focusIndex = 0
                keyboardActive = true
                event.accepted = true
                return
            case Qt.Key_End:
                focusIndex = quickCount
                keyboardActive = true
                event.accepted = true
                return
            case Qt.Key_Return:
            case Qt.Key_Enter:
            case Qt.Key_Space:
                if (picker.canNativeActivate(event))
                    activate(focusIndex)
                event.accepted = true
                return
            case Qt.Key_Down:
                picker.expand()
                event.accepted = true
                return
            }
            if (plain && event.text.length > 0
                    && event.text.charCodeAt(0) >= 0x20
                    && event.text.charCodeAt(0) !== 0x7f) {
                picker.expand(event.text)
                event.accepted = true
            }
        }

        Row {
            id: quickRow
            x: quickBar.pad
            y: quickBar.pad
            spacing: 0
            Repeater {
                model: quickBar.quickEmoji
                delegate: Item {
                    id: quickCell
                    required property int index
                    required property string modelData
                    readonly property bool current: quickBar.activeFocus
                        && quickBar.keyboardActive
                        && quickBar.focusIndex === index
                    width: quickBar.cellSize
                    height: quickBar.cellSize
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("React with %1").arg(modelData)
                    Accessible.onPressAction: quickBar.activate(index)
                    Rectangle {
                        anchors.fill: parent
                        radius: AppTheme.radiusControl
                        color: quickCell.current || (quickHover.hovered && !quickBar.keyboardActive)
                               ? AppTheme.stormSelection : "transparent"
                        border.width: quickCell.current ? 2 : 0
                        border.color: AppTheme.bolt
                    }
                    Text {
                        anchors.centerIn: parent
                        text: quickCell.modelData
                        color: picker.palette.windowText
                        font.family: app.emojiFontFamily || ""
                        font.pixelSize: AppTheme.scaled(24)
                        scale: quickHover.hovered ? 1.18 : 1
                        Behavior on scale {
                            NumberAnimation { duration: 110; easing.type: Easing.OutCubic }
                        }
                    }
                    HoverHandler { id: quickHover }
                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.LeftButton
                        cursorShape: Qt.PointingHandCursor
                        onClicked: quickBar.activate(quickCell.index)
                    }
                }
            }
            Item {
                id: quickSeparator
                width: 9
                height: quickBar.cellSize
                Rectangle {
                    anchors.centerIn: parent
                    width: 1
                    height: parent.height - 2 * AppTheme.spacing8
                    color: AppTheme.stormBorder
                }
            }
            Item {
                id: quickMore
                objectName: "reactionQuickMore"
                readonly property bool hoverHighlighted: quickMoreHover.hovered && !quickBar.keyboardActive
                readonly property bool current: quickBar.activeFocus
                    && quickBar.keyboardActive
                    && quickBar.focusIndex === quickBar.quickCount
                width: quickBar.cellSize
                height: quickBar.cellSize
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Show all emoji")
                Accessible.onPressAction: picker.expand()
                ToolTip.text: qsTr("All emoji")
                ToolTip.visible: quickMoreHover.hovered
                ToolTip.delay: 500
                Rectangle {
                    anchors.fill: parent
                    radius: AppTheme.radiusControl
                    color: quickMore.hoverHighlighted || quickMore.current
                           ? AppTheme.stormSelection : "transparent"
                    border.width: quickMore.current ? 2 : 0
                    border.color: AppTheme.bolt
                }
                Icon {
                    anchors.centerIn: parent
                    name: "add_reaction"
                    size: 20
                    color: quickMore.hoverHighlighted || quickMore.current
                           ? AppTheme.stormText : AppTheme.stormTextMuted
                }
                HoverHandler { id: quickMoreHover }
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.LeftButton
                    cursorShape: Qt.PointingHandCursor
                    onClicked: picker.expand()
                }
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        visible: !picker.compact

        AppTextField {
            id: search
            objectName: "emojiSearch"
            Keys.forwardTo: [reactionDialogKeySink]
            Layout.fillWidth: true
            Layout.topMargin: AppTheme.spacing12
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.bottomMargin: picker.showTabs || picker.textReactionActive
                                 ? AppTheme.spacing6 : AppTheme.spacing10
            searchIcon: true
            storm: true
            placeholderText: picker.activeTab === "custom" ? qsTr("Search custom emoji")
                           : picker.activeTab === "stickers" ? qsTr("Search stickers")
                           : qsTr("Search emoji")
            Accessible.name: picker.activeTab === "custom"
                             ? qsTr("Search custom emoji by name")
                             : picker.activeTab === "stickers"
                               ? qsTr("Search stickers by name")
                               : qsTr("Search emoji by name or keyword")
            selectByMouse: true
            onTextEdited: searchTimer.restart()
            Keys.onDownPressed: {
                if (picker.activeTab === "emoji"
                        && (searchTimer.running || app.emojiCatalog.searchText !== search.text)) {
                    searchTimer.stop()
                    app.emojiCatalog.searchText = search.text
                }
                var grid = picker.activeGrid()
                if (grid && grid.count > 0)
                    grid.forceActiveFocus()
                else if (picker.textReactionActive)
                    textReactionButton.forceActiveFocus()
            }
            Keys.onReturnPressed: (event) => { if (picker.canNativeActivate(event)) picker.chooseFirstResult() }
            Keys.onEnterPressed: (event) => { if (picker.canNativeActivate(event)) picker.chooseFirstResult() }
            Timer {
                id: searchTimer
                interval: 150
                repeat: false
                onTriggered: app.emojiCatalog.searchText = search.text
            }
        }

        AbstractButton {
            id: textReactionButton
            objectName: "textReactionButton"
            Keys.forwardTo: [reactionDialogKeySink]
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.bottomMargin: AppTheme.spacing6
            Layout.preferredHeight: AppTheme.scaled(32)
            padding: 0
            visible: picker.textReactionActive
            hoverEnabled: true
            focusPolicy: Qt.TabFocus
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("React with “%1”").arg(picker.textReactionCandidate)
            onClicked: picker.chooseTextReaction()
            Keys.onReturnPressed: (event) => {
                if (picker.canNativeActivate(event))
                    picker.chooseTextReaction()
                event.accepted = true
            }
            Keys.onEnterPressed: (event) => {
                if (picker.canNativeActivate(event))
                    picker.chooseTextReaction()
                event.accepted = true
            }
            Keys.onSpacePressed: (event) => {
                if (picker.canNativeActivate(event))
                    picker.chooseTextReaction()
                event.accepted = true
            }
            Keys.onUpPressed: (event) => {
                search.forceActiveFocus()
                event.accepted = true
            }
            Keys.onDownPressed: (event) => {
                var grid = picker.activeGrid()
                if (grid && grid.count > 0) {
                    grid.forceActiveFocus()
                    event.accepted = true
                }
            }
            background: Rectangle {
                radius: AppTheme.radiusControl
                color: textReactionButton.down || textReactionButton.hovered
                       || textReactionButton.visualFocus
                       ? AppTheme.stormSelection : AppTheme.stormInset
                border.width: textReactionButton.visualFocus ? 2 : 1
                border.color: textReactionButton.visualFocus
                              ? AppTheme.bolt : AppTheme.stormBorder
            }
            contentItem: RowLayout {
                spacing: AppTheme.spacing6
                Icon {
                    Layout.leftMargin: AppTheme.spacing6
                    name: "add_reaction"
                    size: 16
                    color: AppTheme.bolt
                }
                Label {
                    id: textReactionLabel
                    objectName: "textReactionLabel"
                    Layout.fillWidth: true
                    text: qsTr("React with “%1”")
                          .arg("\u2068" + picker.textReactionCandidate + "\u2069")
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    maximumLineCount: 1
                    color: AppTheme.stormText
                    font.family: AppTheme.uiFont
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightMedium
                    verticalAlignment: Text.AlignVCenter
                }
                MenuKeycap {
                    objectName: "textReactionReturnHint"
                    Layout.rightMargin: AppTheme.spacing6
                    iconName: "keyboard_return"
                    visible: !picker.activeTabHasMatches
                }
            }
            PlainToolTip {
                visible: textReactionButton.hovered && textReactionLabel.truncated
                delay: 400
                text: textReactionLabel.text
                width: Math.min(implicitWidth, AppTheme.scaled(320))
            }
        }

        SegmentedControl {
            id: pickerTabs
            objectName: "emojiPickerTabs"
            visible: picker.showTabs
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.bottomMargin: AppTheme.spacing6
            storm: true
            dense: true
            fitWidth: true
            keyForwardTargets: [reactionDialogKeySink]
            model: picker.tabModel
            current: picker.activeTab
            onActivated: (value) => picker.activeTab = value
        }

        ScrollView {
            id: railScroll
            visible: picker.activeTab === "emoji"
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.bottomMargin: AppTheme.spacing8
            Layout.preferredHeight: 28
            contentWidth: categoryRow.implicitWidth
            clip: true
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AlwaysOff }
            ScrollBar.horizontal: AppScrollBar { thin: true; policy: ScrollBar.AsNeeded }
            SmoothWheelArea {
                axis: "horizontal"
                scrollTarget: railScroll.contentItem as Flickable
            }
            Row {
                id: categoryRow
                spacing: AppTheme.spacing2
                Repeater {
                    model: app.emojiCatalog.categories
                    delegate: AbstractButton {
                        id: categoryCell
                        required property string modelData
                        readonly property bool selected:
                            search.text.length === 0
                            && app.emojiCatalog.category === modelData
                        implicitWidth: 28
                        implicitHeight: 28
                        hoverEnabled: true
                        focusPolicy: Qt.TabFocus
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: modelData
                        Accessible.checked: categoryCell.selected
                        onActiveFocusChanged: {
                            var f = railScroll.contentItem as Flickable
                            if (!activeFocus || !f)
                                return
                            if (categoryCell.x < f.contentX)
                                f.contentX = categoryCell.x
                            else if (categoryCell.x + categoryCell.width
                                     > f.contentX + f.width)
                                f.contentX = categoryCell.x + categoryCell.width
                                             - f.width
                        }
                        ToolTip.text: modelData
                        ToolTip.visible: hovered
                        ToolTip.delay: 500
                        onClicked: {
                            app.emojiCatalog.category = modelData
                            search.text = ""
                            app.emojiCatalog.searchText = ""
                            emojiGrid.forceActiveFocus()
                        }
                        contentItem: Icon {
                            name: picker._categoryIcons[categoryCell.modelData]
                                  || "mood"
                            size: 18
                            color: categoryCell.selected ? AppTheme.bolt
                                 : categoryCell.hovered || categoryCell.visualFocus
                                   ? AppTheme.stormText
                                   : AppTheme.stormTextMuted
                        }
                        background: Rectangle {
                            radius: AppTheme.radiusControl
                            color: categoryCell.selected || categoryCell.hovered
                                   || categoryCell.visualFocus
                                   ? AppTheme.stormSelection : "transparent"
                            border.width: categoryCell.visualFocus ? 2 : 0
                            border.color: AppTheme.bolt
                            Rectangle {
                                visible: categoryCell.selected
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.leftMargin: 2
                                anchors.rightMargin: 2
                                height: 2
                                color: AppTheme.bolt
                            }
                        }
                    }
                }
            }
        }
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.topMargin: AppTheme.spacing8
            Layout.bottomMargin: AppTheme.spacing8

            ColumnLayout {
                anchors.fill: parent
                spacing: AppTheme.spacing6

                MenuSectionLabel {
                    Layout.fillWidth: true
                    visible: picker.activeTab === "emoji"
                    text: picker.sectionHeading
                    SmoothWheelArea { scrollTarget: emojiGrid }
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    visible: picker.activeTab === "emoji"

                    GridView {
                        id: emojiGrid
                        objectName: "emojiGrid"
                        anchors.fill: parent
                        clip: true
                        readonly property int columns: Math.max(
                            1, Math.floor(width / AppTheme.emojiCellSize))
                        cellWidth: Math.floor(width / columns)
                        cellHeight: AppTheme.emojiCellSize
                        model: app.emojiCatalog
                        keyNavigationWraps: false
                        activeFocusOnTab: true
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                        SmoothWheelArea {}

                        function navigate(key, ctrl) {
                            var n = count
                            if (n <= 0)
                                return false
                            var cols = columns
                            var page = Math.max(1, Math.floor(height / cellHeight) - 1) * cols
                            var to = currentIndex
                            switch (key) {
                            case Qt.Key_Up:
                                if (currentIndex >= cols)
                                    return false
                                search.forceActiveFocus()
                                return true
                            case Qt.Key_Home:
                                to = ctrl ? 0 : currentIndex - currentIndex % cols
                                break
                            case Qt.Key_End:
                                to = ctrl ? n - 1
                                    : Math.min(n - 1, currentIndex - currentIndex % cols + cols - 1)
                                break
                            case Qt.Key_PageUp:
                                to = Math.max(0, currentIndex - page)
                                break
                            case Qt.Key_PageDown:
                                to = Math.min(n - 1, currentIndex + page)
                                break
                            default:
                                return false
                            }
                            currentIndex = to
                            positionViewAtIndex(to, GridView.Contain)
                            return true
                        }
                        function resetToStart() {
                            currentIndex = 0
                            positionViewAtBeginning()
                        }
                        Connections {
                            target: app.emojiCatalog
                            function onCategoryChanged() { Qt.callLater(emojiGrid.resetToStart) }
                            function onSearchTextChanged() { Qt.callLater(emojiGrid.resetToStart) }
                        }

                        delegate: Item {
                            id: cell
                            Keys.forwardTo: [reactionDialogKeySink]
                            required property int index
                            required property string emoji
                            required property string name
                            required property string baseEmoji
                            required property bool hasSkinTones
                            required property string accessibleLabel
                            width: emojiGrid.cellWidth
                            height: emojiGrid.cellHeight
                            // Not a Tab stop: the grid is ONE (arrows move
                            // inside it), or a keyboard user would have to Tab
                            // through every emoji to leave it.
                            activeFocusOnTab: false
                            focus: GridView.isCurrentItem
                            Accessible.name: accessibleLabel
                            Accessible.role: Accessible.Button

                            onActiveFocusChanged: {
                                if (activeFocus) {
                                    picker.previewEmoji = cell.emoji
                                    picker.previewCustomMxc = ""
                                    picker.previewName = cell.name
                                    picker.previewCell = cell
                                } else if (picker.previewEmoji === cell.emoji) {
                                    picker.previewEmoji = ""
                                    picker.previewName = ""
                                    if (picker.previewCell === cell)
                                        picker.previewCell = null
                                }
                            }

                            Rectangle {
                                anchors.centerIn: parent
                                width: Math.min(cell.width, cell.height)
                                       - AppTheme.spacing4
                                height: width
                                radius: AppTheme.radiusControl
                                color: cell.activeFocus || (mouse.hovered
                                       && (!picker.reactionMode || !emojiGrid.activeFocus))
                                       ? AppTheme.stormSelection : "transparent"
                                border.width: cell.activeFocus ? 2 : 0
                                border.color: AppTheme.bolt
                            }
                            // Text, not Label: a Label re-runs its style bindings on every popup open and close.
                            Text {
                                anchors.centerIn: parent
                                text: cell.emoji
                                color: picker.palette.windowText
                                // Named, not left to fallback: Qt 6.8 picks a
                                // monochrome face. Resolved in C++; empty when
                                // the host has none.
                                font.family: app.emojiFontFamily || ""
                                font.pixelSize: AppTheme.emojiGlyphSize
                            }
                            Text {
                                visible: cell.hasSkinTones
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.margins: AppTheme.spacing4
                                text: "◢"
                                color: cell.activeFocus || mouse.hovered
                                       ? AppTheme.bolt : AppTheme.stormTextFaint
                                font.pixelSize: AppTheme.scaled(8)
                            }
                            HoverHandler {
                                id: mouse
                                onHoveredChanged: {
                                    if (hovered) {
                                        picker.previewEmoji = cell.emoji
                                        picker.previewCustomMxc = ""
                                        picker.previewName = cell.name
                                        picker.previewCell = cell
                                    } else if (picker.previewEmoji === cell.emoji) {
                                        picker.previewEmoji = ""
                                        picker.previewName = ""
                                        if (picker.previewCell === cell)
                                            picker.previewCell = null
                                    }
                                }
                            }
                            // A MouseArea, not a TapHandler: a handler grabs
                            // without accepting, so the background sink would
                            // also get the press, take the exclusive grab and
                            // cancel the tap. A MouseArea accepts, so delivery
                            // stops here. preventStealing is false, so the
                            // Flickable still takes drags.
                            MouseArea {
                                anchors.fill: parent
                                acceptedButtons: Qt.LeftButton | Qt.RightButton
                                onPressAndHold: if (cell.hasSkinTones)
                                                    cell.openVariants()
                                onClicked: (mouse) => {
                                    if (mouse.button === Qt.RightButton) {
                                        if (cell.hasSkinTones)
                                            cell.openVariants()
                                    } else {
                                        picker.choose(cell.emoji)
                                    }
                                }
                            }
                            function openVariants() {
                                picker.openTonePopupFor(cell, baseEmoji)
                            }
                            Keys.onReturnPressed: (event) => { if (picker.canNativeActivate(event)) picker.choose(emoji) }
                            Keys.onEnterPressed: (event) => { if (picker.canNativeActivate(event)) picker.choose(emoji) }
                            Keys.onSpacePressed: (event) => { if (picker.canNativeActivate(event)) picker.choose(emoji) }
                            Keys.onMenuPressed: if (hasSkinTones) openVariants()
                            // Unhandled keys must stay unaccepted: a handler
                            // accepts by default, which swallowed Escape and
                            // the popup could not be closed from the grid.
                            Keys.onPressed: (event) => {
                                event.accepted = false
                                if (event.key === Qt.Key_V && event.modifiers & Qt.AltModifier
                                        && hasSkinTones) {
                                    openVariants()
                                    event.accepted = true
                                    return
                                }
                                if (event.modifiers & (Qt.AltModifier | Qt.MetaModifier))
                                    return
                                if (emojiGrid.navigate(event.key,
                                        !!(event.modifiers & Qt.ControlModifier)))
                                    event.accepted = true
                            }
                        }
                    }

                    MiddleClickScroller {
                        objectName: "emojiGridMiddleClickScroller"
                        anchors.fill: parent
                        z: 1
                        view: emojiGrid
                    }

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - AppTheme.spacing24
                        visible: app.emojiCatalog.count === 0
                        text: app.emojiCatalog.category === "Recently Used" && search.text.length === 0
                              ? qsTr("No recently used emoji") : qsTr("No emoji found")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textBody
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightCompact
                        lineHeightMode: Text.ProportionalHeight
                        Accessible.name: text
                    }
                }

                PackChipStrip {
                    id: customPackStrip
                    objectName: "customEmojiPackStrip"
                    Layout.fillWidth: true
                    Layout.preferredHeight: implicitHeight
                    visible: picker.activeTab === "custom" && packCount > 1
                    usage: "emoticon"
                    showAll: true
                    allCurrent: picker.customPackId.length === 0
                                || picker.activeSearchQuery.length > 0
                    currentPackId: picker.activeSearchQuery.length > 0
                                   ? "" : picker.customPackId
                    onPackChosen: (packId) => {
                        if (search.text.length > 0) {
                            search.text = ""
                            app.emojiCatalog.searchText = ""
                        }
                        picker.customPackId = packId
                    }
                }

                MenuSectionLabel {
                    Layout.fillWidth: true
                    visible: picker.activeTab === "custom"
                    text: picker.activeSearchQuery.length > 0
                          ? qsTr("Search results") : qsTr("Custom emoji")
                    SmoothWheelArea { scrollTarget: customEmojiGrid }
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    visible: picker.activeTab === "custom"

                    GridView {
                        id: customEmojiGrid
                        objectName: "customEmojiGrid"
                        anchors.fill: parent
                        clip: true
                        readonly property int columns: Math.max(
                            1, Math.floor(width / AppTheme.emojiCellSize))
                        cellWidth: Math.floor(width / columns)
                        cellHeight: AppTheme.emojiCellSize
                        model: picker.filteredCustomEmoji
                        keyNavigationWraps: false
                        activeFocusOnTab: true
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                        SmoothWheelArea {}

                        function navigate(key, ctrl) {
                            var n = count
                            if (n <= 0)
                                return false
                            var cols = columns
                            var page = Math.max(1, Math.floor(height / cellHeight) - 1) * cols
                            var to = currentIndex
                            switch (key) {
                            case Qt.Key_Up:
                                if (currentIndex >= cols)
                                    return false
                                search.forceActiveFocus()
                                return true
                            case Qt.Key_Home:
                                to = ctrl ? 0 : currentIndex - currentIndex % cols
                                break
                            case Qt.Key_End:
                                to = ctrl ? n - 1
                                    : Math.min(n - 1, currentIndex - currentIndex % cols + cols - 1)
                                break
                            case Qt.Key_PageUp:
                                to = Math.max(0, currentIndex - page)
                                break
                            case Qt.Key_PageDown:
                                to = Math.min(n - 1, currentIndex + page)
                                break
                            default:
                                return false
                            }
                            currentIndex = to
                            positionViewAtIndex(to, GridView.Contain)
                            return true
                        }
                        onModelChanged: {
                            currentIndex = 0
                            positionViewAtBeginning()
                            if (picker.previewCustomMxc.length > 0) {
                                picker.previewCustomMxc = ""
                                picker.previewName = ""
                            }
                        }

                        delegate: AbstractButton {
                            id: customCell
                            objectName: "customEmojiCell"
                            Keys.forwardTo: [reactionDialogKeySink]
                            required property int index
                            required property var modelData
                            width: customEmojiGrid.cellWidth
                            height: customEmojiGrid.cellHeight
                            leftPadding: Math.max(2, Math.floor((width - 28) / 2))
                            rightPadding: leftPadding
                            topPadding: Math.max(2, Math.floor((height - 28) / 2))
                            bottomPadding: topPadding
                            hoverEnabled: true
                            activeFocusOnTab: false
                            focusPolicy: Qt.NoFocus
                            focus: GridView.isCurrentItem
                            Accessible.role: Accessible.Button
                            Accessible.name: customCell.modelData.shortcode || qsTr("custom emoji")
                            Accessible.description: qsTr("Right-click to add to or "
                                                         + "remove from favourites")
                            readonly property string previewLabel:
                                customCell.modelData.packName
                                ? ":" + customCell.modelData.shortcode + ":  ·  "
                                  + customCell.modelData.packName
                                : ":" + customCell.modelData.shortcode + ":"
                            onHoveredChanged: {
                                if (hovered) {
                                    picker.previewEmoji = ""
                                    picker.previewCustomMxc = customCell.modelData.url || ""
                                    picker.previewName = customCell.previewLabel
                                    picker.previewCell = null
                                } else if (picker.previewCustomMxc === (customCell.modelData.url || "")) {
                                    picker.previewCustomMxc = ""
                                    picker.previewName = ""
                                }
                            }
                            onActiveFocusChanged: {
                                if (activeFocus) {
                                    picker.previewEmoji = ""
                                    picker.previewCustomMxc = customCell.modelData.url || ""
                                    picker.previewName = customCell.previewLabel
                                    picker.previewCell = null
                                } else if (picker.previewCustomMxc === (customCell.modelData.url || "")) {
                                    picker.previewCustomMxc = ""
                                    picker.previewName = ""
                                }
                            }
                            background: Rectangle {
                                anchors.centerIn: parent
                                width: Math.min(customCell.width, customCell.height)
                                       - AppTheme.spacing4
                                height: width
                                radius: AppTheme.radiusControl
                                color: customCell.activeFocus
                                       || (customCell.hovered
                                           && (!picker.reactionMode || !customEmojiGrid.activeFocus))
                                       || customCell.down
                                       ? AppTheme.stormSelection : "transparent"
                                border.width: customCell.activeFocus ? 2 : 0
                                border.color: AppTheme.bolt
                            }
                            contentItem: CustomEmojiImage {
                                id: customCellImage
                                objectName: "pickerCustomEmoji"
                                mxc: customCell.modelData.url || ""
                                edge: 28
                                prominent: true
                                hovered: customCell.hovered
                                onScreen: picker.visible
                            }
                            onClicked: {
                                customEmojiGrid.currentIndex = customCell.index
                                picker.chooseCustom(customCell.modelData.url,
                                                    customCell.modelData)
                            }
                            // Accepts right-click before the background sink cancels it.
                            MouseArea {
                                anchors.fill: parent
                                acceptedButtons: Qt.RightButton
                                onClicked: app.stickers.toggleFavourite(customCell.modelData)
                            }
                            onPressAndHold: app.stickers.toggleFavourite(customCell.modelData)
                            Keys.onReturnPressed: (event) => {
                                if (picker.canNativeActivate(event))
                                    picker.chooseCustom(customCell.modelData.url,
                                                        customCell.modelData)
                                event.accepted = true
                            }
                            Keys.onEnterPressed: (event) => {
                                if (picker.canNativeActivate(event))
                                    picker.chooseCustom(customCell.modelData.url,
                                                        customCell.modelData)
                                event.accepted = true
                            }
                            Keys.onSpacePressed: (event) => {
                                if (picker.canNativeActivate(event))
                                    picker.chooseCustom(customCell.modelData.url,
                                                        customCell.modelData)
                                event.accepted = true
                            }
                            Keys.onMenuPressed: app.stickers.toggleFavourite(customCell.modelData)
                            Keys.onPressed: (event) => {
                                event.accepted = false
                                if (event.modifiers & (Qt.AltModifier | Qt.MetaModifier))
                                    return
                                if (customEmojiGrid.navigate(event.key,
                                        !!(event.modifiers & Qt.ControlModifier)))
                                    event.accepted = true
                            }
                            Rectangle {
                                visible: app.stickers.revision >= 0
                                         && app.stickers.isFavourite(customCell.modelData.url)
                                width: 6
                                height: 6
                                radius: 3
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.margins: AppTheme.spacing4
                                color: AppTheme.accent
                            }
                        }
                    }

                    MiddleClickScroller {
                        objectName: "customEmojiGridMiddleClickScroller"
                        anchors.fill: parent
                        z: 1
                        view: customEmojiGrid
                    }

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - AppTheme.spacing24
                        visible: customEmojiGrid.count === 0
                        text: picker.activeSearchQuery.length > 0
                              ? qsTr("No custom emoji found")
                              : qsTr("No custom emoji")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textBody
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightCompact
                        lineHeightMode: Text.ProportionalHeight
                        Accessible.name: text
                    }
                }

                PackChipStrip {
                    id: stickerPackStrip
                    objectName: "stickerReactionPackStrip"
                    Layout.fillWidth: true
                    Layout.preferredHeight: implicitHeight
                    visible: picker.activeTab === "stickers" && packCount > 1
                    usage: "sticker"
                    showAll: true
                    allCurrent: picker.stickerPackId.length === 0
                                || picker.activeSearchQuery.length > 0
                    currentPackId: picker.activeSearchQuery.length > 0
                                   ? "" : picker.stickerPackId
                    onPackChosen: (packId) => {
                        if (search.text.length > 0) {
                            search.text = ""
                            app.emojiCatalog.searchText = ""
                        }
                        picker.stickerPackId = packId
                    }
                }

                MenuSectionLabel {
                    Layout.fillWidth: true
                    visible: picker.activeTab === "stickers"
                    text: picker.activeSearchQuery.length > 0
                          ? qsTr("Search results") : qsTr("Stickers")
                    SmoothWheelArea { scrollTarget: stickerReactionGrid }
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    visible: picker.activeTab === "stickers"

                    GridView {
                        id: stickerReactionGrid
                        objectName: "stickerReactionGrid"
                        anchors.fill: parent
                        clip: true
                        readonly property int columns: Math.max(
                            1, Math.floor(width / AppTheme.scaled(68)))
                        cellWidth: Math.floor(width / columns)
                        cellHeight: AppTheme.scaled(68)
                        model: picker.filteredReactionStickers
                        keyNavigationWraps: false
                        activeFocusOnTab: true
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                        SmoothWheelArea {}

                        function navigate(key, ctrl) {
                            var n = count
                            if (n <= 0)
                                return false
                            var cols = columns
                            var page = Math.max(1, Math.floor(height / cellHeight) - 1) * cols
                            var to = currentIndex
                            switch (key) {
                            case Qt.Key_Up:
                                if (currentIndex >= cols)
                                    return false
                                search.forceActiveFocus()
                                return true
                            case Qt.Key_Home:
                                to = ctrl ? 0 : currentIndex - currentIndex % cols
                                break
                            case Qt.Key_End:
                                to = ctrl ? n - 1
                                    : Math.min(n - 1, currentIndex - currentIndex % cols + cols - 1)
                                break
                            case Qt.Key_PageUp:
                                to = Math.max(0, currentIndex - page)
                                break
                            case Qt.Key_PageDown:
                                to = Math.min(n - 1, currentIndex + page)
                                break
                            default:
                                return false
                            }
                            currentIndex = to
                            positionViewAtIndex(to, GridView.Contain)
                            return true
                        }
                        onModelChanged: {
                            currentIndex = 0
                            positionViewAtBeginning()
                            if (picker.previewCustomMxc.length > 0) {
                                picker.previewCustomMxc = ""
                                picker.previewName = ""
                            }
                        }

                        delegate: AbstractButton {
                            id: stickerCell
                            objectName: "stickerReactionCell"
                            Keys.forwardTo: [reactionDialogKeySink]
                            required property int index
                            required property var modelData
                            width: stickerReactionGrid.cellWidth
                            height: stickerReactionGrid.cellHeight
                            padding: AppTheme.spacing6
                            hoverEnabled: true
                            activeFocusOnTab: false
                            focusPolicy: Qt.NoFocus
                            focus: GridView.isCurrentItem
                            readonly property string label:
                                (stickerCell.modelData.body && stickerCell.modelData.body.length > 0)
                                ? stickerCell.modelData.body
                                : (stickerCell.modelData.shortcode || qsTr("sticker"))
                            Accessible.role: Accessible.Button
                            Accessible.name: stickerCell.label
                            Accessible.description: qsTr("Right-click to add to or "
                                                         + "remove from favourites")
                            readonly property string previewLabel:
                                stickerCell.modelData.packName
                                ? stickerCell.label + "  ·  "
                                  + stickerCell.modelData.packName
                                : stickerCell.label
                            onHoveredChanged: {
                                if (hovered) {
                                    picker.previewEmoji = ""
                                    picker.previewCustomMxc = stickerCell.modelData.url || ""
                                    picker.previewName = stickerCell.previewLabel
                                    picker.previewCell = null
                                } else if (picker.previewCustomMxc === (stickerCell.modelData.url || "")) {
                                    picker.previewCustomMxc = ""
                                    picker.previewName = ""
                                }
                            }
                            onActiveFocusChanged: {
                                if (activeFocus) {
                                    picker.previewEmoji = ""
                                    picker.previewCustomMxc = stickerCell.modelData.url || ""
                                    picker.previewName = stickerCell.previewLabel
                                    picker.previewCell = null
                                } else if (picker.previewCustomMxc === (stickerCell.modelData.url || "")) {
                                    picker.previewCustomMxc = ""
                                    picker.previewName = ""
                                }
                            }
                            background: Rectangle {
                                anchors.fill: parent
                                anchors.margins: 2
                                radius: AppTheme.radiusControl
                                color: stickerCell.activeFocus
                                       || (stickerCell.hovered
                                           && (!picker.reactionMode || !stickerReactionGrid.activeFocus))
                                       || stickerCell.down
                                       ? AppTheme.stormSelection : "transparent"
                                border.width: stickerCell.activeFocus ? 2 : 0
                                border.color: AppTheme.bolt
                            }
                            contentItem: CustomEmojiImage {
                                objectName: "pickerReactionSticker"
                                mxc: stickerCell.modelData.url || ""
                                edge: 64
                                prominent: true
                                hovered: stickerCell.hovered
                                onScreen: picker.visible
                            }
                            onClicked: {
                                stickerReactionGrid.currentIndex = stickerCell.index
                                picker.chooseCustom(stickerCell.modelData.url,
                                                    stickerCell.modelData)
                            }
                            // Accepts right-click before the background sink cancels it.
                            MouseArea {
                                anchors.fill: parent
                                acceptedButtons: Qt.RightButton
                                onClicked: app.stickers.toggleFavourite(stickerCell.modelData)
                            }
                            onPressAndHold: app.stickers.toggleFavourite(stickerCell.modelData)
                            Keys.onReturnPressed: (event) => {
                                if (picker.canNativeActivate(event))
                                    picker.chooseCustom(stickerCell.modelData.url,
                                                        stickerCell.modelData)
                                event.accepted = true
                            }
                            Keys.onEnterPressed: (event) => {
                                if (picker.canNativeActivate(event))
                                    picker.chooseCustom(stickerCell.modelData.url,
                                                        stickerCell.modelData)
                                event.accepted = true
                            }
                            Keys.onSpacePressed: (event) => {
                                if (picker.canNativeActivate(event))
                                    picker.chooseCustom(stickerCell.modelData.url,
                                                        stickerCell.modelData)
                                event.accepted = true
                            }
                            Keys.onMenuPressed: app.stickers.toggleFavourite(stickerCell.modelData)
                            Keys.onPressed: (event) => {
                                event.accepted = false
                                if (event.modifiers & (Qt.AltModifier | Qt.MetaModifier))
                                    return
                                if (stickerReactionGrid.navigate(event.key,
                                        !!(event.modifiers & Qt.ControlModifier)))
                                    event.accepted = true
                            }
                            Rectangle {
                                visible: app.stickers.revision >= 0
                                         && app.stickers.isFavourite(stickerCell.modelData.url)
                                width: 6
                                height: 6
                                radius: 3
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.margins: AppTheme.spacing4
                                color: AppTheme.accent
                            }
                        }
                    }

                    MiddleClickScroller {
                        objectName: "stickerReactionGridMiddleClickScroller"
                        anchors.fill: parent
                        z: 1
                        view: stickerReactionGrid
                    }

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - AppTheme.spacing24
                        visible: stickerReactionGrid.count === 0
                        text: picker.activeSearchQuery.length > 0
                              ? qsTr("No stickers found")
                              : qsTr("No stickers")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textBody
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightCompact
                        lineHeightMode: Text.ProportionalHeight
                        Accessible.name: text
                    }
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
        }
        Item {
            id: footerBar
            Layout.fillWidth: true
            Layout.preferredHeight: 34
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            Layout.topMargin: AppTheme.spacing8
            Layout.bottomMargin: AppTheme.spacing8
            SmoothWheelArea {
                enabled: picker.activeTab === "emoji"
                scrollTarget: emojiGrid
            }
            SmoothWheelArea {
                enabled: picker.activeTab === "custom"
                scrollTarget: customEmojiGrid
            }
            SmoothWheelArea {
                enabled: picker.activeTab === "stickers"
                scrollTarget: stickerReactionGrid
            }

            RowLayout {
                anchors.fill: parent
                spacing: AppTheme.spacing8
                visible: picker.previewEmoji.length > 0
                         || picker.previewCustomMxc.length > 0
                Label {
                    visible: picker.previewEmoji.length > 0
                    text: picker.previewEmoji
                    color: AppTheme.stormText
                    font.family: app.emojiFontFamily || ""
                    font.pixelSize: AppTheme.textDisplay
                }
                CustomEmojiImage {
                    visible: picker.previewEmoji.length === 0
                             && picker.previewCustomMxc.length > 0
                    Layout.preferredWidth: 24
                    Layout.preferredHeight: 24
                    mxc: picker.previewCustomMxc
                    edge: 28
                    prominent: true
                    hovered: true
                    onScreen: picker.visible
                }
                Label {
                    Layout.fillWidth: true
                    text: picker.previewName
                    textFormat: Text.PlainText
                    font.family: AppTheme.uiFont
                    font.pixelSize: AppTheme.textSubtitle
                    font.weight: AppTheme.weightStrong
                    color: AppTheme.stormText
                    elide: Label.ElideRight
                }
            }

            Row {
                id: hintRow
                objectName: "emojiFooterHints"
                anchors.centerIn: parent
                spacing: AppTheme.spacing12
                visible: picker.previewEmoji.length === 0
                         && picker.previewCustomMxc.length === 0
                Accessible.role: Accessible.StaticText
                Accessible.name: picker.activeTab === "emoji"
                    ? qsTr("Enter selects · Alt+V or right-click "
                           + "opens skin tones · Esc closes")
                    : qsTr("Enter selects · Right-click toggles "
                           + "favourite · Esc closes")

                // How many leading hints fit the footer. Measured from the
                // contents, which keep their size while a hint is hidden.
                readonly property int fitting: {
                    var used = 0
                    var shown = 0
                    for (var i = 0; i < hints.count; ++i) {
                        var hint = hints.itemAt(i)
                        if (!hint)
                            break
                        if (hint.applicable) {
                            used += hint.naturalWidth + (used > 0 ? spacing : 0)
                            if (used > footerBar.width)
                                break
                        }
                        shown = i + 1
                    }
                    return shown
                }

                Repeater {
                    id: hints
                    // Highest priority first.
                    model: [
                        { keys: "", icon: "keyboard_return",
                          label: qsTr("select"), needsTarget: true, tonesOnly: false },
                        { keys: "Alt+V", icon: "",
                          label: qsTr("skin tones"), needsTarget: false, tonesOnly: true },
                        { keys: "Esc", icon: "",
                          label: qsTr("close"), needsTarget: false, tonesOnly: false },
                    ]
                    delegate: Row {
                        id: hint
                        required property var modelData
                        required property int index
                        objectName: "emojiFooterHint"
                        readonly property bool applicable:
                            (!hint.modelData.tonesOnly || picker.activeTab === "emoji")
                            && (!hint.modelData.needsTarget
                                || (picker.activeTab === "emoji" && emojiGrid.count > 0)
                                || (picker.activeTab === "custom" && customEmojiGrid.count > 0)
                                || (picker.activeTab === "stickers" && stickerReactionGrid.count > 0)
                                || picker.textReactionActive)
                        readonly property real naturalWidth:
                            keycap.implicitWidth + hint.spacing
                            + hintLabel.implicitWidth
                        visible: hint.applicable && hint.index < hintRow.fitting
                        spacing: AppTheme.spacing4
                        MenuKeycap {
                            id: keycap
                            keys: hint.modelData.keys
                            iconName: hint.modelData.icon
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Label {
                            id: hintLabel
                            textFormat: Text.PlainText
                            text: hint.modelData.label
                            color: AppTheme.stormTextMuted
                            font.family: AppTheme.uiFont
                            font.pixelSize: AppTheme.textMeta
                            font.weight: AppTheme.weightMedium
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                }
            }
        }
    }

    PopupResizeGrip {
        popup: picker
        visible: picker.gripShown
        corner: picker.gripCorner
        grabMargin: picker.gripGrab
        arcCentre: AppTheme.menuRadius + 6
        outerRadius: AppTheme.menuRadius + 2
        x: picker.gripOnRight ? parent.width - width + picker.rightPadding
                              : -picker.leftPadding
        y: picker.gripOnBottom ? parent.height - height + picker.bottomPadding
                               : -picker.topPadding
    }

    }

    Popup {
        id: tonePopup
        objectName: "emojiTonePopup"
        property var variants: []
        property Item originCell: null
        parent: picker.contentItem
        padding: 4
        readonly property int toneCell: 42
        readonly property int toneColumns: {
            var room = picker.contentItem ? picker.contentItem.width : 0
            return Math.max(1, Math.min(6, Math.floor(
                (room - 2 * padding) / toneCell)))
        }
        width: Math.min(Math.max(variants.length, 1), toneColumns) * toneCell
               + 2 * padding
        height: Math.ceil(Math.max(variants.length, 1) / toneColumns) * toneCell
                + 2 * padding
        modal: true
        dim: false
        // Without focus the popup is modal yet receives no key: Escape and
        // typing went to a dead item behind it and the picker could not be
        // closed from the keyboard. It takes focus on open and hands it back
        // on close (the search field, which every cell path shares).
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        function claimsDismiss(event) {
            return picker.reactionMode && tonePopup.opened && !app.appLock.locked
                && app.shortcuts.dialogActionForKey(event.key, event.modifiers) === "dialog.close"
        }
        function handleDismiss(event) {
            if (!tonePopup.claimsDismiss(event))
                return
            event.accepted = true
            if (!event.isAutoRepeat)
                tonePopup.close()
        }
        function moveTone(from, delta) {
            var n = tonePopup.variants.length
            var to = from + delta
            if (to < 0 || to >= n)
                return
            var b = toneRepeater.itemAt(to)
            if (b)
                b.forceActiveFocus(Qt.TabFocusReason)
        }
        onOpened: {
            var first = toneRepeater.itemAt(0)
            if (first)
                first.forceActiveFocus(Qt.TabFocusReason)
            picker.toneOpened()
        }
        onClosed: {
            if (picker.visible && !picker.compact) {
                var origin = tonePopup.originCell
                if (origin && origin.GridView.view === emojiGrid
                        && emojiGrid.currentItem === origin)
                    origin.forceActiveFocus()
                else
                    search.forceActiveFocus()
            }
            tonePopup.originCell = null
            picker.previewEmoji = ""
            picker.previewCustomMxc = ""
            picker.previewName = ""
            picker.previewCell = null
            picker.toneClosed()
        }
        background: Item {
            Rectangle {
                id: tonePanel
                anchors.fill: parent
                color: AppTheme.stormPanel
                border.color: AppTheme.stormBorderStrong
                radius: AppTheme.radiusMd
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.AllButtons
                }
            }
            MultiEffect {
                source: tonePanel
                anchors.fill: tonePanel
                z: -1
                shadowEnabled: true
                shadowColor: AppTheme.shadow
                shadowBlur: 0.6
                shadowVerticalOffset: 2
                shadowHorizontalOffset: 0
            }
        }
        Grid {
            Keys.onShortcutOverride: (event) => {
                if (tonePopup.claimsDismiss(event))
                    event.accepted = true
            }
            Keys.onPressed: (event) => tonePopup.handleDismiss(event)
            Item {
                id: toneDialogKeySink
                parent: tonePopup.background
                Keys.onPressed: (event) => tonePopup.handleDismiss(event)
            }
            columns: tonePopup.toneColumns
            Repeater {
                id: toneRepeater
                model: tonePopup.variants
                ToolButton {
                    id: toneButton
                    Keys.forwardTo: [toneDialogKeySink]
                    required property var modelData
                    required property int index
                    Keys.onLeftPressed: tonePopup.moveTone(index, -1)
                    Keys.onRightPressed: tonePopup.moveTone(index, 1)
                    Keys.onUpPressed: tonePopup.moveTone(index, -tonePopup.toneColumns)
                    Keys.onDownPressed: tonePopup.moveTone(index, tonePopup.toneColumns)
                    Keys.onReturnPressed: (event) => { if (picker.canNativeActivate(event)) toneButton.clicked() }
                    Keys.onEnterPressed: (event) => { if (picker.canNativeActivate(event)) toneButton.clicked() }
                    width: tonePopup.toneCell; height: tonePopup.toneCell
                    text: modelData.emoji
                    font.pixelSize: AppTheme.textDisplay
                    background: Rectangle {
                        radius: AppTheme.radiusControl
                        color: toneButton.hovered || toneButton.visualFocus
                               ? AppTheme.stormSelection : "transparent"
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: 2
                            radius: AppTheme.radiusControl
                            color: "transparent"
                            border.width: 2
                            border.color: AppTheme.bolt
                            visible: toneButton.visualFocus
                        }
                    }
                    Accessible.name: modelData.name
                    function showName() {
                        picker.previewEmoji = modelData.emoji
                        picker.previewName = modelData.name
                    }
                    onHoveredChanged: if (hovered) showName()
                    onVisualFocusChanged: if (visualFocus) showName()
                    onClicked: {
                        app.emojiCatalog.preferredTone = modelData.tone
                        tonePopup.close()
                        picker.choose(modelData.emoji)
                    }
                }
            }
        }
    }
}
