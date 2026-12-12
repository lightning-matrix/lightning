#include "backup/ArchiveExportController.h"

#include "backup/BackupFile.h"
#include "matrix/MatrixClient.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

std::atomic<bool> ArchiveExportController::s_processBusy{false};

namespace {

bool verifyPrivateStagingFile(const QString &path)
{
    const QFileInfo info(path);
    if (info.isSymLink() || !info.isFile())
        return false;
#ifdef Q_OS_UNIX
    struct stat st;
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0)
        return false;
    return S_ISREG(st.st_mode) && st.st_uid == ::geteuid() && (st.st_mode & 0777) == 0600;
#else
    return info.permissions()
        == (QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif
}

}

ArchiveExportController::ArchiveExportController(QObject *parent)
    : QObject(parent)
{
}

ArchiveExportController::~ArchiveExportController()
{
    if (m_busy) {
        if (m_client) {
            disconnect(m_client, nullptr, this, nullptr);
            if (m_walkOp != 0)
                m_client->cancelRoomExport(m_walkOp);
            if (m_fetchOp != 0)
                m_client->cancelMediaFetch(m_fetchOp);
            if (m_writerHandle != 0)
                m_client->archiveWriterAbort(m_writerHandle);
        }
        cleanupTemp();
        s_processBusy.store(false);
    }
}

void ArchiveExportController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    const bool wasBusy = m_busy;
    if (m_client) {
        disconnect(m_client, nullptr, this, nullptr);
        if (wasBusy)
            abortExport(QStringLiteral("account_changed"));
    }
    ++m_clientGeneration;
    const quint64 generation = m_clientGeneration;
    m_client = client;
    if (m_client) {
        connect(m_client.data(), &MatrixClient::roomExportPage, this,
                [this, generation](quint64 opId, const QString &roomId,
                    const QVariantList &rows, qint64 rowsTotal, qint64 scanned,
                    qint64 undecryptable, bool done, const QString &reason,
                    bool encrypted, qint64 unresolved) {
            if (m_client && generation == m_clientGeneration)
                onWalkPage(opId, roomId, rows, rowsTotal, scanned, undecryptable,
                           done, reason, encrypted, unresolved);
        });
        connect(m_client.data(), &MatrixClient::roomExportFailed, this,
                [this, generation](quint64 opId, const QString &roomId,
                                   const QString &message) {
            if (m_client && generation == m_clientGeneration)
                onWalkFailed(opId, roomId, message);
        });
        connect(m_client.data(), &MatrixClient::operationCancelled, this,
                [this, generation](quint64 opId) {
            if (m_client && generation == m_clientGeneration)
                onOperationCancelled(opId);
        });
        connect(m_client.data(), &MatrixClient::eventRedacted, this,
                [this, generation](const QString &roomId, const QString &eventId) {
            if (!m_client || generation != m_clientGeneration || !m_busy || m_settled)
                return;
            if (m_currentOrdinal < 0 || m_currentOrdinal >= m_request.rooms.size())
                return;
            for (int done = 0; done < m_currentOrdinal; ++done) {
                if (roomId == m_request.rooms.at(done).roomId) {
                    abortExport(QStringLiteral("redacted_after_emit"));
                    return;
                }
            }
            if (roomId != m_request.rooms.at(m_currentOrdinal).roomId)
                return;
            const auto outcome = m_sink.noteRedacted(eventId);
            if (outcome == archivebackup::ArchiveHistorySink::RedactionOutcome::AlreadyEmittedAbort) {
                abortExport(m_sink.abortReason());
                return;
            }
            if (outcome == archivebackup::ArchiveHistorySink::RedactionOutcome::QueuedScrubbed) {
                const bool fetchingThis = m_fetchOp != 0 && m_mediaIndex >= 0
                    && m_mediaIndex < m_pendingMedia.size()
                    && m_pendingMedia.at(m_mediaIndex).eventId == eventId;
                if (fetchingThis) {
                    const quint64 fetchOp = m_fetchOp;
                    m_fetchOp = 0;
                    m_client->cancelMediaFetch(fetchOp);
                    m_mediaSink.failMedia(eventId, QStringLiteral("redacted"));
                    return;
                }
                for (int i = m_mediaIndex + 1; i < m_pendingMedia.size(); ++i) {
                    if (m_pendingMedia.at(i).eventId == eventId) {
                        m_pendingMedia.removeAt(i);
                        break;
                    }
                }
                m_sink.drain();
                if (m_sink.aborted())
                    abortExport(m_sink.abortReason());
            }
        });
        connect(m_client.data(), &MatrixClient::eventEdited, this,
                [this, generation](const QString &roomId, const QString &eventId) {
            if (!m_client || generation != m_clientGeneration || !m_busy || m_settled)
                return;
            if (m_currentOrdinal < 0 || m_currentOrdinal >= m_request.rooms.size())
                return;
            if (roomId != m_request.rooms.at(m_currentOrdinal).roomId)
                return;
            m_sink.noteEdited(eventId);
        });
        connect(m_client.data(), &MatrixClient::mediaReady, this,
                [this, generation](quint64 opId, const QString &, int,
                       const QByteArray &bytes, const QString &, const QString &) {
            if (m_client && generation == m_clientGeneration)
                onMediaReady(opId, bytes);
        });
        connect(m_client.data(), &MatrixClient::mediaFailed, this,
                [this, generation](quint64 opId, const QString &, int, const QString &) {
            if (m_client && generation == m_clientGeneration)
                onMediaFailed(opId);
        });
        connect(m_client.data(), &MatrixClient::loggedOut, this,
                [this, generation] {
            if (m_client && generation == m_clientGeneration && m_busy)
                abortExport(QStringLiteral("account_changed"));
        });
    }
    Q_EMIT stateChanged();
}

