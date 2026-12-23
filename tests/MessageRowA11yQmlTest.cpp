// The accessible message reading surface (JOB-P-074): a message row must
// expose one predictable screen-reader reading — author, time, content,
// status, edited state — without duplicating the content inside it, and the
// keyboard selection must announce that reading.
#include <QtTest/QtTest>
#include <QGuiApplication>

#include <QAccessible>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/TimelineModel.h"

namespace {
constexpr int kSignalTimeoutMs = 5000;

QStringList s_announcements;

void captureAnnouncement(QAccessibleEvent *event)
{
    if (event->type() == QAccessible::Announcement)
        s_announcements.append(
            static_cast<QAccessibleAnnouncementEvent *>(event)->message());
}

class StubTimelineView : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString keyboardSelectedEventId MEMBER eventId NOTIFY
               eventIdChanged)
public:
    explicit StubTimelineView(QObject *parent = nullptr) : QObject(parent) {}
    QString eventId;
signals:
    void eventIdChanged();
};

QVariantMap baseFixture()
{
    QVariantMap f;
    f.insert(QStringLiteral("isVirtual"), false);
    f.insert(QStringLiteral("isStateActivity"), false);
    f.insert(QStringLiteral("isCallEvent"), false);
    f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
    f.insert(QStringLiteral("showSenderIdentity"), true);
    f.insert(QStringLiteral("eventId"), QStringLiteral("$convo"));
    f.insert(QStringLiteral("itemId"), QStringLiteral("convo-item"));
    f.insert(QStringLiteral("sender"), QStringLiteral("@a:mock.local"));
    f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Alice"));
    f.insert(QStringLiteral("senderInitials"), QStringLiteral("A"));
    f.insert(QStringLiteral("body"), QStringLiteral("ok"));
    f.insert(QStringLiteral("eventType"), 0);
    f.insert(QStringLiteral("status"), 0);
    f.insert(QStringLiteral("isOwn"), false);
    f.insert(QStringLiteral("timestamp"),
             QDateTime(QDate(2026, 3, 29), QTime(14, 32), QTimeZone::UTC));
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
    f.insert(QStringLiteral("threadRootId"), QString{});
    f.insert(QStringLiteral("mentionsMe"), false);
    f.insert(QStringLiteral("mentionsRoom"), false);
    f.insert(QStringLiteral("isLocalEcho"), false);
    f.insert(QStringLiteral("readReceipts"), QVariantList{});
    f.insert(QStringLiteral("readReceiptsTotal"), 0);
    f.insert(QStringLiteral("sentReceipt"), false);
    return f;
}

QAccessibleInterface *accessibleOf(QObject *object)
{
    return QAccessible::queryAccessibleInterface(
        qobject_cast<QQuickItem *>(object));
}
}

