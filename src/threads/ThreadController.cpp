#include "threads/ThreadController.h"
#include "threads/ForumView.h"
#include "matrix/EventPreview.h"

#include "models/MessageHtml.h"
#include "models/SlashCommands.h"
#include "models/RichComposition.h"
#include "models/SendSerial.h"

#include "app/DraftStore.h"
#include "app/JoinErrorText.h"
#include "media/ImageMetadata.h"
#include "matrix/MatrixClient.h"
#include "models/UserLookup.h"
#include "crypto/E2eeDiagnostics.h"

#include <QBuffer>
#include <QClipboard>
#include <QCoreApplication>
#include <QFile>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QLoggingCategory>
#include <QMimeData>
#include <QScopeGuard>

#include <algorithm>
#include <utility>

namespace {
Q_LOGGING_CATEGORY(lcThread, "matrix.thread")
}

ThreadController::ThreadController(QObject *parent)
    : QObject(parent)
    , m_attachments(new AttachmentQueueModel(this))
{
    m_traceEnabled = qEnvironmentVariableIsSet("LIGHTNING_THREAD_TRACE");
    connect(m_attachments, &AttachmentQueueModel::countChanged, this,
            [this] {
                Q_EMIT attachmentsChanged();
                // The rows behind a removed one may have waited for it.
                pumpAttachments();
            });
    connect(m_attachments, &AttachmentQueueModel::entryPrepared,
            this, &ThreadController::pumpAttachments);
    m_attachments->setTakenEntryLookup(
        [this](const QString &tag) -> AttachmentQueueModel::Entry * {
            for (auto &entries : m_parkedAttachments)
                for (auto &entry : entries)
                    if (entry.posterTag == tag || entry.variantTag == tag)
                        return &entry;
            return nullptr;
        });
    m_attachments->setTakenArtifactLookup(
        [this](const QString &id) -> AttachmentQueueModel::Entry * {
            for (auto &entries : m_parkedAttachments)
                for (auto &entry : entries)
                    if (entry.artifactId == id
                        || entry.preVariantArtifactId == id)
                        return &entry;
            return nullptr;
        });
    connect(m_attachments, &AttachmentQueueModel::takenEntryPrepared, this, [this] {
        const QStringList keys = m_parkedAttachments.keys();
        for (const QString &key : keys)
            pumpParked(key);
    });
    m_draftDebounce.setSingleShot(true);
    m_draftDebounce.setInterval(1000);
    connect(&m_draftDebounce, &QTimer::timeout, this,
            [this] { saveDraftNow(); });

    m_navigationHighlightTimer.setSingleShot(true);
    m_navigationMessageTimer.setSingleShot(true);
    m_navigationBatchTimer.setSingleShot(true);
    m_fillRetryTimer.setSingleShot(true);
    connect(&m_fillRetryTimer, &QTimer::timeout, this,
            &ThreadController::continueHistoryFill);
    connect(&m_navigationHighlightTimer, &QTimer::timeout, this, [this] {
        m_navigationHighlightEventId.clear();
        Q_EMIT navigationChanged();
    });
    connect(&m_navigationMessageTimer, &QTimer::timeout, this, [this] {
        m_navigationMessage.clear();
        Q_EMIT navigationChanged();
    });
    connect(&m_navigationBatchTimer, &QTimer::timeout, this, [this] {
        if (!m_navigationEventId.isEmpty())
            failNavigation();
    });
    connect(&m_model, &TimelineModel::olderPrepended, this, [this](int) {
        if (m_navigationEventId.isEmpty())
            return;
        if (navigationStale()) {
            clearNavigation(true);
            return;
        }
        const int row = m_model.rowForStableId(m_navigationEventId);
        if (row >= 0)
            locateNavigationTarget(row);
    });
    connect(&m_model, &TimelineModel::countChanged, this,
            &ThreadController::notifyReplyCountIfChanged);
    connect(this, &ThreadController::stateChanged, this,
            &ThreadController::notifyReplyCountIfChanged);
    connect(&m_model, &TimelineModel::dataChanged, this,
            [this](const QModelIndex &topLeft, const QModelIndex &bottomRight,
                   const QList<int> &roles) {
                static const QList<int> rootRoles{
                    TimelineModel::ThreadReplyCountRole,
                    TimelineModel::BodyRole,
                    TimelineModel::FormattedBodyRole,
                    TimelineModel::EditedRole,
                    TimelineModel::RedactedRole,
                    TimelineModel::UndecryptableRole};
                if (!roles.isEmpty()
                    && std::none_of(roles.cbegin(), roles.cend(),
                                    [](int role) {
                                        return rootRoles.contains(role);
                                    }))
                    return;
                const auto &events = m_model.events();
                const int lo = qMax(0, topLeft.row());
                const int hi =
                    qMin(bottomRight.row(), static_cast<int>(events.size()) - 1);
                for (int row = lo; row <= hi; ++row) {
                    if (events.at(row).eventId == m_rootEventId) {
                        notifyReplyCountIfChanged();
                        Q_EMIT rootInfoChanged();
                        return;
                    }
                }
            });
    connect(&m_model, &TimelineModel::paginationChanged, this, [this] {
        const bool wasPaginating = m_modelPaginating;
        m_modelPaginating = m_model.paginating();
        if (m_fillActive && wasPaginating && !m_modelPaginating) {
            if (m_model.paginationFailed()) {
                retryHistoryFillLater();
            } else {
                m_fillFailures = 0;
                continueHistoryFill();
            }
        }
        if (m_navigationEventId.isEmpty() || m_modelPaginating)
            return;
        if (!wasPaginating)
            return;
        continueNavigation();
    });
}

ThreadController::~ThreadController()
{
    const quint64 voicePlace = std::exchange(m_reservedVoice, {}).sendPlace;
    if (m_client && voicePlace != 0)
        m_client->endSendPlace(voicePlace);
    for (const VoiceOp &op : std::as_const(m_voiceOps))
        QFile::remove(op.localPath);
    m_voiceOps.clear();
    for (PendingPastes::Paste &paste : m_pastes.all()) {
        const quint64 place = std::exchange(paste.sendPlace, 0);
        if (m_client && place != 0)
            m_client->endSendPlace(place);
    }
    for (auto &entries : m_parkedAttachments) {
        for (auto &entry : entries) {
            const quint64 place = std::exchange(entry.sendPlace, 0);
            if (m_client && place != 0)
                m_client->endSendPlace(place);
        }
    }
}

void ThreadController::setDraftStore(DraftStore *store)
{
    if (m_drafts == store)
        return;
    // By connection: the previous store may be gone already.
    for (const QMetaObject::Connection &connection : std::as_const(m_draftConnections))
        disconnect(connection);
    m_draftConnections.clear();
    m_drafts = store;
    if (!m_drafts)
        return;
    m_draftConnections << connect(m_drafts, &DraftStore::aboutToReturnSend, this,
            [this](const QString &key) {
                if (key == timelineId())
                    saveDraftNow();
            });
    m_draftConnections << connect(m_drafts, &DraftStore::sendReturned, this,
            [this](const QString &key) {
                if (key == timelineId() && m_editEventId.isEmpty())
                    restoreDraft();
            });
}

void ThreadController::markDraftDirty()
{
    if (m_restoringDraft || !m_editEventId.isEmpty() || timelineId().isEmpty())
        return;
    m_draftDirty = true;
    if (m_drafts)
        m_draftDebounce.start();
}

void ThreadController::preserveDraft()
{
    if (!m_editEventId.isEmpty())
        return;
    m_draftDebounce.stop();
    saveDraftNow();
}

void ThreadController::detachForRetirement()
{
    m_draftDebounce.stop();
    saveDraftNow();
    setDraftStore(nullptr);
}

void ThreadController::saveDraftNow()
{
    if (!m_drafts || m_restoringDraft || !m_editEventId.isEmpty()
        || !m_draftDirty)
        return;
    const QString key = timelineId();
    if (key.isEmpty())
        return;
    m_draftDebounce.stop();
    m_drafts->save(key, m_roomId, currentDraft());
    m_draftDirty = false;
}

QVariantMap ThreadController::currentDraft() const
{
    QVariantMap draft;
    draft.insert(QStringLiteral("text"), m_text);
    if (!m_mentionRefs.isEmpty()) {
        QVariantList refs;
        for (const mention::MentionRef &ref : m_mentionRefs) {
            refs.append(QVariantMap{
                { QStringLiteral("userId"), ref.userId },
                { QStringLiteral("displayText"), ref.displayText },
                { QStringLiteral("start"), ref.start },
                { QStringLiteral("length"), ref.length },
            });
        }
        draft.insert(QStringLiteral("mentions"), refs);
    }
    return draft;
}

void ThreadController::restoreDraft()
{
    m_draftDirty = false;
    if (!m_drafts)
        return;
    const QString key = timelineId();
    if (key.isEmpty())
        return;
    const QVariantMap draft = m_drafts->load(key);
    if (DraftStore::draftIsEmpty(draft))
        return;
    m_restoringDraft = true;
    m_text = draft.value(QStringLiteral("text")).toString();
    m_mentionRefs.clear();
    const QVariantList refs = draft.value(QStringLiteral("mentions")).toList();
    for (const QVariant &value : refs) {
        const QVariantMap map = value.toMap();
        mention::MentionRef ref;
        ref.userId = map.value(QStringLiteral("userId")).toString();
        ref.displayText = map.value(QStringLiteral("displayText")).toString();
        ref.start = map.value(QStringLiteral("start")).toInt();
        ref.length = map.value(QStringLiteral("length")).toInt();
        if (!ref.userId.isEmpty() && ref.start >= 0 && ref.length > 0
            && ref.start + ref.length <= m_text.size()
            && m_text.mid(ref.start, ref.length) == ref.displayText) {
            m_mentionRefs.append(ref);
        }
    }
    m_restoringDraft = false;
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
}

void ThreadController::setImageMetadataMode(const QString &mode)
{
    const QString normalized =
        imagemeta::modeToString(imagemeta::modeFromString(mode));
    if (m_imageMetadataMode == normalized)
        return;
    m_imageMetadataMode = normalized;
    Q_EMIT imageMetadataModeChanged();
}

void ThreadController::setSendTextAsCaption(bool on)
{
    if (m_sendTextAsCaption == on)
        return;
    m_sendTextAsCaption = on;
    Q_EMIT sendTextAsCaptionChanged();
}

