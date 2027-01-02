#include "ai/AiModelManager.h"

#include "ai/AiEngineRegistry.h"
#include "ai/AiLog.h"
#include "ai/AiModelDownloader.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"
#include "ai/runtimes/bergamot/BergamotFiles.h"
#include "storage/AppDataPaths.h"

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QMap>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QSaveFile>
#include <QStorageInfo>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <memory>

namespace lightning::ai {

namespace {

QString sizeText(qint64 bytes)
{
    if (bytes >= 1024LL * 1024 * 1024)
        return QStringLiteral("%1 GiB").arg(double(bytes) / (1024.0 * 1024 * 1024), 0, 'f', 1);
    if (bytes >= 1024LL * 1024)
        return QStringLiteral("%1 MiB").arg(double(bytes) / (1024.0 * 1024), 0, 'f', 1);
    return QStringLiteral("%1 KiB").arg(double(bytes) / 1024.0, 0, 'f', 1);
}

QString translationName(const ModelInfo &info)
{
    if (!info.capabilities.contains(Capability::Translation) || info.languagePairs.isEmpty())
        return info.displayName;
    const auto &pair = info.languagePairs.first();
    const auto languageName = [](const QString &code) {
        const QLocale locale(code);
        return locale.language() == QLocale::C
            ? code : QLocale::languageToString(locale.language());
    };
    return AiModelManager::tr("%1 to %2")
        .arg(languageName(pair.first), languageName(pair.second));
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

bool copyFileStreaming(const QString &from, const QString &to, qint64 *remaining,
                       QByteArray *fileHash, QString *errorId)
{
    QFile source(from);
    if (!source.open(QIODevice::ReadOnly)) {
        *errorId = QStringLiteral("file_error");
        return false;
    }
    if (!QDir().mkpath(QFileInfo(to).absolutePath())) {
        *errorId = QStringLiteral("file_error");
        return false;
    }
    QFile target(to);
    if (!target.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *errorId = QStringLiteral("file_error");
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!source.atEnd()) {
        const QByteArray chunk = source.read(64 * 1024);
        if (chunk.isEmpty() && source.error() != QFileDevice::NoError) {
            *errorId = QStringLiteral("file_error");
            return false;
        }
        if (chunk.isEmpty())
            break;
        if (chunk.size() > *remaining) {
            *errorId = QStringLiteral("input_too_large");
            return false;
        }
        *remaining -= chunk.size();
        hash.addData(chunk);
        if (target.write(chunk) != chunk.size()) {
            *errorId = QStringLiteral("file_error");
            return false;
        }
    }
    if (!target.flush()) {
        *errorId = QStringLiteral("file_error");
        return false;
    }
    if (fileHash)
        *fileHash = hash.result();
    return true;
}

bool writeBergamotConfig(const QString &directory, const bergamot::BergamotFiles &files)
{
    if (!files.missingFile().isEmpty())
        return false;
    const QStringList vocabs = files.vocabs();
    const QString precision = files.model.endsWith(QLatin1String(".alphas.bin"))
        ? QStringLiteral("int8shiftAlphaAll") : QStringLiteral("int8shiftAll");
    const QByteArray config = QStringLiteral(
        "relative-paths: true\n"
        "models: [%1]\n"
        "vocabs: [%2, %3]\n"
        "shortlist: [%4, false]\n"
        "beam-size: 1\n"
        "normalize: 1.0\n"
        "word-penalty: 0\n"
        "max-length-break: 128\n"
        "workspace: 128\n"
        "max-length-factor: 2.0\n"
        "skip-cost: true\n"
        "gemm-precision: %5\n")
        .arg(files.model, vocabs.at(0), vocabs.at(1), files.shortlist, precision).toUtf8();
    QSaveFile file(QDir(directory).filePath(QStringLiteral("config.yml")));
    return file.open(QIODevice::WriteOnly) && file.write(config) == config.size()
        && file.commit();
}

QString languageTag(const QString &text, bool allowLowercaseRegion)
{
    static const QRegularExpression tag(QStringLiteral(
        "\\A([a-zA-Z]{2,3})(?:-([a-zA-Z]{4}))?(?:-([a-zA-Z]{2}|[0-9]{3}))?\\z"));
    const auto match = tag.match(text);
    if (!match.hasMatch())
        return {};
    QString language = match.captured(1).toLower();
    if (QLocale::codeToLanguage(language) == QLocale::AnyLanguage)
        return {};
    QString script = match.captured(2).toLower();
    if (!script.isEmpty()) {
        script[0] = script[0].toUpper();
        language += QLatin1Char('-') + script;
    }
    const QString region = match.captured(3);
    if (!region.isEmpty()) {
        if (!allowLowercaseRegion && region != region.toUpper())
            return {};
        language += QLatin1Char('-') + region.toUpper();
    }
    return language;
}

QStringList languagesFromPairToken(QString token)
{
    token.replace(QLatin1Char('_'), QLatin1Char('-'));
    for (bool allowLowercaseRegion : {false, true}) {
        for (qsizetype split = 2; split < token.size() - 1; ++split) {
            const bool separated = token.at(split) == QLatin1Char('-')
                || token.at(split) == QLatin1Char('.');
            const QString source = languageTag(token.left(split), allowLowercaseRegion);
            const QString target = languageTag(token.mid(split + (separated ? 1 : 0)),
                                               allowLowercaseRegion);
            if (!source.isEmpty() && !target.isEmpty() && source != target)
                return {source, target};
        }
    }
    return {};
}

QStringList bergamotLanguages(const bergamot::BergamotFiles &bundle)
{
    for (const QString &name : {bundle.model, bundle.sharedVocab}) {
        const QStringList languages =
            languagesFromPairToken(name.section(QLatin1Char('.'), 1, 2));
        if (!languages.isEmpty())
            return languages;
        const QStringList compact =
            languagesFromPairToken(name.section(QLatin1Char('.'), 1, 1));
        if (!compact.isEmpty())
            return compact;
    }
    QString source = bundle.sourceVocab.section(QLatin1Char('.'), 1, 1);
    QString target = bundle.targetVocab.section(QLatin1Char('.'), 1, 1);
    source = languageTag(source.replace(QLatin1Char('_'), QLatin1Char('-')), true);
    target = languageTag(target.replace(QLatin1Char('_'), QLatin1Char('-')), true);
    if (!source.isEmpty() && !target.isEmpty() && source != target)
        return {source, target};
    return {};
}

struct BergamotImport
{
    QStringList languages;
    QByteArray hash;
    qint64 size = 0;
    QString errorId;
    QString message;
};

BergamotImport copyBergamotFolder(const QDir &source, const QDir &target, qint64 budget)
{
    QMap<QString, QString> paths;
    for (const QString &name : source.entryList(QDir::Files, QDir::Name)) {
        if (name.endsWith(QLatin1String(".gz"))) {
            const QString unpacked = name.chopped(3);
            if (!paths.contains(unpacked))
                paths.insert(unpacked, name);
        } else {
            paths.insert(name, name);
        }
    }
    const bergamot::BergamotFiles bundle(paths.keys());
    const QString missing = bundle.missingFile();
    if (!missing.isEmpty())
        return {{}, {}, 0, QStringLiteral("model_incompatible"),
                AiModelManager::tr("Missing file %1.").arg(missing)};
    const QStringList languages = bergamotLanguages(bundle);
    if (languages.isEmpty())
        return {{}, {}, 0, QStringLiteral("model_incompatible"),
                AiModelManager::tr("The file names do not identify a language pair.")};

    QStringList names{bundle.model, bundle.shortlist};
    names.append(bundle.vocabs());
    names.removeDuplicates();
    names.sort();
    qint64 remaining = budget;
    qint64 remainingInput = budget;
    QCryptographicHash directoryHash(QCryptographicHash::Sha256);
    for (const QString &name : names) {
        const QString original = paths.value(name);
        const QString from = source.filePath(original);
        const QString to = target.filePath(name);
        const qint64 inputSize = QFileInfo(from).size();
        if (inputSize <= 0)
            return {{}, {}, 0, QStringLiteral("file_error"),
                    AiModelManager::tr("Could not read %1.").arg(original)};
        if (inputSize > remainingInput)
            return {{}, {}, 0, QStringLiteral("input_too_large"), {}};
        remainingInput -= inputSize;
        QByteArray hash;
        if (original != name) {
            QFile archive(from);
            qint64 size = 0;
            using lightning::net::TransferError;
            const auto error = archive.open(QIODevice::ReadOnly)
                ? AiModelDownloader::unpackGzip(archive, to, remaining, std::nullopt, &size, &hash)
                : TransferError::FileError;
            if (error == TransferError::SizeExceeded)
                return {{}, {}, 0, QStringLiteral("input_too_large"), {}};
            if (error != TransferError::None)
                return {{}, {}, 0, QStringLiteral("model_incompatible"),
                        AiModelManager::tr("Could not unpack %1.").arg(original)};
            remaining -= size;
        } else {
            QString errorId;
            if (!copyFileStreaming(from, to, &remaining, &hash, &errorId))
                return {{}, {}, 0, errorId, {}};
        }
        directoryHash.addData(name.toUtf8());
        directoryHash.addData(QByteArrayView("\0", 1));
        directoryHash.addData(hash);
    }
    if (!writeBergamotConfig(target.absolutePath(), bundle))
        return {{}, {}, 0, QStringLiteral("file_error"), {}};
    return {languages, directoryHash.result(), budget - remaining, {}, {}};
}

QString sniffFileFormat(const QString &path)
{
    if (QFileInfo(path).suffix() == QLatin1String("traineddata"))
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

} // namespace

AiModelManager::AiModelManager(AiEngineRegistry *registry, AiSettings *settings,
                               AiRuntimeFactory *runtimes, QObject *parent)
    : QObject(parent)
    , m_registry(registry)
    , m_settings(settings)
    , m_runtimes(runtimes)
{
}

AiModelManager::~AiModelManager()
{
    const auto keys = m_imports.keys();
    for (const QString &stagingDir : keys)
        dropImport(stagingDir);
}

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
        // One whisper model does both, whichever it was imported for.
        if (info.imported && info.format == QLatin1String("ggml-whisper")) {
            for (const Capability cap : { Capability::Transcription, Capability::Dictation }) {
                if (!info.capabilities.contains(cap))
                    info.capabilities.append(cap);
            }
        }
        const QJsonArray pairs = record.value(QStringLiteral("languagePairs")).toArray();
        for (const QJsonValue &value : pairs) {
            const QJsonArray pair = value.toArray();
            if (pair.size() == 2)
                info.languagePairs.append({pair.at(0).toString(), pair.at(1).toString()});
        }
        info.displayName = translationName(info);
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
        info.displayName = translationName(info);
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

QString AiModelManager::modelDirectory(const QString &engine,
                                       const QString &id) const
{
    if (!isSafePathComponent(engine) || !isSafePathComponent(id))
        return {};
    const QString root = QDir(storeRoot()).absolutePath();
    const QString directory = QDir(root).filePath(engine + QLatin1Char('/') + id);
    if (directory != root && !directory.startsWith(root + QLatin1Char('/')))
        return {};
    return directory;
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
    qint64 installed = 0;
    qint64 peak = 0;
    for (const CatalogFile &file : entry->files) {
        total += file.size;
        installed += file.installedSize();
        peak = qMax(peak, installed + (file.gzip ? file.size : 0));
    }

    const QString root = storeRoot();
    qint64 free = 0;
    if (m_freeSpace)
        free = m_freeSpace(root);
    else
        free = QStorageInfo(root).bytesAvailable();
    if (free >= 0 && double(peak) * 1.1 > double(free)) {
        const QString errorId = QStringLiteral("insufficient_space");
        m_failures.insert(modelId, errorId);
        const QString message = QCoreApplication::translate(
            "Ai", "Not enough free space for this model (%1 needed).")
            .arg(sizeText(peak));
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
    m_downloads.insert(modelId, download);
    m_failures.remove(modelId);

    Download &state = m_downloads[modelId];
    const QString directory = modelDirectory(entry->engine, entry->id);
    if (directory.isEmpty()) {
        m_downloads.remove(modelId);
        Q_EMIT modelsChanged();
        Q_EMIT downloadFinished(modelId, false, QStringLiteral("file_error"),
                                tr("The downloaded file could not be written."));
        return false;
    }
    QDir().mkpath(directory);
    auto *downloader = new AiModelDownloader(
        m_network, entry->allowedHosts, this);
    state.downloader = downloader;
    connect(downloader, &lightning::net::HttpsTransfer::progress, this,
            [this, modelId](qint64 received, qint64) {
                auto it = m_downloads.find(modelId);
                if (it == m_downloads.end())
                    return;
                Q_EMIT downloadProgress(modelId, it->completed + received, it->total);
            });
    connect(downloader, &lightning::net::HttpsTransfer::finished, this,
            [this, modelId](bool ok, lightning::net::TransferError error,
                            const QString &message) {
                finishDownloadFile(modelId, ok, error, message);
            });
    Q_EMIT modelsChanged();
    const auto current = m_downloads.constFind(modelId);
    if (current != m_downloads.constEnd() && current->downloader == downloader)
        startDownloadFile(modelId);
    return true;
}

void AiModelManager::startDownloadFile(const QString &id)
{
    const auto state = m_downloads.constFind(id);
    if (state == m_downloads.constEnd())
        return;
    const QString directory = modelDirectory(state->entry.engine, id);
    if (directory.isEmpty()) {
        finishDownloadFile(id, false, lightning::net::TransferError::FileError, {});
        return;
    }
    const CatalogFile file = state->entry.files.at(state->fileIndex);
    const QString target = directory + QLatin1Char('/') + file.name;
    const auto offline = m_offlineFiles.constFind(id);
    if (offline == m_offlineFiles.constEnd()) {
        state->downloader->start(file, target);
    } else if (m_offlinePaused) {
        state->downloader->setTargetForTest(target);
    } else {
        const auto bytes = state->fileIndex < offline->size()
            ? std::optional<QByteArray>(offline->at(state->fileIndex)) : std::nullopt;
        state->downloader->deliverForTest(QUrl(file.url), file.size, file.sha256.toLatin1(),
                                          target, bytes, file.gzip);
    }
}

void AiModelManager::setOfflineBytesForTest(const QString &modelId,
                                            const QByteArray &bytes)
{
    setOfflineFilesForTest(modelId, {bytes});
}

void AiModelManager::setOfflineFilesForTest(const QString &modelId,
                                           const QList<QByteArray> &files)
{
    m_offlineFiles.insert(modelId, files);
}

void AiModelManager::cancelDownload(const QString &modelId)
{
    auto it = m_downloads.find(modelId);
    if (it == m_downloads.end())
        return;
    QPointer<AiModelDownloader> downloader = it->downloader;
    if (downloader)
        downloader->cancel();
    it = m_downloads.find(modelId);
    if (it != m_downloads.end() && it->downloader == downloader) {
        if (downloader)
            downloader->deleteLater();
        m_downloads.remove(modelId);
        Q_EMIT modelsChanged();
    }
}

void AiModelManager::finishDownloadFile(const QString &id, bool ok,
                                        lightning::net::TransferError error,
                                        const QString &message)
{
    auto it = m_downloads.find(id);
    if (it == m_downloads.end())
        return;

    if (!ok) {
        const QString errorId = [error] {
            switch (error) {
            case lightning::net::TransferError::Cancelled:
                return QStringLiteral("cancelled");
            case lightning::net::TransferError::ForeignHost:
                return QStringLiteral("foreign_host");
            case lightning::net::TransferError::SizeMismatch:
            case lightning::net::TransferError::SizeExceeded:
                return QStringLiteral("size_mismatch");
            case lightning::net::TransferError::HashMismatch:
                return QStringLiteral("hash_mismatch");
            case lightning::net::TransferError::FileError:
                return QStringLiteral("file_error");
            case lightning::net::TransferError::Stalled:
                return QStringLiteral("stalled");
            default:
                return QStringLiteral("network");
            }
        }();
        if (error != lightning::net::TransferError::Cancelled)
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

    it->completed += it->entry.files.at(it->fileIndex).size;
    ++it->fileIndex;
    if (it->fileIndex >= it->entry.files.size()) {
        finishDownload(id);
        return;
    }
    startDownloadFile(id);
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

    if (!writeInstalledRecord(id, entry)) {
        const QString directory = modelDirectory(entry.engine, id);
        if (!directory.isEmpty())
            QDir(directory).removeRecursively();
        m_storeScanned = false;
        ensureStore();
        Q_EMIT downloadFinished(id, false, QStringLiteral("file_error"),
                                tr("The downloaded file could not be written."));
        Q_EMIT modelsChanged();
        return;
    }
    m_storeScanned = false;
    ensureStore();
    Q_EMIT downloadFinished(id, true, QString(), QString());
    Q_EMIT modelsChanged();
}

bool AiModelManager::writeInstalledRecord(const QString &id, const CatalogEntry &entry)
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
        fileObject.insert(QStringLiteral("size"), file.installedSize());
        fileObject.insert(QStringLiteral("sha256"), file.installedSha256());
        files.append(fileObject);
        total += file.installedSize();
    }
    record.insert(QStringLiteral("files"), files);
    record.insert(QStringLiteral("size"), total);

    const QString directory = modelDirectory(entry.engine, id);
    if (directory.isEmpty())
        return false;
    if (entry.format == QLatin1String("bergamot")) {
        QStringList names;
        for (const CatalogFile &file : entry.files)
            names.append(file.name);
        if (!writeBergamotConfig(directory, bergamot::BergamotFiles(names)))
            return false;
    }
    return writeMetadataFile(directory + QStringLiteral("/model.json"), record);
}

bool AiModelManager::writeMetadataFile(const QString &path,
                                       const QJsonObject &record) const
{
    if (m_metadataWriteFailure)
        return false;
    const QString part = path + QStringLiteral(".part");
    QFile file(part);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const QByteArray bytes = QJsonDocument(record).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size()) {
        file.close();
        QFile::remove(part);
        return false;
    }
    file.close();
    QFile::remove(path);
    if (!QFile::rename(part, path)) {
        QFile::remove(part);
        return false;
    }
    return true;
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
    const QString root = QDir(storeRoot()).absolutePath();
    const QString canonicalRoot = QFileInfo(root).canonicalFilePath();
    const QString canonicalPath = QFileInfo(path).canonicalFilePath();
    if (canonicalRoot.isEmpty() || canonicalPath.isEmpty()
        || !canonicalPath.startsWith(canonicalRoot + QLatin1Char('/')))
        return false;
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
    const QFileInfo sourceInfo(localPath);
    if (!sourceInfo.exists()) {
        Q_EMIT importFinished(QString(), false, QStringLiteral("source_unavailable"),
                              tr("The file could not be read."), capability);
        return;
    }
    const bool folder = sourceInfo.isDir();
    const qint64 sourceSize = folder ? 0 : sourceInfo.size();
    if (!folder && sourceSize <= 0) {
        Q_EMIT importFinished(QString(), false, QStringLiteral("source_unavailable"),
                              tr("The file could not be read."), capability);
        return;
    }
    if (sourceSize > m_maxImportBytes) {
        Q_EMIT importFinished(QString(), false, QStringLiteral("input_too_large"),
                              tr("This is too large to process locally."), capability);
        return;
    }

    const QString stagingDir = storeRoot() + QStringLiteral("/staging-")
        + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!QDir().mkpath(stagingDir)) {
        Q_EMIT importFinished(QString(), false, QStringLiteral("file_error"),
                              tr("The file could not be read."), capability);
        return;
    }
    ImportOperation operation;
    operation.stagingDir = stagingDir;
    operation.capability = capability;
    m_imports.insert(stagingDir, operation);

