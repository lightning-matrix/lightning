#pragma once

#include "backup/ArchiveCoverage.h"

#include <QByteArray>
#include <QHash>
#include <QString>

#include <functional>

namespace archivebackup {

// Opt-in media pipeline: fetched bytes are chunked straight into the
// encrypted container under an explicit total budget. Nothing here touches
// the filesystem, so no plaintext scratch can appear.
class ArchiveMediaSink
{
public:

    struct MediaResult;
    using ChunkWriter = std::function<bool(const QByteArray &chunk)>;
    using Completion = std::function<void(const MediaResult &)>;

    struct Config {
        bool enabled = false;
        qint64 totalBudgetBytes = kDefaultMediaBudgetBytes;
        qint64 maxFileBytes = kMaxMediaFileBytes;
        qsizetype chunkBytes = 2 * 1024 * 1024;
        QString accountId;
        quint64 generation = 0;
    };

    struct MediaResult {
        QString eventId;
        qint64 ordinal = -1;
        bool included = false;
        qint64 bytes = 0;
        qint64 writtenBytes = 0;
        bool entryAborted = false;
        QString sha256Hex;
        QString omissionReason;
    };

    void configure(const Config &config, ChunkWriter writer, Completion completion);
    void setRevisionValidator(
        std::function<bool(const QString &eventId, quint64 revision)> validator);

    bool matches(const QString &accountId, quint64 generation) const;
    // Reserves budget before any fetch starts; refusal is an omission.
    bool beginMedia(const QString &eventId, qint64 ordinal, qint64 declaredSize,
                    quint64 revision);
    bool acceptMediaBytes(const QString &eventId, const QByteArray &bytes);
    int pump();
    void failMedia(const QString &eventId, const QString &reason);
    void cancel();

    bool active() const { return m_active; }
    bool cancelled() const { return m_cancelled; }
    qint64 budgetUsedBytes() const { return m_budgetUsed; }
    qint64 reservedBytes() const { return m_reserved; }
    QString activeEventId() const { return m_eventId; }

private:
    void complete(bool included, const QString &reason);
    void emitOmission(const QString &eventId, qint64 ordinal, const QString &reason);
    void releaseReservation();

    Config m_config;
    ChunkWriter m_writer;
    Completion m_completion;
    std::function<bool(const QString &, quint64)> m_revisionValid;
    bool m_cancelled = false;
    bool m_active = false;
    QString m_eventId;
    qint64 m_ordinal = -1;
    qint64 m_declaredSize = 0;
    quint64 m_revision = 0;
    QByteArray m_pending;
    bool m_accepted = false;
    qsizetype m_offset = 0;
    qint64 m_budgetUsed = 0;
    qint64 m_reserved = 0;
    qint64 m_written = 0;
    QString m_sha256Hex;
};

}
