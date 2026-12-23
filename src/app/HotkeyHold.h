#pragma once

#include <QtGlobal>

/// How long a hot key is held where the system reports presses and their
/// repeats but no release: from the key's state while that can be read, and
/// from the repeats while it cannot (Windows hides it in front of an elevated
/// window).
class HotkeyHold
{
public:
    /// The longest wait for the first repeat, and between two repeats.
    struct Timing {
        qint64 firstRepeatMs = 750;
        qint64 silenceMs = 150;
    };

    /// A hot key message. True for a new press, false for a repeat.
    bool signal(qint64 nowMs, Timing timing)
    {
        m_lastMs = nowMs;
        m_silentPolls = 0;
        m_repeated = m_active;
        if (m_active)
            return false;
        m_active = true;
        m_timing = timing;
        return true;
    }

    /// True once, when the key turns out to be up.
    bool poll(qint64 nowMs, bool keyDown, bool readable)
    {
        if (!m_active)
            return false;
        if (keyDown) {
            m_silentPolls = 0;
            return false;
        }
        if (!readable) {
            const qint64 limit =
                m_repeated ? m_timing.silenceMs : m_timing.firstRepeatMs;
            if (nowMs - m_lastMs <= limit) {
                m_silentPolls = 0;
                return false;
            }
            // Repeats may be queued behind the poll after a busy moment.
            if (++m_silentPolls < 2)
                return false;
        }
        reset();
        return true;
    }

    bool active() const { return m_active; }
    void reset()
    {
        m_active = false;
        m_repeated = false;
        m_silentPolls = 0;
    }

private:
    Timing m_timing;
    qint64 m_lastMs = 0;
    int m_silentPolls = 0;
    bool m_active = false;
    bool m_repeated = false;
};
