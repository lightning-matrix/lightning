#pragma once

#include "matrix/OperationLedger.h"

#include <QHash>
#include <QList>
#include <QString>

#include <chrono>
#include <functional>

namespace matrix::pending {

using operations::Context;
using operations::Outcome;

inline constexpr qint64 kReadDefaultMs = 30 * 1000;

// Reads and mutations expire a fixed interval after acceptance. A long job
// declares its own inactivity budget and every progress resets it.
struct Timing {
    enum class Mode { Read, Mutation, LongJob };
    Mode mode = Mode::Read;
    qint64 deadlineMs = kReadDefaultMs;
};

enum class State {
    Unknown,
    Tentative,
    Pending,
    Indeterminate,
    CancelRequested,
    Succeeded,
    Failed,
    Cancelled,
    Panicked,
    Rejected,
    Superseded,
};

enum class Admission {
    Accepted,
    Invalid,
    Busy,
    Duplicate,
    Retired,
};

enum class Settlement {
    Won,
    Late,
    Duplicate,
    Stale,
    Tentative,
    Superseded,
    Unknown,
};

struct Settled {
    Settlement verdict = Settlement::Unknown;
    State state = State::Unknown;
    Context context;
};

struct Expired {
    quint64 opId = 0;
    quint64 lifecycle = 0;
    Context context;
};

// Timing and observation state for one bridge's accepted operations. Terminal
// normalization, duplicate suppression and delivery reservations stay in
// OperationLedger; this tracker decides when an unanswered operation becomes
// indeterminate and whether a terminal is still the current one.
class PendingTracker
{
public:
    explicit PendingTracker(int capacity = 512)
        : m_capacity(capacity > 0 ? capacity : 1)
    {
    }

    void setClock(std::function<qint64()> clock)
    {
        m_clock = clock;
    }

    void setBridge(quint64 bridge)
    {
        if (bridge == m_bridge)
            return;
        retireBridge();
        m_bridge = bridge;
    }
    quint64 bridge() const { return m_bridge; }

    Admission begin(quint64 opId, quint64 lifecycle, const Timing &timing,
                    const Context &context = {})
    {
        if (opId == 0)
            return Admission::Invalid;
        if (timing.mode == Timing::Mode::LongJob && timing.deadlineMs <= 0)
            return Admission::Invalid;
        if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle)
            return Admission::Retired;
        if (m_entries.contains(opId) || m_tombstones.contains(opId))
            return Admission::Duplicate;
        if (m_entries.size() >= m_capacity)
            return Admission::Busy;
        Timing stored = timing;
        if (stored.mode != Timing::Mode::LongJob && stored.deadlineMs <= 0)
            stored.deadlineMs = kReadDefaultMs;
        m_entries.insert(
            opId, Entry{ lifecycle, stored, State::Tentative, context, 0 });
        return Admission::Accepted;
    }

    bool accept(quint64 opId)
    {
        const auto it = m_entries.find(opId);
        if (it == m_entries.end())
            return false;
        if (it->state == State::Tentative) {
            it->state = State::Pending;
            it->deadlineMs = clockNow() + it->timing.deadlineMs;
        }
        return it->state == State::Pending;
    }

    bool refuse(quint64 opId)
    {
        const auto it = m_entries.find(opId);
        if (it == m_entries.end() || it->state != State::Tentative)
            return false;
        const Entry entry = *it;
        m_entries.erase(it);
        rememberTombstone(
            opId, Tombstone{ entry.lifecycle, State::Rejected, entry.context });
        return true;
    }

    // Async updates carry the bridge and lifecycle captured at admission.
    bool progress(quint64 bridge, quint64 opId, quint64 lifecycle)
    {
        if (bridge != m_bridge)
            return false;
        const auto it = m_entries.find(opId);
        if (it == m_entries.end() || it->lifecycle != lifecycle
            || it->state != State::Pending)
            return false;
        if (it->timing.mode == Timing::Mode::LongJob) {
            const qint64 now = clockNow();
            if (now < it->deadlineMs)
                it->deadlineMs = now + it->timing.deadlineMs;
        }
        return true;
    }

