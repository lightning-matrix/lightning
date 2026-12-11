#include "backup/ArchiveMediaSink.h"

#include <QCryptographicHash>

namespace archivebackup {

void ArchiveMediaSink::configure(const Config &config, ChunkWriter writer,
                                 Completion completion)
{
    m_config = config;
    m_writer = std::move(writer);
    m_completion = std::move(completion);
    m_cancelled = false;
    m_active = false;
    m_eventId.clear();
    m_pending.clear();
    m_accepted = false;
    m_offset = 0;
    m_budgetUsed = 0;
    m_reserved = 0;
    m_written = 0;
    m_sha256Hex.clear();
}

void ArchiveMediaSink::setRevisionValidator(
    std::function<bool(const QString &eventId, quint64 revision)> validator)
{
    m_revisionValid = std::move(validator);
}

bool ArchiveMediaSink::matches(const QString &accountId, quint64 generation) const
{
    return !m_cancelled && accountId == m_config.accountId
        && generation == m_config.generation;
}

void ArchiveMediaSink::releaseReservation()
{
    m_reserved = qMax<qint64>(0, m_reserved - m_declaredSize);
}

void ArchiveMediaSink::complete(bool included, const QString &reason)
{
    MediaResult result;
    result.eventId = m_eventId;
    result.ordinal = m_ordinal;
    result.included = included;
    result.bytes = included ? m_written : 0;
    result.sha256Hex = included ? m_sha256Hex : QString();
    result.omissionReason = reason;
    if (included)
        m_budgetUsed += m_written;
    releaseReservation();
    const Completion completion = m_completion;
    m_active = false;
    m_eventId.clear();
    m_pending.clear();
    m_accepted = false;
    m_offset = 0;
    m_written = 0;
    m_sha256Hex.clear();
    m_declaredSize = 0;
    if (completion)
        completion(result);
}

bool ArchiveMediaSink::beginMedia(const QString &eventId, qint64 ordinal,
                                  qint64 declaredSize, quint64 revision)
{
    if (m_cancelled || m_active)
        return false;
    if (!m_config.enabled) {
        // Still complete through the callback so the caller can resolve the
        // held record as omitted instead of leaking it.
        m_eventId = eventId;
        m_ordinal = ordinal;
        m_active = true;
        complete(false, QStringLiteral("media_disabled"));
        return false;
    }
    if (declaredSize > m_config.maxFileBytes) {
        m_eventId = eventId;
        m_ordinal = ordinal;
        m_active = true;
        complete(false, QStringLiteral("too_large"));
        return false;
    }
    if (declaredSize < 0 || m_budgetUsed + m_reserved + declaredSize > m_config.totalBudgetBytes) {
        m_eventId = eventId;
        m_ordinal = ordinal;
        m_active = true;
        complete(false, QStringLiteral("over_budget"));
        return false;
    }
    if (m_revisionValid && !m_revisionValid(eventId, revision)) {
        m_eventId = eventId;
        m_ordinal = ordinal;
        m_active = true;
        complete(false, QStringLiteral("revision_changed"));
        return false;
    }
    m_active = true;
    m_eventId = eventId;
    m_ordinal = ordinal;
    m_declaredSize = declaredSize;
    m_revision = revision;
    m_reserved += declaredSize;
    m_pending.clear();
    m_accepted = false;
    m_offset = 0;
    m_written = 0;
    m_sha256Hex.clear();
    return true;
}

bool ArchiveMediaSink::acceptMediaBytes(const QString &eventId, const QByteArray &bytes)
{
    if (!m_active || m_cancelled || eventId != m_eventId)
        return false;
    if (m_revisionValid && !m_revisionValid(eventId, m_revision)) {
        complete(false, QStringLiteral("revision_changed"));
        return false;
    }
    if (bytes.size() > m_config.maxFileBytes
        || (m_declaredSize > 0 && bytes.size() != m_declaredSize)
        || m_budgetUsed + m_reserved - m_declaredSize + bytes.size()
            > m_config.totalBudgetBytes) {
        complete(false, QStringLiteral("size_mismatch"));
        return false;
    }
    // Declared size was reserved up front; an undeclared fetch reserves now.
    if (m_declaredSize == 0)
        m_reserved += bytes.size();
    m_declaredSize = bytes.size();
    m_pending = bytes;
    m_accepted = true;
    m_offset = 0;
    m_sha256Hex = QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    pump();
    return true;
}

int ArchiveMediaSink::pump()
{
    int chunks = 0;
    while (m_active && m_offset < m_pending.size()) {
        const qsizetype take = qMin(qsizetype(m_config.chunkBytes),
                                    m_pending.size() - m_offset);
        const QByteArray chunk = m_pending.sliced(m_offset, take);
        if (!m_writer || !m_writer(chunk)) {
            if (!m_writer) {
                complete(false, QStringLiteral("writer_unavailable"));
                return chunks;
            }
            break; // writer busy: the remainder stays bounded by this fetch
        }
        m_offset += take;
        m_written += take;
        ++chunks;
    }
    if (m_active && m_accepted && m_offset >= m_pending.size()) {
        complete(true, QString());
    }
    return chunks;
}

void ArchiveMediaSink::failMedia(const QString &eventId, const QString &reason)
{
    if (!m_active || eventId != m_eventId)
        return;
    complete(false, reason.isEmpty() ? QStringLiteral("fetch_failed") : reason);
}

void ArchiveMediaSink::cancel()
{
    m_cancelled = true;
    if (m_active) {
        const Completion completion = m_completion;
        MediaResult result;
        result.eventId = m_eventId;
        result.ordinal = m_ordinal;
        result.included = false;
        result.omissionReason = QStringLiteral("cancelled");
        releaseReservation();
        m_active = false;
        m_eventId.clear();
        m_pending.clear();
        m_accepted = false;
        m_offset = 0;
        m_declaredSize = 0;
        if (completion)
            completion(result);
    }
}

}
