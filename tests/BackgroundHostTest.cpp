#include "accounts/BackgroundDrainer.h"
#include "accounts/BackgroundSessionHost.h"
#include "accounts/RevocationProofs.h"
#include "accounts/SessionPool.h"
#include "accounts/SessionScheduler.h"
#include "accounts/StoreOwnershipRegistry.h"
#include "app/SettingsManager.h"
#include "auth/AccountManager.h"
#include "matrix/RoomInfo.h"
#include "matrix/RoomUnreadRule.h"
#include "models/AccountActivityModel.h"
#include "models/UnifiedInboxModel.h"
#include "notifications/NotificationManager.h"
#include "storage/AppDataPaths.h"
#include "storage/InMemorySecretStore.h"
#include "support/FakeRustBridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

using lightning::accounts::BackgroundDrainer;
using lightning::accounts::BackgroundSessionHost;
using lightning::accounts::SessionPool;
using lightning::accounts::testing::FakeHandle;
using lightning::accounts::testing::FakeRustBridge;

namespace {

const QString kAlice = QStringLiteral("@alice:example.org");
const QString kBob = QStringLiteral("@bob:example.org");
const QString kHs = QStringLiteral("https://example.org");

constexpr int kHasUnread = 1, kMarkedUnread = 2, kThreadsOnly = 4, kMentionInThreads = 8,
              kEncrypted = 16, kEncryptionKnown = 32, kLowerBound = 64, kArchived = 128;

struct Seen {
    int unreadRooms = -1;
    int mentions = -1;
    int invites = -1;
    bool lowerBound = false;
};

Seen seenFor(const AccountActivityModel &model, const QString &uid)
{
    Seen out;
    for (int row = 0; row < model.rowCount(); ++row) {
        const QModelIndex index = model.index(row, 0);
        if (model.data(index, AccountActivityModel::UserIdRole).toString() != uid)
            continue;
        out.unreadRooms = model.data(index, AccountActivityModel::UnreadRoomsRole).toInt();
        out.mentions = model.data(index, AccountActivityModel::MentionCountRole).toInt();
        out.invites = model.data(index, AccountActivityModel::InvitesRole).toInt();
        out.lowerBound = model.data(index, AccountActivityModel::MentionsLowerBoundRole).toBool();
    }
    return out;
}

bool invokeMuteApi(QObject *target, const char *method, const QString &userId)
{
    return QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
                                     Q_ARG(QString, userId));
}

QJsonObject timelineEvent(const QString &roomId, const QString &eventId, const QString &sender,
                          bool highlight = false)
{
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("timeline_event")},
        {QStringLiteral("room_id"), roomId},
        {QStringLiteral("event"),
         QJsonObject{{QStringLiteral("event_id"), eventId},
                     {QStringLiteral("sender"), sender},
                     {QStringLiteral("msgtype"), QStringLiteral("text")},
                     {QStringLiteral("body"), QStringLiteral("fixture body")},
                     {QStringLiteral("timestamp_ms"), 1760000000000.0},
                     {QStringLiteral("push_notify"), true},
                     {QStringLiteral("push_highlight"), highlight}}},
        {QStringLiteral("bg"),
         QJsonObject{{QStringLiteral("reason"), highlight ? QStringLiteral("mention")
                                                          : QStringLiteral("push")},
                     {QStringLiteral("room_name"), QStringLiteral("Fixture room")},
                     {QStringLiteral("is_direct"), false},
                     {QStringLiteral("sender_display_name"), QStringLiteral("Carol")}}}};
}

QJsonObject undecryptableEvent(const QString &roomId, const QString &eventId,
                               bool highlight = true)
{
    QJsonObject payload =
        timelineEvent(roomId, eventId, QStringLiteral("@carol:example.org"), highlight);
    QJsonObject event = payload.value(QStringLiteral("event")).toObject();
    event.insert(QStringLiteral("undecryptable"), true);
    event.insert(QStringLiteral("body"), QString());
    payload.insert(QStringLiteral("event"), event);
    return payload;
}

QJsonObject decryptedEvent(const QString &roomId, const QString &eventId,
                           const QString &body, bool highlight = true)
{
    QJsonObject payload =
        timelineEvent(roomId, eventId, QStringLiteral("@carol:example.org"), highlight);
    payload.insert(QStringLiteral("type"), QStringLiteral("event_decrypted"));
    QJsonObject event = payload.value(QStringLiteral("event")).toObject();
    event.insert(QStringLiteral("body"), body);
    payload.insert(QStringLiteral("event"), event);
    return payload;
}

}

class BackgroundHostTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();
    void theSummaryIsTheForegroundRuleOverTheWholeCountsTable();
    void modesAreReadPerAccountNeverFromTheActiveOne();
    void anArchivedRoomFeedsNoBackgroundBadge();
    void thePolicyCarriesTheDotSettingAndTheActiveAccountRulesOnly();
    void aBackgroundEventGetsItsOwnAccountsContext();
    void aLateForwardedDecryptionIsANewCandidate();
    void theBacklogFloorIsTheLaterOfAppStartAndLastLiveAt();
    void theDrainStaysInsideItsBudgetAndRoundRobins();
    void aFloodLosesNothingAndBadgesKeepMoving();
    void theStickySessionStateDrivesTheHost();
    void queueCopiesOfStickyTypesAreCountedAndDropped();
    void aVerificationRequestRaisesOneLabelledCard();
    void aCancelledVerificationRequestDropsItsCard();
    void aHostRetiredMidTickShiftsNoOtherHost();
    void aBackgroundEventFeedsTheUnifiedInboxUnderItsOwnAccount();
    void inboxEditsRequireTheOriginalRoomAndSender();
    void caughtUpHistoryReachesTheInboxOnlyWhileItsRoomIsUnread();
    void aMutedSenderNotifiesNothingButStaysInTheInbox();
    void twoAccountsInTheSameRoomRedactIndependently();
    void aRetiredHostsLateEventCannotReachTheInbox();
    void aLateDecryptionReplacesTheInboxPlaceholderInPlace();
    void aLateDecryptionCannotRecreateARedactedInboxRow();
    void aLateDecryptionCannotRecreateARowAfterItsRoomIsRead();
    void aFirstDeliveryDecryptionStillFeedsTheInbox();
    void aRemovedUtdDecryptsAfterTheCacheEvictsIt();
    void anInboxRejectedUtdsDecryptedMentionFirstQualifies();
    void aRedactedUtdEditDecryptionLeavesTheOriginalPreview();
    void aRemovedUtdSurvivesOrdinaryRowEvictionsUntilItsDecryption();
    void aDecryptedMentionEditUpdatesItsOriginalRow();
    void aRemovedPlaceholderSurvivesUnrelatedRedactionChurn();
    void aRedactedAbsentUtdEditCannotApplyLater();
    void aCompletedDecryptionCannotDisplaceAStillPendingSuppression();
    void aDismissedExpiredUtDcannotDisplaceAStillPendingSuppression();
    void aDismissedPlaceholderSurvivesProducerWindowEviction();
    void aRoomReadDismissalSurvivesInFlightProducerEviction();
    void producerExpiryRetiresSuppressionButInFlightRemains();
    void aGatedDecryptionDropsOnlyItsInboxPlaceholder();
    void aRedactedInFlightEditSurvivesInvalidationChurn();

private:
    std::unique_ptr<BackgroundSessionHost> makeHost(const QString &uid, const QString &label,
                                                    NotificationManager *notifications = nullptr);
    FakeHandle *handleOf(const BackgroundSessionHost &host) const
    {
        return static_cast<FakeHandle *>(host.handle());
    }
    void setModeFor(const QString &uid, const QString &roomId, int mode);

    QTemporaryDir m_config;
    InMemorySecretStore m_secrets;
    std::unique_ptr<SettingsManager> m_settings;
    std::unique_ptr<AccountActivityModel> m_activity;
    UnifiedInboxModel *m_inbox = nullptr;
    std::unique_ptr<FakeRustBridge> m_fake;
    qint64 m_now = 0;
};

void BackgroundHostTest::initTestCase()
{
    QVERIFY(m_config.isValid());
    qputenv("XDG_CONFIG_HOME", m_config.path().toUtf8());
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/lightning-no-daemon");
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(QStringLiteral("background-host-test"));
}

