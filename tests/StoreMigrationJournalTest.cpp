#include "storage/AppDataPaths.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

class StoreMigrationJournalTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void generationDirsStayUnderTheStoreRoot();
    void unsafeGenerationsAreRefused();
    void markerAloneRoutesToItsGeneration();
    void journalPhaseDecidesTheAuthoritativeGeneration();
    void inconsistentRecordsRefuseInsteadOfGuessing();

private:
    bool write(const QString &path, const QByteArray &contents)
    {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
    }
    QByteArray marker(const QString &generation) const
    {
        return "{\"account_record_id\":\"acct-1\",\"active_generation\":\"" + generation.toUtf8()
            + "\",\"layout_version\":1,\"stores\":{}}";
    }
    QByteArray journal(const QString &phase, const QString &from = QStringLiteral("gen-1"),
                       const QString &to = QStringLiteral("gen-2")) const
    {
        return "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
               "\"from_generation\":\"" + from.toUtf8() + "\",\"to_generation\":\"" + to.toUtf8()
            + "\",\"phase\":\"" + phase.toUtf8() + "\"}";
    }
};

void StoreMigrationJournalTest::generationDirsStayUnderTheStoreRoot()
{
    using namespace matrix::app_data;
    QCOMPARE(generationStoreDir(QStringLiteral("/store"), QStringLiteral("gen-1")),
             QStringLiteral("/store"));
    QCOMPARE(generationStoreDir(QStringLiteral("/store"), QStringLiteral("gen-2")),
             QStringLiteral("/store/generations/gen-2"));
    QVERIFY(migrationJournalFile(QStringLiteral("/store"))
                .endsWith(QStringLiteral("lightning-store-migration.json")));
}

void StoreMigrationJournalTest::unsafeGenerationsAreRefused()
{
    using namespace matrix::app_data;
    for (const QString &hostile :
         { QStringLiteral("../escape"), QStringLiteral(".."), QStringLiteral("."),
           QStringLiteral("/abs"), QStringLiteral("gen/2"), QStringLiteral("gen\\2"),
           QStringLiteral(""), QStringLiteral("gen 2"), QString(65, QLatin1Char('g')) }) {
        QVERIFY(!isValidStoreGeneration(hostile));
        QVERIFY(generationStoreDir(QStringLiteral("/store"), hostile).isEmpty());
    }
    QVERIFY(isValidStoreGeneration(QStringLiteral("gen-2")));
}

void StoreMigrationJournalTest::markerAloneRoutesToItsGeneration()
{
    using namespace matrix::app_data;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(write(dir.path() + QStringLiteral("/lightning-store-protection.json"),
                  marker(QStringLiteral("gen-1"))));
    QCOMPARE(resolveActiveGenerationDir(dir.path()), dir.path());
}

void StoreMigrationJournalTest::journalPhaseDecidesTheAuthoritativeGeneration()
{
    using namespace matrix::app_data;
    for (const QString &phase :
         { QStringLiteral("planned"), QStringLiteral("copied"), QStringLiteral("verified") }) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(write(dir.path() + QStringLiteral("/lightning-store-protection.json"),
                      marker(QStringLiteral("gen-1"))));
        QVERIFY(write(migrationJournalFile(dir.path()), journal(phase)));
        QCOMPARE(resolveActiveGenerationDir(dir.path()), dir.path());
    }
    // Activated is the commit point: the marker may or may not have caught up.
    for (const QString &markerGeneration :
         { QStringLiteral("gen-1"), QStringLiteral("gen-2") }) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(write(dir.path() + QStringLiteral("/lightning-store-protection.json"),
                      marker(markerGeneration)));
        QVERIFY(write(migrationJournalFile(dir.path()), journal(QStringLiteral("activated"))));
        QCOMPARE(resolveActiveGenerationDir(dir.path()),
                 dir.path() + QStringLiteral("/generations/gen-2"));
    }
}

void StoreMigrationJournalTest::inconsistentRecordsRefuseInsteadOfGuessing()
{
    using namespace matrix::app_data;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QCOMPARE(resolveActiveGenerationDir(dir.path()), QString());
    QVERIFY(write(dir.path() + QStringLiteral("/lightning-store-protection.json"),
                  marker(QStringLiteral("gen-2"))));
    QVERIFY(write(migrationJournalFile(dir.path()), journal(QStringLiteral("copied"))));
    QCOMPARE(resolveActiveGenerationDir(dir.path()), QString());
    QVERIFY(write(migrationJournalFile(dir.path()), journal(QStringLiteral("bogus"))));
    QVERIFY(write(dir.path() + QStringLiteral("/lightning-store-protection.json"),
                  marker(QStringLiteral("gen-1"))));
    QCOMPARE(resolveActiveGenerationDir(dir.path()), QString());
}

QTEST_MAIN(StoreMigrationJournalTest)
#include "StoreMigrationJournalTest.moc"
