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
#include <QSemaphore>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>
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
using lightning::ai::CatalogFile;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

class ProbeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    QJsonObject helloValue(const QStringList &capabilities = {}) const
    {
        QJsonArray caps;
        const QStringList listed = capabilities.isEmpty()
            ? QStringList{ QStringLiteral("transcription"), QStringLiteral("ocr"),
                           QStringLiteral("translation"), QStringLiteral("dictation"),
                           QStringLiteral("summarization") }
            : capabilities;
        for (const QString &id : listed)
            caps.append(id);
        return QJsonObject{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), engineId },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"), caps },
            { QStringLiteral("modelFormats"),
              QJsonArray::fromStringList(formats) },
        };
    }

    quint64 hello() override
    {
        ++helloCalls;
        lastHelloId = ++m_nextRequest;
        if (!holdHello)
            emit helloFinished(lastHelloId, true, helloValue());
        return lastHelloId;
    }

    void completeHello(bool ok = true, const QStringList &capabilities = {})
    {
        holdHello = false;
        emit helloFinished(lastHelloId, ok,
                           ok ? helloValue(capabilities) : QJsonObject{});
    }

    quint64 probe(const QString &modelPath, Capability) override
    {
        ++probes;
        lastProbeId = ++m_next;
        QFile file(modelPath);
        probeOk = file.open(QIODevice::ReadOnly)
            && file.read(9) == QByteArrayLiteral("MOCKMODEL");
        if (!holdProbe)
            emitProbe();
        return lastProbeId;
    }

    void completeProbe()
    {
        holdProbe = false;
        emitProbe();
    }

    void emitProbe()
    {
        QJsonObject result;
        result.insert(QStringLiteral("ok"), probeOk);
        if (probeOk) {
            result.insert(QStringLiteral("format"), QStringLiteral("mock"));
            result.insert(QStringLiteral("languages"),
                          QJsonArray{ QStringLiteral("en") });
        }
        emit probeFinished(lastProbeId, probeOk, result);
    }
    quint64 load(const QString &, Capability, int) override { return 0; }
    void run(quint64, const JobRequest &) override {}
    void cancel(quint64) override {}
    void shutdown() override {}

    int helloCalls = 0;
    int probes = 0;
    bool holdHello = false;
    QString engineId = QStringLiteral("mock");
    QStringList formats = { QStringLiteral("mock") };
    quint64 lastHelloId = 0;
    quint64 lastProbeId = 0;
    bool holdProbe = false;
    bool probeOk = false;

private:
    quint64 m_next = 0;
    quint64 m_nextRequest = 0;
};

class ProbeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &engineId, const QString &) override
    {
        if (overrideRuntime)
            return overrideRuntime;
        runtime.engineId = engineId;
        return &runtime;
    }

    ProbeRuntime runtime;
    AiRuntime *overrideRuntime = nullptr;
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

