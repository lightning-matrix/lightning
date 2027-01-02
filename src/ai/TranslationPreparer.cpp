#include "ai/TranslationPreparer.h"

#include "ai/AiSettings.h"
#include "ai/LanguageGuess.h"
#include "ai/TranslationPairs.h"
#include "i18n/LocalizationManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/TimelineModel.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <utility>

namespace lightning::ai {

namespace {

constexpr int kMaxTextChars = 20000;
constexpr qsizetype kMaxRememberedRooms = 256;

QString roomSourceKey(const QString &accountId, const QString &roomId)
{
    return accountId + QChar(0x1f) + roomId;
}

QString scopeKey(const JobSource &source)
{
    return QStringList{source.paneId, source.eventIds.first(),
                       QString::fromLatin1(source.contentHash.toHex())}.join(QChar(0x1f));
}

bool sameLanguage(const QString &a, const QString &b)
{
    return a.compare(b, Qt::CaseInsensitive) == 0;
}

QString baseLanguage(const QString &code)
{
    return code.section(u'-', 0, 0).section(u'_', 0, 0).toLower();
}

// The installed code for a guessed language, such as "zh-Hans" for "zh".
QString installedSource(const QList<ModelInfo> &installed, const QString &guess)
{
    for (const ModelInfo &model : installed) {
        for (const auto &pair : model.languagePairs) {
            if (baseLanguage(pair.first) == guess)
                return pair.first;
        }
    }
    return guess;
}

QString otherTarget(const QList<ModelInfo> &installed, const QString &source)
{
    for (const ModelInfo &model : installed) {
        for (const auto &pair : model.languagePairs) {
            if (sameLanguage(pair.first, source))
                return pair.second;
        }
    }
    return {};
}

} // namespace

TranslationPreparer::TranslationPreparer(PreparerContext context)
    : m_context(std::move(context))
{
}

bool TranslationPreparer::RowInfo::usable() const
{
    return !redacted && !undecryptable && !localEcho
        && status == int(TimelineEvent::Sent);
}

bool TranslationPreparer::carriesTranslatableText(const RowInfo &info)
{
    switch (TimelineEvent::Type(info.type)) {
    case TimelineEvent::TextMessage:
    case TimelineEvent::Emote:
    case TimelineEvent::Notice:
    case TimelineEvent::Image:
    case TimelineEvent::File:
    case TimelineEvent::Video:
    case TimelineEvent::Sticker:
        return true;
    default:
        return false;
    }
}

bool TranslationPreparer::readRow(TimelineModel *model, const QString &eventId,
                                  RowInfo *info)
{
    if (!model || !info)
        return false;
    const int row = model->rowForEventId(eventId);
    if (row < 0)
        return false;
    const QModelIndex index = model->index(row, 0);
    info->eventId = eventId;
    info->type = model->data(index, TimelineModel::TypeRole).toInt();
    info->status = model->data(index, TimelineModel::StatusRole).toInt();
    info->redacted = model->data(index, TimelineModel::RedactedRole).toBool();
    info->undecryptable =
        model->data(index, TimelineModel::UndecryptableRole).toBool();
    info->localEcho =
        model->data(index, TimelineModel::IsLocalEchoRole).toBool();
    info->edited = model->data(index, TimelineModel::EditedRole).toBool();
    info->threadRootId =
        model->data(index, TimelineModel::ThreadRootIdRole).toString();
    info->timestampMs = model->data(index, TimelineModel::TimestampRole)
                            .toDateTime().toMSecsSinceEpoch();
    return true;
}

QString TranslationPreparer::revisionFor(const RowInfo &info,
                                         const QString &accountId,
                                         const QString &roomId,
                                         const SourceScope &scope)
{
    const QStringList parts{
        QStringLiteral("translation-v1"),
        accountId,
        roomId,
        scope.paneId,
        QString::number(scope.accountGeneration),
        QString::number(scope.composerGeneration),
        info.eventId,
        info.threadRootId,
        QString::number(info.type),
        QString::number(info.timestampMs),
        info.edited ? QStringLiteral("1") : QStringLiteral("0"),
        QString::number(info.status),
    };
    return parts.join(QChar(0x1f));
}

QString TranslationPreparer::normalizedText(const QString &text)
{
    QString normalized = text.normalized(QString::NormalizationForm_C);
    normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    normalized.replace(QChar('\r'), QChar('\n'));
    return normalized;
}

QByteArray TranslationPreparer::contentHashFor(const QString &text,
                                               const QString &revision)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayLiteral("lightning-ai-translation-v1"));
    hash.addData(revision.toUtf8());
    hash.addData(normalizedText(text).toUtf8());
    return hash.result();
}

