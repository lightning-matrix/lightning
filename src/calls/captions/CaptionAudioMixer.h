#pragma once

#include "calls/captions/CaptionTypes.h"

#include <QHash>
#include <QList>
#include <QMap>
#include <QMutex>
#include <QString>
#include <QVector>

#include <bitset>

class CaptionAudioMixer
{
public:
    static constexpr int kSampleRate = 16000;
    static constexpr int kFrameSamples = kSampleRate * 20 / 1000;
    static constexpr qint64 kMaxPendingUs = 15 * 1000 * 1000;

    // Streaming threads call push(); the GUI thread owns take(), clear() and
    // removeTrack(). Every method locks; none of them waits for the GUI thread.
    void push(const QString &trackKey, quint64 trackGeneration,
              const qint16 *samples, int count, qint64 arrivalUs);
    // The tap passes the stream it captured at attach time; audio from a
    // superseded stream is rejected.
    void push(const CaptionStreamId &stream, const QString &trackKey,
              quint64 trackGeneration, const qint16 *samples, int count,
              qint64 arrivalUs);
    void beginStream(const CaptionStreamId &id);
    void endStream();
    void removeTrack(const QString &trackKey, quint64 trackGeneration = 0);
    // The tap's exact admission: a detach for an older generation or a
    // superseded stream must leave a replacement's audio and taint intact.
    void removeTrack(const CaptionStreamId &stream, const QString &trackKey,
                     quint64 trackGeneration);
    QList<CaptionPcmChunk> take(const CaptionStreamId &id, qint64 maxUs);
    void clear();

    quint64 pendingUs() const;
    quint64 pendingSamples() const;
    quint64 consumedSamples() const;
    quint64 droppedUs() const;
    quint64 framesAllocated() const;
    quint64 retainedFrames() const;
    bool gap() const;
    bool takeTainted();
    bool tainted() const;
    int trackCount() const;

private:
    struct Frame
    {
        QVector<qint16> samples = QVector<qint16>(kFrameSamples, 0);
        std::bitset<kFrameSamples> coverage;
    };
    struct Track
    {
        quint64 generation = 0;
        QMap<qint64, Frame> frames;
    };

    void pushLocked(const QString &trackKey, quint64 trackGeneration,
                    const qint16 *samples, int count, qint64 arrivalUs);
    qint64 pendingSamplesLocked() const;
    void clearLocked();

    mutable QMutex m_mutex;
    QHash<QString, Track> m_tracks;
    // Kept across clear(): track generations must increase per key for the
    // mixer's lifetime, so a removed track's callback cannot re-enter.
    QHash<QString, quint64> m_removedGenerations;
    CaptionStreamId m_streamId;
    bool m_streamAdmitted = false;
    quint64 m_droppedSamples = 0;
    quint64 m_consumedSamples = 0;
    quint64 m_framesAllocated = 0;
    qint64 m_drainedThrough = -1;
    bool m_gap = false;
    bool m_tainted = false;
};
