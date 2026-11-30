#include "ai/AiEngineRegistry.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

using lightning::ai::AiEngineRegistry;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::EngineInfo;

class AiRegistryFakeRuntime : public AiRuntime
{
    Q_OBJECT

public:
    using AiRuntime::AiRuntime;

    void hello() override
    {
        ++helloCalls;
        QJsonObject info;
        info.insert(QStringLiteral("protocol"), 1);
        info.insert(QStringLiteral("engine"), QStringLiteral("fake"));
        info.insert(QStringLiteral("engineVersion"), QStringLiteral("1.0.0"));
        info.insert(QStringLiteral("capabilities"),
                    QJsonArray{QStringLiteral("transcription")});
        info.insert(QStringLiteral("modelFormats"), QJsonArray{QStringLiteral("mock")});
        emit helloFinished(true, info);
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &, Capability, int) override { return 0; }
    void run(quint64, const lightning::ai::JobRequest &) override {}
    void cancel(quint64) override {}
    void shutdown() override {}

    int helloCalls = 0;
};

class AiRegistryFakeFactory : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        ++calls;
        return &runtime;
    }

    AiRegistryFakeRuntime runtime;
    int calls = 0;
};

namespace {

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

QTEST_GUILESS_MAIN(AiEngineRegistryTest)
#include "AiEngineRegistryTest.moc"
