#include "app/DocumentController.h"
#include "matrix/MockMatrixClient.h"

#include <QByteArray>
#include <QSignalSpy>
#include <QtTest>

namespace {

const QString kRoom = QStringLiteral("!room:example.org");
const QString kRoot = QStringLiteral("$root:example.org");

QString change(const QByteArray &bytes)
{
    return QString::fromLatin1(bytes.toBase64());
}

class FakeDocumentClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsProductEvents() const override { return true; }

    quint64 createDocument(const QString &roomId, const QString &docUuid,
                           const QString &title, const QString &actorNonce,
                           const QString &initChange,
                           quint64 viewGeneration) override
    {
        Q_UNUSED(viewGeneration);
        ++createCalls;
        lastRoom = roomId;
        lastDocUuid = docUuid;
        lastTitle = title;
        createNonce = actorNonce;
        lastInit = initChange;
        createOp = nextOp++;
        return createOp;
    }

    quint64 sendDocumentChanges(const QString &roomId,
                                const QString &documentEventId,
                                const QString &docUuid,
                                const QString &actorNonce,
                                const QStringList &changes,
                                quint64 viewGeneration) override
    {
        Q_UNUSED(docUuid);
        Q_UNUSED(viewGeneration);
        ++sendCalls;
        lastRoom = roomId;
        lastRoot = documentEventId;
        lastActor = actorNonce;
        batches.append(changes);
        if (failNextSend) {
            failNextSend = false;
            return 0;
        }
        sendOp = nextOp++;
        return sendOp;
    }

    void finish(quint64 op, MatrixClient::ProductEventKind kind, bool ok,
                bool shared, const QString &stage,
                const QString &eventId = QString(),
                const QString &category = QString())
    {
        Q_EMIT productEventFinished(op, int(kind), lastRoom, lastDocUuid,
                                    QString(), 0, ok, shared, stage, eventId,
                                    category);
    }

    int createCalls = 0;
    int sendCalls = 0;
    quint64 nextOp = 1;
    quint64 createOp = 0;
    quint64 sendOp = 0;
    QString lastRoom;
    QString lastDocUuid;
    QString lastTitle;
    QString createNonce;
    QString lastActor;
    QString lastInit;
    QString lastRoot;
    QList<QStringList> batches;
    bool failNextSend = false;
};

} // namespace

class DocumentControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rootGatesEditsUntilServerEventId()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);

        QVERIFY(controller.createDocument(kRoom, QStringLiteral("Notes"),
                                          change("init")));
        QCOMPARE(client.createCalls, 1);
        QCOMPARE(controller.status(), QStringLiteral("creating"));
        QVERIFY(!controller.canEdit());
        QVERIFY(!controller.documentId().isEmpty());
        QVERIFY(client.lastTitle == QStringLiteral("Notes"));

        const QString edit = change("change");
        QVERIFY(!controller.appendEdits({ edit }));
        QCOMPARE(client.sendCalls, 0);
        QVERIFY(controller.error() == QStringLiteral("no_root"));

        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, false, QStringLiteral("queued"));
        QVERIFY(!controller.canEdit());
        QCOMPARE(controller.status(), QStringLiteral("creating"));

        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);
        QVERIFY(controller.canEdit());
        QCOMPARE(controller.documentId(), kRoot);
        QCOMPARE(controller.status(), QStringLiteral("shared"));
        QCOMPARE(client.createNonce.size(), 32);

        QVERIFY(controller.appendEdits({ edit }));
        QTRY_COMPARE_WITH_TIMEOUT(client.sendCalls, 1, 2000);
        QCOMPARE(client.lastRoot, kRoot);
        QCOMPARE(client.lastActor, client.createNonce);
        QCOMPARE(client.batches.size(), 1);
        QCOMPARE(client.batches.first(), QStringList{ edit });
    }

    void queuedIsSavedLocallyAndSentIsShared()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);
        QVERIFY(controller.appendEdits({ change("one") }));
        QTRY_COMPARE_WITH_TIMEOUT(client.sendCalls, 1, 2000);

        client.finish(client.sendOp,
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      false, QStringLiteral("queued"));
        QCOMPARE(controller.status(), QStringLiteral("saved_locally"));

        client.finish(client.sendOp,
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      false, QStringLiteral("retry"));
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        client.finish(client.sendOp,
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      true, QStringLiteral("sent"),
                      QStringLiteral("$change:example.org"));
        QCOMPARE(controller.status(), QStringLiteral("shared"));

        client.finish(client.sendOp,
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      true, QStringLiteral("sent"),
                      QStringLiteral("$change:example.org"));
        QCOMPARE(client.sendCalls, 1);
        QCOMPARE(controller.status(), QStringLiteral("shared"));
    }

    void queueWriteFailureLeavesEditsUnsavedAndDoesNotRequeue()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);

        client.failNextSend = true;
        QVERIFY(controller.appendEdits({ change("one") }));
        QTRY_COMPARE_WITH_TIMEOUT(client.sendCalls, 1, 2000);
        QCOMPARE(controller.status(), QStringLiteral("failed"));

        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);
        QCOMPARE(client.sendCalls, 1);
        QCOMPARE(controller.status(), QStringLiteral("failed"));
    }

    void splitBatchesHonoursEventLimits()
    {
        QVector<QStringList> batches;
        QStringList nine;
        for (int i = 0; i < 9; ++i)
            nine.append(change("abcd"));
        QVERIFY(DocumentController::splitBatches(nine, &batches));
        QCOMPARE(batches.size(), 2);
        QCOMPARE(batches.at(0).size(), 8);
        QCOMPARE(batches.at(1).size(), 1);

        QStringList oversized;
        oversized.append(change(QByteArray(32 * 1024 + 1, 'x')));
        QVERIFY(!DocumentController::splitBatches(oversized, &batches));

        QStringList twoLarge;
        twoLarge.append(change(QByteArray(20 * 1024, 'a')));
        twoLarge.append(change(QByteArray(20 * 1024, 'b')));
        QVERIFY(DocumentController::splitBatches(twoLarge, &batches));
        QCOMPARE(batches.size(), 2);
    }
};

QTEST_GUILESS_MAIN(DocumentControllerTest)
#include "DocumentControllerTest.moc"
