#include <QtTest/QtTest>

#include <QClipboard>
#include <QGuiApplication>
#include <QQuickItem>
#include <QQuickWindow>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/AppLockController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"

namespace {
constexpr int kSignalTimeoutMs = 8000;

void settle()
{
    for (int i = 0; i < 8; ++i) {
        QCoreApplication::processEvents();
        QTest::qWait(20);
    }
}

CallSignal invite(const QString &callId)
{
    CallSignal signal;
    signal.kind = CallSignal::Kind::Invite;
    signal.roomId = QStringLiteral("!general:mock.local");
    signal.eventId = QStringLiteral("$invite-") + callId;
    signal.sender = QStringLiteral("@peer:mock.local");
    signal.callId = callId;
    signal.partyId = QStringLiteral("peer-party");
    signal.lifetimeMs = 60000;
    signal.originServerTs = QDateTime::currentMSecsSinceEpoch();
    signal.version = QStringLiteral("1");
    signal.sessionType = QStringLiteral("offer");
    signal.hasDescription = true;
    return signal;
}

}

class MainLockQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    AppController *m_controller = nullptr;
    QQmlApplicationEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;

    static QQuickItem *findItem(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        for (QQuickItem *child : parent->childItems()) {
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        }
        return nullptr;
    }
    QQuickItem *item(const char *name) const
    {
        return findItem(m_window->contentItem(), QLatin1String(name));
    }
    QQuickItem *overlay() const
    {
        for (QObject *child : m_window->findChildren<QObject *>()) {
            if (child->inherits("QQuickOverlay"))
                return qobject_cast<QQuickItem *>(child);
        }
        return nullptr;
    }
    QObject *makePopup(bool preserve)
    {
        QQmlComponent component(m_engine);
        component.setData(R"QML(
import QtQuick
import QtQuick.Controls
Popup {
    objectName: "lockTestPopup"
    width: 120
    height: 80
    property bool lockPreserveDraft: false
    contentItem: TextField {
        objectName: "lockTestDraft"
        text: "draft text"
    }
}
)QML", QUrl());
        QObject *popup = component.create();
        if (!popup)
            return nullptr;
        popup->setProperty("lockPreserveDraft", preserve);
        popup->setParent(overlay());
        popup->setProperty("parent", QVariant::fromValue(overlay()));
        QMetaObject::invokeMethod(popup, "open");
        settle();
        return popup;
    }
    void setPasscode()
    {
        auto *lock = m_controller->appLock();
        lock->setScryptLogNForTest(10);
        QSignalSpy spy(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret1"));
        QVERIFY(spy.count() > 0 || spy.wait(kSignalTimeoutMs));
        QTRY_VERIFY_WITH_TIMEOUT(lock->enabled(), 8000);
    }
    void lockNow()
    {
        auto *lock = m_controller->appLock();
        lock->lockNow();
        QTRY_VERIFY_WITH_TIMEOUT(lock->locked(), 3000);
        settle();
    }
    void unlockNow()
    {
        auto *lock = m_controller->appLock();
        QSignalSpy spy(lock, &AppLockController::operationFinished);
        lock->unlock(QStringLiteral("secret1"));
        QVERIFY(spy.count() > 0 || spy.wait(kSignalTimeoutMs));
        QTRY_VERIFY_WITH_TIMEOUT(!lock->locked(), 8000);
        settle();
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("main-lock-test"));
        QSettings().clear();

        m_controller = new AppController(AppController::MockBackend);
        m_engine = new QQmlApplicationEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QSignalSpy created(m_engine, &QQmlApplicationEngine::objectCreated);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("Main"));
        if (created.isEmpty())
            QVERIFY(created.wait(kSignalTimeoutMs));
        m_window = qobject_cast<QQuickWindow *>(
            created.at(0).at(0).value<QObject *>());
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));

        QSignalSpy login(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(login.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());
        settle();
        setPasscode();
    }

    void cleanupTestCase()
    {
        delete m_engine;
        delete m_controller;
    }

    void lockedContentIsInvisibleWithoutUnloadingTheRoom()
    {
        auto *page = item("pageLoader");
        QVERIFY(page);
        QObject *before = page->property("item").value<QObject *>();
        QVERIFY(before);
        m_controller->composer()->setText(QStringLiteral("kept draft"));
        const QString room = m_controller->currentRoomId();

        lockNow();
        QVERIFY(!item("pageLoader")->isVisible());
        QVERIFY(!item("settingsViewLoader")->isVisible());
        QVERIFY(!item("voicePlayerDockFallback")->isVisible());
        QVERIFY(!item("voiceMiniPlayerHost")->isVisible());

        unlockNow();
        auto *afterPage = item("pageLoader");
        QVERIFY(afterPage->isVisible());
        QCOMPARE(afterPage->property("item").value<QObject *>(), before);
        QCOMPARE(m_controller->currentRoomId(), room);
        QCOMPARE(m_controller->composer()->text(), QStringLiteral("kept draft"));
    }

    void popupsCloseOnLockAndADraftPopupReopens()
    {
        QObject *plain = makePopup(false);
        QObject *draft = makePopup(true);
        QVERIFY(plain);
        QVERIFY(draft);
        QVERIFY(plain->property("visible").toBool());
        QVERIFY(draft->property("visible").toBool());
        auto *draftText = draft->findChild<QQuickItem *>(
            QStringLiteral("lockTestDraft"));
        QVERIFY(draftText);

        lockNow();
        QTRY_VERIFY_WITH_TIMEOUT(!plain->property("visible").toBool(), 3000);
        QVERIFY(!draft->property("visible").toBool());
        QCOMPARE(draftText->property("text").toString(),
                 QStringLiteral("draft text"));

        unlockNow();
        QTRY_VERIFY_WITH_TIMEOUT(draft->property("visible").toBool(), 3000);
        QCOMPARE(draftText->property("text").toString(),
                 QStringLiteral("draft text"));
    }

    void theRealReportDialogKeepsItsDraftAcrossALock()
    {
        auto *moderation = m_controller->moderation();
        QVERIFY(moderation);
        QVERIFY(moderation->reportSupported());
        moderation->beginReport(QStringLiteral("!report:mock.local"),
                                QStringLiteral("$report-event"));
        QTRY_VERIFY_WITH_TIMEOUT(moderation->reportPromptActive(), 3000);
        auto *dialog = m_window->findChild<QObject *>(
            QStringLiteral("reportMessageDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("visible").toBool(), 3000);
        auto *reason = dialog->findChild<QQuickItem *>(
            QStringLiteral("reportReasonField"));
        QVERIFY(reason);
        reason->setProperty("text", QStringLiteral("kept report reason"));
        QCoreApplication::processEvents();

        lockNow();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), 3000);
        QVERIFY(moderation->reportPromptActive());

        unlockNow();
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("visible").toBool(), 3000);
        QCOMPARE(reason->property("text").toString(),
                 QStringLiteral("kept report reason"));
        QVERIFY(moderation->reportPromptActive());
        moderation->cancelReport();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), 3000);
    }

    void answeringALockedCallWaitsForUnlock()
    {
        auto *client = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(client);
        auto *notifications = m_controller->notificationsForTest();
        QVERIFY(notifications);
        lockNow();
        client->emitCallSignalForTest(invite(QStringLiteral("call-locked")));
        QTRY_COMPARE_WITH_TIMEOUT(m_controller->calls()->state(),
                                  CallController::State::Ringing, 3000);
        QVERIFY2(!notifications->callAcceptOfferedForTest(),
                 "a locked call card still offered Accept");

        Q_EMIT notifications->callAcceptRequested(
            QStringLiteral("call-locked"));
        QCOMPARE(m_controller->calls()->state(),
                 CallController::State::Ringing);
        QCOMPARE(m_controller->currentRoomId(), QString());

        unlockNow();
        QCOMPARE(m_controller->calls()->state(),
                 CallController::State::Ringing);
        QTRY_VERIFY_WITH_TIMEOUT(
            notifications->callAcceptOfferedForTest(), 3000);
    }

    void everyEnabledShortcutIsOnTheLockAllowlist()
    {
        lockNow();
        const QStringList allowed{
            QStringLiteral("appLockShortcut"),
            QStringLiteral("appQuitShortcut"),
            QStringLiteral("callMuteShortcut"),
            QStringLiteral("callLeaveShortcut"),
        };
        const auto objects = m_window->findChildren<QObject *>();
        for (QObject *object : objects) {
            if (!object->inherits("QQuickShortcut")
                || !object->property("enabled").toBool())
                continue;
            const QString name = object->objectName();
            QVERIFY2(allowed.contains(name),
                     qPrintable(QStringLiteral(
                         "shortcut '%1' is enabled while locked").arg(name)));
        }
    }

    void theAccountCountIsAPropertyBinding()
    {
        QVERIFY(m_window->findChild<QQuickItem *>(
            QStringLiteral("appLockScreen")));
        QVERIFY(m_controller->appLock()->property("accountCount").isValid());
        const QMetaObject *meta = m_controller->appLock()->metaObject();
        const int index = meta->indexOfProperty("accountCount");
        QVERIFY(index >= 0);
        QVERIFY(meta->property(index).hasNotifySignal());
    }
};

QTEST_MAIN(MainLockQmlTest)
#include "MainLockQmlTest.moc"
