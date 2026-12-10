#include "app/StorageController.h"
#include "storage/PortableMode.h"

#include <QCoreApplication>
#include <QDir>
#include <QScopeGuard>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtTest>

#include <memory>

#ifdef Q_OS_UNIX
#include <sys/time.h>
#endif

namespace {

void writeFile(const QString &path, int size)
{
    QVERIFY2(QFileInfo(path).dir().mkpath("."), qPrintable(path));
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(QByteArray(size, 'x'));
}

#ifdef Q_OS_UNIX
// The scratch sweep only removes unmarked directories older than an hour.
bool ageTwoHours(const QString &path)
{
    struct timeval times[2];
    ::gettimeofday(&times[0], nullptr);
    times[0].tv_sec -= 2 * 60 * 60;
    times[1] = times[0];
    return ::utimes(QFile::encodeName(path).constData(), times) == 0;
}
#endif

QVariantMap categoryOf(const QVariantList &categories, const QString &key)
{
    for (const auto &value : categories) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("key")).toString() == key)
            return row;
    }
    return {};
}

}

class StorageControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void scanMeasuresEveryPurposeSeparately();
    void cleanupScratchFreesStaleLeftoversAndKeepsLiveAndFreshOnes();
    void cleanupCacheSparesStagedUpdates();
    void cleanupRefusesWhatNothingHereMayDelete();

private:
    QString cacheRoot() const
    {
        return m_configHome.path() + QStringLiteral("/cache")
            + QStringLiteral("/MatrixClientTests/StorageControllerTest");
    }
    QTemporaryDir m_configHome;
    std::unique_ptr<QTemporaryDir> m_scratch;
};

void StorageControllerTest::initTestCase()
{
    qputenv("XDG_CACHE_HOME",
            (m_configHome.path() + QStringLiteral("/cache")).toUtf8());
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(QStringLiteral("StorageControllerTest"));
}

void StorageControllerTest::init()
{
    QDir(cacheRoot()).removeRecursively();
    QVERIFY(QDir().mkpath(cacheRoot()));
    // Every test scans or cleans; never measure the shared system temp dir.
    m_scratch = std::make_unique<QTemporaryDir>();
    QVERIFY(m_scratch->isValid());
    lightning::portable::setMediaScratchRootOverrideForTest(m_scratch->path());
}

void StorageControllerTest::scanMeasuresEveryPurposeSeparately()
{
    const QString scratch = m_scratch->path();
    QVERIFY(QDir(scratch + QStringLiteral("/lightning-stripped-a")).mkpath("."));
    writeFile(scratch + QStringLiteral("/lightning-stripped-a/f.bin"), 120);

    writeFile(cacheRoot() + QStringLiteral("/updates/a.bin"), 700);
    writeFile(cacheRoot() + QStringLiteral("/logs/lightning.log"), 77);
    writeFile(cacheRoot() + QStringLiteral("/qmlcache/regenerable.bin"), 300);

    QTemporaryDir account;
    QVERIFY(account.isValid());
    writeFile(account.path() + QStringLiteral("/matrix-rust-sdk-store.db"), 4096);
    QTemporaryDir downloads;
    QVERIFY(downloads.isValid());
    writeFile(downloads.path() + QStringLiteral("/holiday.jpg"), 555);

    StorageController controller;
    controller.setAccountProvider([&account] { return account.path(); });
    controller.setDownloadsProvider([&downloads] { return downloads.path(); });

    QSignalSpy done(&controller, &StorageController::categoriesChanged);
    controller.scan();
    QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 30000);
    QVERIFY(!controller.scanning());

    const QVariantList categories = controller.categories();
    QCOMPARE(categories.size(), 6);
    const QVariantMap scratchRow = categoryOf(categories, QStringLiteral("scratch"));
    QCOMPARE(scratchRow.value("bytes").toLongLong(), 120);
    QCOMPARE(scratchRow.value("cleanable").toBool(), true);
    const QVariantMap cacheRow = categoryOf(categories, QStringLiteral("cache"));
    QCOMPARE(cacheRow.value("bytes").toLongLong(), 300);
    QCOMPARE(cacheRow.value("cleanable").toBool(), true);
    const QVariantMap updatesRow = categoryOf(categories, QStringLiteral("updates"));
    QCOMPARE(updatesRow.value("bytes").toLongLong(), 700);
    QCOMPARE(updatesRow.value("cleanable").toBool(), false);
    const QVariantMap logsRow = categoryOf(categories, QStringLiteral("logs"));
    QCOMPARE(logsRow.value("bytes").toLongLong(), 77);
    QCOMPARE(logsRow.value("cleanable").toBool(), false);
    const auto accountRow = categoryOf(categories, QStringLiteral("account"));
    QCOMPARE(accountRow.value("bytes").toLongLong(), 4096);
    QCOMPARE(accountRow.value("cleanable").toBool(), false);
    const auto downloadsRow = categoryOf(categories, QStringLiteral("downloads"));
    QCOMPARE(downloadsRow.value("bytes").toLongLong(), 555);
    QCOMPARE(downloadsRow.value("cleanable").toBool(), false);
}

