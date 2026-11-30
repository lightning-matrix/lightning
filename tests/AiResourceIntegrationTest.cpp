#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiJobManager.h"
#include "ai/AiModelManager.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"
#include "app/ResourcePolicy.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>
#include <optional>
#include <utility>

using lightning::AiAdmissionState;
using lightning::AiWorkRequest;
using lightning::ResourcePolicy;
using lightning::ai::AiController;
using lightning::ai::AiJobManager;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;
using lightning::ai::WorkOrigin;

namespace {

constexpr qint64 kMiB = 1024 * 1024;

class ResourceRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    void hello() override
    {
        emit helloFinished(true, QJsonObject{{QStringLiteral("protocol"), 1}});
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &, Capability, int) override { return 0; }
    quint64 loadModels(const QStringList &, Capability, int) override
    {
        const quint64 id = ++m_nextLoad;
        emit loadFinished(id, true, QString());
        return id;
    }
    void run(quint64 jobId, const JobRequest &request) override
    {
        runs.append(qMakePair(jobId, request));
    }
    void cancel(quint64 jobId) override
    {
        cancels.append(jobId);
        if (finishOnCancel)
            finish(jobId, ErrorCode::Cancelled);
    }
    void shutdown() override { ++shutdowns; }

    void finish(quint64 jobId, ErrorCode error = ErrorCode::None)
    {
        JobResult result;
        result.jobId = jobId;
        result.error = error;
        emit jobFinished(result);
    }

    void resetState()
    {
        runs.clear();
        cancels.clear();
        shutdowns = 0;
        finishOnCancel = false;
    }

    QList<QPair<quint64, JobRequest>> runs;
    QList<quint64> cancels;
    int shutdowns = 0;
    bool finishOnCancel = false;

private:
    quint64 m_nextLoad = 0;
};

class ResourceFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        ++calls;
        return &runtime;
    }

    ResourceRuntime runtime;
    int calls = 0;
};

std::optional<std::pair<lightning::ai::EngineInfo, QString>>
resolved(Capability capability)
{
    lightning::ai::EngineInfo info;
    info.id = QStringLiteral("mock");
    info.path = QStringLiteral("/runtimes/lightning-ai-mock");
    info.version = QStringLiteral("1.0.0");
    info.installed = true;
    info.capabilities = { capability };
    return std::make_pair(info, QStringLiteral("/models/mock"));
}

JobRequest request(Capability capability, WorkOrigin origin, const QString &room,
                   const QString &event, int payloadMiB,
                   const QString &account = QStringLiteral("@a:example.org"))
{
    JobRequest request;
    request.capability = capability;
    request.origin = origin;
    request.source.accountId = account;
    request.source.sessionGeneration = 1;
    request.source.roomId = room;
    request.source.eventIds = { event };
    request.payload = QByteArray(payloadMiB * kMiB, '\0');
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
    return request;
}

class StubPreparer final : public lightning::ai::SourcePreparer
{
public:
    explicit StubPreparer(Capability capability) : m_capability(capability) {}

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        JobRequest request;
        request.capability = m_capability;
        request.source.accountId = QStringLiteral("@a:example.org");
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        done(request, ErrorCode::None);
    }

private:
    Capability m_capability;
};

} // namespace

class AiResourceIntegrationTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_runtimeDir;
    std::unique_ptr<ResourcePolicy> m_policy;
    ResourceFactory m_factory;
    std::unique_ptr<AiController> m_controller;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    QString modelPath(const QString &name = QStringLiteral("mock-model.bin")) const
    {
        return storeRoot() + QStringLiteral("/mock/mock-model/") + name;
    }

    void writeModel()
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/mock-model");
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/mock-model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();
        QJsonObject record{
            { QStringLiteral("id"), QStringLiteral("mock-model") },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), QStringLiteral("Mock model") },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("transcription") } },
            { QStringLiteral("languages"), QJsonArray{ QStringLiteral("en") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{
                  { QStringLiteral("name"), QStringLiteral("mock-model.bin") },
                  { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void makeController()
    {
        QVERIFY(QDir().mkpath(m_runtimeDir.path()));
        QFile runtime(m_runtimeDir.path() + QStringLiteral("/lightning-ai-mock"));
        QVERIFY(runtime.open(QIODevice::WriteOnly));
        runtime.write("#!/bin/sh\n");
        runtime.close();
        m_controller = std::make_unique<AiController>(nullptr, &m_factory,
                                                      m_policy.get());
        m_controller->engineRegistry()->setSearchDirectoriesForTest(
            { m_runtimeDir.path() });
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_runtimeDir.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        qRegisterMetaType<JobResult>("lightning::ai::JobResult");
    }

    void init()
    {
        m_policy = std::make_unique<ResourcePolicy>();
        m_policy->setCoalesceDelayMs(0);
        m_policy->setAiEnabled(true);
        m_policy->setWindowActive(true);
        m_policy->setWindowHidden(false);
        m_policy->setCallActive(false);
        m_policy->setInteracting(false);
        m_policy->setLowResourceMode(false);
    }

    void cleanup()
    {
        m_controller.reset();
        m_policy.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
        m_factory.calls = 0;
        m_factory.runtime.resetState();
    }

    void captionsPreemptAnInterruptibleJobOnlyAfterItExits()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        quint64 now = 0;
        manager.setClockForTest([&now] { return now; });
        QSignalSpy started(&manager, &AiJobManager::jobStarted);

        const quint64 summary = manager.submit(request(
            Capability::Transcription, WorkOrigin::DeferrableWork,
            QStringLiteral("!r:example.org"), QStringLiteral("$s"), 100));
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_factory.runtime.runs.first().first, summary);
        QVERIFY(manager.isRunning(summary));

        const quint64 caption = manager.submit(request(
            Capability::Transcription, WorkOrigin::CallCaptions,
            QStringLiteral("!r:example.org"), QStringLiteral("$c"), 40));

        QCOMPARE(m_factory.runtime.cancels, QList<quint64>{ summary });
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(!manager.isRunning(caption));
        QCOMPARE(started.count(), 1);

        m_factory.runtime.finish(summary, ErrorCode::Cancelled);
        QCOMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.at(1).first, caption);
        QVERIFY(manager.isRunning(caption));
        QCOMPARE(started.count(), 2);
        QVERIFY(!m_policy->aiHeavySlotBusy()
                || m_policy->aiHeavyJobId() == caption);
    }

    void ignoredCancellationExpiresIntoExplicitBusyWithoutASecondEngine()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        quint64 now = 0;
        manager.setClockForTest([&now] { return now; });
        QSignalSpy finished(&manager, &AiJobManager::jobFinished);

        const quint64 summary = manager.submit(request(
            Capability::Transcription, WorkOrigin::DeferrableWork,
            QStringLiteral("!r:example.org"), QStringLiteral("$s"), 1));
        const quint64 caption = manager.submit(request(
            Capability::Transcription, WorkOrigin::CallCaptions,
            QStringLiteral("!r:example.org"), QStringLiteral("$c"), 1));
        QCOMPARE(m_factory.runtime.cancels, QList<quint64>{ summary });
        QCOMPARE(m_factory.runtime.runs.size(), 1);

        now = quint64(ResourcePolicy::kAiStopGraceMs);
        manager.recheckAdmissions();

        QCOMPARE(m_factory.runtime.shutdowns, 1);
        QCOMPARE(finished.count(), 1);
        const JobResult refused = finished.takeFirst().at(0).value<JobResult>();
        QCOMPARE(refused.jobId, caption);
        QVERIFY(refused.error == ErrorCode::Busy);
        QVERIFY(refused.extra.value(QStringLiteral("requiresRetry")).toBool());
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(!manager.isRunning(caption));
        QCOMPARE(m_policy->aiHeavyJobId(), summary);

        m_factory.runtime.finish(summary, ErrorCode::Cancelled);
        QVERIFY(!m_policy->aiHeavySlotBusy());
    }

    void modelTransferWaitsForHoldsAndRestartsWithExplicitRetry()
    {
        makeController();
        m_controller->modelManager()->setFreeSpaceFunctionForTest(
            [](const QString &) { return qint64(16) * 1024 * 1024 * 1024; });
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->modelManager()->setOfflineBytesForTest(
            QStringLiteral("mock-model"), QByteArrayLiteral("MOCKMODEL"));
        m_controller->modelManager()->setOfflinePausedForTest(true);

        m_policy->setInteracting(true);
        m_controller->downloadModel(QStringLiteral("mock-model"));
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QStringLiteral("held"));
        QVERIFY(!m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        // Let the coalesced policy signal for the hold arrive before it lifts.
        QTest::qWait(80);

        m_policy->setInteracting(false);
        QTRY_VERIFY(m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QStringLiteral("downloading"));

        m_controller->modelManager()->writePartialForTest(
            QStringLiteral("mock-model"), QByteArrayLiteral("part"));
        QVERIFY(QFile::exists(modelPath(QStringLiteral("mock-model.bin.part"))));

        m_policy->setCallActive(true);
        QTRY_COMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                     QStringLiteral("paused"));
        QVERIFY(!m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        QVERIFY(!QFile::exists(modelPath(QStringLiteral("mock-model.bin.part"))));

        m_policy->setCallActive(false);
        QTest::qWait(80);
        QVERIFY(!m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QStringLiteral("paused"));

        m_controller->downloadModel(QStringLiteral("mock-model"));
        QTRY_VERIFY(m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QStringLiteral("downloading"));
    }

    void staleAccountJobCannotPublishOrDoubleRelease()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@old:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));

        JobRequest old = request(Capability::Transcription,
                                 WorkOrigin::DeferrableWork,
                                 QStringLiteral("!r:example.org"),
                                 QStringLiteral("$old"), 0,
                                 QStringLiteral("@old:example.org"));
        old.payload = QByteArrayLiteral("old");
        old.params.insert(QStringLiteral("modelIds"),
                          QJsonArray{ QStringLiteral("mock-model") });
        const quint64 oldJob = m_controller->submit(old);
        QVERIFY(oldJob != 0);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);

        m_controller->setAccount(QStringLiteral("@new:example.org"));
        QVERIFY(m_policy->aiHeavySlotBusy());

        JobRequest caption = request(Capability::Transcription,
                                     WorkOrigin::CallCaptions,
                                     QStringLiteral("!r:example.org"),
                                     QStringLiteral("$new"), 0,
                                     QStringLiteral("@new:example.org"));
        caption.payload = QByteArrayLiteral("new");
        caption.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
        const quint64 captionJob = m_controller->submit(caption);
        QVERIFY(captionJob != oldJob);
        QCOMPARE(m_factory.runtime.runs.size(), 1);

        m_factory.runtime.finish(oldJob, ErrorCode::None);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.at(1).first, captionJob);
        QCOMPARE(m_factory.runtime.runs.at(1).second.source.accountId,
                 QStringLiteral("@new:example.org"));

        const auto oldResult = m_controller->submitResult(oldJob);
        QVERIFY(!oldResult || oldResult->source.accountId
                                  != QStringLiteral("@new:example.org"));
        QVERIFY(!m_policy->releaseAiWork(oldJob, QStringLiteral("@old:example.org"),
                                        2, 0));
        QCOMPARE(m_factory.runtime.runs.size(), 2);
    }

    void masterOffKeepsRuntimeAndProbeCountsZero()
    {
        writeModel();
        makeController();
        m_policy->setAiEnabled(false);
        m_controller->registerPreparer(Capability::Transcription,
                                       std::make_unique<StubPreparer>(
                                           Capability::Transcription));

        QCOMPARE(m_controller->runForEvent(QStringLiteral("transcription"),
                                           QStringLiteral("!r:example.org"),
                                           QStringLiteral("$e")),
                 quint64(0));
        m_controller->downloadModel(QStringLiteral("mock-model"));

        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_controller->spawnCountForTest(), 0);
        QVERIFY(!m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
    }
};

QTEST_GUILESS_MAIN(AiResourceIntegrationTest)
#include "AiResourceIntegrationTest.moc"
