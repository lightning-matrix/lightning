#include <QtTest/QtTest>

#include <memory>

#include <QColor>
#include <QDateTime>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>

#include "app/AppController.h"
#include "app/ShortcutRegistry.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"

class MessageRepliesQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Delegate {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        QQuickItem *root = nullptr;
    };

    static QVariantMap baseFixture(AppController &controller)
    {
        QVariantMap fixture;
        const auto roles = controller.timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            fixture.insert(QString::fromUtf8(it.value()), QVariant{});
        fixture.insert(QStringLiteral("isVirtual"), false);
        fixture.insert(QStringLiteral("isStateActivity"), false);
        fixture.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        fixture.insert(QStringLiteral("showSenderIdentity"), true);
        fixture.insert(QStringLiteral("eventId"), QStringLiteral("$fixture"));
        fixture.insert(QStringLiteral("itemId"), QStringLiteral("fixture-item"));
        fixture.insert(QStringLiteral("sender"),
                       QStringLiteral("@fixture:mock.local"));
        fixture.insert(QStringLiteral("senderDisplayName"),
                       QStringLiteral("Fixture"));
        fixture.insert(QStringLiteral("senderInitials"), QStringLiteral("F"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("question"));
        fixture.insert(QStringLiteral("eventType"), 0);
        fixture.insert(QStringLiteral("status"), 0);
        fixture.insert(QStringLiteral("isOwn"), false);
        fixture.insert(QStringLiteral("timestamp"),
                       QDateTime::currentDateTimeUtc());
        fixture.insert(QStringLiteral("redacted"), false);
        fixture.insert(QStringLiteral("edited"), false);
        fixture.insert(QStringLiteral("isEncrypted"), false);
        fixture.insert(QStringLiteral("isDecrypted"), true);
        fixture.insert(QStringLiteral("undecryptable"), false);
        fixture.insert(QStringLiteral("errorKind"), QString{});
        for (const char *flag : { "isImage", "isFile", "isVideo", "isAudio",
                                  "isSticker", "mediaIsVoice", "isThreadRoot",
                                  "mentionsMe", "mentionsRoom", "isLocalEcho",
                                  "mediaSourceAvailable", "mediaThumbAvailable",
                                  "replyToRedacted", "sentReceipt" })
            fixture.insert(QString::fromLatin1(flag), false);
        for (const char *zero : { "mediaDurationMs", "mediaWidth", "mediaHeight",
                                  "mediaSize", "repliesCount" })
            fixture.insert(QString::fromLatin1(zero), 0);
        for (const char *empty : { "mediaKey", "mediaFilename", "mediaMimetype",
                                   "replyToEventId", "replyToSender",
                                   "replyToSenderId", "replyToPreview",
                                   "replyToKind" })
            fixture.insert(QString::fromLatin1(empty), QString{});
        fixture.insert(QStringLiteral("mediaUrl"), QUrl{});
        fixture.insert(QStringLiteral("mediaThumbUrl"), QUrl{});
        fixture.insert(QStringLiteral("reactions"), QVariantList{});
        fixture.insert(QStringLiteral("readReceipts"), QVariantList{});
        return fixture;
    }

    bool createDelegate(AppController &controller, const QVariantMap &fixture,
                        Delegate &out)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty("app", &controller);
        out.engine->rootContext()->setContextProperty("model", fixture);
        QSignalSpy created(out.engine.get(),
                           &QQmlApplicationEngine::objectCreated);
        out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("MessageDelegate"));
        if (created.isEmpty() && !created.wait(3000))
            return false;
        out.root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        if (!out.root)
            return false;
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(760, 640);
        out.root->setParentItem(out.window->contentItem());
        out.root->setWidth(700);
        out.window->show();
        return settle();
    }

    static bool settle()
    {
        for (int i = 0; i < 4; ++i) {
            QCoreApplication::processEvents();
            QTest::qWait(20);
        }
        return true;
    }

    static QQuickItem *find(const Delegate &d, const char *name)
    {
        return d.root->findChild<QQuickItem *>(QLatin1String(name));
    }

    static QObject *objectNamed(const Delegate &d, const char *name)
    {
        return d.window->findChild<QObject *>(QLatin1String(name));
    }

    static QObject *repliesPopup(const Delegate &d)
    {
        QQuickItem *loader = find(d, "messageRepliesPopupLoader");
        if (!loader)
            return nullptr;
        QObject *item = loader->property("item").value<QObject *>();
        return item && item->objectName() == QStringLiteral("messageRepliesPopup")
                   ? item : nullptr;
    }

    static QQuickItem *popupItem(QObject *popup, const char *name)
    {
        if (!popup)
            return nullptr;
        if (QObject *content = popup->property("contentItem").value<QObject *>()) {
            if (QQuickItem *item = content->findChild<QQuickItem *>(
                    QLatin1String(name)))
                return item;
        }
        return popup->findChild<QQuickItem *>(QLatin1String(name));
    }

    static QObject *installTimelineModelStub(Delegate &d, QObject *model)
    {
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
QtObject {
    property var timelineModel: null
    property string navigatedEventId: ""
    function navigateToEvent(eventId) { navigatedEventId = eventId }
}
)QML",
                          QUrl());
        QObject *stub = component.create();
        if (!stub)
            return nullptr;
        stub->setParent(d.root);
        stub->setProperty("timelineModel", QVariant::fromValue(model));
        d.root->setProperty("timelineView", QVariant::fromValue(stub));
        QCoreApplication::processEvents();
        return stub;
    }

    static QObject *installTimelineStub(Delegate &d)
    {
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
QtObject {
    property string navigatedEventId: ""
    property int replyCount: 1
    property QtObject timelineModel: QtObject {
        property string roomId: "!fixture:mock.local"
        property bool threadRepliesInline: false
        property bool hideThreadReplies: false
        property string threadFilterRootId: ""
        function repliesForEvent(eventId) {
            const replies = [ { eventId: "$r1", sender: "@bob:example.org",
                                senderDisplayName: "Bob", preview: "hello",
                                timestamp: new Date(1700000000000) },
                              { eventId: "$r2", senderDisplayName: "Carol", preview: "second",
                                timestamp: new Date(1700000001000) } ]
            for (let i = replies.length; i < replyCount; ++i)
                replies.push({ eventId: "$r" + (i + 1), senderDisplayName: "Bob",
                               preview: "another reply", timestamp: new Date(1700000002000) })
            return replies.slice(0, replyCount)
        }
        function realRoomIdForEvent(id) { return "!fixture:mock.local" }
        function canRedactEvent(id, canOthers) { return false }
        function copyTextForEvent(id) { return "" }
        function messagePermalink(id) { return "" }
        function messageDetails(id) {
            return ({ redacted: false, threadRootId: "" })
        }
        function visibleTextForEvent(id) { return "" }
        function sanitizedHtmlForEvent(id) { return "" }
        function replyPreviewForEvent(id) { return "" }
        function canCancelSend(row) { return false }
    }
    function navigateToEvent(eventId) { navigatedEventId = eventId }
}
)QML",
                          QUrl());
        QObject *stub = component.create();
        if (!stub)
            return nullptr;
        stub->setParent(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(stub));
        QCoreApplication::processEvents();
        return stub;
    }

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("message-replies-qml-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void aRowWithNoRepliesShowsNoChip()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, baseFixture(controller), d));
        QVERIFY(settle());
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY2(!chip || !chip->isVisible(),
                 "a message with no loaded replies must not show a reply chip");
    }

    void aReplyToMyMessageHighlightsUnlessThePushVerdictQuietsIt()
    {
        AppController controller(AppController::MockBackend);
        const auto row = [&](bool mine, bool own, bool verdictKnown,
                             bool highlighted) {
            QVariantMap fixture = baseFixture(controller);
            fixture.insert(QStringLiteral("replyToEventId"),
                           QStringLiteral("$mine"));
            fixture.insert(QStringLiteral("replyToSender"),
                           mine ? QStringLiteral("Me") : QStringLiteral("Bob"));
            fixture.insert(QStringLiteral("replyToSenderId"),
                           mine ? QStringLiteral("@me:mock.local")
                                : QStringLiteral("@bob:mock.local"));
            fixture.insert(QStringLiteral("replyToPreview"),
                           QStringLiteral("original"));
            fixture.insert(QStringLiteral("replyToMe"), mine);
            fixture.insert(QStringLiteral("isOwn"), own);
            fixture.insert(QStringLiteral("mentionsMe"), false);
            fixture.insert(QStringLiteral("pushVerdictKnown"), verdictKnown);
            fixture.insert(QStringLiteral("pushHighlighted"), highlighted);
            Delegate d;
            QVariantMap out;
            out.insert(QStringLiteral("built"),
                       createDelegate(controller, fixture, d) && settle());
            QQuickItem *bubble = find(d, "messageContentColumn");
            QQuickItem *pill = find(d, "replyQuoteSenderPill");
            QQuickItem *sender = find(d, "replyQuoteSender");
            QQuickItem *quote = find(d, "replyNavigationTarget");
            out.insert(QStringLiteral("bar"),
                       bubble && bubble->property("mentionBarVisible").toBool());
            out.insert(QStringLiteral("pill"),
                       pill && pill->property("own").toBool());
            out.insert(QStringLiteral("pillColor"),
                       pill ? pill->property("color").value<QColor>() : QColor{});
            out.insert(QStringLiteral("senderColor"),
                       sender ? sender->property("color").value<QColor>()
                              : QColor{});
            out.insert(QStringLiteral("accessible"),
                       quote ? QQmlProperty::read(
                                   quote, QStringLiteral("Accessible.name"),
                                   qmlContext(quote)).toString()
                             : QString{});
            return out;
        };

        const QVariantMap direct = row(true, false, false, false);
        QVERIFY2(direct.value(QStringLiteral("built")).toBool(),
                 "the reply row did not load");
        QVERIFY2(direct.value(QStringLiteral("bar")).toBool(),
                 "a reply to my message without m.mentions has no bar");
        QVERIFY2(direct.value(QStringLiteral("pill")).toBool(),
                 "the quote of my message is not marked as mine");
        QVERIFY(direct.value(QStringLiteral("pillColor")).value<QColor>().alphaF()
                > 0.0);
        QVERIFY2(direct.value(QStringLiteral("accessible")).toString()
                     .contains(QStringLiteral("Your message")),
                 qPrintable(direct.value(QStringLiteral("accessible")).toString()));

        const QVariantMap other = row(false, false, false, false);
        QVERIFY2(!other.value(QStringLiteral("bar")).toBool(),
                 "a reply to someone else is highlighted");
        QVERIFY(!other.value(QStringLiteral("pill")).toBool());
        QVERIFY2(other.value(QStringLiteral("senderColor")).value<QColor>()
                     != direct.value(QStringLiteral("senderColor")).value<QColor>(),
                 "my name in the quote did not take the own-name ink");
        QVERIFY(other.value(QStringLiteral("accessible")).toString()
                    .contains(QStringLiteral("Bob")));

        const QVariantMap quiet = row(true, false, true, false);
        QVERIFY2(!quiet.value(QStringLiteral("bar")).toBool(),
                 "a user rule that does not highlight must suppress the bar");
        const QVariantMap loud = row(true, false, true, true);
        QVERIFY2(loud.value(QStringLiteral("bar")).toBool(),
                 "a highlighted verdict must keep the bar");
        const QVariantMap ownReply = row(true, true, false, false);
        QVERIFY2(!ownReply.value(QStringLiteral("bar")).toBool(),
                 "my own reply to my message is highlighted");
    }

    void aRowWithLoadedRepliesShowsTheirCount()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("repliesCount"), 2);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(settle());
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY2(chip && chip->isVisible(),
                 "a message with loaded replies must show the reply chip");
        QQuickItem *label = find(d, "messageRepliesChipLabel");
        QVERIFY(label);
        const QString text = label->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("2")),
                 qPrintable(QStringLiteral("chip text %1 has no count").arg(text)));
        QTRY_VERIFY(chip->width() > 0);
        QTRY_VERIFY2(chip->width() < d.root->width() / 2,
                     qPrintable(QStringLiteral("reply chip is %1px wide in a "
                                               "%2px row: it is a bar, not a pill")
                                    .arg(chip->width()).arg(d.root->width())));
        QTRY_VERIFY2(qAbs(chip->width() - chip->implicitWidth()) < 2.0,
                     qPrintable(QStringLiteral("reply chip width %1 differs "
                                               "from its implicit width %2")
                                    .arg(chip->width())
                                    .arg(chip->implicitWidth())));
    }

    void theRepliesPopupIsCreatedOnlyWhenOpened()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("repliesCount"), 1);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(settle());
        QVERIFY2(!objectNamed(d, "messageRepliesPopup"),
                 "the replies popup must not exist before it is opened");
        QVERIFY2(!repliesPopup(d),
                 "the replies popup loader must be empty before it is opened");
        QVERIFY(installTimelineStub(d));
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        QVERIFY(QMetaObject::invokeMethod(chip, "activate"));
        QTRY_VERIFY(repliesPopup(d) != nullptr);
        QObject *popup = repliesPopup(d);
        QTRY_VERIFY(popup->property("opened").toBool());
        QQuickItem *list = popupItem(popup, "messageRepliesList");
        QVERIFY(list);
        QTRY_COMPARE(list->property("count").toInt(), 1);
        QVERIFY(QMetaObject::invokeMethod(popup, "close"));
        QTRY_VERIFY(repliesPopup(d) == nullptr);
    }

    void aRepliesRowNavigatesAndClosesThePopup()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("repliesCount"), 1);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(settle());
        QObject *stub = installTimelineStub(d);
        QVERIFY(stub);
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        QVERIFY(QMetaObject::invokeMethod(chip, "activate"));
        QTRY_VERIFY(repliesPopup(d) != nullptr);
        QObject *popup = repliesPopup(d);
        QQuickItem *list = popupItem(popup, "messageRepliesList");
        QVERIFY(list);
        QQuickItem *row = nullptr;
        QTRY_VERIFY(QMetaObject::invokeMethod(
                        list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, row),
                        Q_ARG(int, 0))
                    && row != nullptr);
        QVERIFY(QMetaObject::invokeMethod(row, "activate"));
        QTRY_COMPARE(stub->property("navigatedEventId").toString(),
                     QStringLiteral("$r1"));
        QTRY_VERIFY(repliesPopup(d) == nullptr);
    }

    void popupFollowsReplyContentChanges()
    {
        const QString room = QStringLiteral("!replypopup:mock.local");
        AppController controller(AppController::MockBackend);
        MockMatrixClient client;
        TimelineModel model;
        model.setClient(&client);

        const QDateTime base =
            QDateTime::fromMSecsSinceEpoch(1700000000000);
        TimelineEvent target;
        target.eventId = QStringLiteral("$a");
        target.roomId = room;
        target.sender = QStringLiteral("@me:mock.local");
        target.body = QStringLiteral("question");
        target.timestamp = base;
        TimelineEvent first;
        first.eventId = QStringLiteral("$r1");
        first.roomId = room;
        first.sender = QStringLiteral("@bob:mock.local");
        first.body = QStringLiteral("old secret");
        first.replyToEventId = target.eventId;
        first.timestamp = base.addSecs(1);
        TimelineEvent second;
        second.eventId = QStringLiteral("$r2");
        second.roomId = room;
        second.sender = QStringLiteral("@carol:mock.local");
        second.body = QStringLiteral("second");
        second.replyToEventId = target.eventId;
        second.timestamp = base.addSecs(2);
        client.resetTimelineForTest(room, { target, first, second }, 0);
        model.setRoomId(room);
        QCOMPARE(model.rowCount(), 3);

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("eventId"), target.eventId);
        fixture.insert(QStringLiteral("itemId"), target.eventId);
        fixture.insert(QStringLiteral("repliesCount"), 2);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(settle());
        QVERIFY(installTimelineModelStub(d, &model));
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        QVERIFY(QMetaObject::invokeMethod(chip, "activate"));
        QTRY_VERIFY(repliesPopup(d) != nullptr);
        QQuickItem *list = popupItem(repliesPopup(d), "messageRepliesList");
        QVERIFY(list);
        QTRY_COMPARE(list->property("count").toInt(), 2);
        auto previewAt = [&list](int row) {
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(
                list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item),
                Q_ARG(int, row));
            if (!item)
                return QString{};
            QQuickItem *label = item->findChild<QQuickItem *>(
                QStringLiteral("messageRepliesRowPreview"));
            return label ? label->property("text").toString() : QString{};
        };
        QTRY_COMPARE(previewAt(0), QStringLiteral("old secret"));

        TimelineEvent edited = first;
        edited.body = QStringLiteral("new secret");
        client.changeEventAtForTest(room, 1, edited);
        QTRY_COMPARE(previewAt(0), QStringLiteral("new secret"));
        QTRY_COMPARE(list->property("count").toInt(), 2);
        QVERIFY(!previewAt(0).contains(QStringLiteral("old secret")));

        Q_EMIT client.eventRedacted(room, first.eventId);
        QTRY_COMPARE(list->property("count").toInt(), 1);
        QTRY_COMPARE(previewAt(0), QStringLiteral("second"));
        QVERIFY(!previewAt(0).contains(QStringLiteral("old secret")));

        client.resetTimelineForTest(room, { target, second }, 0);
        QTRY_VERIFY(repliesPopup(d) == nullptr);

        chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        QVERIFY(QMetaObject::invokeMethod(chip, "activate"));
        QTRY_VERIFY(repliesPopup(d) != nullptr);
        Q_EMIT client.eventRedacted(room, target.eventId);
        QTRY_VERIFY(repliesPopup(d) == nullptr);
    }

    void keyboardActivatesARepliesRow_data()
    {
        QTest::addColumn<bool>("rebound");
        QTest::addColumn<bool>("scrollAway");
        QTest::newRow("native") << false << false;
        QTest::newRow("shared") << true << false;
        QTest::newRow("shared-offscreen") << true << true;
    }

    void keyboardActivatesARepliesRow()
    {
        QFETCH(bool, rebound);
        QFETCH(bool, scrollAway);
        AppController controller(AppController::MockBackend);
        if (rebound)
            QCOMPARE(controller.shortcuts()->setBinding(QStringLiteral("dialog.activate"),
                                                         QStringLiteral("Ctrl+Return")), QString());
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("repliesCount"), 1);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(settle());
        QObject *stub = installTimelineStub(d);
        QVERIFY(stub);
        if (scrollAway)
            QVERIFY(stub->setProperty("replyCount", 24));
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        d.window->requestActivate();
        chip->forceActiveFocus();
        QVERIFY(QTest::qWaitFor([chip] { return chip->hasActiveFocus(); }, 2000));
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_VERIFY(repliesPopup(d) != nullptr);
        QObject *popup = repliesPopup(d);
        QTRY_VERIFY(popup->property("opened").toBool());

        auto *list = popupItem(popup, "messageRepliesList");
        QVERIFY(list);
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QVERIFY(stub->property("navigatedEventId").toString().isEmpty());
        const auto rowVisible = [&] {
            auto *row = list->property("currentItem").value<QQuickItem *>();
            if (!row || row->height() <= 0 || list->height() <= 0)
                return false;
            const qreal top = row->mapToItem(list, QPointF()).y();
            return top < list->height() && top + row->height() > 0;
        };
        QTRY_VERIFY(rowVisible());
        if (scrollAway) {
            const qreal end = list->property("contentHeight").toReal() - list->height();
            QVERIFY(end > list->height());
            QVERIFY(list->setProperty("contentY", end));
            QTRY_VERIFY(!rowVisible());
            QCOMPARE(list->property("currentIndex").toInt(), 0);
            QTest::keyClick(d.window.get(), Qt::Key_Return, Qt::ControlModifier);
            QVERIFY(stub->property("navigatedEventId").toString().isEmpty());
            QTRY_VERIFY(rowVisible());
        }
        QTest::keyClick(d.window.get(), Qt::Key_Return,
                        rebound ? Qt::ControlModifier : Qt::NoModifier);
        QTRY_COMPARE(stub->property("navigatedEventId").toString(),
                     QStringLiteral("$r1"));
        QTRY_VERIFY(repliesPopup(d) == nullptr);
    }

    void repliesPopupUsesReboundNavigationAndEscapeRestoresFocus()
    {
        AppController controller(AppController::MockBackend);
        QCOMPARE(controller.shortcuts()->setBinding(QStringLiteral("replies.nextItem"),
                                                     QStringLiteral("J")), QString());
        QCOMPARE(controller.shortcuts()->setBinding(QStringLiteral("dialog.previousItem"),
                                                     QStringLiteral("Alt+P")), QString());
        QCOMPARE(controller.shortcuts()->setBinding(QStringLiteral("replies.close"),
                                                     QStringLiteral("X")), QString());
        Delegate d;
        auto fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("repliesCount"), 2);
        QVERIFY(createDelegate(controller, fixture, d));
        auto *stub = installTimelineStub(d);
        QVERIFY(stub && stub->setProperty("replyCount", 2));
        auto *chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        d.window->requestActivate();
        chip->forceActiveFocus();
        QTRY_VERIFY(chip->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_VERIFY(repliesPopup(d));
        auto *list = popupItem(repliesPopup(d), "messageRepliesList");
        QVERIFY(list);
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QTest::keyClick(d.window.get(), Qt::Key_J);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QTest::keyClick(d.window.get(), Qt::Key_P, Qt::AltModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QTest::keyClick(d.window.get(), Qt::Key_End);
        QTest::keyClick(d.window.get(), Qt::Key_Home);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QTest::keyClick(d.window.get(), Qt::Key_End);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QVERIFY(stub->property("navigatedEventId").toString().isEmpty());
        QTest::keyClick(d.window.get(), Qt::Key_Escape);
        QTRY_VERIFY(!repliesPopup(d));
        QTRY_VERIFY(chip->hasActiveFocus());
        QVERIFY(stub->property("navigatedEventId").toString().isEmpty());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_VERIFY(repliesPopup(d));
        QTRY_VERIFY(repliesPopup(d)->property("opened").toBool());
        QTest::keyClick(d.window.get(), Qt::Key_X);
        QTRY_VERIFY(!repliesPopup(d));
        QTRY_VERIFY(chip->hasActiveFocus());
    }

    void reusingARowClosesTheRepliesPopup()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("repliesCount"), 1);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(settle());
        QVERIFY(installTimelineStub(d));
        QQuickItem *chip = find(d, "messageRepliesChip");
        QVERIFY(chip);
        QVERIFY(QMetaObject::invokeMethod(chip, "activate"));
        QTRY_VERIFY(repliesPopup(d) != nullptr);
        QObject *popup = repliesPopup(d);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(d.root, "resetForReuse"));
        QTRY_VERIFY(repliesPopup(d) == nullptr);
    }
};

QTEST_MAIN(MessageRepliesQmlTest)
#include "MessageRepliesQmlTest.moc"