void BackgroundHostTest::init()
{
    {
        QSettings wipe;
        wipe.clear();
        wipe.sync();
    }
    m_settings = std::make_unique<SettingsManager>();
    m_settings->setSecretStore(&m_secrets);
    m_settings->saveSession(kHs, kAlice, QStringLiteral("ALICEDEV"),
                            QStringLiteral("alice-token-fixture"));
    m_settings->saveSession(kHs, kBob, QStringLiteral("BOBDEV"),
                            QStringLiteral("bob-token-fixture"));
    m_activity = std::make_unique<AccountActivityModel>();
    m_inbox = new UnifiedInboxModel(m_activity.get());
    m_fake = std::make_unique<FakeRustBridge>();
    m_now = 0;
}

void BackgroundHostTest::cleanup()
{
    m_activity.reset();
    m_fake.reset();
    m_settings.reset();
}

void BackgroundHostTest::setModeFor(const QString &uid, const QString &roomId, int mode)
{
    const QString was = m_settings->activeAccountUserId();
    m_settings->setActiveAccountUserId(uid);
    m_settings->setRoomNotificationMode(roomId, mode);
    m_settings->setActiveAccountUserId(was);
}

std::unique_ptr<BackgroundSessionHost>
BackgroundHostTest::makeHost(const QString &uid, const QString &label,
                             NotificationManager *notifications)
{
    const QString store = m_config.filePath(QStringLiteral("stores/") + uid);
    void *handle = m_fake->createBackground(store, QByteArrayLiteral("{\"v\":1}"));
    BackgroundSessionHost::Deps deps;
    deps.api = m_fake.get();
    deps.settings = m_settings.get();
    deps.notifications = notifications;
    deps.activity = m_activity.get();
    deps.inbox = m_inbox;
    deps.monotonicMs = [this] { return m_now; };
    BackgroundSessionHost::Identity identity;
    identity.userId = uid;
    identity.deviceId = uid == kAlice ? QStringLiteral("ALICEDEV") : QStringLiteral("BOBDEV");
    identity.homeserver = kHs;
    identity.storePath = store;
    identity.slug = uid.mid(1, uid.indexOf(QLatin1Char(':')) - 1);
    identity.label = label;
    return std::make_unique<BackgroundSessionHost>(std::move(deps), identity, handle, 1, 0);
}

void BackgroundHostTest::theSummaryIsTheForegroundRuleOverTheWholeCountsTable()
{
    m_settings->setActiveAccountUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);

    QJsonArray counts;
    QHash<QString, int> modes;
    for (int i = 0; i < 260; ++i) {
        const QString room = QStringLiteral("!r%1:example.org").arg(i);
        int flags = kEncryptionKnown;
        int unread = 0;
        int highlight = 0;
        switch (i % 7) {
        case 0: unread = 3; flags |= kHasUnread; break;
        case 1: highlight = 2; unread = 2; flags |= kHasUnread | kEncrypted | kLowerBound; break;
        case 2: flags |= kMarkedUnread; break;
        case 3: flags |= kThreadsOnly | kMentionInThreads | kHasUnread; break;
        case 4: highlight = 1; unread = 1; flags |= kHasUnread; break;
        case 5: unread = 5; flags |= kHasUnread | kEncrypted; break;
        default: flags |= kHasUnread; break;
        }
        int mode = roomunread::kModeAllMessages;
        if (i % 10 == 0)
            mode = roomunread::kModeMute;
        else if (i % 11 == 0)
            mode = roomunread::kModeMentions;
        if (mode != roomunread::kModeAllMessages)
            setModeFor(kAlice, room, mode);
        modes.insert(room, mode);
        counts.append(QJsonArray{room, unread, highlight, flags});
    }

    int expectedRooms = 0;
    int expectedMentions = 0;
    bool expectedLowerBound = false;
    for (const QJsonValue &v : counts) {
        const QJsonArray t = v.toArray();
        RoomInfo r;
        r.id = t.at(0).toString();
        r.unreadCount = t.at(1).toInt();
        r.highlightCount = t.at(2).toInt();
        const int flags = t.at(3).toInt();
        r.hasUnreadMessages = flags & kHasUnread;
        r.markedUnread = flags & kMarkedUnread;
        r.unreadThreadsOnly = flags & kThreadsOnly;
        r.mentionInThreads = flags & kMentionInThreads;
        r.encrypted = flags & kEncrypted;
        r.encryptionKnown = flags & kEncryptionKnown;
        const int mode = roomunread::withDotPolicy(
            modes.value(r.id), roomunread::kUnreadDotNotifying, false);
        if (roomunread::countsAsUnread(r, mode)) {
            ++expectedRooms;
            expectedMentions += roomunread::mentionCount(r, mode);
            expectedLowerBound = expectedLowerBound || (flags & kLowerBound);
        }
    }
    QVERIFY2(expectedRooms > 200, "the fixture must exceed the old 200-row cap");

    QSignalSpy accountsChanged(m_settings.get(), &SettingsManager::accountsChanged);
    QSignalSpy dataChanged(m_activity.get(), &QAbstractItemModel::dataChanged);
    QSignalSpy reset(m_activity.get(), &QAbstractItemModel::modelReset);
    m_fake->setCounts(handleOf(*host), counts, 3, true);
    QVERIFY(host->drainOnce());

    const Seen seen = seenFor(*m_activity, kAlice);
    QCOMPARE(seen.unreadRooms, expectedRooms);
    QCOMPARE(seen.mentions, expectedMentions);
    QCOMPARE(seen.invites, 3);
    QCOMPARE(seen.lowerBound, expectedLowerBound);
    QCOMPARE(host->unreadRoomsForTest().size(), expectedRooms);
    QVERIFY(dataChanged.size() >= 1);
    for (const auto &args : dataChanged) {
        const QModelIndex top = args.at(0).value<QModelIndex>();
        const QModelIndex bottom = args.at(1).value<QModelIndex>();
        QCOMPARE(top.row(), bottom.row());
    }
    QCOMPARE(reset.size(), 0);
    QCOMPARE(accountsChanged.size(), 0);
    dataChanged.clear();
    m_fake->setCounts(handleOf(*host), counts, 3);
    host->drainOnce();
    QCOMPARE(dataChanged.size(), 0);
}

void BackgroundHostTest::thePolicyCarriesTheDotSettingAndTheActiveAccountRulesOnly()
{
    const QString loud = QStringLiteral("!policy-loud:example.org");
    const QString quiet = QStringLiteral("!policy-quiet:example.org");
    const auto restore = qScopeGuard([this, quiet] {
        m_settings->setUnreadDotMode(roomunread::kUnreadDotNotifying);
        m_settings->setAccountRulesQuiet({});
        setModeFor(kAlice, quiet, roomunread::kModeAllMessages);
    });
    setModeFor(kAlice, quiet, roomunread::kModeMute);
    m_settings->setActiveAccountUserId(kAlice);
    m_settings->setAccountRulesQuiet([](const QString &) { return true; });

    QCOMPARE(m_settings->roomUnreadPolicy(loud),
             roomunread::kModeAllMessages | roomunread::kDotNotifying
                 | roomunread::kAccountQuiet);
    QCOMPARE(m_settings->roomUnreadPolicy(quiet),
             roomunread::kModeMute | roomunread::kDotNotifying);
    QCOMPARE(m_settings->roomUnreadPolicyFor(kAlice, loud),
             roomunread::kModeAllMessages | roomunread::kDotNotifying);
    QCOMPARE(m_settings->roomUnreadPolicyFor(kAlice, quiet),
             roomunread::kModeMute | roomunread::kDotNotifying);

    m_settings->setUnreadDotMode(roomunread::kUnreadDotNever);
    QCOMPARE(m_settings->roomUnreadPolicyFor(kAlice, loud),
             roomunread::kModeAllMessages | roomunread::kDotNever);
    QCOMPARE(m_settings->roomUnreadPolicy(loud),
             roomunread::kModeAllMessages | roomunread::kDotNever);
    m_settings->setUnreadDotMode(roomunread::kUnreadDotAll);
    QCOMPARE(m_settings->roomUnreadPolicy(loud), roomunread::kModeAllMessages);
}

