#pragma once

#include <QList>
#include <QString>

namespace report {

struct Evidence {
    QString permalink;
    QString text;
    bool reported = false;
};

// The reason string is the only free-form data a report carries. Links are
// never truncated; quotes are capped first so a report stays within the
// server's accepted size.
QString composeReason(const QString &category, const QString &note,
                      const QList<Evidence> &evidence, bool includeText,
                      int quoteLimit = 500, int totalLimit = 4000,
                      QString *problem = nullptr);

QString categoryLabel(const QString &category);

}
