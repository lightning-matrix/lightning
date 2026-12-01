// A local trust-policy send refusal must say which policy refused it and offer
// the recovery flow it needs. Opening that flow never resends the message, and
// an account switch leaves the captured failure with no action.

#include "app/AppController.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QtTest>

namespace {

constexpr int kTimeoutMs = 5000;
const QString kRoom = QStringLiteral("!room:mock.local");

class CountingClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    int retried = 0;

    void retryFailedSend(const QString &, const QString &) override
    {
        ++retried;
    }
};

struct Harness {
    std::unique_ptr<QQmlApplicationEngine> engine;
    std::unique_ptr<QQuickWindow> window;
    std::unique_ptr<QObject> view;
    QQuickItem *root = nullptr;
    QStringList warnings;
};

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    const auto children = parent->childItems();
    for (QQuickItem *child : children) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}

QVariantMap failedEcho(AppController &app, const QString &category,
                       const QStringList &users = {})
{
    QVariantMap fixture;
    const auto roles = app.timeline()->roleNames();
    for (auto it = roles.cbegin(); it != roles.cend(); ++it)
        fixture.insert(QString::fromUtf8(it.value()), QVariant{});

    fixture.insert(QStringLiteral("isVirtual"), false);
    fixture.insert(QStringLiteral("isStateActivity"), false);
    fixture.insert(QStringLiteral("isCallEvent"), false);
    fixture.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
    fixture.insert(QStringLiteral("showSenderIdentity"), true);
    fixture.insert(QStringLiteral("eventId"), QString{});
    fixture.insert(QStringLiteral("itemId"), QStringLiteral("failed-item"));
    fixture.insert(QStringLiteral("sender"),
                   QStringLiteral("@me:mock.local"));
    fixture.insert(QStringLiteral("senderDisplayName"),
                   QStringLiteral("Me"));
    fixture.insert(QStringLiteral("senderInitials"), QStringLiteral("M"));
    fixture.insert(QStringLiteral("body"), QStringLiteral("hello"));
    fixture.insert(QStringLiteral("eventType"), 0);
    fixture.insert(QStringLiteral("status"), 2);
    fixture.insert(QStringLiteral("isOwn"), true);
    fixture.insert(QStringLiteral("isLocalEcho"), true);
    fixture.insert(QStringLiteral("timestamp"),
                   QDateTime::currentDateTimeUtc());
    fixture.insert(QStringLiteral("redacted"), false);
    fixture.insert(QStringLiteral("edited"), false);
    fixture.insert(QStringLiteral("isEncrypted"), false);
    fixture.insert(QStringLiteral("isDecrypted"), true);
    fixture.insert(QStringLiteral("undecryptable"), false);
    fixture.insert(QStringLiteral("errorKind"), QString{});
    for (const char *flag : { "isImage", "isFile", "isVideo", "isAudio",
                              "isSticker", "mediaIsVoice", "isThreadRoot",
                              "mentionsMe", "mentionsRoom" })
        fixture.insert(QString::fromLatin1(flag), false);
    for (const char *zero : { "mediaDurationMs", "mediaWidth", "mediaHeight",
                              "mediaSize" })
        fixture.insert(QString::fromLatin1(zero), 0);
    for (const char *empty : { "mediaKey", "mediaFilename", "mediaMimetype",
                               "replyToEventId" })
        fixture.insert(QString::fromLatin1(empty), QString{});
    fixture.insert(QStringLiteral("reactions"), QVariantList{});
    fixture.insert(QStringLiteral("readReceipts"), QVariantList{});
    fixture.insert(QStringLiteral("readReceiptsTotal"), 0);
    fixture.insert(QStringLiteral("sendErrorCategory"), category);
    fixture.insert(QStringLiteral("sendErrorUsers"), users);
    return fixture;
}

TimelineEvent failedEvent(const QString &category, const QStringList &users)
{
    TimelineEvent event;
    event.roomId = kRoom;
    event.eventId = QStringLiteral("$failed");
    event.itemId = QStringLiteral("failed-item");
    event.sender = QStringLiteral("@me:mock.local");
    event.body = QStringLiteral("hello");
    event.timestamp = QDateTime::currentDateTimeUtc();
    event.status = TimelineEvent::Failed;
    event.transactionId = QStringLiteral("txn-failed");
    event.sendErrorCategory = category;
    event.sendErrorUsers = users;
    return event;
}

