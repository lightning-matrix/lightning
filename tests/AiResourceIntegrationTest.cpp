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
    QJsonObject helloValue() const
    {
        QJsonArray capabilities;
        for (const char *name : { "transcription", "ocr", "translation",
                                  "dictation", "summarization" }) {
            capabilities.append(QString::fromLatin1(name));
        }
        return QJsonObject{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"), capabilities },
            { QStringLiteral("modelFormats"),
              QJsonArray{ QStringLiteral("mock") } },
        };
    }
    quint64 hello() override
    {
        const quint64 id = ++m_nextRequest;
        lastHelloId = id;
        if (!holdHello)
            emit helloFinished(id, true, helloValue());
        return id;
    }
    void completeHello()
    {
        if (lastHelloId != 0)
            emit helloFinished(lastHelloId, true, helloValue());
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &path, Capability, int) override
    {
        const quint64 id = ++m_nextLoad;
        loads.append(id);
        if (staleReplyDuringLoad)
            emit loadFinished(id + 1000, false, QStringLiteral("stale_load"));
        if (autoFinishLoad) {
            m_loadedModel = loadOk ? path : QString();
            emit loadFinished(id, loadOk, loadError);
        } else {
            pendingLoads.append(id);
            m_pendingPath = path;
        }
        return id;
    }
    void ackLoad(bool ok = true)
    {
        if (pendingLoads.isEmpty())
            return;
        m_loadedModel = ok ? m_pendingPath : QString();
        emit loadFinished(pendingLoads.takeFirst(), ok,
                          ok ? QString() : QStringLiteral("load_failed"));
    }
    QString loadedModel() const override { return m_loadedModel; }
    void emitExited() { m_loadedModel.clear(); emit exited(); }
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
        loads.clear();
        pendingLoads.clear();
        shutdowns = 0;
        finishOnCancel = false;
        autoFinishLoad = true;
        staleReplyDuringLoad = false;
        holdHello = false;
        lastHelloId = 0;
        loadOk = true;
        loadError.clear();
        m_loadedModel.clear();
        m_pendingPath.clear();
    }

    QList<QPair<quint64, JobRequest>> runs;
    QList<quint64> cancels;
    QList<quint64> loads;
    QList<quint64> pendingLoads;
    int shutdowns = 0;
    bool finishOnCancel = false;
    bool autoFinishLoad = true;
    bool staleReplyDuringLoad = false;
    bool holdHello = false;
    quint64 lastHelloId = 0;
    bool loadOk = true;
    QString loadError;

private:
    quint64 m_nextRequest = 0;
    quint64 m_nextLoad = 0;
    QString m_loadedModel;
    QString m_pendingPath;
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

class StealingPreparer final : public lightning::ai::SourcePreparer
{
public:
    explicit StealingPreparer(Capability capability) : m_capability(capability) {}

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        ++prepares;
        JobRequest request;
        request.capability = m_capability;
        request.origin = WorkOrigin::CallCaptions;
        request.source.accountId = QStringLiteral("@a:example.org");
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.payload = QByteArrayLiteral("prepared");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        done(request, ErrorCode::None);
    }

    int prepares = 0;

private:
    Capability m_capability;
};

std::optional<lightning::ai::JobResult> delivered(const QSignalSpy &spy,
                                                  quint64 id)
{
    for (const auto &arguments : spy) {
        const auto result =
            arguments.first().value<lightning::ai::JobResult>();
        if (result.jobId == id)
            return result;
    }
    return std::nullopt;
}

class DelayedPreparer final : public lightning::ai::SourcePreparer
{
public:
    using Done = std::function<void(std::optional<JobRequest>, ErrorCode)>;

    explicit DelayedPreparer(Capability capability) : m_capability(capability) {}

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &, Done done) override
    {
        ++prepares;
        m_roomId = roomId;
        m_eventId = eventId;
        m_done = std::move(done);
    }

    void resolve(const QString &account)
    {
        if (!m_done)
            return;
        JobRequest request;
        request.capability = m_capability;
        request.source.accountId = account;
        request.source.roomId = m_roomId;
        request.source.eventIds = { m_eventId };
        request.payload = QByteArrayLiteral("delayed");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        auto done = std::move(m_done);
        m_done = nullptr;
        done(request, ErrorCode::None);
    }

    int prepares = 0;
    Done m_done;

private:
    Capability m_capability;
    QString m_roomId;
    QString m_eventId;
};

class LargePreparer final : public lightning::ai::SourcePreparer
{
public:
    LargePreparer(Capability capability, qint64 payloadBytes,
                  qint64 reservationBytes = -1)
        : m_capability(capability)
        , m_payloadBytes(payloadBytes)
        , m_reservationBytes(reservationBytes < 0 ? payloadBytes
                                                  : reservationBytes)
    {
    }

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    qint64 preparedReservationBytes(const QVariantMap &) const override
    {
        return m_reservationBytes;
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        ++prepares;
        JobRequest request;
        request.capability = m_capability;
        request.source.accountId = account;
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.payload = QByteArray(qsizetype(m_payloadBytes), 'x');
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
        done(request, ErrorCode::None);
    }

    void setAccount(const QString &value) { account = value; }

    int prepares = 0;
    QString account = QStringLiteral("@a:example.org");

private:
    Capability m_capability;
    qint64 m_payloadBytes = 0;
    qint64 m_reservationBytes = 0;
};

class MultiRuntimeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &engineId, const QString &) override
    {
        return runtimes.value(engineId, nullptr);
    }

    QHash<QString, ResourceRuntime *> runtimes;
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

    void writeModel(const QList<Capability> &capabilities = {
                        Capability::Transcription })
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
            { QStringLiteral("capabilities"), [&capabilities] {
                  QJsonArray values;
                  for (Capability capability : capabilities)
                      values.append(capabilityId(capability));
                  return values;
              }() },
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

    void resetHarness()
    {
        m_controller.reset();
        m_policy = std::make_unique<ResourcePolicy>();
        m_policy->setCoalesceDelayMs(0);
        m_policy->setAiEnabled(true);
        m_policy->setWindowActive(true);
        m_policy->setWindowHidden(false);
        m_policy->setCallActive(false);
        m_policy->setInteracting(false);
        m_policy->setLowResourceMode(false);
        m_factory.runtime.resetState();
        makeController();
        // A fresh manager learns its capability switches from a settings change.
        m_controller->setEnabled(false);
        m_controller->setEnabled(true);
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
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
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
        QVariantMap row = m_controller->models(QStringLiteral("transcription")).first().toMap();
        QCOMPARE(row.value(QStringLiteral("state")).toString(),
                 QStringLiteral("downloading"));
        QCOMPARE(row.value(QStringLiteral("downloadState")).toString(),
                 QStringLiteral("held"));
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
        row = m_controller->models(QStringLiteral("transcription")).first().toMap();
        QCOMPARE(row.value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QCOMPARE(row.value(QStringLiteral("downloadState")).toString(),
                 QStringLiteral("paused"));
        QCOMPARE(row.value(QStringLiteral("downloadReason")).toString(),
                 QStringLiteral("call_active"));
        QVERIFY(row.value(QStringLiteral("downloadRequiresRetry")).toBool());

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
        old.source.sessionGeneration = 0;
        old.payload = QByteArrayLiteral("old");
        old.params.insert(QStringLiteral("modelIds"),
                          QJsonArray{ QStringLiteral("mock-model") });
        const quint64 oldJob = m_controller->submit(old);
        QVERIFY(oldJob != 0);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 oldInternal = m_factory.runtime.runs.first().first;

        m_controller->setAccount(QStringLiteral("@new:example.org"));
        QVERIFY(m_policy->aiHeavySlotBusy());

        JobRequest caption = request(Capability::Transcription,
                                     WorkOrigin::CallCaptions,
                                     QStringLiteral("!r:example.org"),
                                     QStringLiteral("$new"), 0,
                                     QStringLiteral("@new:example.org"));
        caption.source.sessionGeneration = 0;
        caption.payload.clear();
        caption.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
        const quint64 captionJob = m_controller->submitCallCaptions(
            caption, 3,
            [](QByteArray &pcm) {
                pcm = QByteArrayLiteral("new");
                return ErrorCode::None;
            },
            [] { return true; });
        QVERIFY(captionJob != oldJob);
        QCOMPARE(m_factory.runtime.runs.size(), 1);

        m_factory.runtime.finish(oldInternal, ErrorCode::None);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.at(1).second.source.accountId,
                 QStringLiteral("@new:example.org"));
        QCOMPARE(m_factory.runtime.runs.at(1).second.source.sessionGeneration,
                 quint64(3));

        // The old direct submission is published only with its own public id;
        // its result must not surface, and its permit must not release again.
        const auto oldResult = m_controller->submitResult(oldJob);
        QVERIFY(!oldResult);
        QVERIFY(!m_policy->releaseAiWork(oldInternal,
                                        QStringLiteral("@old:example.org"), 2, 0));

        JobRequest stale = old;
        stale.source.accountId = QStringLiteral("@old:example.org");
        stale.source.sessionGeneration = 2;
        const quint64 staleId = m_controller->submit(stale);
        const auto staleResult = m_controller->submitResult(staleId);
        QVERIFY(staleResult);
        QCOMPARE(int(staleResult->error), int(ErrorCode::SourceUnavailable));
        QCOMPARE(m_factory.runtime.runs.size(), 2);
    }

    void foregroundDescriptorWaitsForConfirmedReleaseWithoutPolicyToggle()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<StealingPreparer>(
            Capability::Transcription);
        StealingPreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        JobRequest longJob = request(Capability::Transcription,
                                     WorkOrigin::DeferrableWork,
                                     QStringLiteral("!r:example.org"),
                                     QStringLiteral("$long"), 40);
        longJob.source.sessionGeneration = 0;
        longJob.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
        m_controller->submit(longJob);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 longInternal = m_factory.runtime.runs.first().first;

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$foreground"));
        QTest::qWait(60);
        QCOMPARE(preparerPtr->prepares, 0);
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_factory.runtime.cancels, QList<quint64>{ longInternal });

        m_factory.runtime.finish(longInternal, ErrorCode::Cancelled);
        QTRY_COMPARE(preparerPtr->prepares, 1);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.at(1).second.origin,
                 WorkOrigin::UserMessage);
    }

    void descriptorHandoffTerminatesAnIgnoringWorker()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<StealingPreparer>(
            Capability::Transcription);
        StealingPreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        JobRequest longJob = request(Capability::Transcription,
                                     WorkOrigin::DeferrableWork,
                                     QStringLiteral("!r:example.org"),
                                     QStringLiteral("$long"), 40);
        longJob.source.sessionGeneration = 0;
        longJob.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
        m_controller->submit(longJob);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$foreground"));
        QTRY_VERIFY_WITH_TIMEOUT(m_factory.runtime.shutdowns == 1, 5000);
        QCOMPARE(preparerPtr->prepares, 0);
        QCOMPARE(m_controller->result(QStringLiteral("$foreground"),
                                      QStringLiteral("transcription"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
    }

    void preparedByteBudgetDelaysPreparation()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<StealingPreparer>(
            Capability::Transcription);
        StealingPreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        JobRequest longJob = request(Capability::Transcription,
                                     WorkOrigin::DeferrableWork,
                                     QStringLiteral("!r:example.org"),
                                     QStringLiteral("$long"), 124);
        longJob.source.sessionGeneration = 0;
        longJob.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
        m_controller->submit(longJob);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 longInternal = m_factory.runtime.runs.first().first;

        m_controller->runForCallCaptions(QStringLiteral("!r:example.org"),
                                         QStringLiteral("$waiting"));
        QTest::qWait(60);
        QCOMPARE(preparerPtr->prepares, 0);
        // The handoff is processed even though the prepared-byte budget is
        // over: the lower-priority holder is cancelled, not ignored.
        QCOMPARE(m_factory.runtime.cancels, QList<quint64>{ longInternal });

        m_factory.runtime.finish(longInternal, ErrorCode::Cancelled);
        QTRY_COMPARE(preparerPtr->prepares, 1);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.at(1).second.origin,
                 WorkOrigin::CallCaptions);
    }

    void preparedChargesSurviveVerificationAndRetirePerSession()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<LargePreparer>(
            Capability::Transcription, 64 * kMiB);
        LargePreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));
        m_factory.runtime.holdHello = true;

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$a"));
        QTRY_COMPARE(preparerPtr->prepares, 1);
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$b"));
        QTRY_COMPARE(preparerPtr->prepares, 2);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 128 * kMiB);

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$c"));
        QTest::qWait(150);
        QCOMPARE(preparerPtr->prepares, 2);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 128 * kMiB);
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        m_controller->cancelEvent(QStringLiteral("$b"),
                                  QStringLiteral("transcription"));
        m_controller->setAccount(QStringLiteral("@new:example.org"));
        preparerPtr->setAccount(QStringLiteral("@new:example.org"));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$d"));
        QTest::qWait(150);
        QCOMPARE(preparerPtr->prepares, 2);

        QTRY_VERIFY(m_factory.runtime.lastHelloId != 0);
        m_factory.runtime.completeHello();
        QTRY_COMPARE(preparerPtr->prepares, 3);
        m_factory.runtime.completeHello();
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_factory.runtime.runs.first().second.source.accountId,
                 QStringLiteral("@new:example.org"));

        const qint64 budget = ResourcePolicy::kAiPreparedByteBudget;

        resetHarness();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        m_factory.runtime.holdHello = true;

        auto nearBudget = std::make_unique<LargePreparer>(
            Capability::Transcription, budget - 8 * kMiB);
        LargePreparer *nearBudgetPtr = nearBudget.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(nearBudget));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$near"));
        QTRY_COMPARE(nearBudgetPtr->prepares, 1);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), budget - 8 * kMiB);
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        auto overBudget = std::make_unique<LargePreparer>(
            Capability::Transcription, 64 * kMiB);
        LargePreparer *overBudgetPtr = overBudget.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(overBudget));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$over"));
        QCOMPARE(m_controller->result(QStringLiteral("$over"),
                                      QStringLiteral("transcription"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("queued"));
        QCOMPARE(m_controller->pendingPreparationCountForTest(), 1);
        QTest::qWait(100);
        QCOMPARE(overBudgetPtr->prepares, 0);
        QCOMPARE(m_controller->pendingPreparationCountForTest(), 1);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), budget - 8 * kMiB);

        QTRY_VERIFY(m_factory.runtime.lastHelloId != 0);
        QCOMPARE(m_policy->aiHeavyJobId(), quint64(0));
        QCOMPARE(m_controller->pendingPreparationCountForTest(), 1);
        m_factory.runtime.completeHello();
        const QVariantMap nearState = m_controller->result(
            QStringLiteral("$near"), QStringLiteral("transcription"));
        QVERIFY2(nearState.value(QStringLiteral("state")).toString()
                     != QStringLiteral("failed"),
                 qPrintable(QStringLiteral("state=%1 error=%2")
                                .arg(nearState.value(QStringLiteral("state")).toString(),
                                     nearState.value(QStringLiteral("errorId")).toString())));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), qint64(0));
        QCOMPARE(m_policy->aiPreparedBytesUsed(), budget - 8 * kMiB);
        QCOMPARE(overBudgetPtr->prepares, 0);
        const auto overState = [this] {
            return m_controller->result(QStringLiteral("$over"),
                                        QStringLiteral("transcription"))
                .value(QStringLiteral("state")).toString();
        };
        QCOMPARE(overState(), QStringLiteral("queued"));
        QCOMPARE(m_controller->pendingPreparationCountForTest(), 1);
        QCOMPARE(m_policy->aiPreparedBytesUsed(), budget - 8 * kMiB);

        m_factory.runtime.finish(m_factory.runtime.runs.first().first);
        QCOMPARE(m_policy->aiPreparedBytesUsed(), qint64(0));
        QCOMPARE(m_policy->aiHeavyJobId(), quint64(0));
        QTRY_COMPARE(overBudgetPtr->prepares, 1);
        QCOMPARE(m_controller->pendingPreparationCountForTest(), 0);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 64 * kMiB);
        QTRY_VERIFY(m_factory.runtime.lastHelloId != 0);
        m_factory.runtime.completeHello();
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.last().second.source.eventIds,
                 QStringList{ QStringLiteral("$over") });
        m_factory.runtime.finish(m_factory.runtime.runs.last().first);
        QTRY_COMPARE(overState(), QStringLiteral("done"));
        QCOMPARE(m_policy->aiPreparedBytesUsed(), qint64(0));

        resetHarness();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        m_factory.runtime.holdHello = true;

        auto lateHello = std::make_unique<LargePreparer>(
            Capability::Transcription, budget - 8 * kMiB);
        LargePreparer *lateHelloPtr = lateHello.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(lateHello));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$late"));
        QTRY_COMPARE(lateHelloPtr->prepares, 1);
        QTRY_VERIFY(m_factory.runtime.lastHelloId != 0);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), budget - 8 * kMiB);

        m_controller->cancelEvent(QStringLiteral("$late"),
                                  QStringLiteral("transcription"));
        m_controller->setAccount(QStringLiteral("@new:example.org"));
        QCOMPARE(m_controller->preparedBytesHeldForTest(), budget - 8 * kMiB);
        m_factory.runtime.completeHello();
        QTRY_COMPARE(m_controller->preparedBytesHeldForTest(), qint64(0));
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        resetHarness();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        m_factory.runtime.holdHello = true;

        auto p43 = std::make_unique<LargePreparer>(
            Capability::Transcription, 43 * kMiB);
        LargePreparer *p43Ptr = p43.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(p43));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$n43"));
        QTRY_COMPARE(p43Ptr->prepares, 1);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 43 * kMiB);

        auto p47 = std::make_unique<LargePreparer>(
            Capability::Transcription, 47 * kMiB);
        LargePreparer *p47Ptr = p47.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(p47));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$n47"));
        QTRY_COMPARE(p47Ptr->prepares, 1);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 90 * kMiB);

        auto p40 = std::make_unique<LargePreparer>(
            Capability::Transcription, 40 * kMiB);
        LargePreparer *p40Ptr = p40.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(p40));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$n40"));
        QTest::qWait(100);
        QCOMPARE(p40Ptr->prepares, 0);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 90 * kMiB);

        resetHarness();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));

        auto underdeclared = std::make_unique<LargePreparer>(
            Capability::Transcription, 64 * kMiB, 8 * kMiB);
        LargePreparer *underdeclaredPtr = underdeclared.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(underdeclared));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$lie"));
        QTRY_COMPARE(underdeclaredPtr->prepares, 1);
        QTRY_COMPARE(m_controller->result(QStringLiteral("$lie"),
                                          QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QCOMPARE(m_controller->result(QStringLiteral("$lie"),
                                      QStringLiteral("transcription"))
                     .value(QStringLiteral("errorId")).toString(),
                 errorId(ErrorCode::InputTooLarge));
        QCOMPARE(m_controller->preparedBytesHeldForTest(), qint64(0));
        QCOMPARE(m_factory.runtime.runs.size(), 0);
    }

    void declaredOversizePreparationDoesNotStart()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<LargePreparer>(
            Capability::Transcription, 1, ResourcePolicy::kAiPreparedByteBudget + 1);
        auto *producer = preparer.get();
        m_controller->registerPreparer(Capability::Transcription, std::move(preparer));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"), QStringLiteral("$oversize"));
        QCOMPARE(producer->prepares, 0);
        QCOMPARE(m_controller->result(QStringLiteral("$oversize"), QStringLiteral("transcription"))
                     .value(QStringLiteral("errorId")).toString(), errorId(ErrorCode::InputTooLarge));
        QVERIFY(!m_policy->aiHeavySlotBusy());
    }

    void directPayloadsAreBoundedDuringVerificationAndRetirement()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        m_factory.runtime.holdHello = true;
        auto first = request(Capability::Transcription, WorkOrigin::UserMessage,
                             QStringLiteral("!r:example.org"), QStringLiteral("$first"), 80);
        first.source.sessionGeneration = 0;
        const quint64 firstId = m_controller->submit(std::move(first));
        QVERIFY(firstId != 0);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 80 * kMiB);
        QVERIFY(!m_controller->isSubmissionAdmitted(firstId));
        auto second = request(Capability::Transcription, WorkOrigin::UserMessage,
                              QStringLiteral("!r:example.org"), QStringLiteral("$second"), 60);
        second.source.sessionGeneration = 0;
        const quint64 secondId = m_controller->submit(std::move(second));
        QVERIFY(secondId != 0);
        const auto refused = m_controller->submitResult(secondId);
        QVERIFY(refused.has_value());
        QCOMPARE(refused->error, ErrorCode::Busy);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 80 * kMiB);
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        m_controller->setAccount({});
        QCOMPARE(m_controller->preparedBytesHeldForTest(), 80 * kMiB);
        auto locked = request(Capability::Transcription, WorkOrigin::CallCaptions,
                              QStringLiteral("!r:example.org"), QStringLiteral("$locked"), 0);
        locked.source.sessionGeneration = 0;
        locked.payload.clear();
        QCOMPARE(m_controller->submitCallCaptions(
                     std::move(locked), 1,
                     [](QByteArray &pcm) {
                         pcm = QByteArrayLiteral("x");
                         return ErrorCode::None;
                     },
                     [] { return true; }),
                 quint64(0));
        m_factory.runtime.completeHello();
        QTRY_COMPARE(m_controller->preparedBytesHeldForTest(), qint64(0));
        QVERIFY(!m_controller->submitResult(firstId).has_value());
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        m_controller->setAccount(QStringLiteral("@b:example.org"));
        m_factory.runtime.holdHello = false;
        QSignalSpy admitted(m_controller.get(), &AiController::submissionAdmitted);
        auto fresh = request(Capability::Transcription, WorkOrigin::CallCaptions,
                             QStringLiteral("!r:example.org"), QStringLiteral("$fresh"), 0,
                             QStringLiteral("@b:example.org"));
        fresh.source.sessionGeneration = 0;
        fresh.payload.clear();
        const quint64 freshId = m_controller->submitCallCaptions(
            std::move(fresh), kMiB,
            [](QByteArray &pcm) {
                pcm = QByteArray(kMiB, 'x');
                return ErrorCode::None;
            },
            [] { return true; });
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(m_controller->isSubmissionAdmitted(freshId));
        QCOMPARE(admitted.count(), 1);
        m_factory.runtime.finish(m_factory.runtime.runs.first().first);
        QVERIFY(!m_controller->isSubmissionAdmitted(freshId));
    }

    void directCaptionsCancelHeldPreparationWithoutReleasingItsLease()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<DelayedPreparer>(Capability::Transcription);
        auto *held = preparer.get();
        m_controller->registerPreparer(Capability::Transcription, std::move(preparer));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"), QStringLiteral("$held"));
        QTRY_COMPARE(held->prepares, 1);
        auto caption = request(Capability::Transcription, WorkOrigin::CallCaptions,
                               QStringLiteral("!r:example.org"), QStringLiteral("$caption"), 0);
        caption.source.sessionGeneration = 0;
        caption.payload.clear();
        QSignalSpy admitted(m_controller.get(), &AiController::submissionAdmitted);
        QSignalSpy results(m_controller.get(), &AiController::jobResult);
        const quint64 id = m_controller->submitCallCaptions(
            std::move(caption), kMiB,
            [](QByteArray &pcm) {
                pcm = QByteArray(kMiB, 'x');
                return ErrorCode::None;
            },
            [] { return true; });
        QVERIFY(id != 0);
        QCoreApplication::processEvents();
        QVERIFY(!delivered(results, id));
        QCOMPARE(m_controller->preparedBytesHeldForTest(),
                 ResourcePolicy::kAiPreparedByteBudget);
        QCOMPARE(admitted.count(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(delivered(results, id).has_value(), 5000);
        QCOMPARE(delivered(results, id)->error, ErrorCode::Busy);
        QVERIFY(delivered(results, id)->extra.value(QStringLiteral("requiresRetry")).toBool());
        QCOMPARE(admitted.count(), 0);
        QVERIFY(m_policy->aiHeavySlotBusy());
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        held->resolve(QStringLiteral("@a:example.org"));
        QTRY_VERIFY(!m_policy->aiHeavySlotBusy());
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QCOMPARE(m_controller->result(QStringLiteral("$held"), QStringLiteral("transcription"))
                     .value(QStringLiteral("errorId")).toString(), errorId(ErrorCode::Cancelled));
    }

    void deferredCaptionHandoff_data()
    {
        QTest::addColumn<bool>("preparing");
        QTest::addColumn<QString>("outcome");
        QTest::newRow("preparer-settles") << true << QStringLiteral("confirmed");
        QTest::newRow("inference-settles") << false << QStringLiteral("confirmed");
        QTest::newRow("inference-ignores-stop") << false << QStringLiteral("busy");
        QTest::newRow("preparer-ignores-stop") << true << QStringLiteral("busy");
        QTest::newRow("call-retires") << false << QStringLiteral("call");
        QTest::newRow("account-locks") << true << QStringLiteral("account");
    }

    void deferredCaptionHandoff()
    {
        QFETCH(bool, preparing);
        QFETCH(QString, outcome);
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        const qint64 budget = ResourcePolicy::kAiPreparedByteBudget;
        DelayedPreparer *held = nullptr;
        quint64 oldInternal = 0;
        if (preparing) {
            auto preparer = std::make_unique<DelayedPreparer>(Capability::Transcription);
            held = preparer.get();
            m_controller->registerPreparer(Capability::Transcription, std::move(preparer));
            m_controller->runForEvent(QStringLiteral("transcription"),
                                      QStringLiteral("!r:example.org"), QStringLiteral("$held"));
            QTRY_COMPARE(held->prepares, 1);
            QCOMPARE(m_controller->preparedBytesHeldForTest(), budget);
            m_factory.runtime.autoFinishLoad = false;
        } else {
            auto old = request(Capability::Transcription, WorkOrigin::UserMessage,
                               QStringLiteral("!r:example.org"), QStringLiteral("$held"),
                               int(budget / kMiB));
            old.source.sessionGeneration = 0;
            QVERIFY(m_controller->submit(std::move(old)) != 0);
            QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
            oldInternal = m_factory.runtime.runs.first().first;
            QCOMPARE(m_policy->aiPreparedBytesUsed(), budget);
        }
        const int oldRuns = int(m_factory.runtime.runs.size());
        const int oldShutdowns = m_factory.runtime.shutdowns;
        m_policy->setCallActive(true);
        auto metadata = request(Capability::Transcription, WorkOrigin::UserMessage,
                                QStringLiteral("!r:example.org"), QStringLiteral("$caption"), 0);
        metadata.source.sessionGeneration = 0;
        auto current = std::make_shared<bool>(true);
        int fills = 0;
        qint64 chargeAtFill = -1;
        QSignalSpy admitted(m_controller.get(), &AiController::submissionAdmitted);
        QSignalSpy results(m_controller.get(), &AiController::jobResult);
        const quint64 id = m_controller->submitCallCaptions(
            std::move(metadata), kMiB,
            [&](QByteArray &pcm) {
                ++fills;
                chargeAtFill = m_policy->aiPreparedBytesUsed();
                pcm = QByteArray(kMiB, 'x');
                return ErrorCode::None;
            }, [current] { return *current; });
        QVERIFY(id != 0);
        if (!preparing)
            QTRY_COMPARE(m_factory.runtime.cancels, QList<quint64>{oldInternal});
        QCOMPARE(fills, 0);
        QCOMPARE(m_factory.runtime.runs.size(), oldRuns);
        QCOMPARE(admitted.count(), 0);
        QVERIFY(!m_controller->isSubmissionAdmitted(id));
        QCoreApplication::processEvents();
        QVERIFY(!delivered(results, id));
        QCOMPARE(m_policy->aiPreparedBytesUsed() + m_controller->preparedBytesHeldForTest(), budget);

        if (outcome == QLatin1String("busy")) {
            QTRY_VERIFY_WITH_TIMEOUT(delivered(results, id).has_value(), 5000);
            QCOMPARE(delivered(results, id)->error, ErrorCode::Busy);
            QVERIFY(delivered(results, id)->extra.value(QStringLiteral("requiresRetry")).toBool());
            QCOMPARE(m_factory.runtime.shutdowns, oldShutdowns + (preparing ? 0 : 1));
            QVERIFY(m_policy->aiHeavySlotBusy());
            QCOMPARE(m_policy->aiPreparedBytesUsed() + m_controller->preparedBytesHeldForTest(), budget);
        } else if (outcome == QLatin1String("call")) {
            *current = false;
        } else if (outcome == QLatin1String("account")) {
            m_controller->setAccount({});
            m_controller->setAccount(QStringLiteral("@b:example.org"));
        }
        if (held) {
            held->resolve(QStringLiteral("@a:example.org"));
        } else {
            m_factory.runtime.runs.first().second.payload.clear();
            if (outcome == QLatin1String("busy"))
                m_factory.runtime.emitExited();
            else
                m_factory.runtime.finish(oldInternal, ErrorCode::None);
        }
        if (outcome != QLatin1String("confirmed")) {
            QTest::qWait(50);
            QTRY_VERIFY(!m_policy->aiHeavySlotBusy());
            QCOMPARE(fills, 0);
            QCOMPARE(admitted.count(), 0);
            QCOMPARE(m_factory.runtime.runs.size(), oldRuns);
            if (outcome != QLatin1String("busy"))
                QVERIFY(!delivered(results, id));
            else if (!preparing) {
                auto retry = request(Capability::Transcription, WorkOrigin::CallCaptions,
                                     QStringLiteral("!r:example.org"), QStringLiteral("$retry"), 0);
                retry.source.sessionGeneration = 0;
                const quint64 retryId = m_controller->submitCallCaptions(
                    std::move(retry), kMiB, [&](QByteArray &pcm) {
                        ++fills;
                        pcm = QByteArray(kMiB, 'x');
                        return ErrorCode::None;
                    }, [current] { return *current; });
                QTRY_COMPARE(m_factory.runtime.runs.size(), oldRuns + 1);
                QCOMPARE(fills, 1);
                QVERIFY(m_controller->isSubmissionAdmitted(retryId));
                QCOMPARE(admitted.count(), 1);
                m_factory.runtime.runs.last().second.payload.clear();
                m_factory.runtime.finish(m_factory.runtime.runs.last().first);
                QVERIFY(!m_policy->aiHeavySlotBusy());
            }
            return;
        }

        QTRY_COMPARE(fills, 1);
        QCOMPARE(chargeAtFill, kMiB);
        QCOMPARE(m_controller->preparedBytesHeldForTest(), qint64(0));
        if (preparing) {
            QCOMPARE(m_controller->result(QStringLiteral("$held"), QStringLiteral("transcription"))
                         .value(QStringLiteral("errorId")).toString(), errorId(ErrorCode::Cancelled));
            QCOMPARE(m_factory.runtime.runs.size(), oldRuns);
            QCOMPARE(admitted.count(), 0);
            QVERIFY(!m_controller->isSubmissionAdmitted(id));
            m_factory.runtime.ackLoad();
        }
        QTRY_COMPARE(m_factory.runtime.runs.size(), oldRuns + 1);
        QCOMPARE(m_factory.runtime.runs.last().second.origin, WorkOrigin::CallCaptions);
        QCOMPARE(m_factory.runtime.runs.last().second.payload.size(), kMiB);
        QCOMPARE(m_policy->aiPreparedBytesUsed(), kMiB);
        QVERIFY(m_controller->isSubmissionAdmitted(id));
        QCOMPARE(admitted.count(), 1);
        QCOMPARE(admitted.first().first().toULongLong(), id);
        *current = false;
        QVERIFY(!m_controller->isSubmissionAdmitted(id));
        m_factory.runtime.runs.last().second.payload.clear();
        m_factory.runtime.finish(m_factory.runtime.runs.last().first);
        QCoreApplication::processEvents();
        QVERIFY(!delivered(results, id));
        QVERIFY(!m_policy->aiHeavySlotBusy());
        QCOMPARE(m_policy->aiPreparedBytesUsed(), qint64(0));
    }

    void captionHandoffWaitsForHeldPreparerToSettle()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<DelayedPreparer>(
            Capability::Transcription);
        DelayedPreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$held"));
        QTRY_COMPARE(preparerPtr->prepares, 1);
        m_controller->runForCallCaptions(QStringLiteral("!r:example.org"),
                                         QStringLiteral("$captions"));
        QTest::qWait(100);
        QCOMPARE(preparerPtr->prepares, 1);
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        QTRY_VERIFY_WITH_TIMEOUT(
            m_controller->result(QStringLiteral("$captions"),
                                 QStringLiteral("transcription"))
                    .value(QStringLiteral("state")).toString()
                == QStringLiteral("failed"),
            5000);
        const QVariantMap captionState = m_controller->result(
            QStringLiteral("$captions"), QStringLiteral("transcription"));
        QCOMPARE(captionState.value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("busy"));
        QCOMPARE(preparerPtr->prepares, 1);
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QVERIFY(m_policy->aiHeavySlotBusy());

        preparerPtr->resolve(QStringLiteral("@a:example.org"));
        QTRY_VERIFY(!m_policy->aiHeavySlotBusy());
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        const QVariantMap heldState = m_controller->result(
            QStringLiteral("$held"), QStringLiteral("transcription"));
        QCOMPARE(heldState.value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QCOMPARE(heldState.value(QStringLiteral("errorId")).toString(),
                 errorId(ErrorCode::Cancelled));
    }

    void typedCaptionPathOnlyComesFromCpp()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<StealingPreparer>(
            Capability::Transcription);
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$manual"));
        QTest::qWait(300);
        const QVariantMap manualState = m_controller->result(
            QStringLiteral("$manual"), QStringLiteral("transcription"));
        QVERIFY2(m_factory.runtime.runs.size() == 1,
                 qPrintable(QStringLiteral("state=%1 error=%2")
                                .arg(manualState.value(QStringLiteral("state")).toString(),
                                     manualState.value(QStringLiteral("errorId")).toString())));
        QCOMPARE(m_factory.runtime.runs.at(0).second.origin,
                 WorkOrigin::UserMessage);
        m_factory.runtime.finish(m_factory.runtime.runs.at(0).first);

        m_controller->runForCallCaptions(QStringLiteral("!r:example.org"),
                                         QStringLiteral("$captions"));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.at(1).second.origin,
                 WorkOrigin::CallCaptions);
    }

    void invalidatedPreparerKeepsItsLeaseUntilItSettles()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<DelayedPreparer>(
            Capability::Transcription);
        DelayedPreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$invalidated"));
        QCOMPARE(preparerPtr->prepares, 1);
        m_controller->invalidateSource(QStringLiteral("!r:example.org"),
                                        QStringLiteral("$invalidated"), true);
        QVERIFY(m_policy->aiHeavySlotBusy());
        m_controller->runForCallCaptions(QStringLiteral("!r:example.org"),
                                         QStringLiteral("$captions"));
        QTest::qWait(60);
        QCOMPARE(preparerPtr->prepares, 1);
        QCOMPARE(m_factory.runtime.runs.size(), 0);

        preparerPtr->resolve(QStringLiteral("@a:example.org"));
        QTRY_COMPARE(preparerPtr->prepares, 2);
        QCOMPARE(m_controller->result(QStringLiteral("$invalidated"),
                                      QStringLiteral("transcription"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
        preparerPtr->resolve(QStringLiteral("@a:example.org"));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_factory.runtime.runs.first().second.source.eventIds,
                 QStringList{ QStringLiteral("$captions") });
    }

    void staleProducerAfterAccountSwitchIsDropped()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@old:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<DelayedPreparer>(
            Capability::Transcription);
        DelayedPreparer *preparerPtr = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$stale"));
        QVERIFY(preparerPtr->m_done);
        const quint64 oldAdmission = m_policy->aiHeavyJobId();
        m_controller->setAccount(QStringLiteral("@new:example.org"));
        QVERIFY(m_policy->aiHeavySlotBusy());
        m_controller->runForCallCaptions(QStringLiteral("!r:example.org"),
                                         QStringLiteral("$new"));
        QTest::qWait(60);
        QCOMPARE(preparerPtr->prepares, 1);
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        preparerPtr->resolve(QStringLiteral("@old:example.org"));
        QTRY_COMPARE(preparerPtr->prepares, 2);
        QVERIFY(m_policy->aiHeavySlotBusy());
        QVERIFY(m_policy->aiHeavyJobId() != oldAdmission);
        QVERIFY(!m_policy->releaseAiWork(oldAdmission,
                                         QStringLiteral("@old:example.org"), 2, 0));

        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QCOMPARE(m_controller->result(QStringLiteral("$stale"),
                                      QStringLiteral("transcription"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
        preparerPtr->resolve(QStringLiteral("@new:example.org"));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_factory.runtime.runs.first().second.source.accountId,
                 QStringLiteral("@new:example.org"));
    }

    void modelStartFailureReleasesTransferGrant()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));

        m_controller->downloadModel(QStringLiteral("mock-model"));
        QCOMPARE(m_policy->aiPreparedBytesUsed(), qint64(0));
        QVERIFY(!m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QString());
    }

    void cancelDuringLoadHoldsGrantUntilTheWorkerSettles()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        m_factory.runtime.autoFinishLoad = false;
        QSignalSpy finished(&manager, &AiJobManager::jobFinished);

        const quint64 job = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$load"), 1));
        QCOMPARE(m_factory.runtime.loads.size(), 1);
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QVERIFY(!manager.isAdmitted(job));
        QVERIFY(m_policy->aiHeavySlotBusy());

        manager.cancel(job);
        QVERIFY(m_policy->aiHeavySlotBusy());
        QCOMPARE(m_factory.runtime.shutdowns, 1);
        QCOMPARE(finished.count(), 0);

        m_factory.runtime.ackLoad(true);
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QVERIFY(!m_policy->aiHeavySlotBusy());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(int(finished.takeFirst().at(0).value<JobResult>().error),
                 int(ErrorCode::Cancelled));
    }

    void synchronousLoadRepliesMatchTheReturnedRequest()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        m_factory.runtime.staleReplyDuringLoad = true;
        QSignalSpy finished(&manager, &AiJobManager::jobFinished);
        const quint64 job = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$sync"), 1));
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(m_factory.runtime.runs.first().first, job);
        QCOMPARE(finished.count(), 0);
        QVERIFY(manager.isAdmitted(job));
    }

    void cancellationFromJobStartedNeverDispatchesTheRun()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        connect(&manager, &AiJobManager::jobStarted, &manager,
                [&manager](quint64 jobId) { manager.cancel(jobId); });
        QSignalSpy finished(&manager, &AiJobManager::jobFinished);
        const quint64 job = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$cancel-start"), 1));
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QCOMPARE(m_factory.runtime.cancels.size(), 0);
        QCOMPARE(finished.count(), 1);
        const JobResult result = finished.first().first().value<JobResult>();
        QCOMPARE(result.jobId, job);
        QCOMPARE(result.error, ErrorCode::Cancelled);
        QVERIFY(!m_policy->aiHeavySlotBusy());
    }

    void aQueuedJobSurvivesItsIdleRuntimeExiting()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        QSignalSpy finished(&manager, &AiJobManager::jobFinished);
        const QString room = QStringLiteral("!r:example.org");
        const quint64 first = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            room, QStringLiteral("$first"), 1));
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        m_factory.runtime.finish(first);
        QCOMPARE(finished.count(), 1);

        AiWorkRequest holder;
        holder.origin = WorkOrigin::Dictation;
        holder.accountId = QStringLiteral("@a:example.org");
        holder.sessionGeneration = 1;
        holder.jobId = 999;
        QCOMPARE(m_policy->requestAiWork(holder, 0).state, AiAdmissionState::Admit);
        const quint64 second = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            room, QStringLiteral("$second"), 1));
        QCOMPARE(manager.queuedCount(Capability::Transcription), 1);
        m_factory.runtime.emitExited();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(manager.queuedCount(Capability::Transcription), 1);

        QVERIFY(m_policy->releaseAiWork(holder.jobId, holder.accountId,
                                        holder.sessionGeneration, 0));
        manager.recheckAdmissions();
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.last().first, second);
    }

    void queuedSuccessorFailsWhenItsRuntimeExits()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        QSignalSpy finished(&manager, &AiJobManager::jobFinished);
        const quint64 first = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$first"), 1));
        const quint64 second = manager.submit(request(
            Capability::Transcription, WorkOrigin::DeferrableWork,
            QStringLiteral("!r:example.org"), QStringLiteral("$second"), 1));
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        m_factory.runtime.finish(first, ErrorCode::RuntimeCrashed);
        m_factory.runtime.emitExited();
        QTRY_COMPARE(finished.count(), 2);
        bool sawSecond = false;
        for (int i = 0; i < finished.count(); ++i) {
            const JobResult result = finished.at(i).at(0).value<JobResult>();
            if (result.jobId == second) {
                sawSecond = true;
                QCOMPARE(result.error, ErrorCode::RuntimeCrashed);
            }
        }
        QVERIFY(sawSecond);
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(!m_policy->aiHeavySlotBusy());

        const quint64 third = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$third"), 1));
        QTRY_COMPARE(m_factory.runtime.loads.size(), 2);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.last().first, third);
    }

    void cancelledReplacementLoadInvalidatesThePreviousModel()
    {
        QString path = QStringLiteral("/models/a");
        const auto resolve = [&path](Capability capability) {
            auto selection = resolved(capability);
            selection->second = path;
            return selection;
        };
        AiJobManager manager(&m_factory, resolve, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        const auto submit = [&manager] {
            return manager.submit(request(Capability::Transcription,
                WorkOrigin::UserMessage, QStringLiteral("!r:example.org"),
                QStringLiteral("$model"), 1));
        };
        const quint64 first = submit();
        QCOMPARE(m_factory.runtime.loads.size(), 1);
        m_factory.runtime.finish(first);
        path = QStringLiteral("/models/b");
        m_factory.runtime.autoFinishLoad = false;
        const quint64 replacement = submit();
        QTRY_COMPARE(m_factory.runtime.loads.size(), 2);
        manager.cancel(replacement);
        m_factory.runtime.ackLoad();
        path = QStringLiteral("/models/a");
        const quint64 last = submit();
        QTRY_COMPARE(m_factory.runtime.loads.size(), 3);
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        m_factory.runtime.ackLoad();
        QCOMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(m_factory.runtime.runs.last().first, last);
    }

    void processExitForcesTheSameModelToLoadAgain()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);

        const quint64 first = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$one"), 1));
        QCOMPARE(m_factory.runtime.loads.size(), 1);
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        m_factory.runtime.finish(first);
        m_factory.runtime.emitExited();

        manager.submit(request(Capability::Transcription, WorkOrigin::UserMessage,
                               QStringLiteral("!r:example.org"),
                               QStringLiteral("$two"), 1));
        QTRY_COMPARE(m_factory.runtime.loads.size(), 2);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
    }

    void lateLoadAcknowledgmentFromTheOldProcessIsDropped()
    {
        AiJobManager manager(&m_factory, resolved, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);
        m_factory.runtime.autoFinishLoad = false;

        manager.submit(request(Capability::Transcription, WorkOrigin::UserMessage,
                               QStringLiteral("!r:example.org"),
                               QStringLiteral("$one"), 1));
        QCOMPARE(m_factory.runtime.loads.size(), 1);
        m_factory.runtime.emitExited();
        QTRY_VERIFY(!m_policy->aiHeavySlotBusy());

        manager.submit(request(Capability::Transcription, WorkOrigin::UserMessage,
                               QStringLiteral("!r:example.org"),
                               QStringLiteral("$two"), 1));
        QCOMPARE(m_factory.runtime.loads.size(), 2);
        m_factory.runtime.ackLoad(true);
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        m_factory.runtime.ackLoad(true);
        QCOMPARE(m_factory.runtime.runs.size(), 1);
    }

    void twoRuntimesKeepIndependentLoadedState()
    {
        ResourceRuntime firstRuntime;
        ResourceRuntime secondRuntime;
        MultiRuntimeFactory factory;
        factory.runtimes.insert(QStringLiteral("mock-a"), &firstRuntime);
        factory.runtimes.insert(QStringLiteral("mock-b"), &secondRuntime);
        QString engineId = QStringLiteral("mock-a");
        const auto resolve = [&engineId](Capability capability)
            -> std::optional<std::pair<lightning::ai::EngineInfo, QString>> {
            lightning::ai::EngineInfo info;
            info.id = engineId;
            info.path = QStringLiteral("/runtimes/") + engineId;
            info.version = QStringLiteral("1.0.0");
            info.installed = true;
            info.capabilities = { capability };
            return std::make_pair(info, QStringLiteral("/models/mock"));
        };
        AiJobManager manager(&factory, resolve, m_policy.get());
        manager.setCapabilityEnabled(Capability::Transcription, true);

        const quint64 first = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$a"), 1));
        QCOMPARE(firstRuntime.runs.size(), 1);
        firstRuntime.finish(first);

        engineId = QStringLiteral("mock-b");
        const quint64 second = manager.submit(request(
            Capability::Transcription, WorkOrigin::UserMessage,
            QStringLiteral("!r:example.org"), QStringLiteral("$b"), 1));
        QTRY_COMPARE(secondRuntime.runs.size(), 1);
        secondRuntime.finish(second);

        engineId = QStringLiteral("mock-a");
        manager.submit(request(Capability::Transcription,
                               WorkOrigin::UserMessage,
                               QStringLiteral("!r:example.org"),
                               QStringLiteral("$c"), 1));
        QTRY_COMPARE(firstRuntime.runs.size(), 2);
        QCOMPARE(firstRuntime.loads.size(), 1);
    }

    void dictationIgnoresInteractionHold()
    {
        writeModel({Capability::Dictation});
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("dictation"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("dictation"),
                                  QStringLiteral("mock-model"));
        m_policy->setInteracting(true);

        JobRequest dictation;
        dictation.capability = Capability::Dictation;
        dictation.source.accountId = QStringLiteral("@a:example.org");
        dictation.source.roomId = QStringLiteral("!r:example.org");
        dictation.source.eventIds = { QStringLiteral("$dictation") };
        dictation.payload = QByteArray(kMiB, '\0');
        dictation.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
        dictation.payloadInfo.insert(QStringLiteral("sampleRate"), 16000);
        dictation.params.insert(QStringLiteral("modelIds"),
                                QJsonArray{ QStringLiteral("mock-model") });
        const quint64 id = m_controller->submit(dictation);
        QVERIFY(id != 0);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(int(m_factory.runtime.runs.first().second.origin),
                 int(WorkOrigin::Dictation));
        QVERIFY(!m_controller->submitResult(id));
    }

    void userMessageDoesNotPreemptRunningDictation()
    {
        writeModel({Capability::Dictation, Capability::Transcription});
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("dictation"), true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("dictation"),
                                  QStringLiteral("mock-model"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<StubPreparer>(Capability::Transcription));

        JobRequest dictation;
        dictation.capability = Capability::Dictation;
        dictation.source.accountId = QStringLiteral("@a:example.org");
        dictation.source.roomId = QStringLiteral("!r:example.org");
        dictation.source.eventIds = { QStringLiteral("$dictation") };
        dictation.payload = QByteArray(kMiB, '\0');
        dictation.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
        dictation.params.insert(QStringLiteral("modelIds"),
                                QJsonArray{ QStringLiteral("mock-model") });
        QVERIFY(m_controller->submit(dictation) != 0);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$user"));
        QTest::qWait(60);
        QVERIFY(m_factory.runtime.cancels.isEmpty());
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QCOMPARE(int(m_factory.runtime.runs.first().second.origin),
                 int(WorkOrigin::Dictation));
        const auto result = [this] {
            return m_controller->result(QStringLiteral("$user"),
                                        QStringLiteral("transcription"));
        };
        QCOMPARE(result().value(QStringLiteral("state")).toString(),
                 QStringLiteral("queued"));
        m_factory.runtime.finish(m_factory.runtime.runs.first().first);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        m_factory.runtime.finish(m_factory.runtime.runs.last().first);
        QTRY_COMPARE(result().value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
    }

    void queuedDictationDispatchedBeforeQueuedUserMessage()
    {
        writeModel({Capability::Dictation, Capability::Transcription});
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("dictation"), true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("dictation"),
                                  QStringLiteral("mock-model"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));

        const auto payload = [](const QString &event) {
            JobRequest job;
            job.source.accountId = QStringLiteral("@a:example.org");
            job.source.roomId = QStringLiteral("!r:example.org");
            job.source.eventIds = { event };
            job.payload = QByteArray(kMiB, '\0');
            job.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
            job.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
            return job;
        };
        JobRequest holder = payload(QStringLiteral("$holder"));
        holder.capability = Capability::Transcription;
        holder.origin = WorkOrigin::UserMessage;
        QVERIFY(m_controller->submit(holder) != 0);
        QCOMPARE(m_factory.runtime.runs.size(), 1);

        JobRequest user = payload(QStringLiteral("$user"));
        user.capability = Capability::Transcription;
        user.origin = WorkOrigin::UserMessage;
        QVERIFY(m_controller->submit(user) != 0);
        JobRequest dictation = payload(QStringLiteral("$dictation"));
        dictation.capability = Capability::Dictation;
        QVERIFY(m_controller->submit(dictation) != 0);
        QCOMPARE(m_factory.runtime.runs.size(), 1);

        m_factory.runtime.finish(m_factory.runtime.runs.first().first);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QCOMPARE(int(m_factory.runtime.runs.at(1).second.capability),
                 int(Capability::Dictation));
        QCOMPARE(int(m_factory.runtime.runs.at(1).second.origin),
                 int(WorkOrigin::Dictation));
    }

    void dictationDuringCallIsRefused()
    {
        writeModel({Capability::Dictation});
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("dictation"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("dictation"),
                                  QStringLiteral("mock-model"));
        m_policy->setCallActive(true);

        JobRequest dictation;
        dictation.capability = Capability::Dictation;
        dictation.source.accountId = QStringLiteral("@a:example.org");
        dictation.source.roomId = QStringLiteral("!r:example.org");
        dictation.source.eventIds = { QStringLiteral("$dictation") };
        dictation.payload = QByteArray(kMiB, '\0');
        dictation.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
        dictation.params.insert(QStringLiteral("modelIds"),
                                QJsonArray{ QStringLiteral("mock-model") });
        const quint64 id = m_controller->submit(dictation);
        QVERIFY(id != 0);
        QTRY_VERIFY(m_controller->submitResult(id).has_value());
        QCOMPARE(m_controller->submitResult(id)->error, ErrorCode::CallActive);
        QCOMPARE(m_factory.runtime.runs.size(), 0);
    }

    void secondUserRequestQueuesBehindRunningOne()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));

        const auto submit = [this](const QString &event) {
            JobRequest job = request(Capability::Transcription,
                                     WorkOrigin::UserMessage,
                                     QStringLiteral("!r:example.org"), event, 1);
            job.source.sessionGeneration = 0;
            job.params.insert(QStringLiteral("modelIds"),
                              QJsonArray{ QStringLiteral("mock-model") });
            return m_controller->submit(std::move(job));
        };
        const quint64 first = submit(QStringLiteral("$first"));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 second = submit(QStringLiteral("$second"));
        QVERIFY(second != 0);
        QVERIFY(!m_controller->submitResult(second));
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(m_factory.runtime.cancels.isEmpty());

        m_factory.runtime.finish(m_factory.runtime.runs.first().first);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        m_factory.runtime.finish(m_factory.runtime.runs.at(1).first);
        QTRY_VERIFY(m_controller->submitResult(second).has_value());
        QCOMPARE(m_controller->submitResult(second)->error, ErrorCode::None);
        QCOMPARE(m_factory.runtime.runs.at(1).second.source.eventIds,
                 QStringList{ QStringLiteral("$second") });
        QCOMPARE(m_factory.runtime.runs.at(1).second.origin,
                 WorkOrigin::UserMessage);
        QCOMPARE(m_factory.runtime.runs.first().second.source.eventIds,
                 QStringList{ QStringLiteral("$first") });
        Q_UNUSED(first);
    }

    void eventRequestsQueueUpToThePerCapabilityLimit()
    {
        writeModel();
        makeController();
        const QString capability = QStringLiteral("transcription");
        const QString room = QStringLiteral("!r:example.org");
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(capability, true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->selectModel(capability, QStringLiteral("mock-model"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<StubPreparer>(Capability::Transcription));

        QVERIFY(m_controller->runForEvent(capability, room, QStringLiteral("$active")));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);

        QStringList waiting;
        for (int i = 1; i <= 4; ++i) {
            const QString event = QStringLiteral("$waiting%1").arg(i);
            QVERIFY(m_controller->runForEvent(capability, room, event));
            QCOMPARE(m_controller->result(event, capability)
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("queued"));
            waiting.append(event);
        }
        const QString overflow = QStringLiteral("$overflow");
        QVERIFY(m_controller->runForEvent(capability, room, overflow));
        QCOMPARE(m_controller->result(overflow, capability)
                     .value(QStringLiteral("errorId")).toString(), QStringLiteral("busy"));
        QCOMPARE(m_factory.runtime.runs.size(), 1);

        for (qsizetype i = 0; i < waiting.size(); ++i) {
            m_factory.runtime.finish(m_factory.runtime.runs.last().first);
            QTRY_COMPARE(m_factory.runtime.runs.size(), i + 2);
            QCOMPARE(m_factory.runtime.runs.last().second.source.eventIds,
                     QStringList{waiting.at(i)});
        }
        m_factory.runtime.finish(m_factory.runtime.runs.last().first);
        for (const QString &event : waiting) {
            QTRY_COMPARE(m_controller->result(event, capability)
                             .value(QStringLiteral("state")).toString(),
                         QStringLiteral("done"));
        }
    }

    void aLateEventTerminalCannotRestoreTheRetiredAccountsResult()
    {
        writeModel();
        makeController();
        const QString capability = QStringLiteral("transcription");
        const QString room = QStringLiteral("!r:example.org");
        const QString event = QStringLiteral("$same");
        const QString oldAccount = QStringLiteral("@a:example.org");
        const QString newAccount = QStringLiteral("@b:example.org");
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(capability, true);
        m_controller->setAccount(oldAccount);
        m_controller->selectModel(capability, QStringLiteral("mock-model"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<StubPreparer>(Capability::Transcription));

        QVERIFY(m_controller->runForEvent(capability, room, event));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 job = m_factory.runtime.runs.last().first;
        m_controller->setAccount(newAccount);
        QCOMPARE(m_factory.runtime.cancels, QList<quint64>{job});
        QSignalSpy published(m_controller.get(), &AiController::resultReady);
        m_factory.runtime.finish(job);
        QCOMPARE(published.count(), 0);
        const auto state = [this, &event, &capability] {
            return m_controller->result(event, capability)
                .value(QStringLiteral("state")).toString();
        };
        QCOMPARE(state(), QStringLiteral("none"));
        m_controller->setAccount(oldAccount);
        QCOMPARE(state(), QStringLiteral("none"));
    }

    void staleDescriptorReleasesItsReservedBytes()
    {
        writeModel();
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@old:example.org"));
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-model"));
        auto preparer = std::make_unique<DelayedPreparer>(
            Capability::Transcription);
        auto *held = preparer.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(preparer));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$stale"));
        QTRY_COMPARE(held->prepares, 1);
        QCOMPARE(m_controller->preparedBytesHeldForTest(),
                 ResourcePolicy::kAiPreparedByteBudget);
        const quint64 oldAdmission = m_policy->aiHeavyJobId();

        m_controller->setAccount(QStringLiteral("@new:example.org"));
        held->resolve(QStringLiteral("@old:example.org"));
        QTRY_COMPARE(m_controller->preparedBytesHeldForTest(), qint64(0));
        QCOMPARE(m_factory.runtime.runs.size(), 0);
        QCOMPARE(m_controller->result(QStringLiteral("$stale"),
                                      QStringLiteral("transcription"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
        QVERIFY(!m_policy->releaseAiWork(oldAdmission,
                                         QStringLiteral("@old:example.org"), 2, 0));
    }

    void interactionHoldDoesNotPauseActiveTransfer()
    {
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->modelManager()->setOfflineBytesForTest(
            QStringLiteral("mock-model"), QByteArrayLiteral("MOCKMODEL"));
        m_controller->modelManager()->setOfflinePausedForTest(true);
        m_controller->downloadModel(QStringLiteral("mock-model"));
        QTRY_VERIFY(m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));

        m_policy->setInteracting(true);
        QTest::qWait(60);
        QVERIFY(m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QStringLiteral("downloading"));
    }

    void accountRetirementKeepsPausedTransferRow()
    {
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        m_controller->modelManager()->setOfflineBytesForTest(
            QStringLiteral("mock-model"), QByteArrayLiteral("MOCKMODEL"));
        m_controller->modelManager()->setOfflinePausedForTest(true);
        m_controller->downloadModel(QStringLiteral("mock-model"));
        QTRY_VERIFY(m_controller->modelManager()->isDownloading(
            QStringLiteral("mock-model")));

        m_controller->setAccount({});
        QCOMPARE(m_controller->modelAdmissionState(QStringLiteral("mock-model")),
                 QStringLiteral("paused"));
        const QVariantMap row = m_controller->models(QStringLiteral("transcription"))
                                    .first().toMap();
        QCOMPARE(row.value(QStringLiteral("downloadState")).toString(),
                 QStringLiteral("paused"));
        QVERIFY(row.value(QStringLiteral("downloadRequiresRetry")).toBool());
    }

    void cancelModelDownloadKeepsInstalledModel()
    {
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setAccount(QStringLiteral("@a:example.org"));
        auto *models = m_controller->modelManager();
        const QString id = QStringLiteral("mock-model");
        models->setOfflineBytesForTest(id, QByteArrayLiteral("MOCKMODEL"));
        models->setOfflinePausedForTest(true);
        m_controller->downloadModel(id);
        QTRY_VERIFY(models->isDownloading(id));
        models->writePartialForTest(id, QByteArrayLiteral("part"));
        const QString part = modelPath(QStringLiteral("mock-model.bin.part"));
        QVERIFY(QFile::exists(part));
        writeModel();

        m_controller->cancelModelDownload(id);
        QVERIFY(!models->isDownloading(id));
        QVERIFY(!QFile::exists(part));
        QVERIFY(QFile::exists(modelPath(QStringLiteral("model.json"))));
        QFile installed(modelPath());
        QVERIFY(installed.open(QIODevice::ReadOnly));
        QCOMPARE(installed.readAll(), QByteArrayLiteral("MOCKMODEL"));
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
