#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QStringList>

#include <optional>

namespace lightning::ai {

enum class Capability {
    Transcription,
    Ocr,
    Translation,
    Dictation,
    Summarization,
};

QString capabilityId(Capability capability);
std::optional<Capability> capabilityFromId(const QString &id);
bool isSafePathComponent(const QString &value);

// Assigned by the typed producer adapter that creates the job, never parsed
// from QML, a model reply or another presentation string.
enum class WorkOrigin {
    UserMessage,
    Dictation,
    CallCaptions,
    DeferrableWork,
    ModelDownload,
};

constexpr bool isValidWorkOrigin(WorkOrigin origin)
{
    switch (origin) {
    case WorkOrigin::UserMessage:
    case WorkOrigin::Dictation:
    case WorkOrigin::CallCaptions:
    case WorkOrigin::DeferrableWork:
    case WorkOrigin::ModelDownload:
        return true;
    }
    return false;
}

constexpr bool workOriginIsInteractive(WorkOrigin origin)
{
    switch (origin) {
    case WorkOrigin::UserMessage:
    case WorkOrigin::Dictation:
    case WorkOrigin::CallCaptions:
        return true;
    case WorkOrigin::DeferrableWork:
    case WorkOrigin::ModelDownload:
        return false;
    }
    return false;
}

constexpr bool workOriginUsesHeavySlot(WorkOrigin origin)
{
    switch (origin) {
    case WorkOrigin::UserMessage:
    case WorkOrigin::Dictation:
    case WorkOrigin::CallCaptions:
    case WorkOrigin::DeferrableWork:
        return true;
    case WorkOrigin::ModelDownload:
        return false;
    }
    return false;
}

constexpr bool workOriginIsInterruptibleReadOnly(WorkOrigin origin)
{
    return origin == WorkOrigin::UserMessage
        || origin == WorkOrigin::DeferrableWork;
}

constexpr bool workOriginCanPreempt(WorkOrigin requester, WorkOrigin holder)
{
    if (!workOriginIsInteractive(requester)
        || !workOriginIsInterruptibleReadOnly(holder)) {
        return false;
    }
    return requester == WorkOrigin::CallCaptions
        || holder == WorkOrigin::DeferrableWork;
}

enum class ErrorCode {
    None,
    FeatureDisabled,
    RuntimeMissing,
    ModelMissing,
    ModelIncompatible,
    UnsupportedFormat,
    UnsupportedLanguage,
    InputTooLarge,
    SourceUnavailable,
    SourceChanged,
    Busy,
    Cancelled,
    Timeout,
    RuntimeCrashed,
    EngineFailed,
    MicrophoneUnavailable,
    MicrophoneBusy,
    CallActive,
};

QString errorId(ErrorCode error);
std::optional<ErrorCode> errorFromId(const QString &id);
QString errorText(ErrorCode error, Capability capability);

// The account, pane and view a request was started from, captured once at
// request time and rechecked before a job starts and when it finishes.
struct SourceScope {
    QString accountId;
    quint64 accountGeneration = 0;
    QString paneId;
    QString roomId;
    QString threadRootId;
    quint64 composerGeneration = 0;

    bool isValid() const { return !roomId.isEmpty() && !paneId.isEmpty(); }
};

struct JobSource {
    QString accountId;
    quint64 sessionGeneration = 0;
    QString roomId;
    QString threadRootId;
    QStringList eventIds;
    QByteArray contentHash;
    QString revision;
    QString paneId;
};

struct JobRequest {
    Capability capability = Capability::Transcription;
    WorkOrigin origin = WorkOrigin::DeferrableWork;
    JobSource source;
    QJsonObject params;
    QByteArray payload;
    QJsonObject payloadInfo;
};

struct Segment {
    qint64 startMs = -1;
    qint64 endMs = -1;
    QString text;
    double confidence = -1;
};

struct JobResult {
    quint64 jobId = 0;
    Capability capability = Capability::Transcription;
    ErrorCode error = ErrorCode::None;
    QString text;
    QList<Segment> segments;
    QString language;
    double confidence = -1;
    QString engineId;
    QString engineVersion;
    QString modelId;
    QJsonObject extra;
    JobSource source;
};

} // namespace lightning::ai

Q_DECLARE_METATYPE(lightning::ai::JobResult)
