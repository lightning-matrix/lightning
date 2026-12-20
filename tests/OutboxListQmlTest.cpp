#include <QtTest/QtTest>

#include <memory>
#include <utility>

#include <QFile>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "models/OutboxModel.h"

namespace {

const QString kRoom = QStringLiteral("!general:mock.local");

QVariantMap outboxRow(const QString &txn, const QString &state,
                      bool retryable = false, bool cancelable = false,
                      const QVariantMap &progress = {},
                      const QVariantMap &attachment = {},
                      bool progressRestarted = false)
{
    return {
        { QStringLiteral("roomId"), kRoom },
        { QStringLiteral("transactionId"), txn },
        { QStringLiteral("threadRoot"), QString() },
        { QStringLiteral("kind"), attachment.isEmpty()
              ? QStringLiteral("text") : QStringLiteral("attachment") },
        { QStringLiteral("preview"), QStringLiteral("hello outbox") },
        { QStringLiteral("attachment"),
          attachment.isEmpty() ? QVariant() : QVariant(attachment) },
        { QStringLiteral("state"), state },
        { QStringLiteral("progress"),
          progress.isEmpty() ? QVariant() : QVariant(progress) },
        { QStringLiteral("progressRestarted"), progressRestarted },
        { QStringLiteral("retryable"), retryable },
        { QStringLiteral("cancelable"), cancelable },
        { QStringLiteral("errorCategory"), QString() },
    };
}

class DeferredAttachmentClient final : public MockMatrixClient
{
public:
    quint64 sendAttachment(const QString &, const QString &, const QString &,
                           const QString &, const QString &, int, int, bool,
                           qint64, const QString &) override
    {
        ++sends;
        return 100;
    }

    int sends = 0;
};

const char *kAppQml = R"QML(
import QtQuick
QtObject {
    property var outbox: null
    property string mediaKeepState: "kept"
    property var shortcuts: null
    property var followUps: null
    property var stickers: null
    property var roomList: null
    property var settings: QtObject { property string clockTimeFormat: "hh:mm" }
    property var activity: ListModel {
        id: activityModel
        property int unseenCount: 0
        property string filter: "all"
        property bool reactionsVisible: true
        property string searchQuery: ""
        property bool favouritesOnly: false
        property bool unseenOnly: false
        property bool historyUnavailable: false
        property int readHorizonDays: 60
        property bool activityHasMore: false
        property bool threadPageLoading: false
        property bool threadPageFailed: false
        property int threadActivityRevision: 0
        property var keywords: []
        function releaseSeenRows() {}
        function open(id) {}
        function markAllSeen() {}
        function loadOlderActivity() {}
        function refreshThreadFollowing() {}
        function openEvent(roomId, eventId, threadRootId) {}
        function openThreadActivity(roomId, rootEventId, eventId) {}
        function threadActivity(scope) { return [] }
        function threadCoverage(scope) { return "" }
    }
}
)QML";

const char *kListWindowQml = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 640
    height: 1500
    visible: true
    OutboxList { anchors.fill: parent }
}
)QML";

const char *kPanelWindowQml = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 900
    height: 800
    visible: true
    property alias panel: panel
    ActivityCenterPanel { id: panel }
}
)QML";

} // namespace

class OutboxListQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Fixture {
        std::unique_ptr<MockMatrixClient> client;
        std::unique_ptr<OutboxModel> outbox;
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QObject> windowOwner;
        QObject *app = nullptr;
        QQuickWindow *window = nullptr;
        QStringList warnings;

        Fixture() : client(std::make_unique<MockMatrixClient>()) {}

        ~Fixture()
        {
            windowOwner.reset();
            engine.reset();
            outbox.reset();
            client.reset();
        }