void ThreadController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    ++m_dropGeneration;
    closeInternal(true);
    closeListSubscription();
    discardAllAttachments();
    m_pendingThreadReads.clear();
    m_threadReadThroughMs.clear();
    m_client = client;
    m_slashJoinOp = 0;
    if (std::exchange(m_pendingPollOp, 0) != 0) {
        const QString transactionId = std::exchange(m_pendingPollTransactionId, QString());
        Q_EMIT pollCreateFinished(false, transactionId);
    }
    refreshRoomThreadUnread();
    m_model.setClient(client);
    m_attachments->setClient(client);
    if (m_client) {
        connect(m_client, &MatrixClient::roomJoinFinished, this,
                [this](quint64 opId, bool ok, const QString &,
                       const QString &category) {
                    if (opId == 0 || opId != m_slashJoinOp)
                        return;
                    m_slashJoinOp = 0;
                    if (!ok) {
                        setCommandError(
                            joinerror::describe(category));
                    }
                });
        connect(m_client, &MatrixClient::attachmentQueueFinished, this,
                &ThreadController::onAttachmentQueueFinished);
        connect(m_client, &MatrixClient::pollCreateQueued, this,
                [this](quint64 opId, const QString &transactionId) {
                    if (opId != 0 && opId == m_pendingPollOp)
                        m_pendingPollTransactionId = transactionId;
                });
        connect(m_client, &MatrixClient::roomSendFinished, this,
                [this](quint64 opId, const QString &, bool ok, const QString &) {
                    if (opId == 0 || opId != m_pendingPollOp)
                        return;
                    m_pendingPollOp = 0;
                    Q_EMIT pollCreateFinished(
                        ok, std::exchange(m_pendingPollTransactionId, QString()));
                });
        connect(m_client, &MatrixClient::sendsAbandoned, this, [this] {
            if (std::exchange(m_pendingPollOp, 0) != 0) {
                const QString transactionId =
                    std::exchange(m_pendingPollTransactionId, QString());
                Q_EMIT pollCreateFinished(false, transactionId);
            }
            const quint64 generation = m_client->sessionGeneration();
            int held = m_attachments->detachInFlight(generation);
            for (auto it = m_parkedAttachments.begin();
                 it != m_parkedAttachments.end(); ++it) {
                for (auto &entry : it.value()) {
                    if (entry.state != QLatin1String("dispatching")
                        || entry.sessionGeneration != generation)
                        continue;
                    m_attachments->detachEntry(entry);
                    if (entry.state == QLatin1String("unresolved"))
                        ++held;
                }
            }
            if (held > 0)
                qCInfo(lcThread) << "thread attachment sends detached"
                                 << "pending=" << held
                                 << "state=unresolved"
                                 << "generation=" << generation;
        });
        // The room timeline's root summary is the count when the thread
        // model has not loaded the root row.
        connect(m_client, &MatrixClient::eventChangedAt, this,
                [this](const QString &roomId, int, const TimelineEvent &event) {
                    if (!m_listRoomId.isEmpty() && roomId == m_listRoomId)
                        refreshListUnread(event);
                    if (roomId != m_roomId || event.eventId != m_rootEventId)
                        return;
                    notifyReplyCountIfChanged();
                    if (m_model.rowForStableId(m_rootEventId) < 0)
                        Q_EMIT rootInfoChanged();
                });
        connect(m_client, &MatrixClient::eventEdited, this,
                [this](const QString &roomId, const QString &eventId) {
                    if (roomId == m_roomId && eventId == m_rootEventId
                        && m_model.rowForStableId(m_rootEventId) < 0)
                        Q_EMIT rootInfoChanged();
                });
        connect(m_client, &MatrixClient::eventRedacted, this,
                &ThreadController::onEventRedacted);
        connect(m_client, &MatrixClient::roomsChanged, this,
                &ThreadController::refreshRoomThreadUnread);
        connect(m_client, &MatrixClient::roomUpdated, this,
                [this](const QString &roomId) {
                    if (roomId == m_currentRoomId)
                        refreshRoomThreadUnread();
                });
        connect(m_client, &MatrixClient::loggedOut, this, [this] {
            ++m_dropGeneration;
            // Unresolved thread recordings must not outlive the session on
            // disk. Mirrors MessageComposer's cleanup.
            for (const VoiceOp &op : std::as_const(m_voiceOps))
                QFile::remove(op.localPath);
            m_voiceOps.clear();
        });
        connect(m_client, &MatrixClient::timelineReset, this,
                [this](const QString &timelineId) {
                    if (timelineId != this->timelineId()) {
                        if (m_state != Closed)
                            traceState("stale_reset");
                        return;
                    }
                    if (m_state == Opening)
                        setState(Ready);
                    if (m_state == Ready) {
                        startHistoryFill();
                        pumpAttachments();
                    }
                });
        connect(m_client, &MatrixClient::threadTimelineFailed, this,
                [this](const QString &roomId, const QString &rootEventId,
                       const QString &category) {
                    if (m_state != Closed && roomId == m_roomId
                        && rootEventId == m_rootEventId) {
                        // Nothing leaves until the thread opens again, so
                        // later messages must not wait for these rows.
                        for (auto &entry : m_attachments->entries()) {
                            if (entry.state == QLatin1String("queued"))
                                m_attachments->dropSendTurn(entry);
                        }
                        for (PendingPastes::Paste &paste : m_pastes.all()) {
                            if (paste.trayKey != this->timelineId())
                                continue;
                            paste.sendTurn = 0;
                            if (const quint64 place =
                                    std::exchange(paste.sendPlace, 0))
                                m_client->endSendPlace(place);
                        }
                        setState(Failed, category);
                    }
                    else if (m_state != Closed)
                        traceState("stale_failure");
                });
        connect(m_client, &MatrixClient::threadSubscriptionState, this,
                [this](const QString &roomId, const QString &rootEventId,
                       bool supported, bool subscribed, bool automatic) {
                    if (m_state == Closed || roomId != m_roomId
                        || rootEventId != m_rootEventId)
                        return;
                    m_followSupported = supported;
                    m_followed = supported && subscribed;
                    m_followAutomatic = supported && automatic;
                    m_followBusy = false;
                    Q_EMIT followStateChanged();
                });
        connect(m_client, &MatrixClient::threadSubscriptionResult, this,
                [this](const QString &roomId, const QString &rootEventId,
                       bool ok, bool) {
                    if (m_state == Closed || roomId != m_roomId
                        || rootEventId != m_rootEventId)
                        return;
                    if (!ok) {
                        m_followBusy = false;
                        Q_EMIT followStateChanged();
                        m_client->queryThreadSubscription(m_roomId,
                                                          m_rootEventId);
                    }
                });
        connect(m_client, &MatrixClient::threadListUpdated, this,
                [this](const QString &roomId, const QVariantList &threads,
                       bool endReached, bool failed) {
                    if (m_listRoomId.isEmpty() || roomId != m_listRoomId)
                        return;
                    // One room fetch serves every entry's unread flag.
                    const QList<TimelineEvent> roomEvents =
                        m_client->timeline(roomId);
                    QHash<QString, const TimelineEvent *> byRoot;
                    byRoot.reserve(roomEvents.size() * 2);
                    for (const TimelineEvent &event : roomEvents) {
                        if (!byRoot.contains(event.eventId))
                            byRoot.insert(event.eventId, &event);
                    }
                    const auto unreadHint = [this, &byRoot, &roomId](
                                                const QString &id) {
                        const auto it = byRoot.constFind(id);
                        return it != byRoot.constEnd()
                               && unreadForEvent(roomId, *it.value());
                    };
                    // Servers that bundle no latest reply leave latestTimestamp
                    // null, so activity falls back to the root and ties are broken.
                    struct Key {
                        bool unread;
                        qint64 activity;
                        qint64 root;
                        QString id;
                        QVariant entry;
                    };
                    QList<Key> keys;
                    keys.reserve(threads.size());
                    for (const QVariant &entry : threads) {
                        const QVariantMap map = entry.toMap();
                        const QString id =
                            map.value(QStringLiteral("rootEventId")).toString();
                        const qint64 root =
                            map.value(QStringLiteral("rootTimestamp"))
                                .toDateTime().toMSecsSinceEpoch();
                        const QDateTime latest =
                            map.value(QStringLiteral("latestTimestamp"))
                                .toDateTime();
                        keys.append({ unreadHint(id),
                                      latest.isValid()
                                          ? latest.toMSecsSinceEpoch() : root,
                                      root, id, entry });
                    }
                    std::stable_sort(keys.begin(), keys.end(),
                                     [](const Key &a, const Key &b) {
                        if (a.unread != b.unread)
                            return a.unread;
                        if (a.activity != b.activity)
                            return a.activity > b.activity;
                        if (a.root != b.root)
                            return a.root > b.root;
                        return a.id < b.id;
                    });
                    QVariantList sorted;
                    sorted.reserve(keys.size());
                    for (const Key &key : std::as_const(keys))
                        sorted.append(key.entry);
                    for (auto &entry : sorted) {
                        QVariantMap map = entry.toMap();
                        map.insert(QStringLiteral("unread"),
                                   unreadHint(map.value(
                                                  QStringLiteral("rootEventId"))
                                                  .toString()));
                        // Decorated once here, not per QML binding evaluation.
                        entry = forum::decorateEntry(map);
                    }
                    // A new list resets the view to its top.
                    if (sorted == m_threadList && !m_listLoading
                        && m_listEndReached == endReached && m_listFailed == failed)
                        return;
                    m_threadList = sorted;
                    m_listLoading = false;
                    m_listEndReached = endReached;
                    m_listFailed = failed;
                    Q_EMIT listStateChanged();
                });
        connect(m_client, &MatrixClient::loggedOut, this,
                [this] {
                    m_pendingThreadReads.clear();
                    m_threadReadThroughMs.clear();
                    closeInternal(true);
                    closeListSubscription();
                    discardAllAttachments();
                });
        connect(m_client, &MatrixClient::threadReadMarkerAdvanced, this,
                [this](const QString &, const QString &, quint64 opId) {
                    const auto it = m_pendingThreadReads.find(opId);
                    if (it == m_pendingThreadReads.end())
                        return;
                    const PendingThreadRead done = it.value();
                    m_pendingThreadReads.erase(it);
                    traceState("receipt_ack");
                    noteThreadReadThrough(done.roomId, done.rootId,
                                          done.timestampMs);
                    Q_EMIT threadReadSent(done.roomId, done.rootId,
                                          done.timestampMs);
                });
        connect(m_client, &MatrixClient::threadMarkReadFailed, this,
                [this](const QString &, const QString &, quint64 opId) {
                    const auto it = m_pendingThreadReads.find(opId);
                    if (it == m_pendingThreadReads.end())
                        return;
                    const PendingThreadRead failed = it.value();
                    m_pendingThreadReads.erase(it);
                    traceState("receipt_failed");
                    if (failed.roomId == m_roomId && failed.rootId == m_rootEventId
                        && m_lastMarkedReadEventId == failed.eventId)
                        m_lastMarkedReadEventId.clear();
                });
    }
    Q_EMIT supportedChanged();
}

bool ThreadController::supported() const
{
    return m_client && m_client->supportsThreadTimelines();
}

QString ThreadController::timelineId() const
{
    if (m_roomId.isEmpty() || m_rootEventId.isEmpty())
        return {};
    return MatrixClient::threadTimelineId(m_roomId, m_rootEventId);
}

