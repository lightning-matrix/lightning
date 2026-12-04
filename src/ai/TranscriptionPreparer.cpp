#include "ai/TranscriptionPreparer.h"

#include "ai/AudioPcm.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "media/MediaBridge.h"
#include "models/TimelineModel.h"

#include <QAudioBuffer>
#include <QAudioDecoder>
#include <QBuffer>
#include <QDateTime>
#include <QCryptographicHash>
#include <QEventLoop>
#include <QFutureWatcher>
#include <QJsonObject>
#include <QStringList>
#include <QTimer>
#include <QtConcurrent>

#include <algorithm>

namespace lightning::ai {

namespace {

constexpr qint64 kMaxMediaBytes = 50 * 1024 * 1024;
constexpr qint64 kMaxDurationMs = 20 * 60 * 1000;
constexpr qsizetype kMaxPcmBytes =
    qsizetype(Mono16kAccumulator::kSampleRate) * 2 * 60 * 20;
constexpr int kDecodeTimeoutMs = 15000;

struct DecodeResult
{
    QByteArray pcm;
    QByteArray contentHash;
    ErrorCode error = ErrorCode::UnsupportedFormat;
};

DecodeResult decodeToMono16k(const QByteArray &bytes, const QString &revision,
                             const std::shared_ptr<std::atomic_bool> &cancelled)
{
    DecodeResult result;
    if (cancelled->load(std::memory_order_relaxed)) {
        result.error = ErrorCode::Cancelled;
        return result;
    }
    QBuffer buffer;
    buffer.setData(bytes);
    if (!buffer.open(QIODevice::ReadOnly))
        return result;

    QAudioDecoder decoder;
    decoder.setSourceDevice(&buffer);
    Mono16kAccumulator accumulator;
    bool failed = false;
    bool tooLarge = false;
    bool timedOut = false;
    bool done = false;

    QEventLoop loop;
    QObject::connect(&decoder, &QAudioDecoder::bufferReady, &loop, [&] {
        if (cancelled->load(std::memory_order_relaxed)) {
            decoder.stop();
            loop.quit();
            return;
        }
        const QAudioBuffer frame = decoder.read();
        if (!frame.isValid()) {
            failed = true;
            decoder.stop();
            loop.quit();
            return;
        }
        accumulator.append(frame);
        if (accumulator.byteCount() > kMaxPcmBytes) {
            tooLarge = true;
            decoder.stop();
            loop.quit();
        }
    });
    QObject::connect(&decoder, &QAudioDecoder::finished, &loop, [&] {
        done = true;
        loop.quit();
    });
    QObject::connect(&decoder,
                     qOverload<QAudioDecoder::Error>(&QAudioDecoder::error),
                     &loop, [&](QAudioDecoder::Error) {
        failed = true;
        done = true;
        loop.quit();
    });
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, [&] {
        timedOut = true;
        done = true;
        loop.quit();
    });
    timeout.start(kDecodeTimeoutMs);

    decoder.start();
    if (!done)
        loop.exec();
    while (!tooLarge && decoder.bufferAvailable()) {
        const QAudioBuffer frame = decoder.read();
        if (!frame.isValid()) {
            failed = true;
            break;
        }
        accumulator.append(frame);
        if (accumulator.byteCount() > kMaxPcmBytes)
            tooLarge = true;
    }
    decoder.stop();

    if (cancelled->load(std::memory_order_relaxed)) {
        result.error = ErrorCode::Cancelled;
        return result;
    }
    if (timedOut) {
        result.error = ErrorCode::Timeout;
        return result;
    }
    QByteArray pcm = accumulator.finish();
    if (tooLarge) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }
    if (failed || pcm.isEmpty()) {
        result.error = ErrorCode::UnsupportedFormat;
        return result;
    }
    const qint64 durationMs = qint64(pcm.size()) * 1000
        / (qint64(Mono16kAccumulator::kSampleRate) * 2);
    if (durationMs > kMaxDurationMs) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayLiteral("lightning-ai-transcription-v1"));
    hash.addData(revision.toUtf8());
    hash.addData(bytes);
    hash.addData(pcm);
    result.pcm = std::move(pcm);
    result.contentHash = hash.result();
    result.error = ErrorCode::None;
    return result;
}

} // namespace

TranscriptionPreparer::TranscriptionPreparer(PreparerContext context,
                                             QObject *parent)
    : QObject(parent)
    , m_context(std::move(context))
    , m_state(std::make_shared<State>())
{
    if (m_context.media) {
        connect(m_context.media, &MediaBridge::mediaBytesForStar, this,
                &TranscriptionPreparer::onMediaBytes);
    }
}

TranscriptionPreparer::~TranscriptionPreparer()
{
    m_state->cancelled.store(true, std::memory_order_relaxed);
}

