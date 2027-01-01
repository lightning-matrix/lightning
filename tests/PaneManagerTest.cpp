#include "support/LabsAppHarness.h"

#include "app/AppController.h"
#include "app/AutoMarkReadController.h"
#include "app/ConversationPane.h"
#include "app/DraftStore.h"
#include "app/PaneManager.h"
#include "app/ResourcePolicy.h"
#include "app/SettingsManager.h"
#include "app/WorkspaceController.h"
#include "matrix/MockMatrixClient.h"
#include "media/VoiceRecorder.h"
#include "models/AttachmentQueueModel.h"
#include "models/MessageComposer.h"
#include "models/ReadReceiptCoordinator.h"
#include "models/TimelineModel.h"
#include "notifications/NotificationContextBuilder.h"
#include "threads/ThreadController.h"

#include <QTimer>
#include <QElapsedTimer>
#include <QFile>
#include <QPointer>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <memory>

using namespace labstest;

namespace {
class SilentRecorder final : public VoiceRecorder
{
public:
    int cancelCalls = 0;
    QString ownedDir;
    bool recording() const override { return false; }
    bool processing() const override { return false; }
    bool start() override { return true; }
    void cancel() override { ++cancelCalls; }
    void stop() override {}
    QString ownedDirectoryPath() const override
    {
        return ownedDir.isEmpty()
            ? QString() : QFileInfo(ownedDir).canonicalFilePath();
    }
    bool ownsPath(const QString &path) const override
    {
        const QString dir = ownedDirectoryPath();
        if (path.isEmpty() || dir.isEmpty())
            return false;
        const QFileInfo info(path);
        return info.isFile() && info.canonicalPath() == dir;
    }
};

class TypingClient final : public MockMatrixClient
{
public:
    QList<QPair<QString, bool>> typingCalls;
    void sendTyping(const QString &roomId, bool isTyping,
                    int timeoutMs) override
    {
        Q_UNUSED(timeoutMs);
        typingCalls.append({roomId, isTyping});
    }
};

class SlowThreadVoiceClient final : public MockMatrixClient
{
public:
    quint64 lastVoiceOp = 0;
    quint64 sendVoiceMessage(const QString &roomId, const QString &localPath,
                             const QString &mime, qint64 durationMs,
                             const QList<int> &waveform,
                             const QString &replyToEventId) override
    {
        Q_UNUSED(roomId); Q_UNUSED(localPath); Q_UNUSED(mime);
        Q_UNUSED(durationMs); Q_UNUSED(waveform); Q_UNUSED(replyToEventId);
        return ++lastVoiceOp;
    }
    quint64 sendThreadVoiceMessage(const QString &roomId,
                                   const QString &rootEventId,
                                   const QString &localPath,
                                   const QString &mime, qint64 durationMs,
                                   const QList<int> &waveform,
                                   const QString &replyToEventId) override
    {
        Q_UNUSED(roomId); Q_UNUSED(rootEventId); Q_UNUSED(localPath);
        Q_UNUSED(mime); Q_UNUSED(durationMs); Q_UNUSED(waveform);
        Q_UNUSED(replyToEventId);
        return ++lastVoiceOp;
    }
};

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

QString anotherEventId(MockMatrixClient *mock, const QString &roomId,
                       const QString &except)
{
    for (const TimelineEvent &event : mock->timeline(roomId)) {
        if (!event.eventId.isEmpty() && event.eventId != except)
            return event.eventId;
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
        app.setCurrentRoomId(QStringLiteral("invalid-room"));
        QCOMPARE(app.currentRoomId(), kRoomB);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
    }

    void roomAndThreadAttachmentsInEveryPaneSharePreparationAdmission()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE(app.panes()->rowCount(), 2);

        const auto permits = app.m_resourcePolicy->workPermits();
        permits->setOptionalLimit(0);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QFile media(directory.filePath(QStringLiteral("pending.bin")));
        QVERIFY(media.open(QIODevice::WriteOnly));
        QVERIFY(media.resize(17 * 1024 * 1024));
        media.close();
        const QUrl url = QUrl::fromLocalFile(media.fileName());

        int queued = 0;
        for (auto *pane : app.panes()->panes()) {
            for (auto *attachments : {pane->composer()->attachments(),
                                      pane->thread()->attachments()}) {
                QCOMPARE(attachments->addFile(url), QString());
                QCOMPARE(permits->optionalQueued(), ++queued);
                QCOMPARE(permits->optionalActive(), 0);
            }
        }
        QCOMPARE(queued, 4);
        for (auto *pane : app.panes()->panes()) {
            pane->composer()->attachments()->clearAll();
            pane->thread()->attachments()->clearAll();
        }
        QCOMPARE(permits->optionalQueued(), 0);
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
        mock->clearViewCallLogForTest();

        QVERIFY(app.panes()->focusPane(QStringLiteral("p1")));
        QCOMPARE(app.currentRoomId(), kRoomA);
        QVERIFY(app.panes()->focusPane(QStringLiteral("p2")));
        QCOMPARE(app.currentRoomId(), kRoomB);
        QVERIFY(app.panes()->focusPane(QStringLiteral("p1")));
        QTest::qWait(50);
        QCOMPARE(mock->openRoomViews(), before);
        QCOMPARE(mock->roomViewOpensForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 0);
        QCOMPARE(mock->threadViewOpensForTest(), 0);
        QCOMPARE(mock->threadViewClosesForTest(), 0);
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

    void closingOnePaneDoesNotResetThePaneModel()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(second);
        QVERIFY(second != first);
        const int survivorRows = first->timeline()->rowCount();
        QVERIFY(survivorRows > 0);
        QSignalSpy aboutToReset(app.panes(),
                                &QAbstractItemModel::modelAboutToBeReset);
        QSignalSpy reset(app.panes(), &QAbstractItemModel::modelReset);
        QSignalSpy removed(app.panes(),
                           &QAbstractItemModel::rowsAboutToBeRemoved);

        QVERIFY(app.workspaces()->closePane(second->paneId()));
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(aboutToReset.count(), 0);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(removed.count(), 1);
        QCOMPARE(app.panes()->paneForRoom(kRoomA), first);
        QCOMPARE(app.focusedPane(), first);
        QCOMPARE(first->timeline()->roomId(), kRoomA);
        QCOMPARE(first->timeline()->rowCount(), survivorRows);

        // Closing the first pane: the primary adopts the surviving row.
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(second);
        QVERIFY(second != first);
        const int adoptedRows = second->timeline()->rowCount();
        QVERIFY(adoptedRows > 0);
        aboutToReset.clear();
        reset.clear();
        removed.clear();

        QVERIFY(app.workspaces()->closePane(first->paneId()));
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(aboutToReset.count(), 0);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(removed.count(), 1);
        QCOMPARE(app.panes()->paneForRoom(kRoomB), first);
        QCOMPARE(app.panes()->paneForId(first->paneId()),
                 app.panes()->paneForRoom(kRoomB));
        QCOMPARE(app.focusedPane(), first);
        QCOMPARE(first->roomId(), kRoomB);
        QCOMPARE(first->timeline()->roomId(), kRoomB);
        QCOMPARE(first->timeline()->rowCount(), adoptedRows);
        const QModelIndex only = app.panes()->index(0, 0);
        QVERIFY(qFuzzyCompare(
            app.panes()->data(only, PaneManager::SizeRole).toDouble(), 1.0));
    }

    void accountSwitchClearsThreadRowsSynchronously()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        QVERIFY(app.workspaces()->setThreadPanel(pane->paneId(), root, true));
        QTRY_COMPARE_WITH_TIMEOUT(pane->thread()->rootEventId(), root, 3000);
        QVERIFY(pane->thread()->model()->rowCount() > 0);

