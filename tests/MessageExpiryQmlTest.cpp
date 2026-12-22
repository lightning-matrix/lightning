// Remove later (Labs): entry points, the schedule dialog, the pending list
// and the question asked when the feature is turned off with jobs waiting.

#include <QtTest/QtTest>

#include <QDateTime>
#include <QFile>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSettings>
#include <QVariantList>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/BulkRedactionController.h"
#include "app/MessageExpiryController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/ActivityModel.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;

QString readQml(const QString &name)
{
    QFile f(QStringLiteral(QML_DIR "/") + name);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.readAll());
}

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

template <typename T>
T *waitChild(QObject *parent, const QString &name)
{
    T *found = nullptr;
    QTest::qWaitFor([&] {
        found = parent ? parent->findChild<T *>(name) : nullptr;
        return found != nullptr;
    }, kSignalTimeoutMs);
    return found;
}

bool login(AppController &controller, const QString &user)
{
    QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
    controller.auth()->login(QStringLiteral("https://mock.local"), user,
                             QStringLiteral("unused"));
    return spy.wait(kSignalTimeoutMs);
}

QString firstRoomId(AppController &controller)
{
    if (controller.roomList()->rowCount() == 0)
        return {};
    return controller.roomList()
        ->data(controller.roomList()->index(0, 0), RoomListModel::RoomIdRole)
        .toString();
}

TimelineEvent message(const QString &roomId, const QString &id,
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

void seed(AppController &controller, const QString &roomId,
          const QList<TimelineEvent> &events,
          const QString &timelineId = {})
{
    auto *mock = controller.findChild<MockMatrixClient *>();
    QVERIFY(mock);
    if (timelineId.isEmpty())
        controller.setCurrentRoomId(roomId);
    mock->resetTimelineForTest(timelineId.isEmpty() ? roomId : timelineId,
                               events, 0);
    if (timelineId.isEmpty())
        QTRY_VERIFY_WITH_TIMEOUT(controller.timeline()->rowCount()
                                     == events.size(),
                                 kSignalTimeoutMs);
}

void enableExpiry(AppController &controller, MockMatrixClient *mock)
{
    mock->setScheduledRedactionSupportedForTest(true);
    mock->setConnectionStateForTest(MatrixClient::Syncing);
    controller.settings()->setLabsMessageExpiry(true);
    QVERIFY(controller.messageExpiry()->enabled());
}

QVariantMap baseFixture(const TimelineEvent &event, bool own)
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

struct Delegate {
    std::unique_ptr<QQmlApplicationEngine> engine;
    std::unique_ptr<QQuickWindow> window;
    QQuickItem *root = nullptr;
};

bool buildDelegate(AppController &controller, const QVariantMap &fixture,
                   Delegate &out)
{
    out.engine = std::make_unique<QQmlApplicationEngine>();
    out.engine->rootContext()->setContextProperty("app", &controller);
    out.engine->rootContext()->setContextProperty("model", fixture);
    QSignalSpy created(out.engine.get(), &QQmlApplicationEngine::objectCreated);
    out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                               QStringLiteral("MessageDelegate"));
    if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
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

QObject *openMenu(Delegate &d)
{
    QMetaObject::invokeMethod(d.root, "openContextMenu", Q_ARG(QVariant, 10),
                              Q_ARG(QVariant, 10), Q_ARG(QVariant, false));
    auto *menu = d.root->findChild<QObject *>(
        QStringLiteral("messageContextMenu"));
    if (!menu)
        return nullptr;
    for (int waited = 0; !menu->property("opened").toBool()
                         && waited < kSignalTimeoutMs; waited += 20)
        QTest::qWait(20);
    return menu->property("opened").toBool() ? menu : nullptr;
}

QObject *openExpiryDialogFromMenu(Delegate &d)
{
    QObject *menu = openMenu(d);
    if (!menu)
        return nullptr;
    QObject *item = menu->findChild<QObject *>(
        QStringLiteral("removeLaterMenuItem"));
    if (!item || !item->property("offered").toBool())
        return nullptr;
    QMetaObject::invokeMethod(item, "triggered");
    QObject *dialog = d.root->findChild<QObject *>(
        QStringLiteral("messageExpiryDialog"));
    for (int waited = 0; (!dialog || !dialog->property("visible").toBool())
                         && waited < kSignalTimeoutMs; waited += 20) {
        QTest::qWait(20);
        dialog = d.root->findChild<QObject *>(
            QStringLiteral("messageExpiryDialog"));
    }
    return dialog && dialog->property("visible").toBool() ? dialog : nullptr;
}

struct Scene {
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QQuickWindow> window;
    QQuickItem *content = nullptr;
};

QString cardScene(int width, bool rtl, qreal textScale)
{
    return QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ApplicationWindow {
    objectName: "expiryScene"
    width: %1
    height: 900
    visible: true
    color: AppTheme.background
    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 8
        LayoutMirroring.enabled: %2
        LayoutMirroring.childrenInherit: true
        LabsMessageExpiryCard {
            objectName: "expiryCard"
            Layout.fillWidth: true
        }
    }
    Component.onCompleted: AppTheme.textScale = %3
}
)QML").arg(width).arg(rtl ? QStringLiteral("true") : QStringLiteral("false"))
        .arg(textScale);
}

QString dialogScene(int width, qreal textScale)
{
    return QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ApplicationWindow {
    objectName: "expiryDialogScene"
    width: %1
    height: 900
    visible: true
    color: AppTheme.background
    MessageExpiryDialog {
        objectName: "expiryDialog"
    }
    Component.onCompleted: AppTheme.textScale = %2
}
)QML").arg(width).arg(textScale);
}

