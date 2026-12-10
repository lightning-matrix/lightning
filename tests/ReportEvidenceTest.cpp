#include "app/ReportEvidence.h"
#include "app/ReportComposer.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/TimelineModel.h"

#include <QScopeGuard>
#include <QTranslator>
#include <QtTest/QtTest>

#include <algorithm>

namespace {

const QString kRoom = QStringLiteral("!room:example.org");
const QString kRoot = QStringLiteral("$root:example.org");
const QString kReply = QStringLiteral("$reply:example.org");

TimelineEvent textEvent(const QString &eventId, const QString &roomId,
                        const QString &body)
{
    TimelineEvent event;
    event.eventId = eventId;
    event.itemId = QStringLiteral("uid-") + eventId;
    event.roomId = roomId;
    event.sender = QStringLiteral("@bob:example.org");
    event.senderDisplayName = QStringLiteral("Bob");
    event.body = body;
    event.type = TimelineEvent::TextMessage;
    event.status = TimelineEvent::Sent;
    event.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);
    return event;
}

class TimelineModelTranslator : public QTranslator
{
public:
    QString translate(const char *context, const char *sourceText,
                      const char *disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        if (qstrcmp(context, "TimelineModel") != 0)
            return {};
        const QString source = QString::fromUtf8(sourceText);
        if (source == QStringLiteral("Sent")
            || source == QStringLiteral("Encrypted")
            || source == QStringLiteral("Decrypted")
            || source == QStringLiteral("Unable to decrypt"))
            return QStringLiteral("translated-") + source;
        return {};
    }
};

class FakeClient : public MatrixClient
{
    Q_OBJECT
public:
    explicit FakeClient(QObject *parent = nullptr) : MatrixClient(parent) {}

    QHash<QString, QList<TimelineEvent>> timelines;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override
    {
        return QStringLiteral("@me:example.org");
    }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        return timelines.value(roomId);
    }
    QString displayNameFor(const QString &, const QString &userId) const override
    {
        return userId;
    }
    QString avatarMxcFor(const QString &, const QString &) const override
    {
        return {};
    }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    quint64 fetchUserProfile(const QString &) override { return 0; }
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
    void retryFailedSend(const QString &, const QString &) override {}
    bool supportsCancelSend() const override { return false; }
    void cancelSend(const QString &, const QString &) override {}
};

}

class ReportEvidenceTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aThreadReplyIsFoundInTheThreadModel()
    {
        FakeClient client;
        const QString threadId =
            MatrixClient::threadTimelineId(kRoom, kRoot);
        TimelineEvent root = textEvent(kRoot, threadId,
                                       QStringLiteral("thread root"));
        TimelineEvent reply = textEvent(kReply, threadId,
                                        QStringLiteral("thread reply"));
        reply.isEncrypted = true;
        reply.isDecrypted = true;
        client.timelines.insert(kRoom,
                                { textEvent(kRoot, kRoom,
                                            QStringLiteral("thread root")) });
        client.timelines.insert(threadId, { root, reply });

        TimelineModel main;
        main.setClient(&client);
        main.setRoomId(kRoom);
        TimelineModel thread;
        thread.setClient(&client);
        thread.setRoomId(threadId);

        const QList<ReportEvidenceItem> items =
            report::collectEvidence({ &main, &thread }, kRoom, kReply);
        const auto found = std::find_if(
            items.cbegin(), items.cend(), [](const ReportEvidenceItem &item) {
                return item.eventId == kReply;
            });
        QVERIFY2(found != items.cend(),
                 "the thread reply is missing from the evidence");
        QCOMPARE(found->permalink,
                 QStringLiteral("https://matrix.to/#/!room:example.org/"
                                "$reply:example.org"));
        QCOMPARE(found->text, QStringLiteral("thread reply"));
        QCOMPARE(found->preview, QStringLiteral("Bob: thread reply"));
        QVERIFY(found->encrypted);
        QVERIFY(found->includable);
    }

    void aMissingEventStillCarriesItsLink()
    {
        const QList<ReportEvidenceItem> items =
            report::collectEvidence({}, kRoom, QStringLiteral("$gone:example.org"));
        QCOMPARE(items.size(), 1);
        QCOMPARE(items.first().eventId, QStringLiteral("$gone:example.org"));
        QVERIFY2(!items.first().permalink.isEmpty(),
                 "a report without a link would send an empty message entry");
        QVERIFY(items.first().permalink.contains(
            QStringLiteral("$gone:example.org")));
        QVERIFY(items.first().permalink.startsWith(
            QStringLiteral("https://matrix.to/#/")));
    }

    void aCaptionedImageIsReferencedByTypeOnly()
    {
        FakeClient client;
        TimelineEvent media = textEvent(kReply, kRoom,
                                        QStringLiteral("a lovely caption"));
        media.type = TimelineEvent::Image;
        media.mediaFilename = QStringLiteral("photo.png");
        client.timelines.insert(kRoom, { media });
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);

        const QList<ReportEvidenceItem> items =
            report::collectEvidence({ &model }, kRoom, kReply);
        QCOMPARE(items.size(), 1);
        const ReportEvidenceItem &item = items.first();
        QVERIFY(item.includable);
        QCOMPARE(item.text, QStringLiteral("[image]"));
        QVERIFY2(!item.preview.contains(QStringLiteral("a lovely caption")),
                 "a media caption became report text");
        QVERIFY(item.preview.contains(QStringLiteral("[image]")));

        report::Evidence evidence;
        evidence.permalink = item.permalink;
        evidence.text = item.text;
        evidence.reported = true;
        const QString reason =
            report::composeReason(QStringLiteral("spam"), QString(),
                                  { evidence }, true);
        QVERIFY2(!reason.contains(QStringLiteral("a lovely caption")),
                 "a media caption reached the outgoing reason");
        QVERIFY(reason.contains(QStringLiteral("[image]")));
    }

    void aRevealedSpoilerStaysMaskedInReports()
    {
        FakeClient client;
        TimelineEvent spoil = textEvent(kReply, kRoom,
                                        QStringLiteral("the twist"));
        spoil.formattedBody = QStringLiteral(
            "<span data-mx-spoiler>the twist</span>");
        client.timelines.insert(kRoom, { spoil });
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);
        model.toggleSpoilers(kReply);
        QCOMPARE(model.copyTextForEvent(kReply), QStringLiteral("the twist"));

        const QList<ReportEvidenceItem> items =
            report::collectEvidence({ &model }, kRoom, kReply);
        QCOMPARE(items.size(), 1);
        const ReportEvidenceItem &item = items.first();
        QVERIFY(item.includable);
        QVERIFY2(!item.text.contains(QStringLiteral("the twist")),
                 "a locally revealed spoiler leaked into report text");
        QVERIFY2(!item.preview.contains(QStringLiteral("the twist")),
                 "a locally revealed spoiler leaked into the preview");

        report::Evidence evidence;
        evidence.permalink = item.permalink;
        evidence.text = item.text;
        evidence.reported = true;
        const QString reason =
            report::composeReason(QStringLiteral("spam"), QString(),
                                  { evidence }, true);
        QVERIFY2(!reason.contains(QStringLiteral("the twist")),
                 "a locally revealed spoiler reached the outgoing reason");
    }

    void anEmptyIdLocalEchoIsListedButNeverQuoted()
    {
        FakeClient client;
        TimelineEvent reported = textEvent(kRoot, kRoom,
                                           QStringLiteral("reported words"));
        TimelineEvent local = textEvent(QString(), kRoom,
                                        QStringLiteral("unsent words"));
        local.itemId = QStringLiteral("local-echo-1");
        local.isLocalEcho = true;
        local.status = TimelineEvent::Sending;
        client.timelines.insert(kRoom, { reported, local });
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);

        const QList<ReportEvidenceItem> items =
            report::collectEvidence({ &model }, kRoom, kRoot);
        QCOMPARE(items.size(), 2);
        const auto found = std::find_if(
            items.cbegin(), items.cend(), [](const ReportEvidenceItem &item) {
                return item.eventId == QStringLiteral("local-echo-1");
            });
        QVERIFY2(found != items.cend(),
                 "an empty-id local echo vanished from the checklist");
        QVERIFY(!found->includable);
        QCOMPARE(found->reason, QStringLiteral("not_sent"));
        QVERIFY2(found->text.isEmpty(),
                 "an excluded empty-id row still carries a quote");
        QVERIFY2(found->permalink.isEmpty(),
                 "an excluded empty-id row still carries an outgoing link");
        QVERIFY(!found->preview.isEmpty());
    }

    void classificationIgnoresTranslatedDetails()
    {
        TimelineModelTranslator translator;
        QCoreApplication::installTranslator(&translator);
        const auto removeTranslator = qScopeGuard([&translator] {
            QCoreApplication::removeTranslator(&translator);
        });

        FakeClient client;
        TimelineEvent secret = textEvent(kReply, kRoom,
                                         QStringLiteral("secret words"));
        secret.isEncrypted = true;
        secret.isDecrypted = true;
        client.timelines.insert(kRoom, { secret });
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);

        const QVariantMap details = model.messageDetails(kReply);
        QCOMPARE(details.value(QStringLiteral("delivery")).toString(),
                 QStringLiteral("translated-Sent"));
        QCOMPARE(details.value(QStringLiteral("encryption")).toString(),
                 QStringLiteral("translated-Encrypted"));

        const QList<ReportEvidenceItem> items =
            report::collectEvidence({ &model }, kRoom, kReply);
        QCOMPARE(items.size(), 1);
        QVERIFY2(items.first().includable,
                 "a translated delivery label excluded a sent message");
        QVERIFY2(items.first().encrypted,
                 "a translated encryption label dropped the encrypted flag");
    }

    void anExcludedRowKeepsNoQuotableText()
    {
        FakeClient client;
        TimelineEvent local = textEvent(kReply, kRoom,
                                        QStringLiteral("unsent words"));
        local.isLocalEcho = true;
        local.status = TimelineEvent::Sending;
        client.timelines.insert(kRoom, { local });
        TimelineModel model;
        model.setClient(&client);
        model.setRoomId(kRoom);

        const QList<ReportEvidenceItem> items =
            report::collectEvidence({ &model }, kRoom, kReply);
        QCOMPARE(items.size(), 1);
        const ReportEvidenceItem &item = items.first();
        QVERIFY(!item.includable);
        QCOMPARE(item.reason, QStringLiteral("not_sent"));
        QVERIFY2(item.text.isEmpty(),
                 "an excluded row still carries quotable text");
    }
};

QTEST_MAIN(ReportEvidenceTest)
#include "ReportEvidenceTest.moc"
