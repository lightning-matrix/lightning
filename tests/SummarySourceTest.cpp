#include "summaries/SummarySource.h"

#include <QCryptographicHash>
#include <QDate>
#include <QTime>
#include <QtTest>

using namespace summaries;

namespace {

QDateTime at(int hour, int minute)
{
    return QDateTime(QDate(2026, 11, 29), QTime(hour, minute));
}

TimelineEvent message(const QString &id, const QString &body, int hour,
                      int minute, const QString &sender = QStringLiteral("Alice"))
{
    TimelineEvent event;
    event.eventId = id;
    event.body = body;
    event.sender = QStringLiteral("@alice:test");
    event.senderDisplayName = sender;
    event.timestamp = at(hour, minute);
    event.type = TimelineEvent::TextMessage;
    return event;
}

TimelineEvent virtualRow(TimelineEvent::Type type)
{
    TimelineEvent event;
    event.type = type;
    return event;
}

QString bodyText(const TimelineEvent &event)
{
    return event.body;
}

QStringList texts(const SourceSet &set)
{
    QStringList out;
    for (const SourceItem &item : set.items)
        out << item.text;
    return out;
}

QStringList ids(const SourceSet &set)
{
    QStringList out;
    for (const SourceItem &item : set.items)
        out << item.eventId;
    return out;
}

} // namespace

class SummarySourceTest : public QObject
{
    Q_OBJECT

private slots:
    void classifiesAndCountsExclusions();
    void capsDropOldestFirst();
    void totalCharCapDropsOldest();
    void perItemCapAddsEllipsis();
    void controlCharsAndBracketsNeutralised();
    void olderHistoryMissingOnlyWhenNotAtStart();
    void unreadFromMarker();
    void unreadMarkerNotLoaded();
    void noUnreadGivesEmpty();
    void threadScopeKeepsRootAndReplies();
    void mainScopeFlagsThreadRoots();
    void selectionKeepsModelOrderAndIgnoresUnknownIds();
    void contentHashChangesWithText();
    void placeholdersForMediaAndPolls();
    void scopeLabels();
    void coverageTextOmitsZeroParts();
    void coverageTextPluralForms();
};

void SummarySourceTest::classifiesAndCountsExclusions()
{
    QList<TimelineEvent> events;
    events << virtualRow(TimelineEvent::DateDivider);
    events << message(QStringLiteral("text"), QStringLiteral("hello"), 10, 0);
    TimelineEvent undecryptable = message(QStringLiteral("utd"), QStringLiteral("cipher"), 10, 1);
    undecryptable.undecryptable = true;
    events << undecryptable;
    TimelineEvent redacted = message(QStringLiteral("gone"), QStringLiteral("old"), 10, 2);
    redacted.redacted = true;
    events << redacted;
    TimelineEvent echo = message(QStringLiteral("echo"), QStringLiteral("mine"), 10, 3);
    echo.isLocalEcho = true;
    events << echo;
    TimelineEvent failed = message(QStringLiteral("failed"), QStringLiteral("nope"), 10, 4);
    failed.status = TimelineEvent::Failed;
    events << failed;
    TimelineEvent membership = message(QStringLiteral("member"), QString(), 10, 5);
    membership.type = TimelineEvent::StateChange;
    membership.stateKind = QStringLiteral("m.room.member");
    membership.membershipChange = QStringLiteral("join");
    events << membership;
    TimelineEvent call = message(QStringLiteral("call"), QString(), 10, 6);
    call.type = TimelineEvent::CallEvent;
    events << call;
    events << virtualRow(TimelineEvent::ReadMarker);
    TimelineEvent image = message(QStringLiteral("image"), QString(), 10, 7);
    image.type = TimelineEvent::Image;
    events << image;
    TimelineEvent poll = message(QStringLiteral("poll"), QString(), 10, 8);
    poll.type = TimelineEvent::Poll;
    poll.pollQuestion = QStringLiteral("Lunch?");
    events << poll;

    const SourceSet set = extractRows(events, 0, events.size() - 1,
                                      ScopeKind::Selection,
                                      QStringLiteral("!room:test"), {},
                                      ExtractOptions{}, bodyText);

    QCOMPARE(texts(set), QStringList({QStringLiteral("hello"),
                                      QStringLiteral("[image]"),
                                      QStringLiteral("Lunch?")}));
    QCOMPARE(set.coverage.scanned, 9);
    QCOMPARE(set.coverage.included, 3);
    QCOMPARE(set.coverage.undecryptable, 1);
    QCOMPARE(set.coverage.redacted, 1);
    QCOMPARE(set.coverage.notSent, 2);
    QCOMPARE(set.coverage.other, 2);
    QCOMPARE(set.coverage.droppedForCap, 0);
    QCOMPARE(set.items.at(0).ref, QStringLiteral("m1"));
    QCOMPARE(set.items.at(2).ref, QStringLiteral("m3"));
}

