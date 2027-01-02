#include "summaries/SummaryController.h"

#include "ai/AiLog.h"
#include "matrix/MatrixClient.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "summaries/SummaryParser.h"
#include "summaries/SummaryPrompt.h"
#include "threads/ThreadController.h"

#include <QCryptographicHash>

#include <algorithm>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QVariantList>

namespace summaries {

namespace {

QByteArray joinContentHash(const SourceSet &set)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const SourceItem &item : set.items)
        hash.addData(item.contentHash);
    return hash.result();
}

} // namespace

SummaryController::SummaryController(QObject *parent)
    : QObject(parent)
{
}

void SummaryController::setEngine(SummaryEngine engine)
{
    m_engine = std::move(engine);
    ++m_revision;
    Q_EMIT stateChanged();
}

void SummaryController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    resetForAccountChange();
    for (const QMetaObject::Connection &connection : m_clientConnections)
        disconnect(connection);
    m_clientConnections.clear();
    m_client = client;
    if (!m_client)
        return;
    m_clientConnections.append(connect(
        m_client, &MatrixClient::eventRedacted, this,
        [this](const QString &roomId, const QString &eventId) {
            const QString realRoom = MatrixClient::isThreadTimelineId(roomId)
                ? MatrixClient::threadTimelineRoomId(roomId) : roomId;
            if (realRoom == m_resultRoomId)
                applyInvalidation(true, eventId);
        }));
    m_clientConnections.append(connect(
        m_client, &MatrixClient::eventEdited, this,
        [this](const QString &roomId, const QString &eventId) {
            const QString realRoom = MatrixClient::isThreadTimelineId(roomId)
                ? MatrixClient::threadTimelineRoomId(roomId) : roomId;
            if (realRoom == m_resultRoomId)
                applyInvalidation(false, eventId);
        }));
    m_clientConnections.append(connect(
        m_client, &MatrixClient::eventReplaced, this,
        [this](const QString &roomId, const QString &oldEventId,
               const TimelineEvent &) {
            const QString realRoom = MatrixClient::isThreadTimelineId(roomId)
                ? MatrixClient::threadTimelineRoomId(roomId) : roomId;
            if (realRoom == m_resultRoomId)
                applyInvalidation(false, oldEventId);
        }));
    m_clientConnections.append(connect(
        m_client, &MatrixClient::loggedOut, this,
        &SummaryController::resetForAccountChange));
}

void SummaryController::setTimelineModel(TimelineModel *model)
{
    m_timeline = model;
    watchSources();
}

void SummaryController::setThreadController(ThreadController *thread)
{
    m_thread = thread;
    watchSources();
}

void SummaryController::watchSources()
{
    for (const auto &connection : m_sourceConnections)
        disconnect(connection);
    m_sourceConnections.clear();
    const auto watch = [this](TimelineModel *model) {
        if (!model)
            return;
        m_sourceConnections.append(connect(model, &QAbstractItemModel::dataChanged,
                                           this, &SummaryController::checkSource));
        m_sourceConnections.append(connect(model, &QAbstractItemModel::modelReset,
                                           this, &SummaryController::checkSource));
    };
    watch(m_timeline);
    if (m_thread) {
        watch(m_thread->model());
        m_sourceConnections.append(connect(m_thread, &ThreadController::stateChanged,
                                           this, &SummaryController::checkSource));
    }
    checkSource();
}

void SummaryController::checkSource()
{
    if (m_state != QLatin1String("running") && m_state != QLatin1String("done"))
        return;
    TimelineModel *model = nullptr;
    if (!resolveModel(m_request, &model)) {
        setIdle();
        return;
    }
    Request selected = m_request;
    selected.kind = ScopeKind::Selection;
    selected.eventIds.clear();
    QHash<QString, QByteArray> hashes;
    for (const SourceItem &item : m_source.items) {
        if (model->isEventRedacted(m_resultRoomId, item.eventId)) {
            applyInvalidation(true, item.eventId);
            return;
        }
        selected.eventIds.append(item.eventId);
        hashes.insert(item.eventId, item.contentHash);
    }
    const SourceSet current = extract(selected, model);
    QSet<QString> missing = m_sourceEventIds;
    for (const SourceItem &item : current.items) {
        missing.remove(item.eventId);
        if (hashes.value(item.eventId) != item.contentHash) {
            applyInvalidation(false, item.eventId);
            return;
        }
    }
    if (!missing.isEmpty())
        applyInvalidation(false, *missing.cbegin());
}

