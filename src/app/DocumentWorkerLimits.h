#pragma once

#include <QByteArray>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QString>

#include <cstdint>

namespace lightning::documentworker {

// cmake/LightningDocumentWorker.cmake parses this from the helper source, so
// the app and the helper it ships with cannot silently disagree. Zero means
// the build configured no helper at all.
#ifndef LIGHTNING_DOCUMENT_WORKER_PROTOCOL_VERSION
#define LIGHTNING_DOCUMENT_WORKER_PROTOCOL_VERSION 0
#endif

inline constexpr std::uint32_t kProtocolVersion =
    LIGHTNING_DOCUMENT_WORKER_PROTOCOL_VERSION;

inline constexpr quint32 kMaxHeaderBytes = 16 * 1024;
inline constexpr quint32 kMaxPayloadBytes = 64 * 1024;

enum class GuardState {
    Ready,
    Unsupported,
    Failed,
};

enum class UnavailableReason {
    None,
    HelperMissing,
    HelperNotExecutable,
    ProtocolMismatch,
    HelperHandshakeFailed,
    HelperHandshakeTimeout,
    PlatformGuardUnsupported,
    PlatformGuardFailed,
};

struct GuardResult {
    GuardState state = GuardState::Unsupported;
    UnavailableReason reason = UnavailableReason::PlatformGuardUnsupported;

    static GuardResult ready()
    {
        return {GuardState::Ready, UnavailableReason::None};
    }
    static GuardResult unsupported(
        UnavailableReason reason = UnavailableReason::PlatformGuardUnsupported)
    {
        return {GuardState::Unsupported, reason};
    }
    static GuardResult failed(
        UnavailableReason reason = UnavailableReason::PlatformGuardFailed)
    {
        return {GuardState::Failed, reason};
    }
};

// Implemented once per platform (PJ-DOC-21/22/23). Ready is valid only after
// the process memory/CPU limits are in force on the spawned helper; anything
// else keeps untrusted document bytes out of that process.
class PlatformGuard
{
public:
    virtual ~PlatformGuard() = default;
    virtual GuardResult prepare() = 0;
};

// Established only by the start exchange: a file beside the app proves nothing
// about the protocol it speaks.
struct HandshakeResult {
    GuardState state = GuardState::Unsupported;
    UnavailableReason reason = UnavailableReason::HelperHandshakeFailed;
    std::uint32_t protocolVersion = 0;

    static HandshakeResult ready(std::uint32_t protocolVersion)
    {
        return {GuardState::Ready, UnavailableReason::None, protocolVersion};
    }
    static HandshakeResult unsupported(UnavailableReason reason)
    {
        return {GuardState::Unsupported, reason, 0};
    }
    static HandshakeResult failed(UnavailableReason reason)
    {
        return {GuardState::Failed, reason, 0};
    }
};

struct StartReply {
    enum class Status {
        Received,
        TimedOut,
        Failed,
    };

    Status status = Status::Failed;
    quint64 generation = 0;
    QByteArray header;
    QByteArray payload;
};

// Runs on the process the platform guard has already spawned and constrained.
// The exchange is one bounded `start` frame; document bytes never travel here.
class HelperHandshake
{
public:
    virtual ~HelperHandshake() = default;
    virtual StartReply exchangeStart() = 0;
};

struct HelperArtifact {
    QString path;
    bool exists = false;
    bool executable = false;
};

struct Admission {
    GuardState state = GuardState::Unsupported;
    UnavailableReason reason = UnavailableReason::PlatformGuardUnsupported;

