// The reaction picker over the real TimelinePane on the mock backend, driven
// by real pointer and key events:
//  1. It opens COMPACT (a quick-reaction bar) and expands to a compact grid,
//     both next to the message that opened it and on screen, at 1366x768 and
//     1920x1080 — even when the composer's picker was enlarged, because the two
//     contexts remember their sizes under separate keys.
//  2. The grid packs its cells at every size: no "Recently used" spread over a
//     sparse grid of 125 px cells.
//  3. Dragging the resize grip resizes the picker by its FREE corner (the one
//     under the pointer) and never scrolls the timeline underneath, including
//     a press a few pixels outside the visible corner.
//  4. Keyboard: arrows and Enter react from the quick bar, typing searches, Esc
//     closes.
// Geometry is asserted, not source text: every defect here passed a scan.

#include <QtTest/QtTest>

#include <QGuiApplication>
#include <QLineF>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <optional>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "models/EmojiCatalog.h"
#include "models/RoomListModel.h"
#include "matrix/MockMatrixClient.h"
#include "stickers/StickerPackManager.h"
#include "support/SettledClick.h"

namespace {
constexpr int kSignalTimeoutMs = 4000;

QRectF sceneRect(const QQuickItem *item)
{
    return QRectF(item->mapToScene(QPointF(0, 0)),
                  QSizeF(item->width(), item->height()));
}

QString rectText(const QRectF &r)
{
    return QStringLiteral("(%1,%2 %3x%4)")
        .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
}

QQuickItem *findByClass(QQuickItem *root, const char *className)
{
    QList<QQuickItem *> queue{ root };
    while (!queue.isEmpty()) {
        QQuickItem *item = queue.takeFirst();
        if (QString::fromLatin1(item->metaObject()->className())
                .startsWith(QLatin1String(className)))
            return item;
        queue.append(item->childItems());
    }
    return nullptr;
}

// Repeater delegates have no QObject parent, so findChild misses them.
QList<QQuickItem *> itemsNamed(QQuickItem *root, const QString &name)
{
    QList<QQuickItem *> found;
    QList<QQuickItem *> queue{ root };
    while (!queue.isEmpty()) {
        QQuickItem *item = queue.takeFirst();
        if (!item)
            continue;
        if (item->objectName() == name)
            found.append(item);
        queue.append(item->childItems());
    }
    return found;
}

QQuickItem *pickerItem(QObject *picker, const QString &name)
{
    return itemsNamed(picker->property("contentItem").value<QQuickItem *>(), name)
        .value(0);
}
}

class ReactionPickerQmlTest : public QObject
{
    Q_OBJECT

    // One real pane over a populated mock room.
    struct Scene {
        AppController controller{ AppController::MockBackend };
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQuickItem *timeline = nullptr;
        QObject *picker = nullptr;
        QQuickItem *row = nullptr;
        QString eventId;
    };

