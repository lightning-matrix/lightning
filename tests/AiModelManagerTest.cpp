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
#include <QSet>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest>

#include <algorithm>

#ifdef LIGHTNING_AI_HAVE_ZLIB
#include <zlib.h>
#endif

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
using lightning::ai::GzipIntegrity;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;
using lightning::net::TransferError;

namespace {

class ProbeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    QJsonObject helloValue(const QStringList &capabilities = {}) const
    {
        QJsonArray caps;
        const QStringList listed = capabilities.isEmpty() && engineId == QLatin1String("bergamot")
            ? QStringList{ QStringLiteral("translation") }
            : capabilities.isEmpty()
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
        bergamotRecord = {};
        if (engineId == QLatin1String("bergamot")) {
            QFile record(QDir(modelPath).filePath(QStringLiteral("model.json")));
            if (record.open(QIODevice::ReadOnly))
                bergamotRecord = QJsonDocument::fromJson(record.readAll()).object();
            probeOk = !bergamotRecord.value(QStringLiteral("languagePairs")).toArray().isEmpty();
        }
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
        if (probeOk && engineId == QLatin1String("bergamot")) {
            result = bergamotRecord;
            result.insert(QStringLiteral("ok"), true);
            result.insert(QStringLiteral("format"), QStringLiteral("bergamot"));
        } else if (probeOk) {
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
    QJsonObject bergamotRecord;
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

QString sha256(const QByteArray &bytes)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

#ifdef LIGHTNING_AI_HAVE_ZLIB
QByteArray gzipBytes(const QByteArray &bytes, int level = Z_DEFAULT_COMPRESSION)
{
    z_stream stream{};
    if (deflateInit2(&stream, level, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return {};
    gz_header header{};
    header.os = 255;
    deflateSetHeader(&stream, &header);
    QByteArray compressed(deflateBound(&stream, bytes.size()), Qt::Uninitialized);
    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(bytes.constData()));
    stream.avail_in = static_cast<uInt>(bytes.size());
    stream.next_out = reinterpret_cast<Bytef *>(compressed.data());
    stream.avail_out = static_cast<uInt>(compressed.size());
    const int status = deflate(&stream, Z_FINISH);
    compressed.resize(stream.total_out);
    deflateEnd(&stream);
    return status == Z_STREAM_END ? compressed : QByteArray();
}
#endif

bool writeBytes(const QDir &directory, const QString &name, const QByteArray &bytes)
{
    QFile file(directory.filePath(name));
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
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
        QFile::remove(m_runtimeDir.filePath(QStringLiteral("lightning-ai-bergamot")));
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

    void translationCatalogPinsEveryReleasedDirection()
    {
        makeManager();
        const QStringList languages{
            QStringLiteral("ar"), QStringLiteral("cs"), QStringLiteral("de"),
            QStringLiteral("es"), QStringLiteral("et"), QStringLiteral("fi"),
            QStringLiteral("fr"), QStringLiteral("he"), QStringLiteral("it"),
            QStringLiteral("ja"), QStringLiteral("ko"), QStringLiteral("lt"),
            QStringLiteral("lv"), QStringLiteral("nl"), QStringLiteral("pl"),
            QStringLiteral("pt"), QStringLiteral("ru"), QStringLiteral("sv"),
            QStringLiteral("tr"), QStringLiteral("uk"), QStringLiteral("zh"),
        };
        QSet<QString> directions;
        const auto entries = m_manager->catalog().entries(Capability::Translation);
        for (const CatalogEntry &entry : entries) {
            if (!entry.id.startsWith(QLatin1String("mozilla-")))
                continue;
            QCOMPARE(entry.languagePairs.size(), 1);
            const auto &pair = entry.languagePairs.first();
            const QString direction = pair.first + QLatin1Char('-') + pair.second;
            QVERIFY(!directions.contains(direction));
            directions.insert(direction);
            QCOMPARE(entry.allowedHosts, QStringList{QStringLiteral("storage.googleapis.com")});
            QCOMPARE(entry.files.size(), direction == QLatin1String("en-ja")
                                             || direction == QLatin1String("en-zh") ? 4 : 3);
            for (const CatalogFile &file : entry.files) {
                QVERIFY(file.gzip);
                QVERIFY(file.gzip->size > 0);
                QCOMPARE(file.gzip->sha256.size(), 64);
                QVERIFY(file.url.endsWith(file.name + QStringLiteral(".gz")));
            }
        }
        QCOMPARE(directions.size(), languages.size() * 2);
        for (const QString &language : languages) {
            QVERIFY(directions.contains(QStringLiteral("en-") + language));
            QVERIFY(directions.contains(language + QStringLiteral("-en")));
        }
        const auto models = m_manager->models(Capability::Translation);
        const auto german = std::find_if(models.cbegin(), models.cend(), [](const auto &model) {
            return model.id.startsWith(QLatin1String("mozilla-en-de-"));
        });
        QVERIFY(german != models.cend());
        QCOMPARE(german->displayName, QStringLiteral("English to German"));
    }

    void catalogRequiresBothUnpackedPins()
    {
        auto file = catalogFile(QStringLiteral("https://example.org/mock-model.bin.gz"));
        file.insert(QStringLiteral("compression"), QStringLiteral("gzip"));
        QVERIFY(!AiCatalog::parseEntry(validEntry(file)));
        file.insert(QStringLiteral("unpackedSize"), 20);
        QVERIFY(!AiCatalog::parseEntry(validEntry(file)));
        file.insert(QStringLiteral("unpackedSha256"), sha256("example"));
        const auto valid = AiCatalog::parseEntry(validEntry(file));
        QVERIFY(valid);
        QCOMPARE(valid->files.first().installedSize(), 20);
        QCOMPARE(valid->files.first().size, 9);
        file.insert(QStringLiteral("compression"), QStringLiteral("zip"));
        QVERIFY(!AiCatalog::parseEntry(validEntry(file)));
        file.remove(QStringLiteral("compression"));
        QVERIFY(!AiCatalog::parseEntry(validEntry(file)));
    }

    void gzipChecksBytesAndBounds_data()
    {
        QTest::addColumn<QString>("condition");
        QTest::addColumn<int>("error");
        QTest::newRow("valid") << QString() << int(TransferError::None);
        QTest::newRow("compressed-size") << QStringLiteral("compressed-size") << int(TransferError::SizeMismatch);
        QTest::newRow("compressed-hash") << QStringLiteral("compressed-hash") << int(TransferError::HashMismatch);
        QTest::newRow("overrun") << QStringLiteral("overrun") << int(TransferError::SizeExceeded);
        QTest::newRow("underrun") << QStringLiteral("underrun") << int(TransferError::SizeMismatch);
        QTest::newRow("unpacked-hash") << QStringLiteral("unpacked-hash") << int(TransferError::HashMismatch);
        QTest::newRow("truncated") << QStringLiteral("truncated") << int(TransferError::HashMismatch);
        QTest::newRow("trailing") << QStringLiteral("trailing") << int(TransferError::HashMismatch);
    }

    void gzipChecksBytesAndBounds()
    {
#ifndef LIGHTNING_AI_HAVE_ZLIB
        QSKIP("zlib is unavailable in this build");
#else
        QFETCH(QString, condition);
        QFETCH(int, error);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString target = directory.filePath(QStringLiteral("model.bin"));
        const QByteArray text(128 * 1024, 'x');
        QByteArray packed = gzipBytes(text);
        QVERIFY(!packed.isEmpty());
        if (condition == QLatin1String("truncated"))
            packed.chop(1);
        if (condition == QLatin1String("trailing"))
            packed += '!';
        GzipIntegrity expected{text.size(), sha256(text)};
        if (condition == QLatin1String("overrun"))
            --expected.size;
        if (condition == QLatin1String("underrun"))
            ++expected.size;
        if (condition == QLatin1String("unpacked-hash"))
            expected.sha256 = sha256("wrong");
        const qint64 packedSize = packed.size() + (condition == QLatin1String("compressed-size"));
        const QString packedHash = sha256(condition == QLatin1String("compressed-hash")
                                             ? QByteArray("wrong") : packed);
        AiModelDownloader downloader(nullptr, {QStringLiteral("example.org")});
        QSignalSpy finished(&downloader, &AiModelDownloader::finished);
        downloader.deliverForTest(QUrl(QStringLiteral("https://example.org/model.bin.gz")),
                                  packedSize, packedHash.toLatin1(), target, packed, expected);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toInt(), error);
        QVERIFY(!QFile::exists(target + QStringLiteral(".part")));
        if (error == int(TransferError::None)) {
            QFile output(target);
            QVERIFY(output.open(QIODevice::ReadOnly));
            QCOMPARE(output.readAll(), text);
        } else {
            QVERIFY(!QFile::exists(target));
        }
        QTRY_VERIFY(QDir(directory.path()).entryList(
            {QStringLiteral(".unpack-*")}, QDir::Dirs | QDir::Hidden).isEmpty());
#endif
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
        QSignalSpy finished(&downloader, &lightning::net::HttpsTransfer::finished);

        const QByteArray wrong = QByteArrayLiteral(
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        downloader.deliverForTest(QUrl(QStringLiteral("https://example.org/model.bin")),
                                  mockBytes().size(), wrong, target, mockBytes());
        QCOMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.takeFirst();
        QVERIFY(!args.at(0).toBool());
        QCOMPARE(args.at(1).toInt(),
                 int(lightning::net::TransferError::HashMismatch));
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
                               &lightning::net::HttpsTransfer::finished);
        downloader.deliverForTest(QUrl(file.url), mockBytes().size(),
                                  file.sha256.toLatin1(), target, mockBytes());
        QCOMPARE(downloadSpy.count(), 1);
        const QList<QVariant> downloadArgs = downloadSpy.takeFirst();
        QVERIFY(!downloadArgs.at(0).toBool());
        QCOMPARE(downloadArgs.at(1).toInt(),
                 int(lightning::net::TransferError::HashMismatch));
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
                 int(lightning::net::TransferError::HashMismatch));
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

    void translationDiskCheckCountsTemporaryArchive()
    {
        makeManager();
        const QString id = QStringLiteral("mozilla-en-de-base-memory");
        const auto entry = m_manager->catalog().entry(id);
        QVERIFY(entry);
        qint64 transferSize = 0;
        qint64 installedSize = 0;
        for (const CatalogFile &file : entry->files) {
            transferSize += file.size;
            installedSize += file.installedSize();
        }
        m_manager->setFreeSpaceFunctionForTest([transferSize, installedSize](const QString &) {
            return qint64(1.11 * qMax(transferSize, installedSize));
        });
        m_manager->setOfflineFilesForTest(id, {});
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        QVERIFY(!m_manager->startDownload(id));
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(2).toString(), QStringLiteral("insufficient_space"));
    }

    void compressedBundleCancelsAndRetries()
    {
#ifndef LIGHTNING_AI_HAVE_ZLIB
        QSKIP("zlib is unavailable in this build");
#else
        makeManager();
        const QString id = QStringLiteral("mock-bergamot-gzip");
        const auto entry = m_manager->catalog().entry(id);
        QVERIFY(entry);
        const QList<QByteArray> payloads{"model", "lex", "source", "target"};
        QList<QByteArray> compressed;
        for (const QByteArray &payload : payloads)
            compressed.append(gzipBytes(payload, Z_NO_COMPRESSION));
        QCOMPARE(entry->files.size(), compressed.size());
        for (qsizetype i = 0; i < compressed.size(); ++i)
            QCOMPARE(entry->files.at(i).sha256, sha256(compressed.at(i)));

        m_manager->setOfflineFilesForTest(id, compressed);
        QSignalSpy progress(m_manager.get(), &AiModelManager::downloadProgress);
        QSignalSpy finished(m_manager.get(), &AiModelManager::downloadFinished);
        QVERIFY(m_manager->startDownload(id));
        QVERIFY(m_manager->isDownloading(id));
        m_manager->cancelDownload(id);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.takeFirst().at(2).toString(), QStringLiteral("cancelled"));
        QVERIFY(m_manager->modelPath(id).isEmpty());

        progress.clear();
        QVERIFY(m_manager->startDownload(id));
        QTRY_COMPARE(finished.size(), 1);
        const auto result = finished.takeFirst();
        QVERIFY2(result.at(1).toBool(), qPrintable(result.at(3).toString()));
        QCOMPARE(progress.size(), compressed.size());
        QCOMPARE(progress.last().at(1).toLongLong(), progress.last().at(2).toLongLong());
        qint64 received = 0;
        qint64 installed = 0;
        const QDir directory(m_manager->modelPath(id));
        for (qsizetype i = 0; i < payloads.size(); ++i) {
            received += compressed.at(i).size();
            installed += payloads.at(i).size();
            QCOMPARE(progress.at(i).at(1).toLongLong(), received);
            QFile file(directory.filePath(entry->files.at(i).name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), payloads.at(i));
        }
        const auto model = m_manager->model(id);
        QVERIFY(model);
        QCOMPARE(model->displayName, QStringLiteral("English to Japanese"));
        QCOMPARE(model->sizeBytes, installed);
        QFile record(directory.filePath(QStringLiteral("model.json")));
        QVERIFY(record.open(QIODevice::ReadOnly));
        const auto files = QJsonDocument::fromJson(record.readAll())
                               .object().value(QStringLiteral("files")).toArray();
        QCOMPARE(files.size(), payloads.size());
        for (qsizetype i = 0; i < files.size(); ++i) {
            const auto file = files.at(i).toObject();
            QCOMPARE(file.value(QStringLiteral("size")).toInteger(), payloads.at(i).size());
            QCOMPARE(file.value(QStringLiteral("sha256")).toString(), sha256(payloads.at(i)));
        }
        QFile config(directory.filePath(QStringLiteral("config.yml")));
        QVERIFY(config.open(QIODevice::ReadOnly));
        QVERIFY(config.readAll().contains("vocabs: [srcvocab.enja.spm, trgvocab.enja.spm]"));
        QTRY_VERIFY(directory.entryList({QStringLiteral("*.part"), QStringLiteral(".unpack-*")},
                                       QDir::Files | QDir::Dirs | QDir::Hidden).isEmpty());
#endif
    }

