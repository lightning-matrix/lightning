
#include <QtTest/QtTest>

#include <QSet>
#include <QSignalSpy>

#include "crypto/BackupController.h"
#include "matrix/MockMatrixClient.h"

namespace {

class FakeBackupClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    quint64 backupAction(const QString &action) override
    {
        actions << action;
        lastOp = ++counter;
        return lastOp;
    }
    quint64 crossSigningAction(const QString &action, const QString &recoveryKey,
                               bool replaceRecoveryKeyConfirmed) override
    {
        actions << action;
        crossSigningCalls << action;
        recoveryKeyLength = recoveryKey.size();
        replaceConfirmed = replaceRecoveryKeyConfirmed;
        lastOp = ++counter;
        return lastOp;
    }
    bool uiaSubmitPassword(quint64 uiaId, const QString &password) override
    {
        submittedFor = uiaId;
        submittedLength = password.size();
        return acceptSubmit;
    }
    void uiaCancel(quint64 uiaId) override { cancelledFor = uiaId; }
    void acknowledgeInterruptedSetup() override { ++acknowledged; }
    quint64 ackRecoveryKey(const QString &keyId) override
    {
        ++ackCalls;
        ackedKeyId = keyId;
        if (!acceptAck)
            return 0;
        lastOp = ++counter;
        return lastOp;
    }
    int ackCalls = 0;
    QString ackedKeyId;
    bool acceptAck = true;
    quint64 pendingSavedRecoveryKey() const override { return pendingAttempt; }
    bool acknowledgeSavedRecoveryKey(quint64 attempt) override
    {
        ++savedAcknowledgements;
        if (!acceptSavedAcknowledgement || attempt == 0 || attempt != pendingAttempt)
            return false;
        pendingAttempt = 0;
        return true;
    }
    bool isLoggedIn() const override { return !userId.isEmpty(); }
    QString currentUserId() const override { return userId; }
    QString userId;
    quint64 pendingAttempt = 0;
    int savedAcknowledgements = 0;
    bool acceptSavedAcknowledgement = true;
    int acknowledged = 0;
    quint64 requestBackupProgress() override { return nextProgressId; }
    quint64 nextProgressId = 0;

    QStringList actions;
    QStringList crossSigningCalls;
    int recoveryKeyLength = -1;
    bool replaceConfirmed = false;
    quint64 counter = 500;
    quint64 lastOp = 0;
    quint64 submittedFor = 0;
    int submittedLength = -1;
    quint64 cancelledFor = 0;
    bool acceptSubmit = true;
};

bool showRecoveryKeyWithId(FakeBackupClient &client, quint64 op,
                           const QString &action, const QString &key,
                           const QString &keyId)
{
    return QMetaObject::invokeMethod(
        &client, "backupActionFinished", Qt::DirectConnection,
        Q_ARG(quint64, op), Q_ARG(QString, action), Q_ARG(bool, true),
        Q_ARG(QString, key), Q_ARG(QString, QString()), Q_ARG(QString, keyId));
}

}

class BackupControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void crossSigningActionsAreAccepted()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        QCOMPARE(client.actions, QStringList{QStringLiteral("setup_cross_signing")});
        QCOMPARE(client.crossSigningCalls,
                 QStringList{QStringLiteral("setup_cross_signing")});
        QCOMPARE(client.recoveryKeyLength, 0);
        QVERIFY(!client.replaceConfirmed);
        QVERIFY(c.busy());
        QVERIFY(c.error().isEmpty());
    }

    void passwordChallengeOpensForItsOwnOperationOnly()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.uiaRequired(client.lastOp + 99, true, false, {});
        QVERIFY2(!c.passwordRequired(), "a foreign challenge opened our prompt");
        Q_EMIT client.uiaRequired(client.lastOp, true, false,
                                  { QStringLiteral("m.login.password") });
        QVERIFY(c.passwordRequired());
        QVERIFY(!c.wrongPassword());
    }

    void submitClosesThePromptAndAWrongAnswerReopensIt()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.uiaRequired(client.lastOp, true, false, {});
        c.submitPassword(QStringLiteral("hunter2"));
        QCOMPARE(client.submittedFor, client.lastOp);
        QCOMPARE(client.submittedLength, 7);
        QVERIFY(!c.passwordRequired());
        QVERIFY(c.busy());
        Q_EMIT client.uiaRequired(client.lastOp, true, true, {});
        QVERIFY(c.passwordRequired());
        QVERIFY(c.wrongPassword());
    }

    void emptyPasswordIsNotSent()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.uiaRequired(client.lastOp, true, false, {});
        c.submitPassword(QString());
        QCOMPARE(client.submittedFor, quint64(0));
        QVERIFY(c.passwordRequired());
    }

    void unrenderableAuthStageFailsInsteadOfHanging()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        const quint64 op = client.lastOp;
        Q_EMIT client.uiaRequired(op, false, false, { QStringLiteral("m.login.sso") });
        QCOMPARE(client.cancelledFor, op);
        QVERIFY(!c.passwordRequired());
        QVERIFY(c.busy());
        QVERIFY(c.cancelling());
        Q_EMIT client.backupActionFinished(op, QStringLiteral("setup_cross_signing"),
                                           false, QString(), QStringLiteral("cancelled"));
        QVERIFY(!c.busy());
        QCOMPARE(c.errorCategory(), QStringLiteral("unsupported_auth"));
        QVERIFY(c.error().contains(QStringLiteral("management page")));
    }

    void cancelWaitsForTheBackendAndReportsWhatItSays()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        const quint64 op = client.lastOp;
        Q_EMIT client.uiaRequired(op, true, false, {});
        QSignalSpy stale(&c, &BackupController::cryptoHealthStale);
        c.cancelAuth();
        QCOMPARE(client.cancelledFor, op);
        QVERIFY(!c.passwordRequired());
        QVERIFY(c.busy());
        QVERIFY(c.cancelling());
        QVERIFY(c.error().isEmpty());
        c.runAction(QStringLiteral("setup_cross_signing"));
        QCOMPARE(client.actions.size(), 1);
        Q_EMIT client.backupActionFinished(op, QStringLiteral("setup_cross_signing"),
                                           false, QString(), QStringLiteral("cancelled"));
        QVERIFY(!c.busy());
        QVERIFY(!c.cancelling());
        QCOMPARE(c.errorCategory(), QStringLiteral("cancelled"));
        QVERIFY(c.error().contains(QStringLiteral("did not receive any new keys")));
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(stale.count(), 1);
    }

    void cancelDuringApprovalThenALateOkResultIsShown()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        const quint64 op = client.lastOp;
        Q_EMIT client.crossSigningApprovalRequired(
            op, QStringLiteral("https://mas.example/approve"));
        QVERIFY(!c.approvalUrl().isEmpty());
        c.cancelAuth();
        QCOMPARE(client.cancelledFor, op);
        QVERIFY(c.approvalUrl().isEmpty());
        QVERIFY(c.busy());
        Q_EMIT client.crossSigningApprovalRequired(
            op, QStringLiteral("https://mas.example/approve"));
        QVERIFY(c.approvalUrl().isEmpty());
        QVERIFY(showRecoveryKeyWithId(client, op,
                                      QStringLiteral("setup_cross_signing"),
                                      QStringLiteral("EsTx late key"),
                                      QStringLiteral("public-key-a")));
        QVERIFY(!c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx late key"));
        QVERIFY(c.error().isEmpty());
        QVERIFY(!c.notice().isEmpty());
    }

    void aCancelledResetSaysWhatHappened()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("reset_cross_signing"));
        const quint64 op = client.lastOp;
        Q_EMIT client.uiaRequired(op, true, false, {});
        c.cancelAuth();
        Q_EMIT client.backupActionFinished(op, QStringLiteral("reset_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("cancelled_reset"));
        QCOMPARE(c.errorCategory(), QStringLiteral("cancelled_reset"));
        QVERIFY(c.error().contains(QStringLiteral("keeps its existing cross-signing identity")));
        QVERIFY(c.error().contains(QStringLiteral("discarded")));
        QVERIFY(!c.error().contains(QStringLiteral("Nothing was changed")));
    }

    void aFailedResetNeverSaysNothingWasChanged()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        const QStringList categories = {
            QStringLiteral("reset_failed"), QStringLiteral("reset_failed_unconfirmed"),
            QStringLiteral("reset_incomplete"), QStringLiteral("reset_keys_lost"),
        };
        for (const QString &category : categories) {
            c.runAction(QStringLiteral("reset_cross_signing"));
            Q_EMIT client.backupActionFinished(client.lastOp,
                                               QStringLiteral("reset_cross_signing"),
                                               false, QString(), category);
            QCOMPARE(c.errorCategory(), category);
            QVERIFY2(!c.error().contains(QStringLiteral("Nothing was changed")),
                     qPrintable(category));
            QVERIFY2(!c.error().contains(QStringLiteral("Some of it may already")),
                     qPrintable(category));
        }
        c.runAction(QStringLiteral("reset_cross_signing"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("reset_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("reset_failed"));
        QVERIFY(c.error().contains(QStringLiteral("kept your existing cross-signing identity")));

        c.runAction(QStringLiteral("reset_cross_signing"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("reset_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("reset_keys_lost"));
        QVERIFY(c.error().contains(QStringLiteral("nobody holds them")));
        QVERIFY(c.error().contains(QStringLiteral("\"Reset\" again")));
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("setup_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("device_signature_failed"));
        QVERIFY(c.error().contains(QStringLiteral("Finish setting up")));
        QVERIFY(!c.error().contains(QStringLiteral("Try again")));
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("setup_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("backup_without_recovery"));
        QVERIFY(c.error().contains(QStringLiteral("Delete backup")));
        QVERIFY(c.error().contains(QStringLiteral("unreadable")));
    }

    void onlyASecureApprovalPageIsExposed()
    {
        QVERIFY(BackupController::isSafeApprovalUrl(
            QStringLiteral("https://mas.example/account/?action=org.matrix.cross_signing_reset")));
        QVERIFY(BackupController::isSafeApprovalUrl(QStringLiteral("http://127.0.0.1:8080/a")));
        QVERIFY(BackupController::isSafeApprovalUrl(QStringLiteral("http://localhost/a")));
        QVERIFY(BackupController::isSafeApprovalUrl(QStringLiteral("http://[::1]:9/a")));
        QVERIFY(!BackupController::isSafeApprovalUrl(QStringLiteral("http://mas.example/a")));
        QVERIFY(!BackupController::isSafeApprovalUrl(QStringLiteral("javascript:alert(1)")));
        QVERIFY(!BackupController::isSafeApprovalUrl(QStringLiteral("file:///etc/passwd")));
        QVERIFY(!BackupController::isSafeApprovalUrl(QStringLiteral("https://user:pw@mas.example/")));
        QVERIFY(!BackupController::isSafeApprovalUrl(QStringLiteral("http://127.evil.example/")));
        QVERIFY(!BackupController::isSafeApprovalUrl(QString()));

        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        const quint64 op = client.lastOp;
        Q_EMIT client.crossSigningApprovalRequired(op, QStringLiteral("http://mas.example/approve"));
        QVERIFY(c.approvalUrl().isEmpty());
        QCOMPARE(client.cancelledFor, op);
        Q_EMIT client.backupActionFinished(op, QStringLiteral("setup_cross_signing"),
                                           false, QString(), QStringLiteral("cancelled"));
        QCOMPARE(c.errorCategory(), QStringLiteral("unsafe_approval_url"));
        QVERIFY(!c.busy());
    }

    void anExistingRecoveryKeyNeedsAnExplicitChoice()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("setup_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("recovery_key_required"));
        QCOMPARE(c.errorCategory(), QStringLiteral("recovery_key_required"));
        QVERIFY(!c.busy());

        c.runCrossSigning(QStringLiteral("setup_cross_signing"),
                          QStringLiteral("EsTx current key"), false);
        QCOMPARE(client.recoveryKeyLength, 16);
        QVERIFY(!client.replaceConfirmed);
        QVERIFY(c.errorCategory().isEmpty());
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("setup_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("recovery_key_wrong"));
        QVERIFY(c.error().contains(QStringLiteral("does not unlock")));

        c.runCrossSigning(QStringLiteral("setup_cross_signing"), QString(), true);
        QCOMPARE(client.recoveryKeyLength, 0);
        QVERIFY(client.replaceConfirmed);
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("setup_cross_signing"),
                                           true, QStringLiteral("EsTx new"), QString());

        const int before = client.crossSigningCalls.size();
        c.dismissRecoveryKey();
        c.runCrossSigning(QStringLiteral("setup_cross_signing"),
                          QStringLiteral("EsTx current key"), true);
        QCOMPARE(client.crossSigningCalls.size(), before);
        c.runCrossSigning(QStringLiteral("reset_key"), QString(), true);
        QCOMPARE(client.crossSigningCalls.size(), before);
        QVERIFY(client.actions.count(QStringLiteral("reset_key")) == 0);
    }

    void oauthApprovalUrlIsSurfacedAndClearedOnResult()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("reset_cross_signing"));
        Q_EMIT client.crossSigningApprovalRequired(
            client.lastOp, QStringLiteral("https://mas.example/approve"));
        QCOMPARE(c.approvalUrl(), QStringLiteral("https://mas.example/approve"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("reset_cross_signing"),
                                           true, QStringLiteral("EsTx k"),
                                           QString());
        QVERIFY(c.approvalUrl().isEmpty());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx k"));
        QVERIFY(!c.busy());
        c.dismissRecoveryKey();
        QVERIFY(c.recoveryKey().isEmpty());
    }

    void keysUnavailableIsExplainedNotRetriedAsAReset()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("setup_cross_signing"),
                                           false, QString(),
                                           QStringLiteral("keys_unavailable"));
        QCOMPARE(c.errorCategory(), QStringLiteral("keys_unavailable"));
        QVERIFY(c.error().contains(QStringLiteral("will not replace")));
        QVERIFY(c.error().contains(QStringLiteral("recovery key")));
        QCOMPARE(client.actions.size(), 1);
        QVERIFY(!c.busy());
    }

    void aStaleChallengeAfterLogoutCannotAnswerANewAccount()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("setup_cross_signing"));
        const quint64 op = client.lastOp;
        Q_EMIT client.uiaRequired(op, true, false, {});
        QVERIFY(c.passwordRequired());
        Q_EMIT client.loggedOut();
        QVERIFY(!c.passwordRequired());
        c.submitPassword(QStringLiteral("late"));
        QCOMPARE(client.submittedFor, quint64(0));
    }

    void unknownActionsAreStillRefused()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("reset_everything"));
        QVERIFY(client.actions.isEmpty());
        QVERIFY(!c.error().isEmpty());
    }

    static QVariantList sessions(bool otherVerified)
    {
        return {
            QVariantMap{ { "isCurrent", true }, { "verified", true } },
            QVariantMap{ { "isCurrent", false }, { "verified", otherVerified } },
        };
    }

    void signOutRiskIsCheckingUntilTheSdkAnswers()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        QCOMPARE(c.signOutKeyRisk(QStringLiteral("enabled"), 2, {})
                     .value("level").toString(), QStringLiteral("checking"));
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 0, 0);
        QCOMPARE(c.signOutKeyRisk(QStringLiteral("enabled"), 2, {})
                     .value("level").toString(), QStringLiteral("ok"));
        c.requestProgress();
        QCOMPARE(c.signOutKeyRisk(QStringLiteral("enabled"), 2, {})
                     .value("level").toString(), QStringLiteral("checking"));
    }

    void aLateAnswerToAnEarlierRequestCannotAnswerTheCurrentOne()
    {
        FakeBackupClient client;
        client.nextProgressId = 7;
        BackupController c;
        c.setClient(&client);
        c.requestProgress();
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 0, 0, 6);
        QVERIFY(!c.progressAnswered());
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 0, 0, 7);
        QVERIFY(c.progressAnswered());
    }

    void theBridgeCountObservationReachesTheController()
    {
        FakeBackupClient client;
        client.nextProgressId = 9;
        BackupController c;
        c.setClient(&client);
        c.requestProgress();
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 0, 0, 9, false);
        QVERIFY(c.progressAnswered());
        QVERIFY(!c.progressCountsObserved());
        QCOMPARE(c.uploadState(), QStringLiteral("done"));

        c.requestProgress();
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 0, 0, 9, true);
        QVERIFY(c.progressAnswered());
        QVERIFY(c.progressCountsObserved());
        QCOMPARE(c.uploadState(), QStringLiteral("done"));
    }

    void signOutRiskNamesEachWayKeysCanBeLost()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        const auto level = [&](const QString &backup, const QString &upload,
                               qint64 done, qint64 total, int onServer,
                               const QString &recovery) {
            Q_EMIT client.backupProgress(backup, upload, done, total);
            return c.signOutKeyRisk(recovery, onServer, {});
        };
        QCOMPARE(level("unknown", "unknown", 0, 0, 1, "disabled").value("level"),
                 QVariant("no_backup"));
        QVERIFY(level("unknown", "unknown", 0, 0, 1, "enabled").value("warns").toBool());
        const auto up = level("enabled", "uploading", 3, 10, 2, "enabled");
        QCOMPARE(up.value("level"), QVariant("uploading"));
        QCOMPARE(up.value("pendingKeys").toLongLong(), qint64(7));
        const auto justEnabled = level("enabled", "idle", 0, 40, 2, "enabled");
        QCOMPARE(justEnabled.value("level"), QVariant("uploading"));
        QCOMPARE(justEnabled.value("pendingKeys").toLongLong(), qint64(40));
        QVERIFY(justEnabled.value("warns").toBool());
        QCOMPARE(level("enabled", "error", 5, 10, 2, "enabled").value("level"),
                 QVariant("uploading"));
        QCOMPARE(level("enabled", "done", 0, 0, 2, "disabled").value("level"),
                 QVariant("no_recovery"));
        QCOMPARE(level("unknown", "unknown", 0, 0, 0, "enabled").value("level"),
                 QVariant("unknown"));
        QCOMPARE(level("unknown", "unknown", 0, 0, 2, "enabled").value("level"),
                 QVariant("unknown"));
        QCOMPARE(level("enabled", "unknown", 0, 0, 2, "enabled").value("level"),
                 QVariant("unknown"));
        QCOMPARE(level("enabled", "error", 0, 0, 2, "enabled").value("level"),
                 QVariant("unknown"));
        QCOMPARE(level("enabled", "done", 0, 0, 2, "unknown").value("level"),
                 QVariant("unknown"));
        QCOMPARE(level("creating", "idle", 0, 0, 2, "enabled").value("level"),
                 QVariant("unknown"));
        QVERIFY(!level("enabled", "done", 0, 0, 2, "enabled").value("warns").toBool());
        QVERIFY(!level("enabled", "idle", 0, 0, 2, "incomplete").value("warns").toBool());
    }

    void signOutRiskCountsOnlyOtherTrustedSessions()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupProgress(QStringLiteral("unknown"),
                                     QStringLiteral("unknown"), 0, 0);
        QCOMPARE(c.signOutKeyRisk(QStringLiteral("disabled"), 1, sessions(false))
                     .value("otherVerifiedDevices").toInt(), 0);
        QCOMPARE(c.signOutKeyRisk(QStringLiteral("disabled"), 1, sessions(true))
                     .value("otherVerifiedDevices").toInt(), 1);
    }

    void savedKeyAcknowledgementRequiresTheCanonicalSuccess()
    {
        FakeBackupClient client;
        client.userId = QStringLiteral("@alice:example.org");
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        client.pendingAttempt = client.lastOp;
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("enable"),
                                           true, QStringLiteral("TEST-KEY"), QString(),
                                           QString(), client.pendingAttempt);
        QVERIFY(c.savedRecoveryKeyPending());
        client.acceptSavedAcknowledgement = false;
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.savedAcknowledgements, 1);
        QVERIFY(c.savedRecoveryKeyPending());
        QVERIFY(!c.recoveryKey().isEmpty());
        QCOMPARE(c.errorCategory(), QStringLiteral("saved_key_acknowledgement_failed"));

        c.dismissRecoveryKey();
        QVERIFY(c.recoveryKey().isEmpty());
        QVERIFY(c.savedRecoveryKeyPending());
        QCOMPARE(client.savedAcknowledgements, 1);
        client.acceptSavedAcknowledgement = true;
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.savedAcknowledgements, 2);
        QVERIFY(!c.savedRecoveryKeyPending());
        QVERIFY(c.error().isEmpty());
        QCOMPARE(client.pendingAttempt, quint64(0));
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.savedAcknowledgements, 2);
    }

    void savedKeyFactIsReloadedWithoutTheSecretAndRetiredOnLogout()
    {
        FakeBackupClient client;
        client.userId = QStringLiteral("@alice:example.org");
        {
            BackupController original;
            original.setClient(&client);
            original.runCrossSigning(QStringLiteral("setup_cross_signing"), QString(), false);
            client.pendingAttempt = client.lastOp;
            Q_EMIT client.backupActionFinished(client.lastOp,
                QStringLiteral("setup_cross_signing"), true,
                QStringLiteral("TEST-KEY"), QString(), QString(), client.pendingAttempt);
            original.dismissRecoveryKey();
            QVERIFY(original.savedRecoveryKeyPending());
        }
        BackupController reopened;
        reopened.setClient(&client);
        QCOMPARE(reopened.accountUserId(), client.userId);
        QVERIFY(reopened.savedRecoveryKeyPending());
        QVERIFY(reopened.recoveryKey().isEmpty());
        const quint64 generation = reopened.sessionGeneration();
        client.userId.clear();
        Q_EMIT client.loggedOut();
        QVERIFY(reopened.sessionGeneration() != generation);
        QVERIFY(!reopened.savedRecoveryKeyPending());
        QVERIFY(reopened.accountUserId().isEmpty());
        reopened.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.savedAcknowledgements, 0);
        client.userId = QStringLiteral("@alice:example.org");
        Q_EMIT client.loginSucceeded(client.userId);
        QVERIFY(reopened.savedRecoveryKeyPending());
        QVERIFY(reopened.recoveryKey().isEmpty());
        reopened.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.savedAcknowledgements, 1);
        QVERIFY(!reopened.savedRecoveryKeyPending());
    }

    void anInterruptedSetupFromAnEarlierSessionIsReported()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        QSignalSpy stale(&c, &BackupController::cryptoHealthStale);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        QCOMPARE(c.errorCategory(), QStringLiteral("setup_interrupted"));
        QVERIFY2(c.error().contains(QStringLiteral("interrupted")), qPrintable(c.error()));
        QVERIFY(!c.error().contains(QStringLiteral("never given")));
        QVERIFY(!c.error().contains(QStringLiteral("could be shown")));
        QVERIFY(c.recoveryKey().isEmpty());
        QVERIFY(!c.busy());
        QCOMPARE(stale.count(), 1);
        QCOMPARE(client.acknowledged, 0);

        c.runAction(QStringLiteral("create_backup"));
        QVERIFY(c.busy());
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), true,
                                           QStringLiteral("EsTx not ours"), QString());
        QVERIFY(c.busy());
        QVERIFY(c.error().isEmpty());
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(client.acknowledged, 0);
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("create_backup"), true,
                                           QString(), QString());
        QVERIFY(!c.busy());
        QCOMPARE(c.errorCategory(), QStringLiteral("setup_interrupted"));
        QCOMPARE(client.acknowledged, 0);
    }

    void aQueuedInterruptedSetupLostToSignOutIsNotAcknowledged()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("create_backup"));
        QVERIFY(c.busy());
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        Q_EMIT client.loggedOut();
        QCOMPARE(client.acknowledged, 0);
        QVERIFY(c.error().isEmpty());
    }

    void displayingARecoveryKeyNeverAcknowledgesIt()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(client.ackCalls, 0);
        QCOMPARE(client.acknowledged, 0);
        BackupController reopened;
        reopened.setClient(&client);
        QCOMPARE(client.ackCalls, 0);
        QCOMPARE(client.acknowledged, 0);
    }

    void explicitSavedAckWaitsForTheCorrelatedResult()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.ackCalls, 1);
        QVERIFY(c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QVERIFY(c.error().isEmpty());
        QCOMPARE(client.acknowledged, 0);
        const quint64 ackOp = client.lastOp;
        Q_EMIT client.backupActionFinished(ackOp,
                                           QStringLiteral("ack_recovery_key"),
                                           true, QString(), QString());
        QVERIFY(!c.busy());
        QVERIFY(c.recoveryKey().isEmpty());
        QVERIFY(c.error().isEmpty());
        QCOMPARE(client.acknowledged, 0);
    }

    void duplicateSavedAckClicksSubmitOnce()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.ackCalls, 1);
        QVERIFY(c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
    }

    void aFailedSavedKeyWriteKeepsTheKeyAndSaysWhy()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        QSignalSpy stale(&c, &BackupController::cryptoHealthStale);
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(),
                                           QStringLiteral("local_storage"));
        QVERIFY(!c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(c.errorCategory(), QStringLiteral("local_storage"));
        QVERIFY(!c.error().isEmpty());
        QVERIFY(!c.error().contains(QStringLiteral("EsTx saved key")));
        QCOMPARE(stale.count(), 1);
    }

    void aStaleKeyIdentityIsNotMarkedSaved()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(),
                                           QStringLiteral("key_changed"));
        QCOMPARE(c.errorCategory(), QStringLiteral("key_changed"));
        QVERIFY(c.error().contains(QStringLiteral("changed")));
        QVERIFY2(!c.error().contains(QStringLiteral("Show the current recovery key"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.error()));
        QVERIFY2(c.error().contains(QStringLiteral("cannot show"),
                                    Qt::CaseInsensitive),
                 qPrintable(c.error()));
        QVERIFY2(!c.notice().contains(QStringLiteral("Save this recovery key now")),
                 qPrintable(c.notice()));
        QVERIFY2(c.notice().contains(QStringLiteral("cannot show"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.notice()));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));

        c.acknowledgeSavedRecoveryKey();
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(),
                                           QStringLiteral("stale_attempt"));
        QCOMPARE(c.errorCategory(), QStringLiteral("stale_attempt"));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QVERIFY2(!c.notice().contains(QStringLiteral("Save this recovery key now")),
                 qPrintable(c.notice()));
        QVERIFY2(c.notice().contains(QStringLiteral("cannot show"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.notice()));
    }

    void aLateOtherOperationCannotClearTheSavedKey()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        const quint64 ackOp = client.lastOp;
        Q_EMIT client.backupActionFinished(ackOp + 1,
                                           QStringLiteral("ack_recovery_key"),
                                           true, QString(), QString());
        QVERIFY(c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        Q_EMIT client.backupActionFinished(ackOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(),
                                           QStringLiteral("facts_unavailable"));
        QVERIFY(!c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(c.errorCategory(), QStringLiteral("facts_unavailable"));
    }

    void theSavedKeyIdentityIsTheOneThatWasDisplayed()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.ackCalls, 1);
        QCOMPARE(client.ackedKeyId, QStringLiteral("public-key-a"));
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           true, QString(), QString());
        QVERIFY(c.recoveryKey().isEmpty());

        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx unbound key"),
                                      QString()));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx unbound key"));
        QCOMPARE(c.errorCategory(), QStringLiteral("key_identity_unavailable"));
        QVERIFY(c.error().contains(QStringLiteral("Keep a safe copy")));
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.ackCalls, 1);
        QVERIFY(!c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx unbound key"));
        QCOMPARE(c.errorCategory(), QStringLiteral("key_identity_unavailable"));
        QVERIFY(c.error().contains(QStringLiteral("Keep a safe copy")));
        c.dismissRecoveryKey();
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(c.errorCategory(), QStringLiteral("key_identity_unavailable"));
        QVERIFY2(!c.error().contains(QStringLiteral("shown here"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.error()));
        QVERIFY2(c.error().contains(QStringLiteral("cannot show"),
                                    Qt::CaseInsensitive),
                 qPrintable(c.error()));
        QCOMPARE(client.acknowledged, 0);
    }

    void aRefusedSavedAckKeepsTheKeyAndExplainsIt()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        client.acceptAck = false;
        c.acknowledgeSavedRecoveryKey();
        QCOMPARE(client.ackCalls, 1);
        QVERIFY(!c.busy());
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(c.errorCategory(), QStringLiteral("key_identity_unavailable"));
        QVERIFY(!c.error().isEmpty());
        QVERIFY(c.error().contains(QStringLiteral("Keep a safe copy")));
        QVERIFY(!c.error().contains(QStringLiteral("Sign out")));
        QCOMPARE(client.acknowledged, 0);
    }

    void aSavedAckDoesNotSurviveLogout()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        const quint64 ackOp = client.lastOp;
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        Q_EMIT client.loggedOut();
        QVERIFY(c.recoveryKey().isEmpty());
        QVERIFY(!c.busy());
        Q_EMIT client.backupActionFinished(ackOp,
                                           QStringLiteral("ack_recovery_key"),
                                           true, QString(), QString());
        QVERIFY(c.recoveryKey().isEmpty());
        QVERIFY(!c.busy());
    }

    void dismissRecoveryKeyDoesNotAcknowledgeTheMarker()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("enable"),
                                           true, QStringLiteral("EsTx saved key"),
                                           QString());
        c.dismissRecoveryKey();
        QVERIFY(c.recoveryKey().isEmpty());
        QVERIFY2(c.notice().contains(QStringLiteral("cannot show"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.notice()));
        QCOMPARE(client.acknowledged, 0);
        QCOMPARE(client.ackCalls, 0);
    }

    void everyAcknowledgementFailureKeepsTheDisplayedKey_data()
    {
        QTest::addColumn<QString>("category");
        QTest::newRow("key changed") << QStringLiteral("key_changed");
        QTest::newRow("facts unavailable") << QStringLiteral("facts_unavailable");
        QTest::newRow("stale attempt") << QStringLiteral("stale_attempt");
        QTest::newRow("local storage") << QStringLiteral("local_storage");
    }

    void everyAcknowledgementFailureKeepsTheDisplayedKey()
    {
        QFETCH(QString, category);
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp,
                                      QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        const quint64 ackOp = client.lastOp;
        QVERIFY(c.busy());
        Q_EMIT client.backupActionFinished(ackOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(),
                                           category);
        QVERIFY(!c.busy());
        QCOMPARE(client.acknowledged, 0);
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(c.errorCategory(), category);
        QVERIFY(!c.error().isEmpty());
        QVERIFY(!c.error().contains(QStringLiteral("EsTx saved key")));
    }

    void everyRecoveryFailureHasItsOwnPlainText()
    {
        const QStringList categories = {
            QStringLiteral("recovery_key_wrong"),
            QStringLiteral("recovery_key_malformed"),
            QStringLiteral("no_secret_storage"),
            QStringLiteral("secret_storage_unsupported"),
            QStringLiteral("secret_storage_mismatch"),
            QStringLiteral("network"),
            QStringLiteral("server_refused"),
        };
        const QString fallback = BackupController::recoveryFailureText(
            QStringLiteral("failed"));
        QSet<QString> seen;
        for (const QString &category : categories) {
            const QString text = BackupController::recoveryFailureText(category);
            QVERIFY2(text != fallback, qPrintable(category));
            QVERIFY2(!text.contains(QStringLiteral("MAC"))
                         && !text.contains(QStringLiteral("SDK"))
                         && !text.contains(category),
                     qPrintable(text));
            seen.insert(text);
        }
        QCOMPARE(seen.size(), categories.size());
        QVERIFY(BackupController::recoveryFailureText(
                    QStringLiteral("recovery_key_wrong"))
                    .contains(QStringLiteral("does not unlock")));
        QCOMPARE(BackupController::recoveryFailureText(
                     QStringLiteral("something_new")), fallback);
    }

    void signOutRiskDoesNotSurviveLogout()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 0, 0);
        Q_EMIT client.loggedOut();
        QVERIFY(!c.progressAnswered());
        QCOMPARE(c.signOutKeyRisk(QStringLiteral("enabled"), 2, {})
                     .value("level").toString(), QStringLiteral("checking"));
    }

    void displayingInterruptedSetupDoesNotAcknowledgeTheMarker()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        QCOMPARE(client.acknowledged, 0);
        QCOMPARE(client.ackCalls, 0);
        QCOMPARE(c.errorCategory(), QStringLiteral("setup_interrupted"));
        QVERIFY(!c.error().isEmpty());
    }

    void repeatedInterruptedDisplayKeepsTheNoticeWithoutMutating()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        for (int i = 0; i < 3; ++i) {
            Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                               QString(),
                                               QStringLiteral("setup_interrupted"));
            QCOMPARE(c.errorCategory(), QStringLiteral("setup_interrupted"));
            QVERIFY(c.error().contains(QStringLiteral("interrupted")));
        }
        QCOMPARE(client.acknowledged, 0);
        QCOMPARE(client.ackCalls, 0);

        BackupController reopened;
        reopened.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        QCOMPARE(reopened.errorCategory(), QStringLiteral("setup_interrupted"));
        QCOMPARE(client.acknowledged, 0);
    }

    void unknownInterruptedSetupOffersNeutralRetryNotDestructiveReset()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        const QString text = c.error();
        QVERIFY2(text.contains(QStringLiteral("try"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("reset"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("Delete backup"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("show the"), Qt::CaseInsensitive),
                 qPrintable(text));
    }

    void partlyAppliedRecoveryReportsTheFactsItHas()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 12, 20, 0, true);
        QCOMPARE(c.backupState(), QStringLiteral("enabled"));
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("recovery_partly_applied"));
        const QString text = c.error();
        QVERIFY2(text.contains(QStringLiteral("12")), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("20")), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("partly"), Qt::CaseInsensitive)
                     || text.contains(QStringLiteral("part"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("nothing"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY(!text.contains(QStringLiteral("Restoring your keys")));
        QVERIFY(!text.contains(QStringLiteral("messages may now be readable")));
        QCOMPARE(client.acknowledged, 0);
    }

    void everyReconciliationStateHasHonestCopy()
    {
        const QStringList categories = {
            QStringLiteral("setup_interrupted"),
            QStringLiteral("unknown"),
            QStringLiteral("reconcile_required"),
            QStringLiteral("key_not_acknowledged"),
            QStringLiteral("recovery_partly_applied"),
        };
        for (const QString &category : categories) {
            FakeBackupClient client;
            BackupController c;
            c.setClient(&client);
            Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                               QString(), category);
            const QString text = c.error();
            QVERIFY2(!text.isEmpty(), qPrintable(category));
            QVERIFY2(!text.contains(QStringLiteral("nothing changed"),
                                    Qt::CaseInsensitive),
                     qPrintable(text));
            QVERIFY2(!text.contains(QStringLiteral("show the key"),
                                    Qt::CaseInsensitive),
                     qPrintable(text));
            QCOMPARE(client.acknowledged, 0);
            QCOMPARE(client.ackCalls, 0);
        }
    }

    void unknownReconciliationOffersANeutralRetry()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("unknown"));
        const QString text = c.error();
        QVERIFY2(text.contains(QStringLiteral("try again"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("reset"), Qt::CaseInsensitive),
                 qPrintable(text));
    }

    void noChangeAndReconciledClearTheNoticeAndKeepUntouchedErrors()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        for (const QString &clearing :
             { QStringLiteral("no_change"), QStringLiteral("reconciled") }) {
            Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                               QString(),
                                               QStringLiteral("setup_interrupted"));
            QVERIFY(!c.error().isEmpty());
            Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), true,
                                               QString(), clearing);
            QVERIFY(c.error().isEmpty());
            QCOMPARE(c.errorCategory(), QString());
            QCOMPARE(client.acknowledged, 0);
        }
    }

    void unacknowledgedNewKeySaysItCannotBeShownAgain()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("key_not_acknowledged"));
        const QString text = c.error();
        QVERIFY2(text.contains(QStringLiteral("cannot show"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("save"), Qt::CaseInsensitive),
                 qPrintable(text));
        QCOMPARE(client.acknowledged, 0);
    }

    void confirmedNewKeyAsksTheUserToSaveIt()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("enable"),
                                           true, QStringLiteral("EsTx saved key"),
                                           QString(), QStringLiteral("public-key-a"));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QVERIFY2(c.notice().contains(QStringLiteral("Save"), Qt::CaseInsensitive),
                 qPrintable(c.notice()));
        QVERIFY2(c.notice().contains(QStringLiteral("cannot show"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.notice()));
        QCOMPARE(client.acknowledged, 0);
    }

    void reconciledEventClearsTheInterruptedNotice()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        QVERIFY(!c.error().isEmpty());
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), true,
                                           QString(), QStringLiteral("reconciled"));
        QVERIFY(c.error().isEmpty());
        QCOMPARE(c.errorCategory(), QString());
        QCOMPARE(client.acknowledged, 0);
    }

    void explicitSavedAckReconcilesTheInterruptedNotice()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        QCOMPARE(client.acknowledged, 0);
        c.runAction(QStringLiteral("enable"));
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("enable"),
                                           true, QStringLiteral("EsTx saved key"),
                                           QString(), QStringLiteral("public-key-a"));
        c.acknowledgeSavedRecoveryKey();
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           true, QString(), QString());
        QVERIFY(c.error().isEmpty());
        QVERIFY(c.notice().isEmpty());
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(client.acknowledged, 0);
    }

    void failedSavedAckKeepsTheNoticeHonest()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("setup_interrupted"));
        c.runAction(QStringLiteral("enable"));
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("enable"),
                                           true, QStringLiteral("EsTx saved key"),
                                           QString(), QStringLiteral("public-key-a"));
        c.acknowledgeSavedRecoveryKey();
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(),
                                           QStringLiteral("local_storage"));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(c.errorCategory(), QStringLiteral("local_storage"));
        QVERIFY(!c.error().contains(QStringLiteral("EsTx saved key")));
        QCOMPARE(client.acknowledged, 0);
    }

    void unresolvedNoticeSurvivesActionsUntilReconciled()
    {
        const QStringList actions = {QStringLiteral("create_backup"),
                                     QStringLiteral("setup_cross_signing")};
        for (const QString &action : actions) {
            for (const bool ok : {false, true}) {
                FakeBackupClient client;
                BackupController c;
                c.setClient(&client);
                Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                                   QString(),
                                                   QStringLiteral("setup_interrupted"));
                const QString unresolved = c.error();
                c.runAction(action);
                QVERIFY(c.busy());
                QCOMPARE(c.notice(), unresolved);
                Q_EMIT client.backupActionFinished(client.lastOp, action, ok,
                                                   QString(), QStringLiteral("forbidden"));
                QVERIFY(!c.busy());
                QCOMPARE(c.notice(), unresolved);
                const QString actionError = c.error();
                Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), true,
                                                   QString(), QStringLiteral("reconciled"));
                QVERIFY(c.notice().isEmpty());
                QCOMPARE(c.error(), actionError);
                QCOMPARE(client.acknowledged, 0);
                QCOMPARE(client.ackCalls, 0);
            }
        }
    }

    void aReconciliationDuringAnActionCannotEraseThePendingNotice()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(), QStringLiteral("setup_interrupted"));
        const QString unresolved = c.error();
        c.runAction(QStringLiteral("create_backup"));
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), true,
                                           QString(), QStringLiteral("reconciled"));
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("create_backup"),
                                           false, QString(), QStringLiteral("forbidden"));
        QCOMPARE(c.errorCategory(), QStringLiteral("forbidden"));
        QCOMPARE(c.notice(), unresolved);
    }

    void aReconciledResultWhileBusyDiscardsTheQueuedNotice()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("create_backup"));
        QVERIFY(c.busy());
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(), QStringLiteral("setup_interrupted"));
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), true,
                                           QString(), QStringLiteral("reconciled"));
        Q_EMIT client.backupActionFinished(client.lastOp, QStringLiteral("create_backup"),
                                           false, QString(), QStringLiteral("forbidden"));
        QVERIFY(!c.busy());
        QVERIFY(c.notice().isEmpty());
        QVERIFY2(!c.error().contains(QStringLiteral("interrupted"),
                                     Qt::CaseInsensitive),
                 qPrintable(c.error()));
    }

    void successfulSavedAckDiscardsQueuedUnresolvedNotice()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp, QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(), QStringLiteral("setup_interrupted"));
        QVERIFY(c.busy());
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           true, QString(), QString());
        QVERIFY(c.error().isEmpty());
        QVERIFY(c.notice().isEmpty());
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(client.ackCalls, 1);
        QCOMPARE(client.acknowledged, 0);
    }

    void clientSwitchClearsTheProgressUsedByReconciliation()
    {
        FakeBackupClient first;
        FakeBackupClient second;
        BackupController c;
        c.setClient(&first);
        Q_EMIT first.backupProgress(QStringLiteral("enabled"),
                                    QStringLiteral("done"), 12, 20, 0, true);
        QVERIFY(c.progressAnswered());
        QVERIFY(c.progressCountsObserved());
        c.setClient(&second);
        QVERIFY(!c.progressAnswered());
        QVERIFY(!c.progressCountsObserved());
        QCOMPARE(c.backedUp(), qint64(0));
        QCOMPARE(c.total(), qint64(0));
        QVERIFY(c.backupState().isEmpty());
        Q_EMIT first.backupProgress(QStringLiteral("enabled"),
                                    QStringLiteral("done"), 12, 20, 0);
        QVERIFY(!c.progressAnswered());
        Q_EMIT second.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("recovery_partly_applied"));
        QVERIFY(c.error().contains(QStringLiteral("could not read")));
        QVERIFY(!c.error().contains(QStringLiteral("12 of 20")));
    }

    void unacknowledgedVisibleKeyKeepsTheSaveGuidance()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp, QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(), QStringLiteral("key_not_acknowledged"));
        QVERIFY(c.error().contains(QStringLiteral("Save this recovery key now")));
        QVERIFY(!c.error().contains(QStringLiteral("set up recovery again")));
        QCOMPARE(c.recoveryKey(), QStringLiteral("EsTx saved key"));
        QCOMPARE(client.acknowledged, 0);
        c.dismissRecoveryKey();
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(c.errorCategory(), QStringLiteral("key_not_acknowledged"));
        QVERIFY(!c.error().contains(QStringLiteral("Save this recovery key now")));
        QVERIFY(c.error().contains(QStringLiteral("has not been confirmed saved")));
        QVERIFY(c.error().contains(QStringLiteral("cannot show")));
        QCOMPARE(client.ackCalls, 0);

        c.runAction(QStringLiteral("enable"));
        QVERIFY(showRecoveryKeyWithId(client, client.lastOp, QStringLiteral("enable"),
                                      QStringLiteral("EsTx saved key"),
                                      QStringLiteral("public-key-a")));
        c.acknowledgeSavedRecoveryKey();
        Q_EMIT client.backupActionFinished(client.lastOp,
                                           QStringLiteral("ack_recovery_key"),
                                           false, QString(), QStringLiteral("local_storage"));
        QCOMPARE(c.errorCategory(), QStringLiteral("local_storage"));
        const QString unrelatedError = c.error();
        c.dismissRecoveryKey();
        QVERIFY(c.recoveryKey().isEmpty());
        QCOMPARE(c.errorCategory(), QStringLiteral("local_storage"));
        QCOMPARE(c.error(), unrelatedError);
        QCOMPARE(client.ackCalls, 1);
        QCOMPARE(client.acknowledged, 0);
    }

    void partlyAppliedNoticeUpdatesWhenProgressArrives()
    {
        FakeBackupClient client;
        BackupController c;
        c.setClient(&client);
        Q_EMIT client.backupActionFinished(0, QStringLiteral("enable"), false,
                                           QString(),
                                           QStringLiteral("recovery_partly_applied"));
        QVERIFY(c.error().contains(QStringLiteral("could not read")));
        QSignalSpy changed(&c, &BackupController::stateChanged);
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 12, 20, 0, false);
        QVERIFY(c.error().contains(QStringLiteral("could not read")));
        QVERIFY(!c.error().contains(QStringLiteral("12 of 20")));
        Q_EMIT client.backupProgress(QStringLiteral("enabled"),
                                     QStringLiteral("done"), 12, 20, 0, true);
        QVERIFY(changed.count() > 0);
        QVERIFY(c.error().contains(QStringLiteral("12 of 20")));
        QVERIFY(!c.error().contains(QStringLiteral("could not read")));
    }
};

QTEST_MAIN(BackupControllerTest)
#include "BackupControllerTest.moc"
