#include "smoke/RestoreRehearsalReport.h"

#include <QtTest/QtTest>

class RestoreRehearsalReportTest : public QObject
{
    Q_OBJECT

private slots:
    void exercisedOnlyAfterUnreadableFixture()
    {
        RestoreRehearsalReport report;
        report.setBeforeRecovery(true, false);
        report.setRecoveryOutcome(true, true, true, true, true, true);
        report.setCleanup(false, false, false, false);

        QCOMPARE(report.restoreResultType(),
                 QStringLiteral("freshDeviceRestoreExercised"));
        QCOMPARE(report.cleanupResultType(),
                 QStringLiteral("cleanupNotAttempted"));
        QVERIFY(report.evidenceLine().contains(
            QStringLiteral("before_marker_decrypted=no")));
        QVERIFY(report.evidenceLine().contains(
            QStringLiteral("attachment_media_bytes=yes")));
    }

    void readableBeforeRecoveryIsNotARestore()
    {
        RestoreRehearsalReport report;
        report.setBeforeRecovery(true, true);
        report.setRecoveryOutcome(true, true, true, true, true, true);

        QCOMPARE(report.restoreResultType(),
                 QStringLiteral("freshDeviceRestoreNotExercised"));
    }

    void missingBackupIsNotARestore()
    {
        RestoreRehearsalReport report;
        report.setBeforeRecovery(true, false);
        report.setRecoveryOutcome(false, false, false, false, false, false);
        report.setFailure(RestoreRehearsalReport::Failure::MissingBackup);

        QCOMPARE(report.restoreResultType(),
                 QStringLiteral("freshDeviceRestoreNotExercised"));
        QCOMPARE(report.failureName(), QStringLiteral("missingBackup"));
    }

    void partialSecretRecoveryKeepsIdentityChangeVisible()
    {
        RestoreRehearsalReport report;
        report.setBeforeRecovery(true, false);
        report.setRecoveryOutcome(false, true, false, false, false, false);
        report.setFailure(
            RestoreRehearsalReport::Failure::PartialSecretRecovery);

        const QString line = report.evidenceLine();
        QVERIFY(line.contains(QStringLiteral("identity_imported=yes")));
        QVERIFY(line.contains(QStringLiteral("backup_usable=no")));
        QVERIFY(line.contains(QStringLiteral("failure=partialSecretRecovery")));
        QVERIFY(!line.contains(QStringLiteral("nothing changed")));
        QCOMPARE(report.restoreResultType(),
                 QStringLiteral("freshDeviceRestoreNotExercised"));
    }

    void failedRevocationStaysCleanupPending()
    {
        RestoreRehearsalReport report;
        report.setCleanup(true, false, true, true);

        QCOMPARE(report.cleanupResultType(), QStringLiteral("cleanupPending"));
        QVERIFY(report.evidenceLine().contains(
            QStringLiteral("cleanup=cleanupPending")));
    }

    void reconcileFlagsParse()
    {
        int cross = -2;
        int enabled = -2;
        int exists = -2;
        QVERIFY(RestoreRehearsalReport::parseReconcileFlags(
            QStringLiteral("recovery_reconcile:partly_applied:1:0:1"),
            &cross, &enabled, &exists));
        QCOMPARE(cross, 1);
        QCOMPARE(enabled, 0);
        QCOMPARE(exists, 1);
        QVERIFY(RestoreRehearsalReport::parseReconcileFlags(
            QStringLiteral("recovery_reconcile:no_change:?:?:?"),
            &cross, &enabled, &exists));
        QCOMPARE(cross, -1);
        QCOMPARE(enabled, -1);
        QCOMPARE(exists, -1);
        QVERIFY(!RestoreRehearsalReport::parseReconcileFlags(
            QStringLiteral("ok"), &cross, &enabled, &exists));
        QVERIFY(!RestoreRehearsalReport::parseReconcileFlags(
            QStringLiteral("recovery_reconcile:reconciled:1"),
            &cross, &enabled, &exists));
    }

    void okNoBackupClassification()
    {
        QVERIFY(RestoreRehearsalReport::classifyRecoveryOutcome(
                    QStringLiteral("ok_no_backup"), true, false, true, true)
                == RestoreRehearsalReport::Failure::PartialSecretRecovery);
        QVERIFY(RestoreRehearsalReport::classifyRecoveryOutcome(
                    QStringLiteral("ok_no_backup"), true, false, true, false)
                == RestoreRehearsalReport::Failure::MissingBackup);
        QVERIFY(RestoreRehearsalReport::classifyRecoveryOutcome(
                    QStringLiteral("ok"), true, true, true, true)
                == RestoreRehearsalReport::Failure::None);
    }

    void failedAfterImportIsPartial()
    {
        QVERIFY(RestoreRehearsalReport::classifyRecoveryOutcome(
                    QStringLiteral("failed"), true, false, false, false)
                == RestoreRehearsalReport::Failure::PartialSecretRecovery);
        QVERIFY(RestoreRehearsalReport::classifyRecoveryOutcome(
                    QStringLiteral("failed"), false, false, false, false)
                == RestoreRehearsalReport::Failure::Unknown);
        QVERIFY(RestoreRehearsalReport::classifyRecoveryOutcome(
                    QStringLiteral("nothing_restored"), false, false, true,
                    false)
                == RestoreRehearsalReport::Failure::MissingBackup);
    }

    void completeCleanupNeedsEveryStep()
    {
        RestoreRehearsalReport report;
        report.setCleanup(true, true, true, false);
        QCOMPARE(report.cleanupResultType(), QStringLiteral("cleanupPending"));
        report.setCleanup(true, true, true, true);
        QCOMPARE(report.cleanupResultType(), QStringLiteral("cleanupComplete"));
    }
};

QTEST_GUILESS_MAIN(RestoreRehearsalReportTest)

#include "RestoreRehearsalReportTest.moc"
