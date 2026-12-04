#include "calls/SoundSourceSnapshot.h"

#include "calls/CallSoundWav.h"

#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMutexLocker>

Q_LOGGING_CATEGORY(lcSoundSources, "lightning.sounds.sources")

void SoundSourceSnapshot::replace(const QHash<QString, QString> &customPaths)
{
    QMutexLocker lock(&m_mutex);
    m_custom = customPaths;
    m_missingLogged.clear();
}

QString SoundSourceSnapshot::builtinPath(const QString &event)
{
    return event.isEmpty() ? QString()
                           : QStringLiteral(":/sounds/%1.wav").arg(event);
}

bool SoundSourceSnapshot::readable(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const qint64 size = file.size();
    if (size < 44)
        return false;
    const QByteArray head = file.read(qMin<qint64>(size, 64 * 1024));
    return callsound::wavIsPlayable(head, size);
}

QString SoundSourceSnapshot::sourcePath(const QString &event) const
{
    QMutexLocker lock(&m_mutex);
    const QString custom = m_custom.value(event);
    if (!custom.isEmpty()) {
        if (QFileInfo(custom).isFile() && readable(custom))
            return custom;
        if (!m_missingLogged.contains(event)) {
            m_missingLogged.insert(event);
            qCWarning(lcSoundSources)
                << "custom sound file is missing or unreadable; using the "
                   "built-in sound event="
                << event;
        }
    }
    return builtinPath(event);
}

QUrl SoundSourceSnapshot::sourceUrl(const QString &event) const
{
    const QString path = sourcePath(event);
    if (path.startsWith(QLatin1Char(':')))
        return QUrl(QStringLiteral("qrc") + path);
    return path.isEmpty() ? QUrl() : QUrl::fromLocalFile(path);
}
