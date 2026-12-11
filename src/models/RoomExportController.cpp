#include "models/RoomExportController.h"

#include "app/FileLauncher.h"
#include "matrix/MatrixClient.h"
#include "storage/AppDataPaths.h"
#include "storage/AtomicFilePublish.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTimeZone>

#include <algorithm>
#include <filesystem>
#include <system_error>

Q_LOGGING_CATEGORY(lcRoomExport, "lightning.roomexport")

namespace {
const char *formatName(roomexport::Format format)
{
    switch (format) {
    case roomexport::Format::Json: return "json";
    case roomexport::Format::Html: return "html";
    case roomexport::Format::PlainText: break;
    }
    return "text";
}

roomexport::Format formatFromName(const QString &name)
{
    if (name == QLatin1String("json"))
        return roomexport::Format::Json;
    if (name == QLatin1String("text"))
        return roomexport::Format::PlainText;
    return roomexport::Format::Html;
}

QJsonObject entryToJson(const RoomExportController::JournalEntry &e)
{
    QJsonObject o;
    o.insert(QStringLiteral("account"), e.account);
    o.insert(QStringLiteral("roomId"), e.roomId);
    o.insert(QStringLiteral("roomName"), e.roomName);
    o.insert(QStringLiteral("exportedBy"), e.exportedBy);
    o.insert(QStringLiteral("filePath"), e.filePath);
    o.insert(QStringLiteral("format"), e.format);
    o.insert(QStringLiteral("range"), e.range);
    o.insert(QStringLiteral("limit"), double(e.limit));
    o.insert(QStringLiteral("fromMs"), double(e.fromMs));
    o.insert(QStringLiteral("toMs"), double(e.toMs));
    o.insert(QStringLiteral("encrypted"), e.encrypted);
    o.insert(QStringLiteral("allowEncryptedPlaintext"),
             e.allowEncryptedPlaintext);
    o.insert(QStringLiteral("use24HourClock"), e.use24HourClock);
    o.insert(QStringLiteral("includeAttachments"), e.includeAttachments);
    o.insert(QStringLiteral("attachmentBudgetBytes"),
             double(e.attachmentBudgetBytes));
    o.insert(QStringLiteral("state"), e.state);
    o.insert(QStringLiteral("startedMs"), double(e.startedMs));
    o.insert(QStringLiteral("updatedMs"), double(e.updatedMs));
    o.insert(QStringLiteral("written"), e.written);
    o.insert(QStringLiteral("attachmentsDone"), e.attachmentsDone);
    o.insert(QStringLiteral("attachmentsTotal"), e.attachmentsTotal);
    o.insert(QStringLiteral("partialPath"), e.partialPath);
    return o;
}

RoomExportController::JournalEntry entryFromJson(const QJsonObject &o)
{
    RoomExportController::JournalEntry e;
    e.account = o.value(QStringLiteral("account")).toString();
    e.roomId = o.value(QStringLiteral("roomId")).toString();
    e.roomName = o.value(QStringLiteral("roomName")).toString();
    e.exportedBy = o.value(QStringLiteral("exportedBy")).toString();
    e.filePath = o.value(QStringLiteral("filePath")).toString();
    e.format = o.value(QStringLiteral("format")).toString();
    e.range = o.value(QStringLiteral("range")).toInt();
    e.limit = qint64(o.value(QStringLiteral("limit")).toDouble());
    e.fromMs = qint64(o.value(QStringLiteral("fromMs")).toDouble());
    e.toMs = qint64(o.value(QStringLiteral("toMs")).toDouble());
    e.encrypted = o.value(QStringLiteral("encrypted")).toBool();
    e.allowEncryptedPlaintext =
        o.value(QStringLiteral("allowEncryptedPlaintext")).toBool();
    e.use24HourClock = o.value(QStringLiteral("use24HourClock")).toBool();
    e.includeAttachments =
        o.value(QStringLiteral("includeAttachments")).toBool();
    e.attachmentBudgetBytes =
        qint64(o.value(QStringLiteral("attachmentBudgetBytes")).toDouble());
    e.state = o.value(QStringLiteral("state")).toString();
    e.startedMs = qint64(o.value(QStringLiteral("startedMs")).toDouble());
    e.updatedMs = qint64(o.value(QStringLiteral("updatedMs")).toDouble());
    e.written = o.value(QStringLiteral("written")).toInt();
    e.attachmentsDone = o.value(QStringLiteral("attachmentsDone")).toInt();
    e.attachmentsTotal = o.value(QStringLiteral("attachmentsTotal")).toInt();
    e.partialPath = o.value(QStringLiteral("partialPath")).toString();
    return e;
}
}

RoomExportController::RoomExportController(QObject *parent)
    : QObject(parent)
{
}

RoomExportController::~RoomExportController()
{
    if (m_client) {
        disconnect(m_client, nullptr, this, nullptr);
        if (m_handleOp != 0)
            m_client->cancelRoomExport(m_handleOp);
        if (m_fetchOp != 0)
            m_client->cancelMediaFetch(m_fetchOp);
    }
}

