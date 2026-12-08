#pragma once

#include "ai/runtime/RuntimeMain.h"
#include "ai/runtimes/whisper/WhisperEngine.h"

#include <QString>

#include <memory>
#include <mutex>

namespace lightning::ai::whisper {

class WhisperBackend final : public runtime::EngineBackend
{
public:
    explicit WhisperBackend(WhisperEngineFactory factory = {});

    QJsonObject hello() const override;
    QJsonObject probe(const QString &modelPath, Capability capability) override;
    bool load(const QString &modelPath, Capability capability, int threads,
              QString *errorId) override;
    void unload() override;
    JobResult run(Capability capability, const QJsonObject &params,
                  const QJsonObject &payloadInfo, const QByteArray &payload,
                  const runtime::RunContext &context) override;

private:
    static bool speechCapability(Capability capability);

    WhisperEngineFactory m_factory;
    mutable std::mutex m_mutex;
    std::shared_ptr<WhisperEngine> m_engine;
    QString m_modelId;
    int m_threads = 0;
};

} // namespace lightning::ai::whisper
