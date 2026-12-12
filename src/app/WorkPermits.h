#pragma once

#include "app/ResourceTrace.h"

#include <QCoreApplication>
#include <QList>
#include <QMutex>
#include <QMetaObject>
#include <QMutexLocker>
#include <QSet>
#include <QThread>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <utility>

namespace lightning {

// Admission tokens for optional preparation work. A caller reserves before it
// dispatches; the token returns on completion, failure or cancellation, so no
// worker ever waits for another scarce resource it already holds.
class WorkPermits
{
private:
    struct State;

public:
    class Permit
    {
    public:
        Permit() = default;
        ~Permit() { release(); }
        Permit(const Permit &) = delete;
        Permit &operator=(const Permit &) = delete;
        Permit(Permit &&other) noexcept
            : m_state(std::move(other.m_state))
            , m_id(std::exchange(other.m_id, 0))
            , m_interactive(other.m_interactive)
        {
        }
        Permit &operator=(Permit &&other) noexcept
        {
            if (this != &other) {
                release();
                m_state = std::move(other.m_state);
                m_id = std::exchange(other.m_id, 0);
                m_interactive = other.m_interactive;
            }
            return *this;
        }

        bool valid() const;
        explicit operator bool() const { return valid(); }

        void release()
        {
            if (!m_state || m_id == 0)
                return;
            const quint64 id = std::exchange(m_id, 0);
            WorkPermits::releaseState(std::move(m_state), id, m_interactive);
        }

    private:
        friend class WorkPermits;
        Permit(std::shared_ptr<State> state, quint64 id, bool interactive)
            : m_state(std::move(state))
            , m_id(id)
            , m_interactive(interactive)
        {
        }

        std::shared_ptr<State> m_state;
        quint64 m_id = 0;
        bool m_interactive = false;
    };

    using Dispatch = std::function<void(Permit)>;
    using Clock = std::function<qint64()>;

    WorkPermits();
    explicit WorkPermits(Clock clock);
    ~WorkPermits();

    // Idempotent. Stops admission, drops queued grants and invalidates every
    // outstanding Permit, so no callback can run after the owner is gone.
    void shutdown();
    bool stopped() const;

    WorkPermits(const WorkPermits &) = delete;
    WorkPermits &operator=(const WorkPermits &) = delete;

    void setOptionalLimit(int limit);
    int optionalLimit() const;
    int optionalActive() const;
    int optionalQueued() const;
    int interactiveActive() const;

    // A grant runs `dispatch` on this object's thread. An optional request is
    // queued when the limit is full; an interactive one never waits.
    quint64 request(bool interactive, Dispatch dispatch);
    bool isQueued(quint64 id) const;
    void promote(quint64 id);
    void cancel(quint64 id);

    struct QueuedRequest
    {
        std::shared_ptr<WorkPermits> owner;
        quint64 id = 0;

        explicit operator bool() const { return bool(owner); }

        void promote() const
        {
            if (owner)
                owner->promote(id);
        }

        void cancel() const
        {
            if (owner)
                owner->cancel(id);
        }
    };

private:
    struct Waiter
    {
        quint64 id = 0;
        Dispatch dispatch;
        qint64 enqueuedNs = 0;
    };

    struct State
    {
        mutable QMutex mutex;
        QThread *thread = nullptr;
        Clock clock;
        int limit = 1;
        QSet<quint64> active;
        QSet<quint64> interactiveIds;
        QList<Waiter> queue;
        quint64 nextId = 1;
        std::atomic<bool> alive{true};
    };

    static void releaseState(std::shared_ptr<State> state, quint64 id,
                             bool interactive);
    static void pump(const std::shared_ptr<State> &state);
    static void runOnOwner(const std::shared_ptr<State> &state,
                           std::function<void()> run);
    static int optionalActiveLocked(const State &state);
    static int interactiveActiveLocked(const State &state);
    static qint64 nowNs();

