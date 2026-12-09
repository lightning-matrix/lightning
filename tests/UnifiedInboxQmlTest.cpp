#include <QtTest/QtTest>

#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QRectF>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>
#include <utility>

#include "accounts/RustBridgeApi.h"
#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "models/AccountActivityModel.h"
#include "models/UnifiedInboxModel.h"
#include "support/LabsQmlFixture.h"

namespace {

const QString kAlice = QStringLiteral("@alice:hs1.example");
const QString kBob = QStringLiteral("@bob:hs2.example");
const QString kCarol = QStringLiteral("@carol:hs3.example");
const QString kRoom = QStringLiteral("!bobroom:hs2.example");

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 620
    height: 400
    visible: true
    color: AppTheme.background
    property int opened: 0
    UnifiedInboxSection {
        objectName: "section"
        width: 600
        onEntryOpened: win.opened++
    }
}
)QML";

QQuickItem *findItem(QQuickItem *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    const auto children = root->childItems();
    for (QQuickItem *child : children) {
        if (QQuickItem *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

UnifiedInboxModel::Entry makeEntry(qint64 timestampMs, const QString &eventId)
{
    UnifiedInboxModel::Entry e;
    e.accountUserId = kBob;
    e.accountLabel = QStringLiteral("bob (home)");
    e.roomId = kRoom;
    e.roomName = QStringLiteral("Bob's room");
    e.senderId = QStringLiteral("@dave:hs2.example");
    e.senderName = QStringLiteral("Dave");
    e.preview = QStringLiteral("are you there?");
    e.eventId = eventId;
    e.timestampMs = timestampMs;
    return e;
}

QByteArray sceneSource(int sectionWidth, int windowWidth, bool rtl)
{
    return QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: %1
    height: 420
    visible: true
    color: AppTheme.background
    LayoutMirroring.enabled: %2
    LayoutMirroring.childrenInherit: %2
    property int opened: 0
    UnifiedInboxSection {
        objectName: "section"
        width: %3
        onEntryOpened: win.opened++
    }
}
)QML")
        .arg(windowWidth)
        .arg(rtl ? QStringLiteral("true") : QStringLiteral("false"))
        .arg(sectionWidth)
        .toUtf8();
}

class FakeAccountsObject final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QStringList knownUserIds READ knownUserIds CONSTANT)

public:
    explicit FakeAccountsObject(QStringList ids)
        : m_ids(std::move(ids))
    {
    }
    QStringList knownUserIds() const { return m_ids; }

private:
    QStringList m_ids;
};

class FakeSettingsObject final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString clockTimeFormat READ clockTimeFormat CONSTANT)

public:
    QString clockTimeFormat() const { return QStringLiteral("HH:mm"); }
};

class FakeInboxApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(UnifiedInboxModel *unifiedInbox READ unifiedInbox CONSTANT)
    Q_PROPERTY(AccountActivityModel *accountActivity READ activity CONSTANT)
    Q_PROPERTY(QObject *accounts READ accountsObject CONSTANT)
    Q_PROPERTY(QObject *settings READ settingsObject CONSTANT)
    Q_PROPERTY(bool liveAccountsLabsAvailable READ liveAccountsLabsAvailable CONSTANT)
    Q_PROPERTY(bool liveAccountsActive READ liveAccountsActive CONSTANT)
    Q_PROPERTY(int liveAccountCount READ liveAccountCount CONSTANT)