bool buildScene(AppController &controller, const QString &scene, Scene &out)
{
    out.engine = std::make_unique<QQmlEngine>();
    out.engine->rootContext()->setContextProperty("app", &controller);
    QQmlComponent component(out.engine.get());
    component.setData(scene.toUtf8(), QUrl(QStringLiteral("expiry-scene.qml")));
    QObject *object = component.create();
    if (!object)
        return false;
    out.window.reset(qobject_cast<QQuickWindow *>(object));
    if (!out.window)
        return false;
    out.content = out.window->contentItem();
    return QTest::qWaitForWindowExposed(out.window.get());
}

bool isControl(const QByteArray &cls)
{
    return cls.contains("Button") || cls.contains("Switch")
        || cls.contains("TextField") || cls.contains("ComboBox");
}

void controlsOutside(QQuickItem *item, QQuickItem *space, QStringList &out)
{
    if (!item || !item->isVisible() || item->opacity() <= 0.01)
        return;
    const QByteArray cls = item->metaObject()->className();
    if (isControl(cls) && item->width() > 0 && item->height() > 0) {
        const QRectF r = space->mapRectFromItem(
            item, QRectF(0, 0, item->width(), item->height()));
        if (r.left() < -1.0 || r.right() > space->width() + 1.0)
            out << QStringLiteral("%1 [%2..%3 of %4]")
                       .arg(item->objectName()).arg(qRound(r.left()))
                       .arg(qRound(r.right())).arg(qRound(space->width()));
    }
    for (QQuickItem *child : item->childItems())
        controlsOutside(child, space, out);
}

QObject *removalRow(QObject *root, const QString &eventId)
{
    if (!root)
        return nullptr;
    QList<QObject *> rows;
    const QList<QObject *> all = root->findChildren<QObject *>();
    for (QObject *object : all) {
        if (object->property("scheduledEventId").isValid())
            rows.append(object);
    }
    if (rows.isEmpty()) {
        QObject *repeater = root->findChild<QObject *>(
            QStringLiteral("labsMessageExpiryRows"));
        const int count = repeater ? repeater->property("count").toInt() : 0;
        for (int i = 0; i < count; ++i) {
            QQuickItem *item = nullptr;
            if (QMetaObject::invokeMethod(repeater, "itemAt",
                                          Q_RETURN_ARG(QQuickItem *, item),
                                          Q_ARG(int, i))
                && item)
                rows.append(item);
        }
    }
    for (QObject *row : rows) {
        if (row->property("scheduledEventId").toString() == eventId)
            return row;
    }
    return rows.size() == 1 ? rows.first() : nullptr;
}

QString statusOf(QObject *root, const QString &eventId)
{
    QObject *row = removalRow(root, eventId);
    if (!row)
        return {};
    QObject *label = row->findChild<QObject *>(
        QStringLiteral("scheduledRemovalStatus"));
    return label ? label->property("text").toString() : QString{};
}

} // namespace

class MessageExpiryQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

    static void click(QObject *object)
    {
        QVERIFY(object);
        QVERIFY(QMetaObject::invokeMethod(object, "clicked"));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("message-expiry-qml-test"));
    }

    void cleanup()
    {
        QSettings().clear();
    }

    void menuItemNeedsLabsAndAnEligibleOwnRow()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-menu")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(roomId, QStringLiteral("$own:mock.local"),
                                          mock->currentUserId(),
                                          TimelineEvent::Sent);
        const TimelineEvent peer = message(roomId, QStringLiteral("$peer:mock.local"),
                                           QStringLiteral("@peer:mock.local"),
                                           TimelineEvent::Sent);
        seed(controller, roomId, {own, peer});

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(own, true), d));
        QObject *menu = openMenu(d);
        QVERIFY(menu);
        QObject *item = menu->findChild<QObject *>(
            QStringLiteral("removeLaterMenuItem"));
        QVERIFY(item);
        QVERIFY(!item->property("offered").toBool());

        enableExpiry(controller, mock);
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QObject *reopened = openMenu(d);
        QVERIFY(reopened);
        QObject *visibleItem = reopened->findChild<QObject *>(
            QStringLiteral("removeLaterMenuItem"));
        QVERIFY(visibleItem);
        QTRY_VERIFY(visibleItem->property("offered").toBool());
    }

    void menuItemIsHiddenForPeerEchoAndStateRows()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-hidden")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent peer = message(roomId, QStringLiteral("$peer:hidden"),
                                           QStringLiteral("@peer:mock.local"),
                                           TimelineEvent::Sent);
        TimelineEvent echo = message(roomId, QStringLiteral("$echo:hidden"),
                                     mock->currentUserId(),
                                     TimelineEvent::Sending);
        echo.isLocalEcho = true;
        const TimelineEvent state = message(roomId, QStringLiteral("$state:hidden"),
                                            mock->currentUserId(),
                                            TimelineEvent::Sent);
        TimelineEvent stateRow = state;
        stateRow.type = TimelineEvent::StateChange;
        seed(controller, roomId, {peer, echo, stateRow});
        enableExpiry(controller, mock);

        const auto itemVisible = [&](const QVariantMap &fixture) {
            Delegate d;
            if (!buildDelegate(controller, fixture, d))
                return QStringLiteral("no delegate");
            QObject *menu = openMenu(d);
            if (!menu)
                return QStringLiteral("no menu");
            QObject *item = menu->findChild<QObject *>(
                QStringLiteral("removeLaterMenuItem"));
            if (!item)
                return QStringLiteral("no item");
            return item->property("offered").toBool() ? QStringLiteral("visible")
                                                      : QStringLiteral("hidden");
        };

        QCOMPARE(itemVisible(baseFixture(peer, false)), QStringLiteral("hidden"));
        QVariantMap echoFixture = baseFixture(echo, true);
        echoFixture.insert(QStringLiteral("isLocalEcho"), true);
        QCOMPARE(itemVisible(echoFixture), QStringLiteral("hidden"));
        QCOMPARE(itemVisible(baseFixture(stateRow, true)), QStringLiteral("hidden"));
    }

    void dialogShowsAccountCountTimeAndLimitation()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-dialog")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(roomId,
                                          QStringLiteral("$own:dialog.local"),
                                          mock->currentUserId(),
                                          TimelineEvent::Sent);
        seed(controller, roomId, {own});
        enableExpiry(controller, mock);

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(own, true), d));
        QObject *dialog = openExpiryDialogFromMenu(d);
        QVERIFY2(dialog, "the Remove later dialog did not open");

        auto *account = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryAccount"));
        auto *count = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryCount"));
        auto *absolute = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryAbsolute"));
        auto *limitation = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryLimitation"));
        QVERIFY(account);
        QVERIFY(count);
        QVERIFY(absolute);
        QVERIFY(limitation);
        QVERIFY(account->property("text").toString().contains(
            mock->currentUserId()));
        QVERIFY(count->property("text").toString().contains(
            QStringLiteral("1")));
        QVERIFY(absolute->property("text").toString().contains(
            QStringLiteral("Removal due")));
        QVERIFY(limitation->property("text").toString().contains(
            QStringLiteral("Lightning asks the server")));

        QVERIFY(QMetaObject::invokeMethod(dialog, "selectPreset",
                                          Q_ARG(QVariant, QStringLiteral("1d"))));
        QObject *schedule = dialog->findChild<QObject *>(
            QStringLiteral("messageExpirySchedule"));
        QVERIFY(schedule);
        QVERIFY(schedule->property("enabled").toBool());
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        click(schedule);
        QCOMPARE(controller.messageExpiry()->pending().size(), 1);
        const QVariantMap job = controller.messageExpiry()->pending()
                                    .first().toMap();
        const qint64 due = job.value(QStringLiteral("dueUtcMs")).toLongLong();
        QVERIFY(due >= before + 24 * 60 * 60 * 1000 - 5000);
        QVERIFY(due <= before + 24 * 60 * 60 * 1000 + 60000);
        QCOMPARE(job.value(QStringLiteral("eventId")).toString(),
                 own.eventId);
        QTRY_COMPARE(dialog->property("resultStatus").toString(),
                     QStringLiteral("ok"));
        auto *result = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryResult"));
        QVERIFY(result);
        QTRY_VERIFY(result->property("visible").toBool());
        QVERIFY(result->property("text").toString().contains(
            QStringLiteral("Scheduled")));
    }

    void pastCustomTimeIsRefused()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-custom")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(roomId,
                                          QStringLiteral("$own:custom.local"),
                                          mock->currentUserId(),
                                          TimelineEvent::Sent);
        seed(controller, roomId, {own});
        enableExpiry(controller, mock);

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(own, true), d));
        QObject *dialog = openExpiryDialogFromMenu(d);
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "selectPreset",
                                          Q_ARG(QVariant, QStringLiteral("custom"))));
        auto *date = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryCustomDate"));
        auto *time = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryCustomTime"));
        QVERIFY(date);
        QVERIFY(time);
        const QDateTime past = QDateTime::currentDateTime().addDays(-2);
        date->setProperty("text", past.toString(QStringLiteral("yyyy-MM-dd")));
        time->setProperty("text", past.toString(QStringLiteral("HH:mm")));
        QTRY_VERIFY(!dialog->property("canSubmit").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog, "submit"));
        QCOMPARE(controller.messageExpiry()->pending().size(), 0);
        auto *invalid = dialog->findChild<QObject *>(
            QStringLiteral("messageExpiryCustomInvalid"));
        QVERIFY(invalid);
        QVERIFY(invalid->property("visible").toBool());
    }

    void resultTextDistinguishesFullPersistAndPartial()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-results")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent ownA = message(roomId, QStringLiteral("$own:a:results"),
                                           mock->currentUserId(),
                                           TimelineEvent::Sent);
        const TimelineEvent ownB = message(roomId, QStringLiteral("$own:b:results"),
                                           mock->currentUserId(),
                                           TimelineEvent::Sent);
        const TimelineEvent ownC = message(roomId, QStringLiteral("$own:c:results"),
                                           mock->currentUserId(),
                                           TimelineEvent::Sent);
        const TimelineEvent ownD = message(roomId, QStringLiteral("$own:d:results"),
                                           mock->currentUserId(),
                                           TimelineEvent::Sent);
        seed(controller, roomId, {ownA, ownB, ownC, ownD});
        enableExpiry(controller, mock);

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(ownA, true), d));
        QObject *dialog = openExpiryDialogFromMenu(d);
        QVERIFY(dialog);
        QObject *schedule = dialog->findChild<QObject *>(
            QStringLiteral("messageExpirySchedule"));
        QVERIFY(schedule);

        const auto openFor = [&](const QStringList &ids) {
            QVariantList list;
            for (const QString &id : ids)
                list.append(id);
            QVERIFY(QMetaObject::invokeMethod(
                dialog, "openFor", Q_ARG(QVariant, roomId),
                Q_ARG(QVariant, QVariant(list)),
                Q_ARG(QVariant, QString()),
                Q_ARG(QVariant, mock->currentUserId())));
            QTRY_VERIFY(dialog->property("visible").toBool());
            QTRY_VERIFY(schedule->property("visible").toBool());
        };

        const auto textFor = [&](const QVariantMap &result) {
            QVariant text;
            if (!QMetaObject::invokeMethod(
                    dialog, "resultTextFor", Q_RETURN_ARG(QVariant, text),
                    Q_ARG(QVariant, result)))
                return QString{};
            return text.toString();
        };

        // A batch filling the last slot keeps the inserted job and reports
        // both counts.
        controller.messageExpiry()->setStoreMaxJobsForTest(1);
        openFor({ownA.eventId, ownB.eventId});
        click(schedule);
        QTRY_COMPARE(dialog->property("resultStatus").toString(),
                     QStringLiteral("full"));
        const QString fullText = dialog->property("resultText").toString();
        QVERIFY(fullText.contains(QStringLiteral("1 of 2")));
        QVERIFY(fullText.contains(QStringLiteral("full")));
        QCOMPARE(controller.messageExpiry()->pending().size(), 1);
        QCOMPARE(controller.messageExpiry()->pending().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 ownA.eventId);
        controller.messageExpiry()->setStoreMaxJobsForTest(0);

        // A save failure after one insert reports the persisted count and
        // keeps the saved jobs.
        controller.messageExpiry()->setWriteFailureAfterForTest(1);
        openFor({ownC.eventId, ownD.eventId});
        click(schedule);
        QTRY_COMPARE(dialog->property("resultStatus").toString(),
                     QStringLiteral("persistFailed"));
        const QString failedText = dialog->property("resultText").toString();
        QVERIFY(failedText.contains(QStringLiteral("1 of 2")));
        QVERIFY(failedText.contains(QStringLiteral("stay scheduled")));
        QVERIFY(!failedText.contains(QStringLiteral("Nothing will be removed")));
        QCOMPARE(controller.messageExpiry()->pending().size(), 2);
        bool hasC = false;
        bool hasD = false;
        for (const QVariant &entry : controller.messageExpiry()->pending()) {
            const QString id = entry.toMap()
                .value(QStringLiteral("eventId")).toString();
            hasC = hasC || id == ownC.eventId;
            hasD = hasD || id == ownD.eventId;
        }
        QVERIFY(hasC);
        QVERIFY(!hasD);
        controller.messageExpiry()->setWriteFailureAfterForTest(-1);

        QVERIFY(textFor({{QStringLiteral("status"), QStringLiteral("partial")},
                         {QStringLiteral("scheduled"), 1},
                         {QStringLiteral("refused"), 1}})
                    .contains(QStringLiteral("1 of 2")));
    }

    void turningLabsOffAsksBeforeDroppingPendingJobs()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-off")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(roomId, QStringLiteral("$own:off.local"),
                                          mock->currentUserId(),
                                          TimelineEvent::Sent);
        seed(controller, roomId, {own});
        enableExpiry(controller, mock);
        const qint64 due = QDateTime::currentMSecsSinceEpoch() + 3600 * 1000;
        QCOMPARE(controller.messageExpiry()
                     ->schedule(roomId, {own.eventId}, {}, due)
                     .value(QStringLiteral("status")).toString(),
                 QStringLiteral("ok"));

        Scene scene;
        QVERIFY(buildScene(controller, cardScene(700, false, 1.0), scene));
        auto *card = waitChild<QQuickItem>(scene.window.get(),
                                          QStringLiteral("expiryCard"));
        QVERIFY(card);
        auto *switchItem = waitChild<QObject>(
            card, QStringLiteral("labsMessageExpirySwitch"));
        QVERIFY(switchItem);
        QVERIFY(QMetaObject::invokeMethod(switchItem, "toggled"));

        auto *offDialog = waitChild<QObject>(
            card, QStringLiteral("labsMessageExpiryOffDialog"));
        QVERIFY(offDialog);
        QTRY_VERIFY(offDialog->property("visible").toBool());
        QVERIFY(controller.settings()->labsMessageExpiry());
        QCOMPARE(controller.messageExpiry()->pending().size(), 1);

        auto *keep = offDialog->findChild<QObject *>(
            QStringLiteral("labsMessageExpiryKeepPaused"));
        QVERIFY(keep);
        click(keep);
        QTRY_VERIFY(!controller.settings()->labsMessageExpiry());
        QCOMPARE(controller.messageExpiry()->pending().size(), 1);

        controller.settings()->setLabsMessageExpiry(true);
        QTRY_VERIFY(switchItem->property("checked").toBool());
        QVERIFY(QMetaObject::invokeMethod(switchItem, "toggled"));
        QTRY_VERIFY(offDialog->property("visible").toBool());
        auto *cancelAll = offDialog->findChild<QObject *>(
            QStringLiteral("labsMessageExpiryCancelAll"));
        QVERIFY(cancelAll);
        controller.messageExpiry()->setWriteFailureForTest(true);
        click(cancelAll);
        QTRY_VERIFY(!controller.settings()->labsMessageExpiry());
        QVERIFY(!controller.messageExpiry()->enabled());
        QCOMPARE(controller.messageExpiry()->pending().size(), 1);
        QVERIFY(removalRow(card, own.eventId));
        auto *error = card->findChild<QObject *>(
            QStringLiteral("labsMessageExpiryError"));
        QVERIFY(error);
        QTRY_VERIFY(error->property("visible").toBool());
        QVERIFY(error->property("text").toString().contains(
            QStringLiteral("could not be cancelled")));
        controller.messageExpiry()->setWriteFailureForTest(false);
    }

    void pendingListShowsStatesAndOffersCancelAndRetry()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-states")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent cancelJob = message(
            roomId, QStringLiteral("$own:cancel.local"),
            mock->currentUserId(), TimelineEvent::Sent);
        const TimelineEvent retryJob = message(
            roomId, QStringLiteral("$own:retry.local"),
            mock->currentUserId(), TimelineEvent::Sent);
        const TimelineEvent unknownJob = message(
            roomId, QStringLiteral("$own:unknown.local"),
            mock->currentUserId(), TimelineEvent::Sent);
        seed(controller, roomId, {cancelJob, retryJob, unknownJob});
        enableExpiry(controller, mock);

        Scene scene;
        QVERIFY(buildScene(controller, cardScene(700, false, 1.0), scene));
        auto *card = waitChild<QQuickItem>(scene.window.get(),
                                          QStringLiteral("expiryCard"));
        QVERIFY(card);

        const auto schedule = [&](const QString &eventId, qint64 due) {
            return controller.messageExpiry()->schedule(
                roomId, {eventId}, {}, due);
        };
        QVERIFY(schedule(cancelJob.eventId,
                         QDateTime::currentMSecsSinceEpoch() + 3600 * 1000)
                    .value(QStringLiteral("scheduled")).toInt() == 1);
        QCOMPARE(controller.messageExpiry()->removals().size(), 1);
        QTRY_COMPARE(card->property("jobs").toList().size(), 1);
        QTRY_COMPARE(card->property("jobCount").toInt(), 1);
        QObject *repeater = card->findChild<QObject *>(
            QStringLiteral("labsMessageExpiryRows"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 1);
        QTRY_COMPARE(statusOf(card, cancelJob.eventId),
                     QStringLiteral("Scheduled"));
        QObject *row = nullptr;
        QTRY_VERIFY((row = removalRow(card, cancelJob.eventId)) != nullptr);
        auto *cancel = row->findChild<QObject *>(
            QStringLiteral("scheduledRemovalCancel"));
        QVERIFY(cancel);
        QVERIFY(cancel->property("visible").toBool());
        click(cancel);
        QTRY_COMPARE(controller.messageExpiry()->pending().size(), 0);

        // Waiting for connection, then the dispatch itself.
        const qint64 base = QDateTime::currentMSecsSinceEpoch();
        controller.messageExpiry()->setNowForTest(base);
        QVERIFY(schedule(retryJob.eventId, base + 1000)
                    .value(QStringLiteral("scheduled")).toInt() == 1);
        controller.messageExpiry()->setNowForTest(base + 2000);
        mock->setConnectionStateForTest(MatrixClient::Disconnected);
        controller.messageExpiry()->runDueForTest();
        QTRY_COMPARE(statusOf(card, retryJob.eventId),
                     QStringLiteral("Waiting for connection"));
        mock->setConnectionStateForTest(MatrixClient::Syncing);
        controller.messageExpiry()->runDueForTest();
        QTRY_COMPARE(statusOf(card, retryJob.eventId),
                     QStringLiteral("Removal requested"));

        // Rate limit -> Retrying at a time, still cancellable.
        const quint64 rateOp = mock->lastScheduledRedactionOpForTest();
        mock->deliverScheduledRedactionForTest(rateOp, false,
                                               QStringLiteral("rate_limited"),
                                               60000);
        QTRY_VERIFY(statusOf(card, retryJob.eventId)
                        .startsWith(QStringLiteral("Retrying at")));
        QObject *retryRow = removalRow(card, retryJob.eventId);
        QVERIFY(retryRow);
        auto *cancelRetry = retryRow->findChild<QObject *>(
            QStringLiteral("scheduledRemovalCancel"));
        QVERIFY(cancelRetry);
        QVERIFY(cancelRetry->property("visible").toBool());
        click(cancelRetry);
        QTRY_COMPARE(controller.messageExpiry()->pending().size(), 0);

        // No answer -> Outcome unknown; retry is required, and a permanent
        // refusal afterwards ends as Failed.
        QVERIFY(schedule(unknownJob.eventId, base + 5000)
                    .value(QStringLiteral("scheduled")).toInt() == 1);
        controller.messageExpiry()->setNowForTest(base + 6000);
        controller.messageExpiry()->runDueForTest();
        controller.messageExpiry()->fireDispatchTimeoutForTest();
        QTRY_COMPARE(statusOf(card, unknownJob.eventId),
                     QStringLiteral("Outcome unknown – Retry"));
        QObject *row2 = removalRow(card, unknownJob.eventId);
        QVERIFY(row2);
        auto *retry = row2->findChild<QObject *>(
            QStringLiteral("scheduledRemovalRetry"));
        QVERIFY(retry);
        QVERIFY(retry->property("visible").toBool());
        click(retry);
        QTRY_COMPARE(statusOf(card, unknownJob.eventId),
                     QStringLiteral("Removal requested"));
        mock->deliverScheduledRedactionForTest(
            mock->lastScheduledRedactionOpForTest(), false,
            QStringLiteral("forbidden"), 0);
        QTRY_COMPARE(statusOf(card, unknownJob.eventId),
                     QStringLiteral("Failed – Retry"));
        QObject *retryAgainRow = removalRow(card, unknownJob.eventId);
        QVERIFY(retryAgainRow);
        auto *retryAgain = retryAgainRow->findChild<QObject *>(
            QStringLiteral("scheduledRemovalRetry"));
        QVERIFY(retryAgain);
        click(retryAgain);
        QTRY_COMPARE(statusOf(card, unknownJob.eventId),
                     QStringLiteral("Removal requested"));
        mock->deliverScheduledRedactionForTest(
            mock->lastScheduledRedactionOpForTest(), true, QString(), 0);
        QTRY_COMPARE(statusOf(card, unknownJob.eventId),
                     QStringLiteral("Removed"));
    }

    void openMessageUsesTheRealRoomAndThreadRoot()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-open")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const QString rootId = QStringLiteral("$thread:open.local");
        const QString replyId = QStringLiteral("$reply:open.local");
        TimelineEvent reply = message(roomId, replyId, mock->currentUserId(),
                                      TimelineEvent::Sent);
        reply.threadRootId = rootId;
        seed(controller, roomId, {});
        controller.setCurrentRoomId(roomId);
        const QString threadTimeline =
            MatrixClient::threadTimelineId(roomId, rootId);
        seed(controller, roomId, {reply}, threadTimeline);
        enableExpiry(controller, mock);

        Scene scene;
        QVERIFY(buildScene(controller, cardScene(700, false, 1.0), scene));
        auto *card = waitChild<QQuickItem>(scene.window.get(),
                                          QStringLiteral("expiryCard"));
        QVERIFY(card);

        auto *activity = qobject_cast<ActivityModel *>(controller.activity());
        QVERIFY(activity);
        QSignalSpy opened(activity, &ActivityModel::openRequested);
        const QVariantMap result = controller.messageExpiry()->schedule(
            roomId, {replyId}, rootId,
            QDateTime::currentMSecsSinceEpoch() + 3600 * 1000);
        QCOMPARE(result.value(QStringLiteral("scheduled")).toInt(), 1);
        QObject *row = nullptr;
        QTRY_VERIFY((row = removalRow(card, replyId)) != nullptr);
        auto *open = row->findChild<QObject *>(
            QStringLiteral("scheduledRemovalOpen"));
        QVERIFY(open);
        click(open);
        QTRY_COMPARE(opened.count(), 1);
        QCOMPARE(opened.first().at(0).toString(), roomId);
        QCOMPARE(opened.first().at(1).toString(), replyId);
        QCOMPARE(opened.first().at(2).toString(), rootId);
    }

    void bulkSelectionSchedulesRoomAndInlineThreadRowsTogether()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-bulk")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const QString rootId = QStringLiteral("$root:bulk.local");
        const TimelineEvent normal = message(
            roomId, QStringLiteral("$own:bulk:main"), mock->currentUserId(),
            TimelineEvent::Sent);
        TimelineEvent reply = message(
            roomId, QStringLiteral("$own:bulk:reply"), mock->currentUserId(),
            TimelineEvent::Sent);
        reply.threadRootId = rootId;
        mock->setThreadRepliesInLiveTimeline(true);
        controller.timeline()->setThreadRepliesInline(true);
        seed(controller, roomId, {normal, reply});
        enableExpiry(controller, mock);

        QVERIFY(controller.bulkRedaction()->adopt(
            controller.timeline(), {normal.eventId, reply.eventId}, false));

        Scene scene;
        const QString sceneText = QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 700
    height: 300
    visible: true
    BulkRedactionBar {
        objectName: "bulkBar"
        width: parent.width
        y: 20
        timelineModel: app.timeline
    }
}
)QML");
        QVERIFY(buildScene(controller, sceneText, scene));
        auto *bar = waitChild<QQuickItem>(scene.window.get(),
                                         QStringLiteral("bulkBar"));
        QVERIFY(bar);
        auto *button = waitChild<QObject>(
            bar, QStringLiteral("bulkRedactionRemoveLater"));
        QVERIFY(button);
        QTRY_VERIFY(button->property("visible").toBool());
        click(button);
        QObject *dialog = waitChild<QObject>(
            bar, QStringLiteral("messageExpiryDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(dialog->property("messageCount").toInt(), 2);
        auto *schedule = dialog->findChild<QObject *>(
            QStringLiteral("messageExpirySchedule"));
        QVERIFY(schedule);
        click(schedule);
        QTRY_COMPARE(dialog->property("resultStatus").toString(),
                     QStringLiteral("ok"));
        QCOMPARE(controller.messageExpiry()->pending().size(), 2);

        QString mainRoot;
        QString replyRoot;
        for (const QVariant &entry : controller.messageExpiry()->pending()) {
            const QVariantMap job = entry.toMap();
            if (job.value(QStringLiteral("eventId")).toString()
                == normal.eventId) {
                mainRoot = job.value(QStringLiteral("threadRootId")).toString();
            } else if (job.value(QStringLiteral("eventId")).toString()
                       == reply.eventId) {
                replyRoot = job.value(QStringLiteral("threadRootId")).toString();
            }
        }
        QVERIFY(mainRoot.isEmpty());
        QCOMPARE(replyRoot, rootId);
    }

    void selectionBarOffersRemoveLaterForTwoOwnMessages()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-selbar")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent seeded = message(
            roomId, QStringLiteral("$own:seeded:selbar"),
            mock->currentUserId(), TimelineEvent::Sent);
        seed(controller, roomId, {seeded});
        enableExpiry(controller, mock);

        // The GUI-sent shape: sent through the send path and acked to Sent,
        // not a row seeded straight into the timeline.
        mock->sendTextMessage(roomId, QStringLiteral("t31 bulk two"));
        QString sentId;
        const auto findSent = [&] {
            for (const TimelineEvent &event : controller.timeline()->events()) {
                if (event.body == QStringLiteral("t31 bulk two")
                    && event.status == TimelineEvent::Sent) {
                    sentId = event.eventId;
                    return true;
                }
            }
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(findSent(), kSignalTimeoutMs);
        QVERIFY(!sentId.startsWith(QLatin1String("local:")));
        QVERIFY(controller.messageExpiry()->canSchedule(roomId, sentId, {}));

        Scene scene;
        const QString sceneText = QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 900
    height: 700
    visible: true
    color: AppTheme.background
    TimelinePane { anchors.fill: parent }
}
)QML");
        QVERIFY(buildScene(controller, sceneText, scene));
        auto *bar = waitChild<QQuickItem>(scene.window.get(),
                                          QStringLiteral("messageSelectionBar"));
        QVERIFY(bar);

        controller.forward()->beginSelecting(roomId);
        controller.forward()->toggleSelected(seeded.eventId, {});
        controller.forward()->toggleSelected(sentId, {});
        QCOMPARE(controller.forward()->selectedCount(), 2);

        auto *button = waitChild<QObject>(
            bar, QStringLiteral("bulkRedactionRemoveLater"));
        QVERIFY(button);
        QTRY_VERIFY(button->property("visible").toBool());
        click(button);
        QObject *dialog = waitChild<QObject>(
            bar, QStringLiteral("messageExpiryDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(dialog->property("messageCount").toInt(), 2);
        auto *schedule = dialog->findChild<QObject *>(
            QStringLiteral("messageExpirySchedule"));
        QVERIFY(schedule);
        click(schedule);
        QTRY_COMPARE(dialog->property("resultStatus").toString(),
                     QStringLiteral("ok"));
        QVERIFY(dialog->property("resultText").toString().contains(
            QStringLiteral("Scheduled 2 of 2")));
        QCOMPARE(controller.messageExpiry()->pending().size(), 2);
    }

    void selectionBarHidesRemoveLaterWhenSelectionIncludesPeer()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-selmix")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(
            roomId, QStringLiteral("$own:selmix"), mock->currentUserId(),
            TimelineEvent::Sent);
        const TimelineEvent peer = message(
            roomId, QStringLiteral("$peer:selmix"),
            QStringLiteral("@peer:mock.local"), TimelineEvent::Sent);
        seed(controller, roomId, {own, peer});
        enableExpiry(controller, mock);

        Scene scene;
        const QString sceneText = QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 900
    height: 700
    visible: true
    color: AppTheme.background
    TimelinePane { anchors.fill: parent }
}
)QML");
        QVERIFY(buildScene(controller, sceneText, scene));
        auto *bar = waitChild<QQuickItem>(scene.window.get(),
                                          QStringLiteral("messageSelectionBar"));
        QVERIFY(bar);
        auto *button = waitChild<QObject>(
            bar, QStringLiteral("bulkRedactionRemoveLater"));
        QVERIFY(button);

        controller.forward()->beginSelecting(roomId);
        controller.forward()->toggleSelected(own.eventId, {});
        QTRY_VERIFY(button->property("visible").toBool());

        controller.forward()->toggleSelected(peer.eventId, {});
        QCOMPARE(controller.forward()->selectedCount(), 2);
        QTRY_VERIFY(!button->property("visible").toBool());
    }

    void selectionBarOffersRemoveLaterForOwnThreadReply()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-selthread")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const QString rootId = QStringLiteral("$root:selthread");
        const QString replyId = QStringLiteral("$reply:selthread");
        const TimelineEvent rootEvent = message(
            roomId, rootId, QStringLiteral("@peer:mock.local"),
            TimelineEvent::Sent);
        TimelineEvent reply = message(roomId, replyId, mock->currentUserId(),
                                      TimelineEvent::Sent);
        reply.threadRootId = rootId;
        seed(controller, roomId, {rootEvent});
        enableExpiry(controller, mock);

        controller.thread()->openThread(roomId, rootId);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->realRoomIdForEvent(rootId) == roomId,
            kSignalTimeoutMs);
        // The thread timeline gains the reply after the thread is open; the
        // main timeline never holds it.
        seed(controller, roomId, {rootEvent, reply},
             MatrixClient::threadTimelineId(roomId, rootId));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->realRoomIdForEvent(replyId) == roomId,
            kSignalTimeoutMs);
        QVERIFY(controller.timeline()->realRoomIdForEvent(replyId).isEmpty());

        Scene scene;
        const QString sceneText = QStringLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 900
    height: 700
    visible: true
    color: AppTheme.background
    TimelinePane { anchors.fill: parent }
}
)QML");
        QVERIFY(buildScene(controller, sceneText, scene));
        auto *bar = waitChild<QQuickItem>(
            scene.window.get(), QStringLiteral("messageSelectionBar"));
        QVERIFY(bar);
        auto *button = waitChild<QObject>(
            bar, QStringLiteral("bulkRedactionRemoveLater"));
        QVERIFY(button);

        controller.forward()->beginSelecting(roomId);
        controller.forward()->toggleSelected(replyId, {});
        QCOMPARE(controller.forward()->selectedCount(), 1);
        QTRY_VERIFY(button->property("visible").toBool());
        click(button);
        QObject *dialog = waitChild<QObject>(
            bar, QStringLiteral("messageExpiryDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(dialog->property("messageCount").toInt(), 1);
        auto *schedule = dialog->findChild<QObject *>(
            QStringLiteral("messageExpirySchedule"));
        QVERIFY(schedule);
        click(schedule);
        QTRY_COMPARE(dialog->property("resultStatus").toString(),
                     QStringLiteral("ok"));
        QCOMPARE(controller.messageExpiry()->pending().size(), 1);
        QCOMPARE(controller.messageExpiry()->pending().first().toMap()
                     .value(QStringLiteral("threadRootId")).toString(),
                 rootId);
    }

    void noVisibleStringPromisesMoreThanTheServerRemoval()
    {
        const QRegularExpression forbidden(
            QStringLiteral("secure|everywhere|permanent"),
            QRegularExpression::CaseInsensitiveOption);
        for (const QString &name : { QStringLiteral("MessageExpiryDialog.qml"),
                                     QStringLiteral("LabsMessageExpiryCard.qml") }) {
            const QString source = readQml(name);
            QVERIFY2(!source.isEmpty(), qPrintable(name));
            QVERIFY2(!forbidden.match(source).hasMatch(), qPrintable(name));
        }
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-words")));
        QVERIFY(controller.messageExpiry());
        const QString limit =
            controller.messageExpiry()->property("limitationText").toString();
        QVERIFY(!limit.isEmpty());
        QVERIFY2(!forbidden.match(limit).hasMatch(),
                 "limitation text makes an erasure promise");
    }

    void keyboardReachesTheScheduleButton()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-keys")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(roomId, QStringLiteral("$own:keys.local"),
                                          mock->currentUserId(),
                                          TimelineEvent::Sent);
        seed(controller, roomId, {own});
        enableExpiry(controller, mock);

        Delegate d;
        QVERIFY(buildDelegate(controller, baseFixture(own, true), d));
        QObject *dialog = openExpiryDialogFromMenu(d);
        QVERIFY(dialog);
        auto *schedule = dialog->findChild<QObject *>(
            QStringLiteral("messageExpirySchedule"));
        QVERIFY(schedule);
        QVERIFY(schedule->property("focusPolicy").toInt() != Qt::NoFocus);
        auto *item = qobject_cast<QQuickItem *>(schedule);
        QVERIFY(item);
        QVERIFY(item->window());
        item->forceActiveFocus();
        QTRY_VERIFY(item->hasActiveFocus());
        QTest::keyClick(item->window(), Qt::Key_Return);
        QTRY_COMPARE(controller.messageExpiry()->pending().size(), 1);
    }

    void narrowWindowAndLargeTextKeepControlsInside()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller, QStringLiteral("alice-narrow")));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent own = message(roomId,
                                          QStringLiteral("$own:narrow.local"),
                                          mock->currentUserId(),
                                          TimelineEvent::Sent);
        seed(controller, roomId, {own});
        enableExpiry(controller, mock);

        Scene scene;
        QVERIFY(buildScene(controller, cardScene(360, false, 1.6), scene));
        auto *card = waitChild<QQuickItem>(scene.window.get(),
                                          QStringLiteral("expiryCard"));
        QVERIFY(card);
        QVERIFY(card->width() <= 360);

        const QVariantMap result = controller.messageExpiry()->schedule(
            roomId, {own.eventId}, {},
            QDateTime::currentMSecsSinceEpoch() + 3600 * 1000);
        QCOMPARE(result.value(QStringLiteral("scheduled")).toInt(), 1);
        QTRY_VERIFY(removalRow(card, own.eventId) != nullptr);
        QCoreApplication::processEvents();
        QStringList outside;
        controlsOutside(card, scene.content, outside);
        QVERIFY2(outside.isEmpty(), qPrintable(outside.join(QStringLiteral(", "))));

        Scene rtl;
        QVERIFY(buildScene(controller, cardScene(360, true, 1.6), rtl));
        auto *rtlCard = waitChild<QQuickItem>(rtl.window.get(),
                                             QStringLiteral("expiryCard"));
        QVERIFY(rtlCard);
        QVERIFY(rtlCard->property("LayoutMirroring.enabled").isValid()
                || rtlCard->width() > 0);
        outside.clear();
        controlsOutside(rtlCard, rtl.content, outside);
        QVERIFY2(outside.isEmpty(), qPrintable(outside.join(QStringLiteral(", "))));

        Scene dialog;
        QVERIFY(buildScene(controller, dialogScene(360, 1.6), dialog));
        auto *dlg = waitChild<QObject>(dialog.window.get(),
                                       QStringLiteral("expiryDialog"));
        QVERIFY(dlg);
        QVERIFY(QMetaObject::invokeMethod(
            dlg, "openFor", Q_ARG(QVariant, roomId),
            Q_ARG(QVariant, QVariant(QVariantList{own.eventId})),
            Q_ARG(QVariant, QString()),
            Q_ARG(QVariant, mock->currentUserId())));
        QTRY_VERIFY(dlg->property("visible").toBool());
        auto *dlgItem = dlg->property("contentItem").value<QQuickItem *>();
        QVERIFY(dlgItem);
        outside.clear();
        controlsOutside(dlgItem, dialog.content, outside);
        QVERIFY2(outside.isEmpty(), qPrintable(outside.join(QStringLiteral(", "))));
    }
};

QTEST_MAIN(MessageExpiryQmlTest)
#include "MessageExpiryQmlTest.moc"