void BackgroundHostTest::anArchivedRoomFeedsNoBackgroundBadge()
{
    auto alice = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QJsonArray counts{
        QJsonArray{QStringLiteral("!old:example.org"), 4, 1,
                   kHasUnread | kEncryptionKnown | kArchived},
        QJsonArray{QStringLiteral("!new:example.org"), 2, 0, kHasUnread | kEncryptionKnown}};
    m_fake->setCounts(handleOf(*alice), counts, 0, true);
    alice->drainOnce();
    QCOMPARE(seenFor(*m_activity, kAlice).unreadRooms, 1);
    QCOMPARE(seenFor(*m_activity, kAlice).mentions, 0);
}

void BackgroundHostTest::modesAreReadPerAccountNeverFromTheActiveOne()
{
    const QString room = QStringLiteral("!shared:example.org");
    setModeFor(kAlice, room, roomunread::kModeMute);
    setModeFor(kBob, room, roomunread::kModeAllMessages);
    m_settings->setActiveAccountUserId(kBob);
    auto alice = makeHost(kAlice, QStringLiteral("Alice"));
    auto bob = makeHost(kBob, QStringLiteral("Bob"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    m_activity->setLiveState(kBob, AccountActivityModel::Running);
    const QJsonArray counts{QJsonArray{room, 4, 1, kHasUnread | kEncryptionKnown}};
    m_fake->setCounts(handleOf(*alice), counts, 0, true);
    m_fake->setCounts(handleOf(*bob), counts, 0, true);
    alice->drainOnce();
    bob->drainOnce();
    QCOMPARE(seenFor(*m_activity, kAlice).unreadRooms, 0);
    QCOMPARE(seenFor(*m_activity, kAlice).mentions, 0);
    QCOMPARE(seenFor(*m_activity, kBob).unreadRooms, 1);
    QCOMPARE(seenFor(*m_activity, kBob).mentions, 1);

    setModeFor(kAlice, room, roomunread::kModeAllMessages);
    alice->refreshModes(room);
    QCOMPARE(seenFor(*m_activity, kAlice).unreadRooms, 1);
}

void BackgroundHostTest::aBackgroundEventGetsItsOwnAccountsContext()
{
    const QString room = QStringLiteral("!ctx:example.org");
    setModeFor(kAlice, room, roomunread::kModeMentions);
    setModeFor(kBob, room, roomunread::kModeMute);
    m_settings->setActiveAccountUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice (work)"));
    const QString ignored = QStringLiteral("@spam:example.org");
    m_fake->setSticky(handleOf(*host), QStringLiteral("ignored_users_list"),
                      QJsonObject{{QStringLiteral("ok"), true},
                                  {QStringLiteral("users"), QJsonArray{ignored}}});
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$e1"), ignored));
    host->drainOnce();
    QCOMPARE(host->notifyEventsForTest(), 1);
    const NotificationManager::Context ctx = host->lastContextForTest();
    QCOMPARE(ctx.accountUserId, kAlice);
    QCOMPARE(ctx.accountLabel, QStringLiteral("Alice (work)"));
    QCOMPARE(ctx.selfUserId, kAlice);
    QVERIFY2(ctx.avatarMxc.isEmpty(), "a host never fetches through the foreground's bridge");
    QCOMPARE(ctx.roomName, QStringLiteral("Fixture room"));
    QCOMPARE(int(ctx.roomMode), int(roomunread::kModeMentions));
    QVERIFY(!ctx.roomVisibleAtLatest);
    QVERIFY(!ctx.roomHydrating);
    QVERIFY(ctx.senderIsIgnored);
    QCOMPARE(ctx.senderMemberName, QStringLiteral("Carol"));
    QVERIFY2(!ctx.initialSyncComplete, "before initial_sync_done the backlog never notifies");

    m_fake->setSticky(handleOf(*host), QStringLiteral("initial_sync_done"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("initial_sync_done")}});
    m_fake->pushEvent(handleOf(*host),
                      timelineEvent(room, QStringLiteral("$e2"), QStringLiteral("@carol:example.org")));
    host->drainOnce();
    QVERIFY(host->lastContextForTest().initialSyncComplete);
    QVERIFY(!host->lastContextForTest().senderIsIgnored);
}

void BackgroundHostTest::aLateForwardedDecryptionIsANewCandidate()
{
    NotificationManager notifications;
    notifications.setBalloonWithdrawableForTest(false);
    notifications.setTrayShowsForTest(true);
    notifications.setAccountUserId(kBob);
    notifications.setLiveAccountsMode(true);
    m_settings->setActiveAccountUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"), &notifications);
    m_fake->setSticky(handleOf(*host), QStringLiteral("initial_sync_done"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("initial_sync_done")}});
    const QString room = QStringLiteral("!late:example.org");
    QJsonObject late = timelineEvent(room, QStringLiteral("$late"),
                                     QStringLiteral("@carol:example.org"));
    late.insert(QStringLiteral("type"), QStringLiteral("event_decrypted"));
    const int before = notifications.trayAttemptsForTest();
    m_fake->pushEvent(handleOf(*host), late);
    host->drainOnce();
    QCOMPARE(host->lateDecryptedEventsForTest(), 1);
    QCOMPARE(notifications.trayAttemptsForTest(), before + 1);
    QCOMPARE(notifications.lastTrayPayloadForTest()
                 .value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$late"));

    QJsonObject utd = timelineEvent(room, QStringLiteral("$utd"),
                                    QStringLiteral("@carol:example.org"));
    QJsonObject utdEvent = utd.value(QStringLiteral("event")).toObject();
    utdEvent.insert(QStringLiteral("undecryptable"), true);
    utdEvent.insert(QStringLiteral("body"), QString());
    utd.insert(QStringLiteral("event"), utdEvent);
    m_fake->pushEvent(handleOf(*host), utd);
    host->drainOnce();
    QJsonObject decrypted = timelineEvent(room, QStringLiteral("$utd"),
                                          QStringLiteral("@carol:example.org"));
    decrypted.insert(QStringLiteral("type"), QStringLiteral("event_decrypted"));
    m_fake->pushEvent(handleOf(*host), decrypted);
    host->drainOnce();
    QCOMPARE(host->lateDecryptedEventsForTest(), 1);
}

void BackgroundHostTest::theBacklogFloorIsTheLaterOfAppStartAndLastLiveAt()
{
    for (const bool lastLiveIsLater : {true, false}) {
        init();
        FakeRustBridge fake;
        AccountManager accounts(m_settings.get());
        lightning::accounts::RevocationProofs proofs;
        lightning::accounts::StoreOwnershipRegistry registry;
        const qint64 appStart = 1760000000000;
        const qint64 lastLive = lastLiveIsLater ? appStart + 600000 : appStart - 600000;
        m_settings->setLastLiveAtFor(kBob, lastLive);
        QCOMPARE(m_settings->setKeepRunningFor(kBob, true),
                 SettingsManager::KeepRunningResult::Ok);
        SessionPool::Deps deps;
        deps.settings = m_settings.get();
        deps.accounts = &accounts;
        deps.activity = m_activity.get();
        deps.proofs = &proofs;
        deps.registry = &registry;
        deps.api = &fake;
        deps.guiSecretStore = &m_secrets;
        deps.appStartMs = appStart;
        deps.monotonicMs = [this] { return m_now; };
        SessionPool pool(deps);
        pool.setForegroundUserId(kAlice);
        pool.start();
        pool.schedulerForTest()->stopProbe();
        pool.schedulerForTest()->setFdSoftLimitForTest(0);
        pool.noteForegroundInitialSyncDone();
        pool.admitNowForTest();
        QTRY_COMPARE_WITH_TIMEOUT(fake.calls(QStringLiteral("createBackground")), 1, 3000);
        const QJsonObject profile = fake.lastHandle()->profile;
        QCOMPARE(qint64(profile.value(QStringLiteral("floor_ms")).toDouble()),
                 std::max(appStart, lastLive) - 30000);
        QCOMPARE(profile.value(QStringLiteral("require_account")).toObject()
                     .value(QStringLiteral("user_id")).toString(),
                 kBob);
        QCOMPARE(profile.value(QStringLiteral("receipt_privacy")).toInt(), 2);
        pool.shutdownAsync([] {});
    }
}

void BackgroundHostTest::theDrainStaysInsideItsBudgetAndRoundRobins()
{
    auto a = makeHost(kAlice, QStringLiteral("A"));
    auto b = makeHost(kBob, QStringLiteral("B"));
    auto c = makeHost(QStringLiteral("@carol:example.org"), QStringLiteral("C"));
    BackgroundDrainer drainer;
    drainer.addHost(a.get());
    drainer.addHost(b.get());
    drainer.addHost(c.get());
    QVERIFY(drainer.running());
    qint64 spent = 0;
    drainer.setElapsedForTest([&spent] { return spent += 3; });
    spent = 0;
    QCOMPARE(drainer.tick(), 2);
    QCOMPARE(m_fake->calls(QStringLiteral("bgPoll")), 3);
    spent = 0;
    QCOMPARE(drainer.tick(), 2);
    QCOMPARE(m_fake->calls(QStringLiteral("bgPoll")), 6);
    QCOMPARE(m_fake->calls(QStringLiteral("bgTake")), 0);
    QCOMPARE(m_fake->calls(QStringLiteral("bgTakeSessionState")), 0);
    QCOMPARE(m_fake->calls(QStringLiteral("pollEvent")), 0);
    QCOMPARE(m_fake->calls(QStringLiteral("takeCustody")), 0);
    m_fake->setCustody(handleOf(*a), QJsonObject{{QStringLiteral("v"), 1},
                                                 {QStringLiteral("has_session"), true},
                                                 {QStringLiteral("access_token"), QStringLiteral("b-rotated")},
                                                 {QStringLiteral("generation"), 1},
                                                 {QStringLiteral("ledger_generation"), 1}});
    spent = 0;
    QCOMPARE(drainer.tick(), 2);
    QCOMPARE(m_fake->calls(QStringLiteral("takeCustody")), 1);
    QCOMPARE(m_fake->calls(QStringLiteral("bgTake")), 0);
    drainer.setElapsedForTest([] { return qint64(0); });
    QCOMPARE(drainer.tick(), 3);
    drainer.removeHost(a.get());
    drainer.removeHost(b.get());
    drainer.removeHost(c.get());
    QVERIFY(!drainer.running());
}

void BackgroundHostTest::aFloodLosesNothingAndBadgesKeepMoving()
{
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    FakeHandle *h = handleOf(*host);
    const QString room = QStringLiteral("!flood:example.org");
    int mentions = 0;
    for (int i = 0; i < 10000; ++i) {
        const bool mention = i % 100 == 37;
        mentions += mention ? 1 : 0;
        m_fake->pushEvent(h, timelineEvent(room, QStringLiteral("$f%1").arg(i),
                                           QStringLiteral("@carol:example.org"), mention));
    }
    QCOMPARE(mentions, 100);
    int pass = 0;
    while (h->status.queuedEvents > 0 && pass < 400) {
        const QString unreadRoom = QStringLiteral("!badge%1:example.org").arg(pass);
        m_fake->setCounts(h, QJsonArray{QJsonArray{unreadRoom, pass + 1, 0,
                                                   kHasUnread | kEncryptionKnown}});
        const quint32 before = h->status.queuedEvents;
        host->drainOnce();
        QVERIFY2(before - h->status.queuedEvents <= quint32(BackgroundSessionHost::kMaxEventsPerPass),
                 "more than 64 events in one pass");
        QVERIFY(host->unreadRoomsForTest().contains(unreadRoom));
        ++pass;
    }
    QCOMPARE(h->status.queuedEvents, quint32(0));
    QCOMPARE(pass, (10000 + 63) / 64);
    QCOMPARE(host->notifyEventsForTest(), 10000);
    QCOMPARE(host->droppedEventsForTest(), 0);
}

void BackgroundHostTest::theStickySessionStateDrivesTheHost()
{
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    FakeHandle *h = handleOf(*host);
    QSignalSpy ok(host.get(), &BackgroundSessionHost::loginSucceeded);
    QSignalSpy lost(host.get(), &BackgroundSessionHost::connectionLost);
    QSignalSpy limited(host.get(), &BackgroundSessionHost::rateLimited);
    QCOMPARE(host->phase(), BackgroundSessionHost::Phase::Starting);
    m_fake->setSticky(h, QStringLiteral("login_ok"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("login_ok")}});
    host->drainOnce();
    QCOMPARE(ok.size(), 1);
    QCOMPARE(host->phase(), BackgroundSessionHost::Phase::Running);
    QCOMPARE(m_fake->calls(QStringLiteral("startSync")), 1);
    m_fake->setSticky(h, QStringLiteral("initial_sync_done"), QJsonObject{});
    host->drainOnce();
    QCOMPARE(ok.size(), 1);
    QVERIFY(host->initialSyncDone());
    m_fake->setSticky(h, QStringLiteral("sync_error"),
                      QJsonObject{{QStringLiteral("rate_limited"), true},
                                  {QStringLiteral("retry_after_ms"), 9000.0}});
    host->drainOnce();
    QCOMPARE(limited.size(), 1);
    QCOMPARE(limited.at(0).at(0).toLongLong(), 9000);
    m_fake->setSticky(h, QStringLiteral("room_list_sync_state"),
                      QJsonObject{{QStringLiteral("state"), QStringLiteral("offline")}});
    host->drainOnce();
    QCOMPARE(lost.size(), 1);

    const struct {
        QJsonObject failed;
        BackgroundSessionHost::FailureKind kind;
    } cases[] = {
        {QJsonObject{{QStringLiteral("stage"), QStringLiteral("store")},
                     {QStringLiteral("reason"), QStringLiteral("crypto_account_missing")}},
         BackgroundSessionHost::FailureKind::EncryptionDataMissing},
        {QJsonObject{{QStringLiteral("stage"), QStringLiteral("store")},
                     {QStringLiteral("reason"), QStringLiteral("crypto_account_mismatch")}},
         BackgroundSessionHost::FailureKind::EncryptionDataMissing},
        {QJsonObject{{QStringLiteral("stage"), QStringLiteral("store")},
                     {QStringLiteral("reason"), QStringLiteral("store_in_use")}},
         BackgroundSessionHost::FailureKind::StoreInUse},
        {QJsonObject{{QStringLiteral("message"), QStringLiteral("connection refused")}},
         BackgroundSessionHost::FailureKind::Transient},
    };
    for (const auto &c : cases) {
        auto starting = makeHost(kBob, QStringLiteral("Bob"));
        QSignalSpy failed(starting.get(), &BackgroundSessionHost::loginFailed);
        m_fake->setSticky(handleOf(*starting), QStringLiteral("login_failed"), c.failed);
        starting->drainOnce();
        QCOMPARE(failed.size(), 1);
        QCOMPARE(failed.at(0).at(0).value<BackgroundSessionHost::FailureKind>(), c.kind);
        QCOMPARE(m_fake->log(handleOf(*starting)).count(QStringLiteral("startSync")), 0);
    }
}

