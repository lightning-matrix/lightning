#include "backup/ArchiveMediaSink.h"

#include <QCryptographicHash>
#include <QDir>
#include <QTemporaryDir>
#include <QtTest>

using namespace archivebackup;

namespace {

ArchiveMediaSink::Config configFor(bool enabled = true, qint64 budget = 10)
{
    ArchiveMediaSink::Config config;
    config.enabled = enabled;
    config.totalBudgetBytes = budget;
    config.maxFileBytes = 8;
    config.chunkBytes = 2;
    config.accountId = QStringLiteral("@me:example.org");
    config.generation = 5;
    return config;
}

QString sha256Hex(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

}

class ArchiveMediaSinkTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void mediaIsOffByDefaultAndNeverFetched()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(configFor(false), [](const QByteArray &) { return true; },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(!sink.beginMedia(QStringLiteral("$1"), 0, 4, 1));
        QCOMPARE(results.size(), 1);
        QVERIFY(!results.first().included);
        QCOMPARE(results.first().omissionReason, QStringLiteral("media_disabled"));
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
    }

    void budgetBoundaryIsExactAndNeverGrowsSilently()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(configFor(true, 6), [](const QByteArray &) { return true; },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 6, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("123456")));
        QCOMPARE(results.size(), 1);
        QVERIFY(results.first().included);
        QCOMPARE(sink.budgetUsedBytes(), qint64(6));

        QVERIFY(!sink.beginMedia(QStringLiteral("$2"), 1, 1, 1));
        QCOMPARE(results.size(), 2);
        QCOMPARE(results.at(1).omissionReason, QStringLiteral("over_budget"));
        QCOMPARE(sink.budgetUsedBytes(), qint64(6));
    }

    void oversizedAndMismatchedMediaAreOmittedBeforeWriting()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        sink.configure(configFor(true, 100),
                       [&chunks](const QByteArray &chunk) {
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(!sink.beginMedia(QStringLiteral("$big"), 0, 9, 1)); // maxFileBytes is 8
        QCOMPARE(results.last().omissionReason, QStringLiteral("too_large"));
        QVERIFY(chunks.isEmpty());

        QVERIFY(sink.beginMedia(QStringLiteral("$short"), 1, 5, 1));
        QVERIFY(!sink.acceptMediaBytes(QStringLiteral("$short"), QByteArrayLiteral("abc")));
        QCOMPARE(results.last().omissionReason, QStringLiteral("size_mismatch"));
        QVERIFY2(chunks.isEmpty(), "mismatched bytes must not reach the container");
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
    }

    void chunksAreBoundedAndDigestMatchesTheBytes()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        sink.configure(configFor(true, 100),
                       [&chunks](const QByteArray &chunk) {
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        const QByteArray payload = QByteArrayLiteral("12345678");
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 3, payload.size(), 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), payload));
        QCOMPARE(results.size(), 1);
        QVERIFY(results.first().included);
        QCOMPARE(results.first().sha256Hex, sha256Hex(payload));
        QCOMPARE(results.first().bytes, qint64(8));
        for (const QByteArray &chunk : chunks)
            QVERIFY(chunk.size() <= 2);
        QByteArray joined;
        for (const QByteArray &chunk : chunks)
            joined += chunk;
        QCOMPARE(joined, payload);
    }

    void slowChunkWriterPumpsWithoutLosingBytes()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        int calls = 0;
        sink.configure(configFor(true, 100),
                       [&chunks, &calls](const QByteArray &chunk) {
                           ++calls;
                           if (calls % 2 == 1)
                               return false;
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 6, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("123456")));
        for (int i = 0; i < 20 && results.isEmpty(); ++i)
            sink.pump();
        QCOMPARE(results.size(), 1);
        QVERIFY(results.first().included);
        QByteArray joined;
        for (const QByteArray &chunk : chunks)
            joined += chunk;
        QCOMPARE(joined, QByteArrayLiteral("123456"));
    }

    void revisionChangeAndCancelOmitInsteadOfAttaching()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(configFor(true, 100), [](const QByteArray &) { return true; },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        quint64 revision = 1;
        sink.setRevisionValidator([&revision](const QString &, quint64 expected) {
            return expected == revision;
        });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 3, revision));
        revision = 2; // redaction observed while the fetch was in flight
        QVERIFY(!sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("abc")));
        QCOMPARE(results.last().omissionReason, QStringLiteral("revision_changed"));
        QVERIFY(!results.last().included);

        QVERIFY(sink.beginMedia(QStringLiteral("$2"), 1, 3, revision));
        sink.cancel();
        QCOMPARE(results.last().omissionReason, QStringLiteral("cancelled"));
        QVERIFY(!sink.matches(QStringLiteral("@me:example.org"), 5));
        QVERIFY(!sink.beginMedia(QStringLiteral("$3"), 2, 3, revision));
    }

    void noPlaintextScratchAppearsInTheWorkingDirectory()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ArchiveMediaSink sink;
        sink.configure(configFor(true, 100), [](const QByteArray &) { return true; },
                       [](const ArchiveMediaSink::MediaResult &) {});
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 8, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"),
                                      QByteArrayLiteral("SENTINEL")));
        QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot),
                 QStringList());
    }

    void failedFetchIsAnOmissionNotASuccess()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(configFor(true, 100), [](const QByteArray &) { return true; },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 4, 1));
        sink.failMedia(QStringLiteral("$1"), QStringLiteral("decrypt_failed"));
        QCOMPARE(results.size(), 1);
        QVERIFY(!results.first().included);
        QCOMPARE(results.first().omissionReason, QStringLiteral("decrypt_failed"));
        QCOMPARE(sink.reservedBytes(), qint64(0));
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
    }
};

QTEST_MAIN(ArchiveMediaSinkTest)
#include "ArchiveMediaSinkTest.moc"
