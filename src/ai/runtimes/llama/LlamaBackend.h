#pragma once

#include "ai/runtime/RuntimeMain.h"
#include "ai/runtimes/llama/LlamaDriver.h"

#include <QJsonObject>
#include <QString>

#include <memory>

namespace lightning::ai::llama {

class LlamaBackend final : public runtime::EngineBackend
{
public:
    explicit LlamaBackend(std::unique_ptr<LlamaDriver> driver);

    QJsonObject hello() const override;
    QJsonObject probe(const QString &modelPath, Capability capability) override;
    bool load(const QString &modelPath, Capability capability, int threads,
              QString *errorId) override;
    void unload() override;
    JobResult run(Capability capability, const QJsonObject &params,
                  const QJsonObject &payloadInfo, const QByteArray &payload,
                  const runtime::RunContext &context) override;

private:
    std::unique_ptr<LlamaDriver> m_driver;
    bool m_loaded = false;
};

} // namespace lightning::ai::llama
