#include "matrix/MatrixClient.h"
#include "models/TimelineModel.h"

#include <QDateTime>
#include <QTranslator>
#include <QtTest/QtTest>

namespace {
const QString kRoom = QStringLiteral("!room:example.org");

TimelineEvent textEvent(const QString &eventId, const QString &body,
                        const QString &formatted = {})
{
    TimelineEvent e;
    e.eventId = eventId;
    e.roomId = kRoom;
    e.sender = QStringLiteral("@alice:example.org");
    e.senderDisplayName = QStringLiteral("Alice");
    e.body = body;
    e.formattedBody = formatted;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(1'800'000'000'000);
    e.type = TimelineEvent::TextMessage;
    return e;
}

TimelineEvent dividerEvent()
{
    TimelineEvent e = textEvent(QStringLiteral("$divider"), QString());
    e.type = TimelineEvent::DateDivider;
    return e;
}

class ReaderFakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;
    QHash<QString, QList<TimelineEvent>> timelines;

    void prepend(const QString &roomId, const QList<TimelineEvent> &events)
    {
        timelines[roomId] = events;
        Q_EMIT eventsPrepended(roomId, events);
        QCoreApplication::processEvents();
    }
    void edit(const QString &roomId, const TimelineEvent &event)
    {
        QList<TimelineEvent> &events = timelines[roomId];
        for (TimelineEvent &existing : events)
            if (existing.eventId == event.eventId)
                existing = event;
        Q_EMIT eventEdited(roomId, event.eventId);
        QCoreApplication::processEvents();
    }
    void redact(const QString &roomId, const QString &eventId)
    {
        for (TimelineEvent &existing : timelines[roomId])
            if (existing.eventId == eventId)
                existing.redacted = true;
        Q_EMIT eventRedacted(roomId, eventId);
        QCoreApplication::processEvents();
    }

    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override
    { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void login(const QString &, const QString &, const QString &) override {}
    void logout() override {}
    bool restoreSession() override { return false; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    { return timelines.value(roomId); }
    QString displayNameFor(const QString &, const QString &id) const override
    { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override
    { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
};
}

class ReaderModeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rowsKeepMessageOrderAndSkipChrome()
    {
        ReaderFakeClient client;
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        client.prepend(kRoom, { textEvent(QStringLiteral("$one"),
                                          QStringLiteral("first")),
                                dividerEvent(),
                                textEvent(QStringLiteral("$two"),
                                          QStringLiteral("second")) });
        const QVariantList rows = model.readerRows();
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$one"));
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("body")).toString(),
                 QStringLiteral("first"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$two"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("sender")).toString(),
                 QStringLiteral("Alice"));
        QVERIFY(rows.at(0).toMap().value(QStringLiteral("permalink")).toString()
                    .startsWith(QStringLiteral("https://matrix.to/#/")));
        QVERIFY(rows.at(0).toMap().value(QStringLiteral("timestampMs"))
                    .toLongLong() > 0);
    }

    void rowsFollowTheCurrentEdit()
    {
        ReaderFakeClient client;
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        client.prepend(kRoom, { textEvent(QStringLiteral("$one"),
                                          QStringLiteral("old text")) });
        QCOMPARE(model.readerRows().constFirst().toMap()
                     .value(QStringLiteral("body")).toString(),
                 QStringLiteral("old text"));

        TimelineEvent edited = textEvent(QStringLiteral("$one"),
                                         QStringLiteral("new text"));
        edited.edited = true;
        client.edit(kRoom, edited);
        const QVariantMap row = model.readerRows().constFirst().toMap();
        QCOMPARE(row.value(QStringLiteral("body")).toString(),
                 QStringLiteral("new text"));
        QVERIFY(row.value(QStringLiteral("edited")).toBool());
    }

    void aRedactedRowStaysButItsTextIsUnavailable()
    {
        ReaderFakeClient client;
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        client.prepend(kRoom, { textEvent(QStringLiteral("$one"),
                                          QStringLiteral("secret")) });
        client.redact(kRoom, QStringLiteral("$one"));
        const QVariantList rows = model.readerRows();
        QCOMPARE(rows.size(), 1);
        const QVariantMap row = rows.constFirst().toMap();
        QVERIFY(row.value(QStringLiteral("redacted")).toBool());
        QCOMPARE(row.value(QStringLiteral("body")).toString(),
                 QStringLiteral("[message deleted]"));
        QCOMPARE(row.value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$one"));
    }

    void aFormattedSpoilerIsKeptForTheReadingView()
    {
        ReaderFakeClient client;
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        client.prepend(kRoom,
                       { textEvent(QStringLiteral("$one"),
                                   QStringLiteral("the ending"),
                                   QStringLiteral("<p><span data-mx-spoiler>"
                                                  "the ending</span></p>")) });
        const QVariantMap row = model.readerRows().constFirst().toMap();
        const QString formatted =
            row.value(QStringLiteral("formattedBody")).toString();
        QVERIFY(formatted.contains(QStringLiteral("spoiler:toggle")));
        QCOMPARE(row.value(QStringLiteral("body")).toString(),
                 QStringLiteral("the ending"));
    }

    void outOfOrderTimestampsKeepTheirTimelineOrder()
    {
        ReaderFakeClient client;
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        TimelineEvent early = textEvent(QStringLiteral("$early"),
                                        QStringLiteral("early"));
        early.timestamp = QDateTime(QDate(2020, 10, 8), QTime(21, 8));
        TimelineEvent later = textEvent(QStringLiteral("$later"),
                                        QStringLiteral("later"));
        later.timestamp = QDateTime(QDate(2020, 10, 26), QTime(12, 0));
        TimelineEvent back = textEvent(QStringLiteral("$back"),
                                       QStringLiteral("back"));
        back.timestamp = QDateTime(QDate(2020, 10, 8), QTime(22, 0));
        client.prepend(kRoom, { early, later, back });

        const QVariantList rows = model.readerRows();
        QCOMPARE(rows.size(), 3);
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$early"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$later"));
        QCOMPARE(rows.at(2).toMap().value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$back"));
        QCOMPARE(rows.at(2).toMap().value(QStringLiteral("timestampMs")).toLongLong(),
                 back.timestamp.toMSecsSinceEpoch());
    }

    void detailValuesGoThroughTheTranslator()
    {
        struct Stub : QTranslator {
            QString translate(const char *ctx, const char *src, const char *,
                              int) const override
            {
                if (QByteArray(ctx) != "TimelineModel")
                    return {};
                const QByteArray s(src);
                if (s == "Sent") return QStringLiteral("TRANSLATED sent");
                if (s == "Not encrypted") return QStringLiteral("TRANSLATED plain");
                return {};
            }
            bool isEmpty() const override { return false; }
        } stub;
        ReaderFakeClient client;
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        client.prepend(kRoom, { textEvent(QStringLiteral("$one"),
                                          QStringLiteral("hi")) });
        QCoreApplication::installTranslator(&stub);
        const QVariantMap details = model.messageDetails(QStringLiteral("$one"));
        QCoreApplication::removeTranslator(&stub);
        QCOMPARE(details.value(QStringLiteral("delivery")).toString(),
                 QStringLiteral("TRANSLATED sent"));
        QCOMPARE(details.value(QStringLiteral("encryption")).toString(),
                 QStringLiteral("TRANSLATED plain"));
        QCOMPARE(details.value(QStringLiteral("eventType")).toString(),
                 QStringLiteral("m.room.message (text)"));
    }
};

QTEST_GUILESS_MAIN(ReaderModeTest)
#include "ReaderModeTest.moc"
