#include "app/PortalKeyPresses.h"

#include <QStringList>

#include <algorithm>
#include <utility>

PortalKeyPresses::PortalKeyPresses(Report activated, Report deactivated,
                                   bool expectRepeats)
    : m_activated(std::move(activated))
    , m_deactivated(std::move(deactivated))
    , m_repeats(expectRepeats ? Repeats::Yes : Repeats::Unknown)
{
}

qint64 PortalKeyPresses::firstRepeatDeadline(const Press &press) const
{
    return press.hold && m_repeats == Repeats::Yes
        ? press.downAtMs + m_firstRepeatMs : -1;
}

bool PortalKeyPresses::becomeNewPress(Press &press) const
{
    press.phase = Phase::Down;
    press.downAtMs = press.undecidedAtMs;
    press.deadlineMs = firstRepeatDeadline(press);
    // A hold that is still open simply goes on.
    const bool report = !press.hold || !press.open;
    press.open = true;
    return report;
}

void PortalKeyPresses::activated(const QString &actionId, bool hold,
                                 qint64 nowMs)
{
    bool report = false;
    const auto it = m_presses.find(actionId);
    if (it == m_presses.end()) {
        Press press;
        press.hold = hold;
        press.downAtMs = nowMs;
        press.deadlineMs = firstRepeatDeadline(press);
        m_presses.insert(actionId, press);
        report = true;
    } else if (it->phase == Phase::Down) {
        it->phase = Phase::Undecided;
        it->undecidedAtMs = nowMs;
        it->deadlineMs = nowMs + kConfirmMs;
    } else {
        if (it->phase == Phase::Undecided) {
            it->phase = Phase::Repeating;
            m_repeats = Repeats::Yes;
            m_firstRepeatMs = std::clamp<qint64>(
                it->undecidedAtMs - it->downAtMs + 300, 400, 2500);
        }
        it->drained = false;
        it->deadlineMs = nowMs + kHeartbeatMs;
        report = it->hold && !it->open;
        it->open = true;
    }
    if (report)
        m_activated(actionId);
}

void PortalKeyPresses::deactivated(const QString &actionId, qint64 nowMs)
{
    bool pressedAgain = false;
    const auto it = m_presses.find(actionId);
    if (it != m_presses.end()) {
        if (it->phase == Phase::Undecided
            && nowMs - it->undecidedAtMs >= kShortestTapMs)
            pressedAgain = becomeNewPress(*it);
        else if (it->phase == Phase::Down
                 && nowMs - it->downAtMs > m_firstRepeatMs)
            m_repeats = Repeats::No;
        m_presses.erase(it);
    }
    if (pressedAgain)
        m_activated(actionId);
    m_deactivated(actionId);
}

void PortalKeyPresses::tick(qint64 nowMs)
{
    QStringList pressed;
    QStringList released;
    for (auto it = m_presses.begin(); it != m_presses.end();) {
        if (it->deadlineMs < 0 || it->deadlineMs > nowMs) {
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
        case Phase::Undecided:
            if (becomeNewPress(*it))
                pressed.append(it.key());
            break;
        case Phase::Repeating:
            if (it->drained) {
                released.append(it.key());
                it = m_presses.erase(it);
                continue;
            }
            it->drained = true;
            it->deadlineMs = nowMs + kDrainMs;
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

void PortalKeyPresses::clear()
{
    m_presses.clear();
}
