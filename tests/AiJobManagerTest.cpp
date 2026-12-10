#include "ai/AiJobManager.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QFileInfo>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QSignalSpy>
#include <QtTest>

#include <optional>
#include <utility>

using lightning::ai::AiJobManager;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeClient;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::EngineInfo;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

class AiFakeRuntime : public AiRuntime
{
    Q_OBJECT

public:
    using AiRuntime::AiRuntime;

    quint64 hello() override
    {
        const quint64 request = ++m_nextHelloRequest;
        emit helloFinished(request, true, QJsonObject{{QStringLiteral("protocol"), 1}});
        return request;
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &modelPath, Capability capability, int threads) override
    {
        return loadModels({modelPath}, capability, threads);
    }
    quint64 loadModels(const QStringList &modelPaths, Capability, int) override
    {
        ++loadCalls;
        for (const QString &path : modelPaths)
            loadPaths.append(path);
        const quint64 id = ++m_nextLoadId;
        if (!autoLoad) {
            pendingLoads.append(qMakePair(id, modelPaths.value(0)));
            return id;
        }
        if (loadOk)
            m_loadedModel = modelPaths.value(0);
        else
            m_loadedModel.clear();
        emit loadFinished(id, loadOk, loadError);
        return id;
    }
    void run(quint64 jobId, const JobRequest &request) override
    {
        runs.append(qMakePair(jobId, request));
    }
    void cancel(quint64 jobId) override
    {
        cancels.append(jobId);
        if (emitOnCancel)
            finish(jobId, ErrorCode::Cancelled);
    }
    void shutdown() override {}
    QString loadedModel() const override { return m_loadedModel; }
    bool isRunning() const override { return running; }

    void finish(quint64 jobId, ErrorCode error = ErrorCode::None)
    {
        JobResult result;
        result.jobId = jobId;
        result.error = error;
        if (error == ErrorCode::None)
            result.text = QStringLiteral("ok");
        emit jobFinished(result);
    }

    void emitPartial(quint64 jobId, const QString &text)
    {
        emit jobPartial(jobId, text);
    }

    void completeLastLoad(bool ok = true, const QString &errorId = {})
    {
        if (pendingLoads.isEmpty())
            return;
        const auto pending = pendingLoads.takeFirst();
        if (ok)
            m_loadedModel = pending.second;
        else
            m_loadedModel.clear();
        emit loadFinished(pending.first, ok, errorId);
    }

    void forgetLoadedModel() { m_loadedModel.clear(); }

    void simulateExit()
    {
        forgetLoadedModel();
        emit exited();
    }

    QList<QPair<quint64, JobRequest>> runs;
    QList<quint64> cancels;
    QStringList loadPaths;
    int loadCalls = 0;
    bool autoLoad = true;
    bool loadOk = true;
    QString loadError;
    bool emitOnCancel = false;
    bool running = false;

private:
    QString m_loadedModel;
    quint64 m_nextLoadId = 0;
    quint64 m_nextHelloRequest = 0;
    QList<QPair<quint64, QString>> pendingLoads;
};

class AiFakeFactory : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        ++calls;
        return &runtime;
    }

    AiFakeRuntime runtime;
    int calls = 0;
};

class AiOwnedFakeFactory : public AiRuntimeFactory
{
public:
    ~AiOwnedFakeFactory() override { delete runtime; }

    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        ++calls;
        return runtime;
    }

    AiFakeRuntime *runtime = new AiFakeRuntime;
    int calls = 0;
};

class AiSequenceFactory : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        const int index = qMin(calls, int(sequence.size()) - 1);
        ++calls;
        return sequence.value(qMax(0, index));
    }

    QList<AiFakeRuntime *> sequence;
    int calls = 0;
};

class AiClientFactory : public AiRuntimeFactory
{
public:
    explicit AiClientFactory(AiRuntime *runtime) : m_runtime(runtime) {}

    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        ++calls;
        return m_runtime;
    }

    AiRuntime *m_runtime = nullptr;
    int calls = 0;
};

