#include "backup/ArchiveHistorySink.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

using namespace archivebackup;

namespace {

QVariantMap row(const QString &eventId, qint64 ts, const QString &kind = QStringLiteral("text"),
                const QString &body = QStringLiteral("message"),
                const QString &mediaKey = QString())
{
    QVariantMap map;
    map.insert(QStringLiteral("eventId"), eventId);
    map.insert(QStringLiteral("sender"), QStringLiteral("@ann:example.org"));
    map.insert(QStringLiteral("senderName"), QStringLiteral("Ann"));
    map.insert(QStringLiteral("timestampMs"), ts);
    map.insert(QStringLiteral("kind"), kind);
    map.insert(QStringLiteral("body"), body);
    map.insert(QStringLiteral("mediaKey"), mediaKey);
    return map;
}

ArchiveHistorySink::Config configFor(quint64 opId = 7, quint64 generation = 3,
                                     bool includeMedia = false)
{
    ArchiveHistorySink::Config config;
    config.accountId = QStringLiteral("@me:example.org");
    config.generation = generation;
    config.opId = opId;
    config.roomId = QStringLiteral("!a:x");
    config.ordinal = 0;
    config.roomName = QStringLiteral("Alpha");
    config.includeMedia = includeMedia;
    config.maxQueuedBytes = 64 * 1024;
    return config;
}

QVariantList pageOf(int firstId, int count)
{
    QVariantList rows;
    for (int i = 0; i < count; ++i)
        rows.append(row(QStringLiteral("$e%1").arg(firstId + i), firstId + i));
    return rows;
}

}

class ArchiveHistorySinkTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void slowWriterKeepsQueueBoundedAndOrderIntact()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        int calls = 0;
        sink.configure(configFor(), [&written, &calls](const QByteArray &line) {
            ++calls;
            if (calls % 3 != 0)
                return false; // slow writer: refuse two of three drains
            written.append(line);
            return true;
        });
        int nextId = 0;
        for (int page = 0; page < 200; ++page) {
            // The producer only advances while the sink has room, like the
            // bounded walk queue upstream of it.
            for (int guard = 0; guard < 10000 && sink.queuedBytes() > 32 * 1024; ++guard)
                sink.drain();
            const bool done = page == 199;
            QVERIFY2(sink.acceptPage(7, 3, QStringLiteral("!a:x"), pageOf(nextId, 10),
                                     0, done, done ? QStringLiteral("history_end") : QString(), 0),
                     qPrintable(sink.abortReason()));
            nextId += 10;
            sink.drain();
        }
        for (int guard = 0; guard < 100000 && sink.waitingForDrain(); ++guard)
            sink.drain();
        QVERIFY(sink.finish());
        QCOMPARE(sink.maxQueuedBytesObserved() <= 64 * 1024, true);
        QCOMPARE(sink.emittedCount(), 2000);
        QCOMPARE(written.size(), 2000);
        for (int i = 0; i < written.size(); ++i) {
            const QJsonObject object = QJsonDocument::fromJson(written.at(i)).object();
            QCOMPARE(object.value(QStringLiteral("event_id")).toString(),
                     QStringLiteral("$e%1").arg(i));
        }
        QVERIFY(sink.tracker().room(0).complete());
    }

    void latePageAfterAccountSwitchCannotReenter()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        sink.configure(configFor(), [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        QVERIFY(sink.acceptPage(7, 3, QStringLiteral("!a:x"), pageOf(0, 2), 0, false,
                                QString(), 0));
        QVERIFY(!sink.acceptPage(7, 4, QStringLiteral("!a:x"), pageOf(2, 2), 0, false,
                                 QString(), 0));
        QVERIFY(!sink.acceptPage(8, 3, QStringLiteral("!a:x"), pageOf(2, 2), 0, false,
                                 QString(), 0));
        QVERIFY(!sink.acceptPage(7, 3, QStringLiteral("!other:x"), pageOf(2, 2), 0, false,
                                 QString(), 0));
        QCOMPARE(sink.emittedCount(), 2);
        sink.cancel();
        QVERIFY(!sink.acceptPage(7, 3, QStringLiteral("!a:x"), pageOf(2, 2), 0, false,
                                 QString(), 0));
        QCOMPARE(sink.emittedCount(), 2);
    }

    void redactionOfEmittedRecordAbortsAndQueuedRecordIsScrubbed()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        bool acceptWrites = true;
        sink.configure(configFor(), [&written, &acceptWrites](const QByteArray &line) {
            if (!acceptWrites)
                return false;
            written.append(line);
            return true;
        });
        QVERIFY(sink.acceptRow(row(QStringLiteral("$early"), 1)));
        QCOMPARE(sink.noteRedacted(QStringLiteral("$early")),
                 ArchiveHistorySink::RedactionOutcome::AlreadyEmittedAbort);
        QVERIFY(sink.aborted());
        QCOMPARE(sink.abortReason(), QStringLiteral("redacted_after_emit"));

        ArchiveHistorySink queued;
        written.clear();
        acceptWrites = false;
        queued.configure(configFor(), [&written, &acceptWrites](const QByteArray &line) {
            if (!acceptWrites)
                return false;
            written.append(line);
            return true;
        });
        QVERIFY(queued.acceptRow(row(QStringLiteral("$queued"), 1, QStringLiteral("text"),
                                     QStringLiteral("secret body"))));
        QCOMPARE(queued.noteRedacted(QStringLiteral("$queued")),
                 ArchiveHistorySink::RedactionOutcome::QueuedScrubbed);
        acceptWrites = true;
        QVERIFY(queued.finish());
        QCOMPARE(written.size(), 1);
        const QJsonObject object = QJsonDocument::fromJson(written.first()).object();
        QCOMPARE(object.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(object.value(QStringLiteral("redacted")).toBool());
        QVERIFY(!written.first().contains("secret body"));
    }

    void heldMediaBlocksOrderUntilResolved()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        sink.configure(configFor(7, 3, true), [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        QVERIFY(sink.acceptRow(row(QStringLiteral("$pic"), 1, QStringLiteral("image"),
                                   QString(), QStringLiteral("export:7:$pic"))));
        QVERIFY(sink.acceptRow(row(QStringLiteral("$after"), 2)));
        QCOMPARE(sink.emittedCount(), 0); // head-of-line: media unresolved
        const QList<ArchiveHistorySink::PendingMedia> pending = sink.pendingMedia();
        QCOMPARE(pending.size(), 1);
        QCOMPARE(pending.first().ordinal, qint64(0));
        QCOMPARE(pending.first().mediaKey, QStringLiteral("export:7:$pic"));

        sink.resolveMedia(QStringLiteral("$pic"), MediaOutcome::Failed);
        QCOMPARE(sink.emittedCount(), 2);
        QCOMPARE(sink.tracker().room(0).mediaFailed, 1);
        const QJsonObject first = QJsonDocument::fromJson(written.at(0)).object();
        QVERIFY(!first.contains(QStringLiteral("media_ordinal")));
    }

    void writerThatNeverAcceptsAbortsAtTheBound()
    {
        ArchiveHistorySink sink;
        sink.configure(configFor(), [](const QByteArray &) { return false; });
        bool rejected = false;
        for (int i = 0; i < 5000 && !rejected; ++i) {
            rejected = !sink.acceptRow(row(QStringLiteral("$x%1").arg(i), i));
        }
        QVERIFY(rejected);
        QVERIFY(sink.aborted());
        QCOMPARE(sink.abortReason(), QStringLiteral("queue_full"));
        QVERIFY(sink.maxQueuedBytesObserved() <= 64 * 1024);
        QCOMPARE(sink.emittedCount(), 0);
    }

    void revisionBumpsOnRedactionAndEdit()
    {
        ArchiveHistorySink sink;
        sink.configure(configFor(7, 3, true), [](const QByteArray &) { return false; });
        QVERIFY(sink.acceptRow(row(QStringLiteral("$pic"), 1, QStringLiteral("image"),
                                   QString(), QStringLiteral("export:7:$pic"))));
        const quint64 before = sink.revision();
        QVERIFY(sink.revisionCurrent(QStringLiteral("$pic"), before));
        sink.noteEdited(QStringLiteral("$pic"));
        QVERIFY(!sink.revisionCurrent(QStringLiteral("$pic"), before));
        QVERIFY(sink.revision() > before);
    }
};

QTEST_MAIN(ArchiveHistorySinkTest)
#include "ArchiveHistorySinkTest.moc"
