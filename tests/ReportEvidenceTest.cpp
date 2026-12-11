#include "app/AppController.h"
#include "app/ModerationController.h"
#include "app/ReportEvidence.h"
#include "app/ReportComposer.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/TimelineModel.h"
#include "storage/SecretStore.h"

#include <QHash>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>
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

class TestSecretStore final : public SecretStore
{
public:
    explicit TestSecretStore(QObject *parent = nullptr) : SecretStore(parent) {}

    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return QStringLiteral("test"); }
    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        m_values.insert(userId + QLatin1Char('/') + key, value);
        return true;
    }
    QString readSecret(const QString &userId,
                       const QString &key) const override
    {
        return m_values.value(userId + QLatin1Char('/') + key);
    }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        m_values.remove(userId + QLatin1Char('/') + key);
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_values.begin(); it != m_values.end();) {
            if (it.key().startsWith(prefix))
                it = m_values.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return {}; }

private:
    QHash<QString, QString> m_values;
};

class ReportEvidenceTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("report-evidence-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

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
                                "$reply:example.org?via=example.org"));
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

    void rowsAroundTheEventAreEvidence()
    {
        FakeClient client;
        TimelineModel model;
        model.setClient(&client);
        QList<TimelineEvent> events;
        for (int i = 0; i < 30; ++i)
            events.append(textEvent(QStringLiteral("$e%1").arg(i), kRoom,
                                    QStringLiteral("body $e%1").arg(i)));
        client.timelines.insert(kRoom, events);
        model.setRoomId(kRoom);
        QCOMPARE(model.rowCount(), 30);

        const QList<ReportEvidenceItem> items =
            reportEvidenceFrom(model, QStringLiteral("$e15"));
        QCOMPARE(items.size(), 21);
        QCOMPARE(items.first().eventId, QStringLiteral("$e5"));
        QCOMPARE(items.last().eventId, QStringLiteral("$e25"));
        const ReportEvidenceItem &reported = items.at(10);
        QCOMPARE(reported.eventId, QStringLiteral("$e15"));
        QCOMPARE(reported.sender, QStringLiteral("@bob:example.org"));
        QVERIFY(reported.permalink.contains(QStringLiteral("$e15")));
        QVERIFY(reported.text.contains(QStringLiteral("body $e15")));
        QVERIFY(reported.includable);
        QVERIFY(reported.reason.isEmpty());
    }

    void excludedRowsCarryTheirReason()
    {
        FakeClient client;
        TimelineModel model;
        model.setClient(&client);

        TimelineEvent redacted = textEvent(kReply, kRoom,
                                           QStringLiteral("removed body"));
        redacted.redacted = true;
        TimelineEvent crypt = textEvent(QStringLiteral("$crypt"), kRoom,
                                        QStringLiteral("secret"));
        crypt.isEncrypted = true;
        crypt.undecryptable = true;
        TimelineEvent local = textEvent(QStringLiteral("$local"), kRoom,
                                        QStringLiteral("unsent"));
        local.isLocalEcho = true;
        local.status = TimelineEvent::Sending;
        TimelineEvent state = textEvent(QStringLiteral("$state"), kRoom, QString());
        state.type = TimelineEvent::StateChange;
        TimelineEvent image = textEvent(QStringLiteral("$image"), kRoom, QString());
        image.type = TimelineEvent::Image;
        image.mediaFilename = QStringLiteral("picture.jpg");
        client.timelines.insert(kRoom,
                                { textEvent(kRoot, kRoom,
                                            QStringLiteral("reported")),
                                  redacted, crypt, local, state, image });
        model.setRoomId(kRoom);
        QCOMPARE(model.rowCount(), 6);

        const QList<ReportEvidenceItem> items =
            reportEvidenceFrom(model, kRoot);
        QCOMPARE(items.size(), 6);
        QCOMPARE(items.at(1).reason, QStringLiteral("removed"));
        QVERIFY(!items.at(1).includable);
        QCOMPARE(items.at(2).reason, QStringLiteral("not_decrypted"));
        QVERIFY(!items.at(2).includable);
        QCOMPARE(items.at(3).reason, QStringLiteral("not_sent"));
        QVERIFY(!items.at(3).includable);
        QCOMPARE(items.at(4).reason, QStringLiteral("state"));
        QVERIFY(!items.at(4).includable);
        QCOMPARE(items.at(5).text, QStringLiteral("[image]"));
        QVERIFY(items.at(5).includable);
    }

    void captionedMediaStillUsesPlaceholder()
    {
        FakeClient client;
        TimelineModel model;
        model.setClient(&client);
        TimelineEvent image = textEvent(QStringLiteral("$image"), kRoom,
                                        QStringLiteral("a caption"));
        image.type = TimelineEvent::Image;
        image.mediaFilename = QStringLiteral("picture.jpg");
        client.timelines.insert(kRoom,
                                { textEvent(kRoot, kRoom,
                                            QStringLiteral("reported")), image });
        model.setRoomId(kRoom);

        const QList<ReportEvidenceItem> items =
            reportEvidenceFrom(model, kRoot);
        QCOMPARE(items.size(), 2);
        QCOMPARE(items.at(1).text, QStringLiteral("[image]"));
        QVERIFY(!items.at(1).text.contains(QStringLiteral("a caption")));
        QVERIFY(items.at(1).includable);
    }

    void anEventOnlyInAnotherModelIsNotFoundHere()
    {
        FakeClient client;
        TimelineModel main;
        main.setClient(&client);
        client.timelines.insert(kRoom, { textEvent(QStringLiteral("$main"),
                                                   kRoom,
                                                   QStringLiteral("main")) });
        main.setRoomId(kRoom);

        FakeClient threadClient;
        TimelineModel thread;
        thread.setClient(&threadClient);
        threadClient.timelines.insert(
            kRoom, { textEvent(QStringLiteral("$thread"), kRoom,
                               QStringLiteral("thread")) });
        thread.setRoomId(kRoom);

        QVERIFY(reportEvidenceFrom(main, QStringLiteral("$thread")).isEmpty());
        const QList<ReportEvidenceItem> found =
            reportEvidenceFrom(thread, QStringLiteral("$thread"));
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().eventId, QStringLiteral("$thread"));
    }

    void encryptedRoomInfoDisclosesWithoutEncryptedRows()
    {
        AppController app(AppController::MockBackend);
        TestSecretStore secrets;
        app.settings()->setSecretStore(&secrets);
        app.settings()->saveSession(QStringLiteral("https://mock.local"),
                                    QStringLiteral("@alice:mock.local"),
                                    QStringLiteral("Alice"),
                                    QStringLiteral("alice-token-fixture"));
        app.switchToAccount(QStringLiteral("@alice:mock.local"));
        QTRY_VERIFY(!app.accountSwitching());

        auto *client = qobject_cast<MockMatrixClient *>(
            app.findChild<MatrixClient *>());
        QVERIFY(client != nullptr);
        const QString room = QStringLiteral("!general:mock.local");
        client->setRoomEncryptedForTest(room, true, true);
        app.setCurrentRoomId(room);
        QTRY_COMPARE(app.timeline()->roomId(), room);
        QTRY_VERIFY(app.timeline()->rowCount() > 0);

        auto *moderation = app.moderation();
        QVERIFY(moderation != nullptr);
        moderation->beginMessageReport(room,
                                       QStringLiteral("$not-loaded:mock.local"));
        QVERIFY(moderation->reportDraft().value(QStringLiteral("encrypted"))
                    .toBool());
        moderation->cancelReport();

        const QString plaintextEvent = app.timeline()->eventIdAt(0);
        QVERIFY(!plaintextEvent.isEmpty());
        moderation->beginMessageReport(room, plaintextEvent);
        QVERIFY(moderation->reportDraft().value(QStringLiteral("encrypted"))
                    .toBool());
        moderation->cancelReport();
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(ReportEvidenceTest)
#include "ReportEvidenceTest.moc"