    static QString loginAndRoomIdAt(AppController &controller, int row)
    {
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                  QStringLiteral("alice"),
                                  QStringLiteral("unused"));
        if (!loginSpy.wait(kSignalTimeoutMs))
            return {};
        for (int i = 0; i < 50 && controller.roomList()->rowCount() <= row; ++i)
            QTest::qWait(20);
        if (controller.roomList()->rowCount() <= row)
            return {};
        const QModelIndex idx = controller.roomList()->index(row, 0);
        return controller.roomList()
            ->data(idx, RoomListModel::RoomIdRole)
            .toString();
    }

    static QList<TimelineEvent> textFixture(const QString &roomId, int count)
    {
        const QDateTime base =
            QDateTime::currentDateTimeUtc().addSecs(-40000);
        QList<TimelineEvent> events;
        for (int i = 0; i < count; ++i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$react%1").arg(i);
            e.itemId = QStringLiteral("uid-react%1").arg(i);
            e.roomId = roomId;
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reaction picker fixture line %1").arg(i);
            e.timestamp = base.addSecs(i * 30);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            events.append(e);
        }
        return events;
    }

    static QQuickItem *itemAtViewRow(QQuickItem *timeline, int viewRow)
    {
        QVariant out;
        if (!QMetaObject::invokeMethod(timeline, "itemAtViewRow",
                                       Q_RETURN_ARG(QVariant, out),
                                       Q_ARG(QVariant, QVariant(viewRow))))
            return nullptr;
        return out.value<QQuickItem *>();
    }

    static bool buildScene(Scene &s, const QSize &size, bool enableStickers = false)
    {
        const QString roomId = loginAndRoomIdAt(s.controller, 0);
        if (roomId.isEmpty())
            return false;
        auto *mock = s.controller.findChild<MockMatrixClient *>();
        if (!mock)
            return false;
        if (enableStickers)
            mock->setSupportsStickerPacksForTest(true);
        s.controller.setCurrentRoomId(roomId);
        s.engine.rootContext()->setContextProperty("app", &s.controller);
        QSignalSpy createdSpy(&s.engine, &QQmlApplicationEngine::objectCreated);
        s.engine.loadFromModule(QStringLiteral("MatrixClient"),
                                QStringLiteral("TimelinePane"));
        if (createdSpy.isEmpty() && !createdSpy.wait(kSignalTimeoutMs))
            return false;
        s.root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (!s.root)
            return false;
        s.window.resize(size);
        s.root->setParentItem(s.window.contentItem());
        s.root->setSize(QSizeF(size));
        s.window.show();
        QTest::qWaitForWindowExposed(&s.window, 2000);
        s.window.requestActivate();
        QCoreApplication::processEvents();

        mock->resetTimelineForTest(roomId, textFixture(roomId, 80), 0);
        s.timeline = s.root->findChild<QQuickItem *>(
            QStringLiteral("timelineListView"));
        if (!s.timeline)
            return false;
        if (!QTest::qWaitFor([&] {
                return s.timeline->property("presentationReady").toBool();
            }, 5000))
            return false;
        s.picker = s.root->findChild<QObject *>(
            QStringLiteral("sharedReactionPicker"));
        return s.picker != nullptr;
    }

    static QQuickItem *rowNear(Scene &s, double fraction, QString *eventId)
    {
        const int count = s.timeline->property("count").toInt();
        const double wantY = s.window.height() * fraction;
        QQuickItem *best = nullptr;
        double bestDist = 1e9;
        for (int row = 0; row < count; ++row) {
            QQuickItem *item = itemAtViewRow(s.timeline, row);
            if (!item || item->height() <= 0 || !item->isVisible())
                continue;
            const QString id = item->property("eventId").toString().isEmpty()
                ? QString()
                : item->property("eventId").toString();
            if (item->property("actionKey").toString().isEmpty())
                continue;
            const QRectF r = sceneRect(item);
            if (r.bottom() < 0 || r.top() > s.window.height())
                continue;
            const double d = std::abs(r.center().y() - wantY);
            if (d < bestDist) {
                bestDist = d;
                best = item;
                if (eventId)
                    *eventId = id;
            }
        }
        return best;
    }

    static bool openFromRow(Scene &s, QQuickItem *row)
    {
        s.row = row;
        QQmlContext anchorContext(qmlContext(row));
        anchorContext.setContextProperty(QStringLiteral("testAnchorRow"), row);
        QQmlExpression open(&anchorContext, row,
                            QStringLiteral("openReactionPickerFor("
                                           "eventIdForActions(), testAnchorRow)"));
        open.evaluate();
        if (open.hasError()) {
            qWarning("%s", qPrintable(open.error().toString()));
            return false;
        }
        return QTest::qWaitFor([&] {
            return s.picker->property("opened").toBool();
        }, kSignalTimeoutMs);
    }

    static QQuickItem *panelOf(QObject *picker)
    {
        if (auto *p = picker->findChild<QQuickItem *>(
                QStringLiteral("emojiPickerPanel")))
            if (p->isVisible())
                return p;
        auto *content = picker->property("contentItem").value<QQuickItem *>();
        return content ? content->parentItem() : nullptr;
    }

    static void expand(QObject *picker)
    {
        QMetaObject::invokeMethod(picker, "expand",
                                  Q_ARG(QVariant, QVariant(QString())));
        QCoreApplication::processEvents();
    }

    static QString placementProblem(const QRectF &r, const QSize &win,
                                    const QPointF &anchor)
    {
        if (r.left() < -0.5 || r.top() < -0.5 || r.right() > win.width() + 0.5
            || r.bottom() > win.height() + 0.5)
            return QStringLiteral("%1 is not inside the %2x%3 window")
                .arg(rectText(r)).arg(win.width()).arg(win.height());
        const double below = std::abs(r.top() - anchor.y());
        const double above = std::abs(anchor.y() - r.bottom());
        if (std::min(below, above) > 12.0)
            return QStringLiteral("%1 is not next to its anchor y=%2 "
                                  "(gap below %3, above %4)")
                .arg(rectText(r)).arg(anchor.y()).arg(below).arg(above);
        if (anchor.x() < r.left() - 0.5 || anchor.x() > r.right() + 0.5) {
            const bool pushed = r.left() <= 12.5
                || r.right() >= win.width() - 12.5;
            if (!pushed)
                return QStringLiteral("%1 does not cover its anchor x=%2")
                    .arg(rectText(r)).arg(anchor.x());
        }
        return {};
    }

