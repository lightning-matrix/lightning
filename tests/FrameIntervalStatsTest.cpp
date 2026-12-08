#include "app/FrameIntervalProbe.h"

#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopedPointer>
#include <QtTest/QtTest>

class FrameIntervalStatsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void percentilesAreNearestRankAndTheWorstFrameIsKept()
    {
        FrameIntervalStats s;
        QCOMPARE(s.percentile(50), 0.0);
        QCOMPARE(s.worst(), 0.0);
        for (int i = 0; i < 98; ++i)
            s.add(16.7);
        s.add(40.0);
        s.add(120.0);
        QCOMPARE(s.count(), 100);
        QCOMPARE(s.percentile(50), 16.7);
        QCOMPARE(s.percentile(95), 16.7);
        QCOMPARE(s.percentile(99), 40.0);
        QCOMPARE(s.percentile(100), 120.0);
        QCOMPARE(s.worst(), 120.0);
        QCOMPARE(s.countOver(1000.0 / 60 * 1.25), 2);
        QCOMPARE(s.countOver(1000.0 / 60 * 2.0), 2);
        const QString line = s.summary(60.0, 10.0);
        QVERIFY(line.startsWith(QStringLiteral("frame-intervals n=100 ")));
        QVERIFY(line.contains(QStringLiteral("p99=40.00")));
        QVERIFY(line.contains(QStringLiteral("max=120.00")));
        QVERIFY(line.contains(QStringLiteral("over2x=2")));
        QVERIFY(s.summary(0.0, 10.0).contains(QStringLiteral("refresh_hz=60.0")));
    }

    void aSlowPeriodicRepaintIsNotMotionButAStallingScrollIs()
    {
        FrameIntervalStats idle;
        for (int i = 0; i < 50; ++i)
            idle.add(200.0);
        QVERIFY(!idle.continuousMotion(60.0));

        FrameIntervalStats scroll;
        for (int i = 0; i < 90; ++i)
            scroll.add(16.7);
        for (int i = 0; i < 10; ++i)
            scroll.add(140.0);
        QVERIFY(scroll.continuousMotion(60.0));
        QCOMPARE(scroll.countOver(1000.0 / 60 * 2.0), 10);
    }

    void aHigherRefreshRateTightensTheBudget()
    {
        FrameIntervalStats s;
        for (int i = 0; i < 10; ++i)
            s.add(12.0);
        QCOMPARE(s.countOver(1000.0 / 60 * 1.25), 0);
        QCOMPARE(s.countOver(1000.0 / 120 * 1.25), 10);
    }

    void theRenderFrameCounterTakesExactlyWhatItSaw()
    {
        FrameRateCounter counter;
        QCOMPARE(counter.takeFrames(), 0);
        counter.addFrame();
        counter.addFrame();
        counter.addFrame();
        QCOMPARE(counter.takeFrames(), 3);
        QCOMPARE(counter.takeFrames(), 0);
    }

    void theRenderStatsNameTheRunningAnimationAndTimer()
    {
        QQuickWindow window;
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
import QtQuick
Item {
    id: renderRoot
    objectName: "renderRoot"
    Timer {
        objectName: "probeTimer"
        interval: 1000
        running: true
    }
    NumberAnimation {
        objectName: "probeSpinner"
        target: renderRoot
        property: "opacity"
        running: true
        from: 0
        to: 1
        duration: 900
        loops: Animation.Infinite
    }
}
)", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QQuickItem> root(
            qobject_cast<QQuickItem *>(component.create()));
        QVERIFY(root);
        root->setParentItem(window.contentItem());
        const QString sources = renderUpdateSources(&window);
        QVERIFY2(sources.contains(QStringLiteral("Timer:probeTimer")),
                 qPrintable(sources));
        QVERIFY2(sources.contains(QStringLiteral("Animation:probeSpinner")),
                 qPrintable(sources));
    }
};

QTEST_MAIN(FrameIntervalStatsTest)
#include "FrameIntervalStatsTest.moc"