void BackgroundHostTest::queueCopiesOfStickyTypesAreCountedAndDropped()
{
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_fake->pushEvent(handleOf(*host), QJsonObject{{QStringLiteral("type"),
                                                    QStringLiteral("crypto_health")}});
    m_fake->pushEvent(handleOf(*host), QJsonObject{{QStringLiteral("type"),
                                                    QStringLiteral("login_ok")}});
    host->drainOnce();
    QCOMPARE(host->droppedEventsForTest(), 2);
    QCOMPARE(host->notifyEventsForTest(), 0);
    QCOMPARE(host->phase(), BackgroundSessionHost::Phase::Starting);
}

void BackgroundHostTest::aVerificationRequestRaisesOneLabelledCard()
{
    NotificationManager notifications;
    notifications.setBalloonWithdrawableForTest(false);
    notifications.setTrayShowsForTest(true);
    notifications.setAccountUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"), &notifications);
    const int before = notifications.genericNoticeCountForTest();
    const QJsonObject request{{QStringLiteral("type"), QStringLiteral("verification_request_received")},
                              {QStringLiteral("flow_id"), QStringLiteral("flow-1")},
                              {QStringLiteral("other_user_id"), kAlice}};
    m_fake->pushEvent(handleOf(*host), request);
    m_fake->pushEvent(handleOf(*host), request);
    host->drainOnce();
    QCOMPARE(notifications.genericNoticeCountForTest(), before + 1);
    QCOMPARE(notifications.lastTrayPayloadForTest()
                 .value(QStringLiteral("accountUserId")).toString(),
             kAlice);
    QVERIFY(notifications.lastTrayTitleForTest().contains(
        QChar(0x2068) + QStringLiteral("Alice") + QChar(0x2069)));
    m_settings->setNotificationsEnabled(false);
    const QJsonObject another{{QStringLiteral("type"), QStringLiteral("verification_request_received")},
                              {QStringLiteral("flow_id"), QStringLiteral("flow-2")},
                              {QStringLiteral("other_user_id"), kAlice}};
    m_fake->pushEvent(handleOf(*host), another);
    host->drainOnce();
    QCOMPARE(notifications.genericNoticeCountForTest(), before + 1);
    m_settings->setNotificationsEnabled(true);
}

