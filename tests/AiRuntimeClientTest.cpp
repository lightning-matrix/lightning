#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"
#include "ai/runtime/AiFrame.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QPointer>
#include <QProcess>
#include <QSet>
#include <QSignalSpy>
#include <QStringList>
#include <QtTest>

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <utility>

using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeClient;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

const QString kMockRuntime = QString::fromUtf8(AI_MOCK_RUNTIME);
const QString kScriptedRuntime = QString::fromUtf8(AI_SCRIPTED_RUNTIME);
const QString kStderrSecret = QStringLiteral("sk-live-MOCK-STDERR-secret");

QStringList g_capturedMessages;

void captureMessage(QtMsgType, const QMessageLogContext &, const QString &message)
{
    g_capturedMessages.append(message);
}

JobRequest transcriptionRequest(const QString &mode = {})
{
    JobRequest request;
    request.capability = Capability::Transcription;
    request.source.accountId = QStringLiteral("@tester:example.org");
    request.source.sessionGeneration = 1;
    request.source.roomId = QStringLiteral("!room:example.org");
    request.source.eventIds = {QStringLiteral("$event")};
    request.source.contentHash = QByteArrayLiteral("hash");
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
    request.payloadInfo.insert(QStringLiteral("sampleRate"), 16000);
    request.payload = QByteArray(3200, '\0');
    if (!mode.isEmpty())
        request.params.insert(QStringLiteral("mock"), mode);
    return request;
}

JobResult takeResult(QSignalSpy &spy)
{
    const QList<QVariant> arguments = spy.takeFirst();
    return arguments.at(0).value<JobResult>();
}

} // namespace

class AiRuntimeClientTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void helloReportsProtocolAndCapabilities();
    void transcriptionReturnsTheMockSegments();
    void slowRunReportsProgress();
    void progressFloodKeepsASingleTerminalResult();
    void duplicateAndInvalidRequestIdsAreRejected();
    void cancelOfSlowIsCancelledAndProcessStaysUsable();
    void cancelOfHangKillsAndNextRunSpawnsAgain();
    void crashIsRuntimeCrashed();
    void watchdogTimeoutKills();
    void idleUnloadExitsOnItsOwn();
    void stderrContentNeverReachesTheLog();
    void runtimeTempDirectoryIsRemovedOnShutdownDuringWork();
    void runtimeTempDirectoryIsRemovedAfterForcedStop();
    void cancelThenSecondRunSettlesBoth();
    void cancelForAnotherJobDoesNotCancelTheActiveJob();
    void replacementStartedFromFailureCallbackKeepsItsStaging();
    void oldShutdownTimerDoesNotKillAReplacement();
    void childEnvironmentCarriesOnlyTheAllowlist();
    void loadTracksTheSelectedModel();
    void loadFailureLeavesNoLoadedModel();
    void loadTimeoutClearsLoadingAndNextJobWorks();
    void idleUnloadClearsTheLoadedModel();
    void latePartialAndSuccessAfterCancelAreFenced();
    void staleDuplicateTerminalCannotSettleAReusedJobId();
    void rawProgressFramesAreCoalescedAndKeepTheTerminal();
    void rawProgressTerminalSurvivesTheStoppedDrain();
    void rawProgressViolationYieldsOneTerminalError();
    void staleCancelDoesNotCancelTheRunningJob();
    void jobSubmittedDuringShutdownWaitsForTheNextProcess();
    void oldShutdownTimerCannotKillTheReplacement();
    void factoryReplacementKeepsTheOldRuntimeAlive();
    void replacingAStoppedRuntimeDeletesItImmediately();
    void overlappingRunsRejectTheSecondAndTheActiveJobCancels();
    void oversizedResultTerminatesImmediately();
    void secondRunWhileOneIsActiveIsBusy();
    void cancelOfADeferredRunDropsItWithoutSpawn();
    void orderedWorkQueueKeepsLoadsAndCancelConsistent();
    void cancelBeforeTheFirstWriteNeverSendsTheRun();
    void eofOutsideAFrameExitsZeroAndInsideAFrameExitsTwo();
    void failedLaunchSettlesDeferredJobAndRequestOnce();
    void failedLaunchReportsTheRequestAfterReturningItsId();
    void cancelledBeforeAShortWatchdogUsesTheCancelDeadline();
    void backendErrorAfterCancelStaysCancelled();
    void watchdogBeforeCancelStaysTimeoutOnce();
};

void AiRuntimeClientTest::initTestCase()
{
    qRegisterMetaType<JobResult>("lightning::ai::JobResult");
    QLoggingCategory::setFilterRules(QStringLiteral("lightning.ai.info=true\n"
                                                   "lightning.ai.debug=true"));
    QVERIFY(!kMockRuntime.isEmpty());
    QVERIFY2(QFileInfo::exists(kMockRuntime), qPrintable(kMockRuntime));
}

void AiRuntimeClientTest::helloReportsProtocolAndCapabilities()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy hello(&client, &AiRuntime::helloFinished);

    client.hello();
    QVERIFY(hello.wait(15000));
    const QList<QVariant> arguments = hello.takeFirst();
    QVERIFY(arguments.at(1).toBool());

    const QJsonObject info = arguments.at(2).toJsonObject();
    QCOMPARE(info.value(QStringLiteral("protocol")).toInt(), 1);
    QStringList capabilities;
    const QJsonArray array = info.value(QStringLiteral("capabilities")).toArray();
    for (const QJsonValue &value : array)
        capabilities.append(value.toString());
    QCOMPARE(capabilities.size(), 5);
    for (const QString &id :
         {QStringLiteral("transcription"), QStringLiteral("ocr"),
          QStringLiteral("translation"), QStringLiteral("dictation"),
          QStringLiteral("summarization")}) {
        QVERIFY2(capabilities.contains(id), qPrintable(id));
    }
    QCOMPARE(client.spawnCount(), 1);
}

void AiRuntimeClientTest::transcriptionReturnsTheMockSegments()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(1, transcriptionRequest());
    QVERIFY(finished.wait(15000));
    const JobResult result = takeResult(finished);

    QVERIFY(result.error == ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("mock transcript"));
    QCOMPARE(result.segments.size(), 2);
    QCOMPARE(result.segments.at(0).startMs, qint64(0));
    QCOMPARE(result.segments.at(0).endMs, qint64(1000));
    QCOMPARE(result.segments.at(0).confidence, 0.9);
    QCOMPARE(result.segments.at(1).startMs, qint64(1000));
    QCOMPARE(result.segments.at(1).endMs, qint64(2000));
    QCOMPARE(result.segments.at(1).confidence, 0.4);
}

void AiRuntimeClientTest::slowRunReportsProgress()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy progress(&client, &AiRuntime::jobProgress);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(2, transcriptionRequest(QStringLiteral("slow")));
    QVERIFY(finished.wait(15000));
    QVERIFY(progress.count() >= 2);
    QVERIFY(takeResult(finished).error == ErrorCode::None);
}

