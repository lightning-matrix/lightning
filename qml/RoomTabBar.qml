import QtQuick
import QtQuick.Controls
import MatrixClient

Rectangle {
    id: root

    readonly property var tabs: app.roomTabs ? app.roomTabs.tabs : []
    property int focusedTabIndex: -1
    property int dragFrom: -1
    property int dragTarget: -1
    property bool committingDrag: false

    readonly property bool emptyTab: !!app.roomTabs
                                     && app.roomTabs.newTabPending === true

    // Opening or closing a tab rebuilds all of them, and the list then puts the
    // keyboard on the first: only the tab still in use may take it back.
    property int restoreIndex: -1
    readonly property Item activeItem: root.Window.activeFocusItem
    onActiveItemChanged: {
        if (activeItem && (!root.keyboardIsHereOrFree(activeItem)
                           || root.isInside(activeItem, tabList.footerItem))) {
            focusedTabIndex = -1
            restoreIndex = -1
        }
    }
    function isInside(item, outer) {
        for (let it = item; it && outer; it = it.parent) {
            if (it === outer)
                return true
        }
        return false
    }
    function focusTab(index) {
        root.focusedTabIndex = index
        const tab = tabList.itemAtIndex(index)
        if (tab)
            tab.forceActiveFocus(Qt.OtherFocusReason)
    }
    function keyboardIsHereOrFree(item) {
        for (let it = item; it; it = it.parent) {
            if (it === root)
                return true
        }
        for (let up = root.parent; up; up = up.parent) {
            if (up === item)
                return true
        }
        return !item
    }

    property var tabWidths: []

    function noteTabWidth(index, width) {
        var widths = tabWidths.slice()
        widths[index] = width
        tabWidths = widths
    }

    function dragTargetIndex(from, contentX) {
        var insertion = 0
        var start = 0
        for (var i = 0; i < tabs.length; ++i) {
            var w = tabWidths[i] || 0
            if (w > 0 && contentX > start + w / 2)
                insertion = i + 1
            start += w
        }
        return insertion > from ? insertion - 1 : insertion
    }
    Connections {
        target: app.roomTabs
        function onTabsChanged() {
            if (root.dragFrom >= 0 && !root.committingDrag) {
                root.dragFrom = -1
                root.dragTarget = -1
            }
        }
    }

    visible: app.settings.roomTabsEnabled
             && tabs.length + (emptyTab ? 1 : 0) > 1
             && app.currentScreen === 1
    implicitHeight: visible ? AppTheme.scaled(36) : 0
    color: AppTheme.timelineBackground

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: AppTheme.border
    }

    ListView {
        id: tabList
        objectName: "roomTabList"
        anchors.fill: parent
        orientation: ListView.Horizontal
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        interactive: root.dragFrom < 0
        // The count only, so a new message or name updates the tabs in place.
        model: root.tabs.length
        footer: root.emptyTab ? emptyTabComponent : newTabButtonComponent
        onFooterItemChanged: if (root.emptyTab) Qt.callLater(positionViewAtEnd)
        onCountChanged: {
            if (root.dragFrom >= 0) {
                root.dragFrom = -1
                root.dragTarget = -1
            }
        }

        delegate: FocusScope {
            id: tabItem
            required property int index
            readonly property var modelData: root.tabs[index] || ({})

            readonly property bool current: modelData.active === true
                                            && !root.emptyTab
            readonly property string roomTitle:
                ShownNames.roomTitle(modelData.roomId || "", modelData.name || "")
                || qsTr("Room")
            readonly property string label: modelData.threadPanel
                ? roomTitle + " · " + qsTr("Thread")
                : roomTitle
            readonly property bool unread: modelData.hasUnread === true
                || modelData.unreadCount > 0
                || modelData.highlightCount > 0
            readonly property bool dragging: tabDrag.active && root.dragFrom === index
            property real dragShift: 0
            property real dragStartSceneX: 0
            property real dragStartContentX: 0

            objectName: "roomTab_" + index
            readonly property int unreadNumber: modelData.highlightCount > 0
                ? modelData.highlightCount : (modelData.unreadCount || 0)
            // The close button and the unread mark share this place, so a new
            // message neither shortens the name nor moves the tabs.
            readonly property real trailingWidth: Math.max(closeButton.width,
                                                           AppTheme.scaled(34))
            width: Math.max(AppTheme.scaled(150),
                            Math.min(AppTheme.scaled(260),
                                     Math.ceil(labelMetrics.advanceWidth) + 2
                                     + tabAvatar.anchors.leftMargin + tabAvatar.width
                                     + labelText.anchors.leftMargin
                                     + labelText.anchors.rightMargin + trailingWidth
                                     + AppTheme.spacing4))
            // Always the current tab's weight, so switching keeps the width.
            TextMetrics {
                id: labelMetrics
                font.family: labelText.font.family
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
                text: tabItem.label
            }
            height: tabList.height
            activeFocusOnTab: true
            z: dragging ? 2 : 0
            opacity: dragging ? 0.85 : 1
            transform: Translate { x: tabItem.dragging ? tabItem.dragShift : 0 }
            Accessible.role: Accessible.PageTab
            Accessible.name: label
            Accessible.selected: current

            onActiveFocusChanged: {
                if (activeFocus)
                    root.focusedTabIndex = index
            }
            Component.onCompleted: {
                root.noteTabWidth(index, width)
                if (index === root.focusedTabIndex) {
                    root.restoreIndex = index
                    Qt.callLater(() => {
                        if (tabItem && tabItem.index === root.restoreIndex
                                && root.keyboardIsHereOrFree(root.Window.activeFocusItem)
                                && !app.appLock.locked && !app.hasOpenPopup(root))
                            tabItem.forceActiveFocus(Qt.OtherFocusReason)
                    })
                }
            }
            onWidthChanged: root.noteTabWidth(index, width)
            Component.onDestruction: {
                if (root.dragFrom === index) {
                    root.dragFrom = -1
                    root.dragTarget = -1
                }
            }

            Keys.onReturnPressed: app.roomTabs.activateTab(index)
            Keys.onEnterPressed: app.roomTabs.activateTab(index)
            Keys.onSpacePressed: app.roomTabs.activateTab(index)
            Keys.onLeftPressed: (event) => {
                if (event.modifiers & Qt.ControlModifier) {
                    if (index > 0) {
                        app.roomTabs.moveTab(index, index - 1)
                        root.focusTab(index - 1)
                    }
                } else if (index > 0) {
                    tabList.currentIndex = index - 1
                    root.focusTab(index - 1)
                    app.roomTabs.activateTab(index - 1)
                }
                event.accepted = true
            }
            Keys.onRightPressed: (event) => {
                if (event.modifiers & Qt.ControlModifier) {
                    if (index + 1 < tabList.count) {
                        app.roomTabs.moveTab(index, index + 1)
                        root.focusTab(index + 1)
                    }
                } else if (index + 1 < tabList.count) {
                    tabList.currentIndex = index + 1
                    root.focusTab(index + 1)
                    app.roomTabs.activateTab(index + 1)
                }
                event.accepted = true
            }
            Keys.onPressed: (event) => {
                if (event.key === Qt.Key_Delete) {
                    app.roomTabs.closeTab(index)
                    event.accepted = true
                }
            }

            Rectangle {
                anchors.fill: parent
                anchors.topMargin: AppTheme.spacing4
                anchors.bottomMargin: AppTheme.spacing4
                radius: AppTheme.radiusMd
                color: tabItem.current ? AppTheme.surface
                     : tabHover.hovered ? AppTheme.hover : "transparent"
                border.width: tabItem.activeFocus ? 1 : 0
                border.color: AppTheme.focusRing
            }

            HoverHandler {
                id: tabHover
                cursorShape: Qt.PointingHandCursor
            }

            TapHandler {
                enabled: root.dragFrom < 0
                acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                onTapped: (eventPoint, button) => {
                    tabItem.forceActiveFocus(Qt.MouseFocusReason)
                    if (button === Qt.MiddleButton)
                        app.roomTabs.closeTab(tabItem.index)
                    else
                        app.roomTabs.activateTab(tabItem.index)
                }
            }

            DragHandler {
                id: tabDrag
                acceptedButtons: Qt.LeftButton
                target: null
                yAxis.enabled: false
                onActiveChanged: {
                    if (active) {
                        root.dragFrom = tabItem.index
                        root.dragTarget = tabItem.index
                        tabItem.dragShift = 0
                        tabItem.dragStartSceneX = centroid.scenePosition.x
                        tabItem.dragStartContentX = tabItem.x + centroid.position.x
                        tabItem.forceActiveFocus(Qt.MouseFocusReason)
                    } else {
                        const dropped = root.dragTarget
                        if (root.dragFrom === tabItem.index
                            && root.dragTarget >= 0
                            && root.dragTarget !== root.dragFrom) {
                            root.committingDrag = true
                            app.roomTabs.moveTab(root.dragFrom, root.dragTarget)
                            root.committingDrag = false
                        }
                        root.dragFrom = -1
                        root.dragTarget = -1
                        tabItem.dragShift = 0
                        if (dropped >= 0 && tabItem.activeFocus)
                            root.focusTab(dropped)
                    }
                }
                onCentroidChanged: {
                    if (!active || root.dragFrom !== tabItem.index)
                        return
                    tabItem.dragShift = centroid.scenePosition.x
                                       - tabItem.dragStartSceneX
                    root.dragTarget = root.dragTargetIndex(
                        tabItem.index,
                        tabItem.dragStartContentX + tabItem.dragShift)
                }
            }

            Avatar {
                id: tabAvatar
                objectName: "roomTabAvatar_" + tabItem.index
                anchors.left: parent.left
                anchors.leftMargin: AppTheme.spacing8
                anchors.verticalCenter: parent.verticalCenter
                size: AppTheme.scaled(18)
                width: size
                height: size
                labelSize: 9
                circle: modelData.isDirect === true
                squareRadius: AppTheme.radiusSm
                roomGlyph: modelData.isDirect !== true
                name: tabItem.roomTitle
                colorKey: modelData.identityColorKey || ""
                mxc: modelData.avatarUrl || ""
            }

            Text {
                id: labelText
                anchors.left: tabAvatar.right
                anchors.leftMargin: AppTheme.spacing6
                anchors.right: trailing.left
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                text: tabItem.label
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: tabItem.current ? AppTheme.textPrimary
                                       : AppTheme.textSecondary
                font.pixelSize: AppTheme.textMeta
                font.weight: tabItem.current ? AppTheme.weightStrong
                                             : Font.Normal
            }

            PlainToolTip {
                text: tabItem.label
                visible: tabHover.hovered && labelText.truncated
                         && !closeButton.hovered && !tabItem.dragging
                delay: 700
            }

            Item {
                id: trailing
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                width: tabItem.trailingWidth
                height: AppTheme.scaled(18)
                Rectangle {
                    objectName: "roomTabUnread_" + tabItem.index
                    visible: tabItem.unread && !closeButton.visible
                    anchors.right: parent.right
                    anchors.rightMargin: AppTheme.spacing4
                    anchors.verticalCenter: parent.verticalCenter
                    height: tabItem.unreadNumber > 0 ? AppTheme.scaled(16) : AppTheme.scaled(8)
                    width: tabItem.unreadNumber > 0
                           ? Math.max(height, badgeNumber.inkWidth + AppTheme.scaled(8)) : height
                    radius: height / 2
                    color: modelData.highlightCount > 0
                           ? AppTheme.roomMentionBadge : AppTheme.unreadCountFill
                    BadgeNumber {
                        id: badgeNumber
                        visible: tabItem.unreadNumber > 0
                        count: tabItem.unreadNumber
                        // "@" so a mention is not told apart by colour alone.
                        text: (modelData.highlightCount > 0 ? "@" : "")
                              + (count > 99 ? "99+" : count)
                        color: modelData.highlightCount > 0
                               ? AppTheme.mentionBadgeInk : AppTheme.unreadCountInk
                        font.pixelSize: AppTheme.scaled(10)
                    }
                }
            }

            IconButton {
                id: closeButton
                objectName: "roomTabClose_" + tabItem.index
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                size: "sm"
                iconName: "close"
                iconSize: 12
                visible: tabItem.current || tabHover.hovered
                Accessible.name: qsTr("Close tab")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                onClicked: app.roomTabs.closeTab(tabItem.index)
            }

            Rectangle {
                objectName: "roomTabDropEdge_" + tabItem.index
                visible: root.dragFrom >= 0
                         && root.dragTarget === tabItem.index
                         && root.dragFrom !== tabItem.index
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                x: root.dragTarget > root.dragFrom ? tabItem.width - width : 0
                width: AppTheme.scaled(3)
                color: AppTheme.accent
                z: 3
            }
        }
    }

    // Above the list: a Flickable keeps left presses from handlers beneath it.
    Item {
        objectName: "roomTabBarBlank"
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        width: Math.max(0, root.width - tabList.contentWidth)
        TapHandler {
            acceptedButtons: Qt.LeftButton | Qt.MiddleButton
            onTapped: (eventPoint, button) => {
                if (button === Qt.MiddleButton)
                    app.roomTabs.openEmptyTab()
            }
            onDoubleTapped: (eventPoint, button) => {
                if (button === Qt.LeftButton)
                    app.roomTabs.openEmptyTab()
            }
        }
    }

    Component {
        id: newTabButtonComponent
        Item {
            width: newTabButton.width + AppTheme.spacing8
            height: tabList.height
            IconButton {
                id: newTabButton
                objectName: "roomNewTabButton"
                anchors.centerIn: parent
                size: "sm"
                iconName: "add"
                iconSize: 16
                Accessible.name: qsTr("New tab")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: app.roomTabs.openEmptyTab()
            }
        }
    }

    Component {
        id: emptyTabComponent
        Item {
            objectName: "roomEmptyTab"
            width: AppTheme.scaled(150)
            height: tabList.height
            Accessible.role: Accessible.PageTab
            Accessible.name: qsTr("New tab")
            Accessible.selected: true
            Rectangle {
                anchors.fill: parent
                anchors.topMargin: AppTheme.spacing4
                anchors.bottomMargin: AppTheme.spacing4
                radius: AppTheme.radiusMd
                color: AppTheme.surface
            }
            TapHandler {
                acceptedButtons: Qt.MiddleButton
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                onTapped: app.roomTabs.closeEmptyTab()
            }
            Text {
                anchors.left: parent.left
                anchors.leftMargin: AppTheme.spacing12
                anchors.right: emptyClose.left
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("New tab")
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: AppTheme.textPrimary
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
            }
            IconButton {
                id: emptyClose
                objectName: "roomEmptyTabClose"
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                size: "sm"
                iconName: "close"
                iconSize: 12
                Accessible.name: qsTr("Close tab")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                onClicked: app.roomTabs.closeEmptyTab()
            }
        }
    }
}
