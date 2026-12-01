#include "ai/AiModelManager.h"

#include "ai/AiEngineRegistry.h"
#include "ai/AiLog.h"
#include "ai/AiModelDownloader.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"
#include "storage/AppDataPaths.h"

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QStorageInfo>
#include <QThreadPool>
#include <QUuid>

#include <algorithm>
#include <memory>

namespace lightning::ai {

namespace {

constexpr qint64 kMaxImportBytes = 8LL * 1024 * 1024 * 1024;

QString sizeText(qint64 bytes)
{
    if (bytes >= 1024LL * 1024 * 1024)
        return QStringLiteral("%1 GiB").arg(double(bytes) / (1024.0 * 1024 * 1024), 0, 'f', 1);
    if (bytes >= 1024LL * 1024)
        return QStringLiteral("%1 MiB").arg(double(bytes) / (1024.0 * 1024), 0, 'f', 1);
    return QStringLiteral("%1 KiB").arg(double(bytes) / 1024.0, 0, 'f', 1);
}

int versionPart(const QString &value, int index)
{
    const QStringList parts = value.split(QLatin1Char('.'));
    if (index >= parts.size())
        return 0;
    bool ok = false;
    const int number = parts.at(index).toInt(&ok);
    return ok ? number : 0;
}

// True when have is at least need; an unknown version is treated as new enough
// until hello answers.
bool versionAtLeast(const QString &have, const QString &need)
{
    if (need.isEmpty() || have.isEmpty())
        return true;
    for (int i = 0; i < 4; ++i) {
        const int a = versionPart(have, i);
        const int b = versionPart(need, i);
        if (a != b)
            return a > b;
    }
    return true;
}

QString storedNameFor(const QString &localPath)
{
    const QFileInfo info(localPath);
    return info.isDir() ? info.fileName() : info.fileName();
}

QByteArray hashFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file))
        return {};
    return hash.result();
}

qint64 directorySize(const QString &path)
{
    qint64 total = 0;
    QDirIterator it(path, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

bool copyRecursively(const QString &from, const QString &to)
{
    QDir source(from);
    if (!source.exists())
        return false;
    if (!QDir().mkpath(to))
        return false;
    QDirIterator it(from, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        const QString relative = source.relativeFilePath(info.absoluteFilePath());
        const QString target = to + QLatin1Char('/') + relative;
        if (info.isDir()) {
            if (!QDir().mkpath(target))
                return false;
        } else {
            if (!QDir().mkpath(QFileInfo(target).absolutePath()))
                return false;
            if (!QFile::copy(info.absoluteFilePath(), target))
                return false;
        }
    }
    return true;
}

} // namespace

AiModelManager::AiModelManager(AiEngineRegistry *registry, AiSettings *settings,
                               AiRuntimeFactory *runtimes, QObject *parent)
    : QObject(parent)
    , m_registry(registry)
    , m_settings(settings)
    , m_runtimes(runtimes)
{
}

AiModelManager::~AiModelManager() = default;

QString AiModelManager::storeRoot() const
{
    if (m_storeRoot.isEmpty())
        m_storeRoot = matrix::app_data::primaryRoot() + QStringLiteral("/ai/models");
    return m_storeRoot;
}

void AiModelManager::rescan()
{
    m_storeScanned = false;
    ensureStore();
    Q_EMIT modelsChanged();
}

void AiModelManager::ensureStore() const
{
    if (m_storeScanned)
        return;
    m_storeScanned = true;
    m_installed.clear();

    QDir root(storeRoot());
    if (!root.exists())
        return;
    const QStringList engines =
        root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &engine : engines) {
        QDir engineDir(root.filePath(engine));
        const QStringList models =
            engineDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &model : models) {
            const QDir modelDir(engineDir.filePath(model));
            QFile record(modelDir.filePath(QStringLiteral("model.json")));
            if (!record.open(QIODevice::ReadOnly))
                continue;
            QJsonParseError error;
            const QJsonDocument document =
                QJsonDocument::fromJson(record.readAll(), &error);
            if (error.error != QJsonParseError::NoError || !document.isObject())
                continue;
            Installed installed;
            installed.record = document.object();
            installed.path = modelDir.absolutePath();
            installed.engine = engine;
            QString id = installed.record.value(QStringLiteral("id")).toString();
            if (id.isEmpty())
                id = model;
            installed.record.insert(QStringLiteral("id"), id);
            m_installed.insert(id, installed);
        }
    }
}

