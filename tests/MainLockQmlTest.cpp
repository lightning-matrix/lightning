#include <QtTest/QtTest>

#include <QByteArray>
#include <QClipboard>
#include <QDateTime>
#include <QGuiApplication>
#include <QModelIndex>
#include <QQuickItem>
#include <QQuickWindow>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QSettings>
#include <QSignalSpy>
#include <QWindow>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/AppLockController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "calls/CallMediaBackend.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"
#include "notifications/NotificationManager.h"
#include "privacy/Handoff.h"

namespace {
constexpr int kSignalTimeoutMs = 8000;

class LockMediaBackend final : public CallMediaBackend
{
public:
    using CallMediaBackend::CallMediaBackend;
    void createOffer(const QString &) override {}
    void createAnswer(const QString &, const QString &) override {}
    void setRemoteAnswer(const QString &, const QString &) override {}
    void addRemoteCandidate(const QString &, const QString &, const QString &,
                            int) override {}
    void setIceServers(const QStringList &, const QString &,
                       const QString &) override {}
    void close(const QString &) override {}
};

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
    signal.roomId = QStringLiteral("!dm-bob:mock.local");
    signal.eventId = QStringLiteral("$invite-") + callId;
    signal.sender = QStringLiteral("@bob:mock.local");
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
    static void click(QQuickItem *item)
    {
        QVERIFY(item);
        QVERIFY(QMetaObject::invokeMethod(item, "click"));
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

        m_controller->settings()->setSecretStore(nullptr);
        QSignalSpy login(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(login.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());
        const QString uid = m_controller->auth()->currentUserId();
        QVERIFY(!uid.isEmpty());
        QVERIFY(m_controller->settings()->saveSession(
            QStringLiteral("https://mock.local"), uid,
            QStringLiteral("LOCKTEST"), QStringLiteral("lock-test-token")));
        m_controller->settings()->setActiveAccountUserId(uid);
        QCOMPARE(m_controller->settings()->activeAccountUserId(), uid);
        settle();
        setPasscode();
    }

    void cleanupTestCase()
    {
        delete m_engine;
        delete m_controller;
    }

    void theWindowFindsThePaneThatShowsThePlayer()
    {
        const QString before = m_controller->currentRoomId();
        m_controller->setCurrentRoomId(QStringLiteral("!general:mock.local"));
        settle();
        QTRY_VERIFY(item("timelinePane"));
        QTRY_COMPARE(m_window->property("voicePane").value<QQuickItem *>(),
                     item("timelinePane"));
        m_controller->setCurrentRoomId(before);
        settle();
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

    void keysThatReachTheLockPageGoToThePasscode()
    {
        lockNow();
        auto *field = item("lockPasscodeField");
        auto *page = item("appLockScreen");
        QVERIFY(field && page);
        QTRY_VERIFY(field->hasActiveFocus());
        page->forceActiveFocus();
        QTRY_VERIFY(field->hasActiveFocus());
        unlockNow();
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

    void aWriterCopyIsClearedAndUnrelatedContentIsRetained()
    {
        auto *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard);
        clipboard->clear();
        HandoffExporter exporter;
        const QVariantMap fields{
            { QStringLiteral("kind"), QStringLiteral("task") },
            { QStringLiteral("title"), QStringLiteral("private writer note") },
            { QStringLiteral("notes"), QString() },
            { QStringLiteral("includeLink"), false },
            { QStringLiteral("uidSeed"), QStringLiteral("writer-uid") },
        };
        exporter.copyText(fields);
        QVERIFY2(clipboard->text().contains(QStringLiteral("private writer note")),
                 qPrintable(clipboard->text()));

        lockNow();
        QVERIFY2(!clipboard->text().contains(QStringLiteral("private writer note")),
                 "a writer copy was not cleared on lock");
        unlockNow();

        clipboard->setText(QStringLiteral("unrelated writer content"));
        lockNow();
        QCOMPARE(clipboard->text(), QStringLiteral("unrelated writer content"));
        unlockNow();
    }

    void handoffCopiesAreClearedButUnrelatedClipboardContentIsNot()
    {
        auto *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard);
        clipboard->clear();

        QQmlComponent component(m_engine);
        component.setData(R"QML(
import MatrixClient
HandoffDialog { objectName: "lockHandoff" }
)QML", QUrl());
        QObject *handoff = component.create();
        QVERIFY2(handoff, qPrintable(component.errorString()));
        handoff->setParent(overlay());
        handoff->setProperty("parent", QVariant::fromValue(overlay()));
        QVERIFY(QMetaObject::invokeMethod(
            handoff, "openFor",
            Q_ARG(QVariant, QVariant::fromValue(
                      QStringLiteral("private handoff note"))),
            Q_ARG(QVariant, QVariant::fromValue(QString())),
            Q_ARG(QVariant, QVariant::fromValue(QStringLiteral("uid")))));
        settle();
        auto *copy = handoff->findChild<QQuickItem *>(
            QStringLiteral("handoffCopy"));
        QVERIFY(copy);
        click(copy);
        settle();
        QVERIFY2(clipboard->text().contains(QStringLiteral("private handoff note")),
                 qPrintable(clipboard->text()));

        lockNow();
        QVERIFY2(!clipboard->text().contains(QStringLiteral("private handoff note")),
                 "a copy from an uncovered writer survived the lock");
        unlockNow();

        clipboard->setText(QStringLiteral("unrelated clipboard content"));
        lockNow();
        QCOMPARE(clipboard->text(), QStringLiteral("unrelated clipboard content"));
        unlockNow();
        handoff->deleteLater();
    }

    void theRealReportDialogDropsItsDraftOnLock()
    {
        auto *moderation = m_controller->moderation();
        QVERIFY(moderation);
        QVERIFY(moderation->reportSupported());
        moderation->beginReport(QStringLiteral("!report:mock.local"),
                                QStringLiteral("$report-event"));
        QTRY_VERIFY_WITH_TIMEOUT(moderation->reportPromptActive(), 3000);
        auto *dialog = m_window->findChild<QObject *>(
            QStringLiteral("reportDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("visible").toBool(), 3000);
        auto *reason = dialog->findChild<QQuickItem *>(
            QStringLiteral("reportNoteField"));
        QVERIFY(reason);
        QVERIFY(dialog->setProperty("step", 3));
        QVERIFY(reason->setProperty("text", QStringLiteral("kept report reason")));
        QCoreApplication::processEvents();
        QCOMPARE(moderation->reportDraft().value(QStringLiteral("note")).toString(),
                 QStringLiteral("kept report reason"));

        lockNow();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), 3000);
        QVERIFY(!moderation->reportPromptActive());
        QVERIFY(moderation->reportDraft().isEmpty());

        unlockNow();
        QTest::qWait(100);
        QVERIFY2(!dialog->property("visible").toBool(),
                 "a report draft cleared by the lock reopened after unlock");
        QCOMPARE(reason->property("text").toString(), QString());
        QVERIFY(!moderation->reportPromptActive());
        QVERIFY(moderation->reportDraft().isEmpty());

        moderation->beginReport(QStringLiteral("!report:mock.local"),
                                QStringLiteral("$report-event-2"));
        QTRY_VERIFY_WITH_TIMEOUT(moderation->reportPromptActive(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("visible").toBool(), 3000);
        QVERIFY(dialog->setProperty("step", 3));
        QVERIFY(reason->setProperty("text", QStringLiteral("cancelled reason")));
        lockNow();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), 3000);
        QVERIFY(!moderation->reportPromptActive());
        unlockNow();
        QTest::qWait(100);
        QVERIFY2(!dialog->property("visible").toBool(),
                 "a prompt cleared while hidden reopened after unlock");
        QCOMPARE(reason->property("text").toString(), QString());
    }

