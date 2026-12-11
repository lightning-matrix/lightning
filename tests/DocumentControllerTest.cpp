#include "app/DocumentController.h"
#include "matrix/MockMatrixClient.h"

#include <QByteArray>
#include <QSignalSpy>
#include <QtTest>

#include <climits>

namespace {

const QString kRoom = QStringLiteral("!room:example.org");
const QString kRoom2 = QStringLiteral("!room2:example.org");
const QString kRoot = QStringLiteral("$root:example.org");
const QString kRoot2 = QStringLiteral("$root2:example.org");
const QString kAccount = QStringLiteral("@me:example.org");
const QString kDocUuid = QStringLiteral("0123456789abcdef0123456789abcdef");
const QString kNonce = QStringLiteral("fedcba9876543210fedcba9876543210");

QString change(const QByteArray &bytes)
{
    return QString::fromLatin1(bytes.toBase64());
}

class FakeDocumentClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsProductEvents() const override { return true; }

    QString currentUserId() const override
    {
        return QStringLiteral("@me:example.org");
    }

    quint64 subscribeProductEvents(const QString &roomId,
                                   const QString &documentEventId,
                                   const QString &sessionEventId) override
    {
        Q_UNUSED(sessionEventId);
        ++subscribeCalls;
        lastSubscribeRoom = roomId;
        lastSubscribeRoot = documentEventId;
        lastViewGeneration = ++nextViewGeneration;
        return lastViewGeneration;
    }

