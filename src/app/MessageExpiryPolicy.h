#pragma once

#include <QString>

enum class ExpiryEligibility {
    Eligible,
    NotOwn,
    NoEventId,
    StateEvent,
    AlreadyRedacted,
    UnsupportedBackend,
    UnknownPermission,
    NotConfirmed,
};

// Own redactions normally need no power level; only an explicit refusal counts.
enum class OwnRedactionPermission { Unknown, Allowed, Forbidden };

struct ExpiryCandidate {
    QString senderUserId;
    QString ownUserId;
    QString eventId;
    bool isStateEvent = false;
    bool isRedacted = false;
    bool isLocalEcho = false;
    bool backendSupportsScheduledRedaction = false;
    OwnRedactionPermission canRedactOwn = OwnRedactionPermission::Unknown;
};

ExpiryEligibility expiryEligibility(const ExpiryCandidate &candidate);

// Shown before scheduling. States the limit without promising erasure.
QString limitationText();
