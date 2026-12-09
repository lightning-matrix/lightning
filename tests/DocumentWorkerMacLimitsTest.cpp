#include "app/DocumentWorkerLimits.h"
#include "app/DocumentWorkerLimitsMac.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

using namespace lightning::documentworker;

namespace {

constexpr std::uint32_t kMaxHeaderBytes = 16 * 1024;
constexpr std::uint32_t kMaxPayloadBytes = 64 * 1024;
constexpr std::size_t kOverBudgetBytes = 384ull * 1024 * 1024;

bool readExact(int fd, void *buffer, std::size_t length)
{
    auto *bytes = static_cast<unsigned char *>(buffer);
    std::size_t filled = 0;
    while (filled < length) {
        const ssize_t count = ::read(fd, bytes + filled, length - filled);
        if (count <= 0)
            return false;
        filled += std::size_t(count);
    }
    return true;
}

bool readU32(int fd, std::uint32_t *value)
{
    unsigned char bytes[4];
    if (!readExact(fd, bytes, sizeof(bytes)))
        return false;
    *value = (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16)
        | (std::uint32_t(bytes[2]) << 8) | std::uint32_t(bytes[3]);
    return true;
}

bool readFrame(int fd, std::vector<unsigned char> *header,
               std::vector<unsigned char> *payload)
{
    std::uint32_t headerLen = 0;
    if (!readU32(fd, &headerLen) || headerLen > kMaxHeaderBytes)
        return false;
    header->resize(headerLen);
    if (headerLen > 0 && !readExact(fd, header->data(), headerLen))
        return false;
    std::uint32_t payloadLen = 0;
    if (!readU32(fd, &payloadLen) || payloadLen > kMaxPayloadBytes)
        return false;
    payload->resize(payloadLen);
    return payloadLen == 0 || readExact(fd, payload->data(), payloadLen);
}

bool writeAll(int fd, const unsigned char *bytes, std::size_t length)
{
    std::size_t written = 0;
    while (written < length) {
        const ssize_t count = ::write(fd, bytes + written, length - written);
        if (count <= 0)
            return false;
        written += std::size_t(count);
    }
    return true;
}

bool writeFrame(int fd, const std::string &header,
                const std::string &payload = std::string())
{
    const std::uint32_t headerLen = std::uint32_t(header.size());
    unsigned char prefix[4] = {
        static_cast<unsigned char>((headerLen >> 24) & 0xff),
        static_cast<unsigned char>((headerLen >> 16) & 0xff),
        static_cast<unsigned char>((headerLen >> 8) & 0xff),
        static_cast<unsigned char>(headerLen & 0xff),
    };
    if (!writeAll(fd, prefix, sizeof(prefix)))
        return false;
    if (!writeAll(fd, reinterpret_cast<const unsigned char *>(header.data()),
                  header.size()))
        return false;
    const std::uint32_t payloadLen = std::uint32_t(payload.size());
    unsigned char payloadPrefix[4] = {
        static_cast<unsigned char>((payloadLen >> 24) & 0xff),
        static_cast<unsigned char>((payloadLen >> 16) & 0xff),
        static_cast<unsigned char>((payloadLen >> 8) & 0xff),
        static_cast<unsigned char>(payloadLen & 0xff),
    };
    if (!writeAll(fd, payloadPrefix, sizeof(payloadPrefix)))
        return false;
    return payload.empty()
        || writeAll(fd, reinterpret_cast<const unsigned char *>(payload.data()),
                    payload.size());
}

std::string state(const char *value)
{
    return std::string("{\"v\":1,\"id\":0,\"generation\":0,\"kind\":\"state\",\"state\":\"")
        + value + "\"}";
}

// Runs as the helper under test when the test binary is started with the
// fixture argument; it speaks the same frames as lightning-doc-worker.
int runFixture(const std::string &mode)
{
    std::vector<unsigned char> header;
    std::vector<unsigned char> payload;
    if (mode == "exit-start") {
        ::usleep(500'000);
        return 7;
    }
    if (!readFrame(STDIN_FILENO, &header, &payload))
        return 2;

    if (mode == "wrong-protocol") {
        writeFrame(STDOUT_FILENO,
                   "{\"v\":2,\"id\":0,\"generation\":0,\"kind\":\"error\","
                   "\"reason\":\"wrong_protocol\"}");
        for (;;)
            ::pause();
    }
    if (mode == "wrong-generation") {
        writeFrame(STDOUT_FILENO,
                   "{\"v\":1,\"id\":0,\"generation\":9,\"kind\":\"state\","
                   "\"state\":\"started\"}");
        for (;;)
            ::pause();
    }
    if (mode == "start-payload") {
        writeFrame(STDOUT_FILENO, state("started"), "unexpected");
        for (;;)
            ::pause();
    }
    if (!writeFrame(STDOUT_FILENO, state("started")))
        return 2;

    if (mode == "memory") {
        if (!readFrame(STDIN_FILENO, &header, &payload))
            return 2;
        void *memory = ::mmap(nullptr, kOverBudgetBytes, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED)
            return 3;
        volatile char *bytes = static_cast<volatile char *>(memory);
        for (std::size_t offset = 0; offset < kOverBudgetBytes; offset += 4096)
            bytes[offset] = 1;
        if (!writeFrame(STDOUT_FILENO, state("allocated")))
            return 3;
        ::sleep(10);
        return 0;
    }
    if (mode == "cpu") {
        if (!readFrame(STDIN_FILENO, &header, &payload))
            return 2;
        volatile std::uint64_t counter = 0;
        for (;;)
            counter = counter + 1;
    }
    if (mode == "hang") {
        if (!readFrame(STDIN_FILENO, &header, &payload))
            return 2;
        for (;;)
            ::pause();
    }
    for (;;) {
        if (!readFrame(STDIN_FILENO, &header, &payload))
            return 0;
        if (!writeFrame(STDOUT_FILENO, state("ok")))
            return 2;
    }
}

QString fixturePath()
{
    return QCoreApplication::applicationFilePath();
}

bool processAlive(qint64 pid)
{
    if (pid <= 0)
        return false;
    errno = 0;
    return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH;
}

struct DocumentProbe {
    QString text = QStringLiteral("unchanged");

    void apply(const MacWorkerReply &reply)
    {
        if (reply.ok && reply.header.contains("\"kind\":\"patch\""))
            text = QStringLiteral("patched");
    }

    void apply(const StartReply &reply)
    {
        if (reply.status == StartReply::Status::Received
            && reply.header.contains("\"kind\":\"patch\""))
            text = QStringLiteral("patched");
    }
};

HelperArtifact fixtureArtifact()
{
    HelperArtifact artifact;
    artifact.path = fixturePath();
    artifact.exists = true;
    artifact.executable = true;
    return artifact;
}

bool startSucceeded(const StartReply &reply)
{
    return reply.status == StartReply::Status::Received
        && validateStartReply(reply.header, reply.payload).state == GuardState::Ready;
}

} // namespace

class DocumentWorkerMacLimitsTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        const QFileInfo fixture(fixturePath());
        QVERIFY(fixture.isFile());
        QVERIFY(fixture.isExecutable());
    }

    void defaultBudgetIsTheContractCeiling()
    {
        QCOMPARE(kMacWorkerMemoryCeilingBytes, quint64(256) * 1024 * 1024);
        QVERIFY(kMacWorkerCpuSeconds > 0);
    }

    void refusesPayloadBeforeReady()
    {
        MacWorkerGuard guard(fixturePath());
        DocumentProbe document;

        const MacWorkerReply reply = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":1,\"op\":\"apply_change\"}"),
            QByteArrayLiteral("untrusted"));

        QVERIFY(!reply.ok);
        QVERIFY(!guard.ready());
        QCOMPARE(guard.processId(), qint64(0));
        document.apply(reply);
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void refusesPayloadAfterPrepareUntilStartAcknowledged()
    {
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=echo")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();
        const QByteArray header =
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":0,\"op\":\"apply_change\"}");
        const QByteArray payload = QByteArrayLiteral("untrusted");
        QVERIFY(!guard.exchange(header, payload).ok);
        QVERIFY(startSucceeded(guard.exchangeStart()));
        QVERIFY(guard.exchange(header, payload).ok);
        QVERIFY(guard.exchangeStart().status != StartReply::Status::Received);
        QCOMPARE(guard.processId(), pid);
        QVERIFY(guard.terminateAndReap());
    }

    void missingHelperIsNotReady()
    {
        MacWorkerGuard guard(QStringLiteral("/nonexistent/lightning-doc-worker"));
        const GuardResult result = guard.prepare();
        QVERIFY(result.state != GuardState::Ready);
        QCOMPARE(result.reason, UnavailableReason::HelperMissing);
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

        MacWorkerGuard guard(path);
        const GuardResult result = guard.prepare();
        QVERIFY(result.state != GuardState::Ready);
        QCOMPARE(result.reason, UnavailableReason::HelperNotExecutable);
        QVERIFY(!guard.ready());
    }

    void unavailableMeterKeepsTheGuardClosed()
    {
        // Darwin has no public hard memory limiter; without a measurement the
        // guard must refuse rather than claim a ceiling it cannot enforce.
        const MacWorkerMeter noMeter = [](qint64) { return MacWorkerMeasurement(); };
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=echo")},
                             noMeter, MacWorkerEnforcement::Proven);
        const GuardResult result = guard.prepare();
        QCOMPARE(result.state, GuardState::Unsupported);
        QCOMPARE(result.reason, UnavailableReason::PlatformGuardUnsupported);
        QVERIFY(!guard.ready());

        QCOMPARE(guard.exchangeStart().status, StartReply::Status::Failed);
    }

    void functioningMeterAloneCannotAdmit()
    {
        // A measurement is not enforcement: native admission stays closed until
        // a native artifact proves a hard ceiling before start.
        const MacWorkerMeter meter =
            [](qint64) { return MacWorkerMeasurement{1024, 0}; };
        HelperArtifact artifact;
        artifact.path = fixturePath();
        artifact.exists = true;
        artifact.executable = true;

        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(), {}, meter);
        const GuardResult result = guard.prepare();
        QCOMPARE(result.state, GuardState::Unsupported);
        QCOMPARE(result.reason, UnavailableReason::PlatformGuardUnsupported);
        QVERIFY(!guard.ready());
        QCOMPARE(guard.processId(), qint64(0));

        const Admission admission = admitDocumentWorker(artifact, &guard, &guard);
        QCOMPARE(admission.state, GuardState::Unsupported);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(guard.exchangeStart().status != StartReply::Status::Received);
    }

    void wrongProtocolStartReplyIsRejected()
    {
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=wrong-protocol")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();

        const Admission admission =
            admitDocumentWorker(fixtureArtifact(), &guard, &guard);
        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::ProtocolMismatch);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(guard.reaped());
        QVERIFY(!processAlive(pid));
        QVERIFY(!guard.exchange(QByteArrayLiteral("{\"v\":1}"),
                                QByteArrayLiteral("untrusted")).ok);
    }

    void wrongGenerationStartReplyIsRejected()
    {
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=wrong-generation")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();

        const Admission admission =
            admitDocumentWorker(fixtureArtifact(), &guard, &guard);
        QCOMPARE(admission.state, GuardState::Failed);
        QCOMPARE(admission.reason, UnavailableReason::HelperHandshakeFailed);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(guard.reaped());
        QVERIFY(!processAlive(pid));
    }

    void startAcknowledgementMustBePayloadFree()
    {
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=start-payload")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();

        const Admission admission =
            admitDocumentWorker(fixtureArtifact(), &guard, &guard);
        QCOMPARE(admission.state, GuardState::Failed);
        QCOMPARE(admission.reason, UnavailableReason::HelperHandshakeFailed);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(guard.reaped());
        QVERIFY(!processAlive(pid));
    }

    void prepareIsIdempotentAndMetered()
    {
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=echo")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();
        QVERIFY(pid > 0);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QCOMPARE(guard.processId(), pid);
        QVERIFY(guard.terminateAndReap());
        QVERIFY(guard.reaped());
    }

    void enforcesMemoryCeilingAndReaps()
    {
        MacWorkerBudget budget;
        budget.pollIntervalMs = 2;
        budget.exchangeDeadlineMs = 12000;
        MacWorkerGuard guard(fixturePath(), budget,
                             QStringList{QStringLiteral("--document-worker-fixture=memory")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QVERIFY(startSucceeded(guard.exchangeStart()));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const MacWorkerReply reply = guard.exchange(
            QByteArrayLiteral("{\"v\":1,\"id\":1,\"generation\":1,\"op\":\"apply_change\"}"),
            QByteArray(512, 'x'));
        const qint64 elapsed = timer.elapsed();

        document.apply(reply);
        QVERIFY2(!reply.ok || !reply.header.contains("\"state\":\"allocated\""),
                 "helper allocated past the 256 MiB measured ceiling");
        QVERIFY(guard.reaped());
        QVERIFY2(elapsed < 5000, "memory ceiling did not end the helper");
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void enforcesCpuBudgetAndReaps()
    {
        MacWorkerBudget budget;
        budget.cpuSeconds = 1;
        budget.pollIntervalMs = 5;
        budget.exchangeDeadlineMs = 12000;
        MacWorkerGuard guard(fixturePath(), budget,
                             QStringList{QStringLiteral("--document-worker-fixture=cpu")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QVERIFY(startSucceeded(guard.exchangeStart()));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const MacWorkerReply reply = guard.exchange(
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
        MacWorkerBudget budget;
        budget.exchangeDeadlineMs = 500;
        MacWorkerGuard guard(fixturePath(), budget,
                             QStringList{QStringLiteral("--document-worker-fixture=hang")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        QVERIFY(startSucceeded(guard.exchangeStart()));
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const MacWorkerReply reply = guard.exchange(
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
        MacWorkerBudget budget;
        budget.exchangeDeadlineMs = 3000;
        MacWorkerGuard guard(fixturePath(), budget,
                             QStringList{QStringLiteral("--document-worker-fixture=exit-start")},
                             {}, MacWorkerEnforcement::Proven);
        QCOMPARE(guard.prepare().state, GuardState::Ready);
        const qint64 pid = guard.processId();
        DocumentProbe document;

        QElapsedTimer timer;
        timer.start();
        const StartReply started = guard.exchangeStart();
        const qint64 elapsed = timer.elapsed();

        document.apply(started);
        QVERIFY(started.status != StartReply::Status::Received);
        QVERIFY(guard.reaped());
        QVERIFY(elapsed < 5000);
        QVERIFY(!processAlive(pid));
        QCOMPARE(document.text, QStringLiteral("unchanged"));
    }

    void admissionNeedsTheReadyGuard()
    {
        HelperArtifact artifact;
        artifact.path = fixturePath();
        artifact.exists = true;
        artifact.executable = true;

        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=echo")},
                             {}, MacWorkerEnforcement::Proven);
        const Admission admission = admitDocumentWorker(artifact, &guard, &guard);
        QCOMPARE(admission.state, GuardState::Ready);
        QVERIFY(admission.maySendStartFrame());
        QVERIFY(admission.maySendDocumentPayload());
        QVERIFY(guard.terminateAndReap());
    }

    void admissionRefusesWithoutAMeter()
    {
        HelperArtifact artifact;
        artifact.path = fixturePath();
        artifact.exists = true;
        artifact.executable = true;

        const MacWorkerMeter noMeter = [](qint64) { return MacWorkerMeasurement(); };
        MacWorkerGuard guard(fixturePath(), MacWorkerBudget(),
                             {QStringLiteral("--document-worker-fixture=echo")},
                             noMeter, MacWorkerEnforcement::Proven);
        const Admission admission = admitDocumentWorker(artifact, &guard, &guard);
        QCOMPARE(admission.state, GuardState::Unsupported);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(admission.reason, UnavailableReason::PlatformGuardUnsupported);
    }
};

int main(int argc, char **argv)
{
    if (argc > 1) {
        const QString argument = QString::fromLocal8Bit(argv[1]);
        const QString prefix = QStringLiteral("--document-worker-fixture=");
        if (argument.startsWith(prefix))
            return runFixture(argument.mid(prefix.size()).toStdString());
    }
    QCoreApplication app(argc, argv);
    DocumentWorkerMacLimitsTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "DocumentWorkerMacLimitsTest.moc"
