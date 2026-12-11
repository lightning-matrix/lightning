#include "ai/runtimes/llama/LlamaBackend.h"

#include "ai/AiTypes.h"
#include "ai/runtimes/llama/LlamaPure.h"

#include <QJsonArray>
#include <QThread>

#include <algorithm>

namespace lightning::ai::llama {

namespace {
constexpr int kMaxPromptBytes = 256 * 1024;
}

LlamaBackend::LlamaBackend(std::unique_ptr<LlamaDriver> driver)
    : m_driver(std::move(driver))
{
}

QJsonObject LlamaBackend::hello() const
{
    QJsonArray capabilities{QStringLiteral("summarization")};
    QJsonArray formats{QStringLiteral("gguf")};
    const int maxThreads = std::clamp(QThread::idealThreadCount(), 1, 64);
    return {
        {QStringLiteral("protocol"), 1},
        {QStringLiteral("engine"), QStringLiteral("llama")},
        {QStringLiteral("engineVersion"),
         m_driver ? m_driver->version() : QString()},
        {QStringLiteral("capabilities"), capabilities},
        {QStringLiteral("modelFormats"), formats},
        {QStringLiteral("maxThreads"), maxThreads},
    };
}

QJsonObject LlamaBackend::probe(const QString &modelPath, Capability capability)
{
    if (capability != Capability::Summarization) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorId(ErrorCode::UnsupportedFormat)}};
    }
    QString error;
    if (!m_driver || !m_driver->probeModel(modelPath, &error)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"),
                 error.isEmpty() ? errorId(ErrorCode::ModelIncompatible) : error}};
    }
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("format"), QStringLiteral("gguf")},
            {QStringLiteral("languages"), QJsonArray()}};
}

bool LlamaBackend::load(const QString &modelPath, Capability capability, int threads,
                        QString *errorId)
{
    if (capability != Capability::Summarization) {
        if (errorId)
            *errorId = lightning::ai::errorId(ErrorCode::UnsupportedFormat);
        return false;
    }
    if (!m_driver) {
        if (errorId)
            *errorId = lightning::ai::errorId(ErrorCode::EngineFailed);
        return false;
    }
    m_loaded = m_driver->loadModel(modelPath, threads, errorId);
    return m_loaded;
}

void LlamaBackend::unload()
{
    if (m_driver)
        m_driver->unloadModel();
    m_loaded = false;
}

JobResult LlamaBackend::run(Capability capability, const QJsonObject &params,
                            const QJsonObject &payloadInfo, const QByteArray &payload,
                            const runtime::RunContext &context)
{
    JobResult result;
    result.capability = capability;
    if (m_driver) {
        result.engineId = QStringLiteral("llama");
        result.engineVersion = m_driver->version();
    }

    if (capability != Capability::Summarization) {
        result.error = ErrorCode::UnsupportedFormat;
        return result;
    }
    if (!m_loaded || !m_driver || !m_driver->loaded()) {
        result.error = ErrorCode::ModelMissing;
        return result;
    }
    if (payloadInfo.value(QStringLiteral("kind")).toString()
        != QLatin1String("text")) {
        result.error = ErrorCode::UnsupportedFormat;
        return result;
    }
    if (payload.size() > kMaxPromptBytes) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }

    const GenParams gen = parseParams(params);
    bool tooLarge = false;
    QString error;
    const int promptTokens = m_driver->tokenizePrompt(payload, &tooLarge, &error);
    if (tooLarge) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }
    if (promptTokens <= 0) {
        result.error = error.isEmpty()
            ? ErrorCode::InputTooLarge
            : errorFromId(error).value_or(ErrorCode::EngineFailed);
        return result;
    }
    if (promptTokens + gen.maxTokens > gen.contextTokens) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }

    if (!m_driver->beginGeneration(gen, context.cancelled, &error)) {
        result.error = errorFromId(error).value_or(ErrorCode::EngineFailed);
        return result;
    }

    QString output;
    for (int generated = 0; generated < gen.maxTokens; ++generated) {
        if (context.cancelled.load()) {
            result.error = ErrorCode::Cancelled;
            return result;
        }
        qint32 token = 0;
        if (!m_driver->nextToken(context.cancelled, &token, &error)) {
            result.error = errorFromId(error).value_or(ErrorCode::EngineFailed);
            return result;
        }
        if (m_driver->isEndOfGeneration(token))
            break;
        output += m_driver->tokenText(token);
        if (context.progress)
            context.progress(double(generated + 1) / gen.maxTokens);
    }
    if (context.cancelled.load()) {
        result.error = ErrorCode::Cancelled;
        return result;
    }
    result.text = stripThinking(output);
    return result;
}

} // namespace lightning::ai::llama
