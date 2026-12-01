#include "ai/AiJobManager.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QJsonObject>
#include <QPair>
#include <QSignalSpy>
#include <QtTest>

#include <optional>
#include <utility>

using lightning::ai::AiJobManager;
using lightning::ai::AiRuntime;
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
        const quint64 id = ++m_nextRequest;
        emit helloFinished(id, true, QJsonObject{{QStringLiteral("protocol"), 1}});
        return id;
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &, Capability, int) override { return 0; }
    quint64 loadModels(const QStringList &paths, Capability, int) override
    {
        ++loads;
        loadedSets.append(paths);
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
        if (emitOnCancel)
            finish(jobId, ErrorCode::Cancelled);
    }
    void shutdown() override {}

    void finish(quint64 jobId, ErrorCode error = ErrorCode::None)
    {
        JobResult result;
        result.jobId = jobId;
        result.error = error;
        emit jobFinished(result);
    }

    QList<QPair<quint64, JobRequest>> runs;
    QList<quint64> cancels;
    QList<QStringList> loadedSets;
    int loads = 0;
    bool emitOnCancel = false;

private:
    quint64 m_nextLoad = 0;
    quint64 m_nextRequest = 0;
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

namespace {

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

    const quint64 id = manager.submit(
        makeRequest(Capability::Transcription, QStringLiteral("!r:example.org"),
                    {QStringLiteral("$e")}));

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

    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$e")}));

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

    manager.submit(makeRequest(Capability::Transcription,
                               QStringLiteral("!r:example.org"),
                               {QStringLiteral("$e")}));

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

QTEST_GUILESS_MAIN(AiJobManagerTest)
#include "AiJobManagerTest.moc"
