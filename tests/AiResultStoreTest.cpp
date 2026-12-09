#include "ai/AiResultStore.h"
#include "ai/AiTypes.h"

#include <QStringList>
#include <QtTest>

using lightning::ai::AiResultStore;
using lightning::ai::Capability;
using lightning::ai::JobResult;

namespace {

JobResult makeResult(const QString &accountId, const QString &roomId,
                     const QStringList &eventIds, const QString &text)
{
    JobResult result;
    result.capability = Capability::Summarization;
    result.source.accountId = accountId;
    result.source.roomId = roomId;
    result.source.eventIds = eventIds;
    result.text = text;
    result.error = lightning::ai::ErrorCode::None;
    return result;
}

} // namespace

class AiResultStoreTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void lruCapsTheEntryCount();
    void lruCapsTheTextBytes();
    void removeEventDropsEverySummaryContainingIt();
    void clearAccountOnlyTouchesThatAccount();
    void removeRoomAndClearAll();
};

void AiResultStoreTest::lruCapsTheEntryCount()
{
    AiResultStore store;
    for (int i = 0; i < 201; ++i) {
        store.put(makeResult(QStringLiteral("@a:example.org"),
                             QStringLiteral("!r:example.org"),
                             {QStringLiteral("$e%1").arg(i)},
                             QStringLiteral("text %1").arg(i)));
    }

    QCOMPARE(store.size(), 200);
    QVERIFY(!store.get(QStringLiteral("@a:example.org"),
                       QStringLiteral("!r:example.org"),
                       {QStringLiteral("$e0")}, Capability::Summarization)
                 .has_value());
    QVERIFY(store.get(QStringLiteral("@a:example.org"),
                      QStringLiteral("!r:example.org"),
                      {QStringLiteral("$e200")}, Capability::Summarization)
                .has_value());
}

void AiResultStoreTest::lruCapsTheTextBytes()
{
    AiResultStore store;
    const QString big(3 * 1024 * 1024, QLatin1Char('a'));
    for (int i = 0; i < 3; ++i) {
        store.put(makeResult(QStringLiteral("@a:example.org"),
                             QStringLiteral("!r:example.org"),
                             {QStringLiteral("$e%1").arg(i)}, big));
    }

    QVERIFY(store.textBytes() <= 4 * 1024 * 1024);
    QCOMPARE(store.size(), 1);
    QVERIFY(store.get(QStringLiteral("@a:example.org"),
                      QStringLiteral("!r:example.org"),
                      {QStringLiteral("$e2")}, Capability::Summarization)
                .has_value());
}

void AiResultStoreTest::removeEventDropsEverySummaryContainingIt()
{
    AiResultStore store;
    store.put(makeResult(QStringLiteral("@a:example.org"),
                         QStringLiteral("!r:example.org"),
                         {QStringLiteral("$e1"), QStringLiteral("$e2"),
                          QStringLiteral("$e3")},
                         QStringLiteral("summary")));

    QVERIFY(store.get(QStringLiteral("@a:example.org"),
                      QStringLiteral("!r:example.org"),
                      {QStringLiteral("$e1"), QStringLiteral("$e2"),
                       QStringLiteral("$e3")},
                      Capability::Summarization)
                .has_value());

    store.removeEvent(QStringLiteral("!r:example.org"),
                      QStringLiteral("$e2"));

    QCOMPARE(store.size(), 0);
    QVERIFY(!store.get(QStringLiteral("@a:example.org"),
                       QStringLiteral("!r:example.org"),
                       {QStringLiteral("$e1"), QStringLiteral("$e2"),
                        QStringLiteral("$e3")},
                       Capability::Summarization)
                 .has_value());
}

void AiResultStoreTest::clearAccountOnlyTouchesThatAccount()
{
    AiResultStore store;
    store.put(makeResult(QStringLiteral("@a:example.org"),
                         QStringLiteral("!r:example.org"),
                         {QStringLiteral("$e1")}, QStringLiteral("a")));
    store.put(makeResult(QStringLiteral("@b:example.org"),
                         QStringLiteral("!r:example.org"),
                         {QStringLiteral("$e2")}, QStringLiteral("b")));

    store.clearAccount(QStringLiteral("@a:example.org"));

    QCOMPARE(store.size(), 1);
    QVERIFY(!store.get(QStringLiteral("@a:example.org"),
                       QStringLiteral("!r:example.org"),
                       {QStringLiteral("$e1")}, Capability::Summarization)
                 .has_value());
    QVERIFY(store.get(QStringLiteral("@b:example.org"),
                      QStringLiteral("!r:example.org"),
                      {QStringLiteral("$e2")}, Capability::Summarization)
                .has_value());
}

void AiResultStoreTest::removeRoomAndClearAll()
{
    AiResultStore store;
    store.put(makeResult(QStringLiteral("@a:example.org"),
                         QStringLiteral("!r1:example.org"),
                         {QStringLiteral("$e1")}, QStringLiteral("one")));
    store.put(makeResult(QStringLiteral("@a:example.org"),
                         QStringLiteral("!r2:example.org"),
                         {QStringLiteral("$e2")}, QStringLiteral("two")));

    store.removeRoom(QStringLiteral("!r1:example.org"));
    QCOMPARE(store.size(), 1);

    store.clearAll();
    QCOMPARE(store.size(), 0);
    QCOMPARE(store.textBytes(), qint64(0));
}

QTEST_GUILESS_MAIN(AiResultStoreTest)
#include "AiResultStoreTest.moc"