QString AiModelManager::modelPath(const QString &modelId) const
{
    ensureStore();
    const auto it = m_installed.constFind(modelId);
    if (it == m_installed.constEnd())
        return {};
    const QString format = it->record.value(QStringLiteral("format")).toString();
    if (format == QLatin1String("bergamot"))
        return it->path;

    const QJsonArray files = it->record.value(QStringLiteral("files")).toArray();
    for (const QJsonValue &value : files) {
        const QString name = value.toObject().value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            continue;
        const QString path = it->path + QLatin1Char('/') + name;
        if (QFileInfo::exists(path))
            return path;
    }
    const QDir dir(it->path);
    const QStringList names = dir.entryList(QDir::Files, QDir::Name);
    for (const QString &name : names) {
        if (name == QLatin1String("model.json") || name.endsWith(QLatin1String(".part")))
            continue;
        return dir.filePath(name);
    }
    return {};
}

std::optional<ModelInfo> AiModelManager::model(const QString &modelId) const
{
    ensureStore();
    const auto installed = m_installed.constFind(modelId);
    if (installed != m_installed.constEnd()) {
        ModelInfo info;
        const QJsonObject record = installed->record;
        info.id = modelId;
        info.engine = record.value(QStringLiteral("engine")).toString(installed->engine);
        info.format = record.value(QStringLiteral("format")).toString();
        info.displayName = record.value(QStringLiteral("displayName")).toString(modelId);
        info.publisher = record.value(QStringLiteral("publisher")).toString();
        info.license = record.value(QStringLiteral("license")).toString();
        info.licenseUrl = record.value(QStringLiteral("licenseUrl")).toString();
        info.homepage = record.value(QStringLiteral("homepage")).toString();
        const QJsonArray languageArray =
            record.value(QStringLiteral("languages")).toArray();
        for (const QJsonValue &value : languageArray)
            info.languages.append(value.toString());
        info.minEngineVersion = record.value(QStringLiteral("minEngineVersion")).toString();
        info.imported = record.value(QStringLiteral("imported")).toBool();
        info.recommended = record.value(QStringLiteral("recommended")).toBool();
        info.sizeBytes = record.value(QStringLiteral("size")).toInteger();
        const QJsonArray files = record.value(QStringLiteral("files")).toArray();
        if (info.sizeBytes <= 0) {
            for (const QJsonValue &value : files)
                info.sizeBytes += value.toObject().value(QStringLiteral("size")).toInteger();
        }
        const QJsonArray capabilities = record.value(QStringLiteral("capabilities")).toArray();
        for (const QJsonValue &value : capabilities) {
            if (const auto cap = capabilityFromId(value.toString()))
                info.capabilities.append(*cap);
        }
        const QJsonArray pairs = record.value(QStringLiteral("languagePairs")).toArray();
        for (const QJsonValue &value : pairs) {
            const QJsonArray pair = value.toArray();
            if (pair.size() == 2)
                info.languagePairs.append({pair.at(0).toString(), pair.at(1).toString()});
        }
        info.state = ModelInfo::State::Installed;
        info.compatibility = compatibilityFor(info.engine, info.format,
                                              info.minEngineVersion);
        return info;
    }

    if (const auto entry = m_catalog.entry(modelId)) {
        ModelInfo info;
        info.id = entry->id;
        info.engine = entry->engine;
        info.format = entry->format;
        info.displayName = entry->displayName;
        info.publisher = entry->publisher;
        info.license = entry->license;
        info.licenseUrl = entry->licenseUrl;
        info.homepage = entry->homepage;
        info.capabilities = entry->capabilities;
        info.languages = entry->languages;
        info.languagePairs = entry->languagePairs;
        info.minEngineVersion = entry->minEngineVersion;
        info.recommended = entry->recommended;
        for (const CatalogFile &file : entry->files)
            info.sizeBytes += file.size;
        info.state = m_downloads.contains(modelId) ? ModelInfo::State::Downloading
                                                   : ModelInfo::State::Available;
        if (m_failures.contains(modelId))
            info.state = ModelInfo::State::Failed;
        info.compatibility = compatibilityFor(info.engine, info.format,
                                              info.minEngineVersion);
        return info;
    }
    return std::nullopt;
}