bool TranscriptionPreparer::RowInfo::usable() const
{
    return audio && !redacted && !undecryptable && !localEcho
        && status == int(TimelineEvent::Sent)
        && !mediaKey.isEmpty() && sourceAvailable;
}

TimelineModel *TranscriptionPreparer::modelFor(const Pending &pending) const
{
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    if (m_context.modelForSource && pending.scope.isValid())
        return m_context.modelForSource(pending.scope, pending.eventId);
#endif
    if (m_context.modelFor)
        return m_context.modelFor(pending.roomId, pending.eventId);
    return nullptr;
}

bool TranscriptionPreparer::readRow(TimelineModel *model, const QString &eventId,
                                    RowInfo *info)
{
    if (!model || !info)
        return false;
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex index = model->index(row, 0);
        if (model->data(index, TimelineModel::EventIdRole).toString() != eventId)
            continue;
        info->eventId = eventId;
        info->audio = model->data(index, TimelineModel::IsAudioRole).toBool();
        info->redacted = model->data(index, TimelineModel::RedactedRole).toBool();
        info->undecryptable =
            model->data(index, TimelineModel::UndecryptableRole).toBool();
        info->localEcho =
            model->data(index, TimelineModel::IsLocalEchoRole).toBool();
        info->status = model->data(index, TimelineModel::StatusRole).toInt();
        info->mediaKey =
            model->data(index, TimelineModel::MediaKeyRole).toString();
        info->sourceAvailable =
            model->data(index, TimelineModel::MediaSourceAvailableRole).toBool();
        info->durationMs =
            model->data(index, TimelineModel::MediaDurationMsRole).toLongLong();
        info->size =
            model->data(index, TimelineModel::MediaSizeRole).toLongLong();
        info->spoiler =
            model->data(index, TimelineModel::MediaSpoilerRole).toBool();
        info->threadRootId =
            model->data(index, TimelineModel::ThreadRootIdRole).toString();
        info->mimetype =
            model->data(index, TimelineModel::MediaMimetypeRole).toString();
        info->edited = model->data(index, TimelineModel::EditedRole).toBool();
        info->timestampMs = model->data(index, TimelineModel::TimestampRole)
                                .toDateTime().toMSecsSinceEpoch();
        return true;
    }
    return false;
}

QString TranscriptionPreparer::revisionFor(const RowInfo &info,
                                           const QString &accountId,
                                           const QString &roomId)
{
    QStringList parts{
        QStringLiteral("v1"),
        accountId,
        roomId,
        info.eventId,
        info.threadRootId,
        info.mediaKey,
        info.mimetype,
        QString::number(info.durationMs),
        QString::number(info.size),
        QString::number(info.status),
        QString::number(info.timestampMs),
        info.spoiler ? QStringLiteral("1") : QStringLiteral("0"),
        info.edited ? QStringLiteral("1") : QStringLiteral("0"),
    };
    return parts.join(QChar(0x1f));
}

QString TranscriptionPreparer::sourceRevision(TimelineModel *model,
                                              const QString &accountId,
                                              const QString &roomId,
                                              const QString &eventId)
{
    RowInfo info;
    if (!readRow(model, eventId, &info) || !info.usable())
        return {};
    return revisionFor(info, accountId, roomId);
}

QString TranscriptionPreparer::currentAccount() const
{
    return m_context.client ? m_context.client->currentUserId() : QString();
}

bool TranscriptionPreparer::accepts(const QString &roomId,
                                    const QString &eventId) const
{
    if (roomId.isEmpty() || eventId.isEmpty() || !m_context.modelFor)
        return false;
    TimelineModel *model = m_context.modelFor(roomId, eventId);
    RowInfo info;
    return readRow(model, eventId, &info) && info.usable();
}

void TranscriptionPreparer::prepare(
    const QString &roomId, const QString &eventId, const QVariantMap &params,
    std::function<void(std::optional<JobRequest>, ErrorCode)> done)
{
    Pending pending;
    pending.roomId = roomId;
    pending.eventId = eventId;
    pending.params = params;
    pending.done = std::move(done);
    beginFetch(std::move(pending));
}

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
void TranscriptionPreparer::prepareForSource(
    const SourceScope &source, const QString &roomId, const QString &eventId,
    const QVariantMap &params,
    std::function<void(std::optional<JobRequest>, ErrorCode)> done)
{
    Pending pending;
    pending.roomId = roomId;
    pending.eventId = eventId;
    pending.params = params;
    pending.done = std::move(done);
    pending.scope = source;
    beginFetch(std::move(pending));
}
#endif

