#include "ai/runtime/RuntimeMain.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QProcessEnvironment>
#include <QStringList>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobResult;
using lightning::ai::Segment;
using lightning::ai::capabilityId;
using lightning::ai::runtime::EngineBackend;
using lightning::ai::runtime::RunContext;
using lightning::ai::runtime::runtimeMain;

class MockBackend final : public EngineBackend
{
public:
    QJsonObject hello() const override
    {
        QJsonArray capabilities;
        for (Capability capability :
             {Capability::Transcription, Capability::Ocr, Capability::Translation,
              Capability::Dictation, Capability::Summarization}) {
            capabilities.append(capabilityId(capability));
        }
        return {{QStringLiteral("protocol"), 1},
                {QStringLiteral("engine"), QStringLiteral("mock")},
                {QStringLiteral("engineVersion"), QStringLiteral("1.0.0")},
                {QStringLiteral("capabilities"), capabilities},
                {QStringLiteral("modelFormats"),
                 QJsonArray{QStringLiteral("mock")}},
                {QStringLiteral("maxThreads"), 4}};
    }

    QJsonObject probe(const QString &modelPath, Capability) override
    {
        QFile file(modelPath);
        if (!file.open(QIODevice::ReadOnly) || file.read(9) != QByteArrayLiteral("MOCKMODEL")) {
            return {{QStringLiteral("ok"), false},
                    {QStringLiteral("error"), QStringLiteral("model_incompatible")}};
        }
        return {{QStringLiteral("ok"), true},
                {QStringLiteral("format"), QStringLiteral("mock")},
                {QStringLiteral("languages"),
                 QJsonArray::fromStringList({QStringLiteral("en"), QStringLiteral("de")})},
                {QStringLiteral("languagePairs"),
                 QJsonArray{QJsonArray{QStringLiteral("de"), QStringLiteral("en")}}}};
    }

    bool load(const QString &modelPath, Capability, int, QString *) override
    {
        QMutexLocker lock(&m_mutex);
        m_loadedModels = {modelPath};
        return true;
    }

    void unload() override
    {
        QMutexLocker lock(&m_mutex);
        m_loadedModels.clear();
    }

    JobResult run(Capability capability, const QJsonObject &params,
                  const QJsonObject &payloadInfo, const QByteArray &payload,
                  const RunContext &context) override
    {
        const QString mode = params.value(QStringLiteral("mock")).toString();
        if (mode == QLatin1String("crash"))
            std::abort();
        if (mode == QLatin1String("hang")) {
            for (;;)
                std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (mode == QLatin1String("stderr")) {
            std::fprintf(stderr, "sk-live-MOCK-STDERR-secret\n");
            std::fflush(stderr);
        }
        if (mode == QLatin1String("slow")) {
            for (int step = 1; step <= 10; ++step) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (context.cancelled.load())
                    break;
                context.progress(double(step) / 10.0);
            }
            if (context.cancelled.load())
                return cancelledResult(capability);
        }

        JobResult result;
        result.capability = capability;
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");

        switch (capability) {
        case Capability::Transcription:
            result.text = QStringLiteral("mock transcript");
            result.segments = {Segment{0, 1000, QStringLiteral("mock"), 0.9},
                               Segment{1000, 2000, QStringLiteral("transcript"), 0.4}};
            result.language = QStringLiteral("en");
            result.confidence = 0.9;
            break;
        case Capability::Ocr: {
            const int width = payloadInfo.value(QStringLiteral("width")).toInt();
            const int height = payloadInfo.value(QStringLiteral("height")).toInt();
            result.text = QStringLiteral("%1x%2").arg(width).arg(height);
            result.confidence = 1.0;
            break;
        }
        case Capability::Translation: {
            const QString target = params.value(QStringLiteral("target")).toString();
            result.text = QStringLiteral("[%1] %2")
                              .arg(target, QString::fromUtf8(payload));
            result.language = target;
            result.confidence = 1.0;
            break;
        }
        case Capability::Dictation:
            result.text = QStringLiteral("utterance %1").arg(++m_utterances);
            result.language = QStringLiteral("en");
            result.confidence = 1.0;
            break;
        case Capability::Summarization: {
            const int lines = payload.isEmpty() ? 0 : int(payload.count('\n')) + 1;
            result.text = QString::number(lines);
            result.extra.insert(QStringLiteral("lines"), lines);
            result.confidence = 1.0;
            break;
        }
        }

        result.extra.insert(QStringLiteral("loaded"), loadedModels(params));
        if (mode == QLatin1String("env")) {
            QJsonArray names;
            const QStringList keys = QProcessEnvironment::systemEnvironment().keys();
            for (const QString &key : keys)
                names.append(key);
            result.extra.insert(QStringLiteral("env"), names);
        }
        result.modelId = firstLoadedModel();
        return result;
    }

private:
    static JobResult cancelledResult(Capability capability)
    {
        JobResult result;
        result.capability = capability;
        result.error = ErrorCode::Cancelled;
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");
        return result;
    }

    QJsonArray loadedModels(const QJsonObject &params) const
    {
        const QJsonArray requested = params.value(QStringLiteral("models")).toArray();
        if (!requested.isEmpty())
            return requested;
        QJsonArray loaded;
        QMutexLocker lock(&m_mutex);
        for (const QString &model : m_loadedModels)
            loaded.append(model);
        return loaded;
    }

    QString firstLoadedModel() const
    {
        QMutexLocker lock(&m_mutex);
        return m_loadedModels.isEmpty() ? QString() : m_loadedModels.first();
    }

    mutable QMutex m_mutex;
    QStringList m_loadedModels;
    int m_utterances = 0;
};

} // namespace

int main(int argc, char **argv)
{
    return runtimeMain(argc, argv, std::make_unique<MockBackend>());
}
