#include "ai/runtimes/llama/LlamaBackend.h"
#include "ai/runtimes/llama/LlamaPure.h"

#include "ai/AiTypes.h"
#include "ai/runtime/AiFrame.h"

#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryFile>
#include <QtTest>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobResult;
using lightning::ai::runtime::Frame;
using lightning::ai::runtime::FrameReader;
using lightning::ai::runtime::RunContext;
using lightning::ai::runtime::encodeFrame;
using lightning::ai::llama::GenParams;
using lightning::ai::llama::LlamaBackend;
using lightning::ai::llama::LlamaDriver;

namespace {

constexpr qint32 kEndOfGeneration = -2;

class FakeDriver final : public LlamaDriver
{
public:
    QString version() const override { return QStringLiteral("fake-1"); }
    bool loaded() const override { return m_loaded; }

    bool probeModel(const QString &, QString *errorId) override
    {
        if (!m_probeOk) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        return true;
    }

    bool loadModel(const QString &, int, QString *errorId) override
    {
        if (!m_loadOk) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        m_loaded = true;
        return true;
    }

    void unloadModel() override { m_loaded = false; }

    int tokenizePrompt(const QByteArray &, bool *tooLarge, QString *errorId) override
    {
        if (!m_loaded) {
            if (errorId)
                *errorId = QStringLiteral("model_missing");
            return 0;
        }
        if (m_forceTooLarge) {
            *tooLarge = true;
            return 0;
        }
        return m_promptTokens;
    }

    bool beginGeneration(const GenParams &, const std::atomic_bool &cancelled,
                         QString *errorId) override
    {
        if (!m_loaded) {
            if (errorId)
                *errorId = QStringLiteral("model_missing");
            return false;
        }
        m_cancel = const_cast<std::atomic_bool *>(&cancelled);
        m_generated = 0;
        if (cancelled.load()) {
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return false;
        }
        return true;
    }

    bool nextToken(const std::atomic_bool &cancelled, qint32 *token,
                   QString *errorId) override
    {
        if (cancelled.load()) {
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return false;
        }
        if (m_cancelAfter >= 0 && m_generated >= m_cancelAfter) {
            if (m_cancel)
                m_cancel->store(true);
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return false;
        }
        if (m_eogAfter >= 0 && m_generated >= m_eogAfter) {
            *token = kEndOfGeneration;
            return true;
        }
        *token = 1;
        ++m_generated;
        return true;
    }

    bool isEndOfGeneration(qint32 token) const override
    {
        return token == kEndOfGeneration;
    }

    QString tokenText(qint32) const override { return m_text; }

    bool m_loaded = false;
    bool m_loadOk = true;
    bool m_probeOk = true;
    bool m_forceTooLarge = false;
    int m_promptTokens = 8;
    int m_cancelAfter = -1;
    int m_eogAfter = -1;
    int m_generated = 0;
    QString m_text = QStringLiteral("x");
    std::atomic_bool *m_cancel = nullptr;
};

JobResult runFake(LlamaBackend &backend, const QJsonObject &params,
                  const QByteArray &payload, const std::atomic_bool &cancelled,
                  QList<double> *progress = nullptr, bool *partialCalled = nullptr)
{
    RunContext context{
        cancelled,
        [progress](double value) {
            if (progress)
                progress->append(value);
        },
        [partialCalled](const QString &) {
            if (partialCalled)
                *partialCalled = true;
        }};
    return backend.run(Capability::Summarization, params, 
                       QJsonObject{{QStringLiteral("kind"), QStringLiteral("text")}},
                       payload, context);
}

bool loadFake(LlamaBackend &backend)
{
    QString error;
    return backend.load(QStringLiteral("model.gguf"), Capability::Summarization, 2,
                        &error);
}

class RuntimeHarness
{
public:
    bool start()
    {
        m_process.start(QString::fromUtf8(AI_LLAMA_RUNTIME));
        return m_process.waitForStarted(20000);
    }

    bool send(const QJsonObject &header, const QByteArray &payload = {})
    {
        const QByteArray frame = encodeFrame(header, payload);
        if (frame.isEmpty())
            return false;
        return m_process.write(frame) == frame.size()
            && m_process.waitForBytesWritten(5000);
    }

