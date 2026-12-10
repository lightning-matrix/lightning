#include "ai/runtimes/whisper/WhisperBackend.h"

#include "ai/runtime/AiFrame.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <utility>

namespace lightning::ai::whisper {

namespace {

constexpr int kSampleRate = 16000;
constexpr int kBytesPerSample = 2;
constexpr qint64 kMaxAudioMs = 20 * 60 * 1000;
constexpr qint64 kMaxInputBytes =
    kMaxAudioMs / 1000 * kSampleRate * kBytesPerSample;
constexpr int kMaxSegments = 4096;
constexpr int kMaxTextChars = 60000;
constexpr qsizetype kMaxHeaderMargin = 512;

JobResult failure(Capability capability, ErrorCode error)
{
    JobResult result;
    result.capability = capability;
    result.error = error;
    result.engineId = QStringLiteral("whisper");
    return result;
}

QJsonObject resultHeader(const JobResult &result)
{
    QJsonObject header;
    header.insert(QStringLiteral("job"), 1);
    header.insert(QStringLiteral("ok"), result.error == ErrorCode::None);
    header.insert(QStringLiteral("text"), result.text);
    header.insert(QStringLiteral("language"), result.language);
    header.insert(QStringLiteral("confidence"), result.confidence);
    header.insert(QStringLiteral("extra"), result.extra);
    if (result.error != ErrorCode::None)
        header.insert(QStringLiteral("error"), lightning::ai::errorId(result.error));
    if (!result.engineId.isEmpty())
        header.insert(QStringLiteral("engine"), result.engineId);
    if (!result.engineVersion.isEmpty())
        header.insert(QStringLiteral("engineVersion"), result.engineVersion);
    if (!result.modelId.isEmpty())
        header.insert(QStringLiteral("model"), result.modelId);
    QJsonArray segments;
    for (const Segment &segment : result.segments) {
        QJsonObject entry;
        entry.insert(QStringLiteral("startMs"), segment.startMs);
        entry.insert(QStringLiteral("endMs"), segment.endMs);
        entry.insert(QStringLiteral("text"), segment.text);
        entry.insert(QStringLiteral("confidence"), segment.confidence);
        segments.append(entry);
    }
    header.insert(QStringLiteral("segments"), segments);
    return header;
}

bool resultFits(const JobResult &result)
{
    return QJsonDocument(resultHeader(result)).toJson(QJsonDocument::Compact).size()
        <= runtime::kMaxHeaderBytes - kMaxHeaderMargin;
}

bool replyFits(const QJsonObject &reply)
{
    return QJsonDocument(reply).toJson(QJsonDocument::Compact).size()
        <= runtime::kMaxHeaderBytes - kMaxHeaderMargin;
}

QStringList supportedLanguages(const WhisperEngine &engine)
{
    QStringList codes;
    if (engine.multilingual()) {
        const int count = engine.languageCount();
        for (int id = 0; id < count; ++id) {
            const QString code = engine.languageCode(id);
            if (!code.isEmpty())
                codes.append(code);
        }
    } else {
        codes.append(QStringLiteral("en"));
    }
    return codes;
}

} // namespace

WhisperBackend::WhisperBackend(WhisperEngineFactory factory)
    : m_factory(std::move(factory))
{
}

bool WhisperBackend::speechCapability(Capability capability)
{
    return capability == Capability::Transcription
        || capability == Capability::Dictation;
}

QJsonObject WhisperBackend::hello() const
{
    QString version;
    if (m_factory) {
        std::unique_ptr<WhisperEngine> engine = m_factory();
        if (engine)
            version = engine->version();
    }
    return {{QStringLiteral("protocol"), 1},
            {QStringLiteral("engine"), QStringLiteral("whisper")},
            {QStringLiteral("engineVersion"), version},
            {QStringLiteral("capabilities"),
             QJsonArray{QStringLiteral("transcription"),
                        QStringLiteral("dictation")}},
            {QStringLiteral("modelFormats"),
             QJsonArray{QStringLiteral("ggml-whisper")}},
            {QStringLiteral("maxThreads"), 8}};
}

QJsonObject WhisperBackend::probe(const QString &modelPath,
                                  Capability capability)
{
    if (!speechCapability(capability)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), lightning::ai::errorId(ErrorCode::UnsupportedFormat)}};
    }
    if (modelPath.isEmpty() || !m_factory) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), lightning::ai::errorId(ErrorCode::ModelIncompatible)}};
    }

    std::unique_ptr<WhisperEngine> engine = m_factory();
    if (!engine) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), lightning::ai::errorId(ErrorCode::EngineFailed)}};
    }
    QString error;
    if (!engine->load(modelPath, 0, &error)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"),
                 error.isEmpty() ? lightning::ai::errorId(ErrorCode::ModelIncompatible) : error}};
    }

    const QStringList languages = supportedLanguages(*engine);
    engine->unload();

    if (languages.isEmpty()) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), lightning::ai::errorId(ErrorCode::ModelIncompatible)}};
    }

    const QJsonObject reply{
        {QStringLiteral("ok"), true},
        {QStringLiteral("format"), QStringLiteral("ggml-whisper")},
        {QStringLiteral("languages"), QJsonArray::fromStringList(languages)}};
    if (!replyFits(reply)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), lightning::ai::errorId(ErrorCode::ModelIncompatible)}};
    }
    return reply;
}