namespace {

QString mockRuntimePath()
{
    return QString::fromUtf8(AI_MOCK_RUNTIME);
}

JobRequest makeRequest(Capability capability, const QString &roomId,
                       const QStringList &eventIds)
{
    JobRequest request;
    request.capability = capability;
    request.source.accountId = QStringLiteral("@tester:example.org");
    request.source.sessionGeneration = 1;
    request.source.roomId = roomId;
    request.source.eventIds = eventIds;
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
    request.payload = QByteArray(64, '\0');
    return request;
}

JobRequest makeRequest(Capability capability)
{
    return makeRequest(capability, QStringLiteral("!r:example.org"),
                       {QStringLiteral("$e")});
}

std::optional<std::pair<EngineInfo, QString>> resolved(Capability capability)
{
    EngineInfo info;
    info.id = QStringLiteral("mock");
    info.path = QStringLiteral("/runtimes/lightning-ai-mock");
    info.version = QStringLiteral("1.0.0");
    info.installed = true;
    info.capabilities = {capability};
    return std::make_pair(info, QStringLiteral("/models/mock"));
}

JobResult takeResult(QSignalSpy &spy)
{
    const QList<QVariant> arguments = spy.takeFirst();
    return arguments.at(0).value<JobResult>();
}

} // namespace

class AiJobManagerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void disabledCapabilityNeverAsksTheFactory();
    void missingRuntimeIsRuntimeMissing();
    void missingModelIsModelMissing();
    void oneInFlightPerRuntimeAndQueueLimit();
    void dictationJumpsTheQueue();
    void invalidateEventCancelsRunningAndDropsQueued();
    void cancelAllEmptiesEverything();
    void loadsTheModelBeforeTheFirstRun();
    void cancelledLoadCannotSettleTheNextJob();
    void cancelledModelSwitchInvalidatesThePreviousLoad();
    void loadFailureFinishesTheJob();
    void loadTimeoutClearsLoadingAndRetries();
    void reloadsAfterTheProcessExits();
    void reloadsWhenTheRuntimeNoLongerHasTheModel();
    void exitedWhileStoppingClearsTheLoadedModel();
    void reloadsAfterShutdownBeforeTheProcessExits();
    void switchingModelReloads();
    void lateSuccessAfterInvalidationIsFenced();
    void latePartialAndSuccessAfterCancelAreFenced();
    void queuedWorkSurvivesRuntimeReplacement();
    void queuedWorkSurvivesAFactoryReplacement();
    void lateTerminalFromAReplacedRuntimeIsDropped();
    void destroyedRuntimeFailsItsJobs();
    void cancelledJobHoldsRuntimeUntilTerminal();
};

void AiJobManagerTest::initTestCase()
{
    qRegisterMetaType<JobResult>("lightning::ai::JobResult");
}

void AiJobManagerTest::disabledCapabilityNeverAsksTheFactory()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 id = manager.submit(makeRequest(Capability::Transcription));

    QCOMPARE(id, quint64(1));
    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::FeatureDisabled);
    QCOMPARE(factory.calls, 0);
    QVERIFY(factory.runtime.runs.isEmpty());
}

void AiJobManagerTest::missingRuntimeIsRuntimeMissing()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, [](Capability) {
        return std::optional<std::pair<EngineInfo, QString>>{};
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    manager.submit(makeRequest(Capability::Transcription));

    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::RuntimeMissing);
    QCOMPARE(factory.calls, 0);
}

void AiJobManagerTest::missingModelIsModelMissing()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, [](Capability capability) {
        EngineInfo info;
        info.id = QStringLiteral("mock");
        info.path = QStringLiteral("/runtimes/lightning-ai-mock");
        info.installed = true;
        info.capabilities = {capability};
        return std::make_optional(std::make_pair(info, QString()));
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    manager.submit(makeRequest(Capability::Transcription));

    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::ModelMissing);
    QCOMPARE(factory.calls, 0);
}

void AiJobManagerTest::oneInFlightPerRuntimeAndQueueLimit()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    QList<quint64> ids;
    for (int i = 0; i < 6; ++i) {
        ids.append(manager.submit(makeRequest(
            Capability::Transcription, QStringLiteral("!r:example.org"),
            {QStringLiteral("$e%1").arg(i)})));
    }

    QCOMPARE(factory.runtime.runs.size(), 1);
    QCOMPARE(manager.queuedCount(Capability::Transcription), 4);
    QCOMPARE(factory.calls, 5);
    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::Busy);
    QVERIFY(manager.isRunning(ids.at(0)));
    QVERIFY(!manager.isRunning(ids.at(1)));
}