QList<ModelInfo> AiModelManager::models(Capability capability) const
{
    ensureStore();
    QList<ModelInfo> result;
    QStringList seen;

    for (const CatalogEntry &entry : m_catalog.entries(capability)) {
        if (seen.contains(entry.id))
            continue;
        seen.append(entry.id);
        if (auto info = model(entry.id))
            result.append(*info);
    }

    for (auto it = m_installed.constBegin(); it != m_installed.constEnd(); ++it) {
        if (seen.contains(it.key()))
            continue;
        const QJsonArray capabilities =
            it->record.value(QStringLiteral("capabilities")).toArray();
        bool matches = false;
        for (const QJsonValue &value : capabilities) {
            if (const auto cap = capabilityFromId(value.toString()))
                matches = matches || *cap == capability;
        }
        if (!matches)
            continue;
        seen.append(it.key());
        if (auto info = model(it.key()))
            result.append(*info);
    }

    std::sort(result.begin(), result.end(),
              [](const ModelInfo &a, const ModelInfo &b) {
                  if (a.recommended != b.recommended)
                      return a.recommended;
                  return a.displayName < b.displayName;
              });
    return result;
}

QList<ModelInfo> AiModelManager::allModels() const
{
    ensureStore();
    QList<ModelInfo> result;
    for (const CatalogEntry &entry : m_catalog.allEntries()) {
        if (auto info = model(entry.id))
            result.append(*info);
    }
    for (auto it = m_installed.constBegin(); it != m_installed.constEnd(); ++it) {
        if (m_catalog.entry(it.key()))
            continue;
        if (auto info = model(it.key()))
            result.append(*info);
    }
    return result;
}

QString AiModelManager::compatibilityFor(const QString &engine, const QString &format,
                                         const QString &minVersion) const
{
    if (!m_registry)
        return QStringLiteral("needs_engine");
    const auto info = m_registry->engine(engine);
    if (!info || !info->installed)
        return QStringLiteral("needs_engine");
    if (!info->modelFormats.isEmpty() && !format.isEmpty()
        && !info->modelFormats.contains(format))
        return QStringLiteral("format_unknown");
    if (!versionAtLeast(info->version, minVersion))
        return QStringLiteral("engine_too_old");
    return QStringLiteral("ok");
}