void ArchiveExportController::setAccountId(const QString &accountId)
{
    if (m_accountId == accountId)
        return;
    m_accountId = accountId;
    if (m_busy)
        abortExport(QStringLiteral("account_changed"));
}

QString ArchiveExportController::tempPathFor(const QString &target) const
{
    const QString unique = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return target + QStringLiteral(".tmp-") + unique + QStringLiteral(".age");
}

QString ArchiveExportController::startExport(const ExportRequest &request)
{
    if (m_busy)
        return tr("An archive export is already running.");
    if (!m_client || !m_client->supportsRoomExportWalk()
        || !m_client->supportsArchiveWriter())
        return tr("This account cannot write an offline archive yet.");
    if (request.rooms.isEmpty())
        return tr("Choose at least one room to include.");
    if (request.passphrase.isEmpty())
        return tr("Choose an archive passphrase.");
    if (request.targetPath.isEmpty() || !QFileInfo(request.targetPath).isAbsolute())
        return tr("Choose a file on this computer.");
    const QFileInfo targetInfo(request.targetPath);
    if (!targetInfo.dir().exists())
        return tr("That folder does not exist.");
    if (request.settingsDocument.size() > archivebackup::kMaxSettingsBytes)
        return tr("The settings document is too large to include.");
    bool expected = false;
    if (!s_processBusy.compare_exchange_strong(expected, true))
        return tr("Another archive operation is running.");

    m_request = request;
    if (m_request.archiveId.isEmpty())
        m_request.archiveId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_busy = true;
    m_settled = false;
    m_resultOk = false;
    m_resultMessage.clear();
    m_mediaOmitted = 0;
    m_mediaFailed = 0;
    m_roomsCompleted = 0;
    m_coverageComplete = false;
    m_allRooms.clear();
    m_writerHandle = 0;
    m_aborting = false;
    m_nextMediaOrdinal = 0;
    m_mediaEntryBegun = false;
    m_mediaBytesSize = 0;
    m_mediaCompletions = 0;
    m_pendingMediaOrdinal = -1;
    m_pendingMediaBytes = 0;
    m_currentOrdinal = -1;
    m_walkOp = 0;
    m_fetchOp = 0;
    m_stage = Stage::Walking;
    m_phase = QStringLiteral("walking");
    ++m_generation;

    m_tempPath = tempPathFor(m_request.targetPath);
    {
        QFile temp(m_tempPath);
        const bool created = temp.open(QIODevice::WriteOnly | QIODevice::NewOnly);
        const bool permitted = created
            && temp.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        temp.close();
        if (!created || !permitted || !verifyPrivateStagingFile(m_tempPath)) {
            cleanupTemp();
            settle(false, tr("Could not create a private staging file."));
            return m_resultMessage;
        }
    }

    archivebackup::ArchiveMediaSink::Config mediaConfig;
    mediaConfig.enabled = m_request.includeMedia;
    mediaConfig.totalBudgetBytes = m_request.mediaBudgetBytes;
    mediaConfig.accountId = m_request.accountId;
    mediaConfig.generation = m_generation;
    m_mediaSink.configure(
        mediaConfig,
        [this](const QByteArray &chunk) {
            if (!m_mediaEntryBegun) {
                // The sink validated the bytes before the first chunk, so
                // the writer entry begins only now, never for an omission.
                if (!m_client || m_mediaIndex < 0
                    || m_mediaIndex >= m_pendingMedia.size()
                    || m_pendingMediaOrdinal < 0
                    || !m_client->archiveWriterMediaBegin(m_writerHandle,
                                                          int(m_pendingMediaOrdinal),
                                                          m_pendingMediaBytes)) {
                    abortExport(QStringLiteral("writer_failed"));
                    return false;
                }
                m_mediaEntryBegun = true;
            }
            if (!m_client || !m_client->archiveWriterMediaChunk(m_writerHandle, chunk)) {
                abortExport(QStringLiteral("writer_failed"));
                return false;
            }
            return true;
        },
        [this](const archivebackup::ArchiveMediaSink::MediaResult &result) {
            onMediaResult(result);
        });
    m_mediaSink.setRevisionValidator(
        [this](const QString &eventId, quint64 revision) {
            return m_sink.revisionCurrent(eventId, revision);
        });

    const QString scope = m_request.rooms.size() == 1
        ? QStringLiteral("selected_rooms")
        : QStringLiteral("selected_rooms");
    const QByteArray format = QJsonDocument(
                                  archivebackup::formatJson(m_request.archiveId, scope))
                                  .toJson(QJsonDocument::Compact);
    m_writerHandle = m_client->archiveWriterBegin(
        m_tempPath, m_request.passphrase, m_request.accountId, format);
    m_request.passphrase.clear();
    if (m_writerHandle == 0) {
        cleanupTemp();
        settle(false, tr("Could not start the encrypted archive writer."));
        return m_resultMessage;
    }

    Q_EMIT stateChanged();
    if (!beginRoom(0)) {
        const QString message = m_resultMessage.isEmpty()
            ? failureMessage(QStringLiteral("walk_start_failed")) : m_resultMessage;
        abortExport(QStringLiteral("walk_start_failed"));
        return message;
    }
    return QString();
}

