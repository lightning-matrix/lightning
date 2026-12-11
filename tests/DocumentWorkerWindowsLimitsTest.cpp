#include "app/DocumentWorkerLimitsWindows.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <signal.h>
#endif

using namespace lightning::documentworker;

namespace {

QString fixturePath()
{
#ifdef DOCUMENT_WORKER_WINDOWS_FIXTURE
    return QString::fromUtf8(DOCUMENT_WORKER_WINDOWS_FIXTURE);
#else
    return QString();
#endif
}

#if defined(Q_OS_WIN)
bool processAlive(qint64 pid)
{
    if (pid <= 0)
        return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 static_cast<DWORD>(pid));
    if (!process)
        return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    const bool ok = GetExitCodeProcess(process, &code);
    CloseHandle(process);
    return ok && code == STILL_ACTIVE;
}
#endif

struct DocumentProbe {
    QString text = QStringLiteral("unchanged");

    void apply(const WindowsWorkerReply &reply)
    {
        if (reply.ok && reply.header.contains("\"kind\":\"patch\""))
            text = QStringLiteral("patched");
    }
};

#if defined(Q_OS_WIN)
bool startSucceeded(const WindowsWorkerReply &reply)
{
    return reply.ok && reply.header.contains("\"state\":\"started\"");
}
#endif

#if !defined(Q_OS_WIN)
HelperArtifact fixtureArtifact()
{
    HelperArtifact artifact;
    artifact.path = fixturePath();
    artifact.exists = !artifact.path.isEmpty();
    artifact.executable = artifact.exists;
    return artifact;
}
#endif

} // namespace

class DocumentWorkerWindowsLimitsTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY2(!fixturePath().isEmpty(),
                 "DOCUMENT_WORKER_WINDOWS_FIXTURE is not configured");
        const QFileInfo fixture(fixturePath());
        QVERIFY(fixture.isFile());
        QVERIFY(fixture.isExecutable());
    }

    void configuredProtocolIsPositive()
    {
        QVERIFY(kProtocolVersion > 0);
    }

    void defaultBudgetIsTheContractCeiling()
    {
        QCOMPARE(kWindowsWorkerProcessMemoryBytes, quint64(256) * 1024 * 1024);
        QVERIFY(kWindowsWorkerCpuSeconds > 0);

        const WindowsWorkerBudget budget;
        QCOMPARE(budget.processMemoryBytes, quint64(256) * 1024 * 1024);
        QVERIFY(budget.cpuSeconds > 0);
        QVERIFY(budget.startDeadlineMs > 0);
        QVERIFY(budget.exchangeDeadlineMs > 0);
    }

    void admissionRequiresTheMatchingStartReply_data()
    {
        QTest::addColumn<QByteArray>("header");
        QTest::addColumn<QByteArray>("payload");
        QTest::addColumn<quint64>("id");
        QTest::addColumn<quint64>("generation");
        QTest::addColumn<bool>("accepted");

        const auto reply = [](quint32 version, quint64 id, quint64 generation,
                              const char *kind, const char *state) {
            return QByteArray("{\"v\":") + QByteArray::number(version)
                + ",\"id\":" + QByteArray::number(id)
                + ",\"generation\":" + QByteArray::number(generation)
                + ",\"kind\":\"" + kind + "\",\"state\":\"" + state + "\"}";
        };

        QTest::newRow("matching")
            << reply(kProtocolVersion, 0, 7, "state", "started")
            << QByteArray() << quint64(0) << quint64(7) << true;
        QTest::newRow("wrong-protocol")
            << reply(kProtocolVersion + 1, 0, 7, "state", "started")
            << QByteArray() << quint64(0) << quint64(7) << false;
        QTest::newRow("wrong-id")
            << reply(kProtocolVersion, 1, 7, "state", "started")
            << QByteArray() << quint64(0) << quint64(7) << false;
        QTest::newRow("wrong-generation")
            << reply(kProtocolVersion, 0, 8, "state", "started")
            << QByteArray() << quint64(0) << quint64(7) << false;
        QTest::newRow("payload-present")
            << reply(kProtocolVersion, 0, 7, "state", "started")
            << QByteArrayLiteral("untrusted") << quint64(0) << quint64(7) << false;
        QTest::newRow("not-started")
            << reply(kProtocolVersion, 0, 7, "state", "idle")
            << QByteArray() << quint64(0) << quint64(7) << false;
        QTest::newRow("not-a-state")
            << reply(kProtocolVersion, 0, 7, "patch", "started")
            << QByteArray() << quint64(0) << quint64(7) << false;
        QTest::newRow("malformed-json")
            << QByteArrayLiteral("{")
            << QByteArray() << quint64(0) << quint64(7) << false;
    }

    void admissionRequiresTheMatchingStartReply()
    {
        QFETCH(QByteArray, header);
        QFETCH(QByteArray, payload);
        QFETCH(quint64, id);
        QFETCH(quint64, generation);
        QFETCH(bool, accepted);

        QCOMPARE(admitsStartReply(header, payload, id, generation), accepted);
    }

    void refusesPayloadBeforeReady()
    {
        WindowsWorkerGuard guard(fixturePath());
        DocumentProbe document;

        const WindowsWorkerReply reply = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":1,\"op\":\"apply_change\"}"),
            QByteArrayLiteral("untrusted"));

        QVERIFY(!reply.ok);
        QVERIFY(!guard.ready());
        QCOMPARE(guard.processId(), qint64(0));
        document.apply(reply);
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void missingHelperIsNotReady()
    {
        WindowsWorkerGuard guard(QStringLiteral("/nonexistent/lightning-doc-worker"));
        const GuardResult result = guard.prepare();
        QVERIFY(result.state != GuardState::Ready);
        QVERIFY(!guard.ready());
    }