        bool create(const QVariantList &rows, const QString &health,
                    const QString &mediaKeepState)
        {
            client->setOutboxRowsForTest(rows, health);
            outbox = std::make_unique<OutboxModel>();
            outbox->setClient(client.get());

            engine = std::make_unique<QQmlApplicationEngine>();
            QObject::connect(engine.get(), &QQmlEngine::warnings, engine.get(),
                             [this](const QList<QQmlError> &errors) {
                                 for (const auto &e : errors)
                                     warnings << e.toString();
                             });
            QQmlComponent appComponent(engine.get());
            appComponent.setData(QByteArray(kAppQml), QUrl());
            app = appComponent.create();
            if (!app) {
                qWarning() << appComponent.errorString();
                return false;
            }
            app->setParent(engine.get());
            app->setProperty("mediaKeepState", mediaKeepState);
            app->setProperty("outbox", QVariant::fromValue<QObject *>(outbox.get()));
            engine->rootContext()->setContextProperty("app", app);
            settle();
            return true;
        }

        bool open(const char *qml)
        {
            QQmlComponent component(engine.get());
            component.setData(QByteArray(qml), QUrl());
            if (!component.errors().isEmpty()) {
                qWarning() << component.errorString();
                return false;
            }
            windowOwner.reset(component.create());
            window = qobject_cast<QQuickWindow *>(windowOwner.get());
            if (!window) {
                qWarning() << "the fixture root is not a window";
                return false;
            }
            settle();
            return true;
        }