bool ArchiveExportController::beginRoom(int ordinal)
{
    const RoomScope &room = m_request.rooms.at(ordinal);
    m_currentOrdinal = ordinal;
    m_pendingMedia.clear();
    m_mediaIndex = 0;
    archivebackup::ArchiveHistorySink::Config config;
    config.accountId = m_request.accountId;
    config.generation = m_generation;
    config.roomId = room.roomId;
    config.ordinal = ordinal;
    config.roomName = room.name;
    config.requestedFromMs = m_request.fromMs;
    config.requestedToMs = m_request.toMs;
    config.includeMedia = m_request.includeMedia
        && m_mediaSink.matches(m_request.accountId, m_generation);
    config.nextMediaOrdinal = m_nextMediaOrdinal;
    const quint64 handle = m_writerHandle;
    auto writer = [this, handle, ordinal](const QByteArray &line) {
        if (!m_client
            || !m_client->archiveWriterRecord(handle, ordinal, line)) {
            abortExport(QStringLiteral("writer_failed"));
            return false;
        }
        return true;
    };
    m_walkOp = m_client->startRoomExport(room.roomId, m_request.rangeMode,
                                         m_request.limit, m_request.fromMs,
                                         m_request.toMs);
    if (m_walkOp == 0) {
        abortExport(QStringLiteral("walk_start_failed"));
        return false;
    }
    config.opId = m_walkOp;
    m_sink.configure(config, writer);
    m_stage = Stage::Walking;
    m_phase = QStringLiteral("walking");
    m_progressText = tr("Reading %1\u2026").arg(room.name.isEmpty() ? room.roomId : room.name);
    Q_EMIT stateChanged();
    return true;
}


