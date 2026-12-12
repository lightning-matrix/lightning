#include "ai/AiEngineRegistry.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

using lightning::ai::AiEngineRegistry;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeClient;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::EngineInfo;

class AiRegistryFakeRuntime : public AiRuntime
{
    Q_OBJECT

public:
    using AiRuntime::AiRuntime;

    quint64 hello() override
    {
        ++helloCalls;
        const quint64 request = ++m_nextHelloRequest;
        m_lastHelloRequest = request;
        outstanding = true;
        if (!replayCached || cachedReply.isEmpty())
            cachedReply = replyFor(version, capabilities);
        replayCached = true;
        m_issued.append(request);
        if (autoHello) {
            outstanding = false;
            m_issued.removeAll(request);
            emit helloFinished(request, true, cachedReply);
        }
        return request;
    }

    void restart() override
    {
        ++restarts;
        replayCached = false;
        cachedReply = {};
        if (emitRestartFailure && !restartFailureEmitted && outstanding) {
            restartFailureEmitted = true;
            outstanding = false;
            emit helloFinished(m_lastHelloRequest, false, {});
        }
    }

    QJsonObject replyFor(const QString &engineVersion,
                         const QStringList &capabilityIds) const
    {
        QJsonObject info;
        info.insert(QStringLiteral("protocol"), 1);
        info.insert(QStringLiteral("engine"), engineId);
        info.insert(QStringLiteral("engineVersion"), engineVersion);
        QJsonArray caps;
        for (const QString &id : capabilityIds)
            caps.append(id);
        info.insert(QStringLiteral("capabilities"), caps);
        info.insert(QStringLiteral("modelFormats"), QJsonArray{QStringLiteral("mock")});
        return info;
    }

    void completeHello(const QString &engineVersion = QString(),
                       const QStringList &capabilityIds = QStringList{})
    {
        const QString replyVersion = engineVersion.isEmpty() ? version : engineVersion;
        const QStringList replyCapabilities =
            capabilityIds.isEmpty() ? capabilities : capabilityIds;
        cachedReply = replyFor(replyVersion, replyCapabilities);
        replayCached = true;
        outstanding = false;
        emit helloFinished(nextIssued(), true, cachedReply);
    }

    void completeCachedHello()
    {
        if (cachedReply.isEmpty())
            cachedReply = replyFor(version, capabilities);
        emit helloFinished(nextIssued(), true, cachedReply);
    }

    void completeRequest(quint64 request, const QString &engineVersion,
                         const QStringList &capabilityIds = QStringList{})
    {
        const QStringList replyCapabilities =
            capabilityIds.isEmpty() ? capabilities : capabilityIds;
        outstanding = false;
        emit helloFinished(request, true, replyFor(engineVersion, replyCapabilities));
    }

    void failHello() { emit helloFinished(nextIssued(), false, {}); }

    quint64 nextIssued()
    {
        if (m_issued.isEmpty())
            return m_lastHelloRequest;
        return m_issued.takeFirst();
    }

    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &, Capability, int) override { return 0; }
    void run(quint64, const lightning::ai::JobRequest &) override {}
    void cancel(quint64) override {}
    void shutdown() override {}

    QString version = QStringLiteral("1.0.0");
    QString engineId = QStringLiteral("foo");
    bool reportRequestedId = true;
    QStringList capabilities = {QStringLiteral("transcription")};
    QJsonObject cachedReply;
    int helloCalls = 0;
    int restarts = 0;
    bool autoHello = true;
    bool replayCached = false;
    bool outstanding = false;
    bool emitRestartFailure = false;
    bool restartFailureEmitted = false;
    QList<quint64> m_issued;
    quint64 m_lastHelloRequest = 0;
    quint64 m_nextHelloRequest = 0;
};

class AiRegistryFakeFactory : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &engineId, const QString &) override
    {
        AiRegistryFakeRuntime *result = &runtime;
        if (byEngine.contains(engineId))
            result = byEngine.value(engineId);
        else if (!sequence.isEmpty())
            result = sequence.value(qMin(calls, sequence.size() - 1));
        if (result->reportRequestedId)
            result->engineId = engineId;
        ++calls;
        return result;
    }

    AiRegistryFakeRuntime runtime;
    QHash<QString, AiRegistryFakeRuntime *> byEngine;
    QList<AiRegistryFakeRuntime *> sequence;
    int calls = 0;
};

