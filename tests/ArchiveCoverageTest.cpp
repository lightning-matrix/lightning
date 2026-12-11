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
    }

    void recordEscapesBodyAndNeverCarriesHandlesOrHtml()
    {
        QVariantMap edited = row(QStringLiteral("$1"), QStringLiteral("text"), 10,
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
        const QJsonObject json = roomCoverageJson(tracker.room(0));
        QCOMPARE(json.value(QStringLiteral("media_omitted")).toInt(), 2);
        QVERIFY(json.value(QStringLiteral("complete")).toBool());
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
};

QTEST_MAIN(ArchiveCoverageTest)
#include "ArchiveCoverageTest.moc"
