#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSet>
#include <QSignalSpy>
#include <QStringList>
#include <QtTest>

#include <algorithm>
#include <utility>

using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeClient;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

const QString kMockRuntime = QString::fromUtf8(AI_MOCK_RUNTIME);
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
    void cancelOfSlowIsCancelledAndProcessStaysUsable();
    void cancelOfHangKillsAndNextRunSpawnsAgain();
    void crashIsRuntimeCrashed();
    void watchdogTimeoutKills();
    void idleUnloadExitsOnItsOwn();
    void stderrContentNeverReachesTheLog();
    void childEnvironmentCarriesOnlyTheAllowlist();
    void failedLaunchSettlesALoadAndProbeThenALaterLaunchSucceeds();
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

void AiRuntimeClientTest::childEnvironmentCarriesOnlyTheAllowlist()
{
    qputenv("LIGHTNING_AI_TEST_SECRET", "parent-only");
    AiRuntimeClient client(kMockRuntime);
    QSignalSpy finished(&client, &AiRuntime::jobFinished);

    client.run(11, transcriptionRequest(QStringLiteral("env")));
    QVERIFY(finished.wait(15000));
    const JobResult result = takeResult(finished);
    qunsetenv("LIGHTNING_AI_TEST_SECRET");
    QVERIFY(result.error == ErrorCode::None);

    QStringList names;
    const QJsonArray array = result.extra.value(QStringLiteral("env")).toArray();
    for (const QJsonValue &value : array)
        names.append(value.toString());

    QVERIFY(!names.contains(QStringLiteral("LIGHTNING_AI_TEST_SECRET")));

    const QSet<QString> allowed{QStringLiteral("LANG"), QStringLiteral("LC_ALL"),
                                QStringLiteral("OMP_NUM_THREADS"),
                                QStringLiteral("SystemRoot")};
    for (const QString &name : std::as_const(names))
        QVERIFY2(allowed.contains(name), qPrintable(name));
}

void AiRuntimeClientTest::failedLaunchSettlesALoadAndProbeThenALaterLaunchSucceeds()
{
    AiRuntimeClient client(kMockRuntime);
    client.setLaunchFailureForTest(true);

    QSignalSpy loads(&client, &AiRuntime::loadFinished);
    const quint64 loadId =
        client.loadModels({QStringLiteral("/models/a.gguf")},
                          Capability::Transcription, 0);
    QVERIFY(loadId != 0);
    QCOMPARE(loads.count(), 0);

    QSignalSpy probes(&client, &AiRuntime::probeFinished);
    const quint64 probeId =
        client.probe(QStringLiteral("/models/a.gguf"), Capability::Transcription);
    QVERIFY(probeId != 0);
    QCOMPARE(probes.count(), 0);
    QTRY_COMPARE(loads.count(), 1);
    const QList<QVariant> loadArgs = loads.takeFirst();
    QCOMPARE(loadArgs.at(0).toULongLong(), loadId);
    QVERIFY(!loadArgs.at(1).toBool());
    QTRY_COMPARE(probes.count(), 1);
    const QList<QVariant> probeArgs = probes.takeFirst();
    QCOMPARE(probeArgs.at(0).toULongLong(), probeId);
    QVERIFY(!probeArgs.at(1).toBool());

    client.setLaunchFailureForTest(false);
    QSignalSpy later(&client, &AiRuntime::loadFinished);
    QVERIFY(client.loadModels({QStringLiteral("/models/a.gguf")},
                              Capability::Transcription, 0) != 0);
    QTRY_COMPARE(later.count(), 1);
    QVERIFY(later.takeFirst().at(1).toBool());
    QCOMPARE(loads.count(), 1);
    QCOMPARE(probes.count(), 0);
}

QTEST_GUILESS_MAIN(AiRuntimeClientTest)
#include "AiRuntimeClientTest.moc"
