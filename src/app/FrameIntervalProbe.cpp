#include "app/FrameIntervalProbe.h"

#include <QQuickItem>
#include <QQuickWindow>
#include <QScreen>
#include <QSet>
#include <QtGlobal>

#include <algorithm>
#include <cmath>

double FrameIntervalStats::percentile(double p) const
{
    if (m_samples.isEmpty())
        return 0.0;
    QVector<double> sorted = m_samples;
    std::sort(sorted.begin(), sorted.end());
    const double clamped = std::clamp(p, 0.0, 100.0);
    int rank = int(std::ceil(clamped / 100.0 * sorted.size()));
    rank = std::clamp(rank, 1, int(sorted.size()));
    return sorted.at(rank - 1);
}

double FrameIntervalStats::worst() const
{
    return m_samples.isEmpty()
        ? 0.0 : *std::max_element(m_samples.cbegin(), m_samples.cend());
}

int FrameIntervalStats::countOver(double ms) const
{
    return int(std::count_if(m_samples.cbegin(), m_samples.cend(),
                             [ms](double v) { return v > ms; }));
}

QString FrameIntervalStats::summary(double refreshHz, double windowSeconds) const
{
    const double hz = refreshHz > 1.0 ? refreshHz : 60.0;
    const double interval = 1000.0 / hz;
    return QStringLiteral(
               "frame-intervals n=%1 window_s=%2 refresh_hz=%3 p50=%4 p95=%5 "
               "p99=%6 max=%7 over1.25x=%8 over2x=%9")
        .arg(count())
        .arg(windowSeconds, 0, 'f', 1)
        .arg(hz, 0, 'f', 1)
        .arg(percentile(50), 0, 'f', 2)
        .arg(percentile(95), 0, 'f', 2)
        .arg(percentile(99), 0, 'f', 2)
        .arg(worst(), 0, 'f', 2)
        .arg(countOver(interval * 1.25))
        .arg(countOver(interval * 2.0));
}

bool FrameIntervalStats::continuousMotion(double refreshHz) const
{
    const double hz = refreshHz > 1.0 ? refreshHz : 60.0;
    return count() > 0 && percentile(50) <= 3.0 * 1000.0 / hz;
}

namespace {

// Delegates created by views and repeaters are often reachable only through
// the visual tree, not through QObject parents.
QList<QObject *> objectsUnder(const QQuickWindow *window)
{
    QList<QObject *> found{window->contentItem()};
    QSet<QObject *> seen{window->contentItem()};
    const auto add = [&found, &seen](QObject *object) {
        if (seen.contains(object))
            return;
        seen.insert(object);
        found.append(object);
    };
    for (QObject *child : window->children())
        add(child);
    for (qsizetype i = 0; i < found.size(); ++i) {
        QObject *object = found.at(i);
        for (QObject *child : object->children())
            add(child);
        if (auto *item = qobject_cast<QQuickItem *>(object)) {
            const auto visualChildren = item->childItems();
            for (QQuickItem *child : visualChildren)
                add(child);
        }
    }
    return found;
}

} // namespace

QString renderUpdateCandidates(const QQuickWindow *window)
{
    if (!window)
        return QStringLiteral("none");
    QStringList parts;
    int dropped = 0;
    const auto objects = objectsUnder(window);
    for (QObject *object : objects) {
        const QVariant playing = object->property("playing");
        const QVariant running = object->property("running");
        QString kind;
        const QByteArray cls = object->metaObject()->className();
        if (playing.isValid() && playing.toBool()) {
            if (object->property("paused").toBool())
                continue;
            const QVariant source = object->property("source");
            if (source.isValid() && source.toString().isEmpty())
                continue;
            if (cls.contains("AnimatedImage"))
                kind = QStringLiteral("AnimatedImage");
        }
        if (kind.isEmpty()) {
            if (running.isValid() && running.toBool())
                kind = cls.contains("Timer") ? QStringLiteral("Timer")
                                              : QStringLiteral("Animation");
            else
                continue;
        }
        if (parts.size() == 8) {
            ++dropped;
            continue;
        }
        QString name = object->objectName();
        if (name.isEmpty() && object->parent())
            name = object->parent()->objectName();
        parts << (name.isEmpty() ? kind
                                 : kind + QLatin1Char(':') + name);
    }
    if (dropped > 0)
        parts << QStringLiteral("+%1").arg(dropped);
    return parts.isEmpty() ? QStringLiteral("none")
                           : parts.join(QLatin1Char(','));
}