    std::optional<Frame> waitFor(
        const std::function<bool(const QJsonObject &)> &predicate,
        int timeoutMs = 20000)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            if (m_process.state() != QProcess::NotRunning)
                m_process.waitForReadyRead(100);
            m_reader.feed(m_process.readAllStandardOutput());
            while (auto frame = m_reader.next()) {
                if (predicate(frame->header))
                    return frame;
            }
            if (m_process.state() == QProcess::NotRunning) {
                qWarning() << "runtime stopped" << m_process.exitCode()
                           << m_process.exitStatus() << m_process.errorString()
                           << "stderr" << m_process.readAllStandardError()
                           << "stdout" << m_process.readAllStandardOutput();
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    bool finish(int timeoutMs = 20000)
    {
        const bool finished = m_process.waitForFinished(timeoutMs);
        m_reader.feed(m_process.readAllStandardOutput());
        return finished;
    }

    QByteArray stderrBytes()
    {
        return m_process.readAllStandardError();
    }

    QProcess &process() { return m_process; }
    FrameReader &reader() { return m_reader; }

private:
    QProcess m_process;
    FrameReader m_reader;
};

QJsonObject request(const QString &op, int requestId)
{
    return {{QStringLiteral("op"), op},
            {QStringLiteral("re"), requestId}};
}

} // namespace

class AiRuntimeLlamaProtocolTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void helloReportsSummarizationOnly();
    void probeRejectsInvalidGguf();
    void runWithoutLoadStaysAlive();
    void shutdownExitsCleanly();
    void stdoutCarriesOnlyFramesAndNoPromptInStderr();

    void backendHelloReportsSummarizationOnly();
    void backendProbeReportsGguf();
    void backendProbeRejectsInvalidModel();
    void backendRunBeforeLoadIsModelMissing();
    void backendUnloadForgetsModel();
    void backendWrongPayloadKindIsRejected();
    void cancellationStopsBetweenTokens();
    void cancellationDuringPromptIsCancelled();
    void endOfGenerationStopsBeforeMaxTokens();
    void maxTokensBoundsGeneration();
    void contextLimitRejectsOversizedPrompt();
    void thinkingBlockStrippedFromRun();
    void partialIsNeverCalled();
};

void AiRuntimeLlamaProtocolTest::helloReportsSummarizationOnly()
{
    RuntimeHarness runtime;
    QVERIFY2(runtime.start(), "llama runtime did not start");
    QVERIFY(runtime.send(request(QStringLiteral("hello"), 1)));
    const auto frame = runtime.waitFor([](const QJsonObject &header) {
        return header.value(QStringLiteral("re")).toInt() == 1;
    });
    QVERIFY2(frame.has_value(), "no hello reply");
    const QJsonObject header = frame->header;
    QCOMPARE(header.value(QStringLiteral("protocol")).toInt(), 1);
    QCOMPARE(header.value(QStringLiteral("engine")).toString(),
             QStringLiteral("llama"));
    QVERIFY(header.value(QStringLiteral("capabilities")).toArray()
            == QJsonArray{QStringLiteral("summarization")});
    QVERIFY(header.value(QStringLiteral("modelFormats")).toArray()
            == QJsonArray{QStringLiteral("gguf")});
    QVERIFY(header.value(QStringLiteral("maxThreads")).toInt() >= 1);
    QVERIFY(runtime.send(request(QStringLiteral("shutdown"), 2)));
    QVERIFY(runtime.finish());
    QCOMPARE(runtime.process().exitCode(), 0);
}

void AiRuntimeLlamaProtocolTest::probeRejectsInvalidGguf()
{
    RuntimeHarness runtime;
    QVERIFY(runtime.start());
    QTemporaryFile file;
    QVERIFY(file.open());
    QVERIFY(file.write(QByteArray("\x89PNG\r\n\x1a\n", 8)) == 8);
    QVERIFY(file.flush());

    QJsonObject header = request(QStringLiteral("probe"), 3);
    header.insert(QStringLiteral("capability"), QStringLiteral("summarization"));
    header.insert(QStringLiteral("modelPath"), file.fileName());
    QVERIFY(runtime.send(header));
    const auto frame = runtime.waitFor([](const QJsonObject &reply) {
        return reply.value(QStringLiteral("re")).toInt() == 3;
    });
    QVERIFY2(frame.has_value(), "no probe reply");
    QCOMPARE(frame->header.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(frame->header.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));

    QVERIFY(runtime.send(request(QStringLiteral("shutdown"), 4)));
    QVERIFY(runtime.finish());
    QCOMPARE(runtime.process().exitCode(), 0);
}