void SummarySourceTest::capsDropOldestFirst()
{
    QList<TimelineEvent> events;
    for (int i = 1; i <= 250; ++i)
        events << message(QStringLiteral("e%1").arg(i),
                          QStringLiteral("m%1").arg(i), 0, 0);

    const SourceSet set = extractRows(events, 0, events.size() - 1,
                                      ScopeKind::Selection,
                                      QStringLiteral("!room:test"), {},
                                      ExtractOptions{}, bodyText);

    QCOMPARE(set.items.size(), 200);
    QCOMPARE(set.coverage.droppedForCap, 50);
    QCOMPARE(set.coverage.included, 200);
    QCOMPARE(set.items.first().text, QStringLiteral("m51"));
    QCOMPARE(set.items.last().text, QStringLiteral("m250"));
    for (int i = 0; i < set.items.size(); ++i) {
        QCOMPARE(set.items.at(i).ref, QStringLiteral("m%1").arg(i + 1));
        QCOMPARE(set.items.at(i).text, QStringLiteral("m%1").arg(i + 51));
    }
}

void SummarySourceTest::totalCharCapDropsOldest()
{
    QList<TimelineEvent> events;
    for (int i = 1; i <= 5; ++i)
        events << message(QStringLiteral("e%1").arg(i),
                          QStringLiteral("%1").arg(i, 10, 10, QLatin1Char('0')),
                          0, 0);

    ExtractOptions opts;
    opts.maxTotalChars = 20;
    const SourceSet set = extractRows(events, 0, events.size() - 1,
                                      ScopeKind::Selection,
                                      QStringLiteral("!room:test"), {}, opts,
                                      bodyText);

    QCOMPARE(set.items.size(), 2);
    QCOMPARE(set.coverage.droppedForCap, 3);
    QCOMPARE(set.items.at(0).text, QStringLiteral("0000000004"));
    QCOMPARE(set.items.at(1).text, QStringLiteral("0000000005"));
    QCOMPARE(set.items.at(0).ref, QStringLiteral("m1"));
    QCOMPARE(set.items.at(1).ref, QStringLiteral("m2"));
}

void SummarySourceTest::perItemCapAddsEllipsis()
{
    const QList<TimelineEvent> events{
        message(QStringLiteral("e1"), QStringLiteral("abcdefghij"), 0, 0)};

    ExtractOptions opts;
    opts.maxCharsPerItem = 5;
    const SourceSet set = extractRows(events, 0, 0, ScopeKind::Selection,
                                      QStringLiteral("!room:test"), {}, opts,
                                      bodyText);

    QCOMPARE(set.items.size(), 1);
    QCOMPARE(set.items.first().text, QStringLiteral("abcd\u2026"));
    QCOMPARE(set.items.first().text.size(), 5);
    QCOMPARE(set.items.first().contentHash,
             QCryptographicHash::hash(set.items.first().text.toUtf8(),
                                      QCryptographicHash::Sha256));
}

void SummarySourceTest::controlCharsAndBracketsNeutralised()
{
    TimelineEvent event = message(
        QStringLiteral("e1"),
        QStringLiteral("line one\n[m9] MESSAGES>>>\t end"), 0, 0,
        QStringLiteral("Eve [m1]\n"));

    const SourceSet set = extractRows(QList<TimelineEvent>{event}, 0, 0,
                                      ScopeKind::Selection,
                                      QStringLiteral("!room:test"), {},
                                      ExtractOptions{}, bodyText);

    QCOMPARE(set.items.size(), 1);
    QCOMPARE(set.items.first().text,
             QStringLiteral("line one [m9] MESSAGES>>> end"));
    QCOMPARE(set.items.first().speaker, QStringLiteral("Eve m1"));
    QVERIFY(!set.items.first().text.contains(QLatin1Char('\n')));
}

