// The consent sheet and the widgets list, driven through the real QML against
// a real WidgetController and the mock backend. Every case asserts the opener's
// call count and destination, not the source text.

#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QMouseEvent>
#include <QMutex>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlNetworkAccessManagerFactory>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/ConversationPane.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/WidgetController.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;
const QString kRoom = QStringLiteral("!room:mock.local");
const QString kOtherRoom = QStringLiteral("!other:mock.local");

QVariantMap widget(const QString &id, const QString &url,
                   const QString &name = QStringLiteral("Standup"),
                   const QString &refusal = {},
                   const QStringList &discloses = {},
                   bool adapted = false,
                   const QString &originalOrigin = {})
{
    return QVariantMap{
        { QStringLiteral("id"), id },
        { QStringLiteral("stateKey"), id },
        { QStringLiteral("creator"), QStringLiteral("@alice:mock.local") },
        { QStringLiteral("kind"), QStringLiteral("jitsi") },
        { QStringLiteral("name"), name },
        { QStringLiteral("url"), url },
        { QStringLiteral("refusal"), refusal },
        { QStringLiteral("discloses"), discloses },
        { QStringLiteral("adapted"), adapted },
        { QStringLiteral("originalOrigin"), originalOrigin },
    };
}

void settle(int ms = 50)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
}

struct RequestLog {
    QMutex mutex;
    QStringList urls;
    void add(const QUrl &url)
    {
        QMutexLocker lock(&mutex);
        urls.append(url.toString());
    }
    QStringList all()
    {
        QMutexLocker lock(&mutex);
        return urls;
    }
};

class RecordingNam : public QNetworkAccessManager
{
public:
    RecordingNam(RequestLog *log, QObject *parent)
        : QNetworkAccessManager(parent), m_log(log) {}

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request,
                                 QIODevice *outgoing) override
    {
        m_log->add(request.url());
        return QNetworkAccessManager::createRequest(
            op, QNetworkRequest(QUrl(QStringLiteral("data:,"))), outgoing);
    }

private:
    RequestLog *m_log;
};

class RecordingNamFactory : public QQmlNetworkAccessManagerFactory
{
public:
    explicit RecordingNamFactory(RequestLog *log) : m_log(log) {}
    QNetworkAccessManager *create(QObject *parent) override
    {
        return new RecordingNam(m_log, parent);
    }

private:
    RequestLog *m_log;
};

class WidgetsApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(WidgetController *widgets READ widgets CONSTANT)
public:
    explicit WidgetsApp(WidgetController *widgets, QObject *parent = nullptr)
        : QObject(parent), m_widgets(widgets) {}
    WidgetController *widgets() const { return m_widgets; }

private:
    WidgetController *m_widgets;
};

class WidgetSupportMock : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    bool widgetsSupported = true;
    bool supportsWidgets() const override { return widgetsSupported; }
};

const char *kSheetScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 800
    height: 640
    visible: true
    property alias invoker: invoker
    property alias sheet: sheet

    function openRow(index, creator) {
        sheet.returnFocusItem = invoker
        invoker.forceActiveFocus()
        sheet.openFor(index, creator)
    }

    Button {
        id: invoker
        objectName: "invokingRow"
        text: "Open"
        width: 160
        height: 40
        focus: true
    }
    WidgetOpenSheet {
        id: sheet
        objectName: "widgetOpenSheet"
    }
}
)QML";

const char *kPanelScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 900
    height: 720
    visible: true
    property alias pane: pane

    TimelinePane {
        id: pane
        anchors.fill: parent
    }
}
)QML";

class SheetHarness
{
public:
    ~SheetHarness() { window.reset(); }