namespace {

const QString kMockRuntime = QString::fromUtf8(AI_MOCK_RUNTIME);

struct FixedRuntimeFactory : AiRuntimeFactory {
    AiRuntime *runtime = nullptr;
    AiRuntime *runtimeFor(const QString &, const QString &) override { return runtime; }
};

bool writeFile(const QString &path, const QByteArray &contents = QByteArrayLiteral("x"))
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    return file.write(contents) == contents.size();
}

} // namespace

class AiEngineRegistryTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void listingMatchesTheNamePatternAndMockNeedsOptIn();
    void searchOrderUsesTheFirstHit();
    void refreshNeverSpawns();
    void ensureHelloIsLazyAndCached();
    void staleHelloFromAReplacedRuntimeIsIgnored();
    void sameRuntimeIsRestartedWhenTheFingerprintChanges();
    void midFlightFingerprintChangeReissuesTheProbe();
    void supersededHelloFailureIsNotCached();
    void deferredHelloRepliesArrivePerEngine();
    void destroyedRuntimeSettlesPendingHelloAndALaterProbeSucceeds();
    void unresponsiveRuntimeTimesOutAndALaterProbeSucceeds();
    void helloWithAForeignEngineIdIsRefused();
    void helloWithAForeignCapabilityIsRefused();
    void transientHelloFailureIsRetriedOnTheSameExecutable();
    void helloFromASupersededRequestIsIgnored();
    void replacedExecutableDropsItsPublishedAnswer();
    void timedOutHelloIgnoresTheStaleChildReply();
    void replacedExecutableDropsCapabilitiesUntilAValidHello();
    void replacementRequiresAFreshProcessAnswer();
    void helloTimeoutSettlesUnverified();
    void destroyedRuntimeSettlesPendingHello();
};

void AiEngineRegistryTest::cleanup()
{
    qunsetenv("LIGHTNING_AI_ALLOW_MOCK");
}

void AiEngineRegistryTest::listingMatchesTheNamePatternAndMockNeedsOptIn()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-mock"))));
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-Bad"))));
    QVERIFY(writeFile(directory.filePath(QStringLiteral("not-ai"))));

    AiRegistryFakeFactory factory;
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});

    qunsetenv("LIGHTNING_AI_ALLOW_MOCK");
    registry.refresh();

    QVERIFY(registry.engine(QStringLiteral("foo")).has_value());
    QVERIFY(!registry.engine(QStringLiteral("mock")).has_value());
    QVERIFY(!registry.engine(QStringLiteral("Bad")).has_value());
    QVERIFY(!registry.engine(QStringLiteral("not-ai")).has_value());
    QCOMPARE(factory.calls, 0);
    QCOMPARE(registry.spawnCountForTest(), 0);

    qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
    registry.refresh();
    QVERIFY(registry.engine(QStringLiteral("mock")).has_value());
}

void AiEngineRegistryTest::searchOrderUsesTheFirstHit()
{
    QTemporaryDir first;
    QTemporaryDir second;
    QVERIFY(first.isValid());
    QVERIFY(second.isValid());
    QVERIFY(writeFile(first.filePath(QStringLiteral("lightning-ai-foo"))));
    QVERIFY(writeFile(second.filePath(QStringLiteral("lightning-ai-foo"))));

    AiRegistryFakeFactory factory;
    AiEngineRegistry registry(&factory);

    registry.setSearchDirectoriesForTest({first.path(), second.path()});
    registry.refresh();
    QCOMPARE(registry.engine(QStringLiteral("foo"))->path,
             QFileInfo(first.filePath(QStringLiteral("lightning-ai-foo")))
                 .absoluteFilePath());

    registry.setSearchDirectoriesForTest({second.path(), first.path()});
    registry.refresh();
    QCOMPARE(registry.engine(QStringLiteral("foo"))->path,
             QFileInfo(second.filePath(QStringLiteral("lightning-ai-foo")))
                 .absoluteFilePath());
}

