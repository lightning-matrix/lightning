#pragma once

#include <QByteArray>
#include <QtEndian>

#include <cstring>

namespace callsound {

// Only the format the cue player can mix: 16-bit PCM, one or two channels,
// 48 kHz, with complete fmt and data chunks.
inline bool wavIsPlayable(const QByteArray &head, qint64 fileSize)
{
    if (fileSize < 44 || head.size() < 12
        || std::memcmp(head.constData(), "RIFF", 4) != 0
        || std::memcmp(head.constData() + 8, "WAVE", 4) != 0) {
        return false;
    }
    auto u16 = [&head](qint64 at) {
        return qFromLittleEndian<quint16>(
            reinterpret_cast<const uchar *>(head.constData() + at));
    };
    auto u32 = [&head](qint64 at) {
        return qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(head.constData() + at));
    };
    bool haveFormat = false;
    bool haveData = false;
    int frameBytes = 0;
    qint64 at = 12;
    while (at + 8 <= head.size()) {
        const QByteArray id = head.mid(qsizetype(at), 4);
        const quint32 size = u32(at + 4);
        const qint64 body = at + 8;
        if (qint64(size) > fileSize - body)
            return false;
        if (id == "fmt ") {
            if (size < 16 || body + 16 > head.size())
                return false;
            const quint16 encoding = u16(body);
            const quint16 channels = u16(body + 2);
            const quint32 sampleRate = u32(body + 4);
            const quint16 blockAlign = u16(body + 12);
            const quint16 bits = u16(body + 14);
            if (encoding != 1 || bits != 16
                || (channels != 1 && channels != 2)
                || sampleRate != 48000
                || blockAlign != channels * 2) {
                return false;
            }
            frameBytes = int(channels) * 2;
            haveFormat = true;
        } else if (id == "data") {
            if (!haveFormat || size == 0 || frameBytes <= 0
                || size % quint32(frameBytes) != 0) {
                return false;
            }
            haveData = true;
            break;
        }
        at = body + qint64(size) + (size & 1u);
    }
    return haveFormat && haveData;
}

}
