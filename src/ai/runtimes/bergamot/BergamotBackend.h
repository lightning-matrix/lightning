#pragma once

#include "ai/runtime/RuntimeMain.h"
#include "ai/runtimes/bergamot/TranslationEngine.h"

#include <QList>
#include <QPair>
#include <QStringList>

#include <functional>
#include <memory>
#include <mutex>

namespace lightning::ai::bergamot {

class BergamotBackend final : public runtime::EngineBackend
{
public:
    using EngineFactory = std::function<std::unique_ptr<TranslationEngine>()>;

    explicit BergamotBackend(EngineFactory factory);
    ~BergamotBackend() override;

    QJsonObject hello() const override;
    QJsonObject probe(const QString &modelPath, Capability capability) override;
    bool load(const QString &modelPath, Capability capability, int threads,
              QString *error) override;
    void unload() override;
    JobResult run(Capability capability, const QJsonObject &params,
                  const QJsonObject &payloadInfo, const QByteArray &payload,
                  const runtime::RunContext &context) override;

private:
    struct PairInfo
    {
        QString modelId;
        QStringList languages;
        QList<QPair<QString, QString>> pairs;
        bool invalidRecord = false;
    };

    struct LoadedModel
    {
        QString path;
        std::shared_ptr<TranslationEngine> engine;
        PairInfo pair;
        QString version;
    };

    static bool validateModelDir(const QString &modelDir, QString *error);
    static PairInfo readPairInfo(const QString &modelDir);
    static bool validateChain(const QList<PairInfo> &stages,
                              const QString &requestedSource,
                              const QString &requestedTarget,
                              QList<QPair<QString, QString>> *selected,
                              QString *error);
    bool loadModel(const QString &modelPath,
                   std::shared_ptr<TranslationEngine> *engine, PairInfo *info,
                   QString *error);
    void retainOneIdle();

    EngineFactory m_factory;
    mutable std::mutex m_mutex;
    QList<LoadedModel> m_loaded;
    QStringList m_selection;
    QStringList m_runSelection;
};

} // namespace lightning::ai::bergamot
