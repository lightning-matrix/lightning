#include "ai/AiTypes.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"
#include "summaries/SummaryController.h"

#include <QDateTime>
#include <QtTest>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

QDateTime at(int minute)
{
    return QDateTime(QDate(2026, 11, 29), QTime(9, minute));
}

TimelineEvent makeEvent(const QString &eventId, const QString &body, int minute)
{
    TimelineEvent event;
    event.eventId = eventId;
    event.sender = QStringLiteral("@peer:test");
    event.senderDisplayName = QStringLiteral("Peer");
    event.body = body;
    event.type = TimelineEvent::TextMessage;
    event.status = TimelineEvent::Sent;
    event.timestamp = at(minute);
    return event;
}

class CountingClient final : public MockMatrixClient
{
    Q_OBJECT

public:
    using MockMatrixClient::MockMatrixClient;

    void sendReadReceipt(const QString &roomId, const QString &eventId) override
    {
        ++receipts;
        MockMatrixClient::sendReadReceipt(roomId, eventId);
    }
    void markRoomRead(const QString &roomId) override
    {
        ++roomReads;
        Q_UNUSED(roomId);
    }

    void sendTextMessage(const QString &roomId, const QString &body) override
    {
        ++roomSends;
        MockMatrixClient::sendTextMessage(roomId, body);
    }
    void sendReply(const QString &roomId, const QString &replyToEventId,
                   const QString &body) override
    {
        ++roomSends;
        MockMatrixClient::sendReply(roomId, replyToEventId, body);
    }
    void sendThreadReply(const QString &roomId, const QString &threadRootEventId,
                         const QString &body) override
    {
        ++threadSends;
        MockMatrixClient::sendThreadReply(roomId, threadRootEventId, body);
    }
    void sendThreadReplyTo(const QString &roomId, const QString &threadRootEventId,
                           const QString &inReplyToEventId,
                           const QString &body) override
    {
        // The mock forwards an empty reply target to sendThreadReply().
        if (!inReplyToEventId.isEmpty())
            ++threadSends;
        MockMatrixClient::sendThreadReplyTo(roomId, threadRootEventId,
                                            inReplyToEventId, body);
    }
    quint64 sendRoomTextAcked(const QString &roomId, const QString &body) override
    {
        ++roomSends;
        return MockMatrixClient::sendRoomTextAcked(roomId, body);
    }
    quint64 sendThreadTextAcked(const QString &roomId, const QString &threadRootId,
                                const QString &body) override
    {
        ++threadSends;
        return MockMatrixClient::sendThreadTextAcked(roomId, threadRootId, body);
    }
    quint64 sendRoomContent(const QString &roomId, const QString &contentJson,
                            const QString &transactionId) override
    {
        ++roomSends;
        return MockMatrixClient::sendRoomContent(roomId, contentJson, transactionId);
    }
    quint64 sendRoomMessage(const QString &roomId, const QString &body,
                            const QVariantMap &bodySpec,
                            const QStringList &mentionUserIds,
                            const QString &replyToEventId,
                            const QString &threadRootEventId,
                            const QString &transactionId) override
    {
        if (threadRootEventId.isEmpty())
            ++roomSends;
        else
            ++threadSends;
        return MockMatrixClient::sendRoomMessage(roomId, body, bodySpec,
            mentionUserIds, replyToEventId, threadRootEventId, transactionId);
    }

    int roomSends = 0;
    int threadSends = 0;
    int receipts = 0;
    int roomReads = 0;
};

struct Fixture
{
    CountingClient client;
    TimelineModel model;
    summaries::SummaryController controller;

    QString room = QStringLiteral("!room:test");
    QStringList eventIds { QStringLiteral("$e1"), QStringLiteral("$e2") };
    QList<JobRequest> requests;
    QList<quint64> cancels;
    quint64 nextJob = 40;
    int submits = 0;
    std::function<void()> duringSubmit;
    int settingsOpened = 0;
    bool hasEnabled = false;
    bool enabled = true;
    QString availability = QStringLiteral("ready");
    QString label = QStringLiteral("Fixture model");

