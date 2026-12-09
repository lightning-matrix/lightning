#pragma once

#include "ai/AiTypes.h"

#include <QByteArray>
#include <QList>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>

namespace lightning::ai::whisper {

struct TranscriptionResult
{
    QString text;
    QList<Segment> segments;
    QString language;
    double confidence = -1;
};

// Native engine boundary. The backend owns policy (capability, limits,
// cancellation, framing); an engine only loads a model and decodes PCM.
class WhisperEngine
{
public:
    virtual ~WhisperEngine() = default;

    virtual bool load(const QString &modelPath, int threads, QString *errorId) = 0;
    virtual void unload() = 0;
    virtual bool multilingual() const = 0;
    virtual QString version() const = 0;
    virtual int languageCount() const = 0;
    virtual int languageId(const QString &code) const = 0;
    virtual QString languageCode(int id) const = 0;
    virtual TranscriptionResult transcribe(
        const QByteArray &pcm16, const QString &language,
        const std::atomic_bool &cancelled,
        const std::function<void(double)> &progress, QString *errorId) = 0;
};

using WhisperEngineFactory = std::function<std::unique_ptr<WhisperEngine>()>;

} // namespace lightning::ai::whisper