void AiRuntimeClientTest::progressFloodKeepsASingleTerminalResult()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy progress(&client, &AiRuntime::jobProgress);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    QElapsedTimer elapsed;
    elapsed.start();
    client.run(81, transcriptionRequest(QStringLiteral("flood")));
    QVERIFY(finished.wait(15000));
    const qint64 runMs = elapsed.elapsed();

    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QVERIFY(result.error == ErrorCode::None);
    QVERIFY(progress.count() >= 1);
    QVERIFY2(progress.count() <= int(runMs / 100) + 2,
             qPrintable(QStringLiteral("%1 updates in %2 ms")
                            .arg(progress.count())
                            .arg(runMs)));
}

void AiRuntimeClientTest::duplicateAndInvalidRequestIdsAreRejected()
{
    QProcess process;
    process.setProgram(kMockRuntime);
    process.start();
    QVERIFY(process.waitForStarted(5000));

    using lightning::ai::runtime::FrameReader;
    using lightning::ai::runtime::encodeFrame;

    auto sendHello = [&](const QJsonValue &requestId) {
        QJsonObject hello;
        hello.insert(QStringLiteral("op"), QStringLiteral("hello"));
        hello.insert(QStringLiteral("protocol"), 1);
        hello.insert(QStringLiteral("re"), requestId);
        QVERIFY(process.write(encodeFrame(hello)) > 0);
        QVERIFY(process.waitForBytesWritten(1000));
    };

    constexpr qint64 doubleExactLimit = qint64(1) << 53;
    constexpr qint64 maxRequestId = std::numeric_limits<qint64>::max();

    sendHello(3);
    sendHello(3);
    sendHello(0);
    sendHello(1e300);
    sendHello(doubleExactLimit);
    sendHello(doubleExactLimit + 1);
    sendHello(doubleExactLimit + 2);
    sendHello(maxRequestId);

    FrameReader reader;
    QList<QJsonObject> replies;
    QElapsedTimer elapsed;
    elapsed.start();
    while (replies.size() < 8 && elapsed.elapsed() < 10000) {
        if (!process.waitForReadyRead(500))
            continue;
        reader.feed(process.readAllStandardOutput());
        while (auto frame = reader.next())
            replies.append(frame->header);
    }

    process.kill();
    QVERIFY(process.waitForFinished(2000));
    QVERIFY(!reader.failed());
    QCOMPARE(replies.size(), 8);

    QCOMPARE(replies.at(0).value(QStringLiteral("re")).toInteger(), qint64(3));
    QVERIFY(!replies.at(0).contains(QStringLiteral("error")));
    QCOMPARE(replies.at(1).value(QStringLiteral("re")).toInteger(), qint64(3));
    QCOMPARE(replies.at(1).value(QStringLiteral("error")).toString(),
             QStringLiteral("duplicate_request"));
    QVERIFY(!replies.at(1).value(QStringLiteral("ok")).toBool(true));
    QCOMPARE(replies.at(2).value(QStringLiteral("re")).toInteger(), qint64(0));
    QCOMPARE(replies.at(2).value(QStringLiteral("error")).toString(),
             QStringLiteral("invalid_request"));
    QVERIFY(!replies.at(2).value(QStringLiteral("ok")).toBool(true));

    QCOMPARE(replies.at(3).value(QStringLiteral("re")).toDouble(), 1e300);
    QCOMPARE(replies.at(3).value(QStringLiteral("error")).toString(),
             QStringLiteral("invalid_request"));
    QVERIFY(!replies.at(3).value(QStringLiteral("ok")).toBool(true));

    QCOMPARE(replies.at(4).value(QStringLiteral("re")).toInteger(), doubleExactLimit);
    QVERIFY(!replies.at(4).contains(QStringLiteral("error")));
    QCOMPARE(replies.at(5).value(QStringLiteral("re")).toInteger(),
             doubleExactLimit + 1);
    QVERIFY(!replies.at(5).contains(QStringLiteral("error")));
    QCOMPARE(replies.at(6).value(QStringLiteral("re")).toInteger(),
             doubleExactLimit + 2);
    QVERIFY(!replies.at(6).contains(QStringLiteral("error")));
    QCOMPARE(replies.at(7).value(QStringLiteral("re")).toInteger(), maxRequestId);
    QVERIFY(!replies.at(7).contains(QStringLiteral("error")));
}

void AiRuntimeClientTest::cancelOfSlowIsCancelledAndProcessStaysUsable()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy progress(&client, &AiRuntime::jobProgress);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(3, transcriptionRequest(QStringLiteral("slow")));
    QTRY_VERIFY_WITH_TIMEOUT(progress.count() > 0, 5000);
    client.cancel(3);
    QVERIFY(finished.wait(10000));
    QVERIFY(takeResult(finished).error == ErrorCode::Cancelled);

    QSignalSpy finishedAgain(&client, &AiRuntime::jobFinished);
    client.run(4, transcriptionRequest());
    QVERIFY(finishedAgain.wait(15000));
    QVERIFY(takeResult(finishedAgain).error == ErrorCode::None);
}

void AiRuntimeClientTest::cancelOfHangKillsAndNextRunSpawnsAgain()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(5, transcriptionRequest(QStringLiteral("hang")));
    QTest::qWait(300);
    client.cancel(5);
    QVERIFY(finished.wait(8000));
    QVERIFY(takeResult(finished).error == ErrorCode::Cancelled);

    const int spawns = client.spawnCount();
    QSignalSpy finishedAgain(&client, &AiRuntime::jobFinished);
    client.run(6, transcriptionRequest());
    QVERIFY(finishedAgain.wait(15000));
    QVERIFY(takeResult(finishedAgain).error == ErrorCode::None);
    QCOMPARE(client.spawnCount(), spawns + 1);
}

void AiRuntimeClientTest::crashIsRuntimeCrashed()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(7, transcriptionRequest(QStringLiteral("crash")));
    QVERIFY(finished.wait(15000));
    QVERIFY(takeResult(finished).error == ErrorCode::RuntimeCrashed);
}

void AiRuntimeClientTest::watchdogTimeoutKills()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(300);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(8, transcriptionRequest(QStringLiteral("hang")));
    QVERIFY(finished.wait(10000));
    QVERIFY(takeResult(finished).error == ErrorCode::Timeout);
}

void AiRuntimeClientTest::idleUnloadExitsOnItsOwn()
{
    AiRuntimeClient client(kMockRuntime);
    client.setIdleTimeoutForTest(200);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    QSignalSpy exited(&client, &AiRuntime::exited);

    client.run(9, transcriptionRequest());
    QVERIFY(finished.wait(15000));
    QVERIFY(takeResult(finished).error == ErrorCode::None);

    QTRY_VERIFY_WITH_TIMEOUT(exited.count() >= 1, 5000);
}