void SummaryController::setPaginationController(PaginationController *pagination)
{
    m_pagination = pagination;
}

void SummaryController::setRoomListModel(RoomListModel *rooms)
{
    m_rooms = rooms;
}

void SummaryController::setCurrentUserId(std::function<QString()> currentUserId)
{
    m_currentUserId = std::move(currentUserId);
}

bool SummaryController::available() const
{
    if (!m_engine.availability)
        return false;
    return m_engine.availability() == QLatin1String("ready");
}

QString SummaryController::modelLabel() const
{
    if (!m_modelLabel.isEmpty())
        return m_modelLabel;
    return m_engine.modelLabel ? m_engine.modelLabel() : QString();
}

QString SummaryController::state() const
{
    return m_state;
}

QVariantMap SummaryController::result() const
{
    return m_result;
}

int SummaryController::revision() const
{
    return m_revision;
}

void SummaryController::summarizeSelection(const QString &roomId,
                                           const QStringList &eventIds,
                                           const QString &threadRootId)
{
    Request request;
    request.kind = ScopeKind::Selection;
    request.roomId = roomId;
    request.threadRootId = threadRootId;
    request.eventIds = eventIds;
    begin(request);
}

void SummaryController::summarizeFrom(const QString &roomId,
                                      const QString &eventId,
                                      const QString &threadRootId)
{
    Request request;
    request.kind = ScopeKind::FromHere;
    request.roomId = roomId;
    request.threadRootId = threadRootId;
    request.eventId = eventId;
    begin(request);
}

void SummaryController::summarizeUnread(const QString &roomId)
{
    Request request;
    request.kind = ScopeKind::Unread;
    request.roomId = roomId;
    begin(request);
}

void SummaryController::summarizeThread(const QString &roomId,
                                        const QString &rootEventId)
{
    Request request;
    request.kind = ScopeKind::Thread;
    request.roomId = roomId;
    request.threadRootId = rootEventId;
    request.rootEventId = rootEventId;
    begin(request);
}

void SummaryController::begin(const Request &request)
{
    const bool enabled = m_engine.enabled ? m_engine.enabled() : available();
    if (!enabled)
        return;

    TimelineModel *model = nullptr;
    if (!resolveModel(request, &model)) {
        fail(tr("This conversation is not open."));
        return;
    }
    SourceSet set = extract(request, model);
    if (set.items.isEmpty()) {
        fail(tr("Nothing to summarize here."));
        return;
    }

    const QString accountId = m_currentUserId ? m_currentUserId() : QString();
    const QString modelLabel = m_engine.modelLabel ? m_engine.modelLabel()
                                                   : QString();

    cancelJob();
    m_request = request;
    m_source = set;
    m_refToEventId.clear();
    m_permalinks.clear();
    m_sourceEventIds.clear();
    for (const SourceItem &item : set.items) {
        m_refToEventId.insert(item.ref, item.eventId);
        m_sourceEventIds.insert(item.eventId);
        const QString permalink = model->messagePermalink(item.eventId);
        if (!permalink.isEmpty())
            m_permalinks.insert(item.eventId, permalink);
    }
    m_resultSourceEventIds = m_sourceEventIds;
    m_redactedEventIds.clear();
    m_claims.clear();
    m_earlyResults.clear();
    m_resultRoomId = set.roomId;
    m_resultThreadRootId = set.threadRootId;
    m_resultScopeKind = set.kind;
    m_modelLabel = modelLabel;
    m_coverageText = coverageText(set.coverage);
    m_hiddenUncited = 0;
    m_stale = false;
    m_notice.clear();
    m_error.clear();
    m_submitAccountId = accountId;
    m_submitGeneration = m_generation;
    m_state = QStringLiteral("running");
    const quint64 generation = m_generation;
    publish();
    if (generation != m_generation || m_state != QLatin1String("running"))
        return;

    if (!m_engine.submit) {
        fail(tr("This conversation is not open."));
        return;
    }

    lightning::ai::JobRequest job;
    job.capability = lightning::ai::Capability::Summarization;
    job.source.accountId = accountId;
    job.source.roomId = set.roomId;
    job.source.threadRootId = set.threadRootId;
    for (const SourceItem &item : set.items)
        job.source.eventIds.append(item.eventId);
    job.source.contentHash = joinContentHash(set);
    job.params.insert(QStringLiteral("maxTokens"), 512);
    job.params.insert(QStringLiteral("temperature"), 0.2);
    job.payload = buildPrompt(set, 8, m_engine.language ? m_engine.language()
                                                       : QString()).toUtf8();
    job.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

    const int items = set.items.size();
    int chars = 0;
    for (const SourceItem &item : set.items)
        chars += item.text.size();
    qCInfo(lightningAi) << "summaries submit kind="
                        << int(set.kind) << "items=" << items
                        << "chars=" << chars;

    m_submitting = true;
    const quint64 jobId = m_engine.submit(job);
    m_submitting = false;
    if (generation != m_generation) {
        if (jobId != 0 && m_engine.cancel)
            m_engine.cancel(jobId);
        return;
    }
    if (jobId == 0) {
        m_earlyResults.clear();
        fail(lightning::ai::errorText(
            lightning::ai::ErrorCode::EngineFailed,
            lightning::ai::Capability::Summarization));
        return;
    }
    m_jobId = jobId;
    drainEarlyResults();
}

