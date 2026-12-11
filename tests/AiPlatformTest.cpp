#include "ai/AiEngineRegistry.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

using lightning::ai::AiEngineRegistry;

namespace {

bool writeFile(const QString &path)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write("x") == 1;
}

} // namespace

class AiPlatformTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void directoriesForInstalledLayouts();
    void runtimeDirComesFirst();
    void refreshFindsTheInstalledLibexecLayout();
    void refreshFindsTheDevAndNextToBinaryLayouts();
    void refreshPrefersLibexecOverNextToBinary();
    void runtimeDirEnvWinsOverTheApplicationLayouts();
};

void AiPlatformTest::cleanup()
{
    qunsetenv("LIGHTNING_AI_RUNTIME_DIR");
}

void AiPlatformTest::directoriesForInstalledLayouts()
{
    QCOMPARE(AiEngineRegistry::directoriesForApplicationDir(
                 QStringLiteral("/opt/x/bin"), QString()),
             QStringList({QStringLiteral("/opt/x/bin/ai-runtimes"),
                          QStringLiteral("/opt/x/libexec/lightning"),
                          QStringLiteral("/opt/x/bin")}));

    QVERIFY(AiEngineRegistry::directoriesForApplicationDir(
                QStringLiteral("/app/bin"), QString())
                .contains(QStringLiteral("/app/libexec/lightning")));

    QVERIFY(AiEngineRegistry::directoriesForApplicationDir(
                QStringLiteral("/tmp/.mountAb12/usr/bin"), QString())
                .contains(QStringLiteral("/tmp/.mountAb12/usr/libexec/lightning")));

    const QStringList windows = AiEngineRegistry::directoriesForApplicationDir(
        QStringLiteral("C:/Lightning/bin"), QString());
    QCOMPARE(windows.last(), QStringLiteral("C:/Lightning/bin"));

    const QStringList macos = AiEngineRegistry::directoriesForApplicationDir(
        QStringLiteral("/Applications/Lightning.app/Contents/MacOS"), QString());
    QCOMPARE(macos.last(),
             QStringLiteral("/Applications/Lightning.app/Contents/MacOS"));

    QCOMPARE(AiEngineRegistry::directoriesForApplicationDir(QString(), QString()),
             QStringList{});
}

void AiPlatformTest::runtimeDirComesFirst()
{
    const QStringList dirs = AiEngineRegistry::directoriesForApplicationDir(
        QStringLiteral("/opt/x/bin"), QStringLiteral("/custom/runtimes"));
    QCOMPARE(dirs.first(), QStringLiteral("/custom/runtimes"));
    QCOMPARE(dirs.at(1), QStringLiteral("/opt/x/bin/ai-runtimes"));
    QCOMPARE(dirs.at(2), QStringLiteral("/opt/x/libexec/lightning"));
    QCOMPARE(dirs.last(), QStringLiteral("/opt/x/bin"));
}

void AiPlatformTest::refreshFindsTheInstalledLibexecLayout()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString libexec =
        root.filePath(QStringLiteral("libexec/lightning/lightning-ai-whisper"));
    QVERIFY(writeFile(libexec));

    AiEngineRegistry registry(nullptr);
    registry.setApplicationDirForTest(root.filePath(QStringLiteral("bin")));
    qunsetenv("LIGHTNING_AI_RUNTIME_DIR");
    registry.refresh();

    const auto engine = registry.engine(QStringLiteral("whisper"));
    QVERIFY(engine.has_value());
    QCOMPARE(engine->path, QFileInfo(libexec).absoluteFilePath());
    QVERIFY(engine->installed);
    QCOMPARE(registry.spawnCountForTest(), 0);
}

void AiPlatformTest::refreshFindsTheDevAndNextToBinaryLayouts()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    QVERIFY(writeFile(
        root.filePath(QStringLiteral("bin/ai-runtimes/lightning-ai-whisper"))));
    QVERIFY(writeFile(root.filePath(QStringLiteral("bin/lightning-ai-llama"))));

    AiEngineRegistry registry(nullptr);
    registry.setApplicationDirForTest(root.filePath(QStringLiteral("bin")));
    qunsetenv("LIGHTNING_AI_RUNTIME_DIR");
    registry.refresh();

    QVERIFY(registry.engine(QStringLiteral("whisper")).has_value());
    QVERIFY(registry.engine(QStringLiteral("llama")).has_value());
}

void AiPlatformTest::refreshPrefersLibexecOverNextToBinary()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString libexec =
        root.filePath(QStringLiteral("libexec/lightning/lightning-ai-whisper"));
    QVERIFY(writeFile(libexec));
    QVERIFY(writeFile(root.filePath(QStringLiteral("bin/lightning-ai-whisper"))));

    AiEngineRegistry registry(nullptr);
    registry.setApplicationDirForTest(root.filePath(QStringLiteral("bin")));
    qunsetenv("LIGHTNING_AI_RUNTIME_DIR");
    registry.refresh();

    QCOMPARE(registry.engine(QStringLiteral("whisper"))->path,
             QFileInfo(libexec).absoluteFilePath());
}

void AiPlatformTest::runtimeDirEnvWinsOverTheApplicationLayouts()
{
    QTemporaryDir root;
    QTemporaryDir envDir;
    QVERIFY(root.isValid());
    QVERIFY(envDir.isValid());
    const QString fromEnv =
        envDir.filePath(QStringLiteral("lightning-ai-whisper"));
    QVERIFY(writeFile(fromEnv));
    QVERIFY(writeFile(
        root.filePath(QStringLiteral("libexec/lightning/lightning-ai-whisper"))));

    AiEngineRegistry registry(nullptr);
    registry.setApplicationDirForTest(root.filePath(QStringLiteral("bin")));
    qputenv("LIGHTNING_AI_RUNTIME_DIR", envDir.path().toLatin1());
    registry.refresh();

    QCOMPARE(registry.engine(QStringLiteral("whisper"))->path,
             QFileInfo(fromEnv).absoluteFilePath());
}

QTEST_GUILESS_MAIN(AiPlatformTest)
#include "AiPlatformTest.moc"
