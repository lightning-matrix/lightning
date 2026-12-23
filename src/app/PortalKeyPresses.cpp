#include "app/PortalKeyPresses.h"

#include <QStringList>

#include <algorithm>
#include <utility>

PortalKeyPresses::PortalKeyPresses(Report activated, Report deactivated,
                                   bool assumeRepeats)
    : m_activated(std::move(activated))
    , m_deactivated(std::move(deactivated))
    , m_repeats(assumeRepeats ? Repeats::Assumed : Repeats::Unknown)
{
}

qint64 PortalKeyPresses::gap(const Moment &from, const Moment &to)
{
    const qint64 local = to.localMs - from.localMs;
    if (from.stampMs == 0 || to.stampMs < from.stampMs)
        return local;
    const quint64 stamped = to.stampMs - from.stampMs;
    // A desktop whose stamps are not milliseconds is far off the local clock.
    constexpr quint64 kTolerance = 3000;
    if (stamped > quint64(local) + kTolerance
        || stamped + kTolerance < quint64(local))
        return local;
    return qint64(stamped);
}

void PortalKeyPresses::startPress(Press &press, Kind kind,
                                  const Moment &at) const
{
    press = Press{};
    press.kind = kind;
    press.downAt = at;
    press.lastAt = at;
    if (kind != Kind::Toggle
        && (m_repeats == Repeats::Assumed || m_repeats == Repeats::Observed))
        press.deadlineMs = at.localMs
            + (kind == Kind::PlainHold ? kPlainSilenceMs : m_firstRepeatMs);
}

void PortalKeyPresses::activated(const QString &actionId, Kind kind, Moment at)
{
    bool report = false;
    const auto it = m_presses.find(actionId);
    if (it == m_presses.end()) {
        for (Press &other : m_presses)
            other.disturbed = true;
        Press press;
        startPress(press, kind, at);
        m_presses.insert(actionId, press);
        report = true;
    } else if (it->phase == Phase::Down
               && gap(it->downAt, at) > kLongestDelayMs) {
        startPress(*it, kind, at);
        report = true;
    } else if (it->phase == Phase::Down) {
        it->phase = Phase::Undecided;
        it->lastAt = at;
        it->deadlineMs = at.localMs + kConfirmMs;
    } else if (it->phase == Phase::Repeating && it->kind == Kind::PlainHold
               && gap(it->lastAt, at) > kHeartbeatMs + kDrainMs) {
        // Stopped repeats never resume, so this is a press whose predecessor's
        // release was lost.
        startPress(*it, kind, at);
        report = true;
    } else {
        if (it->phase == Phase::Undecided) {
            it->phase = Phase::Repeating;
            m_repeats = Repeats::Observed;
            m_firstRepeatMs = std::clamp<qint64>(
                gap(it->downAt, it->lastAt) + 300, 400, kLongestDelayMs + 300);
        }
        it->lastAt = at;
        it->drained = false;
        it->deadlineMs = at.localMs
            + (it->kind == Kind::PlainHold ? kPlainSilenceMs : kHeartbeatMs);
        report = it->kind != Kind::Toggle && !it->open;
        it->open = true;
    }
    if (report)
        m_activated(actionId);
}

void PortalKeyPresses::deactivated(const QString &actionId, Moment at)
{
    bool pressedAgain = false;
    const auto it = m_presses.find(actionId);
    if (it != m_presses.end()) {
        if (it->phase == Phase::Undecided)
            pressedAgain = gap(it->lastAt, at) >= kShortestTapMs;
        else if (it->phase == Phase::Down && m_repeats == Repeats::Assumed
                 && it->kind != Kind::PlainHold && !it->disturbed
                 && gap(it->downAt, at) > m_firstRepeatMs)
            m_repeats = Repeats::No;
        m_presses.erase(it);
    }
    if (pressedAgain)
        m_activated(actionId);
    m_deactivated(actionId);
}

void PortalKeyPresses::tick(qint64 localMs)
{
    QStringList pressed;
    QStringList released;
    for (auto it = m_presses.begin(); it != m_presses.end();) {
        if (it->deadlineMs < 0 || it->deadlineMs > localMs) {
            ++it;
            continue;
        }
        switch (it->phase) {
        case Phase::Down:
            // The release may have been lost. The press stays known: a late
            // repeat or release still belongs to it.
            it->open = false;
            it->deadlineMs = -1;
            released.append(it.key());
            break;
        case Phase::Undecided: {
            const Moment at = it->lastAt;
            startPress(*it, it->kind, at);
            pressed.append(it.key());
            break;
        }
        case Phase::Repeating:
            if (it->drained) {
                released.append(it.key());
                it = m_presses.erase(it);
                continue;
            }
            it->drained = true;
            it->deadlineMs = localMs + kDrainMs;
            break;
        }
        ++it;
    }
    // Reported last: a receiver may clear the presses.
    for (const QString &id : std::as_const(released))
        m_deactivated(id);
    for (const QString &id : std::as_const(pressed))
        m_activated(id);
}

std::optional<qint64> PortalKeyPresses::nextDeadline() const
{
    std::optional<qint64> next;
    for (const Press &press : m_presses) {
        if (press.deadlineMs >= 0 && (!next || press.deadlineMs < *next))
            next = press.deadlineMs;
    }
    return next;
}

bool PortalKeyPresses::undecided(const QString &actionId) const
{
    const auto it = m_presses.constFind(actionId);
    return it != m_presses.constEnd() && it->phase == Phase::Undecided;
}

void PortalKeyPresses::releaseAll()
{
    const QHash<QString, Press> presses = std::exchange(m_presses, {});
    for (auto it = presses.cbegin(); it != presses.cend(); ++it) {
        if (it->open)
            m_deactivated(it.key());
    }
}

void PortalKeyPresses::clear()
{
    m_presses.clear();
}
