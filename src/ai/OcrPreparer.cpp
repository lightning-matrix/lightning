#include "ai/OcrPreparer.h"

#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "media/AnimatedImageSniff.h"
#include "media/MediaBridge.h"
#include "models/TimelineModel.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QFutureWatcher>
#include <QImage>
#include <QImageReader>
#include <QStringList>
#include <QtConcurrent>
#include <QtEndian>

#include <algorithm>
#include <cstring>

namespace lightning::ai {

namespace {

constexpr qint64 kMaxSourceBytes = 50 * 1024 * 1024;
constexpr int kMaxEdge = 6000;
constexpr int kMaxSourceEdge = 100000;
constexpr qint64 kMaxSourcePixels = 40 * 1000 * 1000;
constexpr qint64 kMaxGray8Bytes = qint64(kMaxEdge) * kMaxEdge;

enum class ImageKind { Unsupported, Png, Jpeg, Webp, Tiff, Bmp, Gif };

bool supportedImageMime(const QString &mimetype)
{
    const QString mime = mimetype.trimmed().toLower();
    return mime == QLatin1String("image/png")
        || mime == QLatin1String("image/jpeg")
        || mime == QLatin1String("image/jpg")
        || mime == QLatin1String("image/webp")
        || mime == QLatin1String("image/tiff")
        || mime == QLatin1String("image/tif")
        || mime == QLatin1String("image/bmp")
        || mime == QLatin1String("image/x-bmp")
        || mime == QLatin1String("image/x-ms-bmp");
}

quint32 bigEndian32(const char *data)
{
    const auto *bytes = reinterpret_cast<const unsigned char *>(data);
    return (quint32(bytes[0]) << 24) | (quint32(bytes[1]) << 16)
        | (quint32(bytes[2]) << 8) | quint32(bytes[3]);
}

bool pngIsAnimated(const QByteArray &bytes)
{
    qsizetype offset = 8;
    while (offset + 12 <= bytes.size()) {
        const quint32 length = bigEndian32(bytes.constData() + offset);
        const QByteArray chunk = bytes.mid(offset + 4, 4);
        if (chunk == QByteArrayLiteral("acTL"))
            return true;
        if (chunk == QByteArrayLiteral("IDAT"))
            return false;
        const qsizetype next = offset + 12 + qsizetype(length);
        if (next <= offset || next > bytes.size())
            return false;
        offset = next;
    }
    return false;
}

ImageKind imageKind(const QByteArray &bytes, bool *animated)
{
    *animated = false;
    namespace sniff = lightning::animsniff;
    if (bytes.size() >= 8
        && std::memcmp(bytes.constData(), "\x89PNG\r\n\x1a\n", 8) == 0) {
        *animated = pngIsAnimated(bytes);
        return ImageKind::Png;
    }
    if (bytes.size() >= 3
        && static_cast<unsigned char>(bytes.at(0)) == 0xff
        && static_cast<unsigned char>(bytes.at(1)) == 0xd8
        && static_cast<unsigned char>(bytes.at(2)) == 0xff) {
        return ImageKind::Jpeg;
    }
    if (bytes.size() >= 12 && bytes.startsWith("RIFF")
        && std::memcmp(bytes.constData() + 8, "WEBP", 4) == 0) {
        *animated = sniff::isAnimatedWebp(bytes);
        return ImageKind::Webp;
    }
    if (bytes.size() >= 4
        && ((bytes.at(0) == 'I' && bytes.at(1) == 'I'
             && bytes.at(2) == 0x2a && bytes.at(3) == 0x00)
            || (bytes.at(0) == 'M' && bytes.at(1) == 'M'
                && bytes.at(2) == 0x00 && bytes.at(3) == 0x2a))) {
        return ImageKind::Tiff;
    }
    if (bytes.size() >= 2 && bytes.at(0) == 'B' && bytes.at(1) == 'M')
        return ImageKind::Bmp;
    if (sniff::isGif(bytes)) {
        *animated = true;
        return ImageKind::Gif;
    }
    return ImageKind::Unsupported;
}

QByteArray formatFor(ImageKind kind)
{
    switch (kind) {
    case ImageKind::Png:
        return QByteArrayLiteral("png");
    case ImageKind::Jpeg:
        return QByteArrayLiteral("jpeg");
    case ImageKind::Webp:
        return QByteArrayLiteral("webp");
    case ImageKind::Tiff:
        return QByteArrayLiteral("tiff");
    case ImageKind::Bmp:
        return QByteArrayLiteral("bmp");
    case ImageKind::Gif:
    case ImageKind::Unsupported:
        break;
    }
    return {};
}

struct DecodeResult
{
    QByteArray gray8;
    QByteArray contentHash;
    int width = 0;
    int height = 0;
    int stride = 0;
    int pages = 1;
    ErrorCode error = ErrorCode::UnsupportedFormat;
};

bool boundsWithin(qint64 width, qint64 height)
{
    return width > 0 && height > 0 && width <= kMaxSourceEdge
        && height <= kMaxSourceEdge && width * height <= kMaxSourcePixels;
}

DecodeResult decodeImage(const QByteArray &bytes, int page,
                         const QString &revision, const QByteArray &format,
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

    QImageReader reader(&buffer, format);
    reader.setAutoTransform(true);

    result.pages = qMax(1, reader.imageCount());
    if (page < 0 || page >= result.pages)
        return result;
    if (result.pages > 1 && reader.jumpToImage(page) < 0)
        return result;

    const QSize sourceSize = reader.size();
    if (sourceSize.isValid()
        && !boundsWithin(sourceSize.width(), sourceSize.height())) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }
    if (sourceSize.isValid()
        && (sourceSize.width() > kMaxEdge || sourceSize.height() > kMaxEdge)) {
        reader.setScaledSize(sourceSize.scaled(kMaxEdge, kMaxEdge,
                                                Qt::KeepAspectRatio));
    }