void RoomExportController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    const quint64 generation = ++m_clientGeneration;
    const bool retiring = m_busy;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    if (retiring)
        retireForClientChange();
    m_client = client;
    if (m_client) {
        connect(m_client.data(), &MatrixClient::roomExportPage, this,
                [this, generation](quint64 id, const QString &room,
                    const QVariantList &rows, qint64 total, qint64 scanned,
                    qint64 undecryptable, bool done, const QString &reason,
                    bool encrypted, qint64 unresolved) {
            if (m_client && generation == m_clientGeneration)
                onPage(id, room, rows, total, scanned, undecryptable,
                       done, reason, encrypted, unresolved);
        });
        connect(m_client.data(), &MatrixClient::roomExportFailed, this,
                [this, generation](quint64 id, const QString &room,
                                   const QString &message) {
            if (m_client && generation == m_clientGeneration)
                onWalkFailed(id, room, message);
        });
        connect(m_client.data(), &MatrixClient::operationCancelled, this,
                [this, generation](quint64 id) {
            if (m_client && generation == m_clientGeneration)
                onOperationCancelled(id);
        });
        connect(m_client.data(), &MatrixClient::mediaReady, this,
                [this, generation](quint64 id, const QString &, int,
                       const QByteArray &bytes, const QString &, const QString &) {
            if (m_client && generation == m_clientGeneration)
                onMediaReady(id, bytes);
        });
        connect(m_client.data(), &MatrixClient::mediaFailed, this,
                [this, generation](quint64 id, const QString &, int, const QString &) {
            if (m_client && generation == m_clientGeneration)
                onMediaFailed(id);
        });
        connect(m_client.data(), &MatrixClient::loggedOut, this, [this, generation] {
            if (!m_client || generation != m_clientGeneration)
                return;
            if (m_busy)
                forceCancel();
            clearResult();
            refreshResumable();
            Q_EMIT availabilityChanged();
        });
        connect(m_client.data(), &MatrixClient::loginSucceeded, this, [this, generation] {
            if (!m_client || generation != m_clientGeneration)
                return;
            loadJournal();
            Q_EMIT availabilityChanged();
        });
    }
    loadJournal();
    if (retiring)
        Q_EMIT stateChanged();
    Q_EMIT availabilityChanged();
}

bool RoomExportController::historyAvailable() const
{
    return m_client && m_client->supportsRoomExportWalk();
}

TimelineEvent RoomExportController::eventFromWalkRow(const QVariantMap &row,
                                                     const QString &roomId)
{
    TimelineEvent e;
    e.eventId = row.value(QStringLiteral("eventId")).toString();
    e.roomId = roomId;
    e.sender = row.value(QStringLiteral("sender")).toString();
    e.senderDisplayName = row.value(QStringLiteral("senderName")).toString();
    e.timestamp = QDateTime::fromMSecsSinceEpoch(
        row.value(QStringLiteral("timestampMs")).toLongLong(), QTimeZone::UTC);
    e.body = row.value(QStringLiteral("body")).toString();
    e.formattedBody = row.value(QStringLiteral("formattedBody")).toString();
    e.threadRootId = row.value(QStringLiteral("threadRoot")).toString();
    e.replyToEventId = row.value(QStringLiteral("replyTo")).toString();
    e.edited = row.value(QStringLiteral("edited")).toBool();
    e.replacementEventId = row.value(QStringLiteral("replacedBy")).toString();
    e.status = TimelineEvent::Sent;

    const QString kind = row.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("notice")) {
        e.type = TimelineEvent::Notice;
    } else if (kind == QLatin1String("emote")) {
        e.type = TimelineEvent::Emote;
    } else if (kind == QLatin1String("image")) {
        e.type = TimelineEvent::Image;
    } else if (kind == QLatin1String("video")) {
        e.type = TimelineEvent::Video;
    } else if (kind == QLatin1String("audio")
               || kind == QLatin1String("voice")) {
        e.type = TimelineEvent::Audio;
        e.mediaIsVoice = kind == QLatin1String("voice");
    } else if (kind == QLatin1String("file")) {
        e.type = TimelineEvent::File;
    } else if (kind == QLatin1String("sticker")) {
        e.type = TimelineEvent::Sticker;
    } else if (kind == QLatin1String("poll")) {
        e.type = TimelineEvent::Poll;
    } else if (kind == QLatin1String("redacted")) {
        e.type = TimelineEvent::TextMessage;
        e.redacted = true;
        e.body.clear();
        e.formattedBody.clear();
    } else if (kind == QLatin1String("undecryptable")) {
        e.type = TimelineEvent::Unknown;
        e.undecryptable = true;
        e.isEncrypted = true;
    } else {
        e.type = TimelineEvent::TextMessage;
    }
    if (roomexport::isAttachment(e)) {
        e.mediaFilename = row.value(QStringLiteral("filename")).toString();
        e.mediaMimetype = row.value(QStringLiteral("mimetype")).toString();
        e.mediaSize = row.value(QStringLiteral("size")).toLongLong();
        e.mediaKey = row.value(QStringLiteral("mediaKey")).toString();
        e.mediaSourceAvailable = !e.mediaKey.isEmpty();
    }
    return e;
}

