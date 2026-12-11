#pragma once

#include <QLoggingCategory>
#include <QString>

Q_DECLARE_LOGGING_CATEGORY(lcMediaDecode)

namespace mediadecode {

// One bounded line per refused or failed decode: a category, a redacted key and
// a short detail, never the URL, the bytes or a server response body.
void logRefusal(const QString &key, const char *category,
                const QString &detail = QString());

}
