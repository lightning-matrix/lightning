#pragma once

#include "calls/captions/CaptionRecognizer.h"

#include <QList>
#include <QTimer>

class FakeCaptionRecognizer : public CaptionRecognizer
{
    Q_OBJECT

public:
    using CaptionRecognizer::CaptionRecognizer;

    QString availability() const override { return m_availability; }
    QString availabilityText() const override { return m_availabilityText; }
    void start(const CaptionStreamId &id, const QString &language) override
    {
        ++startCount;
        startedIds.append(id);
        languages.append(language);
        if (m_hang)
            return;
        Q_EMIT loading(id);
    }
    void feed(const CaptionPcmChunk &chunk) override
    {
        ++feedCount;
        fedSamples += chunk.pcm16.size() / 2;
        lastChunk = chunk;
        if (m_failOnFeed) {
            m_failOnFeed = false;
            Q_EMIT failed(chunk.id, m_failCategory);
        }
    }
    void stop() override
    {
        ++stopCount;
        if (m_emitSegmentOnStop) {
            m_emitSegmentOnStop = false;
            Q_EMIT CaptionRecognizer::segment(m_segmentOnStop);
        }
    }

    void setAvailability(const QString &availability)
    {
        if (availability == m_availability)
            return;
        m_availability = availability;
        Q_EMIT availabilityChanged();
    }
    void setAvailabilityText(const QString &text)
    {
        m_availabilityText = text;
    }
    void setHang(bool hang) { m_hang = hang; }
    void failOnNextFeed(const QString &category)
    {
        m_failOnFeed = true;
        m_failCategory = category;
    }
    void scheduleRunning(int delayMs = 0)
    {
        const CaptionStreamId id = startedId();
        QTimer::singleShot(delayMs, this, [this, id] { Q_EMIT running(id); });
    }
    void emitLoading(const CaptionStreamId &id) { Q_EMIT loading(id); }
    void emitRunning(const CaptionStreamId &id) { Q_EMIT running(id); }
    void emitSegment(const CaptionSegment &value) { Q_EMIT segment(value); }
    void emitLagging(const CaptionStreamId &id, bool value)
    {
        Q_EMIT lagging(id, value);
    }
    void emitFailed(const CaptionStreamId &id, const QString &category)
    {
        Q_EMIT failed(id, category);
    }
    void setSegmentOnStop(const CaptionSegment &value)
    {
        m_segmentOnStop = value;
        m_emitSegmentOnStop = true;
    }
    void queueSegmentAndLagging(const CaptionSegment &value, bool isLagging)
    {
        const CaptionStreamId id = value.id;
        QTimer::singleShot(0, this, [this, value, id, isLagging] {
            Q_EMIT CaptionRecognizer::segment(value);
            Q_EMIT CaptionRecognizer::lagging(id, isLagging);
        });
    }

    CaptionStreamId startedId() const
    {
        return startedIds.isEmpty() ? CaptionStreamId{} : startedIds.last();
    }
    QString startedLanguage() const
    {
        return languages.isEmpty() ? QString() : languages.last();
    }

    int startCount = 0;
    int stopCount = 0;
    int feedCount = 0;
    qint64 fedSamples = 0;
    QList<CaptionStreamId> startedIds;
    QList<QString> languages;
    CaptionPcmChunk lastChunk;

private:
    QString m_availability = QStringLiteral("ready");
    QString m_availabilityText;
    CaptionSegment m_segmentOnStop;
    bool m_emitSegmentOnStop = false;
    bool m_hang = false;
    bool m_failOnFeed = false;
    QString m_failCategory = QStringLiteral("engine_failed");
};