QString RoomExportController::rangeDescription(const Job &job,
                                               const QString &stopReason)
{
    QString out;
    switch (job.range) {
    case Range::Loaded:
        return QString();
    case Range::Latest:
        out = QStringLiteral("the latest %1 messages").arg(job.limit);
        break;
    case Range::All:
        out = QStringLiteral("every message from the start of the room");
        break;
    case Range::Between:
        if (!job.fromText.isEmpty() && !job.toText.isEmpty())
            out = QStringLiteral("the messages from %1 to %2")
                      .arg(job.fromText, job.toText);
        else if (!job.fromText.isEmpty())
            out = QStringLiteral("the messages from %1 on").arg(job.fromText);
        else
            out = QStringLiteral("the messages up to %1").arg(job.toText);
        break;
    }
    if (stopReason == QLatin1String("cap"))
        out += QStringLiteral(" (stopped at the 100,000-message limit)");
    else if (stopReason == QLatin1String("stalled"))
        out += QStringLiteral(" (incomplete: the server stopped returning older history)");
    else if (stopReason == QLatin1String("history_end"))
        out += QStringLiteral(" (as far back as this account can read)");
    return out;
}

QString RoomExportController::start(const Job &job)
{
    if (m_busy)
        return tr("An export is already running.");
    if (job.roomId.isEmpty())
        return tr("No room is open.");
    if (job.filePath.isEmpty())
        return tr("Choose a file on this computer.");

    reset();
    m_job = job;
    m_resultMessage.clear();
    m_resultPath.clear();
    m_resultOk = false;
    m_busy = true;

    if (job.range == Range::Loaded) {
        m_events = job.loadedEvents;
        int undecryptable = 0;
        for (const TimelineEvent &e : std::as_const(m_events)) {
            if (roomexport::isExportable(e) && e.undecryptable)
                ++undecryptable;
        }
        m_job.options.undecryptableCount = undecryptable;
        Q_EMIT stateChanged();
        beginWriting();
        return QString();
    }

    if (!historyAvailable()) {
        reset();
        Q_EMIT stateChanged();
        return tr("This account cannot read room history for an export.");
    }
    m_walkOp = m_client->startRoomExport(job.roomId, int(job.range),
                                         job.limit, job.fromMs, job.toMs);
    if (m_walkOp == 0) {
        reset();
        Q_EMIT stateChanged();
        return tr("Could not start reading the room's history.");
    }
    m_handleOp = m_walkOp;
    setPhase(QStringLiteral("walking"));
    setProgress(tr("Reading the room's history…"));
    m_journalWritten = 0;
    writeJournalEntry(QStringLiteral("walking"));
    Q_EMIT stateChanged();
    return QString();
}

void RoomExportController::onPage(quint64 opId, const QString &roomId,
                                  const QVariantList &rows, qint64 rowsTotal,
                                  qint64 scannedTotal, qint64 undecryptable,
                                  bool done, const QString &stopReason,
                                  bool encryptedRoom, qint64 editsUnresolved)
{
    Q_UNUSED(scannedTotal);
    Q_UNUSED(encryptedRoom);
    if (!m_busy || opId == 0 || opId != m_walkOp || roomId != m_job.roomId)
        return;
    if (m_cancelPending) {
        if (!done)
            return;
        // The walk finished before the stop was confirmed; no final file has
        // been committed, so the cancellation still wins.
        m_walkOp = 0;
        if (m_fetchOp == 0)
            finishCancel(true);
        return;
    }
    for (const QVariant &value : rows)
        m_newestFirst.append(eventFromWalkRow(value.toMap(), m_job.roomId));
    if (m_job.range == Range::Latest) {
        setProgress(tr("Fetched %1 of %2 messages…")
                        .arg(rowsTotal).arg(m_job.limit));
    } else {
        setProgress(tr("Fetched %1 messages…").arg(rowsTotal));
    }
    writeJournalEntry(QStringLiteral("walking"));
    if (!done)
        return;

    m_walkOp = 0;
    m_stopReason = stopReason;
    m_editsUnresolved = editsUnresolved;
    m_events.reserve(m_newestFirst.size());
    for (auto it = m_newestFirst.crbegin(); it != m_newestFirst.crend(); ++it)
        m_events.append(*it);
    m_newestFirst.clear();
    m_job.options.undecryptableCount = int(undecryptable);
    m_job.options.reachesStartOfRoom = stopReason == QLatin1String("start");
    m_job.options.editsUnresolved = editsUnresolved;
    beginWriting();
}

void RoomExportController::onWalkFailed(quint64 opId, const QString &roomId,
                                        const QString &message)
{
    if (!m_busy || opId == 0 || opId != m_walkOp || roomId != m_job.roomId)
        return;
    // Not the reason text: a transport error can quote the request URL, which
    // names the room.
    Q_UNUSED(message);
    qCWarning(lcRoomExport) << "history walk failed";
    m_walkOp = 0;
    if (m_cancelPending) {
        finishCancel(true);
        return;
    }
    fail(tr("Could not read the room's history. Try again later."));
}