void ThreadController::openThread(const QString &roomId,
                                  const QString &rootEventId)
{
    if (!supported() || roomId.isEmpty() || rootEventId.isEmpty())
        return;
    if (m_state != Closed && roomId == m_roomId && rootEventId == m_rootEventId
        && m_state != Failed)
        return;

    Q_EMIT aboutToOpenThread(roomId, rootEventId);
    m_draftDebounce.stop();
    saveDraftNow();

    const QString previousRoom = m_roomId;
    const QString previousRoot = m_rootEventId;

    parkAttachments();

    stopHistoryFill();
    ++m_traceGeneration;
    m_roomId = roomId;
    m_slashJoinOp = 0;
    m_rootEventId = rootEventId;
    m_failureCategory.clear();
    cancelReply();
    resetEditState();
    clearComposerText();
    restoreDraft();
    clearNavigation(true);
    if (m_model.roomId() == timelineId())
        m_model.reloadFromBackend();
    else
        m_model.setRoomId(timelineId());
    resetFollowState();
    m_lastMarkedReadEventId.clear();
    setState(Opening);
    // Not while the previous thread's Ready state still lets rows leave.
    m_attachments->restoreEntries(m_parkedAttachments.take(timelineId()));
    if (!previousRoot.isEmpty()
        && (previousRoom != roomId || previousRoot != rootEventId))
        m_client->closeThreadView(previousRoom, previousRoot);
    m_client->openThreadView(roomId, rootEventId);
    m_followBusy = true;
    Q_EMIT followStateChanged();
    m_client->queryThreadSubscription(roomId, rootEventId);
}

void ThreadController::reopen()
{
    if (!supported() || m_state == Closed || m_roomId.isEmpty()
        || m_rootEventId.isEmpty())
        return;
    setState(Opening);
    m_client->closeThreadView(m_roomId, m_rootEventId);
    m_client->openThreadView(m_roomId, m_rootEventId);
}

void ThreadController::close()
{
    closeInternal(false);
}

void ThreadController::closeNow()
{
    closeInternal(true);
}

void ThreadController::closeInternal(bool clearModelNow)
{
    m_draftDebounce.stop();
    saveDraftNow();
    m_draftDirty = false;
    parkAttachments();
    stopHistoryFill();
    const bool wasActive = m_state != Closed;
    if (wasActive)
        traceState("close_requested");
    if (m_client && wasActive)
        m_client->closeThreadView(m_roomId, m_rootEventId);
    m_roomId.clear();
    m_slashJoinOp = 0;
    m_rootEventId.clear();
    m_failureCategory.clear();
    if (clearModelNow) {
        m_model.setRoomId(QString{});
    } else {
        // Clearing the model destroys every reply delegate; the panel is
        // already hidden by the Closed state, so let the next turn do it.
        const QString modelId = m_model.roomId();
        QTimer::singleShot(0, this, [this, modelId] {
            if (m_state == Closed && m_model.roomId() == modelId)
                m_model.setRoomId(QString{});
        });
    }
    cancelReply();
    resetEditState();
    clearComposerText();
    clearNavigation(true);
    resetFollowState();
    m_lastMarkedReadEventId.clear();
    for (const VoiceOp &op : std::as_const(m_voiceOps))
        QFile::remove(op.localPath);
    m_voiceOps.clear();
    if (wasActive) {
        m_lastReplyCount = -1;
        setState(Closed);
    }
}

void ThreadController::sendText(const QString &body)
{
    sendTextInternal(body,true);
}

void ThreadController::sendTextBypassingCommands(const QString &body)
{
    sendTextInternal(body,false);
}

void ThreadController::sendTextInternal(const QString &body, bool allowCommands)
{
    if (!m_client || m_state == Closed || m_roomId.isEmpty()
        || m_rootEventId.isEmpty())
        return;
    const mention::Expansion expansion =
        mention::expand(m_text, m_mentionRefs, m_roomMentionAllowed);
    QString outBody = expansion.body.trimmed();
    if (outBody.isEmpty())
        outBody = body.trimmed();
    const QStringList mentionIds = expansion.userIds;

    if (!m_editEventId.isEmpty()) {
        if (m_text == m_editSeedText
            || (m_editMediaCaption && outBody.isEmpty() && !canRemoveCaption()))
            cancelEdit();
        else
            sendEdit(outBody, mentionIds, QVariantMap());
        return;
    }

    if (allowCommands && !outBody.isEmpty()) {
        const SlashCommands::Parse parsed = SlashCommands::parse(outBody);
        switch (parsed.kind) {
        case SlashCommands::Parse::NotACommand:
            break;
        case SlashCommands::Parse::Escaped:
            outBody = parsed.literalText.trimmed();
            break;
        case SlashCommands::Parse::Unknown:
            break;
        case SlashCommands::Parse::Known: {
            SlashCommands::Actions actions;
            actions.send = [this](const QString &b, const QStringList &ids,
                                  const QVariantMap &spec) {
                sendThreadBody(b, ids, spec);
            };
            actions.join = [this](const QString &target) {
                m_slashJoinOp =
                    m_client->joinRoomByIdOrAlias(target, QStringList());
                if (m_slashJoinOp == 0) {
                    setCommandError(joinerror::describe(
                        m_client->supportsJoinByAddress()
                            ? QStringLiteral("network")
                            : QStringLiteral("unsupported")));
                }
            };
            actions.invite = [this](const QString &userId) {
                m_client->inviteUsers(m_roomId, { userId });
            };
            actions.kick = [this](const QString &userId, const QString &reason) {
                m_client->kickUser(m_roomId, userId, reason);
            };
            actions.ban = [this](const QString &userId, const QString &reason) {
                m_client->banUser(m_roomId, userId, reason);
            };
            actions.unban = [this](const QString &userId, const QString &reason) {
                m_client->unbanUser(m_roomId, userId, reason);
            };
            actions.setTopic = [this](const QString &topic) {
                m_client->setRoomTopic(m_roomId, topic);
            };
            actions.setRoomName = [this](const QString &name) {
                m_client->setRoomName(m_roomId, name);
            };
            actions.setDisplayName = [this](const QString &name) {
                Q_EMIT displayNameChangeRequested(name);
            };
            actions.toggleComposerMode = [this] {
                Q_EMIT composerModeToggleRequested();
                if (!m_text.isEmpty())
                    m_draftDirty = true;
                clearComposerText();
            };
            actions.clearComposer = [this] {
                ++m_dropGeneration;
                discardPendingPastes();
                m_attachments->clearAll();
                cancelReply();
                if (!m_text.isEmpty())
                    m_draftDirty = true;
                clearComposerText();
            };
            const SlashCommands::Outcome outcome =
                SlashCommands::execute(parsed, mentionIds, actions);
            if (!outcome.error.isEmpty()) {
                setCommandError(outcome.error);
                return;
            }
            if (outcome.retireDraft)
                retireComposerDraft();
            return;
        }
        }
    }

    // The text rides on an attachment this send owns (MSC2530); raw bytes
    // need a backend whose thread bytes send carries a caption.
    const bool hasUserMention =
        std::any_of(mentionIds.cbegin(), mentionIds.cend(),
                    [](const QString &id) {
                        return id != QLatin1String("@room");
                    });
    if (m_sendTextAsCaption && !outBody.isEmpty() && !hasUserMention) {
        const bool bytesCaption = m_client->supportsCaptionedAttachmentBytes();
        for (auto &entry : m_attachments->entries()) {
            if (entry.state != QLatin1String("queued") || entry.sendRequested
                || entry.isSvg
                || (entry.localPath.isEmpty() && !entry.spoiler && !bytesCaption))
                continue;
            entry.caption = outBody;
            outBody.clear();
            break;
        }
    }
    const bool dispatched = dispatchAttachments();
    const bool pasted = requestPendingPastes();
    if (outBody.isEmpty()) {
        if (dispatched || pasted) {
            cancelReply();
            retireComposerDraft();
        }
        return;
    }
    sendThreadBody(outBody, mentionIds, QVariantMap());
    retireComposerDraft();
}

void ThreadController::sendPrepared(const QString &body, const QString &html,
                                    const QStringList &mentionUserIds)
{
    if (!m_client || m_state == Closed || m_roomId.isEmpty()
        || m_rootEventId.isEmpty())
        return;
    if (!m_editEventId.isEmpty()) {
        if (m_text.trimmed() == m_editSeedText.trimmed()) {
            cancelEdit();
            return;
        }
        if (body.trimmed().isEmpty()) {
            sendEdit(QString(), QStringList(), QVariantMap());
            return;
        }
        sendEdit(body, mentionUserIds,
                 html.isEmpty()
                     ? QVariantMap{ { QStringLiteral("format"),
                                      QStringLiteral("plain") } }
                     : QVariantMap{ { QStringLiteral("format"),
                                      QStringLiteral("html") },
                                    { QStringLiteral("html"), html } });
        return;
    }
    if (body.trimmed().isEmpty())
        return;
    dispatchAttachments();
    requestPendingPastes();
    sendThreadBody(body, mentionUserIds,
                   html.isEmpty()
                       ? QVariantMap{ { QStringLiteral("format"),
                                        QStringLiteral("plain") } }
                       : QVariantMap{ { QStringLiteral("format"),
                                        QStringLiteral("html") },
                                      { QStringLiteral("html"), html } });
    retireComposerDraft();
}

void ThreadController::sendEdit(const QString &bodyIn,
                                const QStringList &mentionIds,
                                const QVariantMap &specIn)
{
    if (bodyIn.trimmed().isEmpty()) {
        if (m_editMediaCaption) {
            m_client->editMediaCaption(m_editTimelineId, m_editEventId,
                                       QString(), QStringList(), QVariantMap());
            cancelEdit();
            return;
        }
        setCommandError(QCoreApplication::translate(
            "MessageComposer",
            "An edit cannot be empty. Delete the message instead."));
        return;
    }
    const auto submit = [this, &mentionIds](QString body, QVariantMap spec) {
        if (m_outgoingEmoji)
            m_outgoingEmoji(body, spec);
        QVariantMap emoticons = spec.value(QStringLiteral("emoticons")).toMap();
        for (auto it = m_editEmoticons.cbegin(); it != m_editEmoticons.cend();
             ++it) {
            if (body.contains(it.key()) && !emoticons.contains(it.key()))
                emoticons.insert(it.key(), it.value());
        }
        if (!emoticons.isEmpty()) {
            if (!spec.contains(QStringLiteral("format")))
                spec.insert(QStringLiteral("format"), QStringLiteral("markdown"));
            spec.insert(QStringLiteral("emoticons"), emoticons);
        }
        if (m_editMediaCaption) {
            m_client->editMediaCaption(m_editTimelineId, m_editEventId, body,
                                       mentionIds, spec);
            return;
        }
        if (spec.isEmpty())
            m_client->editMessage(m_editTimelineId, m_editEventId, body,
                                  mentionIds);
        else
            m_client->editMessage(m_editTimelineId, m_editEventId, body,
                                  mentionIds, spec);
    };
    const SlashCommands::Parse parsed = SlashCommands::parse(bodyIn);
    if (specIn.isEmpty() && parsed.kind == SlashCommands::Parse::Known
        && parsed.name == QLatin1String("spoiler")) {
        SlashCommands::Actions actions;
        actions.send = [&submit](const QString &b, const QStringList &,
                                 const QVariantMap &spec) { submit(b, spec); };
        const SlashCommands::Outcome outcome =
            SlashCommands::execute(parsed, mentionIds, actions);
        if (!outcome.error.isEmpty()) {
            setCommandError(outcome.error);
            return;
        }
    } else {
        submit(bodyIn, specIn);
    }
    cancelEdit();
}

