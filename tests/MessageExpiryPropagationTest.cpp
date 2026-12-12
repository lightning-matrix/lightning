#include "app/MessageExpiryController.h"
#include "app/SavedMessagesController.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "media/MediaBridge.h"
#include "models/AccountActivityModel.h"
#include "models/ActivityModel.h"
#include "models/MessageSearchController.h"
#include "models/TimelineModel.h"
#include "models/UnifiedInboxModel.h"
#include "support/RedactionFixture.h"

#include <QBuffer>
#include <QFile>
#include <QHash>
#include <QImage>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

namespace {

const QString kAccount = QStringLiteral("@alice:example.org");
constexpr qint64 kNow = 1'800'000'000'000;

QByteArray pngBytes()
{
    QImage image(2, 2, QImage::Format_RGB32);
    image.fill(Qt::red);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

class PropagationClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    using MockMatrixClient::MockMatrixClient;

    QString currentUserId() const override { return kAccount; }
    bool supportsAccountPrefs() const override { return true; }

    void readAccountPref(const QString &type) override
    {
        const bool present = m_prefs.contains(type);
        const QVariantMap content = m_prefs.value(type);
        QTimer::singleShot(0, this, [this, type, present, content] {
            Q_EMIT accountPrefRead(type, present, content);
        });
    }
    void writeAccountPref(const QString &type, const QVariantMap &content) override
    {
        m_prefs.insert(type, content);
        QTimer::singleShot(0, this, [this, type] {
            Q_EMIT accountPrefWritten(type, true, QString());
        });
    }
    quint64 requestEventSource(const QString &roomId,
                               const QString &eventId) override
    {
        const quint64 op = ++m_sourceOp;
        QTimer::singleShot(0, this, [this, op, roomId, eventId] {
            Q_EMIT eventSourceReceived(
                roomId, eventId, true,
                QStringLiteral(
                    "{\"type\":\"m.room.message\",\"sender\":\"@bob:example.org\","
                    "\"content\":{\"msgtype\":\"m.text\",\"body\":\"fixture body\"}}"),
                QVariantMap{ { QStringLiteral("opId"), op } });
        });
        return op;
    }
    quint64 fetchMedia(const QString &mediaKey, int kind, int) override
    {
        const quint64 op = ++m_mediaOp;
        QTimer::singleShot(0, this, [this, op, mediaKey, kind] {
            Q_EMIT mediaReady(op, mediaKey, kind, pngBytes(),
                              QStringLiteral("image/png"),
                              QStringLiteral("fixture.png"));
        });
        return op;
    }

private:
    QHash<QString, QVariantMap> m_prefs;
    quint64 m_sourceOp = 0;
    quint64 m_mediaOp = 5'000'000;
};

TimelineEvent ownEvent()
{
    TimelineEvent event = redaction_fixture::event(
        redaction_fixture::kEvent, QStringLiteral("fixture body"),
        redaction_fixture::kRoom);
    event.sender = kAccount;
    event.status = TimelineEvent::Sent;
    return event;
}

void confirmRemoval(PropagationClient &client,
                    MessageExpiryController &controller,
                    const QString &storePath, const QString &threadRootId)
{
    client.setScheduledRedactionSupportedForTest(true);
    client.setLoggedInForTest(true);
    client.setConnectionStateForTest(MatrixClient::Syncing);
    controller.setClient(&client);
    controller.setNowForTest(kNow);
    controller.setEnabled(true);
    QVERIFY(controller.openFor(kAccount, storePath));
    QCOMPARE(controller
                 .schedule(redaction_fixture::kRoom,
                           { redaction_fixture::kEvent }, threadRootId, kNow)
                 .value(QStringLiteral("status"))
                 .toString(),
             QStringLiteral("ok"));
    controller.runDueForTest();
    QCOMPARE(client.scheduledRedactionCallsForTest(), 1);
    const QString jobId = controller.pending()
                              .first()
                              .toMap()
                              .value(QStringLiteral("jobId"))
                              .toString();
    client.deliverScheduledRedactionForTest(
        client.lastScheduledRedactionOpForTest(), true, QString());
    QCOMPARE(controller.jobStateForTest(jobId), ExpiryJob::State::Confirmed);
}

} // namespace

class MessageExpiryPropagationTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void aConfirmedScheduledRemovalReachesEveryProjection()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PropagationClient client;
        client.setSupportsMediaBridgeForTest(true);
        client.setScheduledRedactionSupportedForTest(true);
        client.setLoggedInForTest(true);
        client.setConnectionStateForTest(MatrixClient::Syncing);

        const QString room = redaction_fixture::kRoom;
        const QString eventId = redaction_fixture::kEvent;
        const QString threadId = MatrixClient::threadTimelineId(room, eventId);
        const TimelineEvent own = ownEvent();
        TimelineEvent survivor = own;
        survivor.eventId = QStringLiteral("$survivor:example.org");

        TimelineModel mainTimeline;
        mainTimeline.setClient(&client);
        mainTimeline.setRoomId(room);
        TimelineModel threadTimeline;
        threadTimeline.setClient(&client);
        threadTimeline.setRoomId(threadId);
        client.resetTimelineForTest(room, { own, survivor }, 0);
        client.resetTimelineForTest(threadId, { own }, 0);
        QCOMPARE(mainTimeline.rowCount(), 2);
        QCOMPARE(threadTimeline.rowCount(), 1);

        MessageSearchController search;
        search.setClient(&client);
        search.setSource(QStringLiteral("local"));
        search.setRoomId(room);
        search.setDebounceMs(0);
        search.setQuery(QStringLiteral("fixture"));
        QTRY_COMPARE(search.state(), QStringLiteral("results"));
        QCOMPARE(search.rowCount(), 2);

        SavedMessagesController saved;
        saved.setClient(&client);
        QTRY_VERIFY(saved.loaded());
        saved.save(room, eventId, QString());
        QTRY_COMPARE(saved.count(), 1);
        QTRY_VERIFY(!saved.busy());
        saved.resolveVisible();
        QTRY_COMPARE(saved.entries().first().toMap()
                         .value(QStringLiteral("preview")).toString(),
                     QStringLiteral("fixture body"));

        ActivityModel activity;
        activity.setClient(&client);
        QVERIFY(activity.noteReaction(
            room, QStringLiteral("Fixture room"), QStringLiteral("$reaction"),
            eventId, QStringLiteral("@bob:example.org"), QStringLiteral("Bob"),
            QStringLiteral("👍"), redaction_fixture::kTimestampMs, true));
        QCOMPARE(activity.count(), 1);

        AccountActivityModel accountActivity;
        UnifiedInboxModel inbox(&accountActivity);
        accountActivity.setActiveUserId(QStringLiteral("@carol:example.org"));
        accountActivity.setLiveState(kAccount, AccountActivityModel::Running);
        UnifiedInboxModel::Entry entry;
        entry.accountUserId = kAccount;
        entry.accountLabel = QStringLiteral("alice");
        entry.roomId = room;
        entry.roomName = QStringLiteral("Fixture room");
        entry.senderId = QStringLiteral("@bob:example.org");
        entry.senderName = QStringLiteral("Bob");
        entry.preview = QStringLiteral("fixture body");
        entry.eventId = eventId;
        entry.timestampMs = redaction_fixture::kTimestampMs;
        QVERIFY(inbox.add(1, entry));
        QCOMPARE(inbox.count(), 1);

        MediaBridge bridge;
        bridge.setClient(&client);
        bridge.mediaSource(eventId, QStringLiteral("full"));
        QTRY_VERIFY(
            !bridge.cachedSource(QStringLiteral("full:") + eventId).isEmpty());

        // The app's redaction fan-out for the local index and the media cache;
        // the models subscribe themselves.
        QObject::connect(&client, &MatrixClient::eventRedacted, &client,
                         [&client](const QString &, const QString &id) {
            client.forgetIndexedEvent(id);
        });
        QObject::connect(&client, &MatrixClient::eventRedacted, &bridge,
                         &MediaBridge::invalidateEvent);
        QObject::connect(&client, &MatrixClient::eventRedacted, &inbox,
                         [&inbox](const QString &, const QString &id) {
            inbox.dropEvent(kAccount, id, true);
        });

        MessageExpiryController controller;
        confirmRemoval(client, controller, dir.path() +
                                              QStringLiteral("/message-expiry.json"),
                       eventId);

        // The sync path still has to deliver the redaction itself; a confirmed
        // request is not a second invalidation.
        Q_EMIT client.eventRedacted(room, eventId);
        TimelineEvent gone = own;
        gone.redacted = true;
        gone.body.clear();
        Q_EMIT client.eventChangedAt(threadId, 0, gone);

        QCOMPARE(mainTimeline.data(mainTimeline.index(0),
                                   TimelineModel::RedactedRole).toBool(),
                 true);
        QVERIFY(!mainTimeline.data(mainTimeline.index(0),
                                   TimelineModel::BodyRole)
                     .toString()
                     .contains(QStringLiteral("fixture body")));
        QCOMPARE(threadTimeline.data(threadTimeline.index(0),
                                     TimelineModel::RedactedRole).toBool(),
                 true);
        QVERIFY(!threadTimeline.data(threadTimeline.index(0),
                                     TimelineModel::BodyRole)
                     .toString()
                     .contains(QStringLiteral("fixture body")));

        QCOMPARE(search.rowCount(), 1);
        // A fresh view cannot mask a missing index tombstone with its own guard.
        MessageSearchController reopenedSearch;
        reopenedSearch.setClient(&client);
        reopenedSearch.setSource(QStringLiteral("local"));
        reopenedSearch.setRoomId(room);
        reopenedSearch.setDebounceMs(0);
        reopenedSearch.setQuery(QStringLiteral("fixture"));
        QTRY_COMPARE(reopenedSearch.state(), QStringLiteral("results"));
        QCOMPARE(reopenedSearch.rowCount(), 1);

        const QVariantMap card = saved.entries().first().toMap();
        QVERIFY(!card.value(QStringLiteral("available")).toBool());
        QVERIFY(card.value(QStringLiteral("preview")).toString().isEmpty());

        QCOMPARE(activity.count(), 0);
        QCOMPARE(inbox.count(), 0);
        QVERIFY(bridge.cachedSource(QStringLiteral("full:") + eventId).isEmpty());
    }

    void aUserSavedDownloadInATempDirectorySurvivesTheRemoval()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString download = dir.path() + QStringLiteral("/saved-message.txt");
        {
            QFile file(download);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("downloaded copy");
        }

        PropagationClient client;
        client.resetTimelineForTest(redaction_fixture::kRoom, { ownEvent() }, 0);
        MessageExpiryController controller;
        confirmRemoval(client, controller,
                       dir.path() + QStringLiteral("/message-expiry.json"),
                       redaction_fixture::kEvent);
        Q_EMIT client.eventRedacted(redaction_fixture::kRoom,
                                    redaction_fixture::kEvent);

        QVERIFY(QFile::exists(download));
        QFile file(download);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("downloaded copy"));
    }
};

QTEST_GUILESS_MAIN(MessageExpiryPropagationTest)
#include "MessageExpiryPropagationTest.moc"
