#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RustSdkMatrixClient.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {

const QString kRoom = QStringLiteral("!docs:localhost");
const QString kOtherRoom = QStringLiteral("!other:localhost");
const QString kDocument = QStringLiteral("$document:localhost");
const QString kOtherDocument = QStringLiteral("$otherdoc:localhost");
const QString kSession = QStringLiteral("$session:localhost");
const QString kOtherSession = QStringLiteral("$othersession:localhost");
const QString kHex32 = QStringLiteral("0123456789abcdef0123456789abcdef");

QJsonObject productResult(quint64 opId, bool ok, const QString &stage,
                          bool shared = false,
                          const QString &eventId = QString(),
                          const QString &category = QString(),
                          bool terminal = true)
{
    QJsonObject event{
        { QStringLiteral("type"), QStringLiteral("product_event_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), kRoom },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("stage"), stage },
        { QStringLiteral("shared"), shared },
    };
    if (!terminal)
        event.insert(QStringLiteral("terminal"), false);
    if (!eventId.isEmpty())
        event.insert(QStringLiteral("event_id"), eventId);
    if (!category.isEmpty())
        event.insert(QStringLiteral("category"), category);
    return event;
}

QJsonObject productIncoming(const QString &kind, const QString &roomId,
                            const QString &documentId,
                            const QString &sessionId,
                            quint64 viewGeneration,
                            const QString &eventId = QStringLiteral("$event:localhost"))
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("product_event") },
        { QStringLiteral("kind"), kind },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("document_id"), documentId },
        { QStringLiteral("session_id"), sessionId },
        { QStringLiteral("view_generation"),
          static_cast<double>(viewGeneration) },
        { QStringLiteral("event_id"), eventId },
        { QStringLiteral("sender"), QStringLiteral("@alice:localhost") },
        { QStringLiteral("content"), QJsonObject{
              { QStringLiteral("v"), 1 },
              { QStringLiteral("title"), QStringLiteral("Notes") },
          } },
    };
}

} // namespace

class ProductEventBridgeTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;

    void deliver(RustSdkMatrixClient &client, const QJsonObject &event)
    {
        const QByteArray raw =
            QJsonDocument(event).toJson(QJsonDocument::Compact);
        client.drainEventsForTest({ raw });
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_DATA_HOME", m_home.path().toUtf8() + "/data");
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8() + "/config");
        qputenv("HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("product-event-bridge-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void roomBackgroundAbsentReachesItsOwnSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.drainEventsForTest({});
        QSignalSpy absent(&client, &RustSdkMatrixClient::roomBackgroundAbsent);

        deliver(client, QJsonObject{
            { QStringLiteral("type"), QStringLiteral("room_background") },
            { QStringLiteral("op_id"), 9.0 },
            { QStringLiteral("room_id"), kRoom },
            { QStringLiteral("content"), QJsonObject{} },
            { QStringLiteral("can_set"), true },
            { QStringLiteral("unsupported_version"), false },
            { QStringLiteral("absent"), true },
        });
        QCOMPARE(absent.count(), 1);
        QCOMPARE(absent.at(0).at(0).toULongLong(), 9ull);
        QCOMPARE(absent.at(0).at(1).toString(), kRoom);
        QCOMPARE(absent.at(0).at(2).toBool(), true);
    }

    void synchronousRefusalIsQueuedOnceAndLateResultIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.drainEventsForTest({});
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);

        const quint64 op = client.createDocument(
            kRoom, kHex32, QStringLiteral("Notes"), kHex32,
            QStringLiteral("AAAA"), 7);
        QVERIFY(op != 0);
        QCOMPARE(finished.count(), 0);
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), op);
        QCOMPARE(finished.at(0).at(1).toInt(),
                 int(MatrixClient::ProductEventKind::Document));
        QCOMPARE(finished.at(0).at(2).toString(), kRoom);
        QCOMPARE(finished.at(0).at(6).toBool(), false);
        QCOMPARE(finished.at(0).at(7).toBool(), false);
        QCOMPARE(finished.at(0).at(8).toString(), QStringLiteral("refused"));

        deliver(client, productResult(op, true, QStringLiteral("queued")));
        QTest::qWait(10);
        QCOMPARE(finished.count(), 1);
    }

    void retiredLifecycleDropsQueuedProductRefusal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.drainEventsForTest({});
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);

        QVERIFY(client.createDocument(
                    kRoom, kHex32, QStringLiteral("Notes"), kHex32,
                    QStringLiteral("AAAA"), 7) != 0);
        QCOMPARE(finished.count(), 0);
        client.retireOperationsForTest();
        client.invalidateLifecycleForTest();
        QTest::qWait(20);
        QCOMPARE(finished.count(), 0);
    }

    void genericRoomsOutcomeCompletesProductRequestOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     550, int(MatrixClient::ProductEventKind::DocumentChange),
                     kRoom, kDocument, QString(), 6),
                 550ull);
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);
        const QJsonObject panic{
            { QStringLiteral("type"), QStringLiteral("op_outcome") },
            { QStringLiteral("op_id"), 550.0 },
            { QStringLiteral("family"), QStringLiteral("rooms") },
            { QStringLiteral("outcome"), QStringLiteral("panicked") },
            { QStringLiteral("category"), QStringLiteral("internal") },
        };

        deliver(client, panic);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 550ull);
        QCOMPARE(finished.at(0).at(1).toInt(),
                 int(MatrixClient::ProductEventKind::DocumentChange));
        QCOMPARE(finished.at(0).at(3).toString(), kDocument);
        QCOMPARE(finished.at(0).at(5).toULongLong(), 6ull);
        QCOMPARE(finished.at(0).at(6).toBool(), false);
        QCOMPARE(finished.at(0).at(8).toString(), QStringLiteral("panicked"));
        QCOMPARE(finished.at(0).at(10).toString(), QStringLiteral("internal"));

        deliver(client, panic);
        deliver(client, productResult(550, true, QStringLiteral("queued")));
        QCOMPARE(finished.count(), 1);
    }

    void duplicateTerminalDeliversOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     500, int(MatrixClient::ProductEventKind::DocumentChange),
                     kRoom, kDocument, QString(), 4),
                 500ull);
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);

        deliver(client, productResult(500, true, QStringLiteral("queued")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 500ull);
        QCOMPARE(finished.at(0).at(3).toString(), kDocument);
        QCOMPARE(finished.at(0).at(5).toULongLong(), 4ull);
        QCOMPARE(finished.at(0).at(6).toBool(), true);
        QCOMPARE(finished.at(0).at(7).toBool(), false);
        QCOMPARE(finished.at(0).at(8).toString(), QStringLiteral("queued"));

        deliver(client, productResult(500, true, QStringLiteral("queued")));
        deliver(client, productResult(500, false, QStringLiteral("failed"),
                                      false, QString(), QStringLiteral("network")));
        QCOMPARE(finished.count(), 1);
    }

    void nonTerminalQueuedDoesNotSettleUntilSent()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     560, int(MatrixClient::ProductEventKind::DocumentChange),
                     kRoom, kDocument, QString(), 8),
                 560ull);
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);

        deliver(client, productResult(560, true, QStringLiteral("queued"),
                                      false, QString(), QString(), false));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 560ull);
        QCOMPARE(finished.at(0).at(6).toBool(), true);
        QCOMPARE(finished.at(0).at(7).toBool(), false);
        QCOMPARE(finished.at(0).at(8).toString(), QStringLiteral("queued"));
        QCOMPARE(finished.at(0).at(9).toString(), QString());

        deliver(client, productResult(560, true, QStringLiteral("sent"), true,
                                      QStringLiteral("$sent:localhost")));
        QCOMPARE(finished.count(), 2);
        QCOMPARE(finished.at(1).at(0).toULongLong(), 560ull);
        QCOMPARE(finished.at(1).at(7).toBool(), true);
        QCOMPARE(finished.at(1).at(8).toString(), QStringLiteral("sent"));
        QCOMPARE(finished.at(1).at(9).toString(),
                 QStringLiteral("$sent:localhost"));

        deliver(client, productResult(560, true, QStringLiteral("sent"), true,
                                      QStringLiteral("$sent:localhost")));
        QCOMPARE(finished.count(), 2);
    }

    void lateGenerationAfterRetirementIsDiscarded()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     510, int(MatrixClient::ProductEventKind::DocumentVersion),
                     kRoom, kDocument, QString(), 2),
                 510ull);
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);
        client.retireOperationsForTest();
        deliver(client, productResult(510, true, QStringLiteral("queued")));
        QCOMPARE(finished.count(), 0);
    }

    void resultUsesTheOriginatingRequestIdentity()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     520, int(MatrixClient::ProductEventKind::DocumentChange),
                     kRoom, kDocument, QString(), 3),
                 520ull);
        QCOMPARE(client.admitProductOperationForTest(
                     521, int(MatrixClient::ProductEventKind::Playback),
                     kOtherRoom, QString(), kSession, 4),
                 521ull);
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);

        deliver(client, productResult(520, true, QStringLiteral("queued")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 520ull);
        QCOMPARE(finished.at(0).at(2).toString(), kRoom);
        QCOMPARE(finished.at(0).at(3).toString(), kDocument);
        QCOMPARE(finished.at(0).at(4).toString(), QString());
        QCOMPARE(finished.at(0).at(5).toULongLong(), 3ull);

        deliver(client, productResult(521, true, QStringLiteral("published"),
                                      true, QStringLiteral("$session-event")));
        QCOMPARE(finished.count(), 2);
        QCOMPARE(finished.at(1).at(0).toULongLong(), 521ull);
        QCOMPARE(finished.at(1).at(2).toString(), kOtherRoom);
        QCOMPARE(finished.at(1).at(4).toString(), kSession);
        QCOMPARE(finished.at(1).at(7).toBool(), true);
        QCOMPARE(finished.at(1).at(9).toString(),
                 QStringLiteral("$session-event"));

        deliver(client, productResult(522, true, QStringLiteral("queued")));
        QCOMPARE(finished.count(), 2);
    }

    void indeterminateAcceptsOneLateTerminal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     530, int(MatrixClient::ProductEventKind::Playback),
                     kRoom, QString(), kSession, 8),
                 530ull);
        QSignalSpy finished(&client, &MatrixClient::productEventFinished);

        deliver(client, productResult(530, false, QStringLiteral("indeterminate"),
                                      false, QString(), QStringLiteral("timeout")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(6).toBool(), false);
        QCOMPARE(finished.at(0).at(8).toString(),
                 QStringLiteral("indeterminate"));
        deliver(client, productResult(530, false, QStringLiteral("indeterminate"),
                                      false, QString(), QStringLiteral("timeout")));
        QCOMPARE(finished.count(), 1);

        deliver(client, productResult(530, true, QStringLiteral("published"),
                                      true, QStringLiteral("$control")));
        QCOMPARE(finished.count(), 2);
        QCOMPARE(finished.at(1).at(6).toBool(), true);
        QCOMPARE(finished.at(1).at(7).toBool(), true);
        deliver(client, productResult(530, false, QStringLiteral("failed")));
        QCOMPARE(finished.count(), 2);
    }

    void subscriptionFiltersByViewAndTarget()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy received(&client, &MatrixClient::productEventReceived);

        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kDocument, QString(), 0));
        QCOMPARE(received.count(), 0);

        const quint64 view =
            client.subscribeProductEvents(kRoom, kDocument, kSession);
        QVERIFY(view != 0);

        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kDocument, QString(), view));
        QCOMPARE(received.count(), 1);
        QCOMPARE(received.at(0).at(0).toInt(),
                 int(MatrixClient::ProductEventKind::DocumentChange));
        QCOMPARE(received.at(0).at(1).toString(), kRoom);
        QCOMPARE(received.at(0).at(2).toString(), kDocument);
        QCOMPARE(received.at(0).at(7).toULongLong(), view);

        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kOtherRoom, kDocument, QString(), view));
        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kOtherDocument, QString(), view));
        QCOMPARE(received.count(), 1);

        deliver(client, productIncoming(QStringLiteral("org.lightning.playback"),
                                        kRoom, QString(), kOtherSession, view));
        QCOMPARE(received.count(), 1);
        deliver(client, productIncoming(QStringLiteral("org.lightning.playback"),
                                        kRoom, QString(), kSession, view));
        QCOMPARE(received.count(), 2);

        client.unsubscribeProductEvents(view);
        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kDocument, QString(), view));
        QCOMPARE(received.count(), 2);
    }

    void reopenedViewRejectsOldIncomingGeneration()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy received(&client, &MatrixClient::productEventReceived);

        const quint64 oldView =
            client.subscribeProductEvents(kRoom, kDocument, kSession);
        QVERIFY(oldView != 0);
        client.unsubscribeProductEvents(oldView);
        const quint64 newView =
            client.subscribeProductEvents(kRoom, kDocument, kSession);
        QVERIFY(newView != 0);
        QVERIFY(newView != oldView);

        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kDocument, QString(), oldView));
        QCOMPARE(received.count(), 0);
        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kDocument, QString(), newView));
        QCOMPARE(received.count(), 1);
        QCOMPARE(received.at(0).at(7).toULongLong(), newView);
    }

    void retirementClearsTheProductView()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitProductOperationForTest(
                     540, int(MatrixClient::ProductEventKind::DocumentChange),
                     kRoom, kDocument, QString(), 1),
                 540ull);
        QSignalSpy received(&client, &MatrixClient::productEventReceived);
        const quint64 view =
            client.subscribeProductEvents(kRoom, kDocument, kSession);
        QVERIFY(view != 0);
        client.retireOperationsForTest();
        deliver(client, productIncoming(QStringLiteral("org.lightning.document.change"),
                                        kRoom, kDocument, QString(), view));
        QCOMPARE(received.count(), 0);
    }

    void mockReportsUnsupportedCapability()
    {
        MockMatrixClient client;
        QVERIFY(!client.supportsProductEvents());
        QCOMPARE(client.createDocument(kRoom, kHex32, QStringLiteral("Notes"),
                                       kHex32, QStringLiteral("AAAA"), 1),
                 0ull);
        QCOMPARE(client.subscribeProductEvents(kRoom, kDocument, kSession), 0ull);
    }
};

QTEST_MAIN(ProductEventBridgeTest)
#include "ProductEventBridgeTest.moc"
