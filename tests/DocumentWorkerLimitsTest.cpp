#include "app/DocumentWorkerLimits.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include <utility>

using namespace lightning::documentworker;

namespace {

class FakeGuard : public PlatformGuard
{
public:
    explicit FakeGuard(GuardResult result)
        : m_result(result)
    {
    }

    GuardResult prepare() override
    {
        ++prepared;
        return m_result;
    }

    int prepared = 0;

private:
    GuardResult m_result;
};

StartReply receivedReply(const QByteArray &header, const QByteArray &payload = QByteArray())
{
    return {StartReply::Status::Received, 0, header, payload};
}

class FakeHandshake : public HelperHandshake
{
public:
    explicit FakeHandshake(StartReply reply)
        : m_reply(std::move(reply))
    {
    }

    StartReply exchangeStart() override
    {
        ++called;
        return m_reply;
    }

    int called = 0;

private:
    StartReply m_reply;
};

HelperArtifact validArtifact()
{
    HelperArtifact artifact;
    artifact.path = QStringLiteral("/opt/lightning/lightning-doc-worker");
    artifact.exists = true;
    artifact.executable = true;
    return artifact;
}

bool writeExecutable(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write("#!/bin/sh\nexit 0\n");
    file.close();
    return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                               | QFileDevice::ExeOwner);
}

QByteArray startReplyHeader(std::uint32_t protocolVersion)
{
    return "{\"v\":" + QByteArray::number(protocolVersion)
        + ",\"id\":0,\"generation\":0,\"kind\":\"state\",\"state\":\"started\"}";
}

#if defined(Q_OS_UNIX)
QByteArray startReplyFrame(std::uint32_t protocolVersion)
{
    return encodeHelperFrame(startReplyHeader(protocolVersion));
}

QByteArray readBytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.readAll();
}

QString shellPath()
{
    const QString found = QStandardPaths::findExecutable(QStringLiteral("sh"));
    if (!found.isEmpty())
        return found;
    for (const QString &candidate : {QStringLiteral("/bin/sh"),
                                     QStringLiteral("/usr/bin/sh"),
                                     QStringLiteral("/run/current-system/sw/bin/sh")}) {
        if (QFileInfo::exists(candidate))
            return candidate;
    }
    return {};
}

// Writes a POSIX shell fake helper that consumes exactly one start frame,
// replies (or stays silent), then records any further bytes it receives.
bool writeFakeHelper(const QTemporaryDir &directory, const QString &name,
                     const QByteArray &reply, bool respond, QString *receivedPath)
{
    const QString path = directory.filePath(name);
    const QString replyPath = directory.filePath(name + QStringLiteral(".reply"));
    *receivedPath = directory.filePath(name + QStringLiteral(".received"));

    QFile replyFile(replyPath);
    if (!replyFile.open(QIODevice::WriteOnly))
        return false;
    replyFile.write(reply);
    replyFile.close();

    QFile helper(path);
    if (!helper.open(QIODevice::WriteOnly))
        return false;
    QByteArray script = "#!/bin/sh\n";
    script += "dd bs=1 count="
        + QByteArray::number(int(encodeStartRequest(kProtocolVersion).size()))
        + " of=/dev/null 2>/dev/null\n";
    if (respond)
        script += "cat '" + replyPath.toUtf8() + "'\n";
    else
        script += "sleep 5\n";
    script += "cat > '" + receivedPath->toUtf8() + "'\n";
    helper.write(script);
    helper.close();
    return helper.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                 | QFileDevice::ExeOwner);
}

// Drives the bounded, payload-free exchange the platform guard will run on its
// spawned helper and hands the raw reply to the shared validator.
class ProcessHandshake : public HelperHandshake
{
public:
    ProcessHandshake(QString shellPath, QString helperPath, int deadlineMs)
        : m_shellPath(std::move(shellPath))
        , m_helperPath(std::move(helperPath))
        , m_deadlineMs(deadlineMs)
    {
        m_process.setProcessChannelMode(QProcess::SeparateChannels);
        m_process.setStandardErrorFile(QProcess::nullDevice());
    }

    ~ProcessHandshake() override { stop(); }

