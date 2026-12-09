#include "matrix/RustSdkMatrixClient.h"

#include "app/SettingsManager.h"
#include "support/RedactionFixture.h"

#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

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