void AiRuntimeLlamaProtocolTest::runWithoutLoadStaysAlive()
{
    RuntimeHarness runtime;
    QVERIFY(runtime.start());
    QJsonObject run = request(QStringLiteral("run"), 5);
    run.insert(QStringLiteral("job"), 7);
    run.insert(QStringLiteral("capability"), QStringLiteral("summarization"));
    run.insert(QStringLiteral("payloadInfo"),
               QJsonObject{{QStringLiteral("kind"), QStringLiteral("text")}});
    QVERIFY(runtime.send(run, QByteArrayLiteral("hello")));
    const auto frame = runtime.waitFor([](const QJsonObject &reply) {
        return reply.value(QStringLiteral("job")).toInteger() == 7;
    });
    QVERIFY2(frame.has_value(), "no run reply");
    QCOMPARE(frame->header.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(frame->header.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_missing"));

    QVERIFY(runtime.send(request(QStringLiteral("hello"), 6)));
    const auto hello = runtime.waitFor([](const QJsonObject &reply) {
        return reply.value(QStringLiteral("re")).toInt() == 6;
    });
    QVERIFY(hello.has_value());
    QCOMPARE(hello->header.value(QStringLiteral("engine")).toString(),
             QStringLiteral("llama"));

    QVERIFY(runtime.send(request(QStringLiteral("shutdown"), 8)));
    QVERIFY(runtime.finish());
    QCOMPARE(runtime.process().exitCode(), 0);
}

void AiRuntimeLlamaProtocolTest::shutdownExitsCleanly()
{
    RuntimeHarness runtime;
    QVERIFY(runtime.start());
    QVERIFY(runtime.send(request(QStringLiteral("shutdown"), 9)));
    const auto frame = runtime.waitFor([](const QJsonObject &reply) {
        return reply.value(QStringLiteral("re")).toInt() == 9;
    });
    QVERIFY(frame.has_value());
    QCOMPARE(frame->header.value(QStringLiteral("ok")).toBool(), true);
    QVERIFY(runtime.finish());
    QCOMPARE(runtime.process().exitCode(), 0);
    QVERIFY(!runtime.reader().failed());
}

void AiRuntimeLlamaProtocolTest::stdoutCarriesOnlyFramesAndNoPromptInStderr()
{
    const QByteArray canary = QByteArrayLiteral("PROMPT-CANARY-REP-4A");
    RuntimeHarness runtime;
    QVERIFY(runtime.start());
    QVERIFY(runtime.send(request(QStringLiteral("hello"), 10)));
    QVERIFY(runtime.waitFor([](const QJsonObject &reply) {
        return reply.value(QStringLiteral("re")).toInt() == 10;
    }).has_value());

    QJsonObject run = request(QStringLiteral("run"), 11);
    run.insert(QStringLiteral("job"), 12);
    run.insert(QStringLiteral("capability"), QStringLiteral("summarization"));
    run.insert(QStringLiteral("payloadInfo"),
               QJsonObject{{QStringLiteral("kind"), QStringLiteral("text")}});
    QVERIFY(runtime.send(run, canary));
    QVERIFY(runtime.waitFor([](const QJsonObject &reply) {
        return reply.value(QStringLiteral("job")).toInteger() == 12;
    }).has_value());

    QVERIFY(runtime.send(request(QStringLiteral("shutdown"), 13)));
    QVERIFY(runtime.finish());
    QCOMPARE(runtime.process().exitCode(), 0);
    QVERIFY(!runtime.reader().failed());
    QCOMPARE(int(runtime.reader().bufferedBytes()), 0);
    const QByteArray errors = runtime.stderrBytes();
    QVERIFY2(!errors.contains(canary), "prompt text leaked to stderr");
}

void AiRuntimeLlamaProtocolTest::backendHelloReportsSummarizationOnly()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    const QJsonObject hello = backend.hello();
    QCOMPARE(hello.value(QStringLiteral("protocol")).toInt(), 1);
    QCOMPARE(hello.value(QStringLiteral("engine")).toString(),
             QStringLiteral("llama"));
    QCOMPARE(hello.value(QStringLiteral("engineVersion")).toString(),
             QStringLiteral("fake-1"));
    QVERIFY(hello.value(QStringLiteral("capabilities")).toArray()
            == QJsonArray{QStringLiteral("summarization")});
    QVERIFY(hello.value(QStringLiteral("modelFormats")).toArray()
            == QJsonArray{QStringLiteral("gguf")});
}

void AiRuntimeLlamaProtocolTest::backendProbeReportsGguf()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    const QJsonObject reply =
        backend.probe(QStringLiteral("model.gguf"), Capability::Summarization);
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), true);
    QCOMPARE(reply.value(QStringLiteral("format")).toString(),
             QStringLiteral("gguf"));
    QVERIFY(reply.value(QStringLiteral("languages")).toArray().isEmpty());
}

void AiRuntimeLlamaProtocolTest::backendProbeRejectsInvalidModel()
{
    auto driver = std::make_unique<FakeDriver>();
    driver->m_probeOk = false;
    LlamaBackend backend(std::move(driver));
    const QJsonObject reply =
        backend.probe(QStringLiteral("bad.gguf"), Capability::Summarization);
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(reply.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void AiRuntimeLlamaProtocolTest::backendRunBeforeLoadIsModelMissing()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    std::atomic_bool cancelled{false};
    const JobResult result = runFake(backend, {}, QByteArrayLiteral("text"),
                                     cancelled);
    QCOMPARE(result.error, ErrorCode::ModelMissing);
    QVERIFY(result.text.isEmpty());
}

void AiRuntimeLlamaProtocolTest::backendUnloadForgetsModel()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    QVERIFY(loadFake(backend));
    backend.unload();
    std::atomic_bool cancelled{false};
    QCOMPARE(runFake(backend, {}, QByteArrayLiteral("text"), cancelled).error,
             ErrorCode::ModelMissing);
}

