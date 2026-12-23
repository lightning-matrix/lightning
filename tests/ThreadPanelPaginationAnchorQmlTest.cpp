#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>
#include <QMetaProperty>
#include <QtTest/QtTest>

#include <QClipboard>
#include <QGuiApplication>
#include <QSettings>
#include <QTemporaryDir>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QUrl>
#include <QImage>
#include <QFile>
#include <QBuffer>
#include <QRegularExpression>
#include <QPointer>
#include <QPointingDevice>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QThreadPool>
#include <QTimer>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "models/TimelineScrollController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"

namespace {
constexpr int kSignalTimeoutMs = 2000;
const QString kGeneral = QStringLiteral("!general:mock.local");
}

QString writeTempFile(const QTemporaryDir &dir, const QString &name,
                       const QByteArray &content)
{
    const QString path = dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.write(content);
    file.close();
    return path;
}

QByteArray gradientJpeg(int width, int height, int quality)
{
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            image.setPixel(x, y, qRgb(x * 7 % 256, y * 11 % 256,
                                      (x + y) % 256));
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", quality);
    return bytes;
}

QByteArray noisyJpeg(int width, int height)
{
    QImage image(width, height, QImage::Format_RGB32);
    quint32 state = 0x9E3779B9u;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            image.setPixel(x, y, qRgb(state & 0xFF, (state >> 8) & 0xFF,
                                      (state >> 16) & 0xFF));
        }
    }
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", 95);
    return bytes;
}

void settleEvents()
{
    QCoreApplication::processEvents();
    QTest::qWait(20);
}

class PoolHold
{
public:
    PoolHold()
        : m_threads(QThreadPool::globalInstance()->maxThreadCount())
    {
        for (int i = 0; i < m_threads; ++i)
            QThreadPool::globalInstance()->start([this] {
                m_started.release();
                m_gate.acquire();
            });
        m_held = m_started.tryAcquire(m_threads, 10000);
    }
    ~PoolHold() { release(); }
    bool held() const { return m_held; }
    void release()
    {
        if (m_released)
            return;
        m_released = true;
        m_gate.release(m_threads);
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
    }

private:
    int m_threads;
    QSemaphore m_started;
    QSemaphore m_gate;
    bool m_held = false;
    bool m_released = false;
};

// Counts the rows a reply list builds and the end pins it queues. Rows can be
// built tall and shrunk one event-loop turn later. Past the bound every new row
// stays tall, which ends a rebuild cycle so the case can fail instead of hang.
class ReplyRowProbe : public QObject
{
    Q_OBJECT
public:
    static constexpr int kStopAfter = 300;

    explicit ReplyRowProbe(QQuickItem *list)
        : m_content(list->property("contentItem").value<QQuickItem *>())
    {
        connect(m_content, &QQuickItem::childrenChanged,
                this, &ReplyRowProbe::scan);
        connect(list, SIGNAL(endPinQueuedChanged()), this, SLOT(notePin()));
        scan();
        built = 0;
    }

    int built = 0;
    int pins = 0;
    qreal tallHeight = 0;

private Q_SLOTS:
    void scan()
    {
        const auto children = m_content->childItems();
        for (QQuickItem *row : children) {
            if (row->metaObject()->indexOfProperty("heightSeedActive") < 0
                || row->property("probeSeen").toBool())
                continue;
            row->setProperty("probeSeen", true);
            ++built;
            const bool stop = built > kStopAfter;
            if (tallHeight <= 0 && !stop)
                continue;
            row->setProperty("probeHeight", stop ? 5000.0 : tallHeight);
            row->setProperty("probeHeld", true);
            connect(row, SIGNAL(heightSeedIdentityChanged()), this, SLOT(hold()));
            connect(row, SIGNAL(heightSeedActiveChanged()), this, SLOT(hold()));
            if (!stop)
                QTimer::singleShot(0, row, [row] {
                    row->setProperty("probeHeld", false);
                    row->setProperty("heightSeedActive", false);
                });
        }
    }
    void hold()
    {
        QObject *row = sender();
        if (!row->property("probeHeld").toBool()
            || row->property("heightSeedActive").toBool())
            return;
        row->setProperty("heightSeed", row->property("probeHeight"));
        row->setProperty("heightSeedActive", true);
    }
    void notePin()
    {
        if (sender()->property("endPinQueued").toBool())
            ++pins;
    }

private:
    QQuickItem *m_content;
};

class ThreadPanelPaginationAnchorQmlTest : public QObject
{
    Q_OBJECT

private:
    static bool login(AppController &controller)
    {
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return loginSpy.wait(kSignalTimeoutMs);
    }

    // The root renders as rich text; compare what a reader sees.
    static QString shownText(QQuickItem *body)
    {
        QString text;
        QMetaObject::invokeMethod(body, "getText", Q_RETURN_ARG(QString, text),
                                  Q_ARG(int, 0),
                                  Q_ARG(int, body->property("length").toInt()));
        return text.replace(QChar::LineSeparator, QLatin1Char('\n'));
    }