    Fixture()
    {
        QList<TimelineEvent> events;
        events.append(makeEvent(eventIds.at(0), QStringLiteral("First body"), 5));
        events.append(makeEvent(eventIds.at(1), QStringLiteral("Second body"), 7));
        client.resetTimelineForTest(room, events, 0);
        model.setClient(&client);
        model.setRoomId(room);

        controller.setClient(&client);
        controller.setTimelineModel(&model);
        controller.setCurrentUserId([] {
            return QStringLiteral("@me:test");
        });

        summaries::SummaryEngine engine;
        engine.availability = [this] { return availability; };
        engine.modelLabel = [this] { return label; };
        engine.enabled = [this] {
            return hasEnabled ? enabled : availability == QLatin1String("ready");
        };
        engine.submit = [this](const JobRequest &request) {
            ++submits;
            requests.append(request);
            const quint64 jobId = nextJob++;
            if (duringSubmit)
                duringSubmit();
            return jobId;
        };
        engine.cancel = [this](quint64 jobId) { cancels.append(jobId); };
        engine.openModelSettings = [this] { ++settingsOpened; };
        controller.setEngine(engine);
    }

    quint64 lastJob() const { return nextJob - 1; }

    JobResult result(const QString &text) const
    {
        JobResult job;
        job.jobId = lastJob();
        job.capability = Capability::Summarization;
        job.text = text;
        job.source = requests.last().source;
        return job;
    }

    JobResult resultFor(quint64 jobId, const QString &text) const
    {
        JobResult job = result(text);
        job.jobId = jobId;
        return job;
    }

    void deliver(const QString &text)
    {
        controller.onJobResult(result(text));
    }
};

QStringList claimsOf(const summaries::SummaryController &controller)
{
    QStringList out;
    const QVariantList claims =
        controller.result().value(QStringLiteral("claims")).toList();
    for (const QVariant &claim : claims)
        out << claim.toMap().value(QStringLiteral("text")).toString();
    return out;
}

} // namespace

class SummaryControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void selectionBuildsOneSourceScopedJob();
    void unavailableSubmitsNothing();
    void closedScopeSubmitsNothing();
    void emptyScopeSubmitsNothing();
    void resultClaimsOnlyUseSelectedSources();
    void redactionClearsClaims();
    void editMarksCompletedOutputStale();
    void redactionWhileRunningCancels();
    void editWhileRunningCancels();
    void lateResultForOldJobDropped();
    void lateResultForAnotherAccountDropped();
    void lateResultAfterAccountChangeDropped();
    void lateResultAfterLockDropped();
    void lateResultAfterRoomLeftDropped();
    void citationTargetRejectsOutOfRangeAndRedacted();
    void copyTextUsesOnlyCapturedPermalinks();
    void cancelledEndsIdleWithoutError();
    void inputTooLargeExplains();
    void zeroClaimsFails();
    void regenerateSubmitsCurrentSourceAgain();
    void dismissDropsLateResult();
    void noReadOrSendSideEffects();
    void openModelSettingsRequestsLabs();
    void roomChangeRetiresRunningAndCompletedResults();
    void threadTimelineRedactionInvalidatesCapturedSource();
    void timelineReplacementInvalidatesCapturedSource();
    void dismissalBeforeSubmissionPreventsDispatch();
    void dismissalDuringSubmissionCancelsReturnedJob();
    void disappearingSourcesInvalidateCapturedOutput();
    void nestedSubmissionKeepsItsSynchronousResult();
    void enabledRequestIgnoresPassiveAvailability();
    void disabledEngineSubmitsNothing();
    void newRequestRetiresPredecessor();
};

