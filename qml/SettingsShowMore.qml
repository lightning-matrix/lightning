import QtQuick
import MatrixClient

// Shows the first few rows of a list on the page itself instead of in a
// scrolling box: bind the list to its first `shown` entries.
SettingsButton {
    id: root

    property int total: 0
    property int limit: 8
    readonly property int step: 100
    property int _extra: 0
    readonly property int shown: Math.min(total, limit + _extra)
    readonly property int _next: Math.min(step, total - shown)

    kind: "ghost"
    visible: total > limit
    text: _next <= 0 ? qsTr("Show fewer")
          : shown + _next >= total ? qsTr("Show all (%1)").arg(total)
                                   : qsTr("Show %1 more").arg(_next)
    onClicked: _extra = _next > 0 ? _extra + _next : 0
}
