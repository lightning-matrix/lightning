#include "support/LabsAppHarness.h"

#include "app/AppController.h"
#include "app/ConversationPane.h"
#include "matrix/MockMatrixClient.h"
#include "models/PaginationController.h"
#include "models/ScrollAnchorStore.h"

#include <QSettings>
#include <QtNumeric>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace labstest;

namespace {
const QString kRoomA = QStringLiteral("!general:mock.local");
const QString kRoomB = QStringLiteral("!devs:mock.local");

class AnchorClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override {}
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override
    { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override
    { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override
    { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
};
}

class ConversationPaneTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        isolateSettings(m_configHome.path(), m_dataHome.path(),
                        "conversation-pane-test");
    }

    void init() { clearSettings(); }

    void aliasesResolveToTheFocusedPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(app.focusedPane());
        QVERIFY(app.focusedPane() == app.primaryPane());
        ConversationPane *pane = app.focusedPane();
        QCOMPARE(pane->paneId(), QStringLiteral("p1"));
        QVERIFY(pane->isVisible());
        QCOMPARE(pane->roomId(), QString());
        QCOMPARE(pane->threadRootId(), QString());
        QVERIFY(app.timeline() == pane->timeline());
        QVERIFY(app.timelineView() == pane->timelineView());
        QVERIFY(app.composer() == pane->composer());
        QVERIFY(app.richComposer() == pane->richComposer());
        QVERIFY(app.mentionSuggestions() == pane->mentionSuggestions());
        QVERIFY(app.pagination() == pane->pagination());
        QVERIFY(app.readReceipts() == pane->readReceipts());
        QVERIFY(app.timelineScroll() == pane->timelineScroll());
        QVERIFY(app.threadScroll() == pane->threadScroll());
        QVERIFY(app.thread() == pane->thread());
        QVERIFY(app.pinned() == pane->pinned());
        QVERIFY(app.openRoomPermissions() == pane->openRoomPermissions());
    }

    void settingTheCurrentRoomRetargetsThePrimaryPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(app.currentRoomId().isEmpty());
        QSignalSpy changed(&app, &AppController::currentRoomIdChanged);
        app.setCurrentRoomId(kRoomA);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(app.currentRoomId(), kRoomA);
        QCOMPARE(app.primaryPane()->roomId(), kRoomA);
        QCOMPARE(app.primaryPane()->threadRootId(), QString());
        QCOMPARE(app.timeline()->roomId(), kRoomA);
        QCOMPARE(app.composer()->roomId(), kRoomA);
        QCOMPARE(app.pagination()->roomId(), kRoomA);
        QCOMPARE(app.openRoomPermissions()->roomId(), kRoomA);
    }

    void backendLogoutClearsThePaneRoom()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        app.setCurrentRoomId(kRoomA);
        QCOMPARE(app.currentRoomId(), kRoomA);
        QCOMPARE(app.primaryPane()->roomId(), kRoomA);

        mock->logout();
        QCOMPARE(app.currentRoomId(), QString());
        QCOMPARE(app.primaryPane()->roomId(), QString());
    }

    void roomSwitchCallOrderIsUnchanged()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setEventContextEnabled(true);
        app.setCurrentRoomId(kRoomA);

        QString threadRoot;
        QString contextEvent;
        for (const TimelineEvent &event : mock->timeline(kRoomA)) {
            if (threadRoot.isEmpty() && !event.threadRootId.isEmpty())
                threadRoot = event.threadRootId;
            if (contextEvent.isEmpty() && event.threadRootId.isEmpty())
                contextEvent = event.eventId;
        }
        QVERIFY(!threadRoot.isEmpty());
        QVERIFY(!contextEvent.isEmpty());

        app.showThread(kRoomA, threadRoot);
        app.thread()->openList(kRoomA);
        QVERIFY(app.eventContext()->open(kRoomA, contextEvent, qQNaN()));
        QVERIFY(app.thread()->active());
        QVERIFY(app.thread()->listOpen());
        QVERIFY(app.eventContext()->active());

        mock->clearClientRequestLogForTest();
        app.setCurrentRoomId(kRoomB);
        QCOMPARE(app.primaryPane()->roomId(), kRoomB);
        // Recorded on the base: thread list, thread, event context, then the
        // room-scoped requests, in this order.
        const QStringList expected{ QStringLiteral("closeThreadList"),
                                    QStringLiteral("closeThread"),
                                    QStringLiteral("closeEventContext"),
                                    QStringLiteral("requestRoomOwnPermissions"),
                                    QStringLiteral("requestRoomMembers"),
                                    QStringLiteral("roomBridges") };
        QCOMPARE(mock->clientRequestLogForTest(), expected);
    }

    void anchorStoreIsSharedAcrossControllers()
    {
        AnchorClient client;
        ScrollAnchorStore store;
        PaginationController first;
        PaginationController second;
        first.setAnchorStore(&store);
        second.setAnchorStore(&store);
        first.setClient(&client);
        second.setClient(&client);
        first.setRoomId(kRoomA);
        second.setRoomId(kRoomA);

        first.saveScrollAnchor(kRoomA, QStringLiteral("$anchor"), 12.5, false);
        QCOMPARE(store.anchors().size(), qsizetype(1));
        QVERIFY(second.hasHistoricalScrollAnchor(kRoomA));

        PaginationController alone;
        alone.setClient(&client);
        alone.setRoomId(kRoomA);
        alone.saveScrollAnchor(kRoomA, QStringLiteral("$solo"), 4.0, false);
        QVERIFY(alone.hasHistoricalScrollAnchor(kRoomA));
        QCOMPARE(store.anchors().size(), qsizetype(1));
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(ConversationPaneTest)
#include "ConversationPaneTest.moc"