void ArchiveExportController::onWalkPage(quint64 opId, const QString &roomId,
                                         const QVariantList &rows, qint64 rowsTotal,
                                         qint64, qint64 undecryptableTotal, bool done,
                                         const QString &stopReason, bool, qint64 editsUnresolved)
{
    if (!m_busy || m_settled || opId != m_walkOp)
        return;
    if (m_hasPausedPage) {
        const auto buffered = m_sink.acceptPage(m_request.accountId, opId, m_generation,
                                                m_pausedRoomId, m_pausedRows,
                                                m_pausedUndecryptable, m_pausedDone,
                                                m_pausedStopReason, m_pausedEdits);
        if (buffered == archivebackup::ArchiveHistorySink::AcceptResult::Paused) {
            abortExport(QStringLiteral("queue_full"));
            return;
        }
        const bool wasDone = m_pausedDone;
        const qint64 bufferedRowsTotal = m_pausedRowsTotal;
        m_hasPausedPage = false;
        m_pausedRows.clear();
        if (buffered == archivebackup::ArchiveHistorySink::AcceptResult::Rejected) {
            if (m_sink.aborted())
                abortExport(m_sink.abortReason());
            return;
        }
        if (wasDone) {
            m_progressText = tr("Reading room history… %1 messages").arg(bufferedRowsTotal);
            Q_EMIT stateChanged();
            m_walkOp = 0;
            m_stage = Stage::Media;
            m_phase = QStringLiteral("media");
            startPendingMedia();
            return;
        }
    }
    const auto result = m_sink.acceptPage(m_request.accountId, opId, m_generation, roomId,
                                          rows, undecryptableTotal, done, stopReason,
                                          editsUnresolved);
    if (result == archivebackup::ArchiveHistorySink::AcceptResult::Paused) {
        m_pausedRows = rows.mid(m_sink.lastPageConsumed());
        m_pausedRoomId = roomId;
        m_pausedRowsTotal = rowsTotal;
        m_pausedUndecryptable = undecryptableTotal;
        m_pausedDone = done;
        m_pausedStopReason = stopReason;
        m_pausedEdits = editsUnresolved;
        m_hasPausedPage = true;
        if (done) {
            m_sink.drain();
            const auto retry = m_sink.acceptPage(m_request.accountId, opId, m_generation,
                                                 m_pausedRoomId, m_pausedRows,
                                                 m_pausedUndecryptable, m_pausedDone,
                                                 m_pausedStopReason, m_pausedEdits);
            if (retry == archivebackup::ArchiveHistorySink::AcceptResult::Paused) {
                abortExport(QStringLiteral("queue_full"));
                return;
            }
            m_hasPausedPage = false;
            m_pausedRows.clear();
            if (retry == archivebackup::ArchiveHistorySink::AcceptResult::Rejected) {
                if (m_sink.aborted())
                    abortExport(m_sink.abortReason());
                return;
            }
            m_progressText = tr("Reading room history… %1 messages").arg(rowsTotal);
            Q_EMIT stateChanged();
            m_walkOp = 0;
            m_stage = Stage::Media;
            m_phase = QStringLiteral("media");
            startPendingMedia();
        }
        return;
    }
    if (result == archivebackup::ArchiveHistorySink::AcceptResult::Rejected) {
        if (m_sink.aborted())
            abortExport(m_sink.abortReason());
        return;
    }
    if (m_sink.aborted()) {
        abortExport(m_sink.abortReason());
        return;
    }
    m_progressText = tr("Reading room history… %1 messages").arg(rowsTotal);
    Q_EMIT stateChanged();
    if (done) {
        m_walkOp = 0;
        m_stage = Stage::Media;
        m_phase = QStringLiteral("media");
        startPendingMedia();
    }
}

