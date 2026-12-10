#include "app/MessageExpiryPolicy.h"

#include <QRegularExpression>
#include <QtTest/QtTest>

namespace {
const QString kMe = QStringLiteral("@me:example.org");
const QString kOther = QStringLiteral("@other:example.org");
const QString kEvent = QStringLiteral("$event:example.org");

ExpiryCandidate ownCandidate()
{
    ExpiryCandidate candidate;
    candidate.senderUserId = kMe;
    candidate.ownUserId = kMe;
    candidate.eventId = kEvent;
    candidate.backendSupportsScheduledRedaction = true;
    return candidate;
}
}

class MessageExpiryPolicyTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void anOwnConfirmedEventIsEligible()
    {
        QCOMPARE(expiryEligibility(ownCandidate()), ExpiryEligibility::Eligible);
    }

    void anotherSendersEventIsNotOwn()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.senderUserId = kOther;
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::NotOwn);
    }

    void aLocalEchoWithoutAnEventIdIsRefused()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.eventId.clear();
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::NoEventId);

        candidate.eventId = QStringLiteral("~!room:example.org");
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::NoEventId);

        candidate.eventId = QStringLiteral("$");
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::NoEventId);
    }

    void anOwnEchoWithAnEventIdIsNotConfirmed()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.isLocalEcho = true;
        QCOMPARE(expiryEligibility(candidate),
                 ExpiryEligibility::NotConfirmed);
    }

    void aStateEventIsRefused()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.isStateEvent = true;
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::StateEvent);
    }

    void anAlreadyRedactedEventIsRefused()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.isRedacted = true;
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::AlreadyRedacted);
    }

    void anUnsupportedBackendIsRefused()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.backendSupportsScheduledRedaction = false;
        QCOMPARE(expiryEligibility(candidate),
                 ExpiryEligibility::UnsupportedBackend);
    }

    void anExplicitPermissionRefusalIsUnknownPermission()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.canRedactOwn = OwnRedactionPermission::Forbidden;
        QCOMPARE(expiryEligibility(candidate),
                 ExpiryEligibility::UnknownPermission);
    }

    void anUnknownOrAllowedPermissionDoesNotBlockScheduling()
    {
        ExpiryCandidate candidate = ownCandidate();
        candidate.canRedactOwn = OwnRedactionPermission::Unknown;
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::Eligible);
        candidate.canRedactOwn = OwnRedactionPermission::Allowed;
        QCOMPARE(expiryEligibility(candidate), ExpiryEligibility::Eligible);
    }

    void theLimitationTextMakesNoErasurePromise()
    {
        const QString text = limitationText();
        QVERIFY(!text.isEmpty());
        static const QRegularExpression forbidden(
            QStringLiteral("securely|everywhere|permanent"),
            QRegularExpression::CaseInsensitiveOption);
        QVERIFY2(!forbidden.match(text).hasMatch(), qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("server")));
        QVERIFY(text.contains(QStringLiteral("online")));
    }
};

QTEST_GUILESS_MAIN(MessageExpiryPolicyTest)
#include "MessageExpiryPolicyTest.moc"