bool RoomExportController::openSaveFile()
{
    const QFileInfo target(m_job.filePath);
    m_targetExisted = target.exists();
    QString output = m_job.filePath;
    if (m_job.format == roomexport::Format::Html) {
        // A cancelled HTML writer must never commit to the final name. Keep
        // its QSaveFile in a private, same-filesystem staging directory.
        if ((m_targetExisted && (!target.isFile() || !target.isWritable()))
            || (target.isSymLink() && !m_targetExisted)) {
            fail(tr("Could not write that file."));
            return false;
        }
        m_finalPath = target.isSymLink() ? target.canonicalFilePath()
                                         : target.absoluteFilePath();
        m_finalPermissions = m_targetExisted ? target.permissions()
            : QFileDevice::ReadOwner | QFileDevice::WriteOwner;
        m_stagingDir = std::make_unique<QTemporaryDir>(
            QFileInfo(m_finalPath).absolutePath()
            + QStringLiteral("/.lightning-export-XXXXXX"));
        if (!m_stagingDir->isValid()) {
            fail(tr("Could not write that file."));
            return false;
        }
        m_stagingPath = m_stagingDir->filePath(QStringLiteral("export"));
        output = m_stagingPath;
    }
    m_file = std::make_unique<QSaveFile>(output);
    if (!m_file->open(QIODevice::WriteOnly)) {
        fail(tr("Could not write that file."));
        return false;
    }
    if ((!m_targetExisted || m_stagingDir)
        && !m_file->setPermissions(QFile::ReadOwner | QFile::WriteOwner)) {
        fail(tr("Could not write that file."));
        return false;
    }
    return true;
}

bool RoomExportController::commitSaveFile()
{
    if (!m_file->commit())
        return false;
    if (!m_stagingDir)
        return true;
    if (!QFile::setPermissions(m_stagingPath, m_finalPermissions))
        return false;
    // A name that did not exist when staging began was not an overwrite
    // target. A later arrival must not be replaced, even on success.
    if (!m_targetExisted)
        return lightning::filepublish::publishNoReplace(m_stagingPath, m_finalPath)
            == lightning::filepublish::Result::Done;
    std::error_code error;
    std::filesystem::rename(QFileInfo(m_stagingPath).filesystemAbsoluteFilePath(),
                            QFileInfo(m_finalPath).filesystemAbsoluteFilePath(),
                            error);
    return !error;
}

QString RoomExportController::publishPartial()
{
    if (!m_stagingDir || !m_file->commit())
        return {};
    const QString target = partialPathFor(m_job.filePath);
    if (target.isEmpty())
        return {};
    using lightning::filepublish::Result;
    const QFileInfo info(target);
    for (int n = 0; n < 1000; ++n) {
        const QString candidate = n == 0 ? target
            : QDir(info.absolutePath()).filePath(
                info.completeBaseName() + QStringLiteral(" (%1)").arg(n)
                    + (info.suffix().isEmpty() ? QString()
                        : QLatin1Char('.') + info.suffix()));
        const Result result = lightning::filepublish::publishNoReplace(
            m_stagingPath, candidate);
        if (result == Result::Done)
            return candidate;
        if (result != Result::NameTaken)
            return {};
    }
    return {};
}

void RoomExportController::beginWriting()
{
    roomexport::Options &options = m_job.options;
    switch (m_job.range) {
    case Range::Loaded:
        options.scope = QStringLiteral("loaded-timeline");
        break;
    case Range::Latest:
        options.scope = QStringLiteral("latest");
        break;
    case Range::All:
        options.scope = QStringLiteral("from-beginning");
        break;
    case Range::Between:
        options.scope = QStringLiteral("date-range");
        break;
    }
    options.termination = m_job.range == Range::Loaded
        ? QStringLiteral("loaded") : m_stopReason;
    options.rangeDescription = rangeDescription(m_job, m_stopReason);
    const bool textAllowed =
        !options.encrypted || options.allowEncryptedPlaintext;
    // Attachments are an HTML feature, and decrypted media is private content
    // that the plaintext opt-in governs as much as the text.
    options.includeAttachments = options.includeAttachments
        && m_job.format == roomexport::Format::Html && textAllowed;

    if (m_job.format != roomexport::Format::Html) {
        // One commit, no resumable tail: nothing to journal.
        dropJournalEntry(m_client ? m_client->currentUserId() : QString(),
                         m_job.roomId, m_job.filePath);
        writeTextOrJson();
        return;
    }

    if (!openSaveFile())
        return;
    m_writer = std::make_unique<roomexport::HtmlWriter>(m_file.get(), options);
    QHash<QString, QString> names;
    for (const TimelineEvent &e : std::as_const(m_events)) {
        if (!e.senderDisplayName.trimmed().isEmpty())
            names.insert(e.sender, e.senderDisplayName.trimmed());
    }
    m_writer->setDisplayNames(names);
    m_writer->writeHeader(roomexport::exportableCount(m_events));

    m_budgetLeft = options.attachmentBudgetBytes;
    m_attachmentsTotal = 0;
    for (const TimelineEvent &e : std::as_const(m_events)) {
        if (roomexport::isExportable(e) && wantsFetch(e))
            ++m_attachmentsTotal;
    }
    m_index = 0;
    setPhase(m_attachmentsTotal > 0 ? QStringLiteral("attachments")
                                    : QStringLiteral("writing"));
    setProgress(tr("Writing the file…"));
    writeJournalEntry(QStringLiteral("writing"));
    scheduleStep();
}