bool SummaryController::resolveModel(const Request &request,
                                     TimelineModel **model) const
{
    *model = nullptr;
    if (!request.threadRootId.isEmpty()) {
        if (!m_thread || !m_thread->active()
            || m_thread->roomId() != request.roomId
            || m_thread->rootEventId() != request.threadRootId
            || !m_thread->model())
            return false;
        *model = m_thread->model();
        return true;
    }
    if (!m_timeline || m_timeline->roomId() != request.roomId)
        return false;
    *model = m_timeline;
    return true;
}

SourceSet SummaryController::extract(const Request &request,
                                     TimelineModel *model) const
{
    ExtractOptions options;
    const QList<TimelineEvent> &events = model->events();
    const bool rootLoaded =
        std::any_of(events.cbegin(), events.cend(),
                    [&request](const TimelineEvent &event) {
                        return event.eventId == request.rootEventId;
                    });
    options.atTimelineStart =
        request.threadRootId.isEmpty()
            ? (m_pagination && m_pagination->reachedStart())
            : rootLoaded;
    const TextFor textFor = [model](const TimelineEvent &event) {
        return model->copyTextForEvent(event.eventId);
    };

    switch (request.kind) {
    case ScopeKind::Selection:
        return selectionSource(model->events(), request.eventIds,
                               request.roomId, request.threadRootId, options,
                               textFor);
    case ScopeKind::FromHere:
        return fromHereSource(model->events(), request.eventId, request.roomId,
                              request.threadRootId, options, textFor);
    case ScopeKind::Unread: {
        const int readMarker = model->readMarkerRow();
        const QVariantMap room = m_rooms ? m_rooms->findRoom(request.roomId)
                                         : QVariantMap{};
        const bool hasUnread = room.value(QStringLiteral("unreadCount")).toInt()
            > 0;
        return unreadSource(model->events(), readMarker, hasUnread,
                            request.roomId, options, textFor);
    }
    case ScopeKind::Thread:
        return threadSource(model->events(), request.roomId,
                            request.rootEventId, options, textFor);
    }
    return {};
}

void SummaryController::cancelJob()
{
    ++m_generation;
    const quint64 jobId = m_jobId;
    m_jobId = 0;
    if (jobId != 0 && m_engine.cancel)
        m_engine.cancel(jobId);
}