void ArchiveExportController::onWalkFailed(quint64 opId, const QString &, const QString &)
{
    if (!m_busy || opId != m_walkOp)
        return;
    abortExport(QStringLiteral("walk_failed"));
}

void ArchiveExportController::startPendingMedia()
{
    m_pendingMedia = m_sink.pendingMedia();
    m_mediaIndex = 0;
    advanceMedia();
}

void ArchiveExportController::advanceMedia()
{
    if (m_mediaAdvancing) {
        m_mediaAdvanceAgain = true;
        return;
    }
    m_mediaAdvancing = true;
    do {
        m_mediaAdvanceAgain = false;
        if (!m_busy || m_settled || m_aborting || m_fetchOp != 0)
            break;
        if (m_mediaIndex >= m_pendingMedia.size()) {
            m_mediaAdvancing = false;
            afterRoomDone();
            return;
        }
        const archivebackup::ArchiveHistorySink::PendingMedia pending =
            m_pendingMedia.at(m_mediaIndex);
        m_mediaEntryBegun = false;
        m_mediaBytesSize = 0;
        m_pendingMediaOrdinal = -1;
        m_pendingMediaBytes = 0;
        if (!m_mediaSink.beginMedia(pending.eventId, pending.ordinal,
                                    pending.declaredSize, m_sink.revision())) {
            continue; // completion fired synchronously and advanced the index
        }
        m_fetchOp = m_client ? m_client->fetchMedia(pending.mediaKey, 0, 2) : 0;
        if (m_fetchOp == 0)
            m_mediaSink.failMedia(pending.eventId, QStringLiteral("fetch_failed"));
    } while (m_mediaAdvanceAgain);
    m_mediaAdvancing = false;
}

void ArchiveExportController::onMediaReady(quint64 opId, const QByteArray &bytes)
{
    if (!m_busy || opId != m_fetchOp || m_fetchOp == 0)
        return;
    m_fetchOp = 0;
    const archivebackup::ArchiveHistorySink::PendingMedia pending =
        m_pendingMedia.at(m_mediaIndex);
    m_mediaBytesSize = bytes.size();
    m_pendingMediaOrdinal = pending.ordinal;
    m_pendingMediaBytes = bytes.size();
    m_mediaEntryBegun = false;
    const quint64 completionsBefore = m_mediaCompletions;
    if (!m_mediaSink.acceptMediaBytes(pending.eventId, bytes)
        && m_mediaCompletions == completionsBefore)
        m_mediaSink.failMedia(pending.eventId, QStringLiteral("size_mismatch"));
}

void ArchiveExportController::onMediaFailed(quint64 opId)
{
    if (!m_busy || opId != m_fetchOp || m_fetchOp == 0)
        return;
    m_fetchOp = 0;
    m_mediaSink.failMedia(m_pendingMedia.at(m_mediaIndex).eventId,
                          QStringLiteral("fetch_failed"));
}

void ArchiveExportController::onMediaResult(
    const archivebackup::ArchiveMediaSink::MediaResult &result)
{
    if (!m_busy || m_settled || m_aborting)
        return;
    ++m_mediaCompletions;
    if (result.included) {
        if (!m_mediaEntryBegun) {
            // Zero-byte media pumps no chunk, so its entry begins here.
            if (!m_client || result.ordinal < 0
                || !m_client->archiveWriterMediaBegin(m_writerHandle,
                                                      int(result.ordinal),
                                                      result.bytes)) {
                abortExport(QStringLiteral("writer_failed"));
                return;
            }
            m_mediaEntryBegun = true;
        }
        if (!m_client || !m_client->archiveWriterMediaFinish(m_writerHandle)) {
            abortExport(QStringLiteral("writer_failed"));
            return;
        }
        m_mediaEntryBegun = false;
        m_sink.resolveMedia(result.eventId, archivebackup::MediaOutcome::Included);
    } else {
        const archivebackup::MediaOutcome outcome =
            result.omissionReason == QLatin1String("fetch_failed")
            || result.omissionReason == QLatin1String("decrypt_failed")
                ? archivebackup::MediaOutcome::Failed
                : archivebackup::MediaOutcome::Omitted;
        m_sink.resolveMedia(result.eventId, outcome);
    }
    ++m_mediaIndex;
    Q_EMIT stateChanged();
    advanceMedia();
}