    StartReply exchangeStart() override
    {
        m_process.setProgram(m_shellPath);
        m_process.setArguments({m_helperPath});
        m_process.start();
        if (!m_process.waitForStarted(m_deadlineMs))
            return {StartReply::Status::TimedOut, 0, {}, {}};

        const QByteArray request = encodeStartRequest(kProtocolVersion);
        if (m_process.write(request) != request.size()
            || !m_process.waitForBytesWritten(m_deadlineMs)) {
            stop();
            return {StartReply::Status::Failed, 0, {}, {}};
        }

        StartReply reply;
        if (!readFrame(&reply.header, &reply.payload))
            return {StartReply::Status::TimedOut, 0, {}, {}};
        reply.status = StartReply::Status::Received;
        return reply;
    }

    bool writeDocumentFrame(const QByteArray &frame)
    {
        if (m_process.state() != QProcess::Running)
            return false;
        if (m_process.write(frame) != frame.size())
            return false;
        return m_process.waitForBytesWritten(m_deadlineMs);
    }

    void closeInput() { m_process.closeWriteChannel(); }

    bool waitForFinished(int timeoutMs) { return m_process.waitForFinished(timeoutMs); }

    void stop()
    {
        if (m_process.state() != QProcess::NotRunning) {
            m_process.kill();
            m_process.waitForFinished(m_deadlineMs);
        }
    }

private:
    bool readFrame(QByteArray *header, QByteArray *payload)
    {
        QElapsedTimer timer;
        timer.start();
        const auto fill = [&](qsizetype needed) {
            while (m_incoming.size() < needed) {
                const int left = m_deadlineMs - int(timer.elapsed());
                if (left <= 0)
                    return false;
                m_process.waitForReadyRead(left);
                m_incoming += m_process.readAllStandardOutput();
                if (m_incoming.size() < needed
                    && m_process.state() == QProcess::NotRunning)
                    return false;
            }
            return true;
        };

        if (!fill(4))
            return false;
        const quint32 headerLength = readBigEndian(0);
        if (headerLength > kMaxHeaderBytes)
            return false;
        const qsizetype headerEnd = 4 + qsizetype(headerLength);
        if (!fill(headerEnd + 4))
            return false;
        const quint32 payloadLength = readBigEndian(int(headerEnd));
        if (payloadLength > kMaxPayloadBytes)
            return false;
        const qsizetype total = headerEnd + 4 + qsizetype(payloadLength);
        if (!fill(total))
            return false;

        *header = m_incoming.mid(4, headerLength);
        *payload = m_incoming.mid(headerEnd + 4, payloadLength);
        m_incoming.remove(0, total);
        return true;
    }

    quint32 readBigEndian(int offset) const
    {
        return (quint32(quint8(m_incoming.at(offset))) << 24)
            | (quint32(quint8(m_incoming.at(offset + 1))) << 16)
            | (quint32(quint8(m_incoming.at(offset + 2))) << 8)
            | quint32(quint8(m_incoming.at(offset + 3)));
    }

    QString m_shellPath;
    QString m_helperPath;
    int m_deadlineMs;
    QProcess m_process;
    QByteArray m_incoming;
};
#endif

} // namespace

class DocumentWorkerLimitsTest : public QObject
{
    Q_OBJECT

private slots:
    void configuredProtocolIsPositive()
    {
        QVERIFY(kProtocolVersion > 0);
    }