void ThreadController::sendThreadBody(const QString &bodyIn,
                                      const QStringList &mentionIds,
                                      const QVariantMap &bodySpecIn)
{
    QString body = bodyIn;
    QVariantMap bodySpec = bodySpecIn;
    if (m_outgoingEmoji)
        m_outgoingEmoji(body, bodySpec);
    const quint64 sendId = m_drafts
        ? m_drafts->noteSent(timelineId(), m_roomId, currentDraft()) : 0;
    // Always the SDK thread path (sendThreadReplyTo), never sendTextMessage,
    // so a thread reply cannot land as a room message. An empty in-reply-to
    // is a plain thread reply.
    {
        const TextSendScope text(m_client, sendId);
        m_client->sendThreadReplyTo(m_roomId, m_rootEventId, m_replyToEventId,
                                    body, mentionIds, bodySpec);
    }
    if (!m_replyToEventId.isEmpty())
        cancelReply();
}

void ThreadController::retireComposerDraft()
{
    m_draftDebounce.stop();
    if (m_drafts && !timelineId().isEmpty()
        && (m_draftDirty || !m_text.isEmpty()))
        m_drafts->clear(timelineId());
    m_draftDirty = false;
    clearComposerText();
}

void ThreadController::setCommandError(const QString &error)
{
    if (m_commandError == error)
        return;
    m_commandError = error;
    Q_EMIT commandErrorChanged();
}

void ThreadController::setText(const QString &text)
{
    if (m_text == text)
        return;
    m_mentionRefs = mention::shiftRefs(m_mentionRefs, m_text, text);
    m_text = text;
    setCommandError(QString());
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    markDraftDirty();
}

void ThreadController::clearComposerText()
{
    m_mentionRefs.clear();
    Q_EMIT mentionRangesChanged();
    if (m_text.isEmpty())
        return;
    m_text.clear();
    Q_EMIT textChanged();
}

QVariantMap ThreadController::mentionTokenAt(const QString &text,
                                             int cursorPos) const
{
    const mention::Token tok = mention::activeToken(text, cursorPos);
    QVariantMap out;
    if (!tok.active) {
        out.insert(QStringLiteral("active"), false);
        return out;
    }
    const int tokEnd = qBound(0, cursorPos, text.length());
    for (const mention::MentionRef &ref : m_mentionRefs) {
        const int rs = ref.start;
        const int re = ref.start + ref.length;
        if (tok.start < re && rs < tokEnd) {
            out.insert(QStringLiteral("active"), false);
            return out;
        }
    }
    out.insert(QStringLiteral("active"), true);
    out.insert(QStringLiteral("start"), tok.start);
    out.insert(QStringLiteral("query"), tok.query);
    return out;
}

int ThreadController::insertMention(const QString &userId,
                                    const QString &displayName, int tokenStart,
                                    int cursorPos)
{
    if (userId.isEmpty())
        return cursorPos;
    const mention::InsertResult res = mention::buildInsertion(
        m_text, tokenStart, cursorPos, userId, displayName);
    m_mentionRefs = mention::shiftRefs(m_mentionRefs, m_text, res.text);
    m_mentionRefs.append(res.ref);
    m_text = res.text;
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    markDraftDirty();
    return res.cursorPos;
}

void ThreadController::requestQuote(const QString &text)
{
    if (!text.isEmpty())
        Q_EMIT quoteInsertRequested(text);
}

bool ThreadController::pollsSupported() const
{
    return m_client && m_client->supportsPolls() && supported();
}

bool ThreadController::createPoll(const QString &question,
                                  const QStringList &answers,
                                  bool undisclosed, int maxSelections)
{
    return createPollWithIds(question, answers, QStringList(), undisclosed,
                             maxSelections);
}

bool ThreadController::createPollWithIds(const QString &question,
                                         const QStringList &answers,
                                         const QStringList &answerIds,
                                         bool undisclosed, int maxSelections)
{
    if (!m_client || m_state != Ready || m_roomId.isEmpty()
        || m_rootEventId.isEmpty() || m_pendingPollOp != 0
        || (!answerIds.isEmpty() && answerIds.size() != answers.size()))
        return false;
    m_pendingPollOp = m_client->createPoll(m_roomId, m_rootEventId, question,
                                           answers, answerIds, undisclosed,
                                           maxSelections);
    return m_pendingPollOp != 0;
}

bool ThreadController::attachmentsSupported() const
{
    return m_client && m_client->supportsAttachmentSend() && supported()
        && m_state != Closed;
}

void ThreadController::addAttachment(const QUrl &fileUrl)
{
    if (!attachmentsSupported()) {
        Q_EMIT attachmentRejected(
            tr("Attachments are not supported on this backend."));
        return;
    }
    const QString reason = m_attachments->addFile(fileUrl);
    if (!reason.isEmpty())
        Q_EMIT attachmentRejected(reason);
}

void ThreadController::addAttachments(const QVariantList &fileUrls)
{
    if (!attachmentsSupported()) {
        Q_EMIT attachmentRejected(
            tr("Attachments are not supported on this backend."));
        return;
    }
    for (const QVariant &value : fileUrls) {
        const QUrl url = value.toUrl();
        if (!url.isValid())
            continue;
        const QString reason = m_attachments->addFile(url, true);
        if (!reason.isEmpty())
            Q_EMIT attachmentRejected(reason);
    }
}

void ThreadController::addDroppedAttachments(const QList<QUrl> &urls,
                                             const QString &portalKey,
                                             bool fromClipboard)
{
    if (!attachmentsSupported()) {
        Q_EMIT attachmentRejected(
            tr("Attachments are not supported on this backend."));
        return;
    }
    // Room and root alone are not enough across a sign-out: session, client
    // and account must all still match.
    const QString roomId = m_roomId;
    const QString rootId = m_rootEventId;
    const quint64 generation = m_dropGeneration;
    const MatrixClient *client = m_client.data();
    const QString userId = m_client->currentUserId();
    AttachmentQueueModel::resolveDroppedUrls(
        urls, portalKey, this,
        [this, roomId, rootId, generation, client, userId](
            const QList<QUrl> &resolved) {
            if (m_roomId != roomId || m_rootEventId != rootId
                || m_dropGeneration != generation || m_client.data() != client
                || !m_client || m_client->currentUserId() != userId)
                return;
            if (resolved.isEmpty()) {
                Q_EMIT attachmentRejected(tr("That file cannot be read."));
                return;
            }
            for (const QUrl &url : resolved) {
                const QString reason = m_attachments->addFile(url, true);
                if (!reason.isEmpty())
                    Q_EMIT attachmentRejected(reason);
            }
        },
        fromClipboard);
}

bool ThreadController::pasteFromClipboard()
{
    if (!attachmentsSupported())
        return false;
    const QClipboard *clipboard = QGuiApplication::clipboard();
    const QMimeData *mime = clipboard ? clipboard->mimeData() : nullptr;
    if (!mime)
        return false;

    if (mime->hasUrls()) {
        QList<QUrl> local;
        const auto urls = mime->urls();
        for (const QUrl &url : urls) {
            if (url.isLocalFile())
                local.append(url);
        }
        if (!local.isEmpty()) {
            addDroppedAttachments(
                local, AttachmentQueueModel::portalKeyFromMimeData(mime), true);
            return true;
        }
    }

    if (QImage image = AttachmentQueueModel::clipboardImage(mime);
        !image.isNull()) {
        if (qint64(image.width()) * image.height()
            > AttachmentQueueModel::kAsyncPastePixels) {
            PendingPastes::Paste paste;
            paste.roomId = m_roomId;
            paste.threadRootId = m_rootEventId;
            paste.trayKey = timelineId();
            paste.userId = m_client->currentUserId();
            paste.size =
                (image.width() > AttachmentQueueModel::kPasteMaxEdge
                 || image.height() > AttachmentQueueModel::kPasteMaxEdge)
                ? QSize(image.width(), image.height()).scaled(
                      AttachmentQueueModel::kPasteMaxEdge,
                      AttachmentQueueModel::kPasteMaxEdge,
                      Qt::KeepAspectRatio)
                : image.size();
            const quint64 id = m_pastes.add(std::move(paste));
            auto *watcher = new QFutureWatcher<QByteArray>(this);
            connect(watcher, &QFutureWatcher<QByteArray>::finished, this,
                    [this, watcher, id]() {
                        m_pastes.encoded(id, watcher->result());
                        watcher->deleteLater();
                        deliverPastes();
                    });
            auto *encode = new PasteEncodeRunnable();
            encode->image = image;
            watcher->setFuture(encode->promise.future());
            QThreadPool::globalInstance()->start(encode);
            return true;
        }
        if (image.width() > AttachmentQueueModel::kPasteMaxEdge
            || image.height() > AttachmentQueueModel::kPasteMaxEdge)
            image = image.scaled(AttachmentQueueModel::kPasteMaxEdge,
                                 AttachmentQueueModel::kPasteMaxEdge,
                                 Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!image.save(&buffer, "PNG")) {
            Q_EMIT attachmentRejected(
                tr("The clipboard image could not be read."));
            return true;
        }
        const QString reason = m_attachments->addImageData(
            bytes, QStringLiteral("image/png"), image.width(), image.height());
        if (!reason.isEmpty())
            Q_EMIT attachmentRejected(reason);
        return true;
    }
    return false;
}

bool ThreadController::requestPendingPastes()
{
    // As in dispatchAttachments: nothing leaves the tray until the thread is
    // open, so later messages must not wait behind it.
    if (m_state != Ready)
        return false;
    bool any = false;
    for (PendingPastes::Paste &paste : m_pastes.all()) {
        if (paste.sendRequested || paste.trayKey != timelineId())
            continue;
        // Taken through an entry, so a paste and a row share one order.
        AttachmentQueueModel::Entry turn;
        turn.threadRootId = paste.threadRootId;
        m_attachments->takeSendTurn(turn, m_roomId);
        paste.sendRequested = true;
        paste.replyToEventId = m_replyToEventId;
        paste.sendTurn = turn.sendTurn;
        paste.sendPlace = turn.sendPlace;
        any = true;
    }
    return any;
}

void ThreadController::deliverPastes()
{
    while (const auto paste = m_pastes.takeReady())
        deliverPaste(*paste);
}

