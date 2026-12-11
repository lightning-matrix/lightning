#include "backup/ArchiveMediaSink.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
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
        ArchiveMediaSink::Config config;
        QVERIFY(!config.enabled);
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(config, [](const QByteArray &) { return true; },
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
        const QString originalCwd = QDir::currentPath();
        QVERIFY(QDir::setCurrent(dir.path()));
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        ArchiveMediaSink sink;
        sink.configure(configFor(true, 100),
                       [&chunks](const QByteArray &chunk) {
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 8, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"),
                                      QByteArrayLiteral("SENTINEL")));
        QCOMPARE(results.size(), 1);
        QVERIFY(results.first().included);
        QVERIFY(QDir::setCurrent(originalCwd));
        QDirIterator it(dir.path(), QDir::AllEntries | QDir::NoDotAndDotDot,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QFileInfo info = it.next();
            if (!info.isFile())
                continue;
            QFile file(info.filePath());
            QVERIFY(file.open(QIODevice::ReadOnly));
            QVERIFY2(!file.readAll().contains(QByteArrayLiteral("SENTINEL")),
                     qPrintable(QStringLiteral("plaintext scratch: %1").arg(info.filePath())));
        }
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

    void revisionChangeDuringPumpOmitsAndStopsWriting()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        int calls = 0;
        int mode = 1;
        quint64 revision = 1;
        sink.configure(configFor(true, 100),
                       [&chunks, &calls, &mode, &revision](const QByteArray &chunk) {
                           ++calls;
                           if (mode == 1 && calls > 1)
                               return false;
                           chunks.append(chunk);
                           if (mode == 2 && calls == 3)
                               revision = 3;
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        sink.setRevisionValidator([&revision](const QString &, quint64 expected) {
            return expected == revision;
        });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 6, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("123456")));
        QVERIFY(results.isEmpty());
        QCOMPARE(sink.pump(), 0);
        revision = 2;
        QCOMPARE(sink.pump(), 0);
        QCOMPARE(results.size(), 1);
        QVERIFY(!results.first().included);
        QCOMPARE(results.first().eventId, QStringLiteral("$1"));
        QCOMPARE(results.first().omissionReason, QStringLiteral("revision_changed"));
        QCOMPARE(results.first().bytes, qint64(2));
        QCOMPARE(results.first().writtenBytes, qint64(2));
        QVERIFY(results.first().entryAborted);
        QCOMPARE(sink.budgetUsedBytes(), qint64(2));
        QCOMPARE(sink.reservedBytes(), qint64(0));
        QVERIFY(!sink.active());
        const int callsAfterOmission = calls;
        QCOMPARE(sink.pump(), 0);
        QCOMPARE(results.size(), 1);
        QCOMPARE(calls, callsAfterOmission);
        QByteArray joined;
        for (const QByteArray &chunk : chunks)
            joined += chunk;
        QCOMPARE(joined, QByteArrayLiteral("12"));

        mode = 2;
        calls = 0;
        QVERIFY(sink.beginMedia(QStringLiteral("$2"), 1, 6, revision));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$2"), QByteArrayLiteral("123456")));
        QCOMPARE(results.size(), 2);
        QVERIFY(!results.at(1).included);
        QCOMPARE(results.at(1).eventId, QStringLiteral("$2"));
        QCOMPARE(results.at(1).omissionReason, QStringLiteral("revision_changed"));
        QCOMPARE(results.at(1).writtenBytes, qint64(6));
        QVERIFY(results.at(1).entryAborted);
        QCOMPARE(sink.budgetUsedBytes(), qint64(8));
        joined.clear();
        for (const QByteArray &chunk : chunks)
            joined += chunk;
        QCOMPARE(joined, QByteArrayLiteral("12123456"));
        QCOMPARE(sink.pump(), 0);
        QCOMPARE(results.size(), 2);
    }

    void partialWriteThenCancelIsAccountedAndFlagged()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        int calls = 0;
        sink.configure(configFor(true, 100),
                       [&chunks, &calls](const QByteArray &chunk) {
                           ++calls;
                           if (calls > 1)
                               return false;
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$plain"), 0, 4, 1));
        sink.failMedia(QStringLiteral("$plain"), QStringLiteral("fetch_failed"));
        QCOMPARE(results.size(), 1);
        QCOMPARE(results.first().bytes, qint64(0));
        QCOMPARE(results.first().writtenBytes, qint64(0));
        QVERIFY(!results.first().entryAborted);
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));

        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 1, 6, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("123456")));
        QCOMPARE(results.size(), 1);
        sink.cancel();
        QCOMPARE(results.size(), 2);
        QVERIFY(!results.at(1).included);
        QCOMPARE(results.at(1).omissionReason, QStringLiteral("cancelled"));
        QCOMPARE(results.at(1).bytes, qint64(2));
        QCOMPARE(results.at(1).writtenBytes, qint64(2));
        QVERIFY(results.at(1).entryAborted);
        QCOMPARE(sink.budgetUsedBytes(), qint64(2));
        QCOMPARE(sink.reservedBytes(), qint64(0));
        QVERIFY(!sink.active());
    }

    void doubleAcceptIsRefusedWithoutSideEffects()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        int calls = 0;
        bool busy = true;
        sink.configure(configFor(true, 100),
                       [&chunks, &calls, &busy](const QByteArray &chunk) {
                           ++calls;
                           if (busy && calls > 1)
                               return false;
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        const QByteArray payload = QByteArrayLiteral("123456");
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, payload.size(), 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), payload));
        QVERIFY(results.isEmpty());
        QVERIFY(!sink.acceptMediaBytes(QStringLiteral("$1"), payload));
        QVERIFY(results.isEmpty());
        QVERIFY(sink.active());
        QCOMPARE(sink.reservedBytes(), qint64(6));
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
        busy = false;
        for (int i = 0; i < 20 && results.isEmpty(); ++i)
            sink.pump();
        QCOMPARE(results.size(), 1);
        QVERIFY(results.first().included);
        QCOMPARE(results.first().bytes, qint64(6));
        QCOMPARE(results.first().writtenBytes, qint64(6));
        QVERIFY(!results.first().entryAborted);
        QCOMPARE(results.first().sha256Hex, sha256Hex(payload));
        QCOMPARE(sink.budgetUsedBytes(), qint64(6));
        QByteArray joined;
        for (const QByteArray &chunk : chunks)
            joined += chunk;
        QCOMPARE(joined, payload);
    }

    void zeroChunkSizeOmitsPromptly()
    {
        ArchiveMediaSink::Config config = configFor(true, 100);
        config.chunkBytes = 0;
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        QList<QByteArray> chunks;
        sink.configure(config,
                       [&chunks](const QByteArray &chunk) {
                           chunks.append(chunk);
                           return true;
                       },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 6, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("123456")));
        QCOMPARE(results.size(), 1);
        QVERIFY(!results.first().included);
        QCOMPARE(results.first().omissionReason, QStringLiteral("invalid_chunk_size"));
        QCOMPARE(results.first().writtenBytes, qint64(0));
        QVERIFY(!results.first().entryAborted);
        QVERIFY(chunks.isEmpty());
        QVERIFY(!sink.active());
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
        QCOMPARE(sink.reservedBytes(), qint64(0));
        QCOMPARE(sink.pump(), 0);
        QCOMPARE(results.size(), 1);
    }

    void beginWhileActiveOmitsNewItemOnce()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(configFor(true, 100), [](const QByteArray &) { return true; },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 3, 1));
        QVERIFY(!sink.beginMedia(QStringLiteral("$2"), 1, 3, 1));
        QCOMPARE(results.size(), 1);
        QCOMPARE(results.first().eventId, QStringLiteral("$2"));
        QCOMPARE(results.first().ordinal, qint64(1));
        QVERIFY(!results.first().included);
        QCOMPARE(results.first().omissionReason, QStringLiteral("already_active"));
        QCOMPARE(results.first().writtenBytes, qint64(0));
        QVERIFY(!results.first().entryAborted);
        QVERIFY(sink.active());
        QCOMPARE(sink.activeEventId(), QStringLiteral("$1"));
        QCOMPARE(sink.reservedBytes(), qint64(3));
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
        sink.failMedia(QStringLiteral("$1"), QStringLiteral("decrypt_failed"));
        QCOMPARE(results.size(), 2);
        QCOMPARE(results.at(1).eventId, QStringLiteral("$1"));
        QCOMPARE(results.at(1).omissionReason, QStringLiteral("decrypt_failed"));
        QVERIFY(!sink.active());
    }

    void beginAfterCancelOmitsNewItemOnce()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> results;
        sink.configure(configFor(true, 100), [](const QByteArray &) { return true; },
                       [&results](const ArchiveMediaSink::MediaResult &result) {
                           results.append(result);
                       });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 3, 1));
        sink.cancel();
        QCOMPARE(results.size(), 1);
        QCOMPARE(results.first().omissionReason, QStringLiteral("cancelled"));
        QVERIFY(!sink.beginMedia(QStringLiteral("$2"), 1, 3, 1));
        QCOMPARE(results.size(), 2);
        QCOMPARE(results.at(1).eventId, QStringLiteral("$2"));
        QCOMPARE(results.at(1).ordinal, qint64(1));
        QVERIFY(!results.at(1).included);
        QCOMPARE(results.at(1).omissionReason, QStringLiteral("cancelled"));
        QVERIFY(!results.at(1).entryAborted);
        QVERIFY(!sink.beginMedia(QStringLiteral("$3"), 2, 3, 1));
        QCOMPARE(results.size(), 3);
        QCOMPARE(results.at(2).eventId, QStringLiteral("$3"));
        QVERIFY(!sink.active());
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
        QCOMPARE(sink.reservedBytes(), qint64(0));
    }

    void reconfigureDuringActiveCancelsActiveItemOnce()
    {
        ArchiveMediaSink sink;
        QList<ArchiveMediaSink::MediaResult> oldResults;
        QList<ArchiveMediaSink::MediaResult> newResults;
        QList<QByteArray> chunks;
        int calls = 0;
        bool validatorBlocked = false;
        sink.configure(configFor(true, 100),
                       [&chunks, &calls](const QByteArray &chunk) {
                           ++calls;
                           if (calls > 1)
                               return false;
                           chunks.append(chunk);
                           return true;
                       },
                       [&oldResults](const ArchiveMediaSink::MediaResult &result) {
                           oldResults.append(result);
                       });
        sink.setRevisionValidator([&validatorBlocked](const QString &, quint64) {
            return !validatorBlocked;
        });
        QVERIFY(sink.beginMedia(QStringLiteral("$1"), 0, 6, 1));
        QVERIFY(sink.acceptMediaBytes(QStringLiteral("$1"), QByteArrayLiteral("123456")));
        QVERIFY(oldResults.isEmpty());
        validatorBlocked = true;
        ArchiveMediaSink::Config config = configFor(true, 100);
        config.accountId = QStringLiteral("@other:example.org");
        config.generation = 9;
        sink.configure(config, [](const QByteArray &) { return true; },
                       [&newResults](const ArchiveMediaSink::MediaResult &result) {
                           newResults.append(result);
                       });
        QCOMPARE(oldResults.size(), 1);
        QCOMPARE(oldResults.first().eventId, QStringLiteral("$1"));
        QVERIFY(!oldResults.first().included);
        QCOMPARE(oldResults.first().omissionReason, QStringLiteral("cancelled"));
        QCOMPARE(oldResults.first().writtenBytes, qint64(2));
        QVERIFY(oldResults.first().entryAborted);
        QVERIFY(newResults.isEmpty());
        QVERIFY(!sink.active());
        QCOMPARE(sink.reservedBytes(), qint64(0));
        QCOMPARE(sink.budgetUsedBytes(), qint64(0));
        QVERIFY(!sink.matches(QStringLiteral("@me:example.org"), 5));
        QVERIFY(sink.matches(QStringLiteral("@other:example.org"), 9));
        QVERIFY(sink.beginMedia(QStringLiteral("$2"), 1, 3, 1));
        sink.failMedia(QStringLiteral("$2"), QStringLiteral("fetch_failed"));
        QCOMPARE(newResults.size(), 1);
        QCOMPARE(newResults.first().eventId, QStringLiteral("$2"));
        QCOMPARE(oldResults.size(), 1);
    }
};

QTEST_MAIN(ArchiveMediaSinkTest)
#include "ArchiveMediaSinkTest.moc"