bool load(AppController &app, TimelineModel &model, const QVariantMap &fixture,
          Harness &out)
{
    app.accounts()->setActiveUser(QStringLiteral("@me:mock.local"));
    out.engine = std::make_unique<QQmlApplicationEngine>();
    QObject::connect(out.engine.get(), &QQmlEngine::warnings,
                     [&out](const QList<QQmlError> &errors) {
                         for (const auto &error : errors)
                             out.warnings << error.toString();
                     });
    out.engine->rootContext()->setContextProperty("app", &app);
    out.engine->rootContext()->setContextProperty("model", fixture);
    out.engine->rootContext()->setContextProperty("index", 0);
    QSignalSpy created(out.engine.get(), &QQmlApplicationEngine::objectCreated);
    out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                               QStringLiteral("MessageDelegate"));
    if (created.isEmpty() && !created.wait(kTimeoutMs))
        return false;
    out.root = qobject_cast<QQuickItem *>(
        created.at(0).at(0).value<QObject *>());
    if (!out.root)
        return false;

    QQmlComponent viewComponent(out.engine.get());
    viewComponent.setData(R"(
import QtQuick
QtObject {
    property var timelineModel: null
    property string keyboardSelectedEventId: ""
    property var messageRangeIds: []
    property bool readOnlyContext: false
    property var dragSelection: null
    property bool roomEncrypted: false
    property string hoveredActionsKey: ""
    property string pinnedActionsKey: ""
    property int profileCalls: 0
    property string profileUser: ""
    property var openSenderProfile: function(member, anchor) {
        profileCalls += 1
        profileUser = member.userId || ""
    }
    property var sourceRowForViewRow: function(row) {
        return row === undefined ? 0 : row
    }
}
)", QUrl());
    out.view.reset(viewComponent.create());
    if (!out.view)
        return false;
    out.view->setProperty("timelineModel",
                          QVariant::fromValue<QObject *>(&model));
    QQmlProperty::write(out.root, QStringLiteral("timelineView"),
                        QVariant::fromValue(out.view.get()));

    out.window = std::make_unique<QQuickWindow>();
    out.window->resize(800, 480);
    out.root->setParentItem(out.window->contentItem());
    out.root->setWidth(700);
    out.window->show();
    for (int i = 0; i < 6; ++i)
        QCoreApplication::processEvents();
    return true;
}

void click(QQuickWindow *window, QQuickItem *item)
{
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                      item->mapToScene(QPointF(item->width() / 2,
                                               item->height() / 2))
                          .toPoint());
}

} // namespace

class SendPolicyFailureQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aRefusedSendNamesItsPolicyCause_data();
    void aRefusedSendNamesItsPolicyCause();
    void aSessionPolicyActionStartsVerificationWithoutResending_data();
    void aSessionPolicyActionStartsVerificationWithoutResending();
    void aChangedIdentityActionOpensReviewWithoutResending_data();
    void aChangedIdentityActionOpensReviewWithoutResending();
    void aStaleAccountCannotOpenTheRecoveryFlow();
    void aReusedRowCapturesTheNewSendAccount();
    void anUnownedFailureCannotOpenRecovery();
    void multipleIdentityTargetsAndStaleSelections_data();
    void multipleIdentityTargetsAndStaleSelections();
    void nonPolicyFailuresOfferNoPolicyAction_data();
    void nonPolicyFailuresOfferNoPolicyAction();
};

void SendPolicyFailureQmlTest::aRefusedSendNamesItsPolicyCause_data()
{
    QTest::addColumn<QString>("category");
    QTest::addColumn<QString>("phrase");
    QTest::addColumn<QString>("action");

    QTest::newRow("no cross-signing")
        << "cross_signing_missing" << "cross-signing keys"
        << "Verify this session";
    QTest::newRow("own session unverified")
        << "own_session_unverified" << "is not verified"
        << "Verify this session";
    QTest::newRow("cross verification required")
        << "cross_verification_required" << "cross-signing verification"
        << "Verify this session";
    QTest::newRow("changed identity")
        << "verified_identity_changed" << "identity changed"
        << "Review identity";
    QTest::newRow("unsigned recipient device")
        << "verified_user_unsigned_device" << "device is unsigned"
        << "Review identity";
}

