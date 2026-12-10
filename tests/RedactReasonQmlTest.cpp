// Deleting a message offers an optional reason and sends it with the
// redaction; an empty field sends none. Covers the message menu Delete (own
// and as a moderator) and the "Delete for everyone" link.

#include <QtTest/QtTest>

#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/OpenRoomPermissions.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"

class RedactReasonQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;

    struct Delegate {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        QQuickItem *root = nullptr;
    };

    static bool login(AppController &controller)
    {
        QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return spy.wait(5000);
    }

    static QString firstRoomId(AppController &controller)
    {
        if (controller.roomList()->rowCount() == 0)
            return {};
        return controller.roomList()
            ->data(controller.roomList()->index(0, 0),
                   RoomListModel::RoomIdRole)
            .toString();
    }

    static TimelineEvent message(const QString &roomId, const QString &id,
                                 const QString &sender, TimelineEvent::Status status)
    {
        TimelineEvent e;
        e.eventId = id;
        e.roomId = roomId;
        e.sender = sender;
        e.senderDisplayName = sender;
        e.body = QStringLiteral("body");
        e.type = TimelineEvent::TextMessage;
        e.status = status;
        e.timestamp = QDateTime::currentDateTimeUtc();
        return e;
    }

    static void seed(AppController &controller, const QString &roomId,
                     const QList<TimelineEvent> &events)
    {
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        controller.setCurrentRoomId(roomId);
        mock->resetTimelineForTest(roomId, events, 0);
        QTRY_VERIFY_WITH_TIMEOUT(controller.timeline()->rowCount()
                                     == events.size(), 5000);
    }

    static QVariantMap baseFixture(const TimelineEvent &event, bool own)
    {
        QVariantMap f;
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("isCallEvent"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), true);
        f.insert(QStringLiteral("eventId"), event.eventId);
        f.insert(QStringLiteral("itemId"), QStringLiteral("item-") + event.eventId);
        f.insert(QStringLiteral("sender"), event.sender);
        f.insert(QStringLiteral("senderDisplayName"), event.sender);
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("S"));
        f.insert(QStringLiteral("body"), event.body);
        f.insert(QStringLiteral("eventType"), int(event.type));
        f.insert(QStringLiteral("status"), int(event.status));
        f.insert(QStringLiteral("isOwn"), own);
        f.insert(QStringLiteral("timestamp"), event.timestamp);
        f.insert(QStringLiteral("redacted"), false);
        f.insert(QStringLiteral("edited"), false);
        f.insert(QStringLiteral("isEncrypted"), false);
        f.insert(QStringLiteral("isDecrypted"), true);
        f.insert(QStringLiteral("undecryptable"), false);
        f.insert(QStringLiteral("errorKind"), QString{});
        for (const char *flag : { "isImage", "isFile", "isVideo", "isAudio",
                                  "isSticker", "mediaIsVoice", "isThreadRoot",
                                  "mentionsMe", "mentionsRoom", "isLocalEcho",
                                  "mediaSourceAvailable", "tooLateToCancel" })
            f.insert(QString::fromLatin1(flag), false);
        for (const char *zero : { "mediaDurationMs", "mediaWidth", "mediaHeight",
                                  "mediaSize", "readReceiptsTotal" })
            f.insert(QString::fromLatin1(zero), 0);
        for (const char *empty : { "mediaKey", "mediaFilename", "mediaMimetype",
                                   "replyToEventId" })
            f.insert(QString::fromLatin1(empty), QString{});
        f.insert(QStringLiteral("mediaUrl"), QUrl{});
        f.insert(QStringLiteral("mediaThumbUrl"), QUrl{});
        f.insert(QStringLiteral("reactions"), QVariantList{});
        f.insert(QStringLiteral("readReceipts"), QVariantList{});
        f.insert(QStringLiteral("sentReceipt"), false);
        return f;
    }

    static bool buildDelegate(AppController &controller, const QVariantMap &fixture,
                              Delegate &out)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty("app", &controller);
        out.engine->rootContext()->setContextProperty("model", fixture);
        QSignalSpy created(out.engine.get(),
                           &QQmlApplicationEngine::objectCreated);
        out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("MessageDelegate"));
        if (created.isEmpty() && !created.wait(5000))
            return false;
        out.root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        if (!out.root)
            return false;
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(760, 900);
        out.root->setParentItem(out.window->contentItem());
        out.root->setWidth(700);
        out.window->show();
        return QTest::qWaitForWindowExposed(out.window.get());
    }

    static QObject *dialog(QQuickItem *root)
    {
        auto *d = root->findChild<QObject *>(
            QStringLiteral("messageDestructiveConfirmDialog"));
        return d && d->property("visible").toBool() ? d : nullptr;
    }

    static QObject *reasonField(QQuickItem *root)
    {
        QObject *d = dialog(root);
        return d ? d->findChild<QObject *>(
                       QStringLiteral("messageRedactionReason"))
                 : nullptr;
    }

    static void accept(QQuickItem *root)
    {
        QObject *d = dialog(root);
        QVERIFY(d);
        QObject *button = d->findChild<QObject *>(
            QStringLiteral("messageDestructiveConfirmAccept"));
        QVERIFY(button);
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("redact-reason-qml-test"));
    }

    void theMessageMenuSendsTheTypedReason()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event = message(roomId, QStringLiteral("$own:mock.local"),
                                            mock->currentUserId(),
                                            TimelineEvent::Sent);
        seed(controller, roomId, {event});

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(event, true), d));
        d.root->setProperty("menuEventId", event.eventId);
        QVERIFY(QMetaObject::invokeMethod(d.root, "deleteThisMessage"));

        QObject *field = nullptr;
        QTRY_VERIFY((field = reasonField(d.root)) != nullptr);
        QCOMPARE(field->property("visible").toBool(), true);
        field->setProperty("text", QStringLiteral("spam wave"));
        const int callsBefore = mock->redactionCallsForTest();
        accept(d.root);
        QCOMPARE(mock->redactionCallsForTest(), callsBefore + 1);
        QCOMPARE(mock->lastRedactionReasonForTest(), QStringLiteral("spam wave"));
    }

    void anEmptyReasonSendsNone()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event = message(roomId, QStringLiteral("$own2:mock.local"),
                                            mock->currentUserId(),
                                            TimelineEvent::Sent);
        seed(controller, roomId, {event});

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(event, true), d));
        d.root->setProperty("menuEventId", event.eventId);
        QVERIFY(QMetaObject::invokeMethod(d.root, "deleteThisMessage"));

        QObject *field = nullptr;
        QTRY_VERIFY((field = reasonField(d.root)) != nullptr);
        QCOMPARE(field->property("text").toString(), QString());
        const int callsBefore = mock->redactionCallsForTest();
        accept(d.root);
        QCOMPARE(mock->redactionCallsForTest(), callsBefore + 1);
        QCOMPARE(mock->lastRedactionReasonForTest(), QString());
    }

    void aModeratorRemoveSendsTheTypedReason()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        QVariantMap grant;
        grant.insert(QStringLiteral("ownMembership"), QStringLiteral("joined"));
        grant.insert(QStringLiteral("canSendMessages"), true);
        grant.insert(QStringLiteral("canRedactOthers"), true);
        const TimelineEvent event = message(roomId, QStringLiteral("$peer:mock.local"),
                                            QStringLiteral("@peer:mock.local"),
                                            TimelineEvent::Sent);
        seed(controller, roomId, {event});
        mock->setOwnPermissionsForTest(roomId, grant);
        auto *facts = controller.openRoomPermissions();
        QTRY_VERIFY_WITH_TIMEOUT(facts->redactKnown() && facts->canRedactOthers(),
                                 5000);

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(event, false), d));
        d.root->setProperty("menuEventId", event.eventId);
        QVERIFY(QMetaObject::invokeMethod(d.root, "deleteThisMessage"));

        QObject *field = nullptr;
        QTRY_VERIFY((field = reasonField(d.root)) != nullptr);
        QVERIFY(dialog(d.root)->property("title").toString().startsWith(
            QStringLiteral("Remove message")));
        field->setProperty("text", QStringLiteral("off topic"));
        const int callsBefore = mock->redactionCallsForTest();
        accept(d.root);
        QCOMPARE(mock->redactionCallsForTest(), callsBefore + 1);
        QCOMPARE(mock->lastRedactionReasonForTest(), QStringLiteral("off topic"));
    }

    void theDeleteForEveryoneLinkSendsTheTypedReason()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        controller.setCurrentRoomId(roomId);

        const TimelineEvent event = message(roomId, QStringLiteral("$late:mock.local"),
                                            mock->currentUserId(),
                                            TimelineEvent::Failed);
        QVariantMap fixture = baseFixture(event, true);
        fixture.insert(QStringLiteral("tooLateToCancel"), true);

        Delegate d;
        QVERIFY(buildDelegate(controller, fixture, d));
        QQuickItem *link = nullptr;
        QTRY_VERIFY((link = d.root->findChild<QQuickItem *>(
                         QStringLiteral("deleteForEveryoneLink"))) != nullptr);
        QTRY_VERIFY(link->isVisible() && link->width() > 0 && link->height() > 0);
        QTest::mouseClick(d.window.get(), Qt::LeftButton, Qt::NoModifier,
                          link->mapToScene(QPointF(link->width() / 2,
                                                   link->height() / 2)).toPoint());

        QObject *field = nullptr;
        QTRY_VERIFY((field = reasonField(d.root)) != nullptr);
        field->setProperty("text", QStringLiteral("sent by mistake"));
        const int callsBefore = mock->redactionCallsForTest();
        accept(d.root);
        QCOMPARE(mock->redactionCallsForTest(), callsBefore + 1);
        QCOMPARE(mock->lastRedactionReasonForTest(),
                 QStringLiteral("sent by mistake"));
    }
};

QTEST_MAIN(RedactReasonQmlTest)
#include "RedactReasonQmlTest.moc"
