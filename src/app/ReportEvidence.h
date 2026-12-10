#pragma once

#include <QList>
#include <QString>
#include <QUrl>

class TimelineModel;

struct ReportEvidenceItem {
    QString eventId;
    QString permalink;
    QString sender;
    QString senderName;
    QString preview;
    QString text;
    bool includable = true;
    QString reason;
    bool encrypted = false;
};

namespace report {

inline QString matrixToPermalink(const QString &roomId, const QString &eventId)
{
    if (roomId.isEmpty() || eventId.isEmpty())
        return {};
    const auto encode = [](const QString &id) {
        return QString::fromLatin1(
            QUrl::toPercentEncoding(id, QByteArrayLiteral("!$:@")));
    };
    return QStringLiteral("https://matrix.to/#/%1/%2")
        .arg(encode(roomId), encode(eventId));
}

// Collects the reported message and up to ten loaded rows either side of it
// from the first model that holds it. A report must still name its target when
// the event is not loaded in any offered model.
QList<ReportEvidenceItem> collectEvidence(const QList<TimelineModel *> &models,
                                          const QString &roomId,
                                          const QString &eventId);

}

/// The rows a message report may quote from one loaded timeline.
QList<ReportEvidenceItem> reportEvidenceFrom(const TimelineModel &model,
                                             const QString &eventId,
                                             int radius = 10);