void AiEngineRegistryTest::refreshNeverSpawns()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    AiRegistryFakeFactory factory;
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});

    registry.refresh();
    registry.refresh();

    QCOMPARE(registry.spawnCountForTest(), 0);
    QCOMPARE(factory.calls, 0);
    QCOMPARE(factory.runtime.helloCalls, 0);
}

void AiEngineRegistryTest::ensureHelloIsLazyAndCached()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeFactory factory;
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    int callbacks = 0;
    QList<Capability> capabilities;
    const auto callback = [&](const EngineInfo &info) {
        ++callbacks;
        capabilities = info.capabilities;
    };

    registry.ensureHello(QStringLiteral("foo"), callback);
    QCOMPARE(callbacks, 1);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QCOMPARE(factory.calls, 1);
    QVERIFY(capabilities.contains(Capability::Transcription));
    QCOMPARE(registry.engines(Capability::Transcription).size(), 1);

    registry.ensureHello(QStringLiteral("foo"), callback);
    QCOMPARE(callbacks, 2);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QCOMPARE(factory.calls, 1);

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    registry.ensureHello(QStringLiteral("foo"), callback);
    QCOMPARE(callbacks, 3);
    QCOMPARE(registry.spawnCountForTest(), 2);
    QCOMPARE(factory.calls, 2);

    registry.refresh();
    QCOMPARE(registry.spawnCountForTest(), 2);
    QVERIFY(registry.engine(QStringLiteral("foo"))->capabilities.contains(
        Capability::Transcription));
}

void AiEngineRegistryTest::staleHelloFromAReplacedRuntimeIsIgnored()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeRuntime firstRuntime;
    firstRuntime.autoHello = false;
    AiRegistryFakeRuntime replacementRuntime;
    replacementRuntime.autoHello = false;

    AiRegistryFakeFactory factory;
    factory.sequence = {&firstRuntime, &replacementRuntime};

    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    QString firstVersion;
    QString replacementVersion;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { firstVersion = info.version; });
    QCOMPARE(factory.calls, 1);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QVERIFY(firstVersion.isEmpty());

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    registry.refresh();
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) {
                             replacementVersion = info.version;
                         });
    QCOMPARE(factory.calls, 1);
    QCOMPARE(registry.spawnCountForTest(), 1);

    firstRuntime.completeCachedHello();
    QCOMPARE(factory.calls, 2);
    QCOMPARE(registry.spawnCountForTest(), 2);

    replacementRuntime.completeHello(QStringLiteral("2.0"));
    QCOMPARE(firstVersion, QStringLiteral("2.0"));
    QCOMPARE(replacementVersion, QStringLiteral("2.0"));
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("2.0"));

    firstRuntime.completeHello(QStringLiteral("1.0"));
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("2.0"));
}

void AiEngineRegistryTest::sameRuntimeIsRestartedWhenTheFingerprintChanges()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeRuntime runtime;
    runtime.version = QStringLiteral("1.0.0");
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    QString firstVersion;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { firstVersion = info.version; });
    QCOMPARE(firstVersion, QStringLiteral("1.0.0"));
    QCOMPARE(factory.calls, 1);
    const int restartsAfterFirst = runtime.restarts;

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    registry.refresh();
    runtime.version = QStringLiteral("2.0.0");

    QString secondVersion;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { secondVersion = info.version; });

    QCOMPARE(secondVersion, QStringLiteral("2.0.0"));
    QVERIFY(runtime.restarts > restartsAfterFirst);
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version,
             QStringLiteral("2.0.0"));
}

void AiEngineRegistryTest::midFlightFingerprintChangeReissuesTheProbe()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeRuntime runtime;
    runtime.version = QStringLiteral("1.0.0");
    runtime.autoHello = false;
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    QString answeredVersion;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) {
                             answeredVersion = info.version;
                         });
    QVERIFY(answeredVersion.isEmpty());

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    registry.refresh();
    runtime.version = QStringLiteral("2.0.0");
    runtime.autoHello = true;

    runtime.completeCachedHello();

    QCOMPARE(answeredVersion, QStringLiteral("2.0.0"));
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version,
             QStringLiteral("2.0.0"));
}