bool AiModelManager::startDownload(const QString &modelId)
{
    if (m_downloads.contains(modelId))
        return false;
    const auto entry = m_catalog.entry(modelId);
    if (!entry || entry->files.isEmpty())
        return false;
    ensureStore();
    if (m_installed.contains(modelId))
        return false;

    qint64 total = 0;
    for (const CatalogFile &file : entry->files)
        total += file.size;

    const QString root = storeRoot();
    qint64 free = 0;
    if (m_freeSpace)
        free = m_freeSpace(root);
    else
        free = QStorageInfo(root).bytesAvailable();
    if (free >= 0 && double(total) * 1.1 > double(free)) {
        const QString errorId = QStringLiteral("insufficient_space");
        m_failures.insert(modelId, errorId);
        const QString message = QCoreApplication::translate(
            "Ai", "Not enough free space for this model (%1 needed).")
            .arg(sizeText(total));
        Q_EMIT downloadFinished(modelId, false, errorId, message);
        Q_EMIT modelsChanged();
        return false;
    }

    QDir().mkpath(root);
    if (!m_network)
        m_network = new QNetworkAccessManager(this);

    Download download;
    download.entry = *entry;
    download.total = total;
    for (const CatalogFile &file : entry->files)
        download.currentFile = file.name;
    m_downloads.insert(modelId, download);
    m_failures.remove(modelId);
    Q_EMIT modelsChanged();

    Download &state = m_downloads[modelId];
    const CatalogFile &file = entry->files.first();
    const QString directory =
        root + QLatin1Char('/') + entry->engine + QLatin1Char('/') + entry->id;
    QDir().mkpath(directory);
    auto *downloader = new AiModelDownloader(
        m_network, entry->allowedHosts, this);
    state.downloader = downloader;
    connect(downloader, &lightning::update::UpdateTransferBase::progress, this,
            [this, modelId](qint64 received, qint64) {
                auto it = m_downloads.find(modelId);
                if (it == m_downloads.end())
                    return;
                it->received = received;
                Q_EMIT downloadProgress(modelId, it->received, it->total);
            });
    connect(downloader, &lightning::update::UpdateTransferBase::finished, this,
            [this, modelId](bool ok, lightning::update::TransferError error,
                            const QString &message) {
                finishDownloadFile(modelId, ok, error, message);
            });
    const QString target = directory + QLatin1Char('/') + file.name;
    if (m_offlineBytes.contains(modelId)) {
        if (!m_offlinePaused)
            downloader->deliverForTest(QUrl(file.url), file.size,
                                       file.sha256.toLatin1(), target,
                                       m_offlineBytes.value(modelId));
        return true;
    }
    downloader->start(QUrl(file.url), file.size, file.sha256.toLatin1(), target);
    return true;
}

void AiModelManager::setOfflineBytesForTest(const QString &modelId,
                                            const QByteArray &bytes)
{
    m_offlineBytes.insert(modelId, bytes);
}

void AiModelManager::cancelDownload(const QString &modelId)
{
    auto it = m_downloads.find(modelId);
    if (it == m_downloads.end())
        return;
    QPointer<AiModelDownloader> downloader = it->downloader;
    if (downloader)
        downloader->cancel();
    if (m_downloads.contains(modelId)) {
        if (downloader)
            downloader->deleteLater();
        m_downloads.remove(modelId);
        Q_EMIT modelsChanged();
    }
}

void AiModelManager::finishDownloadFile(const QString &id, bool ok,
                                        lightning::update::TransferError error,
                                        const QString &message)
{
    auto it = m_downloads.find(id);
    if (it == m_downloads.end())
        return;

    if (!ok) {
        const QString errorId = [error] {
            switch (error) {
            case lightning::update::TransferError::Cancelled:
                return QStringLiteral("cancelled");
            case lightning::update::TransferError::ForeignHost:
                return QStringLiteral("foreign_host");
            case lightning::update::TransferError::SizeMismatch:
                return QStringLiteral("size_mismatch");
            case lightning::update::TransferError::HashMismatch:
                return QStringLiteral("hash_mismatch");
            case lightning::update::TransferError::FileError:
                return QStringLiteral("file_error");
            case lightning::update::TransferError::Stalled:
                return QStringLiteral("stalled");
            default:
                return QStringLiteral("network");
            }
        }();
        if (error != lightning::update::TransferError::Cancelled)
            m_failures.insert(id, errorId);
        if (it->downloader)
            it->downloader->deleteLater();
        m_downloads.remove(id);
        qCWarning(lightningAi) << "model download failed id=" << id
                               << "error=" << errorId;
        Q_EMIT downloadFinished(id, false, errorId, message);
        Q_EMIT modelsChanged();
        return;
    }

    ++it->fileIndex;
    if (it->fileIndex >= it->entry.files.size()) {
        finishDownload(id);
        return;
    }
    const CatalogFile &file = it->entry.files.at(it->fileIndex);
    it->currentFile = file.name;
    const QString directory = storeRoot() + QLatin1Char('/') + it->entry.engine
        + QLatin1Char('/') + id;
    it->downloader->start(QUrl(file.url), file.size, file.sha256.toLatin1(),
                          directory + QLatin1Char('/') + file.name);
}