void RoomExportController::writeTextOrJson()
{
    setPhase(QStringLiteral("writing"));
    setProgress(tr("Writing the file…"));
    const QByteArray bytes =
        roomexport::render(m_events, m_job.options, m_job.format).toUtf8();
    if (!openSaveFile())
        return;
    if (m_file->write(bytes) != bytes.size()) {
        fail(tr("Could not finish writing that file."));
        return;
    }
    m_written = roomexport::exportableCount(m_events);
    if (!commitSaveFile()) {
        fail(tr("Could not finish writing that file."));
        return;
    }
    succeed();
}

bool RoomExportController::wantsFetch(const TimelineEvent &event) const
{
    return m_job.options.includeAttachments && roomexport::isAttachment(event)
        && !event.redacted && !event.mediaKey.isEmpty()
        && !roomexport::declaredSvg(event);
}

roomexport::Attachment
RoomExportController::unfetchedAttachment(const TimelineEvent &event) const
{
    roomexport::Attachment a;
    if (!m_job.options.includeAttachments || !roomexport::isAttachment(event))
        return a;
    if (roomexport::declaredSvg(event))
        a.state = roomexport::AttachmentState::Svg;
    else if (event.mediaKey.isEmpty())
        a.state = roomexport::AttachmentState::Unavailable;
    return a;
}

void RoomExportController::scheduleStep()
{
    const quint64 generation = m_generation;
    QMetaObject::invokeMethod(this, [this, generation] {
        if (generation == m_generation && m_busy && !m_cancelPending)
            step();
    }, Qt::QueuedConnection);
}

void RoomExportController::step()
{
    if (!m_writer || m_fetchOp != 0 || m_writingPayload || m_cancelPending)
        return;
    for (int n = 0; n < kRowsPerTick; ++n) {
        if (m_index >= m_events.size()) {
            finishWriting();
            return;
        }
        const TimelineEvent &event = m_events.at(m_index);
        if (!roomexport::isExportable(event)) {
            ++m_index;
            continue;
        }
        if (wantsFetch(event)) {
            const qint64 declared = event.mediaSize;
            if (declared > m_budgetLeft) {
                ++m_attachmentsDone;
                roomexport::Attachment over;
                over.state = roomexport::AttachmentState::OverLimit;
                m_writer->writeEvent(event, over);
                ++m_written;
                ++m_index;
                continue;
            }
            setProgress(tr("Downloading attachments %1 of %2…")
                            .arg(m_attachmentsDone + 1)
                            .arg(m_attachmentsTotal));
            m_fetchOp = m_client ? m_client->fetchMedia(event.mediaKey, 0, 2)
                                 : 0;
            if (m_fetchOp == 0) {
                ++m_attachmentsDone;
                roomexport::Attachment failed;
                failed.state = roomexport::AttachmentState::Failed;
                m_writer->writeEvent(event, failed);
                ++m_written;
                ++m_index;
                continue;
            }
            return;
        }
        m_writer->writeEvent(event, unfetchedAttachment(event));
        ++m_written;
        ++m_index;
        if (!m_writer->ok()) {
            fail(tr("Could not write that file."));
            return;
        }
    }
    if (m_written - m_journalWritten >= 1000)
        writeJournalEntry(QStringLiteral("writing"));
    scheduleStep();
}

void RoomExportController::onMediaReady(quint64 opId, const QByteArray &bytes)
{
    if (!m_busy || opId == 0 || opId != m_fetchOp)
        return;
    m_fetchOp = 0;
    if (m_cancelPending) {
        finishCancel(true);
        return;
    }
    ++m_attachmentsDone;
    roomexport::Attachment attachment;
    const TimelineEvent &event = m_events.at(m_index);
    if (bytes.isEmpty()) {
        attachment.state = roomexport::AttachmentState::Failed;
    } else if (roomexport::refusedAsSvg(event, bytes)) {
        attachment.state = roomexport::AttachmentState::Svg;
    } else if (bytes.size() > m_budgetLeft) {
        attachment.state = roomexport::AttachmentState::OverLimit;
    } else {
        attachment.state = roomexport::AttachmentState::Embedded;
        attachment.bytes = bytes;
        m_budgetLeft -= bytes.size();
        ++m_attachmentsEmbedded;
    }
    writeRowChunked(event, attachment);
}

void RoomExportController::onMediaFailed(quint64 opId)
{
    if (!m_busy || opId == 0 || opId != m_fetchOp)
        return;
    m_fetchOp = 0;
    if (m_cancelPending) {
        finishCancel(true);
        return;
    }
    ++m_attachmentsDone;
    roomexport::Attachment failed;
    failed.state = roomexport::AttachmentState::Failed;
    writeRowChunked(m_events.at(m_index), failed);
}