void ArchiveExportController::onOperationCancelled(quint64 opId)
{
    if (!m_busy)
        return;
    if (opId == m_walkOp || opId == m_fetchOp)
        abortExport(QStringLiteral("cancelled"));
}

void ArchiveExportController::afterRoomDone()
{
    if (!m_sink.finish()) {
        abortExport(m_sink.abortReason().isEmpty() ? QStringLiteral("writer_busy")
                                                   : m_sink.abortReason());
        return;
    }
    m_nextMediaOrdinal = m_sink.nextMediaOrdinal();
    m_allRooms.append(m_sink.tracker().room(m_currentOrdinal));
    m_mediaOmitted = 0;
    m_mediaFailed = 0;
    for (const archivebackup::RoomCoverage &room : m_allRooms) {
        m_mediaOmitted += room.mediaOmitted;
        m_mediaFailed += room.mediaFailed;
    }
    ++m_roomsCompleted;
    ++m_currentOrdinal;
    Q_EMIT stateChanged();
    if (m_currentOrdinal < m_request.rooms.size()) {
        beginRoom(m_currentOrdinal);
        return;
    }
    finishAndPublish();
}

bool ArchiveExportController::finishAndPublish()
{
    m_stage = Stage::Finishing;
    m_phase = QStringLiteral("finishing");
    m_progressText = tr("Finishing the archive…");
    Q_EMIT stateChanged();

    if (!m_request.settingsDocument.isEmpty()
        && (!m_client
            || !m_client->archiveWriterSettings(m_writerHandle,
                                                m_request.settingsDocument))) {
        abortExport(QStringLiteral("writer_failed"));
        return false;
    }

    QJsonObject extra;
    QJsonArray roomsJson;
    for (const archivebackup::RoomCoverage &room : m_allRooms)
        roomsJson.append(archivebackup::roomCoverageJson(room));
    m_coverageComplete = archivebackup::coverageJson(m_allRooms)
                             .value(QStringLiteral("complete"))
                             .toBool(false);
    extra.insert(QStringLiteral("rooms"), roomsJson);
    extra.insert(QStringLiteral("coverage"),
                 archivebackup::coverageJson(m_allRooms));
    extra.insert(QStringLiteral("complete"), m_coverageComplete);
    extra.insert(QStringLiteral("archive_id"), m_request.archiveId);
    extra.insert(QStringLiteral("scope"), QStringLiteral("selected_rooms"));
    const QByteArray extraBytes =
        QJsonDocument(extra).toJson(QJsonDocument::Compact);

    const quint64 handle = m_writerHandle;
    m_writerHandle = 0;
    if (!m_client || !m_client->archiveWriterFinish(handle, extraBytes)) {
        abortExport(QStringLiteral("writer_failed"));
        return false;
    }

    m_stage = Stage::Publishing;
    m_phase = QStringLiteral("publishing");
    Q_EMIT stateChanged();

    const QFileInfo tempInfo(m_tempPath);
    if (!tempInfo.exists() || tempInfo.size() == 0) {
        abortExport(QStringLiteral("writer_failed"));
        return false;
    }
    const QString target = m_request.targetPath;
    const bool targetExists = QFileInfo::exists(target);
    if (targetExists && !m_request.overwriteConsent) {
        abortExport(QStringLiteral("target_exists"));
        return false;
    }
    if (m_request.expectedTargetSet) {
        backup::TargetSnapshot current;
        QString error;
        if (!backup::snapshotTarget(target, &current, &error)
            || current.exists != m_request.expectedTarget.exists
            || (current.exists && current.identity != m_request.expectedTarget.identity)) {
            abortExport(QStringLiteral("target_changed"));
            return false;
        }
    }
    if (m_renameHook && !m_renameHook(m_tempPath, target)) {
        abortExport(QStringLiteral("publish_failed"));
        return false;
    }
    if (m_settled)
        return false;
    QString publishError;
    const bool published = backup::publishCompletedFile(
        m_tempPath, target, m_request.expectedTarget, m_request.expectedTargetSet,
        m_request.overwriteConsent, &publishError);
    if (!published) {
        abortExport(publishError == QLatin1String("target_exists")
                        ? QStringLiteral("target_exists")
                        : publishError == QLatin1String("target_changed")
                              ? QStringLiteral("target_changed")
                              : QStringLiteral("publish_failed"));
        return false;
    }
    m_tempPath.clear();

    int messages = 0;
    for (const archivebackup::RoomCoverage &room : m_allRooms)
        messages += room.messagesObserved;
    settle(true,
           tr("Archive saved: %1 messages in %2 rooms.").arg(messages).arg(m_allRooms.size())
               + (m_coverageComplete
                      ? QString()
                      : tr(" Some history was not available; the archive records what is missing.")));
    return true;
}

