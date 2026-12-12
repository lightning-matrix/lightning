#include <QJsonDocument>
#include <QSet>
#include <QSignalSpy>
#include <QStringList>
#include <QtTest/QtTest>

#include "media/SharedPlaybackController.h"

namespace {
const QString ROOM = QStringLiteral("!playback:example.org");
const QString SESSION = QStringLiteral("$session:example.org");
const QString SOURCE = QStringLiteral("$media:example.org");
const QString REV = QStringLiteral(
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
const QString ALICE = QStringLiteral("@alice:example.org");
const QString BOB = QStringLiteral("@bob:example.org");
const QString CAROL = QStringLiteral("@carol:example.org");
const QString MID_ID = QStringLiteral("11111111111111111111111111111111");
const QString HIGH_ID = QStringLiteral("ffffffffffffffffffffffffffffffff");
constexpr quint64 MAX_MS = 14'400'000;
constexpr quint64 VIEW = 7;

QVariantMap relation()
{
    QVariantMap value;
    value.insert(QStringLiteral("rel_type"), QStringLiteral("m.reference"));
    value.insert(QStringLiteral("event_id"), SESSION);
    return value;
}

QVariantMap control(quint64 clock, const QString &controlId, qint64 position,
                    bool playing)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("control"));
    content.insert(QStringLiteral("clock"), clock);
    content.insert(QStringLiteral("control_id"), controlId);
    content.insert(QStringLiteral("source_revision"), REV);
    content.insert(QStringLiteral("position_ms"), position);
    content.insert(QStringLiteral("playing"), playing);
    content.insert(QStringLiteral("rate_milli"), 1000);
    content.insert(QStringLiteral("m.relates_to"), relation());
    return content;
}

QVariantMap sample(quint64 clock, const QString &controlId, quint64 seq,
                   qint64 position, bool playing,
                   const QVariantList &replies = {})
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("sample"));
    content.insert(QStringLiteral("clock"), clock);
    content.insert(QStringLiteral("control_id"), controlId);
    content.insert(QStringLiteral("source_revision"), REV);
    content.insert(QStringLiteral("position_ms"), position);
    content.insert(QStringLiteral("sample_seq"), seq);
    content.insert(QStringLiteral("playing"), playing);
    content.insert(QStringLiteral("m.relates_to"), relation());
    if (!replies.isEmpty())
        content.insert(QStringLiteral("replies"), replies);
    return content;
}

QVariantMap endControl(quint64 clock, const QString &controlId)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("end"));
    content.insert(QStringLiteral("clock"), clock);
    content.insert(QStringLiteral("control_id"), controlId);
    content.insert(QStringLiteral("source_revision"), REV);
    content.insert(QStringLiteral("m.relates_to"), relation());
    return content;
}

QVariantList reply(const QString &nonce, const QString &requester)
{
    QVariantMap entry;
    entry.insert(QStringLiteral("request_id"), nonce);
    entry.insert(QStringLiteral("requester_user_id"), requester);
    return { entry };
}

QVariantMap requestSample(quint64 clock, const QString &controlId,
                          const QString &nonce)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("request_sample"));
    content.insert(QStringLiteral("clock"), clock);
    content.insert(QStringLiteral("control_id"), controlId);
    content.insert(QStringLiteral("source_revision"), REV);
    content.insert(QStringLiteral("nonce"), nonce);
    content.insert(QStringLiteral("m.relates_to"), relation());
    return content;
}

struct Harness {
    SharedPlaybackController controller;
    qint64 now = 1'000;
    QSignalSpy starts{ &controller,
                       &SharedPlaybackController::startRequested };
    QSignalSpy pauses{ &controller,
                       &SharedPlaybackController::pauseRequested };
    QSignalSpy requests{ &controller,
                         &SharedPlaybackController::sampleRequested };
    QSignalSpy seeks{ &controller, &SharedPlaybackController::seekRequested };
    QSignalSpy controls{ &controller,
                         &SharedPlaybackController::controlPublished };
    QSignalSpy samples{ &controller,
                        &SharedPlaybackController::samplePublished };
    QSignalSpy releases{ &controller,
                         &SharedPlaybackController::subscriptionReleased };

    Harness()
    {
        controller.setMonotonicClockForTest([this] { return now; });
        controller.setAccount(ALICE, 1);
    }

    quint64 joinReady()
    {
        const quint64 generation =
            controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
        controller.setViewGeneration(VIEW);
        controller.sourceReady(generation);
        return generation;
    }

    void deliver(const QString &eventId, const QString &sender,
                 const QVariantMap &content, bool fromHistory = false)
    {
        controller.handlePlaybackEvent(ROOM, SESSION, eventId, sender, content,
                                       false, fromHistory, VIEW);
    }

    void deliverControl(quint64 clock, const QString &controlId,
                        const QString &sender, qint64 position, bool playing,
                        const QString &eventId)
    {
        deliver(eventId, sender, control(clock, controlId, position, playing));
    }

    void deliverSample(quint64 clock, const QString &controlId, quint64 seq,
                       const QString &sender, qint64 position, bool playing,
                       const QVariantList &replies, const QString &eventId,
                       bool fromHistory = false,
                       std::optional<qint64> ageMs = std::nullopt)
    {
        controller.handlePlaybackEvent(
            ROOM, SESSION, eventId, sender,
            sample(clock, controlId, seq, position, playing, replies),
            false, fromHistory, VIEW, ageMs);
    }

    void deliverEnd(quint64 clock, const QString &controlId,
                    const QString &sender, const QString &eventId)
    {
        deliver(eventId, sender, endControl(clock, controlId));
    }
};
} // namespace

class SharedPlaybackControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void joinLoadsPausedAndJoinAloneNeverStarts()
    {
        Harness h;
        const quint64 generation = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        QVERIFY(generation != 0);
        h.controller.setViewGeneration(VIEW);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        QCOMPARE(h.starts.count(), 0);
        h.controller.sourceReady(generation);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QVERIFY(!h.controller.followArmed());

        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, {},
                        QStringLiteral("$sample:example.org"));
        QCOMPARE(h.starts.count(), 0);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void winningControlSenderIsTheAuthenticatedControlAuthor()
    {
        Harness h;
        h.joinReady();
        QCOMPARE(h.controller.controllerUserId(), QString());

        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control-bob:example.org"));
        QCOMPARE(h.controller.controllerUserId(), BOB);

        h.deliverControl(6, MID_ID, CAROL, 2'000, false,
                         QStringLiteral("$control-carol:example.org"));
        QCOMPARE(h.controller.controllerUserId(), CAROL);

        h.controller.leave();
        QCOMPARE(h.controller.controllerUserId(), QString());
    }

    void remotePlayNeedsArmAndMatchingReply()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        QCOMPARE(h.requests.count(), 1);
        const QString nonce = h.controller.pendingNonce();
        QCOMPARE(nonce.size(), 32);

        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, {},
                        QStringLiteral("$sample-no-reply:example.org"));
        QCOMPARE(h.starts.count(), 0);
        QVERIFY(!h.controller.leaseLive());

        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true,
                        reply(nonce, ALICE),
                        QStringLiteral("$sample-reply:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Following);
        QVERIFY(h.controller.leaseLive());
    }

    void retiredConsentCannotStartTheNextJoin()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString retiredNonce = h.controller.pendingNonce();
        h.controller.leave();

        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control-2:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString freshNonce = h.controller.pendingNonce();
        QVERIFY(retiredNonce != freshNonce);

        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(retiredNonce, ALICE),
                        QStringLiteral("$retired:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true,
                        reply(freshNonce, ALICE),
                        QStringLiteral("$fresh:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void lateSourceReadyAfterLeaveIsIgnored()
    {
        Harness h;
        const quint64 first = h.controller.join(ROOM, SESSION, SOURCE, REV,
                                                MAX_MS);
        h.controller.leave();
        h.controller.sourceReady(first);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);

        const quint64 second = h.controller.join(ROOM, SESSION, SOURCE, REV,
                                                 MAX_MS);
        h.controller.setViewGeneration(VIEW);
        h.controller.sourceReady(first);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        h.controller.sourceReady(second);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void lateSourceReadyAfterAccountSwitchIsIgnored()
    {
        Harness h;
        const quint64 first = h.controller.join(ROOM, SESSION, SOURCE, REV,
                                                MAX_MS);
        h.controller.setAccount(BOB, 2);
        h.controller.sourceReady(first);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);

        const quint64 second = h.controller.join(ROOM, SESSION, SOURCE, REV,
                                                 MAX_MS);
        h.controller.setViewGeneration(VIEW);
        h.controller.sourceReady(first);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        h.controller.sourceReady(second);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void rejoinDoesNotInheritTheOldArm()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$sample:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.controller.leave();
        h.joinReady();
        QVERIFY(!h.controller.followArmed());
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control-2:example.org"));
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, {},
                        QStringLiteral("$sample-2:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void staleNonceIsRejectedUntilAFreshResync()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString oldNonce = h.controller.pendingNonce();
        h.controller.resync();
        const QString freshNonce = h.controller.pendingNonce();
        QVERIFY(oldNonce != freshNonce);

        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(oldNonce, ALICE),
                        QStringLiteral("$stale:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true,
                        reply(freshNonce, ALICE),
                        QStringLiteral("$fresh:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void replyForAnotherAccountIsRejected()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();

        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, CAROL),
                        QStringLiteral("$wrong-account:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$right-account:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void replyFromARetiredConsentGenerationIsRejected()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString retired = h.controller.pendingNonce();
        h.controller.handleCallStarted();
        QVERIFY(!h.controller.followArmed());

        QVERIFY(h.controller.armFollow());
        const QString fresh = h.controller.pendingNonce();
        QVERIFY(retired != fresh);
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(retired, ALICE),
                        QStringLiteral("$retired-consent:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true,
                        reply(fresh, ALICE),
                        QStringLiteral("$fresh-consent:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void replyForAnOldStampIsRejected()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString oldNonce = h.controller.pendingNonce();

        h.now += SharedPlaybackController::kRequestIntervalMs;
        h.deliverControl(6, HIGH_ID, CAROL, 2'000, true,
                         QStringLiteral("$new-control:example.org"));
        const QString freshNonce = h.controller.pendingNonce();
        QVERIFY(freshNonce != oldNonce);

        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(oldNonce, ALICE),
                        QStringLiteral("$old-stamp:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(6, HIGH_ID, 2, CAROL, 2'000, true,
                        reply(freshNonce, ALICE),
                        QStringLiteral("$new-stamp:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void forgedResponderIsRejected()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();

        h.deliverSample(5, MID_ID, 1, CAROL, 1'000, true,
                        reply(nonce, ALICE),
                        QStringLiteral("$forged:example.org"));
        QCOMPARE(h.starts.count(), 0);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$genuine:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void duplicateReplyDoesNotExtendTheLease()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$duplicate:example.org"));
        QCOMPARE(h.starts.count(), 1);
        h.now += SharedPlaybackController::kLeaseMs;
        h.controller.tick(h.now);
        QVERIFY(!h.controller.leaseLive());
        QVERIFY(!h.controller.followArmed());
    }

    void liveLeaseRenewsOnlyWithItsPeriodicChallenge()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString first = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(first, ALICE),
                        QStringLiteral("$first:example.org"));

        h.now = 5'999;
        h.controller.tick(h.now);
        QCOMPARE(h.requests.count(), 1);
        ++h.now;
        h.controller.tick(h.now);
        QCOMPARE(h.requests.count(), 2);
        const QString second = h.controller.pendingNonce();
        QVERIFY(!second.isEmpty());
        QVERIFY(second != first);
        h.deliverSample(5, MID_ID, 2, BOB, 6'000, true, reply(second, ALICE),
                        QStringLiteral("$renewal:example.org"));

        h.now = 21'000;
        h.controller.tick(h.now);
        QVERIFY(h.controller.leaseLive());
        QCOMPARE(h.starts.count(), 1);
        h.now = 26'000;
        h.controller.tick(h.now);
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.pauses.count(), 1);
    }

    void historySampleNeverRenewsTheLease()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();

        h.deliverSample(5, MID_ID, 10, BOB, 5'000, true,
                        reply(nonce, ALICE),
                        QStringLiteral("$history:example.org"), true);
        QCOMPARE(h.starts.count(), 0);
        QVERIFY(!h.controller.leaseLive());
        h.deliverSample(5, MID_ID, 11, BOB, 5'000, true,
                        reply(nonce, ALICE),
                        QStringLiteral("$live:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void oldHighSequenceSamplesAfterReconnectStayPaused()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.pauses.count(), 0);

        h.controller.handleDisconnected();
        QCOMPARE(h.pauses.count(), 1);
        QVERIFY(!h.controller.followArmed());
        h.controller.handleReconnected();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);

        h.deliverSample(5, MID_ID, 500, BOB, 9'000, true, {},
                        QStringLiteral("$old-high:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QVERIFY(!h.controller.leaseLive());
    }

    void leaseExpiryRevokesTheArm()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now += SharedPlaybackController::kLeaseMs;
        h.controller.tick(h.now);
        QVERIFY(!h.controller.leaseLive());
        QVERIFY(!h.controller.followArmed());
        QCOMPARE(h.pauses.count(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);

        h.deliverSample(5, MID_ID, 500, BOB, 9'000, true, {},
                        QStringLiteral("$late-high:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void controlStampChangeKeepsConsentButReChallenges()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString first = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(first, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);
        const int requestsBefore = h.requests.count();

        h.now += SharedPlaybackController::kRequestIntervalMs;
        h.deliverControl(6, HIGH_ID, CAROL, 2'000, true,
                         QStringLiteral("$new-control:example.org"));
        QVERIFY(h.controller.followArmed());
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.pauses.count(), 1);
        QCOMPARE(h.requests.count(), requestsBefore + 1);
        const QString second = h.controller.pendingNonce();
        QVERIFY(first != second);

        h.deliverSample(6, HIGH_ID, 2, CAROL, 2'000, true,
                        reply(second, ALICE),
                        QStringLiteral("$second:example.org"));
        QCOMPARE(h.starts.count(), 2);
    }

    void endIsTerminalAndStopsPlayback()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.deliverEnd(6, HIGH_ID, CAROL,
                     QStringLiteral("$end:example.org"));
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QVERIFY(!h.controller.followArmed());
        QCOMPARE(h.pauses.count(), 1);
        QCOMPARE(h.starts.count(), 1);
    }

    void membershipLossStopsAndEndsTheSession()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.controller.handleMembershipLost();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QVERIFY(!h.controller.followArmed());
        QCOMPARE(h.pauses.count(), 1);
    }

    void callStartRevokesConsentAndDoesNotResumeOnEnd()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString first = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(first, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.controller.handleCallStarted();
        QVERIFY(!h.controller.followArmed());
        QCOMPARE(h.pauses.count(), 1);
        h.controller.handleCallEnded();
        QCOMPARE(h.starts.count(), 1);

        QVERIFY(h.controller.armFollow());
        const QString second = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true,
                        reply(second, ALICE),
                        QStringLiteral("$second:example.org"));
        QCOMPARE(h.starts.count(), 2);
    }

    void callStartPausesLocalPlaybackUntilExplicitPlay()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.starts.count(), 1);

        h.controller.handleCallStarted();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::PausedLocally);
        QCOMPARE(h.pauses.count(), 1);
        QCOMPARE(h.starts.count(), 1);
        h.controller.handleCallEnded();
        QCOMPARE(h.starts.count(), 1);

        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.starts.count(), 2);
    }

    void callStartAfterLocalPauseDoesNotRestartPlayback()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.starts.count(), 1);
        h.controller.pauseLocally();
        QCOMPARE(h.pauses.count(), 1);

        h.controller.handleCallStarted();
        QCOMPARE(h.starts.count(), 1);
        h.controller.handleCallEnded();
        QCOMPARE(h.starts.count(), 1);
    }

    void callStartWhileLoadingWaitsForExplicitArmAfterTheCall()
    {
        Harness h;
        const quint64 generation = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        h.controller.setViewGeneration(VIEW);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        h.controller.handleCallStarted();
        h.controller.sourceReady(generation);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        h.controller.handleCallEnded();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, {},
                        QStringLiteral("$sample:example.org"));
        QCOMPARE(h.starts.count(), 0);
        QVERIFY(!h.controller.followArmed());
    }

    void membershipLossWhileLoadingEndsAndStopsTheTimer()
    {
        Harness h;
        h.controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
        h.controller.setViewGeneration(VIEW);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        h.controller.handleMembershipLost();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QVERIFY(!h.controller.timerActiveForTest());
        QCOMPARE(h.starts.count(), 0);
    }

    void remoteEndWhileLoadingEndsAndCancelsThePendingLoad()
    {
        Harness h;
        const quint64 generation = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        h.controller.setViewGeneration(VIEW);
        h.deliverEnd(5, MID_ID, BOB, QStringLiteral("$end:example.org"));
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QVERIFY(!h.controller.timerActiveForTest());
        h.controller.sourceReady(generation);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QCOMPARE(h.starts.count(), 0);
    }

    void sessionInvalidationEndsWithoutGrantingConsentAgain()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        h.controller.handleSessionInvalidated();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QVERIFY(!h.controller.followArmed());
        QVERIFY(!h.controller.timerActiveForTest());
        QVERIFY(!h.controller.resumeFollowing());
        h.deliverControl(6, HIGH_ID, BOB, 2'000, true,
                         QStringLiteral("$late-control:example.org"));
        QCOMPARE(h.starts.count(), 0);
    }

    void switchingAccountDropsTheJoinedSession()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.controller.setAccount(BOB, 2);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
        QCOMPARE(h.controller.sessionId(), QString());
        QCOMPARE(h.pauses.count(), 1);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, {},
                        QStringLiteral("$old-event:example.org"));
        QCOMPARE(h.starts.count(), 1);
    }

    void bootstrapStopsAfterThreeAttempts()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        QCOMPARE(h.requests.count(), 1);
        QCOMPARE(h.controller.bootstrapAttempts(), 1);

        h.now += SharedPlaybackController::kChallengeTimeoutMs + 1;
        h.controller.tick(h.now);
        QCOMPARE(h.requests.count(), 2);
        QCOMPARE(h.controller.bootstrapAttempts(), 2);

        h.now += SharedPlaybackController::kChallengeTimeoutMs + 1;
        h.controller.tick(h.now);
        QCOMPARE(h.requests.count(), 3);
        QCOMPARE(h.controller.bootstrapAttempts(), 3);

        h.now += SharedPlaybackController::kChallengeTimeoutMs + 1;
        h.controller.tick(h.now);
        QCOMPARE(h.requests.count(), 3);
        QCOMPARE(h.controller.bootstrapAttempts(), 3);
        QVERIFY(h.controller.followArmed());
        QCOMPARE(h.starts.count(), 0);
    }

    void replacingAnActiveSessionRequiresLeave()
    {
        Harness h;
        h.joinReady();
        const quint64 refused = h.controller.join(
            ROOM, QStringLiteral("$other:example.org"), SOURCE, REV, MAX_MS);
        QCOMPARE(refused, quint64(0));
        QCOMPARE(h.controller.sessionId(), SESSION);
        h.controller.leave();
        const quint64 accepted = h.controller.join(
            ROOM, QStringLiteral("$other:example.org"), SOURCE, REV, MAX_MS);
        QVERIFY(accepted != 0);
        h.controller.setViewGeneration(VIEW);
        h.controller.sourceReady(accepted);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void failedSourceRevokesAndRejectsLateCompletion()
    {
        Harness h;
        const quint64 generation = h.controller.join(ROOM, SESSION, SOURCE,
                                                     REV, MAX_MS);
        h.controller.setViewGeneration(VIEW);
        h.controller.sourceReady(generation);
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        h.controller.sourceFailed(generation, QStringLiteral("unsupported"));
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QVERIFY(!h.controller.followArmed());
        h.controller.sourceReady(generation);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
    }

    void localPauseStaysPausedUntilExplicitResume()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.controller.pauseLocally();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::PausedLocally);
        QCOMPARE(h.pauses.count(), 1);
        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, {},
                        QStringLiteral("$remote:example.org"));
        QCOMPARE(h.starts.count(), 1);

        QVERIFY(h.controller.resumeFollowing());
        QCOMPARE(h.starts.count(), 2);
    }

    void anExpiredLeaseCannotResumeBeforeTheTimerRuns()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true, QStringLiteral("$control"));
        QVERIFY(h.controller.armFollow());
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(h.controller.pendingNonce(), ALICE), QStringLiteral("$reply"));
        QCOMPARE(h.starts.count(), 1);
        h.controller.pauseLocally();
        h.now += SharedPlaybackController::kLeaseMs;
        QVERIFY(!h.controller.resumeFollowing());
        QVERIFY(!h.controller.followArmed());
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.starts.count(), 1);
    }

    void anExpiredLeaseCannotAcceptAPlaySampleBeforeTheTimerRuns()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, false, QStringLiteral("$control"));
        QVERIFY(h.controller.armFollow());
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, false,
                        reply(h.controller.pendingNonce(), ALICE), QStringLiteral("$reply"));
        QVERIFY(h.controller.leaseLive());
        h.now += SharedPlaybackController::kLeaseMs;
        h.deliverSample(5, MID_ID, 2, BOB, 2'000, true, {}, QStringLiteral("$delayed"));
        QVERIFY(!h.controller.followArmed());
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.starts.count(), 0);
    }

    void rapidControlChangesKeepTheChallengeRateLimit()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true, QStringLiteral("$control"));
        QVERIFY(h.controller.armFollow());
        QCOMPARE(h.requests.count(), 1);
        for (quint64 clock = 6; clock <= 20; ++clock) {
            h.deliverControl(clock, MID_ID, BOB, 2'000, true,
                             QStringLiteral("$control-%1").arg(clock));
        }
        QCOMPARE(h.requests.count(), 1);
        QVERIFY(h.controller.pendingNonce().isEmpty());
        QVERIFY(h.controller.followArmed());
        h.now += SharedPlaybackController::kRequestIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.requests.count(), 2);
        QCOMPARE(h.requests.last().at(3).toULongLong(), quint64(20));
        h.deliverSample(20, MID_ID, 1, BOB, 2'000, true,
                        reply(h.controller.pendingNonce(), ALICE), QStringLiteral("$fresh"));
        QCOMPARE(h.starts.count(), 1);
    }

    void aControlAtTheRateBoundaryChallengesOnlyTheNewWinner()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true, QStringLiteral("$first"));
        QVERIFY(h.controller.armFollow());
        h.now += 1;
        h.deliverControl(6, MID_ID, BOB, 2'000, true, QStringLiteral("$second"));
        QVERIFY(h.controller.pendingNonce().isEmpty());
        QCOMPARE(h.requests.count(), 1);
        h.now += SharedPlaybackController::kRequestIntervalMs - 1;
        h.deliverControl(7, MID_ID, BOB, 3'000, true, QStringLiteral("$third"));
        QCOMPARE(h.requests.count(), 2);
        QCOMPARE(h.requests.last().at(3).toULongLong(), quint64(7));
        QVERIFY(!h.controller.pendingNonce().isEmpty());
    }

    void equalStampControlsConvergeRegardlessOfDeliveryOrder()
    {
        for (const bool reversed : {false, true}) {
            Harness h;
            h.joinReady();
            if (reversed) {
                h.deliverControl(5, MID_ID, BOB, 2'000, true, QStringLiteral("$z"));
                h.deliverControl(5, MID_ID, BOB, 1'000, false, QStringLiteral("$a"));
            } else {
                h.deliverControl(5, MID_ID, BOB, 1'000, false, QStringLiteral("$a"));
                h.deliverControl(5, MID_ID, BOB, 2'000, true, QStringLiteral("$z"));
            }
            QCOMPARE(h.controller.positionMs(), qint64(1'000));
            QCOMPARE(h.starts.count(), 0);
        }
    }

    void equalSequenceSamplesUseTheSameEventTieBreak()
    {
        for (const bool reversed : {false, true}) {
            Harness h;
            h.joinReady();
            h.deliverControl(5, MID_ID, BOB, 0, true, QStringLiteral("$control"));
            QVERIFY(h.controller.armFollow());
            h.deliverSample(5, MID_ID, 0, BOB, 0, true,
                            reply(h.controller.pendingNonce(), ALICE), QStringLiteral("$reply"));
            if (reversed) {
                h.deliverSample(5, MID_ID, 1, BOB, 2'000, true, {}, QStringLiteral("$z"));
                h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, {}, QStringLiteral("$a"));
            } else {
                h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, {}, QStringLiteral("$a"));
                h.deliverSample(5, MID_ID, 1, BOB, 2'000, true, {}, QStringLiteral("$z"));
            }
            QCOMPARE(h.controller.positionMs(), qint64(1'000));
        }
    }

    void noncesAreFreshPerChallenge()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString first = h.controller.pendingNonce();
        QCOMPARE(first.size(), 32);
        for (const QChar ch : first) {
            QVERIFY((ch >= QLatin1Char('0') && ch <= QLatin1Char('9'))
                    || (ch >= QLatin1Char('a') && ch <= QLatin1Char('f')));
        }
        h.controller.resync();
        const QString second = h.controller.pendingNonce();
        QCOMPARE(second.size(), 32);
        QVERIFY(first != second);
    }

    void interpolatesThePositionFromItsMonotonicReceipt()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.controller.positionMs(), qint64(1'000));

        h.now += 1'500;
        h.controller.tick(h.now);
        QCOMPARE(h.controller.positionMs(), qint64(2'500));
        h.now += 500;
        h.controller.tick(h.now);
        QCOMPARE(h.controller.positionMs(), qint64(3'000));
    }

    void knownDeliveryAgeOffsetsTheInitialPosition()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"), false, 1'500);
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.starts.at(0).at(0).toLongLong(), qint64(2'500));
    }

    void outOfRangeDeliveryAgeAddsNoCorrection()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"), false, 9'000);
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.starts.at(0).at(0).toLongLong(), qint64(1'000));
    }

    void smallDriftDoesNotSeekAndCorrectionsAreRateCapped()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now = 2'000;
        h.deliverSample(5, MID_ID, 2, BOB, 2'400, true, {},
                        QStringLiteral("$small:example.org"));
        QCOMPARE(h.seeks.count(), 0);

        h.now = 3'000;
        h.deliverSample(5, MID_ID, 3, BOB, 6'000, true, {},
                        QStringLiteral("$large:example.org"));
        QCOMPARE(h.seeks.count(), 1);
        QCOMPARE(h.seeks.at(0).at(0).toLongLong(), qint64(6'000));
        h.controller.reportSeekResult(true);

        h.now = 4'000;
        h.deliverSample(5, MID_ID, 4, BOB, 9'000, true, {},
                        QStringLiteral("$capped:example.org"));
        QCOMPARE(h.seeks.count(), 1);

        h.now = 5'000;
        h.controller.tick(h.now);
        QCOMPARE(h.seeks.count(), 2);
        QCOMPARE(h.seeks.at(1).at(0).toLongLong(), qint64(10'000));
    }

    void durationShrinkClampsAndSeeksToTheNewEnd()
    {
        Harness h;
        h.joinReady();
        h.controller.setSourceDuration(10'000);
        h.deliverControl(5, MID_ID, BOB, 3'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 3'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now = 2'000;
        h.controller.tick(h.now);
        QCOMPARE(h.controller.positionMs(), qint64(4'000));

        h.controller.setSourceDuration(2'500);
        QCOMPARE(h.controller.positionMs(), qint64(2'500));
        QCOMPARE(h.seeks.count(), 1);
        QCOMPARE(h.seeks.at(0).at(0).toLongLong(), qint64(2'500));
    }

    void threeConsecutiveFailedSeeksStopFollowing()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now = 2'000;
        h.deliverSample(5, MID_ID, 2, BOB, 5'000, true, {},
                        QStringLiteral("$large:example.org"));
        QCOMPARE(h.seeks.count(), 1);

        h.controller.reportSeekResult(false);
        h.now = 4'000;
        h.controller.tick(h.now);
        QCOMPARE(h.seeks.count(), 2);
        h.controller.reportSeekResult(false);
        QVERIFY(h.controller.leaseLive());
        QVERIFY(h.controller.followArmed());
        h.now = 6'000;
        h.controller.tick(h.now);
        QCOMPARE(h.seeks.count(), 3);
        h.controller.reportSeekResult(false);
        QVERIFY(!h.controller.leaseLive());
        QVERIFY(!h.controller.followArmed());
        QCOMPARE(h.pauses.count(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(h.controller.lastError(),
                 QStringLiteral("synchronization-failed"));

        h.now = 7'000;
        h.deliverSample(5, MID_ID, 3, BOB, 9'000, true, {},
                        QStringLiteral("$late:example.org"));
        QCOMPARE(h.seeks.count(), 3);
        QCOMPARE(h.starts.count(), 1);
    }

    void nonseekableSourceStopsFollowingHonestly()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.controller.setSourceSeekable(false);
        QVERIFY(!h.controller.leaseLive());
        QVERIFY(!h.controller.followArmed());
        QCOMPARE(h.pauses.count(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(h.controller.lastError(), QStringLiteral("nonseekable"));
        QCOMPARE(h.seeks.count(), 0);
        QVERIFY(!h.controller.armFollow());
    }

    void synchronizationUncertaintyAndDisconnectAreExposed()
    {
        Harness h;
        h.joinReady();
        QCOMPARE(h.controller.synchronizationUncertaintyMs(),
                 SharedPlaybackClock::kUncertaintyCeilingMs);
        QVERIFY(!h.controller.disconnected());

        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.controller.synchronizationUncertaintyMs(), qint64(2'000));
        h.now += 5'000;
        QCOMPARE(h.controller.synchronizationUncertaintyMs(), qint64(7'000));

        h.controller.handleDisconnected();
        QVERIFY(h.controller.disconnected());
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.controller.synchronizationUncertaintyMs(),
                 SharedPlaybackClock::kUncertaintyCeilingMs);
        h.controller.handleReconnected();
        QVERIFY(!h.controller.disconnected());
        QVERIFY(!h.controller.leaseLive());
    }

    void localControlsAreCompleteSnapshotsAndRemoteApplyDoesNotEcho()
    {
        Harness h;
        h.joinReady();
        QCOMPARE(h.controller.nextLocalClock(), quint64(1));
        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.controls.count(), 1);
        QList<QVariant> args = h.controls.takeFirst();
        QCOMPARE(args.at(0).toString(), ROOM);
        QCOMPARE(args.at(1).toString(), SESSION);
        QCOMPARE(args.at(2).toString(), REV);
        QCOMPARE(args.at(3).toULongLong(), quint64(1));
        QVERIFY(!args.at(4).toString().isEmpty());
        QCOMPARE(args.at(5).toLongLong(), qint64(0));
        QCOMPARE(args.at(6).toBool(), true);
        QCOMPARE(args.at(7).toBool(), false);
        QVERIFY(!args.at(8).toString().isEmpty());
        QCOMPARE(h.controller.nextLocalClock(), quint64(2));
        QCOMPARE(h.starts.count(), 1);

        h.deliverControl(2, MID_ID, BOB, 500, false,
                         QStringLiteral("$remote-control:example.org"));
        QCOMPARE(h.controls.count(), 0);
        QCOMPARE(h.samples.count(), 0);
        QCOMPARE(h.controller.nextLocalClock(), quint64(3));

        QVERIFY(h.controller.publishPause());
        QCOMPARE(h.controls.count(), 1);
        args = h.controls.takeFirst();
        QCOMPARE(args.at(3).toULongLong(), quint64(3));
        QCOMPARE(args.at(6).toBool(), false);
        QCOMPARE(args.at(7).toBool(), false);

        QVERIFY(h.controller.publishSeek(9'000));
        args = h.controls.takeFirst();
        QCOMPARE(args.at(3).toULongLong(), quint64(4));
        QCOMPARE(args.at(5).toLongLong(), qint64(9'000));
        QCOMPARE(args.at(7).toBool(), false);
        QVERIFY(!h.controller.publishSeek(-1));
        QCOMPARE(h.controls.count(), 0);
    }

    void playWhilePlayingKeepsTheHeartbeatPositionAdvancing()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        h.starts.clear();
        h.pauses.clear();
        h.samples.clear();

        Harness remote;
        remote.controller.setAccount(BOB, 2);
        remote.joinReady();

        h.now += 2'000;
        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.controls.count(), 1);
        const QList<QVariant> second = h.controls.takeFirst();
        const qint64 captured = second.at(5).toLongLong();
        QCOMPARE(captured, qint64(2'000));
        QCOMPARE(second.at(6).toBool(), true);
        QCOMPARE(h.starts.count(), 0);
        QCOMPARE(h.pauses.count(), 0);

        remote.deliverControl(second.at(3).toULongLong(),
                              second.at(4).toString(), ALICE, captured, true,
                              QStringLiteral("$second-play:example.org"));
        QCOMPARE(remote.controls.count(), 0);

        h.now += SharedPlaybackController::kHeartbeatIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        const QList<QVariant> args = h.samples.takeFirst();
        QCOMPARE(args.at(3).toULongLong(), second.at(3).toULongLong());
        QCOMPARE(args.at(4).toString(), second.at(4).toString());
        QCOMPARE(args.at(7).toBool(), true);
        QVERIFY(args.at(6).toLongLong() > captured);
        QCOMPARE(args.at(6).toLongLong(),
                 captured + SharedPlaybackController::kHeartbeatIntervalMs);
        QCOMPARE(h.starts.count(), 0);
        QCOMPARE(h.pauses.count(), 0);
    }

    void threeClientsExchangeControlsWithoutAnEchoStorm()
    {
        Harness a;
        Harness b;
        Harness c;
        b.controller.setAccount(BOB, 2);
        c.controller.setAccount(CAROL, 3);
        a.joinReady();
        b.joinReady();
        c.joinReady();

        QVERIFY(a.controller.publishPlay());
        QVERIFY(b.controller.publishPlay());
        const QList<QVariant> aControl = a.controls.takeFirst();
        const QList<QVariant> bControl = b.controls.takeFirst();
        const quint64 aClock = aControl.at(3).toULongLong();
        const quint64 bClock = bControl.at(3).toULongLong();
        const QString aId = aControl.at(4).toString();
        const QString bId = bControl.at(4).toString();
        QCOMPARE(aClock, bClock);

        a.deliverControl(bClock, bId, BOB, 0, true,
                         QStringLiteral("$bob-control:example.org"));
        b.deliverControl(aClock, aId, ALICE, 0, true,
                         QStringLiteral("$alice-control:example.org"));
        c.deliverControl(bClock, bId, BOB, 0, true,
                         QStringLiteral("$bob-control:example.org"));
        c.deliverControl(aClock, aId, ALICE, 0, true,
                         QStringLiteral("$alice-control:example.org"));
        c.deliverControl(bClock, bId, BOB, 0, true,
                         QStringLiteral("$bob-control:example.org"));
        QCOMPARE(a.controls.count(), 0);
        QCOMPARE(b.controls.count(), 0);
        QCOMPARE(c.controls.count(), 0);
        QCOMPARE(c.samples.count(), 0);

        a.now += SharedPlaybackController::kHeartbeatIntervalMs;
        b.now += SharedPlaybackController::kHeartbeatIntervalMs;
        c.now += SharedPlaybackController::kHeartbeatIntervalMs;
        a.controller.tick(a.now);
        b.controller.tick(b.now);
        c.controller.tick(c.now);
        QCOMPARE(a.samples.count(), 0);
        QCOMPARE(b.samples.count(), 1);
        QCOMPARE(c.samples.count(), 0);

        a.deliverControl(bClock, bId, BOB, 0, true,
                         QStringLiteral("$bob-control:example.org"));
        b.deliverControl(aClock, aId, ALICE, 0, true,
                         QStringLiteral("$alice-control:example.org"));
        QCOMPARE(a.controls.count(), 0);
        QCOMPARE(b.controls.count(), 0);
        QCOMPARE(a.samples.count(), 0);
        QCOMPARE(b.samples.count(), 1);
    }

    void onlyTheWinningLocalControllerPublishesFiveSecondSamples()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        const qint64 start = h.now;
        h.now = start + SharedPlaybackController::kHeartbeatIntervalMs - 1;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);
        h.now += 1;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        QList<QVariant> args = h.samples.takeFirst();
        QCOMPARE(args.at(3).toULongLong(), quint64(1));
        QCOMPARE(args.at(4).toString(), h.controller.localControlId());
        QCOMPARE(args.at(5).toULongLong(), quint64(1));
        QCOMPARE(args.at(7).toBool(), true);
        QVERIFY(args.at(8).toList().isEmpty());

        h.now += SharedPlaybackController::kHeartbeatIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        args = h.samples.takeFirst();
        QCOMPARE(args.at(5).toULongLong(), quint64(2));

        h.deliverControl(2, MID_ID, BOB, 7'000, true,
                         QStringLiteral("$new-winner:example.org"));
        h.controls.clear();
        h.now += 2 * SharedPlaybackController::kHeartbeatIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);

        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        const QString localId = h.controller.localControlId();
        h.now += SharedPlaybackController::kHeartbeatIntervalMs - 1;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);
        h.now += 1;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        args = h.samples.takeFirst();
        QCOMPARE(args.at(4).toString(), localId);
        QCOMPARE(args.at(5).toULongLong(), quint64(1));

        QVERIFY(h.controller.publishPause());
        h.controls.clear();
        h.now += 2 * SharedPlaybackController::kHeartbeatIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);
    }

    void acceptedRequestsAreServedFairlyAndAFloodCannotEvictThem()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        const QString localId = h.controller.localControlId();
        const qint64 base = h.now;
        QSet<QString> accepted;
        for (int index = 0; index < 32; ++index) {
            const QString user =
                QStringLiteral("@user%1:example.org").arg(index % 8);
            const QString nonce = QStringLiteral("%1").arg(
                index, 32, 10, QLatin1Char('0'));
            accepted.insert(nonce);
            h.deliver(QStringLiteral("$accepted:%1").arg(index), user,
                      requestSample(1, localId, nonce));
        }
        QCOMPARE(h.controller.pendingChallengeCount(), 32);

        const QString duplicate =
            QStringLiteral("%1").arg(0, 32, 10, QLatin1Char('0'));
        h.deliver(QStringLiteral("$duplicate:example.org"),
                  QStringLiteral("@user0:example.org"),
                  requestSample(1, localId, duplicate));
        QCOMPARE(h.controller.pendingChallengeCount(), 32);

        for (int index = 1'000; index < 1'200; ++index) {
            const QString nonce = QStringLiteral("%1").arg(
                index, 32, 10, QLatin1Char('0'));
            h.deliver(QStringLiteral("$flood:%1").arg(index),
                      QStringLiteral("@abuser:example.org"),
                      requestSample(1, localId, nonce));
        }
        QCOMPARE(h.controller.pendingChallengeCount(), 32);

        QSet<QString> served;
        int emitted = 0;
        for (int step = 0; step < 8 && served.size() < accepted.size();
             ++step) {
            h.now = base + qint64(step) * 1'000;
            h.controller.tick(h.now);
            QVERIFY(h.samples.count() <= 1);
            while (h.samples.count() > 0) {
                QList<QVariant> args = h.samples.takeFirst();
                const QVariantList replies = args.at(8).toList();
                QVERIFY(replies.size() <= 8);
                QVERIFY(!replies.isEmpty());
                QVariantMap content;
                content.insert(QStringLiteral("v"), 1);
                content.insert(QStringLiteral("kind"),
                               QStringLiteral("sample"));
                content.insert(QStringLiteral("clock"), 1);
                content.insert(QStringLiteral("control_id"), localId);
                content.insert(QStringLiteral("source_revision"), REV);
                content.insert(QStringLiteral("position_ms"), 0);
                content.insert(QStringLiteral("sample_seq"),
                               args.at(5).toULongLong());
                content.insert(QStringLiteral("playing"), true);
                content.insert(QStringLiteral("replies"), replies);
                content.insert(QStringLiteral("m.relates_to"), relation());
                QVERIFY(QJsonDocument::fromVariant(content)
                            .toJson(QJsonDocument::Compact)
                            .size()
                        <= 4'096);
                for (const QVariant &entry : replies) {
                    const QString requestId = entry.toMap()
                        .value(QStringLiteral("request_id")).toString();
                    QVERIFY(accepted.contains(requestId));
                    served.insert(requestId);
                }
                ++emitted;
            }
        }
        QCOMPARE(served.size(), accepted.size());
        QVERIFY(served == accepted);
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        QVERIFY(emitted >= 4);
        QCOMPARE(h.controls.count(), 0);
    }

    void localSeekWhilePlayingReanchorsTheClockAndEchoesNothing()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        h.starts.clear();
        h.now = 3'000;
        QVERIFY(h.controller.publishSeek(9'000));
        QCOMPARE(h.seeks.count(), 1);
        QCOMPARE(h.seeks.takeFirst().at(0).toLongLong(), qint64(9'000));
        QCOMPARE(h.starts.count(), 0);
        QCOMPARE(h.pauses.count(), 0);
        QCOMPARE(h.controls.count(), 1);
        const QList<QVariant> seek = h.controls.takeFirst();
        QCOMPARE(seek.at(5).toLongLong(), qint64(9'000));
        QCOMPARE(seek.at(6).toBool(), true);

        Harness remote;
        remote.controller.setAccount(BOB, 2);
        remote.joinReady();
        remote.deliverControl(seek.at(3).toULongLong(), seek.at(4).toString(),
                              ALICE, 9'000, true,
                              QStringLiteral("$seek:example.org"));
        QCOMPARE(remote.controls.count(), 0);

        h.now = 8'000;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        const QList<QVariant> heartbeat = h.samples.takeFirst();
        QCOMPARE(heartbeat.at(6).toLongLong(), qint64(14'000));
        QCOMPARE(heartbeat.at(7).toBool(), true);
        QCOMPARE(h.controls.count(), 0);
    }

    void pausedWinnerAnswersQueuedRequestsWithoutAHeartbeat()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPause());
        h.controls.clear();
        const QString localId = h.controller.localControlId();
        const QString nonce =
            QStringLiteral("%1").arg(7, 32, 10, QLatin1Char('0'));
        h.deliver(QStringLiteral("$paused-request:example.org"), BOB,
                  requestSample(1, localId, nonce));
        h.now += 1'000;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        const QList<QVariant> reply = h.samples.takeFirst();
        QCOMPARE(reply.at(7).toBool(), false);
        const QVariantList replies = reply.at(8).toList();
        QCOMPARE(replies.size(), 1);
        QCOMPARE(replies.first().toMap().value(QStringLiteral("request_id"))
                     .toString(),
                 nonce);
        h.now += 2 * SharedPlaybackController::kHeartbeatIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);
    }

    void pausedWinnerLeasesAFollowerWithoutAStartRequest()
    {
        Harness leader;
        leader.joinReady();
        QVERIFY(leader.controller.publishPause());
        const QString localId = leader.controller.localControlId();
        const quint64 clock = leader.controls.takeFirst().at(3).toULongLong();

        Harness follower;
        follower.controller.setAccount(BOB, 2);
        follower.joinReady();
        follower.deliverControl(clock, localId, ALICE, 0, false,
                                QStringLiteral("$leader-pause:example.org"));
        QVERIFY(follower.controller.armFollow());
        QCOMPARE(follower.requests.count(), 1);
        const QString nonce = follower.requests.takeFirst().at(5).toString();

        leader.deliver(QStringLiteral("$follower-request:example.org"), BOB,
                       requestSample(clock, localId, nonce));
        leader.now += 1'000;
        leader.controller.tick(leader.now);
        QCOMPARE(leader.samples.count(), 1);
        const QList<QVariant> reply = leader.samples.takeFirst();

        follower.deliverSample(clock, localId, reply.at(5).toULongLong(),
                               ALICE, 0, false, reply.at(8).toList(),
                               QStringLiteral("$leader-reply:example.org"));
        QVERIFY(follower.controller.leaseLive());
        QCOMPARE(follower.controller.stateName(),
                 QStringLiteral("paused-locally"));
        QCOMPARE(follower.starts.count(), 0);
        QCOMPARE(follower.requests.count(), 0);
    }

    void aNewWinningStampDoesNotReopenTheSampleBudget()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        const QString firstId = h.controller.localControlId();
        h.controls.clear();
        const QString firstNonce =
            QStringLiteral("%1").arg(1, 32, 10, QLatin1Char('0'));
        h.deliver(QStringLiteral("$first-request:example.org"), BOB,
                  requestSample(1, firstId, firstNonce));
        h.now = 2'000;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        h.samples.clear();

        h.deliverControl(2, MID_ID, BOB, 0, true,
                         QStringLiteral("$remote-winner:example.org"));
        h.now = 2'100;
        QVERIFY(h.controller.publishPlay());
        const QString secondId = h.controller.localControlId();
        const QString secondNonce =
            QStringLiteral("%1").arg(2, 32, 10, QLatin1Char('0'));
        h.deliver(QStringLiteral("$second-request:example.org"), CAROL,
                  requestSample(3, secondId, secondNonce));
        h.now = 2'500;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);
        h.now = 3'000;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        const QVariantList replies = h.samples.takeFirst().at(8).toList();
        QCOMPARE(replies.size(), 1);
        QCOMPARE(replies.first().toMap().value(QStringLiteral("request_id"))
                     .toString(),
                 secondNonce);
    }

    void aReplyWhoseEncodingExceedsTheBudgetIsRefused()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        const QString localId = h.controller.localControlId();
        const QString quotes(247, QLatin1Char('"'));
        const QString escaped = QStringLiteral("@%1:ex.org").arg(quotes);
        QCOMPARE(escaped.toUtf8().size(), 255);
        h.deliver(QStringLiteral("$escaped-request:example.org"), escaped,
                  requestSample(1, localId,
                                QStringLiteral("%1").arg(
                                    9, 32, 10, QLatin1Char('0'))));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        h.deliver(QStringLiteral("$plain-request:example.org"), BOB,
                  requestSample(1, localId,
                                QStringLiteral("%1").arg(
                                    10, 32, 10, QLatin1Char('0'))));
        QCOMPARE(h.controller.pendingChallengeCount(), 1);
    }

    void aCopiedNonceCannotSuppressAnotherRequestersReply()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        const QString localId = h.controller.localControlId();
        const QString nonce =
            QStringLiteral("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        h.deliver(QStringLiteral("$carol-request:example.org"), CAROL,
                  requestSample(1, localId, nonce));
        h.deliver(QStringLiteral("$bob-request:example.org"), BOB,
                  requestSample(1, localId, nonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 2);
        h.deliver(QStringLiteral("$bob-duplicate:example.org"), BOB,
                  requestSample(1, localId, nonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 2);

        h.now += 1'000;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 1);
        const QVariantList replies = h.samples.takeFirst().at(8).toList();
        QCOMPARE(replies.size(), 2);
        QSet<QString> requesters;
        for (const QVariant &entry : replies) {
            requesters.insert(entry.toMap()
                                  .value(QStringLiteral("requester_user_id"))
                                  .toString());
        }
        QCOMPARE(requesters.size(), 2);
        QVERIFY(requesters.contains(BOB));
        QVERIFY(requesters.contains(CAROL));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
    }

    void duplicateAdmissionDoesNotExtendChallengeExpiry()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        const QString localId = h.controller.localControlId();
        const QString nonce = QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        h.deliver(QStringLiteral("$accepted:example.org"),
                  QStringLiteral("@bob:example.org"),
                  requestSample(1, localId, nonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 1);

        h.now += 9'000;
        h.deliver(QStringLiteral("$duplicate:example.org"),
                  QStringLiteral("@bob:example.org"),
                  requestSample(1, localId, nonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 1);

        h.now += 1'001;
        h.controller.tick(h.now);
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
    }

    void loadingCoalescesCandidatesAndInboundWorkStaysBounded()
    {
        Harness h;
        const quint64 generation =
            h.controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
        h.controller.setViewGeneration(VIEW);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        for (int index = 1; index <= 5'000; ++index) {
            h.now = 1'000 + qint64(index) * 300;
            h.deliverControl(quint64(index), MID_ID, BOB, index, true,
                             QStringLiteral("$loading:%1").arg(index));
        }
        QCOMPARE(h.controller.candidateCount(), 1);
        QVERIFY(h.controller.seenEventCount()
                <= SharedPlaybackController::kMaxSeenEvents);
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        QCOMPARE(h.starts.count(), 0);

        h.controller.sourceReady(generation);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(h.controller.positionMs(), qint64(5'000));
        QCOMPARE(h.starts.count(), 0);
    }

    void inboundFloodIsRateLimitedWithBoundedMemory()
    {
        Harness h;
        h.joinReady();
        for (int index = 1; index <= 1'000; ++index) {
            h.deliverControl(quint64(index), MID_ID, BOB, index, true,
                             QStringLiteral("$flood:%1").arg(index));
        }
        QVERIFY(h.controller.droppedInboundCount() > 0);
        QVERIFY(h.controller.candidateCount()
                <= SharedPlaybackController::kMaxCandidates);
        QVERIFY(h.controller.seenEventCount()
                <= SharedPlaybackController::kMaxSeenEvents);
        QCOMPARE(h.controls.count(), 0);
        QCOMPARE(h.samples.count(), 0);
    }

    void aFullClockClosesTheLocalControlPath()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(1'000'000, MID_ID, BOB, 0, true,
                         QStringLiteral("$max-clock:example.org"));
        QCOMPARE(h.controller.nextLocalClock(), quint64(0));
        QVERIFY(!h.controller.publishPlay());
        QVERIFY(!h.controller.publishSeek(10));
        QCOMPARE(h.controls.count(), 0);
        QCOMPARE(h.controller.lastError(),
                 QStringLiteral("clock-exhausted"));
    }

    void localLeaveDoesNotBroadcastAnEndButDeliberateEndDoes()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        h.controls.clear();
        h.samples.clear();
        h.controller.leave();
        QCOMPARE(h.controls.count(), 0);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);

        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.controls.count(), 1);
        const quint64 playClock = h.controls.takeFirst().at(3).toULongLong();
        QVERIFY(h.controller.publishEnd());
        QCOMPARE(h.controls.count(), 1);
        const QList<QVariant> args = h.controls.takeFirst();
        QCOMPARE(args.at(3).toULongLong(), playClock + 1);
        QCOMPARE(args.at(7).toBool(), true);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        h.now += 2 * SharedPlaybackController::kHeartbeatIntervalMs;
        h.controller.tick(h.now);
        QCOMPARE(h.samples.count(), 0);
    }

    void senderWallClockFieldsCannotRenewTheLease()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now += SharedPlaybackController::kLeaseMs;
        h.controller.tick(h.now);
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.pauses.count(), 1);

        QVariantMap jumped =
            sample(5, MID_ID, 9, 9'000, true);
        jumped.insert(QStringLiteral("origin_server_ts"), qint64(9'000'000'000));
        jumped.insert(QStringLiteral("sent_at"), qint64(9'000'000'000));
        h.deliver(QStringLiteral("$clock-jump:example.org"), BOB, jumped);
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.seeks.count(), 0);
    }

    void anOlderSampleSequenceCannotMoveThePosition()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now = 2'000;
        h.deliverSample(5, MID_ID, 5, BOB, 5'000, true, {},
                        QStringLiteral("$newer:example.org"));
        QCOMPARE(h.controller.positionMs(), qint64(5'000));
        h.deliverSample(5, MID_ID, 4, BOB, 100, true, {},
                        QStringLiteral("$older:example.org"));
        QCOMPARE(h.controller.positionMs(), qint64(5'000));
        QCOMPARE(h.seeks.count(), 1);
    }

    void historySamplesWithAKnownAgeCannotMoveThePosition()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.controller.positionMs(), qint64(1'000));

        h.deliverSample(5, MID_ID, 99, BOB, 9'000, true, {},
                        QStringLiteral("$history:example.org"), true, 1'500);
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        QCOMPARE(h.seeks.count(), 0);
    }

    void reconnectPausesTheLocalWinnerUntilExplicitPlay()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Following);
        QCOMPARE(h.controls.count(), 1);
        const QString localControl = h.controller.localControlId();
        const QString oldTransaction =
            h.controls.last().at(8).toString();

        h.controller.handleDisconnected();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Disconnected);
        QCOMPARE(h.pauses.count(), 1);
        QVERIFY(!h.controller.publishPlay());

        h.controller.handleReconnected();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::PausedLocally);
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.controls.count(), 1);

        h.deliverControl(1, localControl, ALICE, 3'000, true,
                         QStringLiteral("$echo:example.org"));
        h.now += 1'000;
        h.controller.tick(h.now);
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.controls.count(), 1);

        QVERIFY(h.controller.publishPlay());
        QCOMPARE(h.starts.count(), 2);
        QCOMPARE(h.controls.count(), 2);
        QVERIFY(h.controls.last().at(8).toString() != oldTransaction);
        QCOMPARE(h.controls.last().at(0).toString(), ROOM);
        QCOMPARE(h.controls.last().at(2).toString(), REV);
    }

    void aStaleReplyDoesNotMaskTheCurrentReplyInTheBatch()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString retired = h.controller.pendingNonce();
        h.controller.resync();
        const QString current = h.controller.pendingNonce();
        QVERIFY(!current.isEmpty());
        QVERIFY(retired != current);

        QVariantList batch = reply(retired, ALICE);
        batch.append(reply(current, ALICE).first());
        h.deliverSample(5, MID_ID, 1, BOB, 4'000, true, batch,
                        QStringLiteral("$batch:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QVERIFY(h.controller.leaseLive());
        QVERIFY(h.controller.pendingNonce().isEmpty());
    }

    void sourceFailureKeepsItsCategoryAndBlocksConsent()
    {
        const QStringList categories{
            QStringLiteral("unsupported"),
            QStringLiteral("unavailable"),
            QStringLiteral("fetch"),
        };
        for (const QString &category : categories) {
            Harness h;
            const quint64 generation = h.controller.join(
                ROOM, SESSION, SOURCE, REV, MAX_MS);
            QVERIFY(generation != 0);
            h.controller.setViewGeneration(VIEW);
            h.deliverControl(5, MID_ID, BOB, 1'000, true,
                             QStringLiteral("$control:example.org"));
            h.controller.sourceFailed(generation, category);
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Error);
            QCOMPARE(h.controller.lastError(), category);
            QVERIFY(!h.controller.followArmed());
            QVERIFY(!h.controller.armFollow());
            QVERIFY(!h.controller.publishPlay());
            QCOMPARE(h.starts.count(), 0);

            h.deliverSample(5, MID_ID, 1, BOB, 2'000, true,
                            reply(MID_ID, ALICE),
                            QStringLiteral("$late:example.org"));
            QCOMPARE(h.starts.count(), 0);
            QVERIFY(!h.controller.leaseLive());
        }
    }

    void networkPermissionAndEndedSessionAreDistinct()
    {
        {
            Harness h;
            h.joinReady();
            h.deliverControl(5, MID_ID, BOB, 1'000, true,
                             QStringLiteral("$control:example.org"));
            h.controller.handleDisconnected();
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Disconnected);
            QVERIFY(!h.controller.followArmed());
            QVERIFY(!h.controller.publishPlay());
            QCOMPARE(h.starts.count(), 0);

            h.controller.handleReconnected();
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::JoinedPaused);
        }
        {
            Harness h;
            h.joinReady();
            h.controller.handleMembershipLost();
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Ended);
            QVERIFY(!h.controller.followArmed());
            QVERIFY(!h.controller.publishPlay());
        }
        {
            Harness h;
            h.joinReady();
            h.controller.handleSessionInvalidated();
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Ended);
            QCOMPARE(h.controller.lastError(),
                     QStringLiteral("session-redacted"));
        }
    }

    void sourceFailureThenLateDecryptHistoryNeedsFreshConsentAndReply()
    {
        Harness h;
        const quint64 generation = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        QVERIFY(generation != 0);
        h.controller.setViewGeneration(VIEW);
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        h.controller.sourceFailed(generation, QStringLiteral("unavailable"));
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Error);

        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(MID_ID, ALICE),
                        QStringLiteral("$late-decrypt:example.org"), true);
        QCOMPARE(h.starts.count(), 0);
        QVERIFY(!h.controller.leaseLive());

        h.controller.leave();
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control-2:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();

        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true,
                        reply(MID_ID, ALICE),
                        QStringLiteral("$replayed:example.org"), true);
        QCOMPARE(h.starts.count(), 0);
        QVERIFY(!h.controller.leaseLive());
        h.deliverSample(5, MID_ID, 3, BOB, 1'000, true,
                        reply(nonce, ALICE),
                        QStringLiteral("$fresh:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QVERIFY(h.controller.leaseLive());
    }

    void fetchCancellationReleasesTheSubscriptionAndIgnoresLateReady()
    {
        Harness h;
        const quint64 generation = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        QVERIFY(generation != 0);
        h.controller.setViewGeneration(VIEW);
        QCOMPARE(h.releases.count(), 0);

        h.controller.leave();
        QCOMPARE(h.releases.count(), 1);
        QCOMPARE(h.releases.last().at(0).toULongLong(), quint64(VIEW));
        h.controller.sourceReady(generation);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Idle);
        h.controller.sourceFailed(generation, QStringLiteral("unavailable"));
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Idle);
        QVERIFY(h.controller.lastError().isEmpty());

        const quint64 next = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        QVERIFY(next != 0);
        h.controller.setViewGeneration(VIEW + 1);
        QCOMPARE(h.releases.count(), 1);
        h.controller.setAccount(BOB, 2);
        QCOMPARE(h.releases.count(), 2);
        QCOMPARE(h.releases.last().at(0).toULongLong(), quint64(VIEW + 1));
    }

    void malformedFieldsAreRejectedWithoutStateChange()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        QList<QVariantMap> rejected;
        QVariantMap mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("v"), QStringLiteral("1"));
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("v"), true);
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("v"), quint64(2));
        rejected.append(mutated);
        rejected.append(control(0, MID_ID, 9'000, true));
        rejected.append(control(1'000'001, MID_ID, 9'000, true));
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("clock"), qint64(-5));
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("clock"), QStringLiteral("6"));
        rejected.append(mutated);
        rejected.append(control(6, QString(32, QLatin1Char('A')), 9'000, true));
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("rate_milli"), 999);
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("rate_milli"), QStringLiteral("1000"));
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("position_ms"), qint64(-1));
        rejected.append(mutated);
        rejected.append(control(6, MID_ID, qint64(MAX_MS) + 1, true));
        mutated = control(6, MID_ID, 9'000, true);
        mutated.remove(QStringLiteral("position_ms"));
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("playing"), 1);
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("source_revision"),
                       QString(64, QLatin1Char('0')));
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        QVariantMap badRelation = relation();
        badRelation.insert(QStringLiteral("rel_type"),
                           QStringLiteral("m.thread"));
        mutated.insert(QStringLiteral("m.relates_to"), badRelation);
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        QVariantMap wrongSession = relation();
        wrongSession.insert(QStringLiteral("event_id"),
                            QStringLiteral("$other:example.org"));
        mutated.insert(QStringLiteral("m.relates_to"), wrongSession);
        rejected.append(mutated);
        mutated = control(6, MID_ID, 9'000, true);
        mutated.insert(QStringLiteral("kind"), QStringLiteral("seek"));
        rejected.append(mutated);
        mutated = sample(5, MID_ID, 9'001, 9'000, true);
        mutated.insert(QStringLiteral("sample_seq"), qint64(-1));
        rejected.append(mutated);
        mutated = sample(5, MID_ID, 9'002, 9'000, true);
        mutated.insert(QStringLiteral("sample_seq"), QStringLiteral("9002"));
        rejected.append(mutated);
        rejected.append(sample(5, MID_ID, 9'003, -500, true));
        mutated = sample(5, MID_ID, 9'004, 9'000, true);
        mutated.remove(QStringLiteral("position_ms"));
        rejected.append(mutated);
        rejected.append(sample(5, MID_ID, 9'005, qint64(MAX_MS) + 1, true));
        mutated = sample(5, MID_ID, 9'006, 9'000, true);
        mutated.insert(QStringLiteral("playing"), 1);
        rejected.append(mutated);

        int sequence = 0;
        for (const QVariantMap &content : rejected) {
            h.deliver(QStringLiteral("$malformed:%1").arg(++sequence), BOB,
                      content);
            QCOMPARE(h.controller.positionMs(), qint64(1'000));
            QCOMPARE(h.controller.candidateCount(), 1);
            QCOMPARE(h.starts.count(), 1);
            QCOMPARE(h.pauses.count(), 0);
            QCOMPARE(h.seeks.count(), 0);
            QCOMPARE(h.requests.count(), 1);
            QCOMPARE(h.samples.count(), 0);
            QCOMPARE(h.controls.count(), 0);
            QVERIFY(h.controller.leaseLive());
            QVERIFY(h.controller.followArmed());
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Following);
        }

        h.deliver(QStringLiteral("$no-sender:example.org"), QString(),
                  control(6, MID_ID, 9'000, true));
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        h.deliver(QStringLiteral("no-dollar-event"), BOB,
                  control(6, MID_ID, 9'000, true));
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        h.controller.handlePlaybackEvent(
            QStringLiteral("!other:example.org"), SESSION,
            QStringLiteral("$wrong-room:example.org"), BOB,
            control(6, MID_ID, 9'000, true), false, false, VIEW);
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        h.controller.handlePlaybackEvent(
            ROOM, QStringLiteral("$other:example.org"),
            QStringLiteral("$wrong-session:example.org"), BOB,
            control(6, MID_ID, 9'000, true), false, false, VIEW);
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        h.controller.handlePlaybackEvent(
            ROOM, SESSION, QStringLiteral("$wrong-view:example.org"), BOB,
            control(6, MID_ID, 9'000, true), false, false, VIEW + 99);
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.seeks.count(), 0);

        h.now = 2'000;
        h.deliverSample(5, MID_ID, 2, BOB, 2'000, true, {},
                        QStringLiteral("$legit:example.org"));
        QCOMPARE(h.controller.positionMs(), qint64(2'000));
        QCOMPARE(h.seeks.count(), 0);
        QCOMPARE(h.starts.count(), 1);
    }

    void replayedEventIdWithMutatedContentIsIgnored()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, false,
                         QStringLiteral("$duplicate:example.org"));
        h.deliverControl(6, MID_ID, BOB, 9'000, true,
                         QStringLiteral("$duplicate:example.org"));
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        QCOMPARE(h.controller.candidateCount(), 1);
        QCOMPARE(h.starts.count(), 0);

        h.deliverControl(6, MID_ID, BOB, 2'000, false,
                         QStringLiteral("$legit:example.org"));
        QCOMPARE(h.controller.positionMs(), qint64(2'000));
        QCOMPARE(h.controller.candidateCount(), 2);
    }

    void joinRejectsMalformedIdentityWithoutSubscribing()
    {
        SharedPlaybackController controller;
        QSignalSpy subscribed(&controller,
                              &SharedPlaybackController::subscriptionRequested);
        QCOMPARE(controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS),
                 quint64(0));
        controller.setAccount(ALICE, 1);
        const quint64 sessionMax = SharedPlaybackController::kSessionMaxMs;
        QCOMPARE(controller.join(QStringLiteral("playback:example.org"),
                                 SESSION, SOURCE, REV, MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, QStringLiteral("session"), SOURCE, REV,
                                 MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, QStringLiteral("$"), SOURCE, REV,
                                 MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, SESSION, QStringLiteral("media"), REV,
                                 MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, SESSION, SOURCE,
                                 QStringLiteral("abc"), MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, SESSION, SOURCE,
                                 QString(64, QLatin1Char('A')), MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, SESSION, SOURCE,
                                 REV.left(63), MAX_MS),
                 quint64(0));
        QCOMPARE(controller.join(ROOM, SESSION, SOURCE, REV, 0), quint64(0));
        QCOMPARE(controller.join(ROOM, SESSION, SOURCE, REV, sessionMax + 1),
                 quint64(0));
        QCOMPARE(subscribed.count(), 0);
        QCOMPARE(controller.state(), SharedPlaybackController::State::Idle);
        QVERIFY(controller.sessionId().isEmpty());

        QVERIFY(controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS) != 0);
        QCOMPARE(subscribed.count(), 1);
    }

    void sameSessionWithADifferentSourceRequiresLeave()
    {
        Harness h;
        h.joinReady();
        QSignalSpy subscribed(&h.controller,
                              &SharedPlaybackController::subscriptionRequested);
        const QString otherRevision(64, QLatin1Char('f'));
        QCOMPARE(h.controller.join(ROOM, SESSION, SOURCE, otherRevision,
                                   MAX_MS),
                 quint64(0));
        QCOMPARE(h.controller.join(
                     ROOM, SESSION, QStringLiteral("$other:example.org"), REV,
                     MAX_MS),
                 quint64(0));
        QCOMPARE(h.controller.sourceRevision(), REV);
        QCOMPARE(h.controller.sourceEventId(), SOURCE);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(subscribed.count(), 0);

        h.controller.leave();
        QVERIFY(h.controller.join(ROOM, SESSION, SOURCE, otherRevision,
                                  MAX_MS) != 0);
        QCOMPARE(h.controller.sourceRevision(), otherRevision);
    }

    void endStampConvergesRegardlessOfDeliveryOrder()
    {
        for (const bool reversed : {false, true}) {
            Harness h;
            h.joinReady();
            h.deliverControl(5, MID_ID, BOB, 1'000, true,
                             QStringLiteral("$control:example.org"));
            QVERIFY(h.controller.armFollow());
            h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                            reply(h.controller.pendingNonce(), ALICE),
                            QStringLiteral("$first:example.org"));
            QCOMPARE(h.starts.count(), 1);

            if (reversed) {
                h.deliverControl(7, MID_ID, BOB, 3'000, true,
                                 QStringLiteral("$newer:example.org"));
                h.deliverEnd(6, HIGH_ID, CAROL,
                             QStringLiteral("$end:example.org"));
            } else {
                h.deliverEnd(6, HIGH_ID, CAROL,
                             QStringLiteral("$end:example.org"));
                h.deliverControl(7, MID_ID, BOB, 3'000, true,
                                 QStringLiteral("$newer:example.org"));
            }
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::JoinedPaused);
            QCOMPARE(h.controller.positionMs(), qint64(3'000));
            QCOMPARE(h.starts.count(), 1);
            QCOMPARE(h.pauses.count(), 1);
            QVERIFY(!h.controller.leaseLive());
            QVERIFY(!h.controller.playing());
        }

        for (const bool reversed : {false, true}) {
            Harness h;
            h.joinReady();
            if (reversed) {
                h.deliverEnd(8, MID_ID, BOB,
                             QStringLiteral("$end:example.org"));
                h.deliverControl(7, MID_ID, BOB, 3'000, true,
                                 QStringLiteral("$older:example.org"));
            } else {
                h.deliverControl(7, MID_ID, BOB, 3'000, true,
                                 QStringLiteral("$older:example.org"));
                h.deliverEnd(8, MID_ID, BOB,
                             QStringLiteral("$end:example.org"));
            }
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Ended);
            QCOMPARE(h.starts.count(), 0);
        }
    }

    void sessionAgeExpiryEndsAndStaysTerminal()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        h.deliverSample(5, MID_ID, 1, BOB, 1'000, true,
                        reply(h.controller.pendingNonce(), ALICE),
                        QStringLiteral("$first:example.org"));
        QCOMPARE(h.starts.count(), 1);

        h.now += qint64(MAX_MS);
        h.controller.tick(h.now);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Ended);
        QCOMPARE(h.pauses.count(), 1);
        QVERIFY(!h.controller.followArmed());
        QVERIFY(!h.controller.leaseLive());
        QVERIFY(!h.controller.timerActiveForTest());
        QVERIFY(!h.controller.armFollow());
        QVERIFY(!h.controller.publishPlay());

        h.deliverControl(9, MID_ID, BOB, 2'000, true,
                         QStringLiteral("$after-age:example.org"));
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Ended);
        QCOMPARE(h.starts.count(), 1);
        QCOMPARE(h.releases.count(), 0);

        h.controller.leave();
        QCOMPARE(h.releases.count(), 1);
        h.controller.leave();
        QCOMPARE(h.releases.count(), 1);
    }

    void publishGuardsRejectEveryNonLiveStateWithNoEmissions()
    {
        {
            Harness h;
            h.controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
            h.controller.setViewGeneration(VIEW);
            QVERIFY(!h.controller.publishPlay());
            QVERIFY(!h.controller.publishPause());
            QVERIFY(!h.controller.publishSeek(0));
            QVERIFY(!h.controller.publishEnd());
            QCOMPARE(h.controls.count(), 0);
        }
        {
            Harness h;
            h.joinReady();
            h.controller.handleDisconnected();
            QVERIFY(!h.controller.publishPlay());
            QVERIFY(!h.controller.publishPause());
            QVERIFY(!h.controller.publishSeek(0));
            QVERIFY(!h.controller.publishEnd());
            QCOMPARE(h.controls.count(), 0);
            QCOMPARE(h.samples.count(), 0);
        }
        {
            Harness h;
            h.joinReady();
            h.deliverEnd(5, MID_ID, BOB,
                         QStringLiteral("$end:example.org"));
            QVERIFY(!h.controller.publishPlay());
            QVERIFY(!h.controller.publishPause());
            QVERIFY(!h.controller.publishSeek(0));
            QVERIFY(!h.controller.publishEnd());
            QCOMPARE(h.controls.count(), 0);
        }
    }

    void oversizedReplyListCannotRenewTheLease()
    {
        Harness h;
        h.joinReady();
        h.deliverControl(5, MID_ID, BOB, 1'000, true,
                         QStringLiteral("$control:example.org"));
        QVERIFY(h.controller.armFollow());
        const QString nonce = h.controller.pendingNonce();
        QVariantList replies = reply(nonce, ALICE);
        for (int index = 0; index < 8; ++index) {
            QVariantMap extra;
            extra.insert(QStringLiteral("request_id"),
                         QStringLiteral("%1").arg(index + 100, 32, 10,
                                                   QLatin1Char('0')));
            extra.insert(QStringLiteral("requester_user_id"), BOB);
            replies.append(extra);
        }
        QCOMPARE(replies.size(), 9);
        h.deliverSample(5, MID_ID, 1, BOB, 9'000, true, replies,
                        QStringLiteral("$oversized:example.org"));
        QCOMPARE(h.starts.count(), 0);
        QVERIFY(!h.controller.leaseLive());
        QCOMPARE(h.controller.positionMs(), qint64(1'000));
        QCOMPARE(h.controller.pendingNonce(), nonce);

        h.deliverSample(5, MID_ID, 2, BOB, 1'000, true, reply(nonce, ALICE),
                        QStringLiteral("$legit:example.org"));
        QCOMPARE(h.starts.count(), 1);
        QVERIFY(h.controller.leaseLive());
    }

    void malformedSampleRequestsAdmitNothing()
    {
        Harness h;
        h.joinReady();
        QVERIFY(h.controller.publishPlay());
        const QString localId = h.controller.localControlId();
        h.controls.clear();
        const QString validNonce =
            QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        h.deliver(QStringLiteral("$upper:example.org"), BOB,
                  requestSample(1, localId,
                                QStringLiteral(
                                    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA")));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        h.deliver(QStringLiteral("$short:example.org"), BOB,
                  requestSample(1, localId, QStringLiteral("abc")));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        h.deliver(QStringLiteral("$wrong-clock:example.org"), BOB,
                  requestSample(2, localId, validNonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        h.deliver(QStringLiteral("$wrong-control:example.org"), BOB,
                  requestSample(1, HIGH_ID, validNonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);
        h.deliver(QStringLiteral("$no-sender:example.org"), QString(),
                  requestSample(1, localId, validNonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 0);

        h.deliver(QStringLiteral("$valid:example.org"), BOB,
                  requestSample(1, localId, validNonce));
        QCOMPARE(h.controller.pendingChallengeCount(), 1);
    }

    void candidateCapIsExactWhenNotLoading()
    {
        Harness h;
        h.joinReady();
        for (int index = 1; index <= 100; ++index) {
            h.now = 1'000 + qint64(index) * 300;
            h.deliverControl(quint64(index), MID_ID, BOB, index, true,
                             QStringLiteral("$cap:%1").arg(index));
        }
        QCOMPARE(h.controller.candidateCount(),
                 SharedPlaybackController::kMaxCandidates);
        QCOMPARE(h.controller.seenEventCount(), 100);
        QCOMPARE(h.controller.positionMs(), qint64(100));
        QCOMPARE(h.starts.count(), 0);
    }
};

QTEST_GUILESS_MAIN(SharedPlaybackControllerTest)
#include "SharedPlaybackControllerTest.moc"