bool WhisperBackend::load(const QString &modelPath, Capability capability,
                          int threads, QString *errorId)
{
    auto fail = [errorId](const QString &reason) {
        if (errorId)
            *errorId = reason;
        return false;
    };
    if (!speechCapability(capability))
        return fail(lightning::ai::errorId(ErrorCode::UnsupportedFormat));
    if (modelPath.isEmpty())
        return fail(lightning::ai::errorId(ErrorCode::ModelMissing));
    if (!m_factory)
        return fail(lightning::ai::errorId(ErrorCode::EngineFailed));

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_engine && m_modelId == modelPath)
            return true;
    }

    std::unique_ptr<WhisperEngine> candidate = m_factory();
    if (!candidate)
        return fail(lightning::ai::errorId(ErrorCode::EngineFailed));
    QString error;
    if (!candidate->load(modelPath, threads, &error))
        return fail(error.isEmpty() ? lightning::ai::errorId(ErrorCode::ModelIncompatible) : error);

    std::shared_ptr<WhisperEngine> engine(std::move(candidate));
    std::lock_guard<std::mutex> lock(m_mutex);
    m_engine = std::move(engine);
    m_modelId = modelPath;
    m_threads = threads;
    return true;
}

void WhisperBackend::unload()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_engine.reset();
    m_modelId.clear();
    m_threads = 0;
}

JobResult WhisperBackend::run(Capability capability, const QJsonObject &params,
                              const QJsonObject &payloadInfo,
                              const QByteArray &payload,
                              const runtime::RunContext &context)
{
    std::shared_ptr<WhisperEngine> engine;
    QString modelId;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        engine = m_engine;
        modelId = m_modelId;
    }
    if (!engine)
        return failure(capability, ErrorCode::ModelMissing);
    if (!speechCapability(capability))
        return failure(capability, ErrorCode::UnsupportedFormat);
    if (context.cancelled.load()) {
        JobResult result = failure(capability, ErrorCode::Cancelled);
        result.engineVersion = engine->version();
        return result;
    }

    const QString kind = payloadInfo.value(QStringLiteral("kind")).toString();
    if (!kind.isEmpty() && kind != QLatin1String("pcm16"))
        return failure(capability, ErrorCode::UnsupportedFormat);
    const int sampleRate = payloadInfo.value(QStringLiteral("sampleRate")).toInt(0);
    if (sampleRate > 0 && sampleRate != kSampleRate)
        return failure(capability, ErrorCode::UnsupportedFormat);
    if (payload.isEmpty() || payload.size() % kBytesPerSample != 0)
        return failure(capability, ErrorCode::UnsupportedFormat);
    if (qint64(payload.size()) > kMaxInputBytes)
        return failure(capability, ErrorCode::InputTooLarge);

    QString language = params.value(QStringLiteral("language")).toString().toLower();
    if (language.isEmpty())
        language = QStringLiteral("auto");
    if (language != QLatin1String("auto")) {
        const int id = engine->languageId(language);
        if (id < 0)
            return failure(capability, ErrorCode::UnsupportedLanguage);
        language = engine->languageCode(id);
        if (language.isEmpty()
            || !supportedLanguages(*engine).contains(language))
            return failure(capability, ErrorCode::UnsupportedLanguage);
    }

    QString error;
    const TranscriptionResult decoded = engine->transcribe(
        payload, language, context.cancelled, context.progress, &error);
    if (!error.isEmpty()) {
        const ErrorCode code =
            context.cancelled.load()
            ? ErrorCode::Cancelled
            : errorFromId(error).value_or(ErrorCode::EngineFailed);
        JobResult result = failure(capability, code);
        result.engineVersion = engine->version();
        return result;
    }
    if (context.cancelled.load()) {
        JobResult result = failure(capability, ErrorCode::Cancelled);
        result.engineVersion = engine->version();
        return result;
    }

    JobResult result;
    result.capability = capability;
    result.engineId = QStringLiteral("whisper");
    result.engineVersion = engine->version();
    result.text = decoded.text;
    result.language = decoded.language;
    result.confidence = decoded.confidence;
    result.segments = decoded.segments.mid(0, kMaxSegments);
    if (result.text.size() > kMaxTextChars)
        result.text.truncate(kMaxTextChars);
    result.modelId = QFileInfo(modelId).fileName();

    if (!resultFits(result)) {
        JobResult bounded = failure(capability, ErrorCode::InputTooLarge);
        bounded.engineVersion = result.engineVersion;
        return bounded;
    }
    return result;
}

} // namespace lightning::ai::whisper
