#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>

#include <optional>

namespace lightning::ai::runtime {

inline constexpr qsizetype kMaxHeaderBytes = 64 * 1024;
inline constexpr qsizetype kMaxPayloadBytes = 256 * 1024 * 1024;

struct Frame {
    QJsonObject header;
    QByteArray payload;
};

QByteArray encodeFrame(const QJsonObject &header, const QByteArray &payload = {});

class FrameReader
{
public:
    void feed(const QByteArray &bytes);
    std::optional<Frame> next();
    bool failed() const { return m_failed; }
    bool atFrameBoundary() const;
    bool hasReadyFrame() const { return !m_ready.isEmpty(); }
    qsizetype bufferedBytes() const;

private:
    enum class State { HeaderLength, Header, PayloadLength, Payload };

    void process();
    void fail();

    State m_state = State::HeaderLength;
    bool m_failed = false;
    QByteArray m_pending;
    QByteArray m_headerBuffer;
    QByteArray m_payloadBuffer;
    quint32 m_headerLength = 0;
    quint32 m_payloadLength = 0;
    QJsonObject m_header;
    QList<Frame> m_ready;
};

} // namespace lightning::ai::runtime