QJsonArray summarizationCatalogModels()
{
    QFile file(QStringLiteral(":/ai/catalog/summarization.json"));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll())
        .object()
        .value(QStringLiteral("models"))
        .toArray();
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
        m_factory.runtime.helloCalls = 0;
        m_factory.runtime.probes = 0;
        m_factory.runtime.holdHello = false;
        m_factory.runtime.engineId = QStringLiteral("mock");
        m_factory.runtime.lastHelloId = 0;
        m_factory.runtime.lastProbeId = 0;
        m_factory.runtime.holdProbe = false;
        m_factory.runtime.formats = { QStringLiteral("mock") };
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

    void catalogRejectsMutableUrl()
    {
        QString reason;
        const auto entry = AiCatalog::parseEntry(
            validEntry(catalogFile(
                QStringLiteral("https://example.org/mock-model.bin?ref=main"))),
            &reason);
        QVERIFY(!entry);
        QCOMPARE(reason, QStringLiteral("mutable url"));
    }

    void catalogRequiresAnImmutableRevision()
    {
        struct RevisionCase {
            const char *url;
            bool accepted;
        };
        const RevisionCase cases[] = {
            { "https://huggingface.co/ggerganov/whisper.cpp/resolve/feature-x/ggml.bin", false },
            { "https://huggingface.co/ggerganov/whisper.cpp/resolve/5359861c739e/ggml.bin", false },
            { "https://huggingface.co/ggerganov/whisper.cpp/resolve/5359861c739e955e79d9a303bcbc70fb988958b1/ggml.bin", true },
            { "https://github.com/tesseract-ocr/tessdata_fast/raw/4.1.0/eng.traineddata", true },
            { "https://raw.githubusercontent.com/tesseract-ocr/tessdata_fast/model-refresh/eng.traineddata", false },
            { "https://raw.githubusercontent.com/tesseract-ocr/tessdata_fast/refs/tags/4.1.0/eng.traineddata", true },
            { "https://github.com/tesseract-ocr/tessdata_fast/releases/latest/download/eng.traineddata", false },
            { "https://github.com/tesseract-ocr/tessdata_fast/releases/download/4.1.0/eng.traineddata", true },
            { "https://storage.googleapis.com/example-models/registry/model.bin", true },
        };
        for (const auto &test : cases) {
            const QString url = QString::fromLatin1(test.url);
            QJsonObject entry = validEntry(catalogFile(url));
            entry.insert(QStringLiteral("allowedHosts"), QJsonArray{ QUrl(url).host() });
            QString reason;
            const bool accepted = AiCatalog::parseEntry(entry, &reason).has_value();
            QVERIFY2(accepted == test.accepted, test.url);
            if (!accepted)
                QCOMPARE(reason, QStringLiteral("mutable revision"));
        }
    }

    void catalogRejectsUnsafePathComponents()
    {
        QString reason;
        QJsonObject entry = validEntry(
            catalogFile(QStringLiteral("https://example.org/mock-model.bin")));
        entry.insert(QStringLiteral("id"), QStringLiteral("../model"));
        QVERIFY(!AiCatalog::parseEntry(entry, &reason));
        QCOMPARE(reason, QStringLiteral("unsafe id"));

        entry = validEntry(
            catalogFile(QStringLiteral("https://example.org/mock-model.bin")));
        entry.insert(QStringLiteral("engine"), QStringLiteral("mock/../../x"));
        QVERIFY(!AiCatalog::parseEntry(entry, &reason));
        QCOMPARE(reason, QStringLiteral("unsafe engine"));

        entry = validEntry(
            catalogFile(QStringLiteral("https://example.org/mock-model.bin")));
        QJsonObject file = entry.value(QStringLiteral("files")).toArray().at(0).toObject();
        file.insert(QStringLiteral("name"), QStringLiteral("../model.bin"));
        entry.insert(QStringLiteral("files"), QJsonArray{ file });
        QVERIFY(!AiCatalog::parseEntry(entry, &reason));
        QCOMPARE(reason, QStringLiteral("unsafe file name"));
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

    void summarizationCatalogEntryIsValid()
    {
        const QJsonArray models = summarizationCatalogModels();
        QCOMPARE(models.size(), 1);

        QString reason;
        const auto parsed = AiCatalog::parseEntry(models.first().toObject(), &reason);
        QVERIFY2(parsed.has_value(), qPrintable(reason));
        const CatalogEntry &entry = *parsed;

        QCOMPARE(entry.id, QStringLiteral("qwen2.5-1.5b-instruct-q4_k_m"));
        QCOMPARE(entry.engine, QStringLiteral("llama"));
        QCOMPARE(entry.format, QStringLiteral("gguf"));
        QCOMPARE(entry.displayName,
                 QStringLiteral("Qwen2.5 1.5B Instruct (Q4_K_M)"));
        QCOMPARE(entry.publisher, QStringLiteral("Qwen (Alibaba Cloud)"));
        QCOMPARE(entry.license, QStringLiteral("Apache-2.0"));
        QCOMPARE(entry.licenseUrl,
                 QStringLiteral("https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/"
                                "blob/91cad51170dc346986eccefdc2dd33a9da36ead9/LICENSE"));
        QCOMPARE(entry.homepage,
                 QStringLiteral("https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF"));
        QCOMPARE(entry.capabilities.size(), 1);
        QVERIFY(entry.capabilities.contains(Capability::Summarization));
        QVERIFY(entry.recommended);
        QCOMPARE(entry.files.size(), 1);
        const CatalogFile &file = entry.files.first();
        QCOMPARE(file.name,
                 QStringLiteral("qwen2.5-1.5b-instruct-q4_k_m.gguf"));
        QCOMPARE(file.url,
                 QStringLiteral("https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/"
                                "resolve/91cad51170dc346986eccefdc2dd33a9da36ead9/"
                                "qwen2.5-1.5b-instruct-q4_k_m.gguf"));
        QCOMPARE(file.size, qint64(1117320736));
        QCOMPARE(file.sha256,
                 QStringLiteral("6a1a2eb6d15622bf3c96857206351ba97e1af16c30d7a74ee38970"
                                "e434e9407e"));
        QCOMPARE(entry.allowedHosts,
                 QStringList({ QStringLiteral("huggingface.co"),
                               QStringLiteral("us.aws.cdn.hf.co") }));

        makeManager();
        const auto info = m_manager->model(entry.id);
        QVERIFY(info.has_value());
        QVERIFY(info->state == lightning::ai::ModelInfo::State::Available);
        QCOMPARE(info->sizeBytes, file.size);
        QCOMPARE(info->license, entry.license);
        QCOMPARE(info->publisher, entry.publisher);
        QVERIFY(m_manager->modelPath(entry.id).isEmpty());
    }

    void summarizationCatalogRejectsAlteredSource()
    {
        const QJsonArray models = summarizationCatalogModels();
        QCOMPARE(models.size(), 1);
        const QJsonObject entry = models.first().toObject();
        const QJsonObject file =
            entry.value(QStringLiteral("files")).toArray().first().toObject();

        auto parseUrl = [&entry, &file](const QString &url, QString *reason) {
            QJsonObject changedFile = file;
            changedFile.insert(QStringLiteral("url"), url);
            QJsonObject changed = entry;
            changed.insert(QStringLiteral("files"), QJsonArray{ changedFile });
            return AiCatalog::parseEntry(changed, reason);
        };

        QString reason;
        QVERIFY2(parseUrl(file.value(QStringLiteral("url")).toString(), &reason)
                     .has_value(),
                 qPrintable(reason));

        QVERIFY(!parseUrl(
            QStringLiteral("https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/"
                           "resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf"),
            &reason));
        QCOMPARE(reason, QStringLiteral("mutable revision"));

        QVERIFY(!parseUrl(
            QStringLiteral("https://cdn.example.net/Qwen/Qwen2.5-1.5B-Instruct-GGUF/"
                           "resolve/91cad51170dc346986eccefdc2dd33a9da36ead9/"
                           "qwen2.5-1.5b-instruct-q4_k_m.gguf"),
            &reason));
        QCOMPARE(reason, QStringLiteral("host not allowed"));

        QVERIFY(!parseUrl(
            QStringLiteral("http://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/"
                           "resolve/91cad51170dc346986eccefdc2dd33a9da36ead9/"
                           "qwen2.5-1.5b-instruct-q4_k_m.gguf"),
            &reason));
        QCOMPARE(reason, QStringLiteral("insecure url"));
    }

    void summarizationCatalogRejectsAlteredDigest()
    {
        const QJsonArray models = summarizationCatalogModels();
        QCOMPARE(models.size(), 1);
        const QJsonObject entry = models.first().toObject();
        const QJsonObject file =
            entry.value(QStringLiteral("files")).toArray().first().toObject();

        auto parseFile = [&entry](const QJsonObject &changedFile, QString *reason) {
            QJsonObject changed = entry;
            changed.insert(QStringLiteral("files"), QJsonArray{ changedFile });
            return AiCatalog::parseEntry(changed, reason);
        };

        QJsonObject changed = file;
        changed.insert(QStringLiteral("sha256"), QStringLiteral("6a1a2eb6d156"));
        QString reason;
        QVERIFY(!parseFile(changed, &reason));
        QCOMPARE(reason, QStringLiteral("missing sha256"));

        changed = file;
        changed.insert(QStringLiteral("size"), 0);
        QVERIFY(!parseFile(changed, &reason));
        QCOMPARE(reason, QStringLiteral("missing size"));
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

    void summarizationDownloadRejectsChangedBytes()
    {
        makeManager();
        const QString id = QStringLiteral("qwen2.5-1.5b-instruct-q4_k_m");
        const auto entry = m_manager->catalog().entry(id);
        QVERIFY(entry.has_value());
        QCOMPARE(entry->files.size(), 1);
        const CatalogFile file = entry->files.first();

        QTemporaryDir targetDir;
        QVERIFY(targetDir.isValid());
        const QString target = targetDir.path() + QStringLiteral("/qwen.gguf");
        AiModelDownloader downloader(nullptr, entry->allowedHosts);
        QSignalSpy downloadSpy(&downloader,
                               &lightning::update::UpdateTransferBase::finished);
        downloader.deliverForTest(QUrl(file.url), mockBytes().size(),
                                  file.sha256.toLatin1(), target, mockBytes());
        QCOMPARE(downloadSpy.count(), 1);
        const QList<QVariant> downloadArgs = downloadSpy.takeFirst();
        QVERIFY(!downloadArgs.at(0).toBool());
        QCOMPARE(downloadArgs.at(1).toInt(),
                 int(lightning::update::TransferError::HashMismatch));
        QVERIFY(!QFile::exists(target));
        QVERIFY(!QFile::exists(target + QStringLiteral(".part")));

        QByteArray alteredSha = file.sha256.toLatin1();
        alteredSha[0] = alteredSha.at(0) == '0' ? '1' : '0';
        downloader.deliverForTest(QUrl(file.url), mockBytes().size(), alteredSha,
                                  target, mockBytes());
        QCOMPARE(downloadSpy.count(), 1);
        const QList<QVariant> alteredDigestArgs = downloadSpy.takeFirst();
        QVERIFY(!alteredDigestArgs.at(0).toBool());
        QCOMPARE(alteredDigestArgs.at(1).toInt(),
                 int(lightning::update::TransferError::HashMismatch));
        QVERIFY(!QFile::exists(target));
        QVERIFY(!QFile::exists(target + QStringLiteral(".part")));

        m_manager->setOfflineBytesForTest(id, mockBytes());
        QSignalSpy managerSpy(m_manager.get(), &AiModelManager::downloadFinished);
        QVERIFY(m_manager->startDownload(id));
        QCOMPARE(managerSpy.count(), 1);
        const QList<QVariant> managerArgs = managerSpy.takeFirst();
        QVERIFY(!managerArgs.at(1).toBool());
        QCOMPARE(managerArgs.at(2).toString(), QStringLiteral("size_mismatch"));
        QVERIFY(m_manager->modelPath(id).isEmpty());
        const auto info = m_manager->model(id);
        QVERIFY(info.has_value());
        QVERIFY(info->state != lightning::ai::ModelInfo::State::Installed);
        QVERIFY(!QFile::exists(storeRoot() + QStringLiteral("/llama/") + id
                               + QStringLiteral("/model.json")));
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

    void heldHelloBlocksTheImportProbe()
    {
        makeManager();
        m_factory.runtime.holdHello = true;
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_VERIFY(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                                QDir::Dirs | QDir::NoDotAndDotDot)
                        .size() == 1);
        QTRY_COMPARE(m_factory.runtime.helloCalls, 1);
        QCOMPARE(m_factory.runtime.probes, 0);

        m_factory.runtime.completeHello(true, { QStringLiteral("ocr") });
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(1).toBool());
        QCOMPARE(m_factory.runtime.probes, 0);
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
    }

    void disablingWhileAStepIsPendingDropsTheImport()
    {
        makeManager();
        QSemaphore staged;
        QSemaphore release;
        bool allowed = true;
        m_manager->setImportAllowed([&allowed](Capability) { return allowed; });
        m_manager->setImportGateForTest([&] {
            staged.release();
            release.acquire();
        });
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QVERIFY(staged.tryAcquire(1, 5000));
        allowed = false;
        release.release();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(1).toBool());
        QCOMPARE(m_factory.runtime.probes, 0);
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
    }

    void removeRefusesADirectoryOutsideTheStore()
    {
        makeManager();
        QTemporaryDir outside;
        QVERIFY(outside.isValid());
        QFile record(outside.path() + QStringLiteral("/model.json"));
        QVERIFY(record.open(QIODevice::WriteOnly));
        record.write(QJsonDocument(QJsonObject{
            { QStringLiteral("id"), QStringLiteral("escape") },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("transcription") } },
        }).toJson());
        record.close();
        QVERIFY(QDir().mkpath(storeRoot() + QStringLiteral("/mock")));
        QVERIFY(QFile::link(outside.path(),
                            storeRoot() + QStringLiteral("/mock/escape")));
        m_manager->rescan();
        QVERIFY(m_manager->model(QStringLiteral("escape")));
        QVERIFY(!m_manager->remove(QStringLiteral("escape")));
        QVERIFY(QFile::exists(outside.path() + QStringLiteral("/model.json")));
    }

    void importRejectsIncompatibleEngineMetadata()
    {
        makeManager();
        m_factory.runtime.formats = { QStringLiteral("tessdata") };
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
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(1).toBool());
        QCOMPARE(args.at(2).toString(), QStringLiteral("model_incompatible"));
        QCOMPARE(m_factory.runtime.probes, 0);
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
    }

    void destructionWhileCopyIsOutstandingLeavesNoStaging()
    {
        makeManager();
        QSemaphore staged;
        QSemaphore release;
        m_manager->setImportAllowed([](Capability) { return true; });
        m_manager->setImportGateForTest([&] {
            staged.release();
            release.acquire();
        });
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        m_manager->importModel(path, Capability::Transcription);
        QVERIFY(staged.tryAcquire(1, 5000));
        m_manager.reset();
        release.release();
        QTest::qWait(50);
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
        QCOMPARE(m_factory.runtime.probes, 0);
    }

    void disablingAfterTheProbeStartsDropsTheImport()
    {
        makeManager();
        bool allowed = true;
        m_manager->setImportAllowed([&allowed](Capability) { return allowed; });
        m_factory.runtime.holdProbe = true;
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(m_factory.runtime.probes, 1);
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 1);
        allowed = false;
        m_manager->invalidateDisabledImports();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.takeFirst().at(2).toString(),
                 QStringLiteral("feature_disabled"));
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
        m_factory.runtime.completeProbe();
        QTest::qWait(20);
        QCOMPARE(finished.count(), 0);
    }

    void probeTimeoutDropsTheImport()
    {
        makeManager();
        m_manager->setImportAllowed([](Capability) { return true; });
        m_manager->setProbeTimeoutForTest(20);
        m_factory.runtime.holdProbe = true;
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
        QCOMPARE(finished.takeFirst().at(2).toString(), QStringLiteral("timeout"));
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
    }

    void destroyedRuntimeSettlesTheImportProbe()
    {
        makeManager();
        auto *owned = new ProbeRuntime;
        owned->holdProbe = true;
        m_factory.overrideRuntime = owned;
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString path = source.path() + QStringLiteral("/mine.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(mockBytes());
        file.close();

        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(path, Capability::Transcription);
        QTRY_COMPARE(owned->probes, 1);
        delete owned;
        m_factory.overrideRuntime = nullptr;
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(1).toBool());
        QCOMPARE(QDir(storeRoot()).entryList({ QStringLiteral("staging-*") },
                                             QDir::Dirs | QDir::NoDotAndDotDot)
                     .size(), 0);
    }
};

QTEST_MAIN(AiModelManagerTest)
#include "AiModelManagerTest.moc"
