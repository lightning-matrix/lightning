#pragma once

#include "ai/AiTypes.h"

#include <QString>

#include <functional>
#include <memory>

class LocalizationManager;
class MatrixClient;
class MediaBridge;
class TimelineModel;

namespace lightning::ai {

class AiController;
class SourcePreparer;

struct PreparerContext
{
    MatrixClient *client = nullptr;
    MediaBridge *media = nullptr;
    std::function<TimelineModel *(const QString &roomId, const QString &eventId)> modelFor;
    std::function<TimelineModel *(const SourceScope &source,
                                  const QString &eventId)> modelForSource;
    // Media the user hid in MediaVisibilityStore, keyed by the row's
    // visibility key (its media key, else its event id).
    std::function<bool(const QString &)> isMediaHidden;
    AiController *ai = nullptr;
    LocalizationManager *localization = nullptr;
};

// Each feature card supplies its own preparers; this file only binds the ones
// present in the checkout.
void registerAvailablePreparers(AiController &controller, const PreparerContext &context);

} // namespace lightning::ai