TimelineModel *TranslationPreparer::modelFor(const SourceScope &scope,
                                             const QString &roomId,
                                             const QString &eventId) const
{
    if (m_context.modelForSource && scope.isValid())
        return m_context.modelForSource(scope, eventId);
    if (m_context.modelFor)
        return m_context.modelFor(roomId, eventId);
    return nullptr;
}

QString TranslationPreparer::currentAccount() const
{
    return m_context.client ? m_context.client->currentUserId() : QString();
}

QList<ModelInfo> TranslationPreparer::installedModels() const
{
    QList<ModelInfo> installed;
    if (!m_context.ai || !m_context.ai->modelManager())
        return installed;
    for (const ModelInfo &model :
         m_context.ai->modelManager()->models(Capability::Translation)) {
        if (model.state == ModelInfo::State::Installed)
            installed.append(model);
    }
    return installed;
}

QString TranslationPreparer::defaultTarget() const
{
    if (m_context.ai && m_context.ai->settings()) {
        const QString configured = m_context.ai->settings()->translationTarget();
        if (!configured.trimmed().isEmpty())
            return configured.trimmed();
    }
    return m_context.localization ? m_context.localization->effectiveLanguage()
                               : LocalizationManager::systemLanguage();
}

QString TranslationPreparer::firstInstalledSource(
    const QList<ModelInfo> &installed, const QString &target) const
{
    for (const bool direct : {true, false}) {
        for (const ModelInfo &model : installed) {
            for (const auto &pair : model.languagePairs) {
                const QString source = pair.first.trimmed();
                if (!source.isEmpty() && !sameLanguage(source, target)
                    && (!direct || sameLanguage(pair.second, target)))
                    return source;
            }
        }
    }
    return {};
}

QString TranslationPreparer::chooseSource(const QString &accountId,
                                          const QString &roomId,
                                          const QString &requested,
                                          const QString &target,
                                          const QList<ModelInfo> &installed) const
{
    if (!requested.isEmpty())
        return requested;
    const QString remembered =
        m_roomSource.value(roomSourceKey(accountId, roomId));
    if (!remembered.isEmpty())
        return remembered;
    return firstInstalledSource(installed, target);
}

bool TranslationPreparer::accepts(const QString &roomId,
                                  const QString &eventId) const
{
    if (roomId.isEmpty() || eventId.isEmpty() || !m_context.modelFor)
        return false;
    TimelineModel *model = m_context.modelFor(roomId, eventId);
    RowInfo info;
    return readRow(model, eventId, &info) && info.usable()
        && carriesTranslatableText(info)
        && !model->copyTextForEvent(eventId).trimmed().isEmpty();
}

bool TranslationPreparer::acceptsSource(const SourceScope &source,
                                        const QString &eventId) const
{
    TimelineModel *model = modelFor(source, source.roomId, eventId);
    RowInfo info;
    return readRow(model, eventId, &info) && info.usable()
        && carriesTranslatableText(info)
        && !model->copyTextForEvent(eventId).trimmed().isEmpty();
}

void TranslationPreparer::prepare(
    const QString &roomId, const QString &eventId, const QVariantMap &params,
    Done done)
{
    prepareInternal(SourceScope{}, roomId, eventId, params, std::move(done));
}

void TranslationPreparer::prepareForSource(
    const SourceScope &source, const QString &roomId, const QString &eventId,
    const QVariantMap &params, Done done)
{
    prepareInternal(source, roomId, eventId, params, std::move(done));
}

