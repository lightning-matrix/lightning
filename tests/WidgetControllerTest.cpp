
#include "matrix/MockMatrixClient.h"
#include "models/WidgetController.h"

#include <QEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <thread>

namespace {
constexpr int kSignalTimeoutMs = 5000;

QVariantMap widget(const QString &id, const QString &url,
                   const QString &refusal = {},
                   const QStringList &discloses = {})
{
    return QVariantMap{
        { QStringLiteral("id"), id },
        { QStringLiteral("creator"), QStringLiteral("@alice:mock.local") },
        { QStringLiteral("kind"), QStringLiteral("jitsi") },
        { QStringLiteral("name"), QStringLiteral("Standup") },
        { QStringLiteral("url"), url },
        { QStringLiteral("refusal"), refusal },
        { QStringLiteral("discloses"), discloses },
    };
}

bool login(MockMatrixClient &client)
{
    QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
    client.login(QStringLiteral("https://mock.local"),
                 QStringLiteral("alice"), QStringLiteral("x"));
    return spy.wait(kSignalTimeoutMs);
}

// Holds the answer so a read can outlive its deadline.
class DeferredWidgetClient : public MockMatrixClient
{
public:
    quint64 roomWidgets(const QString &, const QString &,
                        const QString &) override
    {
        ops.append(++nextOp);
        return nextOp;
    }
    quint64 writeRoomWidget(const QString &, const QString &,
                            const QString &) override
    {
        writeOps.append(++nextWriteOp);
        return nextWriteOp;
    }
    QList<quint64> ops;
    QList<quint64> writeOps;
    quint64 nextOp = 400;
    quint64 nextWriteOp = 900;
};

class RefusingWidgetClient : public MockMatrixClient
{
public:
    quint64 roomWidgets(const QString &, const QString &,
                        const QString &) override
    {
        ops.append(++nextOp);
        return ops.size() == 1 ? 0 : nextOp;
    }
    QList<quint64> ops;
    quint64 nextOp = 700;
};
}

class WidgetControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void listsWhatTheBackendAnswered()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a"),
                   {}, { QStringLiteral("user_id"),
                         QStringLiteral("connection") }),
            widget(QStringLiteral("w2"), QStringLiteral("https://ok.example/b")),
        };
        WidgetController model;
        model.setClient(&client);
        QVERIFY(model.supported());
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        QCOMPARE(model.rowCount({}), 2);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("id")).toString(),
                 QStringLiteral("w1"));
        QCOMPARE(model.rowAt(0).value(QStringLiteral("discloses"))
                     .toStringList().size(), 2);
    }

    void aRefusedWidgetIsShownWithItsReasonRatherThanDropped()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("bad"), QString(),
                   QStringLiteral("not_https")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] { return model.rowCount({}) == 1; },
                                kSignalTimeoutMs));
        const QModelIndex idx = model.index(0);
        QCOMPARE(model.data(idx, WidgetController::OpenableRole).toBool(), false);
        QCOMPARE(model.data(idx, WidgetController::RefusalRole).toString(),
                 QStringLiteral("not_https"));
        QCOMPARE(model.openWidget(0), false);
    }

    void openingIsByRowSoAnAddressCanNeverBeNamedFromQml()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] { return model.rowCount({}) == 1; },
                                kSignalTimeoutMs));
        QCOMPARE(model.openWidget(-1), false);
        QCOMPARE(model.openWidget(5), false);
        QVERIFY(model.rowAt(0).value(QStringLiteral("url")).toString()
                    .startsWith(QStringLiteral("https://")));
    }

    void anAnswerForAnotherRoomNeverRepaintsThisOne()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!first:mock.local"));
        model.refresh();
        model.setRoomId(QStringLiteral("!second:mock.local"));
        QTest::qWait(80);
        QCOMPARE(model.rowCount({}), 0);
        QCOMPARE(model.state(), QStringLiteral("idle"));

        Q_EMIT client.roomWidgetsReceived(999, QStringLiteral("!elsewhere:x"),
                                          true, true, client.mockWidgets);
        QTest::qWait(30);
        QCOMPARE(model.rowCount({}), 0);
    }

    void signingOutClearsTheList()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] { return model.rowCount({}) == 1; },
                                kSignalTimeoutMs));
        client.logout();
        QVERIFY(QTest::qWaitFor([&] { return model.rowCount({}) == 0; },
                                kSignalTimeoutMs));
    }

    void everyDisclosureKeyRendersAsASentenceIncludingUnknownOnes()
    {
        WidgetController model;
        for (const char *key : { "user_id", "display_name", "avatar_url",
                                 "device_id", "room_id", "theme", "language",
                                 "homeserver", "connection" }) {
            const QString text = model.disclosureText(QLatin1String(key));
            QVERIFY2(!text.isEmpty(), key);
            QVERIFY2(text != QLatin1String(key), key);
            QVERIFY2(text.contains(QLatin1Char(' ')),
                     qPrintable(QStringLiteral("%1 renders as a single word")
                                    .arg(QLatin1String(key))));
        }
        const QString unknown = model.disclosureText(
            QStringLiteral("org.example.something_new"));
        QVERIFY(!unknown.isEmpty());
        QVERIFY(unknown.contains(QStringLiteral("org.example.something_new")));
    }

    void everyRefusalReasonRendersAsASentence()
    {
        WidgetController model;
        for (const char *reason : { "not_https", "has_userinfo",
                                    "templated_authority", "no_host",
                                    "not_a_url" }) {
            const QString text = model.refusalText(QLatin1String(reason));
            QVERIFY2(!text.isEmpty(), reason);
            QVERIFY2(!text.contains(QLatin1String(reason)), reason);
        }
        QVERIFY(!model.refusalText(QStringLiteral("something-new")).isEmpty());
    }

    void aBackendWithoutWidgetsIsAbsentRatherThanEmpty()
    {
        WidgetController model;
        QCOMPARE(model.supported(), false);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QCOMPARE(model.rowCount({}), 0);
        QCOMPARE(model.openWidget(0), false);
    }

    void addingIsRefusedWhenTheRoomDidNotGrantIt()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgetsCanManage = false;
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        QVERIFY2(!model.canManage(), "the read said no");
        model.addWidget(QStringLiteral("m.custom"), QStringLiteral("x"),
                        QStringLiteral("https://ok.example/"));
        model.removeWidget(0);
        QVERIFY2(client.widgetWrites.isEmpty(),
                 "a refused account must send nothing, not send and fail");
        WidgetController fresh;
        fresh.setClient(&client);
        fresh.setRoomId(QStringLiteral("!r:mock.local"));
        fresh.addWidget(QStringLiteral("m.custom"), QStringLiteral("x"),
                        QStringLiteral("https://ok.example/"));
        QVERIFY(client.widgetWrites.isEmpty());
    }

    void addingPublishesElementsShapeUnderAFreshIdAndRereads()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        QVERIFY(model.canManage());

        QSignalSpy done(&model, &WidgetController::writeFinished);
        model.addWidget(QStringLiteral("m.jitsi"), QStringLiteral("Standup"),
                        QStringLiteral("https://meet.example/daily-sync"));
        QVERIFY(model.writing());
        QCOMPARE(client.widgetWrites.size(), 1);
        const auto &[room, id, json] = client.widgetWrites.first();
        QCOMPARE(room, QStringLiteral("!r:mock.local"));
        QVERIFY2(!id.isEmpty() && id != QLatin1String("Standup"),
                 "the state key is an opaque id, never the name");
        const QJsonObject content = QJsonDocument::fromJson(json.toUtf8()).object();
        QCOMPARE(content.value(QStringLiteral("type")).toString(),
                 QStringLiteral("m.jitsi"));
        QCOMPARE(content.value(QStringLiteral("url")).toString(),
                 QStringLiteral("https://meet.example/daily-sync"));
        QCOMPARE(content.value(QStringLiteral("name")).toString(),
                 QStringLiteral("Standup"));
        QCOMPARE(content.value(QStringLiteral("creatorUserId")).toString(),
                 client.currentUserId());
        const QJsonObject data = content.value(QStringLiteral("data")).toObject();
        QCOMPARE(data.value(QStringLiteral("domain")).toString(),
                 QStringLiteral("meet.example"));
        QCOMPARE(data.value(QStringLiteral("conferenceId")).toString(),
                 QStringLiteral("daily-sync"));

        model.addWidget(QStringLiteral("m.custom"), QStringLiteral("y"),
                        QStringLiteral("https://ok.example/"));
        QCOMPARE(client.widgetWrites.size(), 1);

        QVERIFY(done.wait(kSignalTimeoutMs));
        QCOMPARE(done.first().at(0).toBool(), true);
        QVERIFY(!model.writing());
    }

    void removingWritesAnEmptyObjectUnderTheRowsOwnId()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
            widget(QStringLiteral("w2"), QStringLiteral("https://ok.example/b")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));

        model.removeWidget(1);
        QCOMPARE(client.widgetWrites.size(), 1);
        const auto &[room, id, json] = client.widgetWrites.first();
        QCOMPARE(id, QStringLiteral("w2"));
        QCOMPARE(QJsonDocument::fromJson(json.toUtf8()).object().size(), 0);
        model.removeWidget(7);
        model.removeWidget(-1);
        QCOMPARE(client.widgetWrites.size(), 1);
    }

    void aWriteAnsweredAfterARoomSwitchDoesNotWedgeTheController()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!a:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        QVERIFY(model.canManage());
        model.addWidget(QStringLiteral("m.custom"), QStringLiteral("x"),
                        QStringLiteral("https://ok.example/"));
        QVERIFY(model.writing());
        model.setRoomId(QStringLiteral("!b:mock.local"));
        QVERIFY2(!model.canManage(), "room B has granted nothing yet");
        QTRY_VERIFY2(!model.writing(), "the answer for A must free the controller");
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        model.addWidget(QStringLiteral("m.custom"), QStringLiteral("y"),
                        QStringLiteral("https://ok.example/"));
        QCOMPARE(client.widgetWrites.size(), 2);
    }

    void theAddressRuleIsTheOneTheBrowserExitApplies()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        WidgetController model;
        model.setClient(&client);
        QVERIFY(model.urlIsAcceptable(QStringLiteral("https://pad.example/p/x")));
        QVERIFY(model.urlIsAcceptable(QStringLiteral("  https://pad.example/  ")));
        QVERIFY(!model.urlIsAcceptable(QStringLiteral("http://pad.example/")));
        QVERIFY(!model.urlIsAcceptable(QStringLiteral("https://u:p@pad.example/")));
        QVERIFY(!model.urlIsAcceptable(QStringLiteral("javascript:alert(1)")));
        QVERIFY(!model.urlIsAcceptable(QStringLiteral("https://")));
        QVERIFY(!model.urlIsAcceptable(QString()));
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        model.addWidget(QStringLiteral("m.custom"), QStringLiteral("x"),
                        QStringLiteral("http://pad.example/"));
        QVERIFY(client.widgetWrites.isEmpty());
    }



    void queuedOldClientSignalsCannotCompleteAReusedTicket()
    {
        DeferredWidgetClient oldClient;
        DeferredWidgetClient newClient;
        WidgetController model;
        const QString room = QStringLiteral("!r:mock.local");
        model.setClient(&oldClient);
        model.setRoomId(room);
        model.refresh();
        const quint64 oldOp = oldClient.ops.last();
        std::thread emitter([&] {
            Q_EMIT oldClient.roomWidgetsReceived(
                oldOp, room, true, true,
                { widget(QStringLiteral("old"), QStringLiteral("https://ok.example/old")) });
        });
        emitter.join();

        model.setClient(&newClient);
        model.refresh();
        QCOMPARE(newClient.ops.last(), oldOp);
        QCoreApplication::sendPostedEvents(&model, QEvent::MetaCall);
        QCOMPARE(model.state(), QStringLiteral("loading"));
        QCOMPARE(model.rowCount(), 0);
        Q_EMIT newClient.roomWidgetsReceived(
            newClient.ops.last(), room, true, true,
            { widget(QStringLiteral("new"), QStringLiteral("https://ok.example/new")) });
        QCOMPARE(model.state(), QStringLiteral("ready"));
        QCOMPARE(model.rowAt(0).value(QStringLiteral("id")).toString(),
                 QStringLiteral("new"));
    }

    void aSuccessfulWriteSupersedesAnOlderPendingRead()
    {
        DeferredWidgetClient client;
        WidgetController model;
        const QString room = QStringLiteral("!r:mock.local");
        const QVariantList oldRows{
            widget(QStringLiteral("old"), QStringLiteral("https://ok.example/old"))
        };
        model.setClient(&client);
        model.setRoomId(room);
        model.refresh();
        Q_EMIT client.roomWidgetsReceived(client.ops.last(), room, true, true, oldRows);
        model.refresh();
        const quint64 staleRead = client.ops.last();
        model.removeWidget(0);
        QVERIFY(model.writing());
        Q_EMIT client.roomWidgetWritten(client.writeOps.last(), room, true, QString());
        QCOMPARE(client.ops.size(), 3);
        const quint64 currentRead = client.ops.last();
        QVERIFY(currentRead != staleRead);
        Q_EMIT client.roomWidgetsReceived(staleRead, room, true, true, oldRows);
        QCOMPARE(model.state(), QStringLiteral("loading"));
        Q_EMIT client.roomWidgetsReceived(currentRead, room, true, true, {});
        QCOMPARE(model.state(), QStringLiteral("ready"));
        QCOMPARE(model.rowCount(), 0);
    }

    void aReadThatNeverAnswersStopsLoadingAndALateAnswerStillLands()
    {
        DeferredWidgetClient client;
        WidgetController model;
        model.setProperty("readDeadlineMs", 1);
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QCOMPARE(model.state(), QStringLiteral("loading"));
        const quint64 op = client.ops.last();

        QTRY_VERIFY_WITH_TIMEOUT(model.state() == QLatin1String("no_answer"),
                                 2000);

        Q_EMIT client.roomWidgetsReceived(
            op, QStringLiteral("!r:mock.local"), true, true,
            { widget(QStringLiteral("w1"),
                     QStringLiteral("https://ok.example/a")) });
        QCOMPARE(model.state(), QStringLiteral("ready"));
        QCOMPARE(model.rowCount({}), 1);
    }

    void aRetryAfterADeadlineDropsTheOldWidgetTicket()
    {
        DeferredWidgetClient client;
        WidgetController model;
        model.setProperty("readDeadlineMs", 1);
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        const quint64 first = client.ops.last();
        QTRY_VERIFY_WITH_TIMEOUT(model.state() == QLatin1String("no_answer"),
                                 2000);

        model.refresh();
        QCOMPARE(client.ops.size(), 2);
        const quint64 second = client.ops.last();
        QVERIFY(second != first);

        Q_EMIT client.roomWidgetsReceived(
            first, QStringLiteral("!r:mock.local"), true, true,
            { widget(QStringLiteral("old"),
                     QStringLiteral("https://ok.example/old")) });
        QCOMPARE(model.rowCount({}), 0);

        Q_EMIT client.roomWidgetsReceived(
            second, QStringLiteral("!r:mock.local"), true, true,
            { widget(QStringLiteral("w1"),
                     QStringLiteral("https://ok.example/a")) });
        QCOMPARE(model.state(), QStringLiteral("ready"));
        QCOMPARE(model.rowCount({}), 1);

        Q_EMIT client.roomWidgetsReceived(
            first, QStringLiteral("!r:mock.local"), true, true,
            { widget(QStringLiteral("old"),
                     QStringLiteral("https://ok.example/old")) });
        QCOMPARE(model.rowCount({}), 1);
    }

    void aRefusedReadShowsNoSpinnerAndCanBeRetried()
    {
        RefusingWidgetClient client;
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));

        model.refresh();
        QCOMPARE(client.ops.size(), 1);
        QCOMPARE(model.state(), QStringLiteral("error"));

        model.refresh();
        QCOMPARE(client.ops.size(), 2);
        QCOMPARE(model.state(), QStringLiteral("loading"));
        Q_EMIT client.roomWidgetsReceived(
            client.ops.last(), QStringLiteral("!r:mock.local"), true, true,
            { widget(QStringLiteral("w1"),
                     QStringLiteral("https://ok.example/a")) });
        QCOMPARE(model.state(), QStringLiteral("ready"));
        QCOMPARE(model.rowCount({}), 1);
    }

    void aRoomOrAccountChangeDropsTheTimedOutTicket()
    {
        DeferredWidgetClient client;
        WidgetController model;
        model.setProperty("readDeadlineMs", 1);
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        const quint64 op = client.ops.last();
        QTRY_VERIFY_WITH_TIMEOUT(model.state() == QLatin1String("no_answer"),
                                 2000);

        model.setRoomId(QStringLiteral("!other:mock.local"));
        QCOMPARE(model.state(), QStringLiteral("idle"));
        Q_EMIT client.roomWidgetsReceived(
            op, QStringLiteral("!r:mock.local"), true, true,
            { widget(QStringLiteral("w1"),
                     QStringLiteral("https://ok.example/a")) });
        QCOMPARE(model.rowCount({}), 0);
        QCOMPARE(model.state(), QStringLiteral("idle"));

        model.refresh();
        QCOMPARE(model.state(), QStringLiteral("loading"));
        const quint64 current = client.ops.last();
        client.logout();
        Q_EMIT client.roomWidgetsReceived(
            current, QStringLiteral("!other:mock.local"), true, true,
            { widget(QStringLiteral("w1"),
                     QStringLiteral("https://ok.example/a")) });
        QCOMPARE(model.rowCount({}), 0);
    }
};

QTEST_MAIN(WidgetControllerTest)
#include "WidgetControllerTest.moc"