void ArchiveExportController::abortExport(const QString &reason)
{
    if (m_settled || !m_busy || m_aborting)
        return;
    m_aborting = true;
    if (m_client) {
        if (m_walkOp != 0)
            m_client->cancelRoomExport(m_walkOp);
        if (m_fetchOp != 0)
            m_client->cancelMediaFetch(m_fetchOp);
    }
    m_walkOp = 0;
    m_fetchOp = 0;
    m_mediaSink.cancel();
    m_sink.cancel();
    if (m_client && m_writerHandle != 0)
        m_client->archiveWriterAbort(m_writerHandle);
    m_writerHandle = 0;
    cleanupTemp();
    settle(false, failureMessage(reason));
}

void ArchiveExportController::cleanupTemp()
{
    if (!m_tempPath.isEmpty()) {
        QFile::remove(m_tempPath);
        m_tempPath.clear();
    }
}

void ArchiveExportController::settle(bool ok, const QString &message)
{
    if (m_settled)
        return;
    m_settled = true;
    m_busy = false;
    m_aborting = false;
    m_resultOk = ok;
    m_resultMessage = message;
    m_hasPausedPage = false;
    m_pausedRows.clear();
    m_phase = QStringLiteral("idle");
    m_stage = Stage::Idle;
    m_request.passphrase.clear();
    s_processBusy.store(false);
    Q_EMIT stateChanged();
    Q_EMIT finished(ok, message);
}

QString ArchiveExportController::failureMessage(const QString &reason) const
{
    if (reason == QLatin1String("target_exists"))
        return tr("That file already exists. The archive was not saved over it.");
    if (reason == QLatin1String("target_changed"))
        return tr("That file changed while the archive was being written. Nothing was saved over it.");
    if (reason == QLatin1String("cancelled"))
        return tr("Archive export cancelled. Nothing was saved.");
    if (reason == QLatin1String("account_changed"))
        return tr("Archive export stopped because the account changed. Nothing was saved.");
    if (reason == QLatin1String("queue_full"))
        return tr("The archive writer could not keep up. Nothing was saved; try again.");
    if (reason == QLatin1String("redacted_after_emit")
        || reason == QLatin1String("redacted_after_emit"))
        return tr("A message was redacted while exporting. Nothing was saved; start again to include the redaction.");
    if (reason == QLatin1String("walk_failed") || reason == QLatin1String("walk_start_failed"))
        return tr("Reading the room's history failed. Nothing was saved.");
    return tr("The archive could not be written. Nothing was saved.");
}

void ArchiveExportController::cancel()
{
    if (m_busy)
        abortExport(QStringLiteral("cancelled"));
}

void ArchiveExportController::clearResult()
{
    if (m_busy)
        return;
    m_resultMessage.clear();
    m_resultOk = false;
    m_mediaOmitted = 0;
    m_mediaFailed = 0;
    m_roomsCompleted = 0;
    m_coverageComplete = false;
    Q_EMIT stateChanged();
}
