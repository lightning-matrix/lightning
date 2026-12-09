#pragma once

#include <functional>

namespace lightning::clipboard {

// Process-wide hook installed by AppController so clipboard writers that have
// no object link to it can still record the payload for the local lock.
inline std::function<void()> &writeNotifier()
{
    static std::function<void()> notifier;
    return notifier;
}

inline void noteWrite()
{
    if (writeNotifier())
        writeNotifier()();
}

} // namespace lightning::clipboard
