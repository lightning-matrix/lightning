// Deleting a message offers an optional reason and sends it with the
// redaction; an empty field sends none. Covers the message menu Delete (own
// and as a moderator) and the "Delete for everyone" link.

#include <QtTest/QtTest>

#include <QClipboard>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/OpenRoomPermissions.h"
#include "app/ShortcutRegistry.h"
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

    void sharedKeysDoNotDeleteFromTheReasonField()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const auto event = message(roomId, QStringLiteral("$keyboard-redact:mock.local"),
                                   mock->currentUserId(), TimelineEvent::Sent);
        seed(controller, roomId, {event});
        auto *shortcuts = controller.shortcuts();
        const auto restore = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("dialog.activate"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.activate"),
                                      QStringLiteral("Ctrl+Return")), QString());
        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(event, true), d));
        d.root->setProperty("menuEventId", event.eventId);
        auto *window = d.window.get();
        const int calls = mock->redactionCallsForTest();
        QVERIFY(QMetaObject::invokeMethod(d.root, "deleteThisMessage"));
        QTRY_VERIFY(dialog(d.root));
        auto *confirmation = dialog(d.root);
        auto *cancel = confirmation->findChild<QQuickItem *>(QStringLiteral("messageDestructiveConfirmCancel"));
        auto *remove = confirmation->findChild<QQuickItem *>(QStringLiteral("messageDestructiveConfirmAccept"));
        auto *field = qobject_cast<QQuickItem *>(reasonField(d.root));
        QVERIFY(cancel && remove && field);
        QTRY_VERIFY(cancel->hasActiveFocus());
        QCOMPARE(mock->redactionCallsForTest(), calls);
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("j"));
        QVERIFY(dialog(d.root));
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(dialog(d.root));
        QCOMPARE(mock->redactionCallsForTest(), calls);
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QTRY_VERIFY(remove->hasActiveFocus());
        QCOMPARE(mock->redactionCallsForTest(), calls);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!dialog(d.root));
        QCOMPARE(mock->redactionCallsForTest(), calls + 1);
        QCOMPARE(mock->lastRedactionReasonForTest(), QStringLiteral("j"));
    }

    void submitConfirmsOnlyTheOpenRedaction_data()
    {
        QTest::addColumn<bool>("typeReason");
        QTest::newRow("Cancel focused") << false;
        QTest::newRow("reason focused") << true;
    }

    void submitConfirmsOnlyTheOpenRedaction()
    {
        QFETCH(bool, typeReason);
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        const auto event = message(roomId, QStringLiteral("$submit-redact:mock.local"),
                                   mock->currentUserId(), TimelineEvent::Sent);
        seed(controller, roomId, {event});
        auto *shortcuts = controller.shortcuts();
        const auto restore = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("dialog.submit"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                      QStringLiteral("Ctrl+Return")), QString());
        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(event, true), d));
        d.root->setProperty("menuEventId", event.eventId);
        auto *window = d.window.get();
        const int calls = mock->redactionCallsForTest();
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(mock->redactionCallsForTest(), calls);
        QVERIFY(!dialog(d.root));

        const auto open = [&] { return QMetaObject::invokeMethod(d.root, "deleteThisMessage"); };
        QVERIFY(open());
        QTRY_VERIFY(dialog(d.root) && dialog(d.root)->property("opened").toBool());
        auto *cancel = dialog(d.root)->findChild<QQuickItem *>(QStringLiteral("messageDestructiveConfirmCancel"));
        QTRY_VERIFY(cancel && cancel->hasActiveFocus());
        auto *hint = dialog(d.root)->findChild<QQuickItem *>(QStringLiteral("messageDestructiveSubmitHint"));
        QVERIFY(hint && hint->isVisible());
        QCOMPARE(hint->property("keys").toString(), QStringLiteral("Ctrl+Return"));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!dialog(d.root));
        QCOMPARE(mock->redactionCallsForTest(), calls);

        QVERIFY(open());
        QTRY_VERIFY(dialog(d.root) && dialog(d.root)->property("opened").toBool());
        if (typeReason) {
            auto *field = qobject_cast<QQuickItem *>(reasonField(d.root));
            QVERIFY(field);
            QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
            QTRY_VERIFY(field->hasActiveFocus());
            QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                          QStringLiteral("Ctrl+V")), QString());
            QGuiApplication::clipboard()->setText(QStringLiteral("pasted reason"));
            QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
            QCOMPARE(mock->redactionCallsForTest(), calls);
            QVERIFY(dialog(d.root));
            QCOMPARE(field->property("text").toString(), QStringLiteral("pasted reason"));
            QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                          QStringLiteral("Ctrl+Backspace")), QString());
            QTest::keyClick(window, Qt::Key_Backspace, Qt::ControlModifier);
            QCOMPARE(mock->redactionCallsForTest(), calls);
            QVERIFY(dialog(d.root));
            QCOMPARE(field->property("text").toString().trimmed(), QStringLiteral("pasted"));
            QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                          QStringLiteral("Ctrl+Return")), QString());
        }
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Return, Qt::ControlModifier, QString(), true);
        QCoreApplication::sendEvent(window, &repeat);
        QVERIFY(dialog(d.root));
        QCOMPARE(mock->redactionCallsForTest(), calls);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(mock->redactionCallsForTest(), calls + 1);
        QTRY_VERIFY(!dialog(d.root));
        QCOMPARE(mock->lastRedactionReasonForTest(),
                 typeReason ? QStringLiteral("pasted") : QString());
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(mock->redactionCallsForTest(), calls + 1);
    }

    void sharedMessageMenuKeysKeepCopyLocalAndActivateTheHighlight()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const auto event = message(roomId, QStringLiteral("$menu-copy:mock.local"),
                                   mock->currentUserId(), TimelineEvent::Sent);
        seed(controller, roomId, {event});
        auto *shortcuts = controller.shortcuts();
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.nextItem"),
                                      QStringLiteral("Ctrl+N")), QString());
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.activate"),
                                      QStringLiteral("Ctrl+Return")), QString());
        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(event, true), d));
        auto *window = d.window.get();
        const auto open = [&] {
            return QMetaObject::invokeMethod(d.root, "openContextMenu", Q_ARG(QVariant, 40),
                                             Q_ARG(QVariant, 40), Q_ARG(QVariant, false));
        };
        auto *clipboard = QGuiApplication::clipboard();
        QVERIFY(open());
        auto *menu = d.root->findChild<QObject *>(QStringLiteral("messageContextMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        clipboard->setText(QStringLiteral("untouched"));
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), event.body);
        QTRY_VERIFY(!menu->property("visible").toBool());

        QVERIFY(open());
        QTRY_VERIFY(menu->property("opened").toBool());
        const auto current = [&]() {
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem *, item),
                                      Q_ARG(int, menu->property("currentIndex").toInt()));
            return item;
        };
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        QVERIFY(current());
        const QString copyName = QStringLiteral("copyTextMenuItem");
        for (int i = 0; i < menu->property("count").toInt(); ++i) {
            if (current() && current()->objectName() == copyName)
                break;
            QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        }
        QVERIFY(current());
        QCOMPARE(current()->objectName(), copyName);
        auto *copy = current();
        QVERIFY(copy->setProperty("hoverEnabled", true));
        const auto centre = copy->mapToScene(QPointF(copy->width() / 2, copy->height() / 2));
        QVERIFY(window->contentItem()->contains(centre));
        QTest::mouseMove(window, centre.toPoint());
        QTRY_VERIFY(copy->property("hovered").toBool());
        QTRY_COMPARE(current(), copy);
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        QTRY_VERIFY(current() && current() != copy);
        QVERIFY(copy->property("hovered").toBool());
        QVERIFY(!copy->property("_active").toBool());
        QVERIFY(current()->property("_active").toBool());
        QTest::keyClick(window, Qt::Key_K, Qt::ControlModifier);
        QTRY_COMPARE(current(), copy);
        clipboard->setText(QStringLiteral("untouched"));
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), event.body);
        QTRY_VERIFY(!menu->property("visible").toBool());

        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.close"), QStringLiteral("Alt+L")),
                 QString());
        QVERIFY(open());
        QTRY_VERIFY(menu->property("opened").toBool());
        clipboard->setText(QStringLiteral("untouched"));
        QTest::keyClick(window, Qt::Key_L, Qt::AltModifier);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QCOMPARE(clipboard->text(), QStringLiteral("untouched"));
        QCOMPARE(mock->redactionCallsForTest(), 0);
    }

    void sharedDismissClosesTheMenuWhenCopyTextIsDisabled()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const auto event = message(roomId, QStringLiteral("$menu-no-copy:mock.local"),
                                   QStringLiteral("@peer:mock.local"), TimelineEvent::Sent);
        seed(controller, roomId, {event});
        auto *shortcuts = controller.shortcuts();
        QCOMPARE(shortcuts->resetToDefault(QStringLiteral("dialog.close")), QString());
        QCOMPARE(shortcuts->resetToDefault(QStringLiteral("menu.copyText")), QString());
        QCOMPARE(shortcuts->sequenceFor(QStringLiteral("dialog.close")), QStringLiteral("Ctrl+C"));
        QCOMPARE(shortcuts->sequenceFor(QStringLiteral("menu.copyText")), QStringLiteral("Ctrl+C"));

        auto fixture = baseFixture(event, false);
        fixture.insert(QStringLiteral("undecryptable"), true);
        Delegate d;
        QVERIFY(buildDelegate(controller, fixture, d));
        QVERIFY(QMetaObject::invokeMethod(d.root, "openContextMenu", Q_ARG(QVariant, 40),
                                          Q_ARG(QVariant, 40), Q_ARG(QVariant, false)));
        auto *menu = d.root->findChild<QObject *>(QStringLiteral("messageContextMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *copy = menu->findChild<QQuickItem *>(QStringLiteral("copyTextMenuItem"));
        QVERIFY(copy && copy->isVisible() && !copy->isEnabled());
        auto *clipboard = QGuiApplication::clipboard();
        clipboard->setText(QStringLiteral("untouched"));
        QTest::keyClick(d.window.get(), Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(!menu->property("visible").toBool(), 2000);
        QCOMPARE(clipboard->text(), QStringLiteral("untouched"));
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