void AiModelManager::finishDownload(const QString &id)
{
    auto it = m_downloads.find(id);
    if (it == m_downloads.end())
        return;
    const CatalogEntry entry = it->entry;
    if (it->downloader)
        it->downloader->deleteLater();
    m_downloads.remove(id);
    writeInstalledRecord(id, entry);
    m_storeScanned = false;
    ensureStore();
    Q_EMIT downloadFinished(id, true, QString(), QString());
    Q_EMIT modelsChanged();
}

void AiModelManager::writeInstalledRecord(const QString &id, const CatalogEntry &entry)
{
    QJsonObject record;
    record.insert(QStringLiteral("id"), entry.id);
    record.insert(QStringLiteral("engine"), entry.engine);
    record.insert(QStringLiteral("format"), entry.format);
    record.insert(QStringLiteral("displayName"), entry.displayName);
    record.insert(QStringLiteral("publisher"), entry.publisher);
    record.insert(QStringLiteral("license"), entry.license);
    record.insert(QStringLiteral("licenseUrl"), entry.licenseUrl);
    record.insert(QStringLiteral("homepage"), entry.homepage);
    record.insert(QStringLiteral("minEngineVersion"), entry.minEngineVersion);
    record.insert(QStringLiteral("recommended"), entry.recommended);
    QStringList capabilities;
    for (Capability capability : entry.capabilities)
        capabilities.append(capabilityId(capability));
    record.insert(QStringLiteral("capabilities"), QJsonArray::fromStringList(capabilities));
    record.insert(QStringLiteral("languages"), QJsonArray::fromStringList(entry.languages));
    QJsonArray pairs;
    for (const auto &pair : entry.languagePairs)
        pairs.append(QJsonArray{pair.first, pair.second});
    record.insert(QStringLiteral("languagePairs"), pairs);

    QJsonArray files;
    qint64 total = 0;
    for (const CatalogFile &file : entry.files) {
        QJsonObject fileObject;
        fileObject.insert(QStringLiteral("name"), file.name);
        fileObject.insert(QStringLiteral("size"), file.size);
        fileObject.insert(QStringLiteral("sha256"), file.sha256);
        files.append(fileObject);
        total += file.size;
    }
    record.insert(QStringLiteral("files"), files);
    record.insert(QStringLiteral("size"), total);

    const QString directory =
        storeRoot() + QLatin1Char('/') + entry.engine + QLatin1Char('/') + id;
    QFile file(directory + QStringLiteral("/model.json"));
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        file.write(QJsonDocument(record).toJson(QJsonDocument::Indented));
}

bool AiModelManager::remove(const QString &modelId)
{
    if (m_inUse && m_inUse(modelId))
        return false;
    ensureStore();
    auto it = m_installed.find(modelId);
    if (it == m_installed.end())
        return false;
    const QString path = it->path;
    m_installed.erase(it);
    if (!QDir(path).removeRecursively()) {
        m_storeScanned = false;
        ensureStore();
        return false;
    }

    for (Capability capability : {Capability::Transcription, Capability::Ocr,
                                  Capability::Translation, Capability::Dictation,
                                  Capability::Summarization}) {
        if (m_settings->model(capability) == modelId)
            m_settings->setModel(capability, QString());
        QStringList selected = m_settings->selectedModels(capability);
        if (selected.removeAll(modelId) > 0)
            m_settings->setSelectedModels(capability, selected);
    }
    Q_EMIT modelsChanged();
    return true;
}

