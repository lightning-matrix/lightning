#include "media/StagedImageProvider.h"

#include "media/ImageMetadataSize.h"
#include "media/MediaDecodeDiagnostics.h"
#include "media/StagedImageStore.h"

#include <QBuffer>
#include <QImageReader>

namespace {
constexpr int kMaxDecodeEdge = 4096;
}

StagedImageProvider::StagedImageProvider(StagedImageStore *store)
    : QQuickImageProvider(QQuickImageProvider::Image)
    , m_store(store)
{
}

QImage StagedImageProvider::requestImage(const QString &id, QSize *size,
                                         const QSize &requestedSize)
{
    if (!m_store)
        return {};
    const QByteArray bytes = m_store->bytes(id);
    if (bytes.isEmpty())
        return {};

    QBuffer buffer;
    buffer.setData(bytes);
    if (!buffer.open(QIODevice::ReadOnly))
        return {};
    QImageReader reader(&buffer);
    // The format comes from the CONTENT, never from a claimed name: this is
    // the same rule the rest of the media path follows.
    reader.setDecideFormatFromContent(true);
    reader.setAutoTransform(true);

    const QSize natural = reader.size();
    const int rw = qMax(0, requestedSize.width());
    const int rh = qMax(0, requestedSize.height());
    QSize target;
    if (natural.isValid() && !natural.isEmpty() && (rw > 0 || rh > 0)) {
        if (rw > 0 && rh > 0)
            target = natural.scaled(rw, rh, Qt::KeepAspectRatio);
        else if (rw > 0)
            target = QSize(rw, qMax(1, qRound(double(natural.height()) * rw
                                              / natural.width())));
        else
            target = QSize(qMax(1, qRound(double(natural.width()) * rh
                                          / natural.height())), rh);
        if (target.width() >= natural.width()
            || target.height() >= natural.height())
            target = QSize();
    }
    if ((!target.isValid() || target.isEmpty()) && natural.isValid()
        && qMax(natural.width(), natural.height()) > kMaxDecodeEdge)
        target = natural.scaled(kMaxDecodeEdge, kMaxDecodeEdge, Qt::KeepAspectRatio);
    target = imagemeta::decodeSizeWithinBudget(
        reader, target, imagemeta::kMediaPreviewDecodeBudgetBytes);
    if (!imagemeta::decodeFitsBudget(reader, target,
                                     imagemeta::kMediaPreviewDecodeBudgetBytes)) {
        const qint64 needed = imagemeta::decodeAllocationBytes(reader, target);
        const qint64 processLimit = qint64(QImageReader::allocationLimit()) << 20;
        mediadecode::logRefusal(
            id, processLimit > 0 && needed > processLimit
                    ? "allocation_limit" : "too_large",
            QStringLiteral("format=%1 need=%2")
                .arg(QString::fromLatin1(reader.format())).arg(needed));
        return {};
    }
    if (target.isValid() && target != natural)
        reader.setScaledSize(target);

    const QImage image = reader.read();
    if (image.isNull()) {
        QString reason = reader.errorString();
        reason.replace(QLatin1Char('\n'), QLatin1Char(' '));
        mediadecode::logRefusal(
            id, reason.contains(QLatin1String("allocation limit"),
                                Qt::CaseInsensitive)
                    ? "allocation_limit" : "decode_failed",
            QStringLiteral("format=%1 qtError=%2 reason=\"%3\"")
                .arg(QString::fromLatin1(reader.format()))
                .arg(int(reader.error())).arg(reason.left(160)));
        return {};
    }
    if (size)
        *size = image.size();
    return image;
}
