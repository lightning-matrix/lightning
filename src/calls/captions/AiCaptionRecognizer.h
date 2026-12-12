#pragma once

#include "ai/UtteranceSegmenter.h"
#include "calls/captions/CaptionRecognizer.h"

#include <QByteArray>
#include <QJsonObject>
#include <QPointer>
#include <QString>

#include <functional>

namespace lightning::ai {
class AiController;
struct JobResult;
}

class AiCaptionRecognizer : public CaptionRecognizer
{
    Q_OBJECT

public:
    static constexpr qint64 kMaxUtteranceMs = 8000;
    static constexpr qint64 kMaxBufferedBytes = 15 * 16000 * 2;

    explicit AiCaptionRecognizer(
        lightning::ai::AiController *ai,
        std::function<QString()> callRoomId = {}, QObject *parent = nullptr);
    ~AiCaptionRecognizer() override;

    QString availability() const override;
    QString availabilityText() const override;
    void start(const CaptionStreamId &id, const QString &language) override;
    void feed(const CaptionPcmChunk &chunk) override;
    void stop() override;

    void setJobParamsForTest(const QJsonObject &params)
    {
        m_extraParams = params;
    }
    qint64 bufferedBytesForTest() const;
    quint64 inFlightJobForTest() const { return m_inFlightJob; }

private:
    struct Utterance
    {
        QByteArray pcm;
        quint64 sequence = 0;
        qint64 startMs = -1;
        qint64 endMs = -1;
    };

    void onUtterance(const QByteArray &pcm);
    void submit(const Utterance &utterance);
    void onJobResult(const lightning::ai::JobResult &result);
    void fail(const QString &category);
    void setLagging(bool lagging);
    static QString plainText(const QString &text);

    QPointer<lightning::ai::AiController> m_ai;
    lightning::ai::UtteranceSegmenter m_segmenter;
    std::function<QString()> m_callRoomId;
    QJsonObject m_extraParams;
    CaptionStreamId m_stream;
    QString m_language = QStringLiteral("auto");
    bool m_active = false;
    quint64 m_nextSequence = 0;
    qint64 m_samplesFed = 0;
    qint64 m_segmenterOffsetMs = 0;
    quint64 m_inFlightJob = 0;
    Utterance m_inFlight;
    bool m_hasInFlight = false;
    Utterance m_waiting;
    bool m_hasWaiting = false;
    int m_restarts = 0;
    bool m_lagging = false;
    int m_onTimeStreak = 0;
};