void ThreadController::deliverPaste(const PendingPastes::Paste &paste)
{
    // Whatever keeps the picture out of the tray must give up its place.
    auto unused = qScopeGuard([this, place = paste.sendPlace] {
        if (m_client && place != 0)
            m_client->endSendPlace(place);
    });
    if (!m_client || m_client->currentUserId() != paste.userId)
        return;
    const bool elsewhere = paste.trayKey != timelineId();
    if (paste.bytes.isEmpty()) {
        Q_EMIT attachmentRejected(tr("The clipboard image could not be read."));
        return;
    }
    const QString reason = m_attachments->addImageData(
        paste.bytes, QStringLiteral("image/png"), paste.size.width(),
        paste.size.height(), true);
    if (!reason.isEmpty()) {
        Q_EMIT attachmentRejected(reason);
        return;
    }
    if (!elsewhere && !paste.sendRequested)
        return;
    const int row = static_cast<int>(m_attachments->entries().size()) - 1;
    const auto fill = [&](AttachmentQueueModel::Entry &entry) {
        entry.sendRequested = true;
        entry.threadRootId = paste.threadRootId;
        entry.replyToEventId = paste.replyToEventId;
        entry.sendTurn = paste.sendTurn;
        entry.sendPlace = paste.sendPlace;
        unused.dismiss();
        if (entry.state == QLatin1String("failed"))
            m_attachments->dropSendTurn(entry);
        m_attachments->prioritizeSendPreparation(entry);
    };
    if (!elsewhere) {
        fill(m_attachments->entries()[row]);
        pumpAttachments();
        return;
    }
    // It belongs to the thread it was pasted in, and leaves this tray before it
    // is marked for sending, or it could go out here.
    AttachmentQueueModel::Entry taken = m_attachments->takeAt(row);
    auto &parked = m_parkedAttachments[paste.trayKey];
    parked.append(std::move(taken));
    m_parkedTargets.insert(paste.trayKey, {paste.roomId, paste.threadRootId});
    if (!paste.sendRequested)
        return;
    fill(parked.last());
    pumpParked(paste.trayKey);
}

void ThreadController::discardPendingPastes()
{
    const auto pastes = m_pastes.takeAll();
    for (const PendingPastes::Paste &paste : pastes) {
        if (m_client && paste.sendPlace != 0)
            m_client->endSendPlace(paste.sendPlace);
    }
}

void ThreadController::reserveVoicePlace()
{
    const bool wasReserved = voicePlaceReserved();
    const quint64 oldPlace = std::exchange(m_reservedVoice, {}).sendPlace;
    if (m_client && oldPlace != 0)
        m_client->endSendPlace(oldPlace);
    if (m_client && m_state == Ready && !m_roomId.isEmpty()
        && !m_rootEventId.isEmpty())
        m_reservedVoice = {m_roomId, m_rootEventId, m_replyToEventId,
                           m_client->reserveSendPlace(m_roomId, m_rootEventId),
                           nextSendSerial()};
    if (voicePlaceReserved() != wasReserved)
        Q_EMIT voicePlaceReservedChanged();
}

QSet<quint64> ThreadController::unstoredSends() const
{
    QSet<quint64> serials;
    if (voicePlaceReserved())
        serials.insert(m_reservedVoice.serial);
    for (const VoiceOp &op : m_voiceOps)
        serials.insert(op.serial);
    m_pastes.addUnstored(serials);
    AttachmentQueueModel::addUnstored(m_attachments->entries(), serials);
    for (const auto &entries : m_parkedAttachments)
        AttachmentQueueModel::addUnstored(entries, serials);
    return serials;
}

bool ThreadController::hasUnfinishedSends() const
{
    const auto unfinished = [](const QList<AttachmentQueueModel::Entry> &entries) {
        return std::any_of(entries.cbegin(), entries.cend(),
                           [](const AttachmentQueueModel::Entry &entry) {
                               return entry.sendRequested
                                   && entry.state == QLatin1String("queued");
                           });
    };
    return voicePlaceReserved() || !m_voiceOps.isEmpty() || m_pastes.anySent()
        || unfinished(m_attachments->entries())
        || std::any_of(m_parkedAttachments.cbegin(), m_parkedAttachments.cend(),
                       unfinished);
}

void ThreadController::releaseVoicePlace()
{
    const bool wasReserved = voicePlaceReserved();
    const quint64 place = std::exchange(m_reservedVoice, {}).sendPlace;
    if (m_client && place != 0)
        m_client->endSendPlace(place);
    if (wasReserved)
        Q_EMIT voicePlaceReservedChanged();
}

bool ThreadController::dispatchAttachments()
{
    if (!m_client || m_state != Ready || m_roomId.isEmpty()
        || m_rootEventId.isEmpty())
        return false;
    bool any = false;
    auto &entries = m_attachments->entries();
    for (int row = 0; row < entries.size(); ++row) {
        if (entries[row].state != QLatin1String("queued"))
            continue;
        any = true;
        // A row an earlier Send already asked for keeps its target and turn.
        if (entries[row].sendRequested)
            continue;
        entries[row].sendRequested = true;
        entries[row].threadRootId = m_rootEventId;
        if (!m_replyToEventId.isEmpty())
            entries[row].replyToEventId = m_replyToEventId;
        m_attachments->takeSendTurn(entries[row], m_roomId);
        m_attachments->prioritizeSendPreparation(entries[row]);
    }
    pumpAttachments();
    return any;
}

// One row at a time in send order, as MessageComposer::pumpAttachments does:
// dispatching every row at once lands them in upload-completion order.
void ThreadController::pumpAttachments()
{
    if (!m_client || m_state != Ready || m_roomId.isEmpty()
        || m_rootEventId.isEmpty())
        return;
    m_attachments->sendInTurn(m_attachments->entries(), m_roomId, true,
                              [this](int row) { dispatchAttachment(row); });
}

void ThreadController::dispatchAttachment(int row)
{
    if (m_state != Ready || row < 0 || row >= m_attachments->entries().size())
        return;
    dispatchEntry(m_attachments->entries()[row], m_roomId, m_rootEventId);
    m_attachments->updateEntry(row);
}

void ThreadController::dispatchEntry(AttachmentQueueModel::Entry &entry,
                                     const QString &roomId, const QString &rootEventId)
{
    if (!m_client || roomId.isEmpty() || rootEventId.isEmpty()
        || entry.state != QLatin1String("queued") || !entry.sendRequested
        || entry.posterPending || entry.artifactPending
        || entry.variantApplyRequest != 0)
        return;
    quint64 opId = 0;
    // The same metadata policy as the room composer, at this send path's own
    // choke point (a thread image used to leave with its GPS block intact).
    QString sendPath;
    QByteArray sendData;
    QString strippedSub;
    const auto prepared = m_attachments->prepareImageForSend(
        entry, m_imagePrep, m_imageMetadataMode, true, sendPath, sendData,
        strippedSub);
    if (prepared == AttachmentQueueModel::SendImage::Deferred)
        return;
    const SendPlaceScope place(m_client, std::exchange(entry.sendPlace, 0));
    if (prepared == AttachmentQueueModel::SendImage::Refused) {
        entry.state = QStringLiteral("failed");
        entry.error = tr("Photo details could not be removed from this image, "
                         "so it was not sent. You can change this under "
                         "Settings, Privacy.");
        return;
    }
    if (prepared == AttachmentQueueModel::SendImage::Stale) {
        entry.state = QStringLiteral("failed");
        entry.error = tr("The file changed since it was attached. Remove it "
                         "and attach the current version again.");
        return;
    }
    if (entry.spoiler) {
        opId = entry.isSvg ? 0 : m_client->sendSpoilerMedia(
            roomId, rootEventId,
            entry.localPath.isEmpty() ? QString() : sendPath, sendData,
            entry.fileName, entry.mime, entry.caption, entry.width, entry.height,
            entry.durationMs, entry.animated, entry.poster, entry.posterWidth,
            entry.posterHeight, entry.replyToEventId);
    } else if (entry.localPath.isEmpty() && !entry.caption.isEmpty()) {
        opId = m_client->sendCaptionedAttachmentBytes(
            roomId, rootEventId, sendData, entry.fileName, entry.mime,
            entry.caption, entry.width, entry.height, entry.replyToEventId);
    } else if (entry.localPath.isEmpty()) {
        opId = m_client->sendThreadAttachmentBytes(
            roomId, rootEventId, sendData, entry.fileName, entry.mime,
            entry.width, entry.height, entry.replyToEventId);
    } else if (entry.isVideo) {
        opId = m_client->sendThreadVideo(
            roomId, rootEventId, sendPath,
            AttachmentQueueModel::outgoingName(entry, sendPath), entry.mime,
            entry.caption, entry.width, entry.height, entry.durationMs,
            entry.poster, entry.posterWidth, entry.posterHeight,
            entry.replyToEventId);
    } else if (entry.isSvg) {
        opId = 0;
    } else {
        opId = m_client->sendThreadAttachment(
            roomId, rootEventId, sendPath,
            AttachmentQueueModel::outgoingName(entry, sendPath), entry.mime,
            entry.caption, entry.width, entry.height, entry.animated,
            entry.durationMs, entry.replyToEventId);
    }
    if (opId == 0) {
        ImageSendPrep::discard(strippedSub);
        entry.state = QStringLiteral("failed");
        entry.error = tr("The attachment could not be queued.");
    } else {
        entry.state = QStringLiteral("dispatching");
        entry.opId = opId;
        entry.sessionGeneration = m_client->sessionGeneration();
        entry.committed = true;
        entry.threadRootId = rootEventId;
        m_attachments->retainDispatchSource(entry, sendPath, m_imagePrep, strippedSub);
    }
}

void ThreadController::sendVoiceMessage(const QString &localPath,
                                        const QString &mime,
                                        qreal durationMs,
                                        const QVariantList &waveform)
{
    const bool reserved = voicePlaceReserved();
    const VoiceTarget target = reserved
        ? std::exchange(m_reservedVoice, {})
        : VoiceTarget{m_roomId, m_rootEventId, m_replyToEventId, 0,
                      nextSendSerial()};
    QString rejection;
    {
        const SendPlaceScope place(m_client, target.sendPlace);
        if (!m_client || (!reserved && m_state != Ready)
            || target.roomId.isEmpty() || target.threadRootId.isEmpty()
            || localPath.isEmpty() || mime.isEmpty() || durationMs <= 0) {
            QFile::remove(localPath);
            rejection = tr("The voice message could not be sent.");
        } else if (m_attachments
                   && m_attachments->exceedsUploadLimit(
                       QFileInfo(localPath).size())) {
            QFile::remove(localPath);
            rejection = tr("The voice message is larger than the server's "
                           "upload limit (%1).")
                            .arg(AttachmentQueueModel::humanSize(
                                m_attachments->uploadLimit()));
        } else {
            QList<int> amplitudes;
            amplitudes.reserve(waveform.size());
            for (const QVariant &value : waveform)
                amplitudes.append(value.toInt());
            const QString &targetRoom = target.roomId;
            const QString &targetRoot = target.threadRootId;
            const quint64 opId = m_client->sendThreadVoiceMessage(
                targetRoom, targetRoot, localPath, mime,
                static_cast<qint64>(durationMs), amplitudes,
                target.replyToEventId);
            if (opId == 0) {
                // Never retried as a room send: a thread voice message must
                // not land in the main timeline.
                QFile::remove(localPath);
                rejection = tr("The voice message could not be sent.");
            } else {
                m_voiceOps.insert(opId,
                                  VoiceOp{localPath, targetRoom, targetRoot,
                                          target.serial});
            }
        }
    }
    if (reserved)
        Q_EMIT voicePlaceReservedChanged();
    if (!rejection.isEmpty()) {
        Q_EMIT attachmentRejected(rejection);
        return;
    }
    if (target.roomId == m_roomId && target.threadRootId == m_rootEventId
        && target.replyToEventId == m_replyToEventId)
        cancelReply();
}

