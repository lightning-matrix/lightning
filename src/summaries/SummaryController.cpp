#include "summaries/SummaryController.h"

#include "ai/AiLog.h"
#include "summaries/SummaryParser.h"
#include "summaries/SummaryPrompt.h"

#include <QCryptographicHash>
#include <QLoggingCategory>

#include <algorithm>
#include <iterator>

namespace summaries {
namespace {

QString scopeKey(ScopeKind kind)
{
    switch (kind) {
    case ScopeKind::Selection:
        return QStringLiteral("selection");
    case ScopeKind::FromHere:
        return QStringLiteral("from");
    case ScopeKind::Unread:
        return QStringLiteral("unread");
    case ScopeKind::Thread:
        return QStringLiteral("thread");
    }
    return QStringLiteral("selection");
}


} // namespace

SummaryController::SummaryController(QObject *parent)
    : QObject(parent)
{
}

void SummaryController::setEngine(SummaryEngine engine)
{
    m_engine = std::move(engine);
}

void SummaryController::setSourceProvider(
    std::function<std::optional<SummarySource>(const SummaryQuery &)> provider)
{
    m_provider = std::move(provider);
}

bool SummaryController::available() const
{
    return m_engine.availability && m_engine.availability() == QLatin1String("ready");
}

QString SummaryController::modelLabel() const
{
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

void SummaryController::summarizeSelection(const QString &roomId,
                                           const QStringList &eventIds,
                                           const QString &threadRootId)
{
    SummaryQuery query;
    query.kind = ScopeKind::Selection;
    query.roomId = roomId;
    query.threadRootId = threadRootId;
    query.eventIds = eventIds;
    summarize(query);
}

void SummaryController::summarizeFrom(const QString &roomId,
                                      const QString &eventId,
                                      const QString &threadRootId)
{
    SummaryQuery query;
    query.kind = ScopeKind::FromHere;
    query.roomId = roomId;
    query.threadRootId = threadRootId;
    query.eventId = eventId;
    summarize(query);
}

void SummaryController::summarizeUnread(const QString &roomId)
{
    SummaryQuery query;
    query.kind = ScopeKind::Unread;
    query.roomId = roomId;
    summarize(query);
}

void SummaryController::summarizeThread(const QString &roomId,
                                        const QString &rootEventId)
{
    SummaryQuery query;
    query.kind = ScopeKind::Thread;
    query.roomId = roomId;
    query.threadRootId = rootEventId;
    summarize(query);
}

void SummaryController::summarize(const SummaryQuery &query)
{
    if (!m_engine.enabled || !m_engine.enabled())
        return;

    if (m_state == QLatin1String("running") && m_jobId != 0) {
        if (m_engine.cancel)
            m_engine.cancel(m_jobId);
        m_jobId = 0;
    }

    m_request = query;
    m_hasRequest = true;
    m_jobId = 0;
    m_redactedIds.clear();
    m_citations.clear();
    m_source = {};

    const auto source = m_provider ? m_provider(query) : std::nullopt;
    if (!source) {
        fail(tr("This conversation is not open."));
        return;
    }
    if (source->set.items.isEmpty()) {
        fail(tr("Nothing to summarize here."));
        return;
    }
    if (!m_engine.submit) {
        fail(lightning::ai::errorText(lightning::ai::ErrorCode::FeatureDisabled,
                                      lightning::ai::Capability::Summarization));
        return;
    }

    m_source = *source;

    lightning::ai::JobRequest request;
    request.capability = lightning::ai::Capability::Summarization;
    request.source.accountId = source->accountId;
    request.source.sessionGeneration = source->sessionGeneration;
    request.source.roomId = source->set.roomId;
    request.source.threadRootId = source->set.threadRootId;
    request.source.paneId = source->paneId;
    for (const SourceItem &item : source->set.items)
        request.source.eventIds.append(item.eventId);
    request.source.contentHash = combinedHash(source->set);
    request.params.insert(QStringLiteral("maxTokens"), 512);
    request.params.insert(QStringLiteral("temperature"), 0.2);
    request.payload = buildPrompt(source->set).toUtf8();
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));

