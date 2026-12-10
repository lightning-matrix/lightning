#pragma once

#include <QByteArray>
#include <QFile>
#include <QList>
#include <QtGlobal>

namespace lightning {

// readAll(), not an atEnd() loop: /proc files report size 0, so atEnd() is true before the first read.
inline qint64 residentSetKiB()
{
#ifdef Q_OS_LINUX
    QFile status(QStringLiteral("/proc/self/status"));
    if (!status.open(QIODevice::ReadOnly))
        return -1;
    const QList<QByteArray> lines = status.readAll().split('\n');
    for (const QByteArray &line : lines) {
        if (line.startsWith("VmRSS:"))
            return line.mid(6).trimmed().split(' ').value(0).toLongLong();
    }
#endif
    return -1;
}

} // namespace lightning