void RoomExportController::writeRowChunked(
    const TimelineEvent &event, const roomexport::Attachment &attachment)
{
    if (m_writer->beginEvent(event, attachment) == 0) {
        ++m_written;
        ++m_index;
        if (!m_writer->ok()) {
            fail(tr("Could not write that file."));
            return;
        }
        scheduleStep();
        return;
    }
    m_writingPayload = true;
    writePayloadStep();
}

void RoomExportController::writePayloadStep()
{
    if (!m_writer)
        return;
    if (m_writer->writePayloadChunk(kPayloadChunkBytes)) {
        const quint64 generation = m_generation;
        QMetaObject::invokeMethod(this, [this, generation] {
            if (generation == m_generation && m_busy && !m_cancelPending)
                writePayloadStep();
        }, Qt::QueuedConnection);
        return;
    }
    m_writer->endEvent();
    m_writingPayload = false;
    ++m_written;
    ++m_index;
    if (!m_writer->ok()) {
        fail(tr("Could not write that file."));
        return;
    }
    scheduleStep();
}

void RoomExportController::finishWriting()
{
    m_writer->writeFooter();
    if (!m_writer->ok()) {
        fail(tr("Could not write that file."));
        return;
    }
    if (!commitSaveFile()) {
        fail(tr("Could not finish writing that file."));
        return;
    }
    succeed();
}

void RoomExportController::setPhase(const QString &phase)
{
    if (m_phase == phase)
        return;
    m_phase = phase;
    Q_EMIT stateChanged();
}

void RoomExportController::setProgress(const QString &text)
{
    if (m_progressText == text)
        return;
    m_progressText = text;
    Q_EMIT progressChanged();
}

void RoomExportController::succeed()
{
    qCInfo(lcRoomExport) << "room exported messages=" << m_written
                         << "format=" << formatName(m_job.format)
                         << "range=" << int(m_job.range)
                         << "encrypted=" << m_job.options.encrypted
                         << "text_included="
                         << (!m_job.options.encrypted
                             || m_job.options.allowEncryptedPlaintext)
                         << "attachments_embedded=" << m_attachmentsEmbedded
                         << "of" << m_attachmentsTotal
                         << "edits_unresolved=" << m_editsUnresolved;
    const int written = m_written;
    const int editsUnresolved = int(m_editsUnresolved);
    const QString path = m_job.filePath;
    dropJournalEntry(m_client ? m_client->currentUserId() : QString(),
                     m_job.roomId, m_job.filePath);
    reset();
    m_resultOk = true;
    m_resultPath = path;
    const QString name = QFileInfo(path).fileName();
    m_resultMessage = written == 1
        ? tr("Exported 1 event to %1.").arg(name)
        : tr("Exported %1 events to %2.").arg(written).arg(name);
    if (editsUnresolved > 0) {
        m_resultMessage += QLatin1Char(' ')
            + tr("%n edit(s) could not be applied; the edited message(s) are "
                 "shown in their original form.", nullptr, editsUnresolved);
    }
    Q_EMIT stateChanged();
    Q_EMIT finished(true, m_resultMessage);
}

void RoomExportController::fail(const QString &message)
{
    qCWarning(lcRoomExport) << "room export failed phase=" << m_phase;
    // Keep the job resumable: a read-only walk can be repeated, and a later
    // attempt reuses the media the store already kept.
    if (m_job.format == roomexport::Format::Html)
        writeJournalEntry(QStringLiteral("failed"));
    reset();
    m_resultOk = false;
    m_resultMessage = message;
    Q_EMIT stateChanged();
    Q_EMIT finished(false, m_resultMessage);
}

void RoomExportController::cancel()
{
    if (!m_busy || m_cancelPending)
        return;
    m_cancelPending = true;
    qCInfo(lcRoomExport) << "room export cancelled phase=" << m_phase;
    const quint64 generation = m_generation;
    requestBackendCancel();
    if (generation == m_generation && m_busy && m_cancelPending
        && m_walkOp == 0 && m_fetchOp == 0)
        finishCancel(true);
}

void RoomExportController::requestBackendCancel()
{
    if (!m_client)
        return;
    const quint64 generation = m_generation;
    const quint64 handleOp = m_handleOp;
    const quint64 fetchOp = m_fetchOp;
    if (handleOp != 0)
        m_client->cancelRoomExport(handleOp);
    if (generation == m_generation && m_client && fetchOp != 0
        && m_fetchOp == fetchOp)
        m_client->cancelMediaFetch(fetchOp);
}

void RoomExportController::forceCancel()
{
    if (!m_busy)
        return;
    m_cancelPending = true;
    const quint64 generation = m_generation;
    requestBackendCancel();
    if (generation == m_generation && m_busy)
        finishCancel(true);
}

void RoomExportController::retireForClientChange()
{
    if (!m_busy)
        return;
    // reset() asks the disconnected worker to stop; no old terminal is announced.
    finishCancel(false);
}

