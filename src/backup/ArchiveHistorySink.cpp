#include "backup/ArchiveHistorySink.h"

#include <QJsonDocument>

namespace archivebackup {
namespace {

bool isAttachmentRow(const QVariantMap &row)
{
    return isAttachmentKind(row.value(QStringLiteral("kind")).toString());
}

}

bool isAttachmentKind(const QString &kind)
{
    return kind == QLatin1String("image") || kind == QLatin1String("video")
        || kind == QLatin1String("audio") || kind == QLatin1String("voice")
        || kind == QLatin1String("file") || kind == QLatin1String("sticker");
}

void ArchiveHistorySink::configure(const Config &config, RecordWriter writer)
{
    m_config = config;
    m_writer = std::move(writer);
    m_configured = true;
    m_queue.clear();
    m_emittedIds.clear();
    m_emittedOverflow = false;
    m_tracker = ArchiveCoverageTracker();
    if (m_config.ordinal >= 0) {
        m_tracker.beginRoom(m_config.ordinal, m_config.roomId, m_config.roomName,
                            m_config.requestedFromMs, m_config.requestedToMs);
    }
    m_queuedBytes = 0;
    m_maxQueuedBytes = 0;
    m_emitted = 0;
    m_nextMediaOrdinal = m_config.nextMediaOrdinal;
    m_revision = 1;
    m_aborted = false;
    m_abortReason.clear();
    m_finished = false;
}

bool ArchiveHistorySink::accepts(quint64 opId, quint64 generation,
                                 const QString &roomId) const
{
    return m_configured && !m_aborted && !m_finished && m_writer
        && opId == m_config.opId && generation == m_config.generation
        && roomId == m_config.roomId;
}

void ArchiveHistorySink::abortWith(const QString &reason)
{
    m_aborted = true;
    m_abortReason = reason;
}

void ArchiveHistorySink::recomputeLine(QueuedRecord &record)
{
    record.line = QJsonDocument(record.record).toJson(QJsonDocument::Compact);
}

bool ArchiveHistorySink::enqueue(QueuedRecord record)
{
    const qint64 lineBytes = record.line.size();
    if (m_queuedBytes + lineBytes > m_config.maxQueuedBytes) {
        drain();
        if (m_queuedBytes + lineBytes > m_config.maxQueuedBytes) {
            abortWith(QStringLiteral("queue_full"));
            return false;
        }
    }
    m_queuedBytes += lineBytes;
    m_maxQueuedBytes = qMax(m_maxQueuedBytes, m_queuedBytes);
    m_queue.append(std::move(record));
    return true;
}

bool ArchiveHistorySink::acceptRow(const QVariantMap &row)
{
    if (!m_configured || m_aborted || m_finished || !m_writer)
        return false;
    QueuedRecord queued;
    queued.eventId = row.value(QStringLiteral("eventId")).toString();
    queued.mediaKey = row.value(QStringLiteral("mediaKey")).toString();
    queued.revisionAtAccept = m_revision;
    m_tracker.observeRow(m_config.ordinal, row);

    const bool attachment = isAttachmentRow(row);
    qint64 mediaOrdinal = -1;
    bool pending = false;
    if (attachment && m_config.includeMedia && !queued.mediaKey.isEmpty()) {
        mediaOrdinal = m_nextMediaOrdinal++;
        pending = true;
    } else if (attachment) {
        m_tracker.noteMedia(m_config.ordinal, MediaOutcome::Omitted);
    }
    queued.pendingMedia = pending;
    queued.mediaOrdinal = mediaOrdinal;
    queued.record = recordFromWalkRow(row, m_config.roomId, mediaOrdinal);
    recomputeLine(queued);
    if (!enqueue(std::move(queued)))
        return false;
    drain();
    return true;
}

bool ArchiveHistorySink::acceptPage(quint64 opId, quint64 generation,
                                    const QString &roomId, const QVariantList &rows,
                                    qint64 undecryptableTotal, bool done,
                                    const QString &stopReason, qint64 editsUnresolved)
{
    if (!accepts(opId, generation, roomId))
        return false;
    for (const QVariant &rowValue : rows) {
        if (!acceptRow(rowValue.toMap()))
            return false;
    }
    if (done) {
        m_tracker.finishRoom(m_config.ordinal, stopReason,
                             int(undecryptableTotal), int(editsUnresolved));
    }
    return true;
}

int ArchiveHistorySink::drain()
{
    int emittedNow = 0;
    while (!m_queue.isEmpty() && !m_aborted) {
        QueuedRecord &head = m_queue.first();
        if (head.pendingMedia)
            break;
        if (!m_writer(head.line))
            break;
        m_queuedBytes -= head.line.size();
        if (!m_emittedOverflow) {
            m_emittedIds.insert(head.eventId);
            if (m_emittedIds.size() >= kMaxMessagesPerRoom)
                m_emittedOverflow = true;
        }
        m_queue.removeFirst();
        ++m_emitted;
        ++emittedNow;
    }
    return emittedNow;
}

bool ArchiveHistorySink::finish()
{
    drain();
    return !m_aborted && m_queue.isEmpty();
}

QList<ArchiveHistorySink::PendingMedia> ArchiveHistorySink::pendingMedia() const
{
    QList<PendingMedia> out;
    for (const QueuedRecord &record : m_queue) {
        if (!record.pendingMedia)
            continue;
        PendingMedia pending;
        pending.eventId = record.eventId;
        pending.mediaKey = record.mediaKey;
        pending.ordinal = record.mediaOrdinal;
        pending.filename = record.record.value(QStringLiteral("filename")).toString();
        pending.mimetype = record.record.value(QStringLiteral("mimetype")).toString();
        pending.declaredSize = record.record.value(QStringLiteral("size")).toVariant().toLongLong();
        out.append(pending);
    }
    return out;
}

void ArchiveHistorySink::resolveMedia(const QString &eventId, MediaOutcome outcome)
{
    for (QueuedRecord &record : m_queue) {
        if (record.eventId != eventId || !record.pendingMedia)
            continue;
        record.pendingMedia = false;
        if (outcome != MediaOutcome::Included) {
            const qint64 oldBytes = record.line.size();
            record.record.remove(QStringLiteral("media_ordinal"));
            recomputeLine(record);
            m_queuedBytes += record.line.size() - oldBytes;
            record.mediaOrdinal = -1;
            m_tracker.noteMedia(m_config.ordinal, outcome);
        } else {
            m_tracker.noteMedia(m_config.ordinal, MediaOutcome::Included);
        }
        break;
    }
    drain();
}

ArchiveHistorySink::RedactionOutcome ArchiveHistorySink::noteRedacted(const QString &eventId)
{
    ++m_revision;
    for (QueuedRecord &record : m_queue) {
        if (record.eventId != eventId)
            continue;
        m_queuedBytes -= record.line.size();
        record.record.insert(QStringLiteral("body"), QString());
        record.record.insert(QStringLiteral("redacted"), true);
        record.record.remove(QStringLiteral("media_ordinal"));
        record.pendingMedia = false;
        record.mediaOrdinal = -1;
        recomputeLine(record);
        m_queuedBytes += record.line.size();
        return RedactionOutcome::QueuedScrubbed;
    }
    if (m_emittedIds.contains(eventId) || m_emittedOverflow) {
        abortWith(QStringLiteral("redacted_after_emit"));
        return RedactionOutcome::AlreadyEmittedAbort;
    }
    return RedactionOutcome::Unknown;
}

void ArchiveHistorySink::noteEdited(const QString &eventId)
{
    Q_UNUSED(eventId);
    ++m_revision;
}

void ArchiveHistorySink::cancel()
{
    m_queue.clear();
    m_queuedBytes = 0;
    ++m_revision;
    abortWith(QStringLiteral("cancelled"));
}

bool ArchiveHistorySink::revisionCurrent(const QString &eventId, quint64 revision) const
{
    if (revision != m_revision)
        return false;
    for (const QueuedRecord &record : m_queue) {
        if (record.eventId == eventId)
            return record.revisionAtAccept == revision;
    }
    return m_emittedIds.contains(eventId);
}

}