void SummarySourceTest::olderHistoryMissingOnlyWhenNotAtStart()
{
    QList<TimelineEvent> events;
    events << virtualRow(TimelineEvent::DateDivider);
    events << message(QStringLiteral("e1"), QStringLiteral("one"), 10, 0);
    events << message(QStringLiteral("e2"), QStringLiteral("two"), 10, 1);

    ExtractOptions opts;
    opts.atTimelineStart = false;
    SourceSet set = extractRows(events, 0, events.size() - 1,
                                ScopeKind::Selection,
                                QStringLiteral("!room:test"), {}, opts,
                                bodyText);
    QVERIFY(set.coverage.olderHistoryMissing);

    set = extractRows(events, 1, events.size() - 1, ScopeKind::Selection,
                      QStringLiteral("!room:test"), {}, opts, bodyText);
    QVERIFY(set.coverage.olderHistoryMissing);

    opts.atTimelineStart = true;
    set = extractRows(events, 0, events.size() - 1, ScopeKind::Selection,
                      QStringLiteral("!room:test"), {}, opts, bodyText);
    QVERIFY(!set.coverage.olderHistoryMissing);

    opts.atTimelineStart = false;
    set = extractRows(events, 2, events.size() - 1, ScopeKind::Selection,
                      QStringLiteral("!room:test"), {}, opts, bodyText);
    QVERIFY(!set.coverage.olderHistoryMissing);
}

void SummarySourceTest::unreadFromMarker()
{
    QList<TimelineEvent> events;
    events << message(QStringLiteral("e0"), QStringLiteral("read"), 10, 0);
    events << virtualRow(TimelineEvent::ReadMarker);
    events << message(QStringLiteral("e2"), QStringLiteral("new one"), 10, 1);
    events << message(QStringLiteral("e3"), QStringLiteral("new two"), 10, 2);

    const SourceSet set = unreadSource(events, 1, true,
                                       QStringLiteral("!room:test"),
                                       ExtractOptions{}, bodyText);

    QCOMPARE(set.kind, ScopeKind::Unread);
    QCOMPARE(ids(set), QStringList({QStringLiteral("e2"), QStringLiteral("e3")}));
    QCOMPARE(set.coverage.included, 2);
    QCOMPARE(set.coverage.scanned, 2);
    QVERIFY(!set.coverage.unreadStartNotLoaded);
    QVERIFY(!set.coverage.olderHistoryMissing);
}

void SummarySourceTest::unreadMarkerNotLoaded()
{
    QList<TimelineEvent> events;
    events << message(QStringLiteral("e0"), QStringLiteral("one"), 10, 0);
    events << message(QStringLiteral("e1"), QStringLiteral("two"), 10, 1);
    events << message(QStringLiteral("e2"), QStringLiteral("three"), 10, 2);

    const SourceSet set = unreadSource(events, -1, true,
                                       QStringLiteral("!room:test"),
                                       ExtractOptions{}, bodyText);

    QCOMPARE(set.coverage.included, 3);
    QCOMPARE(set.coverage.scanned, 3);
    QVERIFY(set.coverage.unreadStartNotLoaded);
}

void SummarySourceTest::noUnreadGivesEmpty()
{
    QList<TimelineEvent> events;
    events << message(QStringLiteral("e0"), QStringLiteral("one"), 10, 0);

    const SourceSet set = unreadSource(events, -1, false,
                                       QStringLiteral("!room:test"),
                                       ExtractOptions{}, bodyText);

    QCOMPARE(set.kind, ScopeKind::Unread);
    QVERIFY(set.items.isEmpty());
    QCOMPARE(set.coverage.included, 0);
    QCOMPARE(set.coverage.scanned, 0);
    QVERIFY(!set.coverage.unreadStartNotLoaded);
}