void AiJobManagerTest::cancelledJobHoldsRuntimeUntilTerminal()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);
    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(manager.isAdmitted(first));
    manager.cancel(first);
    const quint64 second = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.runs.size(), 1);
    QVERIFY(!manager.isAdmitted(first));
    QVERIFY(!manager.isRunning(second));
    factory.runtime.finish(first);
    QCOMPARE(finished.count(), 1);
    const JobResult cancelled = takeResult(finished);
    QCOMPARE(cancelled.error, ErrorCode::Cancelled);
    QVERIFY(cancelled.text.isEmpty());
    QCOMPARE(factory.runtime.runs.size(), 2);
    QVERIFY(manager.isAdmitted(second));
}

void AiJobManagerTest::dictationJumpsTheQueue()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    manager.setCapabilityEnabled(Capability::Dictation, true);

    const quint64 transcription =
        manager.submit(makeRequest(Capability::Transcription,
                                   QStringLiteral("!r:example.org"),
                                   {QStringLiteral("$t")}));
    const quint64 dictation =
        manager.submit(makeRequest(Capability::Dictation,
                                   QStringLiteral("!r:example.org"),
                                   {QStringLiteral("$d")}));
    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$t2")}));

    QCOMPARE(factory.runtime.runs.size(), 1);
    factory.runtime.finish(transcription);
    QCOMPARE(factory.runtime.runs.size(), 2);
    QCOMPARE(factory.runtime.runs.at(1).first, dictation);
    QVERIFY(factory.runtime.runs.at(1).second.capability == Capability::Dictation);
    QCOMPARE(manager.queuedCount(Capability::Transcription), 1);
}

void AiJobManagerTest::invalidateEventCancelsRunningAndDropsQueued()
{
    AiFakeFactory factory;
    factory.runtime.emitOnCancel = true;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 running =
        manager.submit(makeRequest(Capability::Transcription,
                                   QStringLiteral("!r:example.org"),
                                   {QStringLiteral("$e1")}));
    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$e1")}));
    const quint64 other =
        manager.submit(makeRequest(Capability::Transcription,
                                   QStringLiteral("!r:example.org"),
                                   {QStringLiteral("$e2")}));

    manager.invalidateEvent(QStringLiteral("!r:example.org"),
                            QStringLiteral("$e1"));

    QCOMPARE(factory.runtime.cancels, QList<quint64>{running});
    QCOMPARE(finished.count(), 2);
    QVERIFY(manager.isRunning(other));
    QCOMPARE(manager.queuedCount(Capability::Transcription), 0);
}

void AiJobManagerTest::cancelAllEmptiesEverything()
{
    AiFakeFactory factory;
    factory.runtime.emitOnCancel = true;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 running =
        manager.submit(makeRequest(Capability::Transcription,
                                   QStringLiteral("!r:example.org"),
                                   {QStringLiteral("$a")}));
    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$b")}));
    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$c")}));

    manager.cancelAll();

    QCOMPARE(finished.count(), 3);
    QCOMPARE(manager.queuedCount(Capability::Transcription), 0);
    QVERIFY(!manager.isRunning(running));
    QVERIFY(factory.runtime.cancels.contains(running));
}

void AiJobManagerTest::loadsTheModelBeforeTheFirstRun()
{
    AiFakeFactory factory;
    factory.runtime.autoLoad = false;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);

    const quint64 id = manager.submit(makeRequest(Capability::Transcription));

    QCOMPARE(factory.runtime.loadCalls, 1);
    QCOMPARE(factory.runtime.loadPaths.first(), QStringLiteral("/models/mock"));
    QVERIFY(factory.runtime.runs.isEmpty());
    QVERIFY(!manager.isRunning(id));

    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.runs.size(), 1);
    QVERIFY(manager.isRunning(id));
}

