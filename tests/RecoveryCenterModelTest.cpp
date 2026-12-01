#include "crypto/BackupController.h"
#include "crypto/CryptoBootstrapModel.h"
#include "crypto/CryptoHealthModel.h"
#include "crypto/RecoveryCenterModel.h"
#include "matrix/MockMatrixClient.h"

#include <QMetaProperty>
#include <QtTest/QtTest>

namespace {

const char *const kIssueId = "issueId";
const char *const kSeverity = "severity";
const char *const kKnowledge = "knowledge";
const char *const kLabel = "label";
const char *const kExplanation = "explanation";
const char *const kActionId = "actionId";

QVariantMap readySnapshot()
{
    QVariantMap snapshot;
    snapshot.insert(QStringLiteral("device_id"), QStringLiteral("LIGHTDEV1"));
    snapshot.insert(QStringLiteral("device_verified"), false);
    snapshot.insert(QStringLiteral("device_cross_signed"), true);
    snapshot.insert(QStringLiteral("own_identity_available"), true);
    snapshot.insert(QStringLiteral("own_identity_verified"), true);
    snapshot.insert(QStringLiteral("has_master"), true);
    snapshot.insert(QStringLiteral("has_self_signing"), true);
    snapshot.insert(QStringLiteral("has_user_signing"), true);
    snapshot.insert(QStringLiteral("backup_exists_on_server"), true);
    snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("enabled"));
    snapshot.insert(QStringLiteral("recovery_state"), QStringLiteral("enabled"));
    snapshot.insert(QStringLiteral("secret_storage_enabled"), true);
    return snapshot;
}

class FakeBackupClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool isLoggedIn() const override { return !userId.isEmpty(); }
    QString currentUserId() const override { return userId; }
    quint64 pendingSavedRecoveryKey() const override
    { return pendingKeys.value(userId); }
    bool acknowledgeSavedRecoveryKey(quint64 attempt) override
    {
        ++savedKeyAcknowledgements;
        if (!acceptAcknowledgement || attempt == 0 || attempt != pendingSavedRecoveryKey())
            return false;
        pendingKeys.remove(userId);
        return true;
    }

    void finishKeySetup(const QString &key)
    {
        pendingKeys.insert(userId, lastOp);
        Q_EMIT backupActionFinished(lastOp, QStringLiteral("enable"), true,
                                     key, QString(), lastOp);
    }

    void retireSession()
    {
        userId.clear();
        Q_EMIT loggedOut();
    }

    void enterSession(const QString &account)
    {
        userId = account;
        Q_EMIT loginSucceeded(userId);
    }

    quint64 backupAction(const QString &action) override
    {
        Q_UNUSED(action);
        ++backupActions;
        lastOp = ++op;
        return lastOp;
    }

    quint64 crossSigningAction(const QString &action, const QString &recoveryKey,
                               bool replaceRecoveryKeyConfirmed) override
    {
        Q_UNUSED(action);
        Q_UNUSED(recoveryKey);
        Q_UNUSED(replaceRecoveryKeyConfirmed);
        ++crossSigningActions;
        lastOp = ++op;
        return lastOp;
    }

    quint64 requestBackupProgress() override
    {
        ++progressRequests;
        lastProgressId = ++op;
        return lastProgressId;
    }

    void acknowledgeInterruptedSetup() override { ++acknowledged; }

    int backupActions = 0;
    int crossSigningActions = 0;
    int progressRequests = 0;
    int acknowledged = 0;
    int savedKeyAcknowledgements = 0;
    bool acceptAcknowledgement = true;
    QString userId = QStringLiteral("alice:example.org");
    QHash<QString, quint64> pendingKeys;
    quint64 op = 0;
    quint64 lastOp = 0;
    quint64 lastProgressId = 0;
};

struct Fixture {
    CryptoHealthModel health;
    CryptoBootstrapModel bootstrap;
    BackupController backup;
    FakeBackupClient client;
    RecoveryCenterModel model;

    Fixture()
    {
        backup.setClient(&client);
        health.setSupported(true);
        model.setSources(&health, &bootstrap, &backup);
        model.setAccountUserId(client.currentUserId());
        model.setRefreshTimeoutMsForTest(10);
    }

    void apply(const QVariantMap &snapshot)
    {
        health.applySnapshot(snapshot, health.generation());
    }

