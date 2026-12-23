#pragma once

#include <QtGlobal>

// Names one thing the user sent for as long as the process runs. Ascending in
// the order Send was pressed. GUI thread only.
inline quint64 nextSendSerial()
{
    static quint64 last = 0;
    return ++last;
}