void AiJobManagerTest::cancelledLoadCannotSettleTheNextJob()
{
    AiFakeFactory factory;
    factory.runtime.autoLoad = false;
    QString model = QStringLiteral("/models/a");
    AiJobManager manager(&factory, [&model](Capability capability) {
        auto selection = resolved(capability);
        selection->second = model;
        return selection;
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    manager.cancel(first);
    QCOMPARE(finished.count(), 1);
    const JobResult cancelled = takeResult(finished);
    QCOMPARE(cancelled.jobId, first);
    QVERIFY(cancelled.error == ErrorCode::Cancelled);

    model = QStringLiteral("/models/b");
    const quint64 second = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, 1);
    QVERIFY(factory.runtime.runs.isEmpty());

    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.loadCalls, 2);
    QCOMPARE(factory.runtime.loadPaths.last(), model);
    QVERIFY(factory.runtime.runs.isEmpty());
    QCOMPARE(finished.count(), 0);

    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.loadedModel(), model);
    QCOMPARE(factory.runtime.runs.size(), 1);
    QCOMPARE(factory.runtime.runs.first().first, second);
    QVERIFY(manager.isRunning(second));
}

void AiJobManagerTest::cancelledModelSwitchInvalidatesThePreviousLoad()
{
    AiFakeFactory factory;
    QString model = QStringLiteral("/models/a");
    AiJobManager manager(&factory, [&model](Capability capability) {
        auto selection = resolved(capability);
        selection->second = model;
        return selection;
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);
    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    factory.runtime.finish(first);
    QCOMPARE(factory.runtime.runs.size(), 1);

    factory.runtime.autoLoad = false;
    model = QStringLiteral("/models/b");
    const quint64 switching = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, 2);
    manager.cancel(switching);
    model = QStringLiteral("/models/a");
    const quint64 next = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.runs.size(), 1);
    QCOMPARE(factory.runtime.loadCalls, 2);

    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.loadCalls, 3);
    QCOMPARE(factory.runtime.loadPaths.last(), model);
    QCOMPARE(factory.runtime.runs.size(), 1);
    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.loadedModel(), model);
    QCOMPARE(factory.runtime.runs.size(), 2);
    QCOMPARE(factory.runtime.runs.last().first, next);
}

void AiJobManagerTest::loadFailureFinishesTheJob()
{
    AiFakeFactory factory;
    factory.runtime.loadOk = false;
    factory.runtime.loadError = QStringLiteral("model_missing");
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    manager.submit(makeRequest(Capability::Transcription));

    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::ModelMissing);
    QVERIFY(factory.runtime.runs.isEmpty());
}

void AiJobManagerTest::loadTimeoutClearsLoadingAndRetries()
{
    AiFakeFactory factory;
    factory.runtime.loadOk = false;
    factory.runtime.loadError = QStringLiteral("timeout");
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::Timeout);
    QVERIFY(factory.runtime.runs.isEmpty());

    factory.runtime.loadOk = true;
    manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, 2);
    QCOMPARE(factory.runtime.runs.size(), 1);
}

void AiJobManagerTest::reloadsAfterTheProcessExits()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);

    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, 1);
    QCOMPARE(factory.runtime.runs.size(), 1);
    factory.runtime.finish(first);
    factory.runtime.simulateExit();

    manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, 2);
    QCOMPARE(factory.runtime.runs.size(), 2);
}

void AiJobManagerTest::exitedWhileStoppingClearsTheLoadedModel()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.runs.size(), 1);
    factory.runtime.finish(first);
    QCOMPARE(finished.count(), 1);
    factory.runtime.autoLoad = false;

    factory.runtime.running = true;
    factory.runtime.simulateExit();
    const int loadsBeforeReplacement = factory.runtime.loadCalls;
    const int runsBeforeReplacement = factory.runtime.runs.size();
    const quint64 second = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, loadsBeforeReplacement + 1);
    QCOMPARE(factory.runtime.runs.size(), runsBeforeReplacement);
    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.runs.size(), runsBeforeReplacement + 1);
    QCOMPARE(factory.runtime.runs.last().first, second);

    factory.runtime.running = false;
    factory.runtime.simulateExit();
    const int loadsBeforeRespawn = factory.runtime.loadCalls;
    const quint64 third = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, loadsBeforeRespawn + 1);
    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.runs.last().first, third);
}