    const QString originalName = sourceInfo.fileName();
    const QString storedName = originalName.isEmpty()
        ? QStringLiteral("model") : originalName;
    const qint64 budget = m_maxImportBytes;
    const auto gate = m_importGate;

    QPointer<AiModelManager> self(this);
    QThreadPool::globalInstance()->start([self, localPath, stagingDir, storedName,
                                         originalName, folder, budget,
                                         capability, gate] {
        const QString payload = folder
            ? stagingDir : stagingDir + QLatin1Char('/') + storedName;
        qint64 size = 0;
        QByteArray hash;
        QStringList languages;
        QString errorId;
        QString message;
        if (folder) {
            const auto imported = copyBergamotFolder(QDir(localPath), QDir(payload), budget);
            languages = imported.languages;
            hash = imported.hash;
            size = imported.size;
            errorId = imported.errorId;
            message = imported.message;
        } else {
            qint64 remaining = budget;
            copyFileStreaming(localPath, payload, &remaining, &hash, &errorId);
            size = budget - remaining;
        }
        if (!errorId.isEmpty()) {
            if (message.isEmpty()) {
                message = errorId == QLatin1String("input_too_large")
                    ? tr("This is too large to process locally.")
                    : tr("The file could not be read.");
            }
            if (self) {
                QMetaObject::invokeMethod(self, [self, stagingDir, errorId, message] {
                    if (self && self->m_imports.contains(stagingDir))
                        self->failImport(QString(), stagingDir, errorId, message);
                    else
                        QDir(stagingDir).removeRecursively();
                }, Qt::QueuedConnection);
            } else {
                QDir(stagingDir).removeRecursively();
            }
            return;
        }

        const QString format = folder ? QStringLiteral("bergamot") : sniffFileFormat(payload);

        if (gate)
            gate();

        if (!self) {
            QDir(stagingDir).removeRecursively();
            return;
        }
        QMetaObject::invokeMethod(self, [self, stagingDir, payload, languages,
                                         originalName, format, capability, hash, size] {
            if (!self)
                return;
            const auto operation = self->m_imports.constFind(stagingDir);
            if (operation == self->m_imports.constEnd()) {
                QDir(stagingDir).removeRecursively();
                return;
            }
            if (format.isEmpty()) {
                self->failImport(QString(), stagingDir,
                                 QStringLiteral("model_incompatible"),
                                 QCoreApplication::translate(
                                     "Ai", "This file format is not supported."));
                return;
            }
            const QString id = QStringLiteral("import-")
                + QString::fromLatin1(hash.toHex().left(12));
            if (auto op = self->m_imports.find(stagingDir);
                op != self->m_imports.end())
                op->id = id;
            const QString engineId = self->engineForFormat(format);
            if (engineId.isEmpty()) {
                self->failImport(id, stagingDir, QStringLiteral("runtime_missing"),
                                 QCoreApplication::translate(
                                     "Ai", "This build of Lightning does not include the engine for this file."));
                return;
            }
            const QString finalDir = self->storeRoot() + QLatin1Char('/') + engineId
                + QLatin1Char('/') + id;
            if (QDir(finalDir).exists()) {
                self->dropImport(stagingDir);
                Q_EMIT self->importFinished(id, true, QString(), QString(), capability);
                return;
            }
            if (self->m_registry)
                self->m_registry->refresh();
            const auto installed = self->m_registry
                ? self->m_registry->engine(engineId) : std::nullopt;
            if (!installed || !installed->installed) {
                self->failImport(id, stagingDir, QStringLiteral("runtime_missing"),
                                 QCoreApplication::translate(
                                     "Ai", "This build of Lightning does not include the engine for this file."));
                return;
            }
            if (self->m_importAllowed && !self->m_importAllowed(capability)) {
                self->failImport(id, stagingDir,
                                 QStringLiteral("feature_disabled"), QString());
                return;
            }
            if (!languages.isEmpty()) {
                const QJsonObject metadata{
                    {QStringLiteral("id"), id},
                    {QStringLiteral("languages"), QJsonArray::fromStringList(languages)},
                    {QStringLiteral("languagePairs"),
                     QJsonArray{QJsonArray{languages.at(0), languages.at(1)}}},
                };
                if (!self->writeMetadataFile(stagingDir + QStringLiteral("/model.json"), metadata)) {
                    self->failImport(id, stagingDir, QStringLiteral("file_error"),
                                     tr("The model could not be saved."));
                    return;
                }
            }
            self->probeImportWhenVerified(engineId, installed->path, capability,
                                          format, id, stagingDir, payload,
                                          originalName, size, hash);
        }, Qt::QueuedConnection);
    });
}

void AiModelManager::failImport(const QString &id, const QString &stagingDir,
                                const QString &errorId, const QString &message)
{
    const auto it = m_imports.constFind(stagingDir);
    const Capability capability = it == m_imports.constEnd()
        ? Capability::Transcription : it->capability;
    dropImport(stagingDir);
    Q_EMIT importFinished(id, false, errorId, message, capability);
    Q_EMIT modelsChanged();
}

void AiModelManager::dropImport(const QString &stagingDir)
{
    const auto it = m_imports.find(stagingDir);
    if (it != m_imports.end()) {
        if (it->probeConnection)
            disconnect(it->probeConnection);
        if (it->runtimeConnection)
            disconnect(it->runtimeConnection);
        m_imports.erase(it);
    }
    QDir(stagingDir).removeRecursively();
}

void AiModelManager::cancelImport(const QString &stagingDir,
                                  const QString &errorId, bool notify)
{
    const auto it = m_imports.constFind(stagingDir);
    if (it == m_imports.constEnd())
        return;
    const QString id = it->id;
    const Capability capability = it->capability;
    dropImport(stagingDir);
    if (notify) {
        Q_EMIT importFinished(id, false, errorId, QString(), capability);
        Q_EMIT modelsChanged();
    }
}

void AiModelManager::invalidateDisabledImports()
{
    const auto keys = m_imports.keys();
    for (const QString &stagingDir : keys) {
        const auto it = m_imports.constFind(stagingDir);
        if (it == m_imports.constEnd())
            continue;
        if (m_importAllowed && !m_importAllowed(it->capability))
            cancelImport(stagingDir, QStringLiteral("feature_disabled"), true);
    }
}

void AiModelManager::probeImportWhenVerified(
    const QString &engineId, const QString &enginePath, Capability capability,
    const QString &format, const QString &id, const QString &dir,
    const QString &filePath, const QString &originalName, qint64 size,
    const QByteArray &hash)
{
    if (!m_registry) {
        failImport(id, dir, QStringLiteral("runtime_missing"), QString());
        return;
    }
    if (!m_imports.contains(dir)) {
        QDir(dir).removeRecursively();
        return;
    }
    QPointer<AiModelManager> self(this);
    m_registry->ensureHello(
        engineId,
        [self, engineId, enginePath, capability, format, id, dir, filePath,
         originalName, size, hash](const EngineInfo &answer) {
            if (!self) {
                QDir(dir).removeRecursively();
                return;
            }
            if (!self->m_imports.contains(dir)) {
                QDir(dir).removeRecursively();
                return;
            }
            if (!answer.verified || !answer.capabilities.contains(capability)) {
                self->failImport(id, dir, QStringLiteral("runtime_missing"),
                                 QString());
                return;
            }
            if (!answer.modelFormats.isEmpty()
                && !answer.modelFormats.contains(format)) {
                self->failImport(id, dir,
                                 QStringLiteral("model_incompatible"), QString());
                return;
            }
            const auto current = self->m_registry->engine(engineId);
            if (!current || !current->verified || current->path != enginePath
                || answer.path != enginePath) {
                self->failImport(id, dir, QStringLiteral("runtime_missing"),
                                 QString());
                return;
            }
            if (self->m_importAllowed && !self->m_importAllowed(capability)) {
                self->failImport(id, dir, QStringLiteral("feature_disabled"),
                                 QString());
                return;
            }
            self->probeImport(engineId, enginePath, capability, format, id, dir,
                              filePath, originalName, size, hash);
        });
}

void AiModelManager::probeImport(const QString &engineId, const QString &enginePath,
                                 Capability capability, const QString &format,
                                 const QString &id, const QString &dir,
                                 const QString &filePath, const QString &originalName,
                                 qint64 size, const QByteArray &hash)
{
    if (!m_imports.contains(dir)) {
        QDir(dir).removeRecursively();
        return;
    }
    AiRuntime *runtime = m_runtimes
        ? m_runtimes->runtimeFor(engineId, enginePath)
        : nullptr;
    if (!runtime) {
        failImport(id, dir, QStringLiteral("runtime_missing"), QString());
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
        [this, pending, engineId, enginePath, capability, format, id, dir, filePath,
         originalName, size, hash](quint64 finishedId, bool ok,
                                   const QJsonObject &result) {
            if (pending->done)
                return;
            if (pending->requestId != 0 && finishedId != pending->requestId)
                return;
            pending->done = true;
            disconnect(pending->connection);
            if (!m_imports.contains(dir)) {
                QDir(dir).removeRecursively();
                return;
            }
            if (m_importAllowed && !m_importAllowed(capability)) {
                cancelImport(dir, QStringLiteral("feature_disabled"), true);
                return;
            }
            const auto current = m_registry ? m_registry->engine(engineId)
                                            : std::nullopt;
            if (!current || !current->verified || current->path != enginePath) {
                cancelImport(dir, QStringLiteral("runtime_missing"), true);
                return;
            }
            if (!ok) {
                failImport(id, dir, QStringLiteral("model_incompatible"),
                           tr("This model does not work with the installed engine."));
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
            finishImportSuccess(
                engineId, id, dir,
                format == QLatin1String("bergamot")
                    ? dir : filePath,
                QFileInfo(filePath).fileName(), size, hash, originalName,
                reportedFormat.isEmpty() ? format : reportedFormat, capability,
                languages, pairs,
                m_registry && m_registry->engine(engineId)
                    ? m_registry->engine(engineId)->version : QString());
        });
    auto op = m_imports.find(dir);
    if (op == m_imports.end()) {
        QDir(dir).removeRecursively();
        return;
    }
    op->probeConnection = pending->connection;
    op->runtime = runtime;
    op->probeStarted = true;
    op->runtimeConnection = connect(runtime, &QObject::destroyed, this,
                                    [this, dir] {
                                        cancelImport(
                                            dir,
                                            QStringLiteral("runtime_crashed"),
                                            true);
                                    });
    const quint64 requestId = runtime->probe(filePath, capability);
    pending->requestId = requestId;
    op = m_imports.find(dir);
    if (op != m_imports.end())
        op->probeRequest = requestId;
    if (m_probeTimeoutMs > 0) {
        QTimer::singleShot(m_probeTimeoutMs, this, [this, dir] {
            const auto it = m_imports.constFind(dir);
            if (it == m_imports.constEnd() || !it->probeStarted)
                return;
            cancelImport(dir, QStringLiteral("timeout"), true);
        });
    }
}

void AiModelManager::finishImportSuccess(
    const QString &engine, const QString &id, const QString &stagingDir,
    const QString &payloadPath, const QString &storedName, qint64 size,
    const QByteArray &hash, const QString &originalName, const QString &format,
    Capability capability, const QStringList &languages,
    const QList<QPair<QString, QString>> &pairs, const QString &engineVersion)
{
    Q_UNUSED(payloadPath);
    const QString finalDir = modelDirectory(engine, id);
    if (finalDir.isEmpty()) {
        dropImport(stagingDir);
        Q_EMIT importFinished(id, false, QStringLiteral("file_error"),
                              tr("The model could not be saved."), capability);
        Q_EMIT modelsChanged();
        return;
    }
    if (QDir(finalDir).exists()) {
        dropImport(stagingDir);
        Q_EMIT importFinished(id, true, QString(), QString(), capability);
        return;
    }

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
    record.insert(QStringLiteral("capabilities"), QJsonArray{capabilityId(capability)});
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

    if (!writeMetadataFile(stagingDir + QStringLiteral("/model.json"), record)) {
        dropImport(stagingDir);
        Q_EMIT importFinished(id, false, QStringLiteral("file_error"),
                              tr("The model could not be saved."), capability);
        Q_EMIT modelsChanged();
        return;
    }

    QDir().mkpath(QFileInfo(finalDir).absolutePath());
    if (!QDir().rename(stagingDir, finalDir)) {
        if (QDir(finalDir).exists()) {
            dropImport(stagingDir);
            Q_EMIT importFinished(id, true, QString(), QString(), capability);
            return;
        }
        dropImport(stagingDir);
        Q_EMIT importFinished(id, false, QStringLiteral("file_error"),
                              tr("The model could not be saved."), capability);
        Q_EMIT modelsChanged();
        return;
    }
    dropImport(stagingDir);
    m_storeScanned = false;
    ensureStore();
    Q_EMIT importFinished(id, true, QString(), QString(), capability);
    Q_EMIT modelsChanged();
}

void AiModelManager::setInUseChecker(std::function<bool(const QString &)> checker)
{
    m_inUse = std::move(checker);
}

void AiModelManager::setImportAllowed(std::function<bool(Capability)> allowed)
{
    m_importAllowed = std::move(allowed);
}

void AiModelManager::setFreeSpaceFunctionForTest(
    std::function<qint64(const QString &)> freeSpace)
{
    m_freeSpace = std::move(freeSpace);
}

void AiModelManager::writePartialForTest(const QString &modelId,
                                         const QByteArray &bytes)
{
    const auto it = m_downloads.constFind(modelId);
    if (it != m_downloads.constEnd() && it->downloader)
        it->downloader->writePartialForTest(bytes);
}

bool AiModelManager::isDownloading(const QString &modelId) const
{
    return m_downloads.contains(modelId);
}

} // namespace lightning::ai
