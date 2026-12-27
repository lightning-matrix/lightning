#include <QtTest/QtTest>

#include <QBuffer>
#include <QImage>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimeZone>

#include <algorithm>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "media/MediaBridge.h"
#include "media/MediaImageProvider.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
constexpr int kMediaDelayMs = 700;
constexpr qreal kPaneHeight = 700;
const QString kRoom = QStringLiteral("!general:mock.local");

QByteArray png(int width, int height)
{
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::darkCyan);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}
}

// Real rows in a real pane: what a row paints stays inside it, and no two rows
// meet, while their pictures load, after that, and when they cannot load.
class RowGeometryQmlTest : public QObject
{
    Q_OBJECT

    struct Pane {
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQuickItem *timeline = nullptr;
        MockMatrixClient *mock = nullptr;
    };

    int m_second = 0;

    TimelineEvent text(const QString &id, const QString &body)
    {
        TimelineEvent e;
        e.eventId = id;
        e.sender = QStringLiteral("@carol:mock.local");
        e.senderDisplayName = QStringLiteral("Carol");
        e.body = body;
        e.type = TimelineEvent::TextMessage;
        e.status = TimelineEvent::Sent;
        e.timestamp = QDateTime(QDate(2026, 3, 4), QTime(12, 0), QTimeZone::UTC)
                          .addSecs(m_second++);
        return e;
    }

    // `caption` keeps the picture out of a group; empty lets it join one.
    TimelineEvent picture(const QString &id, int width, int height, const QString &caption)
    {
        TimelineEvent e = text(id, id.mid(1) + QStringLiteral(".png"));
        e.type = TimelineEvent::Image;
        e.mediaFilename = e.body;
        if (!caption.isEmpty())
            e.body = caption;
        e.mediaMimetype = QStringLiteral("image/png");
        e.mediaKey = id;
        e.mediaSourceAvailable = true;
        e.mediaWidth = width;
        e.mediaHeight = height;
        return e;
    }

    QList<TimelineEvent> conversation()
    {
        m_second = 0;
        const QString wrapped = QStringLiteral(
            "a caption long enough to wrap onto a second and a third line in a "
            "narrow window");
        QList<TimelineEvent> events;
        events << text(QStringLiteral("$t0"), wrapped)
               << picture(QStringLiteral("$tall"), 600, 2400, QStringLiteral("tall"))
               << picture(QStringLiteral("$unsized"), 0, 0, QStringLiteral("no size"))
               << text(QStringLiteral("$t1"), QStringLiteral("between"));
        for (int i = 0; i < 4; ++i)
            events << picture(QStringLiteral("$g%1").arg(i), i == 2 ? 0 : 1200,
                              i == 2 ? 0 : 900, QString());
        TimelineEvent video = text(QStringLiteral("$video"), QStringLiteral("clip.mp4"));
        video.type = TimelineEvent::Video;
        video.mediaFilename = video.body;
        video.mediaMimetype = QStringLiteral("video/mp4");
        video.mediaKey = video.eventId;
        video.mediaSourceAvailable = true;
        video.mediaThumbAvailable = true;
        TimelineEvent spoiler =
            picture(QStringLiteral("$spoiler"), 120, 20, QStringLiteral("covered"));
        spoiler.mediaSpoiler = true;
        spoiler.mediaSpoilerReason = QStringLiteral("the ending");
        events << video << text(QStringLiteral("$t2"), wrapped)
               << picture(QStringLiteral("$flat"), 60, 24, QStringLiteral("flat"))
               << picture(QStringLiteral("$broken"), 800, 600, QStringLiteral("broken"))
               << spoiler
               << picture(QStringLiteral("$sized"), 1600, 1200, wrapped)
               << text(QStringLiteral("$t3"), QStringLiteral("last"));
        return events;
    }

