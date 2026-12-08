#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <mutex>

class QQuickWindow;

class FrameIntervalStats
{
public:
    void add(double intervalMs) { m_samples.append(intervalMs); }
    int count() const { return int(m_samples.size()); }
    void clear() { m_samples.clear(); }
    double percentile(double p) const;
    double worst() const;
    int countOver(double ms) const;
    QString summary(double refreshHz, double windowSeconds) const;
    bool continuousMotion(double refreshHz) const;

private:
    QVector<double> m_samples;
};

class FrameRateCounter
{
public:
    void addFrame() { m_frames.fetch_add(1, std::memory_order_relaxed); }
    int takeFrames() { return m_frames.exchange(0, std::memory_order_relaxed); }

private:
    std::atomic<int> m_frames{0};
};

// Names the running animations, animators and timers under a window, so a
// render-stats line says what keeps the scene graph updating.
QString renderUpdateSources(const QQuickWindow *window);

class FrameIntervalProbe : public QObject
{
    Q_OBJECT
public:
    static constexpr int kReportMs = 10000;
    static constexpr int kStatsReportMs = 1000;
    static constexpr int kMinFrames = 30;
    static constexpr double kIdleGapMs = 250.0;
    static constexpr int kMaxSamples = 20000;

    explicit FrameIntervalProbe(QQuickWindow *window, QObject *parent = nullptr);
    static bool enabledByEnvironment();
    static bool renderStatsEnabledByEnvironment();

private:
    void onFrameSwapped();   // render thread
    void report();
    void reportRenderStats();

    QPointer<QQuickWindow> m_window;
    QTimer m_reportTimer;
    QTimer m_statsTimer;
    FrameRateCounter m_rate;
    std::mutex m_mutex;
    QElapsedTimer m_clock;
    qint64 m_lastNs = -1;
    FrameIntervalStats m_stats;
};
