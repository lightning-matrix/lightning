.pragma library

// Where the pictures of one group go, shared by consecutive image messages and
// by galleries. Everything is known from the metadata, so a row's height never
// waits for a picture.

var gap = 4
var tileEdge = 178
var singleEdge = 360
var smallestEdge = 48
var smallGroupEdge = 112
var collapsedCount = 4

function shownCount(count, expanded) {
    return expanded ? count : Math.min(count, collapsedCount)
}

function range(from, to) {
    var out = []
    for (var i = from; i < to; ++i)
        out.push(i)
    return out
}

function rowLengths(count, perRow) {
    var rows = []
    for (var left = count; left > 0;) {
        // Four left over make two pairs, not three and a stray one.
        var take = perRow === 3 && left === 4 ? 2 : Math.min(perRow, left)
        rows.push(take)
        left -= take
    }
    return rows
}

function biggestEdge(items) {
    var edge = 0
    for (var i = 0; i < items.length; ++i) {
        var w = items[i].width || 0
        var h = items[i].height || 0
        if (!(w > 0 && h > 0))
            return Infinity
        edge = Math.max(edge, w, h)
    }
    return edge
}

// `corners` of a tile: 1 top left, 2 top right, 4 bottom right, 8 bottom left,
// set where the tile is a corner of the whole group.
function layout(items, expanded, cap, rtl) {
    var count = shownCount(items.length, expanded)
    var perRow = count === 3 || count > 4 ? 3 : Math.min(count, 2)
    if (perRow === 3 && cap < 3 * 64 + 2 * gap)
        perRow = 2
    if (count === 0)
        return { width: 0, height: 0, tiles: [] }
    var edge = Math.min(count === 1 ? singleEdge : tileEdge,
                        Math.max(smallGroupEdge, biggestEdge(items)),
                        (cap - gap * (perRow - 1)) / perRow)
    edge = Math.max(smallestEdge, Math.floor(edge))
    var width = perRow * edge + (perRow - 1) * gap
    var rows = rowLengths(count, perRow)
    var tiles = []
    for (var row = 0; row < rows.length; ++row) {
        for (var i = 0; i < rows[row]; ++i) {
            var from = Math.round(i * (width + gap) / rows[row])
            var to = Math.round((i + 1) * (width + gap) / rows[row]) - gap
            var x = rtl ? width - to : from
            var left = x === 0
            var right = x + to - from === width
            var first = row === 0
            var last = row === rows.length - 1
            tiles.push({
                x: x, y: row * (edge + gap), width: to - from, height: edge,
                corners: (first && left ? 1 : 0) | (first && right ? 2 : 0)
                         | (last && right ? 4 : 0) | (last && left ? 8 : 0)
            })
        }
    }
    return { width: width, height: rows.length * (edge + gap) - gap, tiles: tiles }
}

// The size a picture is drawn at inside a tile. It fills the tile, cropped,
// unless that would blow a small picture up or leave under a quarter of a long
// one: a small one keeps its own size and a long one shows a third of itself.
function fit(item, boxWidth, boxHeight) {
    var w = item.width || 0
    var h = item.height || 0
    var full = { width: boxWidth, height: boxHeight, fills: true }
    if (!(w > 0 && h > 0) || !(boxWidth > 0 && boxHeight > 0))
        return full
    var cover = Math.max(boxWidth / w, boxHeight / h)
    var whole = Math.min(boxWidth / w, boxHeight / h)
    if (cover <= 1.25 && cover <= 4 * whole)
        return full
    var scale = Math.min(cover, 3 * whole, 1)
    return { width: Math.max(1, Math.round(Math.min(boxWidth, w * scale))),
             height: Math.max(1, Math.round(Math.min(boxHeight, h * scale))),
             fills: false }
}

// The width to decode at: twice the drawn size, for the whole picture and not
// only the part the crop leaves.
function decodeWidth(item, boxWidth, boxHeight) {
    var ratio = item.width > 0 && item.height > 0 ? item.width / item.height : 1
    return Math.min(1280, Math.max(1, Math.round(
        2 * Math.max(boxWidth, boxHeight * ratio))))
}

// An Image cannot round single corners; the image provider cuts them.
function shaped(source, picture, corners, radius) {
    if (corners === 0 || !picture.fills
            || source.indexOf("image://lightning-media/") !== 0)
        return source
    return source + "|shape:tile:"
        + Math.max(1, Math.round(1000 * picture.width / picture.height)) + ":" + corners
        + ":" + Math.round(1000 * radius / Math.min(picture.width, picture.height))
}

// Which groups are open, by the event ids of all their pictures: a group's
// first picture changes when older ones load. Kept here because a row is
// destroyed when it scrolls away or the timeline is rebuilt.
var openIds = ({})

function isOpen(ids) {
    return ids.some(function(id) { return openIds[id] === true })
}

function setOpen(ids, open) {
    ids.forEach(function(id) {
        if (open)
            openIds[id] = true
        else
            delete openIds[id]
    })
}
