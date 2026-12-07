#include <QtTest/QtTest>

#include <QVariantMap>

#include "crypto/CryptoHealthModel.h"
#include "crypto/TrustOnboarding.h"

namespace {

QVariantMap snapshot(bool verified, bool backupUsable,
                     const QString &recovery = QStringLiteral("disabled"))
{
    QVariantMap map;
    map.insert(QStringLiteral("device_id"), QStringLiteral("LIGHTDEV1"));
    map.insert(QStringLiteral("device_cross_signed"), verified);
    map.insert(QStringLiteral("own_identity_available"), true);
    map.insert(QStringLiteral("own_identity_verified"), verified);
    map.insert(QStringLiteral("has_master"), true);
    map.insert(QStringLiteral("has_self_signing"), true);
    map.insert(QStringLiteral("has_user_signing"), true);
    map.insert(QStringLiteral("backup_exists_on_server"), backupUsable);
    map.insert(QStringLiteral("backup_state"),
               backupUsable ? QStringLiteral("enabled")
                            : QStringLiteral("disabled"));
    map.insert(QStringLiteral("recovery_state"), recovery);
    map.insert(QStringLiteral("secret_storage_enabled"), backupUsable);
    return map;
}

struct Harness {
    CryptoHealthModel health;
    TrustOnboarding onboarding;
    QVariantMap store;

    Harness(const QString &userId = QStringLiteral("@alice:example.org"))
    {
        health.setSupported(true);
        onboarding.setStore(
            [this](const QString &u) { return store.value(u).toMap(); },
            [this](const QString &u, const QVariantMap &v) { store[u] = v; });
        onboarding.setUserId(userId);
        onboarding.setHealth(&health);
    }

    void apply(const QVariantMap &map)
    {
        health.applySnapshot(map, health.generation());
    }
};

}

class TrustOnboardingTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void anUnverifiedSessionIsNeverReportedVerifiedOrComplete()
    {
        Harness h;
        h.apply(snapshot(false, false));
        QCOMPARE(h.onboarding.step(), QStringLiteral("verify"));
        QVERIFY(!h.onboarding.sessionVerified());
        QVERIFY(!h.onboarding.backupUsable());
        QCOMPARE(h.onboarding.nextAction(), QStringLiteral("verify"));
        QVERIFY(h.onboarding.statusText().contains(
            QStringLiteral("not verified")));
        QVERIFY(!h.onboarding.statusText().contains(
            QStringLiteral("secure backup is ready")));
    }

    void unknownHealthMakesNoClaim()
    {
        Harness h;
        QVERIFY(!h.onboarding.available());
        QCOMPARE(h.onboarding.step(), QStringLiteral("checking"));
        QVERIFY(!h.onboarding.sessionVerified());
        QVERIFY(!h.onboarding.backupUsable());
        QVERIFY(h.onboarding.nextAction().isEmpty());
    }

    void unsupportedBackendIsHonest()
    {
        CryptoHealthModel health;
        TrustOnboarding onboarding;
        onboarding.setHealth(&health);
        QCOMPARE(onboarding.step(), QStringLiteral("unsupported"));
        QVERIFY(!onboarding.sessionVerified());
    }

    void anInterruptedOnboardingResumesAtTheSameStep()
    {
        QVariantMap store;
        const QString user = QStringLiteral("@alice:example.org");
        {
            Harness h(user);
            h.store = store;
            h.apply(snapshot(false, false));
            h.onboarding.begin();
            QVERIFY(h.onboarding.started());
            store = h.store;
        }
        QVERIFY(store.contains(user));
        QVERIFY(store.value(user).toMap()
                    .value(QStringLiteral("started")).toBool());

        Harness resumed(user);
        resumed.store = store;
        resumed.onboarding.setStore(
            [&](const QString &u) { return resumed.store.value(u).toMap(); },
            [&](const QString &u, const QVariantMap &v) { resumed.store[u] = v; });
        resumed.apply(snapshot(false, false));
        QVERIFY(resumed.onboarding.started());
        QCOMPARE(resumed.onboarding.step(), QStringLiteral("verify"));
        QVERIFY(!resumed.onboarding.sessionVerified());
    }

    void verificationCompletingWhileInterruptedAdvancesToBackup()
    {
        QVariantMap store;
        const QString user = QStringLiteral("@alice:example.org");
        {
            Harness h(user);
            h.apply(snapshot(false, false));
            h.onboarding.begin();
            store = h.store;
        }
        Harness resumed(user);
        resumed.store = store;
        resumed.onboarding.setStore(
            [&](const QString &u) { return resumed.store.value(u).toMap(); },
            [&](const QString &u, const QVariantMap &v) { resumed.store[u] = v; });
        resumed.apply(snapshot(true, false));
        QCOMPARE(resumed.onboarding.step(), QStringLiteral("backup"));
        QVERIFY(resumed.onboarding.sessionVerified());
        QVERIFY(!resumed.onboarding.backupUsable());
        QCOMPARE(resumed.onboarding.nextAction(), QStringLiteral("backup"));
        QVERIFY(resumed.onboarding.statusText().contains(
            QStringLiteral("secure backup is not ready")));
    }

    void backupReadinessCompletesTheSequence()
    {
        Harness h;
        h.apply(snapshot(true, true));
        QCOMPARE(h.onboarding.step(), QStringLiteral("done"));
        QVERIFY(h.onboarding.sessionVerified());
        QVERIFY(h.onboarding.backupUsable());
        QVERIFY(h.onboarding.nextAction().isEmpty());
        QVERIFY(h.onboarding.statusText().contains(
            QStringLiteral("verified and secure backup is ready")));
        QCOMPARE(h.onboarding.remainingText(), QStringLiteral("Setup complete"));
    }

    void aRecoveryKeyThatWasEnteredIsNotABackup()
    {
        Harness h;
        h.apply(snapshot(true, false, QStringLiteral("enabled")));
        QVERIFY(h.onboarding.sessionVerified());
        QVERIFY(!h.onboarding.backupUsable());
        QCOMPARE(h.onboarding.step(), QStringLiteral("backup"));
        QVERIFY(h.onboarding.step() != QStringLiteral("done"));
    }

    void aFailedSnapshotAfterCompletionDoesNotKeepTheClaim()
    {
        Harness h;
        h.apply(snapshot(true, true));
        QCOMPARE(h.onboarding.step(), QStringLiteral("done"));
        h.health.resetForNewGeneration();
        QCOMPARE(h.onboarding.step(), QStringLiteral("checking"));
        QVERIFY(!h.onboarding.sessionVerified());
        QVERIFY(!h.onboarding.backupUsable());
    }

    void switchingAccountKeepsEachAccountsProgress()
    {
        Harness h(QStringLiteral("@alice:example.org"));
        h.apply(snapshot(false, false));
        h.onboarding.begin();
        QVERIFY(h.onboarding.started());
        h.onboarding.setUserId(QStringLiteral("@bob:example.org"));
        QVERIFY(!h.onboarding.started());
        h.onboarding.setUserId(QStringLiteral("@alice:example.org"));
        QVERIFY(h.onboarding.started());
    }

    void remainingTextNamesTheStep()
    {
        Harness h;
        h.apply(snapshot(false, false));
        QCOMPARE(h.onboarding.remainingText(), QStringLiteral("Step 1 of 2"));
        h.apply(snapshot(true, false));
        QCOMPARE(h.onboarding.remainingText(), QStringLiteral("Step 2 of 2"));
    }
};

QTEST_GUILESS_MAIN(TrustOnboardingTest)
#include "TrustOnboardingTest.moc"
