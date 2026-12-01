// The guided report dialog: review fields, state machine, dirty close,
// keyboard bounds, and the server-gated entry points it depends on.

#include <QtTest/QtTest>

#include <QFile>
#include <QMap>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/ModerationController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;

const char *kReportScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 900
    visible: true
    property real themeScale: 1.0
    onThemeScaleChanged: AppTheme.textScale = themeScale

    ReportDialog {
        objectName: "reportDialog"
        parent: Overlay.overlay
    }
}
)QML";

const char *kEntryScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 800
    visible: true

    InvitePreviewCard {
        objectName: "inviteUnderTest"
        width: 600
        height: 500
        roomId: "!report:mock.local"
    }
    MemberProfilePopover {
        objectName: "profileUnderTest"
        parent: Overlay.overlay
    }
}
)QML";

}

class ReportDialogQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;

    struct Scene {
        std::unique_ptr<QQmlApplicationEngine> engine;
        QQuickWindow *window = nullptr;
        QObject *root = nullptr;
        QObject *dialog = nullptr;
    };

    static bool login(AppController &controller)
    {
        QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return spy.wait(kSignalTimeoutMs);
    }

    static QString firstRoomId(AppController &controller)
    {
        if (controller.roomList()->rowCount() == 0)
            return {};
        return controller.roomList()
            ->data(controller.roomList()->index(0, 0),
                   RoomListModel::RoomIdRole)
            .toString();
    }

    static TimelineEvent message(const QString &roomId, const QString &id,
                                 const QString &sender, bool encrypted = false)
    {
        TimelineEvent e;
        e.eventId = id;
        e.roomId = roomId;
        e.sender = sender;
        e.senderDisplayName = sender;
        e.body = QStringLiteral("body");
        e.type = TimelineEvent::TextMessage;
        e.status = TimelineEvent::Sent;
        e.timestamp = QDateTime::currentDateTimeUtc();
        e.isEncrypted = encrypted;
        e.isDecrypted = encrypted;
        return e;
    }

    static void seed(AppController &controller, const QString &roomId,
                     const QList<TimelineEvent> &events)
    {
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        controller.setCurrentRoomId(roomId);
        mock->resetTimelineForTest(roomId, events, 0);
        QTRY_VERIFY_WITH_TIMEOUT(controller.timeline()->rowCount()
                                     == events.size(), kSignalTimeoutMs);
    }

    static bool buildScene(AppController &controller, Scene &out,
                           const char *scene, int width = 900, int height = 900)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                      &controller);
        out.engine->loadData(QByteArray(scene),
                             QUrl(QStringLiteral("qrc:/report-test-scene.qml")));
        if (out.engine->rootObjects().isEmpty())
            return false;
        out.root = out.engine->rootObjects().first();
        out.window = qobject_cast<QQuickWindow *>(out.root);
        if (!out.window)
            return false;
        out.window->resize(width, height);
        out.window->show();
        if (!QTest::qWaitForWindowExposed(out.window, kSignalTimeoutMs))
            return false;
        out.dialog = out.root->findChild<QObject *>(QStringLiteral("reportDialog"));
        return true;
    }

    static QObject *child(QObject *parent, const char *name)
    {
        return parent ? parent->findChild<QObject *>(QLatin1String(name))
                      : nullptr;
    }

    static bool click(QObject *item)
    {
        return item && QMetaObject::invokeMethod(item, "clicked");
    }

    static void openMessageReport(AppController &controller, Scene &scene,
                                  const QString &roomId, const QString &eventId)
    {
        controller.moderation()->beginMessageReport(roomId, eventId);
        QVERIFY(!controller.moderation()->reportDraft().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(scene.dialog->property("visible").toBool(),
                                 kSignalTimeoutMs);
    }

    static void nextStep(Scene &scene)
    {
        QObject *next = child(scene.dialog, "reportNextButton");
        QVERIFY(next);
        QVERIFY(next->property("visible").toBool());
        QVERIFY(next->property("enabled").toBool());
        QVERIFY(click(next));
    }

    static void goToStep(Scene &scene, int target)
    {
        while (scene.dialog->property("step").toInt() < target)
            nextStep(scene);
        QCOMPARE(scene.dialog->property("step").toInt(), target);
    }

    static void focusDialogContent(Scene &scene)
    {
        auto *content = scene.dialog->property("contentItem")
                            .value<QQuickItem *>();
        QVERIFY(content);
        content->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(content->hasActiveFocus());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("report-dialog-qml-test"));
    }

    void reviewShowsExactRequestFields()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$report:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        QObject *reason = child(scene.dialog, "reportReasonText");
        QVERIFY(reason);
        QCOMPARE(reason->property("text").toString(),
                 controller.moderation()->reportDraft()
                     .value(QStringLiteral("previewText")).toString());
        QCOMPARE(reason->property("readOnly").toBool(), true);
        QCOMPARE(reason->property("textFormat").toInt(), int(Qt::PlainText));

        QObject *list = child(scene.dialog, "reportRequestList");
        QVERIFY(list);
        QMap<QString, QString> rows;
        const int count = list->property("count").toInt();
        QVERIFY(count >= 3);
        for (int i = 0; i < count; ++i) {
            QQuickItem *delegate = nullptr;
            QVERIFY(QMetaObject::invokeMethod(
                list, "itemAt", Q_RETURN_ARG(QQuickItem *, delegate),
                Q_ARG(int, i)));
            QVERIFY(delegate);
            QObject *label = child(delegate, "reportRequestLabel");
            QObject *value = child(delegate, "reportRequestValue");
            QVERIFY(label && value);
            rows.insert(label->property("text").toString(),
                        value->property("text").toString());
        }
        QVERIFY2(rows.contains(QStringLiteral("Recipient")),
                 "the review has no Recipient row");
        QVERIFY2(rows.contains(QStringLiteral("Room ID")),
                 "the review has no Room ID row");
        QVERIFY2(rows.contains(QStringLiteral("Event ID")),
                 "the review has no Event ID row");
        QCOMPARE(rows.value(QStringLiteral("Room ID")), roomId);
        QCOMPARE(rows.value(QStringLiteral("Event ID")), event.eventId);
        QVERIFY(rows.value(QStringLiteral("Recipient"))
                    .contains(QStringLiteral("mock.local")));
        QVERIFY2(!child(scene.dialog, "reportPreviewText"),
                 "the reason is shown twice");
    }

    void nothingSentBeforeSend()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$unsent:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));

        goToStep(scene, 4);
        QObject *back = child(scene.dialog, "reportBackButton");
        QVERIFY(back);
        QVERIFY(click(back));
        QCOMPARE(scene.dialog->property("step").toInt(), 3);
        QCOMPARE(mock->mockReportCallCount, 0);
        goToStep(scene, 4);
        QCOMPARE(mock->mockReportCallCount, 0);

        QObject *cancel = child(scene.dialog, "reportCancelButton");
        QVERIFY(cancel);
        QVERIFY(click(cancel));
        QObject *discard = child(scene.root, "reportDiscardDialog");
        QVERIFY(discard);
        QTRY_VERIFY(discard->property("visible").toBool());
        QVERIFY(click(child(discard, "reportDiscardButton")));
        QTRY_VERIFY(controller.moderation()->reportDraft().isEmpty());
        QCOMPARE(mock->mockReportCallCount, 0);
    }

    void sendDisabledWhileSending()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$sending:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        QObject *send = child(scene.dialog, "reportSendButton");
        QObject *back = child(scene.dialog, "reportBackButton");
        QObject *cancel = child(scene.dialog, "reportCancelButton");
        QObject *busy = child(scene.dialog, "reportBusyIndicator");
        QVERIFY(send && back && cancel && busy);
        QVERIFY(click(send));

        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("sending"));
        QCOMPARE(mock->mockReportCallCount, 1);
        QCOMPARE(send->property("enabled").toBool(), false);
        QVERIFY(back->property("visible").toBool());
        QCOMPARE(back->property("enabled").toBool(), false);
        QVERIFY(busy->property("visible").toBool());
        QVERIFY(cancel->property("visible").toBool());
        QVERIFY(cancel->property("enabled").toBool());

        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("sent"), kSignalTimeoutMs);
    }

    void retryShownOnFailureAndKeepsNote()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$failed:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 3);
        QObject *note = child(scene.dialog, "reportNoteField");
        QVERIFY(note);
        const QString noteText = QStringLiteral("Please look at this");
        note->setProperty("text", noteText);
        QTRY_COMPARE(controller.moderation()->reportDraft()
                         .value(QStringLiteral("note")).toString(),
                     noteText);
        goToStep(scene, 4);

        mock->mockReportFailCategory = QStringLiteral("network");
        QObject *send = child(scene.dialog, "reportSendButton");
        QVERIFY(send);
        QVERIFY(click(send));
        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), kSignalTimeoutMs);

        QObject *error = child(scene.dialog, "reportErrorLabel");
        QObject *back = child(scene.dialog, "reportBackButton");
        QVERIFY(error && back);
        QVERIFY(error->property("visible").toBool());
        QVERIFY(!error->property("text").toString().isEmpty());
        QCOMPARE(send->property("text").toString(), QStringLiteral("Retry"));
        QVERIFY(back->property("visible").toBool());
        QVERIFY(back->property("enabled").toBool());
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("note")).toString(),
                 noteText);

        QVERIFY(click(back));
        QCOMPARE(scene.dialog->property("step").toInt(), 3);
        QCOMPARE(note->property("text").toString(), noteText);
        goToStep(scene, 4);

        const int calls = mock->mockReportCallCount;
        QVERIFY(click(send));
        QCOMPARE(mock->mockReportCallCount, calls + 1);
        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), kSignalTimeoutMs);
        QVERIFY(mock->mockReportReasons.size() >= 2);
        QCOMPARE(mock->mockReportReasons.last(),
                 mock->mockReportReasons.at(mock->mockReportReasons.size() - 2));
    }

    void noIgnoreControlExists()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$policy:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        const auto descendants = scene.dialog->findChildren<QObject *>();
        for (QObject *object : descendants) {
            const QString name = object->property("objectName").toString();
            QVERIFY2(!name.contains(QStringLiteral("ignore"), Qt::CaseInsensitive),
                     qPrintable(name));
            const QVariant text = object->property("text");
            if (text.isValid()) {
                QVERIFY2(!text.toString().contains(QStringLiteral("ignore"),
                                                   Qt::CaseInsensitive),
                         qPrintable(text.toString()));
            }
        }

        QFile source(QStringLiteral(QML_DIR "/ReportDialog.qml"));
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QString body = QString::fromUtf8(source.readAll());
        QVERIFY(!body.contains(QStringLiteral("ignore"), Qt::CaseInsensitive));
    }

    void encryptedWarningOnlyForEncryptedDraft()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent plain =
            message(roomId, QStringLiteral("$plain:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {plain});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, plain.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 2);
        QObject *warning = child(scene.dialog, "reportEncryptedWarning");
        QVERIFY(warning);
        QCOMPARE(warning->property("visible").toBool(), false);
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("encrypted")).toBool(), false);

        controller.moderation()->cancelReport();
        QTRY_VERIFY(controller.moderation()->reportDraft().isEmpty());
        const TimelineEvent encrypted =
            message(roomId, QStringLiteral("$secret:mock.local"),
                    mock->currentUserId(), true);
        seed(controller, roomId, {encrypted});
        openMessageReport(controller, scene, roomId, encrypted.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 2);
        QVERIFY(child(scene.dialog, "reportEncryptedWarning"));
        QTRY_VERIFY(child(scene.dialog, "reportEncryptedWarning")
                        ->property("visible").toBool());
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("encrypted")).toBool(), true);
    }

    void dirtyEscapeAsksToDiscard()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$dirty:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        QTRY_VERIFY(scene.dialog->property("dirty").toBool());
        focusDialogContent(scene);

        QTest::keyClick(scene.window, Qt::Key_Escape);
        QObject *discard = child(scene.root, "reportDiscardDialog");
        QVERIFY(discard);
        QTRY_VERIFY(discard->property("visible").toBool());
        QVERIFY(scene.dialog->property("visible").toBool());
        QVERIFY(!controller.moderation()->reportDraft().isEmpty());
    }

    void cleanEscapeCloses()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$clean:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        QCOMPARE(scene.dialog->property("dirty").toBool(), false);
        focusDialogContent(scene);

        QTest::keyClick(scene.window, Qt::Key_Escape);
        QTRY_VERIFY(!scene.dialog->property("visible").toBool());
        QTRY_VERIFY(controller.moderation()->reportDraft().isEmpty());
    }

    void roomAndUserEntriesHiddenWhenUnsupported()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        Scene scene;
        QVERIFY(buildScene(controller, scene, kEntryScene, 900, 800));
        auto *profile = scene.root->findChild<QObject *>(
            QStringLiteral("profileUnderTest"));
        auto *invite = scene.root->findChild<QObject *>(
            QStringLiteral("inviteUnderTest"));
        QVERIFY(profile && invite);

        QVariantMap member{
            { QStringLiteral("userId"), QStringLiteral("@stranger:mock.local") },
            { QStringLiteral("displayName"), QStringLiteral("Stranger") },
            { QStringLiteral("roomScoped"), false },
        };
        QVERIFY(QMetaObject::invokeMethod(profile, "openFor",
                                          Q_ARG(QVariant, member),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(profile->property("opened").toBool());
        QObject *overflow = child(profile, "profileOverflowButton");
        QVERIFY(overflow);
        QVERIFY(click(overflow));
        QObject *reportUser = child(profile, "profileReportUserButton");
        QVERIFY(reportUser);
        QTRY_VERIFY(reportUser->property("visible").toBool());

        QObject *reportRoom = child(invite, "invitePreviewReport");
        QVERIFY2(reportRoom, "the invite card has no room report action");
        QVERIFY(reportRoom->property("visible").toBool());
        QVERIFY(click(reportRoom));
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("room"));
        controller.moderation()->cancelReport();

        mock->mockUserReportSupported = false;
        mock->mockRoomReportSupported = false;
        mock->mockEmitReportSupportChanged();
        QTRY_VERIFY(!reportUser->property("visible").toBool());
        QTRY_VERIFY(!reportRoom->property("visible").toBool());

        mock->mockUserReportSupported = true;
        mock->mockRoomReportSupported = true;
        mock->mockEmitReportSupportChanged();
        QTRY_VERIFY(reportUser->property("visible").toBool());
        QTRY_VERIFY(reportRoom->property("visible").toBool());
    }

    void shortWindowScrollsTheBodyAndKeepsTheFooterInside()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        QList<TimelineEvent> events;
        for (int i = 0; i < 11; ++i)
            events.append(message(roomId,
                                  QStringLiteral("$full%1:mock.local").arg(i),
                                  mock->currentUserId()));
        seed(controller, roomId, events);
        const QString reported = events.at(5).eventId;

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene, 340, 420));
        openMessageReport(controller, scene, roomId, reported);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        controller.moderation()->setIncludeText(true);
        QStringList extras;
        for (const TimelineEvent &event : events) {
            if (event.eventId != reported && extras.size() < 4)
                extras.append(event.eventId);
        }
        controller.moderation()->setEvidence(extras);
        controller.moderation()->setNote(QString(900, QLatin1Char('x')));
        goToStep(scene, 4);
        QVERIFY(scene.root->setProperty("themeScale", 1.7));
        QTest::qWait(100);

        QObject *scroll = child(scene.dialog, "reportBodyScroll");
        QVERIFY(scene.dialog->property("height").toReal() <= 420 - 48 + 1);
        QVERIFY(scroll);
        auto *flick = scroll->property("contentItem").value<QQuickItem *>();
        QVERIFY(flick);
        QTRY_VERIFY_WITH_TIMEOUT(
            flick->property("contentHeight").toReal() > flick->height() + 10,
            kSignalTimeoutMs);

        auto *content = scene.dialog->property("contentItem")
                            .value<QQuickItem *>();
        QVERIFY(content);
        const QStringList names{ QStringLiteral("reportCancelButton"),
                                 QStringLiteral("reportBackButton"),
                                 QStringLiteral("reportSendButton") };
        for (const QString &name : names) {
            auto *button = qobject_cast<QQuickItem *>(
                child(scene.dialog, name.toUtf8().constData()));
            QVERIFY2(button, qPrintable(name));
            QVERIFY2(button->isVisible(), qPrintable(name));
            const QRectF box = button->mapRectToItem(
                content, QRectF(0, 0, button->width(), button->height()));
            QVERIFY2(box.left() >= -1 && box.top() >= -1
                         && box.right() <= content->width() + 1
                         && box.bottom() <= content->height() + 1,
                     qPrintable(QStringLiteral("%1 leaves the dialog: %2,%3 %4x%5 in %6x%7")
                                    .arg(name).arg(box.x()).arg(box.y())
                                    .arg(box.width()).arg(box.height())
                                    .arg(content->width()).arg(content->height())));
        }

        auto *cancel = qobject_cast<QQuickItem *>(
            child(scene.dialog, "reportCancelButton"));
        auto *back = qobject_cast<QQuickItem *>(
            child(scene.dialog, "reportBackButton"));
        QVERIFY(cancel && back);
        cancel->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(cancel->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Tab);
        QTRY_VERIFY(back->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QCOMPARE(scene.dialog->property("step").toInt(), 3);
    }

    void failedAttemptDiscardPromptDoesNotPromiseNondelivery()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$failedprompt:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        mock->mockReportFailCategory = QStringLiteral("network");
        QObject *send = child(scene.dialog, "reportSendButton");
        QVERIFY(send);
        QVERIFY(click(send));
        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), kSignalTimeoutMs);

        QObject *cancel = child(scene.dialog, "reportCancelButton");
        QVERIFY(cancel);
        QVERIFY(click(cancel));
        QObject *discard = child(scene.root, "reportDiscardDialog");
        QVERIFY(discard);
        QTRY_VERIFY(discard->property("visible").toBool());
        auto *message = child(discard, "reportDiscardMessage");
        QVERIFY(message);
        const QString text = message->property("text").toString();
        QVERIFY2(!text.contains(QStringLiteral("Nothing has been sent"),
                                Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("may still have received"),
                               Qt::CaseInsensitive),
                 qPrintable(text));
        for (QObject *object : discard->findChildren<QObject *>()) {
            const QVariant value = object->property("text");
            if (value.isValid())
                QVERIFY2(!value.toString().contains(
                             QStringLiteral("Nothing has been sent"),
                             Qt::CaseInsensitive),
                         qPrintable(value.toString()));
        }
    }

    void narrowWidthStacksButtons()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$narrow:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene, 340, 900));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        QObject *grid = child(scene.dialog, "reportActionGrid");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("stacked").toBool());
        QCOMPARE(grid->property("columns").toInt(), 1);

        auto *content = scene.dialog->property("contentItem")
                            .value<QQuickItem *>();
        QVERIFY(content);
        QTRY_VERIFY(content->width() > 0);
        const QStringList names{ QStringLiteral("reportCancelButton"),
                                 QStringLiteral("reportBackButton"),
                                 QStringLiteral("reportSendButton") };
        qreal columnX = -1;
        for (const QString &name : names) {
            auto *button = qobject_cast<QQuickItem *>(
                child(scene.dialog, name.toUtf8().constData()));
            QVERIFY2(button, qPrintable(name));
            QVERIFY(button->isVisible());
            const QPointF topLeft = button->mapToItem(content, QPointF(0, 0));
            QVERIFY2(topLeft.x() >= -1, qPrintable(name));
            QVERIFY2(topLeft.y() >= -1, qPrintable(name));
            QVERIFY2(topLeft.x() + button->width() <= content->width() + 1,
                     qPrintable(name));
            if (columnX < 0)
                columnX = topLeft.x();
            else
                QVERIFY2(qAbs(topLeft.x() - columnX) <= 1,
                         qPrintable(name));
            QVERIFY2(button->width() > content->width() / 2,
                     qPrintable(name));
        }
    }
};

QTEST_MAIN(ReportDialogQmlTest)
#include "ReportDialogQmlTest.moc"
