#pragma once

#include "backup/ArchiveCoverage.h"
#include "backup/ArchiveHistorySink.h"
#include "backup/ArchiveMediaSink.h"
#include "backup/BackupFile.h"

#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantList>

#include <atomic>
#include <functional>

class MatrixClient;

// Coordinates one archive export per account (and one expensive archive
// operation per process): walk pages stream into the history sink, media is
// fetched under budget only, and the encrypted file is published over the
// target only after the writer finished and flushed.
class ArchiveExportController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString phase READ phase NOTIFY stateChanged)
    Q_PROPERTY(QString progressText READ progressText NOTIFY stateChanged)
    Q_PROPERTY(QString resultMessage READ resultMessage NOTIFY stateChanged)
    Q_PROPERTY(bool resultOk READ resultOk NOTIFY stateChanged)
    Q_PROPERTY(int mediaOmitted READ mediaOmitted NOTIFY stateChanged)
    Q_PROPERTY(int mediaFailed READ mediaFailed NOTIFY stateChanged)
    Q_PROPERTY(int roomsCompleted READ roomsCompleted NOTIFY stateChanged)
    Q_PROPERTY(bool coverageComplete READ coverageComplete NOTIFY stateChanged)

public:
    struct RoomScope {
        QString roomId;
        QString name;
    };

    struct ExportRequest {
        QString accountId;
        quint64 generation = 0;
        QList<RoomScope> rooms;
        int rangeMode = 1;
        qint64 limit = 0;
        qint64 fromMs = 0;
        qint64 toMs = 0;
        bool includeMedia = false;
        qint64 mediaBudgetBytes = archivebackup::kDefaultMediaBudgetBytes;
        QString targetPath;
        bool overwriteConsent = false;
        backup::TargetSnapshot expectedTarget;
        bool expectedTargetSet = false;
        QString passphrase;
        QString archiveId;
        QByteArray settingsDocument;
    };

    explicit ArchiveExportController(QObject *parent = nullptr);
    ~ArchiveExportController() override;

    void setClient(MatrixClient *client);
    void setAccountId(const QString &accountId);
    QString accountId() const { return m_accountId; }

    // Empty return means the export started; otherwise a user-facing reason.
    QString startExport(const ExportRequest &request);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void clearResult();

    bool busy() const { return m_busy; }
    QString phase() const { return m_phase; }
    QString progressText() const { return m_progressText; }
    QString resultMessage() const { return m_resultMessage; }
    bool resultOk() const { return m_resultOk; }
    int mediaOmitted() const { return m_mediaOmitted; }
    int mediaFailed() const { return m_mediaFailed; }
    int roomsCompleted() const { return m_roomsCompleted; }
    bool coverageComplete() const { return m_coverageComplete; }

    void setRenameHookForTest(
        std::function<bool(const QString &tempPath, const QString &target)> hook)
    {
        m_renameHook = std::move(hook);
    }

Q_SIGNALS:
    void stateChanged();
    void finished(bool ok, const QString &message);

private:
    enum class Stage { Idle, Walking, Media, Finishing, Publishing };

    void onWalkPage(quint64 opId, const QString &roomId, const QVariantList &rows,
                    qint64 rowsTotal, qint64 scannedTotal, qint64 undecryptableTotal,
                    bool done, const QString &stopReason, bool encryptedRoom,
                    qint64 editsUnresolved);
    void onWalkFailed(quint64 opId, const QString &roomId, const QString &message);
    void onMediaReady(quint64 opId, const QByteArray &bytes);
    void onMediaFailed(quint64 opId);
    void onOperationCancelled(quint64 opId);

    bool beginRoom(int ordinal);
    void startPendingMedia();
    void advanceMedia();
    void onMediaResult(const archivebackup::ArchiveMediaSink::MediaResult &result);
    void afterRoomDone();
    bool finishAndPublish();
    void abortExport(const QString &reason);
    void settle(bool ok, const QString &message);
    void cleanupTemp();
    QString tempPathFor(const QString &target) const;
    QString failureMessage(const QString &reason) const;

    QPointer<MatrixClient> m_client;
    quint64 m_clientGeneration = 0;
    quint64 m_generation = 1;
    QString m_accountId;

    ExportRequest m_request;
    bool m_busy = false;
    bool m_settled = true;
    Stage m_stage = Stage::Idle;
    QString m_phase = QStringLiteral("idle");
    QString m_progressText;
    QString m_resultMessage;
    bool m_resultOk = false;
    int m_mediaOmitted = 0;
    int m_mediaFailed = 0;
    int m_roomsCompleted = 0;
    bool m_coverageComplete = false;

    quint64 m_writerHandle = 0;
    bool m_mediaEntryBegun = false;
    qint64 m_mediaBytesSize = 0;
    quint64 m_mediaCompletions = 0;
    qint64 m_pendingMediaOrdinal = -1;
    qint64 m_pendingMediaBytes = 0;
    int m_currentOrdinal = -1;
    quint64 m_walkOp = 0;
    quint64 m_fetchOp = 0;
    QString m_tempPath;
    QList<archivebackup::RoomCoverage> m_allRooms;

    archivebackup::ArchiveHistorySink m_sink;
    bool m_hasPausedPage = false;
    QString m_pausedRoomId;
    QVariantList m_pausedRows;
    qint64 m_pausedRowsTotal = 0;
    qint64 m_pausedUndecryptable = 0;
    bool m_pausedDone = false;
    QString m_pausedStopReason;
    qint64 m_pausedEdits = 0;
    archivebackup::ArchiveMediaSink m_mediaSink;
    QList<archivebackup::ArchiveHistorySink::PendingMedia> m_pendingMedia;
    int m_mediaIndex = 0;
    bool m_aborting = false;
    qint64 m_nextMediaOrdinal = 0;
    bool m_mediaAdvancing = false;
    bool m_mediaAdvanceAgain = false;
    std::function<bool(const QString &, const QString &)> m_renameHook;

    static std::atomic<bool> s_processBusy;
};
