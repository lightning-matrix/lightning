#pragma once

#include "calls/captions/CaptionTypes.h"

#include <QObject>
#include <QString>

class CaptionRecognizer : public QObject
{
    Q_OBJECT

public:
    explicit CaptionRecognizer(QObject *parent = nullptr)
        : QObject(parent)
    {
    }
    ~CaptionRecognizer() override = default;

    virtual QString availability() const = 0;
    virtual QString availabilityText() const = 0;
    virtual void start(const CaptionStreamId &id, const QString &language) = 0;
    virtual void feed(const CaptionPcmChunk &chunk) = 0;
    virtual void stop() = 0;

Q_SIGNALS:
    void availabilityChanged();
    void loading(const CaptionStreamId &id);
    void running(const CaptionStreamId &id);
    void segment(const CaptionSegment &segment);
    void lagging(const CaptionStreamId &id, bool lagging);
    void failed(const CaptionStreamId &id, const QString &category);
};
