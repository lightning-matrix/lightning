
#include "matrix/MockMatrixClient.h"
#include "models/WidgetController.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QUrl>
#include <QtTest/QtTest>

namespace {
constexpr int kSignalTimeoutMs = 5000;

QVariantMap widget(const QString &id, const QString &url,
                   const QString &refusal = {},
                   const QStringList &discloses = {})
{
    return QVariantMap{
        { QStringLiteral("id"), id },
        { QStringLiteral("stateKey"), id },
        { QStringLiteral("creator"), QStringLiteral("@alice:mock.local") },
        { QStringLiteral("kind"), QStringLiteral("jitsi") },
        { QStringLiteral("name"), QStringLiteral("Standup") },
        { QStringLiteral("url"), url },
        { QStringLiteral("refusal"), refusal },
        { QStringLiteral("discloses"), discloses },
    };
}

QVariantMap widgetWithKey(const QString &id, const QString &stateKey,
                          const QString &url,
                          const QStringList &discloses = {})
{
    QVariantMap row = widget(id, url, {}, discloses);
    row.insert(QStringLiteral("stateKey"), stateKey);
    return row;
}

bool login(MockMatrixClient &client)
{
    QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
    client.login(QStringLiteral("https://mock.local"),
                 QStringLiteral("alice"), QStringLiteral("x"));
    return spy.wait(kSignalTimeoutMs);
}

QVariantMap prepare(WidgetController &model, int row)
{
    QVariantMap out;
    if (!QMetaObject::invokeMethod(&model, "prepareOpen", Qt::DirectConnection,
                                   Q_RETURN_ARG(QVariantMap, out),
                                   Q_ARG(int, row)))
        return {};
    return out;
}

QVariantMap preview(WidgetController &model)
{
    QVariantMap out;
    if (!QMetaObject::invokeMethod(&model, "previewOpen",
                                   Qt::DirectConnection,
                                   Q_RETURN_ARG(QVariantMap, out)))
        return {};
    return out;
}

QVariantMap reprepare(WidgetController &model)
{
    QVariantMap out;
    if (!QMetaObject::invokeMethod(&model, "reprepareOpen",
                                   Qt::DirectConnection,
                                   Q_RETURN_ARG(QVariantMap, out)))
        return {};
    return out;
}

QString confirm(WidgetController &model, const QString &ticket)
{
    QString out;
    if (!QMetaObject::invokeMethod(&model, "confirmOpen", Qt::DirectConnection,
                                   Q_RETURN_ARG(QString, out),
                                   Q_ARG(QString, ticket)))
        return {};
    return out;
}

QString outcomeText(WidgetController &model, const QString &category)
{
    QString out;
    QMetaObject::invokeMethod(&model, "openOutcomeText", Qt::DirectConnection,
                              Q_RETURN_ARG(QString, out),
                              Q_ARG(QString, category));
    return out;
}

void cancel(WidgetController &model)
{
    QMetaObject::invokeMethod(&model, "cancelOpen", Qt::DirectConnection);
}

// Keep the shared tests compilable against the pre-ticket controller, where the
// opener seam does not exist yet; there every new case fails at prepareOpen.
template <typename C, typename F>
auto installOpener(C &model, F opener, int)
    -> decltype(model.setOpenerForTest(opener), void())
{
    model.setOpenerForTest(opener);
}
template <typename C, typename F>
void installOpener(C &, F, long) {}

bool reload(WidgetController &model, int rows,
            const QString &firstStateKey = {})
{
    model.refresh();
    return QTest::qWaitFor([&] {
        return model.state() == QLatin1String("ready")
            && model.rowCount({}) == rows
            && (firstStateKey.isEmpty()
                || model.rowAt(0).value(QStringLiteral("stateKey")).toString()
                       == firstStateKey);
    }, kSignalTimeoutMs);
}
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
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        QVERIFY(prepare(model, 0).value(QStringLiteral("ticket")).toString().isEmpty());
        QCOMPARE(confirm(model, QStringLiteral("0")), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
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
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        QVERIFY(model.rowAt(0).value(QStringLiteral("url")).toString()
                    .startsWith(QStringLiteral("https://")));
        const QVariantMap prepared = prepare(model, 0);
        QVERIFY(!prepared.isEmpty());
        QVERIFY2(!prepared.contains(QStringLiteral("url")),
                 "QML gets the origin, never an address it could hand on");
        QCOMPARE(prepared.value(QStringLiteral("origin")).toString(),
                 QStringLiteral("https://ok.example"));
        QCOMPARE(confirm(model, QStringLiteral("999999")),
                 QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
        QVERIFY(prepare(model, -1).value(QStringLiteral("ticket"))
                    .toString().isEmpty());
        QVERIFY(prepare(model, 5).value(QStringLiteral("ticket"))
                    .toString().isEmpty());
        QVERIFY2(model.metaObject()->indexOfMethod("openWidget(int)") < 0,
                 "there must be no row-based open path");
        QVERIFY2(model.metaObject()->indexOfMethod("rowAt(int)") < 0,
                 "QML must not read a raw widget row");
        QVERIFY2(!model.roleNames().values().contains(
                     QByteArrayLiteral("url")),
                 "the model must not expose a URL role to QML");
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
                                    "not_a_url", "jitsi_wrapper_unsupported" }) {
            const QString text = model.refusalText(QLatin1String(reason));
            QVERIFY2(!text.isEmpty(), reason);
            QVERIFY2(!text.contains(QLatin1String(reason)), reason);
        }
        const QString wrapper =
            model.refusalText(QStringLiteral("jitsi_wrapper_unsupported"));
        QVERIFY2(wrapper.contains(QStringLiteral("Element")), qPrintable(wrapper));
        QVERIFY(!model.refusalText(QStringLiteral("something-new")).isEmpty());
    }

    void anAdaptedWrapperOffersTheDirectMeetingAtItsOwnOrigin()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        QVariantMap adapted = widget(
            QStringLiteral("w1"), QStringLiteral("https://meet.example/Standup"));
        adapted.insert(QStringLiteral("adapted"), true);
        adapted.insert(QStringLiteral("originalOrigin"),
                       QStringLiteral("https://app.element.io"));
        client.mockWidgets = { adapted };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);

        const QVariantMap prepared = prepare(model, 0);
        QCOMPARE(prepared.value(QStringLiteral("origin")).toString(),
                 QStringLiteral("https://meet.example"));
        QCOMPARE(prepared.value(QStringLiteral("adapted")).toBool(), true);
        QCOMPARE(prepared.value(QStringLiteral("originalOrigin")).toString(),
                 QStringLiteral("https://app.element.io"));
        const QString notice =
            prepared.value(QStringLiteral("adaptedNotice")).toString();
        QVERIFY2(notice.contains(QStringLiteral("https://meet.example")),
                 qPrintable(notice));

        const QString ticket = prepared.value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());
        QCOMPARE(confirm(model, ticket), QStringLiteral("opened"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://meet.example/Standup")));
    }

    void anUnsupportedWrapperIsRefusedAndNeverLaunched()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"),
                   QStringLiteral("https://app.element.io/jitsi.html#conferenceId=x"),
                   QStringLiteral("jitsi_wrapper_unsupported")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);

        const QVariantMap prepared = prepare(model, 0);
        QCOMPARE(prepared.value(QStringLiteral("openable")).toBool(), false);
        QCOMPARE(prepared.value(QStringLiteral("refusal")).toString(),
                 QStringLiteral("jitsi_wrapper_unsupported"));
        const QString ticket = prepared.value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());
        QCOMPARE(confirm(model, ticket), QStringLiteral("refused"));
        QCOMPARE(opened.size(), 0);
    }

    void aBackendWithoutWidgetsIsAbsentRatherThanEmpty()
    {
        WidgetController model;
        QCOMPARE(model.supported(), false);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QCOMPARE(model.rowCount({}), 0);
        QVERIFY(prepare(model, 0).isEmpty());
        QCOMPARE(confirm(model, QStringLiteral("1")), QStringLiteral("stale"));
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

    void aCredentialBearingAddressIsRefusedBeforeItIsPublished()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        WidgetController model;
        model.setClient(&client);
        QVERIFY(!model.urlIsAcceptable(
            QStringLiteral("https://meet.example/room?access_token=secret")));
        QVERIFY(!model.urlIsAcceptable(
            QStringLiteral("https://meet.example/room#access_token=secret")));
        QVERIFY(!model.urlIsAcceptable(
            QStringLiteral("https://hs.example/_matrix/media/v3/download/a/b")));
        QVERIFY(model.refusalText(QStringLiteral("credential_bearing"))
                    .contains(QStringLiteral("access token")));
        model.setRoomId(QStringLiteral("!r:mock.local"));
        model.refresh();
        QVERIFY(QTest::qWaitFor([&] {
            return model.state() == QLatin1String("ready");
        }, kSignalTimeoutMs));
        model.addWidget(QStringLiteral("m.jitsi"), QStringLiteral("Standup"),
                        QStringLiteral("https://meet.example/room?access_token=secret"));
        QVERIFY(client.widgetWrites.isEmpty());
    }

    void aConfirmationOpensTheWidgetThatWasReviewedNotTheRowItNowNames()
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
        QVERIFY(reload(model, 2, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w2"), QStringLiteral("https://ok.example/b")),
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        QVERIFY(reload(model, 2, QStringLiteral("w2")));

        QCOMPARE(confirm(model, ticket), QStringLiteral("opened"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://ok.example/a")));
    }

    void aChangedAddressUnderTheSameIdNeedsAFreshReview()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://evil.example/x")),
        };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));

        QCOMPARE(confirm(model, ticket), QStringLiteral("changed"));
        QCOMPARE(opened.size(), 0);
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));

        const QString reviewed =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!reviewed.isEmpty());
        QCOMPARE(confirm(model, reviewed), QStringLiteral("opened"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://evil.example/x")));
    }

    void aChangedDisclosureSetUnderTheSameIdNeedsAFreshReview()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a"),
                   {}, { QStringLiteral("user_id") }),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a"),
                   {}, { QStringLiteral("user_id"), QStringLiteral("theme") }),
        };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));

        QCOMPARE(confirm(model, ticket), QStringLiteral("changed"));
        QCOMPARE(opened.size(), 0);
    }

    void aRemovedWidgetCannotBeConfirmed()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets.clear();
        QVERIFY(reload(model, 0));

        QCOMPARE(confirm(model, ticket), QStringLiteral("gone"));
        QCOMPARE(opened.size(), 0);
    }

    void aSecondPrepareInvalidatesTheFirstTicket()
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
        QVERIFY(reload(model, 2, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString first =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        const QString second =
            prepare(model, 1).value(QStringLiteral("ticket")).toString();
        QVERIFY(!first.isEmpty());
        QVERIFY(!second.isEmpty());
        QVERIFY(first != second);

        QCOMPARE(confirm(model, first), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
        QCOMPARE(confirm(model, second), QStringLiteral("opened"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://ok.example/b")));
    }

    void aCancelledSheetLeavesNoTicket()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());
        cancel(model);
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
    }

    void aTicketDoesNotSurviveARoomSwitch()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!first:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        model.setRoomId(QStringLiteral("!second:mock.local"));
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
    }

    void aTicketDoesNotSurviveSignOut()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.logout();
        QVERIFY(QTest::qWaitFor([&] { return model.rowCount({}) == 0; },
                                kSignalTimeoutMs));
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
    }

    void aTicketIsSingleUse()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        QCOMPARE(confirm(model, ticket), QStringLiteral("opened"));
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 1);
    }

    void aRefusedAddressIsNeverLaunched()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("http://ok.example/a"),
                   QStringLiteral("not_https")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QVariantMap prepared = prepare(model, 0);
        const QString ticket = prepared.value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());
        QCOMPARE(prepared.value(QStringLiteral("openable")).toBool(), false);

        QCOMPARE(confirm(model, ticket), QStringLiteral("refused"));
        QCOMPARE(opened.size(), 0);
    }

    void anHttpsAddressWithCredentialsIsNotOpenable()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widgetWithKey(QStringLiteral("w1"), QStringLiteral("w1"),
                          QStringLiteral("https://user:pw@ok.example/a"),
                          { QStringLiteral("connection") }),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QVariantMap prepared = prepare(model, 0);
        QVERIFY(!prepared.value(QStringLiteral("ticket")).toString().isEmpty());
        QCOMPARE(prepared.value(QStringLiteral("openable")).toBool(), false);
        QCOMPARE(confirm(model, prepared.value(QStringLiteral("ticket")).toString()),
                 QStringLiteral("refused"));
        QCOMPARE(opened.size(), 0);
    }

    void aFailedLaunchIsReportedAsSuch()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return false;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        QCOMPARE(confirm(model, ticket), QStringLiteral("launch_failed"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://ok.example/a")));
    }

    void aRowWhoseBackendOmittedTheStateKeyStillBindsByItsId()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        QVariantMap bare =
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a"));
        bare.remove(QStringLiteral("stateKey"));
        client.mockWidgets = { bare };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w2"), QStringLiteral("https://ok.example/b")),
            bare,
        };
        QVERIFY(reload(model, 2));
        QCOMPARE(confirm(model, ticket), QStringLiteral("opened"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://ok.example/a")));
    }

    void aChangedWidgetThatGoesBackStaysChangedForThatTicket()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/b")),
        };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));

        QCOMPARE(confirm(model, ticket), QStringLiteral("changed"));
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
    }

    void aRemovedWidgetThatComesBackStaysGoneForThatTicket()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets.clear();
        QVERIFY(reload(model, 0));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a")),
        };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));

        QCOMPARE(confirm(model, ticket), QStringLiteral("gone"));
        QCOMPARE(confirm(model, ticket), QStringLiteral("stale"));
        QCOMPARE(opened.size(), 0);
    }

    void aReorderedAndChangedWidgetIsNotOpenedAsItsNeighbour()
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
        QVERIFY(reload(model, 2, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w2"), QStringLiteral("https://ok.example/b")),
            widget(QStringLiteral("w1"), QStringLiteral("https://evil.example/x")),
        };
        QVERIFY(reload(model, 2, QStringLiteral("w2")));

        QCOMPARE(confirm(model, ticket), QStringLiteral("changed"));
        QCOMPARE(opened.size(), 0);
    }

    void aChangedReviewCanBePreparedAgainFromTheNewSnapshot()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"), QStringLiteral("https://ok.example/a"),
                   {}, { QStringLiteral("user_id") }),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString first =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!first.isEmpty());

        QVariantMap updated =
            widget(QStringLiteral("w1"), QStringLiteral("https://new.example/x"),
                   {}, { QStringLiteral("user_id"), QStringLiteral("theme") });
        updated.insert(QStringLiteral("name"), QStringLiteral("Standup 2"));
        updated.insert(QStringLiteral("creator"),
                       QStringLiteral("@bob:mock.local"));
        client.mockWidgets = { updated };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QCOMPARE(confirm(model, first), QStringLiteral("changed"));
        QCOMPARE(opened.size(), 0);

        const QVariantMap again = reprepare(model);
        QVERIFY(!again.isEmpty());
        const QString second = again.value(QStringLiteral("ticket")).toString();
        QVERIFY(!second.isEmpty());
        QVERIFY(second != first);
        QCOMPARE(again.value(QStringLiteral("name")).toString(),
                 QStringLiteral("Standup 2"));
        QCOMPARE(again.value(QStringLiteral("creator")).toString(),
                 QStringLiteral("@bob:mock.local"));
        QCOMPARE(again.value(QStringLiteral("origin")).toString(),
                 QStringLiteral("https://new.example"));
        QCOMPARE(again.value(QStringLiteral("discloses")).toStringList().size(),
                 2);

        QCOMPARE(confirm(model, second), QStringLiteral("opened"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl(QStringLiteral("https://new.example/x")));
    }

    void aChangedRefusedReplacementPreviewsWithoutTickets()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widget(QStringLiteral("w1"),
                   QStringLiteral("https://ok.example/a")),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widget(QStringLiteral("w1"),
                   QStringLiteral("https://element.example/widgets/jitsi.html"
                                  "#conferenceId=room"),
                   QStringLiteral("jitsi_wrapper_unsupported")),
        };
        QVERIFY(reload(model, 1, QStringLiteral("w1")));
        QCOMPARE(confirm(model, ticket), QStringLiteral("changed"));

        const QVariantMap before = preview(model);
        QVERIFY(!before.isEmpty());
        QVERIFY(before.value(QStringLiteral("ticket")).toString().isEmpty());
        QCOMPARE(before.value(QStringLiteral("refusal")).toString(),
                 QStringLiteral("jitsi_wrapper_unsupported"));
        QCOMPARE(before.value(QStringLiteral("openable")).toBool(), false);

        const QVariantMap again = reprepare(model);
        QVERIFY(!again.isEmpty());
        QVERIFY(again.value(QStringLiteral("ticket")).toString().isEmpty());
        QCOMPARE(again.value(QStringLiteral("refusal")).toString(),
                 QStringLiteral("jitsi_wrapper_unsupported"));
        QCOMPARE(opened.size(), 0);
    }

    void aNewStateKeyUnderTheSameBoundedIdIsGone()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockWidgets = {
            widgetWithKey(QStringLiteral("bounded-id"),
                          QStringLiteral("state-key-one"),
                          QStringLiteral("https://ok.example/a"),
                          { QStringLiteral("connection") }),
        };
        WidgetController model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:mock.local"));
        QVERIFY(reload(model, 1));
        QList<QUrl> opened;
        installOpener(model, [&](const QUrl &url) {
            opened.append(url);
            return true;
        }, 0);
        const QString ticket =
            prepare(model, 0).value(QStringLiteral("ticket")).toString();
        QVERIFY(!ticket.isEmpty());

        client.mockWidgets = {
            widgetWithKey(QStringLiteral("bounded-id"),
                          QStringLiteral("state-key-two"),
                          QStringLiteral("https://ok.example/a"),
                          { QStringLiteral("connection") }),
        };
        QVERIFY(reload(model, 1));

        QCOMPARE(confirm(model, ticket), QStringLiteral("gone"));
        QCOMPARE(opened.size(), 0);
    }

    void everyFailureCategoryRendersAsASentence()
    {
        WidgetController model;
        for (const char *category : { "stale", "changed", "gone",
                                      "launch_failed" }) {
            const QString text = outcomeText(model, QLatin1String(category));
            QVERIFY2(!text.isEmpty(), category);
            QVERIFY2(!text.contains(QLatin1String(category)), category);
        }
        QVERIFY(outcomeText(model, QStringLiteral("opened")).isEmpty());
    }

};

QTEST_MAIN(WidgetControllerTest)
#include "WidgetControllerTest.moc"
