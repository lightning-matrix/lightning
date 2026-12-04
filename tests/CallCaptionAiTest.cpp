#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiJobManager.h"
#include "ai/AiModelManager.h"
#include "ai/AiRuntimeClient.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "calls/SfuCallController.h"
#include "calls/captions/AiCaptionRecognizer.h"
#include "calls/captions/CallCaptionController.h"
#include "calls/captions/CallCaptionModel.h"
#include "calls/captions/CaptionRecognizer.h"
#include "support/FakeCaptionRecognizer.h"
#ifdef HAVE_LIGHTNING_WEBRTC
#include "calls/SfuMediaEngine.h"
#endif

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

using lightning::ai::AiController;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kSampleRate = 16000;

QByteArray silenceS16(int ms)
{
    return QByteArray(ms * kSampleRate / 1000 * 2, '\0');
}

QByteArray toneS16(int ms, double amplitude = 0.5, double frequency = 440.0)
{
    const int samples = ms * kSampleRate / 1000;
    QByteArray out(samples * 2, '\0');
    auto *dest = reinterpret_cast<qint16 *>(out.data());
    for (int i = 0; i < samples; ++i) {
        const double value =
            amplitude * std::sin(2.0 * kPi * frequency * i / kSampleRate);
        dest[i] = static_cast<qint16>(
            std::lround(std::clamp(value, -1.0, 1.0) * 32767.0));
    }
    return out;
}

QByteArray burst()
{
    return toneS16(1000) + silenceS16(700);
}

QByteArray controllerBurst()
{
    return toneS16(300) + silenceS16(700);
}

class EventPreparer final : public lightning::ai::SourcePreparer
{
public:
    bool accepts(const QString &, const QString &) const override
    {
        return true;
    }

    void prepare(const QString &room, const QString &event,
                 const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done)
        override
    {
        JobRequest request;
        request.capability = Capability::Transcription;
        request.source.roomId = room;
        request.source.eventIds = {event};
        request.payload = burst();
        request.payloadInfo.insert(QStringLiteral("kind"),
                                   QStringLiteral("pcm16"));
        request.payloadInfo.insert(QStringLiteral("sampleRate"), 16000);
        done(request, ErrorCode::None);
    }
};

class FakeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    enum class Mode { Auto, Hold, Crash };

    QJsonObject helloValue() const
    {
        return QJsonObject{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("transcription") } },
            { QStringLiteral("modelFormats"),
              QJsonArray{ QStringLiteral("mock") } },
        };
    }

    quint64 hello() override
    {
        const quint64 id = ++m_nextRequest;
        Q_EMIT helloFinished(id, true, helloValue());
        return id;
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &, Capability, int) override { return 0; }
    quint64 loadModels(const QStringList &paths, Capability, int) override
    {
        m_loadedModel = paths.value(0);
        const quint64 id = ++m_nextRequest;
        Q_EMIT loadFinished(id, true, QString());
        return id;
    }
    void run(quint64 jobId, const JobRequest &request) override
    {
        runs.append(request);
        lastJobId = jobId;
        if (mode == Mode::Hold)
            return;
        if (mode == Mode::Crash) {
            finish(jobId, request, ErrorCode::RuntimeCrashed);
            return;
        }
        finish(jobId, request, ErrorCode::None);
    }
    void cancel(quint64 jobId) override
    {
        cancels.append(jobId);
    }
    void shutdown() override
    {
        ++shutdowns;
        m_loadedModel.clear();
    }
    QString loadedModel() const override { return m_loadedModel; }

    void finishHeld(quint64 jobId, ErrorCode error)
    {
        JobResult result;
        result.jobId = jobId;
        result.error = error;
        Q_EMIT jobFinished(result);
    }

private:
    void finish(quint64 jobId, const JobRequest &request, ErrorCode error)
    {
        JobResult result;
        result.jobId = jobId;
        result.capability = request.capability;
        result.error = error;
        result.source = request.source;
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");
        if (error == ErrorCode::None) {
            result.text = resultTexts.isEmpty()
                ? QStringLiteral("mock transcript")
                : resultTexts.takeFirst();
            result.language = QStringLiteral("en");
        }
        Q_EMIT jobFinished(result);
    }

public:
    Mode mode = Mode::Auto;
    quint64 lastJobId = 0;
    QStringList resultTexts;
    QList<JobRequest> runs;
    QList<quint64> cancels;
    int shutdowns = 0;

private:
    quint64 m_nextRequest = 0;
    QString m_loadedModel;
};

class FakeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        ++calls;
        return &runtime;
    }

    FakeRuntime runtime;
    int calls = 0;
};

QStringList filesUnder(const QString &root, const QString &skipPrefix)
{
    QStringList found;
    QDir dir(root);
    const QFileInfoList entries =
        dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
                          QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (!skipPrefix.isEmpty()
            && entry.absoluteFilePath().startsWith(skipPrefix)) {
            continue;
        }
        if (entry.isDir())
            found += filesUnder(entry.absoluteFilePath(), skipPrefix);
        else
            found.append(entry.absoluteFilePath());
    }
    found.sort();
    return found;
}

} // namespace

class CallCaptionAiTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_cacheHome;
    QTemporaryDir m_runtimeDir;
    FakeFactory m_factory;
    std::unique_ptr<AiController> m_controller;
    std::unique_ptr<AiCaptionRecognizer> m_recognizer;

    void resetDirs()
    {
        QDir(m_dataHome.path()).removeRecursively();
        QDir(m_configHome.path()).removeRecursively();
        QDir(m_cacheHome.path()).removeRecursively();
        QDir().mkpath(m_dataHome.path());
        QDir().mkpath(m_configHome.path());
        QDir().mkpath(m_cacheHome.path());
        QDir().mkpath(m_runtimeDir.path());
        QFile runtime(m_runtimeDir.path()
                      + QStringLiteral("/lightning-ai-mock"));
        if (!runtime.exists()) {
            runtime.open(QIODevice::WriteOnly);
            runtime.write("#!/bin/sh\n");
            runtime.close();
        }
    }

    void writeModel(AiController &controller, const QString &id,
                    const QString &capability = QStringLiteral("transcription"))
    {
        const QString dir = controller.modelManager()->storeRoot()
            + QStringLiteral("/mock/") + id;
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();
        const QJsonObject record{
            { QStringLiteral("id"), id },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), id },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"), QJsonArray{ capability } },
            { QStringLiteral("languages"),
              QJsonArray{ QStringLiteral("en"), QStringLiteral("de") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{
                  { QStringLiteral("name"), QStringLiteral("model.bin") },
                  { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void makeController(bool withModel)
    {
        m_controller = std::make_unique<AiController>(nullptr, &m_factory);
        m_controller->setAccount(QStringLiteral("@tester:example.org"));
        m_controller->engineRegistry()->setSearchDirectoriesForTest(
            { m_runtimeDir.path() });
        if (withModel)
            writeModel(*m_controller, QStringLiteral("mock-transcription"));
    }

    void enableTranscription()
    {
        m_controller->setEnabled(true);
        m_controller->setCapabilityEnabled(QStringLiteral("transcription"),
                                           true);
        m_controller->setLabsVisible(true);
    }

    void makeRecognizer(AiController *controller = nullptr)
    {
        m_recognizer = std::make_unique<AiCaptionRecognizer>(
            controller ? controller : m_controller.get(),
            [] { return QStringLiteral("!call:test"); });
    }

    static QList<CaptionSegment> finalSegments(const QSignalSpy &spy)
    {
        QList<CaptionSegment> result;
        for (const QList<QVariant> &arguments : spy) {
            const CaptionSegment segment =
                arguments.at(0).value<CaptionSegment>();
            if (segment.final)
                result.append(segment);
        }
        return result;
    }

    static QList<CaptionSegment> provisionalSegments(const QSignalSpy &spy)
    {
        QList<CaptionSegment> result;
        for (const QList<QVariant> &arguments : spy) {
            const CaptionSegment segment =
                arguments.at(0).value<CaptionSegment>();
            if (!segment.final)
                result.append(segment);
        }
        return result;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_cacheHome.isValid());
        QVERIFY(m_runtimeDir.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_CACHE_HOME", m_cacheHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        qRegisterMetaType<CaptionStreamId>("CaptionStreamId");
        qRegisterMetaType<CaptionSegment>("CaptionSegment");
        qRegisterMetaType<lightning::ai::JobResult>("lightning::ai::JobResult");
    }

    void init()
    {
        m_recognizer.reset();
        m_controller.reset();
        m_factory.calls = 0;
        m_factory.runtime.mode = FakeRuntime::Mode::Auto;
        m_factory.runtime.lastJobId = 0;
        m_factory.runtime.resultTexts.clear();
        m_factory.runtime.runs.clear();
        m_factory.runtime.cancels.clear();
        m_factory.runtime.shutdowns = 0;
        QSettings().clear();
        resetDirs();
    }

    void cleanup()
    {
        m_recognizer.reset();
        m_controller.reset();
        QSettings().clear();
        QDir(m_dataHome.path()).removeRecursively();
        QDir(m_configHome.path()).removeRecursively();
        QDir(m_cacheHome.path()).removeRecursively();
    }

    void masterOffNeverSpawns()
    {
        makeController(false);
        makeRecognizer();
        const CaptionStreamId id{ 1, 1, 1 };
        QCOMPARE(m_recognizer->availability(), QStringLiteral("unavailable"));
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTest::qWait(50);
        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_controller->spawnCountForTest(), 0);
        QVERIFY(m_factory.runtime.runs.isEmpty());

        enableTranscription();
        m_controller->setEnabled(false);
        QCOMPARE(m_recognizer->availability(), QStringLiteral("unavailable"));
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTest::qWait(50);
        QCOMPARE(m_factory.calls, 0);
        QVERIFY(m_factory.runtime.runs.isEmpty());
    }

    void missingModelReportsAndSpawnsNothing()
    {
        makeController(false);
        enableTranscription();
        makeRecognizer();
        QCOMPARE(m_recognizer->availability(), QStringLiteral("model_missing"));
        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTest::qWait(50);
        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_controller->spawnCountForTest(), 0);
        QVERIFY(m_factory.runtime.runs.isEmpty());
    }

    void twoUtterancesSubmitTranscriptionJobs()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        QCOMPARE(m_recognizer->availability(), QStringLiteral("ready"));
        QSignalSpy segments(m_recognizer.get(), &CaptionRecognizer::segment);
        m_factory.runtime.resultTexts = { QStringLiteral("first"),
                                          QStringLiteral("second") };

        const CaptionStreamId id{ 7, 3, 42 };
        m_recognizer->start(id, QStringLiteral("de"));
        m_recognizer->feed(CaptionPcmChunk{
            id, burst() + burst(), 0, false });

        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        for (const JobRequest &request : m_factory.runtime.runs) {
            QVERIFY(request.capability == Capability::Transcription);
            QCOMPARE(request.source.roomId, QStringLiteral("!call:test"));
            QVERIFY(request.source.eventIds.isEmpty());
            QCOMPARE(request.source.contentHash.size(), 32);
            QCOMPARE(request.payloadInfo.value(QStringLiteral("kind")).toString(),
                     QStringLiteral("pcm16"));
            QCOMPARE(request.payloadInfo.value(QStringLiteral("sampleRate")).toInt(),
                     16000);
            QCOMPARE(request.params.value(QStringLiteral("language")).toString(),
                     QStringLiteral("de"));
            QVERIFY(request.origin == lightning::ai::WorkOrigin::CallCaptions);
        }

        QTRY_COMPARE(finalSegments(segments).size(), 2);
        const QList<CaptionSegment> finals = finalSegments(segments);
        QCOMPARE(finals.at(0).text, QStringLiteral("first"));
        QCOMPARE(finals.at(1).text, QStringLiteral("second"));
        QVERIFY(finals.at(0).id == id);
        QVERIFY(finals.at(1).sequence > finals.at(0).sequence);
        QVERIFY(!provisionalSegments(segments).isEmpty());
    }

    void stalledWorkerKeepsOneWaitingUtterance()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        QSignalSpy lagging(m_recognizer.get(), &CaptionRecognizer::lagging);

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        QByteArray audio;
        for (int i = 0; i < 36; ++i)
            audio += burst();
        m_recognizer->feed(CaptionPcmChunk{ id, audio, 0, false });

        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(!lagging.isEmpty());

        QVERIFY2(m_recognizer->bufferedBytesForTest() <= 15 * kSampleRate * 2,
                 "recognizer buffered more than 15 seconds of PCM");
        QCOMPARE(m_factory.runtime.runs.size(), 1);
    }

    void continuousSpeechStaysWithinTheSharedPcmBudget()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        QSignalSpy lagging(m_recognizer.get(), &CaptionRecognizer::lagging);
        QSignalSpy segments(m_recognizer.get(), &CaptionRecognizer::segment);
        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        const QByteArray audio = toneS16(250);
        for (int elapsed = 0; elapsed < 60000; elapsed += 250) {
            m_recognizer->feed(CaptionPcmChunk{ id, audio, elapsed * 1000, false });
            QVERIFY2(m_recognizer->bufferedBytesForTest() <= 15 * kSampleRate * 2,
                     "continuous speech exceeded the 15-second PCM budget");
        }
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(!lagging.isEmpty());
        QVERIFY(lagging.last().at(1).toBool());

        JobResult complete;
        complete.jobId = m_factory.runtime.lastJobId;
        complete.capability = Capability::Transcription;
        complete.source = m_factory.runtime.runs.first().source;
        complete.text = QStringLiteral("first");
        m_factory.runtime.mode = FakeRuntime::Mode::Auto;
        Q_EMIT m_factory.runtime.jobFinished(complete);
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 60000000, false });
        QTRY_VERIFY(provisionalSegments(segments).size() >= 2);
        QVERIFY(provisionalSegments(segments).last().startMs >= 15000);
        m_recognizer->stop();
        QCOMPARE(m_recognizer->bufferedBytesForTest(), qint64(0));
    }

    void pendingResultSignalRespectsValidation_data()
    {
        QTest::addColumn<bool>("switchAccount");
        QTest::newRow("changed-source") << false;
        QTest::newRow("account-switch-during-revision") << true;
    }

    void pendingResultSignalRespectsValidation()
    {
        QFETCH(bool, switchAccount);
        makeController(true);
        enableTranscription();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        m_controller->registerPreparer(Capability::Transcription,
                                       std::make_unique<EventPreparer>());
        const auto sourceCurrent = std::make_shared<bool>(true);
        m_controller->setSourceValidator(
            [sourceCurrent](const lightning::ai::JobSource &) {
                return *sourceCurrent;
            });
        QSignalSpy results(m_controller.get(), &AiController::jobResult);
        m_controller->runForEvent(QStringLiteral("transcription"),
                                   QStringLiteral("!call:test"),
                                   QStringLiteral("$source:test"));
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        if (switchAccount) {
            connect(m_controller.get(), &AiController::revisionChanged,
                    m_controller.get(),
                    [controller = m_controller.get(),
                     once = std::make_shared<bool>(false)] {
                if (*once)
                    return;
                *once = true;
                controller->setAccount(QStringLiteral("@next:example.org"));
            });
        } else {
            *sourceCurrent = false;
        }

        JobResult complete;
        complete.jobId = m_factory.runtime.lastJobId;
        complete.capability = Capability::Transcription;
        complete.source = m_factory.runtime.runs.first().source;
        complete.text = QStringLiteral("discarded transcript");
        complete.language = QStringLiteral("en");
        complete.extra.insert(QStringLiteral("text"), complete.text);
        Q_EMIT m_factory.runtime.jobFinished(complete);
        if (switchAccount) {
            QCOMPARE(m_controller->accountId(),
                     QStringLiteral("@next:example.org"));
            QVERIFY(results.isEmpty());
        } else {
            QCOMPARE(results.size(), 1);
            const JobResult published = results.first().at(0).value<JobResult>();
            QVERIFY(published.error == ErrorCode::SourceChanged);
            QVERIFY(published.text.isEmpty());
            QVERIFY(published.segments.isEmpty());
            QVERIFY(published.language.isEmpty());
            QVERIFY(published.extra.isEmpty());
        }
    }

    void crashesRestartTwiceThenFail()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Crash;
        QSignalSpy failed(m_recognizer.get(), &CaptionRecognizer::failed);

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });

        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("runtime"));
        QCOMPARE(m_factory.runtime.runs.size(), 3);
    }

    void stopCancelsAndLateTextIsIgnored()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        QSignalSpy segments(m_recognizer.get(), &CaptionRecognizer::segment);

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 jobId = m_recognizer->inFlightJobForTest();
        QVERIFY(jobId != 0);

        m_recognizer->stop();
        QTRY_VERIFY(!m_factory.runtime.cancels.isEmpty());

        JobResult late;
        late.jobId = jobId;
        late.capability = Capability::Transcription;
        late.text = QStringLiteral("late");
        QVERIFY(QMetaObject::invokeMethod(
            m_controller.get(), "jobResult", Qt::DirectConnection,
            Q_ARG(lightning::ai::JobResult, late)));

        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTest::qWait(50);
        QCOMPARE(m_factory.runtime.runs.size(), 1);
        QVERIFY(finalSegments(segments).isEmpty());
    }

    void previousStreamResultIsDropped()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        QSignalSpy segments(m_recognizer.get(), &CaptionRecognizer::segment);

        const CaptionStreamId first{ 1, 1, 1 };
        m_recognizer->start(first, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ first, burst(), 0, false });
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);
        const quint64 firstJob = m_recognizer->inFlightJobForTest();
        QVERIFY(firstJob != 0);

        const quint64 firstInternal = m_factory.runtime.lastJobId;
        const CaptionStreamId second{ 1, 2, 2 };
        m_recognizer->start(second, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ second, burst(), 0, false });
        const quint64 secondJob = m_recognizer->inFlightJobForTest();
        QVERIFY(secondJob != 0);
        QVERIFY(secondJob != firstJob);
        // The stopped job never settles in a real client either; freeing the
        // single runtime slot lets the second stream's job run.
        m_factory.runtime.finishHeld(firstInternal, ErrorCode::Cancelled);
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);

        JobResult stale;
        stale.jobId = firstJob;
        stale.capability = Capability::Transcription;
        stale.text = QStringLiteral("stale");
        QVERIFY(QMetaObject::invokeMethod(
            m_controller.get(), "jobResult", Qt::DirectConnection,
            Q_ARG(lightning::ai::JobResult, stale)));

        JobResult fresh;
        fresh.jobId = secondJob;
        fresh.capability = Capability::Transcription;
        fresh.text = QStringLiteral("fresh");
        QVERIFY(QMetaObject::invokeMethod(
            m_controller.get(), "jobResult", Qt::DirectConnection,
            Q_ARG(lightning::ai::JobResult, fresh)));

        const QList<CaptionSegment> finals = finalSegments(segments);
        QCOMPARE(finals.size(), 1);
        QVERIFY(finals.first().id == second);
        QCOMPARE(finals.first().text, QStringLiteral("fresh"));
    }

    void bracketedNonSpeechIsDropped()
    {
        makeController(true);
        enableTranscription();
        AiCaptionRecognizer recognizer(
            m_controller.get(), [] { return QStringLiteral("!call:test"); });
        CallCaptionController controller;
        controller.setRecognizer(&recognizer);
        controller.setCallContext(1, 1, true);
        m_factory.runtime.resultTexts = {
            QStringLiteral("[BLANK_AUDIO]"),
            QStringLiteral("(music)"),
            QString(),
            QStringLiteral("hello (music)"),
        };

        controller.setEnabledForCall(true);
        QCOMPARE(controller.state(), QStringLiteral("running"));
        const QByteArray audio = controllerBurst() + controllerBurst()
            + controllerBurst() + controllerBurst();
        controller.mixer()->push(
            QStringLiteral("remote"), 1,
            reinterpret_cast<const qint16 *>(audio.constData()),
            int(audio.size() / 2), 0);

        auto *model = qobject_cast<CallCaptionModel *>(controller.segments());
        QVERIFY(model);
        QTRY_COMPARE_WITH_TIMEOUT(m_factory.runtime.runs.size(), 4, 20000);
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 1, 20000);
        const CaptionSegment shown = model->segments().first();
        QCOMPARE(shown.text, QStringLiteral("hello"));
        QVERIFY(shown.final);
        QVERIFY(shown.text != QStringLiteral("…"));
        controller.setEnabledForCall(false);
    }

    void lateOldStreamEmptyCompletionIsDropped()
    {
        CallCaptionController controller;
        FakeCaptionRecognizer fake;
        controller.setRecognizer(&fake);
        auto *model = qobject_cast<CallCaptionModel *>(controller.segments());
        QVERIFY(model);

        controller.setCallContext(1, 1, true);
        controller.setEnabledForCall(true);
        const CaptionStreamId first = fake.startedId();
        QVERIFY(first.requestSerial != 0);

        CaptionSegment provisional;
        provisional.id = first;
        provisional.sequence = 1;
        provisional.text = QStringLiteral("…");
        provisional.final = false;
        fake.emitSegment(provisional);
        QCOMPARE(model->rowCount(), 1);

        controller.setCallContext(1, 2, true);
        controller.setEnabledForCall(true);
        const CaptionStreamId second = fake.startedId();
        QVERIFY(second != first);
        provisional.id = second;
        fake.emitSegment(provisional);
        QCOMPARE(model->rowCount(), 1);
        QVERIFY(model->segments().first().id == second);

        CaptionSegment late;
        late.id = first;
        late.sequence = 1;
        late.final = true;
        fake.emitSegment(late);
        QCOMPARE(model->rowCount(), 1);
        QVERIFY(model->segments().first().id == second);
        QCOMPARE(model->segments().first().text, QStringLiteral("…"));

        CaptionSegment complete;
        complete.id = second;
        complete.sequence = 1;
        complete.final = true;
        fake.emitSegment(complete);
        QCOMPARE(model->rowCount(), 0);
    }

    void realMockRuntimeProducesNoFiles()
    {
        AiController controller(nullptr);
        controller.setAccount(QStringLiteral("@tester:example.org"));
        controller.engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QStringLiteral(AI_MOCK_RUNTIME)).absolutePath() });
        writeModel(controller, QStringLiteral("mock-transcription"));
        controller.setEnabled(true);
        controller.setCapabilityEnabled(QStringLiteral("transcription"), true);
        controller.setLabsVisible(true);
        QCOMPARE(controller.availability(QStringLiteral("transcription")),
                 QStringLiteral("ready"));

        QDir modelDir(
            QFileInfo(controller.modelManager()->storeRoot()).absolutePath());
        const QString modelStore = modelDir.absolutePath();
        QDir primaryDir = modelDir;
        QVERIFY(primaryDir.cdUp());
        QVERIFY(primaryDir.cdUp());
        const QString primaryRoot = primaryDir.absolutePath();
        const QStringList before = filesUnder(primaryRoot, modelStore);
        const QStringList configBefore =
            filesUnder(m_configHome.path(), QString());
        const QStringList cacheBefore =
            filesUnder(m_cacheHome.path(), QString());

        AiCaptionRecognizer recognizer(
            &controller, [] { return QStringLiteral("!call:test"); });
        QSignalSpy segments(&recognizer, &CaptionRecognizer::segment);
        QSignalSpy results(&controller, &AiController::jobResult);
        const CaptionStreamId id{ 1, 1, 1 };
        recognizer.start(id, QStringLiteral("auto"));
        recognizer.feed(CaptionPcmChunk{ id, burst(), 0, false });

        QTRY_VERIFY_WITH_TIMEOUT(!finalSegments(segments).isEmpty(), 20000);
        QCOMPARE(finalSegments(segments).first().text,
                 QStringLiteral("mock transcript"));
        QVERIFY(controller.spawnCountForTest() >= 1);
        QCOMPARE(results.size(), 1);
        const auto result = results.first().at(0).value<JobResult>();
        QVERIFY(result.jobId != 0);
        QVERIFY(!controller.submitResult(result.jobId).has_value());
        recognizer.stop();
        QTest::qWait(50);

        QCOMPARE(filesUnder(primaryRoot, modelStore), before);
        QCOMPARE(filesUnder(m_configHome.path(), QString()), configBefore);
        QCOMPARE(filesUnder(m_cacheHome.path(), QString()), cacheBefore);
    }

    void withoutTheRuntimeNoProcessStarts()
    {
        QTemporaryDir emptyRuntime;
        QVERIFY(emptyRuntime.isValid());
        m_controller = std::make_unique<AiController>(nullptr, &m_factory);
        m_controller->setAccount(QStringLiteral("@tester:example.org"));
        m_controller->engineRegistry()->setSearchDirectoriesForTest(
            { emptyRuntime.path() });
        enableTranscription();
        makeRecognizer();
        QCOMPARE(m_recognizer->availability(), QStringLiteral("unavailable"));
        QVERIFY2(m_recognizer->availabilityText().contains(
                     QStringLiteral("Not installed in this build")),
                 qPrintable(m_recognizer->availabilityText()));

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTest::qWait(1000);
        QCOMPARE(m_factory.calls, 0);
        QCOMPARE(m_controller->spawnCountForTest(), 0);
        QVERIFY(m_factory.runtime.runs.isEmpty());
    }

    void timedOutWorkerRestartsTwiceThenFails()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        QSignalSpy failed(m_recognizer.get(), &CaptionRecognizer::failed);

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);

        auto timeoutInFlight = [this] {
            QVERIFY(m_recognizer->inFlightJobForTest() != 0);
            m_factory.runtime.finishHeld(m_factory.runtime.lastJobId,
                                         ErrorCode::Timeout);
        };
        timeoutInFlight();
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        timeoutInFlight();
        QTRY_COMPARE(m_factory.runtime.runs.size(), 3);
        timeoutInFlight();

        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("runtime"));
        QCOMPARE(m_factory.runtime.runs.size(), 3);
    }

    void modelMissingAndCorruptResultsAreBounded()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        QSignalSpy segments(m_recognizer.get(), &CaptionRecognizer::segment);
        QSignalSpy availability(m_recognizer.get(),
                                &CaptionRecognizer::availabilityChanged);
        QSignalSpy failed(m_recognizer.get(), &CaptionRecognizer::failed);

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTRY_COMPARE(m_factory.runtime.runs.size(), 1);

        QVERIFY(m_recognizer->inFlightJobForTest() != 0);
        m_factory.runtime.finishHeld(m_factory.runtime.lastJobId,
                                     ErrorCode::ModelMissing);
        QTRY_VERIFY(!availability.isEmpty());
        QVERIFY(finalSegments(segments).isEmpty());

        m_recognizer->start(id, QStringLiteral("auto"));
        m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
        QTRY_COMPARE(m_factory.runtime.runs.size(), 2);
        QVERIFY(m_recognizer->inFlightJobForTest() != 0);
        m_factory.runtime.finishHeld(m_factory.runtime.lastJobId,
                                     ErrorCode::ModelIncompatible);
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(1).toString(),
                 QStringLiteral("model_incompatible"));
        QVERIFY(finalSegments(segments).isEmpty());
    }

    void rapidTogglesLeaveNoQueuedCaptionJobs()
    {
        makeController(true);
        enableTranscription();
        makeRecognizer();
        m_factory.runtime.mode = FakeRuntime::Mode::Hold;
        auto *jobs = m_controller->findChild<lightning::ai::AiJobManager *>();
        QVERIFY(jobs);

        const CaptionStreamId id{ 1, 1, 1 };
        for (int i = 0; i < 20; ++i) {
            m_recognizer->start(id, QStringLiteral("auto"));
            m_recognizer->feed(CaptionPcmChunk{ id, burst(), 0, false });
            QTRY_COMPARE(m_factory.runtime.runs.size(), i + 1);
            QVERIFY(m_recognizer->inFlightJobForTest() != 0);
            const quint64 job = m_factory.runtime.lastJobId;
            m_recognizer->stop();
            QTRY_VERIFY(m_factory.runtime.cancels.contains(job));
            QCOMPARE(jobs->queuedCount(Capability::Transcription), 0);
            QCOMPARE(m_recognizer->inFlightJobForTest(), quint64(0));
            QCOMPARE(m_recognizer->bufferedBytesForTest(), qint64(0));
            m_factory.runtime.finishHeld(job, ErrorCode::Cancelled);
        }
        QTest::qWait(50);
        QCOMPARE(jobs->queuedCount(Capability::Transcription), 0);
        QCOMPARE(m_recognizer->inFlightJobForTest(), quint64(0));
        QCOMPARE(m_recognizer->bufferedBytesForTest(), qint64(0));
        QCOMPARE(m_factory.runtime.runs.size(), 20);
    }

    void aKnownCaptionPhraseNeverReachesTheLog()
    {
        static QStringList captured;
        captured.clear();
        const QtMessageHandler previous = qInstallMessageHandler(
            [](QtMsgType, const QMessageLogContext &, const QString &message) {
                captured.append(message);
            });
        QLoggingCategory::setFilterRules(
            QStringLiteral("lightning.calls.captions.debug=true"));
        auto restoreLogging = qScopeGuard([previous] {
            qInstallMessageHandler(previous);
            QLoggingCategory::setFilterRules(QString());
        });
        Q_UNUSED(restoreLogging);

        makeController(true);
        enableTranscription();
        makeRecognizer();
        const QString phrase = QStringLiteral("PRIVATE-CAPTION-PHRASE");
        const QByteArray marker = QByteArrayLiteral("PRIVATE-PCM-MARKER");
        m_factory.runtime.resultTexts = { phrase };
        QSignalSpy segments(m_recognizer.get(), &CaptionRecognizer::segment);

        const CaptionStreamId id{ 1, 1, 1 };
        m_recognizer->start(id, QStringLiteral("auto"));
        QByteArray pcm = burst();
        pcm.replace(0, marker.size(), marker);
        m_recognizer->feed(CaptionPcmChunk{ id, pcm, 0, false });
        QTRY_VERIFY(!finalSegments(segments).isEmpty());
        QCOMPARE(finalSegments(segments).first().text, phrase);
        m_recognizer->stop();
        QTest::qWait(50);

        for (const QString &message : std::as_const(captured)) {
            QVERIFY2(!message.contains(phrase),
                     qPrintable(QStringLiteral("captions log leaked text: %1")
                                    .arg(message.left(120))));
            QVERIFY2(!message.contains(QString::fromLatin1(marker)),
                     qPrintable(QStringLiteral("captions log leaked PCM: %1")
                                    .arg(message.left(120))));
        }
    }

    void appControllerDrivesTheTapFromCaptionState()
    {
        auto app = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy login(app->auth(), &AuthManager::loginSucceeded);
        app->auth()->login(QStringLiteral("https://mock.local"),
                           QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(login.wait(3000));

        auto *ai = qobject_cast<AiController *>(app->ai());
        QVERIFY(ai);
        ai->engineRegistry()->setSearchDirectoriesForTest(
            { m_runtimeDir.path() });
        writeModel(*ai, QStringLiteral("mock-transcription"));
        ai->setEnabled(true);
        ai->setCapabilityEnabled(QStringLiteral("transcription"), true);
        ai->setLabsVisible(true);
#ifdef HAVE_LIGHTNING_WEBRTC
        auto *engine = new SfuMediaEngine(app.get());
        app->groupCall()->setMediaEngine(engine);
        QObject *captionsObject = app->callCaptions();
        auto *captions = qobject_cast<CallCaptionController *>(captionsObject);
        QVERIFY(captions);
        QCOMPARE(captions->state(), QStringLiteral("ready"));
        QVERIFY(!engine->captionTapEnabled());

        app->groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);
        Q_EMIT app->groupCall()->stateChanged();
        captions->setEnabledForCall(true);
        QVERIFY(captions->active());
        QTRY_VERIFY(engine->captionTapEnabled());
        QVERIFY(engine->captionStreamIdForTest() == captions->streamId());
        auto *subscriber = new SfuMediaEngine(app->groupCall());
        app->groupCall()->attachSubscriberEngineForTest(1, subscriber);
        QVERIFY(subscriber->captionTapEnabled());
        QVERIFY(subscriber->captionStreamIdForTest() == captions->streamId());

        // Ending the call detaches the tap; rejoining is a new generation and
        // does not resume the earlier opt-in.
        app->groupCall()->setCallStateForTest(SfuCallController::State::Ended);
        Q_EMIT app->groupCall()->stateChanged();
        QTRY_VERIFY(!engine->captionTapEnabled());
        QVERIFY(!subscriber->captionTapEnabled());
        QVERIFY(!captions->wantsAudio());
        app->groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);
        Q_EMIT app->groupCall()->stateChanged();
        QVERIFY(!captions->wantsAudio());
        QVERIFY(!engine->captionTapEnabled());
        captions->setEnabledForCall(true);
        QTRY_VERIFY(engine->captionTapEnabled());

        // Turning transcription off mid-call detaches the tap at once.
        ai->setCapabilityEnabled(QStringLiteral("transcription"), false);
        QTRY_COMPARE(captions->state(), QStringLiteral("unavailable"));
        QVERIFY(!engine->captionTapEnabled());
        QVERIFY(!captions->wantsAudio());
        captions->setEnabledForCall(false);

        // Removing the model mid-call has the same effect with its own state.
        ai->setCapabilityEnabled(QStringLiteral("transcription"), true);
        QTRY_COMPARE(captions->state(), QStringLiteral("ready"));
        captions->setEnabledForCall(true);
        QTRY_VERIFY(engine->captionTapEnabled());
        ai->removeModel(QStringLiteral("mock-transcription"));
        QTRY_COMPARE(captions->state(), QStringLiteral("model_missing"));
        QVERIFY(!engine->captionTapEnabled());

        writeModel(*ai, QStringLiteral("mock-transcription"));
        ai->modelManager()->rescan();
        QTRY_VERIFY(captions->wantsAudio());
        const auto stream = captions->streamId();
        const QVector<qint16> samples(320, qint16(1200));
        captions->mixer()->push(stream, QStringLiteral("peer"), 1,
                                samples.constData(), samples.size(), 0);
        QVERIFY(captions->mixer()->pendingUs() > 0);
        app->prepareForShutdown();
        QVERIFY(!captions->wantsAudio());
        QVERIFY(!engine->captionTapEnabled());
        QCOMPARE(captions->mixer()->pendingUs(), quint64(0));
#else
        Q_UNUSED(ai);
        QVERIFY(app->callCaptions());
#endif
    }

    void appControllerWiresTheRecognizer()
    {
        auto app = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy login(app->auth(), &AuthManager::loginSucceeded);
        app->auth()->login(QStringLiteral("https://mock.local"),
                           QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(login.wait(3000));

        auto *ai = qobject_cast<AiController *>(app->ai());
        QVERIFY(ai);
        ai->engineRegistry()->setSearchDirectoriesForTest(
            { m_runtimeDir.path() });
        writeModel(*ai, QStringLiteral("mock-transcription"));
        ai->setEnabled(true);
        ai->setCapabilityEnabled(QStringLiteral("transcription"), true);
        ai->setLabsVisible(true);

        QObject *captions = app->callCaptions();
        QVERIFY(captions);
        QCOMPARE(captions->property("state").toString(),
                 QStringLiteral("ready"));
    }
};

QTEST_MAIN(CallCaptionAiTest)
#include "CallCaptionAiTest.moc"