QString AiModelManager::sniffFormat(const QString &path) const
{
    const QFileInfo info(path);
    if (info.isDir()) {
        const QDir dir(path);
        const QStringList bins = dir.entryList({QStringLiteral("*.bin")}, QDir::Files);
        const QStringList vocabs = dir.entryList({QStringLiteral("*.spm")}, QDir::Files);
        return !bins.isEmpty() && !vocabs.isEmpty() ? QStringLiteral("bergamot")
                                                    : QString();
    }
    if (info.suffix() == QLatin1String("traineddata"))
        return QStringLiteral("tessdata");

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray magic = file.read(12);
    if (magic.startsWith("lmgg"))
        return QStringLiteral("ggml-whisper");
    if (magic.startsWith("GGUF"))
        return QStringLiteral("gguf");
    if (magic.startsWith("MOCKMODEL"))
        return QStringLiteral("mock");
    return {};
}

QString AiModelManager::engineForFormat(const QString &format) const
{
    if (format == QLatin1String("ggml-whisper"))
        return QStringLiteral("whisper");
    if (format == QLatin1String("gguf"))
        return QStringLiteral("llama");
    if (format == QLatin1String("tessdata"))
        return QStringLiteral("tesseract");
    if (format == QLatin1String("bergamot"))
        return QStringLiteral("bergamot");
    if (format == QLatin1String("mock"))
        return QStringLiteral("mock");
    return {};
}

void AiModelManager::importModel(const QString &localPath, Capability capability)
{
    const QFileInfo info(localPath);
    if (!info.exists()) {
        Q_EMIT importFinished(QString(), false, QStringLiteral("source_unavailable"),
                              QCoreApplication::translate("Ai", "The file could not be read."));
        return;
    }
    const qint64 size = info.isDir() ? directorySize(localPath) : info.size();
    if (size <= 0 || size > kMaxImportBytes) {
        Q_EMIT importFinished(QString(), false,
                              size > kMaxImportBytes ? QStringLiteral("input_too_large")
                                                     : QStringLiteral("source_unavailable"),
                              QCoreApplication::translate("Ai", "The file could not be read."));
        return;
    }

    const QString format = sniffFormat(localPath);
    if (format.isEmpty()) {
        Q_EMIT importFinished(QString(), false,
                              QStringLiteral("model_incompatible"),
                              QCoreApplication::translate(
                                  "Ai", "This file format is not supported."));
        return;
    }

    if (m_registry)
        m_registry->refresh();
    QString engineId = engineForFormat(format);
    std::optional<EngineInfo> installed;
    if (m_registry)
        installed = m_registry->engine(engineId);
    if (!installed || !installed->installed) {
        Q_EMIT importFinished(QString(), false, QStringLiteral("runtime_missing"),
                              QCoreApplication::translate(
                                  "Ai", "This build of Lightning does not include the engine for this file."));
        return;
    }
    const EngineInfo engine = *m_registry->engine(engineId);

    const QString originalName = storedNameFor(localPath);
    const QString storeEngineDir = storeRoot() + QLatin1Char('/') + engineId;
    const QString tempDir = storeEngineDir + QStringLiteral("/.import-")
        + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QDir().mkpath(tempDir);

    QPointer<AiModelManager> self(this);
    QThreadPool::globalInstance()->start([self, localPath, tempDir, engineId,
                                         enginePath = engine.path, capability,
                                         format, originalName, size] {
        auto cleanup = [&tempDir] { QDir(tempDir).removeRecursively(); };

        QByteArray hash;
        QString storedName = originalName;
        QString copiedFile;
        if (QFileInfo(localPath).isDir()) {
            if (!copyRecursively(localPath, tempDir)) {
                cleanup();
                if (self) {
                    QMetaObject::invokeMethod(self, [self, originalName] {
                        if (self)
                            Q_EMIT self->importFinished(
                                originalName, false, QStringLiteral("file_error"),
                                QCoreApplication::translate("Ai", "The file could not be read."));
                    }, Qt::QueuedConnection);
                }
                return;
            }
            // The hash of a directory is its member hashes, in name order.
            QCryptographicHash directoryHash(QCryptographicHash::Sha256);
            QDirIterator it(localPath, QDir::Files, QDirIterator::Subdirectories);
            QStringList files;
            while (it.hasNext()) {
                it.next();
                files.append(it.filePath());
            }
            files.sort();
            for (const QString &file : files)
                directoryHash.addData(hashFile(file));
            hash = directoryHash.result();
        } else {
            QFile source(localPath);
            if (!source.open(QIODevice::ReadOnly)) {
                cleanup();
                return;
            }
            storedName = QFileInfo(localPath).fileName();
            copiedFile = tempDir + QLatin1Char('/') + storedName;
            QFile target(copiedFile);
            if (!target.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                cleanup();
                return;
            }
            QCryptographicHash fileHash(QCryptographicHash::Sha256);
            qint64 written = 0;
            while (!source.atEnd()) {
                const QByteArray chunk = source.read(64 * 1024);
                if (chunk.isEmpty())
                    break;
                written += chunk.size();
                if (written > kMaxImportBytes) {
                    cleanup();
                    return;
                }
                fileHash.addData(chunk);
                if (target.write(chunk) != chunk.size()) {
                    cleanup();
                    return;
                }
            }
            target.close();
            hash = fileHash.result();
        }

        const QString id = QStringLiteral("import-")
            + QString::fromLatin1(hash.toHex().left(12));
        const QString finalDir = QFileInfo(tempDir).absolutePath() + QLatin1Char('/') + id;
        QDir().mkpath(QFileInfo(finalDir).absolutePath());
        QDir(tempDir).removeRecursively();
        // Recreate under the id with the copied payload.
        if (QFileInfo(localPath).isDir()) {
            if (!copyRecursively(localPath, finalDir)) {
                QDir(finalDir).removeRecursively();
                return;
            }
            copiedFile = finalDir;
        } else {
            QDir().mkpath(finalDir);
            copiedFile = finalDir + QLatin1Char('/') + storedName;
            QFile source(localPath);
            if (!source.open(QIODevice::ReadOnly)) {
                QDir(finalDir).removeRecursively();
                return;
            }
            source.close();
            if (!QFile::copy(localPath, copiedFile)) {
                QDir(finalDir).removeRecursively();
                return;
            }
        }
        cleanup();

        if (!self)
            return;
        QMetaObject::invokeMethod(self, [self, id, finalDir, copiedFile, storedName,
                                         originalName, format, engineId, enginePath,
                                         capability, size, hash] {
            if (self)
                self->probeImport(engineId, enginePath, capability, format, id,
                                  finalDir, copiedFile, originalName, size, hash);
        }, Qt::QueuedConnection);
    });
}

