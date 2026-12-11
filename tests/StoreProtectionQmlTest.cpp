#include "app/StoreProtectionController.h"

#include <QQmlApplicationEngine>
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
    bool isAvailable() const override { return true; }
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
        + phase.toUtf8() + "\"}";
}

} // namespace

class StoreProtectionQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void dialogShowsPhaseButtonsAndResidualWarning();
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
    auto *window = qobject_cast<QQuickItem *>(engine.rootObjects().constFirst());
    QVERIFY(window);
    const QPoint center =
        start->mapToScene(QPointF(start->width() / 2, start->height() / 2)).toPoint();
    QTest::mouseClick(window->window(), Qt::LeftButton, {}, center);
    QCOMPARE(backend->starts, 1);

    QVERIFY(writeFile(dir.path() + QStringLiteral("/matrix-sdk-state.sqlite3"), "legacy"));
    QVERIFY(writeFile(dir.path() + QStringLiteral("/lightning-store-migration.json"),
                      journalJson(QStringLiteral("cleanup_pending"))));
    controller.refresh();
    QTRY_VERIFY_WITH_TIMEOUT(!start->isVisible(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(cleanup->isVisible(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(residual->isVisible(), 8000);
    QVERIFY(!cancel->isVisible());
}

QTEST_MAIN(StoreProtectionQmlTest)
#include "StoreProtectionQmlTest.moc"
