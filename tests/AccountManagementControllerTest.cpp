// Settings → Account email addresses + deactivate: controller policy
// against a scripted client. Pins local refusal before any backend call,
// the token → verified → add steps with their secret material kept out of
// every property, UIA through the real UiaController (wrong password
// re-challenges), capability and OAuth routing, typed confirmation and the
// erase flag, and that deactivated() fires only on server success. The wire
// is pinned by rust/src/accountmgmt.rs round trips; the QML fields by
// AccountManagementQmlTest.

#include "app/AccountManagementController.h"
#include "app/UiaController.h"
#include "matrix/MatrixClient.h"

#include <QMetaProperty>
#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    bool supported = true;
    int probeCalls = 0;
    int listCalls = 0;
    int tokenCalls = 0;
    int addCalls = 0;
    int deleteCalls = 0;
    int deactivateCalls = 0;
    quint64 nextOp = 100;
    quint64 lastProbeOp = 0;
    quint64 lastListOp = 0;
    quint64 lastTokenOp = 0;
    quint64 lastAddOp = 0;
    quint64 lastDeleteOp = 0;
    quint64 lastDeactivateOp = 0;
    QString lastTokenEmail;
    QString lastTokenSecret;
    quint64 lastTokenAttempt = 0;
    QString lastAddSecret;
    QString lastAddSid;
    QString lastDeleted;
    bool lastErase = false;
    bool challengeOnAdd = false;
    bool challengeOnDeactivate = false;
    int deviceDeleteCalls = 0;
    quint64 lastDeviceDeleteOp = 0;

    bool supportsDeviceDeletion() const override { return true; }
    quint64 deleteDevices(const QStringList &) override
    {
        ++deviceDeleteCalls;
        lastDeviceDeleteOp = nextOp++;
        return lastDeviceDeleteOp;
    }
    void emitChallenge(quint64 opId)
    {
        Q_EMIT uiaRequired(opId, true, false,
                           { QStringLiteral("m.login.password") });
    }
    QString goodPassword = QStringLiteral("the-good-one");

    bool supportsAccountManagement() const override { return supported; }
    quint64 probeAccountManagement() override
    {
        ++probeCalls;
        lastProbeOp = nextOp++;
        return lastProbeOp;
    }
    quint64 listAccountEmails() override
    {
        ++listCalls;
        lastListOp = nextOp++;
        return lastListOp;
    }
    quint64 requestEmailToken(const QString &email, const QString &clientSecret,
                              quint64 sendAttempt) override
    {
        ++tokenCalls;
        lastTokenEmail = email;
        lastTokenSecret = clientSecret;
        lastTokenAttempt = sendAttempt;
        lastTokenOp = nextOp++;
        return lastTokenOp;
    }
    quint64 addEmail(const QString &clientSecret, const QString &sid) override
    {
        ++addCalls;
        lastAddSecret = clientSecret;
        lastAddSid = sid;
        lastAddOp = nextOp++;
        if (challengeOnAdd) {
            Q_EMIT uiaRequired(lastAddOp, true, false,
                               { QStringLiteral("m.login.password") });
        }
        return lastAddOp;
    }
    quint64 deleteEmail(const QString &email) override
    {
        ++deleteCalls;
        lastDeleted = email;
        lastDeleteOp = nextOp++;
        return lastDeleteOp;
    }
    quint64 deactivateAccount(bool erase) override
    {
        ++deactivateCalls;
        lastErase = erase;
        lastDeactivateOp = nextOp++;
        if (challengeOnDeactivate) {
            Q_EMIT uiaRequired(lastDeactivateOp, true, false,
                               { QStringLiteral("m.login.password") });
        }
        return lastDeactivateOp;
    }
    bool uiaSubmitPassword(quint64 uiaId, const QString &password) override
    {
        if (password == goodPassword) {
            if (uiaId == lastAddOp)
                Q_EMIT emailAddFinished(uiaId, true, QString());
            else if (uiaId == lastDeactivateOp)
                Q_EMIT accountDeactivateFinished(uiaId, true, QString());
            else
                return false;
        } else {
            Q_EMIT uiaRequired(uiaId, true, true,
                               { QStringLiteral("m.login.password") });
        }
        return true;
    }
    void uiaCancel(quint64) override {}

    void probed(quint64 opId, bool known, bool canChange, bool oauth,
                const QString &url)
    {
        Q_EMIT accountManagementProbed(opId, known, canChange, oauth, url);
    }
    void listed(quint64 opId, const QVariantList &emails)
    {
        Q_EMIT accountEmailsReceived(opId, true, emails, QString());
    }
    void listFailed(quint64 opId, const QString &category)
    {
        Q_EMIT accountEmailsReceived(opId, false, {}, category);
    }
    void tokenAnswered(quint64 opId, bool ok, const QString &sid,
                       const QString &category = {})
    {
        Q_EMIT emailTokenFinished(opId, ok, sid, category);
    }
    void addAnswered(quint64 opId, bool ok, const QString &category = {})
    {
        Q_EMIT emailAddFinished(opId, ok, category);
    }
    void deleteAnswered(quint64 opId, bool ok, const QString &category = {})
    {
        Q_EMIT emailDeleteFinished(opId, ok, category);
    }
    void deactivateAnswered(quint64 opId, bool ok, const QString &category = {})
    {
        Q_EMIT accountDeactivateFinished(opId, ok, category);
    }

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
};

