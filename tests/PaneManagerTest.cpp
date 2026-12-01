#include "support/LabsAppHarness.h"

#include "app/AppController.h"
#include "app/AutoMarkReadController.h"
#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/SettingsManager.h"
#include "app/WorkspaceController.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "models/ReadReceiptCoordinator.h"
#include "models/TimelineModel.h"
#include "notifications/NotificationContextBuilder.h"

#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace labstest;

namespace {
const QString kRoomA = QStringLiteral("!general:mock.local");
const QString kRoomB = QStringLiteral("!devs:mock.local");
const QString kRoomC = QStringLiteral("!dm-bob:mock.local");
const QString kRoomD = QStringLiteral("!space-team:mock.local");

QString firstThreadRoot(MockMatrixClient *mock, const QString &roomId)
{
    for (const TimelineEvent &event : mock->timeline(roomId)) {
        if (!event.threadRootId.isEmpty())
            return event.threadRootId;
    }
    return {};
}

QStringList paneBodies(ConversationPane *pane)
{
    QStringList out;
    TimelineModel *model = pane->timeline();
    for (int row = 0; row < model->rowCount(); ++row)
        out << model->index(row, 0).data(TimelineModel::BodyRole).toString();
    return out;
}
}

class PaneManagerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        isolateSettings(m_configHome.path(), m_dataHome.path(),
                        "pane-manager-test");
    }

    void init() { clearSettings(); }

    void aSinglePaneKeepsTodaysCallSequence()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        mock->clearClientRequestLogForTest();
        app.setCurrentRoomId(kRoomB);
        const QStringList expected{ QStringLiteral("requestRoomOwnPermissions"),
                                    QStringLiteral("requestRoomMembers"),
                                    QStringLiteral("roomBridges") };
        QCOMPARE(mock->clientRequestLogForTest(), expected);
    }

    void openInNewPaneOpensASecondViewAndFocusesIt()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        QVERIFY(!paneBodies(first).isEmpty());

        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
        QCOMPARE(app.currentRoomId(), kRoomB);
        QCOMPARE(app.composer(), app.focusedPane()->composer());

        const QStringList views = mock->openRoomViews();
        QCOMPARE(views.size(), 2);
        QVERIFY(views.contains(kRoomA));
        QVERIFY(views.contains(kRoomB));

        QCOMPARE(first->roomId(), kRoomA);
        QCOMPARE(first->timeline()->roomId(), kRoomA);
        QVERIFY(paneBodies(first).contains(
            QStringLiteral("Welcome to the mock backend!")));
        ConversationPane *second = app.focusedPane();
        QCOMPARE(second->timeline()->roomId(), kRoomB);
        QVERIFY(!paneBodies(second).isEmpty());
        QVERIFY(paneBodies(second) != paneBodies(first));
    }

    void sendingFromAPaneTargetsItsRoomAndKeepsTheOtherDraft()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QCOMPARE(second->roomId(), kRoomB);

        first->composer()->setText(QStringLiteral("draft for A"));
        second->composer()->setText(QStringLiteral("sent from B"));
        const int firstRows = first->timeline()->rowCount();

        second->composer()->send();
        QTRY_VERIFY_WITH_TIMEOUT(
            paneBodies(second).contains(QStringLiteral("sent from B")), 3000);
        QCOMPARE(first->timeline()->rowCount(), firstRows);
        QVERIFY(!paneBodies(first).contains(QStringLiteral("sent from B")));
        QCOMPARE(first->composer()->text(), QStringLiteral("draft for A"));

        app.panes()->focusPane(first->paneId());
        QCOMPARE(app.focusedPane(), first);
        QCOMPARE(app.composer(), first->composer());
        QCOMPARE(app.composer()->text(), QStringLiteral("draft for A"));
    }

    void focusChangeDoesNotReopenTimelines()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList before = mock->openRoomViews();

        QVERIFY(app.panes()->focusPane(QStringLiteral("p1")));
        QCOMPARE(app.currentRoomId(), kRoomA);
        QVERIFY(app.panes()->focusPane(QStringLiteral("p2")));
        QCOMPARE(app.currentRoomId(), kRoomB);
        QTest::qWait(50);
        QCOMPARE(mock->openRoomViews(), before);
    }

    void setCurrentRoomIdOnAShownRoomFocusesItsPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList before = mock->openRoomViews();

        app.panes()->focusPane(QStringLiteral("p1"));
        QCOMPARE(app.focusedPane()->paneId(), QStringLiteral("p1"));
        app.setCurrentRoomId(kRoomB);
        QCOMPARE(app.focusedPane()->paneId(), QStringLiteral("p2"));
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
        QCOMPARE(app.currentRoomId(), kRoomB);
        QCOMPARE(mock->openRoomViews(), before);
    }

    void setCurrentRoomIdRetargetsTheFocusedPaneWhenTheRoomIsNotShown()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *first = app.panes()->paneForRoom(kRoomA);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(first);
        QVERIFY(second);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        QVERIFY(app.panes()->focusPane(first->paneId()));
        app.setCurrentRoomId(kRoomC);
        QCOMPARE(app.focusedPane(), first);
        QCOMPARE(first->roomId(), kRoomC);
        QCOMPARE(app.currentRoomId(), kRoomC);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomC), 3000);
        QVERIFY(mock->openRoomViews().contains(kRoomB));
        QVERIFY(!mock->openRoomViews().contains(kRoomA));
        QCOMPARE(app.panes()->rowCount(), 2);
    }

    void aCapturedPaneSourceSurvivesFocusChange()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *first = app.panes()->paneForRoom(kRoomA);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(first);
        QVERIFY(second);
        const PaneSourceRef firstSource =
            app.panes()->captureSource(first->paneId());
        const PaneSourceRef secondSource =
            app.panes()->captureSource(second->paneId());
        QCOMPARE(firstSource.roomId, kRoomA);
        QCOMPARE(secondSource.roomId, kRoomB);
        QCOMPARE(secondSource.accountUserId, kAlice);
        QVERIFY(secondSource.composerGeneration > 0);
        QVERIFY(app.panes()->isCurrent(firstSource));
        QVERIFY(app.panes()->isCurrent(secondSource));

        QVERIFY(app.panes()->focusPane(first->paneId()));
        QVERIFY(app.panes()->isCurrent(secondSource));
        QCOMPARE(app.panes()->paneForSource(secondSource), second);
        QVERIFY(app.panes()->focusPane(second->paneId()));
        QVERIFY(app.panes()->isCurrent(firstSource));
        QCOMPARE(app.panes()->paneForSource(firstSource), first);
    }

    void aCapturedPaneSourceIsRefusedAfterRetarget()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(second);
        const PaneSourceRef source =
            app.panes()->captureSource(second->paneId());
        QVERIFY(app.panes()->isCurrent(source));
        const quint64 generation = second->composerGeneration();

        QVERIFY(app.workspaces()->replacePaneTarget(second->paneId(), kRoomC));
        QCOMPARE(second->roomId(), kRoomC);
        QVERIFY(second->composerGeneration() != generation);
        QVERIFY(!app.panes()->isCurrent(source));
        QVERIFY(!app.panes()->paneForSource(source));
        QCOMPARE(app.focusedPane(), second);
        QCOMPARE(app.currentRoomId(), kRoomC);
        const PaneSourceRef fresh =
            app.panes()->captureSource(second->paneId());
        QVERIFY(app.panes()->isCurrent(fresh));
        QCOMPARE(app.panes()->paneForSource(fresh), second);
    }

    void aDelayedActionFromAClosedPaneIsRefused()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *first = app.panes()->paneForRoom(kRoomA);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(first);
        QVERIFY(second);
        const PaneSourceRef source =
            app.panes()->captureSource(second->paneId());
        QVERIFY(app.panes()->isCurrent(source));

        auto delayedSend = [&app](const PaneSourceRef &ref, const QString &body) {
            ConversationPane *target = app.panes()->paneForSource(ref);
            if (!target)
                return false;
            target->composer()->setText(body);
            target->composer()->send();
            return true;
        };
        const QString body = QStringLiteral("stale from B");

        QVERIFY(app.workspaces()->closePane(second->paneId()));
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(app.focusedPane(), first);
        QVERIFY(!app.panes()->isCurrent(source));
        QVERIFY(!delayedSend(source, body));
        QTest::qWait(50);
        QVERIFY(!paneBodies(first).contains(body));
        QCOMPARE(first->composer()->text(), QString());
    }

    void aClosedPaneReopenedOnTheSameRoomDoesNotReviveItsSource()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(second);
        const QString paneId = second->paneId();
        const PaneSourceRef source = app.panes()->captureSource(paneId);

        QVERIFY(app.workspaces()->closePane(paneId));
        QCOMPARE(app.panes()->rowCount(), 1);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *reopened = app.panes()->paneForRoom(kRoomB);
        QVERIFY(reopened);
        QCOMPARE(reopened->paneId(), paneId);
        QVERIFY(!app.panes()->isCurrent(source));
        QVERIFY(!app.panes()->paneForSource(source));

        const PaneSourceRef fresh =
            app.panes()->captureSource(reopened->paneId());
        QVERIFY(app.panes()->isCurrent(fresh));
        QCOMPARE(app.panes()->paneForSource(fresh), reopened);
    }

    void aCapturedPaneSourceIsRefusedAfterAccountSwitch()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        auto *settings = app.settings();
        settings->saveSession(kHsOne, kAlice, QStringLiteral("ALICEDEV"),
                              QStringLiteral("alice-token"));
        settings->saveSession(kHsTwo, kBob, QStringLiteral("BOBDEV"),
                              QStringLiteral("bob-token"));
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(second);
        const PaneSourceRef source =
            app.panes()->captureSource(second->paneId());
        QVERIFY(app.panes()->isCurrent(source));

        app.switchToAccount(kBob);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 5000);
        QTest::qWait(100);
        QVERIFY(!app.panes()->isCurrent(source));
        QVERIFY(!app.panes()->paneForSource(source));

        app.switchToAccount(kAlice);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kAlice, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 5000);
        ConversationPane *restored = app.panes()->paneForRoom(kRoomB);
        QVERIFY(restored);
        QVERIFY(!app.panes()->isCurrent(source));
        const PaneSourceRef fresh =
            app.panes()->captureSource(restored->paneId());
        QVERIFY(app.panes()->isCurrent(fresh));
    }

    void clearForAccountSwitchKeepsTheFocusedPaneIdConsistent()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);

        // Closing the original primary makes the surviving pane adopt its id.
        QVERIFY(app.workspaces()->closePane(QStringLiteral("p1")));
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(app.focusedPane()->paneId(), QStringLiteral("p2"));

        app.workspaces()->clearForAccountSwitch();
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(app.panes()->focusedPaneId(), QStringLiteral("p1"));
        QCOMPARE(app.focusedPane()->paneId(),
                 app.panes()->focusedPaneId());
    }

    void aRoomOnlyDelayedActionWouldRetargetTheFocusedPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *first = app.panes()->paneForRoom(kRoomA);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(first);
        QVERIFY(second);
        QVERIFY(app.panes()->focusPane(first->paneId()));
        QVERIFY(app.workspaces()->closePane(second->paneId()));
        QCOMPARE(app.focusedPane(), first);

        // Without the resolver this is all a delayed action can remember.
        app.setCurrentRoomId(kRoomB);
        QCOMPARE(app.focusedPane(), first);
        QCOMPARE(first->roomId(), kRoomB);
        QCOMPARE(app.currentRoomId(), kRoomB);
    }

    void aHiddenPaneSendsNoReceiptsAndReleasesItsView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        for (ConversationPane *pane : { first, second }) {
            QVERIFY(!pane->readReceipts()->timelineVisible());
            pane->readReceipts()->setWindowActive(true);
            pane->readReceipts()->setNearBottom(true);
            // Supply the presentation-ready input normally provided by QML.
            pane->readReceipts()->setTimelineVisible(true);
        }
        QSignalSpy firstReceipts(first->readReceipts(),
                                 &ReadReceiptCoordinator::receiptSent);
        QSignalSpy secondReceipts(second->readReceipts(),
                                  &ReadReceiptCoordinator::receiptSent);

        app.panes()->setRenderedPanes({ second->paneId() });
        QVERIFY(!app.panes()->isPaneVisible(first->paneId()));
        QCOMPARE(first->timeline()->rowCount(), 0);
        QVERIFY(!mock->openRoomViews().contains(kRoomA));
        QVERIFY(mock->openRoomViews().contains(kRoomB));

        first->readReceipts()->reevaluate();
        second->readReceipts()->reevaluate();
        QTRY_VERIFY_WITH_TIMEOUT(secondReceipts.count() >= 1, 3000);
        QTest::qWait(100);
        QCOMPARE(firstReceipts.count(), 0);

        app.panes()->setRenderedPanes(
            { first->paneId(), second->paneId() });
        QTRY_VERIFY_WITH_TIMEOUT(app.panes()->isPaneVisible(first->paneId()),
                                 3000);
        QTRY_VERIFY_WITH_TIMEOUT(first->timeline()->rowCount() > 0, 3000);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
        QVERIFY(!first->readReceipts()->timelineVisible());
        QVERIFY(!first->readReceipts()->receiptPending());
        QCOMPARE(firstReceipts.count(), 0);
    }

    void notificationsAreSuppressedOnlyForVisiblePanesAtLatest()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.setActiveRoomAtLatest(true);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        app.setActiveRoomAtLatest(true);

        QCOMPARE(app.panes()->visibleRoomsAtLatest().size(), 2);
        for (const QString &room : { kRoomA, kRoomB }) {
            lightning::notifications::NotificationContextInputs in;
            in.roomId = room;
            in.eventId = QStringLiteral("$e");
            in.roomsVisibleAtLatest = app.panes()->visibleRoomsAtLatest();
            QVERIFY(lightning::notifications::NotificationContextBuilder::build(in)
                        .roomVisibleAtLatest);
        }

        app.panes()->setRenderedPanes({ app.focusedPane()->paneId() });
        QCOMPARE(app.panes()->visibleRoomsAtLatest(),
                 QStringList{ app.focusedPane()->roomId() });
        const QString hidden = app.focusedPane()->roomId() == kRoomA
            ? kRoomB : kRoomA;
        lightning::notifications::NotificationContextInputs in;
        in.roomId = hidden;
        in.eventId = QStringLiteral("$e");
        in.roomsVisibleAtLatest = app.panes()->visibleRoomsAtLatest();
        QVERIFY(!lightning::notifications::NotificationContextBuilder::build(in)
                     .roomVisibleAtLatest);
    }

    void singlePaneNotificationContextIsUnchanged()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);

        app.setActiveRoomAtLatest(true);
        auto contextFor = [&app](const QString &room) {
            lightning::notifications::NotificationContextInputs in;
            in.roomId = room;
            in.eventId = QStringLiteral("$e");
            in.currentRoomId = app.currentRoomId();
            in.roomsVisibleAtLatest = app.panes()->visibleRoomsAtLatest();
            return lightning::notifications::NotificationContextBuilder::build(in);
        };
        QCOMPARE(app.panes()->visibleRoomsAtLatest(), QStringList{ kRoomA });
        QVERIFY(contextFor(kRoomA).roomVisibleAtLatest);
        QVERIFY(!contextFor(kRoomB).roomVisibleAtLatest);

        app.setActiveRoomAtLatest(false);
        QVERIFY(app.panes()->visibleRoomsAtLatest().isEmpty());
        QVERIFY(!contextFor(kRoomA).roomVisibleAtLatest);
    }

    void autoMarkReadExcludesEveryPaneRoom()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        auto *autoMark = app.findChild<AutoMarkReadController *>();
        QVERIFY(autoMark);
        const QStringList excluded = autoMark->excludedRoomsForTest();
        QVERIFY(excluded.contains(kRoomA));
        QVERIFY(excluded.contains(kRoomB));
    }

    void fifthPaneAndSingleViewBackendsAreRefusedWithAReason()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        QVERIFY(app.workspaces()->canOpenPane());
        for (const QString &room : { kRoomB, kRoomC, kRoomD }) {
            const int before = app.panes()->rowCount();
            app.workspaces()->openInNewPane(room);
            QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), before + 1, 3000);
        }
        QCOMPARE(app.panes()->rowCount(), 4);
        QVERIFY(!app.workspaces()->canOpenPane());
        QVERIFY(!app.workspaces()->paneLimitReason().isEmpty());
        app.workspaces()->openInNewPane(QStringLiteral("!extra:mock.local"));
        QTest::qWait(100);
        QCOMPARE(app.panes()->rowCount(), 4);

        AppController single(AppController::MockBackend, false,
                             inMemoryKeyring());
        auto *mock = single.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setMaxRoomViewsForTest(1);
        QVERIFY(signIn(single, kAlice));
        QVERIFY(!single.workspaces()->canOpenPane());
        QCOMPARE(single.workspaces()->paneLimitReason(),
                 QStringLiteral("Side-by-side panes need the Matrix SDK backend."));
        single.workspaces()->openInNewPane(kRoomB);
        QTest::qWait(100);
        QCOMPARE(single.panes()->rowCount(), 1);
    }

    void aRoomPaneAndItsThreadPaneShareOneRoomView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());

        app.workspaces()->openInNewPane(kRoomA, root);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(mock->openRoomViews().size(), 1);
        QCOMPARE(mock->openRoomViews().first(), kRoomA);
        QCOMPARE(mock->openThreadViewsForTest().size(), 1);

        QVERIFY(app.workspaces()->closePane(app.focusedPane()->paneId()));
        QCOMPARE(app.panes()->rowCount(), 1);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
        QVERIFY(mock->openThreadViewsForTest().isEmpty());
    }

    void switchingWorkspacesReleasesTheInactiveOnesAndRestoresFocus()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
        const QString firstWorkspace = app.workspaces()->activeWorkspaceId();

        const QString other = app.workspaces()->createWorkspace(
            QStringLiteral("Other"));
        QVERIFY(!other.isEmpty());
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
        QVERIFY(!mock->openRoomViews().contains(kRoomA));

        app.workspaces()->switchWorkspace(firstWorkspace);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(app.focusedPane()->paneId(),
                                  QStringLiteral("p2"), 3000);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
        QCOMPARE(app.panes()->panes().at(0)->roomId(), kRoomA);
        QCOMPARE(app.panes()->panes().at(1)->roomId(), kRoomB);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
        QVERIFY(mock->openRoomViews().contains(kRoomB));
    }

    void accountSwitchCarriesNoPaneOrActionAcross()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        auto *settings = app.settings();
        settings->saveSession(kHsOne, kAlice, QStringLiteral("ALICEDEV"),
                              QStringLiteral("alice-token"));
        settings->saveSession(kHsTwo, kBob, QStringLiteral("BOBDEV"),
                              QStringLiteral("bob-token"));
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);

        app.workspaces()->openInNewPane(kRoomC);
        app.switchToAccount(kBob);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 5000);
        QTest::qWait(100);
        QCOMPARE(app.panes()->rowCount(), 1);
        QVERIFY(app.focusedPane()->roomId() != kRoomA);
        QVERIFY(app.focusedPane()->roomId() != kRoomC);

        app.switchToAccount(kAlice);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kAlice, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QStringList rooms;
        for (ConversationPane *pane : app.panes()->panes())
            rooms << pane->roomId();
        QVERIFY(rooms.contains(kRoomA));
        QVERIFY(rooms.contains(kRoomB));
        QVERIFY(!rooms.contains(kRoomC));
    }

    void workspacesPersistDebouncedAndRestoreAfterRestart()
    {
        {
            AppController app(AppController::MockBackend, false,
                              inMemoryKeyring());
            QVERIFY(signIn(app, kAlice));
            app.setCurrentRoomId(kRoomA);
            app.workspaces()->openInNewPane(kRoomB);
            QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
            app.workspaces()->flushNow();
            app.settings()->setWorkspacesJson(kAlice, QByteArray());
            app.workspaces()->setPaneSizes({ 0.7, 0.3 });
            QVERIFY(app.settings()->workspacesJson(kAlice).isEmpty());
            QTRY_VERIFY_WITH_TIMEOUT(
                !app.settings()->workspacesJson(kAlice).isEmpty(), 4000);
            app.panes()->focusPane(QStringLiteral("p1"));
            app.workspaces()->flushNow();
        }

        AppController restored(AppController::MockBackend, false,
                               inMemoryKeyring());
        QVERIFY(signIn(restored, kAlice));
        QTRY_COMPARE_WITH_TIMEOUT(restored.panes()->rowCount(), 2, 5000);
        QCOMPARE(restored.panes()->focusedPaneId(), QStringLiteral("p1"));
        QCOMPARE(restored.panes()->panes().at(0)->roomId(), kRoomA);
        QCOMPARE(restored.panes()->panes().at(1)->roomId(), kRoomB);
        const double first = restored.panes()
            ->index(0, 0).data(PaneManager::SizeRole).toDouble();
        const double second = restored.panes()
            ->index(1, 0).data(PaneManager::SizeRole).toDouble();
        QVERIFY(qAbs(first - 0.7) < 0.02);
        QVERIFY(qAbs(second - 0.3) < 0.02);
    }

    void aNewerWorkspaceFileIsNotOverwrittenBeforeAUserChange()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        const QByteArray newer = R"({"v":2,"active":"w9","workspaces":[]})";
        app.settings()->setWorkspacesJson(kAlice, newer);
        app.workspaces()->loadForAccount(kAlice);
        QVERIFY(!app.workspaces()->isWritable());
        QTest::qWait(1300);
        QCOMPARE(app.settings()->workspacesJson(kAlice), newer);

        QVERIFY(!app.workspaces()->createWorkspace(QStringLiteral("Fresh"))
                    .isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(
            app.settings()->workspacesJson(kAlice).contains("\"v\":1"), 4000);
    }

    void availabilityIsLoadingUntilInitialSync()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *a = app.panes()->paneForRoom(kRoomA);
        ConversationPane *b = app.panes()->paneForRoom(kRoomB);
        QVERIFY(a && b);
        QCOMPARE(a->availability(), int(ConversationPane::Available));
        QCOMPARE(b->availability(), int(ConversationPane::Available));

        mock->setInitialSyncDoneForTest(false);
        QTRY_COMPARE_WITH_TIMEOUT(a->availability(),
                                  int(ConversationPane::Loading), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b->availability(),
                                  int(ConversationPane::Loading), 3000);
        QVERIFY(mock->openRoomViews().isEmpty());

        mock->setInitialSyncDoneForTest(true);
        QTRY_COMPARE_WITH_TIMEOUT(a->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomA), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomB), 3000);
        QCOMPARE(mock->openRoomViews().size(), 2);
    }

    void aSingleUnavailablePaneKeepsItsTargetAndReopensOnRejoin()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);
        QCOMPARE(app.panes()->rowCount(), 1);

        mock->setRoomMembershipForTest(kRoomA, RoomInfo::Left);
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(pane->roomId(), kRoomA);
        QCOMPARE(app.currentRoomId(), kRoomA);
        QCOMPARE(pane->availability(), int(ConversationPane::Unavailable));
        QVERIFY(pane->timeline()->roomId().isEmpty());

        QSignalSpy focused(&app, &AppController::focusedPaneChanged);
        mock->setRoomMembershipForTest(kRoomA, RoomInfo::Joined);
        QCOMPARE(pane->availability(), int(ConversationPane::Available));
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QCOMPARE(focused.count(), 1);
        app.showSettings();
        QVERIFY(!pane->isVisible());
        focused.clear();
        QVERIFY(app.showMain());
        QVERIFY(pane->isVisible());
        QCOMPARE(focused.count(), 1);
    }

    void narrowPaneChangesReleaseAndReopenTheOnlyRenderedView()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(mock->openRoomViews().size(), 2);
        ConversationPane *a = app.panes()->paneForRoom(kRoomA);
        ConversationPane *b = app.panes()->paneForRoom(kRoomB);
        QVERIFY(a && b);

        app.panes()->focusPane(a->paneId());
        app.panes()->setRenderedPanes({a->paneId()});
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomA});
        app.panes()->focusPane(b->paneId());
        app.panes()->setRenderedPanes({b->paneId()});
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomB});

        mock->setRoomMembershipForTest(kRoomB, RoomInfo::Left);
        QCOMPARE(b->availability(), int(ConversationPane::Unavailable));
        QVERIFY(mock->openRoomViews().isEmpty());
        mock->setRoomMembershipForTest(kRoomB, RoomInfo::Joined);
        QCOMPARE(b->availability(), int(ConversationPane::Available));
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomB});
    }

    void retargetingToAnUnknownThreadDoesNotOpenIt()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QSignalSpy attempted(mock, &MatrixClient::threadTimelineFailed);
        WorkspaceSet::Workspace replacement;
        replacement.focus = pane->paneId();
        WorkspaceSet::PaneRecord first;
        first.id = app.panes()->paneIdAt(0);
        first.room = kRoomA;
        first.size = 0.5;
        WorkspaceSet::PaneRecord second;
        second.id = pane->paneId();
        second.room = QStringLiteral("!unknown:mock.local");
        second.thread = QStringLiteral("$unavailable-root");
        second.threadPanel = false;
        second.size = 0.5;
        replacement.panes = {first, second};
        app.panes()->applyWorkspace(replacement);
        QCOMPARE(pane->availability(), int(ConversationPane::Unavailable));
        QCOMPARE(pane->unavailableReason(), QStringLiteral("unknown"));
        QCOMPARE(attempted.count(), 0);
        QVERIFY(!mock->openThreadView(second.room, second.thread));
        QCOMPARE(attempted.count(), 1);
    }

    void addingAnUnavailablePaneKeepsTheAvailableRoomView()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        QCOMPARE(app.panes()->rowCount(), 1);
        mock->setRoomMembershipForTest(kRoomB, RoomInfo::Left);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *a = app.panes()->paneForRoom(kRoomA);
        ConversationPane *b = app.panes()->paneForRoom(kRoomB);
        QVERIFY(a && b);
        QVERIFY(a->isVisible());
        QCOMPARE(b->availability(), int(ConversationPane::Unavailable));
        QVERIFY(!b->isVisible());
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomA});
        mock->setRoomMembershipForTest(kRoomB, RoomInfo::Joined);
        QCOMPARE(b->availability(), int(ConversationPane::Available));
        QCOMPARE(mock->openRoomViews().size(), 2);
        QVERIFY(mock->openRoomViews().contains(kRoomB));
    }

    void aSynchronousThreadFailureHidesThePaneAndReleasesItsRoom()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QCOMPARE(mock->openRoomViews().size(), 2);
        QSignalSpy attempted(mock, &MatrixClient::threadTimelineFailed);

        app.panes()->setPaneTarget(pane->paneId(), kRoomB,
                                   QStringLiteral("$missing-root"));
        QCOMPARE(attempted.count(), 1);
        QCOMPARE(pane->availability(), int(ConversationPane::Unavailable));
        QCOMPARE(pane->unavailableReason(), QStringLiteral("thread_failed"));
        QVERIFY(!pane->isVisible());
        QVERIFY(!pane->readReceipts()->timelineVisible());
        QVERIFY(pane->timeline()->roomId().isEmpty());
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomA});
        QVERIFY(mock->openThreadViewsForTest().isEmpty());

        app.panes()->setPaneTarget(pane->paneId(), kRoomB, QString());
        QCOMPARE(pane->availability(), int(ConversationPane::Available));
        QVERIFY(pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), kRoomB);
        QCOMPARE(mock->openRoomViews().size(), 2);
        QVERIFY(mock->openRoomViews().contains(kRoomB));
        QCOMPARE(attempted.count(), 1);
    }

    void anUnavailablePaneNeverOpensAViewOrSendsReceipts()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *a = app.panes()->paneForRoom(kRoomA);
        ConversationPane *b = app.panes()->paneForRoom(kRoomB);
        QVERIFY(a && b);
        QCOMPARE(mock->openRoomViews().size(), 2);

        mock->resetReceiptCountersForTest();
        QSignalSpy receipts(b->readReceipts(),
                            &ReadReceiptCoordinator::receiptSent);
        mock->setRoomMembershipForTest(kRoomB, RoomInfo::Left);
        QTRY_COMPARE_WITH_TIMEOUT(b->availability(),
                                  int(ConversationPane::Unavailable), 3000);
        QCOMPARE(b->unavailableReason(), QStringLiteral("left"));
        QTRY_COMPARE_WITH_TIMEOUT(mock->openRoomViews().count(kRoomB), 0, 3000);
        QCOMPARE(mock->openRoomViews().size(), 1);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
        QVERIFY(b->timeline()->roomId().isEmpty());

        b->readReceipts()->setWindowActive(true);
        b->readReceipts()->setNearBottom(true);
        b->readReceipts()->reevaluate();
        QTest::qWait(200);
        QCOMPARE(receipts.count(), 0);
        QCOMPARE(mock->readReceiptsSentForTest(), 0);
        QVERIFY(!b->readReceipts()->timelineVisible());
    }

private:
    bool signIn(AppController &app, const QString &userId)
    {
        if (!app.settings()->hasSavedAccount(userId)) {
            const QString hs = userId == kBob ? kHsTwo : kHsOne;
            const QString device = userId == kBob
                ? QStringLiteral("BOBDEV") : QStringLiteral("ALICEDEV");
            app.settings()->saveSession(hs, userId, device,
                                        QStringLiteral("test-token"));
        }
        app.switchToAccount(userId);
        if (!QTest::qWaitFor([&app, userId] {
                return !app.accountSwitching()
                    && app.auth()->currentUserId() == userId;
            }, 5000))
            return false;
        return true;
    }

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(PaneManagerTest)
#include "PaneManagerTest.moc"