void AiRuntimeClientTest::stderrContentNeverReachesTheLog()
{
    g_capturedMessages.clear();
    QtMessageHandler previous = qInstallMessageHandler(captureMessage);

    {
        AiRuntimeClient client(kMockRuntime);
        QSignalSpy finished(&client, &AiRuntime::jobFinished);
        QSignalSpy exited(&client, &AiRuntime::exited);

        client.run(10, transcriptionRequest(QStringLiteral("stderr")));
        QVERIFY(finished.wait(15000));
        QVERIFY(takeResult(finished).error == ErrorCode::None);

        client.shutdown();
        QVERIFY(exited.wait(5000));
        QVERIFY(client.stderrBytes() > 0);
    }

    qInstallMessageHandler(previous);

    for (const QString &message : std::as_const(g_capturedMessages))
        QVERIFY2(!message.contains(kStderrSecret), qPrintable(message));
    QVERIFY(std::any_of(g_capturedMessages.cbegin(), g_capturedMessages.cend(),
                        [](const QString &message) {
                            return message.contains(QStringLiteral("stderr bytes"));
                        }));
}

void AiRuntimeClientTest::runtimeTempDirectoryIsRemovedOnShutdownDuringWork()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy exited(&client, &AiRuntime::exited);

    client.run(12, transcriptionRequest(QStringLiteral("slow")));
    QTRY_VERIFY_WITH_TIMEOUT(!client.runtimeTempPathForTest().isEmpty(), 5000);
    const QString path = client.runtimeTempPathForTest();
    QVERIFY(QFileInfo(path).isDir());

    client.shutdown();
    QVERIFY(exited.wait(15000));
    QVERIFY(!QFileInfo::exists(path));
}

void AiRuntimeClientTest::runtimeTempDirectoryIsRemovedAfterForcedStop()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy exited(&client, &AiRuntime::exited);

    client.run(13, transcriptionRequest(QStringLiteral("hang")));
    QTRY_VERIFY_WITH_TIMEOUT(!client.runtimeTempPathForTest().isEmpty(), 5000);
    const QString path = client.runtimeTempPathForTest();
    QVERIFY(QFileInfo(path).isDir());

    client.cancel(13);
    QVERIFY(exited.wait(15000));
    QVERIFY(!QFileInfo::exists(path));
}

void AiRuntimeClientTest::cancelThenSecondRunSettlesBoth()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy settled(&client, &AiRuntime::jobFinished);
    QHash<quint64, JobResult> results;
    connect(&client, &AiRuntime::jobFinished, &client,
            [&results](const JobResult &result) {
                results.insert(result.jobId, result);
            });

    client.run(20, transcriptionRequest(QStringLiteral("slow")));
    client.cancel(20);
    client.run(21, transcriptionRequest());
    QTRY_VERIFY_WITH_TIMEOUT(results.size() == 2, 20000);
    QCOMPARE(settled.count(), 2);
    QVERIFY(results.contains(20));
    QVERIFY(results.contains(21));
    QVERIFY(results.value(20).error == ErrorCode::Cancelled);
    const ErrorCode secondError = results.value(21).error;
    QVERIFY(secondError == ErrorCode::Busy || secondError == ErrorCode::None);
}

void AiRuntimeClientTest::cancelForAnotherJobDoesNotCancelTheActiveJob()
{
    QProcess process;
    process.setProgram(kMockRuntime);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();
    QVERIFY2(process.waitForStarted(10000), qPrintable(process.errorString()));

    auto write = [&process](const QJsonObject &header) {
        process.write(lightning::ai::runtime::encodeFrame(header));
        return process.waitForBytesWritten(5000);
    };
    QVERIFY(write(QJsonObject{
        {QStringLiteral("op"), QStringLiteral("run")},
        {QStringLiteral("job"), 30},
        {QStringLiteral("capability"), QStringLiteral("transcription")},
        {QStringLiteral("params"),
         QJsonObject{{QStringLiteral("mock"), QStringLiteral("slow")}}},
        {QStringLiteral("payloadInfo"),
         QJsonObject{{QStringLiteral("kind"), QStringLiteral("pcm16")},
                     {QStringLiteral("sampleRate"), 16000}}}}));
    QVERIFY(write(QJsonObject{{QStringLiteral("op"), QStringLiteral("cancel")},
                              {QStringLiteral("job"), 31}}));

    lightning::ai::runtime::FrameReader reader;
    QElapsedTimer timer;
    timer.start();
    bool terminal = false;
    QJsonObject result;
    while (!terminal && timer.elapsed() < 15000) {
        if (process.bytesAvailable() > 0)
            reader.feed(process.readAllStandardOutput());
        else if (!process.waitForReadyRead(500)
                 && process.state() == QProcess::NotRunning)
            break;
        while (auto frame = reader.next()) {
            if (frame->header.value(QStringLiteral("job")).toInteger() == 30
                && frame->header.contains(QStringLiteral("segments"))) {
                result = frame->header;
                terminal = true;
            }
        }
    }
    QVERIFY(terminal);
    QCOMPARE(result.value(QStringLiteral("ok")).toBool(), true);

    QVERIFY(write(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}}));
    QVERIFY(process.waitForFinished(10000));
}

void AiRuntimeClientTest::replacementStartedFromFailureCallbackKeepsItsStaging()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy exited(&client, &AiRuntime::exited);
    QHash<quint64, JobResult> results;
    QString replacementPath;
    bool startedReplacement = false;
    connect(&client, &AiRuntime::jobFinished, &client,
            [&](const JobResult &result) {
                results.insert(result.jobId, result);
                if (result.jobId == 40 && !startedReplacement) {
                    startedReplacement = true;
                    client.run(41, transcriptionRequest());
                    replacementPath = client.runtimeTempPathForTest();
                }
            });

    client.run(40, transcriptionRequest(QStringLiteral("crash")));
    QTRY_VERIFY_WITH_TIMEOUT(results.size() == 2, 20000);
    QVERIFY(results.value(40).error == ErrorCode::RuntimeCrashed);
    QVERIFY(results.value(41).error == ErrorCode::None);
    QVERIFY(!replacementPath.isEmpty());
    QVERIFY(QFileInfo(replacementPath).isDir());

    client.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(exited.count() >= 2, 10000);
    QVERIFY(!QFileInfo::exists(replacementPath));
}

void AiRuntimeClientTest::oldShutdownTimerDoesNotKillAReplacement()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy exited(&client, &AiRuntime::exited);
    QString replacementPath;
    bool startedReplacement = false;
    connect(&client, &AiRuntime::exited, &client, [&] {
        if (startedReplacement)
            return;
        startedReplacement = true;
        client.run(51, transcriptionRequest(QStringLiteral("hang")));
        replacementPath = client.runtimeTempPathForTest();
    });

    client.run(50, transcriptionRequest(QStringLiteral("slow")));
    client.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(startedReplacement, 10000);
    QVERIFY(!replacementPath.isEmpty());
    QVERIFY(QFileInfo(replacementPath).isDir());

    QTest::qWait(2600);
    QCOMPARE(exited.count(), 1);
    QVERIFY(QFileInfo(replacementPath).isDir());

    client.cancel(51);
    QTRY_VERIFY_WITH_TIMEOUT(exited.count() >= 2, 10000);
    QVERIFY(!QFileInfo::exists(replacementPath));
}

