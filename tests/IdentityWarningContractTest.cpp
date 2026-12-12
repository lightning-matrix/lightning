#include <QFile>
#include <QRegularExpression>
#include <QtTest>

class IdentityWarningContractTest : public QObject
{
    Q_OBJECT
    static QString norm(const QString &name)
    {
        QFile f(QStringLiteral(QML_DIR "/") + name);
        if (!f.open(QIODevice::ReadOnly))
            return {};
        QString s = QString::fromUtf8(f.readAll());
        s.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
        return s;
    }

private Q_SLOTS:
    void theBannerOffersReviewOnlyWhenWarningsExist()
    {
        const QString b = norm(QStringLiteral("IdentityWarningBanner.qml"));
        QVERIFY(!b.isEmpty());
        QVERIFY2(b.contains(QStringLiteral("visible: warningCount > 0")),
                 "banner must follow the SDK warning count");
        QVERIFY2(b.contains(QStringLiteral("warningDialog.open()")),
                 "Review must open the warning dialog");
        const QString t = norm(QStringLiteral("TimelinePane.qml"));
        QVERIFY2(t.contains(QStringLiteral("IdentityWarningBanner {")),
                 "the room pane must host the banner");
    }

    void theDialogPinsWithdrawsAndVerifiesSeparately()
    {
        const QString d = norm(QStringLiteral("IdentityWarningDialog.qml"));
        QVERIFY(!d.isEmpty());
        QVERIFY2(d.contains(QStringLiteral("pinIdentityWarning(")),
                 "pinning must be its own action");
        QVERIFY2(d.contains(QStringLiteral("withdrawVerificationWarning(")),
                 "withdrawal must be its own action");
        QVERIFY2(d.contains(QStringLiteral("Confirm withdrawal")),
                 "withdrawal needs a second explicit step");
        QVERIFY2(d.contains(QStringLiteral("entry.kind === \"verification_violation\"")),
                 "withdrawal is offered only after a verification violation");
        QVERIFY2(d.contains(QStringLiteral("captureReviewed()"))
                     && d.contains(QStringLiteral("fingerprintChangedAgain(")),
                 "the reviewed fingerprint is captured when the dialog opens");
        QVERIFY2(d.contains(QStringLiteral("!changedAgain")),
                 "actions disable when the identity changed again");
        QVERIFY2(d.contains(QStringLiteral("app.republishIdentityWarnings()"))
                     && d.contains(QStringLiteral("Timer { interval: 15000")),
                 "the open dialog refetches warned identities");
    }

    void verificationStartsOnlyAfterTheDmConsent()
    {
        const QString d = norm(QStringLiteral("IdentityWarningDialog.qml"));
        const int consent = d.indexOf(QStringLiteral("may create a private"));
        const int start = d.indexOf(QStringLiteral("startUserVerification("));
        QVERIFY2(consent >= 0 && start > consent,
                 "the DM side effect is explained before a request can be sent");
        QVERIFY2(d.contains(QStringLiteral("Send verification request")),
                 "sending needs its own confirming button");
        const QString p = norm(QStringLiteral("MemberProfilePopover.qml"));
        QCOMPARE(p.count(QStringLiteral("startUserVerification(")), 1);
        QVERIFY2(p.contains(QStringLiteral("verifyConsent = true")),
                 "the profile arms consent explicitly, never on open");
        QVERIFY2(p.contains(QStringLiteral("!root.verificationLive")),
                 "verify actions disable only while a flow is live");
        QVERIFY2(!p.contains(QStringLiteral("!app.verificationActive")),
                 "a terminal flow id must not keep verify disabled");
        QVERIFY2(p.contains(QStringLiteral("profileTrustSection")),
                 "the profile carries a trust section");
    }

    void thePeopleListAndProfileBadgeWarnings()
    {
        const QString r = norm(QStringLiteral("RoomInfoPanel.qml"));
        QVERIFY2(r.contains(QStringLiteral("memberIdentityWarningChip")),
                 "the People list badges warned members");
        QVERIFY2(r.contains(QStringLiteral("warningKind(")),
                 "the badge reads the room warning record");
        const QString p = norm(QStringLiteral("MemberProfilePopover.qml"));
        QVERIFY2(p.contains(QStringLiteral("identityWarningKind")),
                 "the profile trust status reads the same record");
    }
};

QTEST_MAIN(IdentityWarningContractTest)
#include "IdentityWarningContractTest.moc"