private Q_SLOTS:
    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void reactionPickerOpensCompactNextToItsMessage_data()
    {
        QTest::addColumn<QSize>("size");
        QTest::addColumn<double>("rowFraction");
        QTest::newRow("1366x768 upper row") << QSize(1366, 768) << 0.25;
        QTest::newRow("1366x768 lower row") << QSize(1366, 768) << 0.85;
        QTest::newRow("1920x1080 upper row") << QSize(1920, 1080) << 0.25;
        QTest::newRow("1920x1080 lower row") << QSize(1920, 1080) << 0.85;
    }

    void reactionPickerOpensCompactNextToItsMessage()
    {
        QFETCH(QSize, size);
        QFETCH(double, rowFraction);
        {
            QSettings settings;
            settings.setValue(QStringLiteral("pickers/picker/widthShare"), 900);
            settings.setValue(QStringLiteral("pickers/picker/heightShare"), 900);
            settings.sync();
        }
        Scene s;
        QVERIFY(buildScene(s, size));
        QCOMPARE(s.controller.settings()->pickerWidthShare(
                     QStringLiteral("picker")), 900);

        QQuickItem *row = rowNear(s, rowFraction, nullptr);
        QVERIFY2(row != nullptr, "no message row on screen");
        const QPointF anchor = row->mapToScene(
            QPointF(row->width() / 2, row->height()));
        QVERIFY(openFromRow(s, row));

        QQuickItem *panel = panelOf(s.picker);
        QVERIFY(panel != nullptr);
        QRectF r = sceneRect(panel);
        QVERIFY2(r.width() <= 420 && r.height() <= 80,
                 qPrintable(QStringLiteral("the reaction picker opened at %1, "
                                           "not as a compact quick bar")
                                .arg(rectText(r))));
        QString problem = placementProblem(r, size, anchor);
        QVERIFY2(problem.isEmpty(), qPrintable(problem));

        auto *quickBar = s.picker->findChild<QQuickItem *>(
            QStringLiteral("reactionQuickBar"));
        QVERIFY(quickBar != nullptr && quickBar->isVisible());
        QVERIFY(quickBar->property("quickCount").toInt() >= 6);

        expand(s.picker);
        QTRY_VERIFY(s.picker->property("expanded").toBool());
        QTRY_VERIFY(panel->height() > 200);
        r = sceneRect(panel);
        QVERIFY2(r.width() >= 300 && r.width() <= 400 && r.height() >= 340
                     && r.height() <= 460,
                 qPrintable(QStringLiteral("the expanded reaction grid is %1, "
                                           "not compact (about 360x420)")
                                .arg(rectText(r))));
        problem = placementProblem(r, size, anchor);
        QVERIFY2(problem.isEmpty(), qPrintable(problem));

        auto *grip = s.picker->findChild<QQuickItem *>(
            QStringLiteral("popupResizeGrip"));
        QVERIFY(grip != nullptr);
        QTRY_VERIFY(grip->isVisible());
        QCOMPARE(grip->width(), grip->height());
        const QPointF g = sceneRect(grip).center();
        double nearest = 1e9;
        for (const QPointF &c : { r.topLeft(), r.topRight(), r.bottomLeft(),
                                  r.bottomRight() })
            nearest = std::min(nearest, QLineF(g, c).length());
        QVERIFY2(nearest <= grip->width(),
                 qPrintable(QStringLiteral("the grip %1 is %2 px from the "
                                           "nearest corner of the panel %3")
                                .arg(rectText(sceneRect(grip))).arg(nearest)
                                .arg(rectText(r))));
    }

    void theGridHasNoSparseGapsAtAnySize_data()
    {
        QTest::addColumn<QSize>("pickerSize");
        QTest::newRow("compact") << QSize(0, 0);
        QTest::newRow("dragged large") << QSize(1000, 700);
    }

    void theGridHasNoSparseGapsAtAnySize()
    {
        QFETCH(QSize, pickerSize);
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        const QStringList recents = {
            QString::fromUtf8("\xF0\x9F\x91\x80"), QString::fromUtf8("\xF0\x9F\x91\x8D"),
            QString::fromUtf8("\xF0\x9F\x99\x8F"), QString::fromUtf8("\xF0\x9F\x98\x85"),
            QString::fromUtf8("\xF0\x9F\x98\x84"), QString::fromUtf8("\xF0\x9F\x91\x8C"),
            QString::fromUtf8("\xF0\x9F\x98\x9C"), QString::fromUtf8("\xF0\x9F\x92\xAF"),
            QString::fromUtf8("\xF0\x9F\x8F\x93"), QString::fromUtf8("\xE2\x9C\x8B"),
            QString::fromUtf8("\xF0\x9F\x98\x83"), QString::fromUtf8("\xF0\x9F\xA4\xA3"),
        };
        QVERIFY2(s.controller.emojiCatalog()->catalogueCount() > 0,
                 "the emoji catalogue did not load");
        for (const QString &e : recents)
            s.controller.emojiCatalog()->recordUse(e);
        QVERIFY2(s.controller.emojiCatalog()->recentEmoji().size()
                     == recents.size(),
                 qPrintable(QStringLiteral("%1 of %2 recents recorded")
                                .arg(s.controller.emojiCatalog()
                                         ->recentEmoji().size())
                                .arg(recents.size())));
        s.controller.emojiCatalog()->setCategory(QStringLiteral("Recently Used"));

        QQuickItem *row = rowNear(s, 0.3, nullptr);
        QVERIFY(row != nullptr);
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        if (pickerSize.width() > 0)
            QVERIFY(QMetaObject::invokeMethod(
                s.picker, "resizeTo",
                Q_ARG(QVariant, QVariant(double(pickerSize.width()))),
                Q_ARG(QVariant, QVariant(double(pickerSize.height())))));
        QCoreApplication::processEvents();

        auto *content =
            s.picker->property("contentItem").value<QQuickItem *>();
        QVERIFY(content != nullptr);
        QQuickItem *grid = findByClass(content, "QQuickGridView");
        QVERIFY2(grid != nullptr, "the picker has no grid");
        QTRY_VERIFY(grid->width() > 0);
        QTRY_COMPARE(grid->property("count").toInt(), recents.size());

        const double cellWidth = grid->property("cellWidth").toDouble();
        const double cellHeight = grid->property("cellHeight").toDouble();
        QVERIFY(cellWidth > 0 && cellHeight > 0);
        const int columns = int(grid->width() / cellWidth);
        QVERIFY2(cellWidth <= cellHeight * 1.34,
                 qPrintable(QStringLiteral("a %1 px wide grid lays out %2 "
                                           "columns of %3x%4 px cells")
                                .arg(grid->width()).arg(columns)
                                .arg(cellWidth).arg(cellHeight)));
        QVERIFY2(grid->width() - columns * cellWidth < cellWidth,
                 qPrintable(QStringLiteral("%1 columns of %2 px leave %3 px "
                                           "unused in a %4 px grid")
                                .arg(columns).arg(cellWidth)
                                .arg(grid->width() - columns * cellWidth)
                                .arg(grid->width())));
    }

    void draggingTheGripResizesWithoutScrollingTheTimeline_data()
    {
        QTest::addColumn<int>("offset");
        QTest::addColumn<int>("direction");
        QTest::newRow("on the arc, shrink") << 8 << 1;
        QTest::newRow("on the arc, grow") << 8 << -1;
        QTest::newRow("on the corner, shrink") << 1 << 1;
        QTest::newRow("3px outside the corner, shrink") << -3 << 1;
        QTest::newRow("3px outside the corner, grow") << -3 << -1;
    }

    void draggingTheGripResizesWithoutScrollingTheTimeline()
    {
        QFETCH(int, offset);
        QFETCH(int, direction);
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        QQuickItem *row = rowNear(s, 0.2, nullptr);
        QVERIFY(row != nullptr);

        double minY = 0, maxY = 0;
        {
            QVariant a, b;
            QVERIFY(QMetaObject::invokeMethod(s.timeline, "wheelMinY",
                                              Q_RETURN_ARG(QVariant, a)));
            QVERIFY(QMetaObject::invokeMethod(s.timeline, "wheelMaxY",
                                              Q_RETURN_ARG(QVariant, b)));
            minY = a.toDouble();
            maxY = b.toDouble();
        }
        QVERIFY2(maxY - minY > 600, "the fixture room cannot scroll");
        s.timeline->setProperty("stickToBottom", false);
        s.timeline->setProperty("contentY", (minY + maxY) / 2);
        QTest::qWait(350);
        row = rowNear(s, 0.2, nullptr);
        QVERIFY(row != nullptr);
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        QTest::qWait(50);
        const double contentYBefore =
            s.timeline->property("contentY").toDouble();

        auto *grip = s.picker->findChild<QQuickItem *>(
            QStringLiteral("popupResizeGrip"));
        QVERIFY(grip != nullptr);
        QTRY_VERIFY(grip->isVisible() && grip->width() > 0);
        QPointF gripAt;
        QVERIFY(testsupport::settledScenePoint(&s.window, grip, &gripAt));
        QQuickItem *panel = panelOf(s.picker);
        QVERIFY(panel != nullptr);
        const QRectF before = sceneRect(panel);

        const QPointF gripCentre = sceneRect(grip).center();
        const bool left = gripCentre.x() < before.center().x();
        const bool top = gripCentre.y() < before.center().y();
        const QPointF corner(left ? before.left() : before.right(),
                             top ? before.top() : before.bottom());
        const QPointF inward(left ? 1 : -1, top ? 1 : -1);
        const QPoint start = (corner + inward * offset).toPoint();
        const QPointF travel = inward * (direction > 0 ? 30.0 : -48.0);

        QTest::mousePress(&s.window, Qt::LeftButton, Qt::NoModifier, start);
        for (int step = 1; step <= 8; ++step) {
            QTest::mouseMove(&s.window,
                             (QPointF(start) + travel * (step / 8.0)).toPoint());
            QCoreApplication::processEvents();
        }
        const QPoint end = (QPointF(start) + travel).toPoint();
        QTest::mouseRelease(&s.window, Qt::LeftButton, Qt::NoModifier, end);
        QTest::qWait(300);

        const double contentYAfter =
            s.timeline->property("contentY").toDouble();
        QVERIFY2(std::abs(contentYAfter - contentYBefore) < 0.5,
                 qPrintable(QStringLiteral("the timeline under the picker "
                                           "scrolled from %1 to %2 while the "
                                           "resize grip was dragged")
                                .arg(contentYBefore).arg(contentYAfter)));
        QVERIFY(!s.timeline->property("moving").toBool());
        QVERIFY2(s.picker->property("opened").toBool(),
                 "the press meant for the resize grip dismissed the picker");

        const QRectF after = sceneRect(panel);
        const QPointF cornerAfter(left ? after.left() : after.right(),
                                  top ? after.top() : after.bottom());
        const QPointF expected = corner + travel;
        QVERIFY2(std::abs(cornerAfter.x() - expected.x()) <= 4
                     && std::abs(cornerAfter.y() - expected.y()) <= 4,
                 qPrintable(QStringLiteral("the grabbed corner went from "
                                           "(%1,%2) to (%3,%4), the pointer "
                                           "travelled to (%5,%6): %7 -> %8")
                                .arg(corner.x()).arg(corner.y())
                                .arg(cornerAfter.x()).arg(cornerAfter.y())
                                .arg(expected.x()).arg(expected.y())
                                .arg(rectText(before), rectText(after))));
        const QPointF far(left ? before.right() : before.left(),
                          top ? before.bottom() : before.top());
        const QPointF farAfter(left ? after.right() : after.left(),
                               top ? after.bottom() : after.top());
        QVERIFY2(std::abs(far.x() - farAfter.x()) <= 1
                     && std::abs(far.y() - farAfter.y()) <= 1,
                 qPrintable(QStringLiteral("the pinned corner moved: %1 -> %2")
                                .arg(rectText(before), rectText(after))));
    }

    void reactionAndComposerSizesArePersistedSeparately()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        s.controller.settings()->setPickerShare(QStringLiteral("picker"), 600,
                                                700);
        QQuickItem *row = rowNear(s, 0.2, nullptr);
        QVERIFY(row != nullptr);
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        QQuickItem *panel = panelOf(s.picker);
        QVERIFY(panel != nullptr);
        auto *grip = s.picker->findChild<QQuickItem *>(
            QStringLiteral("popupResizeGrip"));
        QVERIFY(grip != nullptr);
        QTRY_VERIFY(grip->isVisible());
        QPointF gripAt;
        QVERIFY(testsupport::settledScenePoint(&s.window, grip, &gripAt));

        const QRectF before = sceneRect(panel);
        const QPointF gripCentre = sceneRect(grip).center();
        const bool left = gripCentre.x() < before.center().x();
        const bool top = gripCentre.y() < before.center().y();
        const QPointF outward(left ? -1 : 1, top ? -1 : 1);
        const QPoint start = gripCentre.toPoint();
        QTest::mousePress(&s.window, Qt::LeftButton, Qt::NoModifier, start);
        for (int step = 1; step <= 8; ++step) {
            QTest::mouseMove(&s.window,
                             (QPointF(start) + outward * (6.0 * step)).toPoint());
            QCoreApplication::processEvents();
        }
        QTest::mouseRelease(&s.window, Qt::LeftButton, Qt::NoModifier,
                            (QPointF(start) + outward * 48.0).toPoint());
        QCoreApplication::processEvents();
        const QSizeF dragged = sceneRect(panel).size();
        QVERIFY2(dragged.width() > before.width() + 20,
                 qPrintable(QStringLiteral("the drag did not resize: %1 -> %2")
                                .arg(before.width()).arg(dragged.width())));

        QVERIFY(s.controller.settings()->pickerWidthShare(
                    QStringLiteral("reaction")) > 0);
        QCOMPARE(s.controller.settings()->pickerWidthShare(
                     QStringLiteral("picker")), 600);
        QCOMPARE(s.controller.settings()->pickerHeightShare(
                     QStringLiteral("picker")), 700);

        QVERIFY(QMetaObject::invokeMethod(s.picker, "close"));
        QTRY_VERIFY(!s.picker->property("visible").toBool());
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        panel = panelOf(s.picker);
        QTRY_VERIFY(std::abs(sceneRect(panel).width() - dragged.width()) <= 2);
        QVERIFY(std::abs(sceneRect(panel).height() - dragged.height()) <= 2);
    }

    void bothReactionViewsUseSharedBindings()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        auto *shortcuts = s.controller.shortcuts();
        const auto restore = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("dialog.activate"));
            shortcuts->resetToDefault(QStringLiteral("dialog.close"));
            shortcuts->resetToDefault(QStringLiteral("dialog.submit"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.activate"),
                                      QStringLiteral("Ctrl+Shift+Return")), QString());
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                      QStringLiteral("Ctrl+Return")), QString());
        constexpr auto activate = Qt::ControlModifier | Qt::ShiftModifier;
        QQuickItem *row = rowNear(s, 0.3, nullptr);
        QVERIFY(row);
        s.timeline->forceActiveFocus();
        QVERIFY(openFromRow(s, row));
        auto *quick = s.picker->findChild<QQuickItem *>(QStringLiteral("reactionQuickBar"));
        QVERIFY(quick);
        QTRY_VERIFY(quick->hasActiveFocus());
        QSignalSpy chosen(s.picker, SIGNAL(emojiChosen(QString)));
        QVERIFY(chosen.isValid());
        const QStringList emojis = quick->property("quickEmoji").toStringList();
        QVERIFY(emojis.size() > 1);
        QVERIFY(!quick->property("keyboardActive").toBool());
        QTest::keyClick(&s.window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(chosen.isEmpty());
        QVERIFY(s.picker->property("opened").toBool());
        QVERIFY(!quick->property("keyboardActive").toBool());
        QTest::keyClick(&s.window, Qt::Key_Return, activate);
        QVERIFY(chosen.isEmpty());
        QVERIFY(s.picker->property("opened").toBool());
        QVERIFY(quick->property("keyboardActive").toBool());
        QTest::keyClick(&s.window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(quick->property("focusIndex").toInt(), 1);
        QTest::keyClick(&s.window, Qt::Key_Return, activate);
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), emojis.at(1));
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        s.timeline->forceActiveFocus();
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        auto *grid = s.picker->findChild<QQuickItem *>(QStringLiteral("emojiGrid"));
        auto *search = s.picker->findChild<QQuickItem *>(QStringLiteral("emojiSearch"));
        QVERIFY(grid && search);
        QTRY_VERIFY(search->hasActiveFocus());
        for (const char c : { 's', 'm', 'i' })
            QTest::keyClick(&s.window, c);
        QTRY_COMPARE(s.controller.emojiCatalog()->searchText(), QStringLiteral("smi"));
        QVERIFY(grid->property("count").toInt() > 1);
        QTest::keyClick(&s.window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(chosen.isEmpty());
        QVERIFY(search->hasActiveFocus());
        QTest::keyClick(&s.window, Qt::Key_J, Qt::ControlModifier);
        QTRY_VERIFY(grid->hasActiveFocus());
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        QTest::keyClick(&s.window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        QTest::keyClick(&s.window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(search->hasActiveFocus());
        QCOMPARE(search->property("text").toString(), QStringLiteral("smi"));
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.close"),
                                      QStringLiteral("Ctrl+Backspace")), QString());
        QTest::keyClick(&s.window, Qt::Key_Backspace, Qt::ControlModifier);
        QVERIFY(s.picker->property("opened").toBool());
        QCOMPARE(search->property("text").toString(), QString());
        QCOMPARE(shortcuts->resetToDefault(QStringLiteral("dialog.close")), QString());
        for (const char c : { 's', 'm', 'i' })
            QTest::keyClick(&s.window, c);
        QTRY_COMPARE(s.controller.emojiCatalog()->searchText(), QStringLiteral("smi"));
        QTest::keyClick(&s.window, Qt::Key_J, Qt::ControlModifier);
        QTest::keyClick(&s.window, Qt::Key_J, Qt::ControlModifier);
        auto *cell = grid->property("currentItem").value<QQuickItem *>();
        QVERIFY(cell);
        const QString glyph = cell->property("emoji").toString();
        QVERIFY(!glyph.isEmpty());
        QTest::keyClick(&s.window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(chosen.isEmpty());
        QVERIFY(grid->hasActiveFocus());
        QTest::keyClick(&s.window, Qt::Key_Return, activate);
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), glyph);
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        s.timeline->forceActiveFocus();
        QVERIFY(openFromRow(s, row));
        QTRY_VERIFY(quick->hasActiveFocus());
        QTest::keyClick(&s.window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!s.picker->property("visible").toBool());
        QTRY_VERIFY(s.timeline->hasActiveFocus());
        QVERIFY(chosen.isEmpty());
    }

    void sharedDismissClosesTheTonePopupBeforeTheReactionPicker()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        auto *shortcuts = s.controller.shortcuts();
        const auto restore = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("dialog.close"));
            shortcuts->resetToDefault(QStringLiteral("dialog.submit"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.close"),
                                      QStringLiteral("Ctrl+Return")), QString());
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                      QStringLiteral("Ctrl+Shift+Return")), QString());
        QSignalSpy chosen(s.picker, SIGNAL(emojiChosen(QString)));
        QVERIFY(chosen.isValid());
        auto *row = rowNear(s, 0.3, nullptr);
        QVERIFY(row);
        s.timeline->forceActiveFocus();
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        auto *search = s.picker->findChild<QQuickItem *>(QStringLiteral("emojiSearch"));
        auto *grid = s.picker->findChild<QQuickItem *>(QStringLiteral("emojiGrid"));
        auto *tones = s.picker->findChild<QObject *>(QStringLiteral("emojiTonePopup"));
        QVERIFY(search && grid && tones);
        QTRY_VERIFY(search->hasActiveFocus());
        for (const char c : { 't', 'h', 'u', 'm', 'b', 's' })
            QTest::keyClick(&s.window, c);
        QTRY_COMPARE(s.controller.emojiCatalog()->searchText(), QStringLiteral("thumbs"));
        QTest::keyClick(&s.window, Qt::Key_J, Qt::ControlModifier);
        QTRY_VERIFY(grid->hasActiveFocus());
        auto *cell = grid->property("currentItem").value<QQuickItem *>();
        QVERIFY(cell && cell->property("hasSkinTones").toBool());
        QTest::keyClick(&s.window, Qt::Key_V, Qt::AltModifier);
        QTRY_VERIFY(tones->property("opened").toBool());
        QTest::keyClick(&s.window, Qt::Key_Return, Qt::ControlModifier | Qt::ShiftModifier);
        QVERIFY(chosen.isEmpty());
        QVERIFY(tones->property("opened").toBool());
        QTest::keyClick(&s.window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(chosen.isEmpty());
        QTRY_VERIFY(!tones->property("visible").toBool());
        QVERIFY(s.picker->property("opened").toBool());
        QTRY_VERIFY(grid->hasActiveFocus());
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Return, Qt::ControlModifier, QString(), true);
        QCoreApplication::sendEvent(&s.window, &repeat);
        QVERIFY(s.picker->property("opened").toBool());
        QTest::keyClick(&s.window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!s.picker->property("visible").toBool());
        QTRY_VERIFY(s.timeline->hasActiveFocus());
        QVERIFY(chosen.isEmpty());
    }

    void theQuickBarIsKeyboardOperable()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        QQuickItem *row = rowNear(s, 0.3, nullptr);
        QVERIFY(row != nullptr);
        QVERIFY(openFromRow(s, row));
        QSignalSpy chosen(s.picker, SIGNAL(emojiChosen(QString)));
        auto *quickBar = s.picker->findChild<QQuickItem *>(
            QStringLiteral("reactionQuickBar"));
        QVERIFY(quickBar != nullptr);
        QTRY_COMPARE(s.window.activeFocusItem(), quickBar);
        const QStringList quick =
            quickBar->property("quickEmoji").toStringList();
        QVERIFY(quick.size() >= 6);

        QTest::keyClick(&s.window, Qt::Key_Right);
        QTest::keyClick(&s.window, Qt::Key_Right);
        QTest::keyClick(&s.window, Qt::Key_Left);
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.size(), 1);
        QCOMPARE(chosen.at(0).at(0).toString(), quick.at(1));
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        QVERIFY(openFromRow(s, row));
        QVERIFY(!s.picker->property("expanded").toBool());
        QTRY_COMPARE(s.window.activeFocusItem(), quickBar);
        for (const char c : { 's', 'm', 'i' })
            QTest::keyClick(&s.window, c);
        QTRY_VERIFY(s.picker->property("expanded").toBool());
        QTRY_COMPARE(s.controller.emojiCatalog()->searchText(),
                     QStringLiteral("smi"));
        QVERIFY(s.controller.emojiCatalog()->rowCount() > 0);
        QTest::keyClick(&s.window, Qt::Key_Down);
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.size(), 2);
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        QVERIFY(openFromRow(s, row));
        QTRY_COMPARE(s.window.activeFocusItem(), quickBar);
        QTest::keyClick(&s.window, Qt::Key_Escape);
        QTRY_VERIFY(!s.picker->property("visible").toBool());
        QCOMPARE(chosen.size(), 2);
    }

    void textReactionEntryAndEnterPolicy()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        QQuickItem *row = rowNear(s, 0.3, nullptr);
        QVERIFY(row != nullptr);
        QSignalSpy chosen(s.picker, SIGNAL(emojiChosen(QString)));
        QVERIFY(chosen.isValid());

        // Matching search offers the text reaction button, while Enter still picks the first emoji.
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        auto *search = s.picker->findChild<QQuickItem *>(QStringLiteral("emojiSearch"));
        auto *btn = s.picker->findChild<QQuickItem *>(QStringLiteral("textReactionButton"));
        auto *label = s.picker->findChild<QQuickItem *>(QStringLiteral("textReactionLabel"));
        auto *retHint = s.picker->findChild<QQuickItem *>(QStringLiteral("textReactionReturnHint"));
        QVERIFY(search && btn && label && retHint);
        QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
        QTRY_VERIFY(search->hasActiveFocus());
        QVERIFY(!btn->isVisible());
        for (const char c : { 's', 'm', 'i' })
            QTest::keyClick(&s.window, c);
        QVERIFY(!retHint->isVisible());
        QTRY_COMPARE(s.controller.emojiCatalog()->searchText(), QStringLiteral("smi"));
        QVERIFY(btn->isVisible());
        QVERIFY(!retHint->isVisible());
        QVERIFY(label->property("text").toString().contains(QStringLiteral("smi")));
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.count(), 1);
        const QString pickedEmoji = chosen.takeFirst().at(0).toString();
        QVERIFY2(pickedEmoji != QLatin1String("smi") && s.controller.emojiCatalog()->contains(pickedEmoji),
                 qPrintable(pickedEmoji));
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        // Clicking the text reaction button sends the typed text even when emoji matched.
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        QTRY_VERIFY(search->hasActiveFocus());
        for (const char c : { 's', 'm', 'i' })
            QTest::keyClick(&s.window, c);
        QTRY_VERIFY(btn->isVisible());
        QMetaObject::invokeMethod(btn, "clicked");
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), QStringLiteral("smi"));
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        // No emoji match: Return hint appears, Down reaches the button, and Enter picks it.
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        QTRY_VERIFY(search->hasActiveFocus());
        for (const char c : { 'q', 'z', 'x', 'j' })
            QTest::keyClick(&s.window, c);
        QTRY_COMPARE(s.controller.emojiCatalog()->searchText(), QStringLiteral("qzxj"));
        QTRY_VERIFY(btn->isVisible() && retHint->isVisible());
        QTest::keyClick(&s.window, Qt::Key_Down);
        QTRY_VERIFY(btn->hasActiveFocus());
        search->forceActiveFocus();
        search->setProperty("text", QStringLiteral("  <b>LGTM</b>  "));
        QTRY_VERIFY(btn->isVisible());
        QCOMPARE(s.picker->property("textReactionCandidate").toString(),
                 QStringLiteral("<b>LGTM</b>"));
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), QStringLiteral("<b>LGTM</b>"));
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        // Whitespace-only and control characters are refused; >64 chars are capped.
        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        QTRY_VERIFY(search->hasActiveFocus());
        search->setProperty("text", QStringLiteral("   "));
        QCoreApplication::processEvents();
        QVERIFY(!btn->isVisible());
        QTest::keyClick(&s.window, Qt::Key_Return);
        QVERIFY(chosen.isEmpty());
        QVERIFY(s.picker->property("opened").toBool());

        search->setProperty("text", QStringLiteral("bad") + QChar(0x0007) + QStringLiteral("bell"));
        QCoreApplication::processEvents();
        QVERIFY(!btn->isVisible());
        QTest::keyClick(&s.window, Qt::Key_Return);
        QVERIFY(chosen.isEmpty());

        search->setProperty("text", QString(80, QLatin1Char('z')));
        QTRY_VERIFY(btn->isVisible());
        QCOMPARE(s.picker->property("textReactionCandidate").toString(),
                 QString(64, QLatin1Char('z')));
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), QString(64, QLatin1Char('z')));
    }

    void customEmojiAndStickerTabsSendMxcReactions()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768), true));
        const QString roomId = s.controller.currentRoomId();
        const QString emojiUrl = QStringLiteral("mxc://mock.local/blobcat");
        const QString stickerUrl = QStringLiteral("mxc://mock.local/partycat");
        auto makeImage = [](const QString &code, const QString &url,
                            bool isSticker, bool isEmoticon, const QString &body) {
            return QVariantMap{
                { QStringLiteral("shortcode"), code },
                { QStringLiteral("url"), url },
                { QStringLiteral("body"), body },
                { QStringLiteral("mimetype"), QStringLiteral("image/png") },
                { QStringLiteral("width"), 128 },
                { QStringLiteral("height"), 128 },
                { QStringLiteral("size"), qlonglong(1024) },
                { QStringLiteral("isSticker"), isSticker },
                { QStringLiteral("isEmoticon"), isEmoticon },
            };
        };
        const QVariantList packs{
            QVariantMap{
                { QStringLiteral("id"), QStringLiteral("user") },
                { QStringLiteral("displayName"), QStringLiteral("My Pack") },
                { QStringLiteral("source"), QStringLiteral("user") },
                { QStringLiteral("images"), QVariantList{
                    makeImage(QStringLiteral("blobcat"), emojiUrl, false, true, QStringLiteral("Blob cat")),
                    makeImage(QStringLiteral("partycat"), stickerUrl, true, false, QStringLiteral("Party cat")),
                } },
            },
        };
        s.controller.stickers()->applySnapshotForTest(roomId, false, packs);

        QQuickItem *row = rowNear(s, 0.3, nullptr);
        QVERIFY(row != nullptr);
        QSignalSpy chosen(s.picker, SIGNAL(emojiChosen(QString)));
        QVERIFY(chosen.isValid());

        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        QQuickItem *customTab = nullptr;
        QQuickItem *stickerTab = nullptr;
        auto *customGrid = s.picker->findChild<QQuickItem *>(QStringLiteral("customEmojiGrid"));
        auto *stickerGrid = s.picker->findChild<QQuickItem *>(QStringLiteral("stickerReactionGrid"));
        auto *search = s.picker->findChild<QQuickItem *>(QStringLiteral("emojiSearch"));
        QVERIFY(customGrid && stickerGrid && search);
        QTRY_VERIFY((customTab = pickerItem(s.picker, QStringLiteral("emojiPickerTabs_custom"))) != nullptr
                    && customTab->isVisible());
        QTRY_VERIFY((stickerTab = pickerItem(s.picker, QStringLiteral("emojiPickerTabs_stickers"))) != nullptr
                    && stickerTab->isVisible());

        QMetaObject::invokeMethod(customTab, "clicked");
        QTRY_VERIFY(customGrid->isVisible());
        QTRY_COMPARE(customGrid->property("count").toInt(), 1);
        QPointer<QQuickItem> customCell;
        QTRY_VERIFY((customCell = customGrid->property("currentItem").value<QQuickItem *>()) != nullptr
                    && customCell->isVisible());
        QPointF customPt;
        QVERIFY(testsupport::settledScenePoint(&s.window, customCell.data(), &customPt));
        QTest::mouseClick(&s.window, Qt::RightButton, Qt::NoModifier, customPt.toPoint());
        QTRY_VERIFY(s.controller.stickers()->isFavourite(emojiUrl));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QQuickItem *nextCell = nullptr;
        QTRY_VERIFY((nextCell = customGrid->property("currentItem").value<QQuickItem *>()) != nullptr
                    && nextCell != customCell.data() && nextCell->isVisible());
        QVERIFY(testsupport::settledScenePoint(&s.window, nextCell, &customPt));
        QTest::mouseClick(&s.window, Qt::RightButton, Qt::NoModifier, customPt.toPoint());
        QTRY_VERIFY(!s.controller.stickers()->isFavourite(emojiUrl));
        search->forceActiveFocus();
        search->setProperty("text", QStringLiteral("blob"));
        QCoreApplication::processEvents();
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), emojiUrl);
        QTRY_VERIFY(!s.picker->property("visible").toBool());

        QVERIFY(openFromRow(s, row));
        expand(s.picker);
        stickerTab = nullptr;
        QTRY_VERIFY((stickerTab = pickerItem(s.picker, QStringLiteral("emojiPickerTabs_stickers"))) != nullptr
                    && stickerTab->isVisible());
        QMetaObject::invokeMethod(stickerTab, "clicked");
        QTRY_VERIFY(stickerGrid->isVisible());
        QTRY_COMPARE(stickerGrid->property("count").toInt(), 1);
        search->forceActiveFocus();
        search->setProperty("text", QStringLiteral("party"));
        QCoreApplication::processEvents();
        QTest::keyClick(&s.window, Qt::Key_Return);
        QTRY_COMPARE(chosen.count(), 1);
        QCOMPARE(chosen.takeFirst().at(0).toString(), stickerUrl);
    }

    void clickingTextReactionChipJoinsOthersAndTogglesOwnOff()
    {
        Scene s;
        QVERIFY(buildScene(s, QSize(1366, 768)));
        auto *mock = s.controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString roomId = s.controller.currentRoomId();
        QList<TimelineEvent> events = textFixture(roomId, 5);
        Reaction theirs;
        theirs.key = QStringLiteral("agreed!");
        theirs.count = 1;
        theirs.byMe = false;
        theirs.senders = { QStringLiteral("@bob:mock.local") };
        Reaction mine;
        mine.key = QStringLiteral("ship it");
        mine.count = 1;
        mine.byMe = true;
        mine.myEventId = QStringLiteral("$my-rx");
        mine.senders = { QStringLiteral("@alice:mock.local") };
        events.last().reactions = { theirs, mine };
        const QString targetId = events.last().eventId;
        mock->resetTimelineForTest(roomId, events, 0);
        QTRY_VERIFY(s.timeline->property("presentationReady").toBool());

        auto findChipFor = [&](const QString &key) -> QQuickItem * {
            const auto chips =
                itemsNamed(s.timeline, QStringLiteral("reactionChip"));
            for (QQuickItem *chip : chips) {
                if (!chip->isVisible())
                    continue;
                auto *txt = chip->findChild<QQuickItem *>(
                    QStringLiteral("reactionText"));
                if (txt && txt->isVisible()
                    && txt->property("text").toString() == key)
                    return chip;
            }
            return nullptr;
        };

        auto reactionByKey = [&](const QString &key) -> std::optional<Reaction> {
            for (const TimelineEvent &ev : mock->timeline(roomId)) {
                if (ev.eventId != targetId)
                    continue;
                for (const Reaction &r : ev.reactions) {
                    if (r.key == key)
                        return r;
                }
            }
            return std::nullopt;
        };

        QQuickItem *theirsChip = nullptr;
        QPointer<QQuickItem> oldMineChip;
        QTRY_VERIFY((theirsChip = findChipFor(QStringLiteral("agreed!"))) != nullptr);
        QTRY_VERIFY((oldMineChip = findChipFor(QStringLiteral("ship it"))) != nullptr);

        QPointF theirsPt;
        QVERIFY(testsupport::settledScenePoint(&s.window, theirsChip, &theirsPt));
        QTest::mouseClick(&s.window, Qt::LeftButton, Qt::NoModifier, theirsPt.toPoint());
        QTRY_VERIFY(reactionByKey(QStringLiteral("agreed!")).has_value()
                    && reactionByKey(QStringLiteral("agreed!"))->byMe
                    && reactionByKey(QStringLiteral("agreed!"))->count == 2);

        // First click rebuilds shownReactions and replaces the Repeater delegates.
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QQuickItem *mineChip = nullptr;
        QTRY_VERIFY((mineChip = findChipFor(QStringLiteral("ship it"))) != nullptr
                    && mineChip != oldMineChip.data());
        QPointF minePt;
        QVERIFY(testsupport::settledScenePoint(&s.window, mineChip, &minePt));
        QTest::mouseClick(&s.window, Qt::LeftButton, Qt::NoModifier, minePt.toPoint());
        QTRY_VERIFY(!reactionByKey(QStringLiteral("ship it")).has_value());
    }
};

int main(int argc, char *argv[])
{
    QTemporaryDir configHome;
    if (!configHome.isValid())
        return 1;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());
    QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(
        QStringLiteral("reaction-picker-qml-test"));
    ReactionPickerQmlTest testObject;
    return QTest::qExec(&testObject, argc, argv);
}

#include "ReactionPickerQmlTest.moc"
