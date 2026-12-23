import QtQuick
import MatrixClient

// Selecting messages draws a picture group as separate messages and leaving
// folds it again: several rows change height, some only in the next polish.
// This keeps one message's top edge where it is until they have settled: the
// message the selection started from or, later, the one nearest the reader.
Item {
    id: hold
    visible: false

    property var timelineModel: null
    // False while the view is still landing somewhere by itself.
    property bool ready: true
    // The event whose menu starts the selection; set only around that call.
    property string origin: ""
    property string startedFrom: ""
    property string messageId: ""
    property real keptTop: 0
    readonly property bool active: messageId !== ""
    signal started()
    signal released()

    // A list the functions below work on. A view that is laid out differently
    // sets its own three instead.
    property ListView listView: null
    property real viewHeight: listView ? listView.height : 0
    property var nearest: hold.nearestInList
    property var topOf: hold.topInList
    property var place: hold.placeInList

    function start() {
        if (active) {
            settle.restart()
            return
        }
        if (!ready || !timelineModel)
            return
        var id = origin
        if (id === "" && startedFrom !== "") {
            var from = topOf(startedFrom)
            if (from >= 0 && from < viewHeight)
                id = startedFrom
        }
        if (id === "")
            id = nearest()
        startedFrom = origin
        var at = id !== "" ? topOf(id) : NaN
        if (isNaN(at))
            return
        started()
        keptTop = at
        messageId = id
        settle.restart()
    }
    function apply() {
        if (active)
            place(messageId, keptTop)
    }
    // The reader scrolled: the view is theirs again.
    function cancel() {
        settle.stop()
        messageId = ""
    }
    function reset() {
        cancel()
        startedFrom = ""
    }

    Timer {
        id: settle
        interval: 300
        onTriggered: {
            hold.apply()
            hold.messageId = ""
            hold.released()
        }
    }
    Connections {
        target: app.forward
        function onSelectingAboutToChange() {
            if (app.bulkRedaction.selecting !== true || !hold.timelineModel
                    || app.bulkRedaction.timelineId !== hold.timelineModel.roomId)
                hold.start()
        }
    }
    Connections {
        target: app.bulkRedaction
        function onSelectingAboutToChange() {
            if (app.forward.selecting !== true)
                hold.start()
        }
    }

    // The row that draws a message: a picture in a group has none of its own.
    function rowOf(eventId, itemAt) {
        var row = timelineModel.rowForStableId(eventId)
        var item = row >= 0 ? itemAt(row) : null
        return item && item.imageGridFollower === true
               ? timelineModel.imageGridLeaderRow(row) : row
    }
    function usable(item) {
        return !!item && item.visible && item.height > 0
               && !item.isStateActivity && !item.isVirtualRow
    }

    function nearestInList() {
        var row = -1
        for (var y = 1; row < 0 && y < listView.height; y += 20)
            row = listView.indexAt(listView.width / 2, listView.contentY + y)
        var fallback = ""
        for (; row >= 0 && row < listView.count; ++row) {
            var item = listView.itemAtIndex(row)
            if (!item || item.y >= listView.contentY + listView.height)
                break
            var id = usable(item) ? timelineModel.eventIdAt(row) : ""
            if (id === "")
                continue
            if (item.y >= listView.contentY)
                return id
            if (fallback === "")
                fallback = id
        }
        return fallback
    }
    function itemInList(row) { return listView.itemAtIndex(row) }
    function topInList(eventId) {
        var item = listView.itemAtIndex(rowOf(eventId, itemInList))
        if (!usable(item))
            return NaN
        var at = item.y - listView.contentY + item.pictureTopOf(eventId)
        return item.imageGridLeader ? Math.max(listView.topMargin, at) : at
    }
    function placeInList(eventId, at) {
        // Moving contentY lays the list out again from another first row,
        // which can shift the message once more.
        for (var pass = 0; pass < 3; ++pass) {
            listView.forceLayout()
            var row = rowOf(eventId, itemInList)
            if (row < 0)
                return
            var item = listView.itemAtIndex(row)
            if (!item) {
                listView.positionViewAtIndex(row, ListView.Beginning)
                row = rowOf(eventId, itemInList)
                item = listView.itemAtIndex(row)
            }
            if (!usable(item))
                return
            var lowest = listView.originY - listView.topMargin
            var highest = Math.max(lowest, listView.originY + listView.contentHeight
                                           + listView.bottomMargin - listView.height)
            var target = Math.max(lowest, Math.min(highest,
                item.y + item.pictureTopOf(eventId)
                - (item.imageGridLeader ? Math.max(listView.topMargin, at) : at)))
            if (Math.abs(target - listView.contentY) < 0.5)
                return
            listView.contentY = target
        }
    }
    Connections {
        target: hold.listView
        enabled: hold.active
        function onContentHeightChanged() { again.start() }
        function onMovementStarted() { hold.cancel() }
    }
    Timer {
        id: again
        interval: 0
        onTriggered: hold.apply()
    }
}