#if !defined(Q_OS_WIN)
    void unsupportedPlatformRefusesToClaimProtection()
    {
        WindowsWorkerGuard guard(fixturePath());
        const GuardResult result = guard.prepare();

        QCOMPARE(result.state, GuardState::Unsupported);
        QCOMPARE(result.reason, UnavailableReason::PlatformGuardUnsupported);
        QVERIFY(!guard.ready());

        const Admission admission =
            admitDocumentWorker(fixtureArtifact(), &guard, &guard);
        QCOMPARE(admission.state, GuardState::Unsupported);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());

        DocumentProbe document;
        document.apply(guard.start(1));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void admissionWithoutGuardOrHandshakeFailsClosed()
    {
        WindowsWorkerGuard guard(fixturePath());
        QVERIFY(!admitDocumentWorker(fixtureArtifact(), nullptr, &guard)
                     .maySendStartFrame());
        QVERIFY(!admitDocumentWorker(fixtureArtifact(), &guard, nullptr)
                     .maySendStartFrame());
        QVERIFY(!guard.started());
    }
#endif

#if defined(Q_OS_WIN)
    void nonExecutableHelperIsNotReady()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString path =
            directory.filePath(QStringLiteral("lightning-doc-worker"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("#!/bin/sh\nexit 0\n");
        file.close();
        QVERIFY(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner));

        WindowsWorkerGuard guard(path);
        const GuardResult result = guard.prepare();
        QVERIFY(result.state != GuardState::Ready);
        QCOMPARE(result.reason, UnavailableReason::HelperNotExecutable);
        QVERIFY(!guard.ready());
    }

    void appliesLimitsBeforeTheStartFrame()
    {
        WindowsWorkerGuard guard(fixturePath());
        const GuardResult result = guard.prepare();
        QCOMPARE(result.state, GuardState::Ready);
        QVERIFY(guard.ready());
        QCOMPARE(guard.appliedProcessMemoryBytes(),
                 kWindowsWorkerProcessMemoryBytes);
        QCOMPARE(guard.appliedCpuSeconds(), kWindowsWorkerCpuSeconds);

        const WindowsWorkerReply started = guard.start(3);
        QVERIFY(startSucceeded(started));
        QVERIFY(guard.terminateAndReap());
    }

    void wrongProtocolStartReplyIsRejectedAndPayloadRefused()
    {
        WindowsWorkerGuard guard(fixturePath(), WindowsWorkerBudget(),
                                 QStringList{QStringLiteral("wrong-protocol")});
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();

        const WindowsWorkerReply started = guard.start(5);
        QVERIFY(!started.ok);
        QVERIFY(!guard.ready());
        QVERIFY(!guard.started());
        QVERIFY(guard.reaped());
        QVERIFY(!processAlive(pid));

        DocumentProbe document;
        const WindowsWorkerReply payload = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":5,\"op\":\"apply_change\"}"),
            QByteArrayLiteral("untrusted"));
        document.apply(payload);
        QVERIFY(!payload.ok);
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void exchangeBeforeStartIsRefused()
    {
        WindowsWorkerGuard guard(fixturePath());
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        DocumentProbe document;

        const WindowsWorkerReply early = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":9,\"op\":\"apply_change\"}"),
            QByteArrayLiteral("untrusted"));
        document.apply(early);
        QVERIFY(!early.ok);
        QVERIFY(!guard.started());
        QCOMPARE(document.text, QStringLiteral("unchanged"));

        QVERIFY(startSucceeded(guard.start(9)));
        QVERIFY(guard.started());
        QVERIFY(guard.terminateAndReap());
    }

    void zeroBudgetIsRejected()
    {
        WindowsWorkerBudget budget;
        budget.processMemoryBytes = 0;
        WindowsWorkerGuard guard(fixturePath(), budget);
        const GuardResult result = guard.prepare();
        QCOMPARE(result.state, GuardState::Failed);
        QCOMPARE(result.reason, UnavailableReason::PlatformGuardFailed);
        QVERIFY(!guard.ready());
    }

    void memoryBudgetTerminatesOverBudgetHelper()
    {
        WindowsWorkerGuard guard(fixturePath(), WindowsWorkerBudget(),
                                 QStringList{QStringLiteral("memory")});
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QVERIFY(startSucceeded(guard.start(1)));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WindowsWorkerReply reply = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":1,\"op\":\"apply_change\"}"),
            QByteArray(512, 'x'));
        const qint64 elapsed = timer.elapsed();

        document.apply(reply);
        QVERIFY2(!reply.ok || !reply.header.contains("\"state\":\"allocated\""),
                 "helper allocated past the 256 MiB process-memory ceiling");
        QCOMPARE(guard.appliedProcessMemoryBytes(),
                 quint64(256) * 1024 * 1024);
        QVERIFY(guard.reaped());
        QVERIFY(elapsed < 5000);
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void cpuBudgetTerminatesSpinningHelper()
    {
        WindowsWorkerBudget budget;
        budget.cpuSeconds = 1;
        budget.exchangeDeadlineMs = 12000;
        WindowsWorkerGuard guard(fixturePath(), budget,
                                 QStringList{QStringLiteral("cpu")});
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QCOMPARE(guard.appliedCpuSeconds(), quint32(1));
        QVERIFY(startSucceeded(guard.start(1)));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WindowsWorkerReply reply = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":1,\"op\":\"apply_change\"}"),
            QByteArrayLiteral("spin"));
        const qint64 elapsed = timer.elapsed();

        document.apply(reply);
        QVERIFY(!reply.ok);
        QVERIFY(guard.reaped());
        QVERIFY2(elapsed < 8000, "CPU ceiling did not end the helper");
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void hangDuringExchangeIsKilledAndReaped()
    {
        WindowsWorkerBudget budget;
        budget.exchangeDeadlineMs = 500;
        WindowsWorkerGuard guard(fixturePath(), budget,
                                 QStringList{QStringLiteral("hang")});
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QVERIFY(startSucceeded(guard.start(1)));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WindowsWorkerReply reply = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":1,\"op\":\"apply_change\"}"),
            QByteArrayLiteral("hang"));
        const qint64 elapsed = timer.elapsed();

        document.apply(reply);
        QVERIFY(!reply.ok);
        QVERIFY(guard.reaped());
        QVERIFY(elapsed < 5000);
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void helperExitDuringStartHandshakeKeepsDocumentState()
    {
        WindowsWorkerBudget budget;
        budget.exchangeDeadlineMs = 3000;
        WindowsWorkerGuard guard(fixturePath(), budget,
                                 QStringList{QStringLiteral("exit-start")});
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WindowsWorkerReply started = guard.start(1);
        const qint64 elapsed = timer.elapsed();

        document.apply(started);
        QVERIFY(!started.ok);
        QVERIFY(guard.reaped());
        QVERIFY(elapsed < 5000);
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void destroyingTheGuardKillsTheWaitingHelper()
    {
        qint64 pid = 0;
        {
            WindowsWorkerGuard guard(fixturePath());
            QCOMPARE(guard.prepare().state, GuardState::Ready);
            QVERIFY(startSucceeded(guard.start(1)));
            pid = guard.processId();
            QVERIFY(processAlive(pid));
        }
        QTRY_VERIFY(!processAlive(pid));
    }
#endif
};

QTEST_GUILESS_MAIN(DocumentWorkerWindowsLimitsTest)
#include "DocumentWorkerWindowsLimitsTest.moc"