void TranslationPreparer::prepareInternal(
    const SourceScope &scope, const QString &roomId, const QString &eventId,
    const QVariantMap &params, Done done)
{
    TimelineModel *model = modelFor(scope, roomId, eventId);
    RowInfo info;
    if (!readRow(model, eventId, &info) || !info.usable()
        || !carriesTranslatableText(info)) {
        done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    const QString text = model->copyTextForEvent(eventId);
    if (text.trimmed().isEmpty()) {
        done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    if (text.size() > kMaxTextChars) {
        done(std::nullopt, ErrorCode::InputTooLarge);
        return;
    }

    const QString accountId = scope.isValid() && !scope.accountId.isEmpty()
        ? scope.accountId : currentAccount();
    const QString requestedSource =
        params.value(QStringLiteral("source")).toString().trimmed();
    const QString requestedTarget =
        params.value(QStringLiteral("target")).toString().trimmed();
    QString target =
        requestedTarget.isEmpty() ? defaultTarget() : requestedTarget;
    if (target.isEmpty()) {
        done(std::nullopt, ErrorCode::UnsupportedLanguage);
        return;
    }

    const QList<ModelInfo> installed = installedModels();
    const QString guess =
        requestedSource.isEmpty() ? guessLanguage(text) : QString();
    QString source = guess.isEmpty()
        ? chooseSource(accountId, roomId, requestedSource, target, installed)
        : installedSource(installed, guess);
    if (!guess.isEmpty() && requestedTarget.isEmpty()
        && baseLanguage(target) == guess) {
        target = otherTarget(installed, source);
    }
    if (source.isEmpty()) {
        done(std::nullopt, ErrorCode::UnsupportedLanguage);
        return;
    }

    TranslationPairPlan plan =
        TranslationPairs::resolve(installed, source, target);
    if (!plan.usable() && requestedSource.isEmpty() && guess.isEmpty()) {
        const QString fallback = firstInstalledSource(installed, target);
        if (!fallback.isEmpty() && !sameLanguage(fallback, source)) {
            source = fallback;
            plan = TranslationPairs::resolve(installed, source, target);
        }
    }
    if (!plan.usable()) {
        done(std::nullopt, plan.error() != ErrorCode::None
                                ? plan.error()
                                : ErrorCode::UnsupportedLanguage);
        return;
    }

    const QString roomKey = roomSourceKey(accountId, roomId);
    if (!m_roomSource.contains(roomKey)
        && m_roomSource.size() >= kMaxRememberedRooms) {
        m_roomSource.clear();
    }
    if (!requestedSource.isEmpty())
        m_roomSource.insert(roomKey, plan.source);
    const QString revision =
        revisionFor(info, accountId, roomId, scope);
    JobRequest request;
    request.capability = Capability::Translation;
    request.origin = WorkOrigin::UserMessage;
    request.source.accountId = accountId;
    request.source.roomId = roomId;
    request.source.threadRootId = scope.isValid() ? scope.threadRootId
                                                  : info.threadRootId;
    request.source.eventIds = { eventId };
    request.source.paneId = scope.paneId;
    // The facade revision resolver only recognizes audio sources.
    request.source.contentHash = contentHashFor(text, revision);
    request.payload = text.toUtf8();
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
    request.params = {
        { QStringLiteral("source"), plan.source },
        { QStringLiteral("target"), plan.target },
        { QStringLiteral("modelIds"), QJsonArray::fromStringList(plan.modelIds) },
    };
    if (scope.isValid()) {
        const auto key = scopeKey(request.source);
        if (!m_scopes.contains(key) && m_scopes.size() >= kMaxRememberedRooms)
            m_scopes.erase(m_scopes.begin());
        m_scopes.insert(key, scope);
    }
    done(request, ErrorCode::None);
}

bool TranslationPreparer::sourceCurrent(const JobSource &source) const
{
    if (source.contentHash.isEmpty() || source.eventIds.size() != 1)
        return false;
    const QString eventId = source.eventIds.first();
    SourceScope scope;
    if (!source.paneId.isEmpty()) {
        scope = m_scopes.take(scopeKey(source));
        if (!scope.isValid() || scope.accountId != source.accountId
            || scope.roomId != source.roomId || scope.threadRootId != source.threadRootId)
            return false;
    }
    TimelineModel *model = modelFor(scope, source.roomId, eventId);
    RowInfo info;
    if (!readRow(model, eventId, &info) || !info.usable()
        || !carriesTranslatableText(info)) {
        return false;
    }
    if (!source.accountId.isEmpty() && currentAccount() != source.accountId)
        return false;
    const QString text = model->copyTextForEvent(eventId);
    if (text.trimmed().isEmpty())
        return false;
    const QString revision = revisionFor(
        info, source.accountId, source.roomId, scope);
    return contentHashFor(text, revision) == source.contentHash;
}

std::unique_ptr<SourcePreparer>
createTranslationPreparer(const PreparerContext &context)
{
    if (!context.modelFor || !context.ai)
        return nullptr;
    return std::make_unique<TranslationPreparer>(context);
}

} // namespace lightning::ai
