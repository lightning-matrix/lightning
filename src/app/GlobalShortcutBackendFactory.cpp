#include "app/GlobalShortcutBackend.h"

#if defined(Q_OS_WIN)
#include "app/WindowsHotkeys.h"
#elif defined(Q_OS_MACOS)
#include "app/MacHotkeys.h"
#else
#include "app/GlobalShortcutsPortal.h"
#endif

GlobalShortcutBackend *createGlobalShortcutBackend(QObject *parent)
{
#if defined(Q_OS_WIN)
    return new WindowsHotkeys(parent);
#elif defined(Q_OS_MACOS)
    return new MacHotkeys(parent);
#else
    return new GlobalShortcutsPortal(parent);
#endif
}