    qsizetype chars = 0;
    for (const SourceItem &item : source->set.items)
        chars += item.text.size();
    qCInfo(lightningAi) << "summary start"
                        << "scope=" << scopeKey(query.kind)
                        << "items=" << source->set.items.size()
                        << "chars=" << chars;

    const quint64 jobId = m_engine.submit(request);
    if (jobId == 0) {
        fail(lightning::ai::errorText(lightning::ai::ErrorCode::EngineFailed,
                                      lightning::ai::Capability::Summarization));
        return;
    }
    m_jobId = jobId;
    transition(QStringLiteral("running"), {});
}

void SummaryController::onJobResult(const lightning::ai::JobResult &result)
{
    if (m_jobId == 0 || result.jobId != m_jobId)
        return;
    if (result.source.accountId != m_source.accountId
        || result.source.sessionGeneration != m_source.sessionGeneration
        || result.source.roomId != m_source.set.roomId
        || result.source.threadRootId != m_source.set.threadRootId) {
        return;
    }
    m_jobId = 0;

    if (result.error == lightning::ai::ErrorCode::Cancelled) {
        m_state = QStringLiteral("idle");
        m_result.clear();
        ++m_revision;
        Q_EMIT stateChanged();
        return;
    }
    if (result.error != lightning::ai::ErrorCode::None) {
        if (result.error == lightning::ai::ErrorCode::InputTooLarge) {
            fail(tr("Too much text for this model. Select fewer messages."));
            return;
        }
        fail(lightning::ai::errorText(result.error,
                                      lightning::ai::Capability::Summarization));
        return;
    }

    QHash<QString, QString> refToEventId;
    for (const SourceItem &item : m_source.set.items)
        refToEventId.insert(item.ref, item.eventId);
    const ParsedSummary parsed = parse(result.text, refToEventId);
    if (parsed.claims.isEmpty()) {
        fail(tr("The model gave no statements that point to a message."));
        return;
    }

    QVariantList claims;
    for (const Claim &claim : parsed.claims) {
        QVariantList citations;
        for (const QString &eventId : claim.eventIds) {
            auto it = std::find_if(m_citations.begin(), m_citations.end(),
                                   [&eventId](const Citation &citation) {
                                       return citation.eventId == eventId;
                                   });
            if (it == m_citations.end()) {
                Citation citation;
                citation.number = m_citations.size() + 1;
                citation.eventId = eventId;
                citation.permalink =
                    m_source.permalinks.value(eventId);
                m_citations.append(citation);
                it = std::prev(m_citations.end());
            }
            QVariantMap value;
            value.insert(QStringLiteral("n"), it->number);
            value.insert(QStringLiteral("eventId"), eventId);
            citations.append(value);
        }
        QVariantMap value;
        value.insert(QStringLiteral("text"), claim.text);
        value.insert(QStringLiteral("citations"), citations);
        claims.append(value);
    }

    QVariantMap map;
    map.insert(QStringLiteral("roomId"), m_source.set.roomId);
    map.insert(QStringLiteral("threadRootId"), m_source.set.threadRootId);
    map.insert(QStringLiteral("scopeKind"), scopeKey(m_source.set.kind));
    map.insert(QStringLiteral("modelLabel"),
               m_engine.modelLabel ? m_engine.modelLabel() : QString());
    map.insert(QStringLiteral("coverageText"),
               coverageText(m_source.set.coverage, parsed.droppedUncited));
    map.insert(QStringLiteral("hiddenUncited"), parsed.droppedUncited);
    map.insert(QStringLiteral("stale"), false);
    map.insert(QStringLiteral("notice"), QString());
    map.insert(QStringLiteral("error"), QString());
    map.insert(QStringLiteral("claims"), claims);

    qCInfo(lightningAi) << "summary done"
                        << "scope=" << scopeKey(m_source.set.kind)
                        << "items=" << m_source.set.items.size()
                        << "claims=" << claims.size()
                        << "uncited=" << parsed.droppedUncited;
    transition(QStringLiteral("done"), map);
}

