#include "ai/AiCatalog.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiModelDownloader.h"
#include "ai/AiModelManager.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

using lightning::ai::AiCatalog;
using lightning::ai::AiEngineRegistry;
using lightning::ai::AiModelDownloader;
using lightning::ai::AiModelManager;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::AiSettings;
using lightning::ai::Capability;
using lightning::ai::CatalogEntry;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

class ProbeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    quint64 hello() override
    {
        QJsonObject hello{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("transcription"), QStringLiteral("ocr"),
                          QStringLiteral("translation"), QStringLiteral("dictation"),
                          QStringLiteral("summarization") } },
            { QStringLiteral("modelFormats"), QJsonArray{ QStringLiteral("mock") } },
        };
        const quint64 request = ++m_nextHelloRequest;
        emit helloFinished(request, true, hello);
        return request;
    }
    quint64 probe(const QString &modelPath, Capability) override
    {
        const quint64 id = ++m_next;
        QFile file(modelPath);
        const bool ok = file.open(QIODevice::ReadOnly)
            && file.read(9) == QByteArrayLiteral("MOCKMODEL");
        QJsonObject result;
        result.insert(QStringLiteral("ok"), ok);
        if (ok) {
            result.insert(QStringLiteral("format"), QStringLiteral("mock"));
            result.insert(QStringLiteral("languages"),
                          QJsonArray{ QStringLiteral("en") });
        }
        emit probeFinished(id, ok, result);
        return id;
    }
    quint64 load(const QString &, Capability, int) override { return 0; }
    void run(quint64, const JobRequest &) override {}
    void cancel(quint64) override {}
    void shutdown() override {}

private:
    quint64 m_next = 0;
    quint64 m_nextHelloRequest = 0;
};

class ProbeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        return &runtime;
    }

    ProbeRuntime runtime;
};

QByteArray mockBytes()
{
    return QByteArrayLiteral("MOCKMODEL");
}

QByteArray mockSha()
{
    return QCryptographicHash::hash(mockBytes(), QCryptographicHash::Sha256).toHex();
}

QJsonObject catalogFile(const QString &url)
{
    return QJsonObject{
        { QStringLiteral("name"), QStringLiteral("mock-model.bin") },
        { QStringLiteral("url"), url },
        { QStringLiteral("size"), 9 },
        { QStringLiteral("sha256"), QString::fromLatin1(mockSha()) },
    };
}

QJsonObject validEntry(const QJsonObject &file)
{
    return QJsonObject{
        { QStringLiteral("id"), QStringLiteral("mock-model") },
        { QStringLiteral("capabilities"),
          QJsonArray{ QStringLiteral("transcription") } },
        { QStringLiteral("engine"), QStringLiteral("mock") },
        { QStringLiteral("format"), QStringLiteral("mock") },
        { QStringLiteral("displayName"), QStringLiteral("Mock model") },
        { QStringLiteral("publisher"), QStringLiteral("Lightning tests") },
        { QStringLiteral("license"), QStringLiteral("MIT") },
        { QStringLiteral("files"), QJsonArray{ file } },
        { QStringLiteral("allowedHosts"), QJsonArray{ QStringLiteral("example.org") } },
        { QStringLiteral("languages"), QJsonArray{ QStringLiteral("en") } },
    };
}

} // namespace

class AiModelManagerTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_runtimeDir;
    std::unique_ptr<AiEngineRegistry> m_registry;
    std::unique_ptr<AiSettings> m_settings;
    std::unique_ptr<AiModelManager> m_manager;
    ProbeFactory m_factory;

    void makeManager()
    {
        m_registry = std::make_unique<AiEngineRegistry>(&m_factory);
        m_registry->setSearchDirectoriesForTest({ m_runtimeDir.path() });
        m_registry->refresh();
        m_settings = std::make_unique<AiSettings>();
        m_manager = std::make_unique<AiModelManager>(m_registry.get(),
                                                     m_settings.get(),
                                                     &m_factory);
        m_manager->setFreeSpaceFunctionForTest(
            [](const QString &) { return qint64(16) * 1024 * 1024 * 1024; });
    }

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    QString runtimeFile() const
    {
        return m_runtimeDir.path() + QStringLiteral("/lightning-ai-mock");
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_runtimeDir.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));

        QFile runtime(runtimeFile());
        QVERIFY(runtime.open(QIODevice::WriteOnly));
        runtime.write("#!/bin/sh\n");
        runtime.close();
    }

    void cleanup()
    {
        m_manager.reset();
        m_settings.reset();
        m_registry.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void catalogRejectsInsecureUrl()
    {
        QString reason;
        const auto entry = AiCatalog::parseEntry(
            validEntry(catalogFile(QStringLiteral("http://example.org/mock-model.bin"))),
            &reason);
        QVERIFY(!entry);
        QCOMPARE(reason, QStringLiteral("insecure url"));
    }

    void catalogRejectsMissingSha256()
    {
        QJsonObject file = catalogFile(QStringLiteral("https://example.org/mock-model.bin"));
        file.remove(QStringLiteral("sha256"));
        QString reason;
        const auto entry = AiCatalog::parseEntry(validEntry(file), &reason);
        QVERIFY(!entry);
        QCOMPARE(reason, QStringLiteral("missing sha256"));
    }

    void catalogRejectsHostNotInAllowedHosts()
    {
        QString reason;
        const auto entry = AiCatalog::parseEntry(
            validEntry(catalogFile(
                QStringLiteral("https://cdn.example.net/mock-model.bin"))),
            &reason);
        QVERIFY(!entry);
        QCOMPARE(reason, QStringLiteral("host not allowed"));
    }

    void downloaderRefusesForeignRedirect()
    {
        AiModelDownloader downloader(nullptr, { QStringLiteral("example.org") });
        QVERIFY(downloader.permitsForTest(
            QUrl(QStringLiteral("https://example.org/mock-model.bin"))));
        QVERIFY(!downloader.permitsForTest(
            QUrl(QStringLiteral("https://cdn.example.net/mock-model.bin"))));
        QVERIFY(!downloader.permitsForTest(
            QUrl(QStringLiteral("http://example.org/mock-model.bin"))));
    }

    void wrongHashLeavesNothingBehind()
    {
        QTemporaryDir targetDir;
        QVERIFY(targetDir.isValid());
        const QString target = targetDir.path() + QStringLiteral("/model.bin");
        AiModelDownloader downloader(nullptr, { QStringLiteral("example.org") });
        QSignalSpy finished(&downloader, &lightning::update::UpdateTransferBase::finished);

        const QByteArray wrong = QByteArrayLiteral(
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        downloader.deliverForTest(QUrl(QStringLiteral("https://example.org/model.bin")),
                                  mockBytes().size(), wrong, target, mockBytes());
        QCOMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(0).toBool());
        QCOMPARE(args.at(1).toInt(),
                 int(lightning::update::TransferError::HashMismatch));
        QVERIFY(!QFile::exists(target));
        QVERIFY(!QFile::exists(target + QStringLiteral(".part")));
    }

    void correctBytesInstallTheModel()
    {
        makeManager();
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        m_manager->setOfflineBytesForTest(QStringLiteral("mock-model"), mockBytes());
        QVERIFY(m_manager->startDownload(QStringLiteral("mock-model")));
        QCOMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY2(args.at(1).toBool(), qPrintable(args.at(3).toString()));
        const QString record = storeRoot()
            + QStringLiteral("/mock/mock-model/model.json");
        QVERIFY(QFile::exists(record));
        QDirIterator parts(QFileInfo(record).absolutePath(),
                           { QStringLiteral("*.part") }, QDir::Files);
        QVERIFY(!parts.hasNext());
        const auto info = m_manager->model(QStringLiteral("mock-model"));
        QVERIFY(info);
        QVERIFY(info->state == lightning::ai::ModelInfo::State::Installed);
        QVERIFY(!m_manager->modelPath(QStringLiteral("mock-model")).isEmpty());
    }

    void retryAfterFailureSucceeds()
    {
        makeManager();
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        m_manager->setOfflineBytesForTest(QStringLiteral("mock-model"),
                                          QByteArrayLiteral("WRONG"));
        QVERIFY(m_manager->startDownload(QStringLiteral("mock-model")));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(1).toBool());

        m_manager->setOfflineBytesForTest(QStringLiteral("mock-model"), mockBytes());
        QVERIFY(m_manager->startDownload(QStringLiteral("mock-model")));
        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(1).toBool());
        QVERIFY(QFile::exists(storeRoot()
                              + QStringLiteral("/mock/mock-model/model.json")));
    }

    void cancelLeavesNoPart()
    {
        makeManager();
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        m_manager->setOfflineBytesForTest(QStringLiteral("mock-model"), mockBytes());
        m_manager->setOfflinePausedForTest(true);
        QVERIFY(m_manager->startDownload(QStringLiteral("mock-model")));
        m_manager->writePartialForTest(QStringLiteral("mock-model"),
                                       QByteArrayLiteral("MOCK"));
        QDirIterator before(storeRoot(), { QStringLiteral("*.part") }, QDir::Files,
                            QDirIterator::Subdirectories);
        QVERIFY(before.hasNext());
        m_manager->cancelDownload(QStringLiteral("mock-model"));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.takeFirst().at(2).toString(), QStringLiteral("cancelled"));
        QDirIterator it(storeRoot(), { QStringLiteral("*.part") }, QDir::Files,
                        QDirIterator::Subdirectories);
        QVERIFY(!it.hasNext());
    }

    void insufficientSpaceRefusesBeforeAnyRequest()
    {
        makeManager();
        m_manager->setFreeSpaceFunctionForTest([](const QString &) { return qint64(0); });
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        QVERIFY(!m_manager->startDownload(QStringLiteral("mock-model")));
        QCOMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QCOMPARE(args.at(2).toString(), QStringLiteral("insufficient_space"));
        QVERIFY(!QFile::exists(storeRoot()
                               + QStringLiteral("/mock/mock-model/model.json")));
    }

    void importInstallsUnderAGeneratedId()
    {
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QVERIFY(finished.wait(5000));
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY2(args.at(1).toBool(), qPrintable(args.at(3).toString()));
        const QString id = args.at(0).toString();
        QVERIFY(id.startsWith(QStringLiteral("import-")));

        const QString recordPath = storeRoot() + QStringLiteral("/mock/") + id
            + QStringLiteral("/model.json");
        QFile record(recordPath);
        QVERIFY(record.open(QIODevice::ReadOnly));
        const QByteArray json = record.readAll();
        QVERIFY(!json.contains(source.path().toUtf8()));
        QVERIFY(json.contains("MOCKMODEL") == false);
        const QJsonObject object = QJsonDocument::fromJson(json).object();
        QVERIFY(object.value(QStringLiteral("imported")).toBool());
        QCOMPARE(object.value(QStringLiteral("originalName")).toString(),
                 QStringLiteral("mine.bin"));
    }

    void importWithWrongMagicLeavesNothing()
    {
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/bad.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArrayLiteral("not-a-model"));
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(1).toBool());
        QCOMPARE(args.at(2).toString(), QStringLiteral("model_incompatible"));
        const QDir engineDir(storeRoot() + QStringLiteral("/mock"));
        QVERIFY(!engineDir.exists()
                || engineDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }

    void duplicateImportKeepsTheExistingInstallation()
    {
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(finished.count(), 1);
        const QString id = finished.takeFirst().at(0).toString();
        const QString record = storeRoot() + QStringLiteral("/mock/") + id
            + QStringLiteral("/model.json");
        QFile first(record);
        QVERIFY(first.open(QIODevice::ReadOnly));
        const QByteArray before = first.readAll();
        first.close();

        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(args.at(1).toBool());
        QCOMPARE(args.at(0).toString(), id);
        QFile second(record);
        QVERIFY(second.open(QIODevice::ReadOnly));
        QCOMPARE(second.readAll(), before);
        const QDir engineDir(storeRoot() + QStringLiteral("/mock"));
        QCOMPARE(int(engineDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot,
                                         QDir::Name).size()), 1);
        const QDir root(storeRoot());
        QCOMPARE(root.entryList({ QStringLiteral("staging-*") },
                                QDir::Dirs | QDir::NoDotAndDotDot).size(), 0);
    }

    void boundedImportLeavesNothingBehind()
    {
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/big.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        m_manager->setMaxImportBytesForTest(4);
        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(1).toBool());
        QCOMPARE(args.at(2).toString(), QStringLiteral("input_too_large"));
        const QDir root(storeRoot());
        QCOMPARE(root.entryList({ QStringLiteral("staging-*") },
                                QDir::Dirs | QDir::NoDotAndDotDot).size(), 0);
        const QDir engineDir(storeRoot() + QStringLiteral("/mock"));
        QVERIFY(!engineDir.exists()
                || engineDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }

    void metadataWriteFailureLeavesNothingBehind()
    {
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        m_manager->setMetadataWriteFailureForTest(true);
        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(1).toBool());
        QCOMPARE(args.at(2).toString(), QStringLiteral("file_error"));
        const QDir root(storeRoot());
        QCOMPARE(root.entryList({ QStringLiteral("staging-*") },
                                QDir::Dirs | QDir::NoDotAndDotDot).size(), 0);
        const QDir engineDir(storeRoot() + QStringLiteral("/mock"));
        QVERIFY(!engineDir.exists()
                || engineDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }

    void downloadMetadataFailureRemovesThePayload()
    {
        makeManager();
        m_manager->setMetadataWriteFailureForTest(true);
        m_manager->setOfflineBytesForTest(QStringLiteral("mock-model"), mockBytes());
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        QVERIFY(m_manager->startDownload(QStringLiteral("mock-model")));
        QCOMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(1).toBool());
        QCOMPARE(args.at(2).toString(), QStringLiteral("file_error"));
        QVERIFY(!QDir(storeRoot() + QStringLiteral("/mock/mock-model")).exists());
    }

    void removeDeletesAndUnselects()
    {
        makeManager();
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        m_manager->setOfflineBytesForTest(QStringLiteral("mock-model"), mockBytes());
        QVERIFY(m_manager->startDownload(QStringLiteral("mock-model")));
        QVERIFY(finished.takeFirst().at(1).toBool());
        m_settings->setModel(Capability::Transcription, QStringLiteral("mock-model"));

        m_manager->setInUseChecker([](const QString &) { return true; });
        QVERIFY(!m_manager->remove(QStringLiteral("mock-model")));
        m_manager->setInUseChecker({});
        QVERIFY(m_manager->remove(QStringLiteral("mock-model")));
        QVERIFY(!QFile::exists(storeRoot()
                               + QStringLiteral("/mock/mock-model/model.json")));
        QCOMPARE(m_settings->model(Capability::Transcription), QString());
    }
};

QTEST_MAIN(AiModelManagerTest)
#include "AiModelManagerTest.moc"