void AiEngineRegistryTest::supersededHelloFailureIsNotCached()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeRuntime runtime;
    runtime.autoHello = false;
    runtime.emitRestartFailure = true;
    runtime.version = QStringLiteral("1.0.0");
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    QString firstVersion;
    QString secondVersion;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { firstVersion = info.version; });
    QVERIFY(firstVersion.isEmpty());

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    registry.refresh();
    runtime.version = QStringLiteral("2.0.0");
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { secondVersion = info.version; });
    QVERIFY(secondVersion.isEmpty());

    runtime.completeCachedHello();
    runtime.completeHello(QStringLiteral("2.0.0"));

    QCOMPARE(firstVersion, QStringLiteral("2.0.0"));
    QCOMPARE(secondVersion, QStringLiteral("2.0.0"));
    const auto engine = registry.engine(QStringLiteral("foo"));
    QVERIFY(engine.has_value());
    QCOMPARE(engine->version, QStringLiteral("2.0.0"));
    QVERIFY(engine->capabilities.contains(Capability::Transcription));
    QCOMPARE(registry.engines(Capability::Transcription).size(), 1);
}

void AiEngineRegistryTest::deferredHelloRepliesArrivePerEngine()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-bar"))));

    AiRegistryFakeRuntime foo;
    foo.autoHello = false;
    foo.version = QStringLiteral("1.0");
    AiRegistryFakeRuntime bar;
    bar.autoHello = false;
    bar.version = QStringLiteral("2.0");

    AiRegistryFakeFactory factory;
    factory.byEngine.insert(QStringLiteral("foo"), &foo);
    factory.byEngine.insert(QStringLiteral("bar"), &bar);

    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    QString fooVersion;
    QString barVersion;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { fooVersion = info.version; });
    registry.ensureHello(QStringLiteral("bar"),
                         [&](const EngineInfo &info) { barVersion = info.version; });
    QCOMPARE(factory.calls, 2);
    QCOMPARE(registry.spawnCountForTest(), 2);

    bar.completeHello();
    QCOMPARE(barVersion, QStringLiteral("2.0"));
    QVERIFY(fooVersion.isEmpty());

    foo.completeHello();
    QCOMPARE(fooVersion, QStringLiteral("1.0"));
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("1.0"));
    QCOMPARE(registry.engine(QStringLiteral("bar"))->version, QStringLiteral("2.0"));
}

void AiEngineRegistryTest::destroyedRuntimeSettlesPendingHelloAndALaterProbeSucceeds()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    auto *first = new AiRegistryFakeRuntime;
    first->autoHello = false;
    AiRegistryFakeRuntime replacement;
    replacement.autoHello = true;
    replacement.version = QStringLiteral("2.0");

    AiRegistryFakeFactory factory;
    factory.sequence = {first, &replacement};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    int callbacks = 0;
    QString version;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        version = info.version;
    });
    QCOMPARE(callbacks, 0);

    delete first;
    QCOMPARE(callbacks, 1);
    QVERIFY(version.isEmpty());

    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        version = info.version;
    });
    QCOMPARE(callbacks, 2);
    QCOMPARE(version, QStringLiteral("2.0"));
    QCOMPARE(registry.spawnCountForTest(), 2);
}

void AiEngineRegistryTest::unresponsiveRuntimeTimesOutAndALaterProbeSucceeds()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    AiRegistryFakeRuntime runtime;
    runtime.autoHello = false;
    runtime.version = QStringLiteral("1.0");
    AiRegistryFakeFactory factory;
    factory.byEngine.insert(QStringLiteral("foo"), &runtime);

    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.setHelloTimeoutForTest(40);
    registry.refresh();

    int callbacks = 0;
    QString version;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        version = info.version;
    });

    QTRY_VERIFY_WITH_TIMEOUT(callbacks == 1, 2000);
    QCOMPARE(runtime.helloCalls, 2);
    QVERIFY(version.isEmpty());

    runtime.autoHello = true;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        version = info.version;
    });
    QCOMPARE(callbacks, 2);
    QCOMPARE(version, QStringLiteral("1.0"));
    QCOMPARE(registry.spawnCountForTest(), 3);
}

