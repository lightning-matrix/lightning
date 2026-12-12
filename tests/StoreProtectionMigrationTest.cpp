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

QByteArray journalJson(const QString &phase, const QString &from, const QString &to)
{
    return "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
           "\"from_generation\":\""
        + from.toUtf8() + "\",\"to_generation\":\"" + to.toUtf8() + "\",\"phase\":\""
        + phase.toUtf8() + "\",\"key_record_fingerprint\":\"00112233445566778899aabbccddeeff\"}";
}

bool writeMarker(const QString &rootDir, const QString &generation = QStringLiteral("gen-1"),
                 const QString &account = QStringLiteral("acct-1"))
{
    const QByteArray marker = "{\"account_record_id\":\"" + account.toUtf8()
        + "\",\"active_generation\":\"" + generation.toUtf8()
        + "\",\"layout_version\":1,\"stores\":{}}";
    return writeFile(rootDir + QStringLiteral("/lightning-store-protection.json"), marker);
}

class FakeBackend final : public StoreMigrationBackend
{
public:
    bool available = true;
    bool hold = false;
    bool holdCancel = false;
    int starts = 0;
    int cancels = 0;
    int cleanups = 0;
    Completion held;
    Completion heldCancel;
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
        writeMarker(rootDir);
        completion(token, true, QString());
    }
    void cancelMigration(quint64 token, Completion completion) override
    {
        ++cancels;
        if (holdCancel) {
            heldCancel = std::move(completion);
            heldCancelToken = token;
            return;
        }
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
        if (ok && writeOnRelease) {
            writeFile(rootDir + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("planned")));
            writeMarker(rootDir);
        }
        completion(heldToken, ok, blocker);
    }
    void releaseHeldCancel()
    {
        auto completion = heldCancel;
        heldCancel = nullptr;
        QFile::remove(rootDir + QStringLiteral("/lightning-store-migration.json"));
        completion(heldCancelToken, true, QString());
    }

    quint64 heldToken = 0;
    quint64 heldCancelToken = 0;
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
    void midOperationJournalRefreshEnablesOneCancel();
    void switchBackSharesTheInFlightOperation();
    void invalidJournalsNeedInspection();
    void residualCopyTracksTheRetiredGeneration();
    void unavailableCancelAndCleanupSetTheirBlocker();
    void diskFullRefusesBeforeTheBackendStarts();
    void refreshDoesNotRescanTheStoreTree();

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
    QVERIFY(writeMarker(dir.path()));
    controller->refresh();
    QVERIFY(controller->canCancel());
    controller->cancelMigration();
    QCOMPARE(backend->cancels, 1);
    QCOMPARE(controller->phase(), QStringLiteral("none"));

    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("activated"))));
    QVERIFY(writeMarker(dir.path()));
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
    QVERIFY(writeMarker(dir.path()));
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
        QVERIFY(writeMarker(dir.path()));
        controller->refresh();
        QCOMPARE(controller->phase(), phase);
        QVERIFY(controller->canCancel());
        QCOMPARE(controller->authoritativeGeneration(), QStringLiteral("gen-1"));
    }
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("activated"))));
    QVERIFY(writeMarker(dir.path(), QStringLiteral("gen-2")));
    controller->refresh();
    QVERIFY(!controller->canCancel());
    QVERIFY(controller->canCleanup());
    QCOMPARE(controller->authoritativeGeneration(), QStringLiteral("gen-2"));
}

void StoreProtectionMigrationTest::midOperationJournalRefreshEnablesOneCancel()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    backend->hold = true;
    backend->holdCancel = true;
    QVERIFY(controller->startMigration() != 0);
    QVERIFY(controller->busy());
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("copied"))));
    QVERIFY(writeMarker(dir.path()));
    controller->refresh();
    QCOMPARE(controller->phase(), QStringLiteral("copied"));
    QVERIFY(controller->canCancel());
    controller->cancelMigration();
    controller->cancelMigration();
    QCOMPARE(backend->cancels, 1);
    backend->releaseHeldCancel();
    QVERIFY(!controller->busy());
    QCOMPARE(controller->phase(), QStringLiteral("none"));
    backend->releaseHeld(true);
    QVERIFY(!controller->busy());
    QCOMPARE(controller->phase(), QStringLiteral("none"));
    QCOMPARE(controller->blocker(), QString());
}