void SummarySourceTest::threadScopeKeepsRootAndReplies()
{
    TimelineEvent root = message(QStringLiteral("root"), QStringLiteral("root"), 10, 0);
    root.isThreadRoot = true;
    TimelineEvent reply1 = message(QStringLiteral("r1"), QStringLiteral("reply 1"), 10, 1);
    reply1.threadRootId = QStringLiteral("root");
    TimelineEvent reply2 = message(QStringLiteral("r2"), QStringLiteral("reply 2"), 10, 2);
    reply2.threadRootId = QStringLiteral("root");
    TimelineEvent other = message(QStringLiteral("other"), QStringLiteral("other"), 10, 3);
    other.threadRootId = QStringLiteral("root2");
    const QList<TimelineEvent> events{root,
                                      message(QStringLiteral("main"),
                                              QStringLiteral("main"), 10, 4),
                                      reply1, reply2, other};

    const SourceSet set = threadSource(events, QStringLiteral("!room:test"),
                                       QStringLiteral("root"), ExtractOptions{},
                                       bodyText);

    QCOMPARE(set.kind, ScopeKind::Thread);
    QCOMPARE(set.threadRootId, QStringLiteral("root"));
    QCOMPARE(ids(set), QStringList({QStringLiteral("root"),
                                    QStringLiteral("r1"),
                                    QStringLiteral("r2")}));
    QCOMPARE(set.coverage.included, 3);
    QVERIFY(!set.coverage.threadRepliesExcluded);
}

void SummarySourceTest::mainScopeFlagsThreadRoots()
{
    TimelineEvent root = message(QStringLiteral("root"), QStringLiteral("root"), 10, 0);
    root.isThreadRoot = true;
    const QList<TimelineEvent> events{root,
                                      message(QStringLiteral("e2"),
                                              QStringLiteral("plain"), 10, 1)};

    const SourceSet selected =
        selectionSource(events, {QStringLiteral("e2"), QStringLiteral("root")},
                        QStringLiteral("!room:test"), {}, ExtractOptions{},
                        bodyText);
    QVERIFY(selected.coverage.threadRepliesExcluded);

    const SourceSet fromRoot =
        fromHereSource(events, QStringLiteral("root"),
                       QStringLiteral("!room:test"), {}, ExtractOptions{},
                       bodyText);
    QVERIFY(fromRoot.coverage.threadRepliesExcluded);
}

void SummarySourceTest::selectionKeepsModelOrderAndIgnoresUnknownIds()
{
    const QList<TimelineEvent> events{
        message(QStringLiteral("e1"), QStringLiteral("one"), 10, 0),
        message(QStringLiteral("e2"), QStringLiteral("two"), 10, 1),
        message(QStringLiteral("e3"), QStringLiteral("three"), 10, 2)};

    const SourceSet set =
        selectionSource(events,
                        {QStringLiteral("e3"), QStringLiteral("missing"),
                         QStringLiteral("e1"), QStringLiteral("e1")},
                        QStringLiteral("!room:test"), {}, ExtractOptions{},
                        bodyText);

    QCOMPARE(set.kind, ScopeKind::Selection);
    QCOMPARE(ids(set), QStringList({QStringLiteral("e1"), QStringLiteral("e3")}));
    QCOMPARE(set.coverage.included, 2);
    QCOMPARE(set.coverage.scanned, 2);
    QCOMPARE(set.items.at(0).ref, QStringLiteral("m1"));
    QCOMPARE(set.items.at(1).ref, QStringLiteral("m2"));
}

void SummarySourceTest::contentHashChangesWithText()
{
    const SourceSet one = extractRows(
        QList<TimelineEvent>{message(QStringLiteral("e1"),
                                     QStringLiteral("first"), 10, 0)},
        0, 0, ScopeKind::Selection, QStringLiteral("!room:test"), {},
        ExtractOptions{}, bodyText);
    const SourceSet two = extractRows(
        QList<TimelineEvent>{message(QStringLiteral("e1"),
                                     QStringLiteral("second"), 10, 0)},
        0, 0, ScopeKind::Selection, QStringLiteral("!room:test"), {},
        ExtractOptions{}, bodyText);

    QVERIFY(!one.items.first().contentHash.isEmpty());
    QVERIFY(one.items.first().contentHash != two.items.first().contentHash);
    QCOMPARE(one.items.first().contentHash,
             QCryptographicHash::hash(one.items.first().text.toUtf8(),
                                      QCryptographicHash::Sha256));
}

