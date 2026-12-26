#pragma once

#include <QString>

namespace lightning {

// Base name of the installed desktop file, metainfo and icons. What the session
// is told at run time (app id, notifications, portals, MPRIS) must match it.
#ifdef LIGHTNING_APP_ID_FILES
inline constexpr QLatin1String kDesktopId("org.lightning_matrix.Lightning");
#else
inline constexpr QLatin1String kDesktopId("lightning");
#endif

}