    void missingHelperIsUnavailable()
    {
        HelperArtifact artifact = validArtifact();
        artifact.exists = false;
        FakeGuard guard(GuardResult::ready());
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion)));

        const Admission admission = admitDocumentWorker(artifact, &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::HelperMissing);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(guard.prepared, 0);
        QCOMPARE(handshake.called, 0);
    }

    void nonExecutableHelperIsUnavailable()
    {
        HelperArtifact artifact = validArtifact();
        artifact.executable = false;
        FakeGuard guard(GuardResult::ready());
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion)));

        const Admission admission = admitDocumentWorker(artifact, &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::HelperNotExecutable);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(handshake.called, 0);
    }

    void wrongProtocolHandshakeIsUnavailable()
    {
        FakeGuard guard(GuardResult::ready());
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion + 1)));

        const Admission admission =
            admitDocumentWorker(validArtifact(), &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::ProtocolMismatch);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(handshake.called, 1);
    }

    void nonresponsiveHandshakeIsUnavailable()
    {
        FakeGuard guard(GuardResult::ready());
        FakeHandshake handshake({StartReply::Status::TimedOut, 0, {}, {}});

        const Admission admission =
            admitDocumentWorker(validArtifact(), &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Failed);
        QCOMPARE(admission.reason, UnavailableReason::HelperHandshakeTimeout);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
    }

    void missingHandshakeIsUnavailable()
    {
        FakeGuard guard(GuardResult::ready());

        const Admission admission = admitDocumentWorker(validArtifact(), &guard, nullptr);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::HelperHandshakeFailed);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
    }

    void malformedStartReplyIsUnavailable()
    {
        const HandshakeResult result = validateStartReply(
            QByteArrayLiteral("not-json"), QByteArray());

        QCOMPARE(result.state, GuardState::Failed);
        QCOMPARE(result.reason, UnavailableReason::HelperHandshakeFailed);
    }

    void startReplyCarryingPayloadIsUnavailable()
    {
        const HandshakeResult result = validateStartReply(
            QByteArrayLiteral("{\"v\":1,\"id\":0,\"generation\":0,\"kind\":\"state\",\"state\":\"started\"}"),
            QByteArrayLiteral("unexpected"));

        QCOMPARE(result.state, GuardState::Failed);
        QCOMPARE(result.reason, UnavailableReason::HelperHandshakeFailed);
    }

    void unsupportedGuardBlocksStartFrameAndPayload()
    {
        FakeGuard guard(GuardResult::unsupported());
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion)));

        const Admission admission =
            admitDocumentWorker(validArtifact(), &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::PlatformGuardUnsupported);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(guard.prepared, 1);
        QCOMPARE(handshake.called, 0);
    }

    void failedGuardBlocksStartFrameAndPayload()
    {
        FakeGuard guard(GuardResult::failed());
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion)));

        const Admission admission =
            admitDocumentWorker(validArtifact(), &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Failed);
        QCOMPARE(admission.reason, UnavailableReason::PlatformGuardFailed);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(guard.prepared, 1);
        QCOMPARE(handshake.called, 0);
    }

    void missingPlatformGuardIsUnavailable()
    {
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion)));

        const Admission admission = admitDocumentWorker(validArtifact(), nullptr, &handshake);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::PlatformGuardUnsupported);
        QVERIFY(!admission.maySendStartFrame());
        QVERIFY(!admission.maySendDocumentPayload());
        QCOMPARE(handshake.called, 0);
    }

    void matchedHandshakeAdmitsStartFrameAndPayload()
    {
        FakeGuard guard(GuardResult::ready());
        FakeHandshake handshake(receivedReply(startReplyHeader(kProtocolVersion)));

        const Admission admission =
            admitDocumentWorker(validArtifact(), &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Ready);
        QCOMPARE(admission.reason, UnavailableReason::None);
        QVERIFY(admission.maySendStartFrame());
        QVERIFY(admission.maySendDocumentPayload());
        QCOMPARE(guard.prepared, 1);
        QCOMPARE(handshake.called, 1);
    }