void AiModelManager::probeImport(const QString &engineId, const QString &enginePath,
                                 Capability capability, const QString &format,
                                 const QString &id, const QString &dir,
                                 const QString &filePath, const QString &originalName,
                                 qint64 size, const QByteArray &hash)
{
    AiRuntime *runtime = m_runtimes
        ? m_runtimes->runtimeFor(engineId, enginePath)
        : nullptr;
    if (!runtime) {
        QDir(dir).removeRecursively();
        Q_EMIT importFinished(id, false, QStringLiteral("runtime_missing"), QString());
        return;
    }

    struct Pending
    {
        QMetaObject::Connection connection;
        quint64 requestId = 0;
        bool done = false;
    };
    auto pending = std::make_shared<Pending>();
    pending->connection = connect(
        runtime, &AiRuntime::probeFinished, this,
        [this, pending, engineId, capability, format, id, dir, filePath,
         originalName, size, hash](quint64 finishedId, bool ok,
                                   const QJsonObject &result) {
            if (pending->done)
                return;
            if (pending->requestId != 0 && finishedId != pending->requestId)
                return;
            pending->done = true;
            disconnect(pending->connection);
            if (!ok) {
                QDir(dir).removeRecursively();
                Q_EMIT importFinished(
                    id, false, QStringLiteral("model_incompatible"),
                    QCoreApplication::translate(
                        "Ai", "This model does not work with the installed engine."));
                return;
            }

            QStringList languages;
            const QJsonArray languageArray =
                result.value(QStringLiteral("languages")).toArray();
            for (const QJsonValue &value : languageArray)
                languages.append(value.toString());
            QList<QPair<QString, QString>> pairs;
            const QJsonArray pairArray =
                result.value(QStringLiteral("languagePairs")).toArray();
            for (const QJsonValue &value : pairArray) {
                const QJsonArray pair = value.toArray();
                if (pair.size() == 2)
                    pairs.append({pair.at(0).toString(), pair.at(1).toString()});
            }
            const QString reportedFormat =
                result.value(QStringLiteral("format")).toString();
            if (!persistImported(
                    engineId, id, QFileInfo(filePath).fileName(), size, hash,
                    originalName, reportedFormat.isEmpty() ? format : reportedFormat,
                    capability, languages, pairs,
                    m_registry && m_registry->engine(engineId)
                        ? m_registry->engine(engineId)->version : QString())) {
                return;
            }
            m_storeScanned = false;
            ensureStore();
            Q_EMIT importFinished(id, true, QString(), QString());
            Q_EMIT modelsChanged();
        });
    pending->requestId = runtime->probe(filePath, capability);
}