    QImage image = reader.read();
    if (cancelled->load(std::memory_order_relaxed)) {
        result.error = ErrorCode::Cancelled;
        return result;
    }
    if (image.isNull())
        return result;
    if (image.width() > kMaxEdge || image.height() > kMaxEdge) {
        image = image.scaled(kMaxEdge, kMaxEdge, Qt::KeepAspectRatio,
                             Qt::SmoothTransformation);
        if (image.isNull())
            return result;
    }
    if (image.format() != QImage::Format_Grayscale8) {
        image = image.convertToFormat(QImage::Format_Grayscale8);
        if (image.isNull())
            return result;
    }
    const qint64 width = image.width();
    const qint64 height = image.height();
    if (!boundsWithin(width, height)) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }
    if (width * height > kMaxGray8Bytes) {
        result.error = ErrorCode::InputTooLarge;
        return result;
    }

    const int stride = int(width);
    QByteArray gray8(qsizetype(stride) * height, Qt::Uninitialized);
    for (qint64 y = 0; y < height; ++y) {
        std::memcpy(gray8.data() + qsizetype(y) * stride,
                    image.constScanLine(int(y)), size_t(stride));
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayLiteral("lightning-ai-ocr-v1"));
    hash.addData(revision.toUtf8());
    hash.addData(bytes);
    hash.addData(QByteArray::number(page));
    hash.addData(QByteArray::number(width));
    hash.addData(QByteArray::number(height));
    hash.addData(QByteArray::number(stride));
    hash.addData(gray8);

    result.gray8 = std::move(gray8);
    result.contentHash = hash.result();
    result.width = int(width);
    result.height = int(height);
    result.stride = stride;
    result.error = ErrorCode::None;
    return result;
}

} // namespace

OcrPreparer::OcrPreparer(PreparerContext context, QObject *parent)
    : QObject(parent)
    , m_context(std::move(context))
    , m_state(std::make_shared<State>())
{
    if (m_context.media) {
        connect(m_context.media, &MediaBridge::mediaBytesForStar, this,
                &OcrPreparer::onMediaBytes);
    }
}

OcrPreparer::~OcrPreparer()
{
    m_state->cancelled.store(true, std::memory_order_relaxed);
}

bool OcrPreparer::RowInfo::usable() const
{
    return (image || file) && statusSent && !redacted && !undecryptable
        && !localEcho && sourceAvailable && !mediaKey.isEmpty();
}

TimelineModel *OcrPreparer::modelFor(const Pending &pending) const
{
    if (pending.scope.isValid() && m_context.modelForSource)
        return m_context.modelForSource(pending.scope, pending.eventId);
    if (m_context.modelFor)
        return m_context.modelFor(pending.roomId, pending.eventId);
    return nullptr;
}

