#pragma once

#include <QByteArray>
#include <QObject>

#include <functional>

namespace lightning::ai {

class UtteranceSegmenter : public QObject
{
    Q_OBJECT

public:
    static constexpr int kSampleRate = 16000;
    static constexpr int kFrameMs = 20;
    static constexpr int kFrameSamples = kSampleRate * kFrameMs / 1000;
    static constexpr int kFrameBytes = kFrameSamples * 2;
    static constexpr int kStartMs = 100;
    static constexpr int kEndSilenceMs = 600;
    static constexpr qint64 kDefaultMaxUtteranceMs = 30000;

    using Clock = std::function<qint64()>;

    explicit UtteranceSegmenter(
        qint64 maxUtteranceMs = kDefaultMaxUtteranceMs,
        QObject *parent = nullptr);

    void push(const QByteArray &pcm16le16kMono);
    void flush();
    void reset();

    bool inUtterance() const { return m_inUtterance; }
    qint64 bufferedBytesForTest() const;
    qint64 lastUtteranceStartMsForTest() const { return m_lastStartMs; }
    qint64 lastUtteranceEndMsForTest() const { return m_lastEndMs; }
    void setClockForTest(Clock clock) { m_clock = std::move(clock); }

Q_SIGNALS:
    void utteranceReady(const QByteArray &pcm16le16kMono);

private:
    void processFrame(const qint16 *samples);
    void beginCandidate(const qint16 *samples, qint64 now, double level,
                        bool voiced, bool speech);
    void finishUtterance();
    void updateFloor(double levelDb);

    int m_maxFrames = 0;
    int m_startFrames = 0;
    int m_endSilenceFrames = 0;
    QByteArray m_pending;
    QByteArray m_utterance;
    QByteArray m_trailingSilence;
    int m_onsetFrames = 0;
    int m_activeFrames = 0;
    int m_silenceFrames = 0;
    bool m_inUtterance = false;
    double m_floorDb = -45.0;
    qint64 m_frameIndex = 0;
    qint64 m_onsetStartMs = 0;
    qint64 m_lastVoicedMs = 0;
    qint64 m_lastStartMs = -1;
    qint64 m_lastEndMs = -1;
    quint64 m_generation = 0;
    Clock m_clock;
};

} // namespace lightning::ai