void StorageControllerTest::cleanupScratchFreesStaleLeftoversAndKeepsLiveAndFreshOnes()
{
#ifdef Q_OS_UNIX
    const QString scratch = m_scratch->path();

    const QString stale = scratch + QStringLiteral("/lightning-stripped-dead");
    QVERIFY(QDir(stale).mkpath("."));
    writeFile(stale + QStringLiteral("/old.bin"), 1000);
    QVERIFY(ageTwoHours(stale));

    const QString fresh = scratch + QStringLiteral("/lightning-stripped-fresh");
    QVERIFY(QDir(fresh).mkpath("."));
    writeFile(fresh + QStringLiteral("/new.bin"), 40);

    const QString live = scratch + QStringLiteral("/lightning-animated-live");
    QVERIFY(QDir(live).mkpath("."));
    writeFile(live + QStringLiteral("/active.bin"), 80);
    lightning::portable::holdScratchDirLive(live);
    const auto releaseLive = qScopeGuard(
        [live] { lightning::portable::releaseScratchDir(live); });

    StorageController controller;
    controller.scan();
    QTRY_VERIFY_WITH_TIMEOUT(!controller.scanning(), 30000);

    QSignalSpy cleaned(&controller, &StorageController::cleaned);
    controller.cleanup(QStringLiteral("scratch"));
    QTRY_VERIFY_WITH_TIMEOUT(cleaned.count() > 0, 30000);
    QCOMPARE(cleaned.count(), 1);
    QCOMPARE(cleaned.first().at(0).toString(), QStringLiteral("scratch"));
    QCOMPARE(cleaned.first().at(1).toLongLong(), 1000);
    QCOMPARE(cleaned.first().at(2).toString(), QString());

    QVERIFY(!QFileInfo::exists(stale));
    QVERIFY(QFileInfo(fresh + QStringLiteral("/new.bin")).isFile());
    QVERIFY(QFileInfo(live + QStringLiteral("/active.bin")).isFile());

    // The controller re-measures after cleaning; the kept directories' bytes
    // (fresh data plus the live lock file) are all that is left of the sweep.
    const qint64 kept = categoryOf(controller.categories(),
                                   QStringLiteral("scratch"))
                            .value("bytes").toLongLong();
    QVERIFY(kept >= 120 && kept < 4096);
#else
    QSKIP("ages directories with utimes()");
#endif
}

void StorageControllerTest::cleanupCacheSparesStagedUpdates()
{
    writeFile(cacheRoot() + QStringLiteral("/updates/a.bin"), 700);
    writeFile(cacheRoot() + QStringLiteral("/logs/lightning.log"), 300);
    writeFile(cacheRoot() + QStringLiteral("/qmlcache/c.bin"), 100);

    StorageController controller;
    controller.scan();
    QTRY_VERIFY_WITH_TIMEOUT(!controller.scanning(), 30000);

    QSignalSpy cleaned(&controller, &StorageController::cleaned);
    controller.cleanup(QStringLiteral("cache"));
    QTRY_VERIFY_WITH_TIMEOUT(cleaned.count() > 0, 30000);
    QCOMPARE(cleaned.count(), 1);
    QCOMPARE(cleaned.first().at(0).toString(), QStringLiteral("cache"));
    QCOMPARE(cleaned.first().at(1).toLongLong(), 100);
    QCOMPARE(cleaned.first().at(2).toString(), QString());

    QVERIFY(QFileInfo(cacheRoot() + QStringLiteral("/updates/a.bin")).isFile());
    // The rolling log belongs to the log sink, which deletes it from the log
    // settings; this cleanup must never unlink it.
    QVERIFY(QFileInfo(cacheRoot() + QStringLiteral("/logs/lightning.log")).isFile());
    QVERIFY(!QFileInfo(cacheRoot() + QStringLiteral("/qmlcache/c.bin")).exists());
    QTRY_VERIFY_WITH_TIMEOUT(!controller.scanning(), 30000);

    QSignalSpy refused(&controller, &StorageController::cleaned);
    controller.cleanup(QStringLiteral("logs"));
    QTRY_COMPARE_WITH_TIMEOUT(refused.count(), 1, 30000);
    QCOMPARE(refused.first().at(0).toString(), QStringLiteral("logs"));
    QCOMPARE(refused.first().at(1).toLongLong(), 0);
    QCOMPARE(refused.first().at(2).toString(), QStringLiteral("not_cleanable"));
    QVERIFY(QFileInfo(cacheRoot() + QStringLiteral("/logs/lightning.log")).isFile());
}

void StorageControllerTest::cleanupRefusesWhatNothingHereMayDelete()
{
    QTemporaryDir account;
    QVERIFY(account.isValid());
    writeFile(account.path() + QStringLiteral("/store.db"), 512);
    QTemporaryDir downloads;
    QVERIFY(downloads.isValid());
    writeFile(downloads.path() + QStringLiteral("/holiday.jpg"), 222);
    writeFile(cacheRoot() + QStringLiteral("/updates/a.bin"), 700);

    StorageController controller;
    controller.setAccountProvider([&account] { return account.path(); });
    controller.setDownloadsProvider([&downloads] { return downloads.path(); });

    QSignalSpy cleaned(&controller, &StorageController::cleaned);
    for (const QString &key : {QStringLiteral("account"), QStringLiteral("downloads"),
                               QStringLiteral("updates"), QStringLiteral("bogus")}) {
        controller.cleanup(key);
        QTRY_COMPARE_WITH_TIMEOUT(cleaned.count(), 1, 30000);
        QCOMPARE(cleaned.first().at(0).toString(), key);
        QCOMPARE(cleaned.first().at(1).toLongLong(), 0);
        QVERIFY(!cleaned.first().at(2).toString().isEmpty());
        cleaned.clear();
    }
    QVERIFY(QFileInfo(account.path() + QStringLiteral("/store.db")).isFile());
    QVERIFY(QFileInfo(downloads.path() + QStringLiteral("/holiday.jpg")).isFile());
    QVERIFY(QFileInfo(cacheRoot() + QStringLiteral("/updates/a.bin")).isFile());
}

QTEST_MAIN(StorageControllerTest)
#include "StorageControllerTest.moc"
