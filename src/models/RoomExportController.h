#pragma once

#include "matrix/TimelineEvent.h"
#include "models/RoomExport.h"
#include "models/RoomExportHtml.h"

#include <QFileDevice>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantMap>

#include <memory>

class MatrixClient;
class FileLauncher;
class QSaveFile;
class QTemporaryDir;

class RoomExportController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString phase READ phase NOTIFY stateChanged)
    Q_PROPERTY(QString progressText READ progressText NOTIFY progressChanged)
    Q_PROPERTY(bool historyAvailable READ historyAvailable
                   NOTIFY availabilityChanged)
    Q_PROPERTY(QString resultMessage READ resultMessage NOTIFY stateChanged)
    Q_PROPERTY(bool resultOk READ resultOk NOTIFY stateChanged)
    Q_PROPERTY(bool resumableAvailable READ resumableAvailable
                   NOTIFY stateChanged)
    Q_PROPERTY(QString resumableSummary READ resumableSummary
                   NOTIFY stateChanged)

public:
    static constexpr int kRowsPerTick = 200;
    static constexpr qsizetype kPayloadChunkBytes = 3 * 256 * 1024;

    enum class Range {
        Loaded = -1,
        Latest = 0,
        All = 1,
        Between = 2,
    };

    struct Job {
        QString roomId;
        QString filePath;
        roomexport::Format format = roomexport::Format::Html;
        roomexport::Options options;
        Range range = Range::Loaded;
        qint64 limit = 0;
        qint64 fromMs = 0;
        qint64 toMs = 0;
        QString fromText;
        QString toText;
        QList<TimelineEvent> loadedEvents;
    };

    // One interrupted export, persisted under the account's own root so it
    // expires with the account (JOB-P-007). Never carries message content.
    struct JournalEntry {
        QString account;
        QString roomId;
        QString roomName;
        QString exportedBy;
        QString filePath;
        QString format;
        int range = 0;
        qint64 limit = 0;
        qint64 fromMs = 0;
        qint64 toMs = 0;
        bool encrypted = false;
        bool allowEncryptedPlaintext = false;
        bool use24HourClock = false;
        bool includeAttachments = false;
        qint64 attachmentBudgetBytes = 0;
        QString state;
        qint64 startedMs = 0;
        qint64 updatedMs = 0;
        int written = 0;
        int attachmentsDone = 0;
        int attachmentsTotal = 0;
        QString partialPath;
        bool isValid() const { return !roomId.isEmpty() && !filePath.isEmpty(); }
    };

    // A cancelled or interrupted export keeps its written rows under a name
    // that says it is incomplete.
    static QString partialPathFor(const QString &filePath);
    static constexpr qint64 kJournalMaxAgeMs = 7 * 24 * 60 * 60 * 1000;

    explicit RoomExportController(QObject *parent = nullptr);
    ~RoomExportController() override;

    void setClient(MatrixClient *client);

    bool busy() const { return m_busy; }
    QString phase() const { return m_phase; }
    QString progressText() const { return m_progressText; }
    bool historyAvailable() const;
    QString resultMessage() const { return m_resultMessage; }
    bool resultOk() const { return m_resultOk; }
    bool resumableAvailable() const { return m_resumable.isValid(); }
    QString resumableSummary() const
    {
        return m_resumable.roomName.isEmpty() ? m_resumable.roomId
                                              : m_resumable.roomName;
    }

    QString start(const Job &job);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void clearResult();
    Q_INVOKABLE QString resumeInterrupted();
    Q_INVOKABLE void discardInterrupted();
    /// Reveals the file the last successful export wrote in the file manager.
    /// The path stays in C++ (it names the user's folders); QML only asks.
    /// False when there is nothing to reveal or the file is gone.
    Q_INVOKABLE bool showInFolder();

    static TimelineEvent eventFromWalkRow(const QVariantMap &row,
                                          const QString &roomId);
    static QString rangeDescription(const Job &job, const QString &stopReason);

Q_SIGNALS:
    void stateChanged();
    void progressChanged();
    void availabilityChanged();
    void finished(bool ok, const QString &message);

private:
    void onPage(quint64 opId, const QString &roomId, const QVariantList &rows,
                qint64 rowsTotal, qint64 scannedTotal, qint64 undecryptable,
                bool done, const QString &stopReason, bool encryptedRoom,
                qint64 editsUnresolved);
    void onWalkFailed(quint64 opId, const QString &roomId,
                      const QString &message);
    void onMediaReady(quint64 opId, const QByteArray &bytes);
    void onMediaFailed(quint64 opId);
    void onOperationCancelled(quint64 opId);
    void requestBackendCancel();
    void finishCancel(bool announce);
    void forceCancel();
    void retireForClientChange();

    void beginWriting();
    void writeTextOrJson();
    bool openSaveFile();
    bool commitSaveFile();
    QString publishPartial();
    void scheduleStep();
    void step();
    void writeRowChunked(const TimelineEvent &event,
                         const roomexport::Attachment &attachment);
    void writePayloadStep();
    void finishWriting();
    bool wantsFetch(const TimelineEvent &event) const;
    roomexport::Attachment unfetchedAttachment(const TimelineEvent &event) const;
    void setPhase(const QString &phase);
    void setProgress(const QString &text);
    void fail(const QString &message);
    void succeed();
    void reset();

    QString journalPath() const;
    void loadJournal();
    void saveJournal();
    void writeJournalEntry(const QString &state, const QString &partialPath = {});
    void dropJournalEntry(const QString &account, const QString &roomId,
                          const QString &filePath);
    void refreshResumable();

    QPointer<MatrixClient> m_client;
    Job m_job;
    bool m_busy = false;
    QString m_phase;
    QString m_progressText;
    QString m_resultMessage;
    bool m_resultOk = false;
    QString m_resultPath;
    FileLauncher *m_launcher = nullptr;
    quint64 m_generation = 0;
    quint64 m_clientGeneration = 0;

    quint64 m_walkOp = 0;
    quint64 m_handleOp = 0;
    bool m_cancelPending = false;
    QList<TimelineEvent> m_newestFirst;
    QString m_stopReason;
    qint64 m_editsUnresolved = 0;

    QList<TimelineEvent> m_events;
    std::unique_ptr<QTemporaryDir> m_stagingDir;
    std::unique_ptr<QSaveFile> m_file;
    QString m_stagingPath;
    QString m_finalPath;
    QFileDevice::Permissions m_finalPermissions;
    std::unique_ptr<roomexport::HtmlWriter> m_writer;
    qsizetype m_index = 0;
    int m_written = 0;
    quint64 m_fetchOp = 0;
    bool m_writingPayload = false;
    qint64 m_budgetLeft = 0;
    int m_attachmentsTotal = 0;
    int m_attachmentsDone = 0;
    int m_attachmentsEmbedded = 0;
    QList<JournalEntry> m_journal;
    JournalEntry m_resumable;
    int m_journalWritten = 0;
    bool m_targetExisted = false;
};