    void unsubscribeProductEvents(quint64 viewGeneration) override
    {
        unsubscribedGenerations.append(viewGeneration);
    }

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
        if (failCreate)
            return 0;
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
                quint64 viewGeneration = 0,
                const QString &documentIdOverride = QString())
    {
        const QString echoed =
            !documentIdOverride.isEmpty()
                ? documentIdOverride
                : kind == MatrixClient::ProductEventKind::Document
                      ? lastDocUuid
                      : lastRoot.isEmpty() ? lastDocUuid : lastRoot;
        Q_EMIT productEventFinished(
            op, int(kind), lastRoom, echoed, QString(),
            viewGeneration != 0 ? viewGeneration : lastViewGeneration, ok,
            shared, stage, eventId, category);
    }
    }

    int createCalls = 0;
    int sendCalls = 0;
    int subscribeCalls = 0;
    quint64 nextViewGeneration = 0;
    quint64 nextOp = 1;
    QString lastSubscribeRoom;
    QString lastSubscribeRoot;
    quint64 lastViewGeneration = 0;
    bool failCreate = false;
    QList<quint64> unsubscribedGenerations;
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
                      true, true, QStringLiteral("sent"), kRoot, QString(), 0,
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
                      false, QStringLiteral("queued"), QString(), QString(), 0,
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

    void failedCreateLeavesScopeEmpty()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QSignalSpy scopeChanges(&controller,
                                &DocumentController::scopeChanged);
        client.failCreate = true;
        QVERIFY(!controller.createDocument(kRoom, QStringLiteral("Notes"),
                                           change("init")));
        QCOMPARE(controller.accountId(), QString());
        QCOMPARE(controller.roomId(), QString());
        QCOMPARE(controller.documentId(), QString());
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QVERIFY(scopeChanges.count() >= 1);
    }

    bool openDoc(DocumentController &controller, const QString &room,
                 const QString &root)
    {
        return controller.openDocument(kAccount, room, root, kDocUuid,
                                       kNonce);
    }

    void remotePatchNeverEchoesAsLocalEdit()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QSignalSpy localEdits(&controller,
                              &DocumentController::localEditRequested);
        QSignalSpy textChanges(&controller, &DocumentController::textChanged);

        QVERIFY(openDoc(controller, kRoom, kRoot));
        QCOMPARE(controller.viewGeneration(), quint64(1));
        QCOMPARE(client.lastSubscribeRoom, kRoom);
        QCOMPARE(client.lastSubscribeRoot, kRoot);
        QCOMPARE(controller.status(), QStringLiteral("loading"));
        QVERIFY(!controller.canEdit());
        QVERIFY(!controller.applyLocalEdit(0, 0, QStringLiteral("x")));

        QVERIFY(controller.applyRemotePatch(QStringLiteral("hello"),
                                            { QStringLiteral("h1") }, 1));
        QCOMPARE(controller.text(), QStringLiteral("hello"));
        QCOMPARE(controller.heads(), QStringList{ QStringLiteral("h1") });
        QCOMPARE(controller.status(), QStringLiteral("shared"));
        QVERIFY(controller.canEdit());
        QCOMPARE(localEdits.count(), 0);
        QCOMPARE(client.sendCalls, 0);
        QCOMPARE(client.createCalls, 0);

        QVERIFY(controller.applyLocalEdit(5, 0, QStringLiteral("!")));
        QCOMPARE(localEdits.count(), 1);
        QCOMPARE(controller.pendingLocalEdits(), 1);
        QCOMPARE(controller.selectionStart(), 6);

        const int textCount = textChanges.count();
        QVERIFY(controller.applyRemotePatch(QStringLiteral("hello! world"),
                                            { QStringLiteral("h2") }, 1));
        QCOMPARE(localEdits.count(), 1);
        QCOMPARE(client.sendCalls, 0);
        QCOMPARE(textChanges.count(), textCount + 1);

        bool armed = true;
        bool reentrantResult = true;
        connect(&controller, &DocumentController::textChanged, &controller,
                [&] {
                    if (!armed)
                        return;
                    armed = false;
                    reentrantResult =
                        controller.applyLocalEdit(0, 0, QStringLiteral("x"));
                });
        QVERIFY(controller.applyRemotePatch(QStringLiteral("patched"),
                                            { QStringLiteral("h3") }, 1));
        QVERIFY(!armed);
        QVERIFY(!reentrantResult);
        QCOMPARE(controller.text(), QStringLiteral("patched"));
        QCOMPARE(localEdits.count(), 1);
        QCOMPARE(client.sendCalls, 0);
    }

    void pendingSpansRetireOnlyOnAcknowledge()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QVERIFY(openDoc(controller, kRoom, kRoot));
        QVERIFY(controller.applyRemotePatch(QStringLiteral("hello"),
                                            { QStringLiteral("h1") }, 1));
        QVERIFY(controller.applyLocalEdit(5, 0, QStringLiteral("!")));
        QCOMPARE(controller.pendingLocalEdits(), 1);
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        QVERIFY(controller.appendEdits({ change("one") }));
        controller.flush();
        QCOMPARE(client.sendCalls, 1);
        client.finish(client.sendOp,
                      MatrixClient::ProductEventKind::DocumentChange, true,
                      true, QStringLiteral("sent"),
                      QStringLiteral("$change:example.org"));
        QCOMPARE(controller.pendingLocalEdits(), 1);
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        controller.acknowledgeLocalEdits(1);
        QCOMPARE(controller.pendingLocalEdits(), 0);
        QCOMPARE(controller.status(), QStringLiteral("shared"));
    }

    void staleRemotePatchAndFinishedAreIgnored()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QVERIFY(openDoc(controller, kRoom, kRoot));
        QVERIFY(controller.applyRemotePatch(QStringLiteral("current"),
                                            { QStringLiteral("h1") }, 1));

        QVERIFY(!controller.applyRemotePatch(QStringLiteral("stale"),
                                             { QStringLiteral("h0") }, 99));
        QCOMPARE(controller.text(), QStringLiteral("current"));
        QCOMPARE(controller.heads(), QStringList{ QStringLiteral("h1") });

        QVERIFY(controller.appendEdits({ change("one") }));
        controller.flush();
        QCOMPARE(client.sendCalls, 1);
        const quint64 staleOp = client.sendOp;
        client.finish(staleOp, MatrixClient::ProductEventKind::DocumentChange,
                      true, true, QStringLiteral("sent"),
                      QStringLiteral("$change:example.org"), QString(), 99);
        QCOMPARE(controller.pendingBatches(), 1);
        QCOMPARE(controller.status(), QStringLiteral("saving"));

        controller.close();
        QVERIFY(controller.text().isEmpty());
        QVERIFY(!controller.applyRemotePatch(QStringLiteral("late"),
                                             { QStringLiteral("h8") }, 1));
        QVERIFY(controller.text().isEmpty());
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QVERIFY(client.unsubscribedGenerations.contains(quint64(1)));
        client.finish(staleOp, MatrixClient::ProductEventKind::DocumentChange,
                      true, true, QStringLiteral("sent"),
                      QStringLiteral("$change:example.org"));
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QVERIFY(controller.text().isEmpty());

        QVERIFY(openDoc(controller, kRoom2, kRoot2));
        const quint64 newGeneration = controller.viewGeneration();
        QVERIFY(newGeneration != 1);
        client.finish(staleOp, MatrixClient::ProductEventKind::DocumentChange,
                      true, true, QStringLiteral("sent"),
                      QStringLiteral("$change:example.org"), QString(), 1);
        QCOMPARE(controller.documentId(), kRoot2);
        QCOMPARE(controller.status(), QStringLiteral("loading"));
        QVERIFY(controller.text().isEmpty());
        QCOMPARE(controller.pendingBatches(), 0);
    }

    void utf16SpanRoundTripSurrogateCombiningAndRtl()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QVERIFY(openDoc(controller, kRoom, kRoot));
        const QString emoji =
            QString::fromUtf8("\xF0\x9F\x98\x80"); // U+1F600
        QVERIFY(controller.applyRemotePatch(
            QStringLiteral("a") + emoji + QStringLiteral("b"),
            { QStringLiteral("h1") }, 1));
        QCOMPARE(controller.text().size(), 4);

        QVERIFY(!controller.applyLocalEdit(2, 0, QStringLiteral("x")));
        QCOMPARE(controller.error(), QStringLiteral("invalid_edit"));
        QVERIFY(!controller.applyLocalEdit(1, INT_MAX, QStringLiteral("x")));
        QCOMPARE(controller.text(),
                 QStringLiteral("a") + emoji + QStringLiteral("b"));
        QVERIFY(!controller.applyLocalEdit(1, 1, QString()));
        QCOMPARE(controller.text(),
                 QStringLiteral("a") + emoji + QStringLiteral("b"));
        QVERIFY(controller.applyLocalEdit(3, 0, QStringLiteral("!")));
        QCOMPARE(controller.error(), QString());
        QCOMPARE(controller.text(),
                 QStringLiteral("a") + emoji + QStringLiteral("!b"));
        QCOMPARE(controller.selectionStart(), 4);

        QVERIFY(controller.applyLocalEdit(
            1, 0, QString(QChar(0x0301))));
        QCOMPARE(controller.text(),
                 QStringLiteral("a") + QChar(0x0301) + emoji
                     + QStringLiteral("!b"));

        QVERIFY(!controller.applyLocalEdit(0, 0, QString(QChar(0xD83D))));

        QVERIFY(controller.applyLocalEdit(
            0, 0, QString(QChar(0x05D0))));
        controller.setSelection(int(controller.text().size()),
                                int(controller.text().size()));
        const int endBefore = controller.selectionStart();
        const QString patched = QStringLiteral("Z") + controller.text();
        QVERIFY(controller.applyRemotePatch(patched,
                                            { QStringLiteral("h2") }, 1));
        QCOMPARE(controller.selectionStart(), endBefore + 1);
        QCOMPARE(controller.selectionStart(), int(controller.text().size()));
    }

    void closeReopenOtherRoomOnlyUpdatesCapturedRoot()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QVERIFY(openDoc(controller, kRoom, kRoot));
        QVERIFY(controller.applyRemotePatch(QStringLiteral("first"),
                                            { QStringLiteral("h1") }, 1));
        QVERIFY(controller.applyLocalEdit(5, 0, QStringLiteral("!")));
        const quint64 oldGeneration = controller.viewGeneration();

        controller.close();
        QCOMPARE(controller.roomId(), QString());
        QCOMPARE(controller.pendingLocalEdits(), 0);

        QVERIFY(openDoc(controller, kRoom2, kRoot2));
        QCOMPARE(controller.roomId(), kRoom2);
        QCOMPARE(controller.documentId(), kRoot2);
        QVERIFY(controller.viewGeneration() != oldGeneration);
        QVERIFY(!controller.applyRemotePatch(
            QStringLiteral("retargeted"), { QStringLiteral("hx") },
            oldGeneration));
        QVERIFY(controller.text().isEmpty());

        QVERIFY(controller.applyRemotePatch(
            QStringLiteral("second"), { QStringLiteral("h2") },
            controller.viewGeneration()));
        QCOMPARE(controller.text(), QStringLiteral("second"));
        QCOMPARE(controller.documentId(), kRoot2);
    }

    void membershipLossClearsContentAndAccountMismatchIsRefused()
    {
        FakeDocumentClient client;
        DocumentController controller;
        controller.setClient(&client);
        QVERIFY(!controller.openDocument(
            QStringLiteral("@other:example.org"), kRoom, kRoot, kDocUuid,
            kNonce));
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QCOMPARE(controller.error(), QStringLiteral("account_mismatch"));
        QVERIFY(controller.documentId().isEmpty());

        QVERIFY(openDoc(controller, kRoom, kRoot));
        QVERIFY(controller.applyRemotePatch(QStringLiteral("secret"),
                                            { QStringLiteral("h1") }, 1));
        controller.handleRoomLeft();
        QVERIFY(controller.text().isEmpty());
        QVERIFY(controller.heads().isEmpty());
        QVERIFY(!controller.canEdit());
        QCOMPARE(controller.status(), QStringLiteral("unavailable"));
        QCOMPARE(controller.error(), QStringLiteral("left_room"));

        QVERIFY(openDoc(controller, kRoom, kRoot));
        QVERIFY(controller.applyRemotePatch(QStringLiteral("again"),
                                            { QStringLiteral("h2") },
                                            controller.viewGeneration()));
        controller.handleAccountRetired();
        QVERIFY(controller.text().isEmpty());
        QCOMPARE(controller.error(), QStringLiteral("account_retired"));
        QCOMPARE(controller.accountId(), QString());
    }
};

QTEST_GUILESS_MAIN(DocumentControllerTest)
#include "DocumentControllerTest.moc"