    std::shared_ptr<State> m_state;
};

inline bool WorkPermits::Permit::valid() const
{
    return m_state && m_id != 0
        && m_state->alive.load(std::memory_order_relaxed);
}

inline WorkPermits::WorkPermits()
    : WorkPermits(Clock{})
{
}

inline WorkPermits::WorkPermits(Clock clock)
    : m_state(std::make_shared<State>())
{
    m_state->thread = QThread::currentThread();
    m_state->clock = clock ? std::move(clock) : Clock(nowNs);
}

inline WorkPermits::~WorkPermits()
{
    shutdown();
}

inline void WorkPermits::shutdown()
{
    QList<Waiter> retired;
    {
        QMutexLocker locker(&m_state->mutex);
        m_state->alive.store(false, std::memory_order_relaxed);
        retired.swap(m_state->queue);
        m_state->active.clear();
        m_state->interactiveIds.clear();
    }
    // Destroying a callback may release another permit from this state.
    retired.clear();
}

inline bool WorkPermits::stopped() const
{
    return !m_state->alive.load(std::memory_order_relaxed);
}

inline qint64 WorkPermits::nowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline int WorkPermits::optionalActiveLocked(const State &state)
{
    return int(state.active.size() - state.interactiveIds.size());
}

inline int WorkPermits::interactiveActiveLocked(const State &state)
{
    return int(state.interactiveIds.size());
}

inline void WorkPermits::setOptionalLimit(int limit)
{
    {
        QMutexLocker locker(&m_state->mutex);
        m_state->limit = limit < 0 ? 0 : limit;
    }
    pump(m_state);
}

inline int WorkPermits::optionalLimit() const
{
    QMutexLocker locker(&m_state->mutex);
    return m_state->limit;
}

inline int WorkPermits::optionalActive() const
{
    QMutexLocker locker(&m_state->mutex);
    return optionalActiveLocked(*m_state);
}

inline int WorkPermits::optionalQueued() const
{
    QMutexLocker locker(&m_state->mutex);
    return int(m_state->queue.size());
}

inline int WorkPermits::interactiveActive() const
{
    QMutexLocker locker(&m_state->mutex);
    return interactiveActiveLocked(*m_state);
}

inline quint64 WorkPermits::request(bool interactive, Dispatch dispatch)
{
    if (!dispatch)
        return 0;
    quint64 id = 0;
    bool granted = false;
    {
        QMutexLocker locker(&m_state->mutex);
        if (!m_state->alive.load(std::memory_order_relaxed))
            return 0;
        id = m_state->nextId++;
        if (!interactive)
            resourcetrace::noteOptionalRequest();
        if (interactive || (m_state->queue.isEmpty()
                            && optionalActiveLocked(*m_state) < m_state->limit)) {
            m_state->active.insert(id);
            if (interactive)
                m_state->interactiveIds.insert(id);
            granted = true;
        } else {
            m_state->queue.append({id, std::move(dispatch), m_state->clock()});
            if (!interactive)
                resourcetrace::noteOptionalQueued();
        }
    }
    if (granted)
        dispatch(Permit(m_state, id, interactive));
    return id;
}

inline bool WorkPermits::isQueued(quint64 id) const
{
    QMutexLocker locker(&m_state->mutex);
    for (const Waiter &waiter : std::as_const(m_state->queue)) {
        if (waiter.id == id)
            return true;
    }
    return false;
}

inline void WorkPermits::promote(quint64 id)
{
    Dispatch dispatch;
    {
        QMutexLocker locker(&m_state->mutex);
        for (auto it = m_state->queue.begin(); it != m_state->queue.end(); ++it) {
            if (it->id == id) {
                dispatch = std::move(it->dispatch);
                m_state->queue.erase(it);
                m_state->active.insert(id);
                m_state->interactiveIds.insert(id);
                break;
            }
        }
    }
    if (dispatch)
        dispatch(Permit(m_state, id, true));
}

inline void WorkPermits::cancel(quint64 id)
{
    if (id == 0)
        return;
    bool freed = false;
    Dispatch retired;
    {
        QMutexLocker locker(&m_state->mutex);
        for (auto it = m_state->queue.begin(); it != m_state->queue.end(); ++it) {
            if (it->id == id) {
                retired = std::move(it->dispatch);
                m_state->queue.erase(it);
                break;
            }
        }
        if (m_state->active.remove(id)) {
            m_state->interactiveIds.remove(id);
            freed = true;
        }
    }
    if (freed)
        pump(m_state);
}

inline void WorkPermits::releaseState(std::shared_ptr<State> state, quint64 id,
                                      bool interactive)
{
    bool freed = false;
    {
        QMutexLocker locker(&state->mutex);
        if (!state->alive.load(std::memory_order_relaxed))
            return;
        if (state->active.remove(id)) {
            state->interactiveIds.remove(id);
            if (!interactive)
                resourcetrace::noteOptionalCompleted();
            freed = true;
        }
    }
    if (freed)
        pump(state);
}

inline void WorkPermits::pump(const std::shared_ptr<State> &state)
{
    QList<Waiter> ready;
    {
        QMutexLocker locker(&state->mutex);
        if (!state->alive.load(std::memory_order_relaxed))
            return;
        while (!state->queue.isEmpty()
               && optionalActiveLocked(*state) < state->limit) {
            Waiter waiter = state->queue.takeFirst();
            state->active.insert(waiter.id);
            ready.append(std::move(waiter));
        }
    }
    for (Waiter &waiter : ready) {
        const quint64 id = waiter.id;
        runOnOwner(state, [state, id, waiter = std::move(waiter)]() mutable {
            {
                QMutexLocker locker(&state->mutex);
                if (!state->alive.load(std::memory_order_relaxed)
                    || !state->active.contains(id)) {
                    if (state->active.remove(id)) {
                        state->interactiveIds.remove(id);
                        WorkPermits::pump(state);
                    }
                    return;
                }
            }
            const qint64 waitMs = qMax<qint64>(
                0, (state->clock() - waiter.enqueuedNs) / 1000000);
            resourcetrace::noteQueueLatencyMs(waitMs);
            waiter.dispatch(Permit(state, id, false));
        });
    }
}

inline void WorkPermits::runOnOwner(const std::shared_ptr<State> &state,
                                    std::function<void()> run)
{
    if (QThread::currentThread() == state->thread) {
        run();
        return;
    }
    QObject *app = QCoreApplication::instance();
    if (!app) {
        run();
        return;
    }
    QMetaObject::invokeMethod(
        app,
        [state, run = std::move(run)] {
            if (state->alive.load())
                run();
        },
        Qt::QueuedConnection);
}

}
