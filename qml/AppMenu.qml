import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Effects
import MatrixClient

Menu {
    id: root

    property int menuWidth: AppTheme.menuWidthDefault
    property string submenuIconName: ""
    property string contextLabel: ""
    property bool contextBolt: true
    property var dialogShortcuts: null
    property var ownsLocalShortcut: null
    // Submenus only: whether the parent menu shows this submenu's row.
    property bool offered: true
    property bool flyout: false

    readonly property int _headerHeight:
        contextLabel.length > 0 ? AppTheme.menuContextHeaderHeight : 0

    property int menuWidthMax: 320

    readonly property int _fitPadding: leftPadding + rightPadding
    property int fittedWidth: menuWidth
    function skipHiddenHighlight() {
        if (root.opened && root.currentIndex >= 0
                && !root.selectableItem(root.currentIndex)) {
            root.currentIndex = -1
            root.moveHighlight(1)
        }
    }
    function refitWidth() {
        var widest = 0
        for (var i = 0; i < root.count; ++i) {
            var row = root.itemAt(i)
            if (row && typeof row.highlighted === "boolean"
                    && row.implicitWidth > widest)
                widest = row.implicitWidth
        }
        if (widest > 0)
            root.fittedWidth =
                Math.max(root.menuWidth,
                         Math.min(root.menuWidthMax,
                                  Math.ceil(widest) + root._fitPadding))
    }
    Connections {
        target: root
        function onOpened() {
            root.refitWidth()
            if (root.dialogShortcuts && root.currentIndex < 0)
                root.contentItem.forceActiveFocus(Qt.PopupFocusReason)
            // Right arrow highlights row 0 even when that row is hidden.
            if (root.flyout)
                Qt.callLater(root.skipHiddenHighlight)
        }
        function onCountChanged() { root.refitWidth() }
    }

    function dialogAction(event) {
        if (!root.opened || !root.dialogShortcuts || !root.contentItem.activeFocus
                || (root.ownsLocalShortcut && root.ownsLocalShortcut(event)))
            return ""
        const action = root.dialogShortcuts.dialogActionForKey(event.key, event.modifiers)
        return action === "dialog.previousItem" || action === "dialog.nextItem"
            || action === "dialog.activate" || action === "dialog.close" ? action : ""
    }

    function selectableItem(index) {
        const item = root.itemAt(index)
        return item && item.visible && item.enabled && typeof item.triggered === "function"
            ? item : null
    }

    function moveHighlight(delta) {
        const start = root.currentIndex >= 0 ? root.currentIndex + delta
                    : delta > 0 ? 0 : root.count - 1
        for (let i = start; i >= 0 && i < root.count; i += delta) {
            const item = root.selectableItem(i)
            if (item) {
                root.currentIndex = i
                item.forceActiveFocus(Qt.ShortcutFocusReason)
                return
            }
        }
    }

    function activateItem(item) {
        if (typeof item.click === "function") {
            item.click()
        } else {
            if (item.checkable)
                item.toggle()
            item.clicked()
        }
    }

    Connections {
        target: root.dialogShortcuts && root.contentItem ? root.contentItem.Keys : null
        function onShortcutOverride(event) {
            if (root.dialogAction(event) !== "")
                event.accepted = true
        }
        function onPressed(event) {
            // Qt dismisses the menu on the Alt press before an Alt chord arrives.
            if (event.key === Qt.Key_Alt && root.opened && root.contentItem.activeFocus) {
                event.accepted = true
                return
            }
            const action = root.dialogAction(event)
            if (action === "")
                return
            event.accepted = true
            if (action === "dialog.close") {
                if (!event.isAutoRepeat)
                    root.close()
            } else if (action === "dialog.activate") {
                const item = root.selectableItem(root.currentIndex)
                if (item && !event.isAutoRepeat)
                    root.activateItem(item)
            } else {
                root.moveHighlight(action === "dialog.nextItem" ? 1 : -1)
            }
        }
    }

    // Qt blocks shortcuts outside the topmost CloseOnEscape popup, which would
    // kill the parent menu's accelerators while a flyout is open. A flyout
    // therefore handles Escape itself.
    Component.onCompleted: {
        if (root.flyout)
            root.closePolicy = root.closePolicy & ~Popup.CloseOnEscape
    }
    Connections {
        target: root.flyout && root.contentItem ? root.contentItem.Keys : null
        function onEscapePressed(event) {
            event.accepted = true
            root.close()
        }
    }

    width: fittedWidth
    padding: AppTheme.menuPadding
    topPadding: AppTheme.menuPadding + _headerHeight
    overlap: 0
    cascade: true
    // A Popup does not take active focus on its own, so a menu opened by
    // mouse left the keys with whatever was behind it (Return then pressed a
    // background button). With focus the menu drives Up/Down/Return itself;
    // no row is pre-highlighted, as in native menus.
    focus: true

    delegate: AppMenuItem {
        iconName: subMenu && subMenu.submenuIconName !== undefined
                  ? subMenu.submenuIconName : ""
        offered: !subMenu || subMenu.offered !== false
        enabled: offered
    }

    background: Item {
        implicitWidth: root.menuWidth

        MultiEffect {
            source: menuPanel
            anchors.fill: menuPanel
            z: -1
            shadowEnabled: !AppTheme.reducedMotion
            shadowColor: AppTheme.shadowStrong
            shadowBlur: 0.8
            shadowVerticalOffset: AppTheme.elevationPopoverY
            shadowHorizontalOffset: 0
        }

        Rectangle {
            id: menuPanel
            anchors.fill: parent
            color: AppTheme.popoverSurface
            border.color: AppTheme.menuBorder
            border.width: 1
            radius: AppTheme.menuRadius

            // Always shown while rows are out of sight: the stock indicator fades
            // away and leaves a cut-off menu looking complete.
            Rectangle {
                objectName: "appMenuOverflowMark"
                readonly property Item list: root.contentItem
                readonly property real range: list && list.contentHeight > 0
                                              ? list.contentHeight : 1
                visible: !!list && list.contentHeight > list.height + 1
                x: parent.width - width - 3
                y: list ? list.y + Math.max(0, list.contentY - list.originY)
                                   / range * list.height : 0
                width: 3
                height: list ? Math.max(24, list.height / range * list.height) : 0
                radius: 1.5
                color: AppTheme.stormTextMuted
            }

            Item {
                visible: root.contextLabel.length > 0
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.topMargin: AppTheme.spacing8
                anchors.leftMargin: AppTheme.spacing8 + 2
                anchors.rightMargin: AppTheme.spacing8 + 2
                height: AppTheme.menuContextHeaderHeight - AppTheme.spacing8
                Accessible.ignored: true
                Icon {
                    id: contextBoltIcon
                    visible: root.contextBolt
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    name: "bolt"
                    size: 13
                    color: AppTheme.menuHighlightIcon
                }
                Text {
                    anchors.left: root.contextBolt ? contextBoltIcon.right
                                                   : parent.left
                    anchors.leftMargin: root.contextBolt ? AppTheme.spacing6 : 0
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.contextLabel
                    elide: Text.ElideMiddle
                    font.family: AppTheme.menuSectionFont
                    font.pixelSize: AppTheme.menuSectionSize
                    font.weight: AppTheme.menuSectionWeight
                    font.letterSpacing: AppTheme.menuSectionTracking
                    color: AppTheme.stormTextMuted
                }
            }
        }
    }
}
