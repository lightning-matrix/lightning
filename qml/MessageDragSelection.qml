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

    property var ids: []
    readonly property bool active: ids.length > 0
    readonly property bool dragging: pointer.active && originStable !== ""

    property string originStable: ""
    property string currentStable: ""
    property Item originText: null
    // A character position in originText, so the start survives scrolling and reflow.
    property int originPos: 0
    property point lastPoint
    property var touched: []
    readonly property real edge: 40

    // touched can hold rows the view has since destroyed; calling one throws.
    function live(item) {
        return !!item && typeof item.applyDragSelection === "function"
    }

    function clear() {
        var rows = touched
        touched = []
        for (var i = 0; i < rows.length; ++i)
            if (live(rows[i]))
                rows[i].applyDragSelection("none", null, null)
        ids = []
        currentStable = ""
    }

    function begin(sp) {
        clear()
        originStable = ""
        var hit = rowAt ? rowAt(sp) : null
        var text = hit && hit.item.dragTextItemAt ? hit.item.dragTextItemAt(sp) : null
        if (!text)
            return
        originText = text
        var local = text.mapFromItem(null, sp.x, sp.y)
        originPos = text.positionAt(local.x, local.y)
        lastPoint = sp
        originStable = model.stableIdAt(hit.row)
    }

    function update(sp) {
        if (originStable === "")
            return
        var local = mapFromItem(null, sp.x, sp.y)
        var y = Math.max(1, Math.min(height - 1, local.y))
        lastPoint = mapToItem(null, local.x, y)
        autoScroll.depth = local.y < edge ? local.y - edge
                         : local.y > height - edge ? local.y - (height - edge) : 0
        refresh()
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
        var hit = rowAt(lastPoint)
        if (origin < 0) {
            clear()
            originStable = ""
            return
        }
        if (!hit)
            return
        var originItem = itemForRow(origin)
        var originRect = originText ? originText.positionToRectangle(originPos) : null
        var originScene = originRect
            ? originText.mapToItem(null, originRect.x, originRect.y + originRect.height / 2)
            : null
        if (hit.row === origin) {
            var target = null
            var targetPos = 0
            var direct = hit.item && hit.item.dragTextItemAt
                       ? hit.item.dragTextItemAt(lastPoint) : null
            if (direct) {
                target = direct
                var targetLocal = target.mapFromItem(null, lastPoint.x, lastPoint.y)
                targetPos = target.positionAt(targetLocal.x, targetLocal.y)
            } else {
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
            if (target && target !== originText && originItem
                    && typeof originItem.applyDragTextRange === "function") {
                originItem.applyDragTextRange(originText, originPos, target,
                                              targetPos)
                touched = [originItem]
                ids = [model.eventIdAt(origin)]
                currentStable = model.stableIdAt(hit.row)
            } else {
                for (var j = 0; j < touched.length; ++j)
                    if (live(touched[j]))
                        touched[j].applyDragSelection("none", null, originText)
                touched = originItem ? [originItem] : []
                ids = []
                currentStable = ""
            }
            return
        }
        var lo = Math.min(origin, hit.row)
        var hi = Math.max(origin, hit.row)
        var next = []
        for (var r = lo; r <= hi; ++r) {
            var item = r === hit.row ? hit.item : itemForRow(r)
            if (!live(item))
                continue
            item.applyDragSelection(r === lo ? "tail" : r === hi ? "head" : "all",
                                    r === origin ? originScene
                                    : r === hit.row ? lastPoint : null,
                                    null)
            next.push(item)
        }
        for (var i = 0; i < touched.length; ++i)
            if (live(touched[i]) && next.indexOf(touched[i]) < 0)
                touched[i].applyDragSelection("none", null, null)
        touched = next
        currentStable = model.stableIdAt(hit.row)
        ids = model.messageIdsInRows(lo, hi)
    }

    function finish() {
        autoScroll.depth = 0
        if (!active) {
            originStable = ""
            return
        }
        // Takes focus from the pressed TextEdit, which drops its selection on
        // focus loss; the refresh puts it back as a programmatic selection.
        if (takeFocus)
            takeFocus()
        refresh()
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
            return row && row.dragSelectedText ? row.dragSelectedText() : ""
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
            root.refresh()
        }
    }

    // Every left-button release over the view, a drag or a plain click.
    signal released(int modifiers)
    property int pressModifiers: 0

    PointHandler {
        id: pointer
        acceptedButtons: Qt.LeftButton
        onActiveChanged: {
            if (pointer.active) {
                root.pressModifiers = pointer.point.modifiers
                root.begin(pointer.point.scenePressPosition)
            } else {
                root.finish()
                root.released(root.pressModifiers)
            }
        }
        onPointChanged: if (pointer.active) root.update(pointer.point.scenePosition)
    }
}