void AiEngineRegistryTest::helloWithAForeignEngineIdIsRefused()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    AiRegistryFakeFactory factory;
    factory.runtime.reportRequestedId = false;
    factory.runtime.engineId = QStringLiteral("bar");
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    EngineInfo answer;
    int callbacks = 0;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QVERIFY(!answer.installed);
    QVERIFY(answer.version.isEmpty());
    QVERIFY(answer.capabilities.isEmpty());
    QVERIFY(registry.engines(Capability::Transcription).isEmpty());
    QVERIFY(!registry.engine(QStringLiteral("foo"))->installed);

    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });
    QCOMPARE(callbacks, 2);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QVERIFY(!answer.installed);
}

void AiEngineRegistryTest::helloWithAForeignCapabilityIsRefused()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-whisper"))));

    AiRegistryFakeFactory factory;
    factory.runtime.capabilities = {QStringLiteral("ocr")};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    EngineInfo answer;
    int callbacks = 0;
    registry.ensureHello(QStringLiteral("whisper"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QVERIFY(!answer.installed);
    QVERIFY(answer.capabilities.isEmpty());
    QVERIFY(registry.engines(Capability::Ocr).isEmpty());
    QVERIFY(registry.engines(Capability::Transcription).isEmpty());
    QVERIFY(!registry.engine(QStringLiteral("whisper"))->installed);

    registry.ensureHello(QStringLiteral("whisper"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });
    QCOMPARE(callbacks, 2);
    QCOMPARE(registry.spawnCountForTest(), 1);
    QVERIFY(!answer.installed);
    QVERIFY(answer.capabilities.isEmpty());
}

void AiEngineRegistryTest::transientHelloFailureIsRetriedOnTheSameExecutable()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    AiRegistryFakeRuntime runtime;
    runtime.autoHello = false;
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    EngineInfo answer;
    int callbacks = 0;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });
    QCOMPARE(callbacks, 0);
    QCOMPARE(registry.spawnCountForTest(), 1);

    runtime.failHello();
    QCOMPARE(callbacks, 0);
    QCOMPARE(registry.spawnCountForTest(), 2);

    runtime.completeHello(QStringLiteral("2.0.0"));
    QCOMPARE(callbacks, 1);
    QVERIFY(answer.installed);
    QVERIFY(answer.capabilities.contains(Capability::Transcription));
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("2.0.0"));
}

void AiEngineRegistryTest::helloFromASupersededRequestIsIgnored()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeRuntime runtime;
    runtime.autoHello = false;
    runtime.version = QStringLiteral("1.0");
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    int firstCallbacks = 0;
    int secondCallbacks = 0;
    QString firstVersion;
    QString secondVersion;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++firstCallbacks;
        firstVersion = info.version;
    });
    QCOMPARE(firstCallbacks, 0);
    QCOMPARE(runtime.helloCalls, 1);

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    registry.refresh();
    runtime.version = QStringLiteral("2.0");
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++secondCallbacks;
        secondVersion = info.version;
    });
    QCOMPARE(secondCallbacks, 0);
    QCOMPARE(runtime.helloCalls, 1);
    QCOMPARE(registry.spawnCountForTest(), 1);

    runtime.completeRequest(1, QStringLiteral("1.0"));
    QCOMPARE(firstCallbacks, 0);
    QCOMPARE(secondCallbacks, 0);
    QCOMPARE(runtime.helloCalls, 2);
    QCOMPARE(registry.spawnCountForTest(), 2);
    QVERIFY(registry.engine(QStringLiteral("foo"))->version.isEmpty());

    runtime.completeRequest(1, QStringLiteral("1.0"));
    QCOMPARE(firstCallbacks, 0);
    QCOMPARE(secondCallbacks, 0);
    QVERIFY(registry.engine(QStringLiteral("foo"))->version.isEmpty());

    runtime.completeRequest(2, QStringLiteral("2.0"));
    QCOMPARE(firstCallbacks, 1);
    QCOMPARE(secondCallbacks, 1);
    QCOMPARE(firstVersion, QStringLiteral("2.0"));
    QCOMPARE(secondVersion, QStringLiteral("2.0"));
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("2.0"));

    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        Q_UNUSED(info);
        ++secondCallbacks;
    });
    QCOMPARE(secondCallbacks, 2);
    QCOMPARE(runtime.helloCalls, 2);
    QCOMPARE(registry.spawnCountForTest(), 2);
}