void StoreProtectionMigrationTest::switchBackSharesTheInFlightOperation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    backend->hold = true;
    backend->writeOnRelease = true;
    const quint64 token = controller->startMigration();
    QVERIFY(token != 0);
    controller->setAccount(QStringLiteral("@bob:example.org"), 8, dir.path());
    QVERIFY(controller->busy());
    controller->setAccount(QStringLiteral("@alice:example.org"), 7, dir.path());
    QCOMPARE(controller->startMigration(), token);
    QCOMPARE(backend->starts, 1);
    QVERIFY(controller->busy());
    backend->releaseHeld(true);
    QVERIFY(!controller->busy());
    QCOMPARE(controller->blocker(), QString());
    QCOMPARE(controller->phase(), QStringLiteral("planned"));
}

void StoreProtectionMigrationTest::invalidJournalsNeedInspection()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    const QString journalPath = dir.path() + QStringLiteral("/lightning-store-migration.json");
    const QString fingerprint =
        QStringLiteral("\"key_record_fingerprint\":\"00112233445566778899aabbccddeeff\"");
    struct Case {
        QByteArray journal;
        QString markerGeneration;
        bool writeMarkerFile = true;
    };
    const QByteArray planned =
        "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
        "\"from_generation\":\"gen-1\",\"to_generation\":\"gen-2\",";
    const QList<Case> cases = {
        { "{\"version\":2,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
              "\"from_generation\":\"gen-1\",\"to_generation\":\"gen-2\",\"phase\":\"planned\"}",
          QStringLiteral("gen-1") },
        { "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
              "\"from_generation\":\"gen-1\",\"to_generation\":\"gen-1\",\"phase\":\"planned\"}",
          QStringLiteral("gen-1") },
        { "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
              "\"from_generation\":\"../escape\",\"to_generation\":\"gen-2\",\"phase\":\"planned\"}",
          QStringLiteral("gen-1") },
        { planned + "\"phase\":\"activated\"}",
          QStringLiteral("gen-2") },
        { planned + "\"phase\":\"planned\"," + fingerprint.toUtf8() + "}",
          QStringLiteral("gen-2") },
        { planned + "\"phase\":\"planned\",\"key_record_fingerprint\":\"not-a-fingerprint\"}",
          QStringLiteral("gen-1") },
        { planned + "\"phase\":\"planned\"," + fingerprint.toUtf8() + "}",
          QStringLiteral("gen-1"), false },
    };
    const int startsBefore = backend->starts;
    for (const Case &c : cases) {
        QVERIFY(writeFile(journalPath, c.journal));
        if (c.writeMarkerFile)
            QVERIFY(writeMarker(dir.path(), c.markerGeneration));
        else
            QFile::remove(dir.path() + QStringLiteral("/lightning-store-protection.json"));
        controller->refresh();
        QCOMPARE(controller->phase(), QStringLiteral("needs_inspection"));
        QVERIFY(!controller->canCancel());
        QVERIFY(!controller->canCleanup());
        QCOMPARE(controller->startMigration(), quint64(0));
        QCOMPARE(controller->blocker(), QStringLiteral("needs_inspection"));
    }
    QCOMPARE(backend->starts, startsBefore);

    QVERIFY(writeFile(journalPath, journalJson(QStringLiteral("planned"))));
    QVERIFY(writeMarker(dir.path()));
    controller->refresh();
    QCOMPARE(controller->phase(), QStringLiteral("planned"));
    QVERIFY(controller->canCancel());
}

