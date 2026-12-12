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
    m_queueHead = 0;
    m_emittedIds.clear();
    m_emittedIdBytes = 0;
    m_emittedOverflow = false;
    m_redactedTombstones.clear();
    m_tombstoneBytes = 0;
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
    m_roomFinished = false;
    m_paused = false;
    m_lastPageConsumed = 0;
}

bool ArchiveHistorySink::accepts(const QString &accountId, quint64 opId,
                                 quint64 generation, const QString &roomId) const
{
    return m_configured && !m_aborted && !m_finished && m_writer
        && accountId == m_config.accountId && opId == m_config.opId
        && generation == m_config.generation && roomId == m_config.roomId;
}

void ArchiveHistorySink::abortWith(const QString &reason)
{
    m_aborted = true;
    m_abortReason = reason;
    m_paused = false;
}

void ArchiveHistorySink::recomputeLine(QueuedRecord &record)
{
    record.line = QJsonDocument(record.record).toJson(QJsonDocument::Compact);
}

ArchiveHistorySink::AcceptResult ArchiveHistorySink::enqueue(QueuedRecord record)
{
    const qint64 lineBytes = record.line.size();
    if (lineBytes > m_config.maxQueuedBytes) {
        abortWith(QStringLiteral("queue_full"));
        return AcceptResult::Rejected;
    }
    if (m_queuedBytes + lineBytes > m_config.maxQueuedBytes) {
        drain();
        if (m_aborted) {
            m_paused = false;
            return AcceptResult::Rejected;
        }
        if (m_queuedBytes + lineBytes > m_config.maxQueuedBytes) {
            m_paused = true;
            return AcceptResult::Paused;
        }
    }
    m_paused = false;
    m_queuedBytes += lineBytes;
    m_maxQueuedBytes = qMax(m_maxQueuedBytes, m_queuedBytes);
    m_queue.append(std::move(record));
    return AcceptResult::Accepted;
}

ArchiveHistorySink::AcceptResult ArchiveHistorySink::acceptRow(const QVariantMap &row)
{
    if (!m_configured || m_aborted || m_finished || !m_writer)
        return AcceptResult::Rejected;
    QueuedRecord queued;
    queued.eventId = row.value(QStringLiteral("eventId")).toString();
    queued.mediaKey = row.value(QStringLiteral("mediaKey")).toString();
    queued.revisionAtAccept = m_revision;

    const bool tombstoned = m_redactedTombstones.contains(queued.eventId);
    const bool attachment = isAttachmentRow(row);
    const bool pending =
        !tombstoned && attachment && m_config.includeMedia && !queued.mediaKey.isEmpty();
    const qint64 mediaOrdinal = pending ? m_nextMediaOrdinal : -1;
    queued.pendingMedia = pending;
    queued.mediaOrdinal = mediaOrdinal;
    queued.record = recordFromWalkRow(row, m_config.roomId, mediaOrdinal);
    if (tombstoned) {
        queued.record.insert(QStringLiteral("body"), QString());
        queued.record.insert(QStringLiteral("redacted"), true);
        queued.record.remove(QStringLiteral("media_ordinal"));
        queued.record.remove(QStringLiteral("filename"));
        queued.record.remove(QStringLiteral("mimetype"));
        queued.record.remove(QStringLiteral("size"));
    }
    recomputeLine(queued);
    if (enqueue(std::move(queued)) != AcceptResult::Accepted)
        return m_aborted ? AcceptResult::Rejected : AcceptResult::Paused;
    if (tombstoned) {
        m_redactedTombstones.remove(row.value(QStringLiteral("eventId")).toString());
        m_tombstoneBytes -=
            row.value(QStringLiteral("eventId")).toString().toUtf8().size() + 16;
        m_tracker.observeRow(m_config.ordinal, row);
        if (attachment)
            m_tracker.noteMedia(m_config.ordinal, MediaOutcome::Omitted);
        if (row.value(QStringLiteral("kind")).toString() != QLatin1String("redacted"))
            m_tracker.noteRedacted(m_config.ordinal);
    } else {
        if (pending)
            ++m_nextMediaOrdinal;
        else if (attachment)
            m_tracker.noteMedia(m_config.ordinal, MediaOutcome::Omitted);
        m_tracker.observeRow(m_config.ordinal, row);
    }
    drain();
    return m_aborted ? AcceptResult::Rejected : AcceptResult::Accepted;
}

ArchiveHistorySink::AcceptResult ArchiveHistorySink::acceptPage(
    const QString &accountId, quint64 opId, quint64 generation, const QString &roomId,
    const QVariantList &rows, qint64 undecryptableTotal, bool done,
    const QString &stopReason, qint64 editsUnresolved)
{
    m_lastPageConsumed = 0;
    if (!accepts(accountId, opId, generation, roomId))
        return AcceptResult::Rejected;
    for (qsizetype i = 0; i < rows.size(); ++i) {
        const AcceptResult result = acceptRow(rows.at(i).toMap());
        if (result != AcceptResult::Accepted) {
            m_lastPageConsumed = int(i);
            m_paused = result == AcceptResult::Paused;
            return result;
        }
    }
    m_lastPageConsumed = rows.size();
    m_paused = false;
    if (done && !m_roomFinished) {
        m_roomFinished = true;
        m_tracker.finishRoom(m_config.ordinal, stopReason,
                             int(undecryptableTotal), int(editsUnresolved));
        m_finished = true;
    }
    return AcceptResult::Accepted;
}