void AiRuntimeLlamaProtocolTest::backendWrongPayloadKindIsRejected()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    QVERIFY(loadFake(backend));
    std::atomic_bool cancelled{false};
    RunContext context{cancelled, [](double) {}, [](const QString &) {}};
    const JobResult result = backend.run(
        Capability::Summarization, {},
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("pcm16")}},
        QByteArrayLiteral("text"), context);
    QCOMPARE(result.error, ErrorCode::UnsupportedFormat);
}

void AiRuntimeLlamaProtocolTest::cancellationStopsBetweenTokens()
{
    auto driver = std::make_unique<FakeDriver>();
    driver->m_cancelAfter = 3;
    LlamaBackend backend(std::move(driver));
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{false};
    QList<double> progress;
    bool partial = false;
    const JobResult result = runFake(
        backend, QJsonObject{{QStringLiteral("maxTokens"), 32}},
        QByteArrayLiteral("text"), cancelled, &progress, &partial);
    QCOMPARE(result.error, ErrorCode::Cancelled);
    QVERIFY(result.text.isEmpty());
    QVERIFY(!partial);
    QVERIFY(progress.size() < 32);
}

void AiRuntimeLlamaProtocolTest::cancellationDuringPromptIsCancelled()
{
    auto driver = std::make_unique<FakeDriver>();
    LlamaBackend backend(std::move(driver));
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{true};
    const JobResult result = runFake(backend, {}, QByteArrayLiteral("text"),
                                     cancelled);
    QCOMPARE(result.error, ErrorCode::Cancelled);
}

void AiRuntimeLlamaProtocolTest::endOfGenerationStopsBeforeMaxTokens()
{
    auto driver = std::make_unique<FakeDriver>();
    driver->m_eogAfter = 4;
    LlamaBackend backend(std::move(driver));
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{false};
    QList<double> progress;
    const JobResult result = runFake(
        backend, QJsonObject{{QStringLiteral("maxTokens"), 32}},
        QByteArrayLiteral("text"), cancelled, &progress);
    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("xxxx"));
    QVERIFY(!progress.isEmpty());
    QVERIFY(progress.last() <= 4.0 / 32.0);
}

void AiRuntimeLlamaProtocolTest::maxTokensBoundsGeneration()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{false};
    QList<double> progress;
    const JobResult result = runFake(
        backend, QJsonObject{{QStringLiteral("maxTokens"), 32}},
        QByteArrayLiteral("text"), cancelled, &progress);
    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(int(result.text.size()), 32);
    QVERIFY(!progress.isEmpty());
    QCOMPARE(progress.last(), 1.0);
}

void AiRuntimeLlamaProtocolTest::contextLimitRejectsOversizedPrompt()
{
    auto driver = std::make_unique<FakeDriver>();
    driver->m_promptTokens = 16384;
    LlamaBackend backend(std::move(driver));
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{false};
    QCOMPARE(runFake(backend, QJsonObject{{QStringLiteral("maxTokens"), 32}},
                     QByteArrayLiteral("text"), cancelled).error,
             ErrorCode::InputTooLarge);

    LlamaBackend second(std::make_unique<FakeDriver>());
    QVERIFY(loadFake(second));
    QCOMPARE(runFake(second, {}, QByteArray(256 * 1024 + 1, 'a'), cancelled).error,
             ErrorCode::InputTooLarge);
}

void AiRuntimeLlamaProtocolTest::thinkingBlockStrippedFromRun()
{
    auto driver = std::make_unique<FakeDriver>();
    driver->m_eogAfter = 1;
    driver->m_text = QStringLiteral("<think >secret</think >answer");
    LlamaBackend backend(std::move(driver));
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{false};
    const JobResult result = runFake(backend, {}, QByteArrayLiteral("text"),
                                     cancelled);
    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("answer"));
}

void AiRuntimeLlamaProtocolTest::partialIsNeverCalled()
{
    LlamaBackend backend(std::make_unique<FakeDriver>());
    QVERIFY(loadFake(backend));

    std::atomic_bool cancelled{false};
    bool partial = false;
    const JobResult result = runFake(backend, {}, QByteArrayLiteral("text"),
                                     cancelled, nullptr, &partial);
    QCOMPARE(result.error, ErrorCode::None);
    QVERIFY(!partial);
}

QTEST_GUILESS_MAIN(AiRuntimeLlamaProtocolTest)

#include "AiRuntimeLlamaProtocolTest.moc"