    void answeringALockedCallWaitsForUnlock()
    {
        auto *client = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(client);
        auto *notifications = m_controller->notificationsForTest();
        QVERIFY(notifications);
        LockMediaBackend backend;
        m_controller->calls()->setMediaBackend(&backend);
        const CallSignal signal = invite(QStringLiteral("call-locked"));
        MemberInfo self;
        self.userId = client->currentUserId();
        client->setRoomMemberForTest(signal.roomId, self);
        lockNow();
        client->emitCallSignalForTest(signal);
        QTRY_COMPARE_WITH_TIMEOUT(m_controller->calls()->state(),
                                  CallController::State::Ringing, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(
            notifications->activeCallIdForTest(),
            QStringLiteral("call-locked"), 3000);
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
        m_controller->calls()->setMediaBackend(nullptr);
    }

    void everyEnabledShortcutIsOnTheLockAllowlist()
    {
        lockNow();
        const QStringList allowed{
            QStringLiteral("appLockShortcut"),
            QStringLiteral("appQuitShortcut"),
            QStringLiteral("callMuteShortcut"),
            QStringLiteral("callLeaveShortcut"),
            QStringLiteral("toggleWindowShortcut"),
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

    void composerKeyboardCutAndCopyAreClearedOnLock()
    {
        if (m_controller->appLock()->locked())
            unlockNow();
        m_controller->openRoom(QStringLiteral("!general:mock.local"));
        QTRY_COMPARE_WITH_TIMEOUT(m_controller->currentRoomId(),
                                  QStringLiteral("!general:mock.local"), 3000);
        QQuickItem *editor = item("composerInput");
        if (!editor || !editor->isVisible())
            editor = item("composerRichInput");
        QVERIFY(editor);
        QTRY_VERIFY_WITH_TIMEOUT(editor->isVisible(), 3000);
        auto *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard);
        clipboard->clear();
        QMetaObject::invokeMethod(editor, "forceActiveFocus");
        QTRY_VERIFY_WITH_TIMEOUT(editor->hasActiveFocus(), 3000);

        const QString privateDraft = QStringLiteral("private composer draft");
        editor->setProperty("text", privateDraft);
        QTest::qWait(20);
        QVERIFY(QMetaObject::invokeMethod(editor, "selectAll"));
        QTRY_COMPARE_WITH_TIMEOUT(editor->property("selectedText").toString(),
                                  privateDraft, 3000);
        QTest::keyClick(m_window, Qt::Key_X, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(clipboard->text().contains(privateDraft), 3000);
        lockNow();
        QVERIFY2(!clipboard->text().contains(privateDraft),
                 "a keyboard cut was not cleared on lock");
        unlockNow();

        QMetaObject::invokeMethod(editor, "forceActiveFocus");
        QTRY_VERIFY_WITH_TIMEOUT(editor->hasActiveFocus(), 3000);
        editor->setProperty("text", privateDraft);
        QTest::qWait(20);
        QVERIFY(QMetaObject::invokeMethod(editor, "selectAll"));
        QTRY_COMPARE_WITH_TIMEOUT(editor->property("selectedText").toString(),
                                  privateDraft, 3000);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(clipboard->text().contains(privateDraft), 3000);
        lockNow();
        QVERIFY2(!clipboard->text().contains(privateDraft),
                 "a keyboard copy was not cleared on lock");
        unlockNow();

        clipboard->setText(QStringLiteral("unrelated composer content"));
        lockNow();
        QCOMPARE(clipboard->text(), QStringLiteral("unrelated composer content"));
        unlockNow();
    }

    void aSelectedMessageAndARecoveryKeyKeyboardCopyAreClearedOnLock()
    {
        if (m_controller->appLock()->locked())
            unlockNow();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        const QString eventId = QStringLiteral("$lock-message-copy");
        m_controller->setCurrentRoomId(room);
        TimelineEvent event;
        event.eventId = eventId;
        event.itemId = QStringLiteral("uid-lock-message-copy");
        event.roomId = room;
        event.sender = QStringLiteral("@alice:mock.local");
        event.senderDisplayName = QStringLiteral("Alice");
        event.body = QStringLiteral("private message for the lock copy test");
        event.timestamp = QDateTime::currentDateTimeUtc().addSecs(-600);
        event.type = TimelineEvent::TextMessage;
        event.status = TimelineEvent::Sent;
        mock->resetTimelineForTest(room, { event }, 0);
        QTRY_VERIFY_WITH_TIMEOUT(
            !m_controller->timeline()->copyTextForEvent(eventId).isEmpty(),
            3000);

        auto *timeline = m_controller->timeline();
        const auto roles = timeline->roleNames();
        int eventRole = -1;
        for (auto it = roles.cbegin(); it != roles.cend(); ++it) {
            if (it.value() == QByteArrayLiteral("eventId"))
                eventRole = it.key();
        }
        QVERIFY(eventRole >= 0);
        QVariantMap row;
        bool found = false;
        for (int index = 0; index < timeline->rowCount() && !found; ++index) {
            const QModelIndex modelIndex = timeline->index(index, 0);
            if (timeline->data(modelIndex, eventRole).toString() != eventId)
                continue;
            for (auto it = roles.cbegin(); it != roles.cend(); ++it) {
                row.insert(QString::fromUtf8(it.value()),
                           timeline->data(modelIndex, it.key()));
            }
            found = true;
        }
        QVERIFY2(found, "the seeded event is not in the timeline model");

        QQmlContext context(m_engine->rootContext());
        context.setContextProperty(QStringLiteral("model"), row);
        QQmlComponent component(m_engine);
        component.setData(R"QML(
import MatrixClient
MessageDelegate {}
)QML", QUrl());
        QObject *delegate = component.create(&context);
        QVERIFY2(delegate, qPrintable(component.errorString()));
        auto *delegateItem = qobject_cast<QQuickItem *>(delegate);
        QVERIFY(delegateItem);
        delegateItem->setParentItem(overlay());
        delegateItem->setWidth(600);
        delegateItem->setHeight(200);
        QQuickItem *body = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (body = delegate->findChild<QQuickItem *>(
                 QStringLiteral("messageBody"))) != nullptr,
            3000);
        QVERIFY(QMetaObject::invokeMethod(body, "forceActiveFocus"));
        QTRY_VERIFY_WITH_TIMEOUT(body->hasActiveFocus(), 3000);
        QVERIFY(QMetaObject::invokeMethod(body, "selectAll"));
        settle();
        const QString messageText = body->property("selectedText").toString();
        QVERIFY2(!messageText.isEmpty(), "the message selected no text");

        auto *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard);
        clipboard->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(clipboard->text().contains(messageText), 3000);
        lockNow();
        QVERIFY2(!clipboard->text().contains(messageText),
                 "a keyboard copy of a message was not cleared on lock");
        unlockNow();
        delegate->deleteLater();

        QQmlComponent cardComponent(m_engine);
        cardComponent.setData(R"QML(
import MatrixClient
CrossSigningSetupCard {
    width: 520
    height: 640
}
)QML", QUrl());
        QObject *card = cardComponent.create();
        QVERIFY2(card, qPrintable(cardComponent.errorString()));
        auto *cardItem = qobject_cast<QQuickItem *>(card);
        QVERIFY(cardItem);
        cardItem->setParentItem(overlay());
        cardItem->setProperty("visible", true);
        auto *box = card->findChild<QQuickItem *>(
            QStringLiteral("crossSigningRecoveryKeyBox"));
        auto *key = card->findChild<QQuickItem *>(
            QStringLiteral("crossSigningRecoveryKeyText"));
        QVERIFY(box);
        QVERIFY(key);
        box->setProperty("visible", true);
        key->setProperty("visible", true);
        const QString recoveryKey = QStringLiteral(
            "es12 3456 7890 abcd ef12 3456 7890 abcd ef12 3456 7890 abcd");
        key->setProperty("text", recoveryKey);
        QMetaObject::invokeMethod(key, "forceActiveFocus");
        QTRY_VERIFY_WITH_TIMEOUT(key->hasActiveFocus(), 3000);
        QVERIFY(QMetaObject::invokeMethod(key, "selectAll"));
        QTRY_COMPARE_WITH_TIMEOUT(
            key->property("selectedText").toString(), recoveryKey, 3000);
        clipboard->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(clipboard->text().contains(recoveryKey), 3000);
        lockNow();
        QVERIFY2(!clipboard->text().contains(recoveryKey),
                 "a keyboard copy of a recovery key was not cleared on lock");
        unlockNow();
        card->deleteLater();

        clipboard->setText(QStringLiteral("unrelated clipboard content"));
        lockNow();
        QCOMPARE(clipboard->text(),
                 QStringLiteral("unrelated clipboard content"));
        unlockNow();
    }

    void aLockedThreadReplyWaitsForUnlockWithItsThreadRoot()
    {
        if (m_controller->appLock()->locked())
            unlockNow();
        const QString room = QStringLiteral("!general:mock.local");
        const QString event = QStringLiteral("$thread-reply:mock.local");
        const QString root = QStringLiteral("$thread-root:mock.local");
        m_controller->openRoom(room);
        QTRY_COMPARE_WITH_TIMEOUT(m_controller->currentRoomId(), room, 3000);
        lockNow();

        QSignalSpy routed(m_controller,
                          &AppController::notificationOpenRequested);
        auto *notifications = m_controller->notificationsForTest();
        QVERIFY(notifications);
        Q_EMIT notifications->openRequested(room, event, root);
        settle();
        QCOMPARE(routed.count(), 0);
        QCOMPARE(m_controller->currentRoomId(), room);

        unlockNow();
        QTRY_COMPARE_WITH_TIMEOUT(routed.count(), 1, 3000);
        const QList<QVariant> args = routed.at(0);
        QCOMPARE(args.at(0).toString(), room);
        QCOMPARE(args.at(1).toString(), event);
        QCOMPARE(args.at(2).toString(), root);
    }

    void appTextFieldKeyboardCopyTracksOwnershipAndPasswordsDoNotCopy()
    {
        if (m_controller->appLock()->locked())
            unlockNow();
        QQmlComponent component(m_engine);
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    width: 320
    height: 120
    AppTextField {
        objectName: "trackedTextField"
        width: 280
        height: 40
    }
    AppTextField {
        objectName: "passwordTextField"
        y: 50
        width: 280
        height: 40
        echoMode: TextInput.Password
    }
}
)QML", QUrl());
        QObject *root = component.create();
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *rootItem = qobject_cast<QQuickItem *>(root);
        QVERIFY(rootItem);
        rootItem->setParentItem(overlay());
        auto *normal = root->findChild<QQuickItem *>(
            QStringLiteral("trackedTextField"));
        auto *password = root->findChild<QQuickItem *>(
            QStringLiteral("passwordTextField"));
        QVERIFY(normal);
        QVERIFY(password);
        auto *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard);
        clipboard->clear();

        const QString normalText = QStringLiteral("private text field");
        QMetaObject::invokeMethod(normal, "forceActiveFocus");
        QTRY_VERIFY_WITH_TIMEOUT(normal->hasActiveFocus(), 3000);
        normal->setProperty("text", normalText);
        QTest::qWait(20);
        QVERIFY(QMetaObject::invokeMethod(normal, "selectAll"));
        QTRY_COMPARE_WITH_TIMEOUT(normal->property("selectedText").toString(),
                                  normalText, 3000);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(clipboard->text().contains(normalText), 3000);
        lockNow();
        QVERIFY2(!clipboard->text().contains(normalText),
                 "AppTextField keyboard copy was not cleared on lock");
        unlockNow();

        clipboard->clear();
        const QString secret = QStringLiteral("password-secret");
        QMetaObject::invokeMethod(password, "forceActiveFocus");
        QTRY_VERIFY_WITH_TIMEOUT(password->hasActiveFocus(), 3000);
        password->setProperty("text", secret);
        QTest::qWait(20);
        QVERIFY(QMetaObject::invokeMethod(password, "selectAll"));
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTest::qWait(50);
        QVERIFY2(!clipboard->text().contains(secret),
                 "a password field copied its text");
        QTest::keyClick(m_window, Qt::Key_X, Qt::ControlModifier);
        QTest::qWait(50);
        QVERIFY2(!clipboard->text().contains(secret),
                 "a password field cut its text");
        QCOMPARE(password->property("text").toString(), secret);
        root->deleteLater();
    }

    void aFullScreenCallWindowHidesWhileLockedAndReturns()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("built without the SFU media engine");