bool AiModelManager::persistImported(const QString &engine, const QString &id,
                                     const QString &storedName, qint64 size,
                                     const QByteArray &hash,
                                     const QString &originalName,
                                     const QString &format, Capability capability,
                                     const QStringList &languages,
                                     const QList<QPair<QString, QString>> &pairs,
                                     const QString &engineVersion)
{
    const QString dir = storeRoot() + QLatin1Char('/') + engine + QLatin1Char('/') + id;
    QJsonObject record;
    record.insert(QStringLiteral("id"), id);
    record.insert(QStringLiteral("engine"), engine);
    record.insert(QStringLiteral("format"), format);
    record.insert(QStringLiteral("displayName"), originalName);
    record.insert(QStringLiteral("publisher"), QString());
    record.insert(QStringLiteral("license"), QString());
    record.insert(QStringLiteral("imported"), true);
    record.insert(QStringLiteral("originalName"), QFileInfo(originalName).fileName());
    record.insert(QStringLiteral("size"), size);
    record.insert(QStringLiteral("sha256"), QString::fromLatin1(hash.toHex()));
    record.insert(QStringLiteral("engineVersion"), engineVersion);
    record.insert(QStringLiteral("capabilities"),
                  QJsonArray{capabilityId(capability)});
    record.insert(QStringLiteral("languages"), QJsonArray::fromStringList(languages));
    QJsonArray pairArray;
    for (const auto &pair : pairs)
        pairArray.append(QJsonArray{pair.first, pair.second});
    record.insert(QStringLiteral("languagePairs"), pairArray);

    if (format != QLatin1String("bergamot")) {
        QJsonObject file;
        file.insert(QStringLiteral("name"), QFileInfo(storedName).fileName());
        file.insert(QStringLiteral("size"), size);
        file.insert(QStringLiteral("sha256"), QString::fromLatin1(hash.toHex()));
        record.insert(QStringLiteral("files"), QJsonArray{file});
    } else {
        record.insert(QStringLiteral("files"), QJsonArray());
    }

    QFile file(dir + QStringLiteral("/model.json"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || file.write(QJsonDocument(record).toJson(QJsonDocument::Indented)) < 0) {
        QDir(dir).removeRecursively();
        Q_EMIT importFinished(id, false, QStringLiteral("file_error"), QString());
        return false;
    }
    return true;
}

void AiModelManager::setInUseChecker(std::function<bool(const QString &)> checker)
{
    m_inUse = std::move(checker);
}

void AiModelManager::setFreeSpaceFunctionForTest(
    std::function<qint64(const QString &)> freeSpace)
{
    m_freeSpace = std::move(freeSpace);
}

bool AiModelManager::isDownloading(const QString &modelId) const
{
    return m_downloads.contains(modelId);
}

} // namespace lightning::ai