void SummaryController::fail(const QString &error)
{
    m_jobId = 0;
    QVariantMap map;
    map.insert(QStringLiteral("roomId"), m_request.roomId);
    map.insert(QStringLiteral("threadRootId"), m_request.threadRootId);
    map.insert(QStringLiteral("scopeKind"), scopeKey(m_request.kind));
    map.insert(QStringLiteral("modelLabel"),
               m_engine.modelLabel ? m_engine.modelLabel() : QString());
    map.insert(QStringLiteral("coverageText"), QString());
    map.insert(QStringLiteral("hiddenUncited"), 0);
    map.insert(QStringLiteral("stale"), false);
    map.insert(QStringLiteral("notice"), QString());
    map.insert(QStringLiteral("error"), error);
    map.insert(QStringLiteral("claims"), QVariantList{});
    qCInfo(lightningAi) << "summary failed"
                        << "scope=" << scopeKey(m_request.kind);
    transition(QStringLiteral("failed"), map);
}

void SummaryController::transition(const QString &state, const QVariantMap &map)
{
    m_state = state;
    m_result = map;
    ++m_revision;
    Q_EMIT stateChanged();
}

void SummaryController::cancel()
{
    if (m_state != QLatin1String("running"))
        return;
    if (m_jobId != 0 && m_engine.cancel)
        m_engine.cancel(m_jobId);
    m_jobId = 0;
    transition(QStringLiteral("idle"), {});
}

void SummaryController::regenerate()
{
    if (!m_hasRequest)
        return;
    summarize(m_request);
}

void SummaryController::dismiss()
{
    if (m_state == QLatin1String("running") && m_jobId != 0 && m_engine.cancel)
        m_engine.cancel(m_jobId);
    m_jobId = 0;
    m_hasRequest = false;
    if (m_state == QLatin1String("idle") && m_result.isEmpty())
        return;
    m_result.clear();
    transition(QStringLiteral("idle"), {});
}

void SummaryController::refreshAvailability()
{
    const bool isAvailable = available();
    const QString label = modelLabel();
    if (m_haveCachedAvailability && isAvailable == m_cachedAvailable
        && label == m_cachedModelLabel) {
        return;
    }
    m_haveCachedAvailability = true;
    m_cachedAvailable = isAvailable;
    m_cachedModelLabel = label;
    ++m_revision;
    Q_EMIT stateChanged();
}

void SummaryController::resetForAccountChange()
{
    if (m_state == QLatin1String("running") && m_jobId != 0 && m_engine.cancel)
        m_engine.cancel(m_jobId);
    m_jobId = 0;
    m_hasRequest = false;
    m_redactedIds.clear();
    m_citations.clear();
    m_source = {};
    if (m_state == QLatin1String("idle") && m_result.isEmpty())
        return;
    m_result.clear();
    transition(QStringLiteral("idle"), {});
}

void SummaryController::clearForRoom(const QString &roomId)
{
    const bool ours = m_source.set.roomId == roomId
        || m_result.value(QStringLiteral("roomId")).toString() == roomId;
    if (!ours)
        return;
    if (m_state == QLatin1String("running") && m_jobId != 0 && m_engine.cancel)
        m_engine.cancel(m_jobId);
    m_jobId = 0;
    m_hasRequest = false;
    m_redactedIds.clear();
    m_citations.clear();
    m_source = {};
    if (m_state == QLatin1String("idle") && m_result.isEmpty())
        return;
    m_result.clear();
    transition(QStringLiteral("idle"), {});
}

bool SummaryController::inSource(const QString &eventId) const
{
    if (eventId.isEmpty())
        return false;
    for (const SourceItem &item : m_source.set.items) {
        if (item.eventId == eventId)
            return true;
    }
    return m_request.eventIds.contains(eventId)
        || m_request.eventId == eventId;
}