        app.panes()->clearForAccountSwitch();
        QCOMPARE(pane->thread()->model()->rowCount(), 0);
        QVERIFY(!pane->thread()->active());
    }

    void aClosedSideThreadStaysClosedAndKeepsTheForwardHistory()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        app.setCurrentRoomId(kRoomA);
        app.showThread(kRoomA, root);
        ThreadController *thread = app.focusedPane()->thread();
        QTRY_COMPARE_WITH_TIMEOUT(thread->rootEventId(), root, 3000);
        app.setCurrentRoomId(kRoomB);

        QVERIFY(app.navigateRoomBack());
        QTRY_COMPARE_WITH_TIMEOUT(thread->rootEventId(), root, 3000);
        QVERIFY(app.navigateRoomBack());
        QVERIFY(!thread->active());
        app.panes()->refreshAvailability();
        QVERIFY2(!thread->active(), "a refresh opened the closed thread again");
        QVERIFY(app.navigateRoomForward());
        QTRY_COMPARE_WITH_TIMEOUT(thread->rootEventId(), root, 3000);
        QVERIFY(app.navigateRoomForward());
        QCOMPARE(app.currentRoomId(), kRoomB);
    }

    void forwardDoesNotReturnToASpaceThatWasLeft()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomC);
        app.openSpaceHome(kRoomD);
        QVERIFY(app.navigateRoomBack());
        QCOMPARE(app.currentRoomId(), kRoomC);
        mock->setRoomMembershipForTest(kRoomD, RoomInfo::Left);
        QVERIFY(!app.navigateRoomForward());
        QCOMPARE(app.currentRoomId(), kRoomC);
        QVERIFY(app.spaces()->activeSpaceId().isEmpty());
    }

    void aClosedSideThreadStaysClosedWhenAnotherPaneOpens()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        app.setCurrentRoomId(kRoomA);
        app.showThread(kRoomA, root);
        ConversationPane *pane = app.focusedPane();
        ThreadController *thread = pane->thread();
        QTRY_COMPARE_WITH_TIMEOUT(thread->rootEventId(), root, 3000);
        app.workspaces()->flushNow();
        QVERIFY(app.settings()->workspacesJson(kAlice).contains(
            "\"threadPanel\":true"));

        thread->close();
        app.workspaces()->flushNow();
        QVERIFY(!app.settings()->workspacesJson(kAlice).contains(
            "\"threadPanel\":true"));
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(pane->roomId(), kRoomA);
        QVERIFY2(!thread->active(), "a new pane opened the closed thread again");
    }

    void aSideThreadChangedInThePanelIsTheOneThatIsKept()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomA);
        const QString other = anotherEventId(mock, kRoomA, root);
        QVERIFY(!root.isEmpty() && !other.isEmpty());
        app.setCurrentRoomId(kRoomA);
        app.showThread(kRoomA, root);
        ConversationPane *pane = app.focusedPane();
        ThreadController *thread = pane->thread();
        QTRY_COMPARE_WITH_TIMEOUT(int(thread->state()),
                                  int(ThreadController::Ready), 3000);
        thread->openThread(kRoomA, other);
        QTRY_COMPARE_WITH_TIMEOUT(int(thread->state()),
                                  int(ThreadController::Ready), 3000);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(thread->rootEventId(), other);
    }

    void sideThreadSourceIsIndependentOfTheRoomAndRefusedOnReopen()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        const QString otherRoot = anotherEventId(mock, kRoomA, root);
        QVERIFY(!otherRoot.isEmpty());
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);
        const PaneSourceRef roomSource =
            app.panes()->captureSource(pane->paneId());
        QVERIFY(!roomSource.threadSource);
        QVERIFY(app.panes()->isCurrent(roomSource));

        QVERIFY(app.workspaces()->setThreadPanel(pane->paneId(), root, true));
        QTRY_COMPARE_WITH_TIMEOUT(pane->thread()->rootEventId(), root, 3000);
        const PaneSourceRef threadSource =
            app.panes()->captureThreadSource(pane->paneId());
        QVERIFY(threadSource.threadSource);
        QCOMPARE(threadSource.threadRootId, root);
        QVERIFY(app.panes()->isCurrent(threadSource));
        QVERIFY(app.panes()->isCurrent(roomSource));

        // Focus movement must not disturb either source.
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QVERIFY(app.panes()->focusPane(pane->paneId()));
        QVERIFY(app.panes()->isCurrent(threadSource));
        QVERIFY(app.panes()->isCurrent(roomSource));

        QVERIFY(app.workspaces()->setThreadPanel(pane->paneId(), otherRoot,
                                                 true));
        QTRY_COMPARE_WITH_TIMEOUT(pane->thread()->rootEventId(), otherRoot,
                                  3000);
        QVERIFY(!app.panes()->isCurrent(threadSource));
        QVERIFY(app.panes()->isCurrent(roomSource));
        const PaneSourceRef otherSource =
            app.panes()->captureThreadSource(pane->paneId());
        QVERIFY(app.panes()->isCurrent(otherSource));

        QVERIFY(app.workspaces()->setThreadPanel(pane->paneId(), QString(),
                                                 false));
        QVERIFY(!app.panes()->isCurrent(otherSource));
        QVERIFY(app.panes()->isCurrent(roomSource));

        QVERIFY(app.workspaces()->setThreadPanel(pane->paneId(), otherRoot,
                                                 true));
        QTRY_COMPARE_WITH_TIMEOUT(pane->thread()->rootEventId(), otherRoot,
                                  3000);
        QVERIFY(!app.panes()->isCurrent(threadSource));
        QVERIFY(!app.panes()->isCurrent(otherSource));
        QVERIFY(app.panes()->isCurrent(roomSource));
        const PaneSourceRef reopened =
            app.panes()->captureThreadSource(pane->paneId());
        QVERIFY(app.panes()->isCurrent(reopened));
    }

    void threadPaneSourceIsRefusedAfterRootChangeOrReopen()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        const QString otherRoot = anotherEventId(mock, kRoomA, root);
        QVERIFY(!otherRoot.isEmpty());

        app.workspaces()->openInNewPane(kRoomA, root);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *threadPane = app.focusedPane();
        QVERIFY(threadPane);
        QCOMPARE(threadPane->threadRootId(), root);
        const PaneSourceRef source =
            app.panes()->captureSource(threadPane->paneId());
        QVERIFY(source.threadSource);
        QCOMPARE(source.threadRootId, root);
        QVERIFY(app.panes()->isCurrent(source));

        ConversationPane *roomPane = app.panes()->panes().at(0);
        QVERIFY(roomPane != threadPane);
        QVERIFY(app.panes()->focusPane(roomPane->paneId()));
        QVERIFY(app.panes()->isCurrent(source));
        QVERIFY(app.panes()->focusPane(threadPane->paneId()));
        QVERIFY(app.panes()->isCurrent(source));

        QVERIFY(app.workspaces()->replacePaneTarget(threadPane->paneId(),
                                                    kRoomA, otherRoot));
        QCOMPARE(threadPane->threadRootId(), otherRoot);
        QVERIFY(!app.panes()->isCurrent(source));
        const PaneSourceRef changed =
            app.panes()->captureSource(threadPane->paneId());
        QVERIFY(app.panes()->isCurrent(changed));

        const QString paneId = threadPane->paneId();
        QVERIFY(app.workspaces()->closePane(paneId));
        QCOMPARE(app.panes()->rowCount(), 1);
        QVERIFY(!app.panes()->isCurrent(changed));
        app.workspaces()->openInNewPane(kRoomA, otherRoot);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *reopened = app.focusedPane();
        QVERIFY(reopened);
        QCOMPARE(reopened->paneId(), paneId);
        QCOMPARE(reopened->threadRootId(), otherRoot);
        QVERIFY(!app.panes()->isCurrent(changed));
        const PaneSourceRef reopenedSource =
            app.panes()->captureSource(reopened->paneId());
        QVERIFY(app.panes()->isCurrent(reopenedSource));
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

    void backendViewsFollowVisiblePanesAcrossTwoOneZeroOne()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(mock->openRoomViews().size(), 2);
        QCOMPARE(app.panes()->focusedPaneId(), QStringLiteral("p2"));

        app.panes()->setRenderedPanes({ QStringLiteral("p1") });
        QCOMPARE(app.panes()->focusedPaneId(), QStringLiteral("p2"));
        QCOMPARE(mock->openRoomViews(), QStringList{ kRoomA });
        QCOMPARE(app.panes()->paneForId(QStringLiteral("p2"))->timeline()->rowCount(), 0);

        app.panes()->setRenderedPanes({});
        QVERIFY(mock->openRoomViews().isEmpty());

        app.panes()->setRenderedPanes({ QStringLiteral("p1") });
        QTRY_COMPARE_WITH_TIMEOUT(mock->openRoomViews(), QStringList{ kRoomA },
                                  3000);
        QCOMPARE(app.panes()->focusedPaneId(), QStringLiteral("p2"));
        QVERIFY(app.panes()->paneForId(QStringLiteral("p1"))->timeline()->rowCount() > 0);
        app.panes()->setRenderedPanes({ QStringLiteral("p1") });
        QCOMPARE(mock->openRoomViews(), QStringList{ kRoomA });

        app.panes()->setRenderedPanes(
            { QStringLiteral("p1"), QStringLiteral("p2") });
        QTRY_COMPARE_WITH_TIMEOUT(mock->openRoomViews().size(), 2, 3000);
    }

    void showingAThreadRoutesToItsRoomPaneAndSurvivesHiding()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());

        app.showThread(kRoomA, root);
        QCOMPARE(app.focusedPane(), first);
        QCOMPARE(first->thread()->state(), ThreadController::Ready);
        QCOMPARE(first->thread()->rootEventId(), root);
        QVERIFY(!second->thread()->active());
        QCOMPARE(app.currentRoomId(), kRoomA);

        app.panes()->setRenderedPanes({ second->paneId() });
        QVERIFY(!first->thread()->active());
        app.panes()->setRenderedPanes(
            { first->paneId(), second->paneId() });
        QTRY_COMPARE_WITH_TIMEOUT(first->thread()->state(),
                                  ThreadController::Ready, 3000);
        QCOMPARE(first->thread()->rootEventId(), root);
        int shown = 0;
        for (ConversationPane *pane : app.panes()->panes()) {
            if (pane->thread()->active() && pane->thread()->rootEventId() == root)
                ++shown;
        }
        QCOMPARE(shown, 1);
    }

    void receiptCoordinatorsFollowTheMainWindowForEveryPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();

        QQuickWindow main;
        app.registerMainWindow(&main);
        main.resize(200, 200);
        main.show();
        main.requestActivate();
        if (!QTest::qWaitForWindowActive(&main))
            QSKIP("this platform plugin cannot activate windows");
        QTRY_VERIFY_WITH_TIMEOUT(first->readReceipts()->windowActive(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(second->readReceipts()->windowActive(), 3000);

        second->readReceipts()->setNearBottom(true);
        // QML supplies the presentation gate in the real shell.
        second->readReceipts()->setTimelineVisible(true);
        QSignalSpy sent(second->readReceipts(),
                        &ReadReceiptCoordinator::receiptSent);
        second->readReceipts()->reevaluate();
        QTRY_VERIFY_WITH_TIMEOUT(sent.count() >= 1, 3000);

        QQuickWindow pip;
        pip.resize(100, 100);
        pip.show();
        pip.requestActivate();
        if (!QTest::qWaitForWindowActive(&pip))
            QSKIP("this platform plugin cannot activate a second window");
        QTRY_VERIFY_WITH_TIMEOUT(!second->readReceipts()->windowActive(), 3000);
        const int before = sent.count();
        second->readReceipts()->reevaluate();
        QTest::qWait(100);
        QCOMPARE(sent.count(), before);
        pip.hide();

        main.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&main));
        QTRY_VERIFY_WITH_TIMEOUT(second->readReceipts()->windowActive(), 3000);
        app.panes()->setRenderedPanes({ first->paneId() });
        QVERIFY(!second->readReceipts()->timelineVisible());
        const int hiddenBefore = sent.count();
        second->readReceipts()->reevaluate();
        QTest::qWait(100);
        QCOMPARE(sent.count(), hiddenBefore);
    }

    void retargetingALatestPaneBindsStateToTheNewRoom()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.setActiveRoomAtLatest(true);
        app.setActiveRoomHydrating(true);
        QCOMPARE(app.panes()->visibleRoomsAtLatest(), QStringList{ kRoomA });

        const QList<TimelineEvent> other = mock->timeline(kRoomB);
        QVERIFY(!other.isEmpty());
        const QString anchor = other.last().eventId;
        app.pagination()->saveScrollAnchor(kRoomB, anchor, 4.0, false);

        app.setCurrentRoomId(kRoomB);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);
        QVERIFY(!app.activeRoomAtLatest());
        QVERIFY(!app.activeRoomHydrating());
        QVERIFY(app.panes()->visibleRoomsAtLatest().isEmpty());
        QVERIFY(app.pagination()->hasHistoricalScrollAnchor(kRoomB));
    }

    void focusSwitchKeepsEachPanesHydrationState()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();

        app.setActiveRoomHydrating(true);
        QVERIFY(app.activeRoomHydrating());
        app.panes()->focusPane(first->paneId());
        QVERIFY(!app.activeRoomHydrating());
        app.setActiveRoomHydrating(true);
        QVERIFY(app.activeRoomHydrating());
        app.panes()->focusPane(second->paneId());
        QVERIFY(app.activeRoomHydrating());
        app.setActiveRoomHydrating(false);
        QVERIFY(!app.activeRoomHydrating());
        app.panes()->focusPane(first->paneId());
        QVERIFY(app.activeRoomHydrating());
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

    void openingASpaceHomeClosesOnlyTheFocusedPanesView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *first = app.panes()->paneForRoom(kRoomA);
        ConversationPane *second = app.panes()->paneForRoom(kRoomB);
        QVERIFY(first && second);
        QVERIFY(app.panes()->focusPane(first->paneId()));
        mock->clearViewCallLogForTest();

        app.openSpaceHome(kRoomD);
        QVERIFY(app.currentRoomId().isEmpty());
        QVERIFY(first->roomId().isEmpty());
        QCOMPARE(mock->roomTimelineClosesForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 1);
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomB});
        QCOMPARE(app.panes()->openRoomViewsForTest(), QStringList{kRoomB});
        QVERIFY(second->isVisible());
        QVERIFY(!paneBodies(second).isEmpty());
    }

    void openingASpaceHomeKeepsARoomAnotherPaneStillShows()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *roomPane = app.focusedPane();
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        app.workspaces()->openInNewPane(kRoomA, root);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QVERIFY(app.panes()->focusPane(roomPane->paneId()));

        app.openSpaceHome(QString());
        QVERIFY(roomPane->roomId().isEmpty());
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomA});
        QCOMPARE(mock->openThreadViewsForTest().size(), 1);
    }

    void openingASpaceHomeInASinglePaneClosesTheTimeline()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        QCOMPARE(app.panes()->rowCount(), 1);
        mock->clearViewCallLogForTest();

        app.openSpaceHome(QString());
        QCOMPARE(mock->roomTimelineClosesForTest(), 1);
        QVERIFY(mock->openRoomViews().isEmpty());
        QVERIFY(app.panes()->openRoomViewsForTest().isEmpty());

        QSignalSpy focus(&app, &AppController::composerFocusRequested);
        app.openRoom(kRoomA);
        QCOMPARE(app.currentRoomId(), kRoomA);
        QCOMPARE(mock->openRoomViews(), QStringList{kRoomA});
        QTRY_VERIFY_WITH_TIMEOUT(focus.count() > 0, 3000);
    }

    void aViewTheClientClosedIsReopenedForItsPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(mock->openRoomViews().size(), 2);

        mock->closeRoomTimeline();
        QVERIFY(mock->openRoomViews().isEmpty());
        QVERIFY(app.panes()->openRoomViewsForTest().isEmpty());
        app.panes()->refreshAvailability();
        QCOMPARE(mock->openRoomViews().size(), 2);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
        QVERIFY(mock->openRoomViews().contains(kRoomB));
    }

    void reloadingRestartsEveryPanesView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);

        const auto restartedBoth = [&] {
            return mock->roomViewClosesForTest() == 2
                && mock->roomViewOpensForTest() == 2
                && mock->roomTimelineClosesForTest() == 0
                && mock->openRoomViews().size() == 2;
        };
        mock->clearViewCallLogForTest();
        app.reloadCurrentRoomTimeline();
        QVERIFY(restartedBoth());

        mock->clearViewCallLogForTest();
        app.settings()->setShowHiddenEvents(!app.settings()->showHiddenEvents());
        QVERIFY(restartedBoth());
    }

    void movingAFocusedExtraPaneToRowZeroKeepsAliasesAndDrafts()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        first->composer()->setText(QStringLiteral("draft for A"));
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *focused = app.focusedPane();
        QCOMPARE(focused->paneId(), QStringLiteral("p2"));
        focused->composer()->setText(QStringLiteral("draft for B"));

        QSignalSpy focusChanged(&app, &AppController::focusedPaneChanged);
        QVERIFY(app.workspaces()->movePane(QStringLiteral("p2"), -1));
        QCOMPARE(app.panes()->rowCount(), 2);
        QCOMPARE(app.panes()->index(0, 0).data(PaneManager::PaneRole)
                     .value<QObject *>(), static_cast<QObject *>(focused));
        QCOMPARE(app.panes()->index(0, 0).data(PaneManager::PaneIdRole).toString(),
                 QStringLiteral("p2"));
        QCOMPARE(app.panes()->index(1, 0).data(PaneManager::PaneRole)
                     .value<QObject *>(), static_cast<QObject *>(first));
        QCOMPARE(app.panes()->index(1, 0).data(PaneManager::PaneIdRole).toString(),
                 QStringLiteral("p1"));
        QCOMPARE(app.focusedPane(), focused);
        QCOMPARE(app.focusedPane()->paneId(), QStringLiteral("p2"));
        QCOMPARE(app.composer(), focused->composer());
        QCOMPARE(app.composer()->text(), QStringLiteral("draft for B"));
        QCOMPARE(first->composer()->text(), QStringLiteral("draft for A"));
        QCOMPARE(focusChanged.count(), 0);

        app.workspaces()->openInNewPane(kRoomC);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 3, 3000);
        QCOMPARE(app.panes()->paneForId(QStringLiteral("p1")), first);
        QCOMPARE(app.panes()->paneForId(QStringLiteral("p2")), focused);
        ConversationPane *inserted = app.panes()->paneForId(QStringLiteral("p3"));
        QVERIFY(inserted && inserted != first && inserted != focused);
        QCOMPARE(app.focusedPane(), inserted);
        QCOMPARE(first->roomId(), kRoomA);
        QCOMPARE(first->composer()->text(), QStringLiteral("draft for A"));
        QCOMPARE(focused->roomId(), kRoomB);
        QCOMPARE(focused->composer()->text(), QStringLiteral("draft for B"));
        QCOMPARE(inserted->roomId(), kRoomC);
    }

    void sizeUpdateKeepsAnUnchangedPanesHydrationAndLatestState()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        app.setActiveRoomHydrating(true);
        app.setActiveRoomAtLatest(true);
        QVERIFY(app.panes()->paneHydrating(second->paneId()));
        QVERIFY(app.panes()->paneAtLatest(second->paneId()));

        app.workspaces()->setPaneSizes({ 0.6, 0.4 });
        QCOMPARE(app.panes()->rowCount(), 2);
        QCOMPARE(app.focusedPane(), second);
        QVERIFY(app.panes()->paneHydrating(second->paneId()));
        QVERIFY(app.panes()->paneAtLatest(second->paneId()));
        QVERIFY(app.activeRoomHydrating());
        QVERIFY(app.activeRoomAtLatest());
        QVERIFY(!app.panes()->paneHydrating(QStringLiteral("p1")));
        const double first = app.panes()->index(0, 0)
                                 .data(PaneManager::SizeRole).toDouble();
        QVERIFY(qAbs(first - 0.6) < 0.02);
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

        QPointer<ConversationPane> outgoing(app.panes()->panes().at(1));
        QVERIFY(outgoing);
        outgoing->composer()->setText(QStringLiteral("old account draft"));
        QVERIFY(outgoing->timeline()->rowCount() > 0);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int sendsBefore = mock->property("roomTextSends").toInt();
        app.workspaces()->openInNewPane(kRoomC);
        app.switchToAccount(kBob);
        QVERIFY(outgoing);
        QCOMPARE(outgoing->roomId(), QString());
        QCOMPARE(outgoing->timeline()->rowCount(), 0);
        QVERIFY(outgoing->composer()->text().isEmpty());
        outgoing->composer()->setText(QStringLiteral("must not send"));
        outgoing->composer()->send();
        QCOMPARE(outgoing->timeline()->rowCount(), 0);
        QCOMPARE(mock->property("roomTextSends").toInt(), sendsBefore);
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
            const QByteArray beforeResize = app.settings()->workspacesJson(kAlice);
            QVERIFY(!beforeResize.isEmpty());
            app.workspaces()->setPaneSizes({ 0.7, 0.3 });
            QCOMPARE(app.settings()->workspacesJson(kAlice), beforeResize);
            QTRY_VERIFY_WITH_TIMEOUT(
                app.settings()->workspacesJson(kAlice) != beforeResize, 4000);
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

    void offlineCachedRoomsAreAvailableBeforeInitialSync()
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

        mock->setInitialSyncDoneForTest(false);
        QTRY_COMPARE_WITH_TIMEOUT(a->availability(),
                                  int(ConversationPane::Loading), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b->availability(),
                                  int(ConversationPane::Loading), 3000);
        QVERIFY(mock->openRoomViews().isEmpty());

        mock->setConnectionStateForTest(MatrixClient::Offline);
        QTRY_COMPARE_WITH_TIMEOUT(a->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomA), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomB), 3000);
        QVERIFY(a->timeline()->rowCount() > 0);
        QVERIFY(b->timeline()->rowCount() > 0);

        mock->setConnectionStateForTest(MatrixClient::Syncing);
        QCOMPARE(a->availability(), int(ConversationPane::Available));
        QCOMPARE(b->availability(), int(ConversationPane::Available));
        QVERIFY(mock->openRoomViews().contains(kRoomA));

        mock->setInitialSyncDoneForTest(true);
        QTRY_COMPARE_WITH_TIMEOUT(a->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomB), 3000);
    }

    void aSingleOfflineCachedPaneIsAvailableBeforeInitialSync()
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
        QVERIFY(pane->timeline()->rowCount() > 0);

        mock->setInitialSyncDoneForTest(false);
        QTRY_COMPARE_WITH_TIMEOUT(pane->availability(),
                                  int(ConversationPane::Loading), 3000);
        QVERIFY(pane->timeline()->roomId().isEmpty());
        QCOMPARE(pane->timeline()->rowCount(), 0);

        mock->setConnectionStateForTest(MatrixClient::Offline);
        QTRY_COMPARE_WITH_TIMEOUT(pane->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomA), 3000);
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QVERIFY(pane->timeline()->rowCount() > 0);

        mock->setConnectionStateForTest(MatrixClient::Syncing);
        QCOMPARE(pane->availability(), int(ConversationPane::Available));
        QVERIFY(pane->timeline()->rowCount() > 0);

        mock->setInitialSyncDoneForTest(true);
        QTRY_COMPARE_WITH_TIMEOUT(pane->availability(),
                                  int(ConversationPane::Available), 3000);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
    }

    void anAccountSwitchDropsTheOfflineCachedLatch()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);

        mock->setInitialSyncDoneForTest(false);
        QTRY_COMPARE_WITH_TIMEOUT(pane->availability(),
                                  int(ConversationPane::Loading), 3000);
        mock->setConnectionStateForTest(MatrixClient::Offline);
        QTRY_COMPARE_WITH_TIMEOUT(pane->availability(),
                                  int(ConversationPane::Available), 3000);

        app.workspaces()->clearForAccountSwitch();
        mock->setConnectionStateForTest(MatrixClient::Syncing);
        app.panes()->setPaneTarget(pane->paneId(), kRoomA, QString());
        QCOMPARE(pane->roomId(), kRoomA);
        QTRY_COMPARE_WITH_TIMEOUT(pane->availability(),
                                  int(ConversationPane::Loading), 3000);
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

        mock->clearViewCallLogForTest();
        mock->setRoomMembershipForTest(kRoomA, RoomInfo::Left);
        QCOMPARE(app.panes()->rowCount(), 1);
        QCOMPARE(pane->roomId(), kRoomA);
        QCOMPARE(app.currentRoomId(), kRoomA);
        QCOMPARE(pane->availability(), int(ConversationPane::Unavailable));
        QVERIFY(pane->timeline()->roomId().isEmpty());
        QCOMPARE(mock->roomTimelineClosesForTest(), 1);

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

    void settingsCycleRetainsTimelineAndBackendView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        ConversationPane *pane = app.panes()->paneForRoom(kRoomA);
        QVERIFY(pane);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kRoomA), 3000);
        QVERIFY(mock->openRoomViews().contains(kRoomB));
        const int closes = mock->roomTimelineClosesForTest();

        app.showSettings();
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
        QVERIFY(mock->openRoomViews().contains(kRoomB));
        QCOMPARE(mock->roomTimelineClosesForTest(), closes);
        QVERIFY(!pane->isVisible());

        QVERIFY(app.showMain());
        QVERIFY(pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QVERIFY(mock->openRoomViews().contains(kRoomA));
    }

    void settingsCoverKeepsTheBoundTimeline()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);
        QTRY_VERIFY_WITH_TIMEOUT(pane->timeline()->rowCount() > 0, 3000);
        const int rows = pane->timeline()->rowCount();
        QCOMPARE(pane->timeline()->roomId(), kRoomA);

        app.showSettings();
        QVERIFY(!pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QCOMPARE(pane->timeline()->rowCount(), rows);

        QVERIFY(app.showMain());
        QVERIFY(pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QCOMPARE(pane->timeline()->rowCount(), rows);
    }

    void settingsHiddenPaneIsNotVisibleAtLatest()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setActiveRoomAtLatest(true);
        QVERIFY(app.panes()->visibleRoomsAtLatest().contains(kRoomA));

        auto contextVisible = [&] {
            lightning::notifications::NotificationContextInputs in;
            in.roomId = kRoomA;
            in.currentRoomId = app.currentRoomId();
            in.roomsVisibleAtLatest = app.panes()->visibleRoomsAtLatest();
            in.eventId = QStringLiteral("$event1");
            return lightning::notifications::NotificationContextBuilder::build(in)
                .roomVisibleAtLatest;
        };
        QVERIFY(contextVisible());

        app.showSettings();
        QVERIFY(app.panes()->visibleRoomsAtLatest().isEmpty());
        QVERIFY(!contextVisible());

        QVERIFY(app.showMain());
        QVERIFY(app.panes()->visibleRoomsAtLatest().contains(kRoomA));
        QVERIFY(contextVisible());
    }

    void settingsHideRestoresWorkspaceThread()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);
        QVERIFY(app.workspaces()->setThreadPanel(pane->paneId(), root, true));
        QTRY_COMPARE_WITH_TIMEOUT(pane->thread()->rootEventId(), root, 3000);
        QVERIFY(pane->thread()->active());
        QVERIFY(!mock->openThreadViewsForTest().isEmpty());

        app.showSettings();
        QVERIFY(!pane->thread()->active());
        QVERIFY(mock->openThreadViewsForTest().isEmpty());

        QVERIFY(app.showMain());
        QTRY_VERIFY_WITH_TIMEOUT(pane->thread()->active(), 3000);
        QCOMPARE(pane->thread()->rootEventId(), root);
    }

    void settingsHideClosesNonPrimaryPaneThread()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kRoomB);
        QVERIFY(!root.isEmpty());
        ConversationPane *paneB = app.panes()->paneForRoom(kRoomB);
        QVERIFY(paneB);
        const QString threadId = MatrixClient::threadTimelineId(kRoomB, root);
        QVERIFY(app.workspaces()->setThreadPanel(paneB->paneId(), root, true));
        QTRY_COMPARE_WITH_TIMEOUT(paneB->thread()->rootEventId(), root, 3000);
        QVERIFY(paneB->thread()->active());
        QVERIFY(mock->openThreadViewsForTest().contains(threadId));

        app.showSettings();
        QVERIFY(!paneB->thread()->active());
        QVERIFY(!mock->openThreadViewsForTest().contains(threadId));

        QVERIFY(app.showMain());
        QTRY_VERIFY_WITH_TIMEOUT(paneB->thread()->active(), 3000);
        QCOMPARE(paneB->thread()->rootEventId(), root);
        QVERIFY(mock->openThreadViewsForTest().contains(threadId));
    }

    void settingsRestoresControllerOpenedSideThreadsWithoutSavingThem()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        ConversationPane *paneA = app.panes()->paneForRoom(kRoomA);
        ConversationPane *paneB = app.panes()->paneForRoom(kRoomB);
        QVERIFY(paneA && paneB);
        const QString rootA = firstThreadRoot(mock, kRoomA);
        const QString rootB = firstThreadRoot(mock, kRoomB);
        QVERIFY(!rootA.isEmpty() && !rootB.isEmpty());
        app.workspaces()->flushNow();
        const QByteArray workspace = app.settings()->workspacesJson(kAlice);
        QVERIFY(!workspace.isEmpty());
        QVERIFY(!workspace.contains("\"threadPanel\":true"));

        paneA->thread()->openThreadAt(kRoomA, rootA, QString());
        paneB->thread()->openThread(kRoomB, rootB);
        QTRY_COMPARE_WITH_TIMEOUT(paneA->thread()->rootEventId(), rootA, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(paneB->thread()->rootEventId(), rootB, 3000);
        app.showSettings();
        QVERIFY(!paneA->thread()->active());
        QVERIFY(!paneB->thread()->active());
        QVERIFY(app.showMain());
        QTRY_COMPARE_WITH_TIMEOUT(paneA->thread()->rootEventId(), rootA, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(paneB->thread()->rootEventId(), rootB, 3000);
        app.workspaces()->flushNow();
        QCOMPARE(app.settings()->workspacesJson(kAlice), workspace);

        paneA->thread()->close();
        app.showSettings();
        QVERIFY(app.showMain());
        QTRY_COMPARE_WITH_TIMEOUT(paneB->thread()->rootEventId(), rootB, 3000);
        QVERIFY(!paneA->thread()->active());
        app.workspaces()->flushNow();
        QCOMPARE(app.settings()->workspacesJson(kAlice), workspace);
    }

    void membershipLossWhileSettingsShownStillClosesTimeline()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);

        app.showSettings();
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        mock->setRoomMembershipForTest(kRoomA, RoomInfo::Left);
        QCOMPARE(pane->availability(), int(ConversationPane::Unavailable));
        QVERIFY(pane->timeline()->roomId().isEmpty());

        QVERIFY(app.showMain());
        QCOMPARE(pane->availability(), int(ConversationPane::Unavailable));
        QVERIFY(pane->timeline()->roomId().isEmpty());
        QVERIFY(!pane->isVisible());
    }

    void settingsOpenCloseKeepsTimelineScrollAndBackendView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        ConversationPane *pane = app.focusedPane();
        QVERIFY(pane);
        QTRY_VERIFY_WITH_TIMEOUT(pane->timeline()->rowCount() > 2, 3000);
        const QStringList bodies = paneBodies(pane);
        const QString anchor =
            pane->timeline()->eventIdAt(pane->timeline()->rowCount() / 2);
        QVERIFY(!anchor.isEmpty());
        pane->pagination()->saveScrollAnchor(kRoomA, anchor, 4.0, false);
        pane->readReceipts()->setTimelineVisible(true);

        QSignalSpy resets(pane->timeline(), &QAbstractItemModel::modelReset);
        QSignalSpy located(pane->pagination(),
                           &PaginationController::targetLocated);
        QSignalSpy latest(pane->pagination(),
                          &PaginationController::restoreLatestRequested);
        mock->clearViewCallLogForTest();

        QElapsedTimer cycle;
        cycle.start();
        app.showSettings();
        QCOMPARE(app.currentScreen(), AppController::SettingsScreen);
        QVERIFY(!pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QCOMPARE(pane->timeline()->rowCount(), int(bodies.size()));
        QCOMPARE(paneBodies(pane), bodies);
        QVERIFY(!pane->readReceipts()->timelineVisible());
        QVERIFY(app.panes()->visibleRoomsAtLatest().isEmpty());
        QCOMPARE(mock->roomViewOpensForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 0);
        QCOMPARE(mock->roomTimelineClosesForTest(), 0);

        located.clear();
        latest.clear();
        QVERIFY(app.showMain());
        qInfo() << "settings-close-single-ms=" << cycle.elapsed();
        QCOMPARE(app.currentScreen(), AppController::MainScreen);
        QVERIFY(pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), kRoomA);
        QCOMPARE(paneBodies(pane), bodies);
        QVERIFY(pane->pagination()->hasHistoricalScrollAnchor(kRoomA));
        QCOMPARE(resets.count(), 0);
        QCOMPARE(located.count(), 0);
        QCOMPARE(latest.count(), 0);
        QCOMPARE(mock->roomViewOpensForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 0);
        QCOMPARE(mock->roomTimelineClosesForTest(), 0);

        app.setActiveRoomAtLatest(true);
        QCOMPARE(app.panes()->visibleRoomsAtLatest(),
                 QStringList{ kRoomA });
        app.showSettings();
        QVERIFY(app.panes()->visibleRoomsAtLatest().isEmpty());
        QVERIFY(app.showMain());
        QCOMPARE(app.panes()->visibleRoomsAtLatest(),
                 QStringList{ kRoomA });
        QCOMPARE(resets.count(), 0);
        QCOMPARE(mock->roomViewOpensForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 0);
        QCOMPARE(mock->roomTimelineClosesForTest(), 0);
    }

    void settingsOpenCloseKeepsEveryPaneTimelineAndView()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *a = app.panes()->paneForRoom(kRoomA);
        ConversationPane *b = app.panes()->paneForRoom(kRoomB);
        QVERIFY(a && b);
        QTRY_VERIFY_WITH_TIMEOUT(a->timeline()->rowCount() > 0, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(b->timeline()->rowCount() > 0, 3000);
        const QStringList bodiesA = paneBodies(a);
        const QStringList bodiesB = paneBodies(b);
        app.panes()->setPaneAtLatest(a->paneId(), true);
        app.panes()->setPaneAtLatest(b->paneId(), true);
        QCOMPARE(app.panes()->visibleRoomsAtLatest().size(), 2);

        QSignalSpy resetsA(a->timeline(), &QAbstractItemModel::modelReset);
        QSignalSpy resetsB(b->timeline(), &QAbstractItemModel::modelReset);
        mock->clearViewCallLogForTest();

        QElapsedTimer cycle;
        cycle.start();
        app.showSettings();
        QVERIFY(!a->isVisible());
        QVERIFY(!b->isVisible());
        QCOMPARE(a->timeline()->roomId(), kRoomA);
        QCOMPARE(b->timeline()->roomId(), kRoomB);
        QCOMPARE(paneBodies(a), bodiesA);
        QCOMPARE(paneBodies(b), bodiesB);
        QVERIFY(app.panes()->visibleRoomsAtLatest().isEmpty());
        QCOMPARE(mock->openRoomViews().size(), 2);
        QCOMPARE(mock->roomViewOpensForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 0);
        QCOMPARE(mock->roomTimelineClosesForTest(), 0);

        QVERIFY(app.showMain());
        qInfo() << "settings-close-multi-ms=" << cycle.elapsed();
        QVERIFY(a->isVisible());
        QVERIFY(b->isVisible());
        QCOMPARE(paneBodies(a), bodiesA);
        QCOMPARE(paneBodies(b), bodiesB);
        QCOMPARE(app.panes()->visibleRoomsAtLatest().size(), 2);
        QCOMPARE(resetsA.count(), 0);
        QCOMPARE(resetsB.count(), 0);
        QCOMPARE(mock->openRoomViews().size(), 2);
        QCOMPARE(mock->roomViewOpensForTest(), 0);
        QCOMPARE(mock->roomViewClosesForTest(), 0);
        QCOMPARE(mock->roomTimelineClosesForTest(), 0);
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

    void closingASecondaryPaneFlushesHeldSend()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *b = app.panes()->paneForRoom(kRoomB);
        QVERIFY(b);

        const QString body = QStringLiteral("held-before-close");
        b->composer()->setUndoSendSeconds(5);
        b->composer()->setText(body);
        b->composer()->send();
        QVERIFY(b->composer()->undoPending());
        const auto roomHasBody = [&]() {
            for (const TimelineEvent &ev : mock->timeline(kRoomB)) {
                if (ev.body == body)
                    return true;
            }
            return false;
        };
        QVERIFY(!roomHasBody());

        QVERIFY(app.workspaces()->closePane(b->paneId()));
        QCOMPARE(app.panes()->rowCount(), 1);
        QVERIFY(roomHasBody());
    }

    void aClosedPaneStillSendsWhatWasSentInIt()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const auto sent = [&](const QString &name) {
            const auto events = mock->timeline(kRoomB);
            return std::any_of(events.cbegin(), events.cend(),
                               [&](const TimelineEvent &event) {
                                   return event.body == name;
                               });
        };
        const auto write = [](const QString &path, const QByteArray &bytes) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly)
                && file.write(bytes) == bytes.size();
        };
        app.setCurrentRoomId(kRoomA);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // A video still waiting for its poster.
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_VERIFY_WITH_TIMEOUT(app.panes()->paneForRoom(kRoomB), 3000);
        QPointer<ConversationPane> pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QString tag;
        pane->composer()->attachments()->setPosterRequestHook(
            [&tag](const QString &asked, const QString &) { tag = asked; });
        const QString clip = dir.filePath(QStringLiteral("late.mp4"));
        QVERIFY(write(clip, QByteArray::fromHex(
            "000000206674797069736f6d0000020069736f6d69736f32617663316d703431")));
        pane->composer()->addAttachment(QUrl::fromLocalFile(clip));
        QVERIFY(!tag.isEmpty());
        pane->composer()->send();
        QVERIFY(!sent(QStringLiteral("late.mp4")));
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY2(pane, "the pane was deleted with a message still to send");
        pane->composer()->attachments()->applyPoster(tag, {}, {}, {}, 1000);
        QVERIFY(sent(QStringLiteral("late.mp4")));
        QTRY_VERIFY_WITH_TIMEOUT(!pane, 5000);

        // A recording still being finalized.
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_VERIFY_WITH_TIMEOUT(app.panes()->paneForRoom(kRoomB), 3000);
        pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        auto owned = std::make_unique<SilentRecorder>();
        VoiceRecorder *recorder = owned.get();
        app.setVoiceRecorderForTest(std::move(owned));
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"), pane));
        pane->composer()->reserveVoicePlace();
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        QCOMPARE(app.voiceOwner(), QStringLiteral("room"));
        const QString take = dir.filePath(QStringLiteral("late.ogg"));
        QVERIFY(write(take, QByteArrayLiteral("OggS")));
        Q_EMIT recorder->ready(take, QStringLiteral("audio/ogg"), 1200, {});
        QVERIFY(sent(QStringLiteral("late.ogg")));
        QVERIFY(app.voiceOwner().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!pane, 5000);

        // One that was not sent ends with its pane.
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_VERIFY_WITH_TIMEOUT(app.panes()->paneForRoom(kRoomB), 3000);
        pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"), pane));
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        QVERIFY(app.voiceOwner().isEmpty());
    }

    void quittingWaitsForAMessageStillInPreparation()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("quit.mp4"));
        {
            QFile file(clip);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(QByteArray::fromHex(
                "000000206674797069736f6d0000020069736f6d69736f32617663316d703431"));
        }
        AttachmentQueueModel *tray = app.primaryPane()->composer()->attachments();
        QString tag;
        tray->setPosterRequestHook(
            [&tag](const QString &asked, const QString &) { tag = asked; });
        app.primaryPane()->composer()->addAttachment(QUrl::fromLocalFile(clip));
        QVERIFY(!tag.isEmpty());
        app.primaryPane()->composer()->send();
        const auto sent = [&] {
            const auto events = mock->timeline(kRoomA);
            return std::any_of(events.cbegin(), events.cend(),
                               [](const TimelineEvent &event) {
                                   return event.body == QLatin1String("quit.mp4");
                               });
        };
        QVERIFY(!sent());
        QTimer::singleShot(150, tray, [tray, &tag] {
            tray->applyPoster(tag, {}, {}, {}, 1000);
        });
        QElapsedTimer quit;
        quit.start();
        app.prepareForShutdown();
        QVERIFY2(sent(), "quitting dropped a message that was already sent");
        QVERIFY(quit.elapsed() < 5000);
    }

    void anAccountSwitchWaitsUntilASentFileIsStored()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("switch.mp4");
        QVERIFY(sendVideoStillPreparing(app, name));

        app.switchToAccount(kBob);
        QVERIFY2(app.accountSwitchWaiting(),
                 "the switch dropped a file that was already sent");
        QVERIFY(!app.accountSwitching());
        QTest::qWait(200);
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        finishPreparing(app);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QVERIFY(!app.accountSwitchWaiting());
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void severalSwitchesDuringPreparationEndOnTheLast()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("several.mp4");
        QVERIFY(sendVideoStillPreparing(app, name));

        app.switchToAccount(kBob);
        app.switchToAccount(kCarol);
        QVERIFY(app.accountSwitchWaiting());
        finishPreparing(app);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kCarol, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QTest::qWait(200);
        QCOMPARE(app.auth()->currentUserId(), kCarol);
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void steppingBackDuringPreparationStaysOnTheAccount()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("back.mp4");
        QVERIFY(sendVideoStillPreparing(app, name));

        QVERIFY(app.switchToAdjacentAccount(false));
        QVERIFY(app.accountSwitchWaiting());
        QVERIFY(app.switchToAdjacentAccount(true));
        QVERIFY(!app.accountSwitchWaiting());
        QCOMPARE(app.primaryPane()->composer()->attachments()->rowCount(), 1);
        finishPreparing(app);
        QTest::qWait(300);
        QVERIFY(!app.accountSwitching());
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void aNotificationReplyDuringPreparationIsSentByItsAccount()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("reply.mp4");
        const QString reply = QStringLiteral("reply during preparation");
        QVERIFY(sendVideoStillPreparing(app, name));

        Q_EMIT app.notificationsForTest()->replyRequested(kBob, kRoomB,
                                                          QString(), reply);
        QVERIFY(app.accountSwitchWaiting());
        QVERIFY(sendersOf(mock, reply).isEmpty());
        finishPreparing(app);
        QTRY_COMPARE_WITH_TIMEOUT(sendersOf(mock, reply), QStringList{ kBob },
                                  8000);
        QCOMPARE(app.auth()->currentUserId(), kBob);
        QTest::qWait(200);
        QCOMPARE(sendersOf(mock, reply).size(), 1);
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void aQueuedSwitchWaitsForTheReplyOfTheAccountBeforeIt_data()
    {
        QTest::addColumn<bool>("roomsArrive");
        QTest::newRow("rooms arrive") << true;
        QTest::newRow("rooms never arrive") << false;
    }

    void aQueuedSwitchWaitsForTheReplyOfTheAccountBeforeIt()
    {
        QFETCH(bool, roomsArrive);
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.settings()->setNotificationsEnabled(true);
        app.setParkedOpenTimeoutMsForTest(roomsArrive ? 30000 : 3000);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();
        const QString name = QStringLiteral("queued.mp4");
        const QString reply = QStringLiteral("reply before the queued switch");
        QVERIFY(sendVideoStillPreparing(app, name));

        Q_EMIT notices->replyRequested(kBob, kRoomB, QString(), reply);
        QVERIFY(app.accountSwitchWaiting());
        app.switchToAccount(kCarol);
        QCOMPARE(app.accountSwitchTarget(), kCarol);
        mock->removeRoomForTest(kRoomB);
        finishPreparing(app);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 2500);
        QTRY_VERIFY(!app.accountSwitching());
        QTest::qWait(200);
        QVERIFY2(app.auth()->currentUserId() == kBob,
                 "the queued switch left before the reply could be sent");
        QVERIFY(app.accountSwitchWaiting());
        QCOMPARE(app.accountSwitchTarget(), kCarol);
        QVERIFY(sendersOf(mock, reply).isEmpty());

        if (roomsArrive)
            mock->addRoomForTest(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kCarol, 8000);
        QVERIFY(!app.accountSwitchWaiting());
        QCOMPARE(sendersOf(mock, reply),
                 roomsArrive ? QStringList{ kBob } : QStringList{});
        QCOMPARE(notices->genericNoticeCountForTest(),
                 before + (roomsArrive ? 0 : 1));
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void choosingTheAccountInFrontEndsTheWait()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.settings()->setNotificationsEnabled(true);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();
        const QString name = QStringLiteral("stay.mp4");
        const QString reply = QStringLiteral("reply taken back");
        QVERIFY(sendVideoStillPreparing(app, name));

        Q_EMIT notices->replyRequested(kBob, kRoomB, QString(), reply);
        QVERIFY(app.accountSwitchWaiting());
        app.switchToAccount(kAlice);
        QVERIFY(!app.accountSwitchWaiting());
        QCOMPARE(notices->genericNoticeCountForTest(), before + 1);
        finishPreparing(app);
        QTest::qWait(300);
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
        QVERIFY(sendersOf(mock, reply).isEmpty());
    }

    void leavingOneMessageBehindDoesNotCoverALaterOne()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString first = QStringLiteral("first.mp4");
        const QString second = QStringLiteral("second.mp4");
        QVERIFY(sendVideoStillPreparing(app, first));
        app.setSwitchWaitMsForTest(50);
        app.switchToAccount(kBob);
        QTRY_VERIFY(!app.accountSwitchWaiting());
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        finishPreparing(app);
        QTRY_VERIFY(!app.primaryPane()->composer()->hasUnstoredSends());

        QVERIFY(sendVideoStillPreparing(app, second));
        app.setSwitchWaitMsForTest(5000);
        app.switchToAccount(kBob);
        QVERIFY2(app.accountSwitchWaiting(),
                 "the warning about one file covered another");
        finishPreparing(app);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 5000);
        QCOMPARE(sendersOf(mock, first), QStringList{ kAlice });
        QCOMPARE(sendersOf(mock, second), QStringList{ kAlice });
    }

    void startingASignInEndsTheWait()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        QVERIFY(sendVideoStillPreparing(app, QStringLiteral("signin.mp4")));
        app.switchToAccount(kBob);
        QVERIFY(app.accountSwitchWaiting());
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("dave"), QStringLiteral("unused"));
        QVERIFY(app.auth()->isLoggingIn());
        QVERIFY(!app.accountSwitchWaiting());
    }

    void aSwitchIsRefusedWhilePreparationTakesTooLong()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("slow.mp4");
        const QString reply = QStringLiteral("reply behind a slow file");
        QVERIFY(sendVideoStillPreparing(app, name));
        app.setSwitchWaitMsForTest(150);
        app.settings()->setNotificationsEnabled(true);
        QSignalSpy errors(&app, &AppController::errorReported);
        const auto refusals = [&errors] {
            int count = 0;
            for (const QList<QVariant> &arguments : errors) {
                if (arguments.at(0).toString().contains(
                        QLatin1String("still being prepared")))
                    ++count;
            }
            return count;
        };

        app.switchToAccount(kBob);
        QTRY_VERIFY(!app.accountSwitchWaiting());
        QVERIFY(!app.accountSwitching());
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        QCOMPARE(refusals(), 1);
        AttachmentQueueModel *tray =
            app.primaryPane()->composer()->attachments();
        QCOMPARE(tray->rowCount(), 1);

        // Only the user may leave the file behind, never a notification.
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();
        Q_EMIT notices->replyRequested(kBob, kRoomB, QString(), reply);
        QVERIFY(app.accountSwitchWaiting());
        QTRY_COMPARE(notices->genericNoticeCountForTest(), before + 1);
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        QCOMPARE(refusals(), 2);
        QCOMPARE(tray->rowCount(), 1);

        app.switchToAccount(kBob);
        QVERIFY(!app.accountSwitchWaiting());
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 5000);
        finishPreparing(app);
        QTest::qWait(100);
        QVERIFY(sendersOf(mock, name).isEmpty());
        QVERIFY(sendersOf(mock, reply).isEmpty());
    }

    void signingOutDuringPreparationDropsTheFileAndTheSwitch()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("signout.mp4");
        QVERIFY(sendVideoStillPreparing(app, name));
        AttachmentQueueModel *tray =
            app.primaryPane()->composer()->attachments();
        const QString copy = tray->entries().constFirst().artifactPath;
        QVERIFY(QFile::exists(copy));

        app.switchToAccount(kBob);
        QVERIFY(app.accountSwitchWaiting());
        QSignalSpy loggedOut(mock, &MatrixClient::loggedOut);
        app.auth()->logout();
        QVERIFY(!app.accountSwitchWaiting());
        QTRY_COMPARE_WITH_TIMEOUT(loggedOut.count(), 1, 8000);
        QCOMPARE(tray->rowCount(), 0);
        QTRY_VERIFY(!QFile::exists(copy));
        finishPreparing(app);
        QTest::qWait(200);
        QVERIFY(sendersOf(mock, name).isEmpty());
    }

    void removingTheAccountASwitchWaitsForEndsTheWait()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccounts(app);
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("removed.mp4");
        QVERIFY(sendVideoStillPreparing(app, name));
        app.switchToAccount(kBob);
        QVERIFY(app.accountSwitchWaiting());
        app.removeAccount(kBob);
        QVERIFY(!app.accountSwitchWaiting());
        finishPreparing(app);
        QTest::qWait(300);
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void aFileSentWhileALiveAccountIsReleasedIsNotLost()
    {
        ScriptedLabsBridge bridge;
        BridgeScope bridgeScope(&bridge);
        LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        QVERIFY(startLiveAccounts(app, bridge, { kBob }));
        bridge.setStoreHeldForever(kBob, true);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString name = QStringLiteral("released.mp4");

        app.switchToAccount(kBob);
        QVERIFY(!app.accountSwitchWaiting());
        QVERIFY(app.liveAccountsStepsForTest().contains(
            QStringLiteral("switch:release ") + kBob));
        QVERIFY(sendVideoStillPreparing(app, name));
        app.setSwitchWaitMsForTest(20000);
        bridge.setStoreHeldForever(kBob, false);
        QTRY_VERIFY_WITH_TIMEOUT(app.accountSwitchWaiting(), 20000);
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        finishPreparing(app);
        QTRY_COMPARE_WITH_TIMEOUT(app.auth()->currentUserId(), kBob, 40000);
        QCOMPARE(sendersOf(mock, name), QStringList{ kAlice });
    }

    void signingOutSendsAHeldMessageFirst()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        MessageComposer *composer = app.primaryPane()->composer();
        composer->setUndoSendSeconds(15);
        composer->setText(QStringLiteral("held at sign-out"));
        composer->send();
        QVERIFY(composer->undoPending());

        QSignalSpy loggedOut(mock, &MatrixClient::loggedOut);
        app.auth()->logout();
        QVERIFY(!composer->undoPending());
        QCOMPARE(loggedOut.count(), 0);
        const auto events = mock->timeline(kRoomA);
        QVERIFY(std::any_of(events.cbegin(), events.cend(),
                            [](const TimelineEvent &event) {
                                return event.body
                                    == QLatin1String("held at sign-out");
                            }));
        QTRY_COMPARE_WITH_TIMEOUT(loggedOut.count(), 1, 8000);
    }

    void primaryVoiceRecordingCancelsOnSignOutAndNeverCrossesAccounts()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        auto owned = std::make_unique<SilentRecorder>();
        SilentRecorder *recorder = owned.get();
        app.setVoiceRecorderForTest(std::move(owned));
        app.setCurrentRoomId(kRoomA);

        QVERIFY(app.startVoiceRecording(QStringLiteral("room"),
                                        app.primaryPane()));
        app.primaryPane()->composer()->reserveVoicePlace();
        QSignalSpy loggedOut(mock, &MatrixClient::loggedOut);
        app.auth()->logout();
        QTRY_COMPARE_WITH_TIMEOUT(loggedOut.count(), 1, 5000);
        QVERIFY(app.voiceOwner().isEmpty());
        QVERIFY(!app.voiceOwnerPane());
        QVERIFY(!app.primaryPane()->composer()->voicePlaceReserved());
        QVERIFY(recorder->cancelCalls >= 1);

        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        recorder->ownedDir = dir.path();
        const QString clip = dir.filePath(QStringLiteral("alice.ogg"));
        {
            QFile file(clip);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(QByteArrayLiteral("OggS")), qint64(4));
        }
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"),
                                        app.primaryPane()));
        app.primaryPane()->composer()->reserveVoicePlace();
        const int cancelsBefore = recorder->cancelCalls;

        // Saving a session also makes it the active one.
        app.settings()->saveSession(kHsTwo, kBob, QStringLiteral("BOBDEV"),
                                    QStringLiteral("bob-token"));
        app.settings()->setActiveAccountUserId(kAlice);
        app.setSwitchWaitMsForTest(50);
        app.switchToAccount(kBob);
        QVERIFY2(app.accountSwitchWaiting(),
                 "a recording already sent was dropped by the switch");
        QTRY_VERIFY(!app.accountSwitchWaiting());
        QCOMPARE(app.auth()->currentUserId(), kAlice);
        QVERIFY(signIn(app, kBob));
        app.setCurrentRoomId(kRoomB);
        QCOMPARE(app.primaryPane()->roomId(), kRoomB);
        QVERIFY(app.voiceOwner().isEmpty());
        QVERIFY(!app.voiceOwnerPane());
        QVERIFY(recorder->cancelCalls > cancelsBefore);

        QVERIFY(!app.sendRecordedVoice(app.primaryPane(), QStringLiteral("room"),
                                       clip, QStringLiteral("audio/ogg"), 1200,
                                       {}));
        QVERIFY(!QFile::exists(clip));
        const auto eventsB = mock->timeline(kRoomB);
        QVERIFY(std::none_of(eventsB.cbegin(), eventsB.cend(),
                             [](const TimelineEvent &event) {
                                 return event.body == QLatin1String("alice.ogg");
                             }));

        const QString moved = dir.filePath(QStringLiteral("moved.ogg"));
        {
            QFile file(moved);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(QByteArrayLiteral("OggS")), qint64(4));
        }
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"),
                                        app.primaryPane()));
        app.keepVoiceForReview(moved);
        app.endVoiceRecording();
        app.setCurrentRoomId(kRoomA);
        QVERIFY(!app.sendRecordedVoice(app.primaryPane(), QStringLiteral("room"),
                                       moved, QStringLiteral("audio/ogg"), 1200,
                                       {}));
        QVERIFY(!QFile::exists(moved));
        const auto eventsA = mock->timeline(kRoomA);
        QVERIFY(std::none_of(eventsA.cbegin(), eventsA.cend(),
                             [](const TimelineEvent &event) {
                                 return event.body == QLatin1String("moved.ogg");
                             }));
    }

    void aRetiredPaneDoesNotTouchDraftsOrTyping()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        DraftStore *drafts = app.m_draftStore.get();
        QVERIFY(drafts);
        app.setCurrentRoomId(kRoomA);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // 1. A retired pane with an empty composer must not clear an active
        //    pane's draft when DraftStore emits aboutToReturnSend.
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QPointer<ConversationPane> pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QString tag;
        pane->composer()->attachments()->setPosterRequestHook(
            [&tag](const QString &asked, const QString &) { tag = asked; });
        const QString clip = dir.filePath(QStringLiteral("n3.mp4"));
        {
            QFile file(clip);
            QVERIFY(file.open(QIODevice::WriteOnly));
            const QByteArray mp4 = QByteArray::fromHex(
                "000000206674797069736f6d0000020069736f6d69736f32617663316d703431");
            QCOMPARE(file.write(mp4), qint64(mp4.size()));
        }
        pane->composer()->addAttachment(QUrl::fromLocalFile(clip));
        QVERIFY(!tag.isEmpty());
        pane->composer()->send();
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(pane);

        app.setCurrentRoomId(kRoomB);
        QCOMPARE(app.primaryPane()->roomId(), kRoomB);
        const quint64 sendId = drafts->noteSent(
            kRoomB, kRoomB,
            QVariantMap{{QStringLiteral("text"), QStringLiteral("refused")}});
        QVERIFY(sendId != 0);
        app.primaryPane()->composer()->setText(QStringLiteral("follow-up"));
        Q_EMIT mock->textSendFailed(sendId);
        QTRY_COMPARE_WITH_TIMEOUT(app.primaryPane()->composer()->text(),
                                  QStringLiteral("refused\n\nfollow-up"), 3000);
        pane->composer()->attachments()->applyPoster(tag, {}, {}, {}, 1000);
        QTRY_VERIFY_WITH_TIMEOUT(!pane, 5000);

        // 2. Pending debounced text is saved on close and the retired pane's
        //    debounce timer does not overwrite a newer draft.
        app.workspaces()->openInNewPane(kRoomC);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        pane = app.panes()->paneForRoom(kRoomC);
        QVERIFY(pane);
        pane->composer()->setText(QStringLiteral("never lose this"));
        pane->composer()->reserveVoicePlace();
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(pane);
        QCOMPARE(drafts->load(kRoomC).value(QStringLiteral("text")).toString(),
                 QStringLiteral("never lose this"));
        drafts->save(kRoomC, kRoomC,
                     QVariantMap{{QStringLiteral("text"),
                                  QStringLiteral("newer draft")}});
        QTest::qWait(1200);
        QCOMPARE(drafts->load(kRoomC).value(QStringLiteral("text")).toString(),
                 QStringLiteral("newer draft"));
        pane->composer()->releaseVoicePlace();
        QTRY_VERIFY_WITH_TIMEOUT(!pane, 5000);

        // 3. A retired pane stops typing immediately and sends no refreshes.
        TypingClient typingClient;
        typingClient.login(kHsOne, QStringLiteral("alice"),
                           QStringLiteral("pw"));
        QTRY_VERIFY_WITH_TIMEOUT(typingClient.isLoggedIn(), 3000);
        ConversationPane primary;
        primary.timeline()->setClient(&typingClient);
        primary.composer()->setClient(&typingClient);
        primary.thread()->setClient(&typingClient);
        PaneManager panes;
        panes.setPrimaryPane(&primary);
        panes.setClient(&typingClient);
        panes.setPaneFactory([&typingClient](const QString &id) {
            auto *extra = new ConversationPane();
            extra->setPaneId(id);
            extra->timeline()->setClient(&typingClient);
            extra->composer()->setClient(&typingClient);
            extra->thread()->setClient(&typingClient);
            return extra;
        });
        WorkspaceSet::Workspace two;
        two.focus = QStringLiteral("p2");
        WorkspaceSet::PaneRecord r1;
        r1.id = QStringLiteral("p1");
        r1.room = kRoomA;
        r1.size = 0.5;
        WorkspaceSet::PaneRecord r2;
        r2.id = QStringLiteral("p2");
        r2.room = kRoomB;
        r2.size = 0.5;
        two.panes = {r1, r2};
        panes.applyWorkspace(two);

        QPointer<ConversationPane> retired =
            panes.paneForId(QStringLiteral("p2"));
        QVERIFY(retired);
        retired->composer()->setTypingNotificationsEnabled(true);
        retired->composer()->setText(QStringLiteral("typing before close"));
        QCOMPARE(typingClient.typingCalls.size(), 1);
        QCOMPARE(typingClient.typingCalls.last(), qMakePair(kRoomB, true));
        retired->composer()->reserveVoicePlace();

        WorkspaceSet::Workspace one;
        one.focus = QStringLiteral("p1");
        one.panes = {r1};
        panes.applyWorkspace(one);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(retired);
        QCOMPARE(typingClient.typingCalls.size(), 2);
        QCOMPARE(typingClient.typingCalls.last(), qMakePair(kRoomB, false));
        QTest::qWait(3300);
        QCOMPARE(typingClient.typingCalls.size(), 2);
        retired->composer()->releaseVoicePlace();
        QTRY_VERIFY_WITH_TIMEOUT(!retired, 3000);
    }

    void retiredPanesCleanVoiceFilesAndDetachOnClientChange()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto writeTake = [&dir](const QString &name) {
            const QString path = dir.filePath(name);
            QFile file(path);
            if (file.open(QIODevice::WriteOnly)) {
                file.write(QByteArrayLiteral("OggS"));
                file.close();
            }
            return path;
        };

        SlowThreadVoiceClient client;
        client.login(kHsOne, QStringLiteral("alice"), QStringLiteral("pw"));
        QTRY_VERIFY_WITH_TIMEOUT(client.isLoggedIn(), 3000);
        const QString rootA = firstThreadRoot(&client, kRoomA);
        const QString rootB = firstThreadRoot(&client, kRoomB);
        QVERIFY(!rootA.isEmpty() && !rootB.isEmpty());

        // 1. Destroying a ThreadController or MessageComposer removes any
        //    unresolved voice temp files in m_voiceOps.
        const QString threadDestroyClip =
            writeTake(QStringLiteral("thread-destroy.ogg"));
        const QString roomDestroyClip =
            writeTake(QStringLiteral("room-destroy.ogg"));
        QVERIFY(QFile::exists(threadDestroyClip));
        QVERIFY(QFile::exists(roomDestroyClip));
        {
            ThreadController thread;
            thread.setClient(&client);
            thread.openThread(kRoomA, rootA);
            QTRY_COMPARE_WITH_TIMEOUT(thread.state(), ThreadController::Ready,
                                      3000);
            thread.sendVoiceMessage(threadDestroyClip,
                                    QStringLiteral("audio/ogg"), 1200, {});
            QVERIFY(thread.hasUnfinishedSends());
        }
        client.closeThreadView(kRoomA, rootA);
        QVERIFY(!QFile::exists(threadDestroyClip));
        {
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(kRoomB);
            composer.sendVoiceMessage(roomDestroyClip,
                                      QStringLiteral("audio/ogg"), 1200, {});
            QVERIFY(composer.hasUnfinishedSends());
        }
        QVERIFY(!QFile::exists(roomDestroyClip));

        // 2. A retired pane with an in-flight thread voice op stays alive past
        //    the 500 ms sweep until settled, and setClient(nullptr) sweeps it,
        //    detaches the client immediately, and removes the temp file.
        ConversationPane primary;
        primary.timeline()->setClient(&client);
        primary.composer()->setClient(&client);
        primary.thread()->setClient(&client);
        PaneManager panes;
        panes.setPrimaryPane(&primary);
        panes.setClient(&client);
        panes.setPaneFactory([&client](const QString &id) {
            auto *extra = new ConversationPane();
            extra->setPaneId(id);
            extra->timeline()->setClient(&client);
            extra->composer()->setClient(&client);
            extra->thread()->setClient(&client);
            return extra;
        });

        WorkspaceSet::PaneRecord r1;
        r1.id = QStringLiteral("p1");
        r1.room = kRoomA;
        r1.size = 0.5;
        WorkspaceSet::PaneRecord r2;
        r2.id = QStringLiteral("p2");
        r2.room = kRoomB;
        r2.size = 0.5;
        WorkspaceSet::Workspace two;
        two.focus = QStringLiteral("p2");
        two.panes = {r1, r2};
        WorkspaceSet::Workspace one;
        one.focus = QStringLiteral("p1");
        one.panes = {r1};

        panes.applyWorkspace(two);
        QPointer<ConversationPane> retired =
            panes.paneForId(QStringLiteral("p2"));
        QVERIFY(retired);
        retired->thread()->openThread(kRoomB, rootB);
        QTRY_COMPARE_WITH_TIMEOUT(retired->thread()->state(),
                                  ThreadController::Ready, 3000);
        retired->thread()->reserveVoicePlace();
        panes.applyWorkspace(one);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(retired);

        const QString retiredThreadClip =
            writeTake(QStringLiteral("retired-thread.ogg"));
        QVERIFY(QFile::exists(retiredThreadClip));
        retired->thread()->sendVoiceMessage(retiredThreadClip,
                                            QStringLiteral("audio/ogg"), 1200,
                                            {});
        QVERIFY(retired->thread()->hasUnfinishedSends());
        QTest::qWait(700);
        QVERIFY(retired);

        panes.setClient(nullptr);
        QVERIFY(!retired->composer()->attachmentsSupported());
        QVERIFY(!retired->thread()->supported());
        QVERIFY(!QFile::exists(retiredThreadClip));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!retired);

        // 3. clearForAccountSwitch() also detaches already-retired panes and
        //    removes their voice temp files before deferred deletion.
        panes.setClient(&client);
        panes.applyWorkspace(two);
        retired = panes.paneForId(QStringLiteral("p2"));
        QVERIFY(retired);
        const QString retiredRoomClip =
            writeTake(QStringLiteral("retired-room.ogg"));
        QVERIFY(QFile::exists(retiredRoomClip));
        retired->composer()->sendVoiceMessage(retiredRoomClip,
                                              QStringLiteral("audio/ogg"),
                                              1200, {});
        panes.applyWorkspace(one);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(retired);

        panes.clearForAccountSwitch();
        QVERIFY(!retired->composer()->attachmentsSupported());
        QVERIFY(!retired->thread()->supported());
        QVERIFY(!QFile::exists(retiredRoomClip));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!retired);
    }

    void aRecordingSurvivesAThreadChoiceAndAThreadError()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        const QString root = firstThreadRoot(mock, kRoomA);
        QVERIFY(!root.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto owned = std::make_unique<SilentRecorder>();
        SilentRecorder *recorder = owned.get();
        recorder->ownedDir = dir.path();
        app.setVoiceRecorderForTest(std::move(owned));
        const auto take = [&dir](const QString &name) {
            const QString path = dir.filePath(name);
            QFile file(path);
            return file.open(QIODevice::WriteOnly)
                    && file.write(QByteArrayLiteral("OggS")) == 4
                ? path : QString();
        };

        // The thread picked while recording is where Send puts it.
        ConversationPane *pane = app.primaryPane();
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"), pane));
        pane->composer()->setThreadTargetRootId(root);
        QCOMPARE(app.voiceOwner(), QStringLiteral("room"));
        QCOMPARE(recorder->cancelCalls, 0);
        pane->composer()->reserveVoicePlace();
        QCOMPARE(pane->composer()->voiceTargetThreadRootId(), root);
        QVERIFY(app.sendRecordedVoice(pane, QStringLiteral("room"),
                                      take(QStringLiteral("picked.ogg")),
                                      QStringLiteral("audio/ogg"), 1200, {}));
        pane->composer()->setThreadTargetRootId(QString());

        // An error of the same thread keeps it; leaving the thread does not.
        ThreadController *thread = pane->thread();
        thread->openThread(kRoomA, root);
        QTRY_COMPARE_WITH_TIMEOUT(thread->state(), ThreadController::Ready, 3000);
        QVERIFY(app.startVoiceRecording(QStringLiteral("thread"), pane));
        Q_EMIT mock->threadTimelineFailed(kRoomA, root, QStringLiteral("network"));
        QCOMPARE(thread->state(), ThreadController::Failed);
        QCOMPARE(app.voiceOwner(), QStringLiteral("thread"));
        QCOMPARE(recorder->cancelCalls, 0);
        thread->close();
        QVERIFY(app.voiceOwner().isEmpty());
        QCOMPARE(recorder->cancelCalls, 1);
    }

    void voiceRejectionOnlyDeletesRecorderOwnedFiles()
    {
        AppController app(AppController::MockBackend, false,
                          inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);

        QTemporaryDir recorderDir;
        QTemporaryDir foreignDir;
        QVERIFY(recorderDir.isValid() && foreignDir.isValid());
        const auto writeFile = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly)
                && file.write(QByteArrayLiteral("OggS")) == 4;
        };

        auto owned = std::make_unique<SilentRecorder>();
        SilentRecorder *recorder = owned.get();
        recorder->ownedDir = recorderDir.path();
        app.setVoiceRecorderForTest(std::move(owned));

        // 1. Mismatched sendRecordedVoice deletes recorder-owned files and
        //    never touches an arbitrary foreign path.
        const QString foreign =
            foreignDir.filePath(QStringLiteral("keep-me.txt"));
        const QString ownedClip =
            recorderDir.filePath(QStringLiteral("owned.ogg"));
        QVERIFY(writeFile(foreign));
        QVERIFY(writeFile(ownedClip));
        QVERIFY(!app.sendRecordedVoice(app.primaryPane(), QStringLiteral("room"),
                                       foreign, QStringLiteral("audio/ogg"),
                                       1200, {}));
        QVERIFY(QFile::exists(foreign));
        QVERIFY(!app.sendRecordedVoice(app.primaryPane(), QStringLiteral("room"),
                                       ownedClip, QStringLiteral("audio/ogg"),
                                       1200, {}));
        QVERIFY(!QFile::exists(ownedClip));

        // 2. A file owned by a recorder before it was replaced or reset is
        //    still removed on rejection, while foreign files stay untouched.
        const QString afterReset =
            recorderDir.filePath(QStringLiteral("after-reset.ogg"));
        QVERIFY(writeFile(afterReset));
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"),
                                        app.primaryPane()));
        app.keepVoiceForReview(afterReset);
        app.endVoiceRecording();
        app.setVoiceRecorderForTest(nullptr);
        QVERIFY(!app.sendRecordedVoice(app.primaryPane(), QStringLiteral("room"),
                                       afterReset, QStringLiteral("audio/ogg"),
                                       1200, {}));
        QVERIFY(!QFile::exists(afterReset));
        QVERIFY(!app.sendRecordedVoice(app.primaryPane(), QStringLiteral("room"),
                                       foreign, QStringLiteral("audio/ogg"),
                                       1200, {}));
        QVERIFY(QFile::exists(foreign));

        // 3. Retired-pane recovered() removes recorder-owned takes and leaves
        //    foreign paths alone.
        auto second = std::make_unique<SilentRecorder>();
        SilentRecorder *secondRec = second.get();
        secondRec->ownedDir = recorderDir.path();
        app.setVoiceRecorderForTest(std::move(second));

        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QPointer<ConversationPane> pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"), pane));
        pane->composer()->reserveVoicePlace();
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        Q_EMIT secondRec->recovered(foreign, QStringLiteral("audio/ogg"), 1200,
                                    {}, QStringLiteral("disconnect"));
        QVERIFY(QFile::exists(foreign));
        QTRY_VERIFY_WITH_TIMEOUT(!pane, 5000);

        const QString recoveredOwned =
            recorderDir.filePath(QStringLiteral("recovered.ogg"));
        QVERIFY(writeFile(recoveredOwned));
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        pane = app.panes()->paneForRoom(kRoomB);
        QVERIFY(pane);
        QVERIFY(app.startVoiceRecording(QStringLiteral("room"), pane));
        pane->composer()->reserveVoicePlace();
        QVERIFY(app.workspaces()->closePane(pane->paneId()));
        Q_EMIT secondRec->recovered(recoveredOwned, QStringLiteral("audio/ogg"),
                                    1200, {}, QStringLiteral("disconnect"));
        QVERIFY(!QFile::exists(recoveredOwned));
        QTRY_VERIFY_WITH_TIMEOUT(!pane, 5000);
    }

