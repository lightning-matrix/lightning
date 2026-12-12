#include "support/LabsAppHarness.h"

#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiPreparers.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"
#include "ai/AiTypes.h"
#include "app/AppController.h"
#include "app/AppLockController.h"
#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/RoomInfoController.h"
#include "app/SettingsManager.h"
#include "app/WorkspaceController.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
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

using namespace labstest;
using lightning::ai::AiController;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;
using lightning::ai::SourcePreparer;

namespace {

const QString kRoomA = QStringLiteral("!general:mock.local");
const QString kRoomB = QStringLiteral("!devs:mock.local");
const QString kRoomC = QStringLiteral("!dm-bob:mock.local");

QString engineDirectory()
{
    return QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath();
}

QStringList threadRoots(MockMatrixClient *mock, const QString &roomId)
{
    QStringList roots;
    if (!mock)
        return roots;
    for (const TimelineEvent &event : mock->timeline(roomId)) {
        if (!event.threadRootId.isEmpty() && !roots.contains(event.threadRootId))
            roots.append(event.threadRootId);
    }
    return roots;
}

class DeferredPreparer final : public SourcePreparer
{
public:
    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        m_roomId = roomId;
        m_eventId = eventId;
        m_params = params;
        m_done = std::move(done);
    }

    bool waiting() const { return bool(m_done); }

    void complete()
    {
        if (!m_done)
            return;
        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.roomId = m_roomId;
        request.source.eventIds = {m_eventId};
        request.payload = QByteArrayLiteral("hello");
        request.params = QJsonObject::fromVariantMap(m_params);
        auto done = std::move(m_done);
        m_done = {};
        done(request, ErrorCode::None);
    }

private:
    std::function<void(std::optional<JobRequest>, ErrorCode)> m_done;
    QString m_roomId;
    QString m_eventId;
    QVariantMap m_params;
};

class MultiDeferredPreparer final : public SourcePreparer
{
public:
    struct Pending
    {
        QString roomId;
        QString eventId;
        QVariantMap params;
        std::function<void(std::optional<JobRequest>, ErrorCode)> done;
    };

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        m_pending.append({ roomId, eventId, params, std::move(done) });
    }

    int count() const { return int(m_pending.size()); }

    void complete(int index)
    {
        if (index < 0 || index >= m_pending.size() || !m_pending.at(index).done)
            return;
        const Pending pending = m_pending.at(index);
        m_pending[index].done = {};
        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.roomId = pending.roomId;
        request.source.eventIds = { pending.eventId };
        request.payload = QByteArrayLiteral("hello");
        request.params = QJsonObject::fromVariantMap(pending.params);
        pending.done(request, ErrorCode::None);
    }

private:
    QList<Pending> m_pending;
};

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
class SourceCapturingPreparer final : public SourcePreparer
{
public:
    struct Call
    {
        lightning::ai::SourceScope source;
        TimelineModel *model = nullptr;
    };

    explicit SourceCapturingPreparer(lightning::ai::PreparerContext context,
                                     Capability capability = Capability::Transcription)
        : m_context(std::move(context))
        , m_capability(capability)
    {
    }

    bool acceptsCapturedSource() const override { return true; }

    bool accepts(const QString &, const QString &) const override
    {
        return false;
    }

    bool acceptsSource(const lightning::ai::SourceScope &source,
                       const QString &eventId) const override
    {
        return m_context.modelForSource && m_context.modelForSource(source, eventId);
    }

    void prepare(const QString &, const QString &, const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)>) override
    {
    }

    void prepareForSource(
        const lightning::ai::SourceScope &source, const QString &roomId,
        const QString &eventId, const QVariantMap &params,
        std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        m_usedPrepareForSource = true;
        m_source = source;
        m_model = m_context.modelForSource
            ? m_context.modelForSource(source, eventId) : nullptr;
        m_calls.append({ source, m_model });
        JobRequest request;
        request.capability = m_capability;
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.payload = QByteArrayLiteral("hello");
        request.params = QJsonObject::fromVariantMap(params);
        if (done)
            done(request, ErrorCode::None);
    }

    const lightning::ai::SourceScope &source() const { return m_source; }
    TimelineModel *resolvedModel() const { return m_model; }
    bool usedPrepareForSource() const { return m_usedPrepareForSource; }
    const QList<Call> &calls() const { return m_calls; }

private:
    lightning::ai::PreparerContext m_context;
    Capability m_capability = Capability::Transcription;
    lightning::ai::SourceScope m_source;
    TimelineModel *m_model = nullptr;
    bool m_usedPrepareForSource = false;
    QList<Call> m_calls;
};
#endif

class ImmediatePreparer final : public SourcePreparer
{
public:
    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    bool acceptsCapturedSource() const override { return true; }
#endif

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.roomId = roomId;
        request.source.eventIds = {eventId};
        request.payload = QByteArrayLiteral("hello");
        request.params = QJsonObject::fromVariantMap(params);
        done(request, ErrorCode::None);
    }
};

