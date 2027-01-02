#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QVariantMap>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest>

#include <memory>

using lightning::ai::AiController;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;
using lightning::ai::JobSource;
using lightning::ai::SourcePreparer;

namespace {

class FakeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    QJsonObject helloValue(const QStringList &capabilities = {}) const
    {
        QJsonArray caps;
        const QStringList listed = capabilities.isEmpty()
            ? QStringList{ QStringLiteral("transcription"), QStringLiteral("ocr"),
                           QStringLiteral("translation"), QStringLiteral("dictation"),
                           QStringLiteral("summarization") }
            : capabilities;
        for (const QString &id : listed)
            caps.append(id);
        return QJsonObject{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), engineId },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"), caps },
            { QStringLiteral("modelFormats"),
              QJsonArray::fromStringList(formats) },
        };
    }

    quint64 hello() override
    {
        ++helloCalls;
        lastHelloId = ++m_nextRequest;
        if (!holdHello)
            emit helloFinished(lastHelloId, true, helloValue());
        return lastHelloId;
    }

    void completeHello(bool ok = true, const QStringList &capabilities = {})
    {
        holdHello = false;
        emit helloFinished(lastHelloId, ok,
                           ok ? helloValue(capabilities) : QJsonObject{});
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &modelPath, Capability capability, int threads) override
    {
        return loadModels({ modelPath }, capability, threads);
    }
    quint64 loadModels(const QStringList &paths, Capability, int) override
    {
        ++loads;
        loadedSets.append(paths);
        const quint64 id = ++m_nextLoad;
        m_loadedModel = loadOk ? paths.value(0) : QString();
        emit loadFinished(id, loadOk, loadError);
        return id;
    }
    void run(quint64 jobId, const JobRequest &request) override
    {
        runs.append(request);
        requests.insert(jobId, request);
        pending.append(jobId);
        if (autoFinish)
            finishNext();
    }
    void cancel(quint64 jobId) override
    {
        cancels.append(jobId);
        if (finishOnCancel) {
            pending.removeAll(jobId);
            JobResult result;
            result.jobId = jobId;
            result.error = ErrorCode::Cancelled;
            emit jobFinished(result);
        }
    }
    void shutdown() override { m_loadedModel.clear(); }
    QString loadedModel() const override { return m_loadedModel; }

    void finishNext(ErrorCode error = ErrorCode::None)
    {
        if (pending.isEmpty())
            return;
        const quint64 id = pending.takeFirst();
        const JobRequest request = requests.take(id);
        JobResult result;
        result.jobId = id;
        result.capability = request.capability;
        result.error = error;
        result.text = QStringLiteral("mock transcript");
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");
        result.source = request.source;
        result.extra.insert(QStringLiteral("loaded"),
                            request.params.value(QStringLiteral("models")));
        emit jobFinished(result);
    }

    void resetState()
    {
        runs.clear();
        pending.clear();
        cancels.clear();
        requests.clear();
        autoFinish = false;
        finishOnCancel = false;
        holdHello = false;
        helloCalls = 0;
        lastHelloId = 0;
        engineId = QStringLiteral("mock");
        formats = { QStringLiteral("mock") };
        loads = 0;
        loadedSets.clear();
        m_loadedModel.clear();
        loadOk = true;
        loadError.clear();
    }

    QList<JobRequest> runs;
    QList<quint64> pending;
    QList<quint64> cancels;
    QHash<quint64, JobRequest> requests;
    QList<QStringList> loadedSets;
    bool autoFinish = false;
    bool finishOnCancel = false;
    bool loadOk = true;
    QString loadError;
    int loads = 0;
    int helloCalls = 0;
    bool holdHello = false;
    QString engineId = QStringLiteral("mock");
    QStringList formats = { QStringLiteral("mock") };
    quint64 lastHelloId = 0;
    QString m_loadedModel;
    quint64 m_nextLoad = 0;
    quint64 m_nextRequest = 0;
};

class FakeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &engineId, const QString &) override
    {
        ++calls;
        runtime.engineId = engineId;
        return refuse ? nullptr : &runtime;
    }
    void shutdownEngine(const QString &engineId) override
    {
        shutdowns.append(engineId);
    }

    FakeRuntime runtime;
    int calls = 0;
    bool refuse = false;
    QStringList shutdowns;
};

