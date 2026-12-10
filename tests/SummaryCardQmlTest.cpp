#include <QtTest/QtTest>

#include <QClipboard>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QGuiApplication>
#include <QMetaType>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "ai/AiTypes.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "summaries/SummaryController.h"
#include "threads/ThreadController.h"

using lightning::ai::Capability;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;

namespace {

constexpr int kTimeoutMs = 5000;

QObject *objectByName(QObject *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    for (QObject *child : root->children()) {
        if (QObject *hit = objectByName(child, name))
            return hit;
    }
    return nullptr;
}

QQuickItem *itemByName(QQuickItem *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    for (QQuickItem *child : root->childItems()) {
        if (QQuickItem *hit = itemByName(child, name))
            return hit;
    }
    return nullptr;
}

QQuickItem *itemByName(QObject *root, const QString &name)
{
    if (auto *item = qobject_cast<QQuickItem *>(root)) {
        if (QQuickItem *hit = itemByName(item, name))
            return hit;
    }
    return qobject_cast<QQuickItem *>(objectByName(root, name));
}

QList<QQuickItem *> buttonsUnder(QQuickItem *root)
{
    QList<QQuickItem *> out;
    if (!root)
        return out;
    for (QQuickItem *child : root->childItems()) {
        if (child->inherits("QQuickAbstractButton"))
            out.append(child);
        out.append(buttonsUnder(child));
    }
    return out;
}

TimelineEvent makeEvent(const QString &eventId, const QString &body, int minute,
                        const QString &threadRootId = {})
{
    TimelineEvent event;
    event.eventId = eventId;
    event.itemId = QStringLiteral("uid-") + eventId;
    event.sender = QStringLiteral("@peer:mock.local");
    event.senderDisplayName = QStringLiteral("Peer");
    event.body = body;
    event.type = TimelineEvent::TextMessage;
    event.status = TimelineEvent::Sent;
    event.timestamp = QDateTime(QDate(2026, 11, 30), QTime(9, minute));
    event.threadRootId = threadRootId;
    return event;
}

struct FakeEngine
{
    QString availability = QStringLiteral("ready");
    QString label = QStringLiteral("Fixture model");
    QList<JobRequest> requests;
    QList<quint64> cancels;
    quint64 nextJob = 40;
    int submits = 0;
    int settingsOpened = 0;

    void install(summaries::SummaryController *controller)
    {
        summaries::SummaryEngine engine;
        engine.availability = [this] {
            return availability;
        };
        engine.modelLabel = [this] {
            return label;
        };
        engine.submit = [this](const JobRequest &request) {
            ++submits;
            requests.append(request);
            return nextJob++;
        };
        engine.cancel = [this](quint64 jobId) {
            cancels.append(jobId);
        };
        engine.openModelSettings = [this] {
            ++settingsOpened;
        };
        controller->setEngine(engine);
    }

    quint64 lastJob() const { return nextJob - 1; }

    JobResult result(const QString &text) const
    {
        JobResult job;
        job.jobId = lastJob();
        job.capability = Capability::Summarization;
        job.text = text;
        job.source = requests.last().source;
        return job;
    }
};

class FakeSummariesApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantMap summaries READ summaries CONSTANT)
public:
    explicit FakeSummariesApp(QObject *parent = nullptr) : QObject(parent) {}
    QVariantMap summaries() const { return m_summaries; }

    QVariantMap m_summaries;
};

} // namespace

class SummaryCardQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QQuickWindow> m_window;
    QQuickItem *m_root = nullptr;
    QStringList m_warnings;
    FakeEngine m_fake;

    summaries::SummaryController *summaries() const
    {
        return qobject_cast<summaries::SummaryController *>(
            m_controller ? m_controller->summaries() : nullptr);
    }

    MockMatrixClient *mock() const
    {
        return m_controller
            ? m_controller->findChild<MockMatrixClient *>() : nullptr;
    }

    void login()
    {
        m_controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(kTimeoutMs));
    }

    QString roomIdAt(int row)
    {
        if (!m_controller || m_controller->roomList()->rowCount() <= row)
            return {};
        const QModelIndex index = m_controller->roomList()->index(row, 0);
        return m_controller->roomList()
            ->data(index, RoomListModel::RoomIdRole).toString();
    }

    QList<TimelineEvent> roomEvents() const
    {
        return {
            makeEvent(QStringLiteral("$s1"), QStringLiteral("First body"), 1),
            makeEvent(QStringLiteral("$s2"), QStringLiteral("Second body"), 2,
                      QStringLiteral("$s1")),
            makeEvent(QStringLiteral("$s3"), QStringLiteral("Third body"), 3),
        };
    }

    void openRoom(const QString &roomId, const QList<TimelineEvent> &events)
    {
        m_controller->setCurrentRoomId(roomId);
        mock()->resetTimelineForTest(roomId, events, 0);
        QVERIFY(QTest::qWaitFor([&] {
            return m_controller->timeline()->roomId() == roomId
                && m_controller->timeline()->rowForStableId(
                       QStringLiteral("$s1")) >= 0;
        }, kTimeoutMs));
    }

    void deliverResult(const QString &text)
    {
        QVERIFY(!m_fake.requests.isEmpty());
        summaries()->onJobResult(m_fake.result(text));
        QTRY_COMPARE(summaries()->state(), QStringLiteral("done"));
    }

    bool loadComponent(const char *name, int width, int height,
                       const QVariantMap &model = {},
                       QObject *appOverride = nullptr)
    {
        m_engine = std::make_unique<QQmlApplicationEngine>();
        connect(m_engine.get(), &QQmlEngine::warnings, this,
                [this](const QList<QQmlError> &errors) {
                    for (const QQmlError &error : errors)
                        m_warnings << error.toString();
                });
        m_engine->rootContext()->setContextProperty(
            QStringLiteral("app"),
            appOverride ? appOverride : m_controller.get());
        if (!model.isEmpty())
            m_engine->rootContext()->setContextProperty(QStringLiteral("model"),
                                                        model);
        QSignalSpy createdSpy(m_engine.get(),
                              &QQmlApplicationEngine::objectCreated);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QString::fromLatin1(name));
        if (createdSpy.isEmpty() && !createdSpy.wait(kTimeoutMs))
            return false;
        m_root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (!m_root)
            return false;
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(width, height);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(width, height));
        m_window->show();
        QTest::qWaitForWindowExposed(m_window.get());
        m_window->requestActivate();
        QCoreApplication::processEvents();
        return true;
    }

    bool loadTimelinePane(const QString &roomId,
                          const QList<TimelineEvent> &events,
                          int height = 900)
    {
        m_controller->setCurrentRoomId(roomId);
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        QSignalSpy createdSpy(m_engine.get(),
                              &QQmlApplicationEngine::objectCreated);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("TimelinePane"));
        if (createdSpy.isEmpty() && !createdSpy.wait(kTimeoutMs))
            return false;
        m_root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (!m_root)
            return false;
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(800, height);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(800, height));
        m_window->show();
        QTest::qWaitForWindowExposed(m_window.get());
        m_window->requestActivate();
        QCoreApplication::processEvents();
        mock()->resetTimelineForTest(roomId, events, 0);
        QQuickItem *timeline = nullptr;
        if (!QTest::qWaitFor([&] {
                timeline = m_root->findChild<QQuickItem *>(
                    QStringLiteral("timelineListView"));
                return timeline
                    && timeline->property("presentationReady").toBool();
            }, kTimeoutMs))
            return false;
        return true;
    }

    QVariantMap delegateModel() const
    {
        QVariantMap f;
        const auto roles = m_controller->timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            f.insert(QString::fromUtf8(it.value()), QVariant{});
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), true);
        f.insert(QStringLiteral("eventId"), QStringLiteral("$s1"));
        f.insert(QStringLiteral("itemId"), QStringLiteral("uid-$s1"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@peer:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Peer"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("P"));
        f.insert(QStringLiteral("body"), QStringLiteral("First body"));
        f.insert(QStringLiteral("eventType"), 0);
        f.insert(QStringLiteral("status"), 0);
        f.insert(QStringLiteral("isOwn"), false);
        f.insert(QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc());
        f.insert(QStringLiteral("redacted"), false);
        f.insert(QStringLiteral("edited"), false);
        f.insert(QStringLiteral("isEncrypted"), false);
        f.insert(QStringLiteral("isDecrypted"), false);
        f.insert(QStringLiteral("undecryptable"), false);
        f.insert(QStringLiteral("errorKind"), QString{});
        f.insert(QStringLiteral("isImage"), false);
        f.insert(QStringLiteral("isFile"), false);
        f.insert(QStringLiteral("isVideo"), false);
        f.insert(QStringLiteral("isAudio"), false);
        f.insert(QStringLiteral("isSticker"), false);
        f.insert(QStringLiteral("mediaIsVoice"), false);
        f.insert(QStringLiteral("mediaDurationMs"), 0);
        f.insert(QStringLiteral("mediaWidth"), 0);
        f.insert(QStringLiteral("mediaHeight"), 0);
        f.insert(QStringLiteral("mediaSize"), 0);
        f.insert(QStringLiteral("mediaSourceAvailable"), false);
        f.insert(QStringLiteral("mediaThumbAvailable"), false);
        f.insert(QStringLiteral("mediaKey"), QString{});
        f.insert(QStringLiteral("mediaFilename"), QString{});
        f.insert(QStringLiteral("mediaUrl"), QUrl{});
        f.insert(QStringLiteral("mediaThumbUrl"), QUrl{});
        f.insert(QStringLiteral("mediaMimetype"), QString{});
        f.insert(QStringLiteral("reactions"), QVariantList{});
        f.insert(QStringLiteral("replyToEventId"), QString{});
        f.insert(QStringLiteral("isThreadRoot"), false);
        f.insert(QStringLiteral("mentionsMe"), false);
        f.insert(QStringLiteral("mentionsRoom"), false);
        f.insert(QStringLiteral("isLocalEcho"), false);
        return f;
    }

    QObject *fakeTimelineView(const QVariantList &rangeIds,
                              bool threadContext = false)
    {
        QQmlComponent component(m_engine.get());
        component.setData(R"QML(
import QtQuick
Item {
    property var messageRangeIds: []
    property var dragSelection: null
    property bool threadContext: false
    property string keyboardSelectedEventId: ""
}
)QML", QUrl(QStringLiteral("qrc:/summary-card-test-view.qml")));
        QObject *view = component.create();
        if (!view)
            return nullptr;
        view->setProperty("messageRangeIds", rangeIds);
        view->setProperty("threadContext", threadContext);
        return view;
    }

    QObject *openMessageMenu()
    {
        QQuickItem *body = itemByName(m_root, QStringLiteral("messageBody"));
        if (!body)
            return nullptr;
        QTest::mouseClick(m_window.get(), Qt::RightButton, Qt::NoModifier,
                          body->mapToScene(
                              QPointF(body->width() / 2, body->height() / 2))
                              .toPoint());
        QObject *menu = nullptr;
        QTest::qWaitFor([&] {
            menu = objectByName(m_root, QStringLiteral("messageContextMenu"));
            return menu && menu->property("opened").toBool();
        }, kTimeoutMs);
        return menu;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("summary-card-qml-test"));
    }

    void cleanup()
    {
        m_window.reset();
        m_engine.reset();
        m_controller.reset();
        m_root = nullptr;
        m_warnings.clear();
        m_fake = FakeEngine{};
    }

    void entriesHiddenWhenUnavailable()
    {
        login();
        m_fake.availability = QStringLiteral("disabled");
        m_fake.install(summaries());

        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());

        QVERIFY(loadComponent("MessageDelegate", 700, 480, delegateModel()));
        QObject *view = fakeTimelineView(QVariantList{
            QStringLiteral("$s1"), QStringLiteral("$s2") });
        QVERIFY(view);
        view->setParent(m_root);
        m_root->setProperty("timelineView", QVariant::fromValue(view));
        QObject *menu = openMessageMenu();
        QVERIFY(menu);
        for (const char *name : { "summarizeSelectionMenuItem",
                                  "summarizeFromHereMenuItem" }) {
            QObject *item = objectByName(menu, QString::fromLatin1(name));
            QVERIFY2(item, name);
            QVERIFY2(!item->property("visible").toBool(), name);
        }

        m_window.reset();
        m_engine.reset();
        QVERIFY(loadTimelinePane(room, roomEvents()));
        QObject *roomMenu =
            objectByName(m_root, QStringLiteral("roomHeaderOverflowMenu"));
        QVERIFY(roomMenu);
        QVERIFY(QMetaObject::invokeMethod(roomMenu, "open"));
        QTRY_VERIFY(roomMenu->property("opened").toBool());
        QObject *unread = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (unread = objectByName(m_root,
                                   QStringLiteral("summarizeUnreadMenuItem"))),
            kTimeoutMs);
        QVERIFY(!unread->property("visible").toBool());

        m_window.reset();
        m_engine.reset();
        QVERIFY(loadComponent("ThreadPanel", 460, 720));
        QObject *threadMenu =
            objectByName(m_root, QStringLiteral("threadHeaderOverflowMenu"));
        QVERIFY(threadMenu);
        QVERIFY(QMetaObject::invokeMethod(threadMenu, "open"));
        QTRY_VERIFY(threadMenu->property("opened").toBool());
        QObject *threadItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (threadItem = objectByName(m_root,
                                       QStringLiteral("summarizeThreadMenuItem"))),
            kTimeoutMs);
        QVERIFY(!threadItem->property("visible").toBool());
    }

    void selectionEntryOnlyWithRange()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());

        QVERIFY(loadComponent("MessageDelegate", 700, 480, delegateModel()));
        QObject *view = fakeTimelineView({});
        QVERIFY(view);
        view->setParent(m_root);
        m_root->setProperty("timelineView", QVariant::fromValue(view));
        QObject *menu = openMessageMenu();
        QVERIFY(menu);
        QObject *selection =
            objectByName(menu, QStringLiteral("summarizeSelectionMenuItem"));
        QObject *fromHere =
            objectByName(menu, QStringLiteral("summarizeFromHereMenuItem"));
        QVERIFY(selection);
        QVERIFY(fromHere);
        QVERIFY(!selection->property("visible").toBool());
        QVERIFY(fromHere->property("visible").toBool());

        view->setProperty("messageRangeIds",
                          QVariantList{ QStringLiteral("$s1"),
                                        QStringLiteral("$s2") });
        QTRY_VERIFY(selection->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(selection, "triggered"));
        QTRY_COMPARE(m_fake.submits, 1);
        QCOMPARE(m_fake.requests.last().source.roomId, room);
        QCOMPARE(m_fake.requests.last().source.eventIds,
                 (QStringList{ QStringLiteral("$s1"),
                               QStringLiteral("$s2") }));
        QCOMPARE(m_fake.requests.last().source.threadRootId, QString());

        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("opened").toBool());
        view->setProperty("dragSelection", QVariantMap{
            {QStringLiteral("ids"), QVariantList{
                QStringLiteral("$s1"), QStringLiteral("$s3")}}});
        QTRY_VERIFY(m_root->property("inDragSelection").toBool());
        QVERIFY(m_root->property("inMessageRange").toBool());
        QObject *reopened = openMessageMenu();
        QVERIFY(reopened);
        QObject *dragSelection =
            objectByName(reopened, QStringLiteral("summarizeSelectionMenuItem"));
        QVERIFY(dragSelection);
        QVERIFY(dragSelection->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(dragSelection, "triggered"));
        QTRY_COMPARE(m_fake.submits, 2);
        QCOMPARE(m_fake.requests.last().source.eventIds,
                 (QStringList{QStringLiteral("$s1"), QStringLiteral("$s3")}));

        QObject *reopenedAgain = openMessageMenu();
        QVERIFY(reopenedAgain);
        QObject *fromHereItem =
            objectByName(reopenedAgain, QStringLiteral("summarizeFromHereMenuItem"));
        QVERIFY(fromHereItem);
        QVERIFY(fromHereItem->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(fromHereItem, "triggered"));
        QTRY_COMPARE(m_fake.submits, 3);
        QCOMPARE(m_fake.requests.last().source.roomId, room);
        QVERIFY(!m_fake.requests.last().source.eventIds.isEmpty());
        QCOMPARE(m_fake.requests.last().source.eventIds.first(),
                 QStringLiteral("$s1"));
    }

    void runningShowsCancelAndCancelWorks()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        QVERIFY(loadComponent("SummaryCard", 600, 700));

        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2") });
        QTRY_COMPARE(summaries()->state(), QStringLiteral("running"));
        QQuickItem *cancel =
            itemByName(m_root, QStringLiteral("summaryCancelButton"));
        QVERIFY(cancel);
        QTRY_VERIFY(cancel->isVisible());
        QVERIFY(QMetaObject::invokeMethod(cancel, "clicked"));
        QTRY_COMPARE(m_fake.cancels,
                     (QList<quint64>{ m_fake.lastJob() }));
        QTRY_COMPARE(summaries()->state(), QStringLiteral("idle"));
    }

    void doneShowsClaimsAndChips()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2"),
                                                QStringLiteral("$s3") });
        QTRY_COMPARE(summaries()->state(), QStringLiteral("running"));
        deliverResult(QStringLiteral("- Plain < b > c [m1]\n- Second [m2][m3]\n"));
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        const bool claimsLoaded = QTest::qWaitFor([&] {
            return itemByName(m_root, QStringLiteral("summaryClaimText_0"));
        }, kTimeoutMs);
        QQuickItem *first =
            itemByName(m_root, QStringLiteral("summaryClaimText_0"));
        QQuickItem *second =
            itemByName(m_root, QStringLiteral("summaryClaimText_1"));
        const QVariant cardClaims = m_root->property("claims");
        QVERIFY2(claimsLoaded,
                 qPrintable(QStringLiteral("claims=%1 cardState=%2 warnings=%3")
                     .arg(cardClaims.toList().size())
                     .arg(m_root->property("state").toString())
                     .arg(m_warnings.join(QLatin1Char('\n')))));
        QVERIFY(second);
        const QVariantList claims = summaries()->result()
            .value(QStringLiteral("claims")).toList();
        QCOMPARE(claims.size(), 2);
        QCOMPARE(first->property("text").toString(),
                 claims.at(0).toMap().value(QStringLiteral("text")).toString());
        QCOMPARE(second->property("text").toString(),
                 claims.at(1).toMap().value(QStringLiteral("text")).toString());
        QVERIFY(first->property("text").toString().contains(
            QStringLiteral("< b > c")));
        QVERIFY(itemByName(m_root, QStringLiteral("summaryCitation_1_1")));
        QVERIFY(itemByName(m_root, QStringLiteral("summaryCitation_1_0")));
    }

    void chipJumpsToCitedEvent()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2"),
                                                QStringLiteral("$s3") });
        deliverResult(QStringLiteral("- First [m1]\n- Second [m2][m3]\n"));
        QVERIFY(loadComponent("SummaryCard", 600, 700));

        QQuickItem *chip =
            itemByName(m_root, QStringLiteral("summaryCitation_1_1"));
        QVERIFY(chip);
        QTest::mouseClick(m_window.get(), Qt::LeftButton, Qt::NoModifier,
                          chip->mapToScene(
                              QPointF(chip->width() / 2, chip->height() / 2))
                              .toPoint());
        QTRY_COMPARE(m_controller->pagination()->highlightedEventId(),
                     QStringLiteral("$s3"));
    }

    void invalidChipDoesNotNavigate()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2"),
                                                QStringLiteral("$s3") });
        deliverResult(QStringLiteral("- First [m1]\n- Second [m2][m3]\n"));
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        QVERIFY(itemByName(m_root, QStringLiteral("summaryCitation_1_1")));

        Q_EMIT mock()->eventRedacted(room, QStringLiteral("$s3"));
        QTRY_COMPARE(summaries()->state(), QStringLiteral("invalidated"));
        QTRY_VERIFY(!itemByName(m_root, QStringLiteral("summaryCitation_1_1")));
        QQuickItem *notice =
            itemByName(m_root, QStringLiteral("summaryNotice"));
        QVERIFY(notice);
        QVERIFY(notice->isVisible());
        QVERIFY(notice->property("text").toString().contains(
            QStringLiteral("discarded")));
        QVERIFY(QMetaObject::invokeMethod(m_root, "activateCitation",
            Q_ARG(QVariant, QVariant(1)), Q_ARG(QVariant, QVariant(1))));
        QQuickItem *missing = itemByName(m_root, QStringLiteral("summaryCitationMissing"));
        QVERIFY(missing);
        QTRY_VERIFY(missing->isVisible());
        QCOMPARE(missing->property("text").toString(),
                 QStringLiteral("That message is no longer available."));
        QCOMPARE(m_controller->pagination()->highlightedEventId(), QString());
    }

    void copyPutsLabelledTextOnClipboard()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2") });
        deliverResult(QStringLiteral("- First [m1]\n"));
        QVERIFY(loadComponent("SummaryCard", 600, 700));

        QGuiApplication::clipboard()->clear();
        m_controller->appLock()->setClearClipboard(true);
        QQuickItem *copy =
            itemByName(m_root, QStringLiteral("summaryCopyButton"));
        QVERIFY(copy);
        QVERIFY(QMetaObject::invokeMethod(copy, "clicked"));
        QTRY_VERIFY(QGuiApplication::clipboard()->text().contains(
            QStringLiteral("Experimental summary")));
        const QByteArray hash = QCryptographicHash::hash(
            QGuiApplication::clipboard()->text().toUtf8(),
            QCryptographicHash::Sha256);
        QVERIFY(m_controller->appLock()->shouldClearClipboard(hash));
    }

    void dismissUnloadsCard()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        QVERIFY(loadTimelinePane(room, roomEvents()));
        QQuickItem *loader =
            itemByName(m_root, QStringLiteral("roomSummaryCardLoader"));
        QVERIFY(loader);
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2") });
        deliverResult(QStringLiteral("- First [m1]\n"));
        QTRY_VERIFY(loader->property("active").toBool());
        QQuickItem *card = loader->property("item").value<QQuickItem *>();
        QVERIFY(card);
        QCOMPARE(card->property("pane").value<QObject *>(),
                 static_cast<QObject *>(m_controller->focusedPane()));
        QQuickItem *dismiss =
            itemByName(card, QStringLiteral("summaryDismissButton"));
        QVERIFY(dismiss);
        QVERIFY(QMetaObject::invokeMethod(dismiss, "clicked"));
        QTRY_VERIFY(!loader->property("active").toBool());
        QCOMPARE(summaries()->state(), QStringLiteral("idle"));
    }

    void cardBelongsToItsView()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        const QString other = roomIdAt(1);
        QVERIFY(!room.isEmpty());
        QVERIFY(!other.isEmpty());
        QVERIFY(loadTimelinePane(room, roomEvents()));
        QQuickItem *loader =
            itemByName(m_root, QStringLiteral("roomSummaryCardLoader"));
        QVERIFY(loader);
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2") });
        deliverResult(QStringLiteral("- First [m1]\n"));
        QTRY_VERIFY(loader->property("active").toBool());

        m_controller->setCurrentRoomId(other);
        QTRY_VERIFY(!loader->property("active").toBool());
        openRoom(room, roomEvents());
        summaries()->dismiss();
        summaries()->summarizeSelection(room, {QStringLiteral("$s1"),
                                               QStringLiteral("$s2")});
        deliverResult(QStringLiteral("- Fresh [m1]\n"));
        QTRY_VERIFY(loader->property("active").toBool());

        m_controller->thread()->openThread(room, QStringLiteral("$s1"));
        QTRY_COMPARE(m_controller->thread()->state(),
                     ThreadController::Ready);
        summaries()->summarizeThread(room, QStringLiteral("$s1"));
        QTRY_COMPARE(summaries()->state(), QStringLiteral("running"));
        deliverResult(QStringLiteral("- Thread claim [m1]\n"));
        QTRY_VERIFY(!loader->property("active").toBool());
    }

    void unreadAndThreadEntriesFollowAvailability_data()
    {
        QTest::addColumn<QString>("availability");
        QTest::newRow("ready") << QStringLiteral("ready");
        QTest::newRow("disabled") << QStringLiteral("disabled");
    }

    void unreadAndThreadEntriesFollowAvailability()
    {
        QFETCH(QString, availability);
        login();
        m_fake.availability = availability;
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        mock()->setRoomUnreadCountsForTest(room, 3);
        QVERIFY(loadTimelinePane(room, roomEvents()));
        QObject *roomMenu =
            objectByName(m_root, QStringLiteral("roomHeaderOverflowMenu"));
        QVERIFY(roomMenu);
        QVERIFY(QMetaObject::invokeMethod(roomMenu, "open"));
        QTRY_VERIFY(roomMenu->property("opened").toBool());
        QObject *unread = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (unread = objectByName(m_root,
                                   QStringLiteral("summarizeUnreadMenuItem"))),
            kTimeoutMs);
        const bool ready = availability == QStringLiteral("ready");
        QTRY_COMPARE(unread->property("visible").toBool(), ready);
        if (ready) {
            QVERIFY(QMetaObject::invokeMethod(unread, "triggered"));
            QTRY_COMPARE(m_fake.submits, 1);
            QCOMPARE(m_fake.requests.last().source.roomId, room);
        }

        m_window.reset();
        m_engine.reset();
        mock()->setRoomUnreadCountsForTest(room, 0);
        m_controller->thread()->openThread(room, QStringLiteral("$s1"));
        QTRY_COMPARE(m_controller->thread()->state(),
                     ThreadController::Ready);
        QVERIFY(loadComponent("ThreadPanel", 460, 720));
        QObject *threadMenu =
            objectByName(m_root, QStringLiteral("threadHeaderOverflowMenu"));
        QVERIFY(threadMenu);
        QVERIFY(QMetaObject::invokeMethod(threadMenu, "open"));
        QTRY_VERIFY(threadMenu->property("opened").toBool());
        QObject *threadItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (threadItem = objectByName(m_root,
                                       QStringLiteral("summarizeThreadMenuItem"))),
            kTimeoutMs);
        QTRY_COMPARE(threadItem->property("visible").toBool(), ready);
    }

    void markupClaimsRenderAsPlainText()
    {
        FakeSummariesApp fake;
        QVariantMap claim;
        claim.insert(QStringLiteral("text"), QStringLiteral("<b>x</b>"));
        claim.insert(QStringLiteral("citations"), QVariantList{});
        QVariantMap result;
        result.insert(QStringLiteral("claims"), QVariantList{ claim });
        fake.m_summaries.insert(QStringLiteral("revision"), 1);
        fake.m_summaries.insert(QStringLiteral("state"), QStringLiteral("done"));
        fake.m_summaries.insert(QStringLiteral("available"), true);
        fake.m_summaries.insert(QStringLiteral("result"), result);
        QVERIFY(loadComponent("SummaryCard", 600, 700, {}, &fake));
        QQuickItem *text = nullptr;
        QTRY_VERIFY((text = itemByName(
                         m_root, QStringLiteral("summaryClaimText_0"))));
        QCOMPARE(text->property("text").toString(),
                 QStringLiteral("<b>x</b>"));
        QCOMPARE(text->property("textFormat").toInt(), 0);
    }

    void missingCitationNoticeStaysVisibleForLongSummary()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1") });
        QString text;
        for (int i = 1; i <= 24; ++i)
            text += QStringLiteral("- Claim %1 [m1]\n").arg(i);
        deliverResult(text);
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        m_root->setProperty("maximumHeight", 210.0);
        QQuickItem *first = nullptr;
        QTRY_VERIFY((first = itemByName(
                         m_root, QStringLiteral("summaryClaimText_0"))));
        QTRY_VERIFY(m_root->implicitHeight() > 0);
        m_root->setHeight(m_root->implicitHeight());
        QVERIFY(m_root->height() <= 210.0 + 1);

        const int claimCount =
            summaries()->result().value(QStringLiteral("claims")).toList().size();
        QVERIFY(claimCount > 1);
        QCOMPARE(m_root->property("claims").toList().size(), claimCount);
        QVERIFY(QMetaObject::invokeMethod(m_root, "activateCitation",
            Q_ARG(QVariant, QVariant(0)), Q_ARG(QVariant, QVariant(99))));
        QCOMPARE(summaries()->state(), QStringLiteral("done"));
        QCOMPARE(m_root->property("claims").toList().size(), claimCount);
        QQuickItem *missing =
            itemByName(m_root, QStringLiteral("summaryCitationMissing"));
        QVERIFY(missing);
        QTRY_VERIFY(missing->isVisible());
        const QPointF topLeft = missing->mapToItem(m_root, QPointF(0, 0));
        QVERIFY2(topLeft.y() >= -1,
                 qPrintable(QStringLiteral("notice starts at %1").arg(topLeft.y())));
        QVERIFY2(topLeft.y() + missing->height() <= m_root->height() + 1,
                 qPrintable(QStringLiteral("notice ends at %1 of %2")
                                .arg(topLeft.y() + missing->height())
                                .arg(m_root->height())));
    }

    void staleNoticeStaysVisibleForLongSummary()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1") });
        QString text;
        for (int i = 1; i <= 24; ++i)
            text += QStringLiteral("- Claim %1 [m1]\n").arg(i);
        deliverResult(text);
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        m_root->setProperty("maximumHeight", 210.0);
        QQuickItem *first = nullptr;
        QTRY_VERIFY((first = itemByName(
                         m_root, QStringLiteral("summaryClaimText_0"))));
        QTRY_VERIFY(m_root->implicitHeight() > 0);
        m_root->setHeight(m_root->implicitHeight());
        QVERIFY(m_root->height() <= 210.0 + 1);

        Q_EMIT mock()->eventEdited(room, QStringLiteral("$s1"));
        QTRY_VERIFY(summaries()->result().value(
                        QStringLiteral("notice")).toString().contains(
                            QStringLiteral("changed")));
        QCOMPARE(summaries()->state(), QStringLiteral("done"));
        QQuickItem *notice =
            itemByName(m_root, QStringLiteral("summaryNotice"));
        QVERIFY(notice);
        QTRY_VERIFY(notice->isVisible());
        QVERIFY(notice->property("text").toString().contains(
            QStringLiteral("changed")));
        const QPointF topLeft = notice->mapToItem(m_root, QPointF(0, 0));
        QVERIFY2(topLeft.y() >= -1,
                 qPrintable(QStringLiteral("notice starts at %1").arg(topLeft.y())));
        QVERIFY2(topLeft.y() + notice->height() <= m_root->height() + 1,
                 qPrintable(QStringLiteral("notice ends at %1 of %2")
                                .arg(topLeft.y() + notice->height())
                                .arg(m_root->height())));
    }

    void citationUsesTheCardsPane()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        auto *secondary = m_controller->createDetachedPaneForTest();
        QVERIFY(secondary);
        secondary->setTarget(room);
        mock()->resetTimelineForTest(room, roomEvents(), 0);
        QTRY_VERIFY(secondary->timeline()->rowForStableId(
                        QStringLiteral("$s1")) >= 0);
        QVERIFY(secondary->pagination() != m_controller->pagination());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2"),
                                                QStringLiteral("$s3") });
        deliverResult(QStringLiteral("- First [m1]\n- Second [m2][m3]\n"));
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        QVERIFY(m_root->setProperty("pane",
            QVariant::fromValue<QObject *>(secondary)));
        QVERIFY(QMetaObject::invokeMethod(m_root, "activateCitation",
            Q_ARG(QVariant, QVariant(1)), Q_ARG(QVariant, QVariant(1))));
        QTRY_COMPARE(secondary->pagination()->highlightedEventId(),
                     QStringLiteral("$s3"));
        QVERIFY(m_controller->pagination()->highlightedEventId().isEmpty());
    }

    void noComposerOrSendEffect_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("citation") << QStringLiteral("summaryCitation_1_1");
        QTest::newRow("thread-citation") << QStringLiteral("threadCitation");
        QTest::newRow("invalid-citation") << QStringLiteral("invalidCitation");
        QTest::newRow("copy") << QStringLiteral("summaryCopyButton");
        QTest::newRow("regenerate") << QStringLiteral("summaryRegenerateButton");
        QTest::newRow("change-model") << QStringLiteral("summaryChangeModelButton");
        QTest::newRow("cancel") << QStringLiteral("summaryCancelButton");
        QTest::newRow("dismiss") << QStringLiteral("summaryDismissButton");
        QTest::newRow("escape") << QStringLiteral("escape");
    }

    void noComposerOrSendEffect()
    {
        QFETCH(QString, action);
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        auto *client = mock();
        QVERIFY(client);
        auto *composer = m_controller->composer();
        QVERIFY(client->metaObject()->indexOfProperty("roomTextSends") >= 0);
        const QVariant roomSendsBefore = client->property("roomTextSends");
        QVERIFY(roomSendsBefore.isValid());
        QCOMPARE(roomSendsBefore.metaType().id(), int(QMetaType::Int));
        const int threadSendsBefore = client->threadTextSendsForTest();
        const auto eventsBefore = client->timeline(room).size();
        const QString probe = QStringLiteral("Synthetic room send");
        composer->setText(probe);
        QVERIFY(composer->canSend());
        composer->send();
        const QVariant roomSends = client->property("roomTextSends");
        QVERIFY(roomSends.isValid());
        QCOMPARE(roomSends, QVariant(roomSendsBefore.toInt() + 1));
        QCOMPARE(client->threadTextSendsForTest(), threadSendsBefore);
        QCOMPARE(client->timeline(room).size(), eventsBefore + 1);
        QCOMPARE(client->timeline(room).last().body, probe);
        QVERIFY(client->timeline(room).last().threadRootId.isEmpty());
        QTRY_COMPARE(client->timeline(room).last().status, TimelineEvent::Sent);

        const bool threadCitation = action == QStringLiteral("threadCitation");
        auto *thread = m_controller->thread();
        const QString rootId = QStringLiteral("$s1");
        if (threadCitation) {
            thread->openThread(room, rootId);
            QTRY_COMPARE(thread->state(), ThreadController::Ready);
            QTRY_VERIFY(thread->model()->rowForStableId(QStringLiteral("$s2")) >= 0);
            thread->setText(QStringLiteral("thread draft stays here"));
        }
        const QString threadDraft = thread->text();
        const QString draft = QStringLiteral("draft stays here");
        composer->setText(draft);
        QSignalSpy textChanges(composer, &MessageComposer::textChanged);
        QSignalSpy threadTextChanges(thread, &ThreadController::textChanged);
        QVERIFY(textChanges.isValid());
        QVERIFY(threadTextChanges.isValid());
        if (threadCitation)
            summaries()->summarizeThread(room, rootId);
        else
            summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                    QStringLiteral("$s2"),
                                                    QStringLiteral("$s3") });
        QTRY_COMPARE(summaries()->state(), QStringLiteral("running"));
        if (threadCitation) {
            QCOMPARE(m_fake.requests.size(), 1);
            QCOMPARE(m_fake.requests.last().source.eventIds,
                     (QStringList{ rootId, QStringLiteral("$s2") }));
            deliverResult(QStringLiteral("- Reply [m2]\n"));
        } else if (action != QStringLiteral("summaryCancelButton")) {
            deliverResult(QStringLiteral("- First [m1]\n- Second [m2][m3]\n"));
        }
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        if (threadCitation)
            QVERIFY(m_root->setProperty("viewThreadRootId", rootId));

        if (action == QStringLiteral("invalidCitation")) {
            Q_EMIT client->eventRedacted(room, QStringLiteral("$s3"));
            QTRY_COMPARE(summaries()->state(), QStringLiteral("invalidated"));
            QVERIFY(QMetaObject::invokeMethod(m_root, "activateCitation",
                Q_ARG(QVariant, QVariant(1)), Q_ARG(QVariant, QVariant(1))));
            QQuickItem *missing =
                itemByName(m_root, QStringLiteral("summaryCitationMissing"));
            QVERIFY(missing);
            QTRY_VERIFY(missing->isVisible());
            QVERIFY(m_controller->pagination()->highlightedEventId().isEmpty());
        } else if (action == QStringLiteral("escape")) {
            m_root->forceActiveFocus();
            QTest::keyClick(m_window.get(), Qt::Key_Escape);
            QTRY_COMPARE(summaries()->state(), QStringLiteral("idle"));
        } else {
            QQuickItem *button = itemByName(m_root, threadCitation
                ? QStringLiteral("summaryCitation_0_0") : action);
            QVERIFY(button);
            QTRY_VERIFY(button->isVisible() && button->isEnabled());
            if (action == QStringLiteral("summaryCopyButton"))
                QGuiApplication::clipboard()->clear();
            QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
            if (threadCitation) {
                QTRY_COMPARE(thread->navigationHighlightEventId(),
                             QStringLiteral("$s2"));
                QVERIFY(m_controller->pagination()->highlightedEventId().isEmpty());
            } else if (action == QStringLiteral("summaryCitation_1_1")) {
                QTRY_COMPARE(m_controller->pagination()->highlightedEventId(),
                             QStringLiteral("$s3"));
            } else if (action == QStringLiteral("summaryCopyButton")) {
                QTRY_VERIFY(QGuiApplication::clipboard()->text().contains(
                    QStringLiteral("Experimental summary")));
            } else if (action == QStringLiteral("summaryRegenerateButton")) {
                QTRY_COMPARE(m_fake.submits, 2);
                QTRY_COMPARE(summaries()->state(), QStringLiteral("running"));
            } else if (action == QStringLiteral("summaryChangeModelButton")) {
                QCOMPARE(m_fake.settingsOpened, 1);
            } else if (action == QStringLiteral("summaryCancelButton")) {
                QTRY_COMPARE(m_fake.cancels, (QList<quint64>{ m_fake.lastJob() }));
                QTRY_COMPARE(summaries()->state(), QStringLiteral("idle"));
            } else if (action == QStringLiteral("summaryDismissButton")) {
                QTRY_COMPARE(summaries()->state(), QStringLiteral("idle"));
            }
        }

        QCoreApplication::processEvents();
        QCOMPARE(composer->text(), draft);
        QCOMPARE(textChanges.size(), 0);
        QCOMPARE(thread->text(), threadDraft);
        QCOMPARE(threadTextChanges.size(), 0);
        QVERIFY(client->property("roomTextSends").isValid());
        QCOMPARE(client->property("roomTextSends"), roomSends);
        QCOMPARE(client->threadTextSendsForTest(), threadSendsBefore);
        QCOMPARE(client->timeline(room).size(), eventsBefore + 1);
    }

    void narrowWidthKeepsButtonsInside()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2"),
                                                QStringLiteral("$s3") });
        deliverResult(QStringLiteral("- First [m1]\n- Second [m2][m3]\n"));
        QVERIFY(loadComponent("SummaryCard", 340, 700));
        m_root->setProperty("maximumHeight", 700 * 0.45);
        QTRY_VERIFY(m_root->implicitHeight() > 0);
        m_root->setHeight(m_root->implicitHeight());
        QTRY_VERIFY(m_root->height() <= 700 * 0.45);
        QCoreApplication::processEvents();
        const auto buttons = buttonsUnder(m_root);
        QVERIFY(!buttons.isEmpty());
        for (QQuickItem *button : buttons) {
            if (!button->isVisible())
                continue;
            const QPointF at = button->mapToItem(m_root, QPointF(0, 0));
            QVERIFY2(at.x() >= -1,
                     qPrintable(button->objectName()));
            QVERIFY2(at.x() + button->width() <= m_root->width() + 1,
                     qPrintable(button->objectName()));
            if (!button->objectName().startsWith(QStringLiteral("summaryCitation_"))) {
                QVERIFY2(at.y() >= -1, qPrintable(button->objectName()));
                QVERIFY2(at.y() + button->height() <= m_root->height() + 1,
                         qPrintable(button->objectName()));
            }
        }
    }

    void keyboardReachesChipsAndButtons()
    {
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        openRoom(room, roomEvents());
        summaries()->summarizeSelection(room, { QStringLiteral("$s1"),
                                                QStringLiteral("$s2"),
                                                QStringLiteral("$s3") });
        deliverResult(QStringLiteral("- First [m1]\n- Second [m2][m3]\n"));
        QVERIFY(loadComponent("SummaryCard", 600, 700));
        m_root->forceActiveFocus();

        QSet<QString> reached;
        for (int i = 0; i < 40; ++i) {
            QTest::keyClick(m_window.get(), Qt::Key_Tab);
            if (QQuickItem *focus = m_window->activeFocusItem())
                reached.insert(focus->objectName());
        }
        for (const char *name : { "summaryCitation_0_0", "summaryCitation_1_0",
                                  "summaryCitation_1_1",
                                  "summaryRegenerateButton",
                                  "summaryCopyButton",
                                  "summaryChangeModelButton",
                                  "summaryDismissButton" }) {
            QVERIFY2(reached.contains(QString::fromLatin1(name)), name);
        }

        QQuickItem *chip =
            itemByName(m_root, QStringLiteral("summaryCitation_1_1"));
        QVERIFY(chip);
        chip->forceActiveFocus();
        QTest::keyClick(m_window.get(), Qt::Key_Return);
        QTRY_COMPARE(m_controller->pagination()->highlightedEventId(),
                     QStringLiteral("$s3"));
    }

    void threadEntryAndCard_data()
    {
        QTest::addColumn<int>("width");
        QTest::newRow("narrow") << 340;
        QTest::newRow("wide") << 1100;
    }

    void threadEntryAndCard()
    {
        QFETCH(int, width);
        login();
        m_fake.install(summaries());
        const QString room = roomIdAt(0);
        QVERIFY(!room.isEmpty());
        mock()->resetTimelineForTest(room, roomEvents(), 0);
        m_controller->setCurrentRoomId(room);
        m_controller->thread()->openThread(room, QStringLiteral("$s1"));
        QTRY_COMPARE(m_controller->thread()->state(),
                     ThreadController::Ready);
        QVERIFY(loadComponent("ThreadPanel", width, 720));
        QQuickItem *overflow = itemByName(m_root,
            QStringLiteral("threadHeaderOverflowButton"));
        QVERIFY(overflow);
        QTRY_VERIFY(overflow->isVisible());
        QObject *threadMenu =
            objectByName(m_root, QStringLiteral("threadHeaderOverflowMenu"));
        QVERIFY(threadMenu);
        QTest::mouseClick(m_window.get(), Qt::LeftButton, Qt::NoModifier,
            overflow->mapToScene(QPointF(overflow->width() / 2,
                                        overflow->height() / 2)).toPoint());
        QTRY_VERIFY(threadMenu->property("opened").toBool());
        QObject *item = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (item = objectByName(m_root,
                                 QStringLiteral("summarizeThreadMenuItem"))),
            kTimeoutMs);
        const bool shown = QTest::qWaitFor(
            [&] { return item->property("visible").toBool(); }, kTimeoutMs);
        QVERIFY2(shown,
                 qPrintable(QStringLiteral("active=%1 available=%2 state=%3")
                     .arg(m_controller->thread()->active())
                     .arg(summaries()->available())
                     .arg(summaries()->state())));
        QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
        QTRY_COMPARE(m_fake.submits, 1);
        QCOMPARE(m_fake.requests.last().source.roomId, room);
        QCOMPARE(m_fake.requests.last().source.threadRootId,
                 QStringLiteral("$s1"));

        deliverResult(QStringLiteral("- Thread claim [m1]\n"));
        QQuickItem *loader =
            itemByName(m_root, QStringLiteral("threadSummaryCardLoader"));
        QVERIFY(loader);
        QTRY_VERIFY(loader->property("active").toBool());
        QQuickItem *card = loader->property("item").value<QQuickItem *>();
        QVERIFY(card);
        QCOMPARE(card->property("pane").value<QObject *>(),
                 static_cast<QObject *>(m_controller->focusedPane()));
        QCOMPARE(card->property("viewThreadRootId").toString(),
                 QStringLiteral("$s1"));
    }
};

QTEST_MAIN(SummaryCardQmlTest)
#include "SummaryCardQmlTest.moc"