void BackgroundHostTest::aCancelledVerificationRequestDropsItsCard()
{
    NotificationManager notifications;
    auto host = makeHost(kAlice, QStringLiteral("Alice"), &notifications);
    const int before = notifications.genericNoticeCountForTest();
    const QJsonObject request{{QStringLiteral("type"), QStringLiteral("verification_request_received")},
                              {QStringLiteral("flow_id"), QStringLiteral("flow-1")},
                              {QStringLiteral("other_user_id"), kAlice}};
    const QJsonObject cancelled{{QStringLiteral("type"), QStringLiteral("verification_cancelled")},
                                {QStringLiteral("flow_id"), QStringLiteral("flow-1")},
                                {QStringLiteral("message"), QStringLiteral("cancelled")}};
    const QJsonObject otherFlow{{QStringLiteral("type"), QStringLiteral("verification_cancelled")},
                                {QStringLiteral("flow_id"), QStringLiteral("flow-2")},
                                {QStringLiteral("message"), QStringLiteral("cancelled")}};
    m_fake->pushEvent(handleOf(*host), request);
    m_fake->pushEvent(handleOf(*host), otherFlow);
    m_fake->pushEvent(handleOf(*host), request);
    host->drainOnce();
    QCOMPARE(notifications.genericNoticeCountForTest(), before + 1);
    m_fake->pushEvent(handleOf(*host), cancelled);
    m_fake->pushEvent(handleOf(*host), request);
    host->drainOnce();
    QCOMPARE(notifications.genericNoticeCountForTest(), before + 2);
    QCOMPARE(host->droppedEventsForTest(), 0);
}

void BackgroundHostTest::aHostRetiredMidTickShiftsNoOtherHost()
{
    auto a = makeHost(kAlice, QStringLiteral("A"));
    auto b = makeHost(kBob, QStringLiteral("B"));
    auto c = makeHost(QStringLiteral("@carol:example.org"), QStringLiteral("C"));
    BackgroundDrainer drainer;
    drainer.addHost(a.get());
    drainer.addHost(b.get());
    drainer.addHost(c.get());
    for (BackgroundSessionHost *host : {a.get(), b.get(), c.get()}) {
        m_fake->setSticky(handleOf(*host), QStringLiteral("login_ok"),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("login_ok")}});
    }
    connect(a.get(), &BackgroundSessionHost::loginSucceeded, this,
            [&] { drainer.removeHost(a.get()); });
    const auto started = [this](BackgroundSessionHost *host) {
        return m_fake->log(handleOf(*host)).count(QStringLiteral("startSync"));
    };
    qint64 spent = 0;
    drainer.setElapsedForTest([&spent] { return spent += 3; });
    QCOMPARE(drainer.tick(), 2);
    QCOMPARE(started(a.get()), 1);
    QCOMPARE(started(b.get()), 1);
    QCOMPARE(started(c.get()), 0);
    QCOMPARE(drainer.hostCount(), 2);
    spent = 0;
    QCOMPARE(drainer.tick(), 2);
    QCOMPARE(started(c.get()), 1);
    QCOMPARE(started(b.get()), 1);
}


void BackgroundHostTest::aBackgroundEventFeedsTheUnifiedInboxUnderItsOwnAccount()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice (work)"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!inbox:example.org");
    const QString muted = QStringLiteral("!muted:example.org");
    setModeFor(kAlice, muted, roomunread::kModeMute);
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 2, 1, kHasUnread | kEncryptionKnown}}, 0,
                      true);
    // Before initial_sync_done: what arrived while away, which notifications skip.
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$e1"),
                                                     QStringLiteral("@carol:example.org"), true));
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$own"), kAlice));
    m_fake->pushEvent(handleOf(*host), timelineEvent(muted, QStringLiteral("$m"),
                                                     QStringLiteral("@carol:example.org")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    const QVariantMap row = m_inbox->entryAt(0);
    QCOMPARE(row.value(QStringLiteral("accountUserId")).toString(), kAlice);
    QCOMPARE(row.value(QStringLiteral("accountLabel")).toString(), QStringLiteral("Alice (work)"));
    QCOMPARE(row.value(QStringLiteral("roomId")).toString(), room);
    QCOMPARE(row.value(QStringLiteral("roomName")).toString(), QStringLiteral("Fixture room"));
    QCOMPARE(row.value(QStringLiteral("senderName")).toString(), QStringLiteral("Carol"));
    QCOMPARE(row.value(QStringLiteral("preview")).toString(), QStringLiteral("fixture body"));
    QCOMPARE(row.value(QStringLiteral("eventId")).toString(), QStringLiteral("$e1"));
    QVERIFY(row.value(QStringLiteral("highlight")).toBool());

    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$e1")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$e2"),
                                                     QStringLiteral("@carol:example.org")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    // Read on another device: the room leaves the account's unread set.
    m_fake->setCounts(handleOf(*host), QJsonArray{QJsonArray{room, 0, 0, kEncryptionKnown}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    // The foreground account's own events never reach the inbox.
    m_activity->setLiveState(kAlice, AccountActivityModel::Active);
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$e3"),
                                                     QStringLiteral("@carol:example.org")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}


void BackgroundHostTest::inboxEditsRequireTheOriginalRoomAndSender()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!inbox:example.org");
    const QString sender = QStringLiteral("@carol:example.org");
    auto deliver = [&](const QJsonObject &payload) {
        m_fake->pushEvent(handleOf(*host), payload);
        host->drainOnce();
    };
    auto edit = [&](const QString &where, const QString &who) {
        auto payload = timelineEvent(where, QStringLiteral("$edit"), who, true);
        auto event = payload.value(QStringLiteral("event")).toObject();
        event.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
        event.insert(QStringLiteral("mentions_me"), true);
        event.insert(QStringLiteral("body"), QStringLiteral("edited"));
        payload.insert(QStringLiteral("event"), event);
        deliver(payload);
    };
    edit(room, sender);
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$edit"));
    deliver(QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                        {QStringLiteral("room_id"), room}, {QStringLiteral("redacts"), QStringLiteral("$edit")}});
    QCOMPARE(m_inbox->count(), 0);
    for (const auto &redacts : {QStringLiteral("$edit"), QStringLiteral("$original")}) {
        deliver(timelineEvent(room, QStringLiteral("$original"), sender, true));
        edit(room, QStringLiteral("@eve:example.org"));
        edit(QStringLiteral("!other:example.org"), sender);
        QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("fixture body"));
        edit(room, sender);
        QCOMPARE(m_inbox->count(), 1);
        QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$original"));
        QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("edited"));
        deliver(QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                            {QStringLiteral("room_id"), room}, {QStringLiteral("redacts"), redacts}});
        QCOMPARE(m_inbox->count(), 0);
    }
}

