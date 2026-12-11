#include <QtTest/QtTest>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/RoomInfoController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/RoomListModel.h"

class RoomShortcutQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;

    static QQuickItem *findVisual(QQuickItem *root, const QString &name)
    {
        if (!root)
            return nullptr;
        if (root->objectName() == name)
            return root;
        for (auto *child : root->childItems()) {
            if (auto *match = findVisual(child, name))
                return match;
        }
        return nullptr;
    }

    QQuickItem *item(const char *name) const
    {
        const QString objectName = QString::fromLatin1(name);
        if (auto *match = findVisual(m_window->contentItem(), objectName))
            return match;
        return m_window->findChild<QQuickItem *>(objectName);
    }

    // Joined, non-Space rooms as (roomId, name), in room-list order.
    QList<QPair<QString, QString>> listedRooms() const
    {
        QList<QPair<QString, QString>> out;
        auto *model = m_controller->roomList();
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex at = model->index(row);
            if (at.data(RoomListModel::MembershipRole).toString() == QStringLiteral("joined")
                && !at.data(RoomListModel::IsSpaceRole).toBool()) {
                out.append({ at.data(RoomListModel::RoomIdRole).toString(),
                             at.data(RoomListModel::NameRole).toString() });
            }
        }
        return out;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", (m_home.path() + "/config").toUtf8());
        qputenv("XDG_DATA_HOME", (m_home.path() + "/data").toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("room-shortcut-test"));
    }

    void init()
    {
        QSettings().clear();
        m_controller = new AppController(AppController::MockBackend, true);
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setScreenshotDemoMode(true);
        QSignalSpy loggedIn(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://lightning.example"),
                                    QStringLiteral("alex"),
                                    QStringLiteral("unused"));
        QVERIFY(loggedIn.wait(4000));
        QTRY_VERIFY(m_controller->roomList()->rowCount() > 0);
        // The mock backend saves no session, and room shortcuts are per
        // saved account, so give the logged-in account its record.
        QVERIFY(m_controller->settings()->saveSession(
            QStringLiteral("https://lightning.example"),
            QStringLiteral("@alex:lightning.example"),
            QStringLiteral("MOCKDEV"), QStringLiteral("mock-token-fixture")));
        QCOMPARE(m_controller->settings()->activeAccountUserId(),
                 QStringLiteral("@alex:lightning.example"));
        m_controller->shortcuts()->reload();
        m_engine = new QQmlEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"), m_controller);
        QQmlComponent scene(m_engine);
        scene.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 1100
    height: 800
    visible: true
    MainScreen { anchors.fill: parent }
}
)QML", QUrl(QStringLiteral("room-shortcut-scene.qml")));
        QObject *root = scene.create();
        QVERIFY2(root, qPrintable(scene.errorString()));
        m_window = qobject_cast<QQuickWindow *>(root);
        QVERIFY(m_window);
        m_window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QVERIFY(item("roomShortcutActivator"));
    }

    void cleanup()
    {
        delete m_window;
        delete m_engine;
        delete m_controller;
        m_window = nullptr;
        m_engine = nullptr;
        m_controller = nullptr;
    }

    void boundShortcutOpensItsRoom()
    {
        const auto rooms = listedRooms();
        QVERIFY2(rooms.size() >= 2, "mock backend must list at least two joined rooms");
        m_controller->openRoom(rooms.at(0).first);
        QTRY_COMPARE(m_controller->currentRoomId(), rooms.at(0).first);

        auto *registry = m_controller->shortcuts();
        QCOMPARE(registry->setRoomShortcut(rooms.at(1).first, rooms.at(1).second,
                                           QStringLiteral("Ctrl+Alt+1")), QString());
        QTest::qWait(300);

        QTest::keyClick(m_window, Qt::Key_1, Qt::ControlModifier | Qt::AltModifier);
        QTRY_COMPARE(m_controller->currentRoomId(), rooms.at(1).first);
    }

    void captureDialogAssignsAndRefusesModifierLessKeys()
    {
        const auto rooms = listedRooms();
        QVERIFY(!rooms.isEmpty());
        auto *registry = m_controller->shortcuts();

        m_controller->requestRoomShortcutCapture(rooms.at(0).first,
                                                 rooms.at(0).second);
        auto *dialog = m_window->findChild<QObject *>(
            QStringLiteral("roomShortcutCaptureDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());

        QTest::keyClick(m_window, Qt::Key_F5);
        QTRY_VERIFY(item("roomShortcutCaptureError")->property("visible").toBool());
        QVERIFY(!item("roomShortcutCaptureError")->property("text").toString().isEmpty());
        QCOMPARE(registry->sequenceForRoom(rooms.at(0).first), QString());
        QVERIFY(dialog->property("opened").toBool());

        QTest::keyClick(m_window, Qt::Key_2, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(registry->sequenceForRoom(rooms.at(0).first),
                 QStringLiteral("Ctrl+Alt+2"));
    }

    void leavingARoomDropsItsBinding()
    {
        const auto rooms = listedRooms();
        QVERIFY(!rooms.isEmpty());
        auto *registry = m_controller->shortcuts();
        const QString roomId = rooms.at(0).first;
        QCOMPARE(registry->setRoomShortcut(roomId, rooms.at(0).second,
                                           QStringLiteral("Ctrl+Alt+3")), QString());
        QCOMPARE(registry->sequenceForRoom(roomId), QStringLiteral("Ctrl+Alt+3"));

        QVERIFY(QMetaObject::invokeMethod(m_controller->roomInfo(), "roomLeft",
                                          Qt::DirectConnection,
                                          Q_ARG(QString, roomId)));
        QCOMPARE(registry->sequenceForRoom(roomId), QString());
    }

    void shortcutForRoomNoLongerJoinedOffersRemoval()
    {
        const auto rooms = listedRooms();
        QVERIFY(!rooms.isEmpty());
        m_controller->openRoom(rooms.at(0).first);
        QTRY_COMPARE(m_controller->currentRoomId(), rooms.at(0).first);

        auto *registry = m_controller->shortcuts();
        const QString ghost = QStringLiteral("!gone:one.example");
        QCOMPARE(registry->setRoomShortcut(ghost, QStringLiteral("Gone room"),
                                           QStringLiteral("Ctrl+Alt+4")), QString());
        QTest::qWait(300);

        QTest::keyClick(m_window, Qt::Key_4, Qt::ControlModifier | Qt::AltModifier);

        auto *toastObj = m_window->findChild<QObject *>(
            QStringLiteral("roomShortcutGoneToast"));
        QVERIFY(toastObj);
        auto *toast = qobject_cast<QQuickItem *>(toastObj);
        QVERIFY(toast);
        QTRY_VERIFY(toast->property("visible").toBool());
        QCOMPARE(toast->property("actionHint").toString(),
                 QStringLiteral("Remove the keyboard shortcut for Gone room"));
        QCOMPARE(m_controller->currentRoomId(), rooms.at(0).first);
        QCOMPARE(registry->sequenceForRoom(ghost), QStringLiteral("Ctrl+Alt+4"));

        auto *action = toast->findChild<QQuickItem *>(QStringLiteral("themeToastAction"));
        QVERIFY(action);
        const QPoint centre = action->mapToScene(QPointF(action->width() / 2,
                                                         action->height() / 2)).toPoint();
        QTest::mouseClick(m_window, Qt::LeftButton, {}, centre);
        QTRY_COMPARE(registry->sequenceForRoom(ghost), QString());
    }

    void membershipLostDropsBindingForNonOpenRoom()
    {
        const auto rooms = listedRooms();
        QVERIFY2(rooms.size() >= 2, "mock backend must list at least two joined rooms");
        m_controller->openRoom(rooms.at(0).first);
        QTRY_COMPARE(m_controller->currentRoomId(), rooms.at(0).first);

        auto *registry = m_controller->shortcuts();
        const QString roomId = rooms.at(1).first;
        QCOMPARE(registry->setRoomShortcut(roomId, rooms.at(1).second,
                                           QStringLiteral("Ctrl+Alt+5")), QString());
        QCOMPARE(registry->sequenceForRoom(roomId), QStringLiteral("Ctrl+Alt+5"));

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QVERIFY(QMetaObject::invokeMethod(mock, "roomMembershipLost",
                                          Qt::DirectConnection,
                                          Q_ARG(QString, roomId),
                                          Q_ARG(QString, QStringLiteral("kicked")),
                                          Q_ARG(QString, rooms.at(1).second)));
        QCOMPARE(registry->sequenceForRoom(roomId), QString());
        QCOMPARE(m_controller->currentRoomId(), rooms.at(0).first);
    }

    void shortcutRowShowsRoomNamesAsPlainText()
    {
        QQmlComponent rc(m_engine,
                         QUrl::fromLocalFile(QStringLiteral(QML_DIR "/ShortcutRow.qml")));
        QVERIFY2(rc.status() == QQmlComponent::Ready, qPrintable(rc.errorString()));
        const QString markup =
            QStringLiteral("Open <img src=\"http://127.0.0.1/\"> room");
        const QString actionId = QStringLiteral("room.open.!evil:one.example");
        auto makeRow = [&](bool withConflict) -> QQuickItem * {
            QVariantMap props{
                { QStringLiteral("actionId"), actionId },
                { QStringLiteral("description"), markup },
                { QStringLiteral("currentSequence"), QStringLiteral("Ctrl+Alt+1") },
                { QStringLiteral("defaultSequence"), QString() },
                { QStringLiteral("isDefault"), false },
                { QStringLiteral("conflictsWith"), withConflict ? markup : QString() },
                { QStringLiteral("overlapNote"), markup },
                { QStringLiteral("shadowNote"), markup },
            };
            auto *created =
                qobject_cast<QQuickItem *>(rc.createWithInitialProperties(props));
            if (!created)
                return nullptr;
            created->setParentItem(m_window->contentItem());
            created->setWidth(560);
            QTest::qWait(100);
            return created;
        };
        auto checkPlain = [](QQuickItem *row, const QString &name) {
            auto *label = row->findChild<QQuickItem *>(name);
            QVERIFY2(label, qPrintable(name));
            QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
            QVERIFY2(!label->property("richText").toBool(), qPrintable(name));
        };

        auto *conflictRow = makeRow(true);
        QVERIFY2(conflictRow, qPrintable(rc.errorString()));
        checkPlain(conflictRow, QStringLiteral("shortcutName_") + actionId);
        checkPlain(conflictRow, QStringLiteral("shortcutConflict_") + actionId);
        delete conflictRow;

        auto *noteRow = makeRow(false);
        QVERIFY2(noteRow, qPrintable(rc.errorString()));
        noteRow->setProperty("captureError", markup);
        QTest::qWait(100);
        checkPlain(noteRow, QStringLiteral("shortcutName_") + actionId);
        checkPlain(noteRow, QStringLiteral("shortcutOverlap_") + actionId);
        checkPlain(noteRow, QStringLiteral("shortcutShadow_") + actionId);
        checkPlain(noteRow, QStringLiteral("shortcutCaptureError_") + actionId);
        delete noteRow;
    }
};
        auto *row = qobject_cast<QQuickItem *>(rc.createWithInitialProperties(props));
        QVERIFY2(row, qPrintable(rc.errorString()));
        row->setParentItem(m_window->contentItem());
        row->setWidth(560);
        QTest::qWait(100);

        const QStringList names = {
            QStringLiteral("shortcutName_room.open.!evil:one.example"),
            QStringLiteral("shortcutConflict_room.open.!evil:one.example"),
            QStringLiteral("shortcutOverlap_room.open.!evil:one.example"),
            QStringLiteral("shortcutShadow_room.open.!evil:one.example"),
        };
        for (const QString &name : names) {
            auto *label = row->findChild<QQuickItem *>(name);
            QVERIFY2(label, qPrintable(name));
            QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
            QVERIFY2(!label->property("richText").toBool(), qPrintable(name));
        }
        delete row;
    }
};

QTEST_MAIN(RoomShortcutQmlTest)
#include "RoomShortcutQmlTest.moc"
