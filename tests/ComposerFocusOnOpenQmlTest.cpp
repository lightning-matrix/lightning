#include <QtTest/QtTest>

#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/RoomTabsController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"

namespace {

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1100
    height: 720
    visible: true
    color: AppTheme.background

    MainScreen {
        objectName: "mainScreen"
        anchors.fill: parent
    }

    Popup {
        id: popup
        width: 120
        height: 80
        focus: false
    }

    function showPopup() { popup.open() }
    function hidePopup() { popup.close() }
    property alias popupVisible: popup.visible
}
)QML";

const QString kRoom = QStringLiteral("!dm-bob:mock.local");
const QString kOther = QStringLiteral("!devs:mock.local");

}

class ComposerFocusOnOpenQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;

    QQuickItem *item(const QString &name) const
    {
        return findItem(m_window->contentItem(), name);
    }

    static QQuickItem *findItem(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        }
        return nullptr;
    }

    QQuickItem *row(const QString &roomId) const
    {
        QList<QQuickItem *> stack{ m_window->contentItem() };
        while (!stack.isEmpty()) {
            QQuickItem *it = stack.takeLast();
            const bool compact = it->objectName() == QLatin1String("compactRoomRow");
            const bool isRow = compact || it->metaObject()->indexOfProperty("channelName") >= 0
                || it->metaObject()->indexOfProperty("showGroupDivider") >= 0;
            if (isRow && it->isVisible() && it->width() > 0
                && it->property(compact ? "rowId" : "roomId").toString() == roomId)
                return it;
            stack.append(it->childItems());
        }
        return nullptr;
    }

    bool composerHasFocus() const
    {
        QQuickItem *composer = item(QStringLiteral("messageComposer"));
        QQuickItem *focused = m_window->activeFocusItem();
        for (QQuickItem *it = focused; it; it = it->parentItem()) {
            if (it == composer)
                return true;
        }
        return false;
    }

    QQuickItem *roomSearchField() const
    {
        QList<QQuickItem *> stack{ m_window->contentItem() };
        while (!stack.isEmpty()) {
            QQuickItem *it = stack.takeLast();
            if (it->property("placeholderText").toString() == QStringLiteral("Search")
                && it->isVisible())
                return it;
            stack.append(it->childItems());
        }
        return nullptr;
    }

    void reset(int layout, bool compact = false)
    {
        m_controller->settings()->setRoomTabsEnabled(false);
        m_controller->settings()->setRoomNavigationLayout(layout);
        m_controller->settings()->setRoomListWidth(
            compact ? SettingsManager::roomListMinWidth() : 300);
        m_controller->openSpaceHome(QString());
        QTest::qWait(120);
        QQuickItem *shell = item(QStringLiteral("mainScreen"));
        QVERIFY(shell);
        shell->forceActiveFocus();
        QTest::qWait(20);
        QVERIFY(!composerHasFocus());
    }

    void clickItem(QQuickItem *target)
    {
        QVERIFY(target);
        const QPointF centre = target->mapToScene(
            QPointF(target->width() / 2, target->height() / 2));
        QTest::mouseClick(m_window, Qt::LeftButton, {}, centre.toPoint());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("composer-focus-on-open-qml-test"));

        m_controller = new AppController(AppController::MockBackend);
        QSignalSpy loggedIn(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loggedIn.wait(3000));

        m_engine = new QQmlEngine(this);
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("composerfocus.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        m_window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QTRY_VERIFY(m_window->isActive());
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_controller;
    }

    void aClickedRowFocusesTheMessageBox_data()
    {
        QTest::addColumn<int>("layout");
        QTest::addColumn<bool>("compact");
        QTest::newRow("channels") << 1 << false;
        QTest::newRow("classic") << 0 << false;
        QTest::newRow("compact-channels") << 1 << true;
        QTest::newRow("compact-classic") << 0 << true;
    }

    void aClickedRowFocusesTheMessageBox()
    {
        QFETCH(int, layout);
        QFETCH(bool, compact);
        reset(layout, compact);
        QTRY_VERIFY(row(kRoom));
        QCOMPARE(row(kRoom)->objectName() == QLatin1String("compactRoomRow"), compact);
        clickItem(row(kRoom));
        QCOMPARE(m_controller->currentRoomId(), kRoom);
        QTRY_VERIFY(composerHasFocus());
    }

    void switchingTabsFocusesTheMessageBox()
    {
        reset(1);
        m_controller->settings()->setRoomTabsEnabled(true);
        m_controller->openRoom(kRoom);
        QVERIFY(m_controller->openRoomInNewTab(kOther));
        QCOMPARE(m_controller->currentRoomId(), kOther);
        int index = -1;
        for (int i = 0; i < m_controller->roomTabs()->count(); ++i) {
            if (m_controller->roomTabs()->tabAt(i).room == kRoom)
                index = i;
        }
        QVERIFY(index >= 0);
        const QString name = QStringLiteral("roomTab_%1").arg(index);
        QTRY_VERIFY(item(name) && item(name)->height() > 0);
        QTest::qWait(100);
        item(QStringLiteral("mainScreen"))->forceActiveFocus();
        QVERIFY(!composerHasFocus());

        clickItem(item(name));
        QTRY_COMPARE(m_controller->currentRoomId(), kRoom);
        QTRY_VERIFY(composerHasFocus());
    }

    void typingOutsideAnEditorKeepsTheFirstCharacter()
    {
        reset(1);
        m_controller->openRoom(kRoom, false);
        auto *editor = item(QStringLiteral("composerInput"));
        QTRY_VERIFY(editor && editor->isVisible());
        editor->setProperty("text", QString());
        QVERIFY(!composerHasFocus());

        QTest::keyClick(m_window, Qt::Key_H);
        QTRY_VERIFY(editor->hasActiveFocus());
        QCOMPARE(editor->property("text").toString(), QStringLiteral("h"));
        QTest::keyClick(m_window, Qt::Key_I);
        QCOMPARE(editor->property("text").toString(), QStringLiteral("hi"));
        editor->setProperty("text", QString());
    }

    void deadKeyHandsOffToTheInputMethod()
    {
        reset(1);
        m_controller->openRoom(kRoom, false);
        auto *editor = item(QStringLiteral("composerInput"));
        QTRY_VERIFY(editor && editor->isVisible());
        editor->setProperty("text", QString());
        QVERIFY(!composerHasFocus());

        QKeyEvent deadKey(QEvent::KeyPress, Qt::Key_Dead_Acute, Qt::NoModifier);
        QCoreApplication::sendEvent(m_window, &deadKey);
        QTRY_VERIFY(editor->hasActiveFocus());
        QCOMPARE(editor->property("text").toString(), QString());
        QInputMethodEvent commit;
        commit.setCommitString(QStringLiteral("é"));
        QCoreApplication::sendEvent(editor, &commit);
        QCOMPARE(editor->property("text").toString(), QStringLiteral("é"));
        editor->setProperty("text", QString());
    }

    void openingAndTypingLeaveRoomSearchFocused()
    {
        reset(1);
        QQuickItem *field = roomSearchField();
        QVERIFY2(field, "the room-list search field was not found");
        field->forceActiveFocus();
        QTest::qWait(20);
        QCOMPARE(m_window->activeFocusItem(), field);

        m_controller->openRoom(kOther);
        QTest::qWait(400);
        QCOMPARE(m_controller->currentRoomId(), kOther);
        QCOMPARE(m_window->activeFocusItem(), field);
        QTest::keyClick(m_window, Qt::Key_X);
        QCOMPARE(field->property("text").toString(), QStringLiteral("x"));
        QCOMPARE(m_window->activeFocusItem(), field);
        field->setProperty("text", QString());
    }

    void keyboardActivationKeepsTheKeyboardInTheList_data()
    {
        QTest::addColumn<bool>("compact");
        QTest::newRow("wide") << false;
        QTest::newRow("compact") << true;
    }

    void keyboardActivationKeepsTheKeyboardInTheList()
    {
        QFETCH(bool, compact);
        reset(1, compact);
        QQuickItem *target = row(kRoom);
        QVERIFY(target);
        target->forceActiveFocus();
        QTest::qWait(20);
        QVERIFY(target->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Space);
        QTest::qWait(400);
        QCOMPARE(m_controller->currentRoomId(), kRoom);
        QVERIFY2(!composerHasFocus(),
                 "keyboard activation moved the keyboard into the message box");
    }

    void anOpenPopupBlocksNavigationFocusAndTyping()
    {
        reset(1);
        QVERIFY(QMetaObject::invokeMethod(m_root, "showPopup"));
        QTRY_VERIFY(m_root->property("popupVisible").toBool());
        auto *shell = item(QStringLiteral("mainScreen"));
        shell->forceActiveFocus();
        QVERIFY(shell->hasActiveFocus());

        m_controller->openRoom(kRoom);
        QTest::qWait(50);
        QCOMPARE(m_controller->currentRoomId(), kRoom);
        QVERIFY(shell->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_H);
        QVERIFY(shell->hasActiveFocus());

        QVERIFY(QMetaObject::invokeMethod(m_root, "hidePopup"));
        QTRY_VERIFY(!m_root->property("popupVisible").toBool());
    }

    void aRequestForAnotherRoomDoesNothing()
    {
        reset(1);
        m_controller->openRoom(kRoom, false);
        QTest::qWait(60);
        QSignalSpy requested(m_controller, &AppController::composerFocusRequested);
        m_controller->requestComposerFocus(kOther);
        QCOMPARE(requested.count(), 0);
        m_controller->requestComposerFocus(kRoom);
        QCOMPARE(requested.count(), 1);
    }
};

QTEST_MAIN(ComposerFocusOnOpenQmlTest)
#include "ComposerFocusOnOpenQmlTest.moc"
