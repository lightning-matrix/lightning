#pragma once

#include <QHash>
#include <QString>

#include <functional>
#include <optional>

/// Turns the portal's Activated and Deactivated signals into physical presses.
///
/// KDE sends one of each per press. GNOME sends Activated again every 30 ms or
/// so once the key has been held for about 500 ms, and no Deactivated when a
/// modifier goes up first or the session locks: the repeats just stop. Neither
/// marks a repeat, so timing is all there is. Times are milliseconds of any
/// one steady clock.
class PortalKeyPresses
{
public:
    using Report = std::function<void(const QString &actionId)>;

    /// A second Activated is a repeat when another follows within this time.
    static constexpr qint64 kConfirmMs = 150;
    /// A release sooner than this after a second Activated ends the first
    /// press; later, it ends a new one. People do not tap faster.
    static constexpr qint64 kShortestTapMs = 60;
    /// Repeats that stop for this long mean the key is up.
    static constexpr qint64 kHeartbeatMs = 250;
    /// Added once to the heartbeat, so signals queued behind a busy event loop
    /// are read before their absence counts.
    static constexpr qint64 kDrainMs = 50;
    /// How long a held action may wait for the first repeat, until this
    /// desktop's own delay has been seen.
    static constexpr qint64 kFirstRepeatMs = 1000;

    /// `expectRepeats`: this desktop is known to repeat a held key.
    PortalKeyPresses(Report activated, Report deactivated, bool expectRepeats);

    /// `hold` marks an action that lasts as long as the key is down.
    void activated(const QString &actionId, bool hold, qint64 nowMs);
    void deactivated(const QString &actionId, qint64 nowMs);
    /// Call at nextDeadline().
    void tick(qint64 nowMs);
    std::optional<qint64> nextDeadline() const;
    /// Forgets every press without reporting anything.
    void clear();

private:
    enum class Phase { Down, Undecided, Repeating };
    enum class Repeats { Unknown, Yes, No };
    struct Press {
        Phase phase = Phase::Down;
        bool hold = false;
        /// activated() was reported and deactivated() was not.
        bool open = true;
        bool drained = false;
        qint64 downAtMs = 0;
        qint64 undecidedAtMs = 0;
        qint64 deadlineMs = -1;
    };

    qint64 firstRepeatDeadline(const Press &press) const;
    /// The undecided signal was a new press. True when it must be reported.
    bool becomeNewPress(Press &press) const;

    Report m_activated;
    Report m_deactivated;
    Repeats m_repeats;
    qint64 m_firstRepeatMs = kFirstRepeatMs;
    QHash<QString, Press> m_presses;
};
