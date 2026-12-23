#include "app/PortalKeyPresses.h"

#include <QStringList>
#include <QTest>

namespace {
using Kind = PortalKeyPresses::Kind;

const auto kId = QStringLiteral("action");

/// Drives the presses on a clock that moves only when told to, running every
/// deadline on the way.
struct Desk
{
    explicit Desk(bool assumeRepeats, Kind pressKind)
        : presses([this](const QString &) { note(QStringLiteral("down")); },
                  [this](const QString &) { note(QStringLiteral("up")); },
                  assumeRepeats)
        , kind(pressKind)
    {
    }
    void note(const QString &what)
    {
        log.append(QStringLiteral("%1@%2").arg(what).arg(now));
        open = what == QLatin1String("down");
    }
    void to(qint64 ms)
    {
        while (const auto next = presses.nextDeadline()) {
            if (*next > ms)
                break;
            now = *next;
            presses.tick(now);
        }
        now = ms;
    }
    void down(qint64 ms)
    {
        to(ms);
        presses.activated(kId, kind, { now });
    }
    void up(qint64 ms)
    {
        to(ms);
        presses.deactivated(kId, { now });
    }
    /// GNOME: the first repeat after `delay`, then one every 30 ms.
    qint64 repeatUntil(qint64 pressedAt, qint64 end, qint64 delay = 500)
    {
        qint64 last = pressedAt;
        for (qint64 at = pressedAt + delay; at <= end; at += 30) {
            down(at);
            last = at;
        }
        return last;
    }
    int count(const QString &what) const
    {
        return int(log.filter(what + QLatin1Char('@')).size());
    }

    PortalKeyPresses presses;
    Kind kind = Kind::Toggle;
    bool open = false;
    qint64 now = 0;
    QStringList log;
};
}

class PortalKeyPressesTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aHeldToggleRunsOnce_data()
    {
        QTest::addColumn<bool>("expectRepeats");
        QTest::addColumn<bool>("released");
        QTest::newRow("GNOME") << true << true;
        QTest::newRow("GNOME, release lost") << true << false;
        QTest::newRow("unknown desktop") << false << true;
    }
    void aHeldToggleRunsOnce()
    {
        QFETCH(bool, expectRepeats);
        QFETCH(bool, released);
        Desk desk(expectRepeats, Kind::Toggle);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, 800);
        if (released)
            desk.up(last + 10);
        desk.to(5000);
        QCOMPARE(desk.count(QStringLiteral("down")), 1);
        QCOMPARE(desk.count(QStringLiteral("up")), 1);
        desk.down(6000);
        QCOMPARE(desk.log.last(), QStringLiteral("down@6000"));
    }

    void aReleaseRightAfterTheFirstRepeatIsNotAnotherPress()
    {
        Desk desk(true, Kind::Toggle);
        desk.down(0);
        desk.down(500);
        desk.up(520);
        desk.to(2000);
        QCOMPARE(desk.count(QStringLiteral("down")), 1);
    }

    void twoQuickPressesAreTwo()
    {
        Desk desk(true, Kind::Toggle);
        desk.down(0);
        desk.up(80);
        desk.down(160);
        desk.up(240);
        QCOMPARE(desk.log, QStringList({ QStringLiteral("down@0"),
                                         QStringLiteral("up@80"),
                                         QStringLiteral("down@160"),
                                         QStringLiteral("up@240") }));
    }

    void aPressAfterALostReleaseStillCounts_data()
    {
        QTest::addColumn<bool>("secondReleased");
        QTest::newRow("second released") << true;
        QTest::newRow("both lost") << false;
    }
    void aPressAfterALostReleaseStillCounts()
    {
        QFETCH(bool, secondReleased);
        Desk desk(true, Kind::Toggle);
        desk.down(0);
        desk.down(400);
        if (secondReleased)
            desk.up(480);
        desk.to(3000);
        QCOMPARE(desk.count(QStringLiteral("down")), 2);
    }

    void theRepeatsAreTheHeartbeatOfAHold()
    {
        Desk desk(false, Kind::Hold);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, 20000);
        QCOMPARE(desk.log, QStringList{ QStringLiteral("down@0") });
        desk.to(last + 299);
        QVERIFY(desk.open);
        desk.to(last + 300);
        QVERIFY(!desk.open);
        QCOMPARE(desk.log.size(), 2);
    }

    void aHoldWithNoFirstRepeatIsMutedWhereKeysRepeat()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        desk.to(999);
        QVERIFY(desk.open);
        desk.to(1000);
        QVERIFY(!desk.open);
        desk.down(2000);
        desk.to(2150);
        QVERIFY2(desk.open, "the next press must open the microphone");
    }

    void aDesktopThatNeverRepeatsIsNotCutOff()
    {
        Desk desk(false, Kind::Hold);
        desk.down(0);
        desk.to(60000);
        QVERIFY(desk.open);
        desk.up(60001);
        QCOMPARE(desk.log, QStringList({ QStringLiteral("down@0"),
                                         QStringLiteral("up@60001") }));
    }

    void repeatsTeachAnUnknownDesktopToExpectThem()
    {
        Desk desk(false, Kind::Hold);
        desk.down(0);
        desk.up(desk.repeatUntil(0, 700) + 10);
        desk.down(2000);
        desk.to(2799);
        QVERIFY(desk.open);
        desk.to(2800);
        QVERIFY(!desk.open);
    }

    void withKeyRepeatOffOnlyTheFirstLongHoldIsCut()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        desk.to(3000);
        QVERIFY(!desk.open);
        desk.up(3000);
        desk.down(4000);
        desk.to(20000);
        QVERIFY(desk.open);
        desk.up(20001);
        QVERIFY(!desk.open);
    }

    void aSlowRepeatDelayIsLearned()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, 2200, 2000);
        QVERIFY2(desk.open, "the repeats prove the key is still down");
        desk.up(last + 10);
        desk.log.clear();
        desk.down(5000);
        desk.repeatUntil(5000, 8000, 2000);
        QCOMPARE(desk.log, QStringList{ QStringLiteral("down@5000") });
    }

    // mutter repeats only the last key pressed: typing during a hold stops the
    // repeats for good.
    void anotherKeyDoesNotEndAHoldOnAPlainKey_data()
    {
        QTest::addColumn<qint64>("typedAt");
        QTest::newRow("before the first repeat") << qint64(300);
        QTest::newRow("after one repeat") << qint64(510);
        QTest::newRow("while repeating") << qint64(2000);
    }
    void anotherKeyDoesNotEndAHoldOnAPlainKey()
    {
        QFETCH(qint64, typedAt);
        Desk desk(true, Kind::PlainHold);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, typedAt);
        desk.to(last + 11999);
        QVERIFY(desk.open);
        QCOMPARE(desk.count(QStringLiteral("up")), 0);
        desk.up(last + 12000);
        QVERIFY(!desk.open);
        desk.down(61000);
        QVERIFY(desk.open);
    }

    // The release of V is lost when Shift is down at that moment.
    void aLostPlainReleaseIsBounded_data()
    {
        QTest::addColumn<qint64>("lastSignal");
        QTest::newRow("before the first repeat") << qint64(0);
        QTest::newRow("after one repeat") << qint64(500);
        QTest::newRow("while repeating") << qint64(2000);
    }
    void aLostPlainReleaseIsBounded()
    {
        QFETCH(qint64, lastSignal);
        Desk desk(true, Kind::PlainHold);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, lastSignal);
        desk.to(last + 12050);
        QVERIFY2(!desk.open, "a lost release left the microphone open");
        desk.down(last + 20000);
        QVERIFY2(desk.open, "the next press must open the microphone");
    }

    void aPlainKeyHasNoLimitWhereKeysNeverRepeat()
    {
        Desk desk(false, Kind::PlainHold);
        desk.down(0);
        desk.to(110000);
        QVERIFY(desk.open);
        desk.up(110001);
        QVERIFY(!desk.open);
    }

    void aPlainPressAfterALostReleaseIsReported()
    {
        Desk desk(true, Kind::PlainHold);
        desk.down(0);
        desk.repeatUntil(0, 2000);
        desk.down(10000);
        QCOMPARE(desk.log.last(), QStringLiteral("down@10000"));
    }

    // It cannot be told from a lost release, so it fails towards muted.
    void anotherKeyEndsAHoldOnAKeyWithAModifier()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, 2000);
        desk.to(last + 300);
        QVERIFY(!desk.open);
    }

    void observedRepeatsAreNeverForgotten()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        desk.up(desk.repeatUntil(0, 700) + 10);
        // Another key right after the press: no repeats, a real release.
        desk.down(2000);
        desk.up(5000);
        // A tap whose modifier went up first: nothing more arrives.
        desk.down(8000);
        desk.to(8800);
        QVERIFY2(!desk.open, "the lost release left the microphone open");
    }

    void anotherActionIsNoProofThatKeysDoNotRepeat()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        desk.to(300);
        desk.presses.activated(QStringLiteral("other"), Kind::Toggle, { 300 });
        desk.presses.deactivated(QStringLiteral("other"), { 380 });
        desk.up(3000);
        desk.down(8000);
        desk.to(9000);
        QVERIFY(!desk.open);
    }

    void aPressLongAfterALostReleaseIsReportedAtOnce_data()
    {
        QTest::addColumn<bool>("hold");
        QTest::newRow("push to talk on KDE") << true;
        QTest::newRow("toggle") << false;
    }
    void aPressLongAfterALostReleaseIsReportedAtOnce()
    {
        QFETCH(bool, hold);
        Desk desk(false, hold ? Kind::Hold : Kind::Toggle);
        desk.down(0);
        desk.down(200000);
        QCOMPARE(desk.log.last(), QStringLiteral("down@200000"));
        desk.up(200000);
        QCOMPARE(desk.count(QStringLiteral("down")), 2);
    }

    void stampsSurviveABusyEventLoop()
    {
        Desk desk(true, Kind::Toggle);
        desk.presses.activated(kId, Kind::Toggle, { 0, 5000 });
        desk.now = 900;
        desk.presses.activated(kId, Kind::Toggle, { 900, 5700 });
        desk.presses.deactivated(kId, { 900, 5780 });
        QCOMPARE(desk.count(QStringLiteral("down")), 2);

        desk.presses.activated(kId, Kind::Toggle, { 2000, 7000 });
        desk.presses.activated(kId, Kind::Toggle, { 2900, 7500 });
        desk.presses.deactivated(kId, { 2990, 7520 });
        QCOMPARE(desk.count(QStringLiteral("down")), 3);
    }

    void stampsThatAreNotMillisecondsAreIgnored()
    {
        Desk desk(true, Kind::Toggle);
        desk.presses.activated(kId, Kind::Toggle, { 0, 1000000 });
        desk.presses.activated(kId, Kind::Toggle, { 500, 1500000 });
        desk.presses.deactivated(kId, { 510, 1510000 });
        QCOMPARE(desk.count(QStringLiteral("down")), 1);
    }

    void releaseAllReportsOnlyWhatIsOpen()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        desk.presses.releaseAll();
        QCOMPARE(desk.count(QStringLiteral("up")), 1);
        desk.down(5000);
        desk.to(7000);
        desk.presses.releaseAll();
        QCOMPARE(desk.count(QStringLiteral("up")), 2);
    }

    void clearForgetsWithoutReporting()
    {
        Desk desk(true, Kind::Hold);
        desk.down(0);
        desk.presses.clear();
        desk.to(5000);
        QCOMPARE(desk.log, QStringList{ QStringLiteral("down@0") });
        QVERIFY(!desk.presses.nextDeadline());
    }
};

QTEST_APPLESS_MAIN(PortalKeyPressesTest)
#include "PortalKeyPressesTest.moc"
