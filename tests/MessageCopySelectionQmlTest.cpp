#include <QtTest/QtTest>

#include <memory>

#include <QClipboard>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
const QString kRoom = QStringLiteral("!general:mock.local");
const QString kEvent = QStringLiteral("$copysel");
const QString kBody = QStringLiteral("hello brave new world");
}

class MessageCopySelectionQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Delegate {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        std::unique_ptr<QObject> hostOwner;
        QQuickItem *root = nullptr;
    };

    static QVariantMap fixture(AppController &controller)
    {
        QVariantMap f;
        const auto roles = controller.timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            f.insert(QString::fromUtf8(it.value()), QVariant{});
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), true);
        f.insert(QStringLiteral("eventId"), kEvent);
        f.insert(QStringLiteral("itemId"), QStringLiteral("uid-copysel"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@alice:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Alice"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("A"));
        f.insert(QStringLiteral("body"), kBody);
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

    static bool seedTimeline(AppController &controller)
    {
        auto *mock = controller.findChild<MockMatrixClient *>();
        if (!mock)
            return false;
        controller.setCurrentRoomId(kRoom);
        TimelineEvent e;
        e.eventId = kEvent;
        e.itemId = QStringLiteral("uid-copysel");
        e.roomId = kRoom;
        e.sender = QStringLiteral("@alice:mock.local");
        e.senderDisplayName = QStringLiteral("Alice");
        e.body = kBody;
        e.timestamp = QDateTime::currentDateTimeUtc().addSecs(-600);
        e.type = TimelineEvent::TextMessage;
        e.status = TimelineEvent::Sent;
        mock->resetTimelineForTest(kRoom, { e }, 0);
        return QTest::qWaitFor([&] {
            return !controller.timeline()->copyTextForEvent(kEvent).isEmpty();
        }, kSignalTimeoutMs);
    }

    // The roleNames-loop fixture does not build the segmented path; this one does.
    static QVariantMap segmentsFixture(AppController &controller,
                                       const QVariantList &segments)
    {
        QVariantMap f;
        const auto roles = controller.timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            f.insert(QString::fromUtf8(it.value()), QVariant{});
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("isCallEvent"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), false);
        f.insert(QStringLiteral("eventId"), kEvent);
        f.insert(QStringLiteral("itemId"), QStringLiteral("uid-copysel"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@alice:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Alice"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("A"));
        f.insert(QStringLiteral("body"), kBody);
        f.insert(QStringLiteral("eventType"), 0);
        f.insert(QStringLiteral("status"), 0);
        f.insert(QStringLiteral("isOwn"), false);
        f.insert(QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc());
        f.insert(QStringLiteral("redacted"), false);
        f.insert(QStringLiteral("edited"), false);
        f.insert(QStringLiteral("isEncrypted"), false);
        f.insert(QStringLiteral("isDecrypted"), true);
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
        f.insert(QStringLiteral("mediaMimetype"), QString{});
        f.insert(QStringLiteral("reactions"), QVariantList{});
        f.insert(QStringLiteral("replyToEventId"), QString{});
        f.insert(QStringLiteral("isThreadRoot"), false);
        f.insert(QStringLiteral("mentionsMe"), false);
        f.insert(QStringLiteral("mentionsRoom"), false);
        f.insert(QStringLiteral("isLocalEcho"), false);
        f.insert(QStringLiteral("readReceipts"), QVariantList{});
        f.insert(QStringLiteral("readReceiptsTotal"), 0);
        f.insert(QStringLiteral("sentReceipt"), false);
        f.insert(QStringLiteral("messageSegments"), segments);
        return f;
    }

    bool createDelegate(AppController &controller, Delegate &out)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty("app", &controller);
        out.engine->rootContext()->setContextProperty(
            "model", fixture(controller));
        QSignalSpy createdSpy(out.engine.get(),
                              &QQmlApplicationEngine::objectCreated);
        out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("MessageDelegate"));
        if (createdSpy.isEmpty() && !createdSpy.wait(kSignalTimeoutMs))
            return false;
        out.root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (!out.root)
            return false;
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(700, 480);
        out.root->setParentItem(out.window->contentItem());
        out.root->setWidth(640);
        out.window->show();
        out.window->requestActivate();
        QTest::qWaitForWindowExposed(out.window.get());
        return true;
    }

    bool createSegmentedDelegate(AppController &controller, Delegate &out,
                                 const QVariantList &segments)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty("app", &controller);
        out.engine->rootContext()->setContextProperty(
            "model", segmentsFixture(controller, segments));
        QQmlComponent component(out.engine.get());
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    id: host
    width: 640
    height: 900
    MessageDelegate {
        objectName: "segmentedMessageRow"
        width: host.width
    }
}
)QML", QUrl(QStringLiteral("qrc:/message-copy-selection-code-host.qml")));
        if (!component.errors().isEmpty())
            return false;
        std::unique_ptr<QObject> host(component.create());
        if (!host)
            return false;
        out.root = host->findChild<QQuickItem *>(
            QStringLiteral("segmentedMessageRow"));
        if (!out.root)
            return false;
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(700, 900);
        auto *hostItem = qobject_cast<QQuickItem *>(host.get());
        if (!hostItem)
            return false;
        hostItem->setParentItem(out.window->contentItem());
        out.hostOwner = std::move(host);
        out.window->show();
        out.window->requestActivate();
        QTest::qWaitForWindowExposed(out.window.get());
        return true;
    }

    static QString plainLines(QString text)
    {
        text.replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
        text.replace(QChar::LineSeparator, QLatin1Char('\n'));
        return text;
    }

    static QQuickItem *bodyOf(const Delegate &d)
    {
        QQuickItem *found = nullptr;
        QTest::qWaitFor([&] {
            found = d.root->findChild<QQuickItem *>(
                QStringLiteral("messageBody"));
            return found != nullptr;
        }, kSignalTimeoutMs);
        return found;
    }

    static void rightClick(const Delegate &d, QQuickItem *body)
    {
        const QPointF p = body->mapToScene(
            QPointF(body->width() / 2, body->height() / 2));
        QTest::mouseClick(d.window.get(), Qt::RightButton, Qt::NoModifier,
                          p.toPoint());
    }

    static QObject *openMenu(const Delegate &d)
    {
        auto *menu = d.root->findChild<QObject *>(
            QStringLiteral("messageContextMenu"));
        if (!menu)
            return nullptr;
        QTest::qWaitFor([&] { return menu->property("opened").toBool(); },
                        kSignalTimeoutMs);
        return menu->property("opened").toBool() ? menu : nullptr;
    }

    static QObject *item(QObject *menu, const char *name)
    {
        return menu->findChild<QObject *>(QLatin1String(name));
    }

    static QString firstVisibleItem(QObject *menu)
    {
        QString best;
        qreal bestY = 1e12;
        const auto items = menu->findChildren<QQuickItem *>();
        for (QQuickItem *it : items) {
            if (!it->objectName().endsWith(QLatin1String("MenuItem"))
                    || !it->isVisible())
                continue;
            const qreal y = it->mapToScene(QPointF(0, 0)).y();
            if (y < bestY) {
                bestY = y;
                best = it->objectName();
            }
        }
        return best;
    }

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("message-copy-selection-qml-test"));
    }

    void withASelectionTheMenuLeadsWithCopySelection()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(seedTimeline(controller));
        Delegate d;
        QVERIFY(createDelegate(controller, d));
        QQuickItem *body = bodyOf(d);
        QVERIFY(body);
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 6),
                                          Q_ARG(int, 11)));
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("brave"));
        rightClick(d, body);
        QObject *menu = openMenu(d);
        QVERIFY2(menu, "the context menu did not open on a right click");

        QObject *sel = item(menu, "copySelectionMenuItem");
        QVERIFY2(sel, "there is no Copy selection item");
        QVERIFY2(sel->property("visible").toBool(),
                 "Copy selection is hidden although text is selected");
        QCOMPARE(sel->property("text").toString(),
                 QStringLiteral("Copy selection"));
        QCOMPARE(firstVisibleItem(menu), QStringLiteral("copySelectionMenuItem"));
        QCOMPARE(sel->property("accel").toString(), QStringLiteral("Ctrl+C"));

        QObject *whole = item(menu, "copyTextMenuItem");
        QVERIFY(whole);
        QVERIFY2(whole->property("accel").toString().isEmpty(),
                 "Copy text still carries the Ctrl+C hint beside Copy selection");

        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QMetaObject::invokeMethod(sel, "triggered");
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("brave"));
    }

    void withoutASelectionTheMenuIsUnchanged()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(seedTimeline(controller));
        Delegate d;
        QVERIFY(createDelegate(controller, d));
        QQuickItem *body = bodyOf(d);
        QVERIFY(body);
        rightClick(d, body);
        QObject *menu = openMenu(d);
        QVERIFY2(menu, "the context menu did not open on a right click");

        QObject *sel = item(menu, "copySelectionMenuItem");
        QVERIFY2(sel, "there is no Copy selection item");
        QVERIFY2(!sel->property("visible").toBool(),
                 "Copy selection is offered with nothing selected");
        QObject *whole = item(menu, "copyTextMenuItem");
        QVERIFY(whole);
        QCOMPARE(whole->property("text").toString(), QStringLiteral("Copy text"));
        QCOMPARE(whole->property("accel").toString(), QStringLiteral("Ctrl+C"));
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QMetaObject::invokeMethod(whole, "triggered");
        QCOMPARE(QGuiApplication::clipboard()->text(), kBody);
    }

    void shiftArrowsAdjustTheSelectedTextAndCtrlCCopiesIt()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(seedTimeline(controller));
        Delegate d;
        QVERIFY(createDelegate(controller, d));
        QQuickItem *body = bodyOf(d);
        QVERIFY(body);
        body->forceActiveFocus();
        QTRY_VERIFY(body->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 6),
                                          Q_ARG(int, 11)));
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("brave"));

        QTest::keyClick(d.window.get(), Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE(body->property("selectionEnd").toInt(), 12);
        QCOMPARE(body->property("selectionStart").toInt(), 6);
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("brave "));

        QTest::keyClick(d.window.get(), Qt::Key_Left, Qt::ShiftModifier);
        QTRY_COMPARE(body->property("selectionEnd").toInt(), 11);
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("brave"));

        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 6),
                                          Q_ARG(int, 6)));
        QTest::keyClick(d.window.get(), Qt::Key_Right,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(body->property("selectionEnd").toInt(), 12);
        QCOMPARE(body->property("selectionStart").toInt(), 6);
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("brave "));

        QTest::keyClick(d.window.get(), Qt::Key_Left, Qt::ShiftModifier);
        QTRY_COMPARE(body->property("selectionEnd").toInt(), 11);
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("brave"));

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(d.window.get(), Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     QStringLiteral("brave"));

        QTest::keyClick(d.window.get(), Qt::Key_Escape);
        QTRY_VERIFY(body->property("selectedText").toString().isEmpty());
    }

    void shiftClickExtendsTheSelectionToTheClickPoint()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(seedTimeline(controller));
        Delegate d;
        QVERIFY(createDelegate(controller, d));
        QQuickItem *body = bodyOf(d);
        QVERIFY(body);
        QVERIFY(body->property("length").toInt() > 17);
        body->forceActiveFocus();
        QTRY_VERIFY(body->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 0),
                                          Q_ARG(int, 5)));
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("hello"));

        QRectF targetRect;
        QVERIFY(QMetaObject::invokeMethod(body, "positionToRectangle",
                                          Q_RETURN_ARG(QRectF, targetRect),
                                          Q_ARG(int, 16)));
        const QPointF scenePoint = body->mapToScene(targetRect.center());
        const QPointF local = body->mapFromScene(scenePoint);
        int expected = 0;
        QVERIFY(QMetaObject::invokeMethod(body, "positionAt",
                                          Q_RETURN_ARG(int, expected),
                                          Q_ARG(qreal, local.x()),
                                          Q_ARG(qreal, local.y())));
        QVERIFY(expected > 5);
        QTest::mouseClick(d.window.get(), Qt::LeftButton, Qt::ShiftModifier,
                          scenePoint.toPoint());
        QTRY_COMPARE(body->property("selectionStart").toInt(), 0);
        QTRY_COMPARE(body->property("selectionEnd").toInt(), expected);
        QVERIFY(body->property("selectedText").toString()
                    .startsWith(QStringLiteral("hello ")));
    }

    void aSelectionAcrossACodeBlockCopiesTheCodeFenced()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(seedTimeline(controller));
        const QString longLine = QStringLiteral("let v = ")
                                 + QString(200, QLatin1Char('x'))
                                 + QStringLiteral(";");
        const QString code = QStringLiteral("int x = 1;\n    return x;\n") + longLine;
        const QVariantList segments{
            QVariantMap{{QStringLiteral("kind"), 0},
                        {QStringLiteral("text"), QStringLiteral("Before the code")},
                        {QStringLiteral("language"), QString()}},
            QVariantMap{{QStringLiteral("kind"), 1},
                        {QStringLiteral("text"), code},
                        {QStringLiteral("language"), QStringLiteral("cpp")}},
            QVariantMap{{QStringLiteral("kind"), 0},
                        {QStringLiteral("text"), QStringLiteral("After")},
                        {QStringLiteral("language"), QString()}}};
        Delegate d;
        QVERIFY(createSegmentedDelegate(controller, d, segments));

        QQuickItem *codeText = nullptr;
        QTest::qWaitFor([&] {
            codeText = d.root->findChild<QQuickItem *>(
                QStringLiteral("codeBlockText"));
            return codeText != nullptr;
        }, kSignalTimeoutMs);
        QVERIFY(codeText);
        const auto prose = d.root->findChildren<QQuickItem *>(
            QStringLiteral("messageSegmentText"));
        QCOMPARE(int(prose.size()), 2);

        auto *scroll = d.root->findChild<QQuickItem *>(
            QStringLiteral("codeBlockScroll"));
        QVERIFY(scroll);
        QQuickItem *block = codeText->parentItem();
        while (block && !block->property("horizontalOverflow").isValid())
            block = block->parentItem();
        QVERIFY(block);
        QTRY_VERIFY(block->property("horizontalOverflow").toBool());

        for (QQuickItem *text : prose)
            QVERIFY(QMetaObject::invokeMethod(text, "selectAll"));
        QVERIFY(QMetaObject::invokeMethod(codeText, "selectAll"));
        QCOMPARE(plainLines(codeText->property("selectedText").toString()),
                 code);
        scroll->setProperty("contentX",
                            scroll->property("contentWidth").toReal());
        QVERIFY(scroll->property("contentX").toReal() > 0);
        QCOMPARE(plainLines(codeText->property("selectedText").toString()),
                 code);

        QString selected;
        QVERIFY(QMetaObject::invokeMethod(d.root, "dragSelectedText",
                                          Q_RETURN_ARG(QString, selected)));
        const QString fenced = QStringLiteral("```cpp\n") + code
                               + QStringLiteral("\n```");
        QVERIFY2(selected.contains(fenced), qPrintable(selected));
        const int before = selected.indexOf(QStringLiteral("Before the code"));
        const int fence = selected.indexOf(fenced);
        const int after = selected.indexOf(QStringLiteral("After"));
        QVERIFY(before >= 0 && before < fence && fence < after);

        for (QQuickItem *text : prose)
            QVERIFY(QMetaObject::invokeMethod(text, "deselect"));
        QVERIFY(QMetaObject::invokeMethod(codeText, "select", Q_ARG(int, 4),
                                          Q_ARG(int, int(code.size()))));
        QVERIFY(QMetaObject::invokeMethod(d.root, "dragSelectedText",
                                          Q_RETURN_ARG(QString, selected)));
        QCOMPARE(selected, QStringLiteral("```cpp\n") + code.mid(4)
                               + QStringLiteral("\n```"));
    }
};

QTEST_MAIN(MessageCopySelectionQmlTest)
#include "MessageCopySelectionQmlTest.moc"
