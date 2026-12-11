#pragma once

#include "ai/runtimes/llama/LlamaPure.h"

#include <QByteArray>
#include <QString>

#include <atomic>
#include <cstdint>
#include <memory>

namespace lightning::ai::llama {

class LlamaDriver
{
public:
    virtual ~LlamaDriver() = default;

    virtual QString version() const = 0;
    virtual bool loaded() const = 0;

    virtual bool probeModel(const QString &path, QString *errorId) = 0;
    virtual bool loadModel(const QString &path, int threads, QString *errorId) = 0;
    virtual void unloadModel() = 0;

    virtual int tokenizePrompt(const QByteArray &prompt, bool *tooLarge,
                               QString *errorId) = 0;
    virtual bool beginGeneration(const GenParams &params,
                                 const std::atomic_bool &cancelled,
                                 QString *errorId) = 0;
    virtual bool nextToken(const std::atomic_bool &cancelled, qint32 *token,
                           QString *errorId) = 0;
    virtual bool isEndOfGeneration(qint32 token) const = 0;
    virtual QString tokenText(qint32 token) const = 0;
};

std::unique_ptr<LlamaDriver> createLlamaDriver();

} // namespace lightning::ai::llama