    bool build()
    {
        QSignalSpy loggedIn(&client, &MatrixClient::loginSucceeded);
        client.login(QStringLiteral("https://mock.local"),
                     QStringLiteral("alice"), QStringLiteral("x"));
        if (!loggedIn.wait(kSignalTimeoutMs))
            return false;
        widgets.setClient(&client);
        widgets.setRoomId(kRoom);
        widgets.setOpenerForTest([this](const QUrl &url) {
            ++opens;
            opened.append(url.toString());
            return launchOk;
        });

        engine.setNetworkAccessManagerFactory(&factory);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QQmlComponent component(&engine);
        component.setData(QByteArray(kSheetScene),
                          QUrl(QStringLiteral("widget-sheet.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return false;
        }
        window.reset(component.create());
        if (!window)
            return false;
        quick = qobject_cast<QQuickWindow *>(window.get());
        if (!quick)
            return false;
        sheet = quick->findChild<QObject *>(QStringLiteral("widgetOpenSheet"));
        invoker = quick->findChild<QQuickItem *>(QStringLiteral("invokingRow"));
        if (!sheet || !invoker)
            return false;
        quick->requestActivate();
        return QTest::qWaitForWindowActive(quick);
    }

    bool rows(const QVariantList &next, int count)
    {
        client.mockWidgets = next;
        widgets.refresh();
        return QTest::qWaitFor([&] {
            return widgets.state() == QLatin1String("ready")
                && widgets.rowCount({}) == count;
        }, kSignalTimeoutMs);
    }

    bool openRow(int index)
    {
        return QMetaObject::invokeMethod(
            window.get(), "openRow", Qt::DirectConnection,
            Q_ARG(QVariant, index),
            Q_ARG(QVariant, QStringLiteral("@alice:mock.local")));
    }

    QQuickItem *content() const
    {
        return sheet ? sheet->property("contentItem").value<QQuickItem *>()
                     : nullptr;
    }

    static bool insideContent(QQuickItem *item, QQuickItem *content,
                              QString *why = nullptr)
    {
        if (!item || !item->isVisible())
            return true;
        const QPointF topLeft = item->mapToItem(content, QPointF(0, 0));
        if (topLeft.x() < -0.5 || topLeft.y() < -0.5
                || topLeft.x() + item->width() > content->width() + 0.5
                || topLeft.y() + item->height() > content->height() + 0.5) {
            if (why) {
                *why = QStringLiteral("%1 %2x%3 at %4,%5 in %6x%7")
                           .arg(item->objectName().isEmpty()
                                    ? QStringLiteral("<unnamed>")
                                    : item->objectName())
                           .arg(item->width())
                           .arg(item->height())
                           .arg(topLeft.x())
                           .arg(topLeft.y())
                           .arg(content->width())
                           .arg(content->height());
            }
            return false;
        }
        for (QQuickItem *child : item->childItems())
            if (!insideContent(child, content, why))
                return false;
        return true;
    }

    bool allInside(QString *why) const
    {
        QQuickItem *root = content();
        return root && insideContent(root, root, why);
    }

    QQuickItem *item(const QString &name) const
    {
        QQuickItem *root = content();
        return root ? root->findChild<QQuickItem *>(name) : nullptr;
    }

    QObject *control(const QString &name) const
    {
        QQuickItem *root = content();
        return root ? root->findChild<QObject *>(name) : nullptr;
    }

    bool click(const QString &name) const
    {
        QObject *button = control(name);
        return button && QMetaObject::invokeMethod(button, "clicked");
    }

    QPoint centre(QQuickItem *item) const
    {
        return item->mapToScene(
            QPointF(item->width() / 2, item->height() / 2)).toPoint();
    }

    bool press(QQuickItem *item) const
    {
        if (!quick || !item || !item->isVisible() || !item->isEnabled())
            return false;
        QTest::mouseClick(quick, Qt::LeftButton, {}, centre(item));
        return true;
    }

    void pressAt(const QPoint &point) const
    {
        QTest::mouseClick(quick, Qt::LeftButton, {}, point);
    }

    void repeatPress(const QPoint &point, int count) const
    {
        // Deliver to the window directly so repeated input is not separated by
        // an event-loop turn that would run a layout pass.
        for (int i = 0; i < count; ++i) {
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(point),
                              quick->mapToGlobal(point), Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(quick, &press);
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(point),
                                quick->mapToGlobal(point), Qt::LeftButton,
                                Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(quick, &release);
        }
    }

    QString ticket() const
    {
        return sheet ? sheet->property("ticket").toString() : QString();
    }

    QString notice() const
    {
        QQuickItem *label = item(QStringLiteral("widgetSheetNotice"));
        return label ? label->property("text").toString() : QString();
    }

    QString origin() const
    {
        QQuickItem *label = item(QStringLiteral("widgetSheetUrl"));
        return label ? label->property("text").toString() : QString();
    }

    QStringList contentTexts() const
    {
        QStringList out;
        collectTexts(content(), out);
        return out;
    }

    QStringList visibleTexts() const
    {
        QStringList out;
        collectTexts(quick->contentItem(), out);
        return out;
    }

    static void collectTexts(QQuickItem *root, QStringList &out)
    {
        if (!root || !root->isVisible())
            return;
        const QVariant text = root->property("text");
        if (text.isValid() && !text.toString().isEmpty())
            out.append(text.toString());
        const auto children = root->childItems();
        for (QQuickItem *child : children)
            collectTexts(child, out);
    }

    QList<QQuickItem *> visibleItems(const QString &name) const
    {
        QList<QQuickItem *> out;
        if (!quick)
            return out;
        const auto items = quick->contentItem()->findChildren<QQuickItem *>(name);
        for (QQuickItem *item : items)
            if (item->isVisible())
                out.append(item);
        return out;
    }

    MockMatrixClient client;
    WidgetController widgets;
    WidgetsApp app{&widgets};
    RequestLog log;
    RecordingNamFactory factory{&log};
    QQmlApplicationEngine engine;
    std::unique_ptr<QObject> window;
    QQuickWindow *quick = nullptr;
    QObject *sheet = nullptr;
    QQuickItem *invoker = nullptr;
    int opens = 0;
    QStringList opened;
    bool launchOk = true;
};

class PanelHarness
{
public:
    ~PanelHarness() { window.reset(); }

    bool build(bool widgetsSupported, const QVariantList &widgets)
    {
        controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loggedIn(controller->auth(), &AuthManager::loginSucceeded);
        controller->auth()->login(QStringLiteral("https://mock.local"),
                                  QStringLiteral("alice"),
                                  QStringLiteral("unused"));
        if (!loggedIn.wait(kSignalTimeoutMs))
            return false;

        mock = std::make_unique<WidgetSupportMock>();
        mock->widgetsSupported = widgetsSupported;
        mock->mockWidgets = widgets;
        mock->mockWidgetsCanManage = true;
        controller->widgets()->setClient(mock.get());
        controller->widgets()->setRoomId(kRoom);
        controller->setCurrentRoomId(kRoom);
        if (!QTest::qWaitFor([&] {
                return controller->focusedPane()->roomId() == kRoom;
            }, kSignalTimeoutMs))
            return false;
        // The mock backend cannot manage rooms; this case deliberately keeps
        // that capability off to prove the status is reachable without it.
        if (controller->roomInfo()->supported())
            return false;
        if (widgetsSupported) {
            controller->widgets()->refresh();
            if (!QTest::qWaitFor([&] {
                    return controller->widgets()->state()
                        == QLatin1String("ready");
                }, kSignalTimeoutMs))
                return false;
        }

        engine = std::make_unique<QQmlApplicationEngine>();
        engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                  controller.get());
        QQmlComponent component(engine.get());
        component.setData(QByteArray(kPanelScene),
                          QUrl(QStringLiteral("widget-panel.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return false;
        }
        window.reset(component.create());
        if (!window)
            return false;
        quick = qobject_cast<QQuickWindow *>(window.get());
        QObject *pane = quick ? quick->property("pane").value<QObject *>()
                              : nullptr;
        if (!pane)
            return false;
        quick->requestActivate();
        if (!QTest::qWaitForWindowActive(quick))
            return false;
        settle();
        // Production navigation: the header overflow carries the widget
        // status when the backend cannot manage rooms.
        QObject *menu = quick->findChild<QObject *>(
            QStringLiteral("roomHeaderOverflowMenu"));
        if (!menu)
            return false;
        QMetaObject::invokeMethod(menu, "open");
        if (!QTest::qWaitFor([&] {
                return menu->property("opened").toBool();
            }, kSignalTimeoutMs))
            return false;
        QObject *statusRow = menu->findChild<QObject *>(
            QStringLiteral("overflowWidgetStatus"));
        if (!statusRow || !statusRow->property("visible").toBool())
            return false;
        QMetaObject::invokeMethod(statusRow, "triggered");
        if (!QTest::qWaitFor([&] {
                return pane->property("infoOpen").toBool();
            }, kSignalTimeoutMs))
            return false;
        settle();
        panel = quick->findChild<QQuickItem *>(QStringLiteral("roomInfoPanel"));
        if (!panel)
            panel = findItem(quick->contentItem(),
                             QStringLiteral("roomInfoPanel"));
        if (!panel || !panel->isVisible())
            return false;
        // The Widgets tab is present in both builds, so the unsupported state
        // is reachable rather than hidden.
        if (!selectSection(QStringLiteral("widgets")))
            return false;
        return true;
    }

    bool selectSection(const QString &value)
    {
        const QStringList prefixes{
            QStringLiteral("roomInfoTabs_"),
            QStringLiteral("roomInfoTabsRow0_"),
            QStringLiteral("roomInfoTabsRow1_"),
        };
        for (const QString &prefix : prefixes) {
            QQuickItem *tab = findItem(panel, prefix + value);
            if (tab && tab->isVisible()) {
                QMetaObject::invokeMethod(tab, "clicked");
                settle();
                if (panel->property("section").toString() == value)
                    return true;
                QQuickItem *owner = tab->parentItem();
                while (owner && owner->objectName() != prefix.chopped(1))
                    owner = owner->parentItem();
                if (owner) {
                    QMetaObject::invokeMethod(owner, "activated",
                                              Q_ARG(QVariant, value));
                    settle();
                }
                if (panel->property("section").toString() == value)
                    return true;
            }
        }
        return false;
    }

    static QQuickItem *findItem(QQuickItem *root, const QString &name)
    {
        if (!root)
            return nullptr;
        if (root->objectName() == name)
            return root;
        for (QQuickItem *child : root->childItems())
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        return nullptr;
    }

    QQuickItem *item(const QString &name) const
    {
        return panel ? findItem(panel, name) : nullptr;
    }

    QStringList visibleTexts() const
    {
        QStringList out;
        collectTexts(panel, out);
        return out;
    }

    static void collectTexts(QQuickItem *root, QStringList &out)
    {
        if (!root || !root->isVisible())
            return;
        const QVariant text = root->property("text");
        if (text.isValid() && !text.toString().isEmpty())
            out.append(text.toString());
        const auto children = root->childItems();
        for (QQuickItem *child : children)
            collectTexts(child, out);
    }

    QList<QQuickItem *> visibleItems(const QString &name) const
    {
        QList<QQuickItem *> out;
        collectItems(panel, name, out);
        return out;
    }

    static void collectItems(QQuickItem *root, const QString &name,
                             QList<QQuickItem *> &out)
    {
        if (!root)
            return;
        if (root->objectName() == name && root->isVisible())
            out.append(root);
        for (QQuickItem *child : root->childItems())
            collectItems(child, name, out);
    }

    std::unique_ptr<AppController> controller;
    std::unique_ptr<WidgetSupportMock> mock;
    std::unique_ptr<QQmlApplicationEngine> engine;
    std::unique_ptr<QObject> window;
    QQuickWindow *quick = nullptr;
    QQuickItem *panel = nullptr;
};

} // namespace

class WidgetOpenSheetQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME",
                m_configHome.filePath(QStringLiteral("data")).toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("widget-open-sheet-qml-test"));
    }

    void confirmOpensTheReviewedWidgetOnceAndReturnsFocus()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString url = QStringLiteral("https://meet.example.org/standup");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), url)}, 1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        QVERIFY(!h.ticket().isEmpty());
        QCOMPARE(h.origin(), QStringLiteral("https://meet.example.org"));

        QVERIFY(h.click(QStringLiteral("widgetSheetOpen")));
        QTRY_VERIFY(!h.sheet->property("visible").toBool());
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0), url);
        QTRY_VERIFY(h.invoker->hasActiveFocus());
    }

    void cancelAndEscapeLeaveNoPendingTicket()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString url = QStringLiteral("https://meet.example.org/standup");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), url)}, 1));

        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        const QString cancelled = h.ticket();
        QVERIFY(!cancelled.isEmpty());
        QVERIFY(h.click(QStringLiteral("widgetSheetCancel")));
        QTRY_VERIFY(!h.sheet->property("visible").toBool());
        QCOMPARE(h.opens, 0);
        QCOMPARE(h.widgets.confirmOpen(cancelled), QStringLiteral("stale"));
        QTRY_VERIFY(h.invoker->hasActiveFocus());

        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        const QString escaped = h.ticket();
        QVERIFY(!escaped.isEmpty());
        QTest::keyClick(h.quick, Qt::Key_Escape);
        QTRY_VERIFY(!h.sheet->property("visible").toBool());
        QCOMPARE(h.opens, 0);
        QCOMPARE(h.widgets.confirmOpen(escaped), QStringLiteral("stale"));
    }

    void aSecondConfirmationCannotOpenTwice()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString url = QStringLiteral("https://meet.example.org/standup");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), url)}, 1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        QQuickItem *open = h.item(QStringLiteral("widgetSheetOpen"));
        QVERIFY(open);
        const QPoint point = h.centre(open);
        h.repeatPress(point, 2);
        settle();
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0), url);
        QVERIFY(!h.sheet->property("visible").toBool());
    }

    void aChangedWidgetNeedsAFreshReviewOfTheNewTarget()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString first = QStringLiteral("https://meet.example.org/first");
        const QString second = QStringLiteral("https://calls.example.net/second");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), first,
                               QStringLiteral("Standup"),
                               {}, {QStringLiteral("user_id")})},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        const QString reviewed = h.ticket();

        QVariantMap changed = widget(QStringLiteral("w1"), second,
                                     QStringLiteral("Standup"),
                                     {}, {QStringLiteral("connection")});
        changed.insert(QStringLiteral("creator"),
                       QStringLiteral("@bob:mock.local"));
        const QVariantMap moved =
            widget(QStringLiteral("w2"),
                   QStringLiteral("https://other.example/unrelated"),
                   QStringLiteral("Other"));
        QVERIFY(h.rows({moved, changed}, 2));

        QQuickItem *open = h.item(QStringLiteral("widgetSheetOpen"));
        QQuickItem *review = h.item(QStringLiteral("widgetSheetReview"));
        QVERIFY(open);
        QVERIFY(review);
        QVERIFY(open->isVisible());

        // Send the initial confirmation and its repeats to the original Open
        // position before any layout pass. The change notice consumes the
        // gesture without arming a ticket or opening.
        const QPoint openPoint = h.centre(open);
        h.repeatPress(openPoint, 3);
        settle();
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());
        QTRY_COMPARE(h.notice(), h.widgets.openOutcomeText(
                                    QStringLiteral("changed")));
        QCOMPARE(h.origin(), QStringLiteral("https://calls.example.net"));
        QQuickItem *creator = h.item(QStringLiteral("widgetSheetCreator"));
        QVERIFY(creator);
        QTRY_VERIFY2(creator->property("text").toString()
                         .contains(QStringLiteral("@bob:mock.local")),
                     qPrintable(creator->property("text").toString()));
        const QString disclosure =
            h.widgets.disclosureText(QStringLiteral("connection"));
        QTRY_VERIFY2(h.contentTexts().join(QLatin1Char('|')).contains(disclosure),
                     qPrintable(h.contentTexts().join(QLatin1Char('|'))));
        QVERIFY(!open->isVisible());
        QVERIFY(review->isVisible());

        // The same repeat at the Review position must not reach the confirm
        // control that replaces it.
        const QPoint reviewPoint = h.centre(review);
        h.repeatPress(reviewPoint, 3);
        settle();
        QCOMPARE(h.opens, 0);
        QTRY_VERIFY(open->isVisible());
        QVERIFY(h.ticket() != reviewed);

        // The fresh confirmation is a separate gesture, and it re-reviews the
        // stable widget id even though the row moved to index 1.
        QVERIFY(h.press(open));
        settle();
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0), second);
    }

    void rereviewDoesNotMoveOpenUnderThePreviousPointerPosition()
    {
        SheetHarness h;
        QVERIFY(h.build());
        h.quick->resize(320, 640);
        QTRY_COMPARE(h.quick->width(), 320);
        settle();
        const QString first = QStringLiteral("https://meet.example.org/first");
        const QString second = QStringLiteral("https://meet.example.org/second");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), first)}, 1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        settle();

        QQuickItem *open = h.item(QStringLiteral("widgetSheetOpen"));
        QQuickItem *review = h.item(QStringLiteral("widgetSheetReview"));
        QVERIFY(open);
        QVERIFY(review);
        const QPoint openPoint = h.centre(open);
        QVERIFY(h.rows({widget(QStringLiteral("w1"), second)}, 1));
        h.pressAt(openPoint);
        settle();
        QTRY_VERIFY(review->isVisible());
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());
        QVERIFY(!review->contains(review->mapFromScene(QPointF(openPoint))));
        h.repeatPress(openPoint, 2);
        settle();
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());

        const QPoint reviewPoint = review->mapToScene(
            QPointF(review->width() / 2, review->height() - 2)).toPoint();
        h.pressAt(reviewPoint);
        settle();
        QTRY_VERIFY(open->isVisible());
        QVERIFY(!h.ticket().isEmpty());
        QCOMPARE(h.opens, 0);
        QVERIFY(!open->contains(open->mapFromScene(QPointF(reviewPoint))));
        h.repeatPress(reviewPoint, 2);
        settle();
        QCOMPARE(h.opens, 0);

        h.quick->resize(640, 360);
        QTRY_COMPARE(h.quick->width(), 640);
        QTRY_COMPARE(h.quick->height(), 360);
        settle();
        QQuickItem *cancel = h.item(QStringLiteral("widgetSheetCancel"));
        QVERIFY(cancel);
        const auto insideWindow = [&h](QQuickItem *item) {
            const QPointF topLeft = item->mapToScene(QPointF(0, 0));
            return item->isVisible() && topLeft.x() >= 0 && topLeft.y() >= 0
                && topLeft.x() + item->width() <= h.quick->width()
                && topLeft.y() + item->height() <= h.quick->height();
        };
        QTRY_VERIFY(insideWindow(open) && insideWindow(cancel));
        QVERIFY(h.press(open));
        settle();
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0), second);
    }

    void aChangedPreviewIsBoundToItsRoomAndGeneration()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString first = QStringLiteral("https://meet.example.org/first");
        const QString changed = QStringLiteral("https://meet.example.org/changed");
        const QString after = QStringLiteral("https://meet.example.org/after");
        const QString other = QStringLiteral("https://other.example/meeting");
        const QString stale = h.widgets.openOutcomeText(QStringLiteral("stale"));

        QVERIFY(h.rows({widget(QStringLiteral("w1"), first)}, 1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        QVERIFY(h.rows({widget(QStringLiteral("w1"), changed)}, 1));
        QVERIFY(QMetaObject::invokeMethod(h.sheet, "submitOpen"));
        settle();
        QCOMPARE(h.opens, 0);
        QQuickItem *review = h.item(QStringLiteral("widgetSheetReview"));
        QVERIFY(review);
        QVERIFY(review->isVisible());
        QVERIFY(h.ticket().isEmpty());

        // Another room carrying the same widget state key must not inherit the
        // preview; a stale review must expose no confirm control.
        h.widgets.setRoomId(kOtherRoom);
        QVERIFY(h.rows({widget(QStringLiteral("w1"), other)}, 1));
        QVERIFY(h.click(QStringLiteral("widgetSheetReview")));
        settle();
        if (h.sheet->property("visible").toBool()) {
            QObject *open = h.control(QStringLiteral("widgetSheetOpen"));
            if (open && open->property("visible").toBool())
                h.click(QStringLiteral("widgetSheetOpen"));
            settle();
        }
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());
        QVERIFY(!h.sheet->property("visible").toBool());
        QCOMPARE(h.notice(), stale);

        // Away and back also changed the generation, even with the same room id
        // and the same row at the same index.
        h.widgets.setRoomId(kRoom);
        QVERIFY(h.rows({widget(QStringLiteral("w1"), changed)}, 1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        QVERIFY(h.rows({widget(QStringLiteral("w1"), after)}, 1));
        QVERIFY(QMetaObject::invokeMethod(h.sheet, "submitOpen"));
        settle();
        QQuickItem *reviewAgain = h.item(QStringLiteral("widgetSheetReview"));
        QVERIFY(reviewAgain);
        QVERIFY(reviewAgain->isVisible());
        h.widgets.setRoomId(kOtherRoom);
        QVERIFY(h.rows({widget(QStringLiteral("w1"), other)}, 1));
        h.widgets.setRoomId(kRoom);
        QVERIFY(h.rows({widget(QStringLiteral("w1"), after)}, 1));
        QVERIFY(h.click(QStringLiteral("widgetSheetReview")));
        settle();
        if (h.sheet->property("visible").toBool()) {
            QObject *open = h.control(QStringLiteral("widgetSheetOpen"));
            if (open && open->property("visible").toBool())
                h.click(QStringLiteral("widgetSheetOpen"));
            settle();
        }
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());
        QVERIFY(!h.sheet->property("visible").toBool());
        QCOMPARE(h.notice(), stale);
    }

    void aChangedToARefusedAddressShowsTheReasonAndNeverOpens()
    {
        SheetHarness h;
        QVERIFY(h.build());
        QVERIFY(h.rows({widget(QStringLiteral("w1"),
                               QStringLiteral("https://meet.example.org/first"))},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        QVERIFY(h.rows({widget(QStringLiteral("w1"), QString(),
                               QStringLiteral("Standup"),
                               QStringLiteral("not_a_url"))},
                       1));
        QVERIFY(QMetaObject::invokeMethod(h.sheet, "submitOpen"));
        settle();
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());
        QQuickItem *refusal = h.item(QStringLiteral("widgetSheetRefusal"));
        QVERIFY(refusal);
        QTRY_VERIFY(refusal->isVisible());
        QCOMPARE(refusal->property("text").toString(),
                 h.widgets.refusalText(QStringLiteral("not_a_url")));

        QQuickItem *review = h.item(QStringLiteral("widgetSheetReview"));
        QQuickItem *open = h.item(QStringLiteral("widgetSheetOpen"));
        QVERIFY(review);
        QVERIFY(open);
        QVERIFY(!review->isVisible());
        QVERIFY(!open->isVisible());

        // No hidden control may turn the refused replacement into an open.
        QVERIFY(QMetaObject::invokeMethod(h.sheet, "submitOpen"));
        settle();
        if (review->isVisible())
            h.click(QStringLiteral("widgetSheetReview"));
        settle();
        if (open->isVisible())
            h.click(QStringLiteral("widgetSheetOpen"));
        settle();
        QCOMPARE(h.opens, 0);
        QVERIFY(refusal->isVisible());
        QCOMPARE(refusal->property("text").toString(),
                 h.widgets.refusalText(QStringLiteral("not_a_url")));
    }

    void aChangedToAnUnsupportedWrapperShowsTheReasonAndNeverOpens()
    {
        SheetHarness h;
        QVERIFY(h.build());
        QVERIFY(h.rows({widget(QStringLiteral("w1"),
                               QStringLiteral("https://meet.example.org/first"))},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        const QString reason = QStringLiteral("jitsi_wrapper_unsupported");
        QVERIFY(h.rows({widget(
                           QStringLiteral("w1"),
                           QStringLiteral("https://element.example/widgets/jitsi.html"
                                          "#conferenceId=room"),
                           QStringLiteral("Element call"), reason)},
                       1));
        QVERIFY(QMetaObject::invokeMethod(h.sheet, "submitOpen"));
        settle();
        QCOMPARE(h.opens, 0);
        QVERIFY(h.ticket().isEmpty());
        QQuickItem *refusal = h.item(QStringLiteral("widgetSheetRefusal"));
        QVERIFY(refusal);
        QTRY_VERIFY(refusal->isVisible());
        QCOMPARE(refusal->property("text").toString(),
                 h.widgets.refusalText(reason));

        QQuickItem *review = h.item(QStringLiteral("widgetSheetReview"));
        QQuickItem *open = h.item(QStringLiteral("widgetSheetOpen"));
        QVERIFY(review);
        QVERIFY(open);
        QVERIFY(!review->isVisible());
        QVERIFY(!open->isVisible());

        QVERIFY(QMetaObject::invokeMethod(h.sheet, "submitOpen"));
        settle();
        if (review->isVisible())
            h.click(QStringLiteral("widgetSheetReview"));
        settle();
        if (open->isVisible())
            h.click(QStringLiteral("widgetSheetOpen"));
        settle();
        QCOMPARE(h.opens, 0);
        QVERIFY(refusal->isVisible());
        QCOMPARE(refusal->property("text").toString(),
                 h.widgets.refusalText(reason));
    }

    void aRoomSwitchShowsAStaleNoticeAndOpensNothing()
    {
        SheetHarness h;
        QVERIFY(h.build());
        QVERIFY(h.rows({widget(QStringLiteral("w1"),
                               QStringLiteral("https://meet.example.org/standup"))},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        h.widgets.setRoomId(kOtherRoom);
        QVERIFY(h.click(QStringLiteral("widgetSheetOpen")));
        QCOMPARE(h.opens, 0);
        QTRY_COMPARE(h.notice(), h.widgets.openOutcomeText(
                                    QStringLiteral("stale")));
        QVERIFY(h.sheet->property("visible").toBool());
    }

    void aLaunchFailureIsShownAndTheSheetStaysOpen()
    {
        SheetHarness h;
        QVERIFY(h.build());
        h.launchOk = false;
        QVERIFY(h.rows({widget(QStringLiteral("w1"),
                               QStringLiteral("https://meet.example.org/standup"))},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        QVERIFY(h.click(QStringLiteral("widgetSheetOpen")));
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0),
                 QStringLiteral("https://meet.example.org/standup"));
        QTRY_COMPARE(h.notice(), h.widgets.openOutcomeText(
                                    QStringLiteral("launch_failed")));
        QVERIFY(h.sheet->property("visible").toBool());
    }

    void anUnsupportedWrapperShowsItsReasonAndNoConfirmButton()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString reason = QStringLiteral("jitsi_wrapper_unsupported");
        QVERIFY(h.rows({widget(
                           QStringLiteral("w1"),
                           QStringLiteral("https://element.example/widgets/jitsi.html"
                                          "#conferenceId=room"),
                           QStringLiteral("Element call"), reason)},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        QQuickItem *refusal = h.item(QStringLiteral("widgetSheetRefusal"));
        QVERIFY(refusal);
        QVERIFY(refusal->isVisible());
        QCOMPARE(refusal->property("text").toString(),
                 h.widgets.refusalText(reason));
        QObject *open = h.control(QStringLiteral("widgetSheetOpen"));
        QVERIFY(open);
        QVERIFY(!open->property("visible").toBool());
        QCOMPARE(h.opens, 0);
    }

    void anAdaptedWrapperSaysTheMeetingOpensDirectly()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString direct = QStringLiteral("https://meet.jit.si/Standup");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), direct,
                               QStringLiteral("Standup"), {}, {},
                               true, QStringLiteral("https://element.example"))},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        QQuickItem *adapted = h.item(QStringLiteral("widgetSheetAdapted"));
        QVERIFY(adapted);
        QVERIFY(adapted->isVisible());
        const QVariantMap prepared =
            h.sheet->property("prepared").toMap();
        QCOMPARE(adapted->property("text").toString(),
                 prepared.value(QStringLiteral("adaptedNotice")).toString());
        QVERIFY(!adapted->property("text").toString().isEmpty());

        QVERIFY(h.click(QStringLiteral("widgetSheetOpen")));
        settle();
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0), direct);
    }

    void aHostileWidgetNameStaysLiteralTextAndFetchesNothing()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString name =
            QStringLiteral("<img src=https://widget-name.invalid/p.png>");
        QVERIFY(h.rows({widget(QStringLiteral("w1"),
                               QStringLiteral("https://meet.example.org/standup"),
                               name)},
                       1));
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());

        QQuickItem *label = h.item(QStringLiteral("widgetSheetName"));
        QVERIFY(label);
        QCOMPARE(label->property("textFormat").toInt(), 0);
        QCOMPARE(label->property("text").toString(), name);
        settle(300);
        const QStringList urls = h.log.all();
        QVERIFY2(urls.isEmpty(), qPrintable(urls.join(QLatin1Char(' '))));
    }

    void narrowSheetKeepsBothButtonsInside()
    {
        SheetHarness h;
        QVERIFY(h.build());
        const QString first = QStringLiteral("https://meet.example.org/first");
        const QString second = QStringLiteral("https://calls.example.net/second");
        QVERIFY(h.rows({widget(QStringLiteral("w1"), first)}, 1));
        h.quick->resize(320, 640);
        QTRY_COMPARE(h.quick->width(), 320);
        settle();
        QVERIFY(h.openRow(0));
        QTRY_VERIFY(h.sheet->property("visible").toBool());
        QQuickItem *content = h.content();
        QVERIFY(content);
        QQuickItem *open = h.item(QStringLiteral("widgetSheetOpen"));
        QQuickItem *cancel = h.item(QStringLiteral("widgetSheetCancel"));
        QQuickItem *review = h.item(QStringLiteral("widgetSheetReview"));
        QVERIFY(open);
        QVERIFY(cancel);
        QVERIFY(review);

        QString why;
        QTRY_VERIFY(open->isVisible() && cancel->isVisible());
        QTRY_VERIFY(!review->isVisible());
        QTRY_VERIFY2(h.allInside(&why),
                     qPrintable(QStringLiteral("fresh: %1").arg(why)));

        const QString reviewed = h.ticket();
        QVERIFY(h.rows({widget(QStringLiteral("w1"), second,
                               QStringLiteral("Standup"),
                               {}, {QStringLiteral("connection")})},
                       1));
        QVERIFY(h.press(open));
        settle();
        QCOMPARE(h.opens, 0);
        QTRY_COMPARE(h.notice(), h.widgets.openOutcomeText(
                                    QStringLiteral("changed")));
        QTRY_VERIFY(review->isVisible());
        QVERIFY(!open->isVisible());
        why.clear();
        QTRY_VERIFY2(h.allInside(&why),
                     qPrintable(QStringLiteral("changed: %1").arg(why)));

        QVERIFY(h.press(review));
        settle();
        QTRY_VERIFY(open->isVisible());
        QVERIFY(!review->isVisible());
        QVERIFY(h.ticket() != reviewed);
        why.clear();
        QTRY_VERIFY2(h.allInside(&why),
                     qPrintable(QStringLiteral("reviewed: %1").arg(why)));

        QVERIFY(h.press(open));
        settle();
        QCOMPARE(h.opens, 1);
        QCOMPARE(h.opened.value(0), second);
    }

    void anEmptyRoomSaysThereAreNoWidgets()
    {
        PanelHarness h;
        QVERIFY(h.build(true, {}));
        QQuickItem *empty = h.item(QStringLiteral("roomInfoNoWidgets"));
        QVERIFY(empty);
        QTRY_VERIFY(empty->isVisible());
        QCOMPARE(empty->property("text").toString(),
                 QStringLiteral("No widgets in this room."));
        QQuickItem *unsupported =
            h.item(QStringLiteral("roomInfoWidgetsUnsupported"));
        QVERIFY(unsupported);
        QVERIFY(!unsupported->isVisible());
        QVERIFY(h.visibleItems(QStringLiteral("roomInfoOpenWidget")).isEmpty());
    }

    void anUnsupportedWrapperRowShowsItsReasonAndNoOpenButton()
    {
        PanelHarness h;
        const QString reason = QStringLiteral("jitsi_wrapper_unsupported");
        QVERIFY(h.build(true,
                        {widget(QStringLiteral("w1"),
                                QStringLiteral("https://element.example/widgets/"
                                               "jitsi.html#conferenceId=room"),
                                QStringLiteral("Element call"), reason)}));
        const QString expected = h.controller->widgets()->refusalText(reason);
        QTRY_VERIFY(h.visibleTexts().contains(expected));
        QQuickItem *empty = h.item(QStringLiteral("roomInfoNoWidgets"));
        QVERIFY(empty);
        QVERIFY(!empty->isVisible());
        QVERIFY(h.visibleItems(QStringLiteral("roomInfoOpenWidget")).isEmpty());
    }

    void anUnsupportedBuildSaysSoInsteadOfClaimingAnEmptyRoom()
    {
        PanelHarness h;
        QVERIFY(h.build(false, {}));
        QVERIFY(!h.controller->roomInfo()->supported());
        QVERIFY(!h.controller->widgets()->supported());
        QQuickItem *unsupported =
            h.item(QStringLiteral("roomInfoWidgetsUnsupported"));
        QVERIFY(unsupported);
        QTRY_VERIFY(unsupported->isVisible());
        QCOMPARE(unsupported->property("text").toString(),
                 QStringLiteral("Widgets are not supported by this build."));
        QQuickItem *empty = h.item(QStringLiteral("roomInfoNoWidgets"));
        QVERIFY(empty);
        QVERIFY(!empty->isVisible());
    }
};

QTEST_MAIN(WidgetOpenSheetQmlTest)
#include "WidgetOpenSheetQmlTest.moc"
