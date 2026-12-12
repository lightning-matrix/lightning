#include "matrix/RustSdkMatrixClient.h"

#include "app/SettingsManager.h"
#include "models/TimelineModel.h"
#include "support/RedactionFixture.h"

#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

namespace {

QJsonObject syncEnvelope(const QString &type, const QJsonObject &event,
                         const QString &room = redaction_fixture::kRoom)
{
    return QJsonObject{
        { QStringLiteral("type"), type },
        { QStringLiteral("room_id"), room },
        { QStringLiteral("event"), event },
    };
}

QJsonObject syncEvent(const QString &eventId, const QString &body)
{
    return QJsonObject{
        { QStringLiteral("event_id"), eventId },
        { QStringLiteral("sender"), redaction_fixture::kSender },
        { QStringLiteral("body"), body },
        { QStringLiteral("msgtype"), QStringLiteral("text") },
        { QStringLiteral("timestamp_ms"), double(redaction_fixture::kTimestampMs) },
        { QStringLiteral("is_encrypted"), true },
        { QStringLiteral("is_decrypted"), true },
    };
}

QJsonObject undecryptableEvent(const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("event_id"), eventId },
        { QStringLiteral("sender"), redaction_fixture::kSender },
        { QStringLiteral("body"), QString() },
        { QStringLiteral("msgtype"), QStringLiteral("encrypted") },
        { QStringLiteral("timestamp_ms"), double(redaction_fixture::kTimestampMs) },
        { QStringLiteral("is_encrypted"), true },
        { QStringLiteral("undecryptable"), true },
    };
}

}

class RedactionSignalTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aDuplicateDirectRedactionEmitsOnce()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        client.handleRustEventForTest(redaction_fixture::redaction());
        client.handleRustEventForTest(redaction_fixture::redaction());

        QCOMPARE(redactions.count(), 1);
        QCOMPARE(redactions.at(0).at(1).toString(), redaction_fixture::kEvent);
    }

    void aStaleDiffAfterTheDirectRedactionEmitsNothing()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        client.handleRustEventForTest(redaction_fixture::redaction());
        QCOMPARE(redactions.count(), 1);

        client.m_timelineTrackers[redaction_fixture::kRoom].request(redaction_fixture::kRoom);
        client.handleRustEventForTest(redaction_fixture::timelineReset(
            redaction_fixture::kRoom,
            QJsonArray{ redaction_fixture::item() }));
        client.handleRustEventForTest(redaction_fixture::timelineDiff(
            redaction_fixture::kRoom, 1, QStringLiteral("set"), 0,
            redaction_fixture::item(redaction_fixture::kEvent, QString(), true)));

        QCOMPARE(redactions.count(), 1);
    }

    void aDirectRedactionOfALoadedRowEmitsOnceWithoutADiff()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        client.m_timelineTrackers[redaction_fixture::kRoom].request(redaction_fixture::kRoom);
        client.handleRustEventForTest(redaction_fixture::timelineReset(
            redaction_fixture::kRoom,
            QJsonArray{ redaction_fixture::item() }));
        client.handleRustEventForTest(redaction_fixture::redaction());
        QCOMPARE(redactions.count(), 1);

        client.handleRustEventForTest(redaction_fixture::timelineReset(
            redaction_fixture::kRoom,
            QJsonArray{ redaction_fixture::item(
                redaction_fixture::kEvent, QString(), true) },
            2));
        client.handleRustEventForTest(redaction_fixture::redaction());
        QCOMPARE(redactions.count(), 1);
    }

    void aMatchingDiffAfterTheDirectRedactionCannotDuplicateIt()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        client.m_timelineTrackers[redaction_fixture::kRoom].request(redaction_fixture::kRoom);
        client.handleRustEventForTest(redaction_fixture::timelineReset(
            redaction_fixture::kRoom,
            QJsonArray{ redaction_fixture::item() }));
        client.handleRustEventForTest(redaction_fixture::redaction());
        QCOMPARE(redactions.count(), 1);

        client.handleRustEventForTest(redaction_fixture::timelineReset(
            redaction_fixture::kRoom,
            QJsonArray{ redaction_fixture::item() }, 2));
        client.handleRustEventForTest(redaction_fixture::timelineDiff(
            redaction_fixture::kRoom, 2, QStringLiteral("set"), 0,
            redaction_fixture::item(redaction_fixture::kEvent, QString(), true)));

        QCOMPARE(redactions.count(), 1);
    }

    void aSigningOutRedactionLeavesTheStateUntouched()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 oldGeneration = client.m_lifecycle.beginSession();
        client.m_undecryptableSeen.insert(redaction_fixture::kEvent, false);
        client.m_timelines[redaction_fixture::kRoom] =
            QList<TimelineEvent>{ redaction_fixture::event() };
        client.m_lifecycle.beginSignOut(oldGeneration);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        client.handleRustEvent(redaction_fixture::redaction(), oldGeneration);

        QCOMPARE(redactions.count(), 0);
        QVERIFY(client.m_undecryptableSeen.contains(redaction_fixture::kEvent));
        QCOMPARE(client.m_timelines.value(redaction_fixture::kRoom).size(), 1);
        QCOMPARE(client.m_timelines.value(redaction_fixture::kRoom).first().body,
                 QStringLiteral("fixture body"));
        QVERIFY(!client.m_timelines.value(redaction_fixture::kRoom).first().redacted);
    }

    void theSameEventInTheNextGenerationIsSignalledAgain()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        client.handleRustEvent(redaction_fixture::redaction(),
                               client.m_lifecycle.beginSession());
        client.handleRustEvent(redaction_fixture::redaction(),
                               client.m_lifecycle.beginSession());

        QCOMPARE(redactions.count(), 2);
    }

    void aMissedSubscriberDiffCannotRestoreTheOpenProjection()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        TimelineModel model;
        const QString room = redaction_fixture::kRoom;
        const QString id = redaction_fixture::kEvent;
        model.setClient(&client);
        model.setRoomId(room);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);

        const auto row = redaction_fixture::item();
        auto kept = redaction_fixture::item(
            QStringLiteral("$kept"), QStringLiteral("unrelated body"));
        kept.insert(QStringLiteral("reply_to_event_id"), id);
        kept.insert(QStringLiteral("reply_to_preview"), QStringLiteral("fixture body"));
        client.m_timelineTrackers[room].request(room);
        client.handleRustEventForTest(redaction_fixture::timelineReset(
            room, QJsonArray{row, kept}));
        QCOMPARE(model.visibleTextForEvent(id), QStringLiteral("fixture body"));

        client.handleRustEventForTest(redaction_fixture::redaction());
        QCOMPARE(redactions.count(), 1);
        QVERIFY(model.visibleTextForEvent(id).isEmpty());

        client.handleRustEventForTest(redaction_fixture::timelineDiff(
            room, 1, QStringLiteral("set"), 0, row));
        QVERIFY(model.visibleTextForEvent(id).isEmpty());

        client.m_timelineTrackers[room].request(room);
        client.handleRustEventForTest(redaction_fixture::timelineReset(
            room, QJsonArray{row, kept}, 2));
        QVERIFY(model.visibleTextForEvent(id).isEmpty());
        QVERIFY(model.messageDetails(id).value(QStringLiteral("redacted")).toBool());
        QCOMPARE(model.visibleTextForEvent(QStringLiteral("$kept")),
                 QStringLiteral("unrelated body"));
        const auto rows = client.timeline(room);
        QCOMPARE(rows.size(), 2);
        QVERIFY(rows.at(1).replyToPreview.isEmpty());
        QCOMPARE(redactions.count(), 1);
    }

    void aLateDecryptionOfAnAlreadyRedactedEventIsNotAnnounced()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);
        QSignalSpy appended(&client, &MatrixClient::eventAppended);
        QSignalSpy decrypted(&client, &MatrixClient::eventDecrypted);

        client.handleRustEventForTest(redaction_fixture::redaction());
        QCOMPARE(redactions.count(), 1);

        // The original arrives only after its redaction (cache replay or a gap
        // fill), then decrypts. Neither may announce it again.
        client.handleRustEventForTest(syncEnvelope(
            QStringLiteral("timeline_event"),
            undecryptableEvent(redaction_fixture::kEvent)));
        QCOMPARE(appended.count(), 0);

        client.handleRustEventForTest(syncEnvelope(
            QStringLiteral("event_decrypted"),
            syncEvent(redaction_fixture::kEvent,
                      QStringLiteral("late plaintext"))));
        QCOMPARE(decrypted.count(), 0);
    }

    void aLateDecryptionFromThePreviousSessionIsNotAnnounced()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 oldGeneration = client.m_lifecycle.beginSession();
        client.handleRustEvent(
            syncEnvelope(QStringLiteral("timeline_event"),
                         undecryptableEvent(redaction_fixture::kEvent)),
            oldGeneration);
        client.m_lifecycle.beginSignOut(oldGeneration);

        QSignalSpy decrypted(&client, &MatrixClient::eventDecrypted);
        client.handleRustEvent(
            syncEnvelope(QStringLiteral("event_decrypted"),
                         syncEvent(redaction_fixture::kEvent,
                                   QStringLiteral("stale plaintext"))),
            oldGeneration);

        QCOMPARE(decrypted.count(), 0);
    }

    void aRejectedRedactionRequestEmitsNoSignal()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy redactions(&client, &MatrixClient::eventRedacted);
        QSignalSpy finished(&client, &MatrixClient::redactionFinished);

        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"),
              QStringLiteral("timeline_redaction_finished") },
            { QStringLiteral("room_id"), redaction_fixture::kRoom },
            { QStringLiteral("event_id"), redaction_fixture::kEvent },
            { QStringLiteral("ok"), false },
            { QStringLiteral("category"), QStringLiteral("rejected") },
        });

        QCOMPARE(redactions.count(), 0);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(2).toBool(), false);
    }
};

QTEST_MAIN(RedactionSignalTest)
#include "RedactionSignalTest.moc"
