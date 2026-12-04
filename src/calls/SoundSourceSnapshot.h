#pragma once

#include <QHash>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QUrl>

// The cue player's source list, owned by the registry but shared with the
// player so a stuck effects thread never reads a destroyed registry.
class SoundSourceSnapshot
{
public:
    void replace(const QHash<QString, QString> &customPaths);
    QString sourcePath(const QString &event) const;
    QUrl sourceUrl(const QString &event) const;
    static QString builtinPath(const QString &event);

private:
    static bool readable(const QString &path);
    mutable QMutex m_mutex;
    QHash<QString, QString> m_custom;
    mutable QSet<QString> m_missingLogged;
};