class MessageRowA11yQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

    struct Row {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        QQuickItem *root = nullptr;
    };

    static bool login(AppController &controller)
    {
        QSignalSpy loggedIn(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return loggedIn.wait(kSignalTimeoutMs);
    }

    // Builds the real delegate against the fixture, as the timeline's rows
    // are built: `app` and `model` in scope.
    bool buildRow(AppController &controller, const QVariantMap &fixture,
                  Row &out)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                      &controller);
        out.engine->rootContext()->setContextProperty(
            QStringLiteral("model"), fixture);
        QSignalSpy created(out.engine.get(),
                           &QQmlApplicationEngine::objectCreated);
        out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("MessageDelegate"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            return false;
        out.root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        if (!out.root)
            return false;
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(640, 200);
        out.root->setParentItem(out.window->contentItem());
        out.root->setWidth(600);
        out.window->show();
        for (int i = 0; i < 6; ++i)
            QCoreApplication::processEvents();
        return true;
    }

    static QString rowName(const Row &row)
    {
        QAccessibleInterface *iface = accessibleOf(row.root);
        return iface ? iface->text(QAccessible::Name) : QString();
    }

    static QAccessible::Role rowRole(const Row &row)
    {
        QAccessibleInterface *iface = accessibleOf(row.root);
        return iface ? iface->role() : QAccessible::NoRole;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QAccessible::setActive(true);
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("message-row-a11y-test"));
    }

    void cleanupTestCase()
    {
        QAccessible::setActive(false);
    }

    void init()
    {
        QSettings().clear();
    }

    void theRowReadsAuthorTimeContentStatusInOrder()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2); // 24h: "HH:mm"
        QVariantMap f = baseFixture();
        const QString body =
            QStringLiteral("Legal review at noon, see the brief");
        f.insert(QStringLiteral("body"), body);
        f.insert(QStringLiteral("edited"), true);
        Row row;
        QVERIFY(buildRow(*controller, f, row));
        QAccessibleInterface *iface = accessibleOf(row.root);
        QVERIFY(iface);
        QCOMPARE(rowRole(row), QAccessible::ListItem);
        const QString name = rowName(row);
        QVERIFY2(name.startsWith(QStringLiteral("Alice")),
                 qPrintable(QStringLiteral("row name must start with the "
                                           "author: %1").arg(name)));
        QCOMPARE(controller->settings()->clockTimeFormat(),
                 QStringLiteral("HH:mm"));
        const QString time = f.value(QStringLiteral("timestamp"))
                                 .toDateTime().toLocalTime()
                                 .toString(QStringLiteral("HH:mm"));
        QVERIFY2(name.contains(time),
                 qPrintable(QStringLiteral("row name must carry the time: %1")
                                .arg(name)));
        const qsizetype authorAt = name.indexOf(QStringLiteral("Alice"));
        const qsizetype timeAt = name.indexOf(time);
        const qsizetype bodyAt = name.indexOf(body);
        QVERIFY2(authorAt >= 0 && timeAt > authorAt && bodyAt > timeAt,
                 qPrintable(QStringLiteral("reading order must be author, "
                                           "time, content: %1").arg(name)));
        QVERIFY2(name.contains(QStringLiteral("(edited)")),
                 qPrintable(QStringLiteral("an edited row must say so: %1")
                                .arg(name)));
        QVERIFY2(name.indexOf(body) == name.lastIndexOf(body),
                 qPrintable(QStringLiteral("the body must be read once, not "
                                           "twice: %1").arg(name)));
    }

    void aMediaRowNamesTheKindAndTheFileNotAnEmptyBody()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2);
        QVariantMap f = baseFixture();
        f.insert(QStringLiteral("body"), QString{});
        f.insert(QStringLiteral("isImage"), true);
        f.insert(QStringLiteral("mediaFilename"),
                 QStringLiteral("plan.png"));
        f.insert(QStringLiteral("mediaWidth"), 640);
        f.insert(QStringLiteral("mediaHeight"), 480);
        Row row;
        QVERIFY(buildRow(*controller, f, row));
        const QString name = rowName(row);
        QVERIFY2(name.contains(QStringLiteral("Image")),
                 qPrintable(name));
        QVERIFY2(name.contains(QStringLiteral("plan.png")),
                 qPrintable(name));

        // Without a separate filename the body is the file name.
        f.insert(QStringLiteral("mediaFilename"), QString{});
        f.insert(QStringLiteral("body"), QStringLiteral("pasted.png"));
        Row bodyOnly;
        QVERIFY(buildRow(*controller, f, bodyOnly));
        const QString spoken = rowName(bodyOnly);
        QVERIFY2(spoken.contains(QStringLiteral("pasted.png")),
                 qPrintable(spoken));
    }

    void aFailedOwnMessageSaysSo()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2);
        QVariantMap f = baseFixture();
        f.insert(QStringLiteral("isOwn"), true);
        f.insert(QStringLiteral("status"), 2);
        Row row;
        QVERIFY(buildRow(*controller, f, row));
        const QString name = rowName(row);
        QVERIFY2(name.contains(QStringLiteral("not sent")),
                 qPrintable(QStringLiteral("a failed send must be named: %1")
                                .arg(name)));
    }

    void aSendingOwnMessageSaysSo()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2);
        QVariantMap f = baseFixture();
        f.insert(QStringLiteral("isOwn"), true);
        f.insert(QStringLiteral("status"), 1);
        Row row;
        QVERIFY(buildRow(*controller, f, row));
        const QString name = rowName(row);
        QVERIFY2(name.contains(QStringLiteral("sending")),
                 qPrintable(name));
    }

    void aCoveredSpoilerIsNotSpoken()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2);
        auto *mock = controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        controller->setCurrentRoomId(room);
        TimelineEvent event;
        event.eventId = QStringLiteral("$spoiler-a11y:mock.local");
        event.itemId = QStringLiteral("uid-spoiler-a11y");
        event.roomId = room;
        event.sender = QStringLiteral("@a:mock.local");
        event.senderDisplayName = QStringLiteral("Alice");
        event.body = QStringLiteral("secret plan");
        event.formattedBody =
            QStringLiteral("<span data-mx-spoiler>secret plan</span>");
        event.timestamp = QDateTime::currentDateTimeUtc().addSecs(-60);
        event.type = TimelineEvent::TextMessage;
        event.status = TimelineEvent::Sent;
        mock->resetTimelineForTest(room, { event }, 0);
        QTRY_VERIFY_WITH_TIMEOUT(
            !controller->timeline()->copyTextForEvent(event.eventId).isEmpty(),
            kSignalTimeoutMs);

        QVariantMap f = baseFixture();
        f.insert(QStringLiteral("eventId"), event.eventId);
        f.insert(QStringLiteral("body"), event.body);
        f.insert(QStringLiteral("formattedBody"), event.formattedBody);
        Row row;
        QVERIFY(buildRow(*controller, f, row));
        const QString covered = rowName(row);
        QVERIFY2(!covered.contains(QStringLiteral("secret plan")),
                 qPrintable(QStringLiteral("a covered spoiler was spoken: %1")
                                .arg(covered)));
        QVERIFY2(covered.contains(QStringLiteral("hidden spoiler")),
                 qPrintable(covered));

        controller->timeline()->toggleSpoilers(event.eventId);
        Row revealed;
        QVERIFY(buildRow(*controller, f, revealed));
        QVERIFY2(rowName(revealed).contains(QStringLiteral("secret plan")),
                 qPrintable(rowName(revealed)));
    }

    void aVirtualRowExposesNoName()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2);
        QVariantMap f = baseFixture();
        f.insert(QStringLiteral("isVirtual"), true);
        Row row;
        QVERIFY(buildRow(*controller, f, row));
        // Qt answers Client for an Item that merely carries the attached
        // object; what must not exist is a reading.
        QVERIFY(rowName(row).isEmpty());
    }

    void keyboardSelectionAnnouncesTheRowName()
    {
        auto controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QVERIFY(login(*controller));
        controller->settings()->setClockFormat(2);
        QVariantMap f = baseFixture();
        const QString body = QStringLiteral("announce me");
        f.insert(QStringLiteral("body"), body);
        Row row;
        QVERIFY(buildRow(*controller, f, row));

        StubTimelineView stub;
        row.root->setProperty("timelineView", QVariant::fromValue(&stub));
        QCOMPARE(row.root->property("keyboardSelected").toBool(), false);

        s_announcements.clear();
        const auto previous = QAccessible::installUpdateHandler(captureAnnouncement);
        const auto restore = qScopeGuard([previous] {
            QAccessible::installUpdateHandler(previous);
        });

        stub.eventId = QStringLiteral("$convo");
        Q_EMIT stub.eventIdChanged();
        QCOMPARE(row.root->property("keyboardSelected").toBool(), true);
        QTRY_VERIFY_WITH_TIMEOUT(!s_announcements.isEmpty(), 3000);
        QVERIFY2(s_announcements.size() == 1,
                 qPrintable(QString::number(s_announcements.size())));
        QVERIFY2(s_announcements.first().contains(QStringLiteral("Alice"))
                     && s_announcements.first().contains(body),
                 qPrintable(s_announcements.first()));
    }
};

QTEST_MAIN(MessageRowA11yQmlTest)
#include "MessageRowA11yQmlTest.moc"