void SendPolicyFailureQmlTest::aRefusedSendNamesItsPolicyCause()
{
    QFETCH(QString, category);
    QFETCH(QString, phrase);
    QFETCH(QString, action);

    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(
        kRoom, { failedEvent(category, { QStringLiteral("@alice:mock.local") }) },
        0);
    model.setRoomId(kRoom);

    const QVariantMap fixture =
        failedEcho(app, category, { QStringLiteral("@alice:mock.local") });
    Harness harness;
    QVERIFY(load(app, model, fixture, harness));

    auto *status = findVisual(harness.root, QStringLiteral("messageStatusText"));
    QVERIFY(status && status->isVisible());
    const QString text = status->property("text").toString();
    QVERIFY2(text.contains(phrase), qPrintable(text));

    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY2(link && link->isVisible(),
             "a local policy refusal offers no recovery action");
    QCOMPARE(link->property("text").toString(), action);
    QQmlExpression accessibleName(qmlContext(link), link,
                                  QStringLiteral("Accessible.name"));
    QCOMPARE(accessibleName.evaluate().toString(), action);
}

void SendPolicyFailureQmlTest::aSessionPolicyActionStartsVerificationWithoutResending_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("no cross-signing") << "cross_signing_missing";
    QTest::newRow("own session unverified") << "own_session_unverified";
    QTest::newRow("cross verification required") << "cross_verification_required";
}

void SendPolicyFailureQmlTest::aSessionPolicyActionStartsVerificationWithoutResending()
{
#ifndef ENABLE_RUST_SDK_BACKEND
    QSKIP("Session verification exists only on the Rust SDK backend.");
#else
    QFETCH(QString, category);

    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { failedEvent(category, {}) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category), harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    QSignalSpy errors(&app, &AppController::errorReported);
    click(harness.window.get(), link);
    QTRY_COMPARE(errors.count(), 1);
    QVERIFY(errors.first().first().toString().contains(
        QStringLiteral("Verification")));
    QCOMPARE(client.retried, 0);
    QCOMPARE(harness.root->property("sendPolicySessionAction").toBool(), true);
    QCOMPARE(harness.root->property("sendPolicyIdentityAction").toBool(), false);
#endif
}

void SendPolicyFailureQmlTest::aChangedIdentityActionOpensReviewWithoutResending_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("changed identity") << "verified_identity_changed";
    QTest::newRow("unsigned recipient device") << "verified_user_unsigned_device";
}

void SendPolicyFailureQmlTest::aChangedIdentityActionOpensReviewWithoutResending()
{
    QFETCH(QString, category);

    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(
        kRoom,
        { failedEvent(category, { QStringLiteral("@alice:mock.local") }) }, 0);
    model.setRoomId(kRoom);

    const QStringList users = { QStringLiteral("@alice:mock.local") };
    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category, users), harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    QSignalSpy errors(&app, &AppController::errorReported);
    click(harness.window.get(), link);
    QTRY_COMPARE(harness.view->property("profileCalls").toInt(), 1);
    QCOMPARE(harness.view->property("profileUser").toString(),
             QStringLiteral("@alice:mock.local"));
    QCOMPARE(errors.count(), 0);
    QCOMPARE(client.retried, 0);
    QCOMPARE(harness.root->property("sendPolicySessionAction").toBool(), false);
    QCOMPARE(harness.root->property("sendPolicyIdentityAction").toBool(), true);
}

