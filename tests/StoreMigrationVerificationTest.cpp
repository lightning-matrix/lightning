#include "storage/AppDataPaths.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

class StoreMigrationVerificationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void onlyActivatedPhasesRouteToTheNewGeneration();
    void anUnverifiedJournalNeverRoutesNewEvenWithANewMarker();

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
    QByteArray journal(const QString &phase) const
    {
        return "{\"version\":1,\"account_record_id\":\"acct-1\",\"operation_id\":\"op-1\","
               "\"from_generation\":\"gen-1\",\"to_generation\":\"gen-2\",\"phase\":\""
            + phase.toUtf8()
            + "\",\"key_record_fingerprint\":\"00112233445566778899aabbccddeeff\"}";
    }
    bool seed(const QString &markerGeneration, const QString &phase)
    {
        return write(m_dir.path() + QStringLiteral("/lightning-store-protection.json"),
                     marker(markerGeneration))
            && write(m_dir.path() + QStringLiteral("/lightning-store-migration.json"),
                     journal(phase));
    }

    QTemporaryDir m_dir;
};

void StoreMigrationVerificationTest::onlyActivatedPhasesRouteToTheNewGeneration()
{
    using namespace matrix::app_data;
    QVERIFY(m_dir.isValid());
    for (const QString &phase : { QStringLiteral("activated"),
                                  QStringLiteral("cleanup_pending"), QStringLiteral("complete") }) {
        QVERIFY(seed(QStringLiteral("gen-2"), phase));
        QCOMPARE(resolveActiveGenerationDir(m_dir.path()),
                 m_dir.path() + QStringLiteral("/generations/gen-2"));
    }
}

void StoreMigrationVerificationTest::anUnverifiedJournalNeverRoutesNewEvenWithANewMarker()
{
    using namespace matrix::app_data;
    QVERIFY(m_dir.isValid());
    for (const QString &phase :
         { QStringLiteral("planned"), QStringLiteral("copied"), QStringLiteral("verified") }) {
        QVERIFY(seed(QStringLiteral("gen-2"), phase));
        QCOMPARE(resolveActiveGenerationDir(m_dir.path()), QString());
        QVERIFY(seed(QStringLiteral("gen-1"), phase));
        QCOMPARE(resolveActiveGenerationDir(m_dir.path()), m_dir.path());
    }
}

QTEST_MAIN(StoreMigrationVerificationTest)
#include "StoreMigrationVerificationTest.moc"