void SummaryController::onJobResult(const lightning::ai::JobResult &result)
{
    if (m_submitting) {
        m_earlyResults.append(result);
        return;
    }
    checkSource();
    if (m_state != QLatin1String("running"))
        return;
    if (m_jobId == 0 || result.jobId != m_jobId)
        return;
    if (m_submitGeneration != m_generation)
        return;
    if (m_currentUserId && m_currentUserId() != m_submitAccountId) {
        setIdle();
        return;
    }
    if (result.capability != lightning::ai::Capability::Summarization)
        return;
    if (!m_submitAccountId.isEmpty()
        && result.source.accountId != m_submitAccountId)
        return;
    if (!result.source.roomId.isEmpty()
        && result.source.roomId != m_resultRoomId)
        return;
    QStringList sourceIds;
    for (const SourceItem &item : m_source.items)
        sourceIds.append(item.eventId);
    if (!result.source.eventIds.isEmpty()
        && result.source.eventIds != sourceIds)
        return;

    m_jobId = 0;
    const QString accountId = m_submitAccountId;
    m_submitAccountId.clear();

    if (result.error != lightning::ai::ErrorCode::None) {
        if (result.error == lightning::ai::ErrorCode::Cancelled) {
            setIdle();
            return;
        }
        if (result.error == lightning::ai::ErrorCode::InputTooLarge) {
            fail(tr("Too much text for this model. Select fewer messages."));
            return;
        }
        fail(lightning::ai::errorText(result.error,
                                      lightning::ai::Capability::Summarization));
        return;
    }

    const ParsedSummary parsed = parse(result.text, m_refToEventId);
    if (parsed.claims.isEmpty()) {
        fail(tr("This model did not manage a summary that points to the messages. Try another model."));
        return;
    }

    QHash<QString, int> numbers;
    int nextNumber = 0;
    m_claims.clear();
    for (const Claim &claim : parsed.claims) {
        StoredClaim stored;
        stored.text = claim.text;
        for (const QString &eventId : claim.eventIds) {
            if (!m_sourceEventIds.contains(eventId))
                continue;
            int number = numbers.value(eventId);
            if (number == 0) {
                number = ++nextNumber;
                numbers.insert(eventId, number);
            }
            bool duplicate = false;
            for (const StoredCitation &citation : stored.citations) {
                if (citation.eventId == eventId) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                stored.citations.append(StoredCitation{number, eventId});
        }
        if (!stored.citations.isEmpty())
            m_claims.append(stored);
    }
    if (m_claims.isEmpty()) {
        fail(tr("This model did not manage a summary that points to the messages. Try another model."));
        return;
    }

    m_hiddenUncited = parsed.droppedUncited;
    m_coverageText = coverageText(m_source.coverage, m_hiddenUncited);
    m_state = QStringLiteral("done");
    m_stale = false;
    m_notice.clear();
    m_error.clear();
    qCInfo(lightningAi) << "summaries result kind=" << int(m_resultScopeKind)
                        << "items=" << m_source.items.size()
                        << "claims=" << m_claims.size()
                        << "account=" << (accountId.isEmpty() ? 0 : 1);
    publish();
}

void SummaryController::drainEarlyResults()
{
    const QList<lightning::ai::JobResult> results = m_earlyResults;
    m_earlyResults.clear();
    for (const lightning::ai::JobResult &result : results)
        onJobResult(result);
}

void SummaryController::cancel()
{
    if (m_state != QLatin1String("running"))
        return;
    cancelJob();
    setIdle();
}

void SummaryController::regenerate()
{
    if (m_request.roomId.isEmpty())
        return;
    if (m_state == QLatin1String("running"))
        cancelJob();
    const Request request = m_request;
    begin(request);
}

void SummaryController::dismiss()
{
    setIdle();
}

QVariantMap SummaryController::citationTarget(int claimIndex,
                                              int citationIndex) const
{
    QVariantMap target;
    target.insert(QStringLiteral("valid"), false);
    if (claimIndex < 0 || claimIndex >= m_claims.size())
        return target;
    const StoredClaim &claim = m_claims.at(claimIndex);
    if (citationIndex < 0 || citationIndex >= claim.citations.size())
        return target;
    const StoredCitation &citation = claim.citations.at(citationIndex);
    if (!m_resultSourceEventIds.contains(citation.eventId))
        return target;
    if (m_redactedEventIds.contains(citation.eventId))
        return target;
    target.insert(QStringLiteral("valid"), true);
    target.insert(QStringLiteral("roomId"), m_resultRoomId);
    target.insert(QStringLiteral("eventId"), citation.eventId);
    target.insert(QStringLiteral("threadRootId"), m_resultThreadRootId);
    return target;
}

QString SummaryController::copyText() const
{
    if (m_claims.isEmpty())
        return {};

    QStringList lines;
    lines << tr("Experimental summary (generated on this device, may be wrong)");
    if (m_stale && !m_notice.isEmpty())
        lines << m_notice;
    for (int i = 0; i < m_claims.size(); ++i) {
        const StoredClaim &claim = m_claims.at(i);
        QString line = QStringLiteral("%1. %2").arg(i + 1).arg(claim.text);
        QStringList markers;
        for (const StoredCitation &citation : claim.citations)
            markers << QStringLiteral("[%1]").arg(citation.number);
        if (!markers.isEmpty()) {
            line += QLatin1Char(' ');
            line += markers.join(QLatin1Char(' '));
        }
        lines << line;
    }

    QStringList sources;
    QSet<int> seen;
    for (const StoredClaim &claim : m_claims) {
        for (const StoredCitation &citation : claim.citations) {
            if (seen.contains(citation.number))
                continue;
            seen.insert(citation.number);
            const QString permalink = m_permalinks.value(citation.eventId);
            if (!permalink.isEmpty()) {
                sources << QStringLiteral("[%1] %2")
                               .arg(citation.number)
                               .arg(permalink);
            }
        }
    }
    if (!sources.isEmpty()) {
        lines << QString();
        lines << tr("Sources:");
        lines.append(sources);
    }
    return lines.join(QLatin1Char('\n'));
}

void SummaryController::openModelSettings()
{
    if (m_engine.openModelSettings)
        m_engine.openModelSettings();
}

void SummaryController::fail(const QString &text)
{
    cancelJob();
    m_claims.clear();
    m_state = QStringLiteral("failed");
    m_error = text;
    m_notice.clear();
    m_stale = false;
    publish();
}

void SummaryController::invalidate(const QString &notice)
{
    cancelJob();
    m_claims.clear();
    m_state = QStringLiteral("invalidated");
    m_notice = notice;
    m_error.clear();
    m_stale = false;
    publish();
}

void SummaryController::setIdle()
{
    cancelJob();
    m_request = Request{};
    m_source = SourceSet{};
    m_refToEventId.clear();
    m_permalinks.clear();
    m_sourceEventIds.clear();
    m_resultSourceEventIds.clear();
    m_redactedEventIds.clear();
    m_claims.clear();
    m_earlyResults.clear();
    m_resultRoomId.clear();
    m_resultThreadRootId.clear();
    m_resultScopeKind = ScopeKind::Selection;
    m_modelLabel.clear();
    m_coverageText.clear();
    m_hiddenUncited = 0;
    m_stale = false;
    m_notice.clear();
    m_error.clear();
    m_submitAccountId.clear();
    m_submitGeneration = 0;
    m_state = QStringLiteral("idle");
    m_result = QVariantMap();
    ++m_revision;
    Q_EMIT stateChanged();
}

void SummaryController::publish()
{
    QVariantMap map;
    map.insert(QStringLiteral("roomId"), m_resultRoomId);
    map.insert(QStringLiteral("threadRootId"), m_resultThreadRootId);
    map.insert(QStringLiteral("scopeKind"), int(m_resultScopeKind));
    map.insert(QStringLiteral("modelLabel"), m_modelLabel);
    map.insert(QStringLiteral("coverageText"), m_coverageText);
    map.insert(QStringLiteral("hiddenUncited"), m_hiddenUncited);
    map.insert(QStringLiteral("stale"), m_stale);
    map.insert(QStringLiteral("notice"), m_notice);
    map.insert(QStringLiteral("error"), m_error);

    QVariantList claims;
    for (const StoredClaim &claim : m_claims) {
        QVariantMap claimMap;
        claimMap.insert(QStringLiteral("text"), claim.text);
        QVariantList citations;
        for (const StoredCitation &citation : claim.citations) {
            QVariantMap citationMap;
            citationMap.insert(QStringLiteral("n"), citation.number);
            citationMap.insert(QStringLiteral("eventId"), citation.eventId);
            citations.append(citationMap);
        }
        claimMap.insert(QStringLiteral("citations"), citations);
        claims.append(claimMap);
    }
    map.insert(QStringLiteral("claims"), claims);
    m_result = map;
    ++m_revision;
    Q_EMIT stateChanged();
}

bool SummaryController::inSource(const QString &eventId) const
{
    return m_sourceEventIds.contains(eventId);
}

void SummaryController::applyInvalidation(bool redacted, const QString &eventId)
{
    if (!inSource(eventId))
        return;
    if (m_state == QLatin1String("running")) {
        if (redacted)
            m_redactedEventIds.insert(eventId);
        invalidate(redacted
                       ? tr("A source message was removed, so this summary was "
                            "discarded.")
                       : tr("A source message changed after this summary was "
                            "made."));
        return;
    }
    if (m_state == QLatin1String("invalidated"))
        return;
    if (m_state != QLatin1String("done"))
        return;
    if (redacted) {
        m_redactedEventIds.insert(eventId);
        m_claims.clear();
        m_state = QStringLiteral("invalidated");
        m_notice = tr("A source message was removed, so this summary was "
                      "discarded.");
        publish();
        return;
    }
    m_stale = true;
    m_notice = tr("A source message changed after this summary was made.");
    publish();
}

void SummaryController::resetForAccountChange()
{
    ++m_generation;
    m_submitGeneration = 0;
    m_submitAccountId.clear();
    m_redactedEventIds.clear();
    setIdle();
}

void SummaryController::onLocked()
{
    resetForAccountChange();
}

void SummaryController::onRoomLeft(const QString &roomId)
{
    if (m_resultRoomId == roomId)
        setIdle();
}

} // namespace summaries