FrameIntervalProbe::FrameIntervalProbe(QQuickWindow *window, QObject *parent)
    : QObject(parent)
    , m_window(window)
{
    m_clock.start();
    if (window) {
        // Direct: stamp the swap on the thread that performed it.
        connect(window, &QQuickWindow::frameSwapped, this,
                [this] { onFrameSwapped(); }, Qt::DirectConnection);
    }
    m_reportTimer.setInterval(kReportMs);
    connect(&m_reportTimer, &QTimer::timeout, this, [this] { report(); });
    m_reportTimer.start();
    if (renderStatsEnabledByEnvironment()) {
        m_statsClock.start();
        m_statsTimer.setInterval(kStatsReportMs);
        connect(&m_statsTimer, &QTimer::timeout, this,
                [this] { reportRenderStats(); });
        m_statsTimer.start();
    }
}

bool FrameIntervalProbe::enabledByEnvironment()
{
    return qEnvironmentVariableIsSet("LIGHTNING_FRAME_TRACE")
        || renderStatsEnabledByEnvironment();
}

bool FrameIntervalProbe::renderStatsEnabledByEnvironment()
{
    return qEnvironmentVariableIsSet("LIGHTNING_RENDER_TRACE");
}

void FrameIntervalProbe::onFrameSwapped()
{
    m_rate.addFrame();
    std::lock_guard<std::mutex> lock(m_mutex);
    const qint64 now = m_clock.nsecsElapsed();
    if (m_lastNs >= 0) {
        const double ms = double(now - m_lastNs) / 1e6;
        if (ms <= kIdleGapMs && m_stats.count() < kMaxSamples)
            m_stats.add(ms);
    }
    m_lastNs = now;
}

void FrameIntervalProbe::report()
{
    FrameIntervalStats window;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        window = m_stats;
        m_stats.clear();
    }
    if (window.count() < kMinFrames)
        return;
    double hz = 60.0;
    if (m_window && m_window->screen())
        hz = m_window->screen()->refreshRate();
    if (!window.continuousMotion(hz))
        return;
    qInfo().noquote() << window.summary(hz, kReportMs / 1000.0);
}

void FrameIntervalProbe::reportRenderStats()
{
    const int frames = m_rate.takeFrames();
    const double seconds = m_statsClock.restart() / 1000.0;
    double hz = 60.0;
    if (m_window && m_window->screen())
        hz = m_window->screen()->refreshRate();
    QString visibility = QStringLiteral("none");
    int swapInterval = -1;
    bool visible = false;
    bool exposed = false;
    if (m_window) {
        switch (m_window->visibility()) {
        case QWindow::Windowed: visibility = QStringLiteral("windowed"); break;
        case QWindow::Minimized: visibility = QStringLiteral("minimized"); break;
        case QWindow::Maximized: visibility = QStringLiteral("maximized"); break;
        case QWindow::FullScreen: visibility = QStringLiteral("fullscreen"); break;
        case QWindow::AutomaticVisibility:
            visibility = QStringLiteral("automatic"); break;
        case QWindow::Hidden: visibility = QStringLiteral("hidden"); break;
        }
        visible = m_window->isVisible();
        exposed = m_window->isExposed();
        swapInterval = m_window->format().swapInterval();
    }
    QByteArray loop = qgetenv("QSG_RENDER_LOOP");
    if (loop.isEmpty())
        loop = "qt-default";
    QByteArray vsyncOff = qgetenv("QSG_NO_VSYNC");
    qInfo().noquote() << QStringLiteral(
        "render-stats fps=%1 frames=%2 window_s=%3 refresh_hz=%4 "
        "swap_interval=%5 render_loop=%6 vsync_off_env=%7 visible=%8 "
        "exposed=%9 visibility=%10 candidates=%11")
        .arg(frames / seconds, 0, 'f', 1)
        .arg(frames)
        .arg(seconds, 0, 'f', 1)
        .arg(hz, 0, 'f', 1)
        .arg(swapInterval)
        .arg(QString::fromLatin1(loop))
        .arg(vsyncOff.isEmpty() ? QStringLiteral("0")
                                : QString::fromLatin1(vsyncOff))
        .arg(visible ? 1 : 0)
        .arg(exposed ? 1 : 0)
        .arg(visibility)
        .arg(renderUpdateCandidates(m_window));
}