void RoomExportController::finishCancel(bool announce)
{
    if (!m_busy)
        return;
    m_cancelPending = true;
    // Keep the rows that reached disk under a name that admits it is partial;
    // never hand back a final-looking file. A file the user already had is
    // never replaced or moved.
    QString partial;
    if (!m_targetExisted && m_writer && m_file && m_written > 0) {
        if (!m_writingPayload)
            m_writer->writeFooter();
        if (m_writer->ok())
            partial = publishPartial();
    }
    const QString account = m_client ? m_client->currentUserId() : QString();
    if (partial.isEmpty()) {
        // A kept partial from an earlier run is the user's; only the record
        // goes.
        dropJournalEntry(account, m_job.roomId, m_job.filePath);
    } else {
        writeJournalEntry(QStringLiteral("cancelled"), partial);
    }
    reset();
    m_resultOk = false;
    if (!announce) {
        m_resultMessage.clear();
        m_resultPath.clear();
        return;
    }
    m_resultMessage = partial.isEmpty()
        ? tr("Export cancelled. No file was written.")
        : tr("Export cancelled. The partial export was kept as %1.")
              .arg(QFileInfo(partial).fileName());
    Q_EMIT stateChanged();
    Q_EMIT finished(false, m_resultMessage);
}

void RoomExportController::onOperationCancelled(quint64 opId)
{
    if (!m_busy || !m_cancelPending)
        return;
    if (opId == m_walkOp)
        m_walkOp = 0;
    else if (opId == m_fetchOp)
        m_fetchOp = 0;
    else
        return;
    if (m_walkOp == 0 && m_fetchOp == 0)
        finishCancel(true);
}

void RoomExportController::clearResult()
{
    if (m_resultMessage.isEmpty() && !m_resultOk)
        return;
    m_resultMessage.clear();
    m_resultPath.clear();
    m_resultOk = false;
    Q_EMIT stateChanged();
}

bool RoomExportController::showInFolder()
{
    if (!m_resultOk || m_resultPath.isEmpty())
        return false;
    if (!m_launcher)
        m_launcher = new FileLauncher(this);
    return m_launcher->showInFolder(m_resultPath);
}

void RoomExportController::reset()
{
    ++m_generation;
    // Disarm all local routing before requesting a possibly synchronous ack.
    const quint64 handleOp = m_handleOp;
    const quint64 fetchOp = m_fetchOp;
    m_walkOp = 0;
    m_handleOp = 0;
    m_fetchOp = 0;
    if (m_client) {
        if (handleOp != 0)
            m_client->cancelRoomExport(handleOp);
        if (fetchOp != 0)
            m_client->cancelMediaFetch(fetchOp);
    }
    m_writer.reset();
    if (m_file) {
        m_file->cancelWriting();
        m_file.reset();
    }
    m_stagingDir.reset();
    m_stagingPath.clear();
    m_finalPath.clear();
    m_finalPermissions = {};
    m_newestFirst.clear();
    m_events.clear();
    m_job = {};
    m_stopReason.clear();
    m_editsUnresolved = 0;
    m_index = 0;
    m_written = 0;
    m_writingPayload = false;
    m_budgetLeft = 0;
    m_attachmentsTotal = 0;
    m_attachmentsDone = 0;
    m_attachmentsEmbedded = 0;
    m_targetExisted = false;
    m_busy = false;
    m_cancelPending = false;
    m_phase.clear();
    if (!m_progressText.isEmpty()) {
        m_progressText.clear();
        Q_EMIT progressChanged();
    }
}

QString RoomExportController::partialPathFor(const QString &filePath)
{
    const QFileInfo info(filePath);
    const QString suffix = info.suffix();
    const QString base = info.completeBaseName();
    const QString dir = info.absolutePath();
    if (dir.isEmpty() || base.isEmpty())
        return {};
    const QString name = suffix.isEmpty()
        ? base + QStringLiteral(".partial")
        : base + QStringLiteral(".partial.") + suffix;
    return dir + QLatin1Char('/') + name;
}

QString RoomExportController::journalPath() const
{
    if (!m_client)
        return {};
    const QString account = m_client->currentUserId();
    if (account.isEmpty())
        return {};
    const QString root = matrix::app_data::accountRoot(account);
    if (root.isEmpty())
        return {};
    return root + QStringLiteral("/export-journal.json");
}

void RoomExportController::loadJournal()
{
    m_journal.clear();
    const QString path = journalPath();
    int present = 0;
    if (!path.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            const QJsonArray entries = doc.object()
                .value(QStringLiteral("entries")).toArray();
            present = int(entries.size());
            for (const QJsonValue &value : entries) {
                JournalEntry e = entryFromJson(value.toObject());
                if (!e.isValid())
                    continue;
                if (now - e.updatedMs > kJournalMaxAgeMs)
                    continue;
                m_journal.append(e);
            }
        }
        if (present > 0 && m_journal.size() != present)
            saveJournal();
    }
    refreshResumable();
}

