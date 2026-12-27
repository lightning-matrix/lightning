#pragma once

#include <QString>

class QQuickItem;
class QQuickWindow;

// LIGHTNING_FOCUS_TRACE=1: logs object names and types only, never text, keys or ids.
namespace lightning::focustrace {

bool enabled();
void attach(QQuickWindow *window);
QString describe(const QQuickItem *item);

}
