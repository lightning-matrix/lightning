#include "PersonalNamesFixture.h"
#include "profile/PersonalNames.h"

#include <QSignalSpy>
#include <QtTest/QtTest>

#include <memory>

namespace {

const QString kBob = QStringLiteral("@bob:example.org");
const QString kCarol = QStringLiteral("@carol:example.org");
const QString kMe = QStringLiteral("@me:example.org");

QVariantMap record(const QVariantMap &names)
{
    return { { QStringLiteral("version"), 1 }, { QStringLiteral("names"), names } };
}

QVariantMap namesIn(const QVariantMap &content)
{
    return content.value(QStringLiteral("names")).toMap();
}

}

class PersonalNamesTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        client = std::make_unique<PersonalNamesClient>();
        mirror.clear();
        names = std::make_unique<PersonalNames>();
        names->setMirror(
            [this](const QString &account) { return mirror.value(account); },
            [this](const QString &account, const QVariantMap &map) {
                mirror.insert(account, map);
            });
        names->setClient(client.get());
        client->answer(PersonalNames::eventType(), false);
    }
    void cleanup()
    {
        names.reset();
        client.reset();
    }

    void aNameIsShownAndTheFallbackIsThePublicOne()
    {
        QCOMPARE(names->shown(kBob, QStringLiteral("Bob")), QStringLiteral("Bob"));
        QSignalSpy changed(names.get(), &PersonalNames::changed);
        load({ { kBob, QStringLiteral("Robert") } });
        QCOMPARE(names->shown(kBob, QStringLiteral("Bob")), QStringLiteral("Robert"));
        QCOMPARE(names->shown(kCarol, QStringLiteral("Carol")), QStringLiteral("Carol"));
        QVERIFY(names->has(kBob));
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.constFirst().constFirst().toString(), kBob);
        QCOMPARE(names->revision(), 1);

        load({ { kBob, QStringLiteral("Robert") } });
        QCOMPARE(changed.size(), 1);

        load({ { kBob, QStringLiteral("Rob") }, { kCarol, QStringLiteral("Caz") } });
        QCOMPARE(changed.size(), 2);
        QVERIFY2(changed.constLast().constFirst().toString().isEmpty(),
                 "several names at once are announced with an empty id");
    }

    void aSaveChangesOneEntryOfTheFreshServerCopy()
    {
        load({ { kBob, QStringLiteral("Robert") } });
        QSignalSpy saved(names.get(), &PersonalNames::saved);
        QVERIFY(names->set(kCarol, QStringLiteral("  Caz  ")));
        QVERIFY(names->busy());
        QVERIFY(client->writes.isEmpty());

        // Another device removed Bob and added Dave since the last read.
        const QString dave = QStringLiteral("@dave:example.org");
        client->answer(PersonalNames::eventType(), true,
                       record({ { dave, QStringLiteral("David") } }));
        QCOMPARE(client->writes.size(), 1);
        const QVariantMap written = namesIn(client->writes.constFirst());
        QCOMPARE(written.size(), 2);
        QCOMPARE(written.value(dave).toString(), QStringLiteral("David"));
        QCOMPARE(written.value(kCarol).toString(), QStringLiteral("Caz"));
        QVERIFY2(!names->has(kCarol), "nothing shows before the server accepted it");

        Q_EMIT client->accountPrefWritten(PersonalNames::eventType(), true, QString());
        QCOMPARE(saved.size(), 1);
        QCOMPARE(saved.constFirst().constFirst().toString(), kCarol);
        QVERIFY(!names->busy());
        QCOMPARE(names->nameFor(kCarol), QStringLiteral("Caz"));
        QVERIFY(!names->has(kBob));
    }

    void aReadSentBeforeTheChangeDoesNotServeIt()
    {
        names->refresh();
        QVERIFY(names->set(kBob, QStringLiteral("Robert")));
        client->answer(PersonalNames::eventType(), false);
        QVERIFY(client->writes.isEmpty());
        client->answer(PersonalNames::eventType(), true,
                       record({ { kCarol, QStringLiteral("Caz") } }));
        QCOMPARE(client->writes.size(), 1);
        QCOMPARE(namesIn(client->writes.constFirst()).size(), 2);
    }

    void anEmptyNameRemovesTheEntry()
    {
        load({ { kBob, QStringLiteral("Robert") }, { kCarol, QStringLiteral("Caz") } });
        QVERIFY(names->set(kBob, QStringLiteral("   ")));
        client->answer(PersonalNames::eventType(), true,
                       record({ { kBob, QStringLiteral("Robert") },
                                { kCarol, QStringLiteral("Caz") } }));
        QCOMPARE(client->writes.size(), 1);
        QVERIFY(!namesIn(client->writes.constFirst()).contains(kBob));
        Q_EMIT client->accountPrefWritten(PersonalNames::eventType(), true, QString());
        QVERIFY(!names->has(kBob));
        QVERIFY(names->has(kCarol));
    }

    void aRecordThatCannotBeReadIsNeverWrittenOver_data()
    {
        QTest::addColumn<QVariantMap>("content");
        QTest::newRow("newer")
            << QVariantMap{ { QStringLiteral("version"), 2 },
                            { QStringLiteral("names"), QVariantMap{} } };
        QTest::newRow("no names") << QVariantMap{ { QStringLiteral("version"), 1 } };
        QTest::newRow("empty") << QVariantMap{};
        QTest::newRow("extra field")
            << QVariantMap{ { QStringLiteral("version"), 1 },
                            { QStringLiteral("names"), QVariantMap{} },
                            { QStringLiteral("groups"), 1 } };
        QTest::newRow("not text") << record({ { kBob, 7 } });
        QTest::newRow("not a person")
            << record({ { QStringLiteral("bob"), QStringLiteral("Robert") } });
    }
    void aRecordThatCannotBeReadIsNeverWrittenOver()
    {
        QFETCH(QVariantMap, content);
        load({ { kBob, QStringLiteral("Robert") } });
        load(content, true);
        QCOMPARE(names->nameFor(kBob), QStringLiteral("Robert"));

        QVERIFY(names->set(kCarol, QStringLiteral("Caz")));
        client->answer(PersonalNames::eventType(), true, content);
        QVERIFY(client->writes.isEmpty());
        QVERIFY(!names->busy());
        QVERIFY(!names->error().isEmpty());
        QCOMPARE(namesIn(record(mirror.value(kMe))).size(), 1);
    }

    void theSameHoldsWhenTheBridgeRefusedTheRecord()
    {
        load({ { kBob, QStringLiteral("Robert") } });
        QVERIFY(names->set(kCarol, QStringLiteral("Caz")));
        Q_EMIT client->accountPrefReadFailed(PersonalNames::eventType(),
                                             QStringLiteral("invalid_content"));
        QVERIFY(client->writes.isEmpty());
        QVERIFY(!names->busy());
        QVERIFY(!names->error().isEmpty());
        QCOMPARE(names->nameFor(kBob), QStringLiteral("Robert"));
    }

    void aStaleAbsenceIsReadAgainOnce()
    {
        load({});
        QVERIFY(names->set(kBob, QStringLiteral("Robert")));
        client->answer(PersonalNames::eventType(), false);
        QCOMPARE(client->writes.size(), 1);
        const int reads = client->reads;
        Q_EMIT client->accountPrefWritten(PersonalNames::eventType(), false,
                                          QStringLiteral("stale_absence"));
        QCOMPARE(client->reads, reads + 1);
        client->answer(PersonalNames::eventType(), true,
                       record({ { kCarol, QStringLiteral("Caz") } }));
        QCOMPARE(client->writes.size(), 2);
        QCOMPARE(namesIn(client->writes.constLast()).size(), 2);
        Q_EMIT client->accountPrefWritten(PersonalNames::eventType(), false,
                                          QStringLiteral("stale_absence"));
        QVERIFY(!names->busy());
        QVERIFY(!names->error().isEmpty());
        QVERIFY(!names->has(kBob));
    }

    void aNameIsCleanedAndBounded()
    {
        load({});
        QVERIFY(names->set(kBob, QStringLiteral("Ro\u202Ebert\n") + QString(200, QLatin1Char('x'))));
        client->answer(PersonalNames::eventType(), false);
        const QString written =
            namesIn(client->writes.constFirst()).value(kBob).toString();
        QCOMPARE(written.size(), PersonalNames::kMaxNameLength);
        QVERIFY(written.startsWith(QStringLiteral("Robert x")));
    }

    void someoneElsesIdAndTheOwnAccountAreRefused()
    {
        load({});
        QVERIFY(!names->set(kBob, kCarol));
        QVERIFY(!names->error().isEmpty());
        names->clearError();
        QVERIFY(names->error().isEmpty());
        QVERIFY2(!names->set(kBob, QStringLiteral("\uFF20carol:example.org")),
                 "a full-width @ looks the same");
        QVERIFY(!names->set(kMe, QStringLiteral("Myself")));
        QVERIFY(!names->canName(kMe));
        QVERIFY(!names->set(QStringLiteral("bob"), QStringLiteral("Robert")));
        QVERIFY(client->writes.isEmpty());

        load({ { kMe, QStringLiteral("Myself") } });
        QCOMPARE(names->shown(kMe, QStringLiteral("Me")), QStringLiteral("Me"));
    }

    void aFullRecordRefusesTheNameAndKeepsTheRest()
    {
        QVariantMap many;
        for (int i = 0; i < 140; ++i)
            many.insert(QStringLiteral("@person%1:example.org").arg(i, 4, 10, QLatin1Char('0')),
                        QString(80, QLatin1Char('n')));
        load(many);
        QCOMPARE(names->count(), 140);
        QVERIFY(names->set(kBob, QString(80, QLatin1Char('b'))));
        // 150 entries of 109 bytes just fit the 16 KiB bound; one more does not.
        QVariantMap full = many;
        for (int i = 140; i < 150; ++i)
            full.insert(QStringLiteral("@person%1:example.org").arg(i, 4, 10, QLatin1Char('0')),
                        QString(80, QLatin1Char('n')));
        client->answer(PersonalNames::eventType(), true, record(full));
        QVERIFY(client->writes.isEmpty());
        QVERIFY(!names->busy());
        QVERIFY(!names->error().isEmpty());
        QVERIFY(!names->has(kBob));
        QCOMPARE(names->count(), 150);
    }

    void switchingAccountsClearsAtOnceAndDropsLateAnswers()
    {
        load({ { kBob, QStringLiteral("Robert") } });
        names->refresh();
        client->logout();
        QVERIFY(!names->has(kBob));
        QVERIFY(!names->supported());
        client->answer(PersonalNames::eventType(), true,
                       record({ { kBob, QStringLiteral("Late") } }));
        QVERIFY(!names->has(kBob));
        QCOMPARE(mirror.value(kMe).size(), 1);

        client->signIn(QStringLiteral("@other:example.org"));
        QVERIFY(!names->has(kBob));
        QVERIFY(!mirror.contains(QStringLiteral("@other:example.org")));
        client->answer(PersonalNames::eventType(), true,
                       record({ { kBob, QStringLiteral("Bert") } }));
        QCOMPARE(names->nameFor(kBob), QStringLiteral("Bert"));
        // A second answer nobody asked for changes nothing.
        client->answer(PersonalNames::eventType(), true,
                       record({ { kBob, QStringLiteral("Stray") } }));
        QCOMPARE(names->nameFor(kBob), QStringLiteral("Bert"));
    }

    void anOfflineStartShowsTheMirror()
    {
        client->logout();
        mirror.insert(kMe, { { kBob, QStringLiteral("Robert") } });
        client->signIn(kMe);
        QCOMPARE(names->nameFor(kBob), QStringLiteral("Robert"));
        Q_EMIT client->accountPrefReadFailed(PersonalNames::eventType(),
                                             QStringLiteral("network"));
        QCOMPARE(names->nameFor(kBob), QStringLiteral("Robert"));
        QVERIFY2(names->error().isEmpty(), "a failed background read is not the user's error");

        load({});
        QVERIFY(!names->has(kBob));
        QVERIFY(mirror.value(kMe).isEmpty());
    }

    void aChangeFromAnotherDeviceIsRead()
    {
        load({});
        const int reads = client->reads;
        Q_EMIT client->accountPrefChanged(QStringLiteral("m.recent_emoji"));
        QCOMPARE(client->reads, reads);
        Q_EMIT client->accountPrefChanged(PersonalNames::eventType());
        QCOMPARE(client->reads, reads + 1);
    }

    void typedTextFindsAPersonByTheStartOfAWord()
    {
        load({ { kBob, QStringLiteral("Uncle Zoë") }, { kCarol, QStringLiteral("Caz") } });
        QCOMPARE(names->matching(QStringLiteral("zoe")).size(), 1);
        QCOMPARE(names->matching(QStringLiteral("zoe")).constFirst().userId, kBob);
        QVERIFY(names->matches(QStringLiteral("UNC")));
        QVERIFY(names->matches(QStringLiteral("@caz")));
        QVERIFY(!names->matches(QStringLiteral("ncle")));
        QVERIFY(!names->matches(QStringLiteral("  ")));
        QVERIFY(!names->matches(QStringLiteral("cazimir")));
    }

    void onlyATitleThatIsThePeersNameIsReplaced()
    {
        load({ { kBob, QStringLiteral("Robert") } });
        RoomInfo dm;
        dm.id = QStringLiteral("!dm:example.org");
        dm.name = QStringLiteral("Bob");
        dm.isDirect = true;
        dm.directUserId = kBob;
        dm.namePeerId = kBob;
        RoomInfo named = dm;
        named.id = QStringLiteral("!named:example.org");
        named.namePeerId.clear();
        client->roomRows = { dm, named };
        QCOMPARE(names->roomTitle(dm.id, dm.name), QStringLiteral("Robert"));
        QCOMPARE(names->roomTitle(named.id, named.name), QStringLiteral("Bob"));
        QCOMPARE(names->roomTitle(QStringLiteral("!gone:example.org"), QStringLiteral("X")),
                 QStringLiteral("X"));
    }

private:
    void load(const QVariantMap &content, bool raw = false)
    {
        names->refresh();
        client->answer(PersonalNames::eventType(), true, raw ? content : record(content));
    }

    std::unique_ptr<PersonalNamesClient> client;
    std::unique_ptr<PersonalNames> names;
    QHash<QString, QVariantMap> mirror;
};

QTEST_GUILESS_MAIN(PersonalNamesTest)
#include "PersonalNamesTest.moc"
