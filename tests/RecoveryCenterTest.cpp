#include "app/RecoveryCenter.h"

#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

RecoveryCenter::Inputs healthyInputs()
{
    RecoveryCenter::Inputs inputs;
    inputs.sync = RecoveryCenter::SyncHealthy;
    inputs.syncEverSucceeded = true;
    inputs.cryptoSupported = true;
    inputs.keyBackupUsable = true;
    inputs.notificationPath = RecoveryCenter::NotificationDesktop;
    return inputs;
}

QVariantMap rowFor(const QVariantList &rows, const QString &id)
{
    for (const QVariant &value : rows) {
        const QVariantMap entry = value.toMap();
        if (entry.value(QStringLiteral("id")).toString() == id)
            return entry;
    }
    return {};
}

}

class RecoveryCenterTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void eachFailureHasItsOwnRecoveryAction()
    {
        RecoveryCenter::Inputs inputs = healthyInputs();
        inputs.sync = RecoveryCenter::SyncOffline;
        inputs.recoveryRequired = true;
        inputs.keyBackupUsable = false;
        inputs.notificationPath = RecoveryCenter::NotificationNone;
        inputs.failedDownloads = 2;

        const QVariantList rows = RecoveryCenter::evaluate(inputs);
        const QVariantMap sync = rowFor(rows, QStringLiteral("sync"));
        const QVariantMap keys = rowFor(rows, QStringLiteral("keys"));
        const QVariantMap notices =
            rowFor(rows, QStringLiteral("notifications"));
        const QVariantMap downloads = rowFor(rows, QStringLiteral("downloads"));

        QCOMPARE(sync.value(QStringLiteral("actionId")).toString(),
                 QStringLiteral("retry_sync"));
        QCOMPARE(keys.value(QStringLiteral("actionId")).toString(),
                 QStringLiteral("open_recovery"));
        QCOMPARE(notices.value(QStringLiteral("actionId")).toString(),
                 QStringLiteral("open_notifications"));
        QCOMPARE(downloads.value(QStringLiteral("actionId")).toString(),
                 QStringLiteral("retry_downloads"));
        QCOMPARE(sync.value(QStringLiteral("severity")).toInt(),
                 static_cast<int>(RecoveryCenter::Warning));
        QCOMPARE(keys.value(QStringLiteral("severity")).toInt(),
                 static_cast<int>(RecoveryCenter::Warning));
        QCOMPARE(notices.value(QStringLiteral("severity")).toInt(),
                 static_cast<int>(RecoveryCenter::Problem));
        QVERIFY(!sync.value(QStringLiteral("scope")).toString().isEmpty());
        QVERIFY(!sync.value(QStringLiteral("detail")).toString().isEmpty());
    }

    void healthySourcesOfferNoActions()
    {
        const QVariantList rows = RecoveryCenter::evaluate(healthyInputs());
        for (const QVariant &value : rows) {
            const QVariantMap entry = value.toMap();
            QCOMPARE(entry.value(QStringLiteral("severity")).toInt(),
                     static_cast<int>(RecoveryCenter::Healthy));
            QVERIFY(entry.value(QStringLiteral("actionId")).toString().isEmpty());
        }
    }

    void aRecoveredFailureKeepsItsLastSuccess()
    {
        RecoveryCenter::Inputs inputs = healthyInputs();
        inputs.sync = RecoveryCenter::SyncError;
        RecoveryCenter center;
        center.setInputsProvider([&inputs] { return inputs; });
        center.setClockForTest([] {
            return QDateTime(QDate(2026, 11, 28), QTime(12, 0), QTimeZone::UTC);
        });

        center.refresh();
        QCOMPARE(center.actionableCount(), 1);
        const QVariantMap failed = rowFor(center.items(), QStringLiteral("sync"));
        QVERIFY(failed.value(QStringLiteral("lastSuccess")).toDateTime().isNull());
        QVERIFY(!failed.value(QStringLiteral("resolved")).toBool());

        inputs.sync = RecoveryCenter::SyncHealthy;
        center.refresh();
        const QVariantMap recovered =
            rowFor(center.items(), QStringLiteral("sync"));
        QCOMPARE(recovered.value(QStringLiteral("severity")).toInt(),
                 static_cast<int>(RecoveryCenter::Healthy));
        QVERIFY(recovered.value(QStringLiteral("resolved")).toBool());
        QVERIFY(recovered.value(QStringLiteral("lastSuccess")).toDateTime().isValid());
        QCOMPARE(center.actionableCount(), 0);
        QVERIFY(center.hasResolved());

        inputs.sync = RecoveryCenter::SyncOffline;
        center.refresh();
        const QVariantMap again = rowFor(center.items(), QStringLiteral("sync"));
        QVERIFY(!again.value(QStringLiteral("resolved")).toBool());
        QVERIFY(again.value(QStringLiteral("lastSuccess")).toDateTime().isValid());
    }

    void aNewAccountStartsWithoutThePreviousAccountsHistory()
    {
        RecoveryCenter::Inputs inputs = healthyInputs();
        inputs.sync = RecoveryCenter::SyncError;
        RecoveryCenter center;
        center.setInputsProvider([&inputs] { return inputs; });
        center.refresh();
        inputs.sync = RecoveryCenter::SyncHealthy;
        center.refresh();
        QVERIFY(center.hasResolved());

        center.reset();
        QVERIFY(!center.hasResolved());
        QVERIFY(center.items().isEmpty());

        inputs.sync = RecoveryCenter::SyncError;
        center.refresh();
        const QVariantMap failed = rowFor(center.items(), QStringLiteral("sync"));
        QVERIFY(!failed.value(QStringLiteral("resolved")).toBool());
        QVERIFY(!failed.value(QStringLiteral("hasLastSuccess")).toBool());
    }

    void onlyAnActionableRowInvokesItsAction()
    {
        RecoveryCenter::Inputs inputs = healthyInputs();
        inputs.sync = RecoveryCenter::SyncError;
        RecoveryCenter center;
        center.setInputsProvider([&inputs] { return inputs; });
        QStringList performed;
        center.setActionHandler([&performed](const QString &id) {
            performed.append(id);
        });
        center.refresh();

        center.perform(QStringLiteral("open_recovery"));
        QVERIFY(performed.isEmpty());
        center.perform(QStringLiteral("retry_sync"));
        QCOMPARE(performed, QStringList{ QStringLiteral("retry_sync") });
    }
};

QTEST_GUILESS_MAIN(RecoveryCenterTest)
#include "RecoveryCenterTest.moc"