void AiRuntimeClientTest::childEnvironmentCarriesOnlyTheAllowlist()
{
    qputenv("LIGHTNING_AI_TEST_SECRET", "parent-only");
#ifdef Q_OS_WIN
    const QByteArray savedPath = qgetenv("PATH");
    const QString marker = QStringLiteral("LIGHTNING_AI_PARENT_PATH_MARKER");
    qputenv("PATH", marker.toUtf8() + ';'
                        + QDir::toNativeSeparators(QCoreApplication::applicationDirPath())
                              .toUtf8());
#endif
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(11, transcriptionRequest(QStringLiteral("env")));
    QVERIFY(finished.wait(15000));
    const JobResult result = takeResult(finished);
    qunsetenv("LIGHTNING_AI_TEST_SECRET");
#ifdef Q_OS_WIN
    qputenv("PATH", savedPath);
#endif
    QVERIFY(result.error == ErrorCode::None);

    QStringList names;
    const QJsonArray array = result.extra.value(QStringLiteral("env")).toArray();
    for (const QJsonValue &value : array)
        names.append(value.toString());

    QVERIFY(!names.contains(QStringLiteral("LIGHTNING_AI_TEST_SECRET")));

    QSet<QString> allowed{QStringLiteral("LANG"), QStringLiteral("LC_ALL"),
                          QStringLiteral("OMP_NUM_THREADS"),
                          QStringLiteral("LIGHTNING_AI_RUNTIME_TMPDIR"),
                          QStringLiteral("SystemRoot")};
#ifdef Q_OS_WIN
    allowed.insert(QStringLiteral("PATH"));
#endif
    for (const QString &name : std::as_const(names))
        QVERIFY2(allowed.contains(name), qPrintable(name));

#ifdef Q_OS_WIN
    const QString childPath = result.extra.value(QStringLiteral("pathValue")).toString();
    QVERIFY(!childPath.contains(marker));
    QCOMPARE(childPath, QDir::toNativeSeparators(QCoreApplication::applicationDirPath()));
#endif
}


void AiRuntimeClientTest::loadTracksTheSelectedModel()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy loaded(&client, &AiRuntime::loadFinished);

    client.load(QStringLiteral("/models/mock.gguf"), Capability::Transcription, 0);
    QVERIFY(loaded.wait(15000));
    const QList<QVariant> arguments = loaded.takeFirst();
    QVERIFY(arguments.at(1).toBool());
    QCOMPARE(client.loadedModel(), QStringLiteral("/models/mock.gguf"));

    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    client.run(60, transcriptionRequest());
    QVERIFY(finished.wait(15000));
    const JobResult result = takeResult(finished);
    QVERIFY(result.error == ErrorCode::None);
    const QJsonArray models = result.extra.value(QStringLiteral("loaded")).toArray();
    QCOMPARE(models.size(), 1);
    QCOMPARE(models.at(0).toString(), QStringLiteral("/models/mock.gguf"));
}

void AiRuntimeClientTest::loadFailureLeavesNoLoadedModel()
{
    AiRuntimeClient client(kMockRuntime);

    QSignalSpy firstLoad(&client, &AiRuntime::loadFinished);
    client.load(QStringLiteral("/models/a.gguf"), Capability::Transcription, 0);
    QVERIFY(firstLoad.wait(15000));
    QVERIFY(firstLoad.takeFirst().at(1).toBool());
    QCOMPARE(client.loadedModel(), QStringLiteral("/models/a.gguf"));

    QSignalSpy failedLoad(&client, &AiRuntime::loadFinished);
    client.load(QStringLiteral("/models/missing.gguf"), Capability::Transcription, 0);
    QVERIFY(failedLoad.wait(15000));
    const QList<QVariant> arguments = failedLoad.takeFirst();
    QVERIFY(!arguments.at(1).toBool());
    QCOMPARE(arguments.at(2).toString(), QStringLiteral("model_missing"));
    QVERIFY(client.loadedModel().isEmpty());

    QSignalSpy reload(&client, &AiRuntime::loadFinished);
    client.load(QStringLiteral("/models/a.gguf"), Capability::Transcription, 0);
    QVERIFY(reload.wait(15000));
    QVERIFY(reload.takeFirst().at(1).toBool());
    QCOMPARE(client.loadedModel(), QStringLiteral("/models/a.gguf"));
}

void AiRuntimeClientTest::loadTimeoutClearsLoadingAndNextJobWorks()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(300);
    QSignalSpy loaded(&client, &AiRuntime::loadFinished);

    client.load(QStringLiteral("/models/loadhang.gguf"), Capability::Transcription, 0);
    QVERIFY(loaded.wait(10000));
    const QList<QVariant> arguments = loaded.takeFirst();
    QVERIFY(!arguments.at(1).toBool());
    QCOMPARE(arguments.at(2).toString(), QStringLiteral("timeout"));
    QVERIFY(client.loadedModel().isEmpty());

    const int spawns = client.spawnCount();
    client.setWatchdogTimeoutForTest(0);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    client.run(70, transcriptionRequest());
    QVERIFY(finished.wait(15000));
    QVERIFY(takeResult(finished).error == ErrorCode::None);
    QCOMPARE(client.spawnCount(), spawns + 1);
}

void AiRuntimeClientTest::idleUnloadClearsTheLoadedModel()
{
    AiRuntimeClient client(kMockRuntime);
    client.setIdleTimeoutForTest(200);
    QSignalSpy loaded(&client, &AiRuntime::loadFinished);
    QSignalSpy exited(&client, &AiRuntime::exited);

    client.load(QStringLiteral("/models/mock.gguf"), Capability::Transcription, 0);
    QVERIFY(loaded.wait(15000));
    QCOMPARE(client.loadedModel(), QStringLiteral("/models/mock.gguf"));

    QTRY_VERIFY_WITH_TIMEOUT(exited.count() >= 1, 5000);
    QVERIFY(client.loadedModel().isEmpty());
}

void AiRuntimeClientTest::latePartialAndSuccessAfterCancelAreFenced()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy partial(&client, &AiRuntime::jobPartial);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(20, transcriptionRequest(QStringLiteral("late")));
    QTest::qWait(100);
    client.cancel(20);

    QVERIFY(finished.wait(8000));
    QVERIFY(takeResult(finished).error == ErrorCode::Cancelled);
    QCOMPARE(partial.count(), 0);
}