void SummaryControllerTest::selectionBuildsOneSourceScopedJob()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 1);
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
    const JobRequest request = f.requests.last();
    // The engine counts its sessions itself and refuses another counter's value.
    QCOMPARE(request.source.sessionGeneration, quint64(0));
    QVERIFY(request.capability == Capability::Summarization);
    QCOMPARE(request.source.accountId, QStringLiteral("@me:test"));
    QCOMPARE(request.source.roomId, f.room);
    QCOMPARE(request.source.eventIds, f.eventIds);
    QVERIFY(request.payload.contains("<<<MESSAGES"));
    QCOMPARE(request.payloadInfo.value(QStringLiteral("kind")).toString(),
             QStringLiteral("text"));
    QCOMPARE(request.params.value(QStringLiteral("maxTokens")).toInt(), 512);
    QVERIFY(!request.source.contentHash.isEmpty());
}

void SummaryControllerTest::unavailableSubmitsNothing()
{
    Fixture f;
    f.availability = QStringLiteral("model_missing");
    QVERIFY(!f.controller.available());
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 0);
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
}

void SummaryControllerTest::closedScopeSubmitsNothing()
{
    Fixture f;
    f.controller.summarizeSelection(QStringLiteral("!other:test"), f.eventIds);
    QCOMPARE(f.submits, 0);
    QCOMPARE(f.controller.state(), QStringLiteral("failed"));
    QCOMPARE(f.controller.result().value(QStringLiteral("error")).toString(),
             QStringLiteral("This conversation is not open."));
}

void SummaryControllerTest::emptyScopeSubmitsNothing()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, {});
    QCOMPARE(f.submits, 0);
    QCOMPARE(f.controller.state(), QStringLiteral("failed"));
    QCOMPARE(f.controller.result().value(QStringLiteral("error")).toString(),
             QStringLiteral("Nothing to summarize here."));
}

void SummaryControllerTest::resultClaimsOnlyUseSelectedSources()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- Kept [m1]\n- Invented [m99]\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("done"));
    QCOMPARE(claimsOf(f.controller), QStringList{QStringLiteral("Kept")});
    QCOMPARE(f.controller.result().value(QStringLiteral("hiddenUncited")).toInt(),
             1);
}

void SummaryControllerTest::redactionClearsClaims()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- First [m1]\n- Second [m2]\n"));
    QCOMPARE(int(claimsOf(f.controller).size()), 2);

    Q_EMIT f.client.eventRedacted(f.room, f.eventIds.at(0));

    QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
    QVERIFY(claimsOf(f.controller).isEmpty());
    QCOMPARE(
        f.controller.result().value(QStringLiteral("notice")).toString(),
        QStringLiteral("A source message was removed, so this summary was "
                       "discarded."));
}

void SummaryControllerTest::editMarksCompletedOutputStale()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- First [m1]\n- Second [m2]\n"));

    Q_EMIT f.client.eventEdited(f.room, f.eventIds.at(1));

    QCOMPARE(f.controller.state(), QStringLiteral("done"));
    QCOMPARE(int(claimsOf(f.controller).size()), 2);
    QCOMPARE(f.controller.result().value(QStringLiteral("stale")).toBool(), true);
    QCOMPARE(
        f.controller.result().value(QStringLiteral("notice")).toString(),
        QStringLiteral("A source message changed after this summary was made."));
}

