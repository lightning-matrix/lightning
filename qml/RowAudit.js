.pragma library

// For the opt-in geometry trace: says which rows are painted over each other
// and which part of a row is painted outside it. Names no message content.

// Parts that reach outside their row on purpose.
var reaches = ["messageActionBarLoader", "messageActionBarReach"]

function nameOf(item) {
    return item.objectName || String(item).replace(/(_QML.*|\(0x.*)$/, "")
}

// Rows with a painted height, from top to bottom in the view's coordinates.
function placed(view, rows) {
    var out = []
    for (var i = 0; i < rows.length; ++i) {
        var item = rows[i].item
        if (!item || !item.visible || !(item.height > 0))
            continue
        var box = view.mapFromItem(item, 0, 0, item.width, item.height)
        out.push({ row: rows[i].row, item: item, top: box.y, bottom: box.y + box.height })
    }
    out.sort(function(a, b) { return a.top - b.top })
    return out
}

function escaped(row, item, path, found) {
    if (!item.visible || item.opacity <= 0 || reaches.indexOf(item.objectName) >= 0)
        return
    var here = path + "/" + nameOf(item)
    if (item.width > 0 && item.height > 0) {
        var box = row.mapFromItem(item, 0, 0, item.width, item.height)
        var out = Math.max(-box.y, box.y + box.height - row.height)
        // The innermost of equal ones is the part to look at.
        if (out > 1 && out >= found.by) {
            found.by = out
            found.path = here
        }
    }
    if (item.clip)
        return
    for (var i = 0; i < item.children.length; ++i)
        escaped(row, item.children[i], here, found)
}

function problems(view, rows) {
    var out = []
    var list = placed(view, rows)
    var furthest = null
    for (var i = 0; i < list.length; ++i) {
        var at = list[i]
        var overlaps = furthest && at.top < furthest.bottom - 1
        var found = { by: 0, path: "" }
        var content = at.item.geometryContent ? at.item.geometryContent() : null
        if (content)
            escaped(at.item, content, "", found)
        var shape = (overlaps || found.by > 0) && at.item.geometryShape
            ? " " + at.item.geometryShape() : ""
        if (overlaps)
            out.push("overlap rows=" + furthest.row + "," + at.row + " by="
                     + Math.round(furthest.bottom - at.top) + shape)
        if (found.by > 0)
            out.push("outside row=" + at.row + " by=" + Math.round(found.by)
                     + " part=" + found.path + shape)
        if (!furthest || at.bottom > furthest.bottom)
            furthest = at
    }
    return out
}
