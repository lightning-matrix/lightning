#pragma once

#include <QList>
#include <QString>

class TimelineModel;

struct ReportEvidenceItem {
    QString eventId;
    QString permalink;
    QString sender;
    QString preview;
    QString text;
    bool includable = true;
    QString reason;
    bool encrypted = false;
};

/// The rows a message report may quote: the event plus `radius` loaded rows
/// either side of it, in whichever model already holds the event.
QList<ReportEvidenceItem> reportEvidenceFrom(const TimelineModel &model,
                                             const QString &eventId,
                                             int radius = 10);
