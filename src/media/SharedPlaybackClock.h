#pragma once

#include <QtGlobal>

#include <optional>

// Best-effort shared-playback timing over monotonic milliseconds. Neither the
// sender's wall clock nor event timestamps are trusted for freshness.
class SharedPlaybackClock
{
public:
    static constexpr qint64 kSeekThresholdMs = 750;
    static constexpr qint64 kCorrectionIntervalMs = 2'000;
    static constexpr qint64 kMaxBoundedAgeMs = 2'000;
    static constexpr qint64 kUncertaintyCeilingMs = 20'000;
    static constexpr qint64 kMaxPositionMs = 4 * 60 * 60 * 1000;
    static constexpr int kMaxConsecutiveFailures = 3;

    void reset();

    void setDurationMs(qint64 durationMs);
    qint64 durationMs() const { return m_durationMs; }
    void setSeekable(bool seekable);
    bool seekable() const { return m_seekable; }

    // A live sample from the matching winning controller. ageMs is the known
    // SDK delivery age, if any; unknown or out-of-range ages add no correction.
    bool observe(qint64 positionMs, bool playing,
                 std::optional<qint64> ageMs, qint64 nowMs);

    void setLocalPosition(qint64 positionMs, bool playing, qint64 nowMs);
    void setLocalPlaying(bool playing, qint64 nowMs);

    bool hasSample() const { return m_hasSample; }
    bool playing() const { return m_playing; }
    qint64 clampPositionMs(qint64 positionMs) const;
    qint64 interpolatedPositionMs(qint64 nowMs) const;
    qint64 localPositionMs(qint64 nowMs) const;
    qint64 driftMs(qint64 nowMs) const;
    bool shouldCorrect(qint64 nowMs) const;
    std::optional<qint64> correctionTarget(qint64 nowMs) const;
    void noteCorrection(qint64 targetMs, qint64 nowMs);
    void noteCorrectionResult(bool ok);
    bool followingStopped() const;
    int consecutiveFailures() const { return m_failures; }
    qint64 uncertaintyMs(qint64 nowMs) const;

private:
    qint64 limitMs() const;
    static qint64 nonNegative(qint64 value);
    static qint64 boundedAge(std::optional<qint64> ageMs);

    qint64 m_durationMs = 0;
    bool m_seekable = true;
    bool m_hasSample = false;
    bool m_playing = false;
    qint64 m_samplePositionMs = 0;
    qint64 m_sampleAt = 0;
    qint64 m_ageCorrectionMs = 0;
    qint64 m_ageUncertaintyMs = kMaxBoundedAgeMs;
    bool m_localValid = false;
    qint64 m_localPositionMs = 0;
    qint64 m_localAt = 0;
    bool m_localPlaying = false;
    std::optional<qint64> m_lastCorrectionAt;
    std::optional<qint64> m_pendingCorrection;
    int m_failures = 0;
};