void ThreadController::onAttachmentQueueFinished(quint64 opId,
                                                 const QString &roomId,
                                                 bool ok,
                                                 const QString &category)
{
    Q_UNUSED(category);
    if (!m_client || opId == 0)
        return;
    if (const auto voiceIt = m_voiceOps.constFind(opId);
        voiceIt != m_voiceOps.constEnd()) {
        const VoiceOp op = voiceIt.value();
        QFile::remove(op.localPath);
        m_voiceOps.erase(voiceIt);
        if (!ok && op.roomId == m_roomId && op.rootEventId == m_rootEventId)
            Q_EMIT attachmentRejected(
                tr("The voice message could not be sent."));
        return;
    }
    auto &entries = m_attachments->entries();
    for (int row = 0; row < entries.size(); ++row) {
        if (entries[row].opId != opId
            || entries[row].sessionGeneration != m_client->sessionGeneration()
            || (!roomId.isEmpty() && roomId != m_roomId))
            continue;
        if (entries[row].state == QLatin1String("unresolved")) {
            if (ok) {
                entries[row].state = QStringLiteral("sent");
                m_attachments->removeAt(row);
            }
            pumpAttachments();
            return;
        }
        if (ok) {
            entries[row].state = QStringLiteral("sent");
            m_attachments->removeAt(row);
        } else {
            entries[row].state = QStringLiteral("failed");
            entries[row].error = tr("Upload failed. Retry or remove.");
            entries[row].opId = 0;
            m_attachments->updateEntry(row);
        }
        pumpAttachments();
        return;
    }
    for (auto it = m_parkedAttachments.begin();
         it != m_parkedAttachments.end(); ++it) {
        for (int row = 0; row < it.value().size(); ++row) {
            auto &entry = it.value()[row];
            if (entry.opId != opId
                || entry.sessionGeneration != m_client->sessionGeneration()
                || (!roomId.isEmpty()
                    && MatrixClient::threadTimelineId(roomId, entry.threadRootId)
                           != it.key()))
                continue;
            const QString key = it.key();
            if (entry.state == QLatin1String("unresolved")) {
                if (ok) {
                    m_attachments->discardEntries({entry});
                    it.value().removeAt(row);
                    if (it.value().isEmpty())
                        m_parkedAttachments.erase(it);
                }
                pumpParked(key);
                return;
            }
            if (ok) {
                m_attachments->discardEntries({entry});
                it.value().removeAt(row);
                if (it.value().isEmpty())
                    m_parkedAttachments.erase(it);
            } else {
                entry.state = QStringLiteral("failed");
                entry.error = tr("Upload failed. Retry or remove.");
                entry.opId = 0;
            }
            pumpParked(key);
            return;
        }
    }
}

void ThreadController::parkAttachments()
{
    const QList<AttachmentQueueModel::Entry> entries = m_attachments->takeAll();
    const QString key = timelineId();
    if (key.isEmpty()) {
        m_attachments->discardEntries(entries);
        return;
    }
    if (entries.isEmpty())
        return;
    m_parkedAttachments[key].append(entries);
    m_parkedTargets.insert(key, {m_roomId, m_rootEventId});
    pumpParked(key);
}

// Rows already sent keep going while the thread is closed, in the same order.
void ThreadController::pumpParked(const QString &key)
{
    const auto it = m_parkedAttachments.find(key);
    if (it == m_parkedAttachments.end())
        return;
    const auto [roomId, rootEventId] = m_parkedTargets.value(key);
    auto &entries = it.value();
    m_attachments->sendInTurn(
        entries, roomId, true,
        [&, room = roomId, root = rootEventId](int row) {
            dispatchEntry(entries[row], room, root);
        });
}

void ThreadController::discardAllAttachments()
{
    ++m_dropGeneration;
    discardPendingPastes();
    releaseVoicePlace();
    for (const VoiceOp &op : std::as_const(m_voiceOps))
        QFile::remove(op.localPath);
    m_voiceOps.clear();
    m_attachments->clearAll();
    for (const auto &entries : std::as_const(m_parkedAttachments))
        m_attachments->discardEntries(entries);
    m_parkedAttachments.clear();
    m_parkedTargets.clear();
}

void ThreadController::beginReply(const QString &eventId)
{
    if (m_state == Closed || eventId.isEmpty())
        return;
    if (eventId == m_rootEventId) {
        cancelReply();
        return;
    }
    const int row = m_model.rowForStableId(eventId);
    if (row < 0)
        return;
    const QModelIndex idx = m_model.index(row, 0);
    m_replyToEventId = eventId;
    m_replyToSender =
        m_model.data(idx, TimelineModel::SenderDisplayNameRole).toString();
    if (m_replyToSender.isEmpty())
        m_replyToSender =
            m_model.data(idx, TimelineModel::SenderRole).toString();
    const auto &event = m_model.events().at(row);
    QString preview = m_model.replyPreviewForEvent(eventId);
    if (!preview.isEmpty() && !(event.type == TimelineEvent::Audio && event.mediaIsVoice)
        && event.formattedBody.contains(QLatin1String("data-mx-spoiler"), Qt::CaseInsensitive)) {
        preview = MessageHtml::plainTextConcealingSpoilers(
            event.formattedBody, QStringLiteral("\u2588\u2588\u2588\u2588\u2588"));
    }
    m_replyToPreview = preview.left(matrix::preview::kReplyPreviewMaxChars);
    Q_EMIT replyStateChanged();
}

void ThreadController::cancelReply()
{
    if (m_replyToEventId.isEmpty() && m_replyToSender.isEmpty()
        && m_replyToPreview.isEmpty())
        return;
    m_replyToEventId.clear();
    m_replyToSender.clear();
    m_replyToPreview.clear();
    Q_EMIT replyStateChanged();
}

void ThreadController::beginEdit(const QString &eventId, const QString &body,
                                 const QString &sanitizedHtml,
                                 const QString &editTimelineId,
                                 bool isMediaCaption,
                                 const QString &captionLabel)
{
    if (m_state == Closed || eventId.isEmpty())
        return;
    QString spoilerInner;
    const RichComposition::SpoilerShape spoiler =
        RichComposition::spoilerShapeOf(sanitizedHtml, &spoilerInner);
    if (spoiler == RichComposition::SpoilerShape::Partial) {
        setCommandError(QCoreApplication::translate(
            "MessageComposer", "Part of this message is hidden as a spoiler, "
                               "so it cannot be edited here."));
        return;
    }
    if (m_editEventId.isEmpty()) {
        m_draftDebounce.stop();
        saveDraftNow();
    }
    cancelReply();
    m_editEventId = eventId;
    m_editMediaCaption = isMediaCaption;
    m_editTimelineId = MatrixClient::isContextTimelineId(editTimelineId)
        ? MatrixClient::threadTimelineRoomId(editTimelineId) : editTimelineId;
    QString seedHtml = sanitizedHtml;
    QString prefix;
    if (spoiler == RichComposition::SpoilerShape::Whole) {
        // A /spoiler's text is sent verbatim, so it is never seeded as Markdown.
        prefix = QStringLiteral("/spoiler ");
        seedHtml = spoilerInner;
        const mention::Recovery recovered = mention::recoverFromBody(
            RichComposition::plainTextOfSanitizedHtml(spoilerInner));
        m_text = recovered.text;
        m_mentionRefs = recovered.refs;
        if (m_mentionRefs.isEmpty())
            m_mentionRefs = mention::refsFromSanitizedHtml(m_text, seedHtml);
    } else {
        m_text = RichComposition::editSeed(body, sanitizedHtml, &m_mentionRefs);
    }
    const QString plainSeed = m_text;
    m_text.prepend(prefix);
    for (mention::MentionRef &ref : m_mentionRefs)
        ref.start += prefix.size();
    m_editSeedText = m_text;
    m_editEmoticons.clear();
    for (const RichComposition::EmoticonSpan &span :
         RichComposition::emoticonSpansFromHtml(m_text, seedHtml)) {
        m_editEmoticons.insert(span.displayText, QVariantMap{
            { QStringLiteral("url"), span.url },
            { QStringLiteral("body"), span.body },
        });
    }
    m_editPreview = sanitizedHtml.isEmpty()
        ? plainSeed
        : RichComposition::plainTextOfSanitizedHtml(sanitizedHtml);
    if (m_editMediaCaption && m_editPreview.trimmed().isEmpty())
        m_editPreview = captionLabel;
    setCommandError(QString());
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    Q_EMIT editStateChanged();
}

void ThreadController::cancelEdit()
{
    if (m_editEventId.isEmpty())
        return;
    resetEditState();
    clearComposerText();
    restoreDraft();
}

void ThreadController::resetEditState()
{
    if (m_editEventId.isEmpty())
        return;
    m_editEventId.clear();
    m_editTimelineId.clear();
    m_editSeedText.clear();
    m_editEmoticons.clear();
    m_editPreview.clear();
    m_editMediaCaption = false;
    Q_EMIT editStateChanged();
}

void ThreadController::onEventRedacted(const QString &roomId,
                                       const QString &eventId)
{
    if (eventId.isEmpty() || roomId != m_roomId)
        return;
    if (m_replyToEventId == eventId)
        cancelReply();
    if (m_editEventId == eventId)
        cancelEdit();
}

QStringList ThreadController::participants() const
{
    QStringList result;
    for (int row = 0; row < m_model.rowCount(); ++row) {
        const QModelIndex idx = m_model.index(row, 0);
        if (m_model.data(idx, TimelineModel::IsVirtualRole).toBool())
            continue;
        const QString sender =
            m_model.data(idx, TimelineModel::SenderRole).toString();
        if (!sender.isEmpty() && !result.contains(sender))
            result.append(sender);
    }
    return result;
}

int ThreadController::replyCount() const
{
    const int known = exactReplyCount();
    const int rootRow = m_model.rowForStableId(m_rootEventId);
    const int loaded = qMax(0, m_model.realEventCount() - (rootRow >= 0 ? 1 : 0));
    return qMax(known, loaded);
}

int ThreadController::exactReplyCount() const
{
    const auto summaryFor = [](const QList<TimelineEvent> &events,
                               const QString &rootId) {
        for (const auto &e : events)
            if (e.eventId == rootId)
                return e.threadReplyCount;
        return -1;
    };

    const int rootRow = m_model.rowForStableId(m_rootEventId);
    int known = summaryFor(m_model.events(), m_rootEventId);
    if (rootRow < 0 && known < 0 && m_client)
        known = summaryFor(m_client->timeline(m_roomId), m_rootEventId);

    return known;
}

