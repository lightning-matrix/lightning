#pragma once

#include <QByteArray>
#include <QLoggingCategory>
#include <QString>
#include <QtGlobal>

#include <atomic>

namespace resourcetrace {

// Counters only: no job tags, paths or account data ever pass through here.
// WorkPermits and GuiStallTracer feed it; ResourcePolicy logs a summary when
// LIGHTNING_RESOURCE_TRACE is set.
inline bool enabled()
{
    static const bool value = [] {
        const QByteArray raw = qgetenv("LIGHTNING_RESOURCE_TRACE");
        return !raw.isEmpty() && raw != "0";
    }();
    return value;
}

struct Counters
{
    std::atomic<int> optionalRequests{0};
    std::atomic<int> optionalQueued{0};
    std::atomic<int> optionalCompleted{0};
    std::atomic<qint64> lastQueueMs{0};
    std::atomic<qint64> maxQueueMs{0};
    std::atomic<int> guiStalls{0};
    std::atomic<qint64> lastGuiStallMs{0};
};

inline Counters &counters()
{
    static Counters value;
    return value;
}

inline QLoggingCategory &category()
{
    static QLoggingCategory value("lightning.resourcetrace");
    return value;
}

inline void noteOptionalRequest()
{
    counters().optionalRequests.fetch_add(1, std::memory_order_relaxed);
}

inline void noteOptionalQueued()
{
    counters().optionalQueued.fetch_add(1, std::memory_order_relaxed);
}

inline void noteOptionalCompleted()
{
    counters().optionalCompleted.fetch_add(1, std::memory_order_relaxed);
}

inline void noteQueueLatencyMs(qint64 ms)
{
    Counters &c = counters();
    c.lastQueueMs.store(ms, std::memory_order_relaxed);
    qint64 current = c.maxQueueMs.load(std::memory_order_relaxed);
    while (ms > current
           && !c.maxQueueMs.compare_exchange_weak(
               current, ms, std::memory_order_relaxed)) {
    }
}

inline void noteGuiStall(qint64 ms)
{
    Counters &c = counters();
    c.guiStalls.fetch_add(1, std::memory_order_relaxed);
    c.lastGuiStallMs.store(ms, std::memory_order_relaxed);
}

inline int optionalRequests()
{
    return counters().optionalRequests.load(std::memory_order_relaxed);
}

inline int optionalQueued()
{
    return counters().optionalQueued.load(std::memory_order_relaxed);
}

inline int optionalCompleted()
{
    return counters().optionalCompleted.load(std::memory_order_relaxed);
}

inline qint64 lastQueueMs()
{
    return counters().lastQueueMs.load(std::memory_order_relaxed);
}

inline qint64 maxQueueMs()
{
    return counters().maxQueueMs.load(std::memory_order_relaxed);
}

inline int guiStalls()
{
    return counters().guiStalls.load(std::memory_order_relaxed);
}

inline qint64 lastGuiStallMs()
{
    return counters().lastGuiStallMs.load(std::memory_order_relaxed);
}

inline void resetForTest()
{
    Counters &c = counters();
    c.optionalRequests.store(0, std::memory_order_relaxed);
    c.optionalQueued.store(0, std::memory_order_relaxed);
    c.optionalCompleted.store(0, std::memory_order_relaxed);
    c.lastQueueMs.store(0, std::memory_order_relaxed);
    c.maxQueueMs.store(0, std::memory_order_relaxed);
    c.guiStalls.store(0, std::memory_order_relaxed);
    c.lastGuiStallMs.store(0, std::memory_order_relaxed);
}

inline QString summaryLine(int optionalActive, int optionalPending)
{
    return QStringLiteral(
               "optional_active=%1 optional_queued_now=%2 "
               "optional_requests=%3 optional_queued=%4 "
               "optional_completed=%5 queue_last_ms=%6 queue_max_ms=%7 "
               "gui_stalls=%8 gui_last_stall_ms=%9")
        .arg(optionalActive)
        .arg(optionalPending)
        .arg(optionalRequests())
        .arg(optionalQueued())
        .arg(optionalCompleted())
        .arg(lastQueueMs())
        .arg(maxQueueMs())
        .arg(guiStalls())
        .arg(lastGuiStallMs());
}

inline void logSummary(const char *reason, int optionalActive, int optionalPending)
{
    if (!enabled())
        return;
    qCInfo(category) << "resource-trace reason=" << reason
                       << summaryLine(optionalActive, optionalPending);
}

}