void StoreProtectionMigrationTest::residualCopyTracksTheRetiredGeneration()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    const QString journalPath = dir.path() + QStringLiteral("/lightning-store-migration.json");

    QVERIFY(writeFile(journalPath, journalJson(QStringLiteral("cleanup_pending"))));
    QVERIFY(writeMarker(dir.path(), QStringLiteral("gen-2")));
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-search.sqlite3"), "index"));
    controller->refresh();
    QCOMPARE(controller->phase(), QStringLiteral("cleanup_pending"));
    QVERIFY(controller->residualPlaintextCopy());
    QVERIFY(QFile::remove(dir.path() + QStringLiteral("/lightning-search.sqlite3")));
    controller->refresh();
    QVERIFY(!controller->residualPlaintextCopy());

    QVERIFY(writeFile(journalPath,
                      journalJson(QStringLiteral("cleanup_pending"), QStringLiteral("gen-2"),
                                  QStringLiteral("gen-3"))));
    QVERIFY(writeMarker(dir.path(), QStringLiteral("gen-3")));
    const QString retired = dir.path() + QStringLiteral("/generations/gen-2");
    QVERIFY(QDir().mkpath(retired));
    QVERIFY(writeFile(retired + QStringLiteral("/matrix-sdk-state.sqlite3"), "old"));
    controller->refresh();
    QVERIFY(controller->residualPlaintextCopy());
    QVERIFY(QFile::remove(retired + QStringLiteral("/matrix-sdk-state.sqlite3")));
    controller->refresh();
    QVERIFY(!controller->residualPlaintextCopy());

    QVERIFY(writeFile(retired + QStringLiteral("/matrix-sdk-state.sqlite3"), "old"));
    QVERIFY(writeFile(journalPath,
                      journalJson(QStringLiteral("complete"), QStringLiteral("gen-2"),
                                  QStringLiteral("gen-3"))));
    controller->refresh();
    QCOMPARE(controller->phase(), QStringLiteral("complete"));
    QVERIFY(!controller->residualPlaintextCopy());
}

void StoreProtectionMigrationTest::unavailableCancelAndCleanupSetTheirBlocker()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    backend->available = false;
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("copied"))));
    QVERIFY(writeMarker(dir.path()));
    controller->refresh();
    QVERIFY(controller->canCancel());
    controller->cancelMigration();
    QCOMPARE(backend->cancels, 0);
    QCOMPARE(controller->blocker(), QStringLiteral("driver_unavailable"));

    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("cleanup_pending"))));
    QVERIFY(writeMarker(dir.path(), QStringLiteral("gen-2")));
    controller->refresh();
    QVERIFY(controller->canCleanup());
    controller->finishCleanup();
    QCOMPARE(backend->cleanups, 0);
    QCOMPARE(controller->blocker(), QStringLiteral("driver_unavailable"));

    QVERIFY(QFile::remove(dir.path() + QStringLiteral("/lightning-store-migration.json")));
    controller->refresh();
    QCOMPARE(controller->phase(), QStringLiteral("none"));
    backend->available = true;
    backend->hold = true;
    QVERIFY(controller->startMigration() != 0);
    backend->releaseHeld(false, QStringLiteral("raw_backend_category"));
    QCOMPARE(controller->blocker(), QStringLiteral("migration_failed"));
}

void StoreProtectionMigrationTest::diskFullRefusesBeforeTheBackendStarts()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(writeFile(dir.path() + QStringLiteral("/blob"), QByteArray(4096, 'x')));
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    controller->setFreeSpaceProviderForTest(
        [](const QString &) { return qint64(1); });
    QCOMPARE(controller->startMigration(), quint64(0));
    QCOMPARE(backend->starts, 0);
    QCOMPARE(controller->blocker(), QStringLiteral("disk_full"));

    controller->setFreeSpaceProviderForTest(
        [](const QString &) { return qint64(1) << 40; });
    QVERIFY(controller->startMigration() != 0);
    QCOMPARE(backend->starts, 1);
    QCOMPARE(controller->blocker(), QString());
}

void StoreProtectionMigrationTest::refreshDoesNotRescanTheStoreTree()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(writeFile(dir.path() + QStringLiteral("/blob"), QByteArray(100, 'x')));
    FakeBackend *backend = nullptr;
    StoreProtectionController *controller = makeController(backend, dir);
    QTRY_COMPARE_WITH_TIMEOUT(controller->requiredBytes(), quint64(100), 5000);
    QVERIFY(writeFile(dir.path() + QStringLiteral("/blob2"), QByteArray(50, 'x')));
    controller->refresh();
    QCOMPARE(controller->requiredBytes(), quint64(100));
}

QTEST_MAIN(StoreProtectionMigrationTest)
#include "StoreProtectionMigrationTest.moc"
