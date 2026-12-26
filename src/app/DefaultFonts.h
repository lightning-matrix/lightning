#pragma once

#include <QString>

// The families a new account starts with. Core only: SettingsManager uses it.
namespace lightning {

inline QString defaultUiFontFamily()
{
#ifdef LIGHTNING_SYSTEM_FONTS
    return QStringLiteral("Inter");
#else
    return QStringLiteral("Manrope");
#endif
}

inline QString defaultMonoFontFamily()
{
    return QStringLiteral("JetBrains Mono");
}

}
