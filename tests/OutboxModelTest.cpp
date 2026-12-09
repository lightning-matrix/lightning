#include "matrix/MockMatrixClient.h"
#include "models/OutboxModel.h"

#include <QAbstractItemModelTester>
#include <QSignalSpy>
#include <QtTest>

#include <memory>

namespace {

const QString kRoom = QStringLiteral("!general:mock.local");
const QString kTxn = QStringLiteral("txn-outbox-1");

QVariantMap outboxRow(const QString &roomId = kRoom,
                      const QString &txn = kTxn,
                      const QString &state = QStringLiteral("queued"),
                      bool retryable = false, bool cancelable = true)
{
    return {
        { QStringLiteral("roomId"), roomId },
        { QStringLiteral("transactionId"), txn },
        { QStringLiteral("threadRoot"), QStringLiteral("$root") },
        { QStringLiteral("kind"), QStringLiteral("text") },
        { QStringLiteral("preview"), QStringLiteral("hello outbox") },
        { QStringLiteral("state"), state },
        { QStringLiteral("retryable"), retryable },
        { QStringLiteral("cancelable"), cancelable },
        { QStringLiteral("errorCategory"), QString() },
    };
}

} // namespace

class OutboxModelTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        m_client = std::make_unique<MockMatrixClient>();
        m_model = std::make_unique<OutboxModel>();
        m_tester = std::make_unique<QAbstractItemModelTester>(
            m_model.get(), QAbstractItemModelTester::FailureReportingMode::QtTest);
    }

    void cleanup()
    {
        m_tester.reset();
        m_model.reset();
        m_client.reset();
    }

    void pendingItemFromUnopenedRoomIsListed()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);
        const QModelIndex row = m_model->index(0, 0);
        QCOMPARE(m_model->data(row, OutboxModel::RoomIdRole).toString(), kRoom);
        QCOMPARE(m_model->data(row, OutboxModel::RoomNameRole).toString(),
                 QStringLiteral("General"));
        QCOMPARE(m_model->data(row, OutboxModel::TransactionIdRole).toString(),
                 kTxn);
        QCOMPARE(m_model->data(row, OutboxModel::ThreadRootRole).toString(),
                 QStringLiteral("$root"));
        QCOMPARE(m_model->data(row, OutboxModel::PreviewRole).toString(),
                 QStringLiteral("hello outbox"));
        QCOMPARE(m_model->data(row, OutboxModel::StateRole).toString(),
                 QStringLiteral("queued"));
        QCOMPARE(m_model->count(), 1);
        QCOMPARE(m_model->pendingCount(), 1);
    }

    void retryUsesOriginalRoomAndTransaction()
    {
        m_client->setOutboxRowsForTest(
            { outboxRow(kRoom, kTxn, QStringLiteral("waiting_retry"), true) });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);
        QVERIFY(m_model->retry(kRoom, kTxn));
        QTRY_COMPARE(m_client->outboxRetriesForTest().size(), 1);
        QCOMPARE(m_client->outboxRetriesForTest().first().first, kRoom);
        QCOMPARE(m_client->outboxRetriesForTest().first().second, kTxn);
    }

    void staleRetryAfterAccountSwitchNeverReachesTheNewAccount()
    {
        m_client->setOutboxRowsForTest(
            { outboxRow(kRoom, kTxn, QStringLiteral("waiting_retry"), true) });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        m_model->clear();
        MockMatrixClient nextAccount;
        nextAccount.setOutboxRowsForTest(
            { outboxRow(kRoom, QStringLiteral("new-account-txn"),
                        QStringLiteral("waiting_retry"), true) });
        m_model->setClient(&nextAccount);
        QTRY_COMPARE(m_model->rowCount(), 1);
        QVERIFY(!m_model->retry(kRoom, kTxn));
        QCOMPARE(m_client->outboxRetriesForTest().size(), 0);
        QCOMPARE(nextAccount.outboxRetriesForTest().size(), 0);
        m_model->setClient(nullptr);
    }

    void cancelShowsCancellingThenRemoved()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_client->setOutboxCancelCategoryForTest(QStringLiteral("removed"));
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        QVERIFY(m_model->cancel(kRoom, kTxn));
        Q_EMIT m_client->outboxUpdated(0, 2, QStringLiteral("healthy"), { outboxRow() });
        QCOMPARE(m_model->data(m_model->index(0, 0), OutboxModel::StateRole)
                     .toString(),
                 QStringLiteral("cancelling"));
        QVERIFY(!m_model->cancel(kRoom, kTxn));
        QTRY_COMPARE(m_model->rowCount(), 0);
        QCOMPARE(m_client->outboxCancelsForTest().size(), 1);
    }

    void cancelTooLateShowsSent()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_client->setOutboxCancelCategoryForTest(QStringLiteral("too_late"));
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        QVERIFY(m_model->cancel(kRoom, kTxn));
        QTRY_COMPARE(m_model->data(m_model->index(0, 0), OutboxModel::StateRole)
                         .toString(),
                     QStringLiteral("sent"));
        QCOMPARE(m_model->data(m_model->index(0, 0), OutboxModel::CancelableRole)
                     .toBool(),
                 false);
    }

    void cancelUnknownShowsOutcomeUnknown()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_client->setOutboxCancelCategoryForTest(QStringLiteral("unknown"));
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        QVERIFY(m_model->cancel(kRoom, kTxn));
        QTRY_COMPARE(m_model->data(m_model->index(0, 0), OutboxModel::StateRole)
                         .toString(),
                     QStringLiteral("unknown"));
        QCOMPARE(m_model->pendingCount(), 0);
    }

    void unavailableHealthKeepsPreviousRows()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        m_client->setOutboxRowsForTest({}, QStringLiteral("unavailable"));
        m_model->refresh();
        QTRY_COMPARE(m_model->health(), QStringLiteral("unavailable"));
        QCOMPARE(m_model->rowCount(), 1);
        QCOMPARE(m_model->pendingCount(), 1);
    }

    void duplicateSdkUpdateDoesNotDoubleCount()
    {
        m_client->setOutboxRowsForTest(
            { outboxRow(kRoom, kTxn, QStringLiteral("waiting_retry"), true) });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        const QVariantList rows{ outboxRow(), outboxRow() };
        Q_EMIT m_client->outboxUpdated(0, 2, QStringLiteral("healthy"), rows);
        Q_EMIT m_client->outboxUpdated(0, 2, QStringLiteral("healthy"), rows);
        QCOMPARE(m_model->rowCount(), 1);
        QCOMPARE(m_model->pendingCount(), 1);
    }

private:
    std::unique_ptr<MockMatrixClient> m_client;
    std::unique_ptr<OutboxModel> m_model;
    std::unique_ptr<QAbstractItemModelTester> m_tester;
};

QTEST_GUILESS_MAIN(OutboxModelTest)
#include "OutboxModelTest.moc"
