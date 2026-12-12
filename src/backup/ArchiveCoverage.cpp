#include "backup/ArchiveCoverage.h"

#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <cmath>

namespace archivebackup {
namespace {

bool rowBool(const QVariantMap &row, const char *key)
{
    return row.value(QString::fromLatin1(key)).toBool();
}

QString rowText(const QVariantMap &row, const char *key)
{
    return row.value(QString::fromLatin1(key)).toString();
}

bool isAttachmentWalkKind(const QString &kind)
{
    return kind == QLatin1String("image") || kind == QLatin1String("video")
        || kind == QLatin1String("audio") || kind == QLatin1String("voice")
        || kind == QLatin1String("file") || kind == QLatin1String("sticker");
}

QJsonObject relationsJson(const QVariantMap &row)
{
    QJsonObject relations;
    const QString replyTo = rowText(row, "replyTo");
    if (!replyTo.isEmpty())
        relations.insert(QStringLiteral("reply_to"), replyTo);
    const QString threadRoot = rowText(row, "threadRoot");
    if (!threadRoot.isEmpty())
        relations.insert(QStringLiteral("thread_root"), threadRoot);
    if (rowBool(row, "edited")) {
        relations.insert(QStringLiteral("edited"), true);
        const QString replacedBy = rowText(row, "replacedBy");
        if (!replacedBy.isEmpty())
            relations.insert(QStringLiteral("replaced_by"), replacedBy);
    }
    return relations;
}

}

QJsonObject recordFromWalkRow(const QVariantMap &row, const QString &roomId,
                              qint64 mediaOrdinal)
{
    const QString kind = rowText(row, "kind");
    const bool redacted = kind == QLatin1String("redacted");
    const bool undecryptable = kind == QLatin1String("undecryptable");
    // The walk row already shows edit-applied content; formatted HTML and the
    // opaque media handle never enter the archive.
    QString body = undecryptable ? QString() : rowText(row, "body");
    if (redacted)
        body.clear();
    QJsonObject record;
    record.insert(QStringLiteral("type"), QStringLiteral("record"));
    record.insert(QStringLiteral("version"), kArchiveFormatVersion);
    record.insert(QStringLiteral("room_id"), roomId);
    record.insert(QStringLiteral("event_id"), rowText(row, "eventId"));
    record.insert(QStringLiteral("sender"), rowText(row, "sender"));
    record.insert(QStringLiteral("display_name"), rowText(row, "senderName"));
    record.insert(QStringLiteral("timestamp"), row.value(QStringLiteral("timestampMs")).toLongLong());
    record.insert(QStringLiteral("kind"), kind);
    record.insert(QStringLiteral("body"), body);
    record.insert(QStringLiteral("redacted"), redacted);
    record.insert(QStringLiteral("undecryptable"), undecryptable);
    if (rowBool(row, "edited")) {
        record.insert(QStringLiteral("edited"), true);
        const QString replacedBy = rowText(row, "replacedBy");
        if (!replacedBy.isEmpty())
            record.insert(QStringLiteral("replaced_by"), replacedBy);
    }
    const QJsonObject relations = relationsJson(row);
    if (!relations.isEmpty())
        record.insert(QStringLiteral("relations"), relations);
    const bool attachment = isAttachmentWalkKind(kind) && !redacted && !undecryptable;
    if (attachment && mediaOrdinal >= 0)
        record.insert(QStringLiteral("media_ordinal"), mediaOrdinal);
    const QString filename = rowText(row, "filename");
    if (attachment && !filename.isEmpty()) {
        record.insert(QStringLiteral("filename"), filename);
        record.insert(QStringLiteral("mimetype"), rowText(row, "mimetype"));
        record.insert(QStringLiteral("size"), row.value(QStringLiteral("size")).toLongLong());
    }
    return record;
}

QByteArray recordLineFromWalkRow(const QVariantMap &row, const QString &roomId,
                                 qint64 mediaOrdinal)
{
    return QJsonDocument(recordFromWalkRow(row, roomId, mediaOrdinal))
        .toJson(QJsonDocument::Compact);
}

bool isValidRecordLine(const QByteArray &line)
{
    if (line.isEmpty() || line.size() > kMaxRecordBytes || line.contains('\n')
        || line.contains('\r'))
        return false;
    const QJsonDocument doc = QJsonDocument::fromJson(line);
    if (!doc.isObject())
        return false;
    const QJsonObject object = doc.object();
    if (object.value(QStringLiteral("type")).toString() != QLatin1String("record"))
        return false;
    const QJsonValue version = object.value(QStringLiteral("version"));
    if (!version.isDouble() || version.toDouble() != kArchiveFormatVersion)
        return false;
    if (!object.value(QStringLiteral("body")).isString()
        || object.value(QStringLiteral("room_id")).toString().isEmpty()
        || !object.value(QStringLiteral("room_id")).isString()
        || object.value(QStringLiteral("event_id")).toString().isEmpty()
        || !object.value(QStringLiteral("event_id")).isString())
        return false;
    const bool redacted = object.value(QStringLiteral("redacted")).isBool()
        && object.value(QStringLiteral("redacted")).toBool();
    const bool undecryptable = object.value(QStringLiteral("undecryptable")).isBool()
        && object.value(QStringLiteral("undecryptable")).toBool();
    if ((redacted || undecryptable) && !object.value(QStringLiteral("body")).toString().isEmpty())
        return false;
    if (object.contains(QStringLiteral("media_ordinal"))) {
        const QJsonValue ordinal = object.value(QStringLiteral("media_ordinal"));
        if (!ordinal.isDouble() || ordinal.toDouble() < 0
            || ordinal.toDouble() != std::floor(ordinal.toDouble()))
            return false;
    }
    return true;
}

QJsonObject formatJson(const QString &archiveId, const QString &scope)
{
    QJsonObject format;
    format.insert(QStringLiteral("version"), kArchiveFormatVersion);
    format.insert(QStringLiteral("archive_id"), archiveId);
    format.insert(QStringLiteral("scope"), scope);
    return format;
}

QJsonObject roomCoverageJson(const RoomCoverage &coverage)
{
    QJsonObject out;
    out.insert(QStringLiteral("ordinal"), coverage.ordinal);
    out.insert(QStringLiteral("room_id"), coverage.roomId);
    out.insert(QStringLiteral("name"), coverage.name);
    out.insert(QStringLiteral("requested_from_ms"), coverage.requestedFromMs);
    out.insert(QStringLiteral("requested_to_ms"), coverage.requestedToMs);
    out.insert(QStringLiteral("first_event_id"), coverage.firstEventId);
    out.insert(QStringLiteral("last_event_id"), coverage.lastEventId);
    out.insert(QStringLiteral("first_ts_ms"), coverage.firstTsMs);
    out.insert(QStringLiteral("last_ts_ms"), coverage.lastTsMs);
    out.insert(QStringLiteral("readable_start_reached"), coverage.readableStartReached);
    out.insert(QStringLiteral("stop_reason"), coverage.stopReason);
    QJsonArray gaps;
    for (const QString &gap : coverage.gaps)
        gaps.append(gap);
    out.insert(QStringLiteral("gaps"), gaps);
    out.insert(QStringLiteral("messages"), coverage.messagesObserved);
    out.insert(QStringLiteral("undecryptable"), coverage.undecryptable);
    out.insert(QStringLiteral("redacted"), coverage.redacted);
    out.insert(QStringLiteral("unresolved_edits"), coverage.unresolvedEdits);
    out.insert(QStringLiteral("media_included"), coverage.mediaIncluded);
    out.insert(QStringLiteral("media_failed"), coverage.mediaFailed);
    out.insert(QStringLiteral("media_omitted"), coverage.mediaOmitted);
    out.insert(QStringLiteral("complete"), coverage.complete());
    if (!coverage.incompleteReason.isEmpty())
        out.insert(QStringLiteral("incomplete_reason"), coverage.incompleteReason);
    return out;
}

QJsonObject coverageJson(const QList<RoomCoverage> &rooms)
{
    bool complete = !rooms.isEmpty();
    QJsonArray roomArray;
    for (const RoomCoverage &room : rooms) {
        complete = complete && room.complete();
        roomArray.append(roomCoverageJson(room));
    }
    QJsonObject out;
    out.insert(QStringLiteral("complete"), complete);
    out.insert(QStringLiteral("rooms"), roomArray);
    return out;
}

bool manifestVersionSupported(const QJsonObject &manifest)
{
    return manifest.value(QStringLiteral("version")).toInt(-1) == kArchiveFormatVersion;
}

bool verifyEntryDigests(const QList<EntryDigest> &expected,
                        const QList<EntryDigest> &actual)
{
    if (expected.size() != actual.size())
        return false;
    QList<bool> consumed(actual.size(), false);
    for (const EntryDigest &want : expected) {
        qsizetype match = -1;
        for (qsizetype i = 0; i < actual.size(); ++i) {
            if (!consumed.at(i) && actual.at(i) == want) {
                match = i;
                break;
            }
        }
        if (match < 0)
            return false;
        consumed[match] = true;
    }
    return true;
}

QVariantMap stopReasonCoverage(const QString &stopReason, qint64 requestedFromMs)
{
    Q_UNUSED(requestedFromMs);
    QVariantMap out;
    bool readableStart = false;
    QString incomplete;
    if (stopReason == QLatin1String("start") || stopReason == QLatin1String("history_end")) {
        readableStart = true;
    } else if (stopReason == QLatin1String("cap")) {
        incomplete = QStringLiteral("cap");
    } else if (stopReason == QLatin1String("stalled")) {
        incomplete = QStringLiteral("stalled");
    } else if (stopReason == QLatin1String("limit")) {
        incomplete = QStringLiteral("limit");
    } else if (stopReason == QLatin1String("date")) {
        incomplete = QStringLiteral("date");
    } else if (!stopReason.isEmpty()) {
        incomplete = QStringLiteral("network");
    } else {
        incomplete = QStringLiteral("not_finished");
    }
    out.insert(QStringLiteral("readableStartReached"), readableStart);
    out.insert(QStringLiteral("incompleteReason"), incomplete);
    return out;
}

RoomCoverage *ArchiveCoverageTracker::findRoom(int ordinal)
{
    for (RoomCoverage &room : m_rooms) {
        if (room.ordinal == ordinal)
            return &room;
    }
    return nullptr;
}

void ArchiveCoverageTracker::beginRoom(int ordinal, const QString &roomId,
                                       const QString &name, qint64 requestedFromMs,
                                       qint64 requestedToMs)
{
    if (findRoom(ordinal))
        return;
    RoomCoverage coverage;
    coverage.ordinal = ordinal;
    coverage.roomId = roomId;
    coverage.name = name;
    coverage.requestedFromMs = requestedFromMs;
    coverage.requestedToMs = requestedToMs;
    coverage.incompleteReason = QStringLiteral("not_finished");
    m_rooms.append(coverage);
}

void ArchiveCoverageTracker::observeRow(int ordinal, const QVariantMap &row)
{
    RoomCoverage *room = findRoom(ordinal);
    if (!room)
        return;
    const QString kind = rowText(row, "kind");
    const QString eventId = rowText(row, "eventId");
    const qint64 ts = row.value(QStringLiteral("timestampMs")).toLongLong();
    if (room->messagesObserved == 0 || ts < room->firstTsMs) {
        room->firstTsMs = ts;
        room->firstEventId = eventId;
    }
    if (room->messagesObserved == 0 || ts > room->lastTsMs) {
        room->lastTsMs = ts;
        room->lastEventId = eventId;
    }
    ++room->messagesObserved;
    if (kind == QLatin1String("undecryptable"))
        ++room->undecryptable;
    if (kind == QLatin1String("redacted"))
        ++room->redacted;
}

void ArchiveCoverageTracker::finishRoom(int ordinal, const QString &stopReason,
                                        int undecryptableTotal, int unresolvedEdits)
{
    RoomCoverage *room = findRoom(ordinal);
    if (!room)
        return;
    room->stopReason = stopReason;
    const QVariantMap mapped = stopReasonCoverage(stopReason, room->requestedFromMs);
    room->readableStartReached = mapped.value(QStringLiteral("readableStartReached")).toBool();
    room->incompleteReason = mapped.value(QStringLiteral("incompleteReason")).toString();
    if (room->incompleteReason.isEmpty() && !room->gaps.isEmpty())
        room->incompleteReason = QStringLiteral("gap");
    if (undecryptableTotal > room->undecryptable)
        room->undecryptable = undecryptableTotal;
    room->unresolvedEdits = unresolvedEdits;
}

void ArchiveCoverageTracker::noteMedia(int ordinal, MediaOutcome outcome)
{
    RoomCoverage *room = findRoom(ordinal);
    if (!room)
        return;
    switch (outcome) {
    case MediaOutcome::Included:
        ++room->mediaIncluded;
        break;
    case MediaOutcome::Failed:
        ++room->mediaFailed;
        break;
    case MediaOutcome::Omitted:
        ++room->mediaOmitted;
        break;
    }
}

void ArchiveCoverageTracker::noteRedacted(int ordinal)
{
    if (RoomCoverage *room = findRoom(ordinal))
        ++room->redacted;
}

void ArchiveCoverageTracker::noteGap(int ordinal, const QString &gap)
{
    if (RoomCoverage *room = findRoom(ordinal))
        room->gaps.append(gap);
}

RoomCoverage ArchiveCoverageTracker::room(int ordinal) const
{
    for (const RoomCoverage &candidate : m_rooms) {
        if (candidate.ordinal == ordinal)
            return candidate;
    }
    return {};
}

QList<RoomCoverage> ArchiveCoverageTracker::rooms() const
{
    return m_rooms;
}

bool ArchiveCoverageTracker::complete() const
{
    if (m_rooms.isEmpty())
        return false;
    for (const RoomCoverage &room : m_rooms) {
        if (!room.complete())
            return false;
    }
    return true;
}

int ArchiveCoverageTracker::totalMediaOmitted() const
{
    int total = 0;
    for (const RoomCoverage &room : m_rooms)
        total += room.mediaOmitted;
    return total;
}

int ArchiveCoverageTracker::totalMediaFailed() const
{
    int total = 0;
    for (const RoomCoverage &room : m_rooms)
        total += room.mediaFailed;
    return total;
}

}