    bool boot(AppController &controller, Pane &pane, qreal width)
    {
        QSignalSpy loggedIn(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"), QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        if (!loggedIn.wait(kSignalTimeoutMs))
            return false;
        for (int i = 0; i < 100 && controller.roomList()->rowCount() == 0; ++i)
            QTest::qWait(20);
        pane.mock = controller.findChild<MockMatrixClient *>();
        if (!pane.mock)
            return false;
        pane.mock->setSupportsMediaBridgeForTest(true);
        pane.mock->setMediaDelayForTest(kMediaDelayMs);
        // $flat and $broken have no bytes, so they fail.
        for (const char *key : { "$sized", "$unsized", "$tall", "$spoiler", "$g0", "$g1",
                                 "$g2", "$g3" })
            pane.mock->setMediaBytesForTest(QString::fromLatin1(key), png(320, 240),
                                            QStringLiteral("image/png"));
        pane.mock->setMediaBytesForTest(QStringLiteral("$video"), png(240, 320),
                                        QStringLiteral("image/png"));

        controller.setCurrentRoomId(kRoom);
        const QList<TimelineEvent> events = conversation();
        pane.mock->resetTimelineForTest(kRoom, events, 0);

        pane.engine.addImageProvider(QStringLiteral("lightning-media"),
                                     new MediaImageProvider(controller.mediaBridge()));
        pane.engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        QSignalSpy created(&pane.engine, &QQmlApplicationEngine::objectCreated);
        pane.engine.loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("TimelinePane"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            return false;
        pane.root = qobject_cast<QQuickItem *>(created.at(0).at(0).value<QObject *>());
        if (!pane.root)
            return false;
        pane.window.resize(int(width), int(kPaneHeight));
        pane.root->setParentItem(pane.window.contentItem());
        pane.root->setSize(QSizeF(width, kPaneHeight));
        pane.window.show();
        pane.timeline = pane.root->findChild<QQuickItem *>(QStringLiteral("timelineListView"));
        if (!pane.timeline)
            return false;
        for (int i = 0; i < 400; ++i) {
            if (pane.timeline->property("presentationReady").toBool()
                && pane.timeline->property("count").toInt() >= events.size()
                && !controller.pagination()->busy())
                return true;
            QTest::qWait(5);
        }
        return false;
    }

    // Polishes as the next frame would.
    static void frame(Pane &pane)
    {
        QCoreApplication::processEvents();
        (void)pane.window.grabWindow();
    }

    static QList<QQuickItem *> rows(const Pane &pane)
    {
        QList<QQuickItem *> out;
        const int count = pane.timeline->property("count").toInt();
        for (int i = 0; i < count; ++i) {
            QVariant row;
            QMetaObject::invokeMethod(pane.timeline, "itemAtViewRow",
                                      Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, i));
            if (auto *item = qobject_cast<QQuickItem *>(row.value<QObject *>()))
                out << item;
        }
        return out;
    }

    static QQuickItem *rowFor(const Pane &pane, const QString &id)
    {
        QVariant row;
        QMetaObject::invokeMethod(pane.timeline, "delegateForStableId",
                                  Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, id));
        return qobject_cast<QQuickItem *>(row.value<QObject *>());
    }

    static QQuickItem *part(const Pane &pane, const QString &id, const char *name)
    {
        QQuickItem *row = rowFor(pane, id);
        return row ? row->findChild<QQuickItem *>(QLatin1String(name)) : nullptr;
    }

    static void outside(QQuickItem *row, QQuickItem *item, const QString &path,
                        QStringList &found)
    {
        // The action bar reaches over the row above by design.
        if (!item->isVisible() || item->opacity() <= 0
            || item->objectName().startsWith(QLatin1String("messageActionBar")))
            return;
        const QString here = path + QLatin1Char('/')
            + (item->objectName().isEmpty()
                   ? QString::fromLatin1(item->metaObject()->className())
                   : item->objectName());
        if (item->width() > 0 && item->height() > 0) {
            const QRectF box = item->mapRectToItem(
                row, QRectF(0, 0, item->width(), item->height()));
            if (box.top() < -1 || box.bottom() > row->height() + 1)
                found << QStringLiteral("%1 spans %2..%3 of a %4 px row")
                             .arg(here).arg(box.top()).arg(box.bottom()).arg(row->height());
        }
        if (item->clip())
            return;
        const auto children = item->childItems();
        for (QQuickItem *child : children)
            outside(row, child, here, found);
    }

    static QStringList problems(const Pane &pane)
    {
        QStringList found;
        QList<QQuickItem *> shown;
        const auto all = rows(pane);
        for (QQuickItem *row : all) {
            if (row->isVisible() && row->height() > 0)
                shown << row;
        }
        if (shown.size() < 10)
            found << QStringLiteral("only %1 rows").arg(shown.size());
        std::sort(shown.begin(), shown.end(),
                  [](QQuickItem *a, QQuickItem *b) { return a->y() < b->y(); });
        for (int i = 0; i < shown.size(); ++i) {
            QQuickItem *row = shown.at(i);
            if (i > 0) {
                QQuickItem *before = shown.at(i - 1);
                if (row->y() < before->y() + before->height() - 0.5)
                    found << QStringLiteral("a row at %1 meets one ending at %2")
                                 .arg(row->y()).arg(before->y() + before->height());
            }
            auto *line = row->findChild<QQuickItem *>(
                QStringLiteral("messagePresentationRow"));
            if (line && line->isVisible() && line->parentItem())
                outside(row, line->parentItem(), QString(), found);
        }
        return found;
    }

    static QObject *trace(const Pane &pane)
    {
        return pane.root->findChild<QObject *>(QStringLiteral("timelineRowGeometryTrace"));
    }