public:
    explicit FakeInboxApp(int liveCount)
        : m_accounts({ kAlice, kBob, kCarol })
        , m_inbox(&m_activity)
        , m_liveCount(liveCount)
    {
        m_activity.setActiveUserId(kAlice);
        m_activity.setLiveState(kBob, AccountActivityModel::Running);
    }

    UnifiedInboxModel *unifiedInbox() { return &m_inbox; }
    AccountActivityModel *activity() { return &m_activity; }
    QObject *accountsObject() { return &m_accounts; }
    QObject *settingsObject() { return &m_settings; }
    bool liveAccountsLabsAvailable() const { return true; }
    bool liveAccountsActive() const { return true; }
    int liveAccountCount() const { return m_liveCount; }
    UnifiedInboxModel *inbox() { return &m_inbox; }

    Q_INVOKABLE bool openUnifiedInboxEntry(const QString &accountUserId,
                                           const QString &roomId,
                                           const QString &eventId,
                                           const QString &threadRootId)
    {
        ++openCalls;
        lastAccount = accountUserId;
        lastRoom = roomId;
        lastEvent = eventId;
        lastThreadRoot = threadRootId;
        return true;
    }
    Q_INVOKABLE void showSettingsSection(const QString &) {}

    int openCalls = 0;
    QString lastAccount;
    QString lastRoom;
    QString lastEvent;
    QString lastThreadRoot;

private:
    FakeAccountsObject m_accounts;
    FakeSettingsObject m_settings;
    AccountActivityModel m_activity;
    UnifiedInboxModel m_inbox;
    int m_liveCount = 2;
};

}

class UnifiedInboxQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    labsqml::InertRustBridge m_bridge;

    struct Scene {
        std::unique_ptr<QQmlEngine> engine;
        std::unique_ptr<QObject> stubApp;
        std::unique_ptr<QObject> root;
        QQuickItem *section() const
        {
            auto *window = qobject_cast<QQuickWindow *>(root.get());
            return window ? findItem(window->contentItem(), QStringLiteral("section"))
                          : nullptr;
        }
    };

    std::unique_ptr<Scene> makeSceneInEngine(std::unique_ptr<QQmlEngine> engine,
                                             QObject *app,
                                             std::unique_ptr<QObject> stub = {},
                                             const QByteArray &source = QByteArray(kScene),
                                             qreal textScale = 1.0)
    {
        auto s = std::make_unique<Scene>();
        s->engine = std::move(engine);
        if (textScale != 1.0) {
            auto *theme = s->engine->singletonInstance<QObject *>(
                QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
            if (theme)
                theme->setProperty("textScale", textScale);
        }
        s->engine->rootContext()->setContextProperty(QStringLiteral("app"), app);
        s->stubApp = std::move(stub);
        QQmlComponent component(s->engine.get());
        component.setData(source, QUrl(QStringLiteral("unifiedinbox.qml")));
        s->root.reset(component.create());
        if (!s->root) {
            qWarning().noquote() << component.errorString();
            return nullptr;
        }
        auto *window = qobject_cast<QQuickWindow *>(s->root.get());
        if (!window || !QTest::qWaitForWindowExposed(window))
            return nullptr;
        return s;
    }

    std::unique_ptr<Scene> makeScene(QObject *app,
                                     const QByteArray &source = QByteArray(kScene),
                                     qreal textScale = 1.0)
    {
        return makeSceneInEngine(std::make_unique<QQmlEngine>(), app, {}, source, textScale);
    }

    std::unique_ptr<Scene> makeEmptyInboxScene()
    {
        auto engine = std::make_unique<QQmlEngine>();
        QQmlComponent stubComp(engine.get());
        stubComp.setData(R"QML(
import QtQuick
QtObject {
    property var settings: QtObject { property string clockTimeFormat: "hh:mm" }
    property var unifiedInbox: ListModel { }
    property var accounts: QtObject {
        property list<string> knownUserIds: ["@alice:hs1.example", "@bob:hs2.example"]
    }
    property bool liveAccountsLabsAvailable: true
    property bool liveAccountsActive: true
    property var accountActivity: QtObject { property bool hasRunningBackgroundAccount: true }
    function showSettingsSection(s) {}
}
)QML",
                          QUrl());
        std::unique_ptr<QObject> stub(stubComp.create());
        if (!stub) {
            qWarning().noquote() << stubComp.errorString();
            return nullptr;
        }
        QObject *const raw = stub.get();
        return makeSceneInEngine(std::move(engine), raw, std::move(stub));
    }

    AppController *liveController()
    {
        lightning::accounts::setRustBridgeApiForTest(&m_bridge);
        auto *controller = labsqml::makeController(true, { kAlice, kBob });
        controller->switchToAccount(kAlice);
        if (!QTest::qWaitFor([controller] { return !controller->accountSwitching(); }))
            return controller;
        controller->settings()->setLabsConcurrentAccounts(true);
        QTest::qWaitFor([controller] { return controller->liveAccountsActive(); });
        return controller;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("unified-inbox-qml-test"));
    }

    void cleanup()
    {
        lightning::accounts::setRustBridgeApiForTest(nullptr);
        labsqml::setHiddenSwitch(false);
        QSettings().clear();
    }

    void withLabsOffTheSectionSaysWhereToTurnItOn()
    {
        std::unique_ptr<AppController> controller(
            labsqml::makeController(true, { kAlice, kBob }));
        QVERIFY(!controller->liveAccountsActive());
        QVERIFY(controller->unifiedInbox() == nullptr);
        auto s = makeScene(controller.get());
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QVERIFY(section->property("hasContent").toBool());
        QQuickItem *hint = findItem(section, QStringLiteral("unifiedInboxHint"));
        QVERIFY(hint);
        QVERIFY(hint->isVisible());
        QVERIFY(!findItem(section, QStringLiteral("unifiedInboxList"))->isVisible());
    }

    void withLiveAccountsButNoRowsTheSectionStillExplainsItself()
    {
        auto s = makeEmptyInboxScene();
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QVERIFY(section->property("hasContent").toBool());
        QQuickItem *header = findItem(section, QStringLiteral("unifiedInboxHeader"));
        QVERIFY(header);
        QVERIFY(header->isVisible());
        QQuickItem *empty = findItem(section, QStringLiteral("unifiedInboxNothingNew"));
        QVERIFY(empty);
        QVERIFY(empty->isVisible());
        QVERIFY(!empty->property("text").toString().isEmpty());
        QVERIFY(!findItem(section, QStringLiteral("unifiedInboxList"))->isVisible());
        QVERIFY(!findItem(section, QStringLiteral("unifiedInboxHint"))->isVisible());
    }

    void aRowShowsItsAccountAndAClickSwitchesAndOpens()
    {
        std::unique_ptr<AppController> controller(liveController());
        QVERIFY(controller->liveAccountsActive());
        QCOMPARE(controller->settings()->activeAccountUserId(), kAlice);
        AccountActivityModel *activity = controller->accountActivity();
        UnifiedInboxModel *inbox = controller->unifiedInbox();
        QVERIFY(activity && inbox);
        // The pool's epoch gate is UnifiedInboxModelTest's; this suite tests
        // presentation and routing.
        inbox->setEpochSource({});
        activity->setLiveState(kBob, AccountActivityModel::Starting);

        auto s = makeScene(controller.get());
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QVERIFY2(findItem(section, QStringLiteral("unifiedInboxHint"))->isVisible(),
                 "Labs on but only one account live: say how to add more");

        activity->setLiveState(kBob, AccountActivityModel::Running);
        UnifiedInboxModel::Entry e;
        e.accountUserId = kBob;
        e.accountLabel = QStringLiteral("bob (home)");
        e.roomId = kRoom;
        e.roomName = QStringLiteral("Bob's room");
        e.senderId = QStringLiteral("@dave:hs2.example");
        e.senderName = QStringLiteral("Dave");
        e.preview = QStringLiteral("are you there?");
        e.eventId = QStringLiteral("$ev1");
        e.timestampMs = QDateTime::currentMSecsSinceEpoch();
        QVERIFY(inbox->add(0, e));
        QVERIFY2(!inbox->add(0, [&] { auto a = e; a.accountUserId = kAlice;
                                      a.eventId = QStringLiteral("$a"); return a; }()),
                 "the foreground account's events are not 'other accounts'");

        QTRY_VERIFY(!findItem(section, QStringLiteral("unifiedInboxHint"))->isVisible());
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr
                    && row->isVisible() && row->height() > 0);
        QQuickItem *label = findItem(row, QStringLiteral("unifiedInboxAccountLabel"));
        QVERIFY(label);
        QCOMPARE(label->property("text").toString(), QStringLiteral("bob (home)"));
        QVERIFY(label->isVisible() && label->width() > 0);

        QSignalSpy routed(controller.get(), &AppController::notificationOpenRequested);
        auto *window = qobject_cast<QQuickWindow *>(s->root.get());
        const QPointF centre = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centre.toPoint());
        QTRY_COMPARE(s->root->property("opened").toInt(), 1);
        QVERIFY(routed.size() >= 1);
        QTRY_COMPARE(controller->settings()->activeAccountUserId(), kBob);
        QTRY_COMPARE(inbox->count(), 0);
    }

    void theForegroundAccountIsNotRoutedAgain()
    {
        std::unique_ptr<AppController> controller(liveController());
        QVERIFY(controller->liveAccountsActive());
        QVERIFY(!controller->openUnifiedInboxEntry(kAlice, kRoom, QString(), QString()));
        QVERIFY(!controller->openUnifiedInboxEntry(kBob, QString(), QString(), QString()));
    }

    void keyboardNavigationAndActivationOpenTheRow()
    {
        FakeInboxApp app(2);
        QVERIFY(app.inbox()->add(0, makeEntry(1000, QStringLiteral("$ev1"))));
        QVERIFY(app.inbox()->add(0, makeEntry(2000, QStringLiteral("$ev2"))));
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *list = findItem(section, QStringLiteral("unifiedInboxList"));
        QVERIFY(list);
        QVERIFY2(list->property("activeFocusOnTab").toBool(),
                 "the inbox list is not reachable with Tab");
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr);
        auto *window = qobject_cast<QQuickWindow *>(s->root.get());
        QVERIFY(window);

        list->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 1);

        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(app.openCalls, 1);
        QCOMPARE(app.lastAccount, kBob);
        QCOMPARE(app.lastRoom, kRoom);
        QCOMPARE(app.lastEvent, QStringLiteral("$ev1"));

        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(app.openCalls, 2);
        QCOMPARE(app.lastEvent, QStringLiteral("$ev1"));

        auto *currentRow = qvariant_cast<QQuickItem *>(list->property("currentItem"));
        QVERIFY(currentRow);
        QQuickItem *ring = findItem(currentRow, QStringLiteral("unifiedInboxRowFocusRing"));
        QVERIFY(ring);
        QTRY_VERIFY2(ring->isVisible(), "the current row has no visible focus ring");
    }

    void theAccessibleNameCarriesTheAccountAndRoom()
    {
        FakeInboxApp app(2);
        QVERIFY(app.inbox()->add(0, makeEntry(1000, QStringLiteral("$ev1"))));
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr);
        const QString name = row->property("a11yName").toString();
        QVERIFY2(name.contains(QStringLiteral("bob (home)")), qPrintable(name));
        QVERIFY2(name.contains(QStringLiteral("Bob's room")), qPrintable(name));
        QVERIFY2(name.contains(QChar(0x2068)), qPrintable(name));
    }

    void untrustedRoomAndPreviewUsePlainText()
    {
        FakeInboxApp app(2);
        UnifiedInboxModel::Entry e = makeEntry(1000, QStringLiteral("$ev1"));
        e.roomName = QStringLiteral("<b>not markup</b>");
        e.senderName = QStringLiteral("<script>x</script>");
        e.preview = QStringLiteral("<img src=x onerror=alert(1)>");
        QVERIFY(app.inbox()->add(0, e));
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr);
        QQuickItem *room = findItem(row, QStringLiteral("unifiedInboxRoomName"));
        QQuickItem *preview = findItem(row, QStringLiteral("unifiedInboxPreview"));
        QVERIFY(room && preview);
        QCOMPARE(room->property("textFormat").toInt(), 0);
        QCOMPARE(room->property("text").toString(), e.roomName);
        QCOMPARE(preview->property("textFormat").toInt(), 0);
        QVERIFY2(preview->property("text").toString().contains(e.preview),
                 qPrintable(preview->property("text").toString()));
    }

    void undecryptableRowsShowTheEncryptedPlaceholder()
    {
        FakeInboxApp app(2);
        UnifiedInboxModel::Entry e = makeEntry(1000, QStringLiteral("$ev1"));
        e.undecryptable = true;
        e.preview = QStringLiteral("raw-ciphertext-must-not-show");
        QVERIFY(app.inbox()->add(0, e));
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr);
        QQuickItem *preview = findItem(row, QStringLiteral("unifiedInboxPreview"));
        QVERIFY(preview);
        const QString text = preview->property("text").toString();
        QCOMPARE(text, QStringLiteral("Encrypted message"));
        QVERIFY2(!text.contains(QStringLiteral("ciphertext")), qPrintable(text));
        QVERIFY(!text.isEmpty());
    }

    void rtlLayoutKeepsTheSenderAndPreviewIsolated()
    {
        FakeInboxApp app(2);
        const QString sender = QString::fromUtf8("ديف");
        UnifiedInboxModel::Entry e = makeEntry(1000, QStringLiteral("$ev1"));
        e.senderName = sender;
        e.preview = QString(QChar(0x202E)) + QStringLiteral("latin @server:example")
                    + QString(QChar(0x2069)) + QStringLiteral("!");
        QVERIFY(app.inbox()->add(0, e));
        auto s = makeScene(&app, sceneSource(600, 620, true));
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr);
        const QString body = row->property("bodyText").toString();
        QVERIFY2(body.contains(QString(QChar(0x2068)) + sender + QString(QChar(0x2069))),
                 qPrintable(body));
        const QString cleaned = QStringLiteral("latin @server:example!");
        QVERIFY2(body.contains(QString(QChar(0x2068)) + cleaned + QString(QChar(0x2069))),
                 qPrintable(body));
        QVERIFY2(!body.contains(QChar(0x202E)), qPrintable(body));
        QCOMPARE(body.count(QChar(0x2069)), 2);
        const QString name = row->property("a11yName").toString();
        QVERIFY2(name.contains(QChar(0x2068)), qPrintable(name));
        QQuickItem *preview = findItem(row, QStringLiteral("unifiedInboxPreview"));
        QVERIFY(preview);
        QCOMPARE(preview->property("textFormat").toInt(), 0);
    }

    void noBackgroundAccountsStateIsNotAnEmptyInbox()
    {
        FakeInboxApp app(1);
        app.activity()->setLiveState(kBob, AccountActivityModel::Starting);
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *hint = findItem(section, QStringLiteral("unifiedInboxHint"));
        QQuickItem *nothing = findItem(section, QStringLiteral("unifiedInboxNothingNew"));
        QVERIFY(hint);
        QVERIFY(nothing);
        QTRY_VERIFY(hint->isVisible());
        const QString text = hint->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("No background accounts")), qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("No messages"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY(!nothing->isVisible());
        QVERIFY(section->property("hasContent").toBool());
    }

    void theEmptyStateFollowsTheBackgroundAccountLiveState()
    {
        FakeInboxApp app(1);
        app.activity()->setLiveState(kBob, AccountActivityModel::Starting);
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *hint = findItem(section, QStringLiteral("unifiedInboxHint"));
        QQuickItem *nothing = findItem(section, QStringLiteral("unifiedInboxNothingNew"));
        QVERIFY(hint);
        QVERIFY(nothing);
        QTRY_VERIFY(hint->isVisible());
        QVERIFY(!nothing->isVisible());

        app.activity()->setLiveState(kBob, AccountActivityModel::Running);
        QTRY_VERIFY(nothing->isVisible());
        QTRY_VERIFY(!hint->isVisible());
        QVERIFY2(nothing->property("text").toString()
                     .contains(QStringLiteral("Nothing new from your other accounts")),
                 qPrintable(nothing->property("text").toString()));
    }

    void nothingNewStateNamesTheOtherAccounts()
    {
        FakeInboxApp app(2);
        auto s = makeScene(&app);
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *hint = findItem(section, QStringLiteral("unifiedInboxHint"));
        QQuickItem *nothing = findItem(section, QStringLiteral("unifiedInboxNothingNew"));
        QVERIFY(hint);
        QVERIFY(nothing);
        QTRY_VERIFY(nothing->isVisible());
        const QString text = nothing->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("Nothing new from your other accounts")),
                 qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("No messages"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY(!hint->isVisible());
        QVERIFY(section->property("hasContent").toBool());
    }

    void narrowPanelAndLargeTextStayInsideThePanel()
    {
        FakeInboxApp app(2);
        UnifiedInboxModel::Entry e = makeEntry(1000, QStringLiteral("$ev1"));
        e.accountLabel = QStringLiteral("a very long account display name for the narrow check");
        e.roomName = QStringLiteral("a room name far longer than a narrow panel can show in one line");
        e.senderName = QStringLiteral("Someone With A Very Long Name");
        e.preview = QStringLiteral("a preview long enough to need eliding in the narrow panel");
        QVERIFY(app.inbox()->add(0, e));
        auto s = makeScene(&app, sceneSource(320, 380, false), 1.6);
        QVERIFY(s);
        auto *theme = s->engine->singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme);
        QCOMPARE(theme->property("textScale").toReal(), 1.6);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr
                    && row->width() > 0);
        QVERIFY2(row->width() <= section->width() + 0.5,
                 qPrintable(QStringLiteral("row %1 > panel %2")
                                .arg(row->width()).arg(section->width())));
        const QStringList names = {
            QStringLiteral("unifiedInboxAccountChip"),
            QStringLiteral("unifiedInboxAccountLabel"),
            QStringLiteral("unifiedInboxRoomName"),
            QStringLiteral("unifiedInboxTime"),
            QStringLiteral("unifiedInboxPreview"),
        };
        for (const QString &name : names) {
            QQuickItem *item = findItem(row, name);
            QVERIFY2(item, qPrintable(name));
            QVERIFY2(item->width() > 0,
                     qPrintable(QStringLiteral("%1 width is zero").arg(name)));
            const QRectF rect(item->mapToItem(section, QPointF(0, 0)), item->size());
            QVERIFY2(rect.left() >= -0.5, qPrintable(name));
            QVERIFY2(rect.right() <= section->width() + 0.5,
                     qPrintable(QStringLiteral("%1 right %2 > panel %3")
                                    .arg(name).arg(rect.right()).arg(section->width())));
        }
    }

    void selectingARowLeavesLabsAndKeepRunningSettingsAlone()
    {
        std::unique_ptr<AppController> controller(liveController());
        QVERIFY(controller->liveAccountsActive());
        AccountActivityModel *activity = controller->accountActivity();
        UnifiedInboxModel *inbox = controller->unifiedInbox();
        QVERIFY(activity && inbox);
        inbox->setEpochSource({});
        activity->setLiveState(kBob, AccountActivityModel::Running);
        QVERIFY(inbox->add(0, makeEntry(QDateTime::currentMSecsSinceEpoch(),
                                       QStringLiteral("$ev1"))));
        auto s = makeScene(controller.get());
        QVERIFY(s);
        QQuickItem *section = s->section();
        QVERIFY(section);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findItem(section, QStringLiteral("unifiedInboxRow"))) != nullptr
                    && row->isVisible());
        SettingsManager *settings = controller->settings();
        const bool labs = settings->labsConcurrentAccounts();
        const bool warm = settings->labsConcurrentAccountsWarmSlot();
        const QStringList keepRunning = settings->keepRunningUserIds();
        auto *window = qobject_cast<QQuickWindow *>(s->root.get());
        QVERIFY(window);
        const QPointF centre = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centre.toPoint());
        QTRY_COMPARE(settings->activeAccountUserId(), kBob);
        QCOMPARE(settings->labsConcurrentAccounts(), labs);
        QCOMPARE(settings->labsConcurrentAccountsWarmSlot(), warm);
        QCOMPARE(settings->keepRunningUserIds(), keepRunning);
    }
};

QTEST_MAIN(UnifiedInboxQmlTest)
#include "UnifiedInboxQmlTest.moc"
