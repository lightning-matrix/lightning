// Clicking inline `code` in a message copies its text (Telegram-style) with a
// "Copied" toast, and never a network URL: the sanitizer's display path wraps
// each inline code run in an internal "copycode:" anchor, and the message
// body's link handler routes it to the clipboard before the openWebUrl
// fallthrough. A drag that selects text must not copy. Code blocks keep their
// own copy button and get no anchor.
//
// The fixtures hardcode the wrapped html TimelineModel produces so the suite
// also compiles against a tree without the feature.

#include <QtTest/QtTest>

#include <QClipboard>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "threads/ThreadController.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
const QString kGeneral = QStringLiteral("!general:mock.local");
const QString kCode = QStringLiteral("x & y");

// MessageHtml::markInlineCodeCopies of "run <code>x &amp; y</code> now".
const QString kWrappedBody = QStringLiteral(
    "run <a href=\"copycode:x%20%26%20y\" "
    "style=\"text-decoration:none\"><code>x &amp; y</code></a> now");
}

class MessageInlineCodeCopyQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Delegate {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        QQuickItem *root = nullptr;
    };

    static QVariantMap fixture(AppController &controller,
                               const QString &formattedBody,
                               const QVariantList &segments = {})
    {
        QVariantMap f;
        const auto roles = controller.timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            f.insert(QString::fromUtf8(it.value()), QVariant{});
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), true);
        f.insert(QStringLiteral("eventId"), QStringLiteral("$inline"));
        f.insert(QStringLiteral("itemId"), QStringLiteral("uid-inline"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@alice:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Alice"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("A"));
        f.insert(QStringLiteral("body"), QStringLiteral("run x & y now"));
        f.insert(QStringLiteral("formattedBody"), formattedBody);
        if (!segments.isEmpty())
            f.insert(QStringLiteral("messageSegments"), segments);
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

    bool createDelegate(AppController &controller, const QVariantMap &model,
                        Delegate &out)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty("app", &controller);
        out.engine->rootContext()->setContextProperty("model", model);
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
        return QTest::qWaitForWindowExposed(out.window.get(),
                                             kSignalTimeoutMs);
    }

    static QQuickItem *waitForItem(QQuickItem *root, const QString &name)
    {
        QQuickItem *found = nullptr;
        QTest::qWaitFor([&] {
            found = root->findChild<QQuickItem *>(name);
            return found != nullptr && found->width() > 0;
        }, kSignalTimeoutMs);
        return found;
    }

    // A point whose link is the wanted anchor, or (-1,-1) if none renders.
    static QPointF linkPoint(QQuickItem *text, const QString &prefix,
                             QString *hrefOut = nullptr)
    {
        const int w = int(text->width());
        const int h = int(text->height());
        for (int py = 0; py <= h; py += 3) {
            for (int px = 0; px <= w; px += 3) {
                QString at;
                if (!QMetaObject::invokeMethod(text, "linkAt",
                                               Q_RETURN_ARG(QString, at),
                                               Q_ARG(qreal, qreal(px)),
                                               Q_ARG(qreal, qreal(py))))
                    return QPointF(-1, -1);
                if (at.startsWith(prefix)) {
                    if (hrefOut)
                        *hrefOut = at;
                    return QPointF(px, py);
                }
            }
        }
        return QPointF(-1, -1);
    }

    static bool login(AppController &controller)
    {
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return loginSpy.wait(kSignalTimeoutMs);
    }

    static QString firstThreadRootId(MockMatrixClient &client,
                                     const QString &roomId)
    {
        const auto events = client.timeline(roomId);
        for (const auto &e : events) {
            if (!e.threadRootId.isEmpty())
                return e.threadRootId;
        }
        return {};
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
            QStringLiteral("message-inline-code-copy-qml-test"));
        QSettings().clear();
    }

    void clickingInlineCodeCopiesTheCodeAndReportsCopied()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture(controller, kWrappedBody), d));
        QQuickItem *body = waitForItem(d.root, QStringLiteral("messageBody"));
        QVERIFY2(body, "the delegate built no message body");

        QString href;
        const QPointF p = linkPoint(body, QStringLiteral("copycode:"), &href);
        QVERIFY2(p.x() >= 0, "the rendered body exposes no copycode link");
        QCOMPARE(href, QStringLiteral("copycode:x%20%26%20y"));

        QSignalSpy noticeSpy(&controller, &AppController::noticeReported);
        QGuiApplication::clipboard()->clear();
        QTest::mouseClick(d.window.get(), Qt::LeftButton, Qt::NoModifier,
                          body->mapToScene(p).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(QGuiApplication::clipboard()->text(), kCode,
                                  kSignalTimeoutMs);
        QCOMPARE(noticeSpy.count(), 1);
        QCOMPARE(noticeSpy.at(0).at(0).toString(), QStringLiteral("Copied"));
    }

    void aDragOverInlineCodeSelectsWithoutCopying()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture(controller, kWrappedBody), d));
        QQuickItem *body = waitForItem(d.root, QStringLiteral("messageBody"));
        QVERIFY2(body, "the delegate built no message body");

        QString href;
        const QPointF p = linkPoint(body, QStringLiteral("copycode:"), &href);
        QVERIFY2(p.x() >= 0, "the rendered body exposes no copycode link");

        QSignalSpy noticeSpy(&controller, &AppController::noticeReported);
        QGuiApplication::clipboard()->clear();
        const QPointF a = body->mapToScene(p);
        const QPointF b = body->mapToScene(
            QPointF(body->width() - 1, p.y()));
        QTest::mousePress(d.window.get(), Qt::LeftButton, Qt::NoModifier,
                          a.toPoint());
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(d.window.get(),
                             QPoint(int(a.x() + (b.x() - a.x()) * i / 8),
                                    int(a.y())));
        QTest::mouseRelease(d.window.get(), Qt::LeftButton, Qt::NoModifier,
                            b.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(
            body->property("selectedText").toString().contains(kCode),
            kSignalTimeoutMs);
        QCOMPARE(QGuiApplication::clipboard()->text(), QString());
        QCOMPARE(noticeSpy.count(), 0);
    }

    // The hand-written fixture MessageSpoilerSelectionQmlTest drives the
    // segmented path with; the roleNames-loop fixture does not build it.
    static QVariantMap segmentsFixture(const QVariantList &segments)
    {
        QVariantMap f;
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("isCallEvent"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), false);
        f.insert(QStringLiteral("eventId"), QStringLiteral("$inline"));
        f.insert(QStringLiteral("itemId"), QStringLiteral("uid-inline"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@a:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("A"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("A"));
        f.insert(QStringLiteral("body"), QStringLiteral("see a and a block"));
        f.insert(QStringLiteral("formattedBody"), QStringLiteral(
            "see <a href=\"copycode:a\" style=\"text-decoration:none\">"
            "<code>a</code></a>"));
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

    static QQuickItem *findVisual(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        for (QQuickItem *child : parent->childItems()) {
            if (child->objectName() == name)
                return child;
            if (QQuickItem *hit = findVisual(child, name))
                return hit;
        }
        return nullptr;
    }

    void aCodeBlockKeepsItsOwnCopyButtonOutOfTheCopyScheme()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(controller.settings());
        controller.settings()->setMessageLayout(0);
        QVariantMap rich;
        rich.insert(QStringLiteral("kind"), 0);
        rich.insert(QStringLiteral("text"), QStringLiteral(
            "see <a href=\"copycode:a\" "
            "style=\"text-decoration:none\"><code>a</code></a>"));
        rich.insert(QStringLiteral("language"), QString());
        QVariantMap code;
        code.insert(QStringLiteral("kind"), 1);
        code.insert(QStringLiteral("text"), QStringLiteral("x = 1"));
        code.insert(QStringLiteral("language"), QString());
        Delegate d;
        QVERIFY(createDelegate(
            controller,
            segmentsFixture(QVariantList{ rich, code }),
            d));
        QQuickItem *segment = findVisual(d.root,
                                         QStringLiteral("messageSegmentText"));
        QVERIFY2(segment, "the rich segment built no text item");

        QSignalSpy noticeSpy(&controller, &AppController::noticeReported);
        QGuiApplication::clipboard()->clear();
        QVERIFY(QMetaObject::invokeMethod(segment, "linkActivated",
                                          Q_ARG(QString,
                                                QStringLiteral("copycode:a"))));
        QTRY_COMPARE_WITH_TIMEOUT(QGuiApplication::clipboard()->text(),
                                   QStringLiteral("a"), kSignalTimeoutMs);
        QCOMPARE(noticeSpy.count(), 1);

        // No code surface carries the scheme: the block keeps its own copy
        // path (CodeBlockQmlTest) and the model leaves code segment text
        // untouched (timeline-model-diff).
        for (QQuickItem *item : d.root->findChildren<QQuickItem *>()) {
            const QString name = item->objectName();
            if (name != QLatin1String("codeBlockText")
                && !(name == QLatin1String("messageSegmentText")
                     && item != segment))
                continue;
            QVERIFY2(!item->property("text").toString()
                          .contains(QLatin1String("copycode:")),
                     qPrintable(QStringLiteral("%1 carries the copy scheme")
                                    .arg(name)));
        }
    }

    void theThreadRootCopiesInlineCode()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        controller.thread()->openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *panel = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(panel != nullptr);
        QQuickWindow window;
        window.resize(500, 700);
        panel->setParentItem(window.contentItem());
        panel->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        QVariantMap data = panel->property("rootData").toMap();
        data.insert(QStringLiteral("loaded"), true);
        data.insert(QStringLiteral("redacted"), false);
        data.insert(QStringLiteral("undecryptable"), false);
        data.insert(QStringLiteral("eventId"), rootId);
        data.insert(QStringLiteral("body"), QStringLiteral("run x & y now"));
        data.insert(QStringLiteral("formattedBody"), kWrappedBody);
        QVERIFY(panel->setProperty("rootData", data));

        QQuickItem *body = waitForItem(panel, QStringLiteral("threadRootBody"));
        QVERIFY2(body, "the thread root built no text item");
        QString href;
        const QPointF p = linkPoint(body, QStringLiteral("copycode:"), &href);
        QVERIFY2(p.x() >= 0, "the thread root body exposes no copycode link");
        QCOMPARE(href, QStringLiteral("copycode:x%20%26%20y"));

        QSignalSpy noticeSpy(&controller, &AppController::noticeReported);
        QGuiApplication::clipboard()->clear();
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
                          body->mapToScene(p).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(QGuiApplication::clipboard()->text(), kCode,
                                  kSignalTimeoutMs);
        QCOMPARE(noticeSpy.count(), 1);
        QCOMPARE(noticeSpy.at(0).at(0).toString(), QStringLiteral("Copied"));
    }
};

QTEST_MAIN(MessageInlineCodeCopyQmlTest)
#include "MessageInlineCodeCopyQmlTest.moc"
