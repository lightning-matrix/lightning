// The Classic room list on the real presenter, header and sort menu over the
// mock backend (swarm chunk C04, round 1):
//   * the list is ONE tab stop, the arrows / Home / End move between rows, a
//     focused row draws a ring and Enter opens it (C04-F03),
//   * the list keeps its scrollbar clear of the SplitView divider's grab mask,
//     which reaches 4px into the column (C04-F02),
//   * the "..." and "+" header buttons open on Enter, the Menu key and
//     Shift+F10, hide their tooltip while the menu is open, and take the focus
//     ring back when it closes (C04-F05, F06),
//   * the sort menu checks the mode the list is ACTUALLY ordered by while no
//     sort was ever chosen (the model's -1): Space order in a real Space,
//     Activity elsewhere, and an explicit choice wins.

#include <QtTest/QtTest>

#include <QColor>
#include <QFile>
#include <QMetaObject>
#include <QFont>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSet>
#include <QSignalSpy>
#include <QStyleHints>
#include <QTemporaryDir>
#include <QWheelEvent>

#include <QScopeGuard>
#include <memory>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/ActivityModel.h"
#include "models/RoomListModel.h"
#include "models/SpaceChannelModel.h"
#include "spaces/SpaceManager.h"

namespace {

constexpr int kTimeoutMs = 4000;

void visualTree(QQuickItem *item, QList<QQuickItem *> &out)
{
    for (QQuickItem *child : item->childItems()) {
        out.append(child);
        visualTree(child, out);
    }
}

QQuickItem *byName(QQuickItem *root, const QString &name)
{
    QList<QQuickItem *> all;
    visualTree(root, all);
    for (QQuickItem *item : all) {
        if (item->objectName() == name)
            return item;
    }
    return nullptr;
}

QList<QQuickItem *> rowsOf(QQuickItem *root)
{
    QList<QQuickItem *> all;
    visualTree(root, all);
    QList<QQuickItem *> rows;
    for (QQuickItem *item : all) {
        if (item->property("showGroupDivider").isValid()
            && item->metaObject()->indexOfProperty("selected") >= 0
            && item->isVisible())
            rows.append(item);
    }
    std::sort(rows.begin(), rows.end(), [](QQuickItem *a, QQuickItem *b) {
        return a->mapToScene(QPointF()).y() < b->mapToScene(QPointF()).y();
    });
    return rows;
}

bool ringShown(QQuickItem *row)
{
    QQuickItem *ring = byName(row, QStringLiteral("roomRowFocusRing"));
    return ring && ring->isVisible();
}

}

static constexpr const char *kCompactRows = R"QML(
import QtQuick
import MatrixClient
ListView {
    objectName: "compactTestList"
    width: 64; height: 160
    focus: true
    currentIndex: 0
    keyNavigationEnabled: true
    model: ListModel {
        ListElement { title: "Alice"; room: "!alice:test"; unread: 3; mentions: 1 }
        ListElement { title: "General"; room: "!general:test"; unread: 0; mentions: 0 }
    }
    delegate: RoomListCompactRow {
        label: title
        rowId: room
        unreadCount: unread
        highlightCount: mentions
        hasUnread: unread > 0
    }
}
)QML";

class RoomListClassicQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

    struct Fixture {
        std::unique_ptr<AppController> controller;
        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QQuickItem> item;
    };

    static bool setRowHover(Fixture &f, QQuickItem *row, bool on)
    {
        const QPoint at = on
            ? row->mapToScene(QPointF(row->width() / 2, row->height() / 2))
                  .toPoint()
            : QPoint(2, 2);
        QTest::mouseMove(&f.window, at);
        return QTest::qWaitFor(
            [row, on] { return row->property("hovered").toBool() == on; },
            kTimeoutMs);
    }

    bool load(Fixture &f, const char *qml, int w, int h, bool screenshotDemo = false)
    {
        f.controller = std::make_unique<AppController>(AppController::MockBackend);
        if (screenshotDemo)
            f.controller->findChild<MockMatrixClient *>()->setScreenshotDemoMode(true);
        QSignalSpy loginSpy(f.controller->auth(), &AuthManager::loginSucceeded);
        f.controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QString::fromLatin1(screenshotDemo ? "alex" : "alice"),
                                    QStringLiteral("unused"));
        if (!loginSpy.wait(kTimeoutMs))
            return false;
        if (!QTest::qWaitFor([&] { return f.controller->roomList()->rowCount() >= 3; },
                             kTimeoutMs))
            return false;
        f.engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                   f.controller.get());
        QQmlComponent component(&f.engine);
        component.setData(qml, QUrl(QStringLiteral("qrc:/roomlistclassictest.qml")));
        if (!component.errors().isEmpty()) {
            qWarning() << component.errorString();
            return false;
        }
        f.item.reset(qobject_cast<QQuickItem *>(component.create()));
        if (!f.item)
            return false;
        f.window.resize(w, h);
        f.item->setParentItem(f.window.contentItem());
        f.window.show();
        if (!QTest::qWaitForWindowExposed(&f.window))
            return false;
        f.window.requestActivate();
        return QTest::qWaitForWindowActive(&f.window);
    }

    static constexpr const char *kPresenter = R"QML(
import QtQuick
import MatrixClient
RoomListClassicPresenter { objectName: "presenter"; width: 320; height: 400 }
)QML";

