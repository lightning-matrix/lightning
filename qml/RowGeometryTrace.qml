import QtQuick
import "RowAudit.js" as RowAudit

// LIGHTNING_SCROLL_TRACE only: logs rows painted over each other, once per change.
Timer {
    property string surface: ""
    property Item view: null
    // Returns [{ row, item }] for the rows on screen.
    property var rows: function() { return [] }
    property string lastReport: ""

    interval: 500
    repeat: true
    onTriggered: check()

    function check() {
        const report = view ? RowAudit.problems(view, rows()).join(" | ") : ""
        if (report === lastReport)
            return
        lastReport = report
        console.warn("timeline-row-geometry surface=" + surface + " width="
                     + Math.round(view ? view.width : 0) + " "
                     + (report === "" ? "clear" : report))
    }
}
