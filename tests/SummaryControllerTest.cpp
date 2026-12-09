#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"
#include "summaries/SummaryController.h"
#include "summaries/SummarySource.h"

#include <QDateTime>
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

using lightning::ai::AiController;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;
using summaries::ScopeKind;
using summaries::SourceSet;
using summaries::SummaryController;
using summaries::SummaryEngine;
using summaries::SummaryQuery;
using summaries::SummarySource;

namespace {

class FakeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    quint64 hello() override
    {
        QJsonArray capabilities;
        for (const char *id : { "transcription", "ocr", "translation", "dictation",
                                "summarization" })
            capabilities.append(QString::fromLatin1(id));
        const QJsonObject helloValue{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"), capabilities },
            { QStringLiteral("modelFormats"), QJsonArray{ QStringLiteral("mock") } },
        };
        const quint64 request = ++m_requestId;
        emit helloFinished(request, true, helloValue);
        return request;
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &modelPath, Capability, int) override
    {
        m_loadedModel = modelPath;
        const quint64 request = ++m_requestId;
        emit loadFinished(request, true, QString());
        return request;
    }
    void run(quint64 jobId, const JobRequest &request) override
    {
        requests.insert(jobId, request);
        pending.append(jobId);
    }
    void cancel(quint64 jobId) override
    {
        pending.removeAll(jobId);
        if (!finishOnCancel)
            return;
        QMetaObject::invokeMethod(
            this,
            [this, jobId] {
                JobResult result;
                result.jobId = jobId;
                result.error = ErrorCode::Cancelled;
                emit jobFinished(result);
            },
            Qt::QueuedConnection);
    }
    void shutdown() override { m_loadedModel.clear(); }
    QString loadedModel() const override { return m_loadedModel; }

    void reset()
    {
        pending.clear();
        requests.clear();
        text.clear();
        finishOnCancel = false;
        m_loadedModel.clear();
    }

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
        result.text = text;
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");
        result.source = request.source;
        emit jobFinished(result);
    }

    QList<quint64> pending;
    QHash<quint64, JobRequest> requests;
    QString text;
    bool finishOnCancel = false;

private:
    quint64 m_requestId = 0;
    QString m_loadedModel;
};

class FakeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        return &runtime;
    }

    FakeRuntime runtime;
};

struct FakeEngine {
    QString availability = QStringLiteral("ready");
    QString label = QStringLiteral("Test model");
    bool enabled = true;
    QList<JobRequest> submits;
    QList<quint64> cancels;
    quint64 nextId = 1;

    SummaryEngine engine()
    {
        SummaryEngine value;
        value.availability = [this] { return availability; };
        value.modelLabel = [this] { return label; };
        value.enabled = [this] { return enabled; };
        value.submit = [this](const JobRequest &request) {
            submits.append(request);
            return nextId++;
        };
        value.cancel = [this](quint64 jobId) { cancels.append(jobId); };
        value.openModelSettings = [] {};
        return value;
    }
};

struct FakeSource {
    SourceSet set;
    QHash<QString, QString> permalinks;
    QString account =
        QStringLiteral("@tester:example.org");
    quint64 generation = 7;
    QString paneId = QStringLiteral("p1");
    int calls = 0;
};

SourceSet makeSource(const QString &roomId, const QString &threadRootId,
                     ScopeKind kind, const QStringList &eventIds)
{
    QList<TimelineEvent> rows;
    for (int i = 0; i < eventIds.size(); ++i) {
        TimelineEvent event;
        event.eventId = eventIds.at(i);
        event.roomId = roomId;
        event.sender = QStringLiteral("@a:example.org");
        event.senderDisplayName = QStringLiteral("Alice");
        event.body = QStringLiteral("message %1").arg(i + 1);
        event.type = TimelineEvent::TextMessage;
        event.status = TimelineEvent::Sent;
        if (kind == ScopeKind::Thread)
            event.threadRootId = threadRootId;
        event.timestamp = QDateTime::currentDateTimeUtc().addSecs(i);
        rows.append(event);
    }
    const auto textFor = [](const TimelineEvent &event) { return event.body; };
    summaries::ExtractOptions options;
    options.atTimelineStart = true;
    switch (kind) {
    case ScopeKind::Thread:
        return summaries::threadSource(rows, roomId, threadRootId, options,
                                       textFor);
    case ScopeKind::FromHere:
        return summaries::fromHereSource(rows, eventIds.value(0), roomId,
                                         threadRootId, options, textFor);
    case ScopeKind::Unread:
        return summaries::unreadSource(rows, -1, true, roomId, options, textFor);
    case ScopeKind::Selection:
        return summaries::selectionSource(rows, eventIds, roomId, threadRootId,
                                          options, textFor);
    }
    return {};
}

