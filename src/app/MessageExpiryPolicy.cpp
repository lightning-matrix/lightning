#include "app/MessageExpiryPolicy.h"

#include <QCoreApplication>

ExpiryEligibility expiryEligibility(const ExpiryCandidate &candidate)
{
    if (candidate.ownUserId.isEmpty()
        || candidate.senderUserId != candidate.ownUserId)
        return ExpiryEligibility::NotOwn;
    if (candidate.eventId.size() <= 1
        || !candidate.eventId.startsWith(QLatin1Char('$')))
        return ExpiryEligibility::NoEventId;
    if (candidate.isLocalEcho)
        return ExpiryEligibility::NotConfirmed;
    if (candidate.isStateEvent)
        return ExpiryEligibility::StateEvent;
    if (candidate.isRedacted)
        return ExpiryEligibility::AlreadyRedacted;
    if (!candidate.backendSupportsScheduledRedaction)
        return ExpiryEligibility::UnsupportedBackend;
    if (candidate.canRedactOwn == OwnRedactionPermission::Forbidden)
        return ExpiryEligibility::UnknownPermission;
    return ExpiryEligibility::Eligible;
}

QString limitationText()
{
    return QCoreApplication::translate(
        "MessageExpiryPolicy",
        "Lightning asks the server to remove these messages when this account "
        "is signed in and online at the chosen time. People who already saw "
        "them may keep copies; downloaded files, notifications already shown, "
        "exports and server backups are not covered.");
}