bool OcrPreparer::readRow(TimelineModel *model, const QString &eventId,
                          RowInfo *info) const
{
    if (!model || !info)
        return false;
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex index = model->index(row, 0);
        if (model->data(index, TimelineModel::EventIdRole).toString() != eventId)
            continue;
        info->eventId = eventId;
        info->image =
            model->data(index, TimelineModel::IsImageRole).toBool();
        info->file = model->data(index, TimelineModel::IsFileRole).toBool();
        info->statusSent =
            model->data(index, TimelineModel::StatusRole).toInt()
            == int(TimelineEvent::Sent);
        info->redacted =
            model->data(index, TimelineModel::RedactedRole).toBool();
        info->undecryptable =
            model->data(index, TimelineModel::UndecryptableRole).toBool();
        info->localEcho =
            model->data(index, TimelineModel::IsLocalEchoRole).toBool();
        info->mediaKey =
            model->data(index, TimelineModel::MediaKeyRole).toString();
        info->sourceAvailable =
            model->data(index, TimelineModel::MediaSourceAvailableRole).toBool();
        info->mimetype =
            model->data(index, TimelineModel::MediaMimetypeRole).toString();
        info->size =
            model->data(index, TimelineModel::MediaSizeRole).toLongLong();
        info->spoiler =
            model->data(index, TimelineModel::MediaSpoilerRole).toBool();
        info->threadRootId =
            model->data(index, TimelineModel::ThreadRootIdRole).toString();
        info->edited = model->data(index, TimelineModel::EditedRole).toBool();
        info->timestampMs = model->data(index, TimelineModel::TimestampRole)
                                .toDateTime().toMSecsSinceEpoch();
        return true;
    }
    return false;
}

bool OcrPreparer::rowAllowed(const RowInfo &info) const
{
    if (!info.usable())
        return false;
    const QString mime = info.mimetype.trimmed().toLower();
    if (!mime.isEmpty() && !supportedImageMime(mime))
        return false;
    if (info.file && !supportedImageMime(mime))
        return false;
    if (m_context.isMediaHidden && m_context.isMediaHidden(info.visibilityKey()))
        return false;
    return true;
}

QString OcrPreparer::revisionFor(const RowInfo &info, const QString &accountId,
                                 const QString &roomId) const
{
    const QStringList parts{
        QStringLiteral("v1"),
        accountId,
        roomId,
        info.eventId,
        info.threadRootId,
        info.mediaKey,
        info.mimetype,
        QString::number(info.size),
        QString::number(info.timestampMs),
        info.spoiler ? QStringLiteral("1") : QStringLiteral("0"),
        info.edited ? QStringLiteral("1") : QStringLiteral("0"),
    };
    return parts.join(QChar(0x1f));
}

QString OcrPreparer::currentAccount() const
{
    return m_context.client ? m_context.client->currentUserId() : QString();
}

bool OcrPreparer::accepts(const QString &roomId, const QString &eventId) const
{
    if (roomId.isEmpty() || eventId.isEmpty() || !m_context.modelFor)
        return false;
    TimelineModel *model = m_context.modelFor(roomId, eventId);
    RowInfo info;
    return model && readRow(model, eventId, &info) && rowAllowed(info);
}

bool OcrPreparer::acceptsSource(const SourceScope &source,
                                const QString &eventId) const
{
    if (!acceptsCapturedSource() || !source.isValid() || eventId.isEmpty())
        return false;
    Pending pending;
    pending.roomId = source.roomId;
    pending.eventId = eventId;
    pending.scope = source;
    TimelineModel *model = modelFor(pending);
    RowInfo info;
    return model && readRow(model, eventId, &info) && rowAllowed(info);
}

