#include <QtTest/QtTest>

#include <QFile>
#include <QImage>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "backdrop/ChatBackdropController.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RoomInfo.h"

namespace {
class FakeBackdropClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsRoomBackgrounds() const override { return true; }
    void fetchRoomBackground(const QString &roomId, quint64 opId) override
    {
        asks.append({ roomId, opId });
    }
    void setRoomBackground(const QString &roomId, const QString &localPath,
                           const QString &contentJson, quint64 opId) override
    {
        writes.append({ roomId, opId });
        lastPath = localPath;
        lastContent = contentJson;
    }
    QList<RoomInfo> rooms() const override { return roomList; }
    QString currentUserId() const override { return QStringLiteral("@me:mock.local"); }

    quint64 opFor(const QString &scope) const
    {
        for (int i = int(asks.size()) - 1; i >= 0; --i) {
            if (asks.at(i).first == scope)
                return asks.at(i).second;
        }
        return 0;
    }

    QList<QPair<QString, quint64>> asks;
    QList<QPair<QString, quint64>> writes;
    QString lastPath;
    QString lastContent;
    QList<RoomInfo> roomList;
};

RoomInfo joinedRoom(const QString &id)
{
    RoomInfo room;
    room.id = id;
    room.membership = RoomInfo::Joined;
    return room;
}

void answerShared(FakeBackdropClient &client, const QString &scope,
                  const QString &sender, bool canSet,
                  const QString &url = QStringLiteral("mxc://example.org/p"))
{
    const quint64 op = client.opFor(scope);
    QVERIFY(op != 0);
    QVariantMap content{
        { QStringLiteral("version"), 1 },
        { QStringLiteral("url"), url },
        { QStringLiteral("sender"), sender },
        { QStringLiteral("presentation"), QVariantMap{ { QStringLiteral("dim"), 20 } } },
    };
    Q_EMIT client.roomBackgroundReceived(op, scope, content, canSet, false);
}

void collectByName(QQuickItem *p, const QString &name, QList<QQuickItem *> &out)
{
    if (!p)
        return;
    if (p->objectName() == name)
        out.append(p);
    for (QQuickItem *c : p->childItems())
        collectByName(c, name, out);
}
QQuickItem *findItem(QQuickItem *p, const QString &name)
{
    QList<QQuickItem *> hits;
    collectByName(p, name, hits);
    return hits.isEmpty() ? nullptr : hits.first();
}
void collectSliders(QQuickItem *p, QList<QQuickItem *> &out)
{
    if (!p)
        return;
    if (p->inherits("QQuickSlider"))
        out.append(p);
    for (QQuickItem *c : p->childItems())
        collectSliders(c, out);
}
}

class ChatBackgroundKeyboardQmlTest : public QObject
{
    Q_OBJECT

    static bool login(AppController &controller)
    {
        QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return spy.wait(3000);
    }

