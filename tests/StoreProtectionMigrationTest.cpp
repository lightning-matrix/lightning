#include "app/StoreProtectionController.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

namespace {

bool writeFile(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

QByteArray journalJson(const QString &phase)
{
    return "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
           "\"from_generation\":\"gen-1\",\"to_generation\":\"gen-2\",\"phase\":\""
        + phase.toUtf8() + "\",\"key_record_fingerprint\":\"00112233445566778899aabbccddeeff\"}";
}

class FakeBackend final : public StoreMigrationBackend
{
public:
    bool available = true;
    bool hold = false;
    int starts = 0;
    int cancels = 0;
    int cleanups = 0;
    Completion held;
    QString rootDir;

    bool isAvailable() const override { return available; }
    void startMigration(quint64 token, Completion completion) override
    {
        ++starts;
        if (hold) {
            held = std::move(completion);
            heldToken = token;
            return;
        }
        writeFile(rootDir + QStringLiteral("/lightning-store-migration.json"),
                  journalJson(QStringLiteral("planned")));
        completion(token, true, QString());
    }
    void cancelMigration(quint64 token, Completion completion) override
    {
        ++cancels;
        QFile::remove(rootDir + QStringLiteral("/lightning-store-migration.json"));
        completion(token, true, QString());
    }
    void finishCleanup(quint64 token, Completion completion) override
    {
        ++cleanups;
        writeFile(rootDir + QStringLiteral("/lightning-store-migration.json"),
                  journalJson(QStringLiteral("complete")));
        completion(token, true, QString());
    }
    void releaseHeld(bool ok, const QString &blocker = QString())
    {
        auto completion = held;
        held = nullptr;
        if (ok && writeOnRelease)
            writeFile(rootDir + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("planned")));
        completion(heldToken, ok, blocker);
    }

    quint64 heldToken = 0;
    bool writeOnRelease = false;
};

} // namespace

class StoreProtectionMigrationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void doubleStartSharesOneOperation();
    void accountSwitchRetiresTheInFlightOperation();
    void cancelStopsAtActivation();
    void cleanupAdvancesOnlyFromCleanupPhases();
    void unavailableDriverRefusesHonestly();
    void journalPhasesDriveTheUiState();

private:
    StoreProtectionController *makeController(FakeBackend *&backend, QTemporaryDir &dir)
    {
        auto owned = std::make_unique<FakeBackend>();
        owned->rootDir = dir.path();
        backend = owned.get();
        auto *controller = new StoreProtectionController(this);
        controller->setBackend(std::move(owned));
        controller->setAccount(QStringLiteral("@alice:example.org"), 7, dir.path());
        return controller;
    }
};

void StoreProtectionMigrationTest::doubleStartSharesOneOperation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    backend->hold = true;
    backend->writeOnRelease = true;
    const quint64 first = controller->startMigration();
    QVERIFY(first != 0);
    QVERIFY(controller->busy());
    QCOMPARE(controller->startMigration(), first);
    QCOMPARE(backend->starts, 1);
    backend->releaseHeld(true);
    QVERIFY(!controller->busy());
    QCOMPARE(controller->phase(), QStringLiteral("planned"));
}

void StoreProtectionMigrationTest::accountSwitchRetiresTheInFlightOperation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    backend->hold = true;
    QVERIFY(controller->startMigration() != 0);
    controller->setAccount(QStringLiteral("@bob:example.org"), 8, dir.path());
    backend->releaseHeld(true);
    QVERIFY(!controller->busy());
    QCOMPARE(controller->blocker(), QString());
    QCOMPARE(controller->phase(), QStringLiteral("none"));
}

void StoreProtectionMigrationTest::cancelStopsAtActivation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("verified"))));
    controller->refresh();
    QVERIFY(controller->canCancel());
    controller->cancelMigration();
    QCOMPARE(backend->cancels, 1);
    QCOMPARE(controller->phase(), QStringLiteral("none"));

    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("activated"))));
    controller->refresh();
    QVERIFY(!controller->canCancel());
    controller->cancelMigration();
    QCOMPARE(backend->cancels, 1);
    QCOMPARE(controller->blocker(), QStringLiteral("already_activated"));
}

void StoreProtectionMigrationTest::cleanupAdvancesOnlyFromCleanupPhases()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    controller->finishCleanup();
    QCOMPARE(backend->cleanups, 0);
    QCOMPARE(controller->blocker(), QStringLiteral("nothing_to_clean_up"));

    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("cleanup_pending"))));
    QVERIFY(writeFile(dir.path() + QStringLiteral("/matrix-sdk-state.sqlite3"), "legacy"));
    controller->refresh();
    QVERIFY(controller->canCleanup());
    QVERIFY(controller->residualPlaintextCopy());
    controller->finishCleanup();
    QCOMPARE(backend->cleanups, 1);
    QCOMPARE(controller->phase(), QStringLiteral("complete"));
}

void StoreProtectionMigrationTest::unavailableDriverRefusesHonestly()
{
    StoreProtectionController controller;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    controller.setAccount(QStringLiteral("@alice:example.org"), 1, dir.path());
    QVERIFY(!controller.available());
    QCOMPARE(controller.startMigration(), quint64(0));
    QCOMPARE(controller.blocker(), QStringLiteral("driver_unavailable"));
    QCOMPARE(controller.phase(), QStringLiteral("none"));
}

void StoreProtectionMigrationTest::journalPhasesDriveTheUiState()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    for (const QString &phase : { QStringLiteral("planned"), QStringLiteral("copied"),
                                  QStringLiteral("verified") }) {
        QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                          journalJson(phase)));
        controller->refresh();
        QCOMPARE(controller->phase(), phase);
        QVERIFY(controller->canCancel());
        QCOMPARE(controller->authoritativeGeneration(), QStringLiteral("gen-1"));
    }
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("activated"))));
    controller->refresh();
    QVERIFY(!controller->canCancel());
    QVERIFY(controller->canCleanup());
    QCOMPARE(controller->authoritativeGeneration(), QStringLiteral("gen-2"));
}

QTEST_MAIN(StoreProtectionMigrationTest)
#include "StoreProtectionMigrationTest.moc"