    static QString report(const Pane &pane)
    {
        QObject *t = trace(pane);
        if (!t || !QMetaObject::invokeMethod(t, "check"))
            return QStringLiteral("no trace");
        return t->property("lastReport").toString();
    }

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("row-geometry-qml-test"));
    }

    void rowsHoldWhatTheyPaintWhilePicturesLoad_data()
    {
        QTest::addColumn<int>("layout");
        QTest::addColumn<int>("width");
        for (const int width : { 360, 480, 720 }) {
            QTest::addRow("classic-%d", width) << 0 << width;
            QTest::addRow("bubbles-%d", width) << 1 << width;
        }
    }

    void rowsHoldWhatTheyPaintWhilePicturesLoad()
    {
        QFETCH(int, layout);
        QFETCH(int, width);
        AppController controller(AppController::MockBackend);
        controller.settings()->setBubbleScope(SettingsManager::kBubbleScopeAll);
        controller.settings()->setMessageLayout(layout);
        Pane pane;
        QVERIFY(boot(controller, pane, width));
        frame(pane);
        QCOMPARE(problems(pane), QStringList());

        // Also while the window is made narrower and wider.
        for (int i = 0; i < 12; ++i) {
            pane.root->setWidth(width - (i % 4) * 15);
            frame(pane);
            const QStringList found = problems(pane);
            QVERIFY2(found.isEmpty(),
                     qPrintable(QStringLiteral("frame %1: %2").arg(i)
                                    .arg(found.join(QLatin1Char('\n')))));
            QTest::qWait(kMediaDelayMs / 6);
        }
        pane.root->setWidth(width);
        frame(pane);

        QQuickItem *drawn = part(pane, QStringLiteral("$sized"), "messageStillImage");
        QVERIFY(drawn);
        QTRY_COMPARE_WITH_TIMEOUT(drawn->property("status").toInt(), 1, 10000);
        QQuickItem *failed = part(pane, QStringLiteral("$flat"), "imageMedia");
        QVERIFY(failed);
        QTRY_VERIFY_WITH_TIMEOUT(failed->property("cannotShow").toBool(), 10000);
        for (int i = 0; i < 4; ++i) {
            frame(pane);
            QTest::qWait(30);
        }
        const QStringList found = problems(pane);
        QVERIFY2(found.isEmpty(), qPrintable(found.join(QLatin1Char('\n'))));
    }

    void aPictureThatLoadsShimmers()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane, 480));
        pane.mock->setMediaDelayForTest(4000);
        TimelineEvent late = picture(QStringLiteral("$late"), 800, 600,
                                     QStringLiteral("still coming"));
        pane.mock->setMediaBytesForTest(late.mediaKey, png(320, 240),
                                        QStringLiteral("image/png"));
        pane.mock->resetTimelineForTest(
            kRoom, conversation() << late, 0);
        QTRY_VERIFY(part(pane, QStringLiteral("$late"), "imageSkeleton"));
        QTRY_VERIFY(part(pane, QStringLiteral("$late"), "imageSkeleton")->isVisible());
        QTRY_VERIFY(part(pane, QStringLiteral("$late"), "imageSkeleton")
                        ->property("active").toBool());
    }

    void aPictureThatCannotLoadSaysSoInsideItsOwnBox()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane, 480));
        for (const char *id : { "$broken", "$flat" }) {
            QQuickItem *box = part(pane, QString::fromLatin1(id), "imageMedia");
            QVERIFY(box);
            QTRY_VERIFY(box->property("cannotShow").toBool());
        }
        frame(pane);
        QQuickItem *notice = part(pane, QStringLiteral("$broken"), "imageNotice");
        QVERIFY(notice && notice->isVisible());
        QVERIFY(notice->property("contentHeight").toReal() <= notice->height() + 0.5);
        QVERIFY(!part(pane, QStringLiteral("$broken"), "imageNoticeGlyph")->isVisible());

        QQuickItem *flat = part(pane, QStringLiteral("$flat"), "imageMedia");
        QVERIFY(!part(pane, QStringLiteral("$flat"), "imageNotice")->isVisible());
        QQuickItem *glyph = part(pane, QStringLiteral("$flat"), "imageNoticeGlyph");
        QVERIFY(glyph && glyph->isVisible());
        QVERIFY(glyph->height() <= flat->height());
        QVERIFY(!flat->property("noticeText").toString().isEmpty());
    }

    void theTraceNamesTheRowAndThePart()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane, 480));
        QTest::qWait(400);
        frame(pane);
        QVERIFY(trace(pane));
        QCOMPARE(trace(pane)->property("running").toBool(), false);
        QCOMPARE(report(pane), QString());

        QQuickItem *row = rowFor(pane, QStringLiteral("$t3"));
        QVERIFY(row);
        row->setProperty("heightSeed", row->height() - 8);
        row->setProperty("heightSeedActive", true);
        frame(pane);
        const QString tooTall = report(pane);
        QVERIFY2(tooTall.contains(QStringLiteral("outside row="))
                     && tooTall.contains(QStringLiteral("part=/"))
                     && tooTall.contains(QStringLiteral("kind=event")),
                 qPrintable(tooTall));
        QVERIFY2(!tooTall.contains(QStringLiteral("last"))
                     && !tooTall.contains(QStringLiteral("$t3")),
                 qPrintable(tooTall));

        row->setProperty("heightSeedActive", false);
        frame(pane);
        QCOMPARE(report(pane), QString());
        row->setY(row->y() + 12);
        QVERIFY2(report(pane).contains(QStringLiteral("overlap rows=")),
                 qPrintable(report(pane)));
    }
};

QTEST_MAIN(RowGeometryQmlTest)
#include "RowGeometryQmlTest.moc"