private:
    static void saveAccounts(AppController &app)
    {
        auto *settings = app.settings();
        settings->saveSession(kHsTwo, kBob, QStringLiteral("BOBDEV"),
                              QStringLiteral("bob-token"));
        settings->saveSession(kHsThree, kCarol, QStringLiteral("CAROLDEV"),
                              QStringLiteral("carol-token"));
        settings->saveSession(kHsOne, kAlice, QStringLiteral("ALICEDEV"),
                              QStringLiteral("alice-token"));
    }

    // Sends a video from the open room that waits for its poster until
    // finishPreparing().
    bool sendVideoStillPreparing(AppController &app, const QString &name)
    {
        app.setCurrentRoomId(kRoomA);
        const QString clip = m_media.filePath(name);
        QFile file(clip);
        if (!file.open(QIODevice::WriteOnly))
            return false;
        file.write(QByteArray::fromHex(
            "000000206674797069736f6d0000020069736f6d69736f32617663316d703431"));
        file.close();
        MessageComposer *composer = app.primaryPane()->composer();
        m_posterTag.clear();
        composer->attachments()->setPosterRequestHook(
            [this](const QString &asked, const QString &) {
                m_posterTag = asked;
            });
        composer->addAttachment(QUrl::fromLocalFile(clip));
        if (m_posterTag.isEmpty())
            return false;
        composer->send();
        return composer->hasUnstoredSends();
    }

    void finishPreparing(AppController &app)
    {
        app.primaryPane()->composer()->attachments()->applyPoster(
            m_posterTag, {}, {}, {}, 1000);
    }

    static QStringList sendersOf(MockMatrixClient *mock, const QString &body)
    {
        QStringList senders;
        for (const TimelineEvent &event : mock->timeline(kRoomA)
                                              + mock->timeline(kRoomB)) {
            if (event.body == body)
                senders << event.sender;
        }
        return senders;
    }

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
    QTemporaryDir m_media;
    QString m_posterTag;
};

QTEST_MAIN(PaneManagerTest)
#include "PaneManagerTest.moc"