void AiRuntimeClientTest::staleDuplicateTerminalCannotSettleAReusedJobId()
{
    AiRuntimeClient client(kScriptedRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    JobRequest oldRequest = transcriptionRequest(QStringLiteral("stale"));
    oldRequest.source.accountId = QStringLiteral("@old:example.org");
    oldRequest.source.roomId = QStringLiteral("!old:example.org");
    client.run(42, oldRequest);
    QVERIFY(finished.wait(5000));
    QCOMPARE(takeResult(finished).text, QStringLiteral("first"));

    client.shutdown();
    JobRequest newRequest = transcriptionRequest(QStringLiteral("fresh"));
    newRequest.source.accountId = QStringLiteral("@new:example.org");
    newRequest.source.roomId = QStringLiteral("!new:example.org");
    client.run(42, newRequest);

    QTest::qWait(350);
    QCOMPARE(finished.count(), 0);

    QVERIFY(finished.wait(5000));
    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QCOMPARE(result.text, QStringLiteral("fresh"));
    QCOMPARE(result.source.accountId, newRequest.source.accountId);
    QCOMPARE(result.source.roomId, newRequest.source.roomId);
}

void AiRuntimeClientTest::rawProgressFramesAreCoalescedAndKeepTheTerminal()
{
    AiRuntimeClient client(kScriptedRuntime);
    QSignalSpy progress(&client, &AiRuntime::jobProgress);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(43, transcriptionRequest(QStringLiteral("progress")));
    QVERIFY(finished.wait(10000));
    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QVERIFY(result.error == ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("fresh"));
    QVERIFY(progress.count() >= 1);
    QVERIFY2(progress.count() <= 16,
             qPrintable(QStringLiteral("%1 progress updates").arg(progress.count())));
}

void AiRuntimeClientTest::rawProgressTerminalSurvivesTheStoppedDrain()
{
    AiRuntimeClient client(kScriptedRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(45, transcriptionRequest(QStringLiteral("progressdrain")));
    QVERIFY(finished.wait(10000));
    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QVERIFY(result.error == ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("fresh"));
}

void AiRuntimeClientTest::rawProgressViolationYieldsOneTerminalError()
{
    AiRuntimeClient client(kScriptedRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(44, transcriptionRequest(QStringLiteral("violation")));
    QVERIFY(finished.wait(10000));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(takeResult(finished).error, ErrorCode::EngineFailed);

    QTest::qWait(300);
    QCOMPARE(finished.count(), 0);
}

void AiRuntimeClientTest::staleCancelDoesNotCancelTheRunningJob()
{
    QProcess process;
    process.setProgram(kMockRuntime);
    process.start();
    QVERIFY(process.waitForStarted(5000));

    using lightning::ai::runtime::FrameReader;
    using lightning::ai::runtime::encodeFrame;

    QJsonObject run;
    run.insert(QStringLiteral("op"), QStringLiteral("run"));
    run.insert(QStringLiteral("job"), 7);
    run.insert(QStringLiteral("capability"), QStringLiteral("transcription"));
    run.insert(QStringLiteral("params"),
               QJsonObject{{QStringLiteral("mock"), QStringLiteral("slow")}});
    run.insert(QStringLiteral("payloadInfo"),
               QJsonObject{{QStringLiteral("kind"), QStringLiteral("pcm16")}});
    QVERIFY(process.write(encodeFrame(run, QByteArray(64, '\0'))) > 0);
    QVERIFY(process.waitForBytesWritten(1000));
    QTest::qWait(250);

    QJsonObject cancel;
    cancel.insert(QStringLiteral("op"), QStringLiteral("cancel"));
    cancel.insert(QStringLiteral("job"), 8);
    QVERIFY(process.write(encodeFrame(cancel)) > 0);
    QVERIFY(process.waitForBytesWritten(1000));

    FrameReader reader;
    QByteArray pending;
    bool sawResult = false;
    bool resultOk = false;
    QElapsedTimer elapsed;
    elapsed.start();
    while (!sawResult && elapsed.elapsed() < 10000) {
        if (process.waitForReadyRead(500))
            pending += process.readAllStandardOutput();
        if (pending.isEmpty())
            continue;
        reader.feed(pending);
        pending.clear();
        while (auto frame = reader.next()) {
            if (frame->header.value(QStringLiteral("job")).toInteger() == 7
                && frame->header.contains(QStringLiteral("ok"))) {
                sawResult = true;
                resultOk = frame->header.value(QStringLiteral("ok")).toBool();
                break;
            }
        }
    }

    process.kill();
    QVERIFY(process.waitForFinished(2000));
    QVERIFY(!reader.failed());
    QVERIFY(sawResult);
    QVERIFY2(resultOk, "a cancel for another job must not cancel the running one");
}

void AiRuntimeClientTest::jobSubmittedDuringShutdownWaitsForTheNextProcess()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy first(&client, &AiRuntime::jobFinished);

    client.run(30, transcriptionRequest());
    QVERIFY(first.wait(15000));
    QVERIFY(takeResult(first).error == ErrorCode::None);

    const int spawns = client.spawnCount();
    client.shutdown();

    QSignalSpy second(&client, &AiRuntime::jobFinished);
    client.run(31, transcriptionRequest());
    QVERIFY(second.wait(15000));
    QVERIFY(takeResult(second).error == ErrorCode::None);
    QCOMPARE(client.spawnCount(), spawns + 1);
}

void AiRuntimeClientTest::oldShutdownTimerCannotKillTheReplacement()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(10000);
    QSignalSpy first(&client, &AiRuntime::jobFinished);

    client.run(40, transcriptionRequest());
    QVERIFY(first.wait(15000));
    QVERIFY(takeResult(first).error == ErrorCode::None);

    client.shutdown();

    JobRequest waitRequest = transcriptionRequest(QStringLiteral("wait"));
    waitRequest.params.insert(QStringLiteral("delayMs"), 2500);
    QSignalSpy second(&client, &AiRuntime::jobFinished);
    client.run(41, waitRequest);

    QVERIFY(second.wait(7000));
    QVERIFY(takeResult(second).error == ErrorCode::None);
}

void AiRuntimeClientTest::factoryReplacementKeepsTheOldRuntimeAlive()
{
    const QFileInfo mock(kMockRuntime);
    const QString alternatePath =
        mock.absolutePath() + QStringLiteral("/./") + mock.fileName();
    QVERIFY(alternatePath != kMockRuntime);

    lightning::ai::ProcessRuntimeFactory factory;
    AiRuntime *first = factory.runtimeFor(QStringLiteral("mock"), kMockRuntime);
    QVERIFY(first);

    QSignalSpy hello(first, &AiRuntime::helloFinished);
    QSignalSpy firstFinished(first, &AiRuntime::jobFinished);
    first->run(50, transcriptionRequest(QStringLiteral("slow")));
    QTest::qWait(200);
    QVERIFY(first->spawnCount() > 0);

    first->hello();
    AiRuntime *second = factory.runtimeFor(QStringLiteral("mock"), alternatePath);
    QVERIFY(second);
    QVERIFY(second != first);

    QVERIFY(hello.wait(8000));
    QVERIFY(firstFinished.wait(8000));
    QVERIFY(takeResult(firstFinished).error == ErrorCode::None);

    QSignalSpy secondFinished(second, &AiRuntime::jobFinished);
    second->run(51, transcriptionRequest());
    QVERIFY(secondFinished.wait(8000));
    QVERIFY(takeResult(secondFinished).error == ErrorCode::None);
}

void AiRuntimeClientTest::replacingAStoppedRuntimeDeletesItImmediately()
{
    const QFileInfo mock(kMockRuntime);
    const QString alternatePath =
        mock.absolutePath() + QStringLiteral("/./") + mock.fileName();
    QVERIFY(alternatePath != kMockRuntime);

    lightning::ai::ProcessRuntimeFactory factory;
    AiRuntime *first = factory.runtimeFor(QStringLiteral("mock"), kMockRuntime);
    QVERIFY(first);

    {
        QSignalSpy hello(first, &AiRuntime::helloFinished);
        first->hello();
        QVERIFY(hello.wait(10000));

        QSignalSpy exited(first, &AiRuntime::exited);
        first->shutdown();
        QVERIFY(exited.wait(5000));
    }

    QPointer<QObject> watcher(first);
    AiRuntime *second = factory.runtimeFor(QStringLiteral("mock"), alternatePath);
    QVERIFY(second);
    QVERIFY(watcher.isNull());
}

void AiRuntimeClientTest::overlappingRunsRejectTheSecondAndTheActiveJobCancels()
{
    QProcess process;
    process.setProgram(kMockRuntime);
    process.start();
    QVERIFY(process.waitForStarted(5000));

    using lightning::ai::runtime::FrameReader;
    using lightning::ai::runtime::encodeFrame;

    FrameReader reader;
    QByteArray pending;
    auto send = [&](const QJsonObject &header, const QByteArray &payload = {}) {
        if (process.write(encodeFrame(header, payload)) <= 0)
            return false;
        return process.waitForBytesWritten(1000);
    };
    auto readMatching = [&](const std::function<bool(const QJsonObject &)> &match,
                            int timeoutMs) -> std::optional<QJsonObject> {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            if (!pending.isEmpty()) {
                reader.feed(pending);
                pending.clear();
            }
            while (auto frame = reader.next()) {
                if (match(frame->header))
                    return frame->header;
            }
            if (process.waitForReadyRead(50))
                pending += process.readAllStandardOutput();
        }
        return std::nullopt;
    };
    auto runFor = [](qint64 job, const QString &mode) {
        return QJsonObject{
            {QStringLiteral("op"), QStringLiteral("run")},
            {QStringLiteral("job"), QJsonValue(double(job))},
            {QStringLiteral("capability"), QStringLiteral("transcription")},
            {QStringLiteral("params"), QJsonObject{{QStringLiteral("mock"), mode}}},
            {QStringLiteral("payloadInfo"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("pcm16")}}}};
    };

    QVERIFY(send(runFor(1, QStringLiteral("slow")), QByteArray(64, '\0')));
    QVERIFY(readMatching(
                [](const QJsonObject &header) {
                    return header.value(QStringLiteral("job")).toInteger() == 1
                        && header.contains(QStringLiteral("fraction"));
                },
                5000)
                .has_value());

    QVERIFY(send(runFor(2, QStringLiteral("slow")), QByteArray(64, '\0')));
    const auto rejected = readMatching(
        [](const QJsonObject &header) {
            return header.value(QStringLiteral("job")).toInteger() == 2
                && header.contains(QStringLiteral("ok"));
        },
        3000);
    QVERIFY(rejected.has_value());
    QVERIFY(!rejected->value(QStringLiteral("ok")).toBool());
    QCOMPARE(rejected->value(QStringLiteral("error")).toString(),
             QStringLiteral("busy"));

    QVERIFY(send(QJsonObject{{QStringLiteral("op"), QStringLiteral("cancel")},
                             {QStringLiteral("job"), QJsonValue(1)}}));
    const auto cancelled = readMatching(
        [](const QJsonObject &header) {
            return header.value(QStringLiteral("job")).toInteger() == 1
                && header.contains(QStringLiteral("ok"));
        },
        5000);
    QVERIFY(cancelled.has_value());
    QVERIFY(!cancelled->value(QStringLiteral("ok")).toBool());
    QCOMPARE(cancelled->value(QStringLiteral("error")).toString(),
             QStringLiteral("cancelled"));

    QVERIFY(send(runFor(3, {}), QByteArray(64, '\0')));
    const auto finishedRun = readMatching(
        [](const QJsonObject &header) {
            return header.value(QStringLiteral("job")).toInteger() == 3
                && header.contains(QStringLiteral("ok"));
        },
        5000);
    QVERIFY(finishedRun.has_value());
    QVERIFY(finishedRun->value(QStringLiteral("ok")).toBool());

    process.kill();
    QVERIFY(process.waitForFinished(2000));
}

