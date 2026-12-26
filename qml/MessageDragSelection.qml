import QtQuick

// A mouse drag that starts in a message's text and leaves its row selects
// across rows. The pressed TextEdit keeps its own grab and selection; this
// overlay only watches the point passively and drives the other rows.
Item {
    id: root
    property var model: null
    // function(scenePoint) -> { item, row } for the row under the point, where
    // row is a model row (older rows are lower), or null.
    property var rowAt: null
    // function(row) -> the delegate for a model row, or null.
    property var itemForRow: null
    // function(dy, starting): move the content by dy physical pixels.
    property var scrollBy: null
    // function(): moves keyboard focus to the view.
    property var takeFocus: null
    // A press on this bar scrolls and never selects.
    property Item scrollBar: null
    property string timeFormat: ""
    property var writePrimarySelection: null

    property var ids: []
    readonly property bool active: ids.length > 0
    readonly property bool dragging: pointer.active && originStable !== ""

    property string originStable: ""
    property string currentStable: ""
    property Item originText: null
    // A character position in originText, so the start survives scrolling and reflow.
    property int originPos: 0
    property bool originOnName: false
    property point lastPoint
    property var touched: []
    readonly property real edge: 40
    property bool holdArmed: false
    property bool blankDrag: false
    property bool pendingBlank: false
    property string pendingStable: ""
    property point pressPoint
    // A press on a picture or video: a drag from it starts at the whole message.
    property string mediaStable: ""
    readonly property bool programmaticOrigin: holdArmed || blankDrag
    // The view must not take a non-touch drag or a touch long-press over as a pan.
    readonly property bool holdsView:
        holdArmed || blankDrag || pendingBlank || mediaStable !== ""

    // touched can hold rows the view has since destroyed; calling one throws.
    function live(item) {
        return !!item && typeof item.applyDragSelection === "function"
    }

    function cancelHold() {
        holdTimer.stop()
        pendingStable = ""
        pendingBlank = false
        holdArmed = false
        blankDrag = false
    }

    function clear() {
        cancelHold()
        var rows = touched
        touched = []
        for (var i = 0; i < rows.length; ++i)
            if (live(rows[i]))
                rows[i].applyDragSelection("none", null, null)
        frameTimer.stop()
        refreshPending = false
        setIds([])
        currentStable = ""
    }

    // Assigning an equal list would still re-run every delegate's binding on it.
    function setIds(value) {
        var n = value.length
        if (n === ids.length) {
            var i = 0
            while (i < n && value[i] === ids[i])
                ++i
            if (i === n)
                return
        }
        ids = value
    }

    // A fast mouse sends many moves per frame and each refresh walks the rows,
    // so moves are applied at most once per frame.
    property bool refreshPending: false
    function requestRefresh() {
        if (frameTimer.running) {
            refreshPending = true
            return
        }
        frameTimer.start()
        refresh()
    }
    function flushRefresh() {
        if (!refreshPending)
            return
        refreshPending = false
        refresh()
    }

    function interactiveAt(item, sp) {
        return !!item && typeof item.dragInteractiveAt === "function"
               && item.dragInteractiveAt(sp)
    }

    // A media row's action bar is drawn over the row above it.
    function newerVisibleRow(row) {
        if (!itemForRow)
            return null
        for (var next = row + 1; ; ++next) {
            var item = itemForRow(next)
            if (!item || (item.visible && item.height > 0))
                return item || null
        }
    }

    function reachesName(row, scenePoint) {
        return !!row && typeof row.dragReachesName === "function"
            && row.dragReachesName(scenePoint)
    }

    function begin(sp) {
        clear()
        originStable = ""
        originText = null
        originPos = 0
        originOnName = false
        mediaStable = ""
        if (scrollBar && scrollBar.visible
                && scrollBar.contains(scrollBar.mapFromItem(null, sp.x, sp.y)))
            return
        var hit = rowAt ? rowAt(sp) : null
        if (!hit)
            return
        if (interactiveAt(hit.item, sp)
                || interactiveAt(newerVisibleRow(hit.row), sp))
            return
        var device = pointer.point.device
        var touch = !!device && device.type === PointerDevice.TouchScreen
        var text = hit.item && hit.item.dragTextItemAt
                 ? hit.item.dragTextItemAt(sp) : null
        if (text) {
            var local = text.mapFromItem(null, sp.x, sp.y)
            if (typeof text.linkAt === "function"
                    && text.linkAt(local.x, local.y) !== "")
                return
            if (!touch) {
                originText = text
                originPos = text.positionAt(local.x, local.y)
                lastPoint = sp
                originStable = model.stableIdAt(hit.row)
                return
            }
        }
        if (pressModifiers !== Qt.NoModifier)
            return
        if (!touch && hit.item && hit.item.dragMediaAt
                && hit.item.dragMediaAt(sp)) {
            mediaStable = model.stableIdAt(hit.row)
            pressPoint = sp
            return
        }
        if (!hit.item || !hit.item.nearestDragText)
            return
        var localPress = hit.item.mapFromItem(null, sp.x, sp.y)
        if (touch && (localPress.y < 0 || localPress.y >= hit.item.height))
            return
        pendingStable = model.stableIdAt(hit.row)
        pressPoint = sp
        if (touch)
            holdTimer.restart()
        else
            pendingBlank = true
    }

    function armHold() {
        var stable = pendingStable
        pendingStable = ""
        if (!pointer.active || !visible || !enabled || !stable)
            return
        var hit = rowAt(pressPoint)
        if (!hit || model.stableIdAt(hit.row) !== stable)
            return
        var nearest = hit.item.nearestDragText(pressPoint)
        if (!nearest)
            return
        originText = nearest.item
        originPos = nearest.pos
        originOnName = reachesName(hit.item, pressPoint)
        originStable = stable
        lastPoint = pressPoint
        holdArmed = true
        originText.select(originPos, originPos)
    }

    function armBlankDrag(sp) {
        var stable = pendingStable
        pendingStable = ""
        pendingBlank = false
        if (!visible || !enabled || !stable)
            return
        var towardDown = sp.y >= pressPoint.y
        var hit = rowAt ? rowAt(pressPoint, towardDown) : null
        if (!hit)
            return
        stable = model.stableIdAt(hit.row)
        if (!stable)
            return
        var nearest = hit.item && hit.item.nearestDragText
                    ? hit.item.nearestDragText(pressPoint) : null
        if (nearest) {
            originText = nearest.item
            originPos = nearest.pos
            originOnName = reachesName(hit.item, pressPoint)
        } else {
            originText = null
            originPos = 0
        }
        originStable = stable
        lastPoint = sp
        blankDrag = true
    }

    function pastDragDistance(sp) {
        var dx = sp.x - pressPoint.x
        var dy = sp.y - pressPoint.y
        var threshold = Qt.styleHints.startDragDistance
        return dx * dx + dy * dy >= threshold * threshold
    }

    function pointerMoved(sp) {
        if (mediaStable !== "" && originStable === "" && pastDragDistance(sp)) {
            cancelHold()
            originStable = mediaStable
            lastPoint = sp
        } else if (pendingBlank && originStable === "" && pastDragDistance(sp)) {
            armBlankDrag(sp)
        } else if (holdTimer.running) {
            if (pastDragDistance(sp))
                cancelHold()
            return
        }
        dragTo(sp)
    }

    // Not named update(): Item has one, and a caller could reach that instead.
    function dragTo(sp) {
        if (originStable === "")
            return
        var local = mapFromItem(null, sp.x, sp.y)
        var y = Math.max(1, Math.min(height - 1, local.y))
        lastPoint = mapToItem(null, local.x, y)
        autoScroll.depth = local.y < edge ? local.y - edge
                         : local.y > height - edge ? local.y - (height - edge) : 0
        requestRefresh()
    }

    // Over a block's header or scrollbar no text item contains the point; the
    // drag still ends in a text item on the side it is heading into.
    function nearestDragTextTarget(row, point, fromPoint) {
        if (!row || typeof row.dragTextItems !== "function")
            return null
        var items = row.dragTextItems()
        if (items.length < 2)
            return null
        function top(item) {
            return item.mapToItem(null, 0, 0).y
        }
        function bottom(item) {
            return item.mapToItem(null, 0, item.height).y
        }
        if (point.y < top(items[0]))
            return { item: items[0], pos: 0 }
        var last = items[items.length - 1]
        if (point.y > bottom(last))
            return { item: last, pos: last.length }
        for (var i = 0; i < items.length; ++i) {
            var lower = bottom(items[i])
            if (point.y <= lower) {
                var local = items[i].mapFromItem(null, point.x, point.y)
                return { item: items[i],
                         pos: items[i].positionAt(local.x, local.y) }
            }
            if (i + 1 < items.length && point.y < top(items[i + 1])) {
                var down = !fromPoint || point.y > fromPoint.y
                return down ? { item: items[i + 1], pos: items[i + 1].length }
                            : { item: items[i], pos: 0 }
            }
        }
        return null
    }

    function refresh() {
        var origin = model.rowForStableId(originStable)
        if (origin < 0) {
            clear()
            originStable = ""
            return
        }
        var originItem = itemForRow(origin)
        var originRect = originText ? originText.positionToRectangle(originPos) : null
        var originScene = originRect
            ? originText.mapToItem(null, originRect.x, originRect.y + originRect.height / 2)
            : null
        var hit = rowAt(lastPoint)
        if (!hit)
            return
        if (hit.row === origin) {
            var target = null
            var targetPos = 0
            var direct = hit.item && hit.item.dragTextItemAt
                       ? hit.item.dragTextItemAt(lastPoint) : null
            if (direct) {
                target = direct
                var targetLocal = target.mapFromItem(null, lastPoint.x, lastPoint.y)
                targetPos = target.positionAt(targetLocal.x, targetLocal.y)
            } else if (programmaticOrigin && hit.item && hit.item.nearestDragText) {
                var near = hit.item.nearestDragText(lastPoint)
                if (near) {
                    target = near.item
                    targetPos = near.pos
                }
            }
            if (!target) {
                var snapped = nearestDragTextTarget(hit.item, lastPoint,
                                                    originScene)
                if (snapped) {
                    target = snapped.item
                    targetPos = snapped.pos
                }
            }
            for (var k = 0; k < touched.length; ++k)
                if (live(touched[k]) && touched[k] !== originItem)
                    touched[k].applyDragSelection("none", null, null)
            if (target && originText && originItem
                    && (target !== originText || programmaticOrigin)
                    && typeof originItem.applyDragTextRange === "function") {
                var withName = originOnName
                    || reachesName(originItem, lastPoint)
                originItem.applyDragTextRange(originText, originPos, target,
                                              targetPos, withName)
                touched = [originItem]
                setIds(target === originText && targetPos === originPos
                       ? [] : [model.eventIdAt(origin)])
                currentStable = model.stableIdAt(hit.row)
            } else {
                for (var j = 0; j < touched.length; ++j)
                    if (live(touched[j]))
                        touched[j].applyDragSelection("none", null, originText)
                touched = originItem ? [originItem] : []
                setIds([])
                currentStable = ""
            }
            return
        }
        var lo = Math.min(origin, hit.row)
        var hi = Math.max(origin, hit.row)
        var next = []
        var kept = new Set()
        for (var r = lo; r <= hi; ++r) {
            var item = r === hit.row ? hit.item : itemForRow(r)
            if (!live(item))
                continue
            var mode = r === lo ? "tail" : r === hi ? "head" : "all"
            if (mode !== "all" || item.dragMode !== "all")
                item.applyDragSelection(mode,
                                        r === origin ? originScene
                                        : r === hit.row ? lastPoint : null,
                                        null)
            next.push(item)
            kept.add(item)
        }
        for (var i = 0; i < touched.length; ++i)
            if (live(touched[i]) && !kept.has(touched[i]))
                touched[i].applyDragSelection("none", null, null)
        touched = next
        currentStable = model.stableIdAt(hit.row)
        setIds(model.messageIdsInRows(lo, hi))
    }

    function finish() {
        autoScroll.depth = 0
        flushRefresh()
        if (!active) {
            // A drag from a picture or blank space that reached nothing
            // copyable leaves no highlight behind, since Escape only clears
            // an active selection.
            if (originStable !== ""
                    && (originStable === mediaStable || programmaticOrigin))
                clear()
            originStable = ""
            return
        }
        // Takes focus from the pressed TextEdit, which drops its selection on
        // focus loss; the refresh puts it back as a programmatic selection.
        if (takeFocus)
            takeFocus()
        refresh()
        publishPrimarySelection()
    }

    function publishPrimarySelection() {
        if (!active)
            return
        var sink = writePrimarySelection
        if (!sink && typeof app !== "undefined" && app
                && typeof app.setPrimarySelection === "function")
            sink = app.setPrimarySelection
        if (!sink)
            return
        var format = timeFormat !== ""
                   ? timeFormat
                   : (typeof app !== "undefined" && app && app.settings
                      ? app.settings.clockTimeFormat : "")
        var selected = text(format)
        if (selected !== "")
            sink(selected)
    }

    // The ends copy only their selected part; an end row scrolled out of the
    // view copies whole.
    function text(timeFormat) {
        if (!active)
            return ""
        var a = model.rowForStableId(originStable)
        var b = model.rowForStableId(currentStable)
        var list = ids.slice()
        var tail = ""
        var head = ""
        if (a >= 0 && a === b) {
            var row = itemForRow(a)
            if (!row || !row.dragSelectedText)
                return ""
            var part = row.dragSelectedText()
            return part !== "" && row.nameDragSelected
                ? model.plainTextForMessages([model.eventIdAt(a)], timeFormat, part, part)
                : part
        }
        if (a >= 0 && b >= 0) {
            var oldest = itemForRow(Math.min(a, b))
            var newest = itemForRow(Math.max(a, b))
            if (model.eventIdAt(Math.min(a, b)) === list[0] && oldest) {
                tail = oldest.dragSelectedText()
                if (tail === "")
                    list.shift()
            }
            if (list.length > 0 && newest
                    && model.eventIdAt(Math.max(a, b)) === list[list.length - 1]) {
                head = newest.dragSelectedText()
                if (head === "")
                    list.pop()
            }
        }
        return model.plainTextForMessages(list, timeFormat, tail, head)
    }

    function copy(timeFormat) {
        clipboardHelper.text = text(timeFormat)
        clipboardHelper.selectAll()
        clipboardHelper.copy()
        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function") app.noteClipboardCopy()
        clipboardHelper.text = ""
    }
    TextEdit {
        id: clipboardHelper
        visible: false
    }

    Connections {
        target: root.model
        function onModelReset() {
            root.clear()
            root.originStable = ""
        }
    }

    Timer {
        id: holdTimer
        interval: 350
        repeat: false
        onTriggered: root.armHold()
    }

    Timer {
        id: frameTimer
        interval: 16
        onTriggered: {
            if (!root.refreshPending)
                return
            root.refreshPending = false
            start()
            root.refresh()
        }
    }

    Timer {
        id: autoScroll
        property real depth: 0
        property bool started: false
        interval: 16
        repeat: true
        running: root.dragging && depth !== 0
        onRunningChanged: started = false
        onTriggered: {
            if (!root.scrollBy)
                return
            root.scrollBy(Math.max(-1, Math.min(1, depth / root.edge)) * 24, !started)
            started = true
            root.refreshPending = false
            root.refresh()
        }
    }

    // Every left-button release over the view, a drag or a plain click.
    signal released(int modifiers)
    property int pressModifiers: 0

    PointHandler {
        id: pointer
        objectName: "holdSelectCursor"
        cursorShape: root.programmaticOrigin ? Qt.IBeamCursor : undefined
        acceptedButtons: Qt.LeftButton
        onActiveChanged: {
            if (pointer.active) {
                root.pressModifiers = pointer.point.modifiers
                root.begin(pointer.point.scenePressPosition)
            } else {
                root.finish()
                root.cancelHold()
                root.mediaStable = ""
                root.released(root.pressModifiers)
            }
        }
        onPointChanged: if (pointer.active) root.pointerMoved(pointer.point.scenePosition)
    }
}