void ThreadController::notifyReplyCountIfChanged()
{
    const int now = replyCount();
    const int exact = exactReplyCount();
    if (now == m_lastReplyCount && exact == m_lastExactReplyCount)
        return;
    m_lastReplyCount = now;
    m_lastExactReplyCount = exact;
    Q_EMIT replyCountChanged();
}

QVariantMap ThreadController::rootInfo() const
{
    QVariantMap info;
    info.insert(QStringLiteral("loaded"), false);
    if (m_state == Closed || m_rootEventId.isEmpty())
        return info;

    auto fill = [&](auto data) {
        info.insert(QStringLiteral("loaded"), true);
        info.insert(QStringLiteral("eventId"), m_rootEventId);
        info.insert(QStringLiteral("sender"),
                    data(TimelineModel::SenderRole));
        info.insert(QStringLiteral("senderDisplayName"),
                    data(TimelineModel::SenderDisplayNameRole));
        info.insert(QStringLiteral("senderAvatarMxc"),
                    data(TimelineModel::SenderAvatarMxcRole));
        info.insert(QStringLiteral("body"), data(TimelineModel::BodyRole));
        info.insert(QStringLiteral("formattedBody"),
                    data(TimelineModel::FormattedBodyRole));
        info.insert(QStringLiteral("timestamp"),
                    data(TimelineModel::TimestampRole));
        info.insert(QStringLiteral("redacted"),
                    data(TimelineModel::RedactedRole));
        info.insert(QStringLiteral("undecryptable"),
                    data(TimelineModel::UndecryptableRole));
        info.insert(QStringLiteral("isEncrypted"),
                    data(TimelineModel::IsEncryptedRole));
        info.insert(QStringLiteral("isImage"),
                    data(TimelineModel::IsImageRole));
        info.insert(QStringLiteral("isFile"),
                    data(TimelineModel::IsFileRole));
    };

    const int threadRow = m_model.rowForStableId(m_rootEventId);
    if (threadRow >= 0) {
        const QModelIndex idx = m_model.index(threadRow, 0);
        fill([&](int role) { return m_model.data(idx, role); });
        return info;
    }
    if (m_client) {
        const auto roomEvents = m_client->timeline(m_roomId);
        for (const auto &event : roomEvents) {
            if (event.eventId != m_rootEventId)
                continue;
            info.insert(QStringLiteral("loaded"), true);
            info.insert(QStringLiteral("eventId"), event.eventId);
            info.insert(QStringLiteral("sender"), event.sender);
            info.insert(QStringLiteral("senderDisplayName"),
                        event.senderDisplayName.isEmpty()
                            ? matrix::user_lookup::localpartOrUserId(
                                  event.sender)
                            : event.senderDisplayName);
            info.insert(QStringLiteral("senderAvatarMxc"),
                        event.senderAvatarUrl);
            info.insert(QStringLiteral("body"), event.body);
            if (!event.redacted)
                info.insert(QStringLiteral("formattedBody"),
                            m_model.renderHtml(event.formattedBody));
            info.insert(QStringLiteral("timestamp"), event.timestamp);
            info.insert(QStringLiteral("redacted"), event.redacted);
            info.insert(QStringLiteral("undecryptable"), event.undecryptable);
            info.insert(QStringLiteral("isEncrypted"), event.isEncrypted);
            info.insert(QStringLiteral("isImage"),
                        event.type == TimelineEvent::Image);
            info.insert(QStringLiteral("isFile"),
                        event.type == TimelineEvent::File);
            return info;
        }
    }
    for (const QVariant &entry : m_threadList) {
        const QVariantMap thread = entry.toMap();
        if (thread.value(QStringLiteral("rootEventId")).toString()
            != m_rootEventId)
            continue;
        info.insert(QStringLiteral("loaded"), true);
        info.insert(QStringLiteral("eventId"), m_rootEventId);
        info.insert(QStringLiteral("sender"),
                    thread.value(QStringLiteral("rootSender")));
        info.insert(QStringLiteral("senderDisplayName"),
                    thread.value(QStringLiteral("rootSenderName")));
        info.insert(QStringLiteral("body"),
                    thread.value(QStringLiteral("rootPreview")));
        info.insert(QStringLiteral("timestamp"),
                    thread.value(QStringLiteral("rootTimestamp")));
        return info;
    }
    info.insert(QStringLiteral("pending"), m_state == Opening || m_fillActive);
    return info;
}

void ThreadController::refreshRoomThreadUnread()
{
    int kind = 0;
    if (m_client && !m_currentRoomId.isEmpty()) {
        const RoomInfo room = m_client->roomInfo(m_currentRoomId);
        if (room.id == m_currentRoomId && room.membership == RoomInfo::Joined
            && room.unreadThreadsOnly)
            kind = room.mentionInThreads ? 2 : 1;
    }
    if (kind == m_roomThreadUnread)
        return;
    m_roomThreadUnread = kind;
    Q_EMIT roomThreadUnreadChanged();
}

void ThreadController::handleCurrentRoomChanged(const QString &currentRoomId)
{
    m_currentRoomId = currentRoomId;
    refreshRoomThreadUnread();
    if (!m_listRoomId.isEmpty() && currentRoomId != m_listRoomId)
        closeListSubscription();
    if (m_state == Closed)
        return;
    if (currentRoomId != m_roomId)
        closeInternal(true);
}

void ThreadController::resetFollowState()
{
    if (!m_followSupported && !m_followed && !m_followAutomatic
        && !m_followBusy)
        return;
    m_followSupported = false;
    m_followed = false;
    m_followAutomatic = false;
    m_followBusy = false;
    Q_EMIT followStateChanged();
}

void ThreadController::setFollowed(bool followed)
{
    if (!m_client || m_state == Closed || !m_followSupported || m_followBusy
        || followed == m_followed)
        return;
    m_followBusy = true;
    Q_EMIT followStateChanged();
    m_client->setThreadSubscribed(m_roomId, m_rootEventId, followed);
}

void ThreadController::setViewerAtLatest(bool atLatest)
{
    if (m_viewerAtLatest == atLatest)
        return;
    m_viewerAtLatest = atLatest;
    syncViewerAtLatest();
}

void ThreadController::syncViewerAtLatest()
{
    const bool now = viewerAtLatest();
    if (now == m_viewerAtLatestAnnounced)
        return;
    m_viewerAtLatestAnnounced = now;
    Q_EMIT viewerAtLatestChanged();
    if (now)
        markRead();
}

void ThreadController::markRead()
{
    if (!m_client || m_state != Ready) {
        traceState("receipt_not_ready");
        return;
    }
    if (!viewerAtLatest()) {
        traceState("receipt_view_hidden_or_old");
        return;
    }
    if (!m_pendingNavigationEventId.isEmpty() || !m_navigationEventId.isEmpty()) {
        traceState("receipt_navigation_pending");
        return;
    }
    qint64 latestMs = 0;
    const QString latest = m_model.latestReadableEventId(&latestMs);
    if (latest.isEmpty() || latest == m_lastMarkedReadEventId)
        return;
    m_lastMarkedReadEventId = latest;
    const quint64 opId = m_nextThreadReadId++;
    m_pendingThreadReads.insert(
        opId, {m_roomId, m_rootEventId, latest, latestMs});
    traceState("receipt_pending_ack");
    m_client->markThreadRead(m_roomId, m_rootEventId, opId);
}

void ThreadController::markReadNow()
{
    if (!m_client || m_state != Ready)
        return;
    qint64 latestMs = 0;
    const QString latest = m_model.latestReadableEventId(&latestMs);
    if (latest.isEmpty() || latest == m_lastMarkedReadEventId)
        return;
    m_lastMarkedReadEventId = latest;
    const quint64 opId = m_nextThreadReadId++;
    m_pendingThreadReads.insert(
        opId, {m_roomId, m_rootEventId, latest, latestMs});
    m_client->markThreadRead(m_roomId, m_rootEventId, opId);
}

bool ThreadController::unreadForEvent(const QString &roomId,
                                      const TimelineEvent &event) const
{
    if (!event.threadUnread)
        return false;
    // The root's summary is not re-emitted when only a thread receipt moves, so
    // a receipt we sent for the latest reply outranks a stale unread flag.
    const auto read = m_threadReadThroughMs.constFind(
        threadReadKey(roomId, event.eventId));
    return !(read != m_threadReadThroughMs.constEnd()
             && event.threadLatestTimestamp.isValid()
             && event.threadLatestTimestamp.toMSecsSinceEpoch() <= read.value());
}

QString ThreadController::threadReadKey(const QString &roomId, const QString &rootEventId)
{
    return roomId + QLatin1Char('\x1f') + rootEventId;
}

void ThreadController::noteThreadReadThrough(const QString &roomId,
                                             const QString &rootEventId,
                                             qint64 timestampMs)
{
    qint64 &through = m_threadReadThroughMs[threadReadKey(roomId, rootEventId)];
    through = std::max(through, timestampMs);
    if (roomId != m_listRoomId || !m_client)
        return;
    const auto events = m_client->timeline(roomId);
    for (const auto &event : events) {
        if (event.eventId == rootEventId) {
            refreshListUnread(event);
            return;
        }
    }
}

// In place, not re-sorted: a row the reader is looking at must not move.
void ThreadController::refreshListUnread(const TimelineEvent &root)
{
    for (auto &entry : m_threadList) {
        QVariantMap map = entry.toMap();
        if (map.value(QStringLiteral("rootEventId")).toString() != root.eventId)
            continue;
        const bool unread = unreadForEvent(m_listRoomId, root);
        if (map.value(QStringLiteral("unread")).toBool() == unread)
            return;
        map.insert(QStringLiteral("unread"), unread);
        entry = map;
        Q_EMIT listStateChanged();
        return;
    }
}

void ThreadController::openList(const QString &roomId)
{
    if (!m_client || !m_client->supportsThreadList() || roomId.isEmpty())
        return;
    if (!m_listRoomId.isEmpty() && m_listRoomId != roomId)
        closeListSubscription();
    m_listOpen = true;
    startList(roomId);
}

void ThreadController::requestComposerList(const QString &roomId)
{
    if (!m_client || !m_client->supportsThreadList() || roomId.isEmpty()
        || roomId != m_currentRoomId)
        return;
    if (!m_listRoomId.isEmpty() && m_listRoomId != roomId)
        closeListSubscription();
    m_composerListRequested = true;
    startList(roomId);
}

void ThreadController::startList(const QString &roomId)
{
    if (m_listRoomId == roomId && !m_listFailed && m_client
        && m_client->threadListRoom() == roomId) {
        Q_EMIT listStateChanged();
        return;
    }
    m_listRoomId = roomId;
    m_listLoading = true;
    m_listFailed = false;
    m_listEndReached = false;
    m_threadList.clear();
    Q_EMIT listStateChanged();
    m_client->openThreadList(roomId);
}

