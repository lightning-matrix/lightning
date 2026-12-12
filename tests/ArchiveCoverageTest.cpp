#include "backup/ArchiveCoverage.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

using namespace archivebackup;

namespace {

QVariantMap row(const QString &eventId, const QString &kind, qint64 ts,
                const QString &body = QStringLiteral("hello"))
{
    QVariantMap map;
    map.insert(QStringLiteral("eventId"), eventId);
    map.insert(QStringLiteral("sender"), QStringLiteral("@ann:example.org"));
    map.insert(QStringLiteral("senderName"), QStringLiteral("Ann"));
    map.insert(QStringLiteral("timestampMs"), ts);
    map.insert(QStringLiteral("kind"), kind);
    map.insert(QStringLiteral("body"), body);
    map.insert(QStringLiteral("mediaKey"), QStringLiteral("export:1:$secret"));
    return map;
}

}

class ArchiveCoverageTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void historyEndIsCompleteAndStallIsNot()
    {
        ArchiveCoverageTracker tracker;
        tracker.beginRoom(0, QStringLiteral("!a:x"), QStringLiteral("Alpha"));
        tracker.observeRow(0, row(QStringLiteral("$new"), QStringLiteral("text"), 200));
        tracker.observeRow(0, row(QStringLiteral("$old"), QStringLiteral("text"), 100));
        tracker.finishRoom(0, QStringLiteral("history_end"), 0, 0);
        QVERIFY(tracker.complete());
        QCOMPARE(tracker.room(0).firstEventId, QStringLiteral("$old"));
        QCOMPARE(tracker.room(0).lastEventId, QStringLiteral("$new"));

        tracker.beginRoom(1, QStringLiteral("!b:x"), QStringLiteral("Beta"));
        tracker.finishRoom(1, QStringLiteral("stalled"), 0, 0);
        QVERIFY(!tracker.complete());
        QCOMPARE(tracker.room(1).incompleteReason, QStringLiteral("stalled"));

        tracker.beginRoom(2, QStringLiteral("!c:x"), QStringLiteral("Cap"));
        tracker.finishRoom(2, QStringLiteral("cap"), 0, 0);
        QCOMPARE(tracker.room(2).incompleteReason, QStringLiteral("cap"));
        QVERIFY(!tracker.room(2).complete());
    }

    void undecryptableRedactedAndEditsAreCountedNotOmitted()
    {
        ArchiveCoverageTracker tracker;
        tracker.beginRoom(0, QStringLiteral("!a:x"), QStringLiteral("Alpha"));
        tracker.observeRow(0, row(QStringLiteral("$1"), QStringLiteral("undecryptable"), 10));
        tracker.observeRow(0, row(QStringLiteral("$2"), QStringLiteral("redacted"),
                                  20, QStringLiteral("was here")));
        tracker.finishRoom(0, QStringLiteral("start"), 1, 3);
        const RoomCoverage coverage = tracker.room(0);
        QCOMPARE(coverage.undecryptable, 1);
        QCOMPARE(coverage.redacted, 1);
        QCOMPARE(coverage.unresolvedEdits, 3);
        QVERIFY(coverage.complete());

        const QJsonObject redacted = recordFromWalkRow(
            row(QStringLiteral("$2"), QStringLiteral("redacted"), 20,
                QStringLiteral("must not survive")),
            QStringLiteral("!a:x"), -1);
        QCOMPARE(redacted.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(redacted.value(QStringLiteral("redacted")).toBool());

        const QJsonObject undecryptable = recordFromWalkRow(
            row(QStringLiteral("$1"), QStringLiteral("undecryptable"), 10,
                QStringLiteral("must not survive")),
            QStringLiteral("!a:x"), -1);
        QCOMPARE(undecryptable.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(undecryptable.value(QStringLiteral("undecryptable")).toBool());
    }

    void recordEscapesBodyAndNeverCarriesHandlesOrHtml()
    {
        QVariantMap edited = row(QStringLiteral("$1"), QStringLiteral("image"), 10,
                                 QStringLiteral("a \"quoted\"\nsecond line <b>x</b>"));
        edited.insert(QStringLiteral("formattedBody"),
                      QStringLiteral("<p>hostile</p>"));
        edited.insert(QStringLiteral("edited"), true);
        edited.insert(QStringLiteral("replacedBy"), QStringLiteral("$edit1"));
        edited.insert(QStringLiteral("replyTo"), QStringLiteral("$parent"));
        edited.insert(QStringLiteral("filename"), QStringLiteral("photo.png"));
        edited.insert(QStringLiteral("mimetype"), QStringLiteral("image/png"));
        edited.insert(QStringLiteral("size"), qint64(42));

        const QByteArray line = recordLineFromWalkRow(edited, QStringLiteral("!a:x"), 7);
        QVERIFY(isValidRecordLine(line));
        QVERIFY(!line.contains("export:1"));
        QVERIFY(!line.contains("hostile"));
        QVERIFY(!line.contains("formatted"));
        const QJsonObject parsed = QJsonDocument::fromJson(line).object();
        QCOMPARE(parsed.value(QStringLiteral("body")).toString(),
                 edited.value(QStringLiteral("body")).toString());
        QCOMPARE(parsed.value(QStringLiteral("media_ordinal")).toInt(), 7);
        QCOMPARE(parsed.value(QStringLiteral("relations"))
                     .toObject()
                     .value(QStringLiteral("replaced_by"))
                     .toString(),
                 QStringLiteral("$edit1"));
        QCOMPARE(parsed.value(QStringLiteral("relations"))
                     .toObject()
                     .value(QStringLiteral("reply_to"))
                     .toString(),
                 QStringLiteral("$parent"));
    }

    void sameCountsDifferentBytesFailDigestVerification()
    {
        const QList<EntryDigest> expected{
            { QStringLiteral("rooms/0.jsonl"), 10, QStringLiteral("aa") },
            { QStringLiteral("format.json"), 5, QStringLiteral("bb") },
        };
        QList<EntryDigest> actual = expected;
        QVERIFY(verifyEntryDigests(expected, actual));
        actual[0].sha256 = QStringLiteral("cc");
        QVERIFY(!verifyEntryDigests(expected, actual));
        actual = expected;
        actual[0].bytes = 11;
        QVERIFY(!verifyEntryDigests(expected, actual));
        actual.removeFirst();
        QVERIFY(!verifyEntryDigests(expected, actual));
    }

    void unsupportedManifestVersionsAreRejected()
    {
        QVERIFY(manifestVersionSupported(QJsonObject{ { QStringLiteral("version"), 1 } }));
        QVERIFY(!manifestVersionSupported(QJsonObject{ { QStringLiteral("version"), 2 } }));
        QVERIFY(!manifestVersionSupported(QJsonObject{ { QStringLiteral("version"), 0 } }));
        QVERIFY(!manifestVersionSupported(QJsonObject()));
    }

    void mediaOutcomesAndGapsAreTruthful()
    {
        ArchiveCoverageTracker tracker;
        tracker.beginRoom(0, QStringLiteral("!a:x"), QStringLiteral("Alpha"));
        tracker.noteMedia(0, MediaOutcome::Included);
        tracker.noteMedia(0, MediaOutcome::Failed);
        tracker.noteMedia(0, MediaOutcome::Omitted);
        tracker.noteMedia(0, MediaOutcome::Omitted);
        tracker.noteGap(0, QStringLiteral("server-expired"));
        tracker.finishRoom(0, QStringLiteral("history_end"), 0, 0);
        QCOMPARE(tracker.room(0).mediaIncluded, 1);
        QCOMPARE(tracker.totalMediaFailed(), 1);
        QCOMPARE(tracker.totalMediaOmitted(), 2);
        QCOMPARE(tracker.room(0).gaps, QStringList{ QStringLiteral("server-expired") });
        QCOMPARE(tracker.room(0).incompleteReason, QStringLiteral("gap"));
        QVERIFY(!tracker.room(0).complete());
        const QJsonObject json = roomCoverageJson(tracker.room(0));
        QCOMPARE(json.value(QStringLiteral("media_omitted")).toInt(), 2);
        QVERIFY(!json.value(QStringLiteral("complete")).toBool());
    }

    void mediaFailureAloneDoesNotDefeatHistoryCompleteness()
    {
        ArchiveCoverageTracker tracker;
        tracker.beginRoom(0, QStringLiteral("!a:x"), QStringLiteral("Alpha"));
        tracker.noteMedia(0, MediaOutcome::Failed);
        tracker.noteMedia(0, MediaOutcome::Omitted);
        tracker.noteMedia(0, MediaOutcome::Omitted);
        tracker.finishRoom(0, QStringLiteral("history_end"), 0, 0);
        QCOMPARE(tracker.room(0).incompleteReason, QString());
        QVERIFY(tracker.room(0).complete());
        const QJsonObject json = roomCoverageJson(tracker.room(0));
        QVERIFY(json.value(QStringLiteral("complete")).toBool());
        QCOMPARE(json.value(QStringLiteral("media_failed")).toInt(), 1);
        QCOMPARE(json.value(QStringLiteral("media_omitted")).toInt(), 2);
    }

    void unfinishedRoomIsNeverComplete()
    {
        ArchiveCoverageTracker tracker;
        tracker.beginRoom(0, QStringLiteral("!a:x"), QStringLiteral("Alpha"));
        tracker.observeRow(0, row(QStringLiteral("$1"), QStringLiteral("text"), 10));
        QVERIFY(!tracker.complete());
        QCOMPARE(tracker.room(0).incompleteReason, QStringLiteral("not_finished"));
        QVERIFY(!ArchiveCoverageTracker().complete());
    }

    void recordLineValidationRejectsBadShapes()
    {
        const QByteArray valid = recordLineFromWalkRow(
            row(QStringLiteral("$1"), QStringLiteral("text"), 10), QStringLiteral("!a:x"), -1);
        QVERIFY(isValidRecordLine(valid));
        const QJsonObject base = QJsonDocument::fromJson(valid).object();
        const auto lineOf = [](const QJsonObject &object) {
            return QJsonDocument(object).toJson(QJsonDocument::Compact);
        };

        QJsonObject version2 = base;
        version2.insert(QStringLiteral("version"), 2);
        QVERIFY(!isValidRecordLine(lineOf(version2)));

        QJsonObject noVersion = base;
        noVersion.remove(QStringLiteral("version"));
        QVERIFY(!isValidRecordLine(lineOf(noVersion)));

        QJsonObject noType = base;
        noType.remove(QStringLiteral("type"));
        QVERIFY(!isValidRecordLine(lineOf(noType)));

        QJsonObject wrongType = base;
        wrongType.insert(QStringLiteral("type"), QStringLiteral("other"));
        QVERIFY(!isValidRecordLine(lineOf(wrongType)));

        QJsonObject noRoom = base;
        noRoom.remove(QStringLiteral("room_id"));
        QVERIFY(!isValidRecordLine(lineOf(noRoom)));

        QJsonObject noEvent = base;
        noEvent.remove(QStringLiteral("event_id"));
        QVERIFY(!isValidRecordLine(lineOf(noEvent)));

        QJsonObject redactedWithBody = base;
        redactedWithBody.insert(QStringLiteral("redacted"), true);
        redactedWithBody.insert(QStringLiteral("body"), QStringLiteral("secret"));
        QVERIFY(!isValidRecordLine(lineOf(redactedWithBody)));

        QJsonObject undecryptableWithBody = base;
        undecryptableWithBody.insert(QStringLiteral("undecryptable"), true);
        undecryptableWithBody.insert(QStringLiteral("body"), QStringLiteral("secret"));
        QVERIFY(!isValidRecordLine(lineOf(undecryptableWithBody)));

        QJsonObject negativeOrdinal = base;
        negativeOrdinal.insert(QStringLiteral("media_ordinal"), -1);
        QVERIFY(!isValidRecordLine(lineOf(negativeOrdinal)));

        QJsonObject oversized = base;
        oversized.insert(QStringLiteral("body"), QString(kMaxRecordBytes + 1, QLatin1Char('x')));
        QVERIFY(lineOf(oversized).size() > kMaxRecordBytes);
        QVERIFY(!isValidRecordLine(lineOf(oversized)));

        QVERIFY(!isValidRecordLine(QByteArray()));
        QByteArray withNewline = valid;
        withNewline.append('\n');
        QVERIFY(!isValidRecordLine(withNewline));
    }

    void duplicateEntryNamesMatchDistinctActualEntries()
    {
        const QList<EntryDigest> expected{
            { QStringLiteral("rooms/0.jsonl"), 10, QStringLiteral("aa") },
            { QStringLiteral("rooms/0.jsonl"), 10, QStringLiteral("aa") },
        };
        QVERIFY(verifyEntryDigests(expected, expected));
        QList<EntryDigest> actual = expected;
        actual[1].bytes = 99;
        actual[1].sha256 = QStringLiteral("cc");
        QVERIFY(!verifyEntryDigests(expected, actual));
    }

    void stopReasonMatrixIsStoredAndHonest()
    {
        ArchiveCoverageTracker tracker;

        tracker.beginRoom(0, QStringLiteral("!a:x"), QStringLiteral("A"), 1000, 0);
        tracker.finishRoom(0, QStringLiteral("date"), 0, 0);
        RoomCoverage dateFrom = tracker.room(0);
        QVERIFY(!dateFrom.readableStartReached);
        QCOMPARE(dateFrom.incompleteReason, QStringLiteral("date"));
        QCOMPARE(dateFrom.stopReason, QStringLiteral("date"));
        QCOMPARE(dateFrom.requestedFromMs, qint64(1000));
        QVERIFY(!dateFrom.complete());
        QCOMPARE(roomCoverageJson(dateFrom).value(QStringLiteral("stop_reason")).toString(),
                 QStringLiteral("date"));
        QVERIFY(!roomCoverageJson(dateFrom).value(QStringLiteral("readable_start_reached")).toBool());
        QVERIFY(!roomCoverageJson(dateFrom).value(QStringLiteral("complete")).toBool());

        tracker.beginRoom(1, QStringLiteral("!b:x"), QStringLiteral("B"), 0, 0);
        tracker.finishRoom(1, QStringLiteral("date"), 0, 0);
        const RoomCoverage dateZero = tracker.room(1);
        QVERIFY(!dateZero.readableStartReached);
        QCOMPARE(dateZero.incompleteReason, QStringLiteral("date"));
        QCOMPARE(dateZero.stopReason, QStringLiteral("date"));
        QVERIFY(!dateZero.complete());

        tracker.beginRoom(2, QStringLiteral("!c:x"), QStringLiteral("C"), 1000, 0);
        tracker.finishRoom(2, QStringLiteral("limit"), 0, 0);
        const RoomCoverage limit = tracker.room(2);
        QVERIFY(!limit.readableStartReached);
        QCOMPARE(limit.incompleteReason, QStringLiteral("limit"));
        QCOMPARE(limit.stopReason, QStringLiteral("limit"));
        QVERIFY(!limit.complete());
        QCOMPARE(roomCoverageJson(limit).value(QStringLiteral("stop_reason")).toString(),
                 QStringLiteral("limit"));

        tracker.beginRoom(3, QStringLiteral("!d:x"), QStringLiteral("D"), 1000, 0);
        tracker.finishRoom(3, QStringLiteral("mystery"), 0, 0);
        const RoomCoverage unknown = tracker.room(3);
        QVERIFY(!unknown.readableStartReached);
        QCOMPARE(unknown.incompleteReason, QStringLiteral("network"));
        QCOMPARE(unknown.stopReason, QStringLiteral("mystery"));
        QVERIFY(!unknown.complete());
        QCOMPARE(roomCoverageJson(unknown).value(QStringLiteral("stop_reason")).toString(),
                 QStringLiteral("mystery"));

        tracker.beginRoom(4, QStringLiteral("!e:x"), QStringLiteral("E"), 1000, 0);
        tracker.finishRoom(4, QString(), 0, 0);
        const RoomCoverage empty = tracker.room(4);
        QVERIFY(!empty.readableStartReached);
        QCOMPARE(empty.incompleteReason, QStringLiteral("not_finished"));
        QCOMPARE(empty.stopReason, QString());
        QVERIFY(!empty.complete());
        const QJsonObject emptyJson = roomCoverageJson(empty);
        QVERIFY(emptyJson.contains(QStringLiteral("stop_reason")));
        QCOMPARE(emptyJson.value(QStringLiteral("stop_reason")).toString(), QString());
    }

    void redactedAndUndecryptableRowsCarryNoMediaFields()
    {
        for (const QString &kind : { QStringLiteral("redacted"), QStringLiteral("undecryptable") }) {
            QVariantMap mediaRow = row(QStringLiteral("$x"), kind, 10,
                                       QStringLiteral("secret body"));
            mediaRow.insert(QStringLiteral("filename"), QStringLiteral("photo.png"));
            mediaRow.insert(QStringLiteral("mimetype"), QStringLiteral("image/png"));
            mediaRow.insert(QStringLiteral("size"), qint64(42));
            const QJsonObject record = recordFromWalkRow(mediaRow, QStringLiteral("!a:x"), 3);
            QCOMPARE(record.value(QStringLiteral("body")).toString(), QString());
            QVERIFY(!record.contains(QStringLiteral("media_ordinal")));
            QVERIFY(!record.contains(QStringLiteral("filename")));
            QVERIFY(!record.contains(QStringLiteral("mimetype")));
            QVERIFY(!record.contains(QStringLiteral("size")));
        }
    }
};

QTEST_MAIN(ArchiveCoverageTest)
#include "ArchiveCoverageTest.moc"
