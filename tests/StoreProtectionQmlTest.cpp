#include "app/StoreProtectionController.h"

#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {

class FakeBackend final : public StoreMigrationBackend
{
public:
    int starts = 0;
    bool available = true;
    bool isAvailable() const override { return available; }
    void startMigration(quint64 token, Completion completion) override
    {
        ++starts;
        completion(token, true, QString());
    }
    void cancelMigration(quint64 token, Completion completion) override
    {
        completion(token, true, QString());
    }
    void finishCleanup(quint64 token, Completion completion) override
    {
        completion(token, true, QString());
    }
};

const char kWindow[] = R"(
import QtQuick
import QtQuick.Window
import MatrixClient

Window {
    width: 560
    height: 640
    visible: true
    StoreProtectionDialog { id: migrationDialog }
}
)";

QObject *findIn(QObject *root, const QString &objectName)
{
    if (!root)
        return nullptr;
    if (root->objectName() == objectName)
        return root;
    for (QObject *child : root->children()) {
        if (QObject *found = findIn(child, objectName))
            return found;
    }
    return nullptr;
}

bool writeFile(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

QByteArray journalJson(const QString &phase)
{
    return "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
           "\"from_generation\":\"gen-1\",\"to_generation\":\"gen-2\",\"phase\":\""
        + phase.toUtf8()
        + "\",\"key_record_fingerprint\":\"00112233445566778899aabbccddeeff\"}";
}

bool writeMarker(const QString &rootDir, const QString &generation = QStringLiteral("gen-1"))
{
    const QByteArray marker = "{\"account_record_id\":\"acct-1\",\"active_generation\":\""
        + generation.toUtf8()
        + "\",\"layout_version\":1,\"stores\":{\"state\":{\"mode\":\"sqlcipher-v4-v1\","
          "\"key_id\":\"00112233445566778899aabbccddeeff\"}}}";
    return writeFile(rootDir + QStringLiteral("/lightning-store-protection.json"), marker);
}

} // namespace

class FakeStoreUnlock final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available WRITE setAvailable NOTIFY changed)
    Q_PROPERTY(bool unlocked READ unlocked WRITE setUnlocked NOTIFY changed)
    Q_PROPERTY(bool vaultExists READ vaultExists WRITE setVaultExists NOTIFY changed)

public:
    bool available() const { return m_available; }
    bool unlocked() const { return m_unlocked; }
    bool vaultExists() const { return m_vaultExists; }
    void setAvailable(bool value)
    {
        if (m_available != value) {
            m_available = value;
            Q_EMIT changed();
        }
    }
    void setUnlocked(bool value)
    {
        if (m_unlocked != value) {
            m_unlocked = value;
            Q_EMIT changed();
        }
    }
    void setVaultExists(bool value)
    {
        if (m_vaultExists != value) {
            m_vaultExists = value;
            Q_EMIT changed();
        }
    }

signals:
    void changed();

private:
    bool m_available = false;
    bool m_unlocked = false;
    bool m_vaultExists = false;
};

class FakeApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *storeMigration READ storeMigration CONSTANT)
    Q_PROPERTY(QObject *storeUnlock READ storeUnlock CONSTANT)

public:
    QObject *storeMigration() const { return m_migration; }
    QObject *storeUnlock() const { return m_unlock; }
    void setMigration(QObject *migration) { m_migration = migration; }
    void setUnlock(QObject *unlock) { m_unlock = unlock; }

private:
    QObject *m_migration = nullptr;
    QObject *m_unlock = nullptr;
};

class StoreProtectionQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void dialogShowsPhaseButtonsAndResidualWarning();
    void unavailableGatingAndBlockerText();
    void lockedGatingDisablesStart();
};

