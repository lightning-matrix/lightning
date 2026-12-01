#pragma once

#include "ai/AiCatalog.h"
#include "ai/AiTypes.h"
#include "update/UpdateDownloader.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

class QNetworkAccessManager;

namespace lightning::ai {

class AiEngineRegistry;
class AiModelDownloader;
class AiRuntime;
class AiRuntimeFactory;
class AiSettings;

struct ModelInfo
{
    QString id;
    QString engine;
    QString format;
    QString displayName;
    QString publisher;
    QString license;
    QString licenseUrl;
    QString homepage;
    QList<Capability> capabilities;
    qint64 sizeBytes = 0;
    QStringList languages;
    QList<QPair<QString, QString>> languagePairs;
    QString minEngineVersion;
    bool imported = false;
    bool recommended = false;
    enum class State { Available, Downloading, Installed, Failed } state = State::Available;
    QString compatibility;
};

class AiModelManager : public QObject
{
    Q_OBJECT

public:
    AiModelManager(AiEngineRegistry *registry, AiSettings *settings,
                   AiRuntimeFactory *runtimes, QObject *parent = nullptr);
    ~AiModelManager() override;

    QList<ModelInfo> models(Capability capability) const;
    QList<ModelInfo> allModels() const;

    bool startDownload(const QString &modelId);
    void cancelDownload(const QString &modelId);
    bool remove(const QString &modelId);
    void importModel(const QString &localPath, Capability capability);
    QString modelPath(const QString &modelId) const;
    std::optional<ModelInfo> model(const QString &modelId) const;
    QString storeRoot() const;
    const AiCatalog &catalog() const { return m_catalog; }
    bool isDownloading(const QString &modelId) const;

    void setInUseChecker(std::function<bool(const QString &)> checker);
    void setFreeSpaceFunctionForTest(std::function<qint64(const QString &)> freeSpace);
    void setOfflineBytesForTest(const QString &modelId, const QByteArray &bytes);
    void setOfflinePausedForTest(bool paused) { m_offlinePaused = paused; }
    void rescan();

signals:
    void modelsChanged();
    void downloadProgress(const QString &id, qint64 received, qint64 total);
    void downloadFinished(const QString &id, bool ok, const QString &errorId,
                          const QString &message);
    void importFinished(const QString &id, bool ok, const QString &errorId,
                        const QString &message);

private:
    struct Installed
    {
        QJsonObject record;
        QString path;
        QString engine;
    };

    struct Download
    {
        QString currentFile;
        int fileIndex = 0;
        qint64 received = 0;
        qint64 total = 0;
        AiModelDownloader *downloader = nullptr;
        CatalogEntry entry;
    };

    void ensureStore() const;
    void finishDownloadFile(const QString &id, bool ok,
                            lightning::update::TransferError error,
                            const QString &message);
    void finishDownload(const QString &id);
    void writeInstalledRecord(const QString &id, const CatalogEntry &entry);
    bool persistImported(const QString &engine, const QString &id,
                         const QString &storedName, qint64 size,
                         const QByteArray &hash, const QString &originalName,
                         const QString &format, Capability capability,
                         const QStringList &languages,
                         const QList<QPair<QString, QString>> &pairs,
                         const QString &engineVersion);
    QString compatibilityFor(const QString &engine, const QString &format,
                             const QString &minVersion) const;
    QString sniffFormat(const QString &path) const;
    QString engineForFormat(const QString &format) const;
    void probeImport(const QString &engineId, const QString &enginePath,
                     Capability capability, const QString &format,
                     const QString &id, const QString &dir,
                     const QString &filePath, const QString &originalName,
                     qint64 size, const QByteArray &hash);

    AiEngineRegistry *m_registry = nullptr;
    AiSettings *m_settings = nullptr;
    AiRuntimeFactory *m_runtimes = nullptr;
    QNetworkAccessManager *m_network = nullptr;
    AiCatalog m_catalog;
    mutable QHash<QString, Installed> m_installed;
    mutable bool m_storeScanned = false;
    mutable QString m_storeRoot;
    QHash<QString, Download> m_downloads;
    QHash<QString, QString> m_failures;
    std::function<bool(const QString &)> m_inUse;
    std::function<qint64(const QString &)> m_freeSpace;
    QHash<QString, QByteArray> m_offlineBytes;
    bool m_offlinePaused = false;
};

} // namespace lightning::ai
