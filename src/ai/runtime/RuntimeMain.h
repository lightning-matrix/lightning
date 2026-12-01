#pragma once

#include "ai/AiTypes.h"

#include <QJsonObject>

#include <atomic>
#include <functional>
#include <memory>

namespace lightning::ai::runtime {

struct RunContext {
    const std::atomic_bool &cancelled;
    std::function<void(double)> progress;
    std::function<void(const QString &)> partial;
};

class EngineBackend
{
public:
    virtual ~EngineBackend() = default;

    virtual QJsonObject hello() const = 0;
    virtual QJsonObject probe(const QString &modelPath, Capability capability) = 0;
    virtual bool load(const QString &modelPath, Capability capability, int threads,
                      QString *errorId) = 0;
    virtual void unload() = 0;
    virtual JobResult run(Capability capability, const QJsonObject &params,
                          const QJsonObject &payloadInfo, const QByteArray &payload,
                          const RunContext &context) = 0;
};

int runtimeMain(int argc, char **argv, std::unique_ptr<EngineBackend> backend);

} // namespace lightning::ai::runtime