void OcrPreparer::prepare(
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

void OcrPreparer::prepareForSource(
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

void OcrPreparer::beginFetch(Pending pending)
{
    if (m_state->cancelled.load(std::memory_order_relaxed))
        return;
    TimelineModel *model = modelFor(pending);
    RowInfo info;
    if (!model || !readRow(model, pending.eventId, &info)
        || !rowAllowed(info)) {
        pending.done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    if (info.spoiler
        && !pending.params.value(QStringLiteral("revealed")).toBool()) {
        pending.done(std::nullopt, ErrorCode::SourceUnavailable);
        return;
    }
    if (info.size > kMaxSourceBytes) {
        pending.done(std::nullopt, ErrorCode::InputTooLarge);
        return;
    }
    pending.page = pending.params.value(QStringLiteral("page"), 0).toInt();
    if (pending.page < 0) {
        pending.done(std::nullopt, ErrorCode::UnsupportedFormat);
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

void OcrPreparer::onMediaBytes(const QString &mediaKey, bool ok,
                               const QByteArray &bytes, const QString &category)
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
    if (bytes.size() > kMaxSourceBytes) {
        for (const Pending &pending : requests)
            pending.done(std::nullopt, ErrorCode::InputTooLarge);
        return;
    }
    bool animated = false;
    const ImageKind kind = imageKind(bytes, &animated);
    if (MediaBridge::looksLikeMarkupOrCompressed(bytes)
        || kind == ImageKind::Unsupported || kind == ImageKind::Gif
        || animated) {
        for (const Pending &pending : requests)
            pending.done(std::nullopt, ErrorCode::UnsupportedFormat);
        return;
    }
    for (const Pending &pending : requests) {
        TimelineModel *model = modelFor(pending);
        RowInfo info;
        if (!model || !readRow(model, pending.eventId, &info)
            || !rowAllowed(info)
            || revisionFor(info, pending.accountId, pending.roomId)
                != pending.revision
            || currentAccount() != pending.accountId) {
            pending.done(std::nullopt, ErrorCode::SourceChanged);
            continue;
        }
        beginDecode(pending, bytes, formatFor(kind));
    }
}

void OcrPreparer::beginDecode(const Pending &pending, const QByteArray &bytes,
                              const QByteArray &format)
{
    const auto cancelled =
        std::shared_ptr<std::atomic_bool>(m_state, &m_state->cancelled);
    const int page = pending.page;
    const QString revision = pending.revision;
    auto *watcher = new QFutureWatcher<DecodeResult>(this);
    connect(watcher, &QFutureWatcher<DecodeResult>::finished, this,
            [this, watcher, pending] {
        watcher->deleteLater();
        if (m_state->cancelled.load(std::memory_order_relaxed))
            return;
        const DecodeResult result = watcher->result();
        finishDecode(pending, result.gray8, result.width, result.height,
                     result.stride, result.pages, result.contentHash,
                     result.error);
    });
    watcher->setFuture(
        QtConcurrent::run([bytes, page, revision, format, cancelled] {
            return decodeImage(bytes, page, revision, format, cancelled);
        }));
}

void OcrPreparer::finishDecode(const Pending &pending,
                               const QByteArray &gray8, int width, int height,
                               int stride, int pages,
                               const QByteArray &contentHash, ErrorCode error)
{
    if (m_state->cancelled.load(std::memory_order_relaxed))
        return;
    if (error != ErrorCode::None) {
        pending.done(std::nullopt, error);
        return;
    }
    TimelineModel *model = modelFor(pending);
    RowInfo info;
    if (!model || !readRow(model, pending.eventId, &info) || !rowAllowed(info)
        || revisionFor(info, pending.accountId, pending.roomId)
            != pending.revision
        || currentAccount() != pending.accountId) {
        pending.done(std::nullopt, ErrorCode::SourceChanged);
        return;
    }
    if (gray8.isEmpty() || width <= 0 || height <= 0 || stride < width) {
        pending.done(std::nullopt, ErrorCode::UnsupportedFormat);
        return;
    }
    if (qint64(stride) * height > kMaxGray8Bytes) {
        pending.done(std::nullopt, ErrorCode::InputTooLarge);
        return;
    }

    JobRequest request;
    request.capability = Capability::Ocr;
    request.source.accountId = pending.accountId;
    request.source.roomId = pending.roomId;
    request.source.threadRootId = info.threadRootId;
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    if (pending.scope.isValid())
        request.source.threadRootId = pending.scope.threadRootId;
#endif
    request.source.eventIds = { pending.eventId };
    request.source.contentHash = contentHash;
    request.payload = gray8;
    request.payloadInfo.insert(QStringLiteral("kind"),
                               QStringLiteral("gray8"));
    request.payloadInfo.insert(QStringLiteral("width"), width);
    request.payloadInfo.insert(QStringLiteral("height"), height);
    request.payloadInfo.insert(QStringLiteral("stride"), stride);
    request.payloadInfo.insert(QStringLiteral("page"), pending.page);
    request.payloadInfo.insert(QStringLiteral("pages"), pages);
    request.params = QJsonObject::fromVariantMap(pending.params);
    pending.done(request, ErrorCode::None);
}

std::unique_ptr<SourcePreparer>
createOcrPreparer(const PreparerContext &context)
{
    if (!context.modelFor)
        return nullptr;
    return std::make_unique<OcrPreparer>(context);
}

} // namespace lightning::ai