    static QList<TimelineEvent> plainReplies(const QString &rootId, int count)
    {
        QList<TimelineEvent> rows;
        for (int i = 0; i < count; ++i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$tall%1:mock.local").arg(i);
            e.threadRootId = rootId;
            e.sender = i % 2 ? QStringLiteral("@bob:mock.local")
                             : QStringLiteral("@carol:mock.local");
            e.senderDisplayName = i % 2 ? QStringLiteral("Bob")
                                        : QStringLiteral("Carol");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp = QDateTime::currentDateTimeUtc().addSecs(-(count - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            rows.append(e);
        }
        return rows;
    }

    static bool atBottomEdge(QQuickItem *list)
    {
        QVariant atEnd;
        QMetaObject::invokeMethod(list, "atBottomEdge", Q_RETURN_ARG(QVariant, atEnd));
        return atEnd.toBool();
    }

    static void verifyThreadSettled(QQuickItem *list, const ReplyRowProbe &probe,
                                    int maxBuilt, int maxPins)
    {
        QTest::qWait(1500);
        const int built = probe.built;
        const int pins = probe.pins;
        const qreal y = list->property("contentY").toReal();
        QTest::qWait(500);
        const QString state =
            QStringLiteral("rows built %1 then %2, pins %3 then %4, contentY %5 then %6, "
                           "content height %7, list height %8")
                .arg(built).arg(probe.built).arg(pins).arg(probe.pins).arg(y)
                .arg(list->property("contentY").toReal())
                .arg(list->property("contentHeight").toReal())
                .arg(list->height());
        QVERIFY2(probe.built <= maxBuilt && probe.pins <= maxPins, qPrintable(state));
        QVERIFY2(probe.built == built && probe.pins == pins, qPrintable(state));
        QVERIFY2(qAbs(list->property("contentY").toReal() - y) < 1, qPrintable(state));
        QVERIFY(list->property("followLatest").toBool());
        QVERIFY2(atBottomEdge(list), qPrintable(state));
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

public slots:
    void noteAnchorChanged() { if (m_onAnchorChanged) m_onAnchorChanged(); }

private:
    std::function<void()> m_onAnchorChanged;

private Q_SLOTS:
    void initTestCase()
    {
        // Sandbox before the first AppController exists, or logging in as the
        // mock user would remove the real config's `activeAccount` key.
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("thread-panel-pagination-anchor-qml-test"));
        QSettings().clear();
    }

    void threadPaginationAnchorRestorePreservesConcurrentScroll()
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
        const QString timelineId =
            MatrixClient::threadTimelineId(kGeneral, rootId);

        mock->setPaginationDelayForTest(60);
        QList<TimelineEvent> events;
        for (int i = 0; i < 30; ++i) {
            TimelineEvent e;
            if (i == 0)
                e.eventId = rootId;
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp =
                QDateTime::currentDateTimeUtc().addSecs(-(60 - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            events.append(e);
        }
        mock->resetTimelineForTest(timelineId, events,1);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 30, kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();

        auto *replyList = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("count").toInt() >= 30,
                                 kSignalTimeoutMs);

        const int anchorRow = 15;
        QVERIFY(replyList->setProperty("followLatest", false));
        QVERIFY(QMetaObject::invokeMethod(replyList, "positionViewAtIndex",
                                          Q_ARG(int, anchorRow),
                                          Q_ARG(int, 0)));
        QCoreApplication::processEvents();

        // A real near-top request. The mock flips paginating() synchronously,
        // so ThreadPanel's onPaginationChanged handler captures the anchor
        // before this returns.
        const int countBefore = replyList->property("count").toInt();
        controller.thread()->model()->requestOlder();
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(
            !replyList->property("anchorStableId").toString().isEmpty(), 2000);

        const QString capturedAnchorId =
            replyList->property("anchorStableId").toString();
        const double anchorItemY =
            replyList->property("anchorItemY").toDouble();
        const double capturedContentY =
            replyList->property("contentY").toDouble();

        constexpr double simulatedScrollDelta = 40.0;
        const double scrolledContentY = capturedContentY - simulatedScrollDelta;
        QVERIFY(replyList->setProperty("contentY", scrolledContentY));

        QTRY_VERIFY_WITH_TIMEOUT(
            replyList->property("count").toInt() > countBefore,
            kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(
            replyList->property("anchorStableId").toString().isEmpty(),
            kSignalTimeoutMs);

        const int newRow =
            controller.thread()->model()->rowForStableId(capturedAnchorId);
        QVERIFY(newRow >= 0);
        QQuickItem *anchorItem = nullptr;
        QVERIFY(QMetaObject::invokeMethod(replyList, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, anchorItem),
                                          Q_ARG(int, newRow)));
        QVERIFY(anchorItem != nullptr);

        const double expected =
            scrolledContentY + (anchorItem->y() - anchorItemY);
        const double actual = replyList->property("contentY").toDouble();
        QVERIFY2(qAbs(actual - expected) < 1.0,
                 qPrintable(QStringLiteral(
                     "thread pagination restore discarded concurrent "
                     "scroll: actual=%1 expected=%2")
                     .arg(actual).arg(expected)));
        QCOMPARE(warnings, QStringList{});
    }

    void anOlderPageLandingMidGlideKeepsTheGlideGoing()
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
        const QString timelineId =
            MatrixClient::threadTimelineId(kGeneral, rootId);

        mock->setPaginationDelayForTest(40);
        QList<TimelineEvent> events;
        for (int i = 0; i < 30; ++i) {
            TimelineEvent e;
            if (i == 0)
                e.eventId = rootId;
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp =
                QDateTime::currentDateTimeUtc().addSecs(-(60 - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            events.append(e);
        }
        mock->resetTimelineForTest(timelineId, events,1);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 30, kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();

        auto *replyList = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("count").toInt() >= 30,
                                 kSignalTimeoutMs);

        const int anchorRow = 15;
        QVERIFY(replyList->setProperty("followLatest", false));
        QVERIFY(QMetaObject::invokeMethod(replyList, "positionViewAtIndex",
                                          Q_ARG(int, anchorRow),
                                          Q_ARG(int, 0)));
        QCoreApplication::processEvents();

        // A real near-top request. The mock flips paginating() synchronously,
        // so ThreadPanel's onPaginationChanged handler captures the anchor
        // before this returns.
        const int countBefore = replyList->property("count").toInt();
        controller.thread()->model()->requestOlder();
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(
            !replyList->property("anchorStableId").toString().isEmpty(), 2000);

        const QString capturedAnchorId =
            replyList->property("anchorStableId").toString();
        const double anchorItemY =
            replyList->property("anchorItemY").toDouble();
        const double capturedContentY =
            replyList->property("contentY").toDouble();

        TimelineScrollController *engineCtl = controller.threadScroll();
        bool sawRestore = false;
        bool glidingAtRestore = false;
        const QMetaProperty anchorProp = replyList->metaObject()->property(
            replyList->metaObject()->indexOfProperty("anchorStableId"));
        QVERIFY(anchorProp.hasNotifySignal());
        connect(replyList, anchorProp.notifySignal(), this,
                metaObject()->method(metaObject()->indexOfSlot("noteAnchorChanged()")));
        m_onAnchorChanged = [&] {
            if (replyList->property("anchorStableId").toString().isEmpty()
                    && !sawRestore) {
                sawRestore = true;
                glidingAtRestore = engineCtl->motionActive();
            }
        };
        QVariant lo, hi;
        QVERIFY(QMetaObject::invokeMethod(replyList, "wheelMinY",
                                          Q_RETURN_ARG(QVariant, lo)));
        QVERIFY(QMetaObject::invokeMethod(replyList, "wheelMaxY",
                                          Q_RETURN_ARG(QVariant, hi)));
        engineCtl->wheelNotch(360, replyList->property("contentY").toDouble(),
                              lo.toDouble(), hi.toDouble(),
                              replyList->property("height").toDouble());
        QVERIFY(engineCtl->motionActive());

        QTRY_VERIFY_WITH_TIMEOUT(
            replyList->property("count").toInt() > countBefore,
            kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(sawRestore, kSignalTimeoutMs);
        m_onAnchorChanged = nullptr;
        QVERIFY2(glidingAtRestore,
                 "the anchor restore cancelled the reader's wheel glide");
        QCOMPARE(capturedAnchorId.isEmpty(), false);
        Q_UNUSED(anchorItemY);
        Q_UNUSED(capturedContentY);
        QTRY_VERIFY_WITH_TIMEOUT(!engineCtl->motionActive(), 5000);
        QCOMPARE(warnings, QStringList{});
    }

    void threadComposerForwardsThePagingKeysToTheReplyList()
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
        const QString timelineId =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i) {
            TimelineEvent e;
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp =
                QDateTime::currentDateTimeUtc().addSecs(-(60 - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            events.append(e);
        }
        mock->resetTimelineForTest(timelineId, events,0);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 40, kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        auto *replyList = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("count").toInt() >= 40,
                                 kSignalTimeoutMs);

        QVariant editorVar;
        QVERIFY(QMetaObject::invokeMethod(root, "activeThreadEditor",
                                          Q_RETURN_ARG(QVariant, editorVar)));
        auto *editor = qobject_cast<QQuickItem *>(editorVar.value<QObject *>());
        QVERIFY(editor != nullptr);
        editor->forceActiveFocus();
        QTRY_VERIFY_WITH_TIMEOUT(editor->hasActiveFocus(), kSignalTimeoutMs);

        auto bounds = [&](const char *fn) {
            QVariant v;
            QMetaObject::invokeMethod(replyList, fn, Q_RETURN_ARG(QVariant, v));
            return v.toDouble();
        };

        const double minBefore = bounds("wheelMinY");
        QTest::keyClick(&window, Qt::Key_Up, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(replyList->property("contentY").toDouble() <= minBefore + 1.0);
        QCOMPARE(replyList->property("followLatest").toBool(), false);
        const double top = replyList->property("contentY").toDouble();
        QTest::keyClick(&window, Qt::Key_PageDown);
        QTRY_VERIFY_WITH_TIMEOUT(
            replyList->property("contentY").toDouble() > top + 100,
            kSignalTimeoutMs);
        QTest::keyClick(&window, Qt::Key_Down, Qt::ControlModifier);
        // The list's extent is an estimate that moves as delegates are built,
        // so the end is wherever it is once the jump has landed.
        QTRY_VERIFY2_WITH_TIMEOUT(
            replyList->property("contentY").toDouble() >= bounds("wheelMaxY") - 1.0,
            qPrintable(QStringLiteral("contentY=%1 end=%2 follow=%3")
                           .arg(replyList->property("contentY").toDouble())
                           .arg(bounds("wheelMaxY"))
                           .arg(replyList->property("followLatest").toBool())),
            kSignalTimeoutMs);
        QCOMPARE(replyList->property("followLatest").toBool(), true);
        const double bottom = replyList->property("contentY").toDouble();
        QTest::keyClick(&window, Qt::Key_PageUp);
        QTRY_VERIFY_WITH_TIMEOUT(
            replyList->property("contentY").toDouble() < bottom - 100,
            kSignalTimeoutMs);

        QVERIFY(QMetaObject::invokeMethod(replyList, "runKeyAction",
                    Q_ARG(QVariant, QStringLiteral("timeline.jumpToStart"))));
        QVERIFY(editor->setProperty("text", QStringLiteral("a\nb\nc\nd")));
        QVERIFY(editor->setProperty("cursorPosition", 0));
        QCoreApplication::processEvents();
        const double atTop = replyList->property("contentY").toDouble();
        QTest::keyClick(&window, Qt::Key_PageDown);
        QTest::qWait(300);
        QCOMPARE(replyList->property("contentY").toDouble(), atTop);
        QVERIFY(editor->setProperty("cursorPosition",
                                    editor->property("length").toInt()));
        QCoreApplication::processEvents();
        QTest::keyClick(&window, Qt::Key_PageDown);
        QTRY_VERIFY_WITH_TIMEOUT(
            replyList->property("contentY").toDouble() > atTop + 100,
            kSignalTimeoutMs);
        QCOMPARE(warnings, QStringList{});
    }

    void theThreadRootCardNeverDrawsWiderThanItsColumn()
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY2(theme, "no AppTheme singleton — this case cannot reach the "
                        "interface size the defect appears at");
        const qreal originalScale = theme->property("textScale").toReal();
        const auto restore = qScopeGuard([&] {
            theme->setProperty("textScale", originalScale);
        });

        auto *column = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootColumn"));
        auto *header = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootHeaderRow"));
        auto *body = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBody"));
        QVERIFY2(column && header && body,
                 "the thread root card's column, header or body is gone — "
                 "re-anchor this case");

        for (const qreal scale : { 1.0, 1.4 }) {
            theme->setProperty("textScale", scale);
            QCoreApplication::processEvents();
            QTest::qWait(80);

            const QVariantMap info = controller.thread()->rootInfo();
            QVERIFY2(column->width() > 0,
                     "the root card's column has no width, so this case is "
                     "comparing nothing");
            QVERIFY2(body->width() <= column->width() + 0.5,
                     qPrintable(QStringLiteral(
                         "at %1%% the thread root's BODY is %2px inside a "
                         "%3px column, so it wraps for a width the card then "
                         "clips — the message loses characters out of its "
                         "middle with nothing on screen to say so")
                         .arg(scale * 100).arg(body->width())
                         .arg(column->width())));
            QVERIFY2(header->width() <= column->width() + 0.5,
                     qPrintable(QStringLiteral(
                         "at %1%% the thread root's HEADER is %2px inside a "
                         "%3px column, which is what pushes `Open in room` "
                         "off the card's edge")
                         .arg(scale * 100).arg(header->width())
                         .arg(column->width())));
        }
    }

    void theThreadRootGrowsToItsCapThenScrollsAndIsNeverElided_data()
    {
        QTest::addColumn<int>("lineCount");
        QTest::addColumn<bool>("scrolls");
        QTest::newRow("short root fits") << 2 << false;
        QTest::newRow("long root scrolls") << 60 << true;
    }

    void theThreadRootGrowsToItsCapThenScrollsAndIsNeverElided()
    {
        QFETCH(int, lineCount);
        QFETCH(bool, scrolls);
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);

        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i) {
            if (events.at(i).eventId == rootId) {
                rootIndex = i;
                break;
            }
        }
        QVERIFY2(rootIndex >= 0, "the thread root is not in the room timeline");
        TimelineEvent rootEvent = events.at(rootIndex);
        QStringList lines;
        for (int i = 1; i <= lineCount; ++i)
            lines << QStringLiteral("%1. option %1, which the reply has to see").arg(i);
        rootEvent.body = lines.join(QLatin1Char('\n'));
        mock->changeEventAtForTest(kGeneral, rootIndex, rootEvent);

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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *scroll = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        auto *body = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBody"));
        QVERIFY2(scroll && body, "the thread root card has no scrolling body");
        QTRY_VERIFY(body->isVisible());
        QTRY_COMPARE(shownText(body), rootEvent.body);
        QVERIFY2(!body->property("truncated").toBool(),
                 "the thread root is elided, so part of it cannot be read");

        const qreal cap = root->property("rootBodyMaxHeight").toReal();
        QVERIFY(cap > 0);
        QVERIFY2(scroll->height() <= cap + 0.5,
                 qPrintable(QStringLiteral("the root body is %1 px, over its %2 px cap")
                                .arg(scroll->height()).arg(cap)));
        QCOMPARE(scroll->property("contentHeight").toReal() > scroll->height() + 0.5,
                 scrolls);
        if (!scrolls) {
            QCOMPARE(qRound(scroll->height()), qRound(body->implicitHeight()));
            return;
        }
        QCOMPARE(qRound(scroll->height()), qRound(cap));
        const qreal lastY = scroll->property("contentHeight").toReal()
                            - scroll->height();
        QVERIFY(lastY > 0);
        scroll->setProperty("contentY", lastY);
        QCOMPARE(scroll->property("contentY").toReal(), lastY);
    }