void BackgroundHostTest::caughtUpHistoryReachesTheInboxOnlyWhileItsRoomIsUnread()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString unread = QStringLiteral("!unread:example.org");
    const QString read = QStringLiteral("!read:example.org");
    const auto backlog = [](const QString &room, const QString &id) {
        QJsonObject e = timelineEvent(room, id, QStringLiteral("@carol:example.org"));
        QJsonObject inner = e.value(QStringLiteral("event")).toObject();
        inner.insert(QStringLiteral("backlog"), true);
        e.insert(QStringLiteral("event"), inner);
        return e;
    };
    // Catch-up before the first counts: kept until the counts say otherwise.
    m_fake->pushEvent(handleOf(*host), backlog(read, QStringLiteral("$early")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{unread, 1, 0, kHasUnread | kEncryptionKnown},
                                 QJsonArray{read, 0, 0, kEncryptionKnown}},
                      0, true);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
    m_fake->pushEvent(handleOf(*host), backlog(read, QStringLiteral("$old")));
    m_fake->pushEvent(handleOf(*host), backlog(unread, QStringLiteral("$missed")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$missed"));
}

void BackgroundHostTest::aMutedSenderNotifiesNothingButStaysInTheInbox()
{
    NotificationManager notifications;
    notifications.setBalloonWithdrawableForTest(false);
    notifications.setTrayShowsForTest(true);
    notifications.setAccountUserId(kBob);
    notifications.setLiveAccountsMode(true);
    notifications.setBalloonHoldMsForTest(0);
    // Background-account cards are spaced out; the rule is what is under test.
    notifications.setHostCardIntervalMsForTest(0);
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"), &notifications);
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    m_fake->setSticky(handleOf(*host), QStringLiteral("initial_sync_done"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("initial_sync_done")}});
    const QString room = QStringLiteral("!sender-mute:example.org");
    const QString after = QStringLiteral("!sender-mute-after:example.org");
    const QString carol = QStringLiteral("@carol:example.org");
    const QString eve = QStringLiteral("@eve:example.org");
    const QString muteKey = QStringLiteral("accounts/")
        + matrix::app_data::safeUserSlug(kAlice)
        + QStringLiteral("/notifications/muted-senders");
    // Seeded exactly as SettingsManager::muteSender persists it: the mute is
    // this account's own list, read while another account is active.
    {
        QSettings raw;
        raw.setValue(muteKey,
                     QVariantList{ QVariantMap{{QStringLiteral("userId"), carol}} });
        raw.sync();
    }

    // A balloon still on screen defers the next one; let each expire so the
    // tray count measures the notification rule, not the hold.
    auto deliver = [&](const QString &where, const QString &eventId,
                       const QString &sender) {
        m_fake->pushEvent(handleOf(*host),
                          timelineEvent(where, eventId, sender));
        host->drainOnce();
        QTRY_VERIFY_WITH_TIMEOUT(!notifications.balloonOnScreenForTest(), 2000);
        QTRY_COMPARE_WITH_TIMEOUT(notifications.deferredHostCardCountForTest(),
                                  0, 2000);
    };

    deliver(room, QStringLiteral("$c1"), carol);
    QCOMPARE(m_inbox->count(), 1);
    QTest::qWait(200);
    QCOMPARE(notifications.trayAttemptsForTest(), 0);

    deliver(room, QStringLiteral("$e1"), eve);
    QCOMPARE(m_inbox->count(), 2);
    QTRY_COMPARE_WITH_TIMEOUT(notifications.trayAttemptsForTest(), 1, 3000);

    {
        QSettings raw;
        raw.remove(muteKey);
        raw.sync();
    }
    // Unmute through the production path, on the store the host reads.
    m_settings->setActiveAccountUserId(kAlice);
    QVERIFY(invokeMuteApi(m_settings.get(), "unmuteSender", carol));
    m_settings->setActiveAccountUserId(kBob);
    deliver(after, QStringLiteral("$c2"), carol);
    QCOMPARE(m_inbox->count(), 3);
    QTRY_COMPARE_WITH_TIMEOUT(notifications.trayAttemptsForTest(), 2, 3000);
    QCOMPARE(m_inbox->entryAt(2).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$c2"));
}

void BackgroundHostTest::twoAccountsInTheSameRoomRedactIndependently()
{
    m_activity->setActiveUserId(QStringLiteral("@carol:example.org"));
    auto alice = makeHost(kAlice, QStringLiteral("Alice"));
    auto bob = makeHost(kBob, QStringLiteral("Bob"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    m_activity->setLiveState(kBob, AccountActivityModel::Running);
    const QString room = QStringLiteral("!shared-inbox:example.org");
    m_fake->pushEvent(handleOf(*alice),
                      timelineEvent(room, QStringLiteral("$same"),
                                    QStringLiteral("@carol:example.org"), true));
    m_fake->pushEvent(handleOf(*bob),
                      timelineEvent(room, QStringLiteral("$same"),
                                    QStringLiteral("@carol:example.org"), true));
    alice->drainOnce();
    bob->drainOnce();
    QCOMPARE(m_inbox->count(), 2);
    m_fake->pushEvent(handleOf(*alice),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$same")}});
    alice->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("accountUserId")).toString(), kBob);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$same"));
    m_fake->pushEvent(handleOf(*bob),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$same")}});
    bob->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aRetiredHostsLateEventCannotReachTheInbox()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    m_inbox->setEpochSource([](const QString &uid) {
        return uid == kAlice ? quint64(2) : quint64(1);
    });
    const QString room = QStringLiteral("!epoch-inbox:example.org");
    auto retired = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    UnifiedInboxModel::Entry current;
    current.accountUserId = kAlice;
    current.accountLabel = QStringLiteral("Alice");
    current.roomId = room;
    current.eventId = QStringLiteral("$current");
    current.timestampMs = 100;
    QVERIFY(m_inbox->add(2, current));
    m_fake->pushEvent(handleOf(*retired),
                      timelineEvent(room, QStringLiteral("$late"),
                                    QStringLiteral("@carol:example.org"), true));
    QVERIFY(retired->drainOnce());
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$current"));
}

void BackgroundHostTest::aLateDecryptionReplacesTheInboxPlaceholderInPlace()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!late-inbox:example.org");
    m_fake->pushEvent(handleOf(*host), undecryptableEvent(room, QStringLiteral("$e")));
    QJsonObject newer = timelineEvent(room, QStringLiteral("$newer"),
                                      QStringLiteral("@carol:example.org"));
    {
        QJsonObject inner = newer.value(QStringLiteral("event")).toObject();
        inner.insert(QStringLiteral("timestamp_ms"), 1760000003000.0);
        newer.insert(QStringLiteral("event"), inner);
    }
    m_fake->pushEvent(handleOf(*host), newer);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 2);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$newer"));
    QCOMPARE(m_inbox->entryAt(1).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$e"));
    QVERIFY(m_inbox->entryAt(1).value(QStringLiteral("undecryptable")).toBool());

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$e"),
                                     QStringLiteral("decrypted body")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 2);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$newer"));
    QCOMPARE(m_inbox->entryAt(1).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$e"));
    QCOMPARE(m_inbox->entryAt(1).value(QStringLiteral("undecryptable")).toBool(), false);
    QCOMPARE(m_inbox->entryAt(1).value(QStringLiteral("preview")).toString(),
             QStringLiteral("decrypted body"));
}

void BackgroundHostTest::aLateDecryptionCannotRecreateARedactedInboxRow()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!resurrect-inbox:example.org");
    m_fake->pushEvent(handleOf(*host), undecryptableEvent(room, QStringLiteral("$e")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$e")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$e"),
                                     QStringLiteral("decrypted body")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aLateDecryptionCannotRecreateARowAfterItsRoomIsRead()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!read-inbox:example.org");
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 1, 0, kHasUnread | kEncryptionKnown}},
                      0, true);
    host->drainOnce();
    m_fake->pushEvent(handleOf(*host), undecryptableEvent(room, QStringLiteral("$e")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 0, 0, kEncryptionKnown}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$e"),
                                     QStringLiteral("decrypted body")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aFirstDeliveryDecryptionStillFeedsTheInbox()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!fresh-inbox:example.org");
    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$fresh"),
                                     QStringLiteral("decrypted body")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$fresh"));
}

