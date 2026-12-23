#include "app/PortalKeyPresses.h"

#include <QStringList>
#include <QTest>

namespace {
const auto kId = QStringLiteral("action");

/// Drives the presses on a clock that moves only when told to, running every
/// deadline on the way.
struct Desk
{
    explicit Desk(bool expectRepeats, bool holdAction)
        : presses([this](const QString &) { note(QStringLiteral("down")); },
                  [this](const QString &) { note(QStringLiteral("up")); },
                  expectRepeats)
        , hold(holdAction)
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
        presses.activated(kId, hold, now);
    }
    void up(qint64 ms)
    {
        to(ms);
        presses.deactivated(kId, now);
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
    bool hold = false;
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
        Desk desk(expectRepeats, false);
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
        Desk desk(true, false);
        desk.down(0);
        desk.down(500);
        desk.up(520);
        desk.to(2000);
        QCOMPARE(desk.count(QStringLiteral("down")), 1);
    }

    void twoQuickPressesAreTwo()
    {
        Desk desk(true, false);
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
        Desk desk(true, false);
        desk.down(0);
        desk.down(400);
        if (secondReleased)
            desk.up(480);
        desk.to(3000);
        QCOMPARE(desk.count(QStringLiteral("down")), 2);
    }

    void theRepeatsAreTheHeartbeatOfAHold()
    {
        Desk desk(false, true);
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
        Desk desk(true, true);
        desk.down(0);
        desk.to(999);
        QVERIFY(desk.open);
        desk.to(1000);
        QVERIFY(!desk.open);
        desk.down(3000);
        desk.to(3150);
        QVERIFY2(desk.open, "the next press must open the microphone");
    }

    void aDesktopThatNeverRepeatsIsNotCutOff()
    {
        Desk desk(false, true);
        desk.down(0);
        desk.to(60000);
        QVERIFY(desk.open);
        desk.up(60001);
        QCOMPARE(desk.log, QStringList({ QStringLiteral("down@0"),
                                         QStringLiteral("up@60001") }));
    }

    void repeatsTeachAnUnknownDesktopToExpectThem()
    {
        Desk desk(false, true);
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
        Desk desk(true, true);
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
        Desk desk(true, true);
        desk.down(0);
        const qint64 last = desk.repeatUntil(0, 2200, 2000);
        QVERIFY2(desk.open, "the repeats prove the key is still down");
        desk.up(last + 10);
        desk.log.clear();
        desk.down(5000);
        desk.repeatUntil(5000, 8000, 2000);
        QCOMPARE(desk.log, QStringList{ QStringLiteral("down@5000") });
    }

    void clearForgetsWithoutReporting()
    {
        Desk desk(true, true);
        desk.down(0);
        desk.presses.clear();
        desk.to(5000);
        QCOMPARE(desk.log, QStringList{ QStringLiteral("down@0") });
        QVERIFY(!desk.presses.nextDeadline());
    }
};

QTEST_APPLESS_MAIN(PortalKeyPressesTest)
#include "PortalKeyPressesTest.moc"