    void aNarrowThreadGivesTheMessageBoxItsOwnLine()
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(600, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(300, 700));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *input = root->findChild<QQuickItem *>(
            QStringLiteral("threadComposerInput"));
        auto *card = root->findChild<QQuickItem *>(
            QStringLiteral("threadMiniComposer"));
        auto *send = root->findChild<QQuickItem *>(
            QStringLiteral("threadSendButton"));
        auto *emoji = root->findChild<QQuickItem *>(
            QStringLiteral("threadEmojiButton"));
        QVERIFY(input && card && send && emoji);
        input->setProperty("text", QStringLiteral(
            "a reply that is long enough to need several lines in a narrow thread"));
        const auto top = [card](QQuickItem *item) {
            return item->mapToItem(card, QPointF(0, 0)).y();
        };
        QTRY_VERIFY2(input->width() > 240,
                     qPrintable(QStringLiteral("the message box is %1 px wide")
                                    .arg(input->width())));
        QTRY_VERIFY(top(send) >= top(input) + 20);
        QTRY_VERIFY(send->mapToItem(card, QPointF(send->width(), 0)).x()
                    <= card->width());
        QVERIFY(top(send) + send->height() <= card->height());
        QVERIFY(emoji->mapToItem(card, QPointF(0, 0)).x() > card->width() / 3);

