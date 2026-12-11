#pragma once

#include "backup/ArchiveCoverage.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

namespace archivebackup {

// Backpressured sink between the SDK history walk and the archive writer.
// Attachment records are held in walk order until their media outcome is
// resolved, so a record never claims media that was not included.
class ArchiveHistorySink
{
public:
    using RecordWriter = std::function<bool(const QByteArray &recordLine)>;

    struct Config {
        QString accountId;
        quint64 generation = 0;
        quint64 opId = 0;
        QString roomId;
        int ordinal = -1;
        QString roomName;
        qint64 requestedFromMs = 0;
        qint64 requestedToMs = 0;
        bool includeMedia = false;
        qint64 nextMediaOrdinal = 0;
        qsizetype maxQueuedBytes = 16 * 1024 * 1024;
    };

    struct PendingMedia {
        QString eventId;
        QString mediaKey;
        qint64 ordinal = -1;
        qint64 declaredSize = 0;
        QString filename;
        QString mimetype;
    };

    enum class RedactionOutcome { Unknown, QueuedScrubbed, AlreadyEmittedAbort };

    void configure(const Config &config, RecordWriter writer);
    bool configured() const { return m_configured; }

    bool acceptPage(quint64 opId, quint64 generation, const QString &roomId,
                    const QVariantList &rows, qint64 undecryptableTotal, bool done,
                    const QString &stopReason, qint64 editsUnresolved);
    bool acceptRow(const QVariantMap &row);
    int drain();
    bool finish();

    QList<PendingMedia> pendingMedia() const;
    void resolveMedia(const QString &eventId, MediaOutcome outcome);
    RedactionOutcome noteRedacted(const QString &eventId);
    void noteEdited(const QString &eventId);
    void cancel();

    bool aborted() const { return m_aborted; }
    QString abortReason() const { return m_abortReason; }
    bool waitingForDrain() const { return !m_queue.isEmpty(); }
    qint64 queuedBytes() const { return m_queuedBytes; }
    qint64 maxQueuedBytesObserved() const { return m_maxQueuedBytes; }
    int queuedCount() const { return m_queue.size(); }
    int emittedCount() const { return m_emitted; }
    qint64 nextMediaOrdinal() const { return m_nextMediaOrdinal; }
    quint64 revision() const { return m_revision; }
    bool revisionCurrent(const QString &eventId, quint64 revision) const;
    const ArchiveCoverageTracker &tracker() const { return m_tracker; }

private:
    struct QueuedRecord {
        QString eventId;
        QString mediaKey;
        QJsonObject record;
        QByteArray line;
        bool pendingMedia = false;
        qint64 mediaOrdinal = -1;
        quint64 revisionAtAccept = 0;
    };

    bool accepts(quint64 opId, quint64 generation, const QString &roomId) const;
    bool enqueue(QueuedRecord record);
    void recomputeLine(QueuedRecord &record);
    void abortWith(const QString &reason);

    Config m_config;
    RecordWriter m_writer;
    bool m_configured = false;
    QList<QueuedRecord> m_queue;
    QSet<QString> m_emittedIds;
    bool m_emittedOverflow = false;
    ArchiveCoverageTracker m_tracker;
    qint64 m_queuedBytes = 0;
    qint64 m_maxQueuedBytes = 0;
    int m_emitted = 0;
    qint64 m_nextMediaOrdinal = 0;
    quint64 m_revision = 1;
    bool m_aborted = false;
    QString m_abortReason;
    bool m_finished = false;
};

bool isAttachmentKind(const QString &kind);

}