void SendPolicyFailureQmlTest::aStaleAccountCannotOpenTheRecoveryFlow()
{
    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QStringList users = { QStringLiteral("@alice:mock.local") };
    client.resetTimelineForTest(
        kRoom, { failedEvent("verified_identity_changed", users) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, "verified_identity_changed", users),
                 harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    QQmlProperty::write(harness.root, QStringLiteral("rowAccountUserId"),
                        QStringLiteral("@other:mock.local"));
    QCoreApplication::processEvents();
    QSignalSpy errors(&app, &AppController::errorReported);
    click(harness.window.get(), link);
    QTest::qWait(50);
    QCOMPARE(harness.view->property("profileCalls").toInt(), 0);
    QCOMPARE(errors.count(), 0);
    QCOMPARE(client.retried, 0);
}

void SendPolicyFailureQmlTest::aReusedRowCapturesTheNewSendAccount()
{
    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QStringList users = { QStringLiteral("@alice:mock.local") };
    client.resetTimelineForTest(
        kRoom, { failedEvent("verified_identity_changed", users) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, "verified_identity_changed", users),
                 harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    app.accounts()->setActiveUser(QStringLiteral("@other:mock.local"));
    click(harness.window.get(), link);
    QCOMPARE(harness.view->property("profileCalls").toInt(), 0);

    QVariantMap next = failedEcho(
        app, "verified_identity_changed", { QStringLiteral("@bob:mock.local") });
    next.insert(QStringLiteral("sender"), QStringLiteral("@other:mock.local"));
    next.insert(QStringLiteral("itemId"), QStringLiteral("other-failed-item"));
    harness.engine->rootContext()->setContextProperty("model", next);
    QVERIFY(QMetaObject::invokeMethod(harness.root, "resetForReuse"));
    QCoreApplication::processEvents();
    link = findVisual(harness.root, QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());
    click(harness.window.get(), link);

    QTRY_COMPARE(harness.view->property("profileCalls").toInt(), 1);
    QCOMPARE(harness.view->property("profileUser").toString(),
             QStringLiteral("@bob:mock.local"));
    QCOMPARE(client.retried, 0);
}

void SendPolicyFailureQmlTest::anUnownedFailureCannotOpenRecovery()
{
    AppController app(AppController::MockBackend);
    app.accounts()->clearActiveUser();
    QSignalSpy errors(&app, &AppController::errorReported);
    QVERIFY(!app.openSendPolicyRecovery(
        {}, QStringLiteral("verified_identity_changed"),
        { QStringLiteral("@alice:mock.local") }));
    QVERIFY(!app.openSendPolicyRecovery(
        {}, QStringLiteral("own_session_unverified"), {}));
    QCOMPARE(errors.count(), 0);
}

void SendPolicyFailureQmlTest::multipleIdentityTargetsAndStaleSelections_data()
{
    QTest::addColumn<QString>("category");
    QTest::addColumn<QString>("stale");
    for (const QString &category : { QStringLiteral("verified_identity_changed"),
                                     QStringLiteral("verified_user_unsigned_device") }) {
        for (const QString &stale : { QString{}, QStringLiteral("account"),
                                      QStringLiteral("row") }) {
            QTest::newRow(qPrintable(category + ":" + stale)) << category << stale;
        }
    }
}

void SendPolicyFailureQmlTest::multipleIdentityTargetsAndStaleSelections()
{
    QFETCH(QString, category);
    QFETCH(QString, stale);
    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QStringList users = { QStringLiteral("@alice:mock.local"),
                                QStringLiteral("@bob:mock.local") };
    client.resetTimelineForTest(kRoom, { failedEvent(category, users) }, 0);
    model.setRoomId(kRoom);
    QVariantMap fixture = failedEcho(app, category, users);
    Harness harness;
    QVERIFY(load(app, model, fixture, harness));
    auto *link = findVisual(harness.root, QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    for (int i = 0; i < (stale.isEmpty() ? 2 : 1); ++i) {
        click(harness.window.get(), link);
        QQuickItem *choice = nullptr;
        QTRY_VERIFY((choice = findVisual(harness.window->contentItem(),
            QStringLiteral("sendPolicyTarget_%1").arg(i))) && choice->isVisible());
        QCOMPARE(harness.view->property("profileCalls").toInt(), i);
        if (stale == QLatin1String("account")) {
            app.accounts()->setActiveUser(QStringLiteral("@other:mock.local"));
            QCoreApplication::processEvents();
            app.accounts()->setActiveUser(QStringLiteral("@me:mock.local"));
            QCoreApplication::processEvents();
        } else if (stale == QLatin1String("row")) {
            fixture.insert(QStringLiteral("itemId"), QStringLiteral("new-failed-item"));
            harness.engine->rootContext()->setContextProperty("model", fixture);
            QVERIFY(QMetaObject::invokeMethod(harness.root, "resetForReuse"));
        }
        if (!stale.isEmpty()) {
            QVERIFY(QMetaObject::invokeMethod(choice, "clicked"));
            QCoreApplication::processEvents();
            QCOMPARE(harness.view->property("profileCalls").toInt(), 0);
        } else {
            click(harness.window.get(), choice);
            QTRY_COMPARE(harness.view->property("profileCalls").toInt(), i + 1);
            QCOMPARE(harness.view->property("profileUser").toString(), users.at(i));
        }
        QTRY_VERIFY(!choice->isVisible());
        QCOMPARE(client.retried, 0);
    }
}

void SendPolicyFailureQmlTest::nonPolicyFailuresOfferNoPolicyAction_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("network") << "network";
    QTest::newRow("server rejected") << "rejected";
    QTest::newRow("room gone") << "room_gone";
    QTest::newRow("unknown") << "unknown";
}

void SendPolicyFailureQmlTest::nonPolicyFailuresOfferNoPolicyAction()
{
    QFETCH(QString, category);

    AppController app(AppController::MockBackend);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { failedEvent(category, {}) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category), harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY2(!link || !link->isVisible(),
             "a non-policy failure offered a trust-policy action");
}

QTEST_MAIN(SendPolicyFailureQmlTest)
#include "SendPolicyFailureQmlTest.moc"
