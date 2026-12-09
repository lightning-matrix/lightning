#include "ai/runtime/AiFrame.h"

#include <QJsonDocument>
#include <QJsonParseError>

namespace lightning::ai::runtime {

namespace {

quint32 readU32(const char *bytes)
{
    return (quint32(quint8(bytes[0])) << 24) | (quint32(quint8(bytes[1])) << 16)
        | (quint32(quint8(bytes[2])) << 8) | quint32(quint8(bytes[3]));
}

void writeU32(QByteArray &out, quint32 value)
{
    out.append(char((value >> 24) & 0xff));
    out.append(char((value >> 16) & 0xff));
    out.append(char((value >> 8) & 0xff));
    out.append(char(value & 0xff));
}

} // namespace

QByteArray encodeFrame(const QJsonObject &header, const QByteArray &payload)
{
    const QByteArray json = QJsonDocument(header).toJson(QJsonDocument::Compact);
    if (json.size() > kMaxHeaderBytes || payload.size() > kMaxPayloadBytes)
        return {};

    QByteArray frame;
    frame.reserve(8 + json.size() + payload.size());
    writeU32(frame, quint32(json.size()));
    frame.append(json);
    writeU32(frame, quint32(payload.size()));
    frame.append(payload);
    return frame;
}

void FrameReader::feed(const QByteArray &bytes)
{
    if (m_failed)
        return;
    m_pending.append(bytes);
    process();
}

std::optional<Frame> FrameReader::next()
{
    if (m_ready.isEmpty())
        return std::nullopt;
    return m_ready.takeFirst();
}

bool FrameReader::atFrameBoundary() const
{
    return !m_failed && m_state == State::HeaderLength && m_pending.isEmpty()
        && m_headerBuffer.isEmpty() && m_payloadBuffer.isEmpty();
}

qsizetype FrameReader::bufferedBytes() const
{
    return m_pending.size() + m_headerBuffer.size() + m_payloadBuffer.size();
}

void FrameReader::fail()
{
    m_failed = true;
    m_pending.clear();
    m_headerBuffer.clear();
    m_payloadBuffer.clear();
}

void FrameReader::process()
{
    while (!m_failed) {
        switch (m_state) {
        case State::HeaderLength: {
            if (m_pending.size() < 4)
                return;
            m_headerLength = readU32(m_pending.constData());
            m_pending.remove(0, 4);
            if (m_headerLength > kMaxHeaderBytes) {
                fail();
                return;
            }
            m_headerBuffer.clear();
            m_headerBuffer.reserve(m_headerLength);
            m_state = State::Header;
            break;
        }
        case State::Header: {
            const qsizetype needed = qsizetype(m_headerLength) - m_headerBuffer.size();
            if (needed > 0) {
                if (m_pending.isEmpty())
                    return;
                const qsizetype take = qMin(needed, m_pending.size());
                m_headerBuffer.append(m_pending.constData(), take);
                m_pending.remove(0, take);
            }
            if (m_headerBuffer.size() < qsizetype(m_headerLength))
                return;
            QJsonParseError error;
            const QJsonDocument document =
                QJsonDocument::fromJson(m_headerBuffer, &error);
            if (error.error != QJsonParseError::NoError || !document.isObject()) {
                fail();
                return;
            }
            m_header = document.object();
            m_headerBuffer.clear();
            m_state = State::PayloadLength;
            break;
        }
        case State::PayloadLength: {
            if (m_pending.size() < 4)
                return;
            m_payloadLength = readU32(m_pending.constData());
            m_pending.remove(0, 4);
            if (m_payloadLength > kMaxPayloadBytes) {
                fail();
                return;
            }
            m_payloadBuffer.clear();
            m_payloadBuffer.reserve(m_payloadLength);
            m_state = State::Payload;
            break;
        }
        case State::Payload: {
            const qsizetype needed = qsizetype(m_payloadLength) - m_payloadBuffer.size();
            if (needed > 0) {
                if (m_pending.isEmpty())
                    return;
                const qsizetype take = qMin(needed, m_pending.size());
                m_payloadBuffer.append(m_pending.constData(), take);
                m_pending.remove(0, take);
            }
            if (m_payloadBuffer.size() < qsizetype(m_payloadLength))
                return;
            Frame frame;
            frame.header = m_header;
            frame.payload = m_payloadBuffer;
            m_payloadBuffer.clear();
            m_ready.append(frame);
            m_state = State::HeaderLength;
            break;
        }
        }
    }
}

} // namespace lightning::ai::runtime
