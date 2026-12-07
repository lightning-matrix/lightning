#include "app/DocumentWorkerLimitsLinux.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

#include <cerrno>
#include <signal.h>

using namespace lightning::documentworker;

namespace {

QString fixturePath()
{
#ifdef DOCUMENT_WORKER_BUDGET_FIXTURE
    return QString::fromUtf8(DOCUMENT_WORKER_BUDGET_FIXTURE);
#else
    return QString();
#endif
}

bool processAlive(qint64 pid)
{
    if (pid <= 0)
        return false;
    errno = 0;
    return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH;
}

HelperArtifact artifactFor(const QString &path)
{
    const QFileInfo info(path);
    HelperArtifact artifact;
    artifact.path = path;
    artifact.exists = info.isFile();
    artifact.executable = artifact.exists && info.isExecutable();
    return artifact;
}

struct DocumentProbe {
    QString text = QStringLiteral("unchanged");

    void apply(const WorkerReply &reply)
    {
        if (reply.ok && reply.header.contains("\"kind\":\"patch\""))
            text = QStringLiteral("patched");
    }
};

QByteArray documentHeader(const char *op, int id = 1)
{
    return "{\"v\":" + QByteArray::number(kProtocolVersion)
        + ",\"id\":" + QByteArray::number(id)
        + ",\"generation\":0,\"op\":\"" + QByteArray(op) + "\"}";
}

int frameCount(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return 0;
    return int(file.readAll().count('\n'));
}

QByteArray framePayloadSizes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QByteArray payloadSizes;
    for (const QByteArray &line : file.readAll().split('\n')) {
        const QList<QByteArray> parts = line.simplified().split(' ');
        if (parts.size() == 2)
            payloadSizes += parts.at(1);
    }
    return payloadSizes;
}

} // namespace

class DocumentWorkerLinuxLimitsTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY2(!fixturePath().isEmpty(),
                 "DOCUMENT_WORKER_BUDGET_FIXTURE is not configured");
        const QFileInfo fixture(fixturePath());
        QVERIFY(fixture.isFile());
        QVERIFY(fixture.isExecutable());
    }

    void defaultBudgetIsTheContractCeiling()
    {
        QCOMPARE(kLinuxWorkerAddressSpaceBytes, quint64(256) * 1024 * 1024);
        QVERIFY(kLinuxWorkerCpuSeconds > 0);
    }

    void refusesPayloadBeforeReady()
    {
        LinuxWorkerGuard guard(fixturePath());
        DocumentProbe document;

        const WorkerReply reply = guard.exchange(documentHeader("apply_change"),
                                                 QByteArrayLiteral("untrusted"));

        QVERIFY(!reply.ok);
        QVERIFY(!guard.ready());
        QCOMPARE(guard.processId(), qint64(0));
        document.apply(reply);
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void refusesPayloadAfterPrepareUntilStartAcknowledged()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString record = directory.filePath(QStringLiteral("frames.txt"));
        LinuxWorkerGuard guard(fixturePath(), LinuxWorkerBudget(),
                               {QStringLiteral("echo"), record});
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();
        QVERIFY(!guard.exchange(documentHeader("apply_change"),
                                QByteArrayLiteral("untrusted")).ok);
        QCOMPARE(frameCount(record), 0);
        QCOMPARE(admitDocumentWorker(artifactFor(fixturePath()), &guard, &guard).state,
                 GuardState::Ready);
        QCOMPARE(frameCount(record), 1);
        QCOMPARE(framePayloadSizes(record), QByteArrayLiteral("0"));
        QVERIFY(guard.exchange(documentHeader("apply_change"),
                               QByteArrayLiteral("untrusted")).ok);
        QCOMPARE(frameCount(record), 2);
        QCOMPARE(guard.processId(), pid);
        QVERIFY(guard.terminateAndReap());
    }

    void missingHelperIsNotReady()
    {
        LinuxWorkerGuard guard(QStringLiteral("/nonexistent/lightning-doc-worker"));
        const Admission admission = admitDocumentWorker(
            artifactFor(guard.helperPath()), &guard, &guard);
        QVERIFY(admission.state != GuardState::Ready);
        QCOMPARE(admission.reason, UnavailableReason::HelperMissing);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(!guard.ready());
    }

    void nonExecutableHelperIsNotReady()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString path = directory.filePath(QStringLiteral("lightning-doc-worker"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("#!/bin/sh\nexit 0\n");
        file.close();
        QVERIFY(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner));

        LinuxWorkerGuard guard(path);
        const Admission admission = admitDocumentWorker(
            artifactFor(path), &guard, &guard);
        QVERIFY(admission.state != GuardState::Ready);
        QCOMPARE(admission.reason, UnavailableReason::HelperNotExecutable);
        QVERIFY(!guard.ready());
    }

    void appliesLimitsBeforeTheStartFrame()
    {
        LinuxWorkerGuard guard(fixturePath());
        const Admission admission = admitDocumentWorker(
            artifactFor(fixturePath()), &guard, &guard);

        QCOMPARE(admission.state, GuardState::Ready);
        QVERIFY(admission.maySendStartFrame());
        QVERIFY(admission.maySendDocumentPayload());
        QVERIFY(guard.ready());
        QCOMPARE(guard.appliedAddressSpaceBytes(), kLinuxWorkerAddressSpaceBytes);
        QCOMPARE(guard.appliedCpuSeconds(), kLinuxWorkerCpuSeconds);
        QVERIFY(guard.terminateAndReap());
    }

    void memoryBudgetTerminatesOverBudgetHelper()
    {
        LinuxWorkerGuard guard(fixturePath(), LinuxWorkerBudget(),
                               QStringList{QStringLiteral("memory")});
        QCOMPARE(admitDocumentWorker(artifactFor(fixturePath()), &guard, &guard).state,
                 GuardState::Ready);
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WorkerReply reply = guard.exchange(documentHeader("apply_change"),
                                                 QByteArray(512, 'x'));
        const qint64 elapsed = timer.elapsed();

        document.apply(reply);
        QVERIFY2(!reply.ok || !reply.header.contains("\"state\":\"allocated\""),
                 "helper allocated past the 256 MiB address-space ceiling");
        QCOMPARE(guard.appliedAddressSpaceBytes(), quint64(256) * 1024 * 1024);
        QVERIFY(guard.reaped());
        QVERIFY(elapsed < 5000);
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void cpuBudgetTerminatesSpinningHelper()
    {
        LinuxWorkerBudget budget;
        budget.cpuSeconds = 1;
        budget.exchangeDeadlineMs = 12000;
        LinuxWorkerGuard guard(fixturePath(), budget,
                               QStringList{QStringLiteral("cpu")});
        QCOMPARE(admitDocumentWorker(artifactFor(fixturePath()), &guard, &guard).state,
                 GuardState::Ready);
        QCOMPARE(guard.appliedCpuSeconds(), quint32(1));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WorkerReply reply = guard.exchange(documentHeader("apply_change"),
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
        LinuxWorkerBudget budget;
        budget.exchangeDeadlineMs = 500;
        LinuxWorkerGuard guard(fixturePath(), budget,
                               QStringList{QStringLiteral("hang")});
        QCOMPARE(admitDocumentWorker(artifactFor(fixturePath()), &guard, &guard).state,
                 GuardState::Ready);
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const WorkerReply reply = guard.exchange(documentHeader("apply_change"),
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
        LinuxWorkerBudget budget;
        budget.exchangeDeadlineMs = 3000;
        LinuxWorkerGuard guard(fixturePath(), budget,
                               QStringList{QStringLiteral("exit-start")});
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const Admission admission = admitDocumentWorker(
            artifactFor(fixturePath()), &guard, &guard);
        const qint64 elapsed = timer.elapsed();

        QVERIFY(admission.state != GuardState::Ready);
        QCOMPARE(admission.reason, UnavailableReason::HelperHandshakeFailed);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(guard.reaped());
        QVERIFY(elapsed < 5000);
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void mismatchedStartReplyReceivesNoDocumentBytes()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString record = directory.filePath(QStringLiteral("frames.txt"));

        LinuxWorkerGuard guard(fixturePath(), LinuxWorkerBudget(),
                               QStringList{QStringLiteral("mismatch"), record});
        const Admission admission = admitDocumentWorker(
            artifactFor(fixturePath()), &guard, &guard);

        QVERIFY(admission.state != GuardState::Ready);
        QCOMPARE(admission.reason, UnavailableReason::ProtocolMismatch);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(guard.reaped());
        QCOMPARE(frameCount(record), 1);
        QCOMPARE(framePayloadSizes(record), QByteArrayLiteral("0"));

        // The failed admission must keep document bytes out even if the caller
        // tries the document channel afterwards.
        const WorkerReply reply = guard.exchange(documentHeader("apply_change"),
                                                 QByteArrayLiteral("document"));
        QVERIFY(!reply.ok);
        QCOMPARE(frameCount(record), 1);
    }

    void failedGuardReceivesNoDocumentBytes()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString record = directory.filePath(QStringLiteral("frames.txt"));

        LinuxWorkerBudget budget;
        budget.addressSpaceBytes = 0;
        LinuxWorkerGuard guard(fixturePath(), budget,
                               QStringList{QStringLiteral("echo"), record});
        const Admission admission = admitDocumentWorker(
            artifactFor(fixturePath()), &guard, &guard);

        QVERIFY(admission.state != GuardState::Ready);
        QCOMPARE(admission.reason, UnavailableReason::PlatformGuardFailed);
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(guard.processId(), qint64(0));
        QVERIFY(!QFileInfo::exists(record) || frameCount(record) == 0);
    }

    void actualHelperUsesTheAdmittedProcessForDocumentExchange()
    {
#ifndef DOCUMENT_WORKER_REAL_HELPER
        QSKIP("Rust backend disabled; no real document helper is built");
#else
        const QString helper = QString::fromUtf8(DOCUMENT_WORKER_REAL_HELPER);
        QVERIFY2(!helper.isEmpty() && QFileInfo(helper).isFile(),
                 "Configured document helper is missing");

        LinuxWorkerGuard guard(helper);
        const Admission admission = admitDocumentWorker(
            artifactFor(helper), &guard, &guard);
        QCOMPARE(admission.state, GuardState::Ready);
        QVERIFY(admission.maySendDocumentPayload());
        QCOMPARE(guard.appliedAddressSpaceBytes(), kLinuxWorkerAddressSpaceBytes);
        const qint64 pid = guard.processId();
        QVERIFY(pid > 0);

        const WorkerReply reply =
            guard.exchange(documentHeader("view_heads"), QByteArray());
        QVERIFY(reply.ok);
        QVERIFY2(reply.header.contains("\"kind\":\"error\""), reply.header.constData());
        QVERIFY2(reply.header.contains("no_document"), reply.header.constData());

        // Document bytes reach the same admitted process, not a new child.
        const WorkerReply payloadReply = guard.exchange(
            documentHeader("apply_change", 2), QByteArrayLiteral("document-bytes"));
        QVERIFY(payloadReply.ok);
        QVERIFY2(payloadReply.header.contains("\"kind\":\"error\""),
                 payloadReply.header.constData());
        QCOMPARE(guard.processId(), pid);
        QVERIFY(guard.reaped() || guard.terminateAndReap());
        QVERIFY(guard.reaped());
        QVERIFY(!processAlive(pid));
#endif
    }
};

QTEST_GUILESS_MAIN(DocumentWorkerLinuxLimitsTest)
#include "DocumentWorkerLinuxLimitsTest.moc"
