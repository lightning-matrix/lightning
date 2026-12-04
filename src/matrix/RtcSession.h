#pragma once

#include <QMetaType>
#include <QString>
#include <QVector>

/// Identity of one call-membership instance. A legacy rejoin reuses its
/// membership ID, so a legacy handle needs the join timestamp too.
struct RtcMembershipHandle {
    QString protocol;
    QString memberId;
    qint64 joinedAtMs = 0;

    bool valid() const
    {
        if (memberId.isEmpty())
            return false;
        if (protocol == QStringLiteral("legacy3401"))
            return joinedAtMs > 0;
        return protocol == QStringLiteral("stable4143");
    }
};

struct RtcParticipant {
    QString userId;
    QString deviceId;
    QString rtcIdentity;
    QString hashedRtcIdentity;
    /// Protocol member ID (legacy `membershipID`, stable member `id`), not a
    /// transport/SFU identity. PJ-RTC-09 bridges it from the membership event.
    QString protocolMemberId;
    QString focusServiceUrl;
    QString focusSelection;
    QString intent;
    QString displayName;
    QString avatarMxc;
    qint64 joinedAtMs = 0;
    qint64 expiresAtMs = 0;
    QString wireFormat;
    /// SDK decryption metadata authenticated the sending device; content
    /// claims alone do not.
    bool authenticated = false;
    /// The membership event carried encryption metadata; a plaintext event
    /// cannot authenticate its device.
    bool encrypted = false;
    /// The `m.call.member` state event that declared this membership.
    /// element-call's raised hand is an `m.reaction` annotating it, so this
    /// ties a hand to a participant. Opaque: compared, never rendered or
    /// logged. Empty means no hand can be matched to this device.
    QString membershipEventId;
    bool ownUser = false;
    bool ownDevice = false;
};

struct RtcSessionData {
    QString roomId;
    QVector<RtcParticipant> participants;

    bool slotPresent = false;
    /// ...and it said the session is closed. Absence is not closed: almost no
    /// deployment publishes a slot.
    bool slotClosed = false;

    QString focusServiceUrl;

    qint64 observedAtMs = 0;

    QString source;
    int rawMembershipEvents = 0;
    bool rawMembershipCapped = false;

    bool live() const { return !participants.isEmpty() && !slotClosed; }
};

Q_DECLARE_METATYPE(RtcParticipant)
Q_DECLARE_METATYPE(RtcSessionData)