void ThreadController::closeList()
{
    if (!m_listOpen)
        return;
    m_listOpen = false;
    if (!m_composerListRequested)
        closeListSubscription();
    else
        Q_EMIT listStateChanged();
}

void ThreadController::closeComposerList()
{
    if (!m_composerListRequested)
        return;
    m_composerListRequested = false;
    if (!m_listOpen)
        closeListSubscription();
}

void ThreadController::closeListSubscription()
{
    if (m_listRoomId.isEmpty())
        return;
    // Another pane may have moved the client's single list to its room.
    if (m_client && m_client->threadListRoom() == m_listRoomId)
        m_client->closeThreadList();
    m_listOpen = false;
    m_composerListRequested = false;
    m_listLoading = false;
    m_listFailed = false;
    m_listEndReached = false;
    m_listRoomId.clear();
    m_threadList.clear();
    Q_EMIT listStateChanged();
}

QVariantList ThreadController::forumList(const QVariantList &threads, const QString &sort,
                                         const QString &filter, const QString &tag) const
{
    return forum::arrange(threads, sort, filter, tag);
}

QStringList ThreadController::forumTags(const QVariantList &threads) const
{
    return forum::allTags(threads);
}

QVariantList ThreadController::searchList(const QVariantList &threads,
                                          const QString &text) const
{
    forum::ThreadPeople people;
    if (m_threadPeople) {
        people = [this](const QString &rootEventId) {
            return m_threadPeople(m_listRoomId, rootEventId);
        };
    }
    return forum::search(threads, text, m_personalNames, people);
}

void ThreadController::paginateList()
{
    if (!m_client || (!m_listOpen && !m_composerListRequested) || m_listLoading
        || m_listEndReached)
        return;
    m_listLoading = true;
    Q_EMIT listStateChanged();
    m_client->paginateThreadList(m_listRoomId);
}

void ThreadController::navigateToEvent(const QString &eventId)
{
    if (eventId.isEmpty() || m_state == Closed)
        return;
    if (eventId == m_rootEventId) {
        clearNavigation(true);
        setNavigationHighlight(eventId);
        return;
    }
    const int loadedRow = m_model.rowForStableId(eventId);
    if (loadedRow >= 0) {
        clearNavigation(true);
        setNavigationHighlight(eventId);
        Q_EMIT navigationTargetLocated(loadedRow);
        return;
    }
    if (m_navigationEventId == eventId)
        return;
    clearNavigation(true);
    m_navigationEventId = eventId;
    m_navigationRoomId = m_roomId;
    m_navigationRootEventId = m_rootEventId;
    m_navigationBatches = 0;
    Q_EMIT navigationChanged();
    beginNavigationBatch();
}

void ThreadController::startHistoryFill()
{
    m_fillActive = true;
    m_fillBatches = 0;
    m_fillFailures = 0;
    m_fillRetryTimer.stop();
    Q_EMIT rootInfoChanged();
    continueHistoryFill();
}

void ThreadController::stopHistoryFill()
{
    const bool wasActive = m_fillActive;
    m_fillActive = false;
    m_fillBatches = 0;
    m_fillFailures = 0;
    m_fillRetryTimer.stop();
    if (wasActive)
        Q_EMIT rootInfoChanged();
}

void ThreadController::continueHistoryFill()
{
    if (!m_fillActive)
        return;
    if (!m_client || m_state != Ready || !m_navigationEventId.isEmpty()
        || m_model.rowForStableId(m_rootEventId) >= 0) {
        traceState(m_model.rowForStableId(m_rootEventId) >= 0
                       ? "root_loaded" : "fill_paused");
        stopHistoryFill();
        return;
    }
    const QString id = timelineId();
    if (m_client->paginating(id))
        return;
    // A page out of the event cache can hold a single reply or none, so a short
    // thread goes on past the usual limit until it can fill the panel.
    const bool limitReached = m_fillFailures >= m_maxFillBatches
        || m_fillBatches >= m_maxShortFillBatches
        || (m_fillBatches >= m_maxFillBatches
            && m_model.rowCount() >= m_enoughFillRows);
    if (limitReached || !m_client->canPaginate(id)) {
        traceState(limitReached ? "fill_limit" : "history_exhausted");
        stopHistoryFill();
        return;
    }
    ++m_fillBatches;
    traceState("page_requested");
    m_model.requestOlder();
    m_modelPaginating = m_client->paginating(id);
    if (!m_modelPaginating && m_model.paginationFailed())
        retryHistoryFillLater();
}

// Offline a page fails within milliseconds, so asking again at once would spend
// every page of the fill before the connection can come back.
void ThreadController::retryHistoryFillLater()
{
    m_fillRetryTimer.start(1000 << qMin(m_fillFailures, 5));
    ++m_fillFailures;
}

void ThreadController::beginNavigationBatch()
{
    if (m_navigationEventId.isEmpty())
        return;
    if (!m_client || navigationStale()) {
        clearNavigation(true);
        return;
    }
    const QString id = timelineId();
    const bool busy = m_client->paginating(id);
    if (m_navigationBatches >= m_maxNavigationBatches
        || (!busy && !m_client->canPaginate(id))) {
        failNavigation();
        return;
    }
    ++m_navigationBatches;
    m_navigationBatchTimer.start(m_navigationBatchTimeoutMs);
    if (!busy)
        m_model.requestOlder();
    m_modelPaginating = m_client->paginating(id);
}

void ThreadController::continueNavigation()
{
    if (m_navigationEventId.isEmpty())
        return;
    if (navigationStale()) {
        clearNavigation(true);
        return;
    }
    const int row = m_model.rowForStableId(m_navigationEventId);
    if (row >= 0) {
        locateNavigationTarget(row);
        return;
    }
    if (m_model.paginationFailed()) {
        failNavigation();
        return;
    }
    beginNavigationBatch();
}

void ThreadController::locateNavigationTarget(int row)
{
    const QString eventId = m_navigationEventId;
    clearNavigation(true);
    setNavigationHighlight(eventId);
    Q_EMIT navigationTargetLocated(row);
}

void ThreadController::failNavigation()
{
    clearNavigation(false);
    m_navigationMessage = PaginationController::unavailableTargetMessage();
    m_navigationMessageTimer.start(
        PaginationController::kNavigationMessageDurationMs);
    Q_EMIT navigationChanged();
}

void ThreadController::clearNavigation(bool clearMessage)
{
    bool changed = !m_navigationEventId.isEmpty();
    m_navigationEventId.clear();
    m_navigationRoomId.clear();
    m_navigationRootEventId.clear();
    m_navigationBatches = 0;
    m_navigationBatchTimer.stop();
    if (!m_navigationHighlightEventId.isEmpty()) {
        m_navigationHighlightTimer.stop();
        m_navigationHighlightEventId.clear();
        changed = true;
    }
    if (clearMessage && !m_navigationMessage.isEmpty()) {
        m_navigationMessageTimer.stop();
        m_navigationMessage.clear();
        changed = true;
    }
    if (changed)
        Q_EMIT navigationChanged();
}

void ThreadController::setNavigationHighlight(const QString &eventId)
{
    m_navigationHighlightEventId = eventId;
    m_navigationHighlightTimer.start(m_navigationHighlightMs);
    Q_EMIT navigationChanged();
}

bool ThreadController::navigationStale() const
{
    return m_state == Closed || m_roomId != m_navigationRoomId
           || m_rootEventId != m_navigationRootEventId;
}

void ThreadController::setNavigationPolicyForTest(int maxBatches,
                                                  int highlightDurationMs,
                                                  int batchTimeoutMs)
{
    if (maxBatches > 0)
        m_maxNavigationBatches = maxBatches;
    if (highlightDurationMs > 0)
        m_navigationHighlightMs = highlightDurationMs;
    if (batchTimeoutMs > 0)
        m_navigationBatchTimeoutMs = batchTimeoutMs;
}

void ThreadController::setState(State state, const QString &failureCategory)
{
    if (m_state == state && m_failureCategory == failureCategory)
        return;
    m_state = state;
    m_failureCategory = failureCategory;
    traceState(state == Failed ? "session_failed" : "state_changed");
    Q_EMIT stateChanged();
    bool landed = false;
    if (!m_pendingNavigationEventId.isEmpty()) {
        const bool sameThread = m_roomId == m_pendingNavigationRoomId
            && m_rootEventId == m_pendingNavigationRootEventId;
        if (!sameThread || m_state == Closed || m_state == Failed) {
            m_pendingNavigationEventId.clear();
        } else if (m_state == Ready) {
            const QString eventId = m_pendingNavigationEventId;
            m_pendingNavigationEventId.clear();
            navigateToEvent(eventId);
            landed = true;
        }
    }
    syncViewerAtLatest();
    if (landed && viewerAtLatest())
        markRead();
}

void ThreadController::openThreadAt(const QString &roomId,
                                    const QString &rootEventId,
                                    const QString &eventId)
{
    if (!supported() || roomId.isEmpty() || rootEventId.isEmpty())
        return;
    m_pendingNavigationEventId.clear();
    const bool alreadyOpen = m_state != Closed && m_state != Failed
        && m_roomId == roomId && m_rootEventId == rootEventId;
    if (!alreadyOpen)
        openThread(roomId, rootEventId);
    if (eventId.isEmpty() || eventId == rootEventId)
        return;
    if (m_roomId != roomId || m_rootEventId != rootEventId)
        return;
    if (m_state == Ready) {
        navigateToEvent(eventId);
        return;
    }
    m_pendingNavigationEventId = eventId;
    m_pendingNavigationRoomId = roomId;
    m_pendingNavigationRootEventId = rootEventId;
}

void ThreadController::traceState(const char *reason) const
{
    if (!m_traceEnabled)
        return;
    qCInfo(lcThread).nospace()
        << "thread_diag reason=" << reason
        << " generation=" << m_traceGeneration
        << " room=" << matrix::e2ee::redactId(m_roomId)
        << " root=" << matrix::e2ee::redactId(m_rootEventId)
        << " state=" << static_cast<int>(m_state)
        << " loaded_rows=" << m_model.rowCount()
        << " root_loaded=" << (m_model.rowForStableId(m_rootEventId) >= 0)
        << " paginating=" << m_model.paginating()
        << " pagination_failed=" << m_model.paginationFailed()
        << " fill_pages=" << m_fillBatches
        << " visible_read_owner=" << viewerAtLatest()
        << " receipt_scope=thread pending_acks=" << m_pendingThreadReads.size();
}

void ThreadController::tracePresentation(int preset, bool mainView, bool visible,
                                         int viewportWidth, int viewportHeight,
                                         int contentY)
{
    if (!m_traceEnabled)
        return;
    traceState("presentation");
    qCInfo(lcThread).nospace()
        << "thread_layout generation=" << m_traceGeneration
        << " preset=" << (preset == 1 ? 1 : 0)
        << " placement=" << (mainView ? "main" : "side")
        << " visible=" << visible
        << " viewport=" << qMax(0, viewportWidth) << 'x' << qMax(0, viewportHeight)
        << " content_y=" << contentY;
}
