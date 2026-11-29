#include "app/ReportEvidence.h"

#include "models/TimelineModel.h"

#include <QVariantMap>

namespace {

QString mediaPlaceholder(const QString &type)
{
    if (type.contains(QLatin1String("(image)")))
        return QStringLiteral("[image]");
    if (type.contains(QLatin1String("(file)")))
        return QStringLiteral("[file]");
    if (type.contains(QLatin1String("(video)")))
        return QStringLiteral("[video]");
    if (type.contains(QLatin1String("(audio)")))
        return QStringLiteral("[audio]");
    if (type.contains(QLatin1String("sticker")))
        return QStringLiteral("[sticker]");
    return QString();
}

}

QList<ReportEvidenceItem> reportEvidenceFrom(const TimelineModel &model,
                                             const QString &eventId,
                                             int radius)
{
    QList<ReportEvidenceItem> items;
    if (eventId.isEmpty())
        return items;
    const int rows = model.rowCount();
    int reportedRow = -1;
    for (int row = 0; row < rows; ++row) {
        if (model.eventIdAt(row) == eventId) {
            reportedRow = row;
            break;
        }
    }
    if (reportedRow < 0)
        return items;
    const int from = qMax(0, reportedRow - radius);
    const int to = qMin(rows - 1, reportedRow + radius);
    for (int row = from; row <= to; ++row) {
        const QString id = model.eventIdAt(row);
        if (id.isEmpty())
            continue;
        const QVariantMap details = model.messageDetails(id);
        ReportEvidenceItem item;
        item.eventId = id;
        item.permalink = model.messagePermalink(id);
        item.sender = details.value(QStringLiteral("senderId")).toString();
        const QString body = model.copyTextForEvent(id);
        const QString media =
            mediaPlaceholder(details.value(QStringLiteral("eventType")).toString());
        item.text = media.isEmpty() ? body : media;
        const QString senderName =
            details.value(QStringLiteral("senderName")).toString();
        item.preview = item.text.isEmpty()
            ? (senderName.isEmpty() ? id : senderName)
            : (senderName.isEmpty()
                   ? item.text
                   : QStringLiteral("%1: %2").arg(senderName, item.text));
        item.encrypted =
            details.value(QStringLiteral("encryption")).toString()
            == QLatin1String("Encrypted");
        if (details.isEmpty()) {
            item.includable = false;
            item.reason = QStringLiteral("state");
        } else if (details.value(QStringLiteral("redacted")).toBool()) {
            item.includable = false;
            item.reason = QStringLiteral("removed");
        } else if (details.value(QStringLiteral("decryption")).toString()
                   == QLatin1String("Unable to decrypt")) {
            item.includable = false;
            item.reason = QStringLiteral("not_decrypted");
        } else if (details.value(QStringLiteral("delivery")).toString()
                   != QLatin1String("Sent")) {
            item.includable = false;
            item.reason = QStringLiteral("not_sent");
        } else if (item.text.isEmpty()) {
            item.includable = false;
            item.reason = QStringLiteral("state");
        }
        items.append(item);
    }
    return items;
}