void AiEngineRegistryTest::replacedExecutableDropsItsPublishedAnswer()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path, QByteArrayLiteral("first")));

    AiRegistryFakeRuntime runtime;
    runtime.autoHello = false;
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    EngineInfo first;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { first = info; });
    runtime.completeHello(QStringLiteral("1.0"));
    QCOMPARE(first.version, QStringLiteral("1.0"));
    QCOMPARE(registry.engines(Capability::Transcription).size(), 1);

    QVERIFY(writeFile(path, QByteArrayLiteral("second-executable")));
    runtime.version = QStringLiteral("2.0");

    int callbacks = 0;
    EngineInfo answer;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });

    QVERIFY(registry.engines(Capability::Transcription).isEmpty());
    QVERIFY(registry.engine(QStringLiteral("foo"))->version.isEmpty());
    QVERIFY(registry.engine(QStringLiteral("foo"))->capabilities.isEmpty());
    QCOMPARE(callbacks, 0);
    QCOMPARE(runtime.helloCalls, 2);

    runtime.failHello();
    QCOMPARE(callbacks, 0);
    QCOMPARE(runtime.helloCalls, 3);

    runtime.failHello();
    QCOMPARE(callbacks, 1);
    QVERIFY(answer.version.isEmpty());
    QVERIFY(answer.capabilities.isEmpty());
    QVERIFY(registry.engines(Capability::Transcription).isEmpty());
    QVERIFY(registry.engine(QStringLiteral("foo"))->version.isEmpty());
    QVERIFY(registry.engine(QStringLiteral("foo"))->capabilities.isEmpty());
}

void AiEngineRegistryTest::timedOutHelloIgnoresTheStaleChildReply()
{
    QVERIFY(!kMockRuntime.isEmpty());
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString enginePath = directory.filePath(QStringLiteral("lightning-ai-mock"));
    QVERIFY(QFile::copy(kMockRuntime, enginePath));
    QVERIFY(QFile::setPermissions(enginePath,
                                  QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                      | QFileDevice::ExeOwner | QFileDevice::ReadGroup
                                      | QFileDevice::ExeGroup | QFileDevice::ReadOther
                                      | QFileDevice::ExeOther));

    const QString gate = directory.filePath(QStringLiteral("hello.gate"));
    QVERIFY(writeFile(gate));
    qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");

    AiRuntimeClient client(enginePath);
    client.setExtraEnvironment({{QStringLiteral("MOCK_HELLO_GATE"), gate}});
    FixedRuntimeFactory factory;
    factory.runtime = &client;

    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.setHelloTimeoutForTest(2500);
    registry.refresh();
    QVERIFY(registry.engine(QStringLiteral("mock")).has_value());

    int callbacks = 0;
    QString version;
    QList<Capability> capabilities;
    registry.ensureHello(QStringLiteral("mock"), [&](const EngineInfo &info) {
        ++callbacks;
        version = info.version;
        capabilities = info.capabilities;
    });
    QCOMPARE(callbacks, 0);

    QTRY_VERIFY_WITH_TIMEOUT(callbacks == 1, 12000);
    QCOMPARE(version, QStringLiteral("1.0.0"));
    QVERIFY(capabilities.contains(Capability::Transcription));
    QCOMPARE(registry.spawnCountForTest(), 2);

    registry.ensureHello(QStringLiteral("mock"), [&](const EngineInfo &info) {
        ++callbacks;
        version = info.version;
    });
    QCOMPARE(callbacks, 2);
    QCOMPARE(version, QStringLiteral("1.0.0"));
    QCOMPARE(registry.spawnCountForTest(), 2);
}