class TestPreparer final : public SourcePreparer
{
public:
    explicit TestPreparer(Capability capability)
        : m_capability(capability)
    {
    }

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        JobRequest request;
        request.capability = m_capability;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.source.contentHash = QByteArrayLiteral("hash");
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        request.params = QJsonObject::fromVariantMap(params);
        done(request, ErrorCode::None);
    }

private:
    Capability m_capability;
};

class DelayedPreparer final : public SourcePreparer
{
public:
    using Done = std::function<void(std::optional<JobRequest>, ErrorCode)>;

    explicit DelayedPreparer(Capability capability)
        : m_capability(capability)
    {
    }

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params, Done done) override
    {
        m_roomId = roomId;
        m_eventId = eventId;
        m_tags.append(params.value(QStringLiteral("tag")).toString());
        m_callbacks.append(std::move(done));
    }

    void resolve(int index)
    {
        if (index < 0 || index >= m_callbacks.size())
            return;
        JobRequest request;
        request.capability = m_capability;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = m_roomId;
        request.source.eventIds = { m_eventId };
        request.source.contentHash = QByteArrayLiteral("hash");
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        request.params.insert(QStringLiteral("tag"), m_tags.value(index));
        auto callback = m_callbacks.takeAt(index);
        m_tags.removeAt(index);
        callback(request, ErrorCode::None);
    }

    QList<Done> m_callbacks;
    QStringList m_tags;

private:
    Capability m_capability;
    QString m_roomId;
    QString m_eventId;
};

}

class AiControllerTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_runtimeDir;
    FakeFactory m_factory;
    std::unique_ptr<AiController> m_controller;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeModel(const QString &id, Capability capability,
                    const QString &engine = QStringLiteral("mock"),
                    const QString &minEngineVersion = {})
    {
        const QString dir = storeRoot() + QLatin1Char('/') + engine + QLatin1Char('/') + id;
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        QJsonObject record{
            { QStringLiteral("id"), id },
            { QStringLiteral("engine"), engine },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), id },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ lightning::ai::capabilityId(capability) } },
            { QStringLiteral("languages"), QJsonArray{ QStringLiteral("en") } },
            { QStringLiteral("minEngineVersion"), minEngineVersion },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                        QStringLiteral("model.bin") },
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
        if (!runtime.exists()) {
            QVERIFY(runtime.open(QIODevice::WriteOnly));
            runtime.write("#!/bin/sh\n");
            runtime.close();
        }
        m_controller = std::make_unique<AiController>(nullptr, &m_factory);
        m_controller->engineRegistry()->setSearchDirectoriesForTest(
            { m_runtimeDir.path() });
    }

    void enable(Capability capability)
    {
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(
            lightning::ai::capabilityId(capability), true);
        m_controller->setLabsVisible(true);
    }

    QVariantMap result(const QString &eventId, const char *capability) const
    {
        return m_controller->result(eventId, QString::fromLatin1(capability));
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

    void cleanup()
    {
        m_controller.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
        m_factory.calls = 0;
        m_factory.refuse = false;
        m_factory.shutdowns.clear();
        m_factory.runtime.resetState();
    }

    void disabledControllerTouchesNothing()
    {
        makeController();
        const int before = m_controller->spawnCountForTest();
        QCOMPARE(m_controller->availability(QStringLiteral("transcription")),
                 QStringLiteral("disabled"));
        QVERIFY(!m_controller->canRun(QStringLiteral("transcription"),
                                      QStringLiteral("!r:example.org"),
                                      QStringLiteral("$e")));
        QCOMPARE(int(m_controller->models(QStringLiteral("transcription")).size()), 0);
        QCOMPARE(int(m_controller->engines(QStringLiteral("transcription")).size()), 0);
        m_controller->selectedModels(QStringLiteral("ocr"));
        m_controller->maxSelectedModels(QStringLiteral("ocr"));
        m_controller->result(QStringLiteral("$e"), QStringLiteral("ocr"));
        m_controller->modelProgress(QStringLiteral("mock"));
        m_controller->setLabsVisible(true);
        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_controller->spawnCountForTest(), before);
    }

    void runGoesQueuedRunningDoneAndBumpsRevision()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));

        const int revision = m_controller->revision();
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$e"));
        QCOMPARE(result(QStringLiteral("$e"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("queued"));
        QTRY_COMPARE(result(QStringLiteral("$e"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("running"));
        QCOMPARE(int(m_factory.runtime.runs.size()), 1);
        m_factory.runtime.finishNext();
        QTRY_COMPARE(result(QStringLiteral("$e"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(result(QStringLiteral("$e"), "transcription")
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("mock transcript"));
        QVERIFY(m_controller->revision() > revision);
    }

    void accountChangeDropsTheLateResult()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$late"));
        QTRY_COMPARE(result(QStringLiteral("$late"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("running"));
        m_controller->accountChanged();
        m_factory.runtime.finishNext();
        QTest::qWait(50);
        QCOMPARE(result(QStringLiteral("$late"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
    }

    void discardRemovesOnlyItsCapabilityResult()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        writeModel(QStringLiteral("mock-b"), Capability::Ocr);
        makeController();
        enable(Capability::Transcription);
        m_controller->setCapabilityEnabled(QStringLiteral("ocr"), true);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->selectModel(QStringLiteral("ocr"), QStringLiteral("mock-b"));
        m_factory.runtime.autoFinish = true;
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));
        m_controller->registerPreparer(
            Capability::Ocr, std::make_unique<TestPreparer>(Capability::Ocr));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$both"));
        m_controller->runForEvent(QStringLiteral("ocr"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$both"));
        QTRY_COMPARE(result(QStringLiteral("$both"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QTRY_COMPARE(result(QStringLiteral("$both"), "ocr")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        m_controller->discard(QStringLiteral("$both"), QStringLiteral("ocr"));
        QCOMPARE(result(QStringLiteral("$both"), "ocr")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
        QCOMPARE(result(QStringLiteral("$both"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("done"));
    }

    void redactionRemovesTheResult()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$redacted"));
        QTRY_COMPARE(result(QStringLiteral("$redacted"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("running"));
        m_factory.runtime.finishNext();
        QTRY_COMPARE(result(QStringLiteral("$redacted"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));

        m_controller->invalidateSource(QStringLiteral("!r:example.org"),
                                       QStringLiteral("$redacted"), true);
        QCOMPARE(result(QStringLiteral("$redacted"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
    }

    void editMarksTheSourceChanged()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$edited"));
        QTRY_COMPARE(result(QStringLiteral("$edited"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("running"));
        m_factory.runtime.finishNext();
        QTRY_COMPARE(result(QStringLiteral("$edited"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));

        m_controller->invalidateSource(QStringLiteral("!r:example.org"),
                                       QStringLiteral("$edited"), false);
        const QVariantMap map = result(QStringLiteral("$edited"), "transcription");
        QCOMPARE(map.value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QCOMPARE(map.value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
    }

    void unknownModelInSettingsIsModelMissing()
    {
        makeController();
        enable(Capability::Transcription);
        m_controller->settings()->setModel(Capability::Transcription,
                                           QStringLiteral("removed-model"));
        QCOMPARE(m_controller->availability(QStringLiteral("transcription")),
                 QStringLiteral("model_missing"));
    }

    void modelIdsOverrideLoadsEveryPath()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Ocr);
        writeModel(QStringLiteral("mock-b"), Capability::Ocr);
        makeController();
        enable(Capability::Ocr);
        m_factory.runtime.autoFinish = true;
        m_controller->registerPreparer(
            Capability::Ocr, std::make_unique<TestPreparer>(Capability::Ocr));

        QVariantMap params;
        params.insert(QStringLiteral("modelIds"),
                      QStringList{ QStringLiteral("mock-a"), QStringLiteral("mock-b") });
        m_controller->runForEvent(QStringLiteral("ocr"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$ocr"), params);
        QTRY_COMPARE(result(QStringLiteral("$ocr"), "ocr")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(m_factory.runtime.loads, 1);
        QCOMPARE(int(m_factory.runtime.loadedSets.size()), 1);
        QCOMPARE(int(m_factory.runtime.loadedSets.first().size()), 2);
        const QString first = m_factory.runtime.loadedSets.first().value(0);
        const QString second = m_factory.runtime.loadedSets.first().value(1);
        QVERIFY(first.endsWith(QStringLiteral("mock-a/model.bin")));
        QVERIFY(second.endsWith(QStringLiteral("mock-b/model.bin")));

        m_controller->runForEvent(QStringLiteral("ocr"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$ocr"), params);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 2);
        QCOMPARE(m_factory.runtime.loads, 1);

        QVariantMap changed;
        changed.insert(QStringLiteral("modelIds"),
                       QStringList{ QStringLiteral("mock-a") });
        m_controller->runForEvent(QStringLiteral("ocr"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$ocr"), changed);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 3);
        QCOMPARE(m_factory.runtime.loads, 2);
    }

    void submitKeepsItsResultForKeyedReadback()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;
        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = QStringLiteral("!r:example.org");
        request.source.eventIds = { QStringLiteral("$submit") };
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

        const quint64 jobId = m_controller->submit(request);
        QVERIFY(jobId != 0);
        QTRY_VERIFY(m_controller->submitResult(jobId).has_value());
        QCOMPARE(m_controller->submitResult(jobId)->text,
                 QStringLiteral("mock transcript"));

        m_factory.refuse = true;
        JobRequest failing = request;
        failing.source.eventIds = { QStringLiteral("$submit-fail") };
        const quint64 failedId = m_controller->submit(failing);
        QVERIFY(failedId != 0);
        QTRY_VERIFY(m_controller->submittedResult(failedId).contains(
            QStringLiteral("errorId")));
        QCOMPARE(m_controller->submittedResult(failedId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("runtime_missing"));
    }

    void canRunWithoutALabsVisitListsButDoesNotSpawn()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));
        QVERIFY(m_controller->canRun(QStringLiteral("transcription"),
                                     QStringLiteral("!r:example.org"),
                                     QStringLiteral("$e")));
        QCOMPARE(m_controller->spawnCountForTest(), 0);
    }

    void disablingTheLastCapabilityShutsItsEngineDown()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        QVERIFY(!m_factory.shutdowns.contains(QStringLiteral("mock")));
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), false);
        QTRY_VERIFY(m_factory.shutdowns.contains(QStringLiteral("mock")));
    }

    void runtimeFactoryRefusalIsReported()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Ocr);
        makeController();
        enable(Capability::Ocr);
        m_factory.refuse = true;
        m_controller->registerPreparer(
            Capability::Ocr, std::make_unique<TestPreparer>(Capability::Ocr));
        m_controller->runForEvent(QStringLiteral("ocr"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$refused"));
        QTRY_COMPARE(result(QStringLiteral("$refused"), "ocr")
                         .value(QStringLiteral("errorId")).toString(),
                     QStringLiteral("runtime_missing"));
        QCOMPARE(result(QStringLiteral("$refused"), "ocr")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
    }

    void cancelBeforeThePreparerReturns()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        auto delayed = std::make_unique<DelayedPreparer>(Capability::Transcription);
        auto *preparer = delayed.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(delayed));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$cancelled"));
        QCOMPARE(preparer->m_callbacks.size(), 1);
        m_controller->cancelEvent(QStringLiteral("$cancelled"),
                                  QStringLiteral("transcription"));
        QCOMPARE(result(QStringLiteral("$cancelled"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));

        preparer->resolve(0);
        QTest::qWait(30);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
        QCOMPARE(result(QStringLiteral("$cancelled"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
    }

    void stalePreparationFromTheEarlierAttemptIsIgnored()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;
        auto delayed = std::make_unique<DelayedPreparer>(Capability::Transcription);
        auto *preparer = delayed.get();
        m_controller->registerPreparer(Capability::Transcription,
                                       std::move(delayed));

        QVariantMap first;
        first.insert(QStringLiteral("tag"), QStringLiteral("A"));
        QVariantMap second;
        second.insert(QStringLiteral("tag"), QStringLiteral("B"));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$attempt"), first);
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$attempt"), second);
        QCOMPARE(preparer->m_callbacks.size(), 2);

        preparer->resolve(0);
        QTest::qWait(20);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);

        preparer->resolve(0);
        QTRY_COMPARE(result(QStringLiteral("$attempt"), "transcription")
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(int(m_factory.runtime.runs.size()), 1);
        QCOMPARE(m_factory.runtime.runs.first().params
                     .value(QStringLiteral("tag")).toString(),
                 QStringLiteral("B"));
    }

    void accountSwitchAfterPreparationSkipsSubmission()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$switch"));
        m_controller->accountChanged();
        QTest::qWait(40);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
        QCOMPARE(result(QStringLiteral("$switch"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
    }

    void missingOverrideModelIsModelMissing()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Ocr);
        makeController();
        enable(Capability::Ocr);
        m_controller->registerPreparer(
            Capability::Ocr, std::make_unique<TestPreparer>(Capability::Ocr));
        QVariantMap params;
        params.insert(QStringLiteral("modelIds"),
                      QStringList{ QStringLiteral("not-installed") });
        m_controller->runForEvent(QStringLiteral("ocr"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$missing"), params);
        QTRY_COMPARE(result(QStringLiteral("$missing"), "ocr")
                         .value(QStringLiteral("errorId")).toString(),
                     QStringLiteral("model_missing"));
    }

    void engineSettingSelectsTheMatchingModel()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        writeModel(QStringLiteral("other-a"), Capability::Transcription,
                   QStringLiteral("other"));
        makeController();
        QFile other(m_runtimeDir.path() + QStringLiteral("/lightning-ai-other"));
        QVERIFY(other.open(QIODevice::WriteOnly));
        other.write("#!/bin/sh\n");
        other.close();
        m_controller->engineRegistry()->refresh();
        enable(Capability::Transcription);
        m_controller->selectEngine(QStringLiteral("transcription"),
                                   QStringLiteral("other"));
        QCOMPARE(m_controller->selectedModel(QStringLiteral("transcription")),
                 QStringLiteral("other-a"));
        QCOMPARE(m_controller->availability(QStringLiteral("transcription")),
                 QStringLiteral("ready"));
    }

    void setModelSelectedReplacesTheSingleSelection()
    {
        writeModel(QStringLiteral("ts-a"), Capability::Transcription);
        writeModel(QStringLiteral("ts-b"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        QVERIFY(m_controller->setModelSelected(QStringLiteral("transcription"),
                                               QStringLiteral("ts-a"), true));
        QCOMPARE(m_controller->selectedModel(QStringLiteral("transcription")),
                 QStringLiteral("ts-a"));
        QVERIFY(m_controller->setModelSelected(QStringLiteral("transcription"),
                                               QStringLiteral("ts-b"), true));
        QCOMPARE(m_controller->selectedModel(QStringLiteral("transcription")),
                 QStringLiteral("ts-b"));
        QCOMPARE(m_controller->selectedModels(QStringLiteral("transcription")),
                 QStringList{ QStringLiteral("ts-b") });
    }

    void setModelSelectedRefusesAFourthOcrModel()
    {
        for (int i = 0; i < 4; ++i)
            writeModel(QStringLiteral("ocr-%1").arg(i), Capability::Ocr);
        makeController();
        enable(Capability::Ocr);
        QCOMPARE(m_controller->maxSelectedModels(QStringLiteral("ocr")), 3);
        QVERIFY(m_controller->setModelSelected(QStringLiteral("ocr"),
                                               QStringLiteral("ocr-0"), true));
        QVERIFY(m_controller->setModelSelected(QStringLiteral("ocr"),
                                               QStringLiteral("ocr-1"), true));
        QVERIFY(m_controller->setModelSelected(QStringLiteral("ocr"),
                                               QStringLiteral("ocr-2"), true));
        QVERIFY(!m_controller->setModelSelected(QStringLiteral("ocr"),
                                                QStringLiteral("ocr-3"), true));
        QCOMPARE(int(m_controller->selectedModels(QStringLiteral("ocr")).size()), 3);
    }

    void masterOnWithoutCapabilitiesNeverSpawns()
    {
        makeController();
        m_controller->setEnabled(true);
        m_controller->setLabsVisible(true);
        for (const char *cap : { "transcription", "ocr", "translation",
                                 "dictation", "summarization" }) {
            const QString id = QString::fromLatin1(cap);
            m_controller->availabilityText(id);
            m_controller->engines(id);
            m_controller->models(id);
        }
        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_controller->spawnCountForTest(), 0);
        QCOMPARE(m_factory.runtime.helloCalls, 0);
    }

    void disabledImportDoesNotStage()
    {
        makeController();
        m_controller->setEnabled(true);
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        m_controller->importModel(QUrl::fromLocalFile(path),
                                  QStringLiteral("transcription"));
        QTest::qWait(30);
        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_factory.runtime.helloCalls, 0);
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
    }

    void anUnsuitableOwnModelSaysWhyAndKeepsTheChoice()
    {
        writeModel(QStringLiteral("mock-b"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        const QString cap = QStringLiteral("transcription");
        QTRY_COMPARE(m_controller->selectedModel(cap), QStringLiteral("mock-b"));
        QTemporaryDir source;
        const QString path = source.path() + QStringLiteral("/notes.txt");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("not a model");
        file.close();

        m_controller->importModel(QUrl::fromLocalFile(path), cap);
        QVERIFY(m_controller->importStatus(cap).value(QStringLiteral("running")).toBool());
        QTRY_VERIFY(!m_controller->importStatus(cap).value(QStringLiteral("running")).toBool());
        QVERIFY(!m_controller->importStatus(cap).value(QStringLiteral("error"))
                     .toString().isEmpty());
        QCOMPARE(m_controller->selectedModel(cap), QStringLiteral("mock-b"));
    }

    void heldHelloBlocksTheRunUntilAMatchingHello()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.holdHello = true;
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));

        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$held"));
        QTRY_COMPARE(m_factory.runtime.helloCalls, 1);
        QTest::qWait(20);
        QCOMPARE(m_factory.runtime.loads, 0);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
        QCOMPARE(result(QStringLiteral("$held"), "transcription")
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("queued"));

        m_factory.runtime.completeHello(true, { QStringLiteral("ocr") });
        QTRY_COMPARE(result(QStringLiteral("$held"), "transcription")
                         .value(QStringLiteral("errorId")).toString(),
                     QStringLiteral("runtime_missing"));
        QCOMPARE(m_factory.runtime.loads, 0);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
    }

    void directResultDropsWhenItsSourceIsRedacted()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;

        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = QStringLiteral("!r:example.org");
        request.source.eventIds = { QStringLiteral("$a"), QStringLiteral("$b") };
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

        const quint64 id = m_controller->submit(request);
        QVERIFY(id != 0);
        QTRY_VERIFY(m_controller->submitResult(id).has_value());

        m_controller->invalidateSource(QStringLiteral("!r:example.org"),
                                       QStringLiteral("$b"), true);
        QVERIFY(!m_controller->submitResult(id).has_value());
    }

    void capabilityOffClearsACompletedDirectResult()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;

        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = QStringLiteral("!r:example.org");
        request.source.eventIds = { QStringLiteral("$done") };
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

        const quint64 id = m_controller->submit(request);
        QTRY_VERIFY(m_controller->submitResult(id).has_value());
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), false);
        QVERIFY(!m_controller->submitResult(id).has_value());
    }

    void removeIsRefusedWhileDirectWorkUsesTheModel()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));

        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = QStringLiteral("!r:example.org");
        request.source.eventIds = { QStringLiteral("$leased") };
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

        const quint64 id = m_controller->submit(request);
        QVERIFY(id != 0);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 1);
        QVERIFY(!m_controller->modelManager()->remove(QStringLiteral("mock-a")));
        QVERIFY(QFile::exists(storeRoot()
                              + QStringLiteral("/mock/mock-a/model.json")));
    }

    void overrideEngineSurvivesAnUnrelatedSettingChange()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        writeModel(QStringLiteral("other-a"), Capability::Transcription,
                   QStringLiteral("other"));
        makeController();
        QFile other(m_runtimeDir.path() + QStringLiteral("/lightning-ai-other"));
        QVERIFY(other.open(QIODevice::WriteOnly));
        other.write("#!/bin/sh\n");
        other.close();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));

        QVariantMap params;
        params.insert(QStringLiteral("modelIds"),
                      QStringList{ QStringLiteral("other-a") });
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$override"), params);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 1);

        m_factory.shutdowns.clear();
        m_controller->setCapabilityEnabled(QStringLiteral("ocr"), true);
        QVERIFY(!m_factory.shutdowns.contains(QStringLiteral("other")));
    }

    void tooOldEngineVersionIsRejectedAfterHello()
    {
        writeModel(QStringLiteral("old-a"), Capability::Transcription,
                   QStringLiteral("mock"), QStringLiteral("9.0.0"));
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("old-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$old"));
        QTRY_COMPARE(result(QStringLiteral("$old"), "transcription")
                         .value(QStringLiteral("errorId")).toString(),
                     QStringLiteral("model_incompatible"));
        QCOMPARE(m_factory.runtime.loads, 0);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
    }

    void unsupportedEngineFormatIsRejectedAfterHello()
    {
        writeModel(QStringLiteral("format-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("format-a"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<TestPreparer>(Capability::Transcription));
        m_factory.runtime.formats = { QStringLiteral("tessdata") };
        m_controller->runForEvent(QStringLiteral("transcription"),
                                  QStringLiteral("!r:example.org"),
                                  QStringLiteral("$format"));
        QTRY_COMPARE(result(QStringLiteral("$format"), "transcription")
                         .value(QStringLiteral("errorId")).toString(),
                     QStringLiteral("model_incompatible"));
        QCOMPARE(m_factory.runtime.loads, 0);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
    }

    void sourceValidationRejectsAHeldResult()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;
        m_controller->setSourceValidator([](const JobSource &) { return false; });

        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = QStringLiteral("!r:example.org");
        request.source.eventIds = { QStringLiteral("$changed") };
        request.source.contentHash = QByteArrayLiteral("before");
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

        const quint64 id = m_controller->submit(request);
        QTRY_VERIFY(m_controller->submitResult(id).has_value());
        QCOMPARE(m_controller->submittedResult(id)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
    }

    void directResultsEvictAgainstTheTextBudget()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;
        m_controller->setDirectResultLimitsForTest(200, 20);

        auto submitOne = [&](const QString &event) -> quint64 {
            JobRequest request;
            request.capability = Capability::Transcription;
            request.source.accountId = QStringLiteral("@tester:example.org");
            request.source.roomId = QStringLiteral("!r:example.org");
            request.source.eventIds = { event };
            request.payload = QByteArrayLiteral("hello");
            request.payloadInfo.insert(QStringLiteral("kind"),
                                       QStringLiteral("text"));
            const quint64 id = m_controller->submit(request);
            for (int i = 0; i < 200
                 && !m_controller->submitResult(id).has_value(); ++i)
                QTest::qWait(10);
            return id;
        };
        const quint64 first = submitOne(QStringLiteral("$bytes-a"));
        QTRY_VERIFY(m_controller->submitResult(first).has_value());
        const quint64 second = submitOne(QStringLiteral("$bytes-b"));
        QTRY_VERIFY(m_controller->submitResult(second).has_value());
        QVERIFY(!m_controller->submitResult(first).has_value());
        QVERIFY(m_controller->submitResult(second).has_value());
    }

    void sourceValidationAfterAccountChangeIsDropped()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));

        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.accountId = QStringLiteral("@tester:example.org");
        request.source.roomId = QStringLiteral("!r:example.org");
        request.source.eventIds = { QStringLiteral("$late") };
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

        const quint64 id = m_controller->submit(request);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 1);
        m_controller->accountChanged();
        m_factory.runtime.finishNext();
        QTest::qWait(20);
        QVERIFY(!m_controller->submitResult(id).has_value());
    }

    void directResultsStayWithinTheirBudget()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        makeController();
        enable(Capability::Transcription);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_factory.runtime.autoFinish = true;
        m_controller->setDirectResultLimitsForTest(1, 4 * 1024 * 1024);

        auto submitOne = [&](const QString &event) -> quint64 {
            JobRequest request;
            request.capability = Capability::Transcription;
            request.source.accountId = QStringLiteral("@tester:example.org");
            request.source.roomId = QStringLiteral("!r:example.org");
            request.source.eventIds = { event };
            request.payload = QByteArrayLiteral("hello");
            request.payloadInfo.insert(QStringLiteral("kind"),
                                       QStringLiteral("text"));
            const quint64 id = m_controller->submit(request);
            for (int i = 0; i < 200
                 && !m_controller->submitResult(id).has_value(); ++i)
                QTest::qWait(10);
            return id;
        };
        const quint64 first = submitOne(QStringLiteral("$budget-a"));
        QTRY_VERIFY(m_controller->submitResult(first).has_value());
        const quint64 second = submitOne(QStringLiteral("$budget-b"));
        QTRY_VERIFY(m_controller->submitResult(second).has_value());
        QVERIFY(!m_controller->submitResult(first).has_value());
        QVERIFY(m_controller->submitResult(second).has_value());
    }
};

QTEST_MAIN(AiControllerTest)
#include "AiControllerTest.moc"