void TranscriptionPreparer::beginFetch(Pending pending)
{
    if (m_state->cancelled.load(std::memory_order_relaxed))
        return;
    TimelineModel *model = modelFor(pending);
    RowInfo info;
    if (!model || !readRow(model, pending.eventId, &info) || !info.usable()) {
        pending.done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    if (info.spoiler && !pending.params.value(QStringLiteral("revealed")).toBool()) {
        pending.done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    if (info.durationMs > kMaxDurationMs || info.size > kMaxMediaBytes) {
        pending.done(std::nullopt, ErrorCode::InputTooLarge);
        return;
    }
    if (!m_context.media) {
        pending.done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }

    pending.mediaKey = info.mediaKey;
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    pending.accountId = pending.scope.isValid()
            && !pending.scope.accountId.isEmpty()
        ? pending.scope.accountId : currentAccount();
#else
    pending.accountId = currentAccount();
#endif
    pending.revision = revisionFor(info, pending.accountId, pending.roomId);
    m_pending[pending.mediaKey].append(pending);
    m_context.media->fetchFullForStar(pending.mediaKey);
}

void TranscriptionPreparer::onMediaBytes(const QString &mediaKey, bool ok,
                                         const QByteArray &bytes,
                                         const QString &category)
{
    Q_UNUSED(category);
    const auto it = m_pending.find(mediaKey);
    if (it == m_pending.end())
        return;
    const QList<Pending> requests = it.value();
    m_pending.erase(it);
    if (m_state->cancelled.load(std::memory_order_relaxed))
        return;
    if (!ok || bytes.isEmpty()) {
        for (const Pending &pending : requests)
            pending.done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    if (bytes.size() > kMaxMediaBytes) {
        for (const Pending &pending : requests)
            pending.done(std::nullopt, ErrorCode::InputTooLarge);
        return;
    }
    for (const Pending &pending : requests) {
        TimelineModel *model = modelFor(pending);
        RowInfo info;
        if (!model || !readRow(model, pending.eventId, &info) || !info.usable()
            || revisionFor(info, pending.accountId, pending.roomId)
                != pending.revision
            || currentAccount() != pending.accountId) {
            pending.done(std::nullopt, ErrorCode::SourceChanged);
            continue;
        }
        beginDecode(pending, bytes);
    }
}

void TranscriptionPreparer::beginDecode(const Pending &pending,
                                        const QByteArray &bytes)
{
    const auto cancelled =
        std::shared_ptr<std::atomic_bool>(m_state, &m_state->cancelled);
    const QString revision = pending.revision;
    auto *watcher = new QFutureWatcher<DecodeResult>(this);
    connect(watcher, &QFutureWatcher<DecodeResult>::finished, this,
            [this, watcher, pending] {
        watcher->deleteLater();
        if (m_state->cancelled.load(std::memory_order_relaxed))
            return;
        const DecodeResult result = watcher->result();
        finishDecode(pending, result.pcm, result.contentHash, result.error);
    });
    watcher->setFuture(QtConcurrent::run([bytes, revision, cancelled] {
        return decodeToMono16k(bytes, revision, cancelled);
    }));
}

void TranscriptionPreparer::finishDecode(const Pending &pending,
                                         const QByteArray &pcm,
                                         const QByteArray &contentHash,
                                         ErrorCode error)
{
    if (m_state->cancelled.load(std::memory_order_relaxed))
        return;
    if (error != ErrorCode::None) {
        pending.done(std::nullopt, error);
        return;
    }
    TimelineModel *model = modelFor(pending);
    RowInfo info;
    if (!model || !readRow(model, pending.eventId, &info) || !info.usable()
        || revisionFor(info, pending.accountId, pending.roomId) != pending.revision
        || currentAccount() != pending.accountId) {
        pending.done(std::nullopt, ErrorCode::SourceChanged);
        return;
    }
    if (pcm.isEmpty() || pcm.size() > kMaxPcmBytes) {
        pending.done(std::nullopt,
                     pcm.isEmpty() ? ErrorCode::UnsupportedFormat
                                   : ErrorCode::InputTooLarge);
        return;
    }

    JobRequest request;
    request.capability = Capability::Transcription;
    request.source.accountId = pending.accountId;
    request.source.roomId = pending.roomId;
    request.source.threadRootId = info.threadRootId;
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    if (pending.scope.isValid())
        request.source.threadRootId = pending.scope.threadRootId;
#endif
    request.source.eventIds = { pending.eventId };
    request.source.contentHash = contentHash;
    request.source.revision = pending.revision;
    request.payload = pcm;
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
    request.payloadInfo.insert(QStringLiteral("sampleRate"),
                               Mono16kAccumulator::kSampleRate);
    request.payloadInfo.insert(QStringLiteral("channels"), 1);
    request.params = QJsonObject::fromVariantMap(pending.params);
    pending.done(request, ErrorCode::None);
}

std::unique_ptr<SourcePreparer>
createTranscriptionPreparer(const PreparerContext &context)
{
    if (!context.modelFor)
        return nullptr;
    return std::make_unique<TranscriptionPreparer>(context);
}

} // namespace lightning::ai