void BackgroundHostTest::aRemovedUtdDecryptsAfterTheCacheEvictsIt()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString removedRoom = QStringLiteral("!evicted-inbox:example.org");
    const QString keptRoom = QStringLiteral("!kept-inbox:example.org");
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(removedRoom, QStringLiteral("$evicted")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), removedRoom},
                                  {QStringLiteral("redacts"), QStringLiteral("$evicted")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
    m_now = 11 * 60 * 1000;
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(keptRoom, QStringLiteral("$other")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$other"));
    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(removedRoom, QStringLiteral("$evicted"),
                                     QStringLiteral("late decryption")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$other"));
}

void BackgroundHostTest::anInboxRejectedUtdsDecryptedMentionFirstQualifies()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!first-qualify:example.org");
    const QString was = m_settings->activeAccountUserId();
    m_settings->setActiveAccountUserId(kAlice);
    m_settings->setRoomNotificationMode(room, roomunread::kModeMentions);
    m_settings->setRoomNotificationModeUnsynced(room, true, roomunread::kModeMentions);
    m_settings->setActiveAccountUserId(was);
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$u"), false));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$u"),
                                     QStringLiteral("decrypted mention")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$u"));
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("decrypted mention"));
}

void BackgroundHostTest::aRedactedUtdEditDecryptionLeavesTheOriginalPreview()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!edit-inbox:example.org");
    const QString sender = QStringLiteral("@carol:example.org");
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$original"), sender));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$edit")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 2);
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$edit")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$original"));
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));

    QJsonObject decrypted = timelineEvent(room, QStringLiteral("$edit"), sender, true);
    decrypted.insert(QStringLiteral("type"), QStringLiteral("event_decrypted"));
    QJsonObject inner = decrypted.value(QStringLiteral("event")).toObject();
    inner.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
    inner.insert(QStringLiteral("body"), QStringLiteral("redacted edit body"));
    inner.insert(QStringLiteral("new_body"), QStringLiteral("redacted edit body"));
    decrypted.insert(QStringLiteral("event"), inner);
    m_fake->pushEvent(handleOf(*host), decrypted);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$original"));
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));
}

void BackgroundHostTest::aRemovedUtdSurvivesOrdinaryRowEvictionsUntilItsDecryption()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!survive-inbox:example.org");
    const QString evictRoom = QStringLiteral("!evictions-inbox:example.org");
    const QString sender = QStringLiteral("@carol:example.org");
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 1, 0, kHasUnread | kEncryptionKnown}},
                      0, true);
    host->drainOnce();
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$removed")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 0, 0, kEncryptionKnown}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    for (int i = 0; i < 700; ++i) {
        QJsonObject eviction =
            timelineEvent(evictRoom, QStringLiteral("$evict%1").arg(i), sender);
        QJsonObject inner = eviction.value(QStringLiteral("event")).toObject();
        inner.insert(QStringLiteral("timestamp_ms"), 1760000000000.0 + i);
        eviction.insert(QStringLiteral("event"), inner);
        m_fake->pushEvent(handleOf(*host), eviction);
    }
    for (int pass = 0; handleOf(*host)->status.queuedEvents > 0 && pass < 20; ++pass)
        host->drainOnce();
    QCOMPARE(m_inbox->count(), UnifiedInboxModel::kMaxEntries);

    QJsonObject decrypted = decryptedEvent(room, QStringLiteral("$removed"),
                                           QStringLiteral("late decryption"));
    QJsonObject inner = decrypted.value(QStringLiteral("event")).toObject();
    inner.insert(QStringLiteral("timestamp_ms"), 1760001000000.0);
    decrypted.insert(QStringLiteral("event"), inner);
    m_fake->pushEvent(handleOf(*host), decrypted);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), UnifiedInboxModel::kMaxEntries);
    for (int i = 0; i < m_inbox->count(); ++i) {
        QVERIFY(m_inbox->entryAt(i).value(QStringLiteral("eventId")).toString()
                != QStringLiteral("$removed"));
    }
}

void BackgroundHostTest::aDecryptedMentionEditUpdatesItsOriginalRow()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!edit-mention:example.org");
    const QString sender = QStringLiteral("@carol:example.org");
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$original"), sender));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$original"));

    QJsonObject edit = decryptedEvent(room, QStringLiteral("$edit"),
                                      QStringLiteral("edited mention"));
    QJsonObject inner = edit.value(QStringLiteral("event")).toObject();
    inner.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
    inner.insert(QStringLiteral("new_body"), QStringLiteral("edited mention"));
    edit.insert(QStringLiteral("event"), inner);
    m_fake->pushEvent(handleOf(*host), edit);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$original"));
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("edited mention"));
}

void BackgroundHostTest::aRemovedPlaceholderSurvivesUnrelatedRedactionChurn()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!churn-inbox:example.org");
    const QString otherRoom = QStringLiteral("!churn-other:example.org");
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 1, 0, kHasUnread | kEncryptionKnown}},
                      0, true);
    host->drainOnce();
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$removed")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 0, 0, kEncryptionKnown}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    for (int i = 0; i < 2100; ++i) {
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), otherRoom},
                                      {QStringLiteral("redacts"),
                                       QStringLiteral("$churn%1").arg(i)}});
    }
    for (int pass = 0; handleOf(*host)->status.queuedEvents > 0 && pass < 60; ++pass)
        host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$removed"),
                                     QStringLiteral("late decryption")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aRedactedAbsentUtdEditCannotApplyLater()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!absent-edit:example.org");
    const QString sender = QStringLiteral("@carol:example.org");
    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$original"), sender));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));

    const QString was = m_settings->activeAccountUserId();
    m_settings->setActiveAccountUserId(kAlice);
    m_settings->setRoomNotificationMode(room, roomunread::kModeMentions);
    m_settings->setRoomNotificationModeUnsynced(room, true, roomunread::kModeMentions);
    m_settings->setActiveAccountUserId(was);
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$edit"), false));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$edit")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);

    QJsonObject decrypted = decryptedEvent(room, QStringLiteral("$edit"),
                                           QStringLiteral("redacted edit body"));
    QJsonObject inner = decrypted.value(QStringLiteral("event")).toObject();
    inner.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
    inner.insert(QStringLiteral("new_body"), QStringLiteral("redacted edit body"));
    inner.insert(QStringLiteral("mentions_me"), true);
    decrypted.insert(QStringLiteral("event"), inner);
    m_fake->pushEvent(handleOf(*host), decrypted);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$original"));
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));
}

void BackgroundHostTest::aCompletedDecryptionCannotDisplaceAStillPendingSuppression()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!pending-inbox:example.org");
    const QString otherRoom = QStringLiteral("!completed-inbox:example.org");
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 1, 0, kHasUnread | kEncryptionKnown}},
                      0, true);
    host->drainOnce();
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$keep")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 0, 0, kEncryptionKnown}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    for (int i = 0; i < 2048; ++i) {
        const QString id = QStringLiteral("$done%1").arg(i);
        m_fake->pushEvent(handleOf(*host), undecryptableEvent(otherRoom, id));
        QJsonObject decrypted = decryptedEvent(otherRoom, id, QStringLiteral("done"));
        QJsonObject inner = decrypted.value(QStringLiteral("event")).toObject();
        inner.insert(QStringLiteral("push_notify"), false);
        decrypted.insert(QStringLiteral("event"), inner);
        m_fake->pushEvent(handleOf(*host), decrypted);
        host->drainOnce();
    }
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$keep"),
                                     QStringLiteral("late decryption")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aDismissedExpiredUtDcannotDisplaceAStillPendingSuppression()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString keepRoom = QStringLiteral("!keep-inbox:example.org");
    const QString otherRoom = QStringLiteral("!dismiss-inbox:example.org");
    const QString laterRoom = QStringLiteral("!later-inbox:example.org");

    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(keepRoom, QStringLiteral("$x")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$x"));

    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(otherRoom, QStringLiteral("$k")));
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), otherRoom},
                                  {QStringLiteral("redacts"), QStringLiteral("$k")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$x"));

    for (int i = 0; i < 2047; ++i) {
        const QString id = QStringLiteral("$later%1").arg(i);
        m_fake->pushEvent(handleOf(*host), undecryptableEvent(laterRoom, id));
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), laterRoom},
                                      {QStringLiteral("redacts"), id}});
        host->drainOnce();
        QCOMPARE(m_inbox->count(), 1);
    }
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$x"));

    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), keepRoom},
                                  {QStringLiteral("redacts"), QStringLiteral("$x")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(otherRoom, QStringLiteral("$k"),
                                     QStringLiteral("late decryption")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aDismissedPlaceholderSurvivesProducerWindowEviction()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!inflight-inbox:example.org");
    const QString laterRoom = QStringLiteral("!inflight-later:example.org");

    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$k")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$k")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    for (int i = 0; i < 2048; ++i) {
        const QString id = QStringLiteral("$later%1").arg(i);
        m_fake->pushEvent(handleOf(*host), undecryptableEvent(laterRoom, id));
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), laterRoom},
                                      {QStringLiteral("redacts"), id}});
        host->drainOnce();
    }
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$k"),
                                     QStringLiteral("late decryption")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::aRoomReadDismissalSurvivesInFlightProducerEviction()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!inflight-read:example.org");
    const QString otherRoom = QStringLiteral("!inflight-read-newer:example.org");
    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 1, 0, kHasUnread | kEncryptionKnown}},
                      0, true);
    host->drainOnce();
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$x")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$x"));

    for (int i = 0; i < 2048; ++i) {
        const QString id = QStringLiteral("$newer%1").arg(i);
        m_fake->pushEvent(handleOf(*host), undecryptableEvent(otherRoom, id));
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), otherRoom},
                                      {QStringLiteral("redacts"), id}});
        host->drainOnce();
        QCOMPARE(m_inbox->count(), 1);
    }
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$x"));

    m_fake->setCounts(handleOf(*host),
                      QJsonArray{QJsonArray{room, 0, 0, kEncryptionKnown}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$x"),
                                     QStringLiteral("late decryption")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);
}

