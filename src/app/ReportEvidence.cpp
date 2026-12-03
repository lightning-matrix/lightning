#include "app/ReportEvidence.h"

#include "models/TimelineModel.h"

namespace report {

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

ReportEvidenceItem itemFromUnidentifiedRow(TimelineModel *model, int row)
{
    ReportEvidenceItem item;
    item.eventId = model->stableIdAt(row);
    item.sender = model->data(model->index(row, 0),
                              TimelineModel::SenderRole).toString();
    const QString senderName =
        model->data(model->index(row, 0),
                    TimelineModel::SenderDisplayNameRole).toString();
    const bool localEcho =
        model->data(model->index(row, 0),
                    TimelineModel::IsLocalEchoRole).toBool();
    item.includable = false;
    item.reason = localEcho ? QStringLiteral("not_sent")
                            : QStringLiteral("state");
    item.preview = senderName.isEmpty() ? item.eventId : senderName;
    return item;
}

ReportEvidenceItem itemFromModel(TimelineModel *model, const QString &eventId)
{
    const QVariantMap details = model->messageDetails(eventId);
    ReportEvidenceItem item;
    item.eventId = eventId;
    item.permalink = model->messagePermalink(eventId);
    item.sender = details.value(QStringLiteral("senderId")).toString();
    const QString media =
        mediaPlaceholder(details.value(QStringLiteral("eventType")).toString());
    // replyPreviewForEvent keeps spoilers masked even after the local view
    // revealed them, and a media caption must never become report text.
    const QString body = model->replyPreviewForEvent(eventId);
    item.text = media.isEmpty() ? body : media;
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
    const QString senderName =
        details.value(QStringLiteral("senderName")).toString();
    if (!item.includable) {
        item.text.clear();
        item.preview = senderName.isEmpty() ? eventId : senderName;
    } else {
        item.preview = senderName.isEmpty()
            ? item.text
            : QStringLiteral("%1: %2").arg(senderName, item.text);
    }
    return item;
}

}

QList<ReportEvidenceItem> collectEvidence(const QList<TimelineModel *> &models,
                                          const QString &roomId,
                                          const QString &eventId)
{
    QList<ReportEvidenceItem> items;
    if (eventId.isEmpty())
        return items;

    for (TimelineModel *model : models) {
        if (!model)
            continue;
        const int rows = model->rowCount();
        int reportedRow = -1;
        for (int row = 0; row < rows; ++row) {
            if (model->eventIdAt(row) == eventId) {
                reportedRow = row;
                break;
            }
        }
        if (reportedRow < 0)
            continue;
        const int from = qMax(0, reportedRow - 10);
        const int to = qMin(rows - 1, reportedRow + 10);
        for (int row = from; row <= to; ++row) {
            const QString id = model->eventIdAt(row);
            if (!id.isEmpty())
                items.append(itemFromModel(model, id));
            else if (!model->stableIdAt(row).isEmpty())
                items.append(itemFromUnidentifiedRow(model, row));
        }
        return items;
    }

    ReportEvidenceItem fallback;
    fallback.eventId = eventId;
    fallback.permalink = matrixToPermalink(roomId, eventId);
    fallback.preview = eventId;
    items.append(fallback);
    return items;
}

}