int ArchiveHistorySink::drain()
{
    if (m_draining)
        return 0;
    m_draining = true;
    int emittedNow = 0;
    while (!m_aborted && m_queueHead < m_queue.size()) {
        if (m_queue.at(m_queueHead).pendingMedia)
            break;
        const QByteArray line = m_queue.at(m_queueHead).line;
        const QString eventId = m_queue.at(m_queueHead).eventId;
        if (!m_writer(line))
            break;
        if (m_aborted)
            break;
        if (m_queueHead >= m_queue.size())
            break;
        m_queuedBytes -= m_queue.at(m_queueHead).line.size();
        if (!m_emittedOverflow) {
            const qint64 charge = eventId.toUtf8().size() + 16;
            if (m_emittedIdBytes + charge > m_config.maxQueuedBytes) {
                m_emittedIds.clear();
                m_emittedIdBytes = 0;
                m_emittedOverflow = true;
            } else {
                m_emittedIds.insert(eventId);
                m_emittedIdBytes += charge;
            }
        }
        ++m_queueHead;
        ++m_emitted;
        ++emittedNow;
        if (m_queueHead == m_queue.size()) {
            m_queue.clear();
            m_queueHead = 0;
        } else if (m_queueHead > 1024 && m_queueHead * 2 > m_queue.size()) {
            m_queue.erase(m_queue.begin(), m_queue.begin() + m_queueHead);
            m_queueHead = 0;
        }
    }
    m_draining = false;
    return emittedNow;
}

bool ArchiveHistorySink::finish()
{
    drain();
    if (!m_aborted && queuedCount() == 0) {
        m_finished = true;
        m_paused = false;
        return true;
    }
    return false;
}

QList<ArchiveHistorySink::PendingMedia> ArchiveHistorySink::pendingMedia() const
{
    QList<PendingMedia> out;
    for (qsizetype i = m_queueHead; i < m_queue.size(); ++i) {
        const QueuedRecord &record = m_queue.at(i);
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
    for (qsizetype i = m_queueHead; i < m_queue.size(); ++i) {
        QueuedRecord &record = m_queue[i];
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
    for (qsizetype i = m_queueHead; i < m_queue.size(); ++i) {
        QueuedRecord &record = m_queue[i];
        if (record.eventId != eventId)
            continue;
        if (record.record.value(QStringLiteral("redacted")).toBool())
            return RedactionOutcome::QueuedScrubbed;
        const bool wasPending = record.pendingMedia;
        m_queuedBytes -= record.line.size();
        record.record.insert(QStringLiteral("body"), QString());
        record.record.insert(QStringLiteral("redacted"), true);
        record.record.remove(QStringLiteral("media_ordinal"));
        record.record.remove(QStringLiteral("filename"));
        record.record.remove(QStringLiteral("mimetype"));
        record.record.remove(QStringLiteral("size"));
        record.pendingMedia = false;
        record.mediaOrdinal = -1;
        recomputeLine(record);
        m_queuedBytes += record.line.size();
        m_tracker.noteRedacted(m_config.ordinal);
        if (wasPending)
            m_tracker.noteMedia(m_config.ordinal, MediaOutcome::Omitted);
        return RedactionOutcome::QueuedScrubbed;
    }
    if (m_emittedIds.contains(eventId) || m_emittedOverflow) {
        abortWith(QStringLiteral("redacted_after_emit"));
        return RedactionOutcome::AlreadyEmittedAbort;
    }
    if (m_redactedTombstones.contains(eventId))
        return RedactionOutcome::Unknown;
    const qint64 charge = eventId.toUtf8().size() + 16;
    if (m_tombstoneBytes + charge > m_config.maxQueuedBytes) {
        abortWith(QStringLiteral("redacted_after_emit"));
        return RedactionOutcome::AlreadyEmittedAbort;
    }
    m_redactedTombstones.insert(eventId);
    m_tombstoneBytes += charge;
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
    m_queueHead = 0;
    m_queuedBytes = 0;
    m_redactedTombstones.clear();
    m_tombstoneBytes = 0;
    ++m_revision;
    abortWith(QStringLiteral("cancelled"));
}

bool ArchiveHistorySink::revisionCurrent(const QString &eventId, quint64 revision) const
{
    if (revision != m_revision)
        return false;
    for (qsizetype i = m_queueHead; i < m_queue.size(); ++i) {
        const QueuedRecord &record = m_queue.at(i);
        if (record.eventId == eventId)
            return record.revisionAtAccept == revision;
    }
    return m_emittedIds.contains(eventId);
}

}