    void deliverProgress(const QString &backupState, const QString &uploadState,
                         qint64 backedUp, qint64 total)
    {
        Q_EMIT client.backupProgress(backupState, uploadState, backedUp, total,
                                     client.lastProgressId);
    }
};

QVariantMap rowFor(const RecoveryCenterModel &model, const QString &issueId)
{
    for (int i = 0; i < model.rowCount(); ++i) {
        const QModelIndex idx = model.index(i, 0);
        if (model.data(idx, RecoveryCenterModel::IssueIdRole).toString()
            == issueId) {
            QVariantMap row;
            row.insert(QString::fromLatin1(kIssueId),
                       model.data(idx, RecoveryCenterModel::IssueIdRole));
            row.insert(QString::fromLatin1(kSeverity),
                       model.data(idx, RecoveryCenterModel::SeverityRole));
            row.insert(QString::fromLatin1(kKnowledge),
                       model.data(idx, RecoveryCenterModel::KnowledgeRole));
            row.insert(QString::fromLatin1(kLabel),
                       model.data(idx, RecoveryCenterModel::LabelRole));
            row.insert(QString::fromLatin1(kExplanation),
                       model.data(idx, RecoveryCenterModel::ExplanationRole));
            row.insert(QString::fromLatin1(kActionId),
                       model.data(idx, RecoveryCenterModel::ActionIdRole));
            return row;
        }
    }
    return {};
}

QStringList issueIds(const RecoveryCenterModel &model)
{
    QStringList ids;
    for (int i = 0; i < model.rowCount(); ++i) {
        ids << model.data(model.index(i, 0),
                          RecoveryCenterModel::IssueIdRole).toString();
    }
    return ids;
}

QStringList actionIds(const RecoveryCenterModel &model)
{
    QStringList ids;
    for (int i = 0; i < model.rowCount(); ++i) {
        ids << model.data(model.index(i, 0),
                          RecoveryCenterModel::ActionIdRole).toString();
    }
    return ids;
}

}

class RecoveryCenterModelTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void unsupportedBackendIsNotAFunctionalControl()
    {
        CryptoHealthModel health;
        CryptoBootstrapModel bootstrap;
        BackupController backup;
        FakeBackupClient client;
        backup.setClient(&client);
        RecoveryCenterModel model;
        model.setSources(&health, &bootstrap, &backup);

        model.refresh();

        const QVariantMap row = rowFor(model, QStringLiteral("unsupported"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unsupported"));
        QVERIFY(row.value(QString::fromLatin1(kActionId)).toString().isEmpty());
    }

    void pendingHealthReportsChecking()
    {
        Fixture f;
        f.model.refresh();

        const QVariantMap row = rowFor(f.model, QStringLiteral("checking"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("checking"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("refresh"));
    }

    void failedHealthIsUnknownAndRefreshable()
    {
        Fixture f;
        f.health.setError(true);

        const QVariantMap row = rowFor(f.model, QStringLiteral("checkFailed"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("refresh"));
        QCOMPARE(row.value(QString::fromLatin1(kSeverity)).toString(),
                 QStringLiteral("warning"));
    }

    void unverifiedDeviceOffersVerification()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        f.apply(snapshot);

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("deviceUnverified"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openVerification"));
        QVERIFY(!row.value(QString::fromLatin1(kExplanation)).toString().isEmpty());
    }

    void absentAndUnknownBackupAreDistinctRows()
    {
        Fixture absent;
        QVariantMap noBackup = readySnapshot();
        noBackup.insert(QStringLiteral("backup_exists_on_server"), false);
        noBackup.insert(QStringLiteral("backup_state"),
                        QStringLiteral("unknown"));
        absent.apply(noBackup);

        const QVariantMap absentRow =
            rowFor(absent.model, QStringLiteral("backupAbsent"));
        QCOMPARE(absentRow.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(absentRow.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupSetup"));
        QVERIFY(issueIds(absent.model).contains(QStringLiteral("backupAbsent")));
        QVERIFY(!issueIds(absent.model).contains(QStringLiteral("backupUnknown")));

        Fixture unknown;
        QVariantMap missing = readySnapshot();
        missing.remove(QStringLiteral("backup_exists_on_server"));
        unknown.apply(missing);

        const QVariantMap unknownRow =
            rowFor(unknown.model, QStringLiteral("backupUnknown"));
        QCOMPARE(unknownRow.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
        QCOMPARE(unknownRow.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("refresh"));
        QVERIFY(issueIds(unknown.model).contains(QStringLiteral("backupUnknown")));
        QVERIFY(!issueIds(unknown.model).contains(QStringLiteral("backupAbsent")));
    }

    void unusableBackupPointsAtTheRecoveryKey()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("backup_state"),
                        QStringLiteral("unknown"));
        f.apply(snapshot);

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("backupUnusable"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openRecoveryKeyEntry"));
    }

    void usableBackupWaitsForTheObservedProgress()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.model.refresh();
        QVERIFY(f.client.lastProgressId != 0);
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("backupUsable"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupProgress"));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("uploadPending")));
    }

    void pendingUploadKeepsTheUsabilityAndProgressDimensionsApart()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"),
                          QStringLiteral("uploading"), 3, 10);

        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUsable")));
        const QVariantMap row =
            rowFor(f.model, QStringLiteral("uploadPending"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kSeverity)).toString(),
                 QStringLiteral("warning"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupProgress"));
        QVERIFY(row.value(QString::fromLatin1(kExplanation)).toString()
                    .contains(QStringLiteral("3")));
        QVERIFY(row.value(QString::fromLatin1(kExplanation)).toString()
                    .contains(QStringLiteral("10")));
    }

    void incompleteSetupAndCredentialsStaySeparateFromBackupState()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("recovery_state"),
                        QStringLiteral("incomplete"));
        f.apply(snapshot);
        f.model.setCredentialsUnavailable(true);

        QVERIFY(issueIds(f.model).contains(QStringLiteral("setupIncomplete")));
        const QVariantMap credentials =
            rowFor(f.model, QStringLiteral("credentialsUnavailable"));
        QCOMPARE(credentials.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(credentials.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openCredentialHelp"));
    }

    void verifiedDeviceAndUnknownBackupKeepBothDimensions()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), true);
        snapshot.remove(QStringLiteral("backup_exists_on_server"));
        f.apply(snapshot);

        QCOMPARE(f.model.rowCount(), 2);
        QVERIFY(issueIds(f.model).contains(QStringLiteral("deviceVerified")));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUnknown")));
    }

    void generationChangeMidRefreshDropsTheOldRows()
    {
        Fixture f;
        f.apply(readySnapshot());
        QVERIFY(f.model.rowCount() > 0);
        const quint64 oldGeneration = f.health.generation();
        f.model.refresh();
        const quint64 progressId = f.client.lastProgressId;
        QVERIFY(f.model.refreshing());

        f.health.resetForNewGeneration();
        f.health.applySnapshot(readySnapshot(), oldGeneration);
        Q_EMIT f.client.backupProgress(QStringLiteral("enabled"),
                                       QStringLiteral("done"), 10, 10,
                                       progressId);

        QCOMPARE(f.model.rowCount(), 0);
        QVERIFY(!f.model.refreshing());
    }

    void accountSwitchClearsRowsAndStaleProgress()
    {
        Fixture f;
        f.model.setAccountUserId(QStringLiteral("alice:example.org"));
        f.apply(readySnapshot());
        QVERIFY(f.model.rowCount() > 0);
        f.model.refresh();
        const quint64 progressId = f.client.lastProgressId;

        f.model.setAccountUserId(QStringLiteral("bob:example.org"));
        QCOMPARE(f.model.accountUserId(), QStringLiteral("bob:example.org"));
        QCOMPARE(f.model.rowCount(), 0);
        QVERIFY(!f.model.refreshing());

        Q_EMIT f.client.backupProgress(QStringLiteral("enabled"),
                                       QStringLiteral("done"), 10, 10,
                                       progressId);
        QCOMPARE(f.model.rowCount(), 0);
    }

    void refreshCoalescesWhileOneRequestIsPending()
    {
        Fixture f;
        f.apply(readySnapshot());
        int healthRefreshes = 0;
        f.model.setHealthRefresh([&healthRefreshes] { ++healthRefreshes; });

        f.model.refresh();
        f.model.refresh();

        QCOMPARE(f.client.progressRequests, 1);
        QCOMPARE(healthRefreshes, 1);
        QVERIFY(f.model.refreshing());

        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);
        QVERIFY(!f.model.refreshing());
    }

    void failedProgressRequestIsUnknownNotUsable()
    {
        Fixture f;
        f.model.setRefreshTimeoutMsForTest(5);
        f.apply(readySnapshot());
        f.model.refresh();
        QVERIFY(f.model.refreshing());

        QTRY_VERIFY_WITH_TIMEOUT(!f.model.refreshing(), 1000);

        const QVariantMap row = rowFor(f.model, QStringLiteral("checkFailed"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("backupUsable")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("uploadPending")));
    }

    void unknownUploadStateDoesNotClaimUsable()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"),
                          QStringLiteral("unknown"), 0, 0);

        QVERIFY(!issueIds(f.model).contains(QStringLiteral("backupUsable")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("uploadPending")));
        const QVariantMap row = rowFor(f.model, QStringLiteral("checkFailed"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
    }

    void errorUploadStateDoesNotClaimUsable()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"),
                          QStringLiteral("error"), 0, 0);

        QVERIFY(!issueIds(f.model).contains(QStringLiteral("backupUsable")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("uploadPending")));
        const QVariantMap row = rowFor(f.model, QStringLiteral("checkFailed"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
    }

    void pendingKeysWithErrorUploadStayUploading()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"),
                          QStringLiteral("error"), 5, 10);

        QVERIFY(issueIds(f.model).contains(QStringLiteral("uploadPending")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("backupUsable")));
        const QVariantMap row = rowFor(f.model, QStringLiteral("checkFailed"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
    }

    void checkingOnlyWhileProgressIsOutstanding()
    {
        Fixture f;
        f.apply(readySnapshot());

        QVERIFY(!issueIds(f.model).contains(QStringLiteral("checking")));
        QCOMPARE(rowFor(f.model, QStringLiteral("checkFailed"))
                     .value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));

        f.model.refresh();
        QVERIFY(issueIds(f.model).contains(QStringLiteral("checking")));

        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("checking")));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUsable")));
    }

    void lateProgressReplyReplacesStaleCheckFailed()
    {
        Fixture f;
        f.model.setRefreshTimeoutMsForTest(5);
        f.apply(readySnapshot());
        f.model.refresh();
        QTRY_VERIFY_WITH_TIMEOUT(!f.model.refreshing(), 1000);

        QVERIFY(issueIds(f.model).contains(QStringLiteral("checkFailed")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("backupUsable")));

        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);

        QVERIFY(!issueIds(f.model).contains(QStringLiteral("checkFailed")));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUsable")));
    }

    void disabledOrUnknownReplyWithPendingCountersStaysUnknown()
    {
        for (const QString &state : { QStringLiteral("disabled"),
                                      QStringLiteral("unknown") }) {
            Fixture f;
            f.apply(readySnapshot());
            f.model.refresh();
            f.deliverProgress(state, QStringLiteral("uploading"), 3, 10);

            QVERIFY2(!issueIds(f.model).contains(
                         QStringLiteral("uploadPending")),
                     qPrintable(state));
            QVERIFY2(!issueIds(f.model).contains(
                         QStringLiteral("backupUsable")),
                     qPrintable(state));
            QCOMPARE(rowFor(f.model, QStringLiteral("checkFailed"))
                         .value(QString::fromLatin1(kKnowledge)).toString(),
                     QStringLiteral("unknown"));
        }
    }

    void enabledOutstandingKeysKeepProgressWhenLocalBackupIsUnusable()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("backup_state"),
                        QStringLiteral("unknown"));
        f.apply(snapshot);
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"),
                          QStringLiteral("uploading"), 3, 10);

        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUnusable")));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("uploadPending")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("backupUsable")));
    }

    void interruptedSetupWithRecoveryEnabledIsKeyNotAcknowledged()
    {
        Fixture f;
        f.apply(readySnapshot());
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));

        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("keyNotAcknowledged"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kSeverity)).toString(),
                 QStringLiteral("warning"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupSetup"));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("setupIncomplete")));
        QVERIFY(row.value(QString::fromLatin1(kLabel)).toString()
                    .contains(QStringLiteral("saved")));
        QVERIFY(row.value(QString::fromLatin1(kExplanation)).toString()
                    .contains(QStringLiteral("cannot confirm")));
    }

    void interruptedSetupWithRecoveryNotSetUpIsIncomplete()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("recovery_state"),
                        QStringLiteral("disabled"));
        f.apply(snapshot);

        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("setupIncomplete"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupSetup"));
        QVERIFY(row.value(QString::fromLatin1(kExplanation)).toString()
                    .contains(QStringLiteral("interrupted")));
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));
    }

    void interruptedSetupWithUnknownRecoveryStateStaysUnknown()
    {
        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("recovery_state"),
                        QStringLiteral("unknown"));
        f.apply(snapshot);

        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("setupStateUnknown"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("refresh"));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("setupIncomplete")));
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));
    }

    void interruptedSetupWithUnreadableHealthStaysUnknown()
    {
        Fixture f;
        f.health.setError(true);

        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("setupStateUnknown"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("unknown"));
        QCOMPARE(row.value(QString::fromLatin1(kSeverity)).toString(),
                 QStringLiteral("warning"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("refresh"));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("checkFailed")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("setupIncomplete")));
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));
    }

    void successfulSetupKeepsTheWarningUntilTheKeyIsSaved()
    {
        Fixture f;
        f.apply(readySnapshot());
        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));
        QVERIFY(issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));

        f.backup.runAction(QStringLiteral("enable"));
        f.client.finishKeySetup(QStringLiteral("NEW-RECOVERY-KEY"));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);
        QCOMPARE(f.backup.recoveryKey(), QStringLiteral("NEW-RECOVERY-KEY"));
        QVERIFY(issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));

        f.backup.acknowledgeSavedRecoveryKey();
        QVERIFY(f.backup.recoveryKey().isEmpty());
        QCOMPARE(f.client.savedKeyAcknowledgements, 1);
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);

        QVERIFY(!issueIds(f.model).contains(QStringLiteral("setupIncomplete")));
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("setupStateUnknown")));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUsable")));
    }

    void aFreshlyDisplayedKeyAppearsImmediatelyAndWhenRefreshed()
    {
        Fixture f;
        f.apply(readySnapshot());
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));

        f.backup.runAction(QStringLiteral("enable"));
        f.client.finishKeySetup(QStringLiteral("NEW-RECOVERY-KEY"));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        f.model.refresh();

        const QVariantMap row =
            rowFor(f.model, QStringLiteral("keyNotAcknowledged"));
        QCOMPARE(row.value(QString::fromLatin1(kKnowledge)).toString(),
                 QStringLiteral("known"));
        QCOMPARE(row.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupSetup"));
        QVERIFY(row.value(QString::fromLatin1(kExplanation)).toString()
                    .contains(QStringLiteral("confirm")));
        QVERIFY(!row.value(QString::fromLatin1(kExplanation)).toString()
                     .contains(QStringLiteral("NEW-RECOVERY-KEY")));
        QCOMPARE(f.client.acknowledged, 0);
    }

    void dismissedKeyRemainsPendingWhenTheCenterIsReopened()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.backup.runAction(QStringLiteral("enable"));
        f.client.finishKeySetup(QStringLiteral("TEST-RECOVERY-KEY"));
        f.backup.dismissRecoveryKey();
        QVERIFY(f.backup.recoveryKey().isEmpty());
        QCOMPARE(f.client.savedKeyAcknowledgements, 0);
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("setupIncomplete")));
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("setupStateUnknown")));

        const int progressRequests = f.client.progressRequests;
        RecoveryCenterModel reopened;
        reopened.setSources(&f.health, &f.bootstrap, &f.backup);
        reopened.setAccountUserId(f.client.currentUserId());
        QCOMPARE(f.client.progressRequests, progressRequests);
        QCOMPARE(f.client.backupActions, 1);
        QCOMPARE(f.client.crossSigningActions, 0);
        reopened.refresh();
        const QVariantMap pending = rowFor(reopened, QStringLiteral("keyNotAcknowledged"));
        QCOMPARE(pending.value(QString::fromLatin1(kActionId)).toString(),
                 QStringLiteral("openBackupSetup"));
        QCOMPARE(pending.value(QString::fromLatin1(kSeverity)).toString(),
                 QStringLiteral("warning"));
        QVERIFY(pending.value(QString::fromLatin1(kExplanation)).toString()
                    .contains(QStringLiteral("not recorded")));
        for (auto it = pending.cbegin(); it != pending.cend(); ++it)
            QVERIFY(!it.value().toString().contains(QStringLiteral("TEST-RECOVERY-KEY")));
        QCOMPARE(f.client.savedKeyAcknowledgements, 0);

        f.client.acceptAcknowledgement = false;
        f.backup.acknowledgeSavedRecoveryKey();
        QCOMPARE(f.client.savedKeyAcknowledgements, 1);
        QVERIFY(f.backup.recoveryKey().isEmpty());
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        QVERIFY(issueIds(reopened).contains(QStringLiteral("keyNotAcknowledged")));
        f.apply(readySnapshot());
        QVERIFY(issueIds(reopened).contains(QStringLiteral("keyNotAcknowledged")));

        f.client.acceptAcknowledgement = true;
        f.backup.acknowledgeSavedRecoveryKey();
        QCOMPARE(f.client.savedKeyAcknowledgements, 2);
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        QVERIFY(!issueIds(reopened).contains(QStringLiteral("keyNotAcknowledged")));
        QCOMPARE(f.client.pendingSavedRecoveryKey(), quint64(0));
    }

    void pendingKeyIsReadAgainOnlyForTheNewAccountGeneration()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.backup.runAction(QStringLiteral("enable"));
        f.client.finishKeySetup(QStringLiteral("TEST-RECOVERY-KEY"));
        f.backup.dismissRecoveryKey();
        const quint64 retiredGeneration = f.health.generation();
        const quint64 retiredOp = f.client.lastOp;
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));

        f.health.resetForNewGeneration();
        f.health.applySnapshot(readySnapshot(), retiredGeneration);
        Q_EMIT f.backup.stateChanged();
        QCOMPARE(f.model.rowCount(), 0);
        f.apply(readySnapshot());
        QCOMPARE(f.model.rowCount(), 0);

        f.client.retireSession();
        QVERIFY(!f.backup.savedRecoveryKeyPending());
        f.client.enterSession(QStringLiteral("alice:example.org"));
        f.apply(readySnapshot());
        QVERIFY(f.backup.recoveryKey().isEmpty());
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        Q_EMIT f.client.backupActionFinished(retiredOp, QStringLiteral("enable"),
                                             true, QStringLiteral("STALE-KEY"), QString(), retiredOp);
        QVERIFY(f.backup.recoveryKey().isEmpty());
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));

        f.backup.acknowledgeSavedRecoveryKey();
        QCOMPARE(f.client.savedKeyAcknowledgements, 1);
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
    }

    void oldBackupStateCannotRestoreRowsAfterAnAccountSwitch()
    {
        Fixture f;
        f.model.setAccountUserId(QStringLiteral("alice:example.org"));
        f.apply(readySnapshot());
        f.backup.runAction(QStringLiteral("enable"));
        f.client.finishKeySetup(QStringLiteral("ALICE-RECOVERY-KEY"));
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);
        QVERIFY(issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));

        f.model.setAccountUserId(QStringLiteral("bob:example.org"));
        QCOMPARE(f.model.rowCount(), 0);
        Q_EMIT f.backup.stateChanged();
        QCOMPARE(f.model.rowCount(), 0);
        f.model.refresh();
        f.apply(readySnapshot());
        QCOMPARE(f.model.rowCount(), 0);

        f.backup.dismissRecoveryKey();
        Q_EMIT f.backup.stateChanged();
        QCOMPARE(f.model.rowCount(), 0);
        f.client.retireSession();
        f.client.enterSession(QStringLiteral("bob:example.org"));
        QCOMPARE(f.model.rowCount(), 0);
        f.health.resetForNewGeneration();
        f.model.resetForAccount(QStringLiteral("bob:example.org"));
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);
        QCOMPARE(f.model.accountUserId(), QStringLiteral("bob:example.org"));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("backupUsable")));
        QVERIFY(!issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));
        f.backup.runAction(QStringLiteral("enable"));
        f.client.finishKeySetup(QStringLiteral("BOB-RECOVERY-KEY"));
        QVERIFY(issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        f.backup.acknowledgeSavedRecoveryKey();
        QVERIFY(!issueIds(f.model).contains(QStringLiteral("keyNotAcknowledged")));
        QVERIFY(f.client.pendingKeys.contains(QStringLiteral("alice:example.org")));
        QVERIFY(!f.client.pendingKeys.contains(QStringLiteral("bob:example.org")));
    }

    void switchingAccountsDropsTheSetupFact()
    {
        Fixture f;
        f.model.setAccountUserId(QStringLiteral("alice:example.org"));
        f.apply(readySnapshot());
        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));
        QVERIFY(issueIds(f.model).contains(
            QStringLiteral("keyNotAcknowledged")));

        f.model.setAccountUserId(QStringLiteral("bob:example.org"));
        QCOMPARE(f.model.rowCount(), 0);
        QCOMPARE(f.model.accountUserId(), QStringLiteral("bob:example.org"));
    }

    void constructingAndReadingTheViewMutatesNothing()
    {
        Fixture f;
        f.model.setAccountUserId(QStringLiteral("alice:example.org"));
        f.apply(readySnapshot());
        const QString account = f.model.accountUserId();
        const quint64 generation = f.model.generation();

        for (int i = 0; i < f.model.rowCount(); ++i) {
            const QModelIndex idx = f.model.index(i, 0);
            for (int role = RecoveryCenterModel::IssueIdRole;
                 role <= RecoveryCenterModel::ObservedAtRole; ++role) {
                f.model.data(idx, role);
            }
        }

        QCOMPARE(f.client.backupActions, 0);
        QCOMPARE(f.client.crossSigningActions, 0);
        QCOMPARE(f.client.acknowledged, 0);
        QCOMPARE(f.client.savedKeyAcknowledgements, 0);
        QCOMPARE(f.client.progressRequests, 0);
        QCOMPARE(f.model.accountUserId(), account);
        QCOMPARE(f.model.generation(), generation);
    }

    void everyActionIdComesFromTheFixedAllowlist()
    {
        const QStringList allowed = {
            QStringLiteral("openVerification"),
            QStringLiteral("openRecoveryKeyEntry"),
            QStringLiteral("openBackupSetup"),
            QStringLiteral("openBackupProgress"),
            QStringLiteral("openCredentialHelp"),
            QStringLiteral("refresh"),
            QString(),
        };

        Fixture f;
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"),
                        QStringLiteral("unknown"));
        snapshot.insert(QStringLiteral("recovery_state"),
                        QStringLiteral("incomplete"));
        f.apply(snapshot);
        f.model.setCredentialsUnavailable(true);
        f.health.setError(false);
        Q_EMIT f.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));
        for (const QString &action : actionIds(f.model))
            QVERIFY2(allowed.contains(action), qPrintable(action));

        Fixture interrupted;
        interrupted.apply(readySnapshot());
        Q_EMIT interrupted.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));
        QVERIFY(issueIds(interrupted.model).contains(
            QStringLiteral("keyNotAcknowledged")));
        for (const QString &action : actionIds(interrupted.model))
            QVERIFY2(allowed.contains(action), qPrintable(action));
    }

    void readingAndRefreshingNeverMutatesBackupState()
    {
        Fixture f;
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);

        for (int i = 0; i < f.model.rowCount(); ++i) {
            const QModelIndex idx = f.model.index(i, 0);
            for (int role = RecoveryCenterModel::IssueIdRole;
                 role <= RecoveryCenterModel::ObservedAtRole; ++role) {
                f.model.data(idx, role);
            }
        }
        f.model.setCredentialsUnavailable(true);

        QCOMPARE(f.client.backupActions, 0);
        QCOMPARE(f.client.crossSigningActions, 0);
        QCOMPARE(f.client.acknowledged, 0);
    }

    void modelShapeCannotCarryASecret()
    {
        const QString secret = QStringLiteral("SECRET-RECOVERY-KEY-0123456789");
        Fixture f;
        f.backup.runAction(QStringLiteral("enable"));
        QCOMPARE(f.client.backupActions, 1);
        f.client.finishKeySetup(secret);
        QCOMPARE(f.backup.recoveryKey(), secret);
        f.apply(readySnapshot());
        f.model.refresh();
        f.deliverProgress(QStringLiteral("enabled"), QStringLiteral("done"),
                          10, 10);

        const QMetaObject *meta = &RecoveryCenterModel::staticMetaObject;
        for (int i = 0; i < meta->propertyCount(); ++i) {
            const QByteArray name = meta->property(i).name();
            QVERIFY2(!name.contains("key") && !name.contains("token")
                         && !name.contains("path") && !name.contains("secret"),
                     name.constData());
        }
        const QHash<int, QByteArray> roles = f.model.roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it) {
            QVERIFY2(!it.value().contains("key")
                         && !it.value().contains("token")
                         && !it.value().contains("path")
                         && !it.value().contains("secret"),
                     it.value().constData());
        }
        for (int i = 0; i < f.model.rowCount(); ++i) {
            const QModelIndex idx = f.model.index(i, 0);
            for (auto it = roles.cbegin(); it != roles.cend(); ++it) {
                const QVariant value = f.model.data(idx, it.key());
                QVERIFY(value.toString() != secret);
            }
        }
    }
};

QTEST_MAIN(RecoveryCenterModelTest)
#include "RecoveryCenterModelTest.moc"