    void importTranslationFolder_data()
    {
        QTest::addColumn<QString>("token");
        QTest::addColumn<QStringList>("languages");
        QTest::addColumn<bool>("split");
        QTest::addColumn<bool>("compressed");
        QTest::newRow("compact") << QStringLiteral("ende")
            << (QStringList{QStringLiteral("en"), QStringLiteral("de")}) << false << false;
        QTest::newRow("hyphen") << QStringLiteral("de-en")
            << (QStringList{QStringLiteral("de"), QStringLiteral("en")}) << false << false;
        QTest::newRow("regions") << QStringLiteral("en_US-pt-BR")
            << (QStringList{QStringLiteral("en-US"), QStringLiteral("pt-BR")}) << false << false;
        QTest::newRow("script-and-region") << QStringLiteral("zh-Hans.en-GB")
            << (QStringList{QStringLiteral("zh-Hans"), QStringLiteral("en-GB")}) << true << false;
        QTest::newRow("split-gzip") << QStringLiteral("enja")
            << (QStringList{QStringLiteral("en"), QStringLiteral("ja")}) << true << true;
    }

    void importTranslationFolder()
    {
        QFETCH(QString, token);
        QFETCH(QStringList, languages);
        QFETCH(bool, split);
        QFETCH(bool, compressed);
#ifndef LIGHTNING_AI_HAVE_ZLIB
        if (compressed)
            QSKIP("zlib is unavailable in this build");
#endif
        makeManager();
        QFile runtime(m_runtimeDir.filePath(QStringLiteral("lightning-ai-bergamot")));
        QVERIFY(runtime.open(QIODevice::WriteOnly));
        QVERIFY(runtime.write("#!/bin/sh\n") > 0);
        runtime.close();
        m_factory.runtime.formats = {QStringLiteral("bergamot")};

        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QString modelName = QStringLiteral("model.%1.intgemm.alphas.bin").arg(token);
        const QString shortlist = QStringLiteral("lex.50.50.%1.s2t.bin").arg(token);
        const QString sourceVocab = (split ? QStringLiteral("srcvocab.%1.spm")
                                           : QStringLiteral("vocab.%1.spm")).arg(token);
        const QString targetVocab = split ? QStringLiteral("trgvocab.%1.spm").arg(token) : sourceVocab;
        QStringList names{modelName, shortlist, sourceVocab};
        if (split)
            names.append(targetVocab);
        const QByteArray text("contents");
        for (const QString &name : names) {
#ifdef LIGHTNING_AI_HAVE_ZLIB
            if (compressed) {
                const QByteArray archive = gzipBytes(text);
                QVERIFY(!archive.isEmpty());
                QVERIFY(writeBytes(QDir(source.path()), name + QStringLiteral(".gz"), archive));
                continue;
            }
#endif
            QVERIFY(writeBytes(QDir(source.path()), name, text));
        }
        QVERIFY(writeBytes(QDir(source.path()), QStringLiteral("model.json"), "{}"));
        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(source.path(), Capability::Translation);
        QTRY_COMPARE(finished.size(), 1);
        const auto result = finished.takeFirst();
        QVERIFY2(result.at(1).toBool(), qPrintable(result.at(3).toString()));
        const QString id = result.at(0).toString();
        const auto model = m_manager->model(id);
        QVERIFY(model);
        QCOMPARE(model->languages, languages);
        QCOMPARE(model->languagePairs.size(), 1);
        QCOMPARE(model->languagePairs.first(), qMakePair(languages.at(0), languages.at(1)));
        QCOMPARE(model->sizeBytes, text.size() * names.size());
        QVERIFY(model->imported);
        QVERIFY(!model->displayName.contains(QLatin1String("Bergamot")));
        if (token == QLatin1String("ende"))
            QCOMPARE(model->displayName, QStringLiteral("English to German"));
        const QDir installed(m_manager->modelPath(id));
        for (const QString &name : names) {
            QFile file(installed.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), text);
        }
        QVERIFY(installed.entryList({QStringLiteral("*.gz")}, QDir::Files).isEmpty());
        QFile config(installed.filePath(QStringLiteral("config.yml")));
        QVERIFY(config.open(QIODevice::ReadOnly));
        QVERIFY(config.readAll().contains(QStringLiteral("vocabs: [%1, %2]")
                                             .arg(sourceVocab, targetVocab).toUtf8()));
    }

