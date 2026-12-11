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
        sendOps.append(sendOp);
        return sendOp;
    }

    void finish(quint64 op, MatrixClient::ProductEventKind kind, bool ok,
                bool shared, const QString &stage,
                const QString &eventId = QString(),
                const QString &category = QString(),
                const QString &documentIdOverride = QString())
    {
        const QString echoed =
            !documentIdOverride.isEmpty()
                ? documentIdOverride
                : kind == MatrixClient::ProductEventKind::Document
                      ? lastDocUuid
                      : lastRoot.isEmpty() ? lastDocUuid : lastRoot;
        Q_EMIT productEventFinished(op, int(kind), lastRoom, echoed,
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
    QList<quint64> sendOps;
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
        QVERIFY(!client.lastDocUuid.isEmpty());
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

    void bufferedEditsReadSavingAndSentDoesNotReportSharedWhileBuffered()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);
        QCOMPARE(controller.status(), QStringLiteral("shared"));

        QVERIFY(controller.appendEdits({ change("one") }));
        QCOMPARE(controller.status(), QStringLiteral("saving"));
        QCOMPARE(controller.pendingBatches(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(client.sendCalls, 1, 2000);
        const quint64 firstOp = client.sendOps.at(0);
        QCOMPARE(controller.pendingBatches(), 1);

        QVERIFY(controller.appendEdits({ change("two") }));
        QCOMPARE(controller.status(), QStringLiteral("saving"));
        QCOMPARE(controller.pendingBatches(), 2);

        client.finish(firstOp, MatrixClient::ProductEventKind::DocumentChange,
                      true, true, QStringLiteral("sent"),
                      QStringLiteral("$one:example.org"));
        QCOMPARE(controller.status(), QStringLiteral("saving"));
        QTRY_COMPARE_WITH_TIMEOUT(client.sendCalls, 2, 2000);
        QCOMPARE(controller.pendingBatches(), 1);

        client.finish(client.sendOps.at(1),
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      true, QStringLiteral("sent"),
                      QStringLiteral("$two:example.org"));
        QCOMPARE(controller.status(), QStringLiteral("shared"));
    }

    void closeFlushesBufferedEditsBeforeTimers()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);

        const QString edit = change("one");
        QVERIFY(controller.appendEdits({ edit }));
        QCOMPARE(client.sendCalls, 0);

        controller.close();
        QCOMPARE(client.sendCalls, 1);
        QCOMPARE(client.batches.first(), QStringList{ edit });
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QVERIFY(controller.documentId().isEmpty());
    }

    void refusedRestoresExactBytesAndFlushResendsOnce()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);

        const QString edit = change("one");
        QVERIFY(controller.appendEdits({ edit }));
        controller.flush();
        QCOMPARE(client.sendCalls, 1);
        const quint64 firstOp = client.sendOps.at(0);

        client.finish(firstOp, MatrixClient::ProductEventKind::DocumentChange,
                      false, false, QStringLiteral("refused"), QString(),
                      QStringLiteral("unavailable"));
        QCOMPARE(client.sendCalls, 1);
        QCOMPARE(controller.status(), QStringLiteral("failed"));
        QCOMPARE(controller.pendingBatches(), 1);

        controller.flush();
        QCOMPARE(client.sendCalls, 2);
        QCOMPARE(client.batches.at(1), client.batches.at(0));
        QCOMPARE(client.batches.at(1), QStringList{ edit });

        client.finish(client.sendOps.at(1),
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      false, QStringLiteral("queued"));
        QCOMPARE(controller.status(), QStringLiteral("saved_locally"));
    }

    void backpressureStopsAtTheInFlightBoundAndResumesOnSent()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);

        QStringList many;
        const QString edit = change("abcd");
        for (int i = 0; i < 300; ++i)
            many.append(edit);
        QVERIFY(controller.appendEdits(many));
        controller.flush();
        QCOMPARE(client.sendCalls, 32);
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        QVERIFY(controller.appendEdits({ edit }));
        controller.flush();
        QCOMPARE(client.sendCalls, 32);
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        client.finish(client.sendOps.at(0),
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      true, QStringLiteral("sent"),
                      QStringLiteral("$first:example.org"));
        QTRY_COMPARE_WITH_TIMEOUT(client.sendCalls, 33, 2000);
        QCOMPARE(controller.status(), QStringLiteral("saving"));
    }

    void clientSwapResetsStateAndRejectsOldSent()
    {
        FakeDocumentClient first;
        FakeDocumentClient second;
        DocumentController controller;
        controller.setClient(&first);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));
        const quint64 oldOp = first.createOp;
        QCOMPARE(controller.status(), QStringLiteral("creating"));

        controller.setClient(&second);
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QVERIFY(controller.documentId().isEmpty());
        QCOMPARE(controller.pendingBatches(), 0);

        second.finish(oldOp, MatrixClient::ProductEventKind::Document, true,
                      true, QStringLiteral("sent"), kRoot);
        QVERIFY(controller.documentId().isEmpty());
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
    }

    void mismatchedDocumentIdIsRejected()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        controller.createDocument(kRoom, QStringLiteral("Notes"),
                                  change("init"));

        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot, QString(),
                      QStringLiteral("$wrong:example.org"));
        QVERIFY(!controller.canEdit());
        QVERIFY(controller.documentId().isEmpty());
        QCOMPARE(controller.status(), QStringLiteral("creating"));

        client.finish(client.createOp, MatrixClient::ProductEventKind::Document,
                      true, true, QStringLiteral("sent"), kRoot);
        QVERIFY(controller.appendEdits({ change("one") }));
        controller.flush();
        client.finish(client.sendOps.at(0),
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      false, QStringLiteral("queued"), QString(), QString(),
                      QStringLiteral("$wrong:example.org"));
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        client.finish(client.sendOps.at(0),
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      false, QStringLiteral("queued"));
        QCOMPARE(controller.status(), QStringLiteral("saved_locally"));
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