private Q_SLOTS:
    void batchPromptUsesAppDialogAndSelectMenuHasMappedIcon()
    {
        QFile panel(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/RoomsPanel.qml"));
        QVERIFY(panel.open(QIODevice::ReadOnly));
        const QByteArray panelSource = panel.readAll();
        QVERIFY(panelSource.contains("AppDialog {\n            id: batchLeaveDialog"));
        QFile menu(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/RoomActionsMenu.qml"));
        QVERIFY(menu.open(QIODevice::ReadOnly));
        const QByteArray menuSource = menu.readAll();
        const auto selectAt = menuSource.indexOf("objectName: \"roomSelectItem\"");
        QVERIFY(selectAt >= 0);
        QVERIFY(menuSource.mid(selectAt, 160).contains("iconName: \"check_circle\""));
        QFile icons(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/IconGlyphs.js"));
        QVERIFY(icons.open(QIODevice::ReadOnly));
        QVERIFY(icons.readAll().contains("\"check_circle\": "));
    }

    void pointerSelectionKeepsRowsStillAndEscapeClosesIt()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        const auto rows = rowsOf(f.item.get());
        QVERIFY(!rows.isEmpty());
        const qreal before = rows.first()->mapToScene(QPointF()).y();
        const QPoint point = rows.first()->mapToScene(
            QPointF(rows.first()->width() / 2, rows.first()->height() / 2)).toPoint();
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::ControlModifier, point);
        QTRY_VERIFY(f.controller->roomBatch()->selecting());
        QCOMPARE(rows.first()->mapToScene(QPointF()).y(), before);
        QTest::keyClick(&f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.controller->roomBatch()->selecting());
    }

    // The search field shows a clear button once it holds text, and a click on it
    // empties the field and the list filter and leaves focus in the field.
    void theRoomSearchFieldHasAClearButton()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        auto *field = byName(f.item.get(), QStringLiteral("roomSearchField"));
        auto *clear = byName(f.item.get(), QStringLiteral("roomSearchClear"));
        QVERIFY(field);
        QVERIFY(clear);
        QVERIFY(!clear->isVisible());

        field->setProperty("text", QStringLiteral("x"));
        QTRY_VERIFY(clear->isVisible());
        QTRY_COMPARE(f.controller->roomList()->searchQuery(), QStringLiteral("x"));

        const QPoint point = clear->mapToScene(
            QPointF(clear->width() / 2, clear->height() / 2)).toPoint();
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier, point);
        QTRY_VERIFY(field->property("text").toString().isEmpty());
        QTRY_VERIFY(f.controller->roomList()->searchQuery().isEmpty());
        QVERIFY(!clear->isVisible());
        QVERIFY(field->hasActiveFocus());
    }

    void selectionCanEnterByKeyboardAndExitWithEscape()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        const auto rows = rowsOf(f.item.get());
        QVERIFY(!rows.isEmpty());
        rows.first()->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&f.window, Qt::Key_Space, Qt::ControlModifier);
        QTRY_VERIFY(f.controller->roomBatch()->selecting());
        QCOMPARE(f.controller->roomBatch()->selectionCount(), 1);
        auto *bar = byName(f.item.get(), QStringLiteral("roomBatchActionBar"));
        QVERIFY(bar && bar->isVisible());
        QTest::keyClick(&f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.controller->roomBatch()->selecting());
        QCOMPARE(f.controller->roomBatch()->selectionCount(), 0);
        QVERIFY(!bar->isVisible());
    }

    void theSelectionBarStaysLowAndKeepsTheRestInAMenu()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 300; height: 700 }
)QML", 300, 700));
        const auto rows = rowsOf(f.item.get());
        QVERIFY(!rows.isEmpty());
        rows.first()->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&f.window, Qt::Key_Space, Qt::ControlModifier);
        QTRY_VERIFY(f.controller->roomBatch()->selecting());
        auto *bar = byName(f.item.get(), QStringLiteral("roomBatchActionBar"));
        auto *more = byName(f.item.get(), QStringLiteral("roomBatchMore"));
        QVERIFY(bar && more);
        QTRY_VERIFY(bar->height() > 0);
        QVERIFY2(bar->height() <= 110, qPrintable(QString::number(bar->height())));
        auto *menu = f.item->findChild<QObject *>(QStringLiteral("roomBatchMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(more->isEnabled() && more->height() > 0);
        QTest::qWait(100);
        const QPoint at = more->mapToScene(
            QPointF(more->width() / 2, more->height() / 2)).toPoint();
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY(menu->property("opened").toBool());
        QCOMPARE(menu->property("count").toInt(), 11);
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
    }

    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
    }

    void theListIsOneTabStop()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        QTRY_VERIFY_WITH_TIMEOUT(rowsOf(f.item.get()).size() >= 3, kTimeoutMs);
        int stops = 0;
        for (QQuickItem *row : rowsOf(f.item.get())) {
            if (row->property("activeFocusOnTab").toBool())
                ++stops;
        }
        QCOMPARE(stops, 1);
    }

    void oneNotchOfAFineWheelMovesAboutThreeRows()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        f.controller->settings()->setSmoothScrolling(false);
        f.controller->settings()->setTimelineWheelSpeed(1);
        auto *mock = f.controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        for (int i = 0; i < 30; ++i)
            mock->addRoomForTest(QStringLiteral("!wheel-%1:mock.local").arg(i));
        auto *list = byName(f.item.get(), QStringLiteral("roomListView"));
        QVERIFY(list);
        QTRY_VERIFY_WITH_TIMEOUT(list->property("count").toInt() >= 30, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(
            list->property("contentHeight").toReal() > list->height() * 2, kTimeoutMs);

        const qreal from = list->property("contentY").toReal();
        const QPointF pos = list->mapToScene(
            QPointF(list->width() / 2, list->height() / 2));
        for (int i = 0; i < 8; ++i) {
            QWheelEvent step(pos, f.window.mapToGlobal(pos), QPoint(),
                             QPoint(0, -15), Qt::NoButton, Qt::NoModifier,
                             Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(&f.window, &step);
            QTest::qWait(40);
        }
        const qreal row = list->property("contentHeight").toReal()
                          / list->property("count").toInt();
        const qreal moved = list->property("contentY").toReal() - from;
        QVERIFY2(moved > row * 2.5 && moved < row * 3.5,
                 qPrintable(QStringLiteral("one notch moved %1 px, a row is %2 px")
                                .arg(moved).arg(row)));
    }

    void arrowsHomeEndMoveFocusRingAndEnterOpens()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        QTRY_VERIFY_WITH_TIMEOUT(rowsOf(f.item.get()).size() >= 3, kTimeoutMs);
        auto *list = byName(f.item.get(), QStringLiteral("roomListView"));
        QVERIFY2(list, "the list lost its objectName");
        QSignalSpy activated(f.item.get(), SIGNAL(roomActivated(QString)));
        QSignalSpy pointerOpen(f.item.get(), SIGNAL(roomOpenedByPointer(QString)));

        auto focused = [&]() -> QQuickItem * {
            for (QQuickItem *row : rowsOf(f.item.get())) {
                if (row->hasActiveFocus())
                    return row;
            }
            return nullptr;
        };

        QQuickItem *first = rowsOf(f.item.get()).first();
        first->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(first->hasActiveFocus());
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QVERIFY2(ringShown(first), "the focused row draws no focus ring");

        QTest::keyClick(&f.window, Qt::Key_Down);
        QTRY_COMPARE_WITH_TIMEOUT(list->property("currentIndex").toInt(), 1, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(focused() != nullptr, kTimeoutMs);
        QQuickItem *second = focused();
        QVERIFY(second != first);
        QVERIFY(ringShown(second));
        QVERIFY2(!ringShown(first), "two rows draw a ring");

        QTest::keyClick(&f.window, Qt::Key_Up);
        QTRY_COMPARE_WITH_TIMEOUT(list->property("currentIndex").toInt(), 0, kTimeoutMs);

        const int last = f.controller->roomList()->rowCount() - 1;
        QTest::keyClick(&f.window, Qt::Key_End);
        QTRY_COMPARE_WITH_TIMEOUT(list->property("currentIndex").toInt(), last, kTimeoutMs);
        QTest::keyClick(&f.window, Qt::Key_Home);
        QTRY_COMPARE_WITH_TIMEOUT(list->property("currentIndex").toInt(), 0, kTimeoutMs);

        QTest::keyClick(&f.window, Qt::Key_Down);
        QTRY_COMPARE_WITH_TIMEOUT(list->property("currentIndex").toInt(), 1, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(focused() != nullptr, kTimeoutMs);
        const QString id = focused()->property("roomId").toString();
        QVERIFY(!id.isEmpty());
        QTest::keyClick(&f.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, kTimeoutMs);
        QCOMPARE(activated.first().first().toString(), id);
        QCOMPARE(pointerOpen.count(), 0);
    }

    void inviteRowClickAndEnterOpenItsPreview()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        auto *mock = f.controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString inviteId = QStringLiteral("!invite-row-click:mock.local");
        mock->addRoomForTest(inviteId, RoomInfo::Invited);
        QQuickItem *row = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((row = [&] {
            for (auto *r : rowsOf(f.item.get())) {
                if (r->property("roomId").toString() == inviteId)
                    return r;
            }
            return static_cast<QQuickItem *>(nullptr);
        }()) != nullptr, kTimeoutMs);
        QVERIFY(row->property("isInviteRow").toBool());

        QSignalSpy activated(f.item.get(), SIGNAL(roomActivated(QString)));
        QSignalSpy pointerOpen(f.item.get(), SIGNAL(roomOpenedByPointer(QString)));
        auto *avatar = byName(row, QStringLiteral("roomAvatar"));
        QVERIFY(avatar);
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier,
                          avatar->mapToScene(QPointF(avatar->width() / 2,
                                                     avatar->height() / 2)).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, kTimeoutMs);
        QCOMPARE(activated.first().first().toString(), inviteId);
        QCOMPARE(pointerOpen.count(), 1);

        activated.clear();
        pointerOpen.clear();
        row->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(row->hasActiveFocus());
        QTest::keyClick(&f.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, kTimeoutMs);
        QCOMPARE(activated.first().first().toString(), inviteId);
        QCOMPARE(pointerOpen.count(), 0);

        activated.clear();
        auto *buttons = byName(row, QStringLiteral("roomInviteButtons"));
        QVERIFY(buttons && buttons->isVisible());
        QVERIFY(buttons->childItems().size() >= 2);
        const QList<QQuickItem *> inviteButtons = buttons->childItems().mid(0, 2);
        for (QQuickItem *button : inviteButtons) {
            QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier,
                              button->mapToScene(QPointF(button->width() / 2,
                                                         button->height() / 2)).toPoint());
            QTest::qWait(100);
            QCOMPARE(activated.count(), 0);
        }
    }

    void compactInviteRowsOpenInsteadOfExpanding()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListCompactPresenter { width: 64; height: 600 }
)QML", 64, 600));
        auto *mock = f.controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString inviteId = QStringLiteral("!invite-compact-row:mock.local");
        mock->addRoomForTest(inviteId, RoomInfo::Invited);

        auto compactRowFor = [&](const QString &listName) -> QQuickItem * {
            auto *list = byName(f.item.get(), listName);
            if (!list)
                return nullptr;
            QList<QQuickItem *> all;
            visualTree(list, all);
            for (auto *item : all) {
                if (item->objectName() == QStringLiteral("compactRoomRow")
                    && item->property("rowId").toString() == inviteId
                    && item->isVisible())
                    return item;
            }
            return nullptr;
        };

        QSignalSpy activated(f.item.get(), SIGNAL(roomActivated(QString)));
        QSignalSpy expanded(f.item.get(), SIGNAL(expandRequested()));
        QQuickItem *row = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (row = compactRowFor(QStringLiteral("compactClassicList"))) != nullptr,
            kTimeoutMs);
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier,
                          row->mapToScene(QPointF(row->width() / 2,
                                                  row->height() / 2)).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, kTimeoutMs);
        QCOMPARE(activated.first().first().toString(), inviteId);
        QCOMPARE(expanded.count(), 0);

        auto *settings = f.controller->settings();
        const int savedLayout = settings->roomNavigationLayout();
        const auto restoreLayout = qScopeGuard(
            [settings, savedLayout] { settings->setRoomNavigationLayout(savedLayout); });
        settings->setRoomNavigationLayout(1);
        activated.clear();
        expanded.clear();
        QTRY_VERIFY_WITH_TIMEOUT(
            (row = compactRowFor(QStringLiteral("compactChannelsList"))) != nullptr,
            kTimeoutMs);
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier,
                          row->mapToScene(QPointF(row->width() / 2,
                                                  row->height() / 2)).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, kTimeoutMs);
        QCOMPARE(activated.first().first().toString(), inviteId);
        QCOMPARE(expanded.count(), 0);
    }

    void theScrollBarIsClearOfTheDividerGrabMask()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        auto *list = byName(f.item.get(), QStringLiteral("roomListView"));
        QVERIFY(list);
        QVERIFY2(list->x() + list->width() <= f.item->width() - 4,
                 qPrintable(QStringLiteral("list right edge %1 of %2")
                                .arg(list->x() + list->width())
                                .arg(f.item->width())));
    }

    void anEmptyListDrawsNoSectionHeaderOverItsEmptyState()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        auto headers = [&] {
            QList<QQuickItem *> all, out;
            visualTree(f.item.get(), all);
            for (QQuickItem *it : all) {
                if (it->objectName() == QStringLiteral("roomListSectionHeader"))
                    out.append(it);
            }
            return out;
        };
        QTRY_VERIFY_WITH_TIMEOUT(!headers().isEmpty(), kTimeoutMs);
        bool anyShown = false;
        for (QQuickItem *h : headers())
            anyShown = anyShown || h->isVisible();
        QVERIFY2(anyShown, "fixture: a populated list shows its section headers");

        f.controller->roomList()->setSearchQuery(QStringLiteral("zz-no-room-matches-this"));
        QTRY_COMPARE_WITH_TIMEOUT(f.controller->roomList()->rowCount(), 0, kTimeoutMs);
        auto *empty = byName(f.item.get(), QStringLiteral("roomListEmptyState"));
        QVERIFY(empty);
        QTRY_VERIFY_WITH_TIMEOUT(empty->isVisible(), kTimeoutMs);
        QCoreApplication::processEvents();
        for (QQuickItem *h : headers()) {
            QVERIFY2(!h->isVisible() || h->opacity() == 0.0,
                     "a section header is still drawn over an empty list");
        }
        f.controller->roomList()->setSearchQuery(QString());
    }

    void anEmptyArchivedListExplainsArchivingInsteadOfJoiningRooms()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        f.controller->roomList()->setFilterMode(5);
        auto *empty = byName(f.item.get(), QStringLiteral("roomListEmptyState"));
        QVERIFY(empty);
        QTRY_VERIFY_WITH_TIMEOUT(empty->isVisible(), kTimeoutMs);
        auto *hint = byName(f.item.get(), QStringLiteral("roomListEmptyHint"));
        QVERIFY(hint);
        const QString text = hint->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("Archive a chat")), qPrintable(text));
        f.controller->roomList()->setFilterMode(0);
    }

    void aListThatEmptiesAndRefillsDrawsOnlyItsOwnSectionHeaders()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListClassicPresenter { objectName: "presenter"; width: 320; height: 900 }
)QML", 320, 900));
        RoomListModel *model = f.controller->roomList();
        auto categories = [&] {
            QStringList out;
            for (int r = 0; r < model->rowCount(); ++r) {
                const QString c = model->data(model->index(r, 0),
                                              RoomListModel::CategoryRole).toString();
                if (!out.contains(c))
                    out.append(c);
            }
            return out;
        };
        auto visibleHeaders = [&] {
            QList<QQuickItem *> all, out;
            visualTree(f.item.get(), all);
            for (QQuickItem *it : all) {
                if (it->objectName() == QStringLiteral("roomListSectionHeader")
                    && it->isVisible() && it->opacity() > 0.0)
                    out.append(it);
            }
            return out;
        };
        // The mock fills the list asynchronously after load; its rooms are
        // all one section, so favourite the first to give a second one.
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        model->setRoomFavourite(model->data(model->index(0, 0),
                                            RoomListModel::RoomIdRole).toString(),
                                true);
        QTRY_VERIFY2_WITH_TIMEOUT(categories().size() >= 2,
                 "fixture: the mock list needs two sections, so a later one "
                 "has a label below the first", kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(visibleHeaders().size() >= 2, kTimeoutMs);

        QString name;
        const QString lastCategory = categories().last();
        for (int r = 0; r < model->rowCount() && name.isEmpty(); ++r) {
            const QModelIndex i = model->index(r, 0);
            if (model->data(i, RoomListModel::CategoryRole).toString() == lastCategory)
                name = model->data(i, RoomListModel::NameRole).toString();
        }
        QVERIFY(!name.isEmpty());

        model->setSearchQuery(QStringLiteral("zz-no-room-matches-this"));
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 0, kTimeoutMs);
        QCoreApplication::processEvents();
        model->setSearchQuery(name);
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 1, kTimeoutMs);
        QTest::qWait(100);
        const QStringList now = categories();
        auto headerPlaces = [&] {
            QSet<int> ys;
            for (QQuickItem *h : visibleHeaders())
                ys.insert(qRound(h->mapToScene(QPointF(0, 0)).y()));
            return ys.size();
        };
        QTRY_COMPARE_WITH_TIMEOUT(headerPlaces(), int(now.size()), kTimeoutMs);
        auto *list = byName(f.item.get(), QStringLiteral("roomListView"));
        QVERIFY(list);
        QList<QQuickItem *> rows;
        {
            QList<QQuickItem *> all;
            visualTree(list, all);
            for (QQuickItem *it : all) {
                if (it->isVisible() && it->property("roomId").isValid()
                    && !it->property("roomId").toString().isEmpty())
                    rows.append(it);
            }
        }
        for (QQuickItem *h : visibleHeaders()) {
            const qreal bottom = h->mapToScene(QPointF(0, h->height())).y();
            bool heads = false;
            for (QQuickItem *row : rows) {
                if (qAbs(row->mapToScene(QPointF(0, 0)).y() - bottom) <= 1.0)
                    heads = true;
            }
            QVERIFY2(heads, qPrintable(QStringLiteral(
                "a section header at y=%1 heads no row").arg(bottom - h->height())));
        }
        model->setSearchQuery(QString());
    }

    void aParkedSectionHeaderStaysHiddenWhenTheCountChanges()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListClassicPresenter { objectName: "presenter"; width: 320; height: 900 }
)QML", 320, 900));
        RoomListModel *model = f.controller->roomList();
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        const QString favourite = model->data(model->index(0, 0),
                                              RoomListModel::NameRole).toString();
        model->setRoomFavourite(model->data(model->index(0, 0),
                                            RoomListModel::RoomIdRole).toString(),
                                true);
        auto visibleHeaders = [&] {
            QList<QQuickItem *> all, out;
            visualTree(f.item.get(), all);
            for (QQuickItem *it : all) {
                if (it->objectName() == QStringLiteral("roomListSectionHeader")
                    && it->isVisible() && it->opacity() > 0.0)
                    out.append(it);
            }
            return out;
        };
        auto headerPlaces = [&] {
            QSet<int> ys;
            for (QQuickItem *h : visibleHeaders())
                ys.insert(qRound(h->mapToScene(QPointF(0, 0)).y()));
            return ys.size();
        };
        QTRY_VERIFY_WITH_TIMEOUT(headerPlaces() >= 2, kTimeoutMs);

        model->setSearchQuery(favourite);
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 1, kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(headerPlaces(), 1, kTimeoutMs);

        model->setRoomFavourite(model->data(model->index(0, 0),
                                            RoomListModel::RoomIdRole).toString(),
                                false);
        model->setSearchQuery(QString());
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        model->setSearchQuery(model->data(model->index(1, 0),
                                          RoomListModel::NameRole).toString());
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 1, kTimeoutMs);
        QTest::qWait(100);
        QCOMPARE(headerPlaces(), 1);
        model->setSearchQuery(QString());
    }

    void favouritesShortcutFitsAndTogglesTheFilter()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 320; height: 700 }
)QML", 320, 700));
        auto *button = byName(f.item.get(), QStringLiteral("favouritesShortcut"));
        QVERIFY(button && button->isVisible());
        QVERIFY(f.controller->roomList()->roomFavouritesSupported());
        QFile panel(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/RoomsPanel.qml"));
        QVERIFY(panel.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(panel.readAll());
        const int at = source.indexOf(QStringLiteral("objectName: \"favouritesShortcut\""));
        QVERIFY(at >= 0);
        QVERIFY(source.mid(at, 300).contains(
            QStringLiteral("app.roomList.roomFavouritesSupported")));
        const auto bounds = button->mapRectToItem(f.item.get(), button->boundingRect());
        QVERIFY(bounds.left() >= 0);
        QVERIFY(bounds.right() <= f.item->width());
        f.controller->settings()->setRoomFilterMode(0);
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QCOMPARE(f.controller->settings()->roomFilterMode(), 4);
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QCOMPARE(f.controller->settings()->roomFilterMode(), 0);
    }

    void aRecycledRowUnderAnOpenRoomMenuKeepsItsTargetRoom()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListClassicPresenter { objectName: "presenter"; width: 320; height: 60 }
)QML", 320, 60));
        auto *host = f.item->findChild<QObject *>(QStringLiteral("sharedRoomMenuHost"));
        QVERIFY(host);
        QTRY_VERIFY(host->property("item").value<QObject *>());
        auto *menu = host->property("item").value<QObject *>();
        QTRY_VERIFY(!rowsOf(f.item.get()).isEmpty());
        QQuickItem *row = rowsOf(f.item.get()).first();
        QVERIFY(QMetaObject::invokeMethod(row, "openRowMenu"));
        QTRY_VERIFY(menu->property("opened").toBool());
        const QString target = menu->property("roomId").toString();
        const QString targetName = menu->property("roomName").toString();
        QVERIFY(!target.isEmpty());

        auto *list = f.item->findChild<QObject *>(QStringLiteral("roomListView"));
        QVERIFY(list);
        list->setProperty("cacheBuffer", 0);
        for (int step = 0; step < 6
             && row->property("rowRoomId").toString() == target; ++step) {
            QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtEnd"));
            QTest::qWait(50);
            QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtBeginning"));
            QTest::qWait(50);
        }
        QVERIFY2(row->property("rowRoomId").toString() != target,
                 "the fixture never recycled the row");
        QVERIFY(menu->property("opened").toBool());
        QCOMPARE(menu->property("roomId").toString(), target);

        QSignalSpy leave(f.item.get(), SIGNAL(leaveRoomRequested(QString, QString)));
        QVERIFY(leave.isValid());
        QVERIFY(QMetaObject::invokeMethod(menu, "leaveRoomRequested"));
        QCOMPARE(leave.size(), 1);
        QCOMPARE(leave.at(0).at(0).toString(), target);
        QCOMPARE(leave.at(0).at(1).toString(), targetName);
    }

    void aRoomLeavingTheListClosesItsOpenMenu()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        auto *host = f.item->findChild<QObject *>(QStringLiteral("sharedRoomMenuHost"));
        QVERIFY(host);
        QTRY_VERIFY(host->property("item").value<QObject *>());
        auto *menu = host->property("item").value<QObject *>();
        QTRY_VERIFY(rowsOf(f.item.get()).size() >= 2);
        QVERIFY(QMetaObject::invokeMethod(rowsOf(f.item.get()).at(0), "openRowMenu"));
        QTRY_VERIFY(menu->property("opened").toBool());
        f.controller->roomList()->setSearchQuery(QStringLiteral("no room is called this"));
        QTRY_VERIFY(!menu->property("opened").toBool());
    }

    void aMenuThatFailedToBuildStillOpens()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        auto *host = f.item->findChild<QObject *>(QStringLiteral("sharedRoomMenuHost"));
        QVERIFY(host);
        QTRY_VERIFY(host->property("item").value<QObject *>());
        QTRY_VERIFY(rowsOf(f.item.get()).size() >= 1);
        QVERIFY(host->setProperty("active", false));
        QTRY_VERIFY(!host->property("item").value<QObject *>());
        QVERIFY(QMetaObject::invokeMethod(rowsOf(f.item.get()).at(0), "openRowMenu"));
        auto *menu = host->property("item").value<QObject *>();
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
    }

    void theSortMenuChecksTheEffectiveDefault()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
