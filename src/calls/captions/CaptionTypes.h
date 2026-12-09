#pragma once

#include <QByteArray>
#include <QMetaType>
#include <QString>

struct CaptionStreamId
{
    quint64 accountEpoch = 0;
    quint64 callGeneration = 0;
    quint64 requestSerial = 0;

    bool operator==(const CaptionStreamId &other) const
    {
        return accountEpoch == other.accountEpoch
            && callGeneration == other.callGeneration
            && requestSerial == other.requestSerial;
    }
    bool operator!=(const CaptionStreamId &other) const
    {
        return !(*this == other);
    }
};

struct CaptionPcmChunk
{
    CaptionStreamId id;
    QByteArray pcm16; // s16le mono 16 kHz
    qint64 startUs = 0;
    bool gapBefore = false;
};

struct CaptionSegment
{
    CaptionStreamId id;
    quint64 sequence = 0;
    qint64 startMs = -1;
    qint64 endMs = -1;
    QString text;
    bool final = false;
};

Q_DECLARE_METATYPE(CaptionStreamId)
Q_DECLARE_METATYPE(CaptionPcmChunk)
Q_DECLARE_METATYPE(CaptionSegment)
