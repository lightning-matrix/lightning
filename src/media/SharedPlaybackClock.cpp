#include "media/SharedPlaybackClock.h"

#include <algorithm>
#include <cstdlib>

qint64 SharedPlaybackClock::nonNegative(qint64 value)
{
    return value > 0 ? value : 0;
}

qint64 SharedPlaybackClock::limitMs() const
{
    return m_durationMs > 0 ? std::min(m_durationMs, kMaxPositionMs)
                            : kMaxPositionMs;
}

qint64 SharedPlaybackClock::clampPositionMs(qint64 positionMs) const
{
    return std::clamp<qint64>(positionMs, 0, limitMs());
}

qint64 SharedPlaybackClock::boundedAge(std::optional<qint64> ageMs)
{
    if (!ageMs || *ageMs < 0 || *ageMs > kMaxBoundedAgeMs)
        return 0;
    return *ageMs;
}

void SharedPlaybackClock::reset()
{
    m_hasSample = false;
    m_playing = false;
    m_samplePositionMs = 0;
    m_sampleAt = 0;
    m_ageCorrectionMs = 0;
    m_ageUncertaintyMs = kMaxBoundedAgeMs;
    m_localValid = false;
    m_localPositionMs = 0;
    m_localAt = 0;
    m_localPlaying = false;
    m_lastCorrectionAt.reset();
    m_pendingCorrection.reset();
    m_failures = 0;
}

void SharedPlaybackClock::setDurationMs(qint64 durationMs)
{
    m_durationMs = std::clamp<qint64>(durationMs, 0, kMaxPositionMs);
}

void SharedPlaybackClock::setSeekable(bool seekable)
{
    m_seekable = seekable;
}

bool SharedPlaybackClock::observe(qint64 positionMs, bool playing,
                                  std::optional<qint64> ageMs, qint64 nowMs)
{
    if (followingStopped())
        return false;
    m_hasSample = true;
    m_playing = playing;
    m_samplePositionMs = clampPositionMs(positionMs);
    m_sampleAt = nowMs;
    m_ageCorrectionMs = playing ? boundedAge(ageMs) : 0;
    m_ageUncertaintyMs = (ageMs && *ageMs >= 0 && *ageMs <= kMaxBoundedAgeMs)
        ? *ageMs
        : kMaxBoundedAgeMs;
    if (!m_localValid) {
        m_localValid = true;
        m_localPositionMs = clampPositionMs(m_samplePositionMs + m_ageCorrectionMs);
        m_localAt = nowMs;
        m_localPlaying = playing;
    }
    return true;
}

void SharedPlaybackClock::setLocalPosition(qint64 positionMs, bool playing,
                                           qint64 nowMs)
{
    m_localValid = true;
    m_localPositionMs = clampPositionMs(positionMs);
    m_localAt = nowMs;
    m_localPlaying = playing;
}

void SharedPlaybackClock::setLocalPlaying(bool playing, qint64 nowMs)
{
    if (m_localValid)
        m_localPositionMs = localPositionMs(nowMs);
    else if (m_hasSample)
        m_localPositionMs = interpolatedPositionMs(nowMs);
    m_localValid = true;
    m_localAt = nowMs;
    m_localPlaying = playing;
}

qint64 SharedPlaybackClock::interpolatedPositionMs(qint64 nowMs) const
{
    if (!m_hasSample)
        return m_localValid ? localPositionMs(nowMs) : 0;
    qint64 value = m_samplePositionMs;
    if (m_playing) {
        value += m_ageCorrectionMs;
        value += nonNegative(nowMs - m_sampleAt);
    }
    return clampPositionMs(value);
}

qint64 SharedPlaybackClock::localPositionMs(qint64 nowMs) const
{
    if (!m_localValid)
        return interpolatedPositionMs(nowMs);
    qint64 value = m_localPositionMs;
    if (m_localPlaying)
        value += nonNegative(nowMs - m_localAt);
    return clampPositionMs(value);
}

qint64 SharedPlaybackClock::driftMs(qint64 nowMs) const
{
    if (!m_hasSample)
        return 0;
    return interpolatedPositionMs(nowMs) - localPositionMs(nowMs);
}

bool SharedPlaybackClock::followingStopped() const
{
    return !m_seekable || m_failures >= kMaxConsecutiveFailures;
}

bool SharedPlaybackClock::shouldCorrect(qint64 nowMs) const
{
    if (!m_hasSample || !m_playing || !m_localValid || !m_localPlaying
        || followingStopped()) {
        return false;
    }
    if (std::abs(driftMs(nowMs)) <= kSeekThresholdMs)
        return false;
    if (m_lastCorrectionAt
        && nowMs - *m_lastCorrectionAt < kCorrectionIntervalMs) {
        return false;
    }
    return true;
}

std::optional<qint64> SharedPlaybackClock::correctionTarget(qint64 nowMs) const
{
    if (!shouldCorrect(nowMs))
        return std::nullopt;
    return interpolatedPositionMs(nowMs);
}

void SharedPlaybackClock::noteCorrection(qint64 targetMs, qint64 nowMs)
{
    m_lastCorrectionAt = nowMs;
    m_pendingCorrection = clampPositionMs(targetMs);
}

void SharedPlaybackClock::noteCorrectionResult(bool ok)
{
    if (!m_pendingCorrection)
        return;
    if (ok) {
        setLocalPosition(*m_pendingCorrection, m_localPlaying, *m_lastCorrectionAt);
        m_failures = 0;
    } else if (m_failures < kMaxConsecutiveFailures) {
        ++m_failures;
    }
    m_pendingCorrection.reset();
}

qint64 SharedPlaybackClock::uncertaintyMs(qint64 nowMs) const
{
    if (!m_hasSample || followingStopped())
        return kUncertaintyCeilingMs;
    const qint64 elapsed = m_playing ? nonNegative(nowMs - m_sampleAt) : 0;
    return std::min(kUncertaintyCeilingMs, m_ageUncertaintyMs + elapsed);
}
