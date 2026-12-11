#include "media/MediaDecodeDiagnostics.h"

#include "crypto/E2eeDiagnostics.h"

Q_LOGGING_CATEGORY(lcMediaDecode, "lightning.media.decode")

namespace mediadecode {

void logRefusal(const QString &key, const char *category, const QString &detail)
{
    qCWarning(lcMediaDecode).noquote()
        << "image decode" << category << matrix::e2ee::redactId(key)
        << detail;
}

}