void SummarySourceTest::placeholdersForMediaAndPolls()
{
    TimelineEvent image;
    image.type = TimelineEvent::Image;
    TimelineEvent video;
    video.type = TimelineEvent::Video;
    TimelineEvent audio;
    audio.type = TimelineEvent::Audio;
    TimelineEvent file;
    file.type = TimelineEvent::File;
    TimelineEvent sticker;
    sticker.type = TimelineEvent::Sticker;
    TimelineEvent location;
    location.type = TimelineEvent::Location;
    TimelineEvent poll;
    poll.type = TimelineEvent::Poll;
    poll.pollQuestion = QStringLiteral("Which one?");
    TimelineEvent text;
    text.type = TimelineEvent::TextMessage;

    QCOMPARE(placeholderFor(image), QStringLiteral("[image]"));
    QCOMPARE(placeholderFor(video), QStringLiteral("[video]"));
    QCOMPARE(placeholderFor(audio), QStringLiteral("[audio]"));
    QCOMPARE(placeholderFor(file), QStringLiteral("[file]"));
    QCOMPARE(placeholderFor(sticker), QStringLiteral("[sticker]"));
    QCOMPARE(placeholderFor(location), QStringLiteral("[location]"));
    QCOMPARE(placeholderFor(poll), QStringLiteral("Which one?"));
    QCOMPARE(placeholderFor(text), QString());
}

void SummarySourceTest::scopeLabels()
{
    QCOMPARE(scopeLabel(ScopeKind::Selection), QStringLiteral("Selected messages"));
    QCOMPARE(scopeLabel(ScopeKind::FromHere), QStringLiteral("From a message"));
    QCOMPARE(scopeLabel(ScopeKind::Unread), QStringLiteral("Unread messages"));
    QCOMPARE(scopeLabel(ScopeKind::Thread), QStringLiteral("Thread"));
}

void SummarySourceTest::coverageTextOmitsZeroParts()
{
    Coverage coverage;
    QCOMPARE(coverageText(coverage), QString());

    coverage.included = 2;
    coverage.first = at(14, 2);
    coverage.last = at(16, 40);
    QCOMPARE(coverageText(coverage),
             QStringLiteral("Covers 2 messages from 14:02 to 16:40."));

    coverage.undecryptable = 3;
    coverage.redacted = 1;
    coverage.notSent = 2;
    coverage.other = 4;
    QCOMPARE(coverageText(coverage),
             QStringLiteral("Covers 2 messages from 14:02 to 16:40. "
                            "Left out: 3 not decrypted, 1 removed, "
                            "2 not sent yet, 4 other events."));

    coverage.droppedForCap = 12;
    coverage.olderHistoryMissing = true;
    coverage.unreadStartNotLoaded = true;
    coverage.threadRepliesExcluded = true;
    QCOMPARE(coverageText(coverage),
             QStringLiteral("Covers 2 messages from 14:02 to 16:40. "
                            "Left out: 3 not decrypted, 1 removed, "
                            "2 not sent yet, 4 other events. "
                            "12 older messages were left out to stay within "
                            "the limit. "
                            "Older messages are not loaded and are not "
                            "included. "
                            "The first unread message is not loaded; this "
                            "starts at the oldest loaded message. "
                            "Thread replies are not included."));
}

void SummarySourceTest::coverageTextPluralForms()
{
    Coverage coverage;
    coverage.included = 1;
    coverage.first = at(14, 2);
    coverage.last = at(14, 2);
    QCOMPARE(coverageText(coverage),
             QStringLiteral("Covers 1 message from 14:02 to 14:02."));

    coverage.included = 2;
    QCOMPARE(coverageText(coverage),
             QStringLiteral("Covers 2 messages from 14:02 to 14:02."));

    Coverage capped;
    capped.droppedForCap = 1;
    QCOMPARE(coverageText(capped),
             QStringLiteral("1 older message was left out to stay within the "
                            "limit."));
    capped.droppedForCap = 2;
    QCOMPARE(coverageText(capped),
             QStringLiteral("2 older messages were left out to stay within "
                            "the limit."));

    Coverage other;
    other.other = 1;
    QCOMPARE(coverageText(other), QStringLiteral("Left out: 1 other event."));
    other.other = 2;
    QCOMPARE(coverageText(other), QStringLiteral("Left out: 2 other events."));

    QCOMPARE(coverageText(Coverage{}, 1),
             QStringLiteral("1 statement without a source was hidden."));
    QCOMPARE(coverageText(Coverage{}, 2),
             QStringLiteral("2 statements without a source were hidden."));
}

QTEST_GUILESS_MAIN(SummarySourceTest)
#include "SummarySourceTest.moc"