void AiRuntimeClientTest::oversizedResultTerminatesImmediately()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(10000);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(80, transcriptionRequest(QStringLiteral("big")));
    QVERIFY2(finished.wait(5000),
             "an unencodable result must complete before the watchdog");
    QCOMPARE(takeResult(finished).error, ErrorCode::InputTooLarge);
}

void AiRuntimeClientTest::secondRunWhileOneIsActiveIsBusy()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy progress(&client, &AiRuntime::jobProgress);

    client.run(90, transcriptionRequest(QStringLiteral("slow")));
    QTRY_VERIFY_WITH_TIMEOUT(progress.count() > 0, 5000);

    QSignalSpy second(&client, &AiRuntime::jobFinished);
    client.run(91, transcriptionRequest());
    QCOMPARE(second.count(), 1);
    QCOMPARE(takeResult(second).error, ErrorCode::Busy);

    QSignalSpy cancelled(&client, &AiRuntime::jobFinished);
    client.cancel(90);
    QVERIFY(cancelled.wait(5000));
    QCOMPARE(takeResult(cancelled).error, ErrorCode::Cancelled);

    QSignalSpy later(&client, &AiRuntime::jobFinished);
    client.run(92, transcriptionRequest());
    QVERIFY(later.wait(10000));
    QCOMPARE(takeResult(later).error, ErrorCode::None);
}

void AiRuntimeClientTest::cancelOfADeferredRunDropsItWithoutSpawn()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy first(&client, &AiRuntime::jobFinished);
    client.run(100, transcriptionRequest());
    QVERIFY(first.wait(15000));
    QVERIFY(takeResult(first).error == ErrorCode::None);

    const int spawns = client.spawnCount();
    QSignalSpy exited(&client, &AiRuntime::exited);
    client.shutdown();

    JobRequest deferred = transcriptionRequest();
    deferred.capability = Capability::Translation;
    deferred.params =
        QJsonObject{{QStringLiteral("target"), QStringLiteral("en")}};
    deferred.payload = QByteArrayLiteral("CONFIDENTIAL-PAYLOAD-MARKER");
    deferred.payloadInfo =
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("text")}};

    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    client.run(101, deferred);
    client.cancel(101);

    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QCOMPARE(result.error, ErrorCode::Cancelled);
    QVERIFY(result.text.isEmpty());

    QVERIFY(exited.wait(8000));
    QTest::qWait(300);
    QCOMPARE(client.spawnCount(), spawns);
    QCOMPARE(finished.count(), 0);
}