void SummaryControllerTest::redactionWhileRunningCancels()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 jobId = f.lastJob();
    QVERIFY(f.cancels.isEmpty());

    Q_EMIT f.client.eventRedacted(f.room, f.eventIds.at(1));

    QVERIFY(f.cancels == QList<quint64>{jobId});
    QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
    f.controller.onJobResult(f.resultFor(jobId, QStringLiteral("- Late [m1]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
    QVERIFY(claimsOf(f.controller).isEmpty());
}

void SummaryControllerTest::editWhileRunningCancels()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 jobId = f.lastJob();

    Q_EMIT f.client.eventEdited(f.room, f.eventIds.at(0));

    QVERIFY(f.cancels == QList<quint64>{jobId});
    QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
    QCOMPARE(
        f.controller.result().value(QStringLiteral("notice")).toString(),
        QStringLiteral("A source message changed after this summary was made."));
}

void SummaryControllerTest::lateResultForOldJobDropped()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 first = f.lastJob();
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 second = f.lastJob();
    QVERIFY(f.cancels == QList<quint64>{first});

    f.controller.onJobResult(f.resultFor(first, QStringLiteral("- First [m1]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
    QVERIFY(claimsOf(f.controller).isEmpty());

    f.controller.onJobResult(f.resultFor(second, QStringLiteral("- Second [m2]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("done"));
    QCOMPARE(claimsOf(f.controller), QStringList{QStringLiteral("Second")});
}

void SummaryControllerTest::lateResultForAnotherAccountDropped()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    JobResult wrong = f.result(QStringLiteral("- First [m1]\n"));
    wrong.source.accountId = QStringLiteral("@other:test");
    f.controller.onJobResult(wrong);
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
    QVERIFY(claimsOf(f.controller).isEmpty());

    f.deliver(QStringLiteral("- First [m1]\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("done"));
}

void SummaryControllerTest::lateResultAfterAccountChangeDropped()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 jobId = f.lastJob();
    f.controller.resetForAccountChange();
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));

    f.controller.onJobResult(f.resultFor(jobId, QStringLiteral("- Late [m1]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    QVERIFY(f.controller.result().isEmpty());
}

void SummaryControllerTest::lateResultAfterLockDropped()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 jobId = f.lastJob();
    f.controller.onLocked();
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));

    f.controller.onJobResult(f.resultFor(jobId, QStringLiteral("- Late [m1]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    QVERIFY(claimsOf(f.controller).isEmpty());
}

void SummaryControllerTest::lateResultAfterRoomLeftDropped()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 jobId = f.lastJob();
    f.controller.onRoomLeft(f.room);
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));

    f.controller.onJobResult(f.resultFor(jobId, QStringLiteral("- Late [m1]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    QVERIFY(claimsOf(f.controller).isEmpty());
}

void SummaryControllerTest::citationTargetRejectsOutOfRangeAndRedacted()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- First [m1]\n- Second [m2][m1]\n"));

    const QVariantMap first =
        f.controller.citationTarget(0, 0);
    QCOMPARE(first.value(QStringLiteral("valid")).toBool(), true);
    QCOMPARE(first.value(QStringLiteral("eventId")).toString(), f.eventIds.at(0));
    QCOMPARE(first.value(QStringLiteral("roomId")).toString(), f.room);
    QCOMPARE(first.value(QStringLiteral("threadRootId")).toString(), QString());

    QCOMPARE(f.controller.citationTarget(0, 1)
                 .value(QStringLiteral("valid")).toBool(),
             false);
    QCOMPARE(f.controller.citationTarget(9, 0)
                 .value(QStringLiteral("valid")).toBool(),
             false);
    QCOMPARE(f.controller.citationTarget(-1, 0)
                 .value(QStringLiteral("valid")).toBool(),
             false);

    Q_EMIT f.client.eventRedacted(f.room, f.eventIds.at(0));
    QCOMPARE(f.controller.citationTarget(0, 0)
                 .value(QStringLiteral("valid")).toBool(),
             false);
}

void SummaryControllerTest::copyTextUsesOnlyCapturedPermalinks()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- First [m1]\n- Invented [m99]\n"));

    const QString text = f.controller.copyText();
    QVERIFY(text.startsWith(
        QStringLiteral("Experimental summary (generated on this device, may be "
                       "wrong)")));
    QVERIFY(text.contains(QStringLiteral("First")));
    QVERIFY(!text.contains(QStringLiteral("Invented")));
    QVERIFY(text.contains(QStringLiteral("Sources:")));
    QVERIFY(text.contains(QStringLiteral("https://matrix.to/#/")));
    QVERIFY(!text.contains(QStringLiteral("[m99]")));
}

void SummaryControllerTest::cancelledEndsIdleWithoutError()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    JobResult job = f.result(QString());
    job.error = ErrorCode::Cancelled;
    f.controller.onJobResult(job);
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    QVERIFY(f.controller.result().isEmpty());
}

void SummaryControllerTest::inputTooLargeExplains()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    JobResult job = f.result(QString());
    job.error = ErrorCode::InputTooLarge;
    f.controller.onJobResult(job);
    QCOMPARE(f.controller.state(), QStringLiteral("failed"));
    QCOMPARE(f.controller.result().value(QStringLiteral("error")).toString(),
             QStringLiteral("Too much text for this model. Select fewer "
                            "messages."));
}

void SummaryControllerTest::zeroClaimsFails()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("No references here.\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("failed"));
    QCOMPARE(f.controller.result().value(QStringLiteral("error")).toString(),
             QStringLiteral("This model did not manage a summary that points to "
                            "the messages. Try another model."));
}

void SummaryControllerTest::regenerateSubmitsCurrentSourceAgain()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- First [m1]\n"));
    QCOMPARE(f.submits, 1);
    Q_EMIT f.client.eventChangedAt(f.room, 0,
        makeEvent(f.eventIds.first(), QStringLiteral("Fresh source body"), 5));

    f.controller.regenerate();
    QCOMPARE(f.submits, 2);
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
    QCOMPARE(f.requests.last().source.eventIds, f.eventIds);
    QVERIFY(f.requests.last().payload.contains("Fresh source body"));
    QVERIFY(!f.requests.last().payload.contains("First body"));
    QVERIFY(!f.controller.result().value(QStringLiteral("stale")).toBool());
}

void SummaryControllerTest::dismissDropsLateResult()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 jobId = f.lastJob();
    f.deliver(QStringLiteral("- First [m1]\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("done"));

    f.controller.dismiss();
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    f.controller.onJobResult(f.resultFor(jobId, QStringLiteral("- Late [m1]\n")));
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    QVERIFY(claimsOf(f.controller).isEmpty());
}

void SummaryControllerTest::noReadOrSendSideEffects()
{
    Fixture f;
    MatrixClient &client = f.client;
    const QString controlRoom = QStringLiteral("!control:test");
    const QString root = QStringLiteral("$control-root");
    const QString body = QStringLiteral("Synthetic send");
    f.client.resetTimelineForTest(controlRoom, {makeEvent(root, body, 1)}, 0);

    QCOMPARE(f.client.roomSends, 0);
    QCOMPARE(f.client.threadSends, 0);
    client.sendTextMessage(controlRoom, body, {}, {});
    QCOMPARE(f.client.roomSends, 1);
    client.sendReply(controlRoom, root, body, {}, {});
    QCOMPARE(f.client.roomSends, 2);
    client.sendThreadReply(controlRoom, root, body);
    QCOMPARE(f.client.threadSends, 1);
    client.sendThreadReplyTo(controlRoom, root, root, body, {}, {});
    QCOMPARE(f.client.threadSends, 2);
    client.sendThreadReplyTo(controlRoom, root, QString(), body, {}, {});
    QCOMPARE(f.client.threadSends, 3);
    QCOMPARE(client.timeline(controlRoom).size(), qsizetype(6));
    QCOMPARE(client.timeline(controlRoom).last().threadRootId, root);

    client.sendRoomTextAcked(controlRoom, body);
    QCOMPARE(f.client.roomSends, 3);
    client.sendThreadTextAcked(controlRoom, root, body);
    QCOMPARE(f.client.threadSends, 4);
    client.sendRoomContent(controlRoom,
                           QStringLiteral(R"({"msgtype":"m.text","body":"Synthetic send"})"),
                           QStringLiteral("control-txn"));
    QCOMPARE(f.client.roomSends, 4);
    client.sendRoomMessage(controlRoom, body, {}, {}, {}, {},
                           QStringLiteral("control-room-txn"));
    QCOMPARE(f.client.roomSends, 5);
    client.sendRoomMessage(controlRoom, body, {}, {}, {}, root,
                           QStringLiteral("control-thread-txn"));
    QCOMPARE(f.client.threadSends, 5);

    const int roomSends = f.client.roomSends;
    const int threadSends = f.client.threadSends;
    const int receipts = f.client.receipts;
    const int roomReads = f.client.roomReads;
    const int threadReads = f.client.markThreadReadCallsForTest();
    const int redactions = f.client.redactionCallsForTest();

    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 1);
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
    f.deliver(QStringLiteral("- First [m1]\n- Second [m2]\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("done"));
    const QVariantMap target = f.controller.citationTarget(0, 0);
    QVERIFY(target.value(QStringLiteral("valid")).toBool());
    QCOMPARE(target.value(QStringLiteral("eventId")).toString(), f.eventIds.first());
    QVERIFY(f.controller.copyText().contains(QStringLiteral("First")));
    f.controller.regenerate();
    QCOMPARE(f.submits, 2);
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
    f.deliver(QStringLiteral("- Again [m1]\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("done"));
    QCOMPARE(claimsOf(f.controller), QStringList{QStringLiteral("Again")});

    QCOMPARE(f.client.roomSends, roomSends);
    QCOMPARE(f.client.threadSends, threadSends);
    QCOMPARE(f.client.receipts, receipts);
    QCOMPARE(f.client.roomReads, roomReads);
    QCOMPARE(f.client.markThreadReadCallsForTest(), threadReads);
    QCOMPARE(f.client.redactionCallsForTest(), redactions);
}

void SummaryControllerTest::roomChangeRetiresRunningAndCompletedResults()
{
    for (bool completed : {false, true}) {
        Fixture f;
        f.controller.summarizeSelection(f.room, f.eventIds);
        const JobResult late = f.result(QStringLiteral("- Late [m1]\n"));
        if (completed)
            f.deliver(QStringLiteral("- First [m1]\n"));
        f.model.setRoomId(QStringLiteral("!other:test"));
        f.controller.onJobResult(late);
        QCOMPARE(f.controller.state(), QStringLiteral("idle"));
        QVERIFY(f.controller.result().isEmpty());
        QVERIFY(f.controller.copyText().isEmpty());
        if (!completed)
            QCOMPARE(f.cancels, QList<quint64>{late.jobId});
    }
}

void SummaryControllerTest::threadTimelineRedactionInvalidatesCapturedSource()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    f.deliver(QStringLiteral("- First [m1]\n"));
    Q_EMIT f.client.eventRedacted(
        MatrixClient::threadTimelineId(f.room, f.eventIds.first()), f.eventIds.first());
    QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
    QVERIFY(claimsOf(f.controller).isEmpty());
    QVERIFY(!f.controller.citationTarget(0, 0).value(QStringLiteral("valid")).toBool());
}

void SummaryControllerTest::timelineReplacementInvalidatesCapturedSource()
{
    for (bool completed : {false, true}) {
        Fixture f;
        f.controller.summarizeSelection(f.room, f.eventIds);
        if (completed)
            f.deliver(QStringLiteral("- First [m1]\n"));
        Q_EMIT f.client.eventChangedAt(f.room, 0,
            makeEvent(f.eventIds.first(), QStringLiteral("Changed source body"), 5));
        QVERIFY(f.model.copyTextForEvent(f.eventIds.first()).contains(
            QStringLiteral("Changed source body")));
        if (completed) {
            QCOMPARE(f.controller.state(), QStringLiteral("done"));
            QVERIFY(f.controller.result().value(QStringLiteral("stale")).toBool());
        } else {
            QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
            QCOMPARE(f.cancels, QList<quint64>{f.lastJob()});
        }
    }
}

void SummaryControllerTest::dismissalBeforeSubmissionPreventsDispatch()
{
    Fixture f;
    connect(&f.controller, &summaries::SummaryController::stateChanged,
            &f.controller, [&f] {
        if (f.controller.state() == QLatin1String("running"))
            f.controller.dismiss();
    });
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 0);
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
}

void SummaryControllerTest::dismissalDuringSubmissionCancelsReturnedJob()
{
    Fixture f;
    f.duringSubmit = [&f] { f.controller.dismiss(); };
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 1);
    QCOMPARE(f.cancels, QList<quint64>{f.lastJob()});
    f.deliver(QStringLiteral("- Late [m1]\n"));
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
    QVERIFY(f.controller.result().isEmpty());
}

void SummaryControllerTest::disappearingSourcesInvalidateCapturedOutput()
{
    for (bool completed : {false, true}) {
        for (bool removed : {false, true}) {
            Fixture f;
            f.controller.summarizeSelection(f.room, f.eventIds);
            if (completed)
                f.deliver(QStringLiteral("- First [m1]\n"));
            if (removed) {
                f.client.resetTimelineForTest(f.room,
                    {makeEvent(f.eventIds.at(1), QStringLiteral("Second body"), 7)}, 0);
                Q_EMIT f.client.timelineReset(f.room);
            } else {
                Q_EMIT f.client.eventChangedAt(f.room, 0,
                    makeEvent(f.eventIds.first(), QString(), 5));
            }
            QVERIFY(f.model.copyTextForEvent(f.eventIds.first()).isEmpty());
            if (completed) {
                QVERIFY(f.controller.result().value(QStringLiteral("stale")).toBool());
            } else {
                QCOMPARE(f.controller.state(), QStringLiteral("invalidated"));
                QCOMPARE(f.cancels, QList<quint64>{f.lastJob()});
                f.deliver(QStringLiteral("- Late [m1]\n"));
                QVERIFY(claimsOf(f.controller).isEmpty());
            }
        }
    }
}

void SummaryControllerTest::nestedSubmissionKeepsItsSynchronousResult()
{
    Fixture f;
    bool replacing = false;
    f.duringSubmit = [&f, &replacing] {
        if (!replacing) {
            replacing = true;
            f.controller.summarizeSelection(f.room, {f.eventIds.at(1)});
        } else {
            f.deliver(QStringLiteral("- Replacement [m1]\n"));
        }
    };
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 2);
    QCOMPARE(f.cancels, QList<quint64>{40});
    QCOMPARE(f.controller.state(), QStringLiteral("done"));
    QCOMPARE(claimsOf(f.controller), QStringList{QStringLiteral("Replacement")});
    QCOMPARE(f.controller.citationTarget(0, 0).value(QStringLiteral("eventId")).toString(),
             f.eventIds.at(1));
}

void SummaryControllerTest::openModelSettingsRequestsLabs()
{
    Fixture f;
    f.controller.openModelSettings();
    QCOMPARE(f.settingsOpened, 1);
}


void SummaryControllerTest::enabledRequestIgnoresPassiveAvailability()
{
    Fixture f;
    f.hasEnabled = true;
    f.enabled = true;
    f.availability = QStringLiteral("not_started");
    QVERIFY(!f.controller.available());
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 1);
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
}

void SummaryControllerTest::disabledEngineSubmitsNothing()
{
    Fixture f;
    f.hasEnabled = true;
    f.enabled = false;
    f.availability = QStringLiteral("ready");
    f.controller.summarizeSelection(f.room, f.eventIds);
    QCOMPARE(f.submits, 0);
    QCOMPARE(f.controller.state(), QStringLiteral("idle"));
}

void SummaryControllerTest::newRequestRetiresPredecessor()
{
    Fixture f;
    f.controller.summarizeSelection(f.room, f.eventIds);
    const quint64 first = f.lastJob();
    QCOMPARE(f.submits, 1);

    f.controller.summarizeFrom(f.room, f.eventIds.at(1));
    QCOMPARE(f.submits, 2);
    QVERIFY(f.cancels.contains(first));
    QCOMPARE(f.controller.state(), QStringLiteral("running"));
}

QTEST_MAIN(SummaryControllerTest)
#include "SummaryControllerTest.moc"