        root->setWidth(560);
        QTRY_VERIFY(top(input) + input->height() > top(send));
        QTRY_VERIFY(input->mapToItem(card, QPointF(input->width(), 0)).x()
                    <= emoji->mapToItem(card, QPointF(0, 0)).x() + 1);
    }

    void theThreadRootTextCanBeSelectedByDragging_data()
    {
        QTest::addColumn<int>("lineCount");
        QTest::newRow("short root") << 2;
        QTest::newRow("long scrolling root") << 60;
    }

    void theThreadRootTextCanBeSelectedByDragging()
    {
        QFETCH(int, lineCount);
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == rootId)
                rootIndex = i;
        QVERIFY(rootIndex >= 0);
        TimelineEvent rootEvent = events.at(rootIndex);
        QStringList lines;
        for (int i = 1; i <= lineCount; ++i)
            lines << QStringLiteral("line%1 selectable words").arg(i);
        rootEvent.body = lines.join(QLatin1Char('\n'));
        mock->changeEventAtForTest(kGeneral, rootIndex, rootEvent);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *scroll = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        auto *body = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBody"));
        QVERIFY(scroll && body);
        QTRY_VERIFY(body->isVisible());
        QTRY_COMPARE(shownText(body), rootEvent.body);
        const bool scrolls = lineCount > 10;

        const QPoint from = body->mapToScene(QPointF(2, 8)).toPoint();
        const QPoint to = body->mapToScene(QPointF(120, 8)).toPoint();
        QTest::mousePress(&window, Qt::LeftButton, {}, from);
        for (int x = from.x(); x <= to.x(); x += 10) {
            QTest::mouseMove(&window, QPoint(x, from.y()));
            QTest::qWait(10);
        }
        QTest::mouseRelease(&window, Qt::LeftButton, {}, to);
        QTRY_VERIFY2(body->property("selectedText").toString()
                         .contains(QStringLiteral("selectable")),
                     "dragging across the root selected nothing");
        QCOMPARE(scroll->property("contentY").toReal(), 0.0);
        if (!scrolls)
            return;

        QWheelEvent wheel(QPointF(from), QPointF(window.mapToGlobal(from)),
                          QPoint(), QPoint(0, -120), Qt::NoButton, {},
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(&window, &wheel);
        QTRY_VERIFY2(scroll->property("contentY").toReal() > 0,
                     "the wheel no longer scrolls a long root");

        // WheelHandler ignores a touchpad unless acceptedDevices says otherwise.
        scroll->setProperty("contentY", 0.0);
        const QPointingDevice touchpad(
            QStringLiteral("touchpad"), 11, QInputDevice::DeviceType::TouchPad,
            QPointingDevice::PointerType::Generic,
            QInputDevice::Capability::Scroll, 1, 3);
        QWheelEvent padWheel(QPointF(from), QPointF(window.mapToGlobal(from)),
                             QPoint(0, -40), QPoint(0, -120), Qt::NoButton, {},
                             Qt::NoScrollPhase, false,
                             Qt::MouseEventNotSynthesized, &touchpad);
        QCoreApplication::sendEvent(&window, &padWheel);
        QTRY_VERIFY2(scroll->property("contentY").toReal() > 0,
                     "a touchpad scroll does not move a long root");

        scroll->setProperty("contentY", 0.0);
        QPointingDevice *touch = QTest::createTouchDevice();
        QPoint at = from;
        QTest::touchEvent(&window, touch).press(0, at);
        for (int i = 0; i < 6; ++i) {
            at.ry() -= 10;
            QTest::touchEvent(&window, touch).move(0, at);
        }
        QTest::touchEvent(&window, touch).release(0, at);
        QTRY_VERIFY2(scroll->property("contentY").toReal() > 0,
                     "a touch drag does not scroll a long root");
    }

    void theThreadRootTextCanBeCopiedByKeyboard()
    {
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == rootId)
                rootIndex = i;
        QVERIFY(rootIndex >= 0);
        TimelineEvent rootEvent = events.at(rootIndex);
        rootEvent.body = QStringLiteral("first keyboard selectable line\n"
                                        "second line");
        mock->changeEventAtForTest(kGeneral, rootIndex, rootEvent);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *body = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBody"));
        QVERIFY(body);
        QTRY_VERIFY(body->isVisible());
        QTRY_COMPARE(shownText(body), rootEvent.body);

        body->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(body->hasActiveFocus());
        body->setProperty("cursorPosition", 0);
        for (int i = 0; i < 5; ++i)
            QTest::keyClick(&window, Qt::Key_Right, Qt::ShiftModifier);
        QCOMPARE(body->property("selectedText").toString(),
                 QStringLiteral("first"));
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QTest::keyClick(&window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     QStringLiteral("first"));

        QTest::keyClick(&window, Qt::Key_A, Qt::ControlModifier);
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QTest::keyClick(&window, Qt::Key_C, Qt::ControlModifier);
        const QString copied = QGuiApplication::clipboard()->text();
        QVERIFY2(copied.contains(QStringLiteral("first keyboard selectable line")),
                 qPrintable(copied));
        QVERIFY2(copied.contains(QStringLiteral("second line")), qPrintable(copied));
    }

    void aHiddenSpoilerInTheRootIsNotSelectableByMouse_data()
    {
        QTest::addColumn<bool>("spoiler");
        QTest::newRow("plain root") << false;
        QTest::newRow("hidden spoiler") << true;
    }

    void aHiddenSpoilerInTheRootIsNotSelectableByMouse()
    {
        QFETCH(bool, spoiler);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        QVariantMap data = root->property("rootData").toMap();
        data.insert(QStringLiteral("loaded"), true);
        data.insert(QStringLiteral("redacted"), false);
        data.insert(QStringLiteral("undecryptable"), false);
        data.insert(QStringLiteral("body"), QStringLiteral("visiblewords the-butler-did-it"));
        data.insert(QStringLiteral("formattedBody"),
                    spoiler
                    ? QStringLiteral(
                          "visiblewords <a href=\"spoiler:toggle\" "
                          "style=\"text-decoration:none\"><span "
                          "style=\"background-color:#333333;color:#333333\">"
                          "the-butler-did-it</span></a>")
                    : QStringLiteral("visiblewords the-butler-did-it"));
        QVERIFY(root->setProperty("rootData", data));
        auto *body = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBody"));
        QVERIFY(body);
        QTRY_VERIFY(body->isVisible());
        QTRY_COMPARE(body->property("selectByMouse").toBool(), !spoiler);
        QTRY_COMPARE(body->property("selectByKeyboard").toBool(), !spoiler);

        if (spoiler) {
            body->forceActiveFocus(Qt::TabFocusReason);
            QTRY_VERIFY(body->hasActiveFocus());
            for (int i = 0; i < 5; ++i)
                QTest::keyClick(&window, Qt::Key_Right, Qt::ShiftModifier);
            QVERIFY2(body->property("selectedText").toString().isEmpty(),
                     "Shift+arrows selected a covered spoiler");
        }

        // Release inside the first word: a release over the spoiler link
        // toggles it instead, which is the link's own click behaviour.
        const QPoint from = body->mapToScene(QPointF(2, 8)).toPoint();
        const QPoint to = body->mapToScene(QPointF(60, 8)).toPoint();
        QTest::mousePress(&window, Qt::LeftButton, {}, from);
        for (int x = from.x(); x <= to.x(); x += 10) {
            QTest::mouseMove(&window, QPoint(x, from.y()));
            QTest::qWait(10);
        }
        QTest::mouseRelease(&window, Qt::LeftButton, {}, to);
        if (spoiler) {
            QVERIFY2(body->property("selectedText").toString().isEmpty(),
                     "dragging selected a covered spoiler");
        } else {
            QTRY_VERIFY2(body->property("selectedText").toString()
                             .contains(QStringLiteral("visible")),
                         "dragging a plain root selected nothing");
        }
    }

    void draggingTheReplyScrollBarUpStopsFollowingTheNewestReply()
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
        const QString timelineId =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        auto reply = [](int i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$bar%1:mock.local").arg(i);
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp =
                QDateTime::currentDateTimeUtc().addSecs(-(100 - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            return e;
        };
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i)
            events.append(reply(i));
        mock->resetTimelineForTest(timelineId, events, 0);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 40, kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));
        auto *replyList = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        auto *bar = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyScrollBar"));
        QVERIFY(replyList && bar);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("count").toInt() >= 40,
                                 kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("followLatest").toBool()
                                     && bar->isVisible(),
                                 kSignalTimeoutMs);
        QTest::qWait(300);

        const qreal size = bar->property("size").toReal();
        const qreal pos = bar->property("position").toReal();
        const QPoint grab = bar->mapToScene(
            QPointF(bar->width() / 2, (pos + size / 2) * bar->height())).toPoint();
        QTest::mousePress(&window, Qt::LeftButton, {}, grab);
        for (int y = grab.y(); y >= 0; y -= 15)
            QTest::mouseMove(&window, QPoint(grab.x(), y));
        QTest::mouseMove(&window, QPoint(grab.x(), 0));
        QTest::mouseRelease(&window, Qt::LeftButton, {}, QPoint(grab.x(), 0));
        QCoreApplication::processEvents();

        QVERIFY2(replyList->property("contentY").toReal()
                     < replyList->property("originY").toReal() + 50,
                 "the scroll bar drag did not reach the top");
        QVERIFY2(!replyList->property("followLatest").toBool(),
                 "still following the newest reply after dragging to the top");
        const qreal before = replyList->property("contentY").toReal();
        mock->appendEventForTest(timelineId, reply(40));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 41, kSignalTimeoutMs);
        QTest::qWait(500);
        QCOMPARE(replyList->property("contentY").toReal(), before);
    }

    void wheelingUpStopsFollowingTheNewestReply_data()
    {
        QTest::addColumn<qreal>("stepPx");
        QTest::addColumn<qreal>("pixelStep");
        // A hi-res or slowed wheel moves less than the follow slack per step.
        QTest::newRow("small step") << qreal(4) << qreal(0);
        QTest::newRow("full notch") << qreal(0) << qreal(0);
        // A touchpad reports pixel deltas; the same upward move must stop following.
        QTest::newRow("touchpad pixel delta") << qreal(0) << qreal(24);
    }

    void wheelingUpStopsFollowingTheNewestReply()
    {
        QFETCH(qreal, stepPx);
        QFETCH(qreal, pixelStep);
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        controller.thread()->openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        const QString timelineId =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        auto reply = [](int i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$wheel%1:mock.local").arg(i);
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp =
                QDateTime::currentDateTimeUtc().addSecs(-(100 - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            return e;
        };
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i)
            events.append(reply(i));
        mock->setPaginationDelayForTest(40);
        // The open's history fill takes up to eight pages; leave some for the reader.
        mock->resetTimelineForTest(timelineId, events, 12);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 40, kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));
        auto *replyList = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        QVERIFY(replyList);
        QTest::qWait(200);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.thread()->model()->paginating(),
                                 5000);
        QVERIFY(controller.thread()->model()->canPaginate());
        TimelineScrollController *scroll = controller.threadScroll();
        const auto distanceFromEnd = [replyList] {
            QVariant maxY;
            QMetaObject::invokeMethod(replyList, "wheelMaxY",
                                      Q_RETURN_ARG(QVariant, maxY));
            return maxY.toReal() - replyList->property("contentY").toReal();
        };
        const auto following = [replyList] {
            return replyList->property("followLatest").toBool();
        };
        const QPoint centre = replyList->mapToScene(
            QPointF(replyList->width() / 2, replyList->height() / 2)).toPoint();
        const QPointingDevice touchpad(
            QStringLiteral("thread touchpad"), 17,
            QInputDevice::DeviceType::TouchPad,
            QPointingDevice::PointerType::Generic,
            QInputDevice::Capability::Scroll, 1, 3);
        const auto wheel = [&](int angle, int pixels = 0) {
            if (pixels != 0) {
                QWheelEvent event(QPointF(centre),
                                  QPointF(window.mapToGlobal(centre)), QPoint(0, pixels),
                                  QPoint(), Qt::NoButton, {}, Qt::NoScrollPhase, false,
                                  Qt::MouseEventNotSynthesized, &touchpad);
                QCoreApplication::sendEvent(&window, &event);
            } else {
                QWheelEvent event(QPointF(centre),
                                  QPointF(window.mapToGlobal(centre)), QPoint(),
                                  QPoint(0, angle), Qt::NoButton, {},
                                  Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(&window, &event);
            }
            QTRY_VERIFY_WITH_TIMEOUT(!scroll->motionActive(), kSignalTimeoutMs);
        };
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("count").toInt() >= 40,
                                 kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(following() && distanceFromEnd() <= 8.5,
                                 kSignalTimeoutMs);
        QTest::qWait(300);
        const qreal atEnd = distanceFromEnd();

        const qreal notch = scroll->notchDistance(replyList->height());
        QVERIFY(notch > stepPx * 2);
        if (pixelStep > 0)
            wheel(0, qRound(pixelStep));
        else
            wheel(stepPx > 0 ? qRound(stepPx / notch * 120.0) : 120);
        if (QTest::currentTestFailed())
            return;
        const qreal moved = distanceFromEnd() - atEnd;
        QVERIFY2(moved > 2, qPrintable(QStringLiteral("the wheel moved %1 px").arg(moved)));
        QVERIFY2(!following(), "a wheel step up left the thread following the newest reply");

        const qreal before = replyList->property("contentY").toReal();
        mock->appendEventForTest(timelineId, reply(40));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() >= 41, kSignalTimeoutMs);
        QTest::qWait(300);
        QVERIFY2(qAbs(replyList->property("contentY").toReal() - before) < 0.5,
                 "a new reply pulled the reader back to the newest reply");

        const auto visibleAnchor = [&] {
            struct Anchor { QString id; qreal viewportY = 0; };
            int row = -1;
            QMetaObject::invokeMethod(
                replyList, "indexAt", Q_RETURN_ARG(int, row),
                Q_ARG(qreal, replyList->width() / 2),
                Q_ARG(qreal, replyList->property("contentY").toReal()
                             + replyList->property("topMargin").toReal() + 1));
            QQuickItem *item = nullptr;
            if (row >= 0)
                QMetaObject::invokeMethod(
                    replyList, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item),
                    Q_ARG(int, row));
            Anchor anchor;
            if (item) {
                anchor.id = controller.thread()->model()->stableIdAt(row);
                anchor.viewportY =
                    item->y() - replyList->property("contentY").toReal();
            }
            return anchor;
        };
        const auto anchorBeforePage = visibleAnchor();
        QVERIFY(!anchorBeforePage.id.isEmpty());

        const int rowsBeforePage = controller.thread()->model()->rowCount();
        controller.thread()->model()->requestOlder();
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.thread()->model()->rowCount() > rowsBeforePage,
            kSignalTimeoutMs);
        QTest::qWait(300);
        QVERIFY2(!following() && distanceFromEnd() > atEnd + 2,
                 "an older page pulled the reader back to the newest reply");
        const int anchorRow = controller.thread()->model()->rowForStableId(
            anchorBeforePage.id);
        QVERIFY(anchorRow >= 0);
        QQuickItem *anchorItem = nullptr;
        QVERIFY(QMetaObject::invokeMethod(
            replyList, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, anchorItem),
            Q_ARG(int, anchorRow)));
        QVERIFY(anchorItem != nullptr);
        const qreal anchorViewportY =
            anchorItem->y() - replyList->property("contentY").toReal();
        QVERIFY2(qAbs(anchorViewportY - anchorBeforePage.viewportY) < 1.0,
                 qPrintable(QStringLiteral("an older page moved the visible anchor "
                                           "by %1 px")
                                .arg(anchorViewportY - anchorBeforePage.viewportY)));

        wheel(-1200);
        wheel(-1200);
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY_WITH_TIMEOUT(following() && distanceFromEnd() <= 8.5,
                                 kSignalTimeoutMs);
    }

    void aFollowedThreadWhoseRowsGrowAfterCreationStaysPut()
    {
        // A runaway may never return to the event loop; abort instead of hanging.
        std::mutex lock;
        std::condition_variable finished;
        bool done = false;
        std::thread watchdog([&] {
            std::unique_lock<std::mutex> guard(lock);
            if (!finished.wait_for(guard, std::chrono::seconds(90), [&] { return done; })) {
                std::fprintf(stderr, "thread panel runaway: the case did not finish\n");
                std::abort();
            }
        });
        const auto stopWatchdog = qScopeGuard([&] {
            {
                std::lock_guard<std::mutex> guard(lock);
                done = true;
            }
            finished.notify_all();
            watchdog.join();
        });

        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootA = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootA.isEmpty());
        const auto roomEvents = mock->timeline(kGeneral);
        QVERIFY(roomEvents.size() >= 2);
        const QString rootB = roomEvents.at(roomEvents.size() - 2).eventId;
        QVERIFY(!rootB.isEmpty() && rootB != rootA);
        const QString timelineB = MatrixClient::threadTimelineId(kGeneral, rootB);

        // Image rows are built one pixel wide and grow once laid out.
        const auto row = [&rootB](int i) {
            TimelineEvent e;
            e.threadRootId = rootB;
            e.sender = i % 2 ? QStringLiteral("@bob:mock.local")
                             : QStringLiteral("@carol:mock.local");
            e.senderDisplayName = i % 2 ? QStringLiteral("Bob")
                                        : QStringLiteral("Carol");
            e.timestamp = QDateTime::currentDateTimeUtc().addSecs(-(860 - i * 20));
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            const auto image = [&e, i](int w, int h) {
                e.type = TimelineEvent::Image;
                e.body = QStringLiteral("img%1.png").arg(i);
                e.mediaMxcUrl = QStringLiteral("mxc://mock.local/i%1").arg(i);
                e.mediaMimetype = QStringLiteral("image/png");
                e.mediaWidth = w;
                e.mediaHeight = h;
            };
            switch (i) {
            case 0: image(1452, 2698); break;
            case 1: e.body = QStringLiteral("reply 1008 xxxxxxxxxxxxxxxxxxxxx"); break;
            case 2: image(867, 2637); break;
            case 3: image(2670, 1188); break;
            case 4: image(1831, 2098); break;
            case 5: e.body = QStringLiteral("reply 1012 xxxxxxxxxxx"); break;
            case 6: e.body = QStringLiteral("reply 1013 xxxxxxxxxxxxxxxxxxx"); break;
            case 7:
                e.type = TimelineEvent::StateChange;
                e.stateKind = QStringLiteral("member");
                e.stateSentence = QStringLiteral("Someone joined");
                break;
            case 8:
                e.body = QStringLiteral("re 1015");
                e.replyToEventId = QStringLiteral("$mock-1:mock.local");
                e.replyToSender = QStringLiteral("Alice");
                e.replyToPreview = QStringLiteral("earlier message ").repeated(5);
                break;
            default: e.body = QStringLiteral("reply 1016 xxxxxxxxxxxx"); break;
            }
            return e;
        };
        QList<TimelineEvent> rows;
        for (int i = 0; i < 10; ++i)
            rows.append(row(i));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(420, 760);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        auto *replyList = root->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);

        controller.thread()->openThread(kGeneral, rootA);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        QTest::qWait(500);
        controller.thread()->close();
        controller.thread()->openThread(kGeneral, rootB);
        mock->resetTimelineForTest(timelineB, {}, 0);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        QCOMPARE(controller.thread()->model()->rowCount(), 0);
        QTest::qWait(500);
        mock->resetTimelineForTest(timelineB, rows.mid(0, 3), 0);
        QTest::qWait(250);
        mock->resetTimelineForTest(timelineB, rows, 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 10,
                                  kSignalTimeoutMs);
        QTest::qWait(800);

        const auto y = [replyList] { return replyList->property("contentY").toReal(); };
        const qreal first = y();
        qreal lowest = first;
        qreal highest = first;
        for (int i = 0; i < 30; ++i) {
            QTest::qWait(50);
            const qreal now = y();
            lowest = qMin(lowest, now);
            highest = qMax(highest, now);
            const qreal origin = replyList->property("originY").toReal();
            const qreal content = replyList->property("contentHeight").toReal();
            QVERIFY2(now >= origin - replyList->height() && now <= origin + content,
                     qPrintable(QStringLiteral("the view left its content: contentY %1, "
                                               "origin %2, content height %3")
                                    .arg(now).arg(origin).arg(content)));
        }
        QVERIFY2(highest - lowest < 2,
                 qPrintable(QStringLiteral("a followed thread kept moving by itself: "
                                           "contentY %1 to %2 in 1.5 s")
                                .arg(lowest).arg(highest)));
        QVERIFY(replyList->property("followLatest").toBool());
        QVariant atEnd;
        QVERIFY(QMetaObject::invokeMethod(replyList, "atBottomEdge",
                                          Q_RETURN_ARG(QVariant, atEnd)));
        QVERIFY2(atEnd.toBool(), "a followed thread did not rest on its newest reply");
    }

    void aThreadOfTallRichRepliesSettlesOnItsNewestReply_data()
    {
        QTest::addColumn<int>("windowHeight");
        QTest::addColumn<int>("closingRepeats");
        for (int height : { 600, 800, 1000, 1300 })
            for (int repeats : { 1, 8 })
                QTest::addRow("height %d, paragraph x%d", height, repeats)
                    << height << repeats;
    }

    void aThreadOfTallRichRepliesSettlesOnItsNewestReply()
    {
        QFETCH(int, windowHeight);
        QFETCH(int, closingRepeats);
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(2495, windowHeight);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));
        auto *replyList = root->findChild<QQuickItem *>(QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);
        const QString timelineId = MatrixClient::threadTimelineId(kGeneral, rootId);
        controller.thread()->openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        mock->resetTimelineForTest(timelineId, {}, 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 0,
                                  kSignalTimeoutMs);
        QTest::qWait(200);

        auto rows = plainReplies(rootId, 3);
        for (int i = 0; i < rows.size(); ++i) {
            QString code;
            for (int line = 0; line < 6 + 3 * i; ++line)
                code += QStringLiteral("line %1 ").arg(line)
                        + QStringLiteral("value = compute(argument); ")
                              .repeated(line % 2 ? 10 : 1)
                        + QLatin1Char('\n');
            const QString closing =
                QStringLiteral("A closing paragraph with enough words in it to wrap many "
                               "times over whenever the row is narrow. ")
                    .repeated(closingRepeats);
            rows[i].body = QStringLiteral("Heading %1").arg(i);
            rows[i].formattedBody =
                QStringLiteral("<h3><strong>Heading %1 with <code>inline code</code> and "
                               "<a href=\"https://example.org/\">a link</a></strong></h3>"
                               "<ul><li>first item</li><li>second item</li>"
                               "<li>third item</li></ul>"
                               "<pre><code class=\"language-text\">%2</code></pre>"
                               "<p>%3</p>").arg(QString::number(i), code, closing);
        }
        ReplyRowProbe probe(replyList);
        mock->resetTimelineForTest(timelineId, rows, 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 3,
                                  kSignalTimeoutMs);
        verifyThreadSettled(replyList, probe, 30, 30);
    }

    void rowsThatShrinkOnceBuiltDoNotRebuildAFollowedThreadForever()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(420, 760);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));
        auto *replyList = root->findChild<QQuickItem *>(QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);
        const QString timelineId = MatrixClient::threadTimelineId(kGeneral, rootId);
        controller.thread()->openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        mock->resetTimelineForTest(timelineId, {}, 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 0,
                                  kSignalTimeoutMs);
        QTest::qWait(200);

        ReplyRowProbe probe(replyList);
        probe.tallHeight = replyList->height() + 1500;
        mock->resetTimelineForTest(timelineId, plainReplies(rootId, 40), 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 40,
                                  kSignalTimeoutMs);
        verifyThreadSettled(replyList, probe, 120, 120);
    }

    void aRowThatShrinksAboveTheReaderDoesNotMoveWhatTheyRead()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(420, 760);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));
        auto *replyList = root->findChild<QQuickItem *>(QStringLiteral("threadReplyList"));
        QVERIFY(replyList != nullptr);
        const QString timelineId = MatrixClient::threadTimelineId(kGeneral, rootId);
        controller.thread()->openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        mock->resetTimelineForTest(timelineId, {}, 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 0,
                                  kSignalTimeoutMs);
        QTest::qWait(200);

        mock->resetTimelineForTest(timelineId, plainReplies(rootId, 80), 0);
        QTRY_COMPARE_WITH_TIMEOUT(replyList->property("count").toInt(), 80,
                                  kSignalTimeoutMs);
        QTRY_VERIFY(atBottomEdge(replyList));
        QTest::qWait(500);

        const qreal before = replyList->property("contentY").toReal();
        int index = -1;
        QVERIFY(QMetaObject::invokeMethod(replyList, "indexAt", Q_RETURN_ARG(int, index),
                                          Q_ARG(qreal, replyList->width() / 2),
                                          Q_ARG(qreal, before + 1)));
        QQuickItem *found = nullptr;
        QVERIFY(QMetaObject::invokeMethod(replyList, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, found),
                                          Q_ARG(int, index)));
        const QPointer<QQuickItem> read(found);
        QVERIFY(!read.isNull());
        ReplyRowProbe probe(replyList);
        probe.tallHeight = replyList->height() + 1500;
        // Past the rows already built above, but not a whole page past them.
        const qreal target =
            before - replyList->property("cacheBuffer").toReal() - 150;
        const qreal readY = read->y();
        replyList->setProperty("followLatest", false);
        replyList->setProperty("contentY", target);
        QTRY_VERIFY(probe.built > 0);
        QTest::qWait(1000);
        const int built = probe.built;
        QTest::qWait(300);
        QVERIFY2(probe.built <= 80 && probe.built == built,
                 qPrintable(QStringLiteral("rows built: %1").arg(probe.built)));
        QVERIFY2(!read.isNull(), "the row being read was thrown away");
        const qreal moved = (read->y() - replyList->property("contentY").toReal())
            - (readY - target);
        QVERIFY2(qAbs(moved) < 2,
                 qPrintable(QStringLiteral("the row being read moved by %1 px").arg(moved)));
        QVERIFY(!replyList->property("followLatest").toBool());
    }

    void theReplyBannerDoesNotHideTheNewestReply()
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
        const QString timelineId = MatrixClient::threadTimelineId(kGeneral, rootId);
        QList<TimelineEvent> events;
        for (int i = 0; i < 30; ++i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$banner%1:mock.local").arg(i);
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("reply %1").arg(i);
            e.timestamp = QDateTime::currentDateTimeUtc().addSecs(-(100 - i) * 60);
            e.type = TimelineEvent::TextMessage;
            e.status = TimelineEvent::Sent;
            events.append(e);
        }
        mock->resetTimelineForTest(timelineId, events, 0);
        QTRY_VERIFY_WITH_TIMEOUT(controller.thread()->model()->rowCount() >= 30,
                                 kSignalTimeoutMs);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));
        auto *replyList = root->findChild<QQuickItem *>(QStringLiteral("threadReplyList"));
        auto *banner = root->findChild<QQuickItem *>(QStringLiteral("threadReplyBanner"));
        QVERIFY(replyList && banner);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("count").toInt() >= 30, kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(replyList->property("followLatest").toBool(), kSignalTimeoutMs);
        QTest::qWait(300);
        const auto distanceFromEnd = [replyList] {
            return replyList->property("originY").toReal()
                + replyList->property("contentHeight").toReal()
                - replyList->property("contentY").toReal() - replyList->height();
        };
        QTRY_VERIFY(distanceFromEnd() <= 8.5);

        controller.thread()->beginReply(QStringLiteral("$banner29:mock.local"));
        QTRY_VERIFY(banner->isVisible() && banner->height() > 0);
        QTRY_VERIFY2(distanceFromEnd() <= 8.5,
                     qPrintable(QStringLiteral("the newest reply ends %1 px below the list "
                                               "once the reply banner shows")
                                    .arg(distanceFromEnd())));
    }

    void aHiddenSpoilerInTheRootIsNotReadAloud()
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
        engine.loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        QVariantMap data = root->property("rootData").toMap();
        data.insert(QStringLiteral("loaded"), true);
        data.insert(QStringLiteral("redacted"), false);
        data.insert(QStringLiteral("undecryptable"), false);
        data.insert(QStringLiteral("body"), QStringLiteral("visible the-butler-did-it"));
        data.insert(QStringLiteral("formattedBody"), QStringLiteral(
            "visible <a href=\"spoiler:toggle\" style=\"text-decoration:none\">"
            "<span style=\"background-color:#333333;color:#333333\">the-butler-did-it"
            "</span></a>"));
        QVERIFY(root->setProperty("rootData", data));
        auto *body = root->findChild<QQuickItem *>(QStringLiteral("threadRootBody"));
        QVERIFY(body);
        QQmlExpression name(qmlContext(body), body, QStringLiteral("Accessible.name"));
        QTRY_VERIFY2(name.evaluate().toString().contains(QStringLiteral("visible")),
                     qPrintable(name.evaluate().toString()));
        QVERIFY2(!name.evaluate().toString().contains(QStringLiteral("butler")),
                 qPrintable(name.evaluate().toString()));
    }

    void theThreadRootCollapsesToOneLineAndRemembersIt()
    {
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const auto restore = qScopeGuard([&] {
            controller.settings()->setProperty("threadRootCollapsed", false);
        });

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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *card = root->findChild<QQuickItem *>(QStringLiteral("threadRootHeader"));
        auto *body = root->findChild<QQuickItem *>(QStringLiteral("threadRootBody"));
        auto *collapse = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootCollapseButton"));
        auto *expand = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootExpandButton"));
        auto *line = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootCollapsedLine"));
        QVERIFY(card && body);
        QVERIFY2(collapse && expand && line, "the root card has no collapse toggle");

        QTRY_VERIFY(body->isVisible());
        QVERIFY(collapse->isVisible());
        QVERIFY(collapse->property("focusPolicy").toInt() & Qt::TabFocus);
        const qreal expandedHeight = card->height();

        auto *rootDate = root->findChild<QQuickItem *>(QStringLiteral("threadRootDate"));
        QVERIFY(rootDate);
        const int clock = controller.settings()->clockFormat();
        const auto restoreClock = qScopeGuard([&] {
            controller.settings()->setClockFormat(clock);
        });
        const QRegularExpression ampm(QStringLiteral("\\b(AM|PM)$"),
                                      QRegularExpression::CaseInsensitiveOption);
        controller.settings()->setClockFormat(SettingsManager::kClockFormat12Hour);
        QTRY_VERIFY2(ampm.match(rootDate->property("text").toString()).hasMatch(),
                     qPrintable(rootDate->property("text").toString()));
        controller.settings()->setClockFormat(SettingsManager::kClockFormat24Hour);
        QTRY_VERIFY2(!ampm.match(rootDate->property("text").toString()).hasMatch(),
                     qPrintable(rootDate->property("text").toString()));

        collapse->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&window, Qt::Key_Space);
        QTRY_VERIFY(controller.settings()->property("threadRootCollapsed").toBool());
        QTRY_VERIFY(!body->isVisible());
        QVERIFY(line->isVisible());
        QVERIFY(expand->isVisible());
        auto *sender = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootCollapsedSender"));
        auto *lineBody = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootCollapsedBody"));
        QVERIFY(sender && lineBody);
        QTRY_VERIFY2(!sender->property("truncated").toBool() && sender->width() > 0,
                     qPrintable(QStringLiteral("a short sender name is elided to %1 of %2 px")
                                    .arg(sender->width())
                                    .arg(sender->implicitWidth())));
        for (QQuickItem *part : { sender, lineBody }) {
            const QRectF r = part->mapRectToItem(line, QRectF(0, 0, part->width(),
                                                              part->height()));
            QVERIFY2(r.left() >= -0.5 && r.right() <= line->width() + 0.5,
                     qPrintable(QStringLiteral("%1 spans %2..%3 in a %4 px line")
                                    .arg(part->objectName()).arg(r.left())
                                    .arg(r.right()).arg(line->width())));
        }
        QTRY_VERIFY2(card->height() < expandedHeight,
                     qPrintable(QStringLiteral("collapsed %1 px, expanded %2 px")
                                    .arg(card->height()).arg(expandedHeight)));
        {
            SettingsManager fresh;
            QVERIFY(fresh.property("threadRootCollapsed").toBool());
        }

        expand->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&window, Qt::Key_Return);
        QTRY_VERIFY(!controller.settings()->property("threadRootCollapsed").toBool());
        QTRY_VERIFY(body->isVisible());

        controller.settings()->setProperty("threadRootCollapsed", true);
        QTRY_VERIFY(line->isVisible());
        const QPointF centre = line->mapToScene(
            QPointF(line->width() / 4, line->height() / 2));
        QTest::mouseClick(&window, Qt::LeftButton, {}, centre.toPoint());
        QTRY_VERIFY(!controller.settings()->property("threadRootCollapsed").toBool());
        QTRY_VERIFY(body->isVisible());
    }

    // The thread composer shares the size-menu contract: a late count for A
    // must not replace the menu opened for B, and dimensions come from B.
    void aLateSizeCountDoesNotHijackTheThreadMenu()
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

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString a = writeTempFile(dir, QStringLiteral("large.jpg"),
                                        noisyJpeg(1600, 1200));
        const QString b = writeTempFile(dir, QStringLiteral("small.jpg"),
                                        gradientJpeg(1000, 800, 95));
        controller.thread()->addAttachment(QUrl::fromLocalFile(a));
        controller.thread()->addAttachment(QUrl::fromLocalFile(b));
        auto *queue = controller.thread()->attachments();
        QTRY_COMPARE(queue->rowCount(), 2);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("ThreadPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(400, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QCoreApplication::processEvents();

        auto *menu = root->findChild<QObject *>(
            QStringLiteral("threadSizeVariantMenu"));
        auto *balanced = root->findChild<QObject *>(
            QStringLiteral("threadSizeBalancedItem"));
        QVERIFY(menu && balanced);

        QString bText;
        {
            PoolHold hold;
            QVERIFY(hold.held());
            QVERIFY(QMetaObject::invokeMethod(
                menu, "openFor", Q_ARG(QVariant, 0), Q_ARG(QVariant, QString()),
                Q_ARG(QVariant, QVariant())));
            QVERIFY(QMetaObject::invokeMethod(
                menu, "openFor", Q_ARG(QVariant, 1), Q_ARG(QVariant, QString()),
                Q_ARG(QVariant, QVariant())));
            bText = balanced->property("text").toString();
            QVERIFY2(bText.contains(QStringLiteral("1000×800")),
                     qPrintable(bText));
            hold.release();
        }
        settleEvents();
        QCOMPARE(balanced->property("text").toString(), bText);
        QVERIFY(QMetaObject::invokeMethod(
            menu, "applyChoice", Q_ARG(QVariant, QStringLiteral("balanced"))));
        QCOMPARE(queue->entries().at(0).localPath, a);
        QVERIFY2(queue->entries().at(1).localPath != b,
                 "Apply did not stay on the attachment the menu showed");
        QCOMPARE(queue->entries().at(1).width, 1000);
        QCOMPARE(queue->entries().at(1).height, 800);
        QMetaObject::invokeMethod(menu, "close");
        Q_UNUSED(warnings);
    }

    void theThreadRootBodyAreaIsDraggableAndPersists()
    {
        QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const auto restore = qScopeGuard([&] {
            QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        });

        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == rootId)
                rootIndex = i;
        QVERIFY(rootIndex >= 0);
        TimelineEvent rootEvent = events.at(rootIndex);
        QStringList lines;
        for (int i = 1; i <= 60; ++i)
            lines << QStringLiteral("line%1 of a very long root").arg(i);
        rootEvent.body = lines.join(QLatin1Char('\n'));
        mock->changeEventAtForTest(kGeneral, rootIndex, rootEvent);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *handle = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootResizeHandle"));
        auto *scroll = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        QVERIFY2(handle && scroll, "the thread root has no resize separator");
        QTRY_VERIFY(handle->isVisible());
        QCOMPARE(controller.settings()->property("threadRootBodyHeight").toInt(), 400);
        const qreal startCap = root->property("rootBodyMaxHeight").toReal();
        QTRY_COMPARE(scroll->height(), startCap);

        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY2(theme, "no AppTheme singleton — this case cannot reach the "
                        "interface scale the bounds are computed at");
        const qreal scale = theme->property("textScale").toReal()
                            * theme->property("uiFontOptical").toReal();
        // Header, message box (two lines in a narrow panel) and some replies.
        const qreal replyBound = root->property("rootBodyReplyBound").toReal();
        QVERIFY(replyBound <= 700 - 260 * scale + 0.5);
        QVERIFY(replyBound >= 700 - 320 * scale);
        const qreal panelHeight = root->height();
        const auto storedShare = [&] {
            return controller.settings()->property("threadRootBodyHeight").toInt();
        };
        const auto drawnShare = [&] {
            return qRound(scroll->height() / panelHeight * 1000);
        };
        const auto shareFollowsDrawn = [&] {
            return qAbs(storedShare() - drawnShare()) <= 1;
        };
        const auto dragBy = [&](int dy) {
            const QPoint at = handle->mapToScene(
                QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
            QTest::mouseMove(&window, at);
            QTest::mousePress(&window, Qt::LeftButton, {}, at);
            const int steps = qMax(1, qAbs(dy) / 8);
            for (int i = 1; i <= steps; ++i)
                QTest::mouseMove(&window, QPoint(at.x(), at.y() + dy * i / steps));
            QTest::mouseRelease(&window, Qt::LeftButton, {},
                                QPoint(at.x(), at.y() + dy));
        };
        const auto handleSceneY = [&] {
            return handle->mapToScene(
                QPointF(handle->width() / 2, handle->height() / 2)).y();
        };

        const qreal startHandleY = handleSceneY();
        dragBy(120);
        QTRY_VERIFY2(scroll->height() > startCap + 60,
                     qPrintable(QStringLiteral("the downward drag grew the body "
                                               "from %1 to %2 px")
                                    .arg(startCap).arg(scroll->height())));
        QTRY_VERIFY2(handleSceneY() > startHandleY + 60,
                     qPrintable(QStringLiteral("the handle moved from %1 to %2 px")
                                    .arg(startHandleY).arg(handleSceneY())));
        QVERIFY2(qAbs((handleSceneY() - startHandleY)
                      - (scroll->height() - startCap)) <= 2,
                 qPrintable(QStringLiteral("the body grew %1 px but the handle "
                                           "moved %2 px")
                                .arg(scroll->height() - startCap)
                                .arg(handleSceneY() - startHandleY)));
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));

        // Past the reply bound the stored share must stay the drawn share, not
        // a larger number the layout silently clamps.
        dragBy(320);
        QTRY_VERIFY2(qAbs(scroll->height() - replyBound) <= 1.5,
                     qPrintable(QStringLiteral("the body stopped at %1 px, not the "
                                               "%2 px reply bound")
                                    .arg(scroll->height()).arg(replyBound)));
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));
        QVERIFY2(storedShare() < 800,
                 qPrintable(QStringLiteral("the stored share %1 is beyond the "
                                           "drawn %2")
                                .arg(storedShare()).arg(drawnShare())));

        // Dragging up from the ceiling follows the pointer and shrinks the root.
        const qreal atCeiling = scroll->height();
        const qreal ceilingHandleY = handleSceneY();
        dragBy(-60);
        QTRY_VERIFY2(qAbs((atCeiling - scroll->height()) - 60) <= 14,
                     qPrintable(QStringLiteral("a 60 px drag up moved the body %1 px")
                                    .arg(atCeiling - scroll->height())));
        QTRY_VERIFY2(ceilingHandleY - handleSceneY() > 30,
                     qPrintable(QStringLiteral("the handle moved from %1 to %2 px")
                                    .arg(ceilingHandleY).arg(handleSceneY())));
        QVERIFY2(qAbs((ceilingHandleY - handleSceneY())
                      - (atCeiling - scroll->height())) <= 2,
                 qPrintable(QStringLiteral("the body shrank %1 px but the handle "
                                           "moved %2 px")
                                .arg(atCeiling - scroll->height())
                                .arg(ceilingHandleY - handleSceneY())));
        const qreal afterUp = scroll->height();
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));

        // A reopened panel draws the same share.
        QQmlApplicationEngine engine2;
        engine2.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy2(&engine2, &QQmlApplicationEngine::objectCreated);
        engine2.loadFromModule(QStringLiteral("MatrixClient"),
                               QStringLiteral("ThreadPanel"));
        if (createdSpy2.isEmpty())
            QVERIFY(createdSpy2.wait(kSignalTimeoutMs));
        auto *root2 = qobject_cast<QQuickItem *>(
            createdSpy2.at(0).at(0).value<QObject *>());
        QVERIFY(root2 != nullptr);
        root2->setParentItem(window.contentItem());
        root2->setSize(QSizeF(window.width(), window.height()));
        auto *scroll2 = root2->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        QVERIFY(scroll2);
        QTRY_VERIFY(scroll2->isVisible());
        QTRY_COMPARE(qRound(scroll2->height()), qRound(afterUp));
    }

    void theThreadRootHeightRespondsToKeysAndDoubleClickReset()
    {
        QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const auto restore = qScopeGuard([&] {
            QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        });

        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == rootId)
                rootIndex = i;
        QVERIFY(rootIndex >= 0);
        TimelineEvent rootEvent = events.at(rootIndex);
        QStringList lines;
        for (int i = 1; i <= 60; ++i)
            lines << QStringLiteral("line%1 of a very long root").arg(i);
        rootEvent.body = lines.join(QLatin1Char('\n'));
        mock->changeEventAtForTest(kGeneral, rootIndex, rootEvent);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *handle = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootResizeHandle"));
        auto *scroll = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        QVERIFY2(handle && scroll, "the thread root has no resize separator");
        QTRY_VERIFY(handle->isVisible());
        QCOMPARE(controller.settings()->property("threadRootBodyHeight").toInt(), 400);
        const qreal startCap = root->property("rootBodyMaxHeight").toReal();

        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY2(theme, "no AppTheme singleton — this case cannot reach the "
                        "interface scale the bounds are computed at");
        const qreal scale = theme->property("textScale").toReal()
                            * theme->property("uiFontOptical").toReal();
        const qreal step = qRound(24 * scale);
        // Header, message box (two lines in a narrow panel) and some replies.
        const qreal replyBound = root->property("rootBodyReplyBound").toReal();
        QVERIFY(replyBound <= 700 - 260 * scale + 0.5);
        QVERIFY(replyBound >= 700 - 320 * scale);
        const qreal panelHeight = root->height();
        const auto storedShare = [&] {
            return controller.settings()->property("threadRootBodyHeight").toInt();
        };
        const auto drawnShare = [&] {
            return qRound(scroll->height() / panelHeight * 1000);
        };
        const auto shareFollowsDrawn = [&] {
            return qAbs(storedShare() - drawnShare()) <= 1;
        };
        const auto handleSceneY = [&] {
            return handle->mapToScene(
                QPointF(handle->width() / 2, handle->height() / 2)).y();
        };

        handle->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&window, Qt::Key_End);
        QTRY_COMPARE(scroll->height(), root->property("rootBodyMaxHeight").toReal());
        const qreal atEnd = scroll->height();
        const qreal endHandleY = handleSceneY();
        QVERIFY2(atEnd > startCap,
                 qPrintable(QStringLiteral("Key_End left the body at %1 px, not over "
                                           "the %2 px default")
                                .arg(atEnd).arg(startCap)));
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));

        // Up moves the separator up and shrinks the root.
        QTest::keyClick(&window, Qt::Key_Up);
        QTRY_VERIFY2(qAbs((atEnd - scroll->height()) - step) <= 2,
                     qPrintable(QStringLiteral("one Up step moved %1 px, not %2")
                                    .arg(atEnd - scroll->height()).arg(step)));
        QTRY_VERIFY2(endHandleY - handleSceneY() > step - 2,
                     qPrintable(QStringLiteral("Up moved the separator from %1 to "
                                               "%2 px")
                                    .arg(endHandleY).arg(handleSceneY())));
        const qreal afterUp = scroll->height();
        const qreal upHandleY = handleSceneY();
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));

        // Down moves it back down and grows the root.
        QTest::keyClick(&window, Qt::Key_Down);
        QTRY_VERIFY2(qAbs((scroll->height() - afterUp) - step) <= 2,
                     qPrintable(QStringLiteral("one Down step moved %1 px, not %2")
                                    .arg(scroll->height() - afterUp).arg(step)));
        QTRY_VERIFY2(handleSceneY() - upHandleY > step - 2,
                     qPrintable(QStringLiteral("Down moved the separator from %1 to "
                                               "%2 px")
                                    .arg(upHandleY).arg(handleSceneY())));
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));

        QTest::keyClick(&window, Qt::Key_Home);
        QTRY_COMPARE(qRound(scroll->height()), qRound(qMin(120 * scale, replyBound)));
        QVERIFY2(scroll->height() < afterUp,
                 "Key_Home did not shrink the root body to its floor");
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));

        const QPoint grab = handle->mapToScene(
            QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
        QTest::mousePress(&window, Qt::LeftButton, {}, grab, 10);
        QTest::mouseRelease(&window, Qt::LeftButton, {}, grab, 10);
        QTest::mousePress(&window, Qt::LeftButton, {}, grab, 10);
        QTest::mouseRelease(&window, Qt::LeftButton, {}, grab, 10);
        QTRY_COMPARE(scroll->height(), startCap);
        QCOMPARE(storedShare(), 400);
        QVERIFY2(shareFollowsDrawn(),
                 qPrintable(QStringLiteral("stored share %1, drawn share %2")
                                .arg(storedShare()).arg(drawnShare())));
    }
    void anEnlargeOnAShortRootLeavesTheGlobalShareAlone()
    {
        QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const auto restore = qScopeGuard([&] {
            QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        });

        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == rootId)
                rootIndex = i;
        QVERIFY(rootIndex >= 0);
        TimelineEvent shortRoot = events.at(rootIndex);
        shortRoot.body = QStringLiteral("one short line");
        mock->changeEventAtForTest(kGeneral, rootIndex, shortRoot);
        controller.settings()->setProperty("threadRootBodyHeight", 600);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *handle = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootResizeHandle"));
        auto *scroll = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        QVERIFY2(handle && scroll, "the thread root has no resize separator");
        QTRY_VERIFY(handle->isVisible());
        QCOMPARE(controller.settings()->property("threadRootBodyHeight").toInt(), 600);
        const auto storedShare = [&] {
            return controller.settings()->property("threadRootBodyHeight").toInt();
        };
        QTRY_VERIFY2(scroll->height() > 0
                         && scroll->height()
                            < root->property("rootBodyReplyBound").toReal(),
                     qPrintable(QStringLiteral("the short root is drawn at %1 px")
                                    .arg(scroll->height())));

        handle->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&window, Qt::Key_Down);
        QTRY_VERIFY2(storedShare() >= 600,
                     qPrintable(QStringLiteral("Key_Down on a short root stored %1")
                                    .arg(storedShare())));
        QTest::keyClick(&window, Qt::Key_End);
        QTRY_VERIFY2(storedShare() >= 600,
                     qPrintable(QStringLiteral("Key_End on a short root stored %1")
                                    .arg(storedShare())));

        const QPoint grab = handle->mapToScene(
            QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
        QTest::mousePress(&window, Qt::LeftButton, {}, grab, 10);
        QTest::mouseRelease(&window, Qt::LeftButton, {}, grab, 10);
        QTest::mousePress(&window, Qt::LeftButton, {}, grab, 10);
        QTest::mouseRelease(&window, Qt::LeftButton, {}, grab, 10);
        QTRY_COMPARE(storedShare(), 400);

        // The long root opened next gets the reset share, not the floor.
        TimelineEvent longRoot = shortRoot;
        QStringList lines;
        for (int i = 1; i <= 60; ++i)
            lines << QStringLiteral("line%1 of a very long root").arg(i);
        longRoot.body = lines.join(QLatin1Char('\n'));
        mock->changeEventAtForTest(kGeneral, rootIndex, longRoot);
        controller.thread()->close();
        controller.thread()->openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.thread()->state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        QTRY_VERIFY2(root->property("rootBodyContentHeight").toReal() > 500,
                     qPrintable(QStringLiteral("the long root is only %1 px")
                                    .arg(root->property("rootBodyContentHeight")
                                             .toReal())));
        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY2(theme, "no AppTheme singleton — this case cannot reach the "
                        "interface scale the bounds are computed at");
        const qreal scale = theme->property("textScale").toReal()
                            * theme->property("uiFontOptical").toReal();
        const qreal shareCap = qRound(root->height() * 400 / 1000.0);
        QTRY_COMPARE(qRound(scroll->height()), qRound(shareCap));
        QVERIFY2(scroll->height() > 120 * scale,
                 "the long root was drawn at the floor, not the 400 share");
        QCOMPARE(storedShare(), 400);
    }
    void anEnlargeAtTheReplyBoundKeepsTheStoredShare()
    {
        QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        QSettings().remove(QStringLiteral("timeline/threadRootCollapsed"));
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const auto restore = qScopeGuard([&] {
            QSettings().remove(QStringLiteral("timeline/threadRootBodyHeight"));
        });

        const QString rootId = firstThreadRootId(*mock, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = mock->timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == rootId)
                rootIndex = i;
        QVERIFY(rootIndex >= 0);
        TimelineEvent rootEvent = events.at(rootIndex);
        QStringList lines;
        for (int i = 1; i <= 60; ++i)
            lines << QStringLiteral("line%1 of a very long root").arg(i);
        rootEvent.body = lines.join(QLatin1Char('\n'));
        mock->changeEventAtForTest(kGeneral, rootIndex, rootEvent);
        controller.settings()->setProperty("threadRootBodyHeight", 800);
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
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        QQuickWindow window;
        window.resize(340, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, kSignalTimeoutMs));

        auto *handle = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootResizeHandle"));
        auto *scroll = root->findChild<QQuickItem *>(
            QStringLiteral("threadRootBodyScroll"));
        QVERIFY2(handle && scroll, "the thread root has no resize separator");
        QTRY_VERIFY(handle->isVisible());
        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY2(theme, "no AppTheme singleton — this case cannot reach the "
                        "interface scale the bounds are computed at");
        const qreal scale = theme->property("textScale").toReal()
                            * theme->property("uiFontOptical").toReal();
        // Header, message box (two lines in a narrow panel) and some replies.
        const qreal replyBound = root->property("rootBodyReplyBound").toReal();
        QVERIFY(replyBound <= 700 - 260 * scale + 0.5);
        QVERIFY(replyBound >= 700 - 320 * scale);
        QTRY_VERIFY2(qAbs(scroll->height() - replyBound) <= 1.5,
                     qPrintable(QStringLiteral("the body is drawn at %1 px, not the "
                                               "%2 px reply bound")
                                    .arg(scroll->height()).arg(replyBound)));

        // Key_Down at the reply bound cannot show growth, so the 800 share stays.
        handle->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(&window, Qt::Key_Down);
        QTRY_COMPARE(controller.settings()->property("threadRootBodyHeight").toInt(),
                     800);
        QVERIFY2(qAbs(scroll->height() - replyBound) <= 1.5,
                 qPrintable(QStringLiteral("the body moved to %1 px from the %2 px bound")
                                .arg(scroll->height()).arg(replyBound)));
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    ThreadPanelPaginationAnchorQmlTest testObject;
    return QTest::qExec(&testObject, argc, argv);
}
#include "ThreadPanelPaginationAnchorQmlTest.moc"
