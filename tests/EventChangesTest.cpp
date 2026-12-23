#include "models/EventChanges.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

class EventChangesTest : public QObject
{
    Q_OBJECT

    static QStringList lines(const QByteArray &before, const QByteArray &after)
    {
        const auto result = eventchanges::changesOf(
            R"({"type":"x","state_key":"","content":)" + after
            + R"(,"unsigned":{"prev_content":)" + before + "}}");
        QStringList out;
        for (const QVariant &entry : result.changes) {
            const QVariantMap map = entry.toMap();
            out << map.value(QStringLiteral("kind")).toString() + u'|'
                    + map.value(QStringLiteral("path")).toString() + u'|'
                    + map.value(QStringLiteral("before")).toString() + u'|'
                    + map.value(QStringLiteral("after")).toString();
        }
        return out;
    }

private Q_SLOTS:
    void aServerAclNamesOnlyTheServersThatMoved()
    {
        QCOMPARE(lines(R"({"allow":["*"],"deny":["a.example","b.example","c.example"]})",
                       R"({"allow":["*"],"deny":["c.example","a.example","new.example"]})"),
                 (QStringList{ QStringLiteral("removed|deny|b.example|"),
                               QStringLiteral("added|deny||new.example") }));
    }

    void aPowerLevelShowsTheOldAndTheNewNumber()
    {
        QCOMPARE(lines(R"({"ban":50,"users":{"@a:x":100,"@b:x":50}})",
                       R"({"ban":50,"users":{"@a:x":100,"@b:x":0,"@c:x":50}})"),
                 (QStringList{ QStringLiteral("changed|users › @b:x|50|0"),
                               QStringLiteral("added|users › @c:x||50") }));
    }

    void aDuplicateEntryCountsOnce()
    {
        QCOMPARE(lines(R"({"deny":["a","a"]})", R"({"deny":["a"]})"),
                 QStringList{ QStringLiteral("removed|deny|a|") });
    }

    void aMessageHasNoChangesAndAFirstVersionSaysSo()
    {
        QVERIFY(!eventchanges::changesOf(R"({"content":{"body":"hi"}})").state);
        const auto first = eventchanges::changesOf(
            R"({"state_key":"","content":{"name":"x"}})");
        QVERIFY(first.state);
        QVERIFY(!first.known);
        const auto loaded = eventchanges::changesOf(
            R"({"state_key":"","content":{"name":"x"}})",
            QJsonObject{ { QStringLiteral("name"), QStringLiteral("old") } });
        QVERIFY(loaded.known);
        QCOMPARE(loaded.changes.size(), 1);
        QVERIFY(!eventchanges::changesOf("not json").state);
    }

    void aLongListIsQuick()
    {
        QJsonArray before, after;
        for (int i = 0; i < 20000; ++i) {
            before.append(QStringLiteral("s%1.example").arg(i));
            after.prepend(QStringLiteral("s%1.example").arg(i));
        }
        after.append(QStringLiteral("new.example"));
        const auto text = [](const QJsonArray &list) {
            return QJsonDocument(QJsonObject{ { QStringLiteral("deny"), list } })
                .toJson(QJsonDocument::Compact);
        };
        QCOMPARE(lines(text(before), text(after)),
                 QStringList{ QStringLiteral("added|deny||new.example") });
    }
};

QTEST_GUILESS_MAIN(EventChangesTest)
#include "EventChangesTest.moc"
