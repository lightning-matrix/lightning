#pragma once

#include <QCoreApplication>
#include <QList>
#include <QMutex>
#include <QMetaObject>
#include <QMutexLocker>
#include <QSet>
#include <QThread>

#include <atomic>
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
        {
        }
        Permit &operator=(Permit &&other) noexcept
        {
            if (this != &other) {
                release();
                m_state = std::move(other.m_state);
                m_id = std::exchange(other.m_id, 0);
            }
            return *this;
        }

        bool valid() const { return m_state && m_id != 0; }
        explicit operator bool() const { return valid(); }

        void release()
        {
            if (!m_state || m_id == 0)
                return;
            const quint64 id = std::exchange(m_id, 0);
            WorkPermits::releaseState(std::move(m_state), id);
        }

    private:
        friend class WorkPermits;
        Permit(std::shared_ptr<State> state, quint64 id)
            : m_state(std::move(state))
            , m_id(id)
        {
        }

        std::shared_ptr<State> m_state;
        quint64 m_id = 0;
    };

    using Dispatch = std::function<void(Permit)>;

    WorkPermits();
    ~WorkPermits();

    WorkPermits(const WorkPermits &) = delete;
    WorkPermits &operator=(const WorkPermits &) = delete;

    void setOptionalLimit(int limit);
    int optionalLimit() const;
    int optionalActive() const;
    int optionalQueued() const;
    int interactiveActive() const;

    // GUI-thread admission: a grant runs `dispatch` on the calling thread.
    // Workers only return permits.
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
    };

    struct State
    {
        mutable QMutex mutex;
        QThread *thread = nullptr;
        int limit = 1;
        QSet<quint64> active;
        QSet<quint64> interactiveIds;
        QList<Waiter> queue;
        quint64 nextId = 1;
        std::atomic<bool> alive{true};
    };

    static void releaseState(std::shared_ptr<State> state, quint64 id);
    static void pump(const std::shared_ptr<State> &state);
    static void runOnOwner(const std::shared_ptr<State> &state,
                           std::function<void()> run);
    static int optionalActiveLocked(const State &state);
    static int interactiveActiveLocked(const State &state);

    std::shared_ptr<State> m_state;
};

inline WorkPermits::WorkPermits()
    : m_state(std::make_shared<State>())
{
    m_state->thread = QThread::currentThread();
}

inline WorkPermits::~WorkPermits()
{
    m_state->alive.store(false);
    QMutexLocker locker(&m_state->mutex);
    m_state->queue.clear();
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
        if (!m_state->alive.load())
            return 0;
        id = m_state->nextId++;
        if (interactive || (m_state->queue.isEmpty()
                            && optionalActiveLocked(*m_state) < m_state->limit)) {
            m_state->active.insert(id);
            if (interactive)
                m_state->interactiveIds.insert(id);
            granted = true;
        } else {
            m_state->queue.append({id, std::move(dispatch)});
        }
    }
    if (granted)
        dispatch(Permit(m_state, id));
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
        dispatch(Permit(m_state, id));
}

// A granted request is released by its Permit; cancel only drops a queued one.
inline void WorkPermits::cancel(quint64 id)
{
    QMutexLocker locker(&m_state->mutex);
    m_state->queue.removeIf([id](const Waiter &waiter) { return waiter.id == id; });
}

inline void WorkPermits::releaseState(std::shared_ptr<State> state, quint64 id)
{
    bool freed = false;
    {
        QMutexLocker locker(&state->mutex);
        if (!state->alive.load())
            return;
        freed = state->active.remove(id);
        state->interactiveIds.remove(id);
    }
    if (freed)
        pump(state);
}

inline void WorkPermits::pump(const std::shared_ptr<State> &state)
{
    runOnOwner(state, [state] {
        for (;;) {
            Waiter waiter;
            {
                QMutexLocker locker(&state->mutex);
                if (!state->alive.load() || state->queue.isEmpty()
                    || optionalActiveLocked(*state) >= state->limit)
                    return;
                waiter = state->queue.takeFirst();
                state->active.insert(waiter.id);
            }
            waiter.dispatch(Permit(state, waiter.id));
        }
    });
}

inline void WorkPermits::runOnOwner(const std::shared_ptr<State> &state,
                                    std::function<void()> run)
{
    if (QThread::currentThread() == state->thread) {
        run();
        return;
    }
    QObject *app = QCoreApplication::instance();
    if (!app)
        return;
    QMetaObject::invokeMethod(
        app,
        [state, run = std::move(run)] {
            if (state->alive.load())
                run();
        },
        Qt::QueuedConnection);
}

}