#if defined(Q_OS_UNIX)
    void discoveredWrongProtocolHelperIsUnavailable()
    {
        QTemporaryDir directory(QStringLiteral("lightning-wrong-protocol-XXXXXX"));
        QVERIFY(directory.isValid());
        QString received;
        QVERIFY(writeFakeHelper(directory, helperExecutableName(),
                                startReplyFrame(kProtocolVersion + 1), true, &received));

        const HelperArtifact artifact = discoverHelperArtifact(directory.path());
        QVERIFY(artifact.exists);
        QVERIFY(artifact.executable);

        FakeGuard guard(GuardResult::ready());
        const QString shell = shellPath();
        QVERIFY(!shell.isEmpty());
        ProcessHandshake handshake(shell, artifact.path, 1000);
        QElapsedTimer timer;
        timer.start();
        const Admission admission = admitDocumentWorker(artifact, &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Unsupported);
        QCOMPARE(admission.reason, UnavailableReason::ProtocolMismatch);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(timer.elapsed() < 2000);

        handshake.stop();
        QCOMPARE(readBytes(received).size(), qsizetype(0));
    }

    void discoveredSilentHelperIsUnavailable()
    {
        QTemporaryDir directory(QStringLiteral("lightning-silent-XXXXXX"));
        QVERIFY(directory.isValid());
        QString received;
        QVERIFY(writeFakeHelper(directory, helperExecutableName(), {}, false, &received));

        const HelperArtifact artifact = discoverHelperArtifact(directory.path());
        QVERIFY(artifact.exists);
        QVERIFY(artifact.executable);

        FakeGuard guard(GuardResult::ready());
        const QString shell = shellPath();
        QVERIFY(!shell.isEmpty());
        ProcessHandshake handshake(shell, artifact.path, 300);
        QElapsedTimer timer;
        timer.start();
        const Admission admission = admitDocumentWorker(artifact, &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Failed);
        QCOMPARE(admission.reason, UnavailableReason::HelperHandshakeTimeout);
        QVERIFY(!admission.maySendDocumentPayload());
        QVERIFY(timer.elapsed() < 2000);

        handshake.stop();
        QCOMPARE(readBytes(received).size(), qsizetype(0));
    }

    void discoveredMatchingHelperAdmitsPayload()
    {
        QTemporaryDir directory(QStringLiteral("lightning-matching-XXXXXX"));
        QVERIFY(directory.isValid());
        QString received;
        QVERIFY(writeFakeHelper(directory, helperExecutableName(),
                                startReplyFrame(kProtocolVersion), true, &received));

        const HelperArtifact artifact = discoverHelperArtifact(directory.path());
        QVERIFY(artifact.exists);
        QVERIFY(artifact.executable);

        FakeGuard guard(GuardResult::ready());
        const QString shell = shellPath();
        QVERIFY(!shell.isEmpty());
        ProcessHandshake handshake(shell, artifact.path, 1000);
        const Admission admission = admitDocumentWorker(artifact, &guard, &handshake);

        QCOMPARE(admission.state, GuardState::Ready);
        QVERIFY(admission.maySendDocumentPayload());

        const QByteArray document =
            encodeHelperFrame(QByteArrayLiteral("{\"v\":1,\"op\":\"open_init\"}"),
                              QByteArrayLiteral("document-bytes"));
        QVERIFY(handshake.writeDocumentFrame(document));
        handshake.closeInput();
        QVERIFY(handshake.waitForFinished(2000));
        handshake.stop();
        QCOMPARE(readBytes(received).size(), document.size());
    }
#endif

    void discoveryUsesApplicationDirectoryOnly()
    {
        QTemporaryDir applicationDir(QStringLiteral("lightning-app-XXXXXX"));
        QTemporaryDir searchDir(QStringLiteral("lightning-path-XXXXXX"));
        QVERIFY(applicationDir.isValid());
        QVERIFY(searchDir.isValid());
        QVERIFY(writeExecutable(QDir(searchDir.path()).filePath(helperExecutableName())));

        const QByteArray savedPath = qgetenv("PATH");
        qputenv("PATH", searchDir.path().toUtf8());

        const HelperArtifact absent = discoverHelperArtifact(applicationDir.path());
        QVERIFY(!absent.exists);

        const QString besideApp =
            QDir(applicationDir.path()).filePath(helperExecutableName());
        QVERIFY(writeExecutable(besideApp));

        const HelperArtifact found = discoverHelperArtifact(applicationDir.path());
        qputenv("PATH", savedPath);

        QVERIFY(found.exists);
        QVERIFY(found.executable);
        QCOMPARE(QFileInfo(found.path).absoluteFilePath(),
                 QFileInfo(besideApp).absoluteFilePath());
    }

    void discoveryReportsMissingHelper()
    {
        QTemporaryDir applicationDir(QStringLiteral("lightning-empty-XXXXXX"));
        QVERIFY(applicationDir.isValid());

        const HelperArtifact artifact = discoverHelperArtifact(applicationDir.path());

        QVERIFY(!artifact.exists);
        QVERIFY(!artifact.executable);
    }

    void discoveryRejectsEmptyApplicationDirectory()
    {
        const HelperArtifact artifact = discoverHelperArtifact(QString());
        QVERIFY(!artifact.exists);
    }
};

QTEST_GUILESS_MAIN(DocumentWorkerLimitsTest)
#include "DocumentWorkerLimitsTest.moc"
