#include "ai/AiTypes.h"

#include "ai/AiLog.h"

#include <QCoreApplication>

Q_LOGGING_CATEGORY(lightningAi, "lightning.ai")

namespace lightning::ai {

namespace {

QString translated(const char *text)
{
    return QCoreApplication::translate("Ai", text);
}

QString engineName(Capability capability)
{
    switch (capability) {
    case Capability::Transcription:
    case Capability::Dictation:
        return translated("speech");
    case Capability::Ocr:
        return translated("image text");
    case Capability::Translation:
        return translated("translation");
    case Capability::Summarization:
        return translated("summarization");
    }
    return translated("local AI");
}

} // namespace

QString capabilityId(Capability capability)
{
    switch (capability) {
    case Capability::Transcription:
        return QStringLiteral("transcription");
    case Capability::Ocr:
        return QStringLiteral("ocr");
    case Capability::Translation:
        return QStringLiteral("translation");
    case Capability::Dictation:
        return QStringLiteral("dictation");
    case Capability::Summarization:
        return QStringLiteral("summarization");
    }
    return {};
}

bool isSafePathComponent(const QString &value)
{
    if (value.isEmpty() || value == QLatin1String(".")
        || value == QLatin1String(".."))
        return false;
    return !value.contains(QLatin1Char('/')) && !value.contains(QLatin1Char('\\'))
        && !value.contains(QChar(0));
}

std::optional<Capability> capabilityFromId(const QString &id)
{
    if (id == QLatin1String("transcription"))
        return Capability::Transcription;
    if (id == QLatin1String("ocr"))
        return Capability::Ocr;
    if (id == QLatin1String("translation"))
        return Capability::Translation;
    if (id == QLatin1String("dictation"))
        return Capability::Dictation;
    if (id == QLatin1String("summarization"))
        return Capability::Summarization;
    return std::nullopt;
}

QString errorId(ErrorCode error)
{
    switch (error) {
    case ErrorCode::None:
        return QStringLiteral("none");
    case ErrorCode::FeatureDisabled:
        return QStringLiteral("feature_disabled");
    case ErrorCode::RuntimeMissing:
        return QStringLiteral("runtime_missing");
    case ErrorCode::ModelMissing:
        return QStringLiteral("model_missing");
    case ErrorCode::ModelIncompatible:
        return QStringLiteral("model_incompatible");
    case ErrorCode::UnsupportedFormat:
        return QStringLiteral("unsupported_format");
    case ErrorCode::UnsupportedLanguage:
        return QStringLiteral("unsupported_language");
    case ErrorCode::InputTooLarge:
        return QStringLiteral("input_too_large");
    case ErrorCode::SourceUnavailable:
        return QStringLiteral("source_unavailable");
    case ErrorCode::SourceChanged:
        return QStringLiteral("source_changed");
    case ErrorCode::Busy:
        return QStringLiteral("busy");
    case ErrorCode::Cancelled:
        return QStringLiteral("cancelled");
    case ErrorCode::Timeout:
        return QStringLiteral("timeout");
    case ErrorCode::RuntimeCrashed:
        return QStringLiteral("runtime_crashed");
    case ErrorCode::EngineFailed:
        return QStringLiteral("engine_failed");
    case ErrorCode::MicrophoneUnavailable:
        return QStringLiteral("microphone_unavailable");
    case ErrorCode::MicrophoneBusy:
        return QStringLiteral("microphone_busy");
    case ErrorCode::CallActive:
        return QStringLiteral("call_active");
    }
    return QStringLiteral("engine_failed");
}

std::optional<ErrorCode> errorFromId(const QString &id)
{
    if (id.isEmpty() || id == QLatin1String("none"))
        return ErrorCode::None;
    if (id == QLatin1String("feature_disabled"))
        return ErrorCode::FeatureDisabled;
    if (id == QLatin1String("runtime_missing"))
        return ErrorCode::RuntimeMissing;
    if (id == QLatin1String("model_missing"))
        return ErrorCode::ModelMissing;
    if (id == QLatin1String("model_incompatible"))
        return ErrorCode::ModelIncompatible;
    if (id == QLatin1String("unsupported_format"))
        return ErrorCode::UnsupportedFormat;
    if (id == QLatin1String("unsupported_language"))
        return ErrorCode::UnsupportedLanguage;
    if (id == QLatin1String("input_too_large"))
        return ErrorCode::InputTooLarge;
    if (id == QLatin1String("source_unavailable"))
        return ErrorCode::SourceUnavailable;
    if (id == QLatin1String("source_changed"))
        return ErrorCode::SourceChanged;
    if (id == QLatin1String("busy"))
        return ErrorCode::Busy;
    if (id == QLatin1String("cancelled"))
        return ErrorCode::Cancelled;
    if (id == QLatin1String("timeout"))
        return ErrorCode::Timeout;
    if (id == QLatin1String("runtime_crashed"))
        return ErrorCode::RuntimeCrashed;
    if (id == QLatin1String("engine_failed"))
        return ErrorCode::EngineFailed;
    if (id == QLatin1String("microphone_unavailable"))
        return ErrorCode::MicrophoneUnavailable;
    if (id == QLatin1String("microphone_busy"))
        return ErrorCode::MicrophoneBusy;
    if (id == QLatin1String("call_active"))
        return ErrorCode::CallActive;
    return std::nullopt;
}

QString errorText(ErrorCode error, Capability capability)
{
    switch (error) {
    case ErrorCode::None:
        return {};
    case ErrorCode::FeatureDisabled:
        return translated("Local AI is off. Turn it on in Settings › Labs › Local AI.");
    case ErrorCode::RuntimeMissing:
        return translated("This build of Lightning does not include the %1 engine.")
            .arg(engineName(capability));
    case ErrorCode::ModelMissing:
        return translated("Download or import a model in Settings › Labs › Local AI.");
    case ErrorCode::ModelIncompatible:
        return translated("This model does not work with the installed engine. "
                          "Choose another model in Settings › Labs › Local AI.");
    case ErrorCode::UnsupportedFormat:
        return translated("This file format is not supported.");
    case ErrorCode::UnsupportedLanguage:
        return translated("The selected model does not support this language.");
    case ErrorCode::InputTooLarge:
        return translated("This is too large to process locally.");
    case ErrorCode::SourceUnavailable:
        return translated("The message or media is no longer available.");
    case ErrorCode::SourceChanged:
        return translated("The message changed. Run again.");
    case ErrorCode::Busy:
        return translated("Local AI is busy. Try again in a moment.");
    case ErrorCode::Cancelled:
        return translated("Cancelled.");
    case ErrorCode::Timeout:
        return translated("The %1 engine took too long and was stopped.")
            .arg(engineName(capability));
    case ErrorCode::RuntimeCrashed:
        return translated("The %1 engine stopped unexpectedly.")
            .arg(engineName(capability));
    case ErrorCode::EngineFailed:
        return translated("The %1 engine could not process this.")
            .arg(engineName(capability));
    case ErrorCode::MicrophoneUnavailable:
        return translated("No microphone is available.");
    case ErrorCode::MicrophoneBusy:
        return translated("Another app or a call is using the microphone.");
    case ErrorCode::CallActive:
        return translated("Local AI is not available during a call.");
    }
    return translated("The %1 engine could not process this.")
        .arg(engineName(capability));
}

} // namespace lightning::ai
