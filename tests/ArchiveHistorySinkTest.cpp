#include "backup/ArchiveHistorySink.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

using namespace archivebackup;

namespace {

const QString kAccount = QStringLiteral("@me:example.org");
const QString kRoom = QStringLiteral("!a:x");

QVariantMap row(const QString &eventId, qint64 ts, const QString &kind = QStringLiteral("text"),
                const QString &body = QStringLiteral("message"),
                const QString &mediaKey = QString(),
                const QString &filename = QString(), const QString &mimetype = QString(),
                qint64 size = 0)
{
    QVariantMap map;
    map.insert(QStringLiteral("eventId"), eventId);
    map.insert(QStringLiteral("sender"), QStringLiteral("@ann:example.org"));
    map.insert(QStringLiteral("senderName"), QStringLiteral("Ann"));
    map.insert(QStringLiteral("timestampMs"), ts);
    map.insert(QStringLiteral("kind"), kind);
    map.insert(QStringLiteral("body"), body);
    map.insert(QStringLiteral("mediaKey"), mediaKey);
    map.insert(QStringLiteral("filename"), filename);
    map.insert(QStringLiteral("mimetype"), mimetype);
    map.insert(QStringLiteral("size"), size);
    return map;
}

ArchiveHistorySink::Config configFor(quint64 opId = 7, quint64 generation = 3,
                                     bool includeMedia = false)
{
    ArchiveHistorySink::Config config;
    config.accountId = kAccount;
    config.generation = generation;
    config.opId = opId;
    config.roomId = kRoom;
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

bool feedPage(ArchiveHistorySink &sink, const QVariantList &rows, bool done = false,
              const QString &stopReason = QString(), qint64 undecryptableTotal = 0,
              qint64 editsUnresolved = 0)
{
    int offset = 0;
    for (int guard = 0; guard < 200000; ++guard) {
        const auto result =
            sink.acceptPage(kAccount, 7, 3, kRoom, rows.mid(offset), undecryptableTotal, done,
                            stopReason, editsUnresolved);
        if (result == ArchiveHistorySink::AcceptResult::Accepted)
            return true;
        if (result == ArchiveHistorySink::AcceptResult::Rejected)
            return false;
        offset += sink.lastPageConsumed();
        sink.drain();
    }
    return false;
}

QString writtenEventId(const QByteArray &line)
{
    return QJsonDocument::fromJson(line).object().value(QStringLiteral("event_id")).toString();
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
                return false;
            written.append(line);
            return true;
        });
        int nextId = 0;
        for (int page = 0; page < 200; ++page) {
            const bool done = page == 199;
            QVERIFY2(feedPage(sink, pageOf(nextId, 10), done,
                              done ? QStringLiteral("history_end") : QString()),
                     qPrintable(sink.abortReason()));
            nextId += 10;
        }
        for (int guard = 0; guard < 100000 && sink.waitingForDrain(); ++guard)
            sink.drain();
        QVERIFY(sink.finish());
        QCOMPARE(sink.maxQueuedBytesObserved() <= 64 * 1024, true);
        QCOMPARE(sink.emittedCount(), 2000);
        QCOMPARE(written.size(), 2000);
        for (int i = 0; i < written.size(); ++i)
            QCOMPARE(writtenEventId(written.at(i)), QStringLiteral("$e%1").arg(i));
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
        QVERIFY(feedPage(sink, pageOf(0, 2)));
        QCOMPARE(sink.acceptPage(QStringLiteral("@other:example.org"), 7, 3, kRoom,
                                 pageOf(2, 2), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(written.size(), 2);
        QCOMPARE(sink.acceptPage(kAccount, 7, 4, kRoom, pageOf(2, 2), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(sink.acceptPage(kAccount, 8, 3, kRoom, pageOf(2, 2), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, QStringLiteral("!other:x"), pageOf(2, 2), 0,
                                 false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(sink.emittedCount(), 2);
        QCOMPARE(written.size(), 2);
        sink.cancel();
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, pageOf(2, 2), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(sink.emittedCount(), 2);
        QCOMPARE(written.size(), 2);
    }

    void pageAfterDoneIsRejected()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        sink.configure(configFor(), [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        QVERIFY(feedPage(sink, pageOf(0, 3), true, QStringLiteral("history_end")));
        QVERIFY(sink.finished());
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, pageOf(3, 2), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(sink.emittedCount(), 3);
        QCOMPARE(written.size(), 3);
        QVERIFY(sink.finish());
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, pageOf(5, 1), 0, true,
                                 QStringLiteral("history_end"), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(written.size(), 3);
    }

    void duplicateDoneCannotUpgradeStalledCoverage()
    {
        ArchiveHistorySink sink;
        sink.configure(configFor(), [](const QByteArray &) { return true; });
        QVERIFY(feedPage(sink, pageOf(0, 2), true, QStringLiteral("stalled")));
        QCOMPARE(sink.tracker().room(0).incompleteReason, QStringLiteral("stalled"));
        QVERIFY(!sink.tracker().room(0).complete());
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, pageOf(2, 1), 0, true,
                                 QStringLiteral("history_end"), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(sink.tracker().room(0).incompleteReason, QStringLiteral("stalled"));
        QVERIFY(!sink.tracker().room(0).complete());
        QCOMPARE(sink.tracker().room(0).messagesObserved, 2);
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
        QVERIFY(feedPage(sink, {row(QStringLiteral("$early"), 1)}));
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
        QVERIFY(feedPage(queued, {row(QStringLiteral("$queued"), 1, QStringLiteral("text"),
                                      QStringLiteral("secret body"))}));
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

    void queuedAttachmentRedactionScrubsAndCounts()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        bool acceptWrites = false;
        sink.configure(configFor(7, 3, true), [&written, &acceptWrites](const QByteArray &line) {
            if (!acceptWrites)
                return false;
            written.append(line);
            return true;
        });
        QVERIFY(feedPage(sink, {row(QStringLiteral("$pic"), 1, QStringLiteral("image"),
                                    QStringLiteral("secret caption"),
                                    QStringLiteral("export:7:$pic"),
                                    QStringLiteral("secret-name.jpg"),
                                    QStringLiteral("image/jpeg"), 4242)}));
        QCOMPARE(sink.noteRedacted(QStringLiteral("$pic")),
                 ArchiveHistorySink::RedactionOutcome::QueuedScrubbed);
        QCOMPARE(sink.noteRedacted(QStringLiteral("$pic")),
                 ArchiveHistorySink::RedactionOutcome::QueuedScrubbed);
        QCOMPARE(sink.tracker().room(0).redacted, 1);
        QCOMPARE(sink.tracker().room(0).mediaOmitted, 1);
        acceptWrites = true;
        QVERIFY(sink.finish());
        QCOMPARE(written.size(), 1);
        const QJsonObject object = QJsonDocument::fromJson(written.first()).object();
        QCOMPARE(object.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(object.value(QStringLiteral("redacted")).toBool());
        QVERIFY(!object.contains(QStringLiteral("filename")));
        QVERIFY(!object.contains(QStringLiteral("mimetype")));
        QVERIFY(!object.contains(QStringLiteral("size")));
        QVERIFY(!object.contains(QStringLiteral("media_ordinal")));
        QVERIFY(!written.first().contains("secret caption"));
        QVERIFY(!written.first().contains("secret-name.jpg"));
        QCOMPARE(sink.tracker().room(0).redacted, 1);
        QCOMPARE(sink.tracker().room(0).mediaOmitted, 1);
        QCOMPARE(sink.tracker().room(0).messagesObserved, 1);
    }

    void redactionBeforePageArrivalScrubsLateRow()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        sink.configure(configFor(), [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        QCOMPARE(sink.noteRedacted(QStringLiteral("$late")),
                 ArchiveHistorySink::RedactionOutcome::Unknown);
        QVERIFY(feedPage(sink,
                         {row(QStringLiteral("$late"), 1, QStringLiteral("text"),
                              QStringLiteral("secret body")),
                          row(QStringLiteral("$ok"), 2)},
                         true, QStringLiteral("history_end")));
        QVERIFY(sink.finish());
        QCOMPARE(written.size(), 2);
        const QJsonObject late = QJsonDocument::fromJson(written.at(0)).object();
        QCOMPARE(late.value(QStringLiteral("event_id")).toString(), QStringLiteral("$late"));
        QCOMPARE(late.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(late.value(QStringLiteral("redacted")).toBool());
        QVERIFY(!written.at(0).contains("secret body"));
        QCOMPARE(sink.tracker().room(0).redacted, 1);
        QCOMPARE(sink.tracker().room(0).messagesObserved, 2);
        QCOMPARE(sink.tracker().room(0).firstEventId, QStringLiteral("$late"));

        ArchiveHistorySink mediaSink;
        QList<QByteArray> mediaWritten;
        mediaSink.configure(configFor(7, 3, true), [&mediaWritten](const QByteArray &line) {
            mediaWritten.append(line);
            return true;
        });
        QCOMPARE(mediaSink.noteRedacted(QStringLiteral("$latepic")),
                 ArchiveHistorySink::RedactionOutcome::Unknown);
        QVERIFY(feedPage(mediaSink,
                         {row(QStringLiteral("$latepic"), 1, QStringLiteral("image"),
                              QStringLiteral("secret caption"),
                              QStringLiteral("export:7:$latepic"),
                              QStringLiteral("secret-name.jpg"),
                              QStringLiteral("image/jpeg"), 4242)},
                         true, QStringLiteral("history_end")));
        QVERIFY(mediaSink.finish());
        QCOMPARE(mediaSink.pendingMedia().size(), 0);
        QCOMPARE(mediaSink.nextMediaOrdinal(), qint64(0));
        QCOMPARE(mediaWritten.size(), 1);
        const QJsonObject pic = QJsonDocument::fromJson(mediaWritten.first()).object();
        QCOMPARE(pic.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(pic.value(QStringLiteral("redacted")).toBool());
        QVERIFY(!pic.contains(QStringLiteral("filename")));
        QVERIFY(!pic.contains(QStringLiteral("mimetype")));
        QVERIFY(!pic.contains(QStringLiteral("size")));
        QVERIFY(!pic.contains(QStringLiteral("media_ordinal")));
        QVERIFY(!mediaWritten.first().contains("secret caption"));
        QVERIFY(!mediaWritten.first().contains("secret-name.jpg"));
        QCOMPARE(mediaSink.tracker().room(0).redacted, 1);
        QCOMPARE(mediaSink.tracker().room(0).mediaOmitted, 1);
        QCOMPARE(mediaSink.tracker().room(0).messagesObserved, 1);
    }

    void heldMediaBlocksOrderUntilResolved()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        sink.configure(configFor(7, 3, true), [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        QVERIFY(feedPage(sink, {row(QStringLiteral("$pic"), 1, QStringLiteral("image"),
                                    QString(), QStringLiteral("export:7:$pic"))}));
        QVERIFY(feedPage(sink, {row(QStringLiteral("$after"), 2)}));
        QCOMPARE(sink.emittedCount(), 0);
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

    void earlyAttachmentBeyondBoundCompletesAfterMidWalkResolve()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        ArchiveHistorySink::Config config = configFor(7, 3, true);
        config.maxQueuedBytes = 4096;
        sink.configure(config, [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        QVariantList first;
        first.append(row(QStringLiteral("$pic"), 0, QStringLiteral("image"), QString(),
                         QStringLiteral("export:7:$pic")));
        for (int i = 1; i <= 40; ++i)
            first.append(row(QStringLiteral("$e%1").arg(i), i));
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, first, 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Paused);
        QVERIFY(sink.paused());
        QVERIFY(!sink.aborted());
        QVERIFY(sink.maxQueuedBytesObserved() <= 4096);
        const int consumed = sink.lastPageConsumed();
        QVERIFY(consumed < first.size());
        sink.resolveMedia(QStringLiteral("$pic"), MediaOutcome::Included);
        QVERIFY(feedPage(sink, first.mid(consumed)));
        QVERIFY(feedPage(sink, pageOf(41, 40), true, QStringLiteral("history_end")));
        QVERIFY(sink.finish());
        QCOMPARE(sink.emittedCount(), 81);
        QCOMPARE(sink.tracker().room(0).mediaIncluded, 1);
        QCOMPARE(writtenEventId(written.at(0)), QStringLiteral("$pic"));
        QCOMPARE(writtenEventId(written.at(1)), QStringLiteral("$e1"));
        QCOMPARE(writtenEventId(written.last()), QStringLiteral("$e80"));
    }

    void writerThatNeverAcceptsAbortsAtTheBound()
    {
        ArchiveHistorySink sink;
        sink.configure(configFor(), [](const QByteArray &) { return false; });
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, pageOf(0, 600), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Paused);
        QVERIFY(sink.paused());
        QVERIFY(!sink.aborted());
        QVERIFY(sink.maxQueuedBytesObserved() <= 64 * 1024);
        QCOMPARE(sink.emittedCount(), 0);

        const QVariantMap huge = row(QStringLiteral("$huge"), 9999, QStringLiteral("text"),
                                     QString(128 * 1024, QLatin1Char('x')));
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, {huge}, 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QVERIFY(sink.aborted());
        QCOMPARE(sink.abortReason(), QStringLiteral("queue_full"));
        QVERIFY(sink.maxQueuedBytesObserved() <= 64 * 1024);
        QCOMPARE(sink.emittedCount(), 0);
    }

    void emittedIdOverflowMakesUnknownRedactionAbort()
    {
        ArchiveHistorySink sink;
        ArchiveHistorySink::Config config = configFor();
        config.maxQueuedBytes = 1024;
        sink.configure(config, [](const QByteArray &) { return true; });
        QVERIFY(feedPage(sink, pageOf(0, 100)));
        QVERIFY(sink.emittedCount() >= 100);
        QCOMPARE(sink.noteRedacted(QStringLiteral("$never-seen")),
                 ArchiveHistorySink::RedactionOutcome::AlreadyEmittedAbort);
        QVERIFY(sink.aborted());
        QCOMPARE(sink.abortReason(), QStringLiteral("redacted_after_emit"));
    }

    void writerCancellingSinkMidDrainStopsEmissions()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        int calls = 0;
        sink.configure(configFor(), [&sink, &written, &calls](const QByteArray &line) {
            ++calls;
            if (calls == 1) {
                sink.cancel();
                return true;
            }
            written.append(line);
            return true;
        });
        QVERIFY(!feedPage(sink, pageOf(0, 3)));
        QVERIFY(sink.aborted());
        QCOMPARE(sink.emittedCount(), 0);
        QCOMPARE(written.size(), 0);
        QCOMPARE(sink.queuedCount(), 0);
        sink.drain();
        QCOMPARE(sink.acceptPage(kAccount, 7, 3, kRoom, pageOf(3, 2), 0, false, QString(), 0),
                 ArchiveHistorySink::AcceptResult::Rejected);
        QCOMPARE(written.size(), 0);
        QVERIFY(!sink.finish());
    }

    void revisionBumpsOnRedactionAndEdit()
    {
        ArchiveHistorySink sink;
        sink.configure(configFor(7, 3, true), [](const QByteArray &) { return false; });
        QVERIFY(feedPage(sink, {row(QStringLiteral("$pic"), 1, QStringLiteral("image"),
                                    QString(), QStringLiteral("export:7:$pic"))}));
        const quint64 before = sink.revision();
        QVERIFY(sink.revisionCurrent(QStringLiteral("$pic"), before));
        sink.noteEdited(QStringLiteral("$pic"));
        QVERIFY(!sink.revisionCurrent(QStringLiteral("$pic"), before));
        QVERIFY(sink.revision() > before);
    }

    void tombstoneBudgetChargesDuplicateOnceAndAbortsOnDistinctOverflow()
    {
        ArchiveHistorySink sink;
        QList<QByteArray> written;
        ArchiveHistorySink::Config config = configFor();
        config.maxQueuedBytes = 256;
        sink.configure(config, [&written](const QByteArray &line) {
            written.append(line);
            return true;
        });
        for (int i = 0; i < 50; ++i)
            QCOMPARE(sink.noteRedacted(QStringLiteral("$dup")),
                     ArchiveHistorySink::RedactionOutcome::Unknown);
        QVERIFY(!sink.aborted());
        QVERIFY(feedPage(sink, {row(QStringLiteral("$dup"), 1, QStringLiteral("text"),
                                     QStringLiteral("secret body"))}));
        QCOMPARE(sink.tracker().room(0).redacted, 1);
        QCOMPARE(sink.tracker().room(0).messagesObserved, 1);
        QVERIFY(!written.first().contains("secret body"));

        ArchiveHistorySink overflow;
        overflow.configure(config, [](const QByteArray &) { return true; });
        ArchiveHistorySink::RedactionOutcome outcome =
            ArchiveHistorySink::RedactionOutcome::Unknown;
        for (int i = 0;
             outcome == ArchiveHistorySink::RedactionOutcome::Unknown && i < 500; ++i)
            outcome = overflow.noteRedacted(QStringLiteral("$unknown%1").arg(i));
        QCOMPARE(outcome, ArchiveHistorySink::RedactionOutcome::AlreadyEmittedAbort);
        QVERIFY(overflow.aborted());
        QCOMPARE(overflow.abortReason(), QStringLiteral("redacted_after_emit"));
    }
};

QTEST_MAIN(ArchiveHistorySinkTest)
#include "ArchiveHistorySinkTest.moc"