void AiRuntimeClientTest::orderedWorkQueueKeepsLoadsAndCancelConsistent()
{
    QProcess process;
    process.setProgram(kMockRuntime);
    process.start();
    QVERIFY(process.waitForStarted(5000));

    using lightning::ai::runtime::FrameReader;
    using lightning::ai::runtime::encodeFrame;

    FrameReader reader;
    QByteArray pending;
    QList<QJsonObject> frames;
    auto send = [&](const QJsonObject &header, const QByteArray &payload = {}) {
        if (process.write(encodeFrame(header, payload)) <= 0)
            return false;
        return process.waitForBytesWritten(1000);
    };
    auto pump = [&] {
        if (process.waitForReadyRead(50))
            pending += process.readAllStandardOutput();
        if (pending.isEmpty())
            return;
        reader.feed(pending);
        pending.clear();
        while (auto frame = reader.next())
            frames.append(frame->header);
    };
    auto waitFor = [&](const std::function<bool(const QJsonObject &)> &match,
                       int timeoutMs) -> std::optional<QJsonObject> {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            for (const QJsonObject &header : std::as_const(frames)) {
                if (match(header))
                    return header;
            }
            pump();
        }
        return std::nullopt;
    };
    auto indexOf = [&](quint64 id) {
        for (int i = 0; i < frames.size(); ++i) {
            if (quint64(frames.at(i).value(QStringLiteral("re")).toInteger()) == id)
                return i;
        }
        return -1;
    };
    auto runFor = [](qint64 job, const QString &mode) {
        return QJsonObject{
            {QStringLiteral("op"), QStringLiteral("run")},
            {QStringLiteral("job"), QJsonValue(double(job))},
            {QStringLiteral("capability"), QStringLiteral("transcription")},
            {QStringLiteral("params"), QJsonObject{{QStringLiteral("mock"), mode}}},
            {QStringLiteral("payloadInfo"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("pcm16")}}}};
    };
    auto loadFor = [](quint64 id, const QString &path) {
        return QJsonObject{
            {QStringLiteral("op"), QStringLiteral("load")},
            {QStringLiteral("re"), QJsonValue(double(id))},
            {QStringLiteral("modelPath"), path},
            {QStringLiteral("capability"), QStringLiteral("transcription")},
            {QStringLiteral("threads"), 1}};
    };

    QVERIFY(send(runFor(1, QStringLiteral("hold")), QByteArray(64, '\0')));
    QVERIFY(send(loadFor(11, QStringLiteral("/models/slowload-A"))));
    QVERIFY(send(QJsonObject{{QStringLiteral("op"), QStringLiteral("unload")},
                             {QStringLiteral("re"), QJsonValue(double(12))}}));
    QVERIFY(send(loadFor(13, QStringLiteral("/models/fastload-B"))));
    for (int i = 0; i < 80; ++i) {
        QVERIFY(send(QJsonObject{
            {QStringLiteral("op"), QStringLiteral("probe")},
            {QStringLiteral("re"), QJsonValue(double(100 + i))},
            {QStringLiteral("capability"), QStringLiteral("transcription")},
            {QStringLiteral("modelPath"), QStringLiteral("/models/mock")}}));
    }
    QVERIFY(send(QJsonObject{{QStringLiteral("op"), QStringLiteral("cancel")},
                             {QStringLiteral("job"), QJsonValue(double(1))}}));

    const auto busy = waitFor(
        [](const QJsonObject &header) {
            const qint64 id = header.value(QStringLiteral("re")).toInteger();
            return id >= 100 && id < 180
                && header.value(QStringLiteral("error")).toString()
                    == QStringLiteral("busy");
        },
        5000);
    const auto cancelled = waitFor(
        [](const QJsonObject &header) {
            return header.value(QStringLiteral("job")).toInteger() == 1
                && header.contains(QStringLiteral("ok"));
        },
        8000);
    if (!busy.has_value() || !cancelled.has_value()) {
        process.kill();
        process.waitForFinished(2000);
    }
    QVERIFY2(busy.has_value(), "work beyond the queue bound must be rejected");
    QVERIFY2(cancelled.has_value(), "cancel must reach the active run");
    QVERIFY(!cancelled->value(QStringLiteral("ok")).toBool());
    QCOMPARE(cancelled->value(QStringLiteral("error")).toString(),
             QStringLiteral("cancelled"));

    QVERIFY(waitFor(
                [](const QJsonObject &header) {
                    return header.value(QStringLiteral("re")).toInteger() == 13;
                },
                8000)
                .has_value());
    const int slowIndex = indexOf(11);
    const int unloadIndex = indexOf(12);
    const int fastIndex = indexOf(13);
    QVERIFY2(slowIndex >= 0 && unloadIndex >= 0 && fastIndex >= 0,
             "every queued operation must be answered");
    QVERIFY2(slowIndex < unloadIndex && unloadIndex < fastIndex,
             "load and unload replies must follow submission order");

    QJsonObject probeRun{
        {QStringLiteral("op"), QStringLiteral("run")},
        {QStringLiteral("job"), QJsonValue(double(2))},
        {QStringLiteral("capability"), QStringLiteral("transcription")},
        {QStringLiteral("params"), QJsonObject{}},
        {QStringLiteral("payloadInfo"),
         QJsonObject{{QStringLiteral("kind"), QStringLiteral("pcm16")}}}};
    QVERIFY(send(probeRun, QByteArray(64, '\0')));
    const auto finalRun = waitFor(
        [](const QJsonObject &header) {
            return header.value(QStringLiteral("job")).toInteger() == 2
                && header.contains(QStringLiteral("ok"));
        },
        8000);
    QVERIFY(finalRun.has_value());
    QVERIFY(finalRun->value(QStringLiteral("ok")).toBool());
    const QJsonArray loaded =
        finalRun->value(QStringLiteral("extra")).toObject()
            .value(QStringLiteral("loaded"))
            .toArray();
    QCOMPARE(loaded.size(), 1);
    QCOMPARE(loaded.at(0).toString(), QStringLiteral("/models/fastload-B"));

    process.kill();
    QVERIFY(process.waitForFinished(2000));
}