void RoomExportController::saveJournal()
{
    const QString path = journalPath();
    if (path.isEmpty())
        return;
    if (m_journal.isEmpty()) {
        QFile::remove(path);
        return;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QJsonArray entries;
    for (const JournalEntry &e : std::as_const(m_journal))
        entries.append(entryToJson(e));
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("entries"), entries);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (!file.commit())
        return;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

void RoomExportController::writeJournalEntry(const QString &state,
                                               const QString &partialPath)
{
    if (!m_client || m_job.roomId.isEmpty() || m_job.filePath.isEmpty())
        return;
    if (m_job.range == Range::Loaded)
        return; // the loaded window cannot be rebuilt after a restart
    const QString account = m_client->currentUserId();
    if (account.isEmpty())
        return;
    JournalEntry e;
    e.account = account;
    e.roomId = m_job.roomId;
    e.roomName = m_job.options.roomName;
    e.exportedBy = m_job.options.exportedBy;
    e.filePath = m_job.filePath;
    e.format = QString::fromLatin1(formatName(m_job.format));
    e.range = int(m_job.range);
    e.limit = m_job.limit;
    e.fromMs = m_job.fromMs;
    e.toMs = m_job.toMs;
    e.encrypted = m_job.options.encrypted;
    e.allowEncryptedPlaintext = m_job.options.allowEncryptedPlaintext;
    e.use24HourClock = m_job.options.use24HourClock;
    e.includeAttachments = m_job.options.includeAttachments;
    e.attachmentBudgetBytes = m_job.options.attachmentBudgetBytes;
    e.state = state;
    e.partialPath = partialPath;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    e.startedMs = now;
    e.updatedMs = now;
    e.written = m_written;
    e.attachmentsDone = m_attachmentsDone;
    e.attachmentsTotal = m_attachmentsTotal;
    bool replaced = false;
    for (JournalEntry &existing : m_journal) {
        if (existing.account != account || existing.roomId != e.roomId
            || existing.filePath != e.filePath)
            continue;
        e.startedMs = existing.startedMs;
        if (state != QLatin1String("cancelled"))
            e.partialPath = existing.partialPath;
        existing = e;
        replaced = true;
        break;
    }
    if (!replaced)
        m_journal.append(e);
    m_journalWritten = m_written;
    saveJournal();
    refreshResumable();
}

void RoomExportController::dropJournalEntry(const QString &account,
                                            const QString &roomId,
                                            const QString &filePath)
{
    if (account.isEmpty() || roomId.isEmpty())
        return;
    bool changed = false;
    for (int i = 0; i < m_journal.size(); ++i) {
        if (m_journal.at(i).account != account
            || m_journal.at(i).roomId != roomId
            || m_journal.at(i).filePath != filePath)
            continue;
        // A published partial is user-owned; a persisted path alone cannot
        // authorize unlinking a file, especially after a restart.
        m_journal.removeAt(i);
        --i;
        changed = true;
    }
    if (changed) {
        saveJournal();
        refreshResumable();
    }
}

void RoomExportController::refreshResumable()
{
    const QString account = m_client ? m_client->currentUserId() : QString();
    const bool hadResumable = m_resumable.isValid();
    const QString before = m_resumable.roomId
        + QLatin1Char('\n') + QString::number(m_resumable.updatedMs);
    m_resumable = {};
    if (!account.isEmpty()) {
        for (const JournalEntry &e : std::as_const(m_journal)) {
            if (!e.isValid() || e.account != account)
                continue;
            if (!m_resumable.isValid() || e.updatedMs > m_resumable.updatedMs)
                m_resumable = e;
        }
    }
    const QString after = m_resumable.roomId
        + QLatin1Char('\n') + QString::number(m_resumable.updatedMs);
    // Busy jobs notify at start and settlement; do not allow a journal
    // notification to reenter cancellation while publishing a terminal.
    if (!m_busy && (hadResumable != m_resumable.isValid() || before != after))
        Q_EMIT stateChanged();
}

QString RoomExportController::resumeInterrupted()
{
    if (m_busy)
        return tr("An export is already running.");
    if (!m_resumable.isValid())
        return tr("No interrupted export is waiting.");
    const JournalEntry e = m_resumable;
    Job job;
    job.roomId = e.roomId;
    job.filePath = e.filePath;
    job.format = formatFromName(e.format);
    job.range = Range(e.range);
    job.limit = e.limit;
    job.fromMs = e.fromMs;
    job.toMs = e.toMs;
    job.options = roomexport::Options{};
    job.options.roomId = e.roomId;
    job.options.roomName = e.roomName;
    job.options.exportedBy = e.exportedBy;
    job.options.encrypted = e.encrypted;
    job.options.allowEncryptedPlaintext = e.allowEncryptedPlaintext;
    job.options.use24HourClock = e.use24HourClock;
    job.options.includeAttachments = e.includeAttachments;
    job.options.attachmentBudgetBytes = e.attachmentBudgetBytes;
    return start(job);
}

void RoomExportController::discardInterrupted()
{
    if (!m_resumable.isValid())
        return;
    dropJournalEntry(m_resumable.account, m_resumable.roomId, m_resumable.filePath);
}
