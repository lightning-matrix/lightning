#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace archivebackup {

inline constexpr int kArchiveFormatVersion = 1;
inline constexpr qsizetype kMaxRecordBytes = 512 * 1024;
inline constexpr int kMaxMessagesPerRoom = 100000;
inline constexpr qsizetype kMaxManifestBytes = 1024 * 1024;
inline constexpr qsizetype kMaxSettingsBytes = 512 * 1024;
inline constexpr qint64 kMaxArchiveBytes = qint64(10) * 1024 * 1024 * 1024;
inline constexpr qint64 kMaxMediaFileBytes = qint64(512) * 1024 * 1024;
inline constexpr qint64 kDefaultMediaBudgetBytes = qint64(1024) * 1024 * 1024;

struct EntryDigest
{
    QString name;
    qint64 bytes = 0;
    QString sha256;
    bool operator==(const EntryDigest &other) const
    {
        return name == other.name && bytes == other.bytes && sha256 == other.sha256;
    }
};

struct RoomCoverage
{
    int ordinal = -1;
    QString roomId;
    QString name;
    qint64 requestedFromMs = 0;
    qint64 requestedToMs = 0;
    QString firstEventId;
    QString lastEventId;
    qint64 firstTsMs = 0;
    qint64 lastTsMs = 0;
    bool readableStartReached = false;
    QStringList gaps;
    int messagesObserved = 0;
    int undecryptable = 0;
    int redacted = 0;
    int unresolvedEdits = 0;
    int mediaIncluded = 0;
    int mediaFailed = 0;
    int mediaOmitted = 0;
    QString incompleteReason;
    QString stopReason;
    bool complete() const
    {
        return readableStartReached && incompleteReason.isEmpty() && gaps.isEmpty();
    }
};

enum class MediaOutcome { Included, Failed, Omitted };

// One walk row (the keys RoomExportController::eventFromWalkRow reads) plus
// the archive media ordinal (-1 when no media was included for the event).
QJsonObject recordFromWalkRow(const QVariantMap &row, const QString &roomId,
                              qint64 mediaOrdinal);
QByteArray recordLineFromWalkRow(const QVariantMap &row, const QString &roomId,
                                 qint64 mediaOrdinal);
bool isValidRecordLine(const QByteArray &line);
QJsonObject formatJson(const QString &archiveId, const QString &scope);
QJsonObject roomCoverageJson(const RoomCoverage &coverage);
QJsonObject coverageJson(const QList<RoomCoverage> &rooms);
bool manifestVersionSupported(const QJsonObject &manifest);
// Same entry names/counts with different bytes must fail here.
bool verifyEntryDigests(const QList<EntryDigest> &expected,
                        const QList<EntryDigest> &actual);
QVariantMap stopReasonCoverage(const QString &stopReason, qint64 requestedFromMs);

class ArchiveCoverageTracker
{
public:
    void beginRoom(int ordinal, const QString &roomId, const QString &name,
                   qint64 requestedFromMs = 0, qint64 requestedToMs = 0);
    void observeRow(int ordinal, const QVariantMap &row);
    void finishRoom(int ordinal, const QString &stopReason, int undecryptableTotal,
                    int unresolvedEdits);
    void noteMedia(int ordinal, MediaOutcome outcome);
    void noteRedacted(int ordinal);
    void noteGap(int ordinal, const QString &gap);
    RoomCoverage room(int ordinal) const;
    QList<RoomCoverage> rooms() const;
    bool complete() const;
    int totalMediaOmitted() const;
    int totalMediaFailed() const;

private:
    QList<RoomCoverage> m_rooms;
    RoomCoverage *findRoom(int ordinal);
};

}