    void incompleteTranslationFolderNamesMissingFile_data()
    {
        QTest::addColumn<QString>("missing");
        QTest::newRow("model") << QStringLiteral("model");
        QTest::newRow("shortlist") << QStringLiteral("lex");
        QTest::newRow("source-vocab") << QStringLiteral("srcvocab");
        QTest::newRow("target-vocab") << QStringLiteral("trgvocab");
    }

    void incompleteTranslationFolderNamesMissingFile()
    {
        QFETCH(QString, missing);
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QStringList names{QStringLiteral("model.enja.intgemm.alphas.bin"),
                                QStringLiteral("lex.50.50.enja.s2t.bin"),
                                QStringLiteral("srcvocab.enja.spm"),
                                QStringLiteral("trgvocab.enja.spm")};
        for (const QString &name : names) {
            if (!name.startsWith(missing + QLatin1Char('.')))
                QVERIFY(writeBytes(QDir(source.path()), name, "contents"));
        }
        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(source.path(), Capability::Translation);
        QTRY_COMPARE(finished.size(), 1);
        const auto result = finished.takeFirst();
        QCOMPARE(result.at(2).toString(), QStringLiteral("model_incompatible"));
        QVERIFY(result.at(3).toString().contains(missing + QStringLiteral(".*.")));
        QCOMPARE(m_factory.runtime.probes, 0);
    }

    void gzipImportBoundsExpandedBytes()
    {
#ifndef LIGHTNING_AI_HAVE_ZLIB
        QSKIP("zlib is unavailable in this build");
#else
        makeManager();
        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QByteArray archive = gzipBytes(QByteArray(128 * 1024, 'x'));
        QVERIFY(!archive.isEmpty());
        const QDir dir(source.path());
        QVERIFY(writeBytes(dir, QStringLiteral("model.ende.intgemm.alphas.bin.gz"), archive));
        QVERIFY(writeBytes(dir, QStringLiteral("lex.ende.s2t.bin"), "lex"));
        QVERIFY(writeBytes(dir, QStringLiteral("vocab.ende.spm"), "vocab"));
        m_manager->setMaxImportBytesForTest(archive.size() + 8);
        QSignalSpy finished(m_manager.get(), &AiModelManager::importFinished);
        m_manager->importModel(source.path(), Capability::Translation);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(2).toString(), QStringLiteral("input_too_large"));
        QVERIFY(QDir(storeRoot()).entryList({QStringLiteral("staging-*")}, QDir::Dirs).isEmpty());
#endif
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
