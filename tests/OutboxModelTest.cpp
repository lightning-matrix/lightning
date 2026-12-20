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
                      bool retryable = false, bool cancelable = true,
                      bool progressRestarted = false,
                      const QVariantMap &progress = {})
{
    return {
        { QStringLiteral("roomId"), roomId },
        { QStringLiteral("transactionId"), txn },
        { QStringLiteral("threadRoot"), QStringLiteral("$root") },
        { QStringLiteral("kind"), QStringLiteral("text") },
        { QStringLiteral("preview"), QStringLiteral("hello outbox") },
        { QStringLiteral("state"), state },
        { QStringLiteral("progressRestarted"), progressRestarted },
        { QStringLiteral("progress"),
          progress.isEmpty() ? QVariant() : QVariant(progress) },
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

    void retryResultKeepsTheProjectedTransferState_data()
    {
        QTest::addColumn<QString>("state");
        QTest::newRow("uploaded") << QStringLiteral("uploaded");
        QTest::newRow("sending") << QStringLiteral("sending");
        QTest::newRow("sent") << QStringLiteral("sent");
    }

    void retryResultKeepsTheProjectedTransferState()
    {
        QFETCH(QString, state);
        m_client->setOutboxRowsForTest(
            { outboxRow(kRoom, kTxn, QStringLiteral("waiting_retry"), true) });
        const bool sending = state == QLatin1String("sending");
        const bool cancelable = state != QLatin1String("sent");
        const QVariantMap progress = sending
            ? QVariantMap{ { QStringLiteral("current"), 5 },
                           { QStringLiteral("total"), 100 } }
            : QVariantMap{};
        connect(m_client.get(), &MatrixClient::outboxActionResult,
                m_model.get(), [this, state, sending, cancelable, progress](
                                   quint64 opId, const QString &) {
                    Q_EMIT m_client->outboxUpdated(
                        opId, 100, QStringLiteral("healthy"),
                        { outboxRow(kRoom, kTxn, state, false, cancelable,
                                    sending, progress) });
                });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);
        QSignalSpy results(m_client.get(), &MatrixClient::outboxActionResult);
        QVERIFY(m_model->retry(kRoom, kTxn));
        QTRY_COMPARE(results.size(), 1);
        const QModelIndex row = m_model->index(0, 0);
        QCOMPARE(m_model->data(row, OutboxModel::StateRole).toString(), state);
        QCOMPARE(m_model->data(row, OutboxModel::ProgressRole).toMap(), progress);
        QCOMPARE(m_model->data(row, OutboxModel::ProgressRestartedRole).toBool(),
                 sending);
        QCOMPARE(m_model->data(row, OutboxModel::CancelableRole).toBool(),
                 cancelable);
    }

    void progressAfterCancelKeepsCancelling()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        QStringList seen;
        connect(m_model.get(), &QAbstractItemModel::modelReset, m_model.get(),
                [this, &seen] {
                    if (m_model->rowCount() > 0) {
                        seen << m_model->data(m_model->index(0, 0),
                                              OutboxModel::StateRole)
                                    .toString();
                    }
                });

        m_client->setOutboxRowsForTest(
            { outboxRow(kRoom, kTxn, QStringLiteral("sending"), false, true,
                        false,
                        QVariantMap{ { QStringLiteral("current"), 3 },
                                     { QStringLiteral("total"), 4 } }) });
        m_client->retryOutboxItem(kRoom, kTxn);
        QVERIFY(m_model->cancel(kRoom, kTxn));
        QCOMPARE(m_model->data(m_model->index(0, 0), OutboxModel::StateRole)
                     .toString(),
                 QStringLiteral("cancelling"));
        QTRY_COMPARE(m_model->rowCount(), 0);
        QVERIFY2(!seen.contains(QStringLiteral("sending")),
                 "a late progress update replaced cancelling");
    }

    void lateUpdateAfterAccountSwitchIsIgnored()
    {
        m_client->setOutboxRowsForTest({ outboxRow() });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);

        m_model->clear();
        QCOMPARE(m_model->rowCount(), 0);

        // The previous session's update arrives after the switch.
        m_client->retryOutboxItem(kRoom, kTxn);
        QTest::qWait(50);
        QCOMPARE(m_model->rowCount(), 0);

        m_client->setOutboxRowsForTest(
            { outboxRow(kRoom, QStringLiteral("txn-new")) });
        m_model->refresh();
        QTRY_COMPARE(m_model->rowCount(), 1);
        QCOMPARE(m_model->data(m_model->index(0, 0),
                               OutboxModel::TransactionIdRole)
                     .toString(),
                 QStringLiteral("txn-new"));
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

    void retryAfterRoleCarriesTheHint()
    {
        QVariantMap row = outboxRow(kRoom, kTxn, QStringLiteral("waiting_retry"), true);
        row.insert(QStringLiteral("retryAfterMs"), 2500);
        m_client->setOutboxRowsForTest({ row });
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 1);
        const QModelIndex index = m_model->index(0, 0);
        QCOMPARE(m_model->data(index, OutboxModel::RetryAfterRole).toLongLong(),
                 2500);
        QCOMPARE(m_model->data(index, OutboxModel::StateRole).toString(),
                 QStringLiteral("waiting_retry"));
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

    void unsentItemsExcludesSentAndForwardsRoleNamesAndUpdates()
    {
        QAbstractItemModel *unsent = m_model->unsentItems();
        QVERIFY(unsent);
        QAbstractItemModelTester proxyTester(
            unsent, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QCOMPARE(unsent->roleNames(), m_model->roleNames());

        const QVariantList rows{
            outboxRow(kRoom, QStringLiteral("txn-queued"), QStringLiteral("queued")),
            outboxRow(kRoom, QStringLiteral("txn-sent"), QStringLiteral("sent"), false, false),
            outboxRow(kRoom, QStringLiteral("txn-unknown"), QStringLiteral("unknown"), false, false),
            outboxRow(kRoom, QStringLiteral("txn-attention"), QStringLiteral("action_needed"), true, true),
        };
        m_client->setOutboxRowsForTest(rows, QStringLiteral("healthy"));
        m_client->setOutboxCancelCategoryForTest(QStringLiteral("too_late"));
        m_model->setClient(m_client.get());
        QTRY_COMPARE(m_model->rowCount(), 4);
        QCOMPARE(unsent->rowCount(), 3);

        QStringList shownTxns;
        for (int i = 0; i < unsent->rowCount(); ++i) {
            const QModelIndex idx = unsent->index(i, 0);
            QVERIFY(unsent->data(idx, OutboxModel::StateRole).toString()
                    != QLatin1String("sent"));
            shownTxns << unsent->data(idx, OutboxModel::TransactionIdRole).toString();
        }
        QCOMPARE(shownTxns, (QStringList{
            QStringLiteral("txn-queued"),
            QStringLiteral("txn-unknown"),
            QStringLiteral("txn-attention"),
        }));

        QSignalSpy removed(unsent, &QAbstractItemModel::rowsRemoved);
        QSignalSpy reset(unsent, &QAbstractItemModel::modelReset);
        QVERIFY(m_model->cancel(kRoom, QStringLiteral("txn-queued")));
        QTRY_COMPARE(unsent->rowCount(), 2);
        QCOMPARE(m_model->rowCount(), 4);
        QVERIFY(removed.count() + reset.count() >= 1);
        for (int i = 0; i < unsent->rowCount(); ++i) {
            QVERIFY(unsent->data(unsent->index(i, 0), OutboxModel::TransactionIdRole).toString()
                    != QLatin1String("txn-queued"));
        }
    }

private:
    std::unique_ptr<MockMatrixClient> m_client;
    std::unique_ptr<OutboxModel> m_model;
    std::unique_ptr<QAbstractItemModelTester> m_tester;
};

QTEST_GUILESS_MAIN(OutboxModelTest)
#include "OutboxModelTest.moc"