Item {
    width: 400; height: 300
    property alias menu: m
    RoomListSortMenu { id: m }
}
)QML", 400, 300));
        auto *menu = f.item->property("menu").value<QObject *>();
        QVERIFY(menu);
        auto *explanation = menu->findChild<QObject *>(QStringLiteral("roomSortExplanation"));
        QVERIFY(explanation);
        auto checked = [&](const char *name) {
            auto *entry = menu->findChild<QObject *>(QString::fromLatin1(name));
            return entry && entry->property("radioSelected").toBool();
        };
        f.controller->roomList()->setSortMode(-1);

        f.controller->spaces()->setActiveSpaceId(SpaceManager::allRoomsId());
        QVERIFY2(checked("roomSortActivityItem"), "Home: Activity must be checked");
        QVERIFY(!checked("roomSortSpaceItem"));

        f.controller->spaces()->setActiveSpaceId(QStringLiteral("!space:mock.local"));
        QVERIFY2(checked("roomSortSpaceItem"),
                 qPrintable(QStringLiteral("a real Space with no choice made: Space order must be checked "
                                           "(currentSort=%1 sortMode=%2 space=%3)")
                                .arg(menu->property("currentSort").toInt())
                                .arg(f.controller->roomList()->sortMode())
                                .arg(f.controller->spaces()->activeSpaceId())));
        QVERIFY(!checked("roomSortActivityItem"));

        f.controller->roomList()->setSortMode(0);
        QVERIFY(checked("roomSortActivityItem"));
        QVERIFY(!checked("roomSortSpaceItem"));

        f.controller->roomList()->setSortMode(1);
        QVERIFY(checked("roomSortNameItem"));
        QVERIFY(explanation->property("text").toString().contains(QStringLiteral("alphabetical")));
        f.controller->roomList()->setSortMode(3);
        QVERIFY(explanation->property("text").toString().contains(QStringLiteral("unread rooms first")));
    }

    void theHeaderButtonsOpenOnEnterAndTheMenuKeyAndGiveTheRingBack()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { objectName: "panel"; width: 380; height: 700 }
)QML", 380, 700));
        auto *button = byName(f.item.get(), QStringLiteral("roomListOptionsButton"));
        QVERIFY2(button && button->isVisible(), "no sort button");
        auto *menu = byName(f.item.get(), QStringLiteral("roomListSortMenu"));
        QObject *popup = menu ? menu : f.item->findChild<QObject *>(
                                           QStringLiteral("roomListSortMenu"));
        QVERIFY2(popup, "no sort menu");

        for (const int key : { int(Qt::Key_Return), int(Qt::Key_Enter),
                               int(Qt::Key_Menu) }) {
            button->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(button->hasActiveFocus());
            QTest::keyClick(&f.window, Qt::Key(key));
            QTRY_VERIFY2_WITH_TIMEOUT(popup->property("opened").toBool(),
                                      qPrintable(QStringLiteral("key %1 opened nothing").arg(key)),
                                      kTimeoutMs);
            QTest::keyClick(&f.window, Qt::Key_Escape);
            QTRY_VERIFY_WITH_TIMEOUT(!popup->property("opened").toBool(), kTimeoutMs);
            QTRY_VERIFY2_WITH_TIMEOUT(button->hasActiveFocus()
                                          && button->property("visualFocus").toBool(),
                                      qPrintable(QStringLiteral("no focus ring on the button after Escape (key %1 focus=%2 visualFocus=%3)")
                                                     .arg(key).arg(button->hasActiveFocus())
                                                     .arg(button->property("visualFocus").toBool())),
                                      kTimeoutMs);
        }
        button->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&f.window, Qt::Key_F10, Qt::ShiftModifier);
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kTimeoutMs);
        QTest::keyClick(&f.window, Qt::Key_Escape);
    }

    void theOptionsTooltipHidesWhileItsMenuIsOpen()
    {
        QFile file(QStringLiteral(QML_DIR "/RoomsPanel.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString src = QString::fromUtf8(file.readAll());
        QVERIFY(src.contains(
            QStringLiteral("ToolTip.visible: hovered && !roomListSortMenu.opened")));
    }

    void compactRowsKeepAvatarBadgeAndTooltipInsideColumn()
    {
        Fixture f;
        QVERIFY(load(f, kCompactRows, 64, 160));
        auto compactRows = [&]() {
            QList<QQuickItem *> all;
            visualTree(f.item.get(), all);
            QList<QQuickItem *> rows;
            for (auto *item : all)
                if (item->objectName() == QStringLiteral("compactRoomRow"))
                    rows.append(item);
            return rows;
        };
        QTRY_COMPARE_WITH_TIMEOUT(compactRows().size(), 2, kTimeoutMs);
        const auto rows = compactRows();
        for (auto *row : rows) {
            QCOMPARE(row->width(), 64.0);
            QCOMPARE(row->property("tooltipText").toString().isEmpty(), false);
            for (const QString &name : { QStringLiteral("compactRoomAvatar"),
                                         QStringLiteral("compactRoomBadge") }) {
                auto *child = byName(row, name);
                QVERIFY(child);
                if (!child->isVisible()) continue;
                const QRectF bounds(child->mapToItem(row, QPointF()), child->size());
                QVERIFY2(bounds.left() >= -0.1 && bounds.top() >= -0.1
                         && bounds.right() <= row->width() + 0.1
                         && bounds.bottom() <= row->height() + 0.1,
                         qPrintable(name + QStringLiteral(" escapes compact row")));
            }
        }
        auto *badge = byName(rows.first(), QStringLiteral("compactRoomBadge"));
        QVERIFY(badge->isVisible());
        QCOMPARE(badge->property("mention").toBool(), true);
        QCOMPARE(rows.first()->property("tooltipText").toString(), QStringLiteral("Alice"));
    }

    void theRowHighlightHoldsAcrossTheWholeRow()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        const auto rows = rowsOf(f.item.get());
        QVERIFY(rows.size() >= 2);
        QQuickItem *row = rows.first();
        auto *chip = byName(row, QStringLiteral("roomRowChip"));
        auto *name = byName(row, QStringLiteral("roomNameLabel"));
        QVERIFY(chip && name);
        const QColor rest = chip->property("color").value<QColor>();
        QTest::mouseMove(&f.window, rows.at(1)->mapToScene(
            QPointF(row->width() / 2, row->height() / 2)).toPoint());
        QTRY_VERIFY(chip->property("color").value<QColor>() == rest);

        QQuickItem *avatar = nullptr;
        QList<QQuickItem *> all;
        visualTree(row, all);
        for (auto *it : all)
            if (it->property("mxc").isValid() && it->property("size").isValid())
                { avatar = it; break; }
        QVERIFY(avatar);

        struct Spot { const char *what; QPointF at; };
        const QList<Spot> spots = {
            { "avatar", row->mapFromItem(avatar, QPointF(avatar->width() / 2,
                                                         avatar->height() / 2)) },
            { "title", row->mapFromItem(name, QPointF(4, name->height() / 2)) },
            { "blank", QPointF(row->width() - 12, row->height() / 2) },
        };
        for (const auto &s : spots) {
            QTest::mouseMove(&f.window, rows.at(1)->mapToScene(QPointF(4, 4)).toPoint());
            QTest::mouseMove(&f.window, row->mapToScene(s.at).toPoint());
            QTRY_VERIFY2(chip->property("color").value<QColor>() != rest,
                         qPrintable(QStringLiteral("no highlight over the %1")
                                    .arg(QLatin1String(s.what))));
        }
    }

    // Selection must not borrow the unread signal: a selected, fully-read
    // row stays Medium weight, and an unselected unread row stays Bold.
    void boldNameTracksUnreadNotSelection()
    {
        Fixture f;
        f.controller = std::make_unique<AppController>(AppController::MockBackend);
        auto *mock = f.controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setScreenshotDemoMode(true);
        QSignalSpy loginSpy(f.controller->auth(), &AuthManager::loginSucceeded);
        f.controller->auth()->login(QStringLiteral("https://lightning.example"),
                                    QStringLiteral("alex"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(kTimeoutMs));
        QVERIFY(QTest::qWaitFor([&] { return f.controller->roomList()->rowCount() >= 3; },
                               kTimeoutMs));
        f.engine.rootContext()->setContextProperty(QStringLiteral("app"), f.controller.get());
        QQmlComponent component(&f.engine);
        component.setData(kPresenter, QUrl(QStringLiteral("qrc:/roomlistboldtest.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        f.item.reset(qobject_cast<QQuickItem *>(component.create()));
        QVERIFY(f.item);
        f.window.resize(320, 400);
        f.item->setParentItem(f.window.contentItem());
        f.window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&f.window));
        f.window.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&f.window));

        // Weekend Plans has no unread of any kind; Design Lounge does
        // (seedScreenshotDemoData, both in the @alex:lightning.example account).
        const QString readRoomId = QStringLiteral("!weekend:lightning.example");
        const QString unreadRoomId = QStringLiteral("!design-lounge:lightning.example");
        f.controller->setCurrentRoomId(readRoomId);

        QQuickItem *readSelected = nullptr;
        QQuickItem *unreadRow = nullptr;
        QVERIFY(QTest::qWaitFor([&] {
            readSelected = nullptr;
            unreadRow = nullptr;
            for (auto *row : rowsOf(f.item.get())) {
                const QString id = row->property("roomId").toString();
                if (id == readRoomId)
                    readSelected = row;
                else if (id == unreadRoomId)
                    unreadRow = row;
            }
            return readSelected != nullptr && unreadRow != nullptr;
        }, kTimeoutMs));

        QVERIFY(readSelected->property("selected").toBool());
        QVERIFY(!readSelected->property("isUnread").toBool());
        auto *readName = byName(readSelected, QStringLiteral("roomNameLabel"));
        QVERIFY(readName);
        QCOMPARE(int(readName->property("font").value<QFont>().weight()),
                 int(QFont::Medium));

        QVERIFY(!unreadRow->property("selected").toBool());
        QVERIFY(unreadRow->property("isUnread").toBool());
        auto *unreadName = byName(unreadRow, QStringLiteral("roomNameLabel"));
        QVERIFY(unreadName);
        QCOMPARE(int(unreadName->property("font").value<QFont>().weight()),
                 int(QFont::Bold));
    }

    // A Mentions-only room must still bold for a plain message: the
    // notification gate that hides isUnread must not also hide hasActivity.
    // The mention badge has its own separate gate and is unaffected.
    void boldNameSurvivesAMentionsOnlyNotificationMode()
    {
        Fixture f;
        f.controller = std::make_unique<AppController>(AppController::MockBackend);
        auto *mock = f.controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setScreenshotDemoMode(true);
        QSignalSpy loginSpy(f.controller->auth(), &AuthManager::loginSucceeded);
        f.controller->auth()->login(QStringLiteral("https://lightning.example"),
                                    QStringLiteral("alex"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(kTimeoutMs));
        QVERIFY(QTest::qWaitFor([&] { return f.controller->roomList()->rowCount() >= 3; },
                               kTimeoutMs));

        const QString roomId = QStringLiteral("!design-lounge:lightning.example");
        f.controller->setRoomNotificationMode(roomId, 1); // Mentions only

        f.engine.rootContext()->setContextProperty(QStringLiteral("app"), f.controller.get());
        QQmlComponent component(&f.engine);
        component.setData(kPresenter, QUrl(QStringLiteral("qrc:/roomlistrawunreadtest.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        f.item.reset(qobject_cast<QQuickItem *>(component.create()));
        QVERIFY(f.item);
        f.window.resize(320, 400);
        f.item->setParentItem(f.window.contentItem());
        f.window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&f.window));
        f.window.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&f.window));

        QQuickItem *row = nullptr;
        QVERIFY(QTest::qWaitFor([&] {
            row = nullptr;
            for (auto *r : rowsOf(f.item.get())) {
                if (r->property("roomId").toString() == roomId) {
                    row = r;
                    break;
                }
            }
            return row != nullptr;
        }, kTimeoutMs));

        // Confirms the mode really does gate the old signal, or this test
        // would pass without exercising the fix at all.
        QVERIFY2(!row->property("isUnread").toBool(),
                 "Mentions-only mode should have gated the activity-dot signal");
        QVERIFY(row->property("hasActivity").toBool());

        auto *name = byName(row, QStringLiteral("roomNameLabel"));
        QVERIFY(name);
        QCOMPARE(int(name->property("font").value<QFont>().weight()),
                 int(QFont::Bold));
    }

    void compactRowsNavigateWithKeyboard()
    {
        Fixture f;
        QVERIFY(load(f, kCompactRows, 64, 160));
        f.item->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&f.window, Qt::Key_Down);
        QTRY_COMPARE_WITH_TIMEOUT(f.item->property("currentIndex").toInt(), 1, kTimeoutMs);
        QTest::keyClick(&f.window, Qt::Key_Up);
        QTRY_COMPARE_WITH_TIMEOUT(f.item->property("currentIndex").toInt(), 0, kTimeoutMs);
    }

    void compactPresenterSwitchesBetweenClassicAndChannelsModels()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListCompactPresenter { width: 64; height: 320 }
)QML", 64, 320));
        auto *classic = byName(f.item.get(), QStringLiteral("compactClassicList"));
        auto *channels = byName(f.item.get(), QStringLiteral("compactChannelsList"));
        QVERIFY(classic);
        QVERIFY(channels);
        QVERIFY(classic->isVisible());
        QVERIFY(!channels->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(classic->property("count").toInt() >= 3, kTimeoutMs);
        auto *settings = f.controller->settings();
        const int savedLayout = settings->roomNavigationLayout();
        const auto restoreLayout = qScopeGuard(
            [settings, savedLayout] { settings->setRoomNavigationLayout(savedLayout); });
        settings->setRoomNavigationLayout(1);
        QTRY_VERIFY_WITH_TIMEOUT(channels->isVisible(), kTimeoutMs);
        QVERIFY(!classic->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(channels->property("count").toInt() > 0, kTimeoutMs);
        channels->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&f.window, Qt::Key_Down);
        QTRY_VERIFY_WITH_TIMEOUT(channels->property("currentIndex").toInt() >= 0,
                                 kTimeoutMs);
    }

    void theCompactListMergesHomesCommandsIntoOneMenu()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListCompactPresenter { width: 64; height: 600 }
)QML", 64, 600));
        auto *settings = f.controller->settings();
        const int savedLayout = settings->roomNavigationLayout();
        const auto restoreLayout = qScopeGuard(
            [settings, savedLayout] { settings->setRoomNavigationLayout(savedLayout); });
        settings->setRoomNavigationLayout(1);
        f.controller->spaceChannels()->setScopeSpaceId(QString());
        QVERIFY(f.controller->spaceChannels()->commandRowsMerged());

        auto *channels = byName(f.item.get(), QStringLiteral("compactChannelsList"));
        QVERIFY(channels);
        QQuickItem *more = nullptr;
        int actions = 0;
        const auto scan = [&] {
            more = nullptr;
            actions = 0;
            QList<QQuickItem *> items;
            visualTree(channels, items);
            for (QQuickItem *item : items) {
                if (item->objectName() != QLatin1String("compactRoomRow")
                    || !item->isVisible()
                    || item->property("kind").toString() != QLatin1String("action"))
                    continue;
                ++actions;
                if (item->property("rowId").toString() == QLatin1String("@more"))
                    more = item;
            }
            return more != nullptr;
        };
        QTRY_VERIFY_WITH_TIMEOUT(scan(), kTimeoutMs);
        QCOMPARE(actions, 1);

        QSignalSpy requested(f.item.get(), SIGNAL(actionRequested(QString)));
        QVERIFY(requested.isValid());
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier,
                          more->mapToScene(QPointF(more->width() / 2,
                                                   more->height() / 2)).toPoint());
        QCOMPARE(requested.count(), 0);
        auto *menu = f.item->findChild<QObject *>(QStringLiteral("compactCommandMenu"));
        QVERIFY(menu);
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("opened").toBool(), kTimeoutMs);
        auto *join = menu->findChild<QObject *>(QStringLiteral("compactJoinAddressItem"));
        QVERIFY(join);
        QVERIFY(QMetaObject::invokeMethod(join, "triggered"));
        QCOMPARE(requested.count(), 1);
        QCOMPARE(requested.at(0).at(0).toString(), QStringLiteral("@join-address"));

        f.item.reset();
        QVERIFY2(!f.controller->spaceChannels()->commandRowsMerged(),
                 "the wide list keeps a command row it cannot open");
    }

    void theSpaceRowWearsItsStoredColourAndLosesItOnClear()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomListCompactPresenter { width: 64; height: 320 }
)QML", 64, 320));
        auto *settings = f.controller->settings();
        const int savedLayout = settings->roomNavigationLayout();
        const auto restoreLayout = qScopeGuard(
            [settings, savedLayout] { settings->setRoomNavigationLayout(savedLayout); });
        auto *spaceChannels = f.controller->spaceChannels();
        const QString savedScope = spaceChannels->scopeSpaceId();
        const auto restoreScope = qScopeGuard(
            [spaceChannels, savedScope] {
                spaceChannels->setScopeSpaceId(savedScope);
            });
        settings->setSecretStore(nullptr);
        QVERIFY(settings->saveSession(QStringLiteral("https://mock.local"),
                                      QStringLiteral("@alice:mock.local"),
                                      QStringLiteral("MOCKDEV"),
                                      QStringLiteral("token-fixture")));
        auto *theme = f.engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme);
        const int savedMode = theme->property("mode").toInt();
        const auto restoreMode = qScopeGuard(
            [theme, savedMode] { theme->setProperty("mode", savedMode); });
        theme->setProperty("mode", 1);

        settings->setRoomNavigationLayout(1);
        f.controller->spaceChannels()->setScopeSpaceId(
            QStringLiteral("!space-team:mock.local"));

        auto *channels = byName(f.item.get(),
                                QStringLiteral("compactChannelsList"));
        QVERIFY(channels);
        QTRY_VERIFY_WITH_TIMEOUT(channels->isVisible()
                                     && channels->property("count").toInt() > 0,
                                 kTimeoutMs);

        auto rowFor = [&](const QString &roomId) -> QQuickItem * {
            QList<QQuickItem *> items;
            visualTree(channels, items);
            for (QQuickItem *item : items) {
                if (item->objectName() == QLatin1String("compactRoomRow")
                    && item->property("rowId").toString() == roomId)
                    return item;
            }
            return nullptr;
        };
        QQuickItem *spaceRow = nullptr;
        auto themePlate = [&](const QString &key) {
            QQmlExpression expression(
                qmlContext(f.item.get()), f.item.get(),
                QStringLiteral("AppTheme.spaceColourFor(\"%1\")").arg(key));
            return expression.evaluate().value<QColor>();
        };

        QTRY_VERIFY_WITH_TIMEOUT(
            (spaceRow = rowFor(QStringLiteral("!space-team:mock.local")))
                != nullptr,
            kTimeoutMs);
        QVERIFY(spaceRow->property("spaceHeader").toBool());
        QVERIFY(spaceRow->property("spaceColour").toString().isEmpty());
        auto *spaceDivider = byName(spaceRow, QStringLiteral("compactSpaceDivider"));
        QVERIFY(spaceDivider);
        QVERIFY(spaceDivider->isVisible());
        auto *spacePlate = byName(spaceRow, QStringLiteral("compactRoomPlate"));
        QVERIFY(spacePlate);
        const QColor defaultPlate = spacePlate->property("color").value<QColor>();
        QVERIFY(defaultPlate.alpha() > 0);
        QVERIFY(setRowHover(f, spaceRow, true));
        QCOMPARE(spacePlate->property("color").value<QColor>().name(),
                 defaultPlate.name());
        QVERIFY(setRowHover(f, spaceRow, false));

        const QString stored = QStringLiteral("accent");
        QVERIFY2(QMetaObject::invokeMethod(
                     settings, "setSpaceColour",
                     Q_ARG(QString, QStringLiteral("!space-team:mock.local")),
                     Q_ARG(QString, stored)),
                 "SettingsManager has no setSpaceColour");
        QTRY_COMPARE_WITH_TIMEOUT(
            spacePlate->property("color").value<QColor>().name(),
            themePlate(stored).name(), kTimeoutMs);
        QCOMPARE(spaceRow->property("spaceColour").toString(), stored);
        const QColor lightPlate = spacePlate->property("color").value<QColor>();
        QVERIFY(setRowHover(f, spaceRow, true));
        QCOMPARE(spacePlate->property("color").value<QColor>().name(),
                 themePlate(stored).name());
        QVERIFY(setRowHover(f, spaceRow, false));

        theme->setProperty("mode", 2);
        QTRY_COMPARE_WITH_TIMEOUT(
            spacePlate->property("color").value<QColor>().name(),
            themePlate(stored).name(), kTimeoutMs);
        QVERIFY(lightPlate.name()
                != spacePlate->property("color").value<QColor>().name());

        QQuickItem *roomRow = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (roomRow = rowFor(QStringLiteral("!general:mock.local"))) != nullptr,
            kTimeoutMs);
        QVERIFY(!roomRow->property("spaceHeader").toBool());
        QCOMPARE(roomRow->property("spaceColour").toString(), QString());
        auto *roomDivider = byName(roomRow, QStringLiteral("compactSpaceDivider"));
        QVERIFY(roomDivider);
        QVERIFY(!roomDivider->isVisible());
        auto *roomPlate = byName(roomRow, QStringLiteral("compactRoomPlate"));
        QVERIFY(roomPlate);
        QCOMPARE(roomPlate->property("color").value<QColor>().alpha(), 0);

        QVERIFY2(QMetaObject::invokeMethod(
                     settings, "clearSpaceColour",
                     Q_ARG(QString, QStringLiteral("!space-team:mock.local"))),
                 "SettingsManager has no clearSpaceColour");
        QTRY_VERIFY_WITH_TIMEOUT(
            spaceRow->property("spaceColour").toString().isEmpty(), kTimeoutMs);
        theme->setProperty("mode", 1);
        QTRY_COMPARE_WITH_TIMEOUT(
            spacePlate->property("color").value<QColor>().name(),
            defaultPlate.name(), kTimeoutMs);
        QCOMPARE(spacePlate->property("color").value<QColor>().alpha(),
                 defaultPlate.alpha());
        QVERIFY(setRowHover(f, spaceRow, true));
        QCOMPARE(spacePlate->property("color").value<QColor>().name(),
                 defaultPlate.name());
        QVERIFY(setRowHover(f, spaceRow, false));
    }

    void theExpandedSpaceRowWearsItsStoredColourAndLosesItOnClear()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomChannelsPresenter { width: 320; height: 400 }
)QML", 320, 400));
        auto *settings = f.controller->settings();
        auto *spaceChannels = f.controller->spaceChannels();
        const int savedLayout = settings->roomNavigationLayout();
        const auto restoreLayout = qScopeGuard(
            [settings, savedLayout] { settings->setRoomNavigationLayout(savedLayout); });
        settings->setRoomNavigationLayout(1);
        const QString savedScope = spaceChannels->scopeSpaceId();
        const auto restoreScope = qScopeGuard(
            [spaceChannels, savedScope] {
                spaceChannels->setScopeSpaceId(savedScope);
            });
        settings->setSecretStore(nullptr);
        QVERIFY(settings->saveSession(QStringLiteral("https://mock.local"),
                                      QStringLiteral("@alice:mock.local"),
                                      QStringLiteral("MOCKDEV"),
                                      QStringLiteral("token-fixture")));
        auto *theme = f.engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme);
        const int savedMode = theme->property("mode").toInt();
        const auto restoreMode = qScopeGuard(
            [theme, savedMode] { theme->setProperty("mode", savedMode); });
        theme->setProperty("mode", 1);

        const QString spaceId = QStringLiteral("!space-team:mock.local");
        spaceChannels->setScopeSpaceId(spaceId);

        auto *channels = byName(f.item.get(), QStringLiteral("channelList"));
        QVERIFY(channels);
        QTRY_VERIFY_WITH_TIMEOUT(channels->isVisible()
                                     && channels->property("count").toInt() > 0,
                                 kTimeoutMs);
        auto findHeader = [&]() -> QQuickItem * {
            QList<QQuickItem *> items;
            visualTree(f.item.get(), items);
            for (QQuickItem *item : items) {
                if (item->property("headerId").toString() == spaceId
                    && item->property("showsAvatar").toBool())
                    return item;
            }
            return nullptr;
        };
        auto plateOf = [&](QQuickItem *header) -> QQuickItem * {
            return header ? byName(header, QStringLiteral("channelCategoryPlate"))
                          : nullptr;
        };
        auto plateName = [&]() {
            auto *plate = plateOf(findHeader());
            return plate ? plate->property("color").value<QColor>().name()
                         : QString();
        };
        auto plateAlpha = [&]() {
            auto *plate = plateOf(findHeader());
            return plate ? plate->property("color").value<QColor>().alpha() : -1;
        };
        auto themeColour = [&](const QString &expression) {
            QQmlExpression evaluate(qmlContext(f.item.get()), f.item.get(),
                                    expression);
            return evaluate.evaluate().value<QColor>();
        };
        auto plateColour = [&]() {
            auto *plate = plateOf(findHeader());
            return plate ? plate->property("color").value<QColor>() : QColor();
        };
        auto nameColourName = [&]() {
            auto *header = findHeader();
            auto *loader = header ? byName(header, QStringLiteral("channelCategoryName"))
                                  : nullptr;
            auto *label = loader ? loader->property("item").value<QQuickItem *>()
                                 : nullptr;
            return label ? label->property("color").value<QColor>().name()
                         : QString();
        };
        auto chevronColour = [&]() {
            auto *header = findHeader();
            auto *chevron = header ? byName(header, QStringLiteral("channelCategoryChevron"))
                                   : nullptr;
            return chevron ? chevron->property("color").value<QColor>() : QColor();
        };
        auto nameContrastOnPlate = [&]() {
            QQmlExpression evaluate(
                qmlContext(f.item.get()), f.item.get(),
                QStringLiteral("AppTheme.contrastRatio('%1', '%2')")
                    .arg(nameColourName(), plateColour().name()));
            return evaluate.evaluate().toDouble();
        };

        QQuickItem *spaceRow = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((spaceRow = findHeader()) != nullptr,
                                 kTimeoutMs);
        QVERIFY2(spaceRow->metaObject()->indexOfProperty("spaceColour") >= 0,
                 "the expanded Space header has no spaceColour property");
        QCOMPARE(spaceRow->property("spaceColour").toString(), QString());
        QVERIFY(plateOf(spaceRow));
        QCOMPARE(plateAlpha(), 0);

        QVERIFY2(QMetaObject::invokeMethod(
                     settings, "setSpaceColour",
                     Q_ARG(QString, spaceId), Q_ARG(QString, QStringLiteral("accent"))),
                 "SettingsManager has no setSpaceColour");
        QTRY_VERIFY_WITH_TIMEOUT(
            (spaceRow = findHeader()) != nullptr
                && spaceRow->property("spaceColour").toString()
                       == QLatin1String("accent"),
            kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(
            plateName(),
            themeColour(QStringLiteral("AppTheme.spaceColourFor(\"accent\")")).name(),
            kTimeoutMs);
        const QColor accentPlate =
            themeColour(QStringLiteral("AppTheme.spaceColourFor(\"accent\")"));
        QTRY_COMPARE_WITH_TIMEOUT(
            nameColourName(),
            themeColour(QStringLiteral("AppTheme.textPrimary")).name(),
            kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(
            chevronColour().name(),
            themeColour(QStringLiteral("AppTheme.textPrimary")).name(),
            kTimeoutMs);
        QVERIFY2(nameContrastOnPlate() >= 4.5,
                 qPrintable(QStringLiteral("name on accent plate contrast %1")
                                .arg(nameContrastOnPlate(), 0, 'f', 2)));
        QVERIFY(setRowHover(f, spaceRow, true));
        QCOMPARE(plateName(), accentPlate.name());
        QVERIFY(setRowHover(f, spaceRow, false));

        QVERIFY2(QMetaObject::invokeMethod(
                     settings, "setSpaceColour",
                     Q_ARG(QString, spaceId), Q_ARG(QString, QStringLiteral("danger"))),
                 "SettingsManager has no setSpaceColour");
        QTRY_COMPARE_WITH_TIMEOUT(
            plateName(),
            themeColour(QStringLiteral("AppTheme.spaceColourFor(\"danger\")")).name(),
            kTimeoutMs);
        QVERIFY(plateName()
                != accentPlate.name());

        QQuickItem *roomRow = nullptr;
        {
            QList<QQuickItem *> items;
            visualTree(f.item.get(), items);
            for (QQuickItem *item : items) {
                if (item->property("roomId").toString()
                        == QLatin1String("!general:mock.local")
                    && item->metaObject()->indexOfProperty("channelName") >= 0) {
                    roomRow = item;
                    break;
                }
            }
        }
        QVERIFY(roomRow);
        QVERIFY2(roomRow->metaObject()->indexOfProperty("spaceColour") < 0,
                 "a room row carries a Space colour");

        const QString lightDanger = plateName();
        theme->setProperty("mode", 2);
        QTRY_COMPARE_WITH_TIMEOUT(
            plateName(),
            themeColour(QStringLiteral("AppTheme.spaceColourFor(\"danger\")")).name(),
            kTimeoutMs);
        QVERIFY(plateName() != lightDanger);
        QTRY_COMPARE_WITH_TIMEOUT(
            nameColourName(),
            themeColour(QStringLiteral("AppTheme.textPrimary")).name(),
            kTimeoutMs);
        QVERIFY2(nameContrastOnPlate() >= 4.5,
                 qPrintable(QStringLiteral("name on danger plate contrast %1")
                                .arg(nameContrastOnPlate(), 0, 'f', 2)));

        QVERIFY2(QMetaObject::invokeMethod(settings, "clearSpaceColour",
                                           Q_ARG(QString, spaceId)),
                 "SettingsManager has no clearSpaceColour");
        QTRY_VERIFY_WITH_TIMEOUT(
            (spaceRow = findHeader()) != nullptr
                && spaceRow->property("spaceColour").toString().isEmpty(),
            kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(plateAlpha(), 0, kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(
            nameColourName(),
            themeColour(QStringLiteral("AppTheme.channelCategoryText")).name(),
            kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(
            chevronColour().name(),
            themeColour(QStringLiteral("AppTheme.channelChevron")).name(),
            kTimeoutMs);
        QVERIFY(setRowHover(f, spaceRow, true));
        QTRY_COMPARE_WITH_TIMEOUT(
            plateName(),
            themeColour(QStringLiteral("AppTheme.channelHover")).name(),
            kTimeoutMs);
        QVERIFY(setRowHover(f, spaceRow, false));
    }

    void compactPanelKeepsItsControlsInsideTheSavedWidth()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 64; height: 700 }
)QML", 64, 700));
        QVERIFY(f.item->property("compact").toBool());
        QCOMPARE(f.item->width(), 64.0);
        for (const QString &name : { QStringLiteral("compactRoomListHeader"),
                                     QStringLiteral("compactRoomListSearch"),
                                     QStringLiteral("compactRoomListFilter"),
                                     QStringLiteral("compactClassicList") }) {
            auto *child = byName(f.item.get(), name);
            QVERIFY2(child, qPrintable(name + QStringLiteral(" missing")));
            QVERIFY(child->isVisible());
            const QRectF bounds(child->mapToItem(f.item.get(), QPointF()), child->size());
            QVERIFY2(bounds.left() >= -0.1 && bounds.top() >= -0.1
                     && bounds.right() <= 64.1 && bounds.bottom() <= 700.1,
                     qPrintable(name + QStringLiteral(" escapes panel")));
        }
        auto *fullSearch = byName(f.item.get(), QStringLiteral("roomSearchCard"));
        QVERIFY(fullSearch);
        QVERIFY(!fullSearch->isVisible());

        auto *archived = byName(f.item.get(), QStringLiteral("compactRoomListArchived"));
        QVERIFY(archived);
        QVERIFY(!archived->isVisible());
        RoomListModel *rooms = f.controller->roomList();
        int unreadRow = -1;
        for (int row = 0; row < rooms->rowCount() && unreadRow < 0; ++row) {
            if (rooms->data(rooms->index(row), RoomListModel::UnreadCountRole).toInt() > 0)
                unreadRow = row;
        }
        QVERIFY2(unreadRow >= 0, "fixture: the mock list has an unread room");
        const QString roomId = rooms->data(rooms->index(unreadRow),
                                           RoomListModel::RoomIdRole).toString();
        f.controller->roomList()->setRoomArchived(roomId, true);
        QTRY_VERIFY(archived->isVisible());
        QTRY_VERIFY(rooms->archivedUnreadCount() > 0);
        auto *dot = byName(f.item.get(), QStringLiteral("compactRoomListArchivedDot"));
        QVERIFY2(dot, "the compact archive button has no unread dot");
        QTRY_VERIFY(dot->isVisible());
        const QRectF button(archived->mapToItem(f.item.get(), QPointF()), archived->size());
        QVERIFY2(button.left() >= -0.1 && button.right() <= 64.1 && button.top() >= -0.1
                     && button.bottom() <= 700.1,
                 qPrintable(QStringLiteral("the archive button %1..%2 escapes the 64 px column")
                                .arg(button.left()).arg(button.right())));
        const QRectF dotIn(dot->mapToItem(archived, QPointF()), dot->size());
        QVERIFY2(QRectF(0, 0, archived->width(), archived->height()).contains(dotIn),
                 qPrintable(QStringLiteral("the unread dot %1,%2 %3x%4 leaves its %5x%6 button")
                                .arg(dotIn.x()).arg(dotIn.y()).arg(dotIn.width())
                                .arg(dotIn.height()).arg(archived->width())
                                .arg(archived->height())));
        const int filterBefore = f.controller->settings()->roomFilterMode();
        QVERIFY(QMetaObject::invokeMethod(archived, "clicked"));
        QCOMPARE(f.controller->settings()->roomFilterMode(), 5);
        QTRY_COMPARE(f.controller->roomList()->rowCount(), 1);
        f.controller->settings()->setRoomFilterMode(filterBefore);
        f.controller->roomList()->setRoomArchived(roomId, false);
    }

    void theCompactColumnKeepsSettingsAndAccountWhenTheRailIsHidden()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 64; height: 700 }
)QML", 400, 700));
        QVERIFY(f.item->property("compact").toBool());
        auto *settings = f.controller->settings();
        const bool railBefore = settings->spacesRailVisible();
        const auto restore = qScopeGuard([&] { settings->setSpacesRailVisible(railBefore); });
        settings->setSpacesRailVisible(false);
        auto *actions = byName(f.item.get(), QStringLiteral("compactRailHiddenActions"));
        QVERIFY(actions);
        QTRY_VERIFY(actions->isVisible());
        auto *cog = byName(actions, QStringLiteral("headerSettingsButton"));
        auto *tile = byName(actions, QStringLiteral("headerAccountTile"));
        QVERIFY(cog && tile);
        QTRY_VERIFY(cog->isVisible() && tile->isVisible());
        for (auto *button : {cog, tile}) {
            QTRY_VERIFY(button->width() > 0 && button->height() > 0);
            const QRectF bounds(button->mapToItem(f.item.get(), QPointF()), button->size());
            QVERIFY(QRectF(0, 0, 64, 700).contains(bounds));
        }
        QVERIFY(cog->mapToScene(QPointF()).y() + cog->height()
                <= tile->mapToScene(QPointF()).y());
        QVERIFY(QMetaObject::invokeMethod(cog, "clicked"));
        QTRY_COMPARE(f.controller->currentScreen(), AppController::SettingsScreen);
        QVERIFY(QMetaObject::invokeMethod(cog, "clicked"));
        QTRY_COMPARE(f.controller->currentScreen(), AppController::MainScreen);
        auto *menu = tile->findChild<QObject *>(QStringLiteral("accountSwitcherPopover"));
        QVERIFY(menu);
        tile->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(tile->hasActiveFocus());
        QTest::keyClick(&f.window, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("opened").toBool());
        settings->setSpacesRailVisible(true);
        QTRY_VERIFY(!actions->isVisible());
        QVERIFY(!cog->isVisible() && !tile->isVisible());
    }

    void theCompactColumnKeepsTheActivityButtonAndItsUnseenState()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 64; height: 700 }
)QML", 64, 700));
        QVERIFY(f.item->property("compact").toBool());
        auto *activity = qobject_cast<ActivityModel *>(f.controller->activity());
        QVERIFY(activity);
        auto *button = byName(f.item.get(), QStringLiteral("compactActivityCenterButton"));
        QVERIFY2(button, "the compact column has no Activity button");
        QVERIFY(button->isVisible());
        const QRectF bounds(button->mapToItem(f.item.get(), QPointF()), button->size());
        QVERIFY2(bounds.left() >= -0.1 && bounds.top() >= -0.1 && bounds.right() <= 64.1
                     && bounds.bottom() <= 700.1,
                 qPrintable(QStringLiteral("the Activity button %1,%2 %3x%4 escapes the column")
                                .arg(bounds.x()).arg(bounds.y()).arg(bounds.width())
                                .arg(bounds.height())));
        auto *list = byName(f.item.get(), QStringLiteral("compactClassicList"));
        QVERIFY(list);
        QVERIFY2(bounds.bottom() <= list->mapToItem(f.item.get(), QPointF()).y() + 0.1,
                 "the Activity button overlaps the room avatars");

        auto *dot = byName(button, QStringLiteral("compactActivityCenterBadge"));
        QVERIFY(dot);
        activity->markAllSeen();
        QTRY_COMPARE(activity->unseenCount(), 0);
        QTRY_VERIFY(!dot->isVisible());
        QVERIFY(!button->property("active").toBool());

        RoomListModel *rooms = f.controller->roomList();
        TimelineEvent mention;
        mention.eventId = QStringLiteral("$compact-activity-mention");
        mention.roomId = rooms->data(rooms->index(0), RoomListModel::RoomIdRole).toString();
        mention.sender = QStringLiteral("@bob:mock.local");
        mention.senderDisplayName = QStringLiteral("bob");
        mention.body = QStringLiteral("@alice look");
        mention.type = TimelineEvent::TextMessage;
        mention.timestamp = QDateTime::currentDateTime();
        mention.mentionsMe = true;
        QVERIFY(activity->ingest(mention, QStringLiteral("Room")));
        QTRY_VERIFY(activity->unseenCount() > 0);
        QTRY_VERIFY(dot->isVisible());
        QVERIFY(button->property("active").toBool());
        const QRectF dotIn(dot->mapToItem(button, QPointF()), dot->size());
        QVERIFY(QRectF(0, 0, button->width(), button->height()).contains(dotIn));

        auto *dialog = f.item->findChild<QObject *>(QStringLiteral("activityCenterDialog"));
        QVERIFY(dialog);
        QVERIFY(!dialog->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QTRY_VERIFY(dialog->property("visible").toBool());
        QVERIFY2(f.item->property("compact").toBool(), "opening Activity expanded the list");
        QMetaObject::invokeMethod(dialog, "close");
    }

    void aCompactRowsRightClickOffersTheRoomMenuAndArchives()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 64; height: 700 }
)QML", 400, 700));
        QVERIFY(f.item->property("compact").toBool());
        RoomListModel *rooms = f.controller->roomList();
        QQuickItem *row = nullptr;
        QString roomId;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QList<QQuickItem *> all;
            visualTree(f.item.get(), all);
            for (auto *item : all) {
                if (item->objectName() != QStringLiteral("compactRoomRow") || !item->isVisible())
                    continue;
                const QString id = item->property("rowId").toString();
                for (int r = 0; r < rooms->rowCount(); ++r) {
                    const QModelIndex idx = rooms->index(r);
                    if (rooms->data(idx, RoomListModel::RoomIdRole).toString() == id
                        && rooms->data(idx, RoomListModel::MembershipRole).toString()
                               == QStringLiteral("joined")) {
                        row = item;
                        roomId = id;
                        return true;
                    }
                }
            }
            return false;
        }()), kTimeoutMs);
        const QPointF centre = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
        QTest::mouseClick(&f.window, Qt::RightButton, Qt::NoModifier, centre.toPoint());
        auto *menu = f.item->findChild<QObject *>(QStringLiteral("compactRoomContextMenu"));
        QVERIFY2(menu, "the compact list has no room menu");
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("opened").toBool(), kTimeoutMs);
        QCOMPARE(menu->property("roomId").toString(), roomId);
        auto *select = menu->findChild<QQuickItem *>(QStringLiteral("roomSelectItem"));
        auto *archive = menu->findChild<QQuickItem *>(QStringLiteral("roomArchiveItem"));
        QVERIFY(select && archive);
        QVERIFY2(!select->isVisible(), "the compact menu offers a selection it cannot show");
        QVERIFY(archive->isVisible());
        QVERIFY(QMetaObject::invokeMethod(archive, "triggered"));
        QTRY_VERIFY(rooms->isRoomArchived(roomId));
        rooms->setRoomArchived(roomId, false);
    }

    void theFilterStripArrowsNeverCoverAChip()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 260; height: 700 }
)QML", 260, 700));
        RoomListModel *rooms = f.controller->roomList();
        const QString roomId = rooms->data(rooms->index(rooms->rowCount() - 1),
                                           RoomListModel::RoomIdRole).toString();
        rooms->setRoomArchived(roomId, true);
        auto *settings = f.controller->settings();
        const int filterBefore = settings->roomFilterMode();
        const auto restoreFilter = qScopeGuard([&] { settings->setRoomFilterMode(filterBefore); });
        settings->setRoomFilterMode(5);
        auto *flick = byName(f.item.get(), QStringLiteral("roomFilterChipsFlick"));
        auto *right = byName(f.item.get(), QStringLiteral("roomFilterChipsMoreRight"));
        QVERIFY(flick && right);
        QTRY_VERIFY2(right->isVisible(), "fixture: the strip overflows at this width");
        const QRectF strip(flick->mapToItem(f.item.get(), QPointF()), flick->size());
        const QRectF arrow(right->mapToItem(f.item.get(), QPointF()), right->size());
        QVERIFY2(!strip.intersects(arrow),
                 qPrintable(QStringLiteral("arrow %1..%2 sits on the chips %3..%4")
                                .arg(arrow.left()).arg(arrow.right())
                                .arg(strip.left()).arg(strip.right())));
        rooms->setRoomArchived(roomId, false);
    }

    void theFilterStripKeepsEveryChipInsideItsGutters_data()
    {
        QTest::addColumn<int>("width");
        QTest::newRow("240") << 240;
        QTest::newRow("300") << 300;
        QTest::newRow("420") << 420;
    }

    void theFilterStripKeepsEveryChipInsideItsGutters()
    {
        QFETCH(int, width);
        Fixture f;
        const QByteArray qml = QStringLiteral(R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: %1; height: 700 }
)QML").arg(width).toUtf8();
        QVERIFY(load(f, qml.constData(), width, 700));
        RoomListModel *rooms = f.controller->roomList();
        auto *settings = f.controller->settings();
        const int filterBefore = settings->roomFilterMode();
        const QString roomId = rooms->data(rooms->index(rooms->rowCount() - 1),
                                           RoomListModel::RoomIdRole).toString();
        const auto restore = qScopeGuard([&] {
            settings->setRoomFilterMode(filterBefore);
            rooms->setRoomArchived(roomId, false);
        });
        rooms->setRoomArchived(roomId, true);
        settings->setRoomFilterMode(0);
        QTest::qWait(50);
        auto *archivedChip = byName(f.item.get(), QStringLiteral("roomFilterChips_5"));
        QVERIFY2(!archivedChip || !archivedChip->isVisible(),
                 "an unselected Archived chip still crowds the strip");
        auto *showArchived = f.item->findChild<QObject *>(QStringLiteral("roomListShowArchivedItem"));
        QVERIFY2(showArchived, "the room list options offer no way into the archive");
        auto *optionsMenu = f.item->findChild<QObject *>(QStringLiteral("roomListSortMenu"));
        QVERIFY(optionsMenu);
        QTRY_VERIFY(optionsMenu->property("archivedCount").toInt() > 0);
        QVERIFY(QMetaObject::invokeMethod(showArchived, "triggered"));
        QTRY_COMPARE(settings->roomFilterMode(), 5);
        auto *flick = byName(f.item.get(), QStringLiteral("roomFilterChipsFlick"));
        auto *left = byName(f.item.get(), QStringLiteral("roomFilterChipsMoreLeft"));
        auto *right = byName(f.item.get(), QStringLiteral("roomFilterChipsMoreRight"));
        QVERIFY(flick && left && right);
        QTRY_VERIFY(byName(f.item.get(), QStringLiteral("roomFilterChips_5")));
        const auto inPanel = [&](QQuickItem *i) {
            return QRectF(i->mapToItem(f.item.get(), QPointF()), i->size());
        };
        const auto fmt = [](const QRectF &r) {
            return QStringLiteral("%1..%2 x %3..%4").arg(r.left()).arg(r.right())
                .arg(r.top()).arg(r.bottom());
        };
        const QRectF panel(0, 0, width, 700);
        const QRectF strip = inPanel(flick);
        QVERIFY2(panel.contains(strip), qPrintable(fmt(strip)));
        for (QQuickItem *arrow : { left, right }) {
            if (!arrow->isVisible())
                continue;
            const QRectF a = inPanel(arrow);
            QVERIFY2(panel.contains(a), qPrintable(arrow->objectName() + QLatin1Char(' ') + fmt(a)));
            QVERIFY2(!strip.intersects(a),
                     qPrintable(arrow->objectName() + QStringLiteral(" %1 on the strip %2")
                                                          .arg(fmt(a), fmt(strip))));
        }
        QList<QQuickItem *> chips;
        for (int value : { 0, 1, 2, 4, 3, 5 }) {
            auto *chip = byName(f.item.get(), QStringLiteral("roomFilterChips_%1").arg(value));
            QVERIFY2(chip && chip->isVisible(), qPrintable(QString::number(value)));
            chips << chip;
        }
        QString overlap;
        const auto chipsApart = [&] {
            overlap.clear();
            for (int i = 1; i < chips.size(); ++i) {
                const QRectF a = inPanel(chips.at(i - 1)), b = inPanel(chips.at(i));
                if (a.right() > b.left() + 0.5)
                    overlap = QStringLiteral("chips %1 and %2 overlap: %3 / %4")
                                  .arg(i - 1).arg(i).arg(fmt(a), fmt(b));
            }
            return overlap.isEmpty();
        };
        QTRY_VERIFY2(chipsApart(), qPrintable(overlap));
        const qreal fade = 16;
        for (int value : { 5, 0, 3 }) {
            settings->setRoomFilterMode(value);
            auto *chip = byName(f.item.get(), QStringLiteral("roomFilterChips_%1").arg(value));
            const auto visibleClear = [&] {
                const QRectF c = inPanel(chip);
                const qreal lo = strip.left() + (left->isVisible() && left->property("more").toBool() ? fade : 0);
                const qreal hi = strip.right() - (right->isVisible() && right->property("more").toBool() ? fade : 0);
                return c.left() >= lo - 0.5 && c.right() <= hi + 0.5;
            };
            QTRY_VERIFY2(visibleClear(),
                         qPrintable(QStringLiteral("selected chip %1 at %2 is clipped or "
                                                   "under a fade of the strip %3")
                                        .arg(value).arg(fmt(inPanel(chip)), fmt(strip))));
        }
    }

    void theRoomListDividerClicksDoubleClicksTabsAndKeys_data()
    {
        QTest::addColumn<int>("navigationLayout");
        QTest::newRow("Classic") << 0;
        QTest::newRow("Channels") << 1;
    }

    void theRoomListDividerClicksDoubleClicksTabsAndKeys()
    {
        QFETCH(int, navigationLayout);
        auto controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loginSpy(controller->auth(), &AuthManager::loginSucceeded);
        controller->auth()->login(QStringLiteral("https://mock.local"),
                                  QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(kTimeoutMs));
        SettingsManager *settings = controller->settings();
        const int layoutBefore = settings->roomNavigationLayout();
        settings->setRoomNavigationLayout(navigationLayout);
        const int widthBefore = settings->roomListWidth();
        const int expandedBefore = settings->roomListExpandedWidth();
        const auto restore = qScopeGuard([&] {
            settings->setRoomListExpandedWidth(expandedBefore);
            settings->setRoomListWidth(widthBefore);
            settings->setRoomNavigationLayout(layoutBefore);
        });
        settings->setRoomListExpandedWidth(320);
        settings->setRoomListWidth(320);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), controller.get());
        QQmlComponent component(&engine);
        component.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 1100; height: 720; visible: true
    MainScreen { anchors.fill: parent }
}
)QML", QUrl(QStringLiteral("qrc:/roomlistdivider.qml")));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        QQuickItem *rooms = nullptr;
        QQuickItem *divider = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (rooms = byName(window->contentItem(), QStringLiteral("roomsPanel")))
                && (divider = byName(window->contentItem(),
                                     QStringLiteral("roomListDivider"))),
            kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(), 320.0, kTimeoutMs);
        auto *registry = controller->shortcuts();
        const QString compactAction = QStringLiteral("shell.toggleRoomListCompact");
        const QString bindingBefore = registry->sequenceFor(compactAction);
        const auto restoreBinding = qScopeGuard([&] {
            registry->setBinding(compactAction, bindingBefore);
        });
        QCOMPARE(registry->setBinding(compactAction, QStringLiteral("Ctrl+Alt+B")), QString());
        settings->setRoomListExpandedWidth(280);
        QTest::keyClick(window, Qt::Key_B, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(rooms->property("compact").toBool());
        QTRY_COMPARE(rooms->width(), double(settings->roomListMinWidth()));
        QCOMPARE(settings->roomListExpandedWidth(), 320);
        QTest::keyClick(window, Qt::Key_B, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(!rooms->property("compact").toBool());
        QTRY_COMPARE(rooms->width(), 320.0);

        QCOMPARE(registry->setBinding(compactAction, QStringLiteral("Ctrl+Alt+Shift+B")),
                 QString());
        QTRY_COMPARE(rooms->property("compactShortcutHint").toString(),
                     QStringLiteral(" (") + ShortcutRegistry::displayText(
                         QStringLiteral("Ctrl+Alt+Shift+B")) + QStringLiteral(")"));
        QTest::keyClick(window, Qt::Key_B,
                        Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier);
        QTRY_VERIFY(rooms->property("compact").toBool());
        QTRY_COMPARE(rooms->width(), double(settings->roomListMinWidth()));
        QTest::keyClick(window, Qt::Key_B, Qt::ControlModifier | Qt::AltModifier);
        QVERIFY(rooms->property("compact").toBool());
        QTest::keyClick(window, Qt::Key_B,
                        Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier);
        QTRY_COMPARE(rooms->width(), 320.0);
        QCOMPARE(settings->roomListExpandedWidth(), 320);

        auto *collapseButton = byName(rooms, QStringLiteral("collapseRoomListButton"));
        auto *expandButton = byName(rooms, QStringLiteral("compactRoomListHeader"));
        QVERIFY(collapseButton && expandButton);
        QVERIFY(collapseButton->isVisible());
        QVERIFY(!expandButton->isVisible());
        QVERIFY(QMetaObject::invokeMethod(collapseButton, "clicked"));
        QTRY_VERIFY(rooms->property("compact").toBool());
        QTRY_VERIFY(expandButton->isVisible());
        QVERIFY(!collapseButton->isVisible());
        QVERIFY(QMetaObject::invokeMethod(expandButton, "clicked"));
        QTRY_COMPARE(rooms->width(), 320.0);
        QCOMPARE(settings->roomListExpandedWidth(), 320);

        const int interval = QGuiApplication::styleHints()->mouseDoubleClickInterval();
        const auto at = [&] {
            return divider->mapToScene(QPointF(divider->width() / 2,
                                               divider->height() / 2)).toPoint();
        };
        const auto click = [&] {
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, at());
        };

        click();
        QTest::qWait(qMin(60, interval / 4));
        click();
        QTRY_VERIFY_WITH_TIMEOUT(rooms->property("compact").toBool(), kTimeoutMs);
        QCOMPARE(settings->roomListWidth(), settings->roomListMinWidth());
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(), 64.0, kTimeoutMs);

        QTest::qWait(interval + 100);
        click();
        QTRY_VERIFY_WITH_TIMEOUT(!rooms->property("compact").toBool(), kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(settings->roomListWidth(), 320, kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(), 320.0, kTimeoutMs);

        QTest::qWait(interval + 100);
        click();
        QTest::qWait(interval + 300);
        QVERIFY(!rooms->property("compact").toBool());
        QCOMPARE(settings->roomListWidth(), 320);

        const QPoint from = at();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
        for (int dx = 8; dx <= 48; dx += 8)
            QTest::mouseMove(window, from + QPoint(dx, 0));
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, from + QPoint(48, 0));
        QTRY_VERIFY_WITH_TIMEOUT(settings->roomListWidth() >= 350, kTimeoutMs);
        QVERIFY(!rooms->property("compact").toBool());

        const QPoint narrowFrom = at();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, narrowFrom);
        for (int dx = -40; dx >= -280; dx -= 40)
            QTest::mouseMove(window, narrowFrom + QPoint(dx, 0));
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier,
                            narrowFrom + QPoint(-280, 0));
        QTRY_COMPARE_WITH_TIMEOUT(settings->roomListWidth(), 64, kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(), 64.0, kTimeoutMs);
        click();
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(),
                                  double(settings->roomListExpandedWidth()), kTimeoutMs);

        rooms->forceActiveFocus();
        bool reached = false;
        for (int i = 0; i < 200 && !reached; ++i) {
            QTest::keyClick(window, Qt::Key_Tab);
            reached = divider->hasActiveFocus();
        }
        QVERIFY2(reached, "Tab never reached the room-list divider");
        QQuickItem *ring = byName(divider, QStringLiteral("roomListDividerFocusRing"));
        QVERIFY2(ring && ring->isVisible(), "the focused divider draws no focus ring");

        QTest::keyClick(window, Qt::Key_Home);
        QTRY_VERIFY_WITH_TIMEOUT(rooms->property("compact").toBool(), kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(), 64.0, kTimeoutMs);
        QTest::keyClick(window, Qt::Key_End);
        QTRY_VERIFY_WITH_TIMEOUT(!rooms->property("compact").toBool(), kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(rooms->width(),
                                  double(settings->roomListExpandedWidth()), kTimeoutMs);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(rooms->property("compact").toBool(), kTimeoutMs);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!rooms->property("compact").toBool(), kTimeoutMs);
    }

    void theScopeSummaryNamesTheFiltersThatHideRooms()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        RoomListModel *model = f.controller->roomList();
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        QVERIFY(model->property("scopeSummary").toString().isEmpty());
        const QString shown = model->data(model->index(0, 0),
                                          RoomListModel::RoomIdRole).toString();
        QVERIFY(!shown.isEmpty());

        model->setSearchQuery(QStringLiteral("zz-no-room-matches-this"));
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 0, kTimeoutMs);
        const QString summary = model->property("scopeSummary").toString();
        QVERIFY2(summary.contains(QStringLiteral("Account")), qPrintable(summary));
        QVERIFY2(summary.contains(QStringLiteral("zz-no-room-matches-this")),
                 qPrintable(summary));

        QString reason;
        QVERIFY(QMetaObject::invokeMethod(model, "filterReasonFor",
                                          Q_RETURN_ARG(QString, reason),
                                          Q_ARG(QString, shown)));
        QVERIFY2(!reason.isEmpty(), "a hidden known room offered no reason");

        QVERIFY(QMetaObject::invokeMethod(model, "clearViewFilters"));
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        QVERIFY(model->property("scopeSummary").toString().isEmpty());
    }

    void anOpenRoomHiddenByTheViewOffersAReasonAndAReveal()
    {
        Fixture f;
        QVERIFY(load(f, kPresenter, 320, 400));
        RoomListModel *model = f.controller->roomList();
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        const QString id = model->data(model->index(0, 0),
                                       RoomListModel::RoomIdRole).toString();
        f.item->setProperty("currentRoomId", id);
        model->setPinnedRoomId(id);
        model->setSearchQuery(QStringLiteral("zz-no-room-matches-this"));
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 0, kTimeoutMs);

        auto *hint = byName(f.item.get(), QStringLiteral("roomListHiddenRoomHint"));
        QVERIFY2(hint, "the hidden open room has no explanation");
        QTRY_VERIFY_WITH_TIMEOUT(hint->isVisible(), kTimeoutMs);
        QVERIFY(hint->property("text").toString().contains(
            QStringLiteral("search"), Qt::CaseInsensitive));
        auto *reveal = byName(f.item.get(), QStringLiteral("roomListRevealHiddenRoom"));
        QVERIFY(reveal && reveal->isVisible());
        const QPoint point = reveal->mapToScene(
            QPointF(reveal->width() / 2, reveal->height() / 2)).toPoint();
        QTest::mouseClick(&f.window, Qt::LeftButton, Qt::NoModifier, point);
        QTRY_VERIFY_WITH_TIMEOUT(model->searchQuery().isEmpty(), kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= 3, kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(!hint->isVisible(), kTimeoutMs);
    }
    void resetAndRevealApplyTheVisibleFilterStateAndKeepTheSavedDefault()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        RoomListModel *rooms = f.controller->roomList();
        auto *settings = f.controller->settings();
        const QString general = QStringLiteral("!general:mock.local");
        const QString devs = QStringLiteral("!devs:mock.local");
        const int saved = settings->roomFilterMode();
        const auto restore = qScopeGuard([&] {
            settings->setRoomFilterMode(saved);
            rooms->setRoomFavourite(general, false);
        });
        rooms->setRoomFavourite(general, true);
        auto *chips = byName(f.item.get(), QStringLiteral("roomFilterChips"));
        auto *field = byName(f.item.get(), QStringLiteral("roomSearchField"));
        auto *reset = byName(f.item.get(), QStringLiteral("roomListResetView"));
        QVERIFY(chips && field && reset);

        settings->setRoomFilterMode(4);
        QTRY_COMPARE(rooms->filterMode(), 4);
        QTRY_COMPARE(chips->property("current").toInt(), 4);
        QTRY_COMPARE(rooms->rowCount(), 1);
        QVERIFY2(!reset->isVisible(), "a selected tab alone needs no scope row");

        field->setProperty("text", QStringLiteral("General"));
        QTRY_COMPARE(rooms->searchQuery(), QStringLiteral("General"));
        QTRY_VERIFY(reset->isVisible());

        QVERIFY(QMetaObject::invokeMethod(reset, "clicked"));
        QTRY_COMPARE(rooms->filterMode(), 0);
        QTRY_VERIFY(rooms->searchQuery().isEmpty());
        QTRY_VERIFY(field->property("text").toString().isEmpty());
        QTRY_COMPARE(chips->property("current").toInt(), 0);
        QTRY_COMPARE(rooms->rowCount(), 3);
        QVERIFY2(settings->roomFilterMode() == 4,
                 "Reset rewrote the saved Favourites default");

        f.controller->openRoom(devs);
        QTRY_COMPARE(f.controller->currentRoomId(), devs);
        rooms->setFilterMode(4);
        QTRY_COMPARE(chips->property("current").toInt(), 4);
        auto *hint = byName(f.item.get(), QStringLiteral("roomListHiddenRoomHint"));
        auto *reveal = byName(f.item.get(), QStringLiteral("roomListRevealHiddenRoom"));
        QVERIFY(hint && reveal);
        QTRY_VERIFY(hint->isVisible());
        QTRY_VERIFY(reveal->isVisible());

        QVERIFY(QMetaObject::invokeMethod(reveal, "clicked"));
        QTRY_COMPARE(rooms->filterMode(), 0);
        QTRY_COMPARE(chips->property("current").toInt(), 0);
        QTRY_VERIFY(!hint->isVisible());
        QTRY_COMPARE(rooms->rowCount(), 3);
        QVERIFY2(settings->roomFilterMode() == 4,
                 "Show it rewrote the saved Favourites default");
    }
    void theArchiveMenuAppliesTheFilterToTheVisibleList()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        RoomListModel *rooms = f.controller->roomList();
        auto *settings = f.controller->settings();
        const QString devs = QStringLiteral("!devs:mock.local");
        const int saved = settings->roomFilterMode();
        const auto restore = qScopeGuard([&] {
            settings->setRoomFilterMode(saved);
            rooms->setRoomArchived(devs, false);
        });
        rooms->setRoomArchived(devs, true);
        settings->setRoomFilterMode(5);
        QTRY_COMPARE(rooms->filterMode(), 5);
        auto *chips = byName(f.item.get(), QStringLiteral("roomFilterChips"));
        QVERIFY(chips);
        QTRY_COMPARE(chips->property("current").toInt(), 5);
        QTRY_COMPARE(rooms->rowCount(), 1);
        QCOMPARE(rooms->data(rooms->index(0), RoomListModel::RoomIdRole).toString(),
                 devs);

        auto *reset = byName(f.item.get(), QStringLiteral("roomListResetView"));
        QVERIFY(reset);
        QVERIFY2(!reset->isVisible(), "a selected tab alone needs no scope row");
        rooms->clearViewFilters();
        QTRY_COMPARE(rooms->filterMode(), 0);
        QTRY_COMPARE(chips->property("current").toInt(), 0);
        QTRY_COMPARE(rooms->rowCount(), 2);
        QCOMPARE(settings->roomFilterMode(), 5);

        QObject *showArchived = f.item->findChild<QObject *>(
            QStringLiteral("roomListShowArchivedItem"));
        QVERIFY(showArchived);
        QVERIFY(QMetaObject::invokeMethod(showArchived, "triggered"));
        QTRY_COMPARE(rooms->filterMode(), 5);
        QTRY_COMPARE(chips->property("current").toInt(), 5);
        QTRY_COMPARE(rooms->rowCount(), 1);
        QCOMPARE(rooms->data(rooms->index(0), RoomListModel::RoomIdRole).toString(),
                 devs);
        QCOMPARE(settings->roomFilterMode(), 5);
    }

    void anAccountSwitchDropsTheVisibleQueryAndRelabelsTheScope()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        auto *settings = f.controller->settings();
        RoomListModel *rooms = f.controller->roomList();
        auto *field = byName(f.item.get(), QStringLiteral("roomSearchField"));
        QVERIFY(field);
        settings->setRoomFilterMode(2);
        QTRY_COMPARE(rooms->filterMode(), 2);

        field->setProperty("text", QStringLiteral("General"));
        QTRY_COMPARE(rooms->searchQuery(), QStringLiteral("General"));
        QTRY_COMPARE(rooms->rowCount(), 1);
        const QString before = rooms->property("scopeSummary").toString();
        QVERIFY2(before.contains(QStringLiteral("@alice:mock.local")),
                 qPrintable(before));

        // Still inside the search debounce: this input belongs to the account
        // that is about to be switched away from.
        field->setProperty("text", QStringLiteral("Developers"));
        QCOMPARE(rooms->searchQuery(), QStringLiteral("General"));

        MockMatrixClient next;
        QSignalSpy loggedIn(&next, &MatrixClient::loginSucceeded);
        next.login(QStringLiteral("https://mock.local"),
                   QStringLiteral("bob"), QStringLiteral("unused"));
        QVERIFY(loggedIn.count() == 1 || loggedIn.wait(kTimeoutMs));
        const auto restoreClient = qScopeGuard([&] { rooms->setClient(nullptr); });
        rooms->setClient(&next);

        QTRY_VERIFY(field->property("text").toString().isEmpty());
        QTRY_VERIFY(rooms->searchQuery().isEmpty());
        QTest::qWait(300);
        QVERIFY2(rooms->searchQuery().isEmpty(),
                 "the previous account's pending query landed after the switch");
        QTRY_COMPARE(rooms->filterMode(), 2);
        QTRY_COMPARE(rooms->rowCount(), 2);
        const QString after = rooms->property("scopeSummary").toString();
        QVERIFY2(after.contains(QStringLiteral("@bob:mock.local")), qPrintable(after));
        QVERIFY2(!after.contains(QStringLiteral("@alice:mock.local")),
                 qPrintable(after));
        QVERIFY2(!after.contains(QStringLiteral("Search")), qPrintable(after));
    }
    void resetClearsAnActiveSpaceAndKeepsTheStoredCategory()
    {
        Fixture f;
        QVERIFY(load(f, R"QML(
import QtQuick
import MatrixClient
RoomsPanel { width: 380; height: 700 }
)QML", 380, 700));
        RoomListModel *rooms = f.controller->roomList();
        auto *settings = f.controller->settings();
        auto *spaces = f.controller->spaces();
        const int saved = settings->roomFilterMode();
        const auto restore = qScopeGuard([&] {
            spaces->setActiveSpaceId(QString());
            settings->setRoomFilterMode(saved);
        });

        // A stored category preference that is not the view actually shown.
        settings->setRoomFilterMode(4);
        QTRY_COMPARE(rooms->filterMode(), 4);
        rooms->setFilterMode(0);
        spaces->setActiveSpaceId(QStringLiteral("!space-team:mock.local"));
        QTRY_COMPARE(rooms->rowCount(), 2);
        const QString scope = rooms->property("scopeSummary").toString();
        QVERIFY2(scope.contains(QStringLiteral("Space")), qPrintable(scope));
        auto *chips = byName(f.item.get(), QStringLiteral("roomFilterChips"));
        QVERIFY(chips);
        QTRY_COMPARE(chips->property("current").toInt(), 0);

        auto *reset = byName(f.item.get(), QStringLiteral("roomListResetView"));
        QVERIFY(reset);
        QVERIFY2(!reset->isVisible(), "the rail already shows the selected Space");
        const bool railWas = settings->spacesRailVisible();
        const auto restoreRail = qScopeGuard([&] { settings->setSpacesRailVisible(railWas); });
        settings->setSpacesRailVisible(false);
        QTRY_VERIFY2(reset->isVisible(),
                     "a Space view with no rail offered no Reset this view");
        QVERIFY(QMetaObject::invokeMethod(reset, "clicked"));
        QTRY_VERIFY(spaces->activeSpaceId().isEmpty());
        QTRY_COMPARE(rooms->rowCount(), 3);
        QTRY_VERIFY(!reset->isVisible());
        QCOMPARE(settings->roomFilterMode(), 4);
    }

    void theAttentionPillsDrawOutsideTheRealRows_data()
    {
        QTest::addColumn<int>("layoutPreset");
        QTest::addColumn<bool>("compactRoomList");
        QTest::addColumn<bool>("channels");
        QTest::newRow("classic-lightning") << 0 << false << false;
        QTest::newRow("classic-nheko-compact") << 1 << false << false;
        QTest::newRow("classic-compact-room-list") << 0 << true << false;
        QTest::newRow("channels-lightning") << 0 << false << true;
        QTest::newRow("channels-nheko-compact") << 1 << false << true;
        QTest::newRow("channels-compact-room-list") << 0 << true << true;
    }

    void theAttentionPillsDrawOutsideTheRealRows()
    {
        QFETCH(int, layoutPreset);
        QFETCH(bool, compactRoomList);
        QFETCH(bool, channels);
        Fixture f;
        const char *presenter = channels
            ? R"QML(
import QtQuick
import MatrixClient
RoomChannelsPresenter { objectName: "presenter"; width: 320; height: 400 }
)QML"
            : kPresenter;
        QVERIFY(load(f, presenter, 320, 300, true));
        f.item->setHeight(300);
        f.window.resize(320, 300);
        QCoreApplication::processEvents();
        auto *settings = f.controller->settings();
        settings->setLayoutPreset(layoutPreset);
        settings->setCompactRoomList(compactRoomList);
        const int savedLayout = settings->roomNavigationLayout();
        const auto restoreLayout = qScopeGuard(
            [settings, savedLayout] { settings->setRoomNavigationLayout(savedLayout); });
        if (channels)
            settings->setRoomNavigationLayout(1);

        auto *rooms = f.controller->roomList();
        auto *mock = f.controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QStringList channelFixtureRoomIds;
        if (channels) {
            for (int i = 0; i < 20; ++i) {
                const QString roomId =
                    QStringLiteral("!attention-fixture-%1:mock.local").arg(i);
                mock->addRoomForTest(roomId);
                channelFixtureRoomIds.append(roomId);
            }
        }
        int firstRoom = -1;
        int lastRoom = -1;
        QString firstRoomId;
        QString lastRoomId;
        SpaceChannelModel *channelModel = f.controller->spaceChannels();
        if (channels) {
            channelModel->setSortMode(0);
            f.controller->spaces()->setActiveSpaceId(SpaceManager::allRoomsId());
            channelModel->setScopeSpaceId(SpaceManager::allRoomsId());
            QTRY_VERIFY_WITH_TIMEOUT(
                channelModel->rowForRoom(channelFixtureRoomIds.last()) >= 0,
                kTimeoutMs);
            for (int row = 0; row < channelModel->rowCount(); ++row) {
                const QModelIndex index = channelModel->index(row, 0);
                if (channelModel->data(index, SpaceChannelModel::KindRole).toString()
                        != QLatin1String("room")
                    || channelModel->data(index, SpaceChannelModel::IsInviteRole)
                           .toBool())
                    continue;
                const QString roomId =
                    channelModel->data(index, SpaceChannelModel::RoomIdRole).toString();
                if (!channelFixtureRoomIds.contains(roomId))
                    continue;
                if (firstRoom < 0)
                    firstRoom = row;
                lastRoom = row;
            }
            if (firstRoom >= 0)
                firstRoomId = channelModel->data(
                    channelModel->index(firstRoom, 0), SpaceChannelModel::RoomIdRole)
                                  .toString();
            if (lastRoom >= 0)
                lastRoomId = channelModel->data(
                    channelModel->index(lastRoom, 0), SpaceChannelModel::RoomIdRole)
                                 .toString();
        } else {
            rooms->setSortMode(0);
            for (int row = 0; row < rooms->rowCount(); ++row) {
                const QModelIndex index = rooms->index(row, 0);
                if (rooms->data(index, RoomListModel::MembershipRole).toString()
                        != QLatin1String("joined")
                    || rooms->data(index, RoomListModel::IsSpaceRole).toBool())
                    continue;
                if (firstRoom < 0)
                    firstRoom = row;
                lastRoom = row;
            }
            if (firstRoom >= 0)
                firstRoomId = rooms->data(
                    rooms->index(firstRoom, 0), RoomListModel::RoomIdRole).toString();
            if (!firstRoomId.isEmpty())
                rooms->setRoomFavourite(firstRoomId, true);
            firstRoom = -1;
            lastRoom = -1;
            firstRoomId.clear();
            lastRoomId.clear();
            for (int row = 0; row < rooms->rowCount(); ++row) {
                const QModelIndex index = rooms->index(row, 0);
                if (rooms->data(index, RoomListModel::MembershipRole).toString()
                        != QLatin1String("joined")
                    || rooms->data(index, RoomListModel::IsSpaceRole).toBool())
                    continue;
                if (firstRoom < 0)
                    firstRoom = row;
                lastRoom = row;
            }
            if (firstRoom >= 0)
                firstRoomId = rooms->data(
                    rooms->index(firstRoom, 0), RoomListModel::RoomIdRole).toString();
            if (lastRoom >= 0)
                lastRoomId = rooms->data(
                    rooms->index(lastRoom, 0), RoomListModel::RoomIdRole).toString();
        }
        QVERIFY(firstRoom >= 0 && lastRoom > firstRoom);
        QVERIFY(!firstRoomId.isEmpty() && !lastRoomId.isEmpty());
        const auto roomIdAt = [&](int row) {
            if (channels) {
                const QModelIndex index = channelModel->index(row, 0);
                if (channelModel->data(index, SpaceChannelModel::KindRole).toString()
                        != QLatin1String("room")
                    || channelModel->data(index, SpaceChannelModel::IsInviteRole)
                           .toBool())
                    return QString();
                return channelModel->data(index, SpaceChannelModel::RoomIdRole)
                    .toString();
            }
            const QModelIndex index = rooms->index(row, 0);
            if (rooms->data(index, RoomListModel::MembershipRole).toString()
                    != QLatin1String("joined")
                || rooms->data(index, RoomListModel::IsSpaceRole).toBool())
                return QString();
            return rooms->data(index, RoomListModel::RoomIdRole).toString();
        };
        if (!channels) {
            rooms->markRoomUnread(firstRoomId);
            rooms->markRoomUnread(lastRoomId);
        } else {
            mock->setRoomUnreadCountsForTest(firstRoomId, 1);
            mock->setRoomUnreadCountsForTest(lastRoomId, 1);
        }
        QTRY_COMPARE_WITH_TIMEOUT(
            (channels ? channelModel->attentionRowFrom(firstRoom, 1)
                      : rooms->attentionRowFrom(firstRoom, 1)),
            firstRoom, kTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(
            (channels ? channelModel->attentionRowFrom(lastRoom, -1)
                      : rooms->attentionRowFrom(lastRoom, -1)),
            lastRoom, kTimeoutMs);

        QQuickItem *list = byName(
            f.item.get(), channels ? QStringLiteral("channelList")
                                   : QStringLiteral("roomListView"));
        QQuickItem *above = byName(f.item.get(),
                                   QStringLiteral("roomListAttentionAbove"));
        QQuickItem *below = byName(f.item.get(),
                                   QStringLiteral("roomListAttentionBelow"));
        QVERIFY(list && above && below);
        QVERIFY2(list->property("contentHeight").toDouble() > list->height(),
                 "fixture list does not overflow the viewport");
        const auto sceneRect = [](QQuickItem *item) {
            return QRectF(item->mapToScene(QPointF(0, 0)),
                          QSizeF(item->width(), item->height()));
        };
        const auto checkPill = [&](QQuickItem *pill) {
            const QRectF pillRect = sceneRect(pill);
            const QRectF viewport = sceneRect(list);
            QVERIFY2(!pillRect.intersects(viewport),
                     "a pill draws over the room list");
            if (channels) {
                QList<QQuickItem *> all;
                visualTree(f.item.get(), all);
                int checked = 0;
                for (QQuickItem *loader : all) {
                    if (loader->objectName() != QLatin1String("channelNameLoader")
                        || !loader->isVisible())
                        continue;
                    auto *name = loader->property("item").value<QQuickItem *>();
                    auto *avatar = byName(loader->parentItem(),
                                          QStringLiteral("channelAvatar"));
                    if (!name || !avatar || !sceneRect(name).intersects(viewport))
                        continue;
                    ++checked;
                    QVERIFY2(!sceneRect(name).intersected(viewport).intersects(pillRect),
                             "a pill covers a channel name");
                    QVERIFY2(!sceneRect(avatar).intersected(viewport).intersects(pillRect),
                             "a pill covers a channel avatar");
                }
                QVERIFY(checked > 0);
            } else {
                QQuickItem *heading = byName(
                    f.item.get(), QStringLiteral("roomListViewScope"));
                QVERIFY(heading);
                QVERIFY2(!sceneRect(heading).intersects(pillRect),
                         "a pill covers the Conversations header");
                for (QQuickItem *row : rowsOf(f.item.get())) {
                    if (!sceneRect(row).intersects(viewport))
                        continue;
                    QQuickItem *name = byName(row, QStringLiteral("roomNameLabel"));
                    QQuickItem *avatar = byName(row, QStringLiteral("roomAvatar"));
                    QVERIFY(name && avatar);
                    QVERIFY2(!sceneRect(name).intersected(viewport).intersects(pillRect),
                             "a pill covers a room name");
                    QVERIFY2(!sceneRect(avatar).intersected(viewport).intersects(pillRect),
                             "a pill covers a room avatar");
                }
            }
        };
        const auto hoverAndCheck = [&](QQuickItem *pill) {
            checkPill(pill);
            QTest::mouseMove(
                &f.window,
                pill->mapToScene(QPointF(pill->width() / 2,
                                         pill->height() / 2)).toPoint());
            QVERIFY2(QTest::qWaitFor(
                         [pill] { return pill->property("hovered").toBool(); },
                         kTimeoutMs),
                     "the pill never reported hover");
            checkPill(pill);
        };
        const auto visibleRoom = [&](int row, const QString &roomId) {
            if (!channels) {
                for (QQuickItem *delegate : rowsOf(f.item.get())) {
                    if (delegate->property("roomId").toString() == roomId)
                        return sceneRect(delegate).intersects(sceneRect(list));
                }
                return false;
            }
            QList<QQuickItem *> all;
            visualTree(f.item.get(), all);
            for (QQuickItem *delegate : all) {
                if (delegate->property("roomId").toString() == roomId
                    && delegate->isVisible()
                    && sceneRect(delegate).intersects(sceneRect(list)))
                    return channelModel->rowForRoom(roomId) == row;
            }
            return false;
        };

        list->setProperty("contentY", 0);
        QTRY_VERIFY_WITH_TIMEOUT(below->isVisible(), kTimeoutMs);
        const int belowRow = below->property("targetRow").toInt();
        QVERIFY(belowRow >= 0);
        const QString belowRoomId = roomIdAt(belowRow);
        QVERIFY(!belowRoomId.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(
            (channels ? channelModel->attentionRowFrom(belowRow, 1)
                      : rooms->attentionRowFrom(belowRow, 1)),
            belowRow, kTimeoutMs);
        hoverAndCheck(below);
        const qreal atTop = list->property("contentY").toDouble();
        QTest::mouseClick(
            &f.window, Qt::LeftButton, Qt::NoModifier,
            below->mapToScene(QPointF(below->width() / 2,
                                      below->height() / 2)).toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(list->property("contentY").toDouble() > atTop,
                                 kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(visibleRoom(belowRow, belowRoomId), kTimeoutMs);

        QTest::mouseMove(&f.window, QPoint(2, 2));
        list->setProperty("contentY",
                          list->property("contentHeight").toDouble()
                              - list->height());
        QTRY_VERIFY_WITH_TIMEOUT(above->isVisible(), kTimeoutMs);
        const int aboveRow = above->property("targetRow").toInt();
        QVERIFY(aboveRow >= 0);
        const QString aboveRoomId = roomIdAt(aboveRow);
        QVERIFY(!aboveRoomId.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(
            (channels ? channelModel->attentionRowFrom(aboveRow, -1)
                      : rooms->attentionRowFrom(aboveRow, -1)),
            aboveRow, kTimeoutMs);
        if (!channels) {
            QList<QQuickItem *> all;
            visualTree(f.item.get(), all);
            const QRectF viewport = sceneRect(list);
            bool pinnedHeaderAtTop = false;
            for (QQuickItem *item : all) {
                if (item->objectName() != QLatin1String("roomListSectionHeader")
                    || !item->isVisible())
                    continue;
                const QRectF header = sceneRect(item);
                pinnedHeaderAtTop = pinnedHeaderAtTop
                    || (header.intersects(viewport)
                        && qAbs(header.top() - viewport.top()) <= 2.0);
            }
            QVERIFY2(pinnedHeaderAtTop,
                     "the fixture has no pinned section header at the viewport top");
        }
        hoverAndCheck(above);
        const qreal atBottom = list->property("contentY").toDouble();
        QTest::mouseClick(
            &f.window, Qt::LeftButton, Qt::NoModifier,
            above->mapToScene(QPointF(above->width() / 2,
                                      above->height() / 2)).toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(list->property("contentY").toDouble() < atBottom,
                                 kTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(visibleRoom(aboveRow, aboveRoomId), kTimeoutMs);
    }
};

QTEST_MAIN(RoomListClassicQmlTest)
#include "RoomListClassicQmlTest.moc"