class CapabilityPreparer final : public SourcePreparer
{
public:
    explicit CapabilityPreparer(Capability capability)
        : m_capability(capability)
    {
    }

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    bool acceptsCapturedSource() const override { return true; }
#endif

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        JobRequest request;
        request.capability = m_capability;
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.payload = QByteArrayLiteral("hello");
        request.params = QJsonObject::fromVariantMap(params);
        done(request, ErrorCode::None);
    }

private:
    Capability m_capability;
};

class LegacyPreparer final : public SourcePreparer
{
public:
    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        ++prepareCalls;
        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.payload = QByteArrayLiteral("hello");
        done(request, ErrorCode::None);
    }

    int prepareCalls = 0;
};

class FakeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    quint64 hello() override
    {
        const quint64 id = ++m_nextRequest;
        QJsonArray capabilities;
        for (const char *id : { "transcription", "ocr", "translation", "dictation",
                                "summarization" })
            capabilities.append(QString::fromLatin1(id));
        QJsonObject helloValue{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"), capabilities },
            { QStringLiteral("modelFormats"), QJsonArray{ QStringLiteral("mock") } },
        };
        const quint64 id = ++m_nextRequest;
        emit helloFinished(id, true, helloValue);
        return id;
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &path, Capability capability, int threads) override
    {
        return loadModels({ path }, capability, threads);
    }
    quint64 loadModels(const QStringList &paths, Capability, int) override
    {
        const quint64 id = ++m_nextRequest;
        m_loadedModel = paths.value(0);
        emit loadFinished(id, true, QString());
        return id;
    }
    QString loadedModel() const override { return m_loadedModel; }
    void run(quint64 jobId, const JobRequest &request) override
    {
        runs.append(request);
        requests.insert(jobId, request);
        pending.append(jobId);
    }
    void cancel(quint64 jobId) override { cancels.append(jobId); }
    void shutdown() override { m_loadedModel.clear(); }

    void finishNext()
    {
        if (pending.isEmpty())
            return;
        const quint64 id = pending.takeFirst();
        const JobRequest request = requests.take(id);
        JobResult result;
        result.jobId = id;
        result.capability = request.capability;
        const QString tag = request.params.value(QStringLiteral("tag")).toString();
        result.text = tag.isEmpty() ? QStringLiteral("mock transcript") : tag;
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");
        result.source = request.source;
        emit jobFinished(result);
    }

    void resetState()
    {
        runs.clear();
        pending.clear();
        cancels.clear();
        requests.clear();
        m_loadedModel.clear();
    }

    QList<JobRequest> runs;
    QList<quint64> pending;
    QList<quint64> cancels;
    QHash<quint64, JobRequest> requests;

private:
    quint64 m_nextRequest = 0;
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

QVariantMap aiResult(const AiController *controller, const QString &eventId)
{
    return controller->result(eventId, QStringLiteral("transcription"));
}

QString aiState(const AiController *controller, const QString &eventId)
{
    return aiResult(controller, eventId).value(QStringLiteral("state")).toString();
}

} // namespace

class AiLifecycleTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    FakeFactory m_factory;
    std::unique_ptr<AiController> m_controller;

    QString storeRoot() const
    {
        return QString::fromUtf8(qgetenv("XDG_DATA_HOME"))
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeModel(const QString &id, Capability capability)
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
              QJsonArray{ lightning::ai::capabilityId(capability) } },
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

    AiController *makeController()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        m_controller = std::make_unique<AiController>(nullptr, &m_factory);
        m_controller->engineRegistry()->setSearchDirectoriesForTest(
            { engineDirectory() });
        m_controller->modelManager()->rescan();
        enable(m_controller.get());
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<ImmediatePreparer>());
        return m_controller.get();
    }

    static void enable(AiController *controller)
    {
        controller->setEnabled(true);
        controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        controller->setLabsVisible(true);
        controller->selectModel(QStringLiteral("transcription"),
                                QStringLiteral("mock-a"));
    }

    AiController *aiForApp(AppController &app)
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        auto *ai = qobject_cast<AiController *>(app.ai());
        if (!ai)
            return nullptr;
        ai->engineRegistry()->setSearchDirectoriesForTest({ engineDirectory() });
        ai->modelManager()->rescan();
        enable(ai);
        return ai;
    }

    bool signIn(AppController &app, const QString &userId)
    {
        if (!app.settings()->hasSavedAccount(userId)) {
            const QString hs = userId == kBob ? kHsTwo : kHsOne;
            const QString device = userId == kBob
                ? QStringLiteral("BOBDEV") : QStringLiteral("ALICEDEV");
            const QString token = userId == kBob
                ? QStringLiteral("bob-token-fixture")
                : QStringLiteral("alice-token-fixture");
            app.settings()->saveSession(hs, userId, device, token);
        }
        app.switchToAccount(userId);
        if (!QTest::qWaitFor([&app, userId] {
                return !app.accountSwitching()
                    && app.auth()->currentUserId() == userId;
            }, 5000))
            return false;
        return true;
    }

    static void saveBob(SettingsManager *settings)
    {
        settings->saveSession(kHsTwo, kBob, QStringLiteral("BOBDEV"),
                              QStringLiteral("bob-token-fixture"));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        isolateSettings(m_configHome.path(), m_dataHome.path(),
                        "ai-lifecycle-test");
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        qRegisterMetaType<JobResult>("lightning::ai::JobResult");
    }

    void init()
    {
        m_controller.reset();
        clearSettings();
        QDir(storeRoot()).removeRecursively();
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        m_factory.runtime.resetState();
    }

    void cleanup() { m_controller.reset(); }

    void queuedJobRetargetCancelsOnlyThatPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QString heldEvent = QStringLiteral("$held");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, heldEvent,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, heldEvent), QStringLiteral("running"),
                                  15000);

        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second);
        QCOMPARE(second->roomId(), kRoomB);
        const QString secondPaneId = second->paneId();

        const QString queuedEvent = QStringLiteral("$queued");
        ai->runForEvent(QStringLiteral("transcription"), kRoomB, queuedEvent,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, queuedEvent),
                                  QStringLiteral("running"), 15000);

        app.panes()->setPaneTarget(secondPaneId, kRoomC,
                                   QString());
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, queuedEvent), QStringLiteral("none"),
                                  3000);

        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, heldEvent), QStringLiteral("done"),
                                  15000);
        QCOMPARE(aiResult(ai, heldEvent).value(QStringLiteral("text")).toString(),
                 QStringLiteral("mock transcript"));
        QTest::qWait(2000);
        QCOMPARE(aiState(ai, queuedEvent), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, queuedEvent).contains(QStringLiteral("text")));
    }

    void editDuringPreparationRejectsTheDispatch()
    {
        auto *controller = makeController();
        auto preparer = std::make_unique<MultiDeferredPreparer>();
        MultiDeferredPreparer *deferred = preparer.get();
        controller->registerPreparer(Capability::Transcription, std::move(preparer));

        const QString eventId = QStringLiteral("$edit-during-prepare");
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("queued"));
        QCOMPARE(deferred->count(), 1);

        controller->invalidateSource(kRoomA, eventId, false);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(controller, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));

        deferred->complete(0);
        QTest::qWait(100);
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(controller, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
    }

    void stalePreparationCannotFailTheSameKeyAfterClearAll()
    {
        auto *controller = makeController();
        auto preparer = std::make_unique<MultiDeferredPreparer>();
        MultiDeferredPreparer *deferred = preparer.get();
        controller->registerPreparer(Capability::Transcription, std::move(preparer));

        const QString eventId = QStringLiteral("$same-key");
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("queued"));
        QCOMPARE(deferred->count(), 1);

        controller->clearAll();
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("queued"));
        QCOMPARE(deferred->count(), 2);

        deferred->complete(0);
        QTest::qWait(100);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("queued"));
        QVERIFY(!aiResult(controller, eventId).contains(QStringLiteral("errorId")));

        deferred->complete(1);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("running"));
        m_factory.runtime.finishNext();
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("done"));
        QCOMPARE(aiResult(controller, eventId)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("mock transcript"));
    }

    void closingTheThreadPanelDropsTheRunningResult()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        ThreadController *thread = app.focusedPane()->thread();
        QVERIFY(thread);
        thread->openThread(kRoomA, roots.first());
        QTRY_VERIFY_WITH_TIMEOUT(thread->active(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(thread->model()->rowCount() > 0, 5000);
        QString eventId;
        for (int row = 0; row < thread->model()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = thread->model()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto viewState = [&] {
            return ai->resultForView(eventId, QStringLiteral("transcription"),
                                     thread->rootEventId())
                .value(QStringLiteral("state")).toString();
        };
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, thread->model()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(viewState(), QStringLiteral("running"), 15000);

        thread->close();
        QTRY_COMPARE_WITH_TIMEOUT(viewState(), QStringLiteral("none"), 3000);
        QTest::qWait(1500);
        QCOMPARE(viewState(), QStringLiteral("none"));
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void twoPanesInOneRoomKeepTheOriginatingPane()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        ConversationPane *first = app.focusedPane();
        QVERIFY(first);

        app.workspaces()->openInNewPane(kRoomA, roots.first());
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        QCOMPARE(second->roomId(), kRoomA);
        const QString secondPaneId = second->paneId();

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.panes()->focusPane(first->paneId());
        QCOMPARE(app.focusedPane(), first);
        app.panes()->setPaneTarget(secondPaneId, kRoomB, QString());
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("done"),
                                  15000);
        QCOMPARE(aiResult(ai, eventId).value(QStringLiteral("text")).toString(),
                 QStringLiteral("mock transcript"));
    }

    void supersededRunningJobCannotReplaceTheNewRequest()
    {
        auto *controller = makeController();
        const QString eventId = QStringLiteral("$superseded");
        QVariantMap oldParams;
        oldParams.insert(QStringLiteral("tag"), QStringLiteral("old"));
        QVariantMap newParams;
        newParams.insert(QStringLiteral("tag"), QStringLiteral("new"));

        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                                oldParams);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("running"));
        QCOMPARE(int(m_factory.runtime.runs.size()), 1);

        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                                newParams);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("running"));
        QCOMPARE(int(m_factory.runtime.cancels.size()), 1);

        m_factory.runtime.finishNext();
        QTest::qWait(100);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("running"));
        QVERIFY(!aiResult(controller, eventId).contains(QStringLiteral("text")));

        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 2);
        m_factory.runtime.finishNext();
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("done"));
        QCOMPARE(aiResult(controller, eventId)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("new"));
    }

    void missingModelDoesNotFallBackToFocus()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        QVERIFY(app.focusedPane());

        const QString eventId = QStringLiteral("$no-model");
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, nullptr), Q_ARG(QString, eventId),
            Q_ARG(QVariantMap, params)));
        QTest::qWait(100);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
    }

    void retryKeepsTheCapturedPaneAcrossFocusChanges()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomA, roots.first());
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        QCOMPARE(second->roomId(), kRoomA);
        app.panes()->focusPane(first->paneId());
        QCOMPARE(app.focusedPane(), first);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("done"),
                                  15000);

        app.panes()->focusPane(second->paneId());
        QCOMPARE(app.focusedPane(), second);
        ai->retry(eventId, QStringLiteral("transcription"));
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.panes()->setPaneTarget(second->paneId(), kRoomC, QString());
        QTest::qWait(300);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("running"));

        app.panes()->setPaneTarget(first->paneId(), kRoomB, QString());
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("none"),
                                  3000);
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void replacementInvalidatesTheOldEventAndLateCompletion()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        const QString eventId = QStringLiteral("$replaced-old");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        TimelineEvent replacement;
        replacement.roomId = kRoomA;
        replacement.eventId = QStringLiteral("$replaced-new");
        Q_EMIT mock->eventReplaced(kRoomA, eventId, replacement);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(ai, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));

        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(ai, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void paneScopedActionKeepsTheCapturedModelWhenFocusIsElsewhere()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomA, roots.first());
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        QCOMPARE(second->roomId(), kRoomA);

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.panes()->setPaneTarget(second->paneId(), kRoomB, QString());
        QTest::qWait(300);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("running"));

        app.panes()->setPaneTarget(first->paneId(), kRoomC, QString());
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("none"),
                                  3000);
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void preparerResolvesTheCapturedModelWhileFocusIsElsewhere()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomA, roots.first());
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        QCOMPARE(second->roomId(), kRoomA);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        const PaneSourceRef ref = app.panes()->captureSource(first->paneId());
        lightning::ai::SourceScope scope;
        scope.accountId = ref.accountUserId;
        scope.accountGeneration = ref.generation;
        scope.paneId = ref.paneId;
        scope.roomId = ref.roomId;
        scope.threadRootId = ref.threadRootId;
        scope.composerGeneration = ref.composerGeneration;

        lightning::ai::PreparerContext context;
        context.modelForSource =
            [&app](const lightning::ai::SourceScope &source,
                   const QString &id) { return app.aiModelForSource(source, id); };
        SourceCapturingPreparer preparer(context);
        preparer.prepareForSource(scope, kRoomA, eventId, {}, {});
        QCOMPARE(preparer.resolvedModel(), first->timeline());
        QCOMPARE(app.focusedPane(), second);
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void paneScopedActionUsesTheCapturedPreparerSource()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomA, roots.first());
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        QCOMPARE(second->roomId(), kRoomA);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        lightning::ai::PreparerContext context;
        context.modelForSource =
            [&app](const lightning::ai::SourceScope &source,
                   const QString &id) { return app.aiModelForSource(source, id); };
        auto preparer = std::make_unique<SourceCapturingPreparer>(context);
        SourceCapturingPreparer *captured = preparer.get();
        ai->registerPreparer(Capability::Transcription, std::move(preparer));
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        QVERIFY(app.canRunLocalAiForModel(QStringLiteral("transcription"),
                                           first->timeline(), eventId));
        QVERIFY(!app.canRunLocalAiForModel(QStringLiteral("transcription"),
                                            first->timeline(), QStringLiteral("$absent")));

        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));

        QVERIFY(captured->usedPrepareForSource());
        QCOMPARE(captured->source().paneId, first->paneId());
        QCOMPARE(captured->source().roomId, kRoomA);
        QCOMPARE(captured->resolvedModel(), first->timeline());
        QVERIFY(captured->resolvedModel() != second->timeline());
        QCOMPARE(app.focusedPane(), second);
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void redactionDropsRunningJobAndLateCompletion()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        const QString eventId = QStringLiteral("$redacted-running");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        Q_EMIT mock->eventRedacted(kRoomA, eventId);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void logoutDropsRunningJobAndLateCompletion()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        const QString eventId = QStringLiteral("$logout-running");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        Q_EMIT mock->loggedOut();
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void editThroughEventChangedAtReportsSourceChanged()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        const QString eventId = QStringLiteral("$edited-running");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        TimelineEvent edit;
        edit.roomId = kRoomA;
        edit.eventId = eventId;
        edit.edited = true;
        Q_EMIT mock->eventChangedAt(kRoomA, 0, edit);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(ai, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));

        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(ai, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void roomAndThreadActionsKeepTheirOwnView()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        ThreadController *thread = first->thread();
        QVERIFY(thread);
        thread->openThread(kRoomA, roots.first());
        QTRY_VERIFY_WITH_TIMEOUT(thread->active(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(thread->model()->rowCount() > 0, 5000);

        QString sharedEvent;
        for (int row = 0; row < thread->model()->rowCount() && sharedEvent.isEmpty();
             ++row) {
            const QString id = thread->model()
                                   ->index(row, 0)
                                   .data(TimelineModel::EventIdRole)
                                   .toString();
            if (!id.isEmpty()
                && !first->timeline()->messageDetails(id).isEmpty())
                sharedEvent = id;
        }
        QVERIFY(!sharedEvent.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        lightning::ai::PreparerContext context;
        context.modelForSource =
            [&app](const lightning::ai::SourceScope &source,
                   const QString &id) { return app.aiModelForSource(source, id); };
        auto preparer = std::make_unique<SourceCapturingPreparer>(
            context, Capability::Transcription);
        SourceCapturingPreparer *captured = preparer.get();
        ai->registerPreparer(Capability::Transcription, std::move(preparer));

        auto roomState = [&] {
            return ai->resultForView(sharedEvent, QStringLiteral("transcription"),
                                     QString())
                .value(QStringLiteral("state")).toString();
        };
        auto threadState = [&] {
            return ai->resultForView(sharedEvent, QStringLiteral("transcription"),
                                     roots.first())
                .value(QStringLiteral("state")).toString();
        };
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };

        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, sharedEvent), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(roomState(), QStringLiteral("running"), 15000);

        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, thread->model()),
            Q_ARG(QString, sharedEvent), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(threadState(), QStringLiteral("running"), 15000);

        QCOMPARE(captured->calls().size(), 2);
        QVERIFY(captured->calls().at(0).source.threadRootId.isEmpty());
        QCOMPARE(captured->calls().at(0).model, first->timeline());
        QCOMPARE(captured->calls().at(1).source.threadRootId, roots.first());
        QCOMPARE(captured->calls().at(1).model, thread->model());

        thread->close();
        QTRY_COMPARE_WITH_TIMEOUT(threadState(), QStringLiteral("none"), 3000);
        QTest::qWait(1500);
        QCOMPARE(threadState(), QStringLiteral("none"));
        QTRY_COMPARE_WITH_TIMEOUT(roomState(), QStringLiteral("done"), 15000);
        QCOMPARE(ai->resultForView(sharedEvent, QStringLiteral("transcription"),
                                   QString())
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("mock transcript"));
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void legacyPreparerCannotRunOnTheScopedPath()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QStringList roots = threadRoots(mock, kRoomA);
        QVERIFY(!roots.isEmpty());

        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomA, roots.first());
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        QCOMPARE(second->roomId(), kRoomA);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        auto legacy = std::make_unique<LegacyPreparer>();
        LegacyPreparer *legacyPreparer = legacy.get();
        ai->registerPreparer(Capability::Transcription, std::move(legacy));
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTest::qWait(300);
        QCOMPARE(legacyPreparer->prepareCalls, 0);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void reactionOnlyChangeKeepsTheResultAndRealEditInvalidates()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        int index = -1;
        QString eventId;
        QString body;
        QString formatted;
        for (int row = 0; row < first->timeline()->rowCount(); ++row) {
            const QModelIndex modelIndex = first->timeline()->index(row, 0);
            const QString id =
                modelIndex.data(TimelineModel::EventIdRole).toString();
            const QString text = modelIndex.data(TimelineModel::BodyRole).toString();
            if (id.isEmpty() || text.isEmpty())
                continue;
            index = row;
            eventId = id;
            body = text;
            formatted =
                modelIndex.data(TimelineModel::FormattedBodyRole).toString();
            break;
        }
        QVERIFY(index >= 0);
        QVERIFY(!eventId.isEmpty());

        TimelineEvent alreadyEdited;
        alreadyEdited.roomId = kRoomA;
        alreadyEdited.eventId = eventId;
        alreadyEdited.body = body;
        alreadyEdited.formattedBody = formatted;
        alreadyEdited.edited = true;
        Q_EMIT mock->eventChangedAt(kRoomA, index, alreadyEdited);
        QTest::qWait(100);

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("hold") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *other = app.focusedPane();
        QVERIFY(other && other->roomId() == kRoomB);
        app.panes()->setPaneTarget(other->paneId(), kRoomC, QString());
        QTest::qWait(100);
        QVERIFY(app.workspaces()->closePane(other->paneId()));
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 1, 3000);

        Q_EMIT mock->eventChangedAt(kRoomA, index, alreadyEdited);
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("running"));

        TimelineEvent realEdit = alreadyEdited;
        realEdit.body = body + QStringLiteral(" (real edit)");
        realEdit.formattedBody = formatted + QStringLiteral(" (real edit)");
        Q_EMIT mock->eventChangedAt(kRoomA, index, realEdit);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(ai, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));

        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(ai, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void lockingClearsTheCapturedSourceTracking()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);
        QCOMPARE(app.aiSourceTrackingCountForTest(), 1);

        auto *lock = app.appLock();
        QVERIFY(lock);
        lock->setScryptLogNForTest(10);
        QSignalSpy lockSpy(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret12"));
        QVERIFY(lockSpy.wait(8000));
        QVERIFY(lock->enabled());
        lock->lockNow();
        QVERIFY(lock->locked());

        QCOMPARE(app.aiSourceTrackingCountForTest(), 0);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void discardKeepsTheOtherCapabilityOnTheSameEvent()
    {
        writeModel(QStringLiteral("mock-a"), Capability::Transcription);
        writeModel(QStringLiteral("mock-b"), Capability::Translation);
        m_controller = std::make_unique<AiController>(nullptr, &m_factory);
        m_controller->engineRegistry()->setSearchDirectoriesForTest(
            { engineDirectory() });
        m_controller->modelManager()->rescan();
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_controller->setCapabilityEnabled(QStringLiteral("translation"), true);
        m_controller->setLabsVisible(true);
        m_controller->selectModel(QStringLiteral("transcription"),
                                  QStringLiteral("mock-a"));
        m_controller->selectModel(QStringLiteral("translation"),
                                  QStringLiteral("mock-b"));
        m_controller->registerPreparer(
            Capability::Transcription,
            std::make_unique<CapabilityPreparer>(Capability::Transcription));
        m_controller->registerPreparer(
            Capability::Translation,
            std::make_unique<CapabilityPreparer>(Capability::Translation));

        const QString eventId = QStringLiteral("$two-capabilities");
        m_controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(m_controller->result(eventId, QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("running"));
        m_factory.runtime.finishNext();
        QTRY_COMPARE(m_controller->result(eventId, QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        m_controller->runForEvent(QStringLiteral("translation"), kRoomA, eventId);
        QTRY_COMPARE(m_controller->result(eventId, QStringLiteral("translation"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("running"));
        m_factory.runtime.finishNext();
        QTRY_COMPARE(m_controller->result(eventId, QStringLiteral("translation"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));

        m_controller->discard(eventId, QStringLiteral("transcription"));
        QCOMPARE(m_controller->result(eventId, QStringLiteral("transcription"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
        QCOMPARE(m_controller->result(eventId, QStringLiteral("translation"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("done"));
        QVERIFY(m_controller->result(eventId, QStringLiteral("translation"))
                    .contains(QStringLiteral("text")));
    }

    void controllerRefusesAdmissionWhileBlocked()
    {
#ifdef LIGHTNING_AI_ADMISSION_GATE
        auto *controller = makeController();
        const QString eventId = QStringLiteral("$blocked-admission");
        controller->setAdmissionBlocked(true);
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTest::qWait(100);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("none"));
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);

        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.roomId = kRoomA;
        request.source.eventIds = { eventId };
        QCOMPARE(controller->submit(request), quint64(0));
        QCOMPARE(int(m_factory.runtime.runs.size()), 0);
#else
        QSKIP("admission gate is not on this tree");
#endif
    }

    void lockedAppRefusesNewActionAndPreparation()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        lightning::ai::PreparerContext context;
        context.modelForSource =
            [&app](const lightning::ai::SourceScope &source,
                   const QString &id) { return app.aiModelForSource(source, id); };
        auto preparer = std::make_unique<SourceCapturingPreparer>(context);
        SourceCapturingPreparer *captured = preparer.get();
        ai->registerPreparer(Capability::Transcription, std::move(preparer));
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        auto *lock = app.appLock();
        QVERIFY(lock);
        lock->setScryptLogNForTest(10);
        QSignalSpy lockSpy(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret12"));
        QVERIFY(lockSpy.wait(8000));
        lock->lockNow();
        QVERIFY(lock->locked());

        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTest::qWait(300);
        QVERIFY(captured->calls().isEmpty());
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QCOMPARE(app.aiSourceTrackingCountForTest(), 0);
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void switchingAccountRefusesAnOldSourceAction()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveBob(app.settings());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        lightning::ai::PreparerContext context;
        context.modelForSource =
            [&app](const lightning::ai::SourceScope &source,
                   const QString &id) { return app.aiModelForSource(source, id); };
        auto preparer = std::make_unique<SourceCapturingPreparer>(context);
        SourceCapturingPreparer *captured = preparer.get();
        ai->registerPreparer(Capability::Transcription, std::move(preparer));
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        QObject *staleModel = first->timeline();

        app.switchToAccount(kBob);
        QVERIFY(app.accountSwitching());
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };
        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, staleModel), Q_ARG(QString, eventId),
            Q_ARG(QVariantMap, params)));
        QTest::qWait(200);
        QVERIFY(captured->calls().isEmpty());
        QCOMPARE(app.aiSourceTrackingCountForTest(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void twoPanesSameRoomStayIndependentlyAddressable()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        ConversationPane *first = app.focusedPane();
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second && second != first);
        app.panes()->setPaneTarget(second->paneId(), kRoomA, QString());
        QTRY_COMPARE_WITH_TIMEOUT(second->roomId(), kRoomA, 3000);

        QString eventId;
        for (int row = 0; row < first->timeline()->rowCount() && eventId.isEmpty();
             ++row) {
            eventId = first->timeline()
                          ->index(row, 0)
                          .data(TimelineModel::EventIdRole)
                          .toString();
        }
        QVERIFY(!eventId.isEmpty());

        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);
        const QVariantMap params{ { QStringLiteral("mock"), QStringLiteral("slow") } };

        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, first->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(
            ai->resultForPane(first->paneId(), eventId,
                              QStringLiteral("transcription"), QString())
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("running"), 15000);

        QVERIFY(QMetaObject::invokeMethod(
            &app, "runLocalAiForModel",
            Q_ARG(QString, QStringLiteral("transcription")),
            Q_ARG(QObject *, second->timeline()),
            Q_ARG(QString, eventId), Q_ARG(QVariantMap, params)));
        QTRY_COMPARE_WITH_TIMEOUT(
            ai->resultForPane(second->paneId(), eventId,
                              QStringLiteral("transcription"), QString())
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("running"), 15000);

        app.panes()->setPaneTarget(second->paneId(), kRoomC, QString());
        QTRY_COMPARE_WITH_TIMEOUT(
            ai->resultForPane(second->paneId(), eventId,
                              QStringLiteral("transcription"), QString())
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("none"), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(
            ai->resultForPane(first->paneId(), eventId,
                              QStringLiteral("transcription"), QString())
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("done"), 15000);
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void retargetingThePaneDuringPreparationDropsTheRequest()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        auto preparer = std::make_unique<DeferredPreparer>();
        DeferredPreparer *deferred = preparer.get();
        ai->registerPreparer(Capability::Transcription, std::move(preparer));
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QString eventId = QStringLiteral("$preparing");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QVERIFY(deferred->waiting());
        QCOMPARE(aiState(ai, eventId), QStringLiteral("queued"));

        app.setCurrentRoomId(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.focusedPane()->roomId(), kRoomB, 3000);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));

        deferred->complete();
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void retargetingThePaneDuringRunDropsTheResult()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QString eventId = QStringLiteral("$running");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.setCurrentRoomId(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.focusedPane()->roomId(), kRoomB, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("none"),
                                  3000);

        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void closingThePaneDuringRunDropsTheResult()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        ConversationPane *second = app.focusedPane();
        QVERIFY(second);
        QCOMPARE(second->roomId(), kRoomB);
        const QString secondPaneId = second->paneId();

        const QString eventId = QStringLiteral("$closing");
        ai->runForEvent(QStringLiteral("transcription"), kRoomB, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        QVERIFY(app.workspaces()->closePane(secondPaneId));
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 1, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("none"),
                                  3000);
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void leavingTheRoomDropsTheRunningResult()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        ConversationPane *first = app.panes()->paneForRoom(kRoomA);
        QVERIFY(first);
        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);
        QCOMPARE(app.focusedPane()->roomId(), kRoomB);

        const QString eventId = QStringLiteral("$leaving");
        ai->runForEvent(QStringLiteral("transcription"), kRoomB, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.panes()->focusPane(first->paneId());
        QCOMPARE(app.focusedPane()->roomId(), kRoomA);
        Q_EMIT app.roomInfo()->roomLeft(kRoomB);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void lockingDropsTheRunningResultAndRejectsTheLateCompletion()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        auto *lock = app.appLock();
        QVERIFY(lock);
        lock->setScryptLogNForTest(10);
        QSignalSpy lockSpy(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret12"));
        QVERIFY(lockSpy.wait(8000));
        QVERIFY(lock->enabled());
        QVERIFY(!lock->locked());

        const QString eventId = QStringLiteral("$locking");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        lock->lockNow();
        QVERIFY(lock->locked());
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(ai, eventId).contains(QStringLiteral("text")));
    }

    void switchingAccountDropsTheRunningResult()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        saveBob(app.settings());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QString eventId = QStringLiteral("$switching");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.switchToAccount(kBob);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
        QTest::qWait(1500);
        QCOMPARE(aiState(ai, eventId), QStringLiteral("none"));
    }

    void openingAnotherPaneKeepsTheRunningSource()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        app.setCurrentRoomId(kRoomA);
        auto *ai = aiForApp(app);
        QVERIFY(ai);
        ai->registerPreparer(Capability::Transcription,
                             std::make_unique<ImmediatePreparer>());
        QTRY_COMPARE_WITH_TIMEOUT(ai->availability(QStringLiteral("transcription")),
                                  QStringLiteral("ready"), 10000);

        const QString eventId = QStringLiteral("$open-pane");
        ai->runForEvent(QStringLiteral("transcription"), kRoomA, eventId,
                        { { QStringLiteral("mock"), QStringLiteral("slow") } });
        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("running"),
                                  15000);

        app.workspaces()->openInNewPane(kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(app.panes()->rowCount(), 2, 3000);

        QTRY_COMPARE_WITH_TIMEOUT(aiState(ai, eventId), QStringLiteral("done"),
                                  15000);
        QCOMPARE(aiResult(ai, eventId).value(QStringLiteral("text")).toString(),
                 QStringLiteral("mock transcript"));
    }

    void editInvalidatesAndALateSuccessCannotRestoreTheResult()
    {
        auto *controller = makeController();
        const QString eventId = QStringLiteral("$edited");
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("running"));
        QCOMPARE(int(m_factory.runtime.runs.size()), 1);

        controller->invalidateSource(kRoomA, eventId, false);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(controller, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));

        m_factory.runtime.finishNext();
        QCOMPARE(aiState(controller, eventId), QStringLiteral("failed"));
        QCOMPARE(aiResult(controller, eventId)
                     .value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
        QVERIFY(!aiResult(controller, eventId).contains(QStringLiteral("text")));
    }

    void redactionRemovesTheStoredResult()
    {
        auto *controller = makeController();
        const QString eventId = QStringLiteral("$redacted");
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("running"));
        m_factory.runtime.finishNext();
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("done"));
        QVERIFY(aiResult(controller, eventId).contains(QStringLiteral("text")));

        controller->invalidateSource(kRoomA, eventId, true);
        QCOMPARE(aiState(controller, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(controller, eventId).contains(QStringLiteral("text")));
    }

    void lockClearsTheResultAndALateSuccessCannotRestoreIt()
    {
        auto *controller = makeController();
        const QString eventId = QStringLiteral("$locked");
        controller->runForEvent(QStringLiteral("transcription"), kRoomA, eventId);
        QTRY_COMPARE(aiState(controller, eventId), QStringLiteral("running"));

        controller->clearAll();
        QCOMPARE(aiState(controller, eventId), QStringLiteral("none"));

        m_factory.runtime.finishNext();
        QCOMPARE(aiState(controller, eventId), QStringLiteral("none"));
        QVERIFY(!aiResult(controller, eventId).contains(QStringLiteral("text")));
    }

    void disabledAiIsNotConstructedByLifecycleEvents()
    {
        AppController app(AppController::MockBackend, false, inMemoryKeyring());
        QVERIFY(signIn(app, kAlice));
        QCOMPARE(int(app.findChildren<AiController *>().size()), 0);

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->eventEdited(kRoomA, QStringLiteral("$edited"));
        Q_EMIT mock->eventRedacted(kRoomA, QStringLiteral("$redacted"));
        Q_EMIT app.roomInfo()->roomLeft(kRoomA);
        app.setCurrentRoomId(kRoomA);
        app.setCurrentRoomId(kRoomB);
        QCOMPARE(int(app.findChildren<AiController *>().size()), 0);

        saveBob(app.settings());
        app.switchToAccount(kBob);
        QTRY_VERIFY_WITH_TIMEOUT(!app.accountSwitching(), 5000);
        QCOMPARE(app.findChildren<AiController *>().size(), 0);

        auto *lock = app.appLock();
        QVERIFY(lock);
        lock->setScryptLogNForTest(10);
        QSignalSpy lockSpy(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret12"));
        QVERIFY(lockSpy.wait(8000));
        QVERIFY(lock->enabled());
        lock->lockNow();
        QVERIFY(lock->locked());
        QCOMPARE(int(app.findChildren<AiController *>().size()), 0);

        Q_EMIT mock->loggedOut();
        QCOMPARE(int(app.findChildren<AiController *>().size()), 0);
    }
};

QTEST_MAIN(AiLifecycleTest)
#include "AiLifecycleTest.moc"