void StoreProtectionQmlTest::dialogShowsPhaseButtonsAndResidualWarning()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StoreProtectionController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 3, dir.path());

    QQmlApplicationEngine engine;
    QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadData(QByteArray(kWindow), QUrl(QStringLiteral("file:///store-migration-window.qml")));
    if (created.isEmpty())
        created.wait(8000);
    QVERIFY(!engine.rootObjects().isEmpty());
    QObject *dialog = findIn(engine.rootObjects().constFirst(), QStringLiteral("storeProtectionDialog"));
    QVERIFY(dialog);
    QVERIFY(dialog->setProperty("migration", QVariant::fromValue(&controller)));
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QVERIFY(QTest::qWaitFor([&] { return dialog->property("visible").toBool(); }, 8000));

    auto *start = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationStartButton")));
    auto *cancel = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationCancelButton")));
    auto *cleanup = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationCleanupButton")));
    auto *residual = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationResidual")));
    QVERIFY(start && cancel && cleanup && residual);
    QVERIFY(start->isVisible());
    QVERIFY(!cancel->isVisible());
    QVERIFY(!cleanup->isVisible());
    auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
    QVERIFY(window);
    const QPoint center =
        start->mapToScene(QPointF(start->width() / 2, start->height() / 2)).toPoint();
    QTest::mouseClick(window, Qt::LeftButton, {}, center);
    QCOMPARE(backend->starts, 1);

    QVERIFY(writeFile(dir.path() + QStringLiteral("/matrix-sdk-state.sqlite3"), "legacy"));
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("cleanup_pending"))));
    QVERIFY(writeMarker(dir.path()));
    controller.refresh();
    QTRY_VERIFY_WITH_TIMEOUT(!start->isVisible(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(cleanup->isVisible(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(residual->isVisible(), 8000);
    QVERIFY(!cancel->isVisible());
}

void StoreProtectionQmlTest::unavailableGatingAndBlockerText()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("copied"))));
    QVERIFY(writeMarker(dir.path()));
    StoreProtectionController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    backend->available = false;
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 3, dir.path());
    QCOMPARE(controller.phase(), QStringLiteral("copied"));
    QVERIFY(controller.canCancel());

    QQmlApplicationEngine engine;
    QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadData(QByteArray(kWindow), QUrl(QStringLiteral("file:///store-migration-window.qml")));
    if (created.isEmpty())
        created.wait(8000);
    QVERIFY(!engine.rootObjects().isEmpty());
    QObject *dialog = findIn(engine.rootObjects().constFirst(), QStringLiteral("storeProtectionDialog"));
    QVERIFY(dialog);
    QVERIFY(dialog->setProperty("migration", QVariant::fromValue(&controller)));
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QVERIFY(QTest::qWaitFor([&] { return dialog->property("visible").toBool(); }, 8000));

    auto *cancel = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationCancelButton")));
    auto *cleanup = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationCleanupButton")));
    auto *blocker = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationBlocker")));
    QVERIFY(cancel && cleanup && blocker);
    QTRY_VERIFY_WITH_TIMEOUT(cancel->isVisible(), 8000);
    QVERIFY(!cancel->property("enabled").toBool());
    QCOMPARE(backend->starts, 0);

    controller.cancelMigration();
    QCOMPARE(controller.blocker(), QStringLiteral("driver_unavailable"));
    QTRY_VERIFY_WITH_TIMEOUT(blocker->property("text").toString().contains(
                                 QStringLiteral("not available")),
                             8000);
    const QString blockerText = blocker->property("text").toString();
    QVERIFY(!blockerText.contains(QStringLiteral("driver_unavailable")));
    QVERIFY(!blockerText.contains(QLatin1Char('_')));

    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("cleanup_pending"))));
    QVERIFY(writeMarker(dir.path(), QStringLiteral("gen-2")));
    controller.refresh();
    QTRY_VERIFY_WITH_TIMEOUT(cleanup->isVisible(), 8000);
    QVERIFY(!cleanup->property("enabled").toBool());
}

void StoreProtectionQmlTest::lockedGatingDisablesStart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StoreProtectionController controller;
    controller.setBackend(std::make_unique<FakeBackend>());
    controller.setAccount(QStringLiteral("@alice:example.org"), 3, dir.path());

    FakeStoreUnlock unlock;
    unlock.setAvailable(true);
    unlock.setVaultExists(true);
    unlock.setUnlocked(false);
    FakeApp fakeApp;
    fakeApp.setMigration(&controller);
    fakeApp.setUnlock(&unlock);

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("app"), &fakeApp);
    QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadData(QByteArray(kWindow), QUrl(QStringLiteral("file:///store-migration-window.qml")));
    if (created.isEmpty())
        created.wait(8000);
    QVERIFY(!engine.rootObjects().isEmpty());
    QObject *dialog = findIn(engine.rootObjects().constFirst(), QStringLiteral("storeProtectionDialog"));
    QVERIFY(dialog);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QVERIFY(QTest::qWaitFor([&] { return dialog->property("visible").toBool(); }, 8000));

    auto *start = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationStartButton")));
    auto *lockedNote = qobject_cast<QQuickItem *>(
        findIn(dialog, QStringLiteral("storeMigrationLockedNote")));
    QVERIFY(start && lockedNote);
    QTRY_VERIFY_WITH_TIMEOUT(start->isVisible(), 8000);
    QVERIFY(!start->property("enabled").toBool());
    QTRY_VERIFY_WITH_TIMEOUT(lockedNote->isVisible(), 8000);

    unlock.setUnlocked(true);
    QTRY_VERIFY_WITH_TIMEOUT(start->property("enabled").toBool(), 8000);
}

QTEST_MAIN(StoreProtectionQmlTest)
#include "StoreProtectionQmlTest.moc"
