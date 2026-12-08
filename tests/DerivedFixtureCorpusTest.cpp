#include "matrix/EventPreview.h"
#include "matrix/TimelineEvent.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest/QtTest>

namespace {

QJsonObject readCorpus()
{
    QFile file(QStringLiteral(SOURCE_DIR "/tests/data/derived-events-v1.json"));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

bool redacted(const QJsonObject &event)
{
    return event.value(QStringLiteral("unsigned"))
        .toObject()
        .contains(QStringLiteral("redacted_because"));
}

TimelineEvent eventFromContent(const QJsonObject &content)
{
    TimelineEvent event;
    event.eventId = QStringLiteral("$original");
    event.sender = QStringLiteral("@owner:localhost");
    event.senderDisplayName = QStringLiteral("Owner");
    event.body = content.value(QStringLiteral("body")).toString();
    event.status = TimelineEvent::Sent;
    const QString msgtype = content.value(QStringLiteral("msgtype")).toString();
    if (msgtype == QLatin1String("m.notice"))
        event.type = TimelineEvent::Notice;
    else if (msgtype == QLatin1String("m.emote"))
        event.type = TimelineEvent::Emote;
    else
        event.type = TimelineEvent::TextMessage;
    return event;
}

}

class DerivedFixtureCorpusTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void theSharedCorpusIsVersionedAndSpecCited();
    void aRedactedOriginalIsNotShownAsItsRetainedBody();
};

void DerivedFixtureCorpusTest::theSharedCorpusIsVersionedAndSpecCited()
{
    const QJsonObject root = readCorpus();
    QVERIFY2(!root.isEmpty(), "tests/data/derived-events-v1.json is missing or not JSON");
    QCOMPARE(root.value(QStringLiteral("version")).toInt(), 1);
    QVERIFY(root.value(QStringLiteral("spec_version")).toString()
                .startsWith(QStringLiteral("Matrix Client-Server API v1.11")));
    const QJsonArray scenarios = root.value(QStringLiteral("scenarios")).toArray();
    QVERIFY(scenarios.size() >= 25);
    for (const QJsonValue &value : scenarios) {
        const QJsonObject scenario = value.toObject();
        QVERIFY(!scenario.value(QStringLiteral("name")).toString().isEmpty());
        const QString spec = scenario.value(QStringLiteral("spec")).toString();
        QVERIFY2(spec.contains(QStringLiteral("v1.11")), qPrintable(spec));
    }
}

void DerivedFixtureCorpusTest::aRedactedOriginalIsNotShownAsItsRetainedBody()
{
    int checked = 0;
    for (const QJsonValue &value : readCorpus().value(QStringLiteral("scenarios")).toArray()) {
        const QJsonObject scenario = value.toObject();
        const QJsonObject original = scenario.value(QStringLiteral("original")).toObject();
        if (!redacted(original))
            continue;
        const QJsonObject content = original.value(QStringLiteral("content")).toObject();
        TimelineEvent event = eventFromContent(content);
        event.redacted = redacted(original);
        QCOMPARE(matrix::preview::oneLineSummary(event),
                 QStringLiteral("Message removed"));
        ++checked;
    }
    QCOMPARE(checked, 2);
}

QTEST_GUILESS_MAIN(DerivedFixtureCorpusTest)
#include "DerivedFixtureCorpusTest.moc"
