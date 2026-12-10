.pragma library
.import QtQuick as Quick

function visibleOrRevealCurrent(list, requireFullRow = false, containMode = Quick.ListView.Contain) {
    list.forceLayout()
    const index = list.currentIndex
    if (index < 0 || index >= list.count || !list.visible || list.height <= 0)
        return false
    const row = list.currentItem
    if (row && row.visible && row.height > 0) {
        const top = row.mapToItem(list, 0, 0).y
        const bottom = top + row.height
        if (requireFullRow ? top >= 0 && bottom <= list.height
                           : top < list.height && bottom > 0)
            return true
    }
    list.cancelFlick()
    list.positionViewAtIndex(index, containMode)
    return false
}