void AiRuntimeClientTest::cancelBeforeTheFirstWriteNeverSendsTheRun()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy first(&client, &AiRuntime::jobFinished);
    client.run(109, transcriptionRequest());
    QVERIFY(first.wait(15000));
    QVERIFY(takeResult(first).error == ErrorCode::None);
    const int spawns = client.spawnCount();

    QSignalSpy exited(&client, &AiRuntime::exited);
    client.shutdown();

    JobRequest request = transcriptionRequest(QStringLiteral("stderr"));
    request.payload = QByteArrayLiteral("STARTUP-PAYLOAD-MARKER");

    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    client.run(110, request);
    client.cancel(110);

    QCOMPARE(finished.count(), 1);
    const JobResult result = takeResult(finished);
    QCOMPARE(result.error, ErrorCode::Cancelled);
    QVERIFY(result.text.isEmpty());

    QVERIFY(exited.wait(8000));
    QTest::qWait(300);
    QCOMPARE(client.spawnCount(), spawns);
    QCOMPARE(client.stderrBytes(), 0);
    QCOMPARE(finished.count(), 0);
}

void AiRuntimeClientTest::eofOutsideAFrameExitsZeroAndInsideAFrameExitsTwo()
{
    auto appendU32 = [](QByteArray &out, quint32 value) {
        out.append(char((value >> 24) & 0xff));
        out.append(char((value >> 16) & 0xff));
        out.append(char((value >> 8) & 0xff));
        out.append(char(value & 0xff));
    };
    auto exitFor = [](const QByteArray &input) -> std::optional<int> {
        QProcess process;
        process.setProgram(kMockRuntime);
        process.start();
        if (!process.waitForStarted(5000))
            return std::nullopt;
        if (!input.isEmpty()) {
            process.write(input);
            process.waitForBytesWritten(2000);
        }
        process.closeWriteChannel();
        if (!process.waitForFinished(10000)) {
            process.kill();
            process.waitForFinished(2000);
            return std::nullopt;
        }
        if (process.exitStatus() != QProcess::NormalExit)
            return std::nullopt;
        return int(process.exitCode());
    };

    const auto empty = exitFor({});
    QVERIFY(empty.has_value());
    QCOMPARE(*empty, 0);

    const QByteArray hello =
        lightning::ai::runtime::encodeFrame({{QStringLiteral("op"), QStringLiteral("hello")},
                                             {QStringLiteral("re"), 1},
                                             {QStringLiteral("protocol"), 1}});
    const auto complete = exitFor(hello);
    QVERIFY(complete.has_value());
    QCOMPARE(*complete, 0);

    const auto halfLength = exitFor(QByteArray(2, '\0'));
    QVERIFY(halfLength.has_value());
    QCOMPARE(*halfLength, 2);

    QByteArray shortHeader;
    appendU32(shortHeader, 10);
    shortHeader.append(QByteArrayLiteral("abc"));
    const auto truncatedHeader = exitFor(shortHeader);
    QVERIFY(truncatedHeader.has_value());
    QCOMPARE(*truncatedHeader, 2);

    const QByteArray header = QByteArrayLiteral("{\"op\":\"run\"}");
    QByteArray emptyPayload;
    appendU32(emptyPayload, quint32(header.size()));
    emptyPayload.append(header);
    appendU32(emptyPayload, 5);
    const auto missingPayload = exitFor(emptyPayload);
    QVERIFY(missingPayload.has_value());
    QCOMPARE(*missingPayload, 2);
}

void AiRuntimeClientTest::failedLaunchSettlesDeferredJobAndRequestOnce()
{
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy first(&client, &AiRuntime::jobFinished);
    client.run(120, transcriptionRequest());
    QVERIFY(first.wait(15000));
    QVERIFY(takeResult(first).error == ErrorCode::None);
    const int spawns = client.spawnCount();

    client.shutdown();
    QSignalSpy loads(&client, &AiRuntime::loadFinished);
    QSignalSpy jobs(&client, &AiRuntime::jobFinished);
    client.load(QStringLiteral("/models/a.gguf"), Capability::Transcription, 0);
    client.run(121, transcriptionRequest());
    client.setLaunchFailureForTest(true);
    QTRY_COMPARE_WITH_TIMEOUT(loads.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(jobs.count(), 1, 5000);

    const QList<QVariant> loadArgs = loads.takeFirst();
    QVERIFY(!loadArgs.at(1).toBool());
    QCOMPARE(loadArgs.at(2).toString(), QStringLiteral("runtime_crashed"));
    QCOMPARE(takeResult(jobs).error, ErrorCode::RuntimeCrashed);
    QCOMPARE(client.spawnCount(), spawns + 1);

    QTest::qWait(300);
    QCOMPARE(loads.count(), 0);
    QCOMPARE(jobs.count(), 0);

    client.setLaunchFailureForTest(false);
    QSignalSpy later(&client, &AiRuntime::jobFinished);
    client.run(122, transcriptionRequest());
    QVERIFY(later.wait(15000));
    QVERIFY(takeResult(later).error == ErrorCode::None);
    QCOMPARE(client.spawnCount(), spawns + 2);
}

void AiRuntimeClientTest::failedLaunchReportsTheRequestAfterReturningItsId()
{
    AiRuntimeClient client(kMockRuntime);
    client.setLaunchFailureForTest(true);
    QSignalSpy loads(&client, &AiRuntime::loadFinished);
    const quint64 id =
        client.load(QStringLiteral("/models/a.gguf"), Capability::Transcription, 0);
    QVERIFY(id != 0);
    QCOMPARE(loads.count(), 0);
    QTRY_COMPARE(loads.count(), 1);
    QCOMPARE(loads.first().at(0).toULongLong(), id);
    QVERIFY(!loads.first().at(1).toBool());
}

void AiRuntimeClientTest::cancelledBeforeAShortWatchdogUsesTheCancelDeadline()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(500);
    QSignalSpy partial(&client, &AiRuntime::jobPartial);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(130, transcriptionRequest(QStringLiteral("hangpartial")));
    QTRY_VERIFY_WITH_TIMEOUT(partial.count() > 0, 5000);
    client.cancel(130);

    QVERIFY(finished.wait(6000));
    QCOMPARE(takeResult(finished).error, ErrorCode::Cancelled);
    QCOMPARE(finished.count(), 0);
}

void AiRuntimeClientTest::backendErrorAfterCancelStaysCancelled()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(2000);
    QSignalSpy partial(&client, &AiRuntime::jobPartial);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(131, transcriptionRequest(QStringLiteral("errorafter")));
    QTRY_VERIFY_WITH_TIMEOUT(partial.count() > 0, 5000);
    client.cancel(131);

    QVERIFY(finished.wait(6000));
    QCOMPARE(takeResult(finished).error, ErrorCode::Cancelled);
    QCOMPARE(finished.count(), 0);
}

void AiRuntimeClientTest::watchdogBeforeCancelStaysTimeoutOnce()
{
    AiRuntimeClient client(kMockRuntime);
    client.setWatchdogTimeoutForTest(150);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(132, transcriptionRequest(QStringLiteral("hang")));
    QVERIFY(finished.wait(5000));
    QCOMPARE(takeResult(finished).error, ErrorCode::Timeout);
    client.cancel(132);
    QTest::qWait(200);
    QCOMPARE(finished.count(), 0);
}

QTEST_GUILESS_MAIN(AiRuntimeClientTest)
#include "AiRuntimeClientTest.moc"