        static void settle()
        {
            for (int i = 0; i < 8; ++i) {
                QCoreApplication::processEvents();
                QTest::qWait(20);
            }
        }
    };

    static QQuickItem *findVisualItem(QQuickItem *item, const QString &name)
    {
        if (!item)
            return nullptr;
        if (item->objectName() == name)
            return item;
        for (QQuickItem *child : item->childItems()) {
            if (auto *found = findVisualItem(child, name))
                return found;
        }
        return nullptr;
    }

    static QQuickItem *rowAt(QQuickItem *list, int index)
    {
        if (!list)
            return nullptr;
        auto *content = list->property("contentItem").value<QQuickItem *>();
        if (!content)
            return nullptr;
        for (QQuickItem *child : content->childItems()) {
            if (child->objectName() == QLatin1String("outboxRow")
                && child->property("index").toInt() == index) {
                return child;
            }
        }
        return nullptr;
    }

    static QString stateText(QQuickItem *row)
    {
        auto *label = findVisualItem(row, QStringLiteral("outboxStateLabel"));
        return label ? label->property("text").toString() : QString();
    }

    static QQuickItem *listOf(Fixture &f)
    {
        return f.window
            ? f.window->findChild<QQuickItem *>(QStringLiteral("outboxList"))
            : nullptr;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("outbox-list-qml-test"));
    }

    void everyStateRendersItsLabel()
    {
        Fixture f;
        QVariantList rows;
        rows << outboxRow(QStringLiteral("queued"), QStringLiteral("queued"))
             << outboxRow(QStringLiteral("sending"), QStringLiteral("sending"))
             << outboxRow(QStringLiteral("uploading"), QStringLiteral("sending"),
                          false, true,
                          QVariantMap{ { QStringLiteral("current"), 3 },
                                       { QStringLiteral("total"), 4 } })
             << outboxRow(QStringLiteral("waiting"), QStringLiteral("waiting_retry"))
             << outboxRow(QStringLiteral("attention"), QStringLiteral("action_needed"))
             << outboxRow(QStringLiteral("cancelling"), QStringLiteral("cancelling"))
             << outboxRow(QStringLiteral("sent"), QStringLiteral("sent"))
             << outboxRow(QStringLiteral("unknown"), QStringLiteral("unknown"))
             << outboxRow(QStringLiteral("preparing"), QStringLiteral("preparing"));
        QVERIFY(f.create(rows, QStringLiteral("healthy"), QStringLiteral("kept")));
        QCOMPARE(f.outbox->rowCount(), int(rows.size()));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 8));

        const QStringList expected = {
            QStringLiteral("Queued (kept across restarts)"),
            QStringLiteral("Sending"),
            QStringLiteral("Uploading 75%"),
            QStringLiteral("Waiting to retry"),
            QStringLiteral("Needs attention"),
            QStringLiteral("Cancelling"),
            QStringLiteral("Sent"),
            QStringLiteral("Outcome unknown"),
            QStringLiteral("Outcome unknown"),
        };
        for (int i = 0; i < int(expected.size()); ++i) {
            QQuickItem *row = rowAt(list, i);
            QVERIFY2(row, qPrintable(QStringLiteral("row %1 not shown").arg(i)));
            QCOMPARE(stateText(row), expected.at(i));
        }
        for (const QString &warning : std::as_const(f.warnings)) {
            QVERIFY2(!warning.contains(QStringLiteral("Binding loop")),
                     qPrintable(warning));
        }
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void uploadPhasesAreDistinct()
    {
        Fixture f;
        QVariantList rows;
        rows << outboxRow(QStringLiteral("uploaded"),
                          QStringLiteral("uploaded"), false, true)
             << outboxRow(QStringLiteral("restarted"),
                          QStringLiteral("sending"), false, true,
                          QVariantMap{ { QStringLiteral("current"), 20 },
                                       { QStringLiteral("total"), 100 } },
                          {}, true)
             << outboxRow(QStringLiteral("progress"),
                          QStringLiteral("sending"), false, true,
                          QVariantMap{ { QStringLiteral("current"), 20 },
                                       { QStringLiteral("total"), 100 } })
             << outboxRow(QStringLiteral("queued-restart"),
                          QStringLiteral("queued"), false, true, {}, {}, true);
        QVERIFY(f.create(rows, QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 3));

        QCOMPARE(stateText(rowAt(list, 0)),
                 QStringLiteral("Uploaded, waiting for the server to accept "
                                "the message"));
        QCOMPARE(stateText(rowAt(list, 1)),
                 QStringLiteral("Retrying from the start"));
        QCOMPARE(stateText(rowAt(list, 2)), QStringLiteral("Uploading 20%"));
        QCOMPARE(stateText(rowAt(list, 3)), QStringLiteral("Retrying from the start"));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void waitingRetryShowsTheServerHint()
    {
        Fixture f;
        QVariantMap hint = outboxRow(QStringLiteral("retry-hint"),
                                     QStringLiteral("waiting_retry"), true);
        hint.insert(QStringLiteral("retryAfterMs"), 2500);
        QVariantList rows;
        rows << hint
             << outboxRow(QStringLiteral("retry-bare"),
                          QStringLiteral("waiting_retry"), true);
        QVERIFY(f.create(rows, QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 1));

        QCOMPARE(stateText(rowAt(list, 0)),
                 QStringLiteral("Waiting to retry (about 3 s)"));
        QCOMPARE(stateText(rowAt(list, 1)),
                 QStringLiteral("Waiting to retry"));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void aRestartNeverPresentsPreparationAsSent()
    {
        // The tray's preparation is memory-only; a rebuilt model sees only the
        // SDK queue, so an empty snapshot must stay empty rather than become a
        // sent row.
        Fixture f;
        QVERIFY(f.create(QVariantList(), QStringLiteral("healthy"), QStringLiteral("kept")));
        QCOMPARE(f.outbox->rowCount(), 0);
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QCOMPARE(list->property("count").toInt(), 0);
        QVERIFY(!rowAt(list, 0));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void attachmentQueuedInMemoryStoreIsSessionOnly()
    {
        Fixture f;
        const QVariantMap attachment{
            { QStringLiteral("mime"), QStringLiteral("image/png") },
            { QStringLiteral("size"), 1024 },
            { QStringLiteral("filename"), QStringLiteral("photo.png") },
        };
        const QVariantList rows{
            outboxRow(QStringLiteral("memory"), QStringLiteral("queued"),
                      false, true, {}, attachment)
        };
        QVERIFY(f.create(rows, QStringLiteral("healthy"),
                         QStringLiteral("notKeptNewSignIn")));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 0));
        QCOMPARE(stateText(rowAt(list, 0)),
                 QStringLiteral("Queued for this session only"));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void attachmentDurabilityRequiresCompleteRetention_data()
    {
        QTest::addColumn<QString>("retention");
        QTest::addColumn<QString>("expected");
        QTest::newRow("kept") << QStringLiteral("kept")
                             << QStringLiteral("Queued (kept across restarts)");
        QTest::newRow("encrypted-media-excluded")
            << QStringLiteral("keptExceptEncrypted")
            << QStringLiteral("Queued for this session only");
        QTest::newRow("pending-upload-excluded")
            << QStringLiteral("keptExceptEncryptedPendingUpload")
            << QStringLiteral("Queued for this session only");
    }

    void attachmentDurabilityRequiresCompleteRetention()
    {
        QFETCH(QString, retention);
        QFETCH(QString, expected);
        Fixture f;
        const QVariantList rows{
            outboxRow(QStringLiteral("file"), QStringLiteral("queued"),
                      false, true, {},
                      QVariantMap{ { QStringLiteral("mime"),
                                     QStringLiteral("image/png") },
                                   { QStringLiteral("size"), 1024 },
                                   { QStringLiteral("filename"),
                                     QStringLiteral("photo.png") } })
        };
        QVERIFY(f.create(rows, QStringLiteral("healthy"), retention));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 0));
        QCOMPARE(stateText(rowAt(list, 0)), expected);
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void anUnreadableQueueIsNeverCalledDurable()
    {
        Fixture f;
        QVariantList rows;
        rows << outboxRow(QStringLiteral("text"), QStringLiteral("queued"))
             << outboxRow(QStringLiteral("file"), QStringLiteral("queued"),
                          false, true, {},
                          QVariantMap{ { QStringLiteral("mime"),
                                         QStringLiteral("text/plain") },
                                       { QStringLiteral("size"), 12 },
                                       { QStringLiteral("filename"),
                                         QStringLiteral("note.txt") } });
        QVERIFY(f.create(rows, QStringLiteral("partial"), QStringLiteral("kept")));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 1));
        QCOMPARE(stateText(rowAt(list, 0)),
                 QStringLiteral("Queued for this session only"));
        QCOMPARE(stateText(rowAt(list, 1)),
                 QStringLiteral("Queued for this session only"));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void actionsFollowTheModelAndExplainWhenDisabled()
    {
        Fixture f;
        const QVariantList rows{
            outboxRow(QStringLiteral("retryable"),
                      QStringLiteral("waiting_retry"), true, true),
            outboxRow(QStringLiteral("blocked"),
                      QStringLiteral("waiting_retry"), false, false),
            outboxRow(QStringLiteral("done"), QStringLiteral("sent")),
        };
        QVERIFY(f.create(rows, QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kListWindowQml));
        auto *list = listOf(f);
        QVERIFY(list);
        QTRY_VERIFY(rowAt(list, 2));

        auto *retryableRow = rowAt(list, 0);
        auto *retry = findVisualItem(retryableRow, QStringLiteral("outboxRetry"));
        QVERIFY(retry && retry->isVisible() && retry->property("enabled").toBool());
        QVERIFY(findVisualItem(retryableRow, QStringLiteral("outboxOpen")));
        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QTRY_COMPARE(int(f.client->outboxRetriesForTest().size()), 1);
        QCOMPARE(f.client->outboxRetriesForTest().first().second,
                 QStringLiteral("retryable"));

        auto *blockedRow = rowAt(list, 1);
        auto *blockedRetry =
            findVisualItem(blockedRow, QStringLiteral("outboxRetry"));
        QVERIFY(blockedRetry && blockedRetry->isVisible());
        QVERIFY(!blockedRetry->property("enabled").toBool());
        QCOMPARE(blockedRetry->property("disabledReason").toString(),
                 QStringLiteral("This message cannot be retried."));
        QVERIFY(!blockedRetry->property("disabledReason").toString().isEmpty());

        auto *doneRow = rowAt(list, 2);
        auto *doneRetry = findVisualItem(doneRow, QStringLiteral("outboxRetry"));
        auto *doneCancel = findVisualItem(doneRow, QStringLiteral("outboxCancel"));
        QVERIFY(!doneRetry || !doneRetry->isVisible());
        QVERIFY(!doneCancel || !doneCancel->isVisible());
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void theUnsentFilterAppearsOnlyWhenThereIsSomethingToShow()
    {
        Fixture f;
        QVERIFY(f.create(QVariantList(), QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kPanelWindowQml));
        auto *panel = f.window->property("panel").value<QObject *>();
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openPanel"));
        Fixture::settle();
        QVERIFY(!findVisualItem(f.window->contentItem(),
                                QStringLiteral("activityFilter_unsent")));

        f.client->setOutboxRowsForTest(QVariantList(),
                                       QStringLiteral("unavailable"));
        f.outbox->refresh();
        QTRY_COMPARE(f.outbox->health(), QStringLiteral("unavailable"));
        QTRY_VERIFY(panel->property("unsentAvailable").toBool());
        QTRY_VERIFY(findVisualItem(f.window->contentItem(),
                                   QStringLiteral("activityFilter_unsent")));

        f.client->setOutboxRowsForTest(
            { outboxRow(QStringLiteral("one"), QStringLiteral("queued")) },
            QStringLiteral("healthy"));
        f.outbox->refresh();
        QTRY_COMPARE(f.outbox->rowCount(), 1);
        QVERIFY(findVisualItem(f.window->contentItem(),
                               QStringLiteral("activityFilter_unsent")));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void pickingUnsentShowsTheOutboxList_data()
    {
        QTest::addColumn<QString>("previousFilter");
        QTest::newRow("all") << QStringLiteral("all");
        QTest::newRow("threads") << QStringLiteral("threads");
        QTest::newRow("todo") << QStringLiteral("todo");
        QTest::newRow("keywords") << QStringLiteral("keywords");
    }

    void pickingUnsentShowsTheOutboxList()
    {
        QFETCH(QString, previousFilter);
        Fixture f;
        const QVariantList rows{
            outboxRow(QStringLiteral("one"), QStringLiteral("queued"))
        };
        QVERIFY(f.create(rows, QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kPanelWindowQml));
        auto *panel = f.window->property("panel").value<QObject *>();
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openPanel"));
        auto *activity = f.app->property("activity").value<QObject *>();
        QVERIFY(activity);
        QVERIFY(activity->setProperty("filter", previousFilter));
        Fixture::settle();
        QVERIFY(panel->property("unsentAvailable").toBool());
        auto *segment = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("activityFilter_unsent"));
        QVERIFY(segment);
        QVERIFY(QMetaObject::invokeMethod(segment, "clicked"));
        Fixture::settle();
        auto *outboxList = findVisualItem(f.window->contentItem(),
                                          QStringLiteral("outboxList"));
        auto *activityList = findVisualItem(f.window->contentItem(),
                                           QStringLiteral("activityList"));
        QVERIFY(outboxList);
        QVERIFY(outboxList->isVisible());
        QVERIFY(activityList);
        QVERIFY(!activityList->isVisible());
        QVERIFY(!panel->property("showingThreads").toBool());
        QVERIFY(!panel->property("showingFollowUps").toBool());
        auto *threadScope = findVisualItem(f.window->contentItem(),
                                            QStringLiteral("threadActivityScope"));
        QVERIFY(threadScope && !threadScope->isVisible());
        auto *keywordSettings = findVisualItem(f.window->contentItem(),
                                                QStringLiteral("activityOpenKeywordSettings"));
        QVERIFY(keywordSettings && !keywordSettings->isVisible());
        auto *markAll = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("activityMarkAllSeen"));
        auto *options = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("activityOptionsButton"));
        QVERIFY(markAll && !markAll->isVisible());
        QVERIFY(options && !options->isVisible());
        QTRY_VERIFY(rowAt(outboxList, 0));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void drainingUnsentReturnsToPreviousFilterWithoutReopening()
    {
        Fixture f;
        QVERIFY(f.create({ outboxRow(QStringLiteral("one"), QStringLiteral("queued")) },
                         QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kPanelWindowQml));
        auto *panel = f.window->property("panel").value<QObject *>();
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openThreads"));
        Fixture::settle();
        auto *segment = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("activityFilter_unsent"));
        QVERIFY(segment);
        QVERIFY(QMetaObject::invokeMethod(segment, "clicked"));
        auto *list = findVisualItem(f.window->contentItem(), QStringLiteral("outboxList"));
        auto *threads = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("threadActivityList"));
        QVERIFY(list && threads);
        QTRY_VERIFY(list->hasActiveFocus());

        f.client->setOutboxRowsForTest({}, QStringLiteral("healthy"));
        f.outbox->refresh();
        QTRY_VERIFY(!panel->property("unsentAvailable").toBool());
        QTRY_VERIFY(!panel->property("unsentFilter").toBool());
        QTRY_VERIFY(threads->hasActiveFocus());
        QVERIFY(!list->isVisible());

        f.client->setOutboxRowsForTest(
            { outboxRow(QStringLiteral("two"), QStringLiteral("queued")) },
            QStringLiteral("healthy"));
        f.outbox->refresh();
        QTRY_VERIFY(panel->property("unsentAvailable").toBool());
        QVERIFY(!panel->property("showingUnsent").toBool());
        QVERIFY(threads->hasActiveFocus());
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void selectedUnsentSurvivesRecoveryWithPendingRows()
    {
        Fixture f;
        QVERIFY(f.create({}, QStringLiteral("unavailable"), QStringLiteral("kept")));
        QVERIFY(f.open(kPanelWindowQml));
        auto *panel = f.window->property("panel").value<QObject *>();
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openPanel"));
        Fixture::settle();
        auto *segment = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("activityFilter_unsent"));
        QVERIFY(segment);
        QVERIFY(QMetaObject::invokeMethod(segment, "clicked"));
        auto *list = findVisualItem(f.window->contentItem(), QStringLiteral("outboxList"));
        QVERIFY(list);
        QTRY_VERIFY(list->hasActiveFocus());

        f.client->setOutboxRowsForTest(
            { outboxRow(QStringLiteral("one"), QStringLiteral("queued")) },
            QStringLiteral("healthy"));
        f.outbox->refresh();
        QTRY_COMPARE(f.outbox->rowCount(), 1);
        Fixture::settle();
        QVERIFY(panel->property("showingUnsent").toBool());
        QVERIFY(list->hasActiveFocus());
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void outboxUpdateBeforeAcceptanceKeepsOneSdkRow()
    {
        DeferredAttachmentClient client;
        client.setOutboxRowsForTest({}, QStringLiteral("healthy"));
        OutboxModel outbox;
        outbox.setClient(&client);
        QTRY_COMPARE(outbox.health(), QStringLiteral("healthy"));

        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(kRoom);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile file(dir.filePath(QStringLiteral("notes.txt")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray bytes = QByteArrayLiteral("reviewed bytes\n");
        QCOMPARE(file.write(bytes), qint64(bytes.size()));
        file.close();
        composer.addAttachment(QUrl::fromLocalFile(file.fileName()));
        auto *tray = composer.attachments();
        QCOMPARE(tray->rowCount(), 1);
        QCOMPARE(outbox.rowCount(), 0);
        const QString artifact = tray->entries().at(0).artifactPath;
        QVERIFY(QFile::exists(artifact));

        composer.send();
        QCOMPARE(client.sends, 1);
        QCOMPARE(tray->rowCount(), 1);
        QCOMPARE(tray->entries().at(0).state, QStringLiteral("dispatching"));
        const quint64 op = tray->entries().at(0).opId;
        QVERIFY(op != 0);
        const QString txn = QStringLiteral("txn-accepted");
        const QVariantList rows{
            outboxRow(txn, QStringLiteral("queued"), false, true, {},
                      QVariantMap{ { QStringLiteral("mime"), QStringLiteral("text/plain") } })
        };
        Q_EMIT client.outboxUpdated(0, 2, QStringLiteral("healthy"), rows);
        QCOMPARE(outbox.rowCount(), 1);
        QCOMPARE(tray->rowCount(), 1);
        QVERIFY(QFile::exists(artifact));

        QSignalSpy removed(tray, &QAbstractItemModel::rowsRemoved);
        QVERIFY(removed.isValid());
        Q_EMIT client.attachmentQueueFinished(op, kRoom, false, {}, true, txn);
        QCOMPARE(tray->rowCount(), 0);
        QCOMPARE(removed.size(), 1);
        QVERIFY(!QFile::exists(artifact));
        QCOMPARE(outbox.rowCount(), 1);
        const QModelIndex row = outbox.index(0, 0);
        QCOMPARE(outbox.data(row, OutboxModel::RoomIdRole).toString(), kRoom);
        QCOMPARE(outbox.data(row, OutboxModel::TransactionIdRole).toString(), txn);

        Q_EMIT client.attachmentQueueFinished(op, kRoom, true, {}, true, txn);
        Q_EMIT client.outboxUpdated(0, 3, QStringLiteral("healthy"), rows);
        QCOMPARE(tray->rowCount(), 0);
        QCOMPARE(removed.size(), 1);
        QCOMPARE(outbox.rowCount(), 1);
        QCOMPARE(client.sends, 1);
    }

    void unsentKeysNeverFocusTheHiddenActivitySearch()
    {
        Fixture f;
        QVERIFY(f.create({ outboxRow(QStringLiteral("one"), QStringLiteral("queued")) },
                         QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kPanelWindowQml));
        auto *panel = f.window->property("panel").value<QObject *>();
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openPanel"));
        auto *activity = f.app->property("activity").value<QObject *>();
        QVERIFY(activity);
        QVERIFY(activity->setProperty("searchQuery", QStringLiteral("existing search")));
        Fixture::settle();
        auto *segment = findVisualItem(f.window->contentItem(),
                                       QStringLiteral("activityFilter_unsent"));
        QVERIFY(segment);
        QVERIFY(QMetaObject::invokeMethod(segment, "clicked"));
        auto *list = findVisualItem(f.window->contentItem(), QStringLiteral("outboxList"));
        QVERIFY(list);
        QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(f.window, Qt::Key_F, Qt::ControlModifier);
        QTest::keyClick(f.window, Qt::Key_X);
        QVERIFY(list->hasActiveFocus());
        QCOMPARE(activity->property("searchQuery").toString(), QStringLiteral("existing search"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!panel->property("visible").toBool());
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }

    void sentRowsStayOutOfActivityUnsentWhileUnknownStaysVisible()
    {
        Fixture f;
        QVERIFY(f.create({ outboxRow(QStringLiteral("done"), QStringLiteral("sent")) },
                         QStringLiteral("healthy"), QStringLiteral("kept")));
        QVERIFY(f.open(kPanelWindowQml));
        auto *panel = f.window->property("panel").value<QObject *>();
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openPanel"));
        Fixture::settle();
        QCOMPARE(f.outbox->rowCount(), 1);
        QVERIFY(!panel->property("unsentAvailable").toBool());
        QVERIFY(!findVisualItem(f.window->contentItem(),
                                QStringLiteral("activityFilter_unsent")));

        f.client->setOutboxRowsForTest(
            { outboxRow(QStringLiteral("done"), QStringLiteral("sent")),
              outboxRow(QStringLiteral("uncertain"), QStringLiteral("unknown")) },
            QStringLiteral("healthy"));
        f.outbox->refresh();
        QTRY_VERIFY(panel->property("unsentAvailable").toBool());
        QQuickItem *segment = nullptr;
        QTRY_VERIFY((segment = findVisualItem(f.window->contentItem(),
                                              QStringLiteral("activityFilter_unsent")))
                    != nullptr);
        QVERIFY(QMetaObject::invokeMethod(segment, "clicked"));
        Fixture::settle();
        auto *list = findVisualItem(f.window->contentItem(),
                                    QStringLiteral("outboxList"));
        QVERIFY(list);
        QCOMPARE(list->property("count").toInt(), 1);
        QTRY_VERIFY(rowAt(list, 0));
        QCOMPARE(stateText(rowAt(list, 0)), QStringLiteral("Outcome unknown"));
        QVERIFY(!rowAt(list, 1));
        QVERIFY2(f.warnings.isEmpty(), qPrintable(f.warnings.join('\n')));
    }
};

QTEST_MAIN(OutboxListQmlTest)
#include "OutboxListQmlTest.moc"
