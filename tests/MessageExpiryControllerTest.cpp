#include "app/MessageExpiryController.h"
#include "accounts/SessionScheduler.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"

#include <QHash>
#include <QPair>
#include <QTemporaryDir>
#include <QtTest/QtTest>

using lightning::accounts::SessionScheduler;

namespace {

const QString kRoom = QStringLiteral("!expiry:example.org");
const QString kAccountA = QStringLiteral("@alice:example.org");
const QString kAccountB = QStringLiteral("@bob:example.org");
const QString kEvent1 = QStringLiteral("$event1:example.org");
const QString kEvent2 = QStringLiteral("$event2:example.org");
constexpr qint64 kNow = 1'800'000'000'000;

QString storePath(const QTemporaryDir &dir)
{
    return dir.path() + QStringLiteral("/message-expiry.json");
}

TimelineEvent eventFrom(const QString &sender, const QString &eventId)
{
    TimelineEvent event;
    event.eventId = eventId;
    event.roomId = kRoom;
    event.sender = sender;
    event.type = TimelineEvent::TextMessage;
    event.status = TimelineEvent::Sent;
    return event;
}

TimelineEvent ownEvent(const QString &eventId)
{
    return eventFrom(kAccountA, eventId);
}

TimelineEvent echoEvent(const QString &eventId)
{
    TimelineEvent event = ownEvent(eventId);
    event.isLocalEcho = true;
    event.status = TimelineEvent::Sending;
    return event;
}

QString jobIdForEvent(const MessageExpiryController &controller,
                      const QString &eventId)
{
    for (const QVariant &entry : controller.pending()) {
        const QVariantMap job = entry.toMap();
        if (job.value(QStringLiteral("eventId")).toString() == eventId)
            return job.value(QStringLiteral("jobId")).toString();
    }
    return {};
}
}

class ExpiryFakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    struct Request {
        QString roomId;
        QString eventId;
    };

    QString currentUserId() const override { return m_user; }
    void setUser(const QString &user) { m_user = user; }
    void setConnectionStateForTest(ConnectionState state)
    {
        if (m_connectionState == state)
            return;
        m_connectionState = state;
        Q_EMIT connectionStateChanged(state);
    }
    void setRowsForTest(const QString &timelineId,
                        const QList<TimelineEvent> &rows)
    {
        m_rows.insert(timelineId, rows);
    }
    QList<TimelineEvent> timeline(const QString &timelineId) const override
    {
        return m_rows.value(timelineId);
    }
    bool supportsScheduledRedaction() const override { return true; }
    quint64 requestScheduledOwnRedaction(const QString &roomId,
                                         const QString &eventId) override
    {
        const quint64 op = m_nextOp++;
        requests.append({ roomId, eventId });
        m_targets.insert(op, { roomId, eventId });
        return op;
    }
    void deliver(quint64 op, bool ok, const QString &category,
                 qint64 retryAfterMs = -1)
    {
        const Request target = m_targets.take(op);
        Q_EMIT scheduledRedactionFinished(op, target.roomId, target.eventId, ok,
                                          category, retryAfterMs);
    }

    QList<Request> requests;

    bool isLoggedIn() const override { return true; }
    QString homeserverUrl() const override { return {}; }
    void login(const QString &, const QString &, const QString &) override {}
    void logout() override {}
    bool restoreSession() override { return false; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return m_connectionState; }
    QList<RoomInfo> rooms() const override { return {}; }
    RoomInfo roomInfo(const QString &roomId) const override
    {
        RoomInfo room;
        room.id = roomId;
        return room;
    }
    QString displayNameFor(const QString &, const QString &) const override
    {
        return {};
    }
    QString avatarMxcFor(const QString &, const QString &) const override
    {
        return {};
    }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

private:
    QString m_user = kAccountA;
    ConnectionState m_connectionState = Syncing;
    quint64 m_nextOp = 1;
    QHash<QString, QList<TimelineEvent>> m_rows;
    QHash<quint64, Request> m_targets;
};

class MessageExpiryControllerTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void aDueJobDispatchesExactlyOnce()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        const QVariantMap result =
            controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        QCOMPARE(result.value(QStringLiteral("status")).toString(),
                 QStringLiteral("ok"));

        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        QCOMPARE(client.requests.first().eventId, kEvent1);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();
        QCOMPARE(controller.jobStateForTest(jobId),
                 ExpiryJob::State::Requesting);

        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        client.deliver(1, true, QString());
        QCOMPARE(controller.jobStateForTest(jobId), ExpiryJob::State::Confirmed);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
    }

    void twoDueJobsKeepOneRequestInFlight()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2) });

        QCOMPARE(controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        client.deliver(1, true, QString());
        QCOMPARE(client.requests.size(), 2);
        client.deliver(2, true, QString());
        QCOMPARE(client.requests.size(), 2);
        QVERIFY(controller.pending().isEmpty());
    }

    void rateLimitWaitsForServerRetryAfter()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();

        client.deliver(1, false, QStringLiteral("rate_limited"), 60'000);
        QCOMPARE(controller.jobStateForTest(jobId),
                 ExpiryJob::State::RetryWait);
        QCOMPARE(controller.nextRetryForTest(jobId), kNow + 60'000);

        controller.setNowForTest(kNow + 59'999);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        controller.setNowForTest(kNow + 60'000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 2);
    }

    void transientFailuresBackOffAndStopAfterFiveRetries()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();

        const qint64 backoff[] = { 30'000, 2 * 60'000, 10 * 60'000,
                                   60 * 60'000, 60 * 60'000 };
        qint64 now = kNow;
        for (int i = 0; i < 5; ++i) {
            client.deliver(static_cast<quint64>(i + 1), false,
                           QStringLiteral("network"));
            QCOMPARE(controller.jobStateForTest(jobId),
                     ExpiryJob::State::RetryWait);
            QCOMPARE(controller.nextRetryForTest(jobId), now + backoff[i]);
            now += backoff[i];
            controller.setNowForTest(now);
            controller.runDueForTest();
            QCOMPARE(client.requests.size(), i + 2);
        }

        client.deliver(6, false, QStringLiteral("network"));
        QCOMPARE(controller.jobStateForTest(jobId), ExpiryJob::State::Failed);
        QCOMPARE(client.requests.size(), 6);

        controller.setNowForTest(now + 365LL * 24 * 60 * 60 * 1000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 6);

        QVERIFY(controller.retry(jobId));
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 7);
    }

    void aTimeoutBecomesOutcomeUnknownNotConfirmed()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();

        controller.fireDispatchTimeoutForTest();
        QCOMPARE(controller.jobStateForTest(jobId),
                 ExpiryJob::State::OutcomeUnknown);

        // A result after the watchdog cannot turn an unknown outcome into a
        // confirmation; the user retry reconciles it safely.
        client.deliver(1, true, QString());
        QCOMPARE(controller.jobStateForTest(jobId),
                 ExpiryJob::State::OutcomeUnknown);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
    }

    void anAlreadyRedactedResultConfirms()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();
        client.deliver(1, true, QStringLiteral("already_redacted"));
        QCOMPARE(controller.jobStateForTest(jobId), ExpiryJob::State::Confirmed);
    }

    void permanentRefusalsFail()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2) });

        controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow);
        controller.runDueForTest();
        const QString first = jobIdForEvent(controller, kEvent1);
        client.deliver(1, false, QStringLiteral("not_own"));
        QCOMPARE(controller.jobStateForTest(first), ExpiryJob::State::Failed);

        QCOMPARE(client.requests.size(), 2);
        const QString second = jobIdForEvent(controller, kEvent2);
        client.deliver(2, false, QStringLiteral("forbidden"));
        QCOMPARE(controller.jobStateForTest(second), ExpiryJob::State::Failed);
    }

    void restartDuringDispatchRecoversAsOutcomeUnknown()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });
        QString jobId;
        {
            MessageExpiryController controller;
            controller.setClient(&client);
            controller.setNowForTest(kNow);
            controller.setEnabled(true);
            QVERIFY(controller.openFor(kAccountA, storePath(dir)));
            controller.schedule(kRoom, { kEvent1 }, {}, kNow);
            controller.runDueForTest();
            QCOMPARE(client.requests.size(), 1);
            jobId = controller.pending()
                        .first()
                        .toMap()
                        .value(QStringLiteral("jobId"))
                        .toString();
        }

        MessageExpiryController restarted;
        restarted.setClient(&client);
        restarted.setNowForTest(kNow);
        restarted.setEnabled(true);
        QVERIFY(restarted.openFor(kAccountA, storePath(dir)));
        QCOMPARE(restarted.jobStateForTest(jobId),
                 ExpiryJob::State::OutcomeUnknown);
        restarted.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
    }

    void restartBeforeDueFiresOnlyAtDue()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });
        {
            MessageExpiryController controller;
            controller.setClient(&client);
            controller.setNowForTest(kNow);
            controller.setEnabled(true);
            QVERIFY(controller.openFor(kAccountA, storePath(dir)));
            controller.schedule(kRoom, { kEvent1 }, {}, kNow + 10'000);
        }

        MessageExpiryController restarted;
        restarted.setClient(&client);
        restarted.setEnabled(true);
        restarted.setNowForTest(kNow + 9'999);
        QVERIFY(restarted.openFor(kAccountA, storePath(dir)));
        restarted.runDueForTest();
        QCOMPARE(client.requests.size(), 0);

        restarted.setNowForTest(kNow + 10'000);
        restarted.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
    }

    void aLateResultForThePreviousAccountIsIgnored()
    {
        QTemporaryDir dirA;
        QTemporaryDir dirB;
        QVERIFY(dirA.isValid());
        QVERIFY(dirB.isValid());
        ExpiryFakeClient client;
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dirA)));
        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        controller.close();
        client.setUser(kAccountB);
        QVERIFY(controller.openFor(kAccountB, storePath(dirB)));
        QVERIFY(controller.pending().isEmpty());

        client.deliver(1, true, QString());
        QVERIFY(controller.pending().isEmpty());
        controller.setNowForTest(kNow + 60 * 60 * 1000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        controller.close();
        client.setUser(kAccountA);
        QVERIFY(controller.openFor(kAccountA, storePath(dirA)));
        QCOMPARE(controller.pending().size(), 1);
        QCOMPARE(controller.pending()
                     .first()
                     .toMap()
                     .value(QStringLiteral("state"))
                     .toString(),
                 QStringLiteral("outcomeUnknown"));
    }

    void disconnectedWaitsForConnectionThenDispatches()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        client.setConnectionStateForTest(MatrixClient::Disconnected);
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 0);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();
        QCOMPARE(controller.jobStateForTest(jobId),
                 ExpiryJob::State::WaitingConnection);

        client.setConnectionStateForTest(MatrixClient::Syncing);
        QCOMPARE(client.requests.size(), 1);
    }

    void wallClockJumpOnResumeDispatchesOnce()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow + 10'000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 0);

        controller.setNowForTest(kNow + 3600'000);
        controller.recheck();
        QCOMPARE(client.requests.size(), 1);
        controller.recheck();
        QCOMPARE(client.requests.size(), 1);
    }

    void cancelBeforeDispatchPreventsTheRequest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow + 10'000);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();
        QVERIFY(controller.cancel(jobId));
        controller.setNowForTest(kNow + 10'000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 0);
        QVERIFY(controller.pending().isEmpty());
    }

    void cancelWhileRequestingIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();
        QVERIFY(!controller.cancel(jobId));
        QVERIFY(!controller.lastError().isEmpty());
        QCOMPARE(client.requests.size(), 1);
    }

    void cancelAllPendingCancelsOnlyTheJobNotOnTheWire()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2) });

        controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        QString inFlight;
        QString waiting;
        for (const QVariant &entry : controller.pending()) {
            const QVariantMap job = entry.toMap();
            const QString id = job.value(QStringLiteral("jobId")).toString();
            if (job.value(QStringLiteral("state")).toString()
                == QLatin1String("requesting")) {
                inFlight = id;
            } else {
                waiting = id;
            }
        }
        QVERIFY(!inFlight.isEmpty());
        QVERIFY(!waiting.isEmpty());
        QCOMPARE(controller.jobStateForTest(inFlight),
                 ExpiryJob::State::Requesting);

        QCOMPARE(controller.cancelAllPending(), 1);
        QCOMPARE(controller.jobStateForTest(inFlight),
                 ExpiryJob::State::Requesting);
        QCOMPARE(controller.jobStateForTest(waiting),
                 ExpiryJob::State::Cancelled);
        QVERIFY(!controller.lastError().isEmpty());

        client.deliver(1, true, QString());
        QCOMPARE(controller.jobStateForTest(inFlight),
                 ExpiryJob::State::Confirmed);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
    }

    void twoAccountsInTheSameRoomEachRedactOnlyTheirOwnMessage()
    {
        QTemporaryDir dirA;
        QTemporaryDir dirB;
        QVERIFY(dirA.isValid());
        QVERIFY(dirB.isValid());
        ExpiryFakeClient clientA;
        clientA.setRowsForTest(kRoom, { ownEvent(kEvent1) });
        ExpiryFakeClient clientB;
        clientB.setUser(kAccountB);
        clientB.setRowsForTest(kRoom, { eventFrom(kAccountB, kEvent2) });

        MessageExpiryController accountA;
        accountA.setClient(&clientA);
        accountA.setNowForTest(kNow);
        accountA.setEnabled(true);
        QVERIFY(accountA.openFor(kAccountA, storePath(dirA)));
        MessageExpiryController accountB;
        accountB.setClient(&clientB);
        accountB.setNowForTest(kNow);
        accountB.setEnabled(true);
        QVERIFY(accountB.openFor(kAccountB, storePath(dirB)));

        QCOMPARE(accountA.schedule(kRoom, { kEvent1 }, {}, kNow)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));
        QCOMPARE(accountB.schedule(kRoom, { kEvent2 }, {}, kNow)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));

        accountA.runDueForTest();
        accountB.runDueForTest();
        QCOMPARE(clientA.requests.size(), 1);
        QCOMPARE(clientA.requests.first().eventId, kEvent1);
        QCOMPARE(clientB.requests.size(), 1);
        QCOMPARE(clientB.requests.first().eventId, kEvent2);

        const QString jobA = jobIdForEvent(accountA, kEvent1);
        const QString jobB = jobIdForEvent(accountB, kEvent2);
        clientA.deliver(1, true, QString());
        QCOMPARE(accountA.jobStateForTest(jobA), ExpiryJob::State::Confirmed);
        QCOMPARE(accountB.jobStateForTest(jobB), ExpiryJob::State::Requesting);
        QCOMPARE(clientB.requests.size(), 1);

        clientB.deliver(1, true, QString());
        QCOMPARE(accountB.jobStateForTest(jobB), ExpiryJob::State::Confirmed);
        QCOMPARE(accountA.jobStateForTest(jobA), ExpiryJob::State::Confirmed);
        QCOMPARE(clientA.requests.size(), 1);
        QCOMPARE(clientB.requests.size(), 1);
    }

    void featureOffKeepsJobsButStopsDispatch()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow + 10'000);
        controller.setEnabled(false);
        controller.setNowForTest(kNow + 10'000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 0);
        QCOMPARE(controller.pending().size(), 1);
        QCOMPARE(controller.schedule(kRoom, { kEvent2 }, {}, kNow + 20'000)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("featureOff"));
    }

    void persistFailureStopsDispatch()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.setWriteFailureForTest(true);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 0);
        QVERIFY(!controller.lastError().isEmpty());
    }

    void timerWakesAtMostTwiceOverAnHour()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow + 60 * 60 * 1000);
        qint64 simulated = kNow;
        for (int i = 0; i < 10; ++i) {
            const int delay = controller.armedDelayForTest();
            if (delay < 0)
                break;
            simulated += delay;
            controller.setNowForTest(simulated);
            controller.simulateTimerTimeoutForTest();
        }
        QVERIFY(controller.timerWakeCountForTest() <= 2);
        QCOMPARE(client.requests.size(), 1);
    }

    void aCommitFailureAddsNoBatchJob()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2) });

        controller.setCommitFailureForTest(true);
        const QVariantMap result =
            controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow + 1000);
        QCOMPARE(result.value(QStringLiteral("status")).toString(),
                 QStringLiteral("persistFailed"));
        QCOMPARE(result.value(QStringLiteral("scheduled")).toInt(), 0);
        QVERIFY(controller.pending().isEmpty());

        MessageExpiryController reopened;
        reopened.setClient(&client);
        reopened.setNowForTest(kNow);
        reopened.setEnabled(true);
        QVERIFY(reopened.openFor(kAccountA, storePath(dir)));
        QVERIFY(reopened.pending().isEmpty());
    }

    void aMixedEligibilityBatchPersistsOnlyEligibleEvents()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        TimelineEvent other = ownEvent(kEvent2);
        other.sender = kAccountB;
        TimelineEvent redacted = ownEvent(kEvent2 + QStringLiteral("r"));
        redacted.redacted = true;
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), other, redacted,
                                       echoEvent(kEvent2) });

        const QVariantMap result = controller.schedule(
            kRoom, { kEvent1, kEvent2, redacted.eventId, kEvent2 },
            {}, kNow + 1000);
        QCOMPARE(result.value(QStringLiteral("status")).toString(),
                 QStringLiteral("partial"));
        QCOMPARE(result.value(QStringLiteral("scheduled")).toInt(), 1);
        QCOMPARE(result.value(QStringLiteral("refused")).toInt(), 3);
        QCOMPARE(controller.pending().size(), 1);
        QCOMPARE(controller.pending()
                     .first()
                     .toMap()
                     .value(QStringLiteral("eventId"))
                     .toString(),
                 kEvent1);

        MessageExpiryController reopened;
        reopened.setClient(&client);
        reopened.setNowForTest(kNow);
        reopened.setEnabled(true);
        QVERIFY(reopened.openFor(kAccountA, storePath(dir)));
        QCOMPARE(reopened.pending().size(), 1);
    }

    void confirmedOwnRowIsAcceptedAndOwnEchoIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        const QString echoId = QStringLiteral("$echo:example.org");
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), echoEvent(echoId) });

        QCOMPARE(controller.schedule(kRoom, { echoId }, {}, kNow + 1000)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("invalid"));
        QVERIFY(controller.pending().isEmpty());

        QCOMPARE(controller.schedule(kRoom, { kEvent1 }, {}, kNow + 1000)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));
        QCOMPARE(controller.pending().size(), 1);
    }

    void aDisconnectedDueJobIsNotSentWhenItsTransitionCannotBeSaved()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.setWriteFailureForTest(true);
        client.setConnectionStateForTest(MatrixClient::Disconnected);
        controller.runDueForTest();

        QCOMPARE(client.requests.size(), 0);
        QVERIFY(!controller.lastError().isEmpty());
    }

    void aBackendForAnotherUserStopsDispatch()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        client.setUser(kAccountB);
        controller.runDueForTest();

        QCOMPARE(client.requests.size(), 0);
        QVERIFY(!controller.lastError().isEmpty());
    }

    void aRetryDeadlineSurvivesDetachAndReopen()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        const QString jobId =
            controller.pending().first().toMap().value(QStringLiteral("jobId"))
                .toString();
        client.deliver(1, false, QStringLiteral("rate_limited"), 60'000);
        QCOMPARE(controller.jobStateForTest(jobId),
                 ExpiryJob::State::RetryWait);
        controller.close();

        MessageExpiryController reopened;
        reopened.setClient(&client);
        reopened.setNowForTest(kNow + 30'000);
        reopened.setEnabled(true);
        QVERIFY(reopened.openFor(kAccountA, storePath(dir)));
        QCOMPARE(reopened.jobStateForTest(jobId),
                 ExpiryJob::State::RetryWait);
        QCOMPARE(reopened.nextRetryForTest(jobId), kNow + 60'000);
        reopened.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        reopened.setNowForTest(kNow + 60'000);
        reopened.runDueForTest();
        QCOMPARE(client.requests.size(), 2);
    }

    void aDetachWriteFailureIsVisible()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });

        controller.schedule(kRoom, { kEvent1 }, {}, kNow + 60'000);
        controller.setWriteFailureForTest(true);
        controller.close();
        QVERIFY(!controller.lastError().isEmpty());
    }

    void aRetryDeadlineSurvivesRestart()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });
        qint64 deadline = 0;
        {
            MessageExpiryController controller;
            controller.setClient(&client);
            controller.setNowForTest(kNow);
            controller.setEnabled(true);
            QVERIFY(controller.openFor(kAccountA, storePath(dir)));
            controller.schedule(kRoom, { kEvent1 }, {}, kNow);
            controller.runDueForTest();
            QCOMPARE(client.requests.size(), 1);
            client.deliver(1, false, QStringLiteral("rate_limited"), 60'000);
            deadline = kNow + 60'000;
        }

        MessageExpiryController restarted;
        restarted.setClient(&client);
        restarted.setNowForTest(deadline - 1000);
        restarted.setEnabled(true);
        QVERIFY(restarted.openFor(kAccountA, storePath(dir)));
        restarted.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        restarted.setNowForTest(deadline);
        restarted.runDueForTest();
        QCOMPARE(client.requests.size(), 2);
    }

    void watchdogKeepsTheNextDueJobBehindTheSettlingRequest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2) });
        controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        const QString first = jobIdForEvent(controller, kEvent1);
        const QString second = jobIdForEvent(controller, kEvent2);

        controller.fireDispatchTimeoutForTest();
        QCOMPARE(controller.jobStateForTest(first),
                 ExpiryJob::State::OutcomeUnknown);
        controller.setNowForTest(kNow + 60 * 60 * 1000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);

        client.deliver(1, true, QString());
        QCOMPARE(client.requests.size(), 2);
        QCOMPARE(controller.jobStateForTest(first),
                 ExpiryJob::State::OutcomeUnknown);
        client.deliver(2, true, QString());
        QCOMPARE(controller.jobStateForTest(second),
                 ExpiryJob::State::Confirmed);
    }

    void completedJobReleasesQueueCapacity()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        controller.setMaxJobsForTest(2);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2),
                                       ownEvent(kEvent2 + QStringLiteral("b")) });

        QCOMPARE(controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));
        QCOMPARE(controller.schedule(kRoom,
                                     { kEvent2 + QStringLiteral("b") },
                                     {}, kNow + 1000)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("full"));

        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 1);
        client.deliver(1, true, QString());
        QCOMPARE(controller.schedule(kRoom,
                                     { kEvent2 + QStringLiteral("b") },
                                     {}, kNow + 1000)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));
    }

    void cancelledJobReleasesQueueCapacity()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        controller.setMaxJobsForTest(2);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1), ownEvent(kEvent2),
                                       ownEvent(kEvent2 + QStringLiteral("b")) });

        controller.schedule(kRoom, { kEvent1, kEvent2 }, {}, kNow + 1000);
        QVERIFY(controller.cancel(jobIdForEvent(controller, kEvent1)));
        QCOMPARE(controller.schedule(kRoom,
                                     { kEvent2 + QStringLiteral("b") },
                                     {}, kNow + 1000)
                     .value(QStringLiteral("status"))
                     .toString(),
                 QStringLiteral("ok"));
    }

    void wakeConnectionDispatchesAfterAForwardJump()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ExpiryFakeClient client;
        MessageExpiryController controller;
        controller.setClient(&client);
        controller.setNowForTest(kNow);
        controller.setEnabled(true);
        QVERIFY(controller.openFor(kAccountA, storePath(dir)));
        client.setRowsForTest(kRoom, { ownEvent(kEvent1) });
        controller.schedule(kRoom, { kEvent1 }, {}, kNow + 10'000);
        controller.runDueForTest();
        QCOMPARE(client.requests.size(), 0);

        SessionScheduler *wake = controller.wakeSchedulerForTest();
        QVERIFY(wake != nullptr);
        QVERIFY(wake->probeRunning());
        qint64 wall = 0;
        wake->setWallClockForTest([&wall] { return wall; });
        wake->startProbe();
        wall = 100;
        wake->probeTick();
        wall += 11'000;
        controller.setNowForTest(kNow + 12'000);
        wake->probeTick();

        QCOMPARE(client.requests.size(), 1);
        QCOMPARE(client.connectionState(), MatrixClient::Syncing);
    }
};

QTEST_GUILESS_MAIN(MessageExpiryControllerTest)
#include "MessageExpiryControllerTest.moc"
