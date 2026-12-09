#pragma once

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

namespace summaries {

struct Claim {
    QString text;
    QStringList eventIds;
};

struct ParsedSummary {
    QList<Claim> claims;
    int droppedUncited = 0;
};

ParsedSummary parse(const QString &raw,
                    const QHash<QString, QString> &refToEventId,
                    int maxClaims = 8);

} // namespace summaries