    // True only once both the platform guard and the payload-free start
    // exchange succeeded; only then may document bytes reach the helper.
    bool maySendStartFrame() const { return state == GuardState::Ready; }
    bool maySendDocumentPayload() const { return state == GuardState::Ready; }
};

inline QString helperExecutableName()
{
#if defined(Q_OS_WIN)
    return QStringLiteral("lightning-doc-worker.exe");
#else
    return QStringLiteral("lightning-doc-worker");
#endif
}

// Where the package installs the helper (cmake/LightningDocumentWorker.cmake).
inline QString helperDirectory(const QString &applicationDirPath)
{
#ifdef LIGHTNING_APP_ID_FILES
    return QDir::cleanPath(applicationDirPath
                           + QStringLiteral("/../libexec/lightning-matrix"));
#else
    return applicationDirPath;
#endif
}

// Deterministic: the helper is resolved in the directory it is given
// only. There is no PATH lookup and no runtime download.
inline HelperArtifact discoverHelperArtifact(const QString &applicationDirPath,
                                             const QString &executableName =
                                                 helperExecutableName())
{
    HelperArtifact artifact;
    if (applicationDirPath.isEmpty() || executableName.isEmpty())
        return artifact;
    artifact.path = QDir(applicationDirPath).filePath(executableName);
    const QFileInfo info(artifact.path);
    artifact.exists = info.isFile();
    artifact.executable = artifact.exists && info.isExecutable();
    return artifact;
}

inline void appendBigEndian(QByteArray &out, quint32 value)
{
    out.append(char((value >> 24) & 0xff));
    out.append(char((value >> 16) & 0xff));
    out.append(char((value >> 8) & 0xff));
    out.append(char(value & 0xff));
}

inline QByteArray encodeHelperFrame(const QByteArray &header,
                                    const QByteArray &payload = QByteArray())
{
    QByteArray frame;
    appendBigEndian(frame, quint32(header.size()));
    frame.append(header);
    appendBigEndian(frame, quint32(payload.size()));
    frame.append(payload);
    return frame;
}

inline QByteArray encodeStartRequest(std::uint32_t protocolVersion = kProtocolVersion,
                                     quint64 generation = 0)
{
    const QByteArray header =
        "{\"v\":" + QByteArray::number(protocolVersion)
        + ",\"id\":0,\"generation\":"
        + QByteArray::number(static_cast<qulonglong>(generation))
        + ",\"op\":\"start\"}";
    return encodeHelperFrame(header);
}

// The reply must be bounded, carry no payload and identify its own protocol.
// Absent, malformed or mismatched replies leave the helper unavailable.
inline HandshakeResult validateStartReply(const QByteArray &headerBytes,
                                          const QByteArray &payloadBytes,
                                          std::uint32_t expectedProtocol = kProtocolVersion,
                                          quint64 expectedGeneration = 0)
{
    if (quint32(headerBytes.size()) > kMaxHeaderBytes
        || quint32(payloadBytes.size()) > kMaxPayloadBytes)
        return HandshakeResult::failed(UnavailableReason::HelperHandshakeFailed);
    if (!payloadBytes.isEmpty())
        return HandshakeResult::failed(UnavailableReason::HelperHandshakeFailed);

    QJsonParseError parseError {};
    const QJsonDocument document = QJsonDocument::fromJson(headerBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return HandshakeResult::failed(UnavailableReason::HelperHandshakeFailed);

    const QJsonObject reply = document.object();
    const QJsonValue version = reply.value(QStringLiteral("v"));
    const QJsonValue id = reply.value(QStringLiteral("id"));
    const QJsonValue generation = reply.value(QStringLiteral("generation"));
    if (!version.isDouble() || !id.isDouble() || !generation.isDouble())
        return HandshakeResult::failed(UnavailableReason::HelperHandshakeFailed);
    if (version.toInteger(-1) != qint64(expectedProtocol))
        return HandshakeResult::unsupported(UnavailableReason::ProtocolMismatch);
    if (id.toInteger(-1) != 0
        || generation.toInteger(-1) != qint64(expectedGeneration))
        return HandshakeResult::failed(UnavailableReason::HelperHandshakeFailed);
    if (reply.value(QStringLiteral("kind")).toString() != QStringLiteral("state")
        || reply.value(QStringLiteral("state")).toString() != QStringLiteral("started"))
        return HandshakeResult::failed(UnavailableReason::HelperHandshakeFailed);
    return HandshakeResult::ready(expectedProtocol);
}

// Ready requires an existing, executable artifact, a Ready platform guard and
// a start reply that proves the helper speaks the app's protocol.
inline Admission admitDocumentWorker(const HelperArtifact &artifact,
                                     PlatformGuard *guard,
                                     HelperHandshake *handshake)
{
    Admission admission;
    if (!artifact.exists) {
        admission.reason = UnavailableReason::HelperMissing;
        return admission;
    }
    if (!artifact.executable) {
        admission.reason = UnavailableReason::HelperNotExecutable;
        return admission;
    }
    if (kProtocolVersion == 0) {
        admission.reason = UnavailableReason::ProtocolMismatch;
        return admission;
    }
    if (!guard)
        return admission;

    const GuardResult prepared = guard->prepare();
    if (prepared.state != GuardState::Ready) {
        admission.state = prepared.state;
        admission.reason =
            prepared.reason != UnavailableReason::None
            ? prepared.reason
            : (prepared.state == GuardState::Failed
                   ? UnavailableReason::PlatformGuardFailed
                   : UnavailableReason::PlatformGuardUnsupported);
        return admission;
    }

    if (!handshake) {
        admission.reason = UnavailableReason::HelperHandshakeFailed;
        return admission;
    }

    const StartReply exchange = handshake->exchangeStart();
    if (exchange.status != StartReply::Status::Received) {
        admission.state = GuardState::Failed;
        admission.reason = exchange.status == StartReply::Status::TimedOut
            ? UnavailableReason::HelperHandshakeTimeout
            : UnavailableReason::HelperHandshakeFailed;
        return admission;
    }

    const HandshakeResult validated =
        validateStartReply(exchange.header, exchange.payload, kProtocolVersion,
                           exchange.generation);
    admission.state = validated.state;
    admission.reason = validated.reason;
    return admission;
}

} // namespace lightning::documentworker