SummarySource makeResolved(FakeSource &source, const QList<QString> &eventIds,
                           ScopeKind kind = ScopeKind::Selection,
                           const QString &roomId = QStringLiteral("!r:example.org"),
                           const QString &threadRootId = {})
{
    SummarySource resolved;
    resolved.set = makeSource(roomId, threadRootId, kind, eventIds);
    resolved.paneId = source.paneId;
    resolved.accountId = source.account;
    resolved.sessionGeneration = source.generation;
    for (const QString &eventId : eventIds)
        resolved.permalinks.insert(
            eventId, QStringLiteral("https://example.org/#/room/%1/%2")
                         .arg(roomId, eventId));
    return resolved;
}

JobResult success(const JobRequest &request, quint64 jobId,
                  const QString &text)
{
    JobResult result;
    result.jobId = jobId;
    result.capability = Capability::Summarization;
    result.error = ErrorCode::None;
    result.text = text;
    result.source = request.source;
    return result;
}

JobResult failure(const JobRequest &request, quint64 jobId, ErrorCode error)
{
    JobResult result = success(request, jobId, {});
    result.error = error;
    return result;
}

} // namespace

class SummaryControllerTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_runtimeDir;
    FakeFactory m_factory;
    std::unique_ptr<AiController> m_ai;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeSummarizationModel(const QString &id)
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/") + id;
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        QJsonObject record{
            { QStringLiteral("id"), id },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), id },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ lightning::ai::capabilityId(Capability::Summarization) } },
            { QStringLiteral("languages"), QJsonArray{ QStringLiteral("en") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                        QStringLiteral("model.bin") },
                                      { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void writeMockRuntime()
    {
        QVERIFY(QDir().mkpath(m_runtimeDir.path()));
        QFile runtime(m_runtimeDir.path() + QStringLiteral("/lightning-ai-mock"));
        if (!runtime.exists()) {
            QVERIFY(runtime.open(QIODevice::WriteOnly));
            runtime.write("#!/bin/sh\n");
            runtime.close();
        }
    }

    void persistSummarizationSettings(bool capabilityEnabled, bool aiEnabled = true)
    {
        QSettings settings;
        settings.setValue(QStringLiteral("localAi/enabled"), aiEnabled);
        settings.setValue(QStringLiteral("localAi/summarization/enabled"),
                          capabilityEnabled);
        settings.setValue(QStringLiteral("localAi/summarization/engine"),
                          QStringLiteral("mock"));
        settings.setValue(QStringLiteral("localAi/summarization/model"),
                          QStringLiteral("mock-s"));
        settings.sync();
    }

    // A real AiController over the fake runtime, with summarization selected
    // and enabled the way the app reaches it: settings, then a model.
    void startAiWithSummarizationModel()
    {
        writeSummarizationModel(QStringLiteral("mock-s"));
        writeMockRuntime();
        m_ai = std::make_unique<AiController>(nullptr, &m_factory);
        m_ai->engineRegistry()->setSearchDirectoriesForTest({ m_runtimeDir.path() });
        m_ai->setEnabled(true);
        m_ai->setCapabilityEnabled(QStringLiteral("summarization"), true);
        m_ai->setLabsVisible(true);
        m_ai->selectModel(QStringLiteral("summarization"), QStringLiteral("mock-s"));
        QTRY_COMPARE(m_ai->availability(QStringLiteral("summarization")),
                     QStringLiteral("ready"));
    }

    static SummaryEngine engineFor(AiController *ai)
    {
        SummaryEngine value;
        value.availability = [ai] {
            return ai->availability(QStringLiteral("summarization"));
        };
        value.modelLabel = [ai] {
            const QString selected =
                ai->selectedModel(QStringLiteral("summarization"));
            for (const QVariant &model : ai->models(QStringLiteral("summarization"))) {
                const QVariantMap map = model.toMap();
                if (map.value(QStringLiteral("id")).toString() == selected)
                    return map.value(QStringLiteral("displayName")).toString();
            }
            return selected;
        };
        value.enabled = [ai] {
            return ai->enabled()
                && ai->capabilityEnabled(QStringLiteral("summarization"));
        };
        value.submit = [ai](const JobRequest &request) { return ai->submit(request); };
        value.cancel = [ai](quint64 jobId) { ai->cancel(jobId); };
        value.openModelSettings = [] {};
        return value;
    }

    static void connectResults(AiController *ai, SummaryController *controller)
    {
        QObject::connect(
            ai, &AiController::resultReady, controller,
            [ai, controller](quint64 jobId) {
                if (jobId == 0)
                    return;
                if (const auto result = ai->submitResult(jobId))
                    controller->onJobResult(*result);
            },
            Qt::QueuedConnection);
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
        qRegisterMetaType<lightning::ai::JobResult>(
            "lightning::ai::JobResult");
    }

    void cleanup()
    {
        m_ai.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
        m_factory.runtime.reset();
    }

    void validSourceSubmitsOneJob()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            ++fake.calls;
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        controller.summarizeSelection(
            QStringLiteral("!r:example.org"),
            { QStringLiteral("$a"), QStringLiteral("$b") });

        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.state(), QStringLiteral("running"));
        QCOMPARE(int(engine.submits.size()), 1);
        const JobRequest request = engine.submits.first();
        QCOMPARE(request.capability, Capability::Summarization);
        QCOMPARE(request.source.roomId, QStringLiteral("!r:example.org"));
        QCOMPARE(request.source.eventIds,
                 (QStringList{ QStringLiteral("$a"), QStringLiteral("$b") }));
        QCOMPARE(request.source.accountId, fake.account);
        QCOMPARE(request.source.sessionGeneration, fake.generation);
        QCOMPARE(request.payloadInfo.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("text"));
        QVERIFY(request.payload.contains("<<<MESSAGES"));
        QCOMPARE(request.params.value(QStringLiteral("maxTokens")).toInt(), 512);
    }

    void emptySourceSubmitsNothing()
    {
        FakeEngine engine;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([](const SummaryQuery &) {
            return std::optional<SummarySource>(SummarySource{});
        });
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });

        QCOMPARE(int(engine.submits.size()), 0);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QVERIFY(!controller.result().value(QStringLiteral("error"))
                     .toString().isEmpty());
    }

    void closedConversationSubmitsNothing()
    {
        FakeEngine engine;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([](const SummaryQuery &) {
            return std::optional<SummarySource>();
        });

        controller.summarizeThread(QStringLiteral("!r:example.org"),
                                   QStringLiteral("$root"));

        QCOMPARE(int(engine.submits.size()), 0);
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(controller.result().value(QStringLiteral("error")).toString(),
                 QStringLiteral("This conversation is not open."));
    }

    void disabledSummariesProbeNothing()
    {
        FakeEngine engine;
        engine.availability = QStringLiteral("disabled");
        engine.enabled = false;
        int providerCalls = 0;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&providerCalls](const SummaryQuery &) {
            ++providerCalls;
            return std::optional<SummarySource>();
        });
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        QVERIFY(!controller.available());
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });

        QCOMPARE(providerCalls, 0);
        QCOMPARE(int(engine.submits.size()), 0);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(controller.state(), QStringLiteral("idle"));
    }

    void firstExplicitRequestSubmitsWithoutPassiveAvailability()
    {
        FakeEngine engine;
        engine.availability = QStringLiteral("not_started");
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });

        QVERIFY(!controller.available());
        QCOMPARE(controller.modelLabel(), QStringLiteral("Test model"));
        QCOMPARE(int(engine.submits.size()), 0);

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });

        QCOMPARE(int(engine.submits.size()), 1);
        QCOMPARE(controller.state(), QStringLiteral("running"));
    }

    void freshSessionFirstRequestDiscoversWithoutLabs()
    {
        writeSummarizationModel(QStringLiteral("mock-s"));
        writeMockRuntime();
        persistSummarizationSettings(true);

        m_ai = std::make_unique<AiController>(nullptr, &m_factory);
        m_ai->engineRegistry()->setSearchDirectoriesForTest({ m_runtimeDir.path() });
        AiController *ai = m_ai.get();
        QCOMPARE(ai->enabled(), true);
        QCOMPARE(ai->capabilityEnabled(QStringLiteral("summarization")), true);
        QCOMPARE(ai->selectedModel(QStringLiteral("summarization")),
                 QStringLiteral("mock-s"));

        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engineFor(ai));
        int providerCalls = 0;
        controller.setSourceProvider([&fake, &providerCalls, ai](
                                         const SummaryQuery &query) {
            ++providerCalls;
            SummarySource resolved = makeResolved(fake, query.eventIds, query.kind,
                                                  query.roomId, query.threadRootId);
            resolved.sessionGeneration = ai->sessionGeneration();
            return std::optional<SummarySource>(resolved);
        });
        connectResults(ai, &controller);
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        QCOMPARE(controller.modelLabel(), QStringLiteral("mock-s"));
        QCOMPARE(providerCalls, 0);
        QCOMPARE(ai->spawnCountForTest(), 0);
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QCOMPARE(changed.count(), 0);

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });

        QCOMPARE(providerCalls, 1);
        QCOMPARE(controller.state(), QStringLiteral("running"));
        QTRY_COMPARE(ai->spawnCountForTest(), 1);
        QVERIFY2(QTest::qWaitFor([&] {
                     return int(m_factory.runtime.pending.size()) == 1
                         || controller.state() == QStringLiteral("failed");
                 }, 5000),
                 "summary neither started nor failed");
        if (controller.state() == QStringLiteral("failed")) {
            QFAIL(qPrintable(QStringLiteral("summary failed: %1")
                .arg(controller.result().value(QStringLiteral("error")).toString())));
        }
        QCOMPARE(int(m_factory.runtime.requests.size()), 1);

        m_factory.runtime.text = QStringLiteral("- A [m1]");
        m_factory.runtime.finishNext();
        QTRY_COMPARE(controller.state(), QStringLiteral("done"));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(controller.result().value(QStringLiteral("roomId")).toString(),
                 QStringLiteral("!r:example.org"));
    }

    void summarizationDisabledSpawnsNothing()
    {
        writeSummarizationModel(QStringLiteral("mock-s"));
        writeMockRuntime();
        persistSummarizationSettings(false);

        m_ai = std::make_unique<AiController>(nullptr, &m_factory);
        m_ai->engineRegistry()->setSearchDirectoriesForTest({ m_runtimeDir.path() });
        AiController *ai = m_ai.get();
        QCOMPARE(ai->enabled(), true);
        QCOMPARE(ai->capabilityEnabled(QStringLiteral("summarization")), false);

        SummaryController controller;
        controller.setEngine(engineFor(ai));
        int providerCalls = 0;
        controller.setSourceProvider([&providerCalls](const SummaryQuery &) {
            ++providerCalls;
            return std::optional<SummarySource>();
        });
        connectResults(ai, &controller);
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        QVERIFY(!controller.available());
        QCOMPARE(ai->spawnCountForTest(), 0);

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });

        QCOMPARE(providerCalls, 0);
        QCOMPARE(ai->spawnCountForTest(), 0);
        QCOMPARE(int(m_factory.runtime.requests.size()), 0);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(controller.state(), QStringLiteral("idle"));
    }

    void newRequestRetiresPredecessor()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$b") });

        QCOMPARE(int(engine.submits.size()), 2);
        QCOMPARE(engine.cancels, (QList<quint64>{ 1 }));
    }

    void lateResultForOldJobDropped()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$b") });
        const JobRequest first = engine.submits.at(0);
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        controller.onJobResult(
            success(first, 1, QStringLiteral("- first [m1]")));

        QCOMPARE(changed.count(), 0);
        QCOMPARE(controller.state(), QStringLiteral("running"));
        QCOMPARE(int(controller.result().value(QStringLiteral("claims"))
                     .toList().size()), 0);
    }

    void resultAfterGenerationChangeDropped()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        JobRequest request = engine.submits.first();
        JobResult stale = success(request, 1, QStringLiteral("- A [m1]"));
        stale.source.sessionGeneration += 1;
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        controller.onJobResult(stale);

        QCOMPARE(changed.count(), 0);
        QCOMPARE(controller.state(), QStringLiteral("running"));

        controller.onJobResult(
            success(request, 1, QStringLiteral("- A [m1]")));
        QCOMPARE(controller.state(), QStringLiteral("done"));
    }

    void resultCitationsAreSubsetOfSources()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(
            QStringLiteral("!r:example.org"),
            { QStringLiteral("$a"), QStringLiteral("$b") });
        const JobRequest request = engine.submits.first();

        controller.onJobResult(success(
            request, 1,
            QStringLiteral("- Alice said A [m1]\n"
                           "- Bob said B [m2][m77]\n"
                           "- unattributed prose")));

        QCOMPARE(controller.state(), QStringLiteral("done"));
        const QVariantMap result = controller.result();
        const QVariantList claims =
            result.value(QStringLiteral("claims")).toList();
        QCOMPARE(int(claims.size()), 2);
        const QVariantList first =
            claims.at(0).toMap().value(QStringLiteral("citations")).toList();
        const QVariantList second =
            claims.at(1).toMap().value(QStringLiteral("citations")).toList();
        QCOMPARE(int(first.size()), 1);
        QCOMPARE(first.at(0).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$a"));
        QCOMPARE(int(second.size()), 1);
        QCOMPARE(second.at(0).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$b"));
        QCOMPARE(result.value(QStringLiteral("hiddenUncited")).toInt(), 1);
    }

    void zeroValidClaimsFails()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        const JobRequest request = engine.submits.first();

        controller.onJobResult(
            success(request, 1, QStringLiteral("- invented [m99]")));

        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(controller.result().value(QStringLiteral("error")).toString(),
                 QStringLiteral(
                     "The model gave no statements that point to a message."));
    }

    void cancelledResultEndsIdleWithoutError()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        const JobRequest request = engine.submits.first();
        QSignalSpy changed(&controller, &SummaryController::stateChanged);

        controller.onJobResult(failure(request, 1, ErrorCode::Cancelled));

        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QVERIFY(controller.result().value(QStringLiteral("error"))
                    .toString().isEmpty());
    }

    void explicitCancelEndsIdleWithoutError()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        const JobRequest request = engine.submits.first();

        controller.cancel();

        QCOMPARE(engine.cancels, (QList<quint64>{ 1 }));
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QVERIFY(controller.result().value(QStringLiteral("error"))
                    .toString().isEmpty());

        QSignalSpy changed(&controller, &SummaryController::stateChanged);
        controller.onJobResult(failure(request, 1, ErrorCode::Cancelled));
        QCOMPARE(changed.count(), 0);
    }

    void inputTooLargeExplains()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        const JobRequest request = engine.submits.first();

        controller.onJobResult(
            failure(request, 1, ErrorCode::InputTooLarge));

        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(controller.result().value(QStringLiteral("error")).toString(),
                 QStringLiteral(
                     "Too much text for this model. Select fewer messages."));
    }

    void redactionDiscards()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(
            QStringLiteral("!r:example.org"),
            { QStringLiteral("$a"), QStringLiteral("$b") });
        const JobRequest request = engine.submits.first();
        controller.onJobResult(
            success(request, 1, QStringLiteral("- A [m1]\n- B [m2]")));
        QCOMPARE(controller.state(), QStringLiteral("done"));

        controller.invalidateSource(QStringLiteral("!r:example.org"),
                                    QStringLiteral("$a"), true);

        QCOMPARE(controller.state(), QStringLiteral("invalidated"));
        QCOMPARE(int(controller.result().value(QStringLiteral("claims"))
                     .toList().size()), 0);
        QVERIFY(controller.result().value(QStringLiteral("notice"))
                    .toString().contains(QStringLiteral("removed")));
        const QVariantMap target = controller.citationTarget(0, 0);
        QVERIFY(!target.value(QStringLiteral("valid")).toBool());
    }

    void editMarksStale()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(
            QStringLiteral("!r:example.org"),
            { QStringLiteral("$a"), QStringLiteral("$b") });
        const JobRequest request = engine.submits.first();
        controller.onJobResult(
            success(request, 1, QStringLiteral("- A [m1]\n- B [m2]")));

        QSignalSpy changed(&controller, &SummaryController::stateChanged);
        controller.invalidateSource(QStringLiteral("!r:example.org"),
                                    QStringLiteral("$b"), false);

        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.state(), QStringLiteral("done"));
        QCOMPARE(controller.result().value(QStringLiteral("stale")).toBool(),
                 true);
        QVERIFY(controller.result().value(QStringLiteral("notice"))
                    .toString().contains(QStringLiteral("changed")));
        QCOMPARE(int(controller.result().value(QStringLiteral("claims"))
                     .toList().size()), 2);
    }

    void redactionWhileRunningCancels()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });
        const JobRequest request = engine.submits.first();

        controller.invalidateSource(QStringLiteral("!r:example.org"),
                                    QStringLiteral("$a"), true);

        QCOMPARE(engine.cancels, (QList<quint64>{ 1 }));
        QCOMPARE(controller.state(), QStringLiteral("invalidated"));
        QVERIFY(controller.result().value(QStringLiteral("notice"))
                    .toString().contains(QStringLiteral("removed")));

        QSignalSpy changed(&controller, &SummaryController::stateChanged);
        controller.onJobResult(success(request, 1, QStringLiteral("- A [m1]")));
        QCOMPARE(changed.count(), 0);
        QCOMPARE(controller.state(), QStringLiteral("invalidated"));
    }

    void citationTargetRejectsRedactedOrForeign()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(
            QStringLiteral("!r:example.org"),
            { QStringLiteral("$a"), QStringLiteral("$b") });
        const JobRequest request = engine.submits.first();
        controller.onJobResult(
            success(request, 1, QStringLiteral("- A [m1]\n- B [m2]")));

        const QVariantMap first = controller.citationTarget(0, 0);
        QVERIFY(first.value(QStringLiteral("valid")).toBool());
        QCOMPARE(first.value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$a"));
        QVERIFY(!controller.citationTarget(9, 0)
                     .value(QStringLiteral("valid")).toBool());
        QVERIFY(!controller.citationTarget(0, 9)
                     .value(QStringLiteral("valid")).toBool());

        controller.invalidateSource(QStringLiteral("!r:example.org"),
                                    QStringLiteral("$a"), true);
        QVERIFY(!controller.citationTarget(0, 0)
                     .value(QStringLiteral("valid")).toBool());
    }

    void twoPanesKeepTheirOwnSource()
    {
        FakeEngine engine;
        FakeSource fake;
        fake.paneId = QStringLiteral("p1");
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            SummarySource resolved =
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId);
            resolved.paneId = query.threadRootId == QStringLiteral("$root-a")
                ? QStringLiteral("p1") : QStringLiteral("p2");
            return std::optional<SummarySource>(resolved);
        });

        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") },
                                      QStringLiteral("$root-a"));
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$b") },
                                      QStringLiteral("$root-b"));

        QCOMPARE(int(engine.submits.size()), 2);
        QCOMPARE(engine.submits.at(0).source.threadRootId,
                 QStringLiteral("$root-a"));
        QCOMPARE(engine.submits.at(1).source.threadRootId,
                 QStringLiteral("$root-b"));
        QCOMPARE(engine.submits.at(0).source.paneId,
                 QStringLiteral("p1"));
        QCOMPARE(engine.submits.at(1).source.paneId,
                 QStringLiteral("p2"));

        controller.onJobResult(success(engine.submits.at(0), 1,
                                       QStringLiteral("- A [m1]")));
        QCOMPARE(controller.state(), QStringLiteral("running"));
        controller.onJobResult(success(engine.submits.at(1), 2,
                                       QStringLiteral("- B [m1]")));
        QCOMPARE(controller.state(), QStringLiteral("done"));
        QCOMPARE(controller.result().value(QStringLiteral("threadRootId"))
                     .toString(), QStringLiteral("$root-b"));
    }

    void unreadAndThreadScopesKeepTheirIdentity()
    {
        FakeEngine engine;
        FakeSource fake;
        QStringList kinds;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider(
            [&fake, &kinds](const SummaryQuery &query) {
                kinds.append(QString::number(int(query.kind)));
                return std::optional<SummarySource>(
                    makeResolved(fake, { QStringLiteral("$a") }, query.kind,
                                 query.roomId, query.threadRootId));
            });

        controller.summarizeUnread(QStringLiteral("!r:example.org"));
        controller.summarizeThread(QStringLiteral("!r:example.org"),
                                   QStringLiteral("$root"));

        QCOMPARE(kinds, (QStringList{ QString::number(int(ScopeKind::Unread)),
                                      QString::number(int(ScopeKind::Thread)) }));
        QCOMPARE(engine.submits.at(0).source.threadRootId, QString());
        QCOMPARE(engine.submits.at(1).source.threadRootId,
                 QStringLiteral("$root"));
    }

    void dismissClearsAndCancels()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                      { QStringLiteral("$a") });

        controller.dismiss();

        QCOMPARE(engine.cancels, (QList<quint64>{ 1 }));
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QVERIFY(controller.result().isEmpty());
    }

    void copyTextHasHeaderAndSources()
    {
        FakeEngine engine;
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engine.engine());
        controller.setSourceProvider([&fake](const SummaryQuery &query) {
            return std::optional<SummarySource>(
                makeResolved(fake, query.eventIds, query.kind, query.roomId,
                             query.threadRootId));
        });
        controller.summarizeSelection(
            QStringLiteral("!r:example.org"),
            { QStringLiteral("$a"), QStringLiteral("$b") });
        const JobRequest request = engine.submits.first();
        controller.onJobResult(
            success(request, 1, QStringLiteral("- A [m1]\n- B [m2]")));

        const QString text = controller.copyText();
        QVERIFY(text.startsWith(
            QStringLiteral("Experimental summary (generated on this device, "
                           "may be wrong)")));
        QVERIFY(text.contains(QStringLiteral("A [1]")));
        QVERIFY(text.contains(QStringLiteral("B [2]")));
        QVERIFY(text.contains(QStringLiteral("[1] https://example.org")));
        QVERIFY(text.contains(QStringLiteral("[2] https://example.org")));
    }

    void facadeSignalDeliversOneTransitionPerOutcome()
    {
        startAiWithSummarizationModel();
        AiController *ai = m_ai.get();
        FakeSource fake;
        SummaryController controller;
        controller.setEngine(engineFor(ai));
        controller.setSourceProvider([&fake, ai](const SummaryQuery &query) {
            SummarySource resolved = makeResolved(fake, query.eventIds, query.kind,
                                                  query.roomId, query.threadRootId);
            resolved.sessionGeneration = ai->sessionGeneration();
            return std::optional<SummarySource>(resolved);
        });
        connectResults(ai, &controller);
        QSignalSpy changed(&controller, &SummaryController::stateChanged);
        const auto summarize = [&controller] {
            controller.summarizeSelection(QStringLiteral("!r:example.org"),
                                          { QStringLiteral("$a") });
        };

        summarize();
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.state(), QStringLiteral("running"));
        QTRY_COMPARE(int(m_factory.runtime.pending.size()), 1);
        m_factory.runtime.text = QStringLiteral("- A [m1]");
        m_factory.runtime.finishNext();
        QTRY_COMPARE(controller.state(), QStringLiteral("done"));
        QCOMPARE(changed.count(), 2);

        summarize();
        QCOMPARE(changed.count(), 3);
        QTRY_COMPARE(int(m_factory.runtime.pending.size()), 1);
        m_factory.runtime.finishNext(ErrorCode::InputTooLarge);
        QTRY_COMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(changed.count(), 4);

        m_factory.runtime.finishOnCancel = true;
        summarize();
        QCOMPARE(changed.count(), 5);
        QTRY_COMPARE(int(m_factory.runtime.pending.size()), 1);
        controller.cancel();
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QCOMPARE(changed.count(), 6);
        QTest::qWait(20);
        QCOMPARE(changed.count(), 6);

        ai->clearAll();
        summarize();
        QCOMPARE(changed.count(), 7);
        QTRY_COMPARE(int(m_factory.runtime.pending.size()), 1);
        m_factory.runtime.text = QStringLiteral("- A [m1]");
        m_factory.runtime.finishNext();
        QTRY_COMPARE(controller.state(), QStringLiteral("done"));
        QCOMPARE(changed.count(), 8);
    }
};

QTEST_GUILESS_MAIN(SummaryControllerTest)
#include "SummaryControllerTest.moc"