void AiJobManagerTest::reloadsAfterShutdownBeforeTheProcessExits()
{
    const QString runtimePath = mockRuntimePath();
    const QFileInfo runtimeFile(runtimePath);
    if (!runtimeFile.exists())
        QSKIP("mock AI runtime is not built");

    AiRuntimeClient client(runtimePath);
    AiClientFactory factory(&client);
    AiJobManager manager(&factory, [runtimePath](Capability capability) {
        EngineInfo info;
        info.id = QStringLiteral("mock");
        info.path = runtimePath;
        info.installed = true;
        info.capabilities = { capability };
        return std::make_optional(
            std::make_pair(info, QStringLiteral("/models/a")));
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);
    QSignalSpy loaded(&client, &AiRuntime::loadFinished);

    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(finished.wait(20000));
    QCOMPARE(takeResult(finished).jobId, first);
    const int loadsAfterFirst = loaded.count();

    client.shutdown();
    const quint64 second = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(finished.wait(30000));
    const JobResult secondResult = takeResult(finished);
    QCOMPARE(secondResult.jobId, second);
    QVERIFY(secondResult.error == ErrorCode::None);
    QVERIFY(loaded.count() > loadsAfterFirst);

    client.shutdown();
    const int loadsAfterSecond = loaded.count();
    const quint64 third = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(finished.wait(30000));
    const JobResult thirdResult = takeResult(finished);
    QCOMPARE(thirdResult.jobId, third);
    QVERIFY(thirdResult.error == ErrorCode::None);
    QVERIFY(loaded.count() > loadsAfterSecond);
}

void AiJobManagerTest::reloadsWhenTheRuntimeNoLongerHasTheModel()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);

    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    factory.runtime.finish(first);
    factory.runtime.forgetLoadedModel();
    factory.runtime.autoLoad = false;

    const quint64 second = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadCalls, 2);
    QCOMPARE(factory.runtime.runs.size(), 1);
    factory.runtime.completeLastLoad();
    QCOMPARE(factory.runtime.runs.size(), 2);
    QCOMPARE(factory.runtime.runs.last().first, second);
}

void AiJobManagerTest::switchingModelReloads()
{
    AiFakeFactory factory;
    QString model = QStringLiteral("/models/a");
    AiJobManager manager(&factory, [&model](Capability capability) {
        EngineInfo info;
        info.id = QStringLiteral("mock");
        info.path = QStringLiteral("/runtimes/lightning-ai-mock");
        info.installed = true;
        info.capabilities = {capability};
        return std::make_optional(std::make_pair(info, model));
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);

    QSignalSpy finished(&manager, &AiJobManager::jobFinished);
    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(factory.runtime.loadPaths.last(), QStringLiteral("/models/a"));
    factory.runtime.finish(first);
    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::None);

    model = QStringLiteral("/models/b");
    factory.runtime.loadOk = false;
    factory.runtime.loadError = QStringLiteral("model_missing");
    manager.submit(makeRequest(Capability::Transcription));
    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::ModelMissing);
    QCOMPARE(factory.runtime.loadCalls, 2);
    QCOMPARE(factory.runtime.runs.size(), 1);

    model = QStringLiteral("/models/a");
    factory.runtime.loadOk = true;
    manager.submit(makeRequest(Capability::Transcription));

    QCOMPARE(factory.runtime.loadCalls, 3);
    QCOMPARE(factory.runtime.loadPaths.last(), QStringLiteral("/models/a"));
    QCOMPARE(factory.runtime.runs.size(), 2);
}

void AiJobManagerTest::lateSuccessAfterInvalidationIsFenced()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);
    QSignalSpy partial(&manager, &AiJobManager::jobPartial);

    const quint64 id = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(manager.isRunning(id));

    manager.invalidateEvent(QStringLiteral("!r:example.org"), QStringLiteral("$e"));
    factory.runtime.emitPartial(id, QStringLiteral("late"));
    factory.runtime.finish(id);

    QCOMPARE(partial.count(), 0);
    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QVERIFY(result.error == ErrorCode::Cancelled);
    QVERIFY(result.text.isEmpty());
}

void AiJobManagerTest::latePartialAndSuccessAfterCancelAreFenced()
{
    AiFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);
    QSignalSpy partial(&manager, &AiJobManager::jobPartial);

    const quint64 id = manager.submit(makeRequest(Capability::Transcription));
    manager.cancel(id);
    factory.runtime.emitPartial(id, QStringLiteral("late"));
    factory.runtime.finish(id);

    QCOMPARE(partial.count(), 0);
    QCOMPARE(finished.count(), 1);
    QVERIFY(takeResult(finished).error == ErrorCode::Cancelled);
}

