import QtQuick
import QtQuick.Controls
import MatrixClient

AppButton {
    id: root
    objectName: "memberIdentityWarningChip"

    property string roomId: ""
    property string userId: ""
    signal reviewRequested(string userId)

    readonly property int warningsRevision: app.identityChanges.warningsRevision
    readonly property string warningKind:
        warningsRevision >= 0 && roomId.length > 0
        ? app.identityChanges.warningKind(roomId, userId) : ""

    visible: warningKind.length > 0
    size: "sm"
    storm: true
    kind: "secondary"
    text: warningKind === "pin_violation" ? qsTr("Identity changed")
                                          : qsTr("Verification warning")
    Accessible.role: Accessible.Button
    Accessible.name: text
    onClicked: reviewRequested(userId)
}