void BackgroundHostTest::producerExpiryRetiresSuppressionButInFlightRemains()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!lifecycle-inbox:example.org");

    for (const QString &id : { QStringLiteral("$a"), QStringLiteral("$b"),
                               QStringLiteral("$c") }) {
        m_fake->pushEvent(handleOf(*host), undecryptableEvent(room, id));
        host->drainOnce();
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), room},
                                      {QStringLiteral("redacts"), id}});
        host->drainOnce();
    }
    QCOMPARE(m_inbox->count(), 0);

    // $b models take-without-enqueue; $c models producer FIFO retirement.
    for (int i = 0; i < 3; ++i) {
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_utd_expired")},
                                      {QStringLiteral("room_id"), room},
                                      {QStringLiteral("event_id"), QStringLiteral("$b")},
                                      {QStringLiteral("reason"), QStringLiteral("undecryptable")}});
        host->drainOnce();
    }
    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_utd_expired")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("event_id"), QStringLiteral("$c")},
                                  {QStringLiteral("reason"), QStringLiteral("evicted")}});
    host->drainOnce();

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$a"),
                                     QStringLiteral("late a")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 0);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$b"),
                                     QStringLiteral("late b")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);

    m_fake->pushEvent(handleOf(*host),
                      decryptedEvent(room, QStringLiteral("$c"),
                                     QStringLiteral("late c")));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 2);
    QStringList ids;
    for (int row = 0; row < m_inbox->count(); ++row) {
        ids << m_inbox->entryAt(row).value(QStringLiteral("eventId")).toString();
    }
    QVERIFY(ids.contains(QStringLiteral("$b")));
    QVERIFY(ids.contains(QStringLiteral("$c")));
    QVERIFY(!ids.contains(QStringLiteral("$a")));
}

void BackgroundHostTest::aGatedDecryptionDropsOnlyItsInboxPlaceholder()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!gated-utd:example.org");
    const QString originalId = QStringLiteral("$original");
    const QString gatedId = QStringLiteral("$gated");
    const QString pendingId = QStringLiteral("$pending");

    m_fake->pushEvent(handleOf(*host),
                      timelineEvent(room, originalId, QStringLiteral("@carol:example.org")));
    m_fake->pushEvent(handleOf(*host), undecryptableEvent(room, gatedId));
    m_fake->pushEvent(handleOf(*host), undecryptableEvent(room, pendingId));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 3);

    const auto expire = [&](const QString &eventId, const QString &reason) {
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_utd_expired")},
                                      {QStringLiteral("room_id"), room},
                                      {QStringLiteral("event_id"), eventId},
                                      {QStringLiteral("reason"), reason}});
        host->drainOnce();
    };
    expire(gatedId, QStringLiteral("gated"));
    QCOMPARE(m_inbox->count(), 2);
    expire(pendingId, QStringLiteral("evicted"));
    QCOMPARE(m_inbox->count(), 2);
    expire(originalId, QStringLiteral("gated"));
    QCOMPARE(m_inbox->count(), 2);

    QStringList ids;
    for (int row = 0; row < m_inbox->count(); ++row) {
        const QVariantMap entry = m_inbox->entryAt(row);
        const QString id = entry.value(QStringLiteral("eventId")).toString();
        ids.append(id);
        if (id == originalId)
            QCOMPARE(entry.value(QStringLiteral("preview")).toString(),
                     QStringLiteral("fixture body"));
    }
    QVERIFY(ids.contains(originalId));
    QVERIFY(ids.contains(pendingId));
    QVERIFY(!ids.contains(gatedId));
}

void BackgroundHostTest::aRedactedInFlightEditSurvivesInvalidationChurn()
{
    m_settings->setActiveAccountUserId(kBob);
    m_activity->setActiveUserId(kBob);
    auto host = makeHost(kAlice, QStringLiteral("Alice"));
    m_activity->setLiveState(kAlice, AccountActivityModel::Running);
    const QString room = QStringLiteral("!absent-inflight:example.org");
    const QString newerRoom = QStringLiteral("!absent-inflight-newer:example.org");
    const QString churnRoom = QStringLiteral("!absent-inflight-churn:example.org");
    const QString sender = QStringLiteral("@carol:example.org");

    m_fake->pushEvent(handleOf(*host), timelineEvent(room, QStringLiteral("$original"), sender));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));

    const QString was = m_settings->activeAccountUserId();
    m_settings->setActiveAccountUserId(kAlice);
    m_settings->setRoomNotificationMode(room, roomunread::kModeMentions);
    m_settings->setRoomNotificationModeUnsynced(room, true, roomunread::kModeMentions);
    m_settings->setActiveAccountUserId(was);
    m_fake->pushEvent(handleOf(*host),
                      undecryptableEvent(room, QStringLiteral("$edit"), false));
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);

    for (int i = 0; i < 2048; ++i) {
        const QString id = QStringLiteral("$newer%1").arg(i);
        m_fake->pushEvent(handleOf(*host), undecryptableEvent(newerRoom, id));
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), newerRoom},
                                      {QStringLiteral("redacts"), id}});
        host->drainOnce();
    }
    QCOMPARE(m_inbox->count(), 1);

    m_fake->pushEvent(handleOf(*host),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                  {QStringLiteral("room_id"), room},
                                  {QStringLiteral("redacts"), QStringLiteral("$edit")}});
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);

    for (int i = 0; i < 2100; ++i) {
        m_fake->pushEvent(handleOf(*host),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("event_redacted")},
                                      {QStringLiteral("room_id"), churnRoom},
                                      {QStringLiteral("redacts"),
                                       QStringLiteral("$churn%1").arg(i)}});
    }
    for (int pass = 0; handleOf(*host)->status.queuedEvents > 0 && pass < 60; ++pass)
        host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);

    QJsonObject decrypted = decryptedEvent(room, QStringLiteral("$edit"),
                                           QStringLiteral("redacted edit body"));
    QJsonObject inner = decrypted.value(QStringLiteral("event")).toObject();
    inner.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
    inner.insert(QStringLiteral("new_body"), QStringLiteral("redacted edit body"));
    inner.insert(QStringLiteral("mentions_me"), true);
    decrypted.insert(QStringLiteral("event"), inner);
    m_fake->pushEvent(handleOf(*host), decrypted);
    host->drainOnce();
    QCOMPARE(m_inbox->count(), 1);
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$original"));
    QCOMPARE(m_inbox->entryAt(0).value(QStringLiteral("preview")).toString(),
             QStringLiteral("fixture body"));
}

QTEST_MAIN(BackgroundHostTest)
#include "BackgroundHostTest.moc"