#else
        if (m_controller->appLock()->locked())
            unlockNow();
        auto *call = m_controller->groupCall();
        QVERIFY(call);
        QVariantMap track{
            { QStringLiteral("source"), QStringLiteral("screen_share") },
            { QStringLiteral("sid"), QStringLiteral("TR_lock_fullscreen") },
            { QStringLiteral("muted"), false },
        };
        QVariantMap sharer{
            { QStringLiteral("identity"), QStringLiteral("bob") },
            { QStringLiteral("sid"), QStringLiteral("PA_bob") },
            { QStringLiteral("tracks"), QVariantList{ track } },
        };
        call->ingestParticipantsForTest({ sharer });
        QCOMPARE(call->shareModel()->rowCount(), 1);
        auto *stage = call->stageState();
        QVERIFY(stage);

        QQmlComponent component(m_engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("CallStage"));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        QObject *root = component.create();
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *stageItem = qobject_cast<QQuickItem *>(root);
        QVERIFY(stageItem);
        stageItem->setParentItem(m_window->contentItem());
        stageItem->setWidth(900);
        stageItem->setHeight(600);

        const QString share = QStringLiteral("TR_lock_fullscreen");
        stage->restoreShare(share);
        stage->setFullScreen(true);
        settle();
        QWindow *fullScreen = nullptr;
        for (QWindow *window : QGuiApplication::allWindows()) {
            if (window->objectName() == QLatin1String("callFullScreenWindow")) {
                fullScreen = window;
                break;
            }
        }
        QVERIFY(fullScreen);
        QTRY_VERIFY_WITH_TIMEOUT(fullScreen->isVisible(), 3000);

        lockNow();
        QTRY_VERIFY_WITH_TIMEOUT(!fullScreen->isVisible(), 3000);
        unlockNow();
        QTRY_VERIFY_WITH_TIMEOUT(fullScreen->isVisible(), 3000);

        stage->setFullScreen(false);
        stage->dismissShare(share);
        delete root;
#endif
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
