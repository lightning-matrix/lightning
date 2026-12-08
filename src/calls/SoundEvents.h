#pragma once

#include <QString>
#include <QStringList>

namespace callsound {

// The names of data/sounds/*.wav, the one list the player and the Settings
// registry both use.
inline const QStringList &eventNames()
{
    static const QStringList names = {
        QStringLiteral("message"),      QStringLiteral("mention"),
        QStringLiteral("ring"),         QStringLiteral("call-waiting"),
        QStringLiteral("ringback"),     QStringLiteral("join"),
        QStringLiteral("leave"),        QStringLiteral("connected"),
        QStringLiteral("disconnected"), QStringLiteral("ended"),
        QStringLiteral("mute"),         QStringLiteral("unmute"),
        QStringLiteral("deafen"),       QStringLiteral("undeafen"),
        QStringLiteral("hand-raised"),  QStringLiteral("share-start"),
        QStringLiteral("share-stop"),
    };
    return names;
}

inline bool isLoopingEvent(const QString &event)
{
    return event == QLatin1String("ring")
        || event == QLatin1String("call-waiting")
        || event == QLatin1String("ringback");
}

}
