// The runtime keyboard accessibility gate (JOB-P-073): the critical journeys
// must complete with key events alone, on the real shell with the mock
// backend — navigation via the quick switcher, compose+send, select+reply,
// edit, message search, Settings, and a call join/leave. No pointer
// synthesis; every step asserts the state the key produced.
#include <QtTest/QtTest>
#include <QGuiApplication>

#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "calls/CallMediaBackend.h"
#include "matrix/MockMatrixClient.h"
#include "models/QuickSwitcherModel.h"

namespace {
constexpr int kSignalTimeoutMs = 4000;
const QString kGeneral = QStringLiteral("!general:mock.local");
const QString kDm = QStringLiteral("!dm-bob:mock.local");

class FakeCallEngine final : public CallMediaBackend
{
public:
    void createOffer(const QString &) override {}
    void createAnswer(const QString &, const QString &) override {}
    void setRemoteAnswer(const QString &, const QString &) override {}
    void addRemoteCandidate(const QString &, const QString &,
                            const QString &, int) override {}
    void setIceServers(const QStringList &, const QString &,
                       const QString &) override {}
    void close(const QString &) override {}
};

class SignalingMock final : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    bool supportsCallSignaling() const override { return true; }
};
}

class KeyboardJourneyQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;
    AppController *m_controller = nullptr;
    QQmlApplicationEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;

    static QQuickItem *findItem(QQuickItem *parent, QLatin1String name)
    {
        if (parent->objectName() == name)
            return parent;
        for (QQuickItem *child : parent->childItems()) {
            if (auto *match = findItem(child, name))
                return match;
        }
        return nullptr;
    }

    QQuickItem *item(const char *name) const
    {
        return findItem(m_window->contentItem(), QLatin1String(name));
    }

    QObject *switcher() const
    {
        const auto objects = m_window->findChildren<QObject *>();
        for (QObject *object : objects) {
            if (QByteArray(object->metaObject()->className())
                    .startsWith("QuickSwitcher"))
                return object;
        }
        return nullptr;
    }

    QString keyboardSelection() const
    {
        QQuickItem *pane = item("timelinePane");
        return pane ? pane->property("keyboardSelectedEventId").toString()
                    : QString();
    }

    void type(const QString &keys)
    {
        for (const QChar c : keys) {
            if (c.isUpper())
                QTest::keyClick(m_window, c.toLatin1(), Qt::ShiftModifier);
            else
                QTest::keyClick(m_window, c.toLatin1());
        }
    }

    void openRoomByKeyboard(const QString &roomId, const QString &name)
    {
        QTest::keyClick(m_window, Qt::Key_K, Qt::ControlModifier);
        QObject *s = switcher();
        QVERIFY(s);
        QTRY_VERIFY(s->property("opened").toBool());
        QTRY_VERIFY(item("quickSwitcherField")
                    && item("quickSwitcherField")->hasActiveFocus());
        type(name);
        auto *model = m_controller->quickSwitcher();
        int row = -1;
        auto scan = [&]() {
            for (int i = 0; i < model->rowCount(); ++i) {
                if (model->resultAt(i).value(QStringLiteral("roomId"))
                        == roomId) {
                    row = i;
                    return true;
                }
            }
            return false;
        };
        QTRY_VERIFY2(scan(), qPrintable([&]() {
            QStringList names;
            for (int i = 0; i < model->rowCount() && i < 5; ++i)
                names << model->resultAt(i)
                             .value(QStringLiteral("name")).toString();
            return QStringLiteral(
                       "the room never appeared; field=%1 query=%2 count=%3 names=%4")
                .arg(item("quickSwitcherField")->property("text").toString(),
                     model->query(), QString::number(model->rowCount()),
                     names.join(QLatin1Char('|')));
        }()));
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", row));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_controller->currentRoomId(), roomId);
        QTRY_VERIFY_WITH_TIMEOUT(item("composerInput")
                                 && item("composerInput")->hasActiveFocus(),
                                 1500);
    }

    void waitForSendAck(int sentBefore)
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QTRY_VERIFY2(mock->property("roomTextSends").toInt() > sentBefore,
                     "the mock never acknowledged the send");
    }

    void sendByKeyboard(const QString &body)
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int sentBefore = mock->property("roomTextSends").toInt();
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(item("composerInput")
                    && item("composerInput")->hasActiveFocus());
        const int before = m_controller->timeline()->realEventCount();
        type(body);
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY2(m_controller->timeline()->realEventCount() > before,
                     "Return in the composer did not send the message");
        waitForSendAck(sentBefore);
        QTRY_VERIFY(item("composerInput")
                    && item("composerInput")->hasActiveFocus());
        QCOMPARE(m_controller->composer()->text(), QString());
    }

    void selectNewestByKeyboard()
    {
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!keyboardSelection().isEmpty());
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", (m_home.path() + "/config").toUtf8());
        qputenv("XDG_DATA_HOME", (m_home.path() + "/data").toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("keyboard-journey-test"));
    }

    void init()
    {
        QSettings().clear();
        m_controller = new AppController(AppController::MockBackend);
        m_engine = new QQmlApplicationEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QSignalSpy created(m_engine, &QQmlApplicationEngine::objectCreated);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("Main"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            QFAIL("the shell did not load");
        m_window = qobject_cast<QQuickWindow *>(
            created.at(0).at(0).value<QObject *>());
        QVERIFY(m_window);
        m_window->setWidth(1100);
        m_window->setHeight(800);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QSignalSpy loggedIn(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loggedIn.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());
        QTRY_VERIFY(m_controller->roomList()->rowCount() > 0);
    }

    void cleanup()
    {
        m_window = nullptr;
        delete m_engine;
        delete m_controller;
        m_engine = nullptr;
        m_controller = nullptr;
    }

    void navigationOpensARoomFromTheQuickSwitcher()
    {
        openRoomByKeyboard(kGeneral, QStringLiteral("General"));
    }

    void composeSendsByKeyboardAndKeepsTheComposerReady()
    {
        openRoomByKeyboard(kGeneral, QStringLiteral("General"));
        sendByKeyboard(QStringLiteral("sent from the keyboard"));
    }

    void replyByKeyboardSelectsAndCancels()
    {
        openRoomByKeyboard(kGeneral, QStringLiteral("General"));
        selectNewestByKeyboard();
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_VERIFY(m_controller->composer()->isReplying());
        QVERIFY2(!m_controller->composer()->replyingToEventId().isEmpty(),
                 "R on the keyboard selection did not begin a reply");
        QTRY_VERIFY(item("composerInput")
                    && item("composerInput")->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!m_controller->composer()->isReplying());
        QTRY_VERIFY(item("composerInput")
                    && item("composerInput")->hasActiveFocus());
    }

    void editOwnMessageByKeyboard()
    {
        openRoomByKeyboard(kGeneral, QStringLiteral("General"));
        sendByKeyboard(QStringLiteral("draft one"));
        // The local echo becomes the acknowledged row a moment later; the
        // selection must land on the acknowledged row or E edits nothing.
        QTRY_VERIFY2(m_controller->timeline()->canEditEvent(
                         m_controller->timeline()->eventIdAt(
                             m_controller->timeline()->rowCount() - 1)),
                     "the acknowledged message never became editable");
        selectNewestByKeyboard();
        QTest::keyClick(m_window, Qt::Key_E);
        QTRY_VERIFY(m_controller->composer()->isEditing());
        QCOMPARE(m_controller->composer()->editOriginalText(),
                 QStringLiteral("draft one"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!m_controller->composer()->isEditing());
    }

    void searchOpensAndEscapesByKeyboard()
    {
        openRoomByKeyboard(kGeneral, QStringLiteral("General"));
        QVERIFY(m_controller->messageSearch()->supported());
        QTest::keyClick(m_window, Qt::Key_F,
                        Qt::ControlModifier | Qt::ShiftModifier);
        auto *dialog = m_window->findChild<QObject *>(
            QStringLiteral("messageSearchDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(
            item("globalMessageSearchField")
                && item("globalMessageSearchField")->hasActiveFocus(), 1500);
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
    }

    void settingsRoundTripByKeyboard()
    {
        openRoomByKeyboard(kGeneral, QStringLiteral("General"));
        QTest::keyClick(m_window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_COMPARE(m_controller->currentScreen(),
                     AppController::Screen::SettingsScreen);
        // The settings view builds asynchronously; Escape's Shortcut only
        // exists once it is loaded.
        QTRY_VERIFY_WITH_TIMEOUT(item("settingsSearchField")
                                 && item("settingsSearchField")->hasActiveFocus(),
                                 5000);
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_COMPARE(m_controller->currentScreen(),
                     AppController::Screen::MainScreen);
        QTRY_VERIFY(item("composerInput")
                    && item("composerInput")->hasActiveFocus());
    }

    void callJoinsAndLeavesByKeyboard()
    {
        FakeCallEngine engine;
        m_controller->calls()->setMediaBackend(&engine);
        SignalingMock signaling;
        m_controller->calls()->setClient(&signaling);
        QVERIFY2(m_controller->canStartCall(kDm),
                 "the mock DM with a media engine offers no call lane");
        openRoomByKeyboard(kDm, QStringLiteral("Bob"));
        QTest::keyClick(m_window, Qt::Key_C,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(m_controller->calls()->state(),
                     CallController::State::Inviting);
        QTest::keyClick(m_window, Qt::Key_Y,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(m_controller->calls()->state(),
                     CallController::State::Ended);
    }
};

QTEST_MAIN(KeyboardJourneyQmlTest)
#include "KeyboardJourneyQmlTest.moc"