void SummaryController::invalidateSource(const QString &roomId,
                                         const QString &eventId, bool redacted)
{
    if (!roomId.isEmpty() && !m_source.set.roomId.isEmpty()
        && roomId != m_source.set.roomId)
        return;
    if (!inSource(eventId))
        return;
    if (redacted)
        m_redactedIds.insert(eventId);
    const QString notice = redacted
        ? tr("A source message was removed, so this summary was discarded.")
        : tr("A source message changed after this summary was made.");

    if (m_state == QLatin1String("running")) {
        if (m_jobId != 0 && m_engine.cancel)
            m_engine.cancel(m_jobId);
        m_jobId = 0;
        QVariantMap map;
        map.insert(QStringLiteral("roomId"), m_source.set.roomId);
        map.insert(QStringLiteral("threadRootId"), m_source.set.threadRootId);
        map.insert(QStringLiteral("scopeKind"), scopeKey(m_source.set.kind));
        map.insert(QStringLiteral("modelLabel"),
                   m_engine.modelLabel ? m_engine.modelLabel() : QString());
        map.insert(QStringLiteral("coverageText"),
                   coverageText(m_source.set.coverage, 0));
        map.insert(QStringLiteral("hiddenUncited"), 0);
        map.insert(QStringLiteral("stale"), false);
        map.insert(QStringLiteral("notice"), notice);
        map.insert(QStringLiteral("error"), QString());
        map.insert(QStringLiteral("claims"),
                   redacted ? QVariantList{} : m_result.value(
                       QStringLiteral("claims")).toList());
        transition(QStringLiteral("invalidated"), map);
        return;
    }
    if (m_state != QLatin1String("done"))
        return;

    m_result.insert(QStringLiteral("notice"), notice);
    if (redacted) {
        m_result.insert(QStringLiteral("claims"), QVariantList{});
        transition(QStringLiteral("invalidated"), m_result);
    } else {
        m_result.insert(QStringLiteral("stale"), true);
        transition(QStringLiteral("done"), m_result);
    }
}

QVariantMap SummaryController::citationTarget(int claimIndex,
                                              int citationIndex) const
{
    QVariantMap invalid;
    invalid.insert(QStringLiteral("valid"), false);
    if (m_state != QLatin1String("done")
        && m_state != QLatin1String("invalidated")) {
        return invalid;
    }
    const QVariantList claims =
        m_result.value(QStringLiteral("claims")).toList();
    if (claimIndex < 0 || claimIndex >= claims.size())
        return invalid;
    const QVariantList citations = claims.at(claimIndex)
        .toMap().value(QStringLiteral("citations")).toList();
    if (citationIndex < 0 || citationIndex >= citations.size())
        return invalid;
    const QString eventId = citations.at(citationIndex)
        .toMap().value(QStringLiteral("eventId")).toString();
    if (eventId.isEmpty() || m_redactedIds.contains(eventId)
        || !inSource(eventId)) {
        return invalid;
    }
    QVariantMap target;
    target.insert(QStringLiteral("roomId"), m_source.set.roomId);
    target.insert(QStringLiteral("eventId"), eventId);
    target.insert(QStringLiteral("threadRootId"), m_source.set.threadRootId);
    target.insert(QStringLiteral("valid"), true);
    return target;
}

QString SummaryController::copyText() const
{
    const QVariantList claims =
        m_result.value(QStringLiteral("claims")).toList();
    if (claims.isEmpty())
        return {};

    QStringList lines;
    lines << tr("Experimental summary (generated on this device, may be wrong)");
    lines << QString();
    for (const QVariant &value : claims) {
        const QVariantMap claim = value.toMap();
        QStringList markers;
        for (const QVariant &citation :
             claim.value(QStringLiteral("citations")).toList()) {
            markers << QStringLiteral("[%1]")
                           .arg(citation.toMap().value(QStringLiteral("n")).toInt());
        }
        QString line = claim.value(QStringLiteral("text")).toString();
        if (!markers.isEmpty()) {
            line += QLatin1Char(' ');
            line += markers.join(QString());
        }
        lines << line;
    }
    if (!m_citations.isEmpty()) {
        lines << QString();
        lines << tr("Sources:");
        for (const Citation &citation : m_citations) {
            const QString target = citation.permalink.isEmpty()
                ? citation.eventId : citation.permalink;
            lines << QStringLiteral("[%1] %2").arg(citation.number).arg(target);
        }
    }
    return lines.join(QLatin1Char('\n'));
}

void SummaryController::openModelSettings()
{
    if (m_engine.openModelSettings)
        m_engine.openModelSettings();
}

QByteArray SummaryController::combinedHash(const SourceSet &set)
{
    QByteArray joined;
    for (const SourceItem &item : set.items)
        joined += item.contentHash;
    return QCryptographicHash::hash(joined, QCryptographicHash::Sha256);
}

} // namespace summaries
