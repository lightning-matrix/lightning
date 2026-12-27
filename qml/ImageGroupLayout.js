.pragma library

var gap = 4
var maxGroupWidth = 540
var singleMaxWidth = 360
var minRowHeight = 90
var maxRowHeight = 320
var targetRowHeight = 160
var smallestEdge = 48
var minTileWidth = 48
var maxPerRow = 4
var defaultAspect = 4 / 3
var minAspect = 0.45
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

function normalizeItem(item, maxAspect) {
    var nw = item && item.width > 0 && isFinite(item.width) ? item.width : 0
    var nh = item && item.height > 0 && isFinite(item.height) ? item.height : 0
    var hasSize = nw > 0 && nh > 0
    var rawAspect = hasSize ? nw / nh : defaultAspect
    var aspect = Math.max(minAspect, Math.min(maxAspect, rawAspect))
    // Maximum tile height at this aspect before drawing the picture would upscale it.
    var natMaxH = hasSize ? Math.max(nh, nw / aspect) : Infinity
    return {
        nw: nw,
        nh: nh,
        hasSize: hasSize,
        rawAspect: rawAspect,
        aspect: aspect,
        extremeWide: rawAspect > maxAspect,
        natMaxH: natMaxH
    }
}

function rowHeightBounds(meta, from, to) {
    var maxNat = 0
    var minNormalNat = Infinity
    for (var i = from; i < to; ++i) {
        var capH = meta[i].natMaxH
        if (capH > maxNat)
            maxNat = capH
        if (capH >= minRowHeight && capH < minNormalNat)
            minNormalNat = capH
    }
    var maxH = maxNat < minRowHeight
        ? Math.max(smallestEdge, Math.round(maxNat))
        : Math.min(maxRowHeight, Math.floor(minNormalNat))
    var rowMaxH = maxNat < minRowHeight
        ? maxH
        : Math.min(maxRowHeight, Math.floor(maxNat))
    return { minH: Math.min(minRowHeight, maxH), maxH: maxH, rowMaxH: rowMaxH }
}

function partitionRows(meta, width) {
    var n = meta.length
    var prefix = [0]
    for (var i = 0; i < n; ++i)
        prefix.push(prefix[i] + meta[i].aspect)

    var best = []
    var prev = []
    for (var s = 0; s <= n; ++s) {
        best.push(Infinity)
        prev.push(0)
    }
    best[0] = 0
    var widthTarget = Math.min(targetRowHeight,
                               Math.max(minRowHeight, width * 0.42))

    for (var start = 0; start < n; ++start) {
        if (!isFinite(best[start]))
            continue
        var endLimit = Math.min(n, start + maxPerRow)
        for (var end = start + 1; end <= endLimit; ++end) {
            var k = end - start
            var gaps = (k - 1) * gap
            if (k > 1 && k * minTileWidth + gaps > width)
                break
            var sumR = prefix[end] - prefix[start]
            var h = (width - gaps) / sumR
            var bounds = rowHeightBounds(meta, start, end)
            var target = Math.min(bounds.maxH, Math.max(bounds.minH, widthTarget))
            var dev = Math.log(Math.max(1, h) / target)
            var cost = dev * dev
            if (h < bounds.minH) {
                var under = Math.log(bounds.minH / Math.max(1, h))
                cost += (k > 1 ? 50 : 20) * under * under + (k > 1 ? 20 : 4)
            } else if (h > bounds.maxH) {
                var over = Math.log(h / Math.max(1, bounds.maxH))
                cost += 20 * over * over + 4
            }
            var clampedH = Math.max(bounds.minH, Math.min(bounds.maxH, h))
            for (var m = start; m < end; ++m) {
                if (k > 1 && clampedH * meta[m].aspect < minTileWidth)
                    cost += 10
            }
            if (best[start] + cost < best[end]) {
                best[end] = best[start] + cost
                prev[end] = start
            }
        }
    }

    var rows = []
    for (var at = n; at > 0; at = prev[at])
        rows.push([prev[at], at])
    rows.reverse()
    return rows
}