    QList<Expired> expire()
    {
        QList<Expired> expired;
        const qint64 now = clockNow();
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
            if (it->state != State::Pending || now < it->deadlineMs)
                continue;
            it->state = State::Indeterminate;
            expired.append(Expired{ it.key(), it->lifecycle, it->context });
        }
        return expired;
    }

    Settled settle(quint64 bridge, quint64 opId, quint64 lifecycle, Outcome outcome)
    {
        Settled result;
        if (bridge != m_bridge) {
            result.verdict = Settlement::Stale;
            return result;
        }
        if (opId == 0)
            return result;
        if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle) {
            result.verdict = Settlement::Stale;
            return result;
        }
        const auto it = m_entries.find(opId);
        if (it == m_entries.end()) {
            const auto tomb = m_tombstones.constFind(opId);
            if (tomb != m_tombstones.cend()) {
                if (tomb->lifecycle != lifecycle) {
                    result.verdict = Settlement::Stale;
                    return result;
                }
                result.verdict = tomb->state == State::Superseded
                    ? Settlement::Superseded
                    : Settlement::Duplicate;
                result.state = tomb->state;
                result.context = tomb->context;
            }
            return result;
        }
        if (it->lifecycle != lifecycle) {
            result.verdict = Settlement::Stale;
            return result;
        }
        if (it->state == State::Tentative) {
            result.verdict = Settlement::Tentative;
            return result;
        }
        result.verdict = it->state == State::Indeterminate ? Settlement::Late
                                                           : Settlement::Won;
        result.state = terminalFor(outcome);
        result.context = it->context;
        const Entry entry = *it;
        m_entries.erase(it);
        rememberTombstone(
            opId, Tombstone{ entry.lifecycle, result.state, entry.context });
        return result;
    }

    bool requestCancel(quint64 opId)
    {
        const auto it = m_entries.find(opId);
        if (it == m_entries.end())
            return false;
        if (it->state == State::Pending || it->state == State::Indeterminate)
            it->state = State::CancelRequested;
        return it->state == State::CancelRequested;
    }

    bool confirmCancelled(quint64 bridge, quint64 opId, quint64 lifecycle)
    {
        if (bridge != m_bridge)
            return false;
        const auto it = m_entries.find(opId);
        if (it == m_entries.end() || it->lifecycle != lifecycle
            || it->state != State::CancelRequested)
            return false;
        const Entry entry = *it;
        m_entries.erase(it);
        rememberTombstone(
            opId, Tombstone{ entry.lifecycle, State::Cancelled, entry.context });
        return true;
    }

    // Drops a read's observation so a retry can take a new id; a mutation or
    // a long job must keep its eventual result.
    bool supersedeRead(quint64 opId)
    {
        const auto it = m_entries.find(opId);
        if (it == m_entries.end() || it->state == State::Tentative
            || it->timing.mode != Timing::Mode::Read) {
            return false;
        }
        const Entry entry = *it;
        m_entries.erase(it);
        rememberTombstone(
            opId, Tombstone{ entry.lifecycle, State::Superseded, entry.context });
        return true;
    }

    int retireLifecycle(quint64 lifecycle)
    {
        if (lifecycle == 0)
            return 0;
        QList<quint64> doomed;
        for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
            if (it->lifecycle <= lifecycle)
                doomed.append(it.key());
        }
        for (quint64 opId : doomed)
            m_entries.remove(opId);
        for (auto it = m_tombstones.begin(); it != m_tombstones.end();) {
            if (it->lifecycle <= lifecycle) {
                m_tombstoneOrder.removeAll(it.key());
                it = m_tombstones.erase(it);
            } else {
                ++it;
            }
        }
        if (lifecycle > m_retiredLifecycle)
            m_retiredLifecycle = lifecycle;
        return int(doomed.size());
    }

    void retireBridge()
    {
        m_entries.clear();
        m_tombstones.clear();
        m_tombstoneOrder.clear();
        m_retiredLifecycle = 0;
        ++m_bridge;
    }

    State stateOf(quint64 opId) const
    {
        const auto it = m_entries.constFind(opId);
        if (it != m_entries.cend())
            return it->state;
        const auto tomb = m_tombstones.constFind(opId);
        if (tomb != m_tombstones.cend())
            return tomb->state;
        return State::Unknown;
    }

    bool isTracked(quint64 opId) const { return m_entries.contains(opId); }
    int pending() const { return int(m_entries.size()); }
    int tombstones() const { return int(m_tombstones.size()); }
    int capacity() const { return m_capacity; }
    quint64 retiredLifecycle() const { return m_retiredLifecycle; }

private:
    struct Entry {
        quint64 lifecycle = 0;
        Timing timing;
        State state = State::Tentative;
        Context context;
        qint64 deadlineMs = 0;
    };

    struct Tombstone {
        quint64 lifecycle = 0;
        State state = State::Unknown;
        Context context;
    };

    qint64 clockNow() const
    {
        if (m_clock)
            return m_clock();
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    static State terminalFor(Outcome outcome)
    {
        switch (outcome) {
        case Outcome::Succeeded:
            return State::Succeeded;
        case Outcome::Failed:
            return State::Failed;
        case Outcome::Cancelled:
            return State::Cancelled;
        case Outcome::Panicked:
            return State::Panicked;
        }
        return State::Failed;
    }

    void rememberTombstone(quint64 opId, const Tombstone &tombstone)
    {
        if (m_tombstones.contains(opId))
            return;
        while (m_tombstones.size() >= m_capacity && !m_tombstoneOrder.isEmpty())
            m_tombstones.remove(m_tombstoneOrder.takeFirst());
        m_tombstones.insert(opId, tombstone);
        m_tombstoneOrder.append(opId);
    }

    int m_capacity;
    quint64 m_bridge = 1;
    quint64 m_retiredLifecycle = 0;
    std::function<qint64()> m_clock;
    QHash<quint64, Entry> m_entries;
    QHash<quint64, Tombstone> m_tombstones;
    QList<quint64> m_tombstoneOrder;
};

} // namespace matrix::pending
