#include "support/LabsAppHarness.h"

#include "calls/CallController.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "media/SharedPlaybackController.h"
#include "media/SharedPlaybackPlayer.h"

#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace labstest;

namespace {
const QString kRoom = QStringLiteral("!room:example.org");
const QString kSession = QStringLiteral("$session:example.org");
const QString kSource = QStringLiteral("$media:example.org");
const QString kRev = QStringLiteral(
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
const QString kControlId = QStringLiteral("11111111111111111111111111111111");
const QString kRemote = QStringLiteral("@bob:example.org");
const QString kMediaKey = QStringLiteral("mk-shared");
constexpr quint64 kMaxMs = 14'400'000;

QVariantMap relation()
{
    QVariantMap value;
    value.insert(QStringLiteral("rel_type"), QStringLiteral("m.reference"));
    value.insert(QStringLiteral("event_id"), kSession);
    return value;
}

QVariantMap controlContent(bool playing)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("control"));
    content.insert(QStringLiteral("clock"), 5);
    content.insert(QStringLiteral("control_id"), kControlId);
    content.insert(QStringLiteral("source_revision"), kRev);
    content.insert(QStringLiteral("position_ms"), 1000);
    content.insert(QStringLiteral("playing"), playing);
    content.insert(QStringLiteral("rate_milli"), 1000);
    content.insert(QStringLiteral("m.relates_to"), relation());
    return content;
}

QVariantMap sampleContent(const QString &nonce)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("sample"));
    content.insert(QStringLiteral("clock"), 5);
    content.insert(QStringLiteral("control_id"), kControlId);
    content.insert(QStringLiteral("source_revision"), kRev);
    content.insert(QStringLiteral("position_ms"), 1000);
    content.insert(QStringLiteral("sample_seq"), 1);
    content.insert(QStringLiteral("playing"), true);
    content.insert(QStringLiteral("m.relates_to"), relation());
    if (!nonce.isEmpty()) {
        QVariantMap entry;
        entry.insert(QStringLiteral("request_id"), nonce);
        entry.insert(QStringLiteral("requester_user_id"), kAlice);
        content.insert(QStringLiteral("replies"), QVariantList{ entry });
    }
    return content;
}

class CallClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsCallSignaling() const override { return true; }
    quint64 callInvite(const QString &, const QString &, const QString &,
                       const QString &, const QString &, quint64,
                       const QString &, const QString &) override
    {
        return ++opCounter;
    }
    quint64 callHangup(const QString &, const QString &, const QString &,
                       const QString &) override
    {
        return ++opCounter;
    }

    quint64 opCounter = 100;
};

quint64 join(AppController &app)
{
    auto *controller = app.sharedPlayback();
    Q_ASSERT(controller);
    const quint64 generation =
        controller->join(kRoom, kSession, kSource, kRev, kMaxMs);
    Q_ASSERT(generation != 0);
    controller->sourceReady(generation);
    return generation;
}

void deliver(AppController &app, const QString &eventId,
             const QVariantMap &content)
{
    auto *controller = app.sharedPlayback();
    controller->handlePlaybackEvent(kRoom, kSession, eventId, kRemote, content,
                                     false, false, controller->viewGeneration());
}

} // namespace

class SharedPlaybackWiringTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        isolateSettings(m_configHome.path(), m_dataHome.path(),
                        "shared-playback-wiring-test");
    }

    void init() { clearSettings(); }

    void sessionRedactionEndsControllerAndUnloadsPlayer()
    {
        int pins = 0;
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        auto *controller = app.sharedPlayback();
        auto *player = app.sharedPlaybackPlayer();
        QVERIFY(controller && player);
        QCOMPARE(controller->accountId(), kAlice);
        QCOMPARE(player->accountIdForTest(), kAlice);
        player->setPlayableOpsForTest({
            [](const QString &) { return QString(); },
            [&pins](const QString &) { ++pins; },
            [](const QString &) {},
            [](const QString &) {},
        });
        const quint64 generation = join(app);
        QVERIFY(player->load(generation, kMediaKey) != 0);
        QCOMPARE(player->mediaKey(), kMediaKey);

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->eventRedacted(kRoom, kSession);

        QCOMPARE(controller->state(), SharedPlaybackController::State::Ended);
        QCOMPARE(player->mediaKey(), QString());
        QVERIFY(!player->loaded());
        QCOMPARE(pins, 0);
    }

    void sourceEditFromAnotherRoomDoesNotInvalidateThePlayer()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        auto *controller = app.sharedPlayback();
        auto *player = app.sharedPlaybackPlayer();
        QVERIFY(controller && player);
        player->setPlayableOpsForTest({
            [](const QString &) { return QString(); },
            [](const QString &) {},
            [](const QString &) {},
            [](const QString &) {},
        });
        const quint64 generation = join(app);
        QVERIFY(player->load(generation, kMediaKey) != 0);

        TimelineEvent edited;
        edited.eventId = kSource;
        edited.roomId = QStringLiteral("!other:example.org");
        edited.edited = true;
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->eventChangedAt(QStringLiteral("!other:example.org"), 0,
                                     edited);
        QCOMPARE(player->mediaKey(), kMediaKey);
        QVERIFY(controller->state() != SharedPlaybackController::State::Error);

        edited.roomId = kRoom;
        Q_EMIT mock->eventChangedAt(kRoom, 0, edited);
        QCOMPARE(controller->state(), SharedPlaybackController::State::Error);
        QCOMPARE(player->mediaKey(), QString());
        QVERIFY(!player->loaded());
    }

    void loggedOutClearsSessionPlayerAccountAndPendingStart()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        auto *controller = app.sharedPlayback();
        auto *player = app.sharedPlaybackPlayer();
        QVERIFY(controller && player);
        player->setPlayableOpsForTest({
            [](const QString &) { return QString(); },
            [](const QString &) {},
            [](const QString &) {},
            [](const QString &) {},
        });
        const quint64 generation = join(app);
        QVERIFY(player->load(generation, kMediaKey) != 0);
        app.setSharedPlaybackPendingForTest(
            4242, QVariantMap{ { QStringLiteral("revision"), kRev } }, kRoom,
            kSource);
        QVERIFY(app.hasSharedPlaybackPendingForTest());

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->loggedOut();

        QCOMPARE(controller->sessionId(), QString());
        QCOMPARE(controller->accountId(), QString());
        QCOMPARE(player->accountIdForTest(), QString());
        QCOMPARE(player->mediaKey(), QString());
        QVERIFY(!app.hasSharedPlaybackPendingForTest());

        Q_EMIT mock->productEventFinished(
            4242, int(MatrixClient::ProductEventKind::PlaybackSession), kRoom,
            QString(), kSession, 0, true, true, QString(), kSource, QString());
        QVERIFY(app.sharedPlaybackInvitation().isEmpty());
    }

    void accountSwitchClearsPendingStart()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        app.setSharedPlaybackPendingForTest(
            4243, QVariantMap{ { QStringLiteral("revision"), kRev } }, kRoom,
            kSource);
        QVERIFY(app.hasSharedPlaybackPendingForTest());

        app.switchToAccount(kBob);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(app.loggedIn(), 10000);
        QVERIFY(!app.hasSharedPlaybackPendingForTest());

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->productEventFinished(
            4243, int(MatrixClient::ProductEventKind::PlaybackSession), kRoom,
            QString(), kSession, 0, true, true, QString(), kSource, QString());
        QVERIFY(app.sharedPlaybackInvitation().isEmpty());
    }

    void liveCallRevokesFollowConsentWithoutStartingPlayback()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        auto *controller = app.sharedPlayback();
        QVERIFY(controller);
        join(app);
        QSignalSpy starts(controller,
                          &SharedPlaybackController::startRequested);
        deliver(app, QStringLiteral("$control:example.org"),
                controlContent(true));
        QVERIFY(controller->armFollow());
        const QString nonce = controller->pendingNonce();
        QVERIFY(nonce.size() == 32);
        deliver(app, QStringLiteral("$sample:example.org"),
                sampleContent(nonce));
        QCOMPARE(starts.count(), 1);
        QVERIFY(controller->followArmed());

        CallClient client;
        app.calls()->setClient(&client);
        QVERIFY(app.calls()->placeCallWithOffer(kRoom,
                                                QStringLiteral("v=0 sdp")));
        QCOMPARE(app.calls()->state(), CallController::State::Inviting);
        QVERIFY(!controller->followArmed());
        QCOMPARE(starts.count(), 1);

        deliver(app, QStringLiteral("$sample-2:example.org"),
                sampleContent(QString()));
        QCOMPARE(starts.count(), 1);

        QVERIFY(app.calls()->hangup());
        QCOMPARE(starts.count(), 1);
    }

    void extraPanesReceiveWorkPermits()
    {
        QFile file(QStringLiteral(SOURCE_DIR "/src/app/AppController.cpp"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(file.readAll());
        const qsizetype start =
            source.indexOf(QStringLiteral("void AppController::wireExtraPane("));
        QVERIFY(start >= 0);
        const qsizetype end = source.indexOf(QStringLiteral("\n}\n"), start);
        QVERIFY(end > start);
        const QString body = source.mid(start, end - start);
        QVERIFY(body.contains(QStringLiteral(
            "composer->attachments()->setWorkPermits(")));
        QVERIFY(body.contains(QStringLiteral(
            "thread->attachments()->setWorkPermits(")));
        QVERIFY(source.contains(QStringLiteral("m_panes->panes()")));
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(SharedPlaybackWiringTest)
#include "SharedPlaybackWiringTest.moc"
