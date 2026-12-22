#include "app/FrameIntervalProbe.h"

#include <QQuickItem>
#include <QQuickWindow>
#include <QtTest/QtTest>

namespace {

class ProbeTimer : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool running MEMBER m_running CONSTANT)
public:
    using QObject::QObject;
    bool m_running = true;
};

class ProbeAnimation : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool running MEMBER m_running CONSTANT)
public:
    using QObject::QObject;
    bool m_running = true;
};

class ProbeAnimatedImage : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool playing MEMBER m_playing CONSTANT)
    Q_PROPERTY(bool paused MEMBER m_paused CONSTANT)
    Q_PROPERTY(QString source MEMBER m_source CONSTANT)
public:
    using QObject::QObject;
    bool m_playing = true;
    bool m_paused = false;
    QString m_source = QStringLiteral("qrc:/probe.gif");
};

class ProbePlaying : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool playing MEMBER m_playing CONSTANT)
    Q_PROPERTY(bool paused MEMBER m_paused CONSTANT)
    Q_PROPERTY(QString source MEMBER m_source CONSTANT)
    Q_PROPERTY(bool running MEMBER m_running CONSTANT)
public:
    using QObject::QObject;
    bool m_playing = true;
    bool m_paused = false;
    QString m_source = QStringLiteral("qrc:/probe.gif");
    bool m_running = true;
};

}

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

    void theRenderStatsListRunningAnimationAndTimerCandidates()
    {
        QQuickWindow window;
        auto *timer = new ProbeTimer(window.contentItem());
        timer->setObjectName(QStringLiteral("probeTimer"));
        auto *animation = new ProbeAnimation(window.contentItem());
        animation->setObjectName(QStringLiteral("probeSpinner"));
        const QString candidates = renderUpdateCandidates(&window);
        QVERIFY2(candidates.contains(QStringLiteral("Timer:probeTimer")),
                 qPrintable(candidates));
        QVERIFY2(candidates.contains(QStringLiteral("Animation:probeSpinner")),
                 qPrintable(candidates));
    }

    void candidatesIncludeItemsParentedOnlyVisually()
    {
        QQuickWindow window;
        QQuickItem item;
        item.setParentItem(window.contentItem());
        auto *animation = new ProbeAnimation(&item);
        animation->setObjectName(QStringLiteral("delegateShimmer"));
        const QString candidates = renderUpdateCandidates(&window);
        QVERIFY2(candidates.contains(QStringLiteral("Animation:delegateShimmer")),
                 qPrintable(candidates));
    }

    void onlyAnimatedImageClassesAreLabelledAnimatedImage()
    {
        QQuickWindow window;
        auto *animated = new ProbeAnimatedImage(window.contentItem());
        animated->setObjectName(QStringLiteral("probeAnimated"));
        auto *plain = new ProbePlaying(window.contentItem());
        plain->setObjectName(QStringLiteral("plainPlaying"));
        const QString candidates = renderUpdateCandidates(&window);
        QVERIFY2(candidates.contains(QStringLiteral("AnimatedImage:probeAnimated")),
                 qPrintable(candidates));
        QVERIFY2(!candidates.contains(QStringLiteral("AnimatedImage:plainPlaying")),
                 qPrintable(candidates));
        QVERIFY2(candidates.contains(QStringLiteral("Animation:plainPlaying")),
                 qPrintable(candidates));
    }
};

QTEST_MAIN(FrameIntervalStatsTest)
#include "FrameIntervalStatsTest.moc"
