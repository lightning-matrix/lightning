#pragma once

#include <QHash>
#include <QString>

#include <functional>
#include <optional>

/// Turns the portal's Activated and Deactivated signals into physical presses.
///
/// KDE sends one of each per press. GNOME sends Activated again every 30 ms or
/// so once the key has been held for about 500 ms. It drops Deactivated when the
/// modifiers down at the release are not the shortcut's own (one lifted first,
/// or Shift pressed during a plain key), and when the session locks: the
/// repeats just stop. They also stop for good when any other key is pressed,
/// because mutter repeats only the last one. Nothing marks a repeat, so timing
/// is all there is.
class PortalKeyPresses
{
public:
    using Report = std::function<void(const QString &actionId)>;

    enum class Kind {
        /// Runs once per press.
        Toggle,
        /// Lasts as long as the key is down.
        Hold,
        /// The same, on a key without modifiers. Its release is rarely lost,
        /// so silence mostly means that another key was pressed.
        PlainHold,
    };

    struct Moment {
        /// When the signal was read, on the clock tick() uses.
        qint64 localMs = 0;
        /// The signal's own time, or 0. Any base, but the same for all signals.
        quint64 stampMs = 0;
    };

    /// A second Activated is a repeat when another follows within this time.
    static constexpr qint64 kConfirmMs = 150;
    /// A second Activated later than this is no first repeat of any setting.
    static constexpr qint64 kLongestDelayMs = 2500;
    /// A release sooner than this after a second Activated ends the first
    /// press; later, it ends a new one.
    static constexpr qint64 kShortestTapMs = 40;
    /// Repeats that stop for this long mean the key is up.
    static constexpr qint64 kHeartbeatMs = 250;
    /// Added once to the heartbeat, so signals queued behind a busy event loop
    /// are read before their absence counts.
    static constexpr qint64 kDrainMs = 50;
    /// How long a PlainHold may stay silent where keys repeat: longer than a
    /// spoken sentence, far shorter than the caller's own limit.
    static constexpr qint64 kPlainSilenceMs = 12000;
    /// How long a held action may wait for the first repeat, until this
    /// desktop's own delay has been seen.
    static constexpr qint64 kFirstRepeatMs = 1000;

    /// `assumeRepeats`: this desktop is thought to repeat a held key.
    PortalKeyPresses(Report activated, Report deactivated, bool assumeRepeats);

    void activated(const QString &actionId, Kind kind, Moment at);
    void deactivated(const QString &actionId, Moment at);
    /// Call at nextDeadline().
    void tick(qint64 localMs);
    std::optional<qint64> nextDeadline() const;
    /// Whether the last Activated may still turn out to be a press.
    bool undecided(const QString &actionId) const;
    /// Ends every press and reports the ones that are open.
    void releaseAll();
    /// Forgets every press without reporting anything.
    void clear();

private:
    enum class Phase { Down, Undecided, Repeating };
    enum class Repeats { Unknown, Assumed, Observed, No };
    struct Press {
        Phase phase = Phase::Down;
        Kind kind = Kind::Toggle;
        /// activated() was reported and deactivated() was not.
        bool open = true;
        bool drained = false;
        /// Another action was pressed meanwhile, which stops the repeats.
        bool disturbed = false;
        Moment downAt;
        Moment lastAt;
        qint64 deadlineMs = -1;
    };

    static qint64 gap(const Moment &from, const Moment &to);
    /// (Re)starts the press at `at`. The caller reports it.
    void startPress(Press &press, Kind kind, const Moment &at) const;

    Report m_activated;
    Report m_deactivated;
    Repeats m_repeats;
    qint64 m_firstRepeatMs = kFirstRepeatMs;
    QHash<QString, Press> m_presses;
};
