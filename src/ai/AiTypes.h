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
    QString paneId;
};

struct JobRequest {
    Capability capability = Capability::Transcription;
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
