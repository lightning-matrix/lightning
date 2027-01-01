#include <QtTest/QtTest>

#include <memory>

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalBlocker>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimeZone>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "support/SettledClick.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
constexpr int kLongLines = 160;
const QString kRoom = QStringLiteral("!general:mock.local");
const QString kLong = QStringLiteral("$long");
const QString kCode = QStringLiteral("$code");

TimelineEvent message(const QString &id, const QString &body, int second)
{
    TimelineEvent e;
    e.eventId = id;
    e.sender = QStringLiteral("@bob:mock.local");
    e.senderDisplayName = QStringLiteral("Bob");
    e.body = body;
    e.type = TimelineEvent::TextMessage;
    e.status = TimelineEvent::Sent;
    e.timestamp = QDateTime(QDate(2026, 3, 4), QTime(12, 0), QTimeZone::UTC).addSecs(second);
    return e;
}

QString lines(int count)
{
    QStringList out;
    for (int i = 0; i < count; ++i)
        out << QStringLiteral("line number %1").arg(i);
    return out.join(QLatin1Char('\n'));
}
}

class MessageFoldQmlTest : public QObject
{
    Q_OBJECT

    struct Pane {
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQuickItem *timeline = nullptr;
        MockMatrixClient *mock = nullptr;
    };

    static QList<TimelineEvent> conversation()
    {
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i)
            events << message(QStringLiteral("$b%1").arg(i), QStringLiteral("before"), i);
        events << message(kLong, lines(kLongLines), 100);
        events << message(QStringLiteral("$short"), lines(12), 101);
        TimelineEvent code = message(kCode, lines(kLongLines), 102);
        QString html = QStringLiteral("<p>first paragraph</p>"
                                      "<pre><code>int main() {}</code></pre>");
        for (int i = 0; i < kLongLines; ++i)
            html += QStringLiteral("<p>paragraph %1</p>").arg(i);
        code.formattedBody = html;
        events << code;
        for (int i = 0; i < 40; ++i)
            events << message(QStringLiteral("$a%1").arg(i), QStringLiteral("after"), 200 + i);
        return events;
    }

    bool settled(AppController &controller, Pane &pane)
    {
        return QTest::qWaitFor([&] {
            return pane.timeline->property("presentationReady").toBool()
                && pane.timeline->property("count").toInt() >= 83
                && !controller.pagination()->busy() && row(pane, kLong);
        }, 8000);
    }

    bool boot(AppController &controller, Pane &pane)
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
        controller.setCurrentRoomId(kRoom);
        pane.mock->resetTimelineForTest(kRoom, conversation(), 0);
        pane.engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        QSignalSpy created(&pane.engine, &QQmlApplicationEngine::objectCreated);
        pane.engine.loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("TimelinePane"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            return false;
        pane.root = qobject_cast<QQuickItem *>(created.at(0).at(0).value<QObject *>());
        if (!pane.root)
            return false;
        pane.window.resize(900, 700);
        pane.root->setParentItem(pane.window.contentItem());
        pane.root->setSize(QSizeF(900, 700));
        pane.window.show();
        pane.timeline = pane.root->findChild<QQuickItem *>(QStringLiteral("timelineListView"));
        if (!pane.timeline || !settled(controller, pane))
            return false;
        QTest::qWait(400);
        return true;
    }

    static QQuickItem *row(const Pane &pane, const QString &id)
    {
        QVariant found;
        QMetaObject::invokeMethod(pane.timeline, "delegateForStableId",
                                  Q_RETURN_ARG(QVariant, found), Q_ARG(QVariant, id));
        return qobject_cast<QQuickItem *>(found.value<QObject *>());
    }

    static QQuickItem *part(QQuickItem *row, const char *name)
    {
        return row ? row->findChild<QQuickItem *>(QLatin1String(name)) : nullptr;
    }

    static bool folded(const Pane &pane, const QString &id)
    {
        QQuickItem *r = row(pane, id);
        return r && r->property("folded").toBool();
    }

    static qreal top(const Pane &pane, QQuickItem *row)
    {
        const QRectF view = pane.timeline->mapRectToScene(
            QRectF(0, 0, pane.timeline->width(), pane.timeline->height()));
        // The view and its rows are both turned, so a row's own origin is its top.
        return row->mapToScene(QPointF(0, 0)).y() - view.top();
    }

    static void scrollTo(const Pane &pane, QQuickItem *row, qreal offset)
    {
        pane.timeline->setProperty("stickToBottom", false);
        pane.timeline->setProperty("contentY", row->y() + row->height()
                                                   - pane.timeline->height() + offset);
        QMetaObject::invokeMethod(pane.timeline, "captureViewAnchor");
        QTest::qWait(300);
    }

    static QString run(const Pane &pane, const QString &code)
    {
        QQmlExpression expression(qmlContext(pane.timeline), pane.timeline, code);
        expression.evaluate();
        return expression.hasError() ? expression.error().toString() : QString();
    }

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("message-fold-qml-test"));
    }

    void aLongMessageOpensAndFoldsWhereItIs_data()
    {
        QTest::addColumn<int>("layout");
        QTest::addColumn<QString>("id");
        QTest::newRow("text") << 0 << kLong;
        QTest::newRow("text-in-bubbles") << 1 << kLong;
        QTest::newRow("with-code") << 0 << kCode;
    }

    void aLongMessageOpensAndFoldsWhereItIs()
    {
        QFETCH(int, layout);
        QFETCH(QString, id);
        AppController controller(AppController::MockBackend);
        controller.settings()->setBubbleScope(SettingsManager::kBubbleScopeAll);
        controller.settings()->setMessageLayout(layout);
        Pane pane;
        QVERIFY(boot(controller, pane));
        QQuickItem *r = row(pane, id);
        QVERIFY(r);
        QVERIFY(folded(pane, id));
        const qreal shown = r->property("foldShownHeight").toReal();
        const qreal full = r->property("foldFullHeight").toReal();
        QVERIFY2(shown > 100 && shown < 700 && full > shown * 2,
                 qPrintable(QStringLiteral("%1 of %2").arg(shown).arg(full)));
        const qreal foldedHeight = r->height();
        QVERIFY2(foldedHeight < shown + 120, qPrintable(QString::number(foldedHeight)));

        // Nothing of the text is lost, and a short message is left alone.
        QVERIFY(controller.timeline()->copyTextForEvent(id).contains(
            QStringLiteral("line number 159")));
        QQuickItem *shortRow = row(pane, QStringLiteral("$short"));
        QVERIFY(shortRow && !shortRow->property("foldable").toBool());
        QVERIFY(!part(shortRow, "messageFoldToggle"));

        scrollTo(pane, r, 60);
        const qreal before = top(pane, r);
        QQuickItem *toggle = part(r, "messageFoldToggle");
        QVERIFY(toggle);
        QVERIFY(testsupport::clickWhenSettled(&pane.window, toggle));
        QTRY_VERIFY(!folded(pane, id));
        QVERIFY2(qAbs(top(pane, r) - before) < 1.5, "opening moved the message");
        QTest::qWait(500);
        QVERIFY(!r->property("heightSeedActive").toBool());
        QVERIFY(r->height() > full);
        QVERIFY2(qAbs(top(pane, r) - before) < 1.5, "the message moved after opening");

        // Folding from far down the text brings its start back on screen.
        scrollTo(pane, r, -full / 2);
        toggle = part(r, "messageFoldToggle");
        QVERIFY(toggle);
        toggle->forceActiveFocus();
        QTest::keyClick(&pane.window, Qt::Key_Return);
        QTRY_VERIFY(folded(pane, id));
        QTest::qWait(500);
        QCOMPARE(r->height(), foldedHeight);
        const qreal back = top(pane, r);
        QVERIFY2(back >= 0 && back < 40, qPrintable(QString::number(back)));
    }

    void anOpenedMessageStaysOpenWhenItsRowIsBuiltAgain()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane));
        QVERIFY(QMetaObject::invokeMethod(row(pane, kLong), "toggleFold"));
        QTRY_VERIFY(!folded(pane, kLong));
        pane.mock->resetTimelineForTest(kRoom, conversation(), 0);
        QVERIFY(settled(controller, pane));
        QTest::qWait(300);
        QVERIFY(row(pane, kLong)->property("foldable").toBool());
        QVERIFY(!folded(pane, kLong));
        QVERIFY(folded(pane, kCode));
    }

    void aJumpToTheMessageOpensIt()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane));
        const int source = controller.timeline()->rowForStableId(kLong);
        QVERIFY(source >= 0);
        QCOMPARE(run(pane, QStringLiteral("beginNavigationLanding(%1, 0, true)").arg(source)),
                 QString());
        QTRY_VERIFY(!folded(pane, kLong));
        QTest::qWait(400);
        const qreal at = top(pane, row(pane, kLong));
        QVERIFY2(at > 0 && at < pane.timeline->height() / 2, qPrintable(QString::number(at)));
        QVERIFY(folded(pane, kCode));
    }

    void aFindHitOpensItOnlyWhenItIsHidden()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane));
        const int source = controller.timeline()->rowForStableId(kLong);
        const QString land = QStringLiteral("beginNavigationLanding(%1, 0, true, undefined, true)")
                                 .arg(source);

        controller.timeline()->beginSearch(QStringLiteral("line number 0"));
        for (int i = 0; i < 5
             && controller.timeline()->searchCurrentEventId() != kLong; ++i)
            controller.timeline()->searchNext();
        QCOMPARE(controller.timeline()->searchCurrentEventId(), kLong);
        QCOMPARE(run(pane, land), QString());
        QTest::qWait(400);
        QVERIFY(folded(pane, kLong));

        controller.timeline()->updateSearch(QStringLiteral("line number 140"));
        for (int i = 0; i < 5
             && controller.timeline()->searchCurrentEventId() != kLong; ++i)
            controller.timeline()->searchNext();
        QCOMPARE(controller.timeline()->searchCurrentEventId(), kLong);
        QCOMPARE(run(pane, land), QString());
        QTRY_VERIFY(!folded(pane, kLong));
        QQuickItem *body = part(row(pane, kLong), "messageBody");
        QVERIFY(body);
        const auto matchY = [&] {
            QQmlExpression hit(qmlContext(body), body, QStringLiteral(
                "positionToRectangle(getText(0, length).lastIndexOf('line number 140')).y"));
            bool ok = false;
            const qreal y = hit.evaluate().toDouble(&ok);
            return ok ? body->mapToItem(pane.timeline, QPointF(0, y)).y() : -1;
        };
        QTRY_VERIFY(matchY() > 0 && matchY() < pane.timeline->height());
    }

    void aGlobalServerSearchHitLandsOnTheMatchedLineInContext()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane));

        const QString query = QStringLiteral("line number 54");
        const auto all = conversation();
        const auto &hit = all.at(40);
        QCOMPARE(hit.eventId, kLong);
        auto recent = all;
        recent.removeAt(40);
        pane.mock->resetTimelineForTest(kRoom, recent, 0);
        {
            const QSignalBlocker blocker(pane.mock);
            pane.mock->resetTimelineForTest(kRoom, all, 0);
        }
        QCOMPARE(controller.timeline()->rowForStableId(kLong), -1);
        pane.mock->setEventContextEnabled(true);
        pane.mock->setHoldEventContext(true);
        pane.mock->mockSearchResults = {QVariantMap{
            {QStringLiteral("roomId"), kRoom},
            {QStringLiteral("eventId"), kLong},
            {QStringLiteral("body"), hit.body},
            {QStringLiteral("sender"), hit.sender},
            {QStringLiteral("senderDisplayName"), hit.senderDisplayName},
            {QStringLiteral("timestampMs"), hit.timestamp.toMSecsSinceEpoch()},
            {QStringLiteral("msgtype"), QStringLiteral("m.text")},
        }};

        QQmlComponent component(&pane.engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("MessageSearchDialog"));
        QTRY_VERIFY(!component.isLoading());
        std::unique_ptr<QObject> dialog(component.createWithInitialProperties({
            {QStringLiteral("parent"), QVariant::fromValue(pane.window.contentItem())},
        }));
        QVERIFY2(dialog, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(dialog.get(), "openDialog",
                                          Q_ARG(QVariant, query)));
        auto *search = controller.messageSearch();
        search->setSource(QStringLiteral("server"));
        search->search();
        QTRY_COMPARE(search->rowCount({}), 1);
        QVERIFY(QMetaObject::invokeMethod(dialog.get(), "activateResult",
                                          Q_ARG(QVariant, 0)));
        auto *context = controller.eventContext();
        QTRY_COMPARE(context->state(), ContextController::Opening);
        QTRY_VERIFY(search->query().isEmpty());
        pane.mock->deliverHeldEventContext();
        QTRY_COMPARE(context->state(), ContextController::Ready);

        auto *view = part(pane.root, "contextView");
        QVERIFY(view);
        auto *list = part(view, "contextList");
        QVERIFY(list);
        QTRY_VERIFY(view->property("targetPositioned").toBool());
        QQuickItem *landed = nullptr;
        QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, landed),
                                          Q_ARG(int, context->targetRow())));
        QVERIFY(landed);
        QVERIFY(landed->property("foldable").toBool());
        QVERIFY(!landed->property("folded").toBool());
        auto *body = part(landed, "messageBody");
        QVERIFY(body);
        const auto matchY = [&] {
            QRectF rect;
            const int position = hit.body.indexOf(query);
            if (!QMetaObject::invokeMethod(body, "positionToRectangle",
                                           Q_RETURN_ARG(QRectF, rect),
                                           Q_ARG(int, position)))
                return -1.0;
            return body->mapToItem(list, rect.topLeft()).y();
        };
        QTRY_VERIFY(matchY() >= 0 && matchY() < list->height());
        QVERIFY(body->property("text").toString().contains(
            QStringLiteral("\">%1</span>").arg(query)));
    }

    void aSelectionThatRunsIntoTheHiddenPartOpensIt()
    {
        AppController controller(AppController::MockBackend);
        Pane pane;
        QVERIFY(boot(controller, pane));
        QQuickItem *r = row(pane, kLong);
        scrollTo(pane, r, 60);
        QQuickItem *body = part(r, "messageBody");
        QVERIFY(body);
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 0), Q_ARG(int, 10)));
        QTest::qWait(200);
        QVERIFY(folded(pane, kLong));
        const qreal before = top(pane, r);
        QVERIFY(QMetaObject::invokeMethod(body, "selectAll"));
        QTRY_VERIFY(!folded(pane, kLong));
        QTest::qWait(300);
        QVERIFY2(qAbs(top(pane, r) - before) < 1.5, "opening moved the message");
        QVERIFY(body->property("selectedText").toString().size() > 1000);

        // Folding it again wins over a selection that is still there.
        QVERIFY(QMetaObject::invokeMethod(r, "toggleFold"));
        QTRY_VERIFY(folded(pane, kLong));
    }
};

QTEST_MAIN(MessageFoldQmlTest)
#include "MessageFoldQmlTest.moc"
