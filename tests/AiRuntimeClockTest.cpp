#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QFileInfo>
#include <QSignalSpy>
#include <QtTest>

using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeClient;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

const QString kMockRuntime = QString::fromUtf8(AI_MOCK_RUNTIME);

JobRequest request(const QString &mode = {})
{
    JobRequest job;
    job.capability = Capability::Transcription;
    job.source.accountId = QStringLiteral("@tester:example.org");
    job.source.sessionGeneration = 1;
    job.source.roomId = QStringLiteral("!room:example.org");
    job.source.eventIds = {QStringLiteral("$event")};
    job.source.contentHash = QByteArrayLiteral("hash");
    job.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
    job.payload = QByteArray(3200, '\0');
    if (!mode.isEmpty())
        job.params.insert(QStringLiteral("mock"), mode);
    return job;
}

JobResult takeResult(QSignalSpy &spy)
{
    return spy.takeFirst().at(0).value<JobResult>();
}

} // namespace

class AiRuntimeClockTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void watchdogExpiresOnTheInjectedClock();
    void idleUnloadFollowsTheInjectedClock();
};

void AiRuntimeClockTest::initTestCase()
{
    qRegisterMetaType<JobResult>("lightning::ai::JobResult");
    QVERIFY2(QFileInfo::exists(kMockRuntime), qPrintable(kMockRuntime));
}

void AiRuntimeClockTest::watchdogExpiresOnTheInjectedClock()
{
    AiRuntimeClient client(kMockRuntime);
    qint64 clock = 1000;
    client.setClockForTest([&clock] { return clock; });
    client.setWatchdogTimeoutForTest(300);

    QSignalSpy hello(&client, &AiRuntime::helloFinished);
    client.hello();
    QVERIFY(hello.wait(15000));

    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    client.run(1, request(QStringLiteral("hang")));

    clock += 299;
    client.runDueTimersForTest();
    QCOMPARE(finished.count(), 0);

    clock += 1;
    client.runDueTimersForTest();
    QVERIFY(finished.wait(10000));
    QVERIFY(takeResult(finished).error == ErrorCode::Timeout);
}

void AiRuntimeClockTest::idleUnloadFollowsTheInjectedClock()
{
    AiRuntimeClient client(kMockRuntime);
    qint64 clock = 1000;
    client.setClockForTest([&clock] { return clock; });
    client.setIdleTimeoutForTest(200);

    QSignalSpy finished(&client, &AiRuntime::jobFinished);
    QSignalSpy exited(&client, &AiRuntime::exited);

    client.run(2, request());
    QVERIFY(finished.wait(15000));
    QVERIFY(takeResult(finished).error == ErrorCode::None);

    clock += 199;
    client.runDueTimersForTest();
    QCOMPARE(exited.count(), 0);

    clock += 1;
    client.runDueTimersForTest();
    QVERIFY(exited.wait(5000));
}

QTEST_GUILESS_MAIN(AiRuntimeClockTest)
#include "AiRuntimeClockTest.moc"