void AiEngineRegistryTest::replacedExecutableDropsCapabilitiesUntilAValidHello()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path));

    AiRegistryFakeRuntime runtime;
    runtime.autoHello = false;
    AiRegistryFakeFactory factory;
    factory.sequence = {&runtime};

    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    int callbacks = 0;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        Q_UNUSED(info);
        ++callbacks;
    });
    runtime.completeHello(QStringLiteral("1.0"), {QStringLiteral("transcription")});
    QCOMPARE(callbacks, 1);
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("1.0"));
    QCOMPARE(registry.engines(Capability::Transcription).size(), 1);
    QCOMPARE(runtime.helloCalls, 1);

    QVERIFY(writeFile(path, QByteArrayLiteral("changed-size")));
    int replacementCallbacks = 0;
    QString replacementVersion = QStringLiteral("sentinel");
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++replacementCallbacks;
        replacementVersion = info.version;
    });
    QVERIFY(registry.engines(Capability::Transcription).isEmpty());
    QVERIFY(registry.engine(QStringLiteral("foo"))->version.isEmpty());
    QCOMPARE(runtime.helloCalls, 2);

    runtime.failHello();
    QCOMPARE(runtime.helloCalls, 3);
    QCOMPARE(replacementCallbacks, 0);
    runtime.failHello();
    QCOMPARE(replacementCallbacks, 1);
    QVERIFY(replacementVersion.isEmpty());
    QVERIFY(registry.engines(Capability::Transcription).isEmpty());

    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++replacementCallbacks;
        replacementVersion = info.version;
    });
    QCOMPARE(runtime.helloCalls, 4);
    runtime.completeHello(QStringLiteral("2.0"), {QStringLiteral("transcription")});
    QCOMPARE(replacementCallbacks, 2);
    QCOMPARE(replacementVersion, QStringLiteral("2.0"));
    QCOMPARE(registry.engines(Capability::Transcription).size(), 1);
    QCOMPARE(registry.engine(QStringLiteral("foo"))->version, QStringLiteral("2.0"));
}

void AiEngineRegistryTest::replacementRequiresAFreshProcessAnswer()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("lightning-ai-foo"));
    QVERIFY(writeFile(path, QByteArrayLiteral("first-executable")));

    AiRegistryFakeFactory factory;
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.refresh();

    EngineInfo first;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { first = info; });
    QCOMPARE(first.version, QStringLiteral("1.0.0"));
    QCOMPARE(factory.runtime.helloCalls, 1);

    const int restartsBeforeReplacement = factory.runtime.restarts;
    factory.runtime.version = QStringLiteral("2.0.0");
    QVERIFY(writeFile(path, QByteArrayLiteral("a-brand-new-executable")));
    EngineInfo second;
    registry.ensureHello(QStringLiteral("foo"),
                         [&](const EngineInfo &info) { second = info; });
    QCOMPARE(second.version, QStringLiteral("2.0.0"));
    QCOMPARE(factory.runtime.helloCalls, 2);
    QCOMPARE(factory.runtime.restarts, restartsBeforeReplacement + 1);
}

void AiEngineRegistryTest::helloTimeoutSettlesUnverified()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    AiRegistryFakeFactory factory;
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.setHelloTimeoutForTest(10);
    factory.runtime.autoHello = false;
    registry.refresh();

    int callbacks = 0;
    EngineInfo answer;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });
    QTRY_COMPARE(callbacks, 1);
    QVERIFY(!answer.verified);
}

void AiEngineRegistryTest::destroyedRuntimeSettlesPendingHello()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QVERIFY(writeFile(directory.filePath(QStringLiteral("lightning-ai-foo"))));

    auto *owned = new AiRegistryFakeRuntime;
    owned->autoHello = false;
    AiRegistryFakeFactory factory;
    factory.sequence = {owned};
    AiEngineRegistry registry(&factory);
    registry.setSearchDirectoriesForTest({directory.path()});
    registry.setHelloTimeoutForTest(60'000);
    registry.refresh();

    int callbacks = 0;
    EngineInfo answer;
    registry.ensureHello(QStringLiteral("foo"), [&](const EngineInfo &info) {
        ++callbacks;
        answer = info;
    });
    delete owned;
    factory.sequence.clear();
    QTRY_COMPARE(callbacks, 1);
    QVERIFY(!answer.verified);
}

QTEST_GUILESS_MAIN(AiEngineRegistryTest)
#include "AiEngineRegistryTest.moc"
