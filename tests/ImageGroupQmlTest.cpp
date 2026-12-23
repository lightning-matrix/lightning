#include <QtTest/QtTest>

#include <QFile>
#include <QJSEngine>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimeZone>

#include <algorithm>
#include <memory>

#include "app/AppController.h"
#include "app/ForwardController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "media/MediaBridge.h"
#include "media/MediaImageProvider.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "support/SettledClick.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
const QString kRoom = QStringLiteral("!general:mock.local");

TimelineEvent makeText(const QString &id, const QDateTime &at)
{
    TimelineEvent e;
    e.eventId = id;
    e.sender = QStringLiteral("@bob:mock.local");
    e.senderDisplayName = QStringLiteral("Bob");
    e.body = QStringLiteral("message %1").arg(id);
    e.type = TimelineEvent::TextMessage;
    e.status = TimelineEvent::Sent;
    e.timestamp = at;
    return e;
}

TimelineEvent makePicture(const QString &id, const QDateTime &at)
{
    TimelineEvent e = makeText(id, at);
    e.type = TimelineEvent::Image;
    e.sender = QStringLiteral("@carol:mock.local");
    e.senderDisplayName = QStringLiteral("Carol");
    e.body = id.mid(1) + QStringLiteral(".jpg");
    e.mediaFilename = e.body;
    e.mediaMimetype = QStringLiteral("image/jpeg");
    e.mediaKey = id;
    e.mediaSourceAvailable = true;
    e.mediaWidth = 1600;
    e.mediaHeight = 1200;
    return e;
}
}

class ImageGroupQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Delegate {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        QObject *view = nullptr;
        QQuickItem *root = nullptr;
        QStringList warnings;
    };
    struct Pane {
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQuickItem *timeline = nullptr;
        MockMatrixClient *mock = nullptr;
    };

    static QVariantMap baseFixture(AppController &controller)
    {
        QVariantMap f;
        const auto roles = controller.timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            f.insert(QString::fromUtf8(it.value()), QVariant{});
        for (const char *off : { "isVirtual", "isStateActivity", "isOwn", "redacted", "edited",
                                 "isEncrypted", "isDecrypted", "undecryptable", "isFile",
                                 "isVideo", "isAudio", "isSticker", "mediaIsVoice",
                                 "mediaThumbAvailable", "isThreadRoot", "mentionsMe",
                                 "mentionsRoom", "isLocalEcho" })
            f.insert(QString::fromLatin1(off), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("reactions"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), true);
        f.insert(QStringLiteral("eventId"), QStringLiteral("$p0"));
        f.insert(QStringLiteral("itemId"), QStringLiteral("item-p0"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@fixture:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Fixture"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("F"));
        f.insert(QStringLiteral("body"), QStringLiteral("p0.jpg"));
        f.insert(QStringLiteral("eventType"), 0);
        f.insert(QStringLiteral("status"), 0);
        f.insert(QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc());
        f.insert(QStringLiteral("errorKind"), QString{});
        f.insert(QStringLiteral("replyToEventId"), QString{});
        f.insert(QStringLiteral("isImage"), true);
        f.insert(QStringLiteral("mediaDurationMs"), 0);
        f.insert(QStringLiteral("mediaWidth"), 1600);
        f.insert(QStringLiteral("mediaHeight"), 1200);
        f.insert(QStringLiteral("mediaSize"), 0);
        f.insert(QStringLiteral("mediaSourceAvailable"), true);
        f.insert(QStringLiteral("mediaKey"), QStringLiteral("$p0"));
        f.insert(QStringLiteral("mediaFilename"), QStringLiteral("p0.jpg"));
        f.insert(QStringLiteral("mediaMimetype"), QStringLiteral("image/jpeg"));
        f.insert(QStringLiteral("mediaUrl"), QUrl{});
        f.insert(QStringLiteral("mediaThumbUrl"), QUrl{});
        return f;
    }

    static QVariantMap picture(const QString &id, int width = 1600, int height = 1200)
    {
        return {
            { QStringLiteral("eventId"), id },
            { QStringLiteral("stableId"), QStringLiteral("item-") + id.mid(1) },
            { QStringLiteral("mediaKey"), id },
            { QStringLiteral("kind"), QStringLiteral("image") },
            { QStringLiteral("filename"), id.mid(1) + QStringLiteral(".jpg") },
            { QStringLiteral("mimetype"), QStringLiteral("image/jpeg") },
            { QStringLiteral("width"), width },
            { QStringLiteral("height"), height },
            { QStringLiteral("size"), 1024 },
            { QStringLiteral("sourceAvailable"), true },
            { QStringLiteral("thumbAvailable"), false },
            { QStringLiteral("mediaUrl"), QUrl{} },
            { QStringLiteral("mediaThumbUrl"), QUrl{} },
        };
    }

    static QVariantList pictures(int count)
    {
        QVariantList out;
        for (int i = 0; i < count; ++i)
            out.append(picture(QStringLiteral("$p%1").arg(i)));
        return out;
    }

    static QVariantMap groupFixture(AppController &controller, const QVariantList &items,
                                    bool gallery)
    {
        QVariantMap f = baseFixture(controller);
        if (gallery) {
            f.insert(QStringLiteral("galleryItems"), items);
        } else {
            f.insert(QStringLiteral("imageGridIndex"), 0);
            f.insert(QStringLiteral("imageGridItems"), items);
        }
        return f;
    }

    static QQuickItem *loadRow(Delegate &out)
    {
        QSignalSpy created(out.engine.get(), &QQmlApplicationEngine::objectCreated);
        out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("MessageDelegate"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            return nullptr;
        auto *row = qobject_cast<QQuickItem *>(created.at(0).at(0).value<QObject *>());
        if (!row)
            return nullptr;
        row->setParentItem(out.window->contentItem());
        row->setWidth(760);
        row->setProperty("timelineView", QVariant::fromValue(out.view));
        QCoreApplication::processEvents();
        return row;
    }

    bool createDelegate(AppController &controller, const QVariantMap &fixture, Delegate &out)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->addImageProvider(QStringLiteral("lightning-media"),
                                     new MediaImageProvider(controller.mediaBridge()));
        connect(out.engine.get(), &QQmlEngine::warnings, this,
                [&out](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        out.warnings << e.toString();
                });
        out.engine->rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        out.engine->rootContext()->setContextProperty(QStringLiteral("model"), fixture);
        QQmlComponent component(out.engine.get());
        component.setData(R"QML(
import QtQuick
Item {
    property int openCalls: 0
    property string lastOpened: ""
    property string transientInteractionOwner: ""
    property string hoveredActionsKey: ""
    property string pinnedActionsKey: ""
    function openImage(mediaKey, httpUrl) { ++openCalls; lastOpened = mediaKey }
    function stateGroupExpanded(groupId) { return false }
}
)QML", QUrl());
        out.view = component.create();
        if (!out.view)
            return false;
        out.view->setParent(out.engine.get());
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(800, 1400);
        out.window->show();
        out.root = loadRow(out);
        return out.root != nullptr;
    }

    static void collect(QQuickItem *item, const QString &name, QList<QQuickItem *> &out)
    {
        if (!item)
            return;
        if (item->objectName() == name)
            out.append(item);
        const auto children = item->childItems();
        for (QQuickItem *child : children)
            collect(child, name, out);
    }

    static QString groupName(bool gallery)
    {
        return gallery ? QStringLiteral("messageGallery") : QStringLiteral("imageGrid");
    }

    static QQuickItem *findGroup(QQuickItem *root, bool gallery)
    {
        return root->findChild<QQuickItem *>(groupName(gallery));
    }

    static QList<QQuickItem *> tilesOf(QQuickItem *root, bool gallery = false)
    {
        QList<QQuickItem *> tiles;
        collect(findGroup(root, gallery), gallery ? QStringLiteral("messageGalleryTile")
                                                  : QStringLiteral("imageGridTile"), tiles);
        std::sort(tiles.begin(), tiles.end(), [](QQuickItem *a, QQuickItem *b) {
            return a->property("position").toInt() < b->property("position").toInt();
        });
        return tiles;
    }

    static QQuickItem *toggleOf(QQuickItem *root, bool gallery = false)
    {
        QList<QQuickItem *> found;
        collect(findGroup(root, gallery), QStringLiteral("imageGroupToggle"), found);
        return found.value(0);
    }

    static QString toggleText(QQuickItem *toggle)
    {
        QList<QQuickItem *> labels;
        collect(toggle, QStringLiteral("imageGroupToggleLabel"), labels);
        return labels.isEmpty() ? QString() : labels.first()->property("text").toString();
    }

    static QRectF rectOf(QQuickItem *tile)
    {
        return QRectF(tile->x(), tile->y(), tile->width(), tile->height());
    }

    // Empty when the tiles cover a `width` wide block completely but for the
    // gaps between them.
    static QString holeIn(const QList<QRectF> &tiles, qreal width, qreal gap)
    {
        QMap<int, QList<QRectF>> rows;
        for (const QRectF &r : tiles)
            rows[qRound(r.top())].append(r);
        qreal bottom = -gap;
        for (auto it = rows.begin(); it != rows.end(); ++it) {
            QList<QRectF> &row = it.value();
            std::sort(row.begin(), row.end(), [](const QRectF &a, const QRectF &b) {
                return a.left() < b.left();
            });
            if (row.first().top() != bottom + gap)
                return QStringLiteral("a row starts at %1 after %2")
                    .arg(row.first().top()).arg(bottom);
            qreal right = -gap;
            for (const QRectF &r : std::as_const(row)) {
                if (r.left() != right + gap || r.height() != row.first().height())
                    return QStringLiteral("a tile at %1,%2 %3x%4 after %5")
                        .arg(r.left()).arg(r.top()).arg(r.width()).arg(r.height())
                        .arg(right);
                right = r.right();
            }
            if (right != width)
                return QStringLiteral("a row ends at %1 of %2").arg(right).arg(width);
            bottom = row.first().bottom();
        }
        return {};
    }

    static QString login(AppController &controller)
    {
        QSignalSpy loggedIn(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"), QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        if (!loggedIn.wait(kSignalTimeoutMs))
            return {};
        for (int i = 0; i < 100 && controller.roomList()->rowCount() == 0; ++i)
            QTest::qWait(20);
        return controller.roomList()->rowCount() > 0 ? kRoom : QString();
    }

    // `before` messages, a group of seven pictures $g0..$g6, `after` messages.
    bool bootPane(AppController &controller, Pane &pane, int before, int after)
    {
        if (login(controller).isEmpty())
            return false;
        pane.mock = controller.findChild<MockMatrixClient *>();
        if (!pane.mock)
            return false;
        controller.setCurrentRoomId(kRoom);
        const QDateTime noon(QDate(2026, 3, 4), QTime(12, 0), QTimeZone::UTC);
        QList<TimelineEvent> events;
        for (int i = 0; i < before; ++i)
            events << makeText(QStringLiteral("$b%1").arg(i), noon.addSecs(i));
        for (int i = 0; i < 7; ++i)
            events << makePicture(QStringLiteral("$g%1").arg(i), noon.addSecs(100 + i));
        for (int i = 0; i < after; ++i)
            events << makeText(QStringLiteral("$a%1").arg(i), noon.addSecs(200 + i));
        pane.mock->resetTimelineForTest(kRoom, events, 0);

        pane.engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        QSignalSpy created(&pane.engine, &QQmlApplicationEngine::objectCreated);
        pane.engine.loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("TimelinePane"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            return false;
        pane.root = qobject_cast<QQuickItem *>(created.at(0).at(0).value<QObject *>());
        if (!pane.root)
            return false;
        pane.window.resize(900, 800);
        pane.root->setParentItem(pane.window.contentItem());
        pane.root->setSize(QSizeF(900, 800));
        pane.window.show();
        pane.timeline = pane.root->findChild<QQuickItem *>(QStringLiteral("timelineListView"));
        if (!pane.timeline)
            return false;
        for (int i = 0; i < 300; ++i) {
            if (pane.timeline->property("presentationReady").toBool()
                && pane.timeline->property("count").toInt() >= events.size()
                && !controller.pagination()->busy()) {
                QTest::qWait(400);
                return true;
            }
            QTest::qWait(10);
        }
        return false;
    }

    static QQuickItem *rowFor(const Pane &pane, const QString &id)
    {
        QVariant row;
        QMetaObject::invokeMethod(pane.timeline, "delegateForStableId",
                                  Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, id));
        return qobject_cast<QQuickItem *>(row.value<QObject *>());
    }

    static qreal topOnScreen(const Pane &pane, QQuickItem *row)
    {
        // Scene coordinates: the view itself is turned upside down.
        const QRectF view = pane.timeline->mapRectToScene(
            QRectF(0, 0, pane.timeline->width(), pane.timeline->height()));
        return row->mapToScene(QPointF(0, 0)).y() - view.top();
    }

    // Puts the row's top edge `offset` below the top of the view.
    static void scrollTo(const Pane &pane, QQuickItem *row, qreal offset)
    {
        pane.timeline->setProperty("stickToBottom", false);
        pane.timeline->setProperty("contentY", row->y() + row->height()
                                                   - pane.timeline->height() + offset);
        QMetaObject::invokeMethod(pane.timeline, "captureViewAnchor");
        QTest::qWait(300);
    }

    static qreal tileTop(const Pane &pane, int index)
    {
        return topOnScreen(pane, tilesOf(rowFor(pane, QStringLiteral("$g0"))).at(index));
    }

    // Chooses "Select messages" in the menu of a picture, as its tile does.
    static bool selectFromMenu(const Pane &pane, const QString &id)
    {
        QQuickItem *row = rowFor(pane, id);
        if (!row
            || !QMetaObject::invokeMethod(row, "openContextMenu", Q_ARG(QVariant, 100),
                                          Q_ARG(QVariant, 100), Q_ARG(QVariant, true)))
            return false;
        QObject *menu = nullptr;
        for (int i = 0; i < 100 && (!menu || !menu->property("opened").toBool()); ++i) {
            QTest::qWait(20);
            menu = row->findChild<QObject *>(QStringLiteral("messageContextMenu"));
        }
        QObject *item =
            menu ? menu->findChild<QObject *>(QStringLiteral("selectMessagesMenuItem")) : nullptr;
        if (!item || !QMetaObject::invokeMethod(item, "triggered"))
            return false;
        QMetaObject::invokeMethod(menu, "close");
        return true;
    }

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("image-group-qml-test"));
    }

    void everyLayoutCoversItsWholeBlock()
    {
        QFile file(QStringLiteral(QML_DIR "/ImageGroupLayout.js"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QString source = QString::fromUtf8(file.readAll());
        source.remove(QStringLiteral(".pragma library"));
        QJSEngine js;
        const QJSValue loaded = js.evaluate(source);
        QVERIFY2(!loaded.isError(), qPrintable(loaded.toString()));
        const qreal gap = js.evaluate(QStringLiteral("gap")).toNumber();
        int checked = 0;
        for (int count = 1; count <= 32; ++count) {
            for (int cap : { 120, 199, 200, 260, 361, 543, 900 }) {
                for (const bool open : { false, true }) {
                    for (const bool rtl : { false, true }) {
                        const QJSValue grid = js.evaluate(
                            QStringLiteral("layout(range(0, %1).map(function() {"
                                           " return { width: 1600, height: 1200 } }),"
                                           " %2, %3, %4)")
                                .arg(count).arg(open ? QStringLiteral("true")
                                                     : QStringLiteral("false"))
                                .arg(cap).arg(rtl ? QStringLiteral("true")
                                                  : QStringLiteral("false")));
                        QVERIFY2(!grid.isError(), qPrintable(grid.toString()));
                        const QJSValue tiles = grid.property(QStringLiteral("tiles"));
                        const int shown = tiles.property(QStringLiteral("length")).toInt();
                        const QString where = QStringLiteral("%1 pictures, %2 wide, open %3")
                                                  .arg(count).arg(cap).arg(open);
                        QVERIFY2(shown == (open ? count : qMin(count, 4)), qPrintable(where));
                        QList<QRectF> rects;
                        int corners = 0;
                        for (int i = 0; i < shown; ++i) {
                            const QJSValue t = tiles.property(quint32(i));
                            rects << QRectF(t.property(QStringLiteral("x")).toNumber(),
                                            t.property(QStringLiteral("y")).toNumber(),
                                            t.property(QStringLiteral("width")).toNumber(),
                                            t.property(QStringLiteral("height")).toNumber());
                            const int own = t.property(QStringLiteral("corners")).toInt();
                            QVERIFY2((corners & own) == 0, qPrintable(where));
                            corners |= own;
                        }
                        const qreal width = grid.property(QStringLiteral("width")).toNumber();
                        QVERIFY2(width <= cap, qPrintable(where));
                        QCOMPARE(corners, 15);
                        QVERIFY2(shown < 2 || (rects.at(1).left() > rects.at(0).left()) != rtl,
                                 qPrintable(where));
                        const QString hole = holeIn(rects, width, gap);
                        QVERIFY2(hole.isEmpty(), qPrintable(where + QStringLiteral(": ") + hole));
                        ++checked;
                    }
                }
            }
        }
        QCOMPARE(checked, 32 * 7 * 4);
    }

    void twoToSixPicturesTakeTheirPlaces_data()
    {
        QTest::addColumn<bool>("gallery");
        QTest::newRow("separate messages") << false;
        QTest::newRow("one message") << true;
    }

    void twoToSixPicturesTakeTheirPlaces()
    {
        QFETCH(bool, gallery);
        AppController controller(AppController::MockBackend);
        // Column and row of each tile, and the pictures the last one stands for.
        struct Expected { QList<QPoint> places; QString more; };
        const QList<Expected> expected = {
            { { { 0, 0 }, { 1, 0 } }, QString() },
            { { { 0, 0 }, { 1, 0 }, { 2, 0 } }, QString() },
            { { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } }, QString() },
            { { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } }, QStringLiteral("+1") },
            { { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } }, QStringLiteral("+2") },
        };
        for (int i = 0; i < expected.size(); ++i) {
            Delegate d;
            QVERIFY(createDelegate(controller, groupFixture(controller, pictures(i + 2), gallery),
                                   d));
            QTRY_VERIFY(findGroup(d.root, gallery));
            const auto tiles = tilesOf(d.root, gallery);
            QCOMPARE(tiles.size(), expected.at(i).places.size());
            const qreal step = tiles.first()->width() + 4;
            QVERIFY(step > 100);
            QList<QRectF> rects;
            for (int t = 0; t < tiles.size(); ++t) {
                const QPoint at = expected.at(i).places.at(t);
                QCOMPARE(rectOf(tiles.at(t)), QRectF(at.x() * step, at.y() * step,
                                                     step - 4, step - 4));
                rects << rectOf(tiles.at(t));
            }
            QQuickItem *group = findGroup(d.root, gallery);
            QCOMPARE(holeIn(rects, group->implicitWidth(), 4), QString());
            QCOMPARE(group->implicitHeight(), rects.last().bottom());
            QQuickItem *toggle = toggleOf(d.root, gallery);
            QCOMPARE(toggle != nullptr, !expected.at(i).more.isEmpty());
            if (toggle) {
                QCOMPARE(toggleText(toggle), expected.at(i).more);
                QCOMPARE(rectOf(toggle), rects.last());
            }
            QCOMPARE(d.warnings, QStringList{});
        }
    }

    void theLastTileExpandsAndShowLessCollapses_data()
    {
        twoToSixPicturesTakeTheirPlaces_data();
    }

    void theLastTileExpandsAndShowLessCollapses()
    {
        QFETCH(bool, gallery);
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, groupFixture(controller, pictures(7), gallery), d));
        QTRY_VERIFY(toggleOf(d.root, gallery));
        QCOMPARE(toggleText(toggleOf(d.root, gallery)), QStringLiteral("+3"));
        const qreal collapsed = d.root->height();
        QQuickItem *first = tilesOf(d.root, gallery).first();

        QVERIFY(testsupport::clickWhenSettled(d.window.get(), tilesOf(d.root, gallery).at(3)));
        QTRY_COMPARE(tilesOf(d.root, gallery).size(), 7);
        QCOMPARE(d.view->property("openCalls").toInt(), 0);
        QCOMPARE(tilesOf(d.root, gallery).first(), first);
        QCOMPARE(toggleText(toggleOf(d.root, gallery)), QStringLiteral("Show less"));
        QTRY_VERIFY(!d.root->property("heightSeedActive").toBool());
        QTRY_VERIFY(d.root->height() > collapsed);
        QList<QRectF> rects;
        for (QQuickItem *tile : tilesOf(d.root, gallery))
            rects << rectOf(tile);
        QQuickItem *group = findGroup(d.root, gallery);
        QCOMPARE(holeIn(rects, group->implicitWidth(), 4), QString());
        QVERIFY(toggleOf(d.root, gallery)->y() >= rects.last().bottom());
        QCOMPARE(group->implicitHeight(),
                 toggleOf(d.root, gallery)->y() + toggleOf(d.root, gallery)->height());

        QVERIFY(testsupport::clickWhenSettled(d.window.get(), tilesOf(d.root, gallery).at(3)));
        QTRY_COMPARE(d.view->property("openCalls").toInt(), 1);
        QCOMPARE(d.view->property("lastOpened").toString(), QStringLiteral("$p3"));

        QVERIFY(testsupport::clickWhenSettled(d.window.get(), toggleOf(d.root, gallery)));
        QTRY_COMPARE(tilesOf(d.root, gallery).size(), 4);
        QCOMPARE(toggleText(toggleOf(d.root, gallery)), QStringLiteral("+3"));
        QTRY_COMPARE(d.root->height(), collapsed);
        QCOMPARE(d.warnings, QStringList{});
    }

    void theKeyboardExpandsAndCollapses()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, groupFixture(controller, pictures(6), false), d));
        QTRY_VERIFY(toggleOf(d.root));
        const auto tiles = tilesOf(d.root);
        QVERIFY(tiles.at(2)->activeFocusOnTab());
        QVERIFY2(!tiles.at(3)->activeFocusOnTab(), "the covered tile is a second Tab stop");
        QQuickItem *toggle = toggleOf(d.root);
        QVERIFY(toggle->activeFocusOnTab());
        d.window->requestActivate();
        toggle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(toggle->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_COMPARE(tilesOf(d.root).size(), 6);
        QVERIFY(toggleOf(d.root)->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Space);
        QTRY_COMPARE(tilesOf(d.root).size(), 4);
        QCOMPARE(d.warnings, QStringList{});
    }

    void hiddenPicturesAreFetchedOnlyOnceExpanded_data()
    {
        twoToSixPicturesTakeTheirPlaces_data();
    }

    void hiddenPicturesAreFetchedOnlyOnceExpanded()
    {
        QFETCH(bool, gallery);
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto misses = [&controller] {
            return controller.mediaBridge()->healthSnapshot()
                .value(QStringLiteral("cacheMisses")).toLongLong();
        };
        const qint64 before = misses();
        Delegate d;
        QVERIFY(createDelegate(controller, groupFixture(controller, pictures(7), gallery), d));
        QTRY_VERIFY(toggleOf(d.root, gallery));
        QTRY_COMPARE(misses() - before, qint64(4));
        QVERIFY(testsupport::clickWhenSettled(d.window.get(), tilesOf(d.root, gallery).at(3)));
        QTRY_COMPARE(tilesOf(d.root, gallery).size(), 7);
        QTRY_COMPARE(misses() - before, qint64(7));
    }

    void anExpandedGroupStaysOpenWhenItsRowIsRebuiltWithOlderPictures()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, groupFixture(controller, pictures(6), false), d));
        QTRY_VERIFY(toggleOf(d.root));
        QVERIFY(testsupport::clickWhenSettled(d.window.get(), tilesOf(d.root).at(3)));
        QTRY_COMPARE(tilesOf(d.root).size(), 6);

        QVariantList older = pictures(6);
        older.prepend(picture(QStringLiteral("$older")));
        QVariantMap fixture = groupFixture(controller, older, false);
        fixture.insert(QStringLiteral("eventId"), QStringLiteral("$older"));
        d.root->setParentItem(nullptr);
        d.engine->rootContext()->setContextProperty(QStringLiteral("model"), fixture);
        QQuickItem *rebuilt = loadRow(d);
        QVERIFY(rebuilt);
        QTRY_COMPARE(tilesOf(rebuilt).size(), 7);
    }

    void aSmallPictureKeepsItsSizeAndALargeOneFillsItsTile()
    {
        AppController controller(AppController::MockBackend);
        const QVariantList items = { picture(QStringLiteral("$p0"), 130, 60),
                                     picture(QStringLiteral("$p1"), 1600, 900),
                                     picture(QStringLiteral("$p2"), 1080, 9000) };
        Delegate d;
        QVERIFY(createDelegate(controller, groupFixture(controller, items, false), d));
        QTRY_VERIFY(findGroup(d.root, false));
        QList<QSizeF> drawn;
        for (QQuickItem *tile : tilesOf(d.root)) {
            QList<QQuickItem *> images;
            collect(tile, QStringLiteral("imageGridTileImage"), images);
            QCOMPARE(images.size(), 1);
            drawn << images.first()->size();
        }
        const QSizeF inner = tilesOf(d.root).first()->size() - QSizeF(2, 2);
        QCOMPARE(drawn.at(0), QSizeF(130, 60));
        QCOMPARE(drawn.at(1), inner);
        QCOMPARE(drawn.at(2).height(), inner.height());
        QVERIFY(drawn.at(2).width() < inner.width() / 2);
    }

    void expandingAndCollapsingKeepTheReadersPlace()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(bootPane(controller, pane, 40, 40));
        QQuickItem *row = rowFor(pane, QStringLiteral("$g0"));
        QVERIFY(row);
        QVERIFY(row->property("imageGridLeader").toBool());
        QQuickItem *above = rowFor(pane, QStringLiteral("$b39"));
        QVERIFY(above);
        scrollTo(pane, row, 120);
        const qreal top = topOnScreen(pane, row);
        QVERIFY2(qAbs(top - 120) < 2, qPrintable(QString::number(top)));
        const qreal aboveTop = topOnScreen(pane, above);
        const qreal collapsed = row->height();

        QVERIFY(testsupport::clickWhenSettled(&pane.window, tilesOf(row).at(3)));
        QTRY_COMPARE(tilesOf(row).size(), 7);
        QVERIFY2(row->height() > collapsed + 50, "the row did not take its new height at once");
        QVERIFY2(qAbs(topOnScreen(pane, row) - top) < 1.5, "expanding moved the group");
        QTest::qWait(500);
        QVERIFY(!row->property("heightSeedActive").toBool());
        QCOMPARE(row->property("implicitHeight"), row->property("naturalImplicitHeight"));
        QVERIFY2(qAbs(topOnScreen(pane, row) - top) < 1.5, "the group moved after expanding");
        QVERIFY(qAbs(topOnScreen(pane, above) - aboveTop) < 1.5);

        QMetaObject::invokeMethod(row, "toggleImageGroup",
                                  Q_ARG(QVariant, QVariant::fromValue(findGroup(row, false))));
        QTRY_COMPARE(tilesOf(row).size(), 4);
        QTest::qWait(500);
        QCOMPARE(row->height(), collapsed);
        QVERIFY2(qAbs(topOnScreen(pane, row) - top) < 1.5, "collapsing moved the group");
        QVERIFY(qAbs(topOnScreen(pane, above) - aboveTop) < 1.5);

        // From below its first pictures, collapsing brings the group back.
        QMetaObject::invokeMethod(row, "toggleImageGroup",
                                  Q_ARG(QVariant, QVariant::fromValue(findGroup(row, false))));
        QTRY_COMPARE(tilesOf(row).size(), 7);
        QTest::qWait(400);
        scrollTo(pane, row, -400);
        QVERIFY(topOnScreen(pane, row) < -300);
        QMetaObject::invokeMethod(row, "toggleImageGroup",
                                  Q_ARG(QVariant, QVariant::fromValue(findGroup(row, false))));
        QTest::qWait(500);
        const qreal back = topOnScreen(pane, row);
        QVERIFY2(back >= 0 && back < 40, qPrintable(QString::number(back)));
    }

    void expandingTheNewestGroupDoesNotPushItUp()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(bootPane(controller, pane, 40, 0));
        QVERIFY(pane.timeline->property("stickToBottom").toBool());
        QQuickItem *row = rowFor(pane, QStringLiteral("$g0"));
        QVERIFY(row);
        const qreal top = topOnScreen(pane, row);
        QVERIFY(testsupport::clickWhenSettled(&pane.window, tilesOf(row).at(3)));
        QTRY_COMPARE(tilesOf(row).size(), 7);
        QTest::qWait(500);
        QVERIFY2(qAbs(topOnScreen(pane, row) - top) < 1.5,
                 qPrintable(QStringLiteral("%1 -> %2").arg(top).arg(topOnScreen(pane, row))));
    }

    void selectingMessagesReachesTheHiddenPictures()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(bootPane(controller, pane, 40, 10));
        for (int i = 1; i < 7; ++i) {
            QQuickItem *member = rowFor(pane, QStringLiteral("$g%1").arg(i));
            QVERIFY(member);
            QVERIFY(!member->isVisible());
        }
        controller.forward()->beginSelecting(kRoom);
        QVERIFY(controller.forward()->selecting());
        for (int i = 0; i < 7; ++i) {
            const QString id = QStringLiteral("$g%1").arg(i);
            QQuickItem *member = rowFor(pane, id);
            QVERIFY(member);
            QTRY_VERIFY2(member->isVisible() && member->height() > 0, qPrintable(id));
            QVERIFY(member->property("rowSelectable").toBool());
            QMetaObject::invokeMethod(member, "toggleSelectionForThisRow");
            QVERIFY2(controller.forward()->isSelected(id), qPrintable(id));
        }
        controller.forward()->cancelSelecting();
        QTRY_VERIFY(tilesOf(rowFor(pane, QStringLiteral("$g0"))).size() == 4);
    }

    void aPictureItsGroupDrawsIsNotAlsoBuiltInItsOwnRow()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = groupFixture(controller, {}, false);
        fixture.insert(QStringLiteral("imageGridIndex"), 1);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(!d.root->isVisible());
        QVERIFY(!d.root->findChild<QQuickItem *>(QStringLiteral("imageMedia")));
        controller.forward()->beginSelecting(kRoom);
        QTRY_VERIFY(d.root->findChild<QQuickItem *>(QStringLiteral("imageMedia")));
        QVERIFY(d.root->isVisible());
        controller.forward()->cancelSelecting();
    }

    void selectingFromAGroupKeepsThePictureInPlace_data()
    {
        QTest::addColumn<int>("picture");
        QTest::addColumn<int>("after");
        QTest::newRow("first picture, newest group") << 0 << 0;
        QTest::newRow("covered picture, newest group") << 3 << 0;
        QTest::newRow("first picture, reader further up") << 0 << 40;
    }

    void selectingFromAGroupKeepsThePictureInPlace()
    {
        QFETCH(int, picture);
        QFETCH(int, after);
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(bootPane(controller, pane, 40, after));
        const bool following = after == 0;
        QCOMPARE(pane.timeline->property("stickToBottom").toBool(), true);
        if (!following)
            scrollTo(pane, rowFor(pane, QStringLiteral("$g0")), 120);
        const QString id = QStringLiteral("$g%1").arg(picture);
        const qreal before = tileTop(pane, picture);
        const qreal contentY = pane.timeline->property("contentY").toReal();
        QVERIFY(before >= 0 && before < pane.timeline->height());

        QVERIFY(selectFromMenu(pane, id));
        QVERIFY(controller.forward()->isSelected(id));
        QTest::qWait(600);
        QQuickItem *row = rowFor(pane, id);
        QVERIFY(row->isVisible() && row->height() > 100);
        QVERIFY2(qAbs(topOnScreen(pane, row) - before) < 1.5,
                 qPrintable(QStringLiteral("%1 -> %2").arg(before)
                                .arg(topOnScreen(pane, row))));

        controller.forward()->cancelSelecting();
        QTest::qWait(600);
        QCOMPARE(tilesOf(rowFor(pane, QStringLiteral("$g0"))).size(), 4);
        QVERIFY2(qAbs(tileTop(pane, picture) - before) < 1.5,
                 qPrintable(QStringLiteral("%1 -> %2").arg(before)
                                .arg(tileTop(pane, picture))));
        QVERIFY(qAbs(pane.timeline->property("contentY").toReal() - contentY) < 1.5);
        QCOMPARE(pane.timeline->property("stickToBottom").toBool(), following);
    }

    void leavingSelectionAfterScrollingKeepsTheNearestMessage()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(bootPane(controller, pane, 60, 0));
        QVERIFY(selectFromMenu(pane, QStringLiteral("$g6")));
        QTest::qWait(600);
        QQuickItem *kept = rowFor(pane, QStringLiteral("$b30"));
        QVERIFY(kept);
        scrollTo(pane, kept, 0);
        const qreal before = topOnScreen(pane, kept);
        controller.forward()->cancelSelecting();
        QTest::qWait(600);
        QVERIFY2(qAbs(topOnScreen(pane, kept) - before) < 1.5,
                 qPrintable(QStringLiteral("%1 -> %2").arg(before)
                                .arg(topOnScreen(pane, kept))));
    }
};

QTEST_MAIN(ImageGroupQmlTest)
#include "ImageGroupQmlTest.moc"
