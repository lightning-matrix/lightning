#include <QSignalSpy>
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
};

QTEST_GUILESS_MAIN(SharedPlaybackControllerTest)
#include "SharedPlaybackControllerTest.moc"
