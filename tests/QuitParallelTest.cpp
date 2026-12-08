
#include "support/LabsAppHarness.h"

#include "calls/CallController.h"
#include "calls/CallMediaBackend.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

using namespace labstest;

namespace {

class QuitHangupClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsCallSignaling() const override { return true; }
    quint64 callInvite(const QString &roomId, const QString &callId,
                       const QString &partyId, const QString &offerType,
                       const QString &offerSdp, quint64 lifetimeMs,
                       const QString &invitee,
                       const QString &streamMetadataJson) override
    {
        Q_UNUSED(roomId); Q_UNUSED(callId); Q_UNUSED(partyId);
        Q_UNUSED(offerType); Q_UNUSED(offerSdp); Q_UNUSED(lifetimeMs);
        Q_UNUSED(invitee); Q_UNUSED(streamMetadataJson);
        ++invites;
        return ++opCounter;
    }
    quint64 callHangup(const QString &roomId, const QString &callId,
                       const QString &partyId,
                       const QString &reason) override
    {
        Q_UNUSED(roomId); Q_UNUSED(callId); Q_UNUSED(partyId);
        Q_UNUSED(reason);
        if (order)
            order->append(QStringLiteral("hangup"));
        hangupOps.append(++opCounter);
        return refuseHangupDispatch ? 0 : opCounter;
    }
    quint64 callSelectAnswer(const QString &roomId, const QString &callId,
                             const QString &partyId,
                             const QString &selectedPartyId) override
    {
        Q_UNUSED(roomId); Q_UNUSED(callId); Q_UNUSED(partyId);
        Q_UNUSED(selectedPartyId);
        return ++opCounter;
    }
    void emitSignal(const CallSignal &signal) { Q_EMIT callSignalReceived(signal); }
    void emitSendFinished(quint64 opId, bool ok, const QString &category)
    {
        Q_EMIT callSendFinished(opId, ok, category, QString(), QString());
    }

    QStringList *order = nullptr;
    int invites = 0;
    bool refuseHangupDispatch = false;
    QList<quint64> hangupOps;
    quint64 opCounter = 100;
};

class QuitHangupMedia : public CallMediaBackend
{
public:
    using CallMediaBackend::CallMediaBackend;

    void createOffer(const QString &callId) override { offerRequests.append(callId); }
    void createAnswer(const QString &, const QString &) override {}
    void setRemoteAnswer(const QString &, const QString &) override {}
    void addRemoteCandidate(const QString &, const QString &, const QString &,
                            int) override {}
    void setIceServers(const QStringList &, const QString &,
                       const QString &) override {}
    void close(const QString &callId) override
    {
        closed.append(callId);
        stepsAtClose = app ? app->liveAccountsStepsForTest() : QStringList();
        if (order)
            order->append(QStringLiteral("close"));
    }
    void deliverOffer(const QString &callId, const QString &sdp)
    {
        Q_EMIT offerReady(callId, sdp);
    }
    void deliverConnected(const QString &callId) { Q_EMIT connected(callId); }

    AppController *app = nullptr;
    QStringList *order = nullptr;
    QStringList offerRequests;
    QStringList closed;
    QStringList stepsAtClose;
};

} // namespace

class QuitParallelTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        isolateSettings(m_configHome.path(), m_dataHome.path(),
                        "quit-parallel-test");
    }

    void init() { clearSettings(); }

    void aLiveLegacyCallIsHungUpOnceBeforeLocalCloseAndSyncStop_data()
    {
        QTest::addColumn<QString>("phase");
        QTest::newRow("inviting") << QStringLiteral("inviting");
        QTest::newRow("connecting") << QStringLiteral("connecting");
        QTest::newRow("active") << QStringLiteral("active");
    }

    void aLiveLegacyCallIsHungUpOnceBeforeLocalCloseAndSyncStop()
    {
        QFETCH(QString, phase);
        QuitHangupClient client;
        QuitHangupMedia media;
        QStringList order;
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        client.order = &order;
        media.app = &app;
        media.order = &order;
        app.calls()->setClient(&client);
        app.calls()->setMediaBackend(&media);
        QSignalSpy terminal(app.calls(), &CallController::callEnded);
        QSignalSpy sendFailed(app.calls(), &CallController::sendFailed);

        QVERIFY(app.calls()->placeCallWithOffer(QStringLiteral("!r:x"),
                                                QStringLiteral("v=0 sdp")));
        const QString callId = app.calls()->activeCallId();
        media.deliverOffer(callId, QStringLiteral("v=0 sdp"));
        QCOMPARE(client.invites, 1);
        if (phase != QLatin1String("inviting")) {
            CallSignal answer;
            answer.kind = CallSignal::Kind::Answer;
            answer.roomId = QStringLiteral("!r:x");
            answer.callId = callId;
            answer.partyId = QStringLiteral("peer-party");
            answer.sender = QStringLiteral("@peer:x");
            answer.eventId = QStringLiteral("$answer");
            client.emitSignal(answer);
            QCOMPARE(app.calls()->state(), CallController::State::Connecting);
        }
        if (phase == QLatin1String("active")) {
            media.deliverConnected(callId);
            QCOMPARE(app.calls()->state(), CallController::State::Active);
        }
        QElapsedTimer quit;
        quit.start();
        app.prepareForShutdown();
        QVERIFY2(quit.elapsed() < 8000,
                 qPrintable(QStringLiteral("the quit took %1 ms")
                                .arg(quit.elapsed())));

        QCOMPARE(client.hangupOps.size(), 1);
        QCOMPARE(media.closed.count(callId), 1);
        QCOMPARE(order, QStringList({QStringLiteral("hangup"),
                                     QStringLiteral("close")}));
        QCOMPARE(app.calls()->state(), CallController::State::Ended);
        QCOMPARE(terminal.count(), 1);
        QCOMPARE(sendFailed.count(), 0);

        const int drained =
            app.liveAccountsStepsForTest().indexOf(
                QStringLiteral("quit:actions-drained"));
        const int stopped =
            app.liveAccountsStepsForTest().indexOf(
                QStringLiteral("quit:foreground-stopped"));
        QVERIFY2(drained >= 0,
                 "the queued call send was not drained before sync stopped");
        QVERIFY2(stopped > drained,
                 "sync stopped before the queued call send was drained");
        QVERIFY2(!media.stepsAtClose.contains(
                     QStringLiteral("quit:actions-drained")),
                 "local media closed after the send drain, not immediately");

        app.prepareForShutdown();
        QCOMPARE(client.hangupOps.size(), 1);

        client.emitSendFinished(client.hangupOps.first(), false,
                                QStringLiteral("network"));
        QCOMPARE(app.calls()->state(), CallController::State::Ended);
        QCOMPARE(terminal.count(), 1);
        QCOMPARE(sendFailed.count(), 0);
        QCOMPARE(media.closed.count(callId), 1);
        QCOMPARE(order, QStringList({QStringLiteral("hangup"),
                                     QStringLiteral("close")}));
    }

    void anIdleQuitSendsNoLegacyHangup()
    {
        QuitHangupClient client;
        QuitHangupMedia media;
        QStringList order;
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        client.order = &order;
        media.app = &app;
        media.order = &order;
        app.calls()->setClient(&client);
        app.calls()->setMediaBackend(&media);

        app.prepareForShutdown();

        QVERIFY(client.hangupOps.isEmpty());
        QVERIFY(media.closed.isEmpty());
        QVERIFY(order.isEmpty());
        QVERIFY(!app.liveAccountsStepsForTest().contains(
            QStringLiteral("quit:actions-drained")));
    }

    void aRefusedLegacyHangupDispatchStillClosesLocalMediaAtQuit()
    {
        QuitHangupClient client;
        QuitHangupMedia media;
        QStringList order;
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        client.order = &order;
        client.refuseHangupDispatch = true;
        media.app = &app;
        media.order = &order;
        app.calls()->setClient(&client);
        app.calls()->setMediaBackend(&media);

        QVERIFY(app.calls()->placeCallWithOffer(QStringLiteral("!r:x"),
                                                QStringLiteral("v=0 sdp")));
        const QString callId = app.calls()->activeCallId();
        media.deliverOffer(callId, QStringLiteral("v=0 sdp"));
        CallSignal answer;
        answer.kind = CallSignal::Kind::Answer;
        answer.roomId = QStringLiteral("!r:x");
        answer.callId = callId;
        answer.partyId = QStringLiteral("peer-party");
        answer.sender = QStringLiteral("@peer:x");
        answer.eventId = QStringLiteral("$answer");
        client.emitSignal(answer);
        media.deliverConnected(callId);
        QCOMPARE(app.calls()->state(), CallController::State::Active);

        app.prepareForShutdown();

        QCOMPARE(client.hangupOps.size(), 1);
        QCOMPARE(order, QStringList({QStringLiteral("hangup"),
                                     QStringLiteral("close")}));
        QCOMPARE(media.closed.count(callId), 1);
        QCOMPARE(app.calls()->state(), CallController::State::Ended);
        QVERIFY(app.liveAccountsStepsForTest().contains(
            QStringLiteral("quit:actions-drained")));
    }

    void backgroundAccountsRetireInParallelWithinOneBudget()
    {
        ScriptedLabsBridge bridge;
        BridgeScope bridgeScope(&bridge);
        LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        QVERIFY(startLiveAccounts(app, bridge, { kBob, kCarol }));
        bridge.setRetireDelayMs(300);
        const qint64 quitWallMs = QDateTime::currentMSecsSinceEpoch();

        QElapsedTimer quit;
        quit.start();
        app.prepareForShutdown();
        const qint64 tookMs = quit.elapsed();

        QCOMPARE(bridge.callsFor(QStringLiteral("destroyAndReport"), kBob), 1);
        QCOMPARE(bridge.callsFor(QStringLiteral("destroyAndReport"), kCarol), 1);
        const qint64 bobAt = bridge.firstAtMs(QStringLiteral("shutdownTasks"), kBob);
        const qint64 carolAt = bridge.firstAtMs(QStringLiteral("shutdownTasks"), kCarol);
        QVERIFY(bobAt >= 0 && carolAt >= 0);
        QVERIFY2(qAbs(bobAt - carolAt) < 600,
                 qPrintable(QStringLiteral("hosts retired one after another: %1 ms apart")
                                .arg(qAbs(bobAt - carolAt))));
        QVERIFY2(tookMs < 6000, qPrintable(QStringLiteral("%1 ms").arg(tookMs)));
        for (const auto &call : bridge.log()) {
            if (call.name == QStringLiteral("destroyAndReport"))
                QVERIFY(!call.onGuiThread);
        }
        const QStringList steps = app.liveAccountsStepsForTest();
        const int begun = int(steps.indexOf(QStringLiteral("quit:begin")));
        const int stopped =
            int(steps.indexOf(QStringLiteral("quit:foreground-stopped")));
        const int drained = int(steps.indexOf(QStringLiteral("quit:drained")));
        QVERIFY(begun >= 0);
        QVERIFY(begun < stopped);
        QVERIFY(stopped < drained);
        QVERIFY(app.settings()->lastLiveAtFor(kAlice) >= quitWallMs);
    }

    void aHostStillRestoringPastTheBudgetIsReported()
    {
        ScriptedLabsBridge bridge;
        BridgeScope bridgeScope(&bridge);
        LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        bridge.setStartingHeld(kBob, true);
        QVERIFY(startLiveAccounts(app, bridge, { kBob }));
        app.setLiveAccountsQuitBudgetMsForTest(500);
        QTest::ignoreMessage(
            QtWarningMsg,
            QRegularExpression(QStringLiteral(
                "quit before restore finished, tokens current as of last "
                "persist acct=")));
        QTest::ignoreMessage(
            QtWarningMsg,
            QRegularExpression(QStringLiteral(
                "background accounts did not all retire within \\d+ ms at "
                "quit; still restoring: 1")));

        QElapsedTimer quit;
        quit.start();
        app.prepareForShutdown();
        QVERIFY2(quit.elapsed() < 8000, "the quit outlived its budget");
        QVERIFY(app.liveAccountsStepsForTest().contains(
            QStringLiteral("quit:over-budget")));
        QVERIFY(!app.liveAccountsStepsForTest().contains(
            QStringLiteral("quit:drained")));
        QCOMPARE(bridge.callsFor(QStringLiteral("finalSessionTokens"), kBob), 0);
    }

    void aHostStuckRestoringDoesNotDropAnotherAccountsHandback()
    {
        ScriptedLabsBridge bridge;
        BridgeScope bridgeScope(&bridge);
        LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveAccountsAndSignInAlice(app);
        QVERIFY(startLiveAccounts(app, bridge, { kCarol }));
        QTRY_COMPARE_WITH_TIMEOUT(int(app.sessionPoolForTest()->liveState(kCarol)),
                                  int(AccountActivityModel::Running), kHostStartTimeoutMs);
        bridge.setStartingHeld(kBob, true);
        bridge.setAccessToken(kBob, QStringLiteral("bob-token-fixture"));
        app.settings()->setKeepRunningFor(kBob, true);
        QTRY_VERIFY_WITH_TIMEOUT(app.sessionPoolForTest()->holdsStore(kBob),
                                 kHostStartTimeoutMs);
        QCOMPARE(int(app.sessionPoolForTest()->liveState(kBob)),
                 int(AccountActivityModel::Starting));
        const QString before = app.settings()->accessTokenFor(kCarol);
        QVERIFY(!before.isEmpty());
        bridge.setAccessToken(kCarol, QStringLiteral("carol-rotated-at-quit"));
        app.setLiveAccountsQuitBudgetMsForTest(1500);
        QTest::ignoreMessage(
            QtWarningMsg,
            QRegularExpression(QStringLiteral(
                "quit before restore finished, tokens current as of last "
                "persist acct=")));
        QTest::ignoreMessage(
            QtWarningMsg,
            QRegularExpression(QStringLiteral(
                "background accounts did not all retire within \\d+ ms at "
                "quit; still restoring: 1")));
        app.prepareForShutdown();
        QCOMPARE(bridge.callsFor(QStringLiteral("destroyAndReport"), kCarol), 1);
        QCOMPARE(app.settings()->accessTokenFor(kCarol),
                 QStringLiteral("carol-rotated-at-quit"));
        QCOMPARE(bridge.callsFor(QStringLiteral("finalSessionTokens"), kBob), 0);
    }

    void aControllerDestroyedWithoutAQuitStillRetiresItsHosts()
    {
        ScriptedLabsBridge bridge;
        BridgeScope bridgeScope(&bridge);
        LabsEnvScope env(true);
        {
            AppController app(AppController::MockBackend, false,
                              inMemoryKeyring());
            saveAccountsAndSignInAlice(app);
            QVERIFY(startLiveAccounts(app, bridge, { kBob }));
        }
        QCOMPARE(bridge.callsFor(QStringLiteral("destroyAndReport"), kBob), 1);
    }

    void theLegacyHangupIsRequestedAfterTheGroupCallAndBeforeSyncStops()
    {
        const QString source = sourceOf(QStringLiteral("src/app/AppController.cpp"));
        QVERIFY(!source.isEmpty());
        const QString body =
            bodyOf(source, QStringLiteral("void AppController::prepareForShutdown()"));
        QVERIFY(!body.isEmpty());
        const qsizetype leave = body.indexOf(QStringLiteral("m_groupCall->leave()"));
        const qsizetype hangup = body.indexOf(QStringLiteral("m_calls->hangup()"));
        const qsizetype drain =
            body.indexOf(QStringLiteral("drainShutdownActions()"));
        const qsizetype stop = body.indexOf(QStringLiteral("m_client->stopSync()"));
        QVERIFY(leave >= 0);
        QVERIFY2(hangup > leave,
                 "the legacy hangup is not requested after the group-call leave");
        QVERIFY2(drain > hangup,
                 "the queued call send is not drained after the hangup");
        QVERIFY2(stop > drain,
                 "sync stops before the queued call send is drained");
    }

    // The foreground's own store close starts BEFORE the background
    // accounts are awaited, so the two run side by side within one budget
    // (contract §6.6) rather than one after the other. The mock backend has
    // no store to close, so this is read from the source: in
    // prepareForShutdown(), after the foreground's stopSync() and before
    // waitForQuit(). Fails with: the call moved after the wait, or removed.
    void theForegroundStartsClosingBeforeTheWait()
    {
        const QString source = sourceOf(QStringLiteral("src/app/AppController.cpp"));
        QVERIFY(!source.isEmpty());
        const QString body =
            bodyOf(source, QStringLiteral("void AppController::prepareForShutdown()"));
        QVERIFY(!body.isEmpty());
        const qsizetype stop = body.indexOf(QStringLiteral("m_client->stopSync()"));
        const qsizetype hook = body.indexOf(QStringLiteral("\"beginQuitRetirement\""));
        const qsizetype wait = body.indexOf(QStringLiteral("m_sessionPool->waitForQuit("));
        QVERIFY(stop >= 0);
        QVERIFY2(hook > stop, "the foreground store close is not started after its stopSync()");
        QVERIFY2(wait > hook, "the background accounts are awaited before the foreground starts closing");
    }

    void theForegroundQuitHookExists()
    {
        const QString header =
            sourceOf(QStringLiteral("src/matrix/RustSdkMatrixClient.h"));
        QVERIFY(!header.isEmpty());
        QVERIFY2(header.contains(QRegularExpression(QStringLiteral(
                     "Q_INVOKABLE\\s+void\\s+beginQuitRetirement\\s*\\(\\s*\\)"))),
                 "RustSdkMatrixClient has no Q_INVOKABLE beginQuitRetirement(): "
                 "the quit waits for the foreground and the background accounts "
                 "one after the other");
    }

private:
    static QString sourceOf(const QString &relative)
    {
        QFile file(QStringLiteral(SOURCE_DIR "/") + relative);
        if (!file.open(QIODevice::ReadOnly))
            return QString();
        return QString::fromUtf8(file.readAll());
    }
    static QString bodyOf(const QString &source, const QString &signature)
    {
        const qsizetype start = source.indexOf(signature);
        if (start < 0)
            return QString();
        const qsizetype end = source.indexOf(QStringLiteral("\n}\n"), start);
        return source.mid(start, end < 0 ? -1 : end - start);
    }

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(QuitParallelTest)
#include "QuitParallelTest.moc"