const QString kEmail = QStringLiteral("new-person@example.org");
const QString kSid = QStringLiteral("sid-marker-9f2c");
const QString kAccountPage = QStringLiteral("https://auth.example.org/account/");

QVariantList twoEmails()
{
    QVariantMap first;
    first.insert(QStringLiteral("address"), QStringLiteral("old@example.org"));
    first.insert(QStringLiteral("validated"), true);
    QVariantMap second;
    second.insert(QStringLiteral("address"), QStringLiteral("other@example.org"));
    second.insert(QStringLiteral("validated"), false);
    return { first, second };
}

}

class AccountManagementControllerTest : public QObject
{
    Q_OBJECT

private:
    static void assertNoLeak(const AccountManagementController &ctl,
                             const FakeClient &client)
    {
        const QMetaObject *mo = ctl.metaObject();
        for (int i = 0; i < mo->propertyCount(); ++i) {
            const QString value = mo->property(i).read(&ctl).toString();
            QVERIFY2(!value.contains(client.lastTokenSecret)
                         || client.lastTokenSecret.isEmpty(),
                     qPrintable(QStringLiteral("property '%1' leaks the client secret")
                                    .arg(QLatin1String(mo->property(i).name()))));
            QVERIFY2(!value.contains(kSid),
                     qPrintable(QStringLiteral("property '%1' leaks the sid")
                                    .arg(QLatin1String(mo->property(i).name()))));
        }
    }

private Q_SLOTS:
    void invalidEmailsAreRefusedLocally()
    {
        for (const QString &bad : { QString(), QStringLiteral("no-at-sign"),
                                    QStringLiteral("@example.org"),
                                    QStringLiteral("a@"),
                                    QStringLiteral("a b@example.org"),
                                    QStringLiteral("a@@example.org") }) {
            QCOMPARE(AccountManagementController::localEmailProblem(bad),
                     QStringLiteral("invalid_email"));
        }
        QCOMPARE(AccountManagementController::localEmailProblem(kEmail),
                 QString());
        QCOMPARE(AccountManagementController::localEmailProblem(
                     QStringLiteral("  ") + kEmail + QStringLiteral(" ")),
                 QString());

        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QVERIFY(!ctl.requestEmail(QStringLiteral("nope")));
        QCOMPARE(client.tokenCalls, 0);
        QVERIFY(!ctl.busy());
        QVERIFY(!ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("invalid_email")));
    }

    void tokenThenVerifiedAddsWithTheSameSecretAndSid()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);

        QVERIFY(ctl.requestEmail(kEmail));
        QVERIFY(ctl.busy());
        QCOMPARE(client.tokenCalls, 1);
        QCOMPARE(client.lastTokenEmail, kEmail);
        QVERIFY(!client.lastTokenSecret.isEmpty());
        QCOMPARE(client.lastTokenAttempt, quint64(0));
        QVERIFY(!ctl.awaitingVerification());

        client.tokenAnswered(client.lastTokenOp, true, kSid);
        QVERIFY(!ctl.busy());
        QVERIFY(ctl.awaitingVerification());
        QVERIFY(ctl.emailResultOk());
        assertNoLeak(ctl, client);

        QVERIFY(ctl.confirmEmailVerified());
        QCOMPARE(client.addCalls, 1);
        QCOMPARE(client.lastAddSecret, client.lastTokenSecret);
        QCOMPARE(client.lastAddSid, kSid);
        assertNoLeak(ctl, client);

        const int listsBefore = client.listCalls;
        client.addAnswered(client.lastAddOp, true);
        QVERIFY(!ctl.awaitingVerification());
        QVERIFY(ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(QString()));
        QCOMPARE(client.listCalls, listsBefore + 1);
        QCOMPARE(done.size(), 0);

        client.listed(client.lastListOp, twoEmails());
        QCOMPARE(ctl.emails().size(), 2);
    }

    void aSecondTokenRequestForTheSameEmailBumpsTheAttempt()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);

        QVERIFY(ctl.requestEmail(kEmail));
        client.tokenAnswered(client.lastTokenOp, true, kSid);
        ctl.cancelAddEmail();
        QVERIFY(!ctl.awaitingVerification());

        QVERIFY(ctl.requestEmail(kEmail));
        QCOMPARE(client.lastTokenAttempt, quint64(1));
        client.tokenAnswered(client.lastTokenOp, true, kSid);
        ctl.cancelAddEmail();

        QVERIFY(ctl.requestEmail(QStringLiteral("other@example.org")));
        QCOMPARE(client.lastTokenAttempt, quint64(0));
    }

    void tokenRefusalsKeepTheFormAndNameTheCause()
    {
        const QStringList categories = {
            QStringLiteral("threepid_in_use"), QStringLiteral("threepid_denied"),
            QStringLiteral("rate_limited"), QStringLiteral("network"),
            QStringLiteral("unsupported"), QStringLiteral("failed"),
        };
        QStringList seen;
        for (const QString &category : categories) {
            FakeClient client;
            AccountManagementController ctl;
            ctl.setClient(&client);
            QVERIFY(ctl.requestEmail(kEmail));
            client.tokenAnswered(client.lastTokenOp, false, QString(), category);
            QVERIFY(!ctl.busy());
            QVERIFY(!ctl.awaitingVerification());
            QVERIFY(!ctl.emailResultOk());
            QCOMPARE(ctl.emailResultMessage(),
                     AccountManagementController::describeEmail(category));
            QVERIFY2(!seen.contains(ctl.emailResultMessage()),
                     qPrintable(category));
            seen << ctl.emailResultMessage();
            QVERIFY(!ctl.confirmEmailVerified());
            QCOMPARE(client.addCalls, 0);
        }
    }

    void addFailureKeepsTheVerificationStepForARetry()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QVERIFY(ctl.requestEmail(kEmail));
        client.tokenAnswered(client.lastTokenOp, true, kSid);

        QVERIFY(ctl.confirmEmailVerified());
        client.addAnswered(client.lastAddOp, false,
                           QStringLiteral("validation_failed"));
        QVERIFY(!ctl.busy());
        QVERIFY(ctl.awaitingVerification());
        QVERIFY(!ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("validation_failed")));

        // The click may simply have beaten the link: same sid, second try.
        QVERIFY(ctl.confirmEmailVerified());
        QCOMPARE(client.addCalls, 2);
        QCOMPARE(client.lastAddSid, kSid);
        client.addAnswered(client.lastAddOp, true);
        QVERIFY(!ctl.awaitingVerification());
    }

    void removeSendsTheAddressAndRefreshesOnSuccess()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        ctl.refresh();
        client.probed(client.lastProbeOp, true, true, false, QString());
        client.listed(client.lastListOp, twoEmails());
        QCOMPARE(ctl.emails().size(), 2);

        QVERIFY(ctl.removeEmail(QStringLiteral(" old@example.org ")));
        QCOMPARE(client.lastDeleted, QStringLiteral("old@example.org"));
        const int listsBefore = client.listCalls;
        client.deleteAnswered(client.lastDeleteOp, true);
        QVERIFY(ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("removed")));
        QCOMPARE(client.listCalls, listsBefore + 1);
    }

    void removeFailureSaysWhatWasRefused()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QVERIFY(ctl.removeEmail(kEmail));
        client.deleteAnswered(client.lastDeleteOp, false,
                              QStringLiteral("threepid_not_found"));
        QVERIFY(!ctl.busy());
        QVERIFY(!ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("threepid_not_found")));
    }

    void uiaChallengeForAddUsesTheSharedDialogAndRetries()
    {
        FakeClient client;
        client.challengeOnAdd = true;
        UiaController uia;
        uia.setClient(&client);
        AccountManagementController ctl;
        ctl.setClient(&client);
        ctl.setUiaController(&uia);

        QVERIFY(ctl.requestEmail(kEmail));
        client.tokenAnswered(client.lastTokenOp, true, kSid);
        QVERIFY(ctl.confirmEmailVerified());
        QTRY_VERIFY(uia.challengeActive());
        QVERIFY(uia.passwordStage());

        uia.submitPassword(QStringLiteral("not-the-password"));
        QTRY_VERIFY(uia.wrongPassword());
        QVERIFY(uia.challengeActive());
        QVERIFY(ctl.busy());
        QVERIFY(ctl.awaitingVerification());

        uia.submitPassword(client.goodPassword);
        QVERIFY(ctl.emailResultOk());
        client.listed(client.lastListOp, {});
        QTRY_VERIFY(!ctl.busy());
        QVERIFY(!uia.challengeActive());
        QVERIFY(!ctl.awaitingVerification());
    }

    void uiaCancelForAddReturnsToTheVerificationStep()
    {
        FakeClient client;
        client.challengeOnAdd = true;
        UiaController uia;
        uia.setClient(&client);
        AccountManagementController ctl;
        ctl.setClient(&client);
        ctl.setUiaController(&uia);

        QVERIFY(ctl.requestEmail(kEmail));
        client.tokenAnswered(client.lastTokenOp, true, kSid);
        QVERIFY(ctl.confirmEmailVerified());
        QTRY_VERIFY(uia.challengeActive());

        uia.cancel();
        QVERIFY(!ctl.busy());
        QVERIFY(!uia.busy());
        QVERIFY(ctl.awaitingVerification());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("cancelled")));
    }

    void capabilityOffGatesEmailsButNotDeactivation()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        ctl.refresh();
        client.probed(client.lastProbeOp, true, false, false, QString());
        client.listed(client.lastListOp, {});
        QCOMPARE(ctl.emailsMode(), QStringLiteral("unavailable"));
        QCOMPARE(ctl.deactivateMode(), QStringLiteral("form"));

        QVERIFY(!ctl.requestEmail(kEmail));
        QVERIFY(!ctl.removeEmail(kEmail));
        QCOMPARE(client.tokenCalls, 0);
        QCOMPARE(client.deleteCalls, 0);

        QVERIFY(ctl.deactivateAccount(QStringLiteral("deactivate"), false));
        QCOMPARE(client.deactivateCalls, 1);
    }

    void oauthRoutesBothSectionsToTheAccountPage()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        bool oauth = true;
        ctl.setOAuthAccountCheck([&oauth] { return oauth; });

        QCOMPARE(ctl.emailsMode(), QStringLiteral("external"));
        QCOMPARE(ctl.deactivateMode(), QStringLiteral("external"));
        ctl.refresh();
        client.probed(client.lastProbeOp, true, true, true, kAccountPage);
        QCOMPARE(ctl.managementUrl(), kAccountPage);

        QVERIFY(!ctl.requestEmail(kEmail));
        QVERIFY(!ctl.deactivateAccount(QStringLiteral("deactivate"), true));
        QCOMPARE(client.tokenCalls, 0);
        QCOMPARE(client.deactivateCalls, 0);

        // The probe alone (no local OAuth record) routes the same way.
        oauth = false;
        QCOMPARE(ctl.emailsMode(), QStringLiteral("external"));
        QCOMPARE(ctl.deactivateMode(), QStringLiteral("external"));
    }

    void deactivateNeedsTheTypedWord()
    {
        QVERIFY(AccountManagementController::confirmationMatches(
            QStringLiteral("deactivate")));
        QVERIFY(AccountManagementController::confirmationMatches(
            QStringLiteral("  Deactivate ")));
        QVERIFY(!AccountManagementController::confirmationMatches(
            QStringLiteral("deactivat")));
        QVERIFY(!AccountManagementController::confirmationMatches(QString()));

        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);

        QVERIFY(!ctl.deactivateAccount(QStringLiteral("yes"), true));
        QCOMPARE(client.deactivateCalls, 0);
        QVERIFY(!ctl.deactivateResultOk());
        QCOMPARE(ctl.deactivateResultMessage(),
                 AccountManagementController::describeDeactivate(
                     QStringLiteral("confirmation")));
        QCOMPARE(done.size(), 0);
    }

    void deactivateSendsEraseOnlyWhenChosen()
    {
        for (const bool erase : { false, true }) {
            FakeClient client;
            AccountManagementController ctl;
            ctl.setClient(&client);
            QSignalSpy done(&ctl, &AccountManagementController::deactivated);

            QVERIFY(ctl.deactivateAccount(QStringLiteral("deactivate"), erase));
            QCOMPARE(client.lastErase, erase);
            QVERIFY(ctl.busy());
            QCOMPARE(done.size(), 0);

            client.deactivateAnswered(client.lastDeactivateOp, true);
            QCOMPARE(done.size(), 1);
            QVERIFY(ctl.deactivateResultOk());
            QVERIFY(!ctl.busy());
        }
    }

    void deactivateFailureKeepsEverythingIntact()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);

        QVERIFY(ctl.deactivateAccount(QStringLiteral("deactivate"), false));
        client.deactivateAnswered(client.lastDeactivateOp, false,
                                  QStringLiteral("network"));
        QCOMPARE(done.size(), 0);
        QVERIFY(!ctl.busy());
        QVERIFY(!ctl.deactivateResultOk());
        QVERIFY(ctl.deactivateResultMessage().contains(
            AccountManagementController::describeDeactivate(
                QStringLiteral("network"))));
    }

    void uiaChallengeForDeactivateRetriesAfterAWrongPassword()
    {
        FakeClient client;
        client.challengeOnDeactivate = true;
        UiaController uia;
        uia.setClient(&client);
        AccountManagementController ctl;
        ctl.setClient(&client);
        ctl.setUiaController(&uia);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);

        QVERIFY(ctl.deactivateAccount(QStringLiteral("deactivate"), true));
        QTRY_VERIFY(uia.challengeActive());
        QCOMPARE(done.size(), 0);

        uia.submitPassword(QStringLiteral("wrong-one"));
        QTRY_VERIFY(uia.wrongPassword());
        QCOMPARE(done.size(), 0);

        uia.submitPassword(client.goodPassword);
        QTRY_VERIFY(!ctl.busy());
        QCOMPARE(done.size(), 1);
        QVERIFY(ctl.deactivateResultOk());
    }

    void oneOperationAtATime()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QVERIFY(ctl.requestEmail(kEmail));
        QVERIFY(!ctl.removeEmail(kEmail));
        QVERIFY(!ctl.deactivateAccount(QStringLiteral("deactivate"), false));
        QCOMPARE(client.deleteCalls, 0);
        QCOMPARE(client.deactivateCalls, 0);
    }

    void aLateAnswerAfterSignOutIsDropped()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);
        QVERIFY(ctl.deactivateAccount(QStringLiteral("deactivate"), true));
        const quint64 op = client.lastDeactivateOp;

        client.logout();
        QVERIFY(!ctl.busy());

        client.deactivateAnswered(op, true);
        QCOMPARE(done.size(), 0);
        QVERIFY(ctl.deactivateResultMessage().isEmpty());
    }

    void aForeignAnswerIsIgnored()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);
        QVERIFY(ctl.deactivateAccount(QStringLiteral("deactivate"), false));

        client.deactivateAnswered(client.lastDeactivateOp + 1, true);
        client.deactivateAnswered(0, true);
        QCOMPARE(done.size(), 0);
        QVERIFY(ctl.busy());

        client.deactivateAnswered(client.lastDeactivateOp, false,
                                  QStringLiteral("failed"));
        QCOMPARE(done.size(), 0);
        QVERIFY(!ctl.busy());
    }

    void uiaBusyWithADeviceDeleteRefusesAddAndDeactivate()
    {
        FakeClient client;
        UiaController uia;
        uia.setClient(&client);
        AccountManagementController ctl;
        ctl.setClient(&client);
        ctl.setUiaController(&uia);
        QSignalSpy done(&ctl, &AccountManagementController::deactivated);

        QVERIFY(ctl.requestEmail(kEmail));
        client.tokenAnswered(client.lastTokenOp, true, kSid);
        QVERIFY(ctl.awaitingVerification());

        uia.signOutDevices({ QStringLiteral("DEV2") }, QStringLiteral("DEV1"));
        QCOMPARE(client.deviceDeleteCalls, 1);
        QVERIFY(uia.busy());
        client.emitChallenge(client.lastDeviceDeleteOp);
        QVERIFY(uia.challengeActive());
        QVERIFY(!uia.trackOperation(4242));

        QVERIFY(!ctl.confirmEmailVerified());
        QCOMPARE(client.addCalls, 0);
        QVERIFY(!ctl.busy());
        QVERIFY(ctl.awaitingVerification());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("failed")));

        QVERIFY(!ctl.deactivateAccount(QStringLiteral("deactivate"), false));
        QCOMPARE(client.deactivateCalls, 0);
        QVERIFY(!ctl.busy());
        QCOMPARE(done.size(), 0);
        QCOMPARE(ctl.deactivateResultMessage(),
                 AccountManagementController::describeDeactivate(
                     QStringLiteral("failed")));

        uia.cancel();
        QVERIFY(!uia.busy());
    }

    void aFailedListAfterASuccessfulAddKeepsTheSuccess()
    {
        FakeClient client;
        AccountManagementController ctl;
        ctl.setClient(&client);

        QVERIFY(ctl.requestEmail(kEmail));
        client.tokenAnswered(client.lastTokenOp, true, kSid);
        QVERIFY(ctl.confirmEmailVerified());
        client.addAnswered(client.lastAddOp, true);
        QVERIFY(ctl.emailResultOk());
        const QString success =
            AccountManagementController::describeEmail(QString());
        QCOMPARE(ctl.emailResultMessage(), success);

        client.listFailed(client.lastListOp, QStringLiteral("network"));
        QVERIFY(!ctl.busy());
        QVERIFY(ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(), success);

        // The success is consumed: a later plain list failure reports.
        ctl.refresh();
        client.listFailed(client.lastListOp, QStringLiteral("network"));
        QVERIFY(!ctl.busy());
        QVERIFY(!ctl.emailResultOk());
        QCOMPARE(ctl.emailResultMessage(),
                 AccountManagementController::describeEmail(
                     QStringLiteral("network")));
    }

    void aBackendWithoutTheFeatureOffersNothing()
    {
        FakeClient client;
        client.supported = false;
        AccountManagementController ctl;
        ctl.setClient(&client);
        QVERIFY(!ctl.available());
        QVERIFY(!ctl.requestEmail(kEmail));
        QVERIFY(!ctl.removeEmail(kEmail));
        QVERIFY(!ctl.deactivateAccount(QStringLiteral("deactivate"), false));
        ctl.refresh();
        QCOMPARE(client.tokenCalls + client.deleteCalls + client.deactivateCalls
                     + client.probeCalls + client.listCalls,
                 0);

        AccountManagementController none;
        QVERIFY(!none.available());
        QVERIFY(!none.requestEmail(kEmail));
    }
};

QTEST_MAIN(AccountManagementControllerTest)
#include "AccountManagementControllerTest.moc"