// Justified-height uncropped rows computed from event metadata alone.
// `corners` of a tile: 1 top left, 2 top right, 4 bottom right, 8 bottom left.
function justifyRows(items, cap, rtl, limit) {
    var count = !items ? 0
        : (typeof limit === "number" && isFinite(limit) && limit >= 0
           ? Math.min(items.length, Math.floor(limit)) : items.length)
    if (count === 0)
        return { width: 0, height: 0, tiles: [] }
    var safeCap = Math.max(1, Math.floor(cap > 0 && isFinite(cap)
                                         ? cap : maxGroupWidth))
    var maxW = Math.min(count === 1 ? singleMaxWidth : maxGroupWidth, safeCap)
    var maxAspect = Math.max(minAspect, maxW / minRowHeight)
    var meta = []
    for (var i = 0; i < count; ++i)
        meta.push(normalizeItem(items[i], maxAspect))

    var rows = partitionRows(meta, maxW)

    var allMaxW = maxW
    var allMinW = 0
    for (var r = 0; r < rows.length; ++r) {
        var rFrom = rows[r][0]
        var rTo = rows[r][1]
        var rCount = rTo - rFrom
        var rGaps = (rCount - 1) * gap
        var rSum = 0
        for (var j = rFrom; j < rTo; ++j)
            rSum += meta[j].aspect
        var rBounds = rowHeightBounds(meta, rFrom, rTo)
        var rMaxW = Math.round(rBounds.maxH * rSum + rGaps)
        // A lone extreme wide picture is already clamped to minRowHeight at any width.
        var rMinW = rCount === 1 && meta[rFrom].extremeWide
            ? Math.min(maxW, smallestEdge)
            : Math.round(rBounds.minH * rSum + rGaps)
        if (rMaxW < allMaxW)
            allMaxW = rMaxW
        if (rMinW > allMinW)
            allMinW = rMinW
    }
    var minAllowedW = Math.min(maxW, smallestEdge)
    var groupW = allMaxW >= allMinW
        ? Math.max(minAllowedW, Math.min(maxW, allMaxW))
        : Math.max(minAllowedW, Math.min(maxW, allMinW))

    var tiles = []
    var y = 0
    for (var row = 0; row < rows.length; ++row) {
        var from = rows[row][0]
        var to = rows[row][1]
        var k = to - from
        var gaps = (k - 1) * gap
        var sumR = 0
        for (var p = from; p < to; ++p)
            sumR += meta[p].aspect
        var bounds = rowHeightBounds(meta, from, to)
        var rawH = (groupW - gaps) / sumR
        var rowH = Math.max(bounds.minH, Math.min(bounds.rowMaxH, Math.round(rawH)))
        var availW = Math.max(k, groupW - gaps)
        var cum = 0
        var prevRight = -gap
        for (var c = 0; c < k; ++c) {
            var idx = from + c
            cum += meta[idx].aspect
            var left = prevRight + gap
            var maxRight = groupW - (k - 1 - c) * (1 + gap)
            var idealRight = Math.round(availW * (cum / sumR)) + c * gap
            var right = c === k - 1 ? groupW
                : Math.max(left + 1, Math.min(maxRight, idealRight))
            var w = Math.max(1, right - left)
            var x = rtl ? groupW - (left + w) : left
            var isLeft = x === 0
            var isRight = x + w === groupW
            var isFirst = row === 0
            var isLast = row === rows.length - 1
            tiles.push({
                x: x,
                y: y,
                width: w,
                height: rowH,
                corners: (isFirst && isLeft ? 1 : 0)
                         | (isFirst && isRight ? 2 : 0)
                         | (isLast && isRight ? 4 : 0)
                         | (isLast && isLeft ? 8 : 0)
            })
            prevRight = left + w
        }
        y += rowH + gap
    }
    return { width: groupW, height: Math.max(0, y - gap), tiles: tiles }
}

function layout(items, expanded, cap, rtl) {
    if (!items || items.length === 0)
        return { width: 0, height: 0, tiles: [] }
    return justifyRows(items, cap, rtl, shownCount(items.length, expanded))
}

// Uncropped size inside a tile: never enlarges a picture beyond its own pixels.
function fit(item, boxWidth, boxHeight) {
    var bw = Math.max(1, Math.round(boxWidth > 0 ? boxWidth : 1))
    var bh = Math.max(1, Math.round(boxHeight > 0 ? boxHeight : 1))
    var w = item && item.width > 0 && isFinite(item.width) ? item.width : 0
    var h = item && item.height > 0 && isFinite(item.height) ? item.height : 0
    if (!(w > 0 && h > 0))
        return { width: bw, height: bh, fills: false }
    var scale = Math.min(bw / w, bh / h, 1)
    var dw = Math.max(1, Math.min(bw, Math.round(w * scale)))
    var dh = Math.max(1, Math.min(bh, Math.round(h * scale)))
    return { width: dw, height: dh,
             fills: (bw - dw) <= 6 && (bh - dh) <= 6 }
}

function decodeEdge(edge) {
    return Math.min(1280, Math.max(1, Math.round(2 * (edge > 0 ? edge : 1))))
}

function decodeWidth(item, boxWidth, boxHeight) {
    return decodeEdge(boxWidth)
}

// An Image cannot round single corners; the image provider masks them without cropping.
function shaped(source, picture, corners, radius) {
    if (corners === 0 || !picture || !picture.fills
            || source.indexOf("image://lightning-media/") !== 0)
        return source
    var shortSide = Math.min(picture.width, picture.height)
    if (!(shortSide > 0))
        return source
    var permille = Math.min(500, Math.max(0, Math.round(1000 * radius / shortSide)))
    if (permille <= 0)
        return source
    return source + "|shape:corners:" + corners + ":" + permille
}

// Kept here because a row is destroyed when it scrolls away or the timeline rebuilds.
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
