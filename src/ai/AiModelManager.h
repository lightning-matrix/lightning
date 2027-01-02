#pragma once

#include "ai/AiCatalog.h"
#include "ai/AiTypes.h"
#include "net/HttpsTransfer.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <utility>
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
    void setImportAllowed(std::function<bool(Capability)> allowed);
    void setProbeTimeoutForTest(int milliseconds) { m_probeTimeoutMs = milliseconds; }
    void invalidateDisabledImports();
    void setImportGateForTest(std::function<void()> gate)
    {
        m_importGate = std::move(gate);
    }
    void setFreeSpaceFunctionForTest(std::function<qint64(const QString &)> freeSpace);
    void setOfflineBytesForTest(const QString &modelId, const QByteArray &bytes);
    void setOfflineFilesForTest(const QString &modelId, const QList<QByteArray> &files);
    void setOfflinePausedForTest(bool paused) { m_offlinePaused = paused; }
    void writePartialForTest(const QString &modelId, const QByteArray &bytes);
    void setMaxImportBytesForTest(qint64 bytes) { m_maxImportBytes = bytes; }
    void setMetadataWriteFailureForTest(bool fail) { m_metadataWriteFailure = fail; }
    void rescan();

signals:
    void modelsChanged();
    void downloadProgress(const QString &id, qint64 received, qint64 total);
    void downloadFinished(const QString &id, bool ok, const QString &errorId,
                          const QString &message);
    void importFinished(const QString &id, bool ok, const QString &errorId,
                        const QString &message,
                        lightning::ai::Capability capability);

private:
    struct Installed
    {
        QJsonObject record;
        QString path;
        QString engine;
    };

    struct Download
    {
        int fileIndex = 0;
        qint64 completed = 0;
        qint64 total = 0;
        AiModelDownloader *downloader = nullptr;
        CatalogEntry entry;
    };

    void ensureStore() const;
    void startDownloadFile(const QString &id);
    void finishDownloadFile(const QString &id, bool ok,
                            lightning::net::TransferError error,
                            const QString &message);
    void finishDownload(const QString &id);
    bool writeInstalledRecord(const QString &id, const CatalogEntry &entry);
    bool writeMetadataFile(const QString &path, const QJsonObject &record) const;
    void finishImportSuccess(const QString &engine, const QString &id,
                             const QString &stagingDir, const QString &payloadPath,
                             const QString &storedName, qint64 size,
                             const QByteArray &hash, const QString &originalName,
                             const QString &format, Capability capability,
                             const QStringList &languages,
                             const QList<QPair<QString, QString>> &pairs,
                             const QString &engineVersion);
    void failImport(const QString &id, const QString &stagingDir,
                    const QString &errorId, const QString &message);
    void cancelImport(const QString &stagingDir, const QString &errorId,
                      bool notify);
    void dropImport(const QString &stagingDir);
    QString compatibilityFor(const QString &engine, const QString &format,
                             const QString &minVersion) const;
    QString modelDirectory(const QString &engine, const QString &id) const;
    QString engineForFormat(const QString &format) const;
    void probeImportWhenVerified(const QString &engineId,
                                 const QString &enginePath,
                                 Capability capability, const QString &format,
                                 const QString &id, const QString &dir,
                                 const QString &filePath,
                                 const QString &originalName, qint64 size,
                                 const QByteArray &hash);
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
    std::function<bool(Capability)> m_importAllowed;
    std::function<void()> m_importGate;
    struct ImportOperation
    {
        QString stagingDir;
        Capability capability = Capability::Transcription;
        QString id;
        QMetaObject::Connection probeConnection;
        QMetaObject::Connection runtimeConnection;
        AiRuntime *runtime = nullptr;
        quint64 probeRequest = 0;
        bool probeStarted = false;
    };
    QHash<QString, ImportOperation> m_imports;
    int m_probeTimeoutMs = 120'000;
    std::function<qint64(const QString &)> m_freeSpace;
    QHash<QString, QList<QByteArray>> m_offlineFiles;
    bool m_offlinePaused = false;
    qint64 m_maxImportBytes = 8LL * 1024 * 1024 * 1024;
    bool m_metadataWriteFailure = false;
};

} // namespace lightning::ai
