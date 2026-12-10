
#include <QFile>
#include <QRegularExpression>
#include <QtTest/QtTest>

namespace {
QString read(const QString &relative)
{
    QFile file(QStringLiteral(QML_DIR "/") + relative);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QString::fromUtf8(file.readAll());
}
QString withoutComments(QString s)
{
    s.remove(QRegularExpression(QStringLiteral("(?m)^\\s*//.*$")));
    return s;
}
}

class ForwardDialogsContractTest : public QObject
{
    Q_OBJECT
private slots:
    void selectionDialogListsJoinedRoomsOnly()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardSelectionDialog.qml")));
        QVERIFY(!src.isEmpty());
        QVERIFY2(src.contains(QStringLiteral("required property string membership")),
                 "the delegate must receive the membership role");
        // Removed rows must be a model change: a delegate that stays in the
        // list at height 0 leaves the rows below it positioned from its old
        // height when the filter changes while the list is scrolled.
        QVERIFY2(src.contains(QStringLiteral("RoomPickerModel")),
                 "rooms are filtered by hiding delegates, not by the model");
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral("query:\\s*root\\.filter"))),
                 "the room picker model is not driven by the room filter");
        QVERIFY2(!src.contains(QRegularExpression(QStringLiteral("height:\\s*visible\\s*\\?"))),
                 "a filtered row shrinks to zero height in place");
    }
    void singleDialogFiltersThroughTheModel()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardMessageDialog.qml")));
        QVERIFY2(src.contains(QStringLiteral("RoomPickerModel")),
                 "rooms are filtered by hiding delegates, not by the model");
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral("query:\\s*root\\.searchText"))),
                 "the room picker model is not driven by the room search");
        QVERIFY2(!src.contains(QRegularExpression(QStringLiteral("height:\\s*visible\\s*\\?"))),
                 "a filtered row shrinks to zero height in place");
    }
    void selectionDialogShowsWhatSendWillUse()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardSelectionDialog.qml")));
        QVERIFY2(src.contains(QStringLiteral("objectName: \"forwardChosenCount\"")),
                 "a hidden (filtered-out) choice is invisible but still sent");
        QVERIFY(src.contains(QStringLiteral("root.targets.length")));
        QVERIFY2(src.contains(QStringLiteral("objectName: \"forwardClearSelection\""))
                     && src.contains(QStringLiteral("onClicked: root.targets = []")),
                 "a filtered-out choice cannot be dropped without clearing the filter");
    }
    void selectionDialogEmptyStateAndTabStops()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardSelectionDialog.qml")));
        QVERIFY2(src.contains(QStringLiteral("objectName: \"forwardNoMatchLabel\"")),
                 "no empty-state copy when the search matches nothing");
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral(
                     "forwardNoMatchLabel[^}]*destList\\.count > 0"))),
                 "empty-state flashes while the model is still populating");
        QVERIFY2(src.contains(QStringLiteral("activeFocusOnTab: visible")),
                 "room rows are not keyboard reachable");
    }
    void selectionDialogNeverCountsAnUnconfirmedCopyAsSent()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardSelectionDialog.qml")));
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral(
                     "-\\s*app\\.forward\\.failureCount\\s*-\\s*app\\.forward\\.unconfirmedCount"))),
                 "an unconfirmed copy is counted as sent");
        QVERIFY2(src.contains(QStringLiteral("objectName: \"forwardUnconfirmedLabel\"")),
                 "an unconfirmed copy is not reported at all");
    }
    void singleDialogScrollsFocusedRowIntoView()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardMessageDialog.qml")));
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral(
                     "onActiveFocusChanged:[^}]*positionViewAtIndex\\(\\s*index,\\s*ListView\\.Contain"))),
                 "a Send button focused below the fold is not scrolled into view");
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral(
                     "onSearchTextChanged:\\s*targetList\\.positionViewAtBeginning"))),
                 "a filtered list keeps its stale scroll offset");
        QVERIFY(src.contains(QStringLiteral("view: targetList")));
    }
    void singleDialogNamesTheSendingAccount()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardMessageDialog.qml")));
        QVERIFY2(src.contains(QStringLiteral("objectName: \"forwardIdentityRow\"")),
                 "the dialog never says which account will send");
        QVERIFY2(src.contains(QStringLiteral("app.accounts.account(app.accounts.activeUserId)")),
                 "the identity row does not read the active account's record");
        QVERIFY2(src.contains(QStringLiteral("Forwarding from your account")),
                 "the identity row has no wording");
    }
    void singleDialogRowsCarryADistinguishingAddress()
    {
        const QString src = withoutComments(read(QStringLiteral("ForwardMessageDialog.qml")));
        QVERIFY2(src.contains(QStringLiteral("required property string canonicalAlias")),
                 "the delegate cannot distinguish two rooms with one name");
        QVERIFY2(src.contains(QStringLiteral("objectName: \"forwardTargetAddress\"")),
                 "no room address line distinguishes look-alike rows");
        QVERIFY2(src.contains(QRegularExpression(QStringLiteral(
                     "Accessible\\.name:[\\s\\S]*?addressLine"))),
                 "the screen-reader name does not include the address");
    }
    void composerShowsTheAccountWhenSeveralAreSignedIn()
    {
        const QString src = withoutComments(read(QStringLiteral("MessageComposerBar.qml")));
        QVERIFY2(src.contains(QStringLiteral("objectName: \"composerAccountCue\"")),
                 "the composer has no account cue");
        QVERIFY2(src.contains(QStringLiteral("knownUserIds.length > 1")),
                 "the cue does not key on the account count");
        QVERIFY2(src.contains(QStringLiteral("Sending as")),
                 "the cue has no accessible name");
    }
    void eventSourceScrollsByMouseAndKeyboard()
    {
        const QString src = withoutComments(read(QStringLiteral("EventSourceDialog.qml")));
        QVERIFY2(src.contains(QStringLiteral("MiddleClickScroller")),
                 "the viewer ignores middle-click autoscroll");
        QVERIFY2(src.contains(QStringLiteral("activeFocusOnTab: true")),
                 "the viewer text is not in the Tab order");
        QVERIFY2(src.contains(QStringLiteral("onCursorRectangleChanged")),
                 "the viewer does not follow the caret, so keys scroll nothing");
    }
};

QTEST_APPLESS_MAIN(ForwardDialogsContractTest)
#include "ForwardDialogsContractTest.moc"