void AiJobManagerTest::queuedWorkSurvivesRuntimeReplacement()
{
    AiFakeRuntime firstRuntime;
    AiFakeRuntime replacementRuntime;
    AiSequenceFactory factory;
    factory.sequence = {&firstRuntime, &firstRuntime, &replacementRuntime};

    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);

    const quint64 running = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$one")}));
    const quint64 queued = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$two")}));
    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$three")}));

    QCOMPARE(firstRuntime.runs.size(), 1);
    QCOMPARE(replacementRuntime.runs.size(), 1);
    QVERIFY(manager.isRunning(running));
    QVERIFY(manager.isRunning(queued) == false);
    QCOMPARE(manager.queuedCount(Capability::Transcription), 1);

    firstRuntime.finish(running);
    QCOMPARE(firstRuntime.runs.size(), 2);
    QCOMPARE(firstRuntime.runs.at(1).first, queued);
}

void AiJobManagerTest::queuedWorkSurvivesAFactoryReplacement()
{
    const QFileInfo mock(QString::fromUtf8(AI_MOCK_RUNTIME));
    const QString alternatePath =
        mock.absolutePath() + QStringLiteral("/./") + mock.fileName();
    QVERIFY(alternatePath != mockRuntimePath());
    QString enginePath = mockRuntimePath();

    lightning::ai::ProcessRuntimeFactory runtimes;
    AiJobManager manager(&runtimes, [&enginePath](Capability capability) {
        EngineInfo info;
        info.id = QStringLiteral("mock");
        info.path = enginePath;
        info.installed = true;
        info.capabilities = {capability};
        return std::make_optional(
            std::make_pair(info, QStringLiteral("/models/mock")));
    });
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 first = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$one")}));
    const quint64 second = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$two")}));

    enginePath = alternatePath;
    const quint64 third = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$three")}));

    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 3, 30000);

    QSet<quint64> ids;
    for (int i = 0; i < finished.count(); ++i) {
        const JobResult result = finished.at(i).at(0).value<JobResult>();
        QVERIFY(result.error == ErrorCode::None);
        ids.insert(result.jobId);
    }
    QVERIFY(ids.contains(first));
    QVERIFY(ids.contains(second));
    QVERIFY(ids.contains(third));
}

void AiJobManagerTest::lateTerminalFromAReplacedRuntimeIsDropped()
{
    AiFakeRuntime firstRuntime;
    AiFakeRuntime replacementRuntime;
    AiSequenceFactory factory;
    factory.sequence = {&firstRuntime, &replacementRuntime};

    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 first = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(manager.isRunning(first));
    const quint64 second = manager.submit(makeRequest(Capability::Transcription));
    QVERIFY(manager.isRunning(second));
    QCOMPARE(firstRuntime.runs.size(), 1);
    QCOMPARE(replacementRuntime.runs.size(), 1);

    firstRuntime.finish(second);
    QCOMPARE(finished.count(), 0);
    QVERIFY(manager.isRunning(second));

    replacementRuntime.finish(second);
    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QCOMPARE(result.jobId, second);
    QVERIFY(result.error == ErrorCode::None);

    firstRuntime.finish(first);
}

void AiJobManagerTest::destroyedRuntimeFailsItsJobs()
{
    AiOwnedFakeFactory factory;
    AiJobManager manager(&factory, resolved);
    manager.setCapabilityEnabled(Capability::Transcription, true);
    QSignalSpy finished(&manager, &AiJobManager::jobFinished);

    const quint64 running = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$one")}));
    const quint64 queued = manager.submit(makeRequest(
        Capability::Transcription, QStringLiteral("!r:example.org"),
        {QStringLiteral("$two")}));

    QVERIFY(manager.isRunning(running));
    QCOMPARE(manager.queuedCount(Capability::Transcription), 1);

    delete factory.runtime;
    factory.runtime = nullptr;

    QCOMPARE(finished.count(), 2);
    QSet<quint64> ids;
    for (int i = 0; i < finished.count(); ++i) {
        const JobResult result = finished.at(i).at(0).value<JobResult>();
        QVERIFY(result.error == ErrorCode::RuntimeCrashed);
        ids.insert(result.jobId);
    }
    QVERIFY(ids.contains(running));
    QVERIFY(ids.contains(queued));
    QCOMPARE(manager.queuedCount(Capability::Transcription), 0);
    QVERIFY(!manager.isRunning(running));
}

QTEST_GUILESS_MAIN(AiJobManagerTest)
#include "AiJobManagerTest.moc"