    static void prepare(AppController &controller)
    {
        auto *b = qobject_cast<ChatBackdropController *>(controller.backdrops());
        QVERIFY(b);
        QImage img(64, 48, QImage::Format_RGB32);
        img.fill(Qt::darkGreen);
        const QVariantMap r = b->prepareImageForTesting(img);
        Q_UNUSED(r)
    }

private slots:
    void tabbingBelowTheFoldScrollsTheControlIntoView()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        prepare(controller);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 700
    height: 360
    visible: true
    property alias dlg: d
    ChatBackgroundDialog { id: d }
}
)"), QUrl(QStringLiteral("qrc:/cbk-dialog.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner);
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        QMetaObject::invokeMethod(owner->property("dlg").value<QObject *>(),
                                  "openForDefault");
        QTest::qWait(300);

        auto *root = win->contentItem();
        auto *flick = findItem(root, QStringLiteral("chatBackgroundDialogScroll"));
        QVERIFY(flick);
        QVERIFY2(flick->property("contentHeight").toReal()
                     > flick->height() + 40,
                 "fixture must overflow, or this proves nothing");
        QCOMPARE(flick->property("contentY").toReal(), 0.0);

        auto *themes = findItem(root, QStringLiteral("chatBackgroundDialogThemes"));
        QVERIFY(themes);
        themes->forceActiveFocus(Qt::TabFocusReason);
        QTest::qWait(100);

        const QPointF topInFlick = themes->mapToItem(flick, QPointF(0, 0));
        QVERIFY2(topInFlick.y() >= 0
                     && topInFlick.y() + themes->height() <= flick->height() + 1,
                 qPrintable(QStringLiteral("focused control at y=%1 h=%2 outside "
                                           "a %3px viewport")
                                .arg(topInFlick.y()).arg(themes->height())
                                .arg(flick->height())));

        auto *choose = findItem(root, QStringLiteral("chatBackgroundChoose"));
        QVERIFY(choose);
        choose->forceActiveFocus(Qt::BacktabFocusReason);
        QTest::qWait(100);
        const QPointF chooseTop = choose->mapToItem(flick, QPointF(0, 0));
        QVERIFY2(chooseTop.y() >= 0, "control above the fold stayed hidden");
    }

    void theDialogCarriesTheMiddleClickScroller()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 700
    height: 360
    visible: true
    property alias dlg: d
    ChatBackgroundDialog { id: d }
}
)"), QUrl(QStringLiteral("qrc:/cbk-mc.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        QMetaObject::invokeMethod(owner->property("dlg").value<QObject *>(),
                                  "openForDefault");
        QTest::qWait(300);
        auto *scroller = findItem(
            win->contentItem(),
            QStringLiteral("chatBackgroundDialogMiddleClickScroller"));
        QVERIFY2(scroller, "no middle-click scroller in the dialog");
        auto *flick = findItem(win->contentItem(),
                               QStringLiteral("chatBackgroundDialogScroll"));
        QCOMPARE(scroller->property("view").value<QObject *>(), flick);
    }

    void anExistingSharedBackgroundShowsInThePreviewForAViewer()
    {
        const QString roomId = QStringLiteral("!viewer:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(roomId) };
        backdrops->setClient(&client);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!viewer:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-preview.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(roomId) != 0);
        answerShared(client, roomId, QStringLiteral("@other:mock.local"), false);
        QTRY_VERIFY(editor->property("hasCurrent").toBool());
        const QVariantMap spec = editor->property("previewSpec").toMap();
        QCOMPARE(spec.value(QStringLiteral("kind")).toString(), QStringLiteral("mxc"));
        QCOMPARE(spec.value(QStringLiteral("mxc")).toString(),
                 QStringLiteral("mxc://example.org/p"));
        backdrops->setClient(nullptr);
    }

    void aSpaceBackgroundPreviewsInAChildRoomAndHonoursTheHideAllToggle()
    {
        const QString space = QStringLiteral("!space:mock.local");
        const QString child = QStringLiteral("!child:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        RoomInfo parent = joinedRoom(space);
        parent.isSpace = true;
        parent.childRoomIds = { child };
        FakeBackdropClient client;
        client.roomList = { parent, joinedRoom(child) };
        backdrops->setClient(&client);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!child:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-space.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        // requestRoom() must have walked the room's Space chain.
        QTRY_VERIFY(client.opFor(space) != 0);
        answerShared(client, space, QStringLiteral("@other:mock.local"), false,
                     QStringLiteral("mxc://example.org/space"));
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("kind")).toString(),
                     QStringLiteral("mxc"));
        QCOMPARE(editor->property("previewSpec").toMap()
                     .value(QStringLiteral("mxc")).toString(),
                 QStringLiteral("mxc://example.org/space"));

        backdrops->setShowShared(false);
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("kind")).toString(),
                     QStringLiteral("none"));
        QVERIFY(!editor->property("hasCurrent").toBool());
        backdrops->setShowShared(true);
        backdrops->setClient(nullptr);
    }

    void aChildSpacePreviewsItsParentsSharedPicture()
    {
        const QString parent = QStringLiteral("!parentspace:mock.local");
        const QString child = QStringLiteral("!childspace:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        RoomInfo parentRoom = joinedRoom(parent);
        parentRoom.isSpace = true;
        parentRoom.childRoomIds = { child };
        RoomInfo childRoom = joinedRoom(child);
        childRoom.isSpace = true;
        FakeBackdropClient client;
        client.roomList = { parentRoom, childRoom };
        backdrops->setClient(&client);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "space"
        scopeId: "!childspace:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-space-editor.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(parent) != 0);
        answerShared(client, parent, QStringLiteral("@other:mock.local"), false,
                     QStringLiteral("mxc://example.org/parent-space"));
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("kind")).toString(),
                     QStringLiteral("mxc"));
        QCOMPARE(editor->property("previewSpec").toMap()
                     .value(QStringLiteral("mxc")).toString(),
                 QStringLiteral("mxc://example.org/parent-space"));
        backdrops->setClient(nullptr);
    }

    void anInheritedSpacePictureIsReadOnlyUntilANewPictureIsPicked()
    {
        const QString space = QStringLiteral("!readonly-space:mock.local");
        const QString child = QStringLiteral("!readonly-child:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        RoomInfo parent = joinedRoom(space);
        parent.isSpace = true;
        parent.childRoomIds = { child };
        FakeBackdropClient client;
        client.roomList = { parent, joinedRoom(child) };
        backdrops->setClient(&client);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!readonly-child:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-readonly.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(space) != 0 && client.opFor(child) != 0);
        Q_EMIT client.roomBackgroundReceived(
            client.opFor(child), child, QVariantMap(), true, false);
        answerShared(client, space, QStringLiteral("@other:mock.local"), false,
                     QStringLiteral("mxc://example.org/inherited"));
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("mxc")).toString(),
                     QStringLiteral("mxc://example.org/inherited"));
        QVERIFY2(editor->property("readOnlyShared").toBool(),
                 "an inherited Space picture must be read-only");

        QList<QQuickItem *> sliders;
        collectSliders(editor, sliders);
        QVERIFY(sliders.size() >= 3);
        for (QQuickItem *slider : sliders)
            QVERIFY2(!slider->isEnabled(), "a read-only picture kept its sliders");

        editor->setProperty("dirty", true);
        auto *apply = findItem(editor, QStringLiteral("chatBackgroundApply"));
        QVERIFY(apply);
        QTRY_VERIFY(apply->isVisible());
        QVERIFY2(!apply->isEnabled(), "Apply stayed actionable for an inherited picture");
        QVERIFY(QMetaObject::invokeMethod(apply, "clicked"));
        QTest::qWait(50);
        QVERIFY2(client.writes.isEmpty(),
                 "Apply copied an inherited picture into a room override");

        editor->setProperty("dirty", false);
        auto *remove = findItem(editor, QStringLiteral("chatBackgroundRemove"));
        QVERIFY(remove);
        QTRY_VERIFY(remove->isVisible());
        QVERIFY2(!remove->isEnabled(), "Remove stayed actionable for an inherited picture");
        QVERIFY(QMetaObject::invokeMethod(remove, "clicked"));
        QTest::qWait(50);
        QVERIFY2(client.writes.isEmpty(),
                 "Remove wrote an empty shared record for an inherited picture");

        QImage staged(40, 30, QImage::Format_ARGB32);
        staged.fill(Qt::green);
        QVERIFY(backdrops->prepareImageForTesting(staged)
                    .value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY2(!editor->property("readOnlyShared").toBool(),
                     "picking a picture did not unlock the inherited editor");
        for (QQuickItem *slider : sliders)
            QTRY_VERIFY2(slider->isEnabled(),
                         "picking a picture left a slider disabled");
        QTRY_VERIFY(apply->isVisible() && apply->isEnabled());
        QVERIFY(remove->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(apply, "clicked"));
        QTRY_COMPARE(client.writes.size(), 1);
        QVERIFY(!client.lastPath.isEmpty());
        QFile uploaded(client.lastPath);
        QVERIFY(uploaded.open(QIODevice::ReadOnly));
        QVERIFY(uploaded.readAll().startsWith("\x89PNG"));
        QVERIFY(client.lastContent.contains(QStringLiteral("\"info\"")));
        QVERIFY(client.lastContent.contains(QStringLiteral("image/png")));
        backdrops->setClient(nullptr);
    }

    void aPersonalRoomRecordWinsOverAnEmptySharedSlot()
    {
        const QString roomId = QStringLiteral("!personal-only:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(roomId) };
        backdrops->setClient(&client);
        QTemporaryDir storage;
        QVERIFY(storage.isValid());
        backdrops->setStorageDirForTesting(storage.path());
        QImage img(48, 32, QImage::Format_RGB32);
        img.fill(Qt::blue);
        QVERIFY(backdrops->prepareImageForTesting(img)
                    .value(QStringLiteral("ok")).toBool());
        QVERIFY(backdrops->setPersonal(roomId, {}));
        const QString personalUrl =
            backdrops->personalFor(roomId).value(QStringLiteral("imageUrl")).toString();
        QVERIFY(!personalUrl.isEmpty());

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!personal-only:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-personal.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(roomId) != 0);
        Q_EMIT client.roomBackgroundReceived(client.opFor(roomId), roomId,
                                             QVariantMap(), true, false);
        QTRY_COMPARE(editor->property("effectiveAudience").toString(),
                     QStringLiteral("personal"));
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("kind")).toString(),
                     QStringLiteral("staged"));
        QCOMPARE(editor->property("previewSpec").toMap()
                     .value(QStringLiteral("imageUrl")).toString(), personalUrl);
        backdrops->setClient(nullptr);
    }

    void aPersonalRoomRecordWinsWhenTheRoomAlsoHasASharedPicture()
    {
        const QString roomId = QStringLiteral("!both-records:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(roomId) };
        backdrops->setClient(&client);
        QTemporaryDir storage;
        QVERIFY(storage.isValid());
        backdrops->setStorageDirForTesting(storage.path());
        QImage img(48, 32, QImage::Format_RGB32);
        img.fill(Qt::red);
        QVERIFY(backdrops->prepareImageForTesting(img)
                    .value(QStringLiteral("ok")).toBool());
        QVERIFY(backdrops->setPersonal(roomId, {}));
        const QString personalUrl =
            backdrops->personalFor(roomId).value(QStringLiteral("imageUrl")).toString();
        QVERIFY(!personalUrl.isEmpty());

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!both-records:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-both.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(roomId) != 0);
        answerShared(client, roomId, QStringLiteral("@me:mock.local"), true,
                     QStringLiteral("mxc://example.org/shared"));
        QTRY_COMPARE(editor->property("effectiveAudience").toString(),
                     QStringLiteral("personal"));
        QCOMPARE(editor->property("previewSpec").toMap()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("staged"));
        QCOMPARE(editor->property("previewSpec").toMap()
                     .value(QStringLiteral("imageUrl")).toString(), personalUrl);
        backdrops->setClient(nullptr);
    }

    void aHiddenOwnSharedPictureStaysEditable()
    {
        const QString roomId = QStringLiteral("!hidden-own:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(roomId) };
        backdrops->setClient(&client);
        backdrops->setRoomHidden(roomId, true);
        backdrops->setShowShared(false);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!hidden-own:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-hidden-own.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(roomId) != 0);
        answerShared(client, roomId, QStringLiteral("@me:mock.local"), true,
                     QStringLiteral("mxc://example.org/hidden-own"));
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("mxc")).toString(),
                     QStringLiteral("mxc://example.org/hidden-own"));
        QVERIFY(!editor->property("readOnlyShared").toBool());
        auto *remove = findItem(editor, QStringLiteral("chatBackgroundRemove"));
        QVERIFY(remove);
        QTRY_VERIFY(remove->isVisible());
        QVERIFY(remove->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(remove, "clicked"));
        QTRY_COMPARE(client.writes.size(), 1);
        QVERIFY(!client.lastContent.contains(QStringLiteral("url")));
        backdrops->setShowShared(true);
        backdrops->setClient(nullptr);
    }

    void anUnattributedSharedPictureUsesTheNeutralHideLabel()
    {
        const QString roomId = QStringLiteral("!unattributed:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(roomId) };
        backdrops->setClient(&client);
        backdrops->setRoomHidden(roomId, true);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!unattributed:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-unattributed.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(roomId) != 0);
        Q_EMIT client.roomBackgroundReceived(
            client.opFor(roomId), roomId,
            QVariantMap{ { QStringLiteral("url"),
                           QStringLiteral("mxc://example.org/unattributed") } },
            true, false);
        auto *label = findItem(editor, QStringLiteral("chatBackgroundHideLabel"));
        QVERIFY(label);
        QTRY_COMPARE(label->property("text").toString(),
                     QStringLiteral("Hide shared backgrounds for this room"));
        backdrops->setClient(nullptr);
    }

    void aSharedBackgroundThisAccountSetStaysVisibleWithHideOn()
    {
        const QString own = QStringLiteral("!own:mock.local");
        const QString theirs = QStringLiteral("!theirs:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(own), joinedRoom(theirs) };
        backdrops->setClient(&client);
        backdrops->setRoomHidden(own, true);
        backdrops->setRoomHidden(theirs, true);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 1200
    visible: true
    property alias ownEditor: a
    property alias theirEditor: b
    Column {
        ChatBackgroundEditor {
            id: a
            width: 480
            scopeKind: "room"
            scopeId: "!own:mock.local"
            showTitle: false
        }
        ChatBackgroundEditor {
            id: b
            width: 480
            scopeKind: "room"
            scopeId: "!theirs:mock.local"
            showTitle: false
        }
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-own.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *ownEditor = owner->property("ownEditor").value<QQuickItem *>();
        auto *theirEditor = owner->property("theirEditor").value<QQuickItem *>();
        QVERIFY(ownEditor && theirEditor);
        QTRY_VERIFY(client.opFor(own) != 0 && client.opFor(theirs) != 0);
        answerShared(client, own, QStringLiteral("@me:mock.local"), false,
                     QStringLiteral("mxc://example.org/own"));
        answerShared(client, theirs, QStringLiteral("@other:mock.local"), false,
                     QStringLiteral("mxc://example.org/theirs"));

        QTRY_COMPARE(ownEditor->property("previewSpec").toMap()
                         .value(QStringLiteral("kind")).toString(),
                     QStringLiteral("mxc"));
        QCOMPARE(ownEditor->property("previewSpec").toMap()
                     .value(QStringLiteral("mxc")).toString(),
                 QStringLiteral("mxc://example.org/own"));
        QCOMPARE(theirEditor->property("previewSpec").toMap()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("none"));
        backdrops->setClient(nullptr);
    }

    void adjustingTheSlidersPreviewsLiveAndAppliesOnce()
    {
        const QString roomId = QStringLiteral("!editor:mock.local");
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *backdrops = qobject_cast<ChatBackdropController *>(
            controller.backdrops());
        QVERIFY(backdrops);
        FakeBackdropClient client;
        client.roomList = { joinedRoom(roomId) };
        backdrops->setClient(&client);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor {
        id: e
        width: 480
        scopeKind: "room"
        scopeId: "!editor:mock.local"
        showTitle: false
    }
}
)"), QUrl(QStringLiteral("qrc:/cbk-live.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QTRY_VERIFY(client.opFor(roomId) != 0);
        answerShared(client, roomId, QStringLiteral("@other:mock.local"), true);
        QTRY_COMPARE(editor->property("previewSpec").toMap()
                         .value(QStringLiteral("kind")).toString(),
                     QStringLiteral("mxc"));

        QList<QQuickItem *> sliders;
        collectSliders(editor, sliders);
        QVERIFY2(sliders.size() >= 3, "expected Dim, Blur and Tint sliders");
        for (int i = 0; i < 3; ++i) {
            QQuickItem *slider = sliders.at(i);
            slider->forceActiveFocus(Qt::TabFocusReason);
            QTest::keyClick(win, Qt::Key_Up);
            QTest::keyClick(win, Qt::Key_Up);
            QTest::qWait(30);
        }
        const QVariantMap spec = editor->property("previewSpec").toMap();
        QCOMPARE(spec.value(QStringLiteral("dim")).toDouble(),
                 editor->property("pDim").toDouble());
        QCOMPARE(spec.value(QStringLiteral("blur")).toDouble(),
                 editor->property("pBlur").toDouble());
        QCOMPARE(spec.value(QStringLiteral("tint")).toDouble(),
                 editor->property("pTint").toDouble());
        QVERIFY2(editor->property("dirty").toBool(),
                 "moving a slider did not mark the editor dirty");
        QVERIFY2(client.writes.isEmpty(),
                 "a slider move wrote the shared background before Apply");

        auto *apply = findItem(editor, QStringLiteral("chatBackgroundApply"));
        QVERIFY(apply && apply->isVisible() && apply->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(apply, "clicked"));
        QTRY_COMPARE(client.writes.size(), 1);
        backdrops->setClient(nullptr);
    }

    void toneSlidersAnswerTheFullSliderKeySet()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        prepare(controller);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 520
    height: 900
    visible: true
    property alias editor: e
    ChatBackgroundEditor { id: e; width: 480; scopeKind: "default"; showTitle: false }
}
)"), QUrl(QStringLiteral("qrc:/cbk-slider.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        QTest::qWait(200);
        auto *editor = owner->property("editor").value<QQuickItem *>();
        QVERIFY(editor);
        QVERIFY2(editor->property("hasPrepared").toBool(),
                 "fixture: a prepared picture must make the sliders appear");

        QList<QQuickItem *> sliders;
        collectSliders(editor, sliders);
        QVERIFY2(sliders.size() >= 3, "expected Dim, Blur and Tint sliders");
        QQuickItem *dim = sliders.first();
        dim->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(dim->hasActiveFocus());
        const double start = dim->property("value").toDouble();

        QTest::keyClick(win, Qt::Key_Up);
        QTRY_COMPARE(dim->property("value").toDouble(), start + 0.05);
        QCOMPARE(editor->property("pDim").toDouble(), start + 0.05);
        QTest::keyClick(win, Qt::Key_Down);
        QTRY_COMPARE(dim->property("value").toDouble(), start);
        QTest::keyClick(win, Qt::Key_End);
        QTRY_COMPARE(dim->property("value").toDouble(), 1.0);
        QCOMPARE(editor->property("pDim").toDouble(), 1.0);
        QTest::keyClick(win, Qt::Key_Home);
        QTRY_COMPARE(dim->property("value").toDouble(), 0.0);
        QTest::keyClick(win, Qt::Key_PageUp);
        QTRY_COMPARE(dim->property("value").toDouble(), 0.25);
        QTest::keyClick(win, Qt::Key_PageDown);
        QTRY_COMPARE(dim->property("value").toDouble(), 0.0);
        QVERIFY(editor->property("dirty").toBool());

        editor->setProperty("dirty", false);
        QCOMPARE(dim->property("value").toDouble(), 0.0);
        QTest::keyClick(win, Qt::Key_Home);
        QTest::keyClick(win, Qt::Key_PageDown);
        QTest::keyClick(win, Qt::Key_Down);
        QTest::qWait(50);
        QVERIFY2(!editor->property("dirty").toBool(),
                 "a no-op key at the minimum must not set dirty");
    }
    void clickingASwitchLabelMovesFocusToItsSwitch()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 700
    height: 900
    visible: true
    property alias sec: s
    ChatBackgroundSettings { id: s; width: 640 }
}
)"), QUrl(QStringLiteral("qrc:/cbk-label.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *win = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
        QTest::qWait(200);
        auto *root = win->contentItem();
        auto *sw = findItem(root, QStringLiteral("showSharedBackgroundsSwitch"));
        QVERIFY(sw);
        QVERIFY2(sw->isVisible(), "fixture: the shared-backgrounds row must show");
        auto *other = findItem(root, QStringLiteral("surfaceDepthMakeGradientButton"));
        QVERIFY(other);
        other->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(!sw->hasActiveFocus());
        const QPointF p = sw->mapToScene(QPointF(sw->width() + 40, sw->height() / 2));
        QTest::mouseClick(win, Qt::LeftButton, Qt::NoModifier, p.toPoint());
        QTRY_VERIFY2(sw->hasActiveFocus(),
                     "clicking the label left focus on the previous control");
    }
};

QTEST_MAIN(ChatBackgroundKeyboardQmlTest)
#include "ChatBackgroundKeyboardQmlTest.moc"
