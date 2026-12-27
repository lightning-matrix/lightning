
#include "app/DraftStore.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "models/MessageComposer.h"
#include "models/MessageHtml.h"
#include "storage/SecretStore.h"

#include <QSettings>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {

const QString kRoom = QStringLiteral("!room:example.org");
const QString kAccount = QStringLiteral("@me:example.org");

class TestSecretStore final : public SecretStore
{
public:
    explicit TestSecretStore(QObject *parent = nullptr)
        : SecretStore(parent)
    {
    }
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

struct SendRecord {
    QString kind;
    QString roomId;
    QString target;
    QString body;
    QStringList mentionIds;
    QVariantMap spec;
    quint64 sendId = 0;
};

class RecordingClient : public MatrixClient
{
    Q_OBJECT
public:
    explicit RecordingClient(QObject *parent = nullptr) : MatrixClient(parent) {}

    QList<SendRecord> sends;
    QStringList calls;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    bool roomsVisible = true;
    bool plainEncrypted = false;
    void setPlainEncrypted(bool on)
    {
        plainEncrypted = on;
        Q_EMIT roomsChanged();
    }
    QList<RoomInfo> rooms() const override
    {
        if (!roomsVisible)
            return {};
        RoomInfo info;
        info.id = kRoom;
        info.name = QStringLiteral("Room");
        info.membership = RoomInfo::Joined;
        info.encrypted = plainEncrypted;
        info.encryptionKnown = true;
        return { info };
    }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &userId) const override
    { return userId; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    QList<bool> typingCalls;
    void sendTyping(const QString &, bool isTyping, int) override
    {
        typingCalls.append(isTyping);
    }
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

    void sendTextMessage(const QString &roomId, const QString &body) override
    {
        sends.append({ QStringLiteral("text"), roomId, {}, body, {}, {} });
    }
    void sendReply(const QString &roomId, const QString &target,
                   const QString &body) override
    {
        sends.append({ QStringLiteral("reply"), roomId, target, body, {}, {} });
    }
    void editMessage(const QString &roomId, const QString &target,
                     const QString &body) override
    {
        sends.append({ QStringLiteral("edit"), roomId, target, body, {}, {} });
    }
    void sendTextMessage(const QString &roomId, const QString &body,
                         const QStringList &mentionIds,
                         const QVariantMap &spec) override
    {
        sends.append({ QStringLiteral("text"), roomId, {}, body, mentionIds,
                       spec, textSendId() });
    }
    void sendReply(const QString &roomId, const QString &target,
                   const QString &body, const QStringList &mentionIds,
                   const QVariantMap &spec) override
    {
        sends.append({ QStringLiteral("reply"), roomId, target, body,
                       mentionIds, spec, textSendId() });
    }
    void sendThreadReplyTo(const QString &roomId, const QString &root,
                           const QString &inReplyTo, const QString &body,
                           const QStringList &mentionIds,
                           const QVariantMap &spec) override
    {
        Q_UNUSED(inReplyTo);
        sends.append({ QStringLiteral("thread"), roomId, root, body,
                       mentionIds, spec, textSendId() });
    }
    void editMessage(const QString &roomId, const QString &target,
                     const QString &body, const QStringList &mentionIds,
                     const QVariantMap &spec) override
    {
        sends.append({ QStringLiteral("edit"), roomId, target, body,
                       mentionIds, spec, textSendId() });
    }
    bool supportsMediaCaptionEdit() const override { return true; }
    void editMediaCaption(const QString &roomId, const QString &target,
                          const QString &newCaption,
                          const QStringList &mentionIds,
                          const QVariantMap &spec) override
    {
        sends.append({ QStringLiteral("captionEdit"), roomId, target,
                       newCaption, mentionIds, spec, textSendId() });
    }

    quint64 kickUser(const QString &roomId, const QString &userId,
                     const QString &reason) override
    {
        calls.append(QStringLiteral("kick|%1|%2|%3").arg(roomId, userId, reason));
        return 1;
    }
    quint64 banUser(const QString &roomId, const QString &userId,
                    const QString &reason) override
    {
        calls.append(QStringLiteral("ban|%1|%2|%3").arg(roomId, userId, reason));
        return 1;
    }
    quint64 unbanUser(const QString &roomId, const QString &userId,
                      const QString &reason) override
    {
        calls.append(QStringLiteral("unban|%1|%2|%3").arg(roomId, userId, reason));
        return 1;
    }
    quint64 inviteUsers(const QString &roomId, const QStringList &userIds) override
    {
        calls.append(QStringLiteral("invite|%1|%2")
                         .arg(roomId, userIds.join(QLatin1Char(','))));
        return 1;
    }
    quint64 setRoomTopic(const QString &roomId, const QString &topic) override
    {
        calls.append(QStringLiteral("topic|%1|%2").arg(roomId, topic));
        return 1;
    }
    quint64 setRoomName(const QString &roomId, const QString &name) override
    {
        calls.append(QStringLiteral("roomname|%1|%2").arg(roomId, name));
        return 1;
    }
    quint64 pollOp = 0;
    QStringList polls;
    quint64 createPoll(const QString &roomId, const QString &threadRootId,
                       const QString &question, const QStringList &answers,
                       const QStringList &answerIds, bool,
                       int maxSelections) override
    {
        polls.append(QStringLiteral("%1|%2|%3|%4|%5|%6").arg(
            roomId, threadRootId, question, answers.join(QLatin1Char(',')))
                         .arg(answerIds.join(QLatin1Char(',')))
                         .arg(maxSelections));
        return pollOp;
    }
    quint64 joinOp = 1;
    bool joinByAddress = false;
    bool supportsJoinByAddress() const override { return joinByAddress; }
    quint64 joinRoomByIdOrAlias(const QString &target, const QStringList &) override
    {
        calls.append(QStringLiteral("join|%1").arg(target));
        return joinOp;
    }
};

}

class SlashCommandComposerTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("slash-command-composer-test"));
    }

    void init()
    {
        QSettings().clear();
        m_client = new RecordingClient(this);
        m_composer = new MessageComposer(this);
        m_composer->setClient(m_client);
        m_composer->setRoomId(kRoom);
    }
    void cleanup()
    {
        delete m_composer;
        m_composer = nullptr;
        delete m_client;
        m_client = nullptr;
    }

    void cancellingAReplyKeepsThePickedMentions_data()
    {
        QTest::addColumn<bool>("threadChip");
        QTest::newRow("reply") << false;
        QTest::newRow("thread reply") << true;
    }

    void cancellingAReplyKeepsThePickedMentions()
    {
        QFETCH(bool, threadChip);
        if (threadChip)
            m_composer->beginThreadReply(QStringLiteral("$root"), QStringLiteral("p"));
        else
            m_composer->beginReply(QStringLiteral("$evt"), QStringLiteral("Bob"),
                                   QStringLiteral("hi"));
        m_composer->setText(QStringLiteral("hi @bo"));
        m_composer->insertMention(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob"), 3, 6);
        m_composer->setText(m_composer->text() + QStringLiteral("there"));
        QCOMPARE(m_composer->text(), QStringLiteral("hi @Bob there"));
        m_composer->cancelReplyOrEdit();
        QVERIFY(!m_composer->isReplying() && !m_composer->inThread());
        QCOMPARE(m_composer->text(), QStringLiteral("hi @Bob there"));
        QCOMPARE(m_composer->mentionRanges().size(), 1);
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        const SendRecord &s = m_client->sends.first();
        QCOMPARE(s.kind, QStringLiteral("text"));
        QCOMPARE(s.mentionIds, QStringList{ QStringLiteral("@bob:example.org") });
        QVERIFY2(s.body.contains(QStringLiteral("[@Bob](https://matrix.to/#/%40bob%3Aexample.org)")),
                 qPrintable(s.body));
    }

    void anEditOfAMentionAfterCancellingAReplyStillDropsIt()
    {
        m_composer->beginReply(QStringLiteral("$evt"), QStringLiteral("Bob"),
                               QStringLiteral("hi"));
        m_composer->setText(QStringLiteral("@bo"));
        m_composer->insertMention(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob"), 0, 3);
        m_composer->cancelReplyOrEdit();
        m_composer->setText(QStringLiteral("@Bo "));
        QVERIFY(m_composer->mentionRanges().isEmpty());
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QVERIFY(m_client->sends.first().mentionIds.isEmpty());
        QVERIFY(!m_client->sends.first().body.contains(QStringLiteral("matrix.to")));
    }

    void cancellingAnEditGivesBackTheDraftsMentionsOnly()
    {
        auto *drafts = new DraftStore(m_composer);
        drafts->setClient(m_client);
        m_composer->setDraftStore(drafts);
        m_composer->setText(QStringLiteral("hi @al"));
        m_composer->insertMention(QStringLiteral("@alice:example.org"),
                                  QStringLiteral("Alice"), 3, 6);
        m_composer->beginEdit(
            QStringLiteral("$e"),
            QStringLiteral("[Carol](https://matrix.to/#/@carol:example.org) x"));
        QCOMPARE(m_composer->mentionRanges().size(), 1);
        m_composer->cancelReplyOrEdit();
        QCOMPARE(m_composer->text(), QStringLiteral("hi @Alice "));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().mentionIds,
                 QStringList{ QStringLiteral("@alice:example.org") });
    }

    void aPollTheBackendRefusesIsNotPending()
    {
        QSignalSpy finished(m_composer, &MessageComposer::pollCreateFinished);
        QVERIFY(!m_composer->createPoll(QStringLiteral("Lunch?"),
                                        { QStringLiteral("a"), QStringLiteral("b") },
                                        false, 1));
        QCOMPARE(m_client->polls.size(), 1);
        m_client->pollOp = 7;
        QVERIFY2(m_composer->createPoll(QStringLiteral("Lunch?"),
                                        { QStringLiteral("a"), QStringLiteral("b") },
                                        false, 1),
                 "a refusal left a poll pending");
        QCOMPARE(finished.count(), 0);
    }

    void anAcceptedPollAnswersOnceForItsOwnOp()
    {
        m_client->pollOp = 7;
        QSignalSpy finished(m_composer, &MessageComposer::pollCreateFinished);
        QVERIFY(m_composer->createPoll(QStringLiteral("Lunch?"),
                                       { QStringLiteral("a"), QStringLiteral("b") },
                                       true, 2));
        QVERIFY2(!m_composer->createPoll(QStringLiteral("Lunch?"),
                                         { QStringLiteral("a"), QStringLiteral("b") },
                                         true, 2),
                 "a second poll was offered while the first was pending");
        QCOMPARE(m_client->polls,
                 QStringList{ QStringLiteral("!room:example.org||Lunch?|a,b||2") });
        Q_EMIT m_client->roomSendFinished(99, kRoom, true, QString());
        QCOMPARE(finished.count(), 0);
        Q_EMIT m_client->pollCreateQueued(7, QStringLiteral("txn-seven"));
        Q_EMIT m_client->roomSendFinished(7, kRoom, false,
                                          QStringLiteral("poll_create_rejected"));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("txn-seven"));
        Q_EMIT m_client->roomSendFinished(7, kRoom, true, QString());
        QCOMPARE(finished.count(), 1);
    }

    void anInlineThreadPollGoesToTheThread()
    {
        m_client->pollOp = 3;
        m_composer->setThreadTargetRootId(QStringLiteral("$root"));
        QVERIFY(m_composer->createPoll(QStringLiteral("Q"),
                                       { QStringLiteral("a"), QStringLiteral("b") },
                                       false, 1));
        QCOMPARE(m_client->polls,
                 QStringList{ QStringLiteral("!room:example.org|$root|Q|a,b||1") });
    }

    void aDatePollCarriesItsAnswerIds()
    {
        m_client->pollOp = 4;
        QVERIFY(m_composer->createPollWithIds(
            QStringLiteral("Q"),
            { QStringLiteral("Tue 1 Dec"), QStringLiteral("Wed 2 Dec") },
            { QStringLiteral("ltdt1.1.0"), QStringLiteral("ltdt1.2.60") },
            false, 1));
        QCOMPARE(m_client->polls,
                 QStringList{ QStringLiteral(
                     "!room:example.org||Q|Tue 1 Dec,Wed 2 Dec|"
                     "ltdt1.1.0,ltdt1.2.60|1") });
    }

    void aPollWithMismatchedAnswerIdsIsRefusedBeforeTheBackend()
    {
        m_client->pollOp = 4;
        QVERIFY2(!m_composer->createPollWithIds(
                     QStringLiteral("Q"),
                     { QStringLiteral("a"), QStringLiteral("b") },
                     { QStringLiteral("ltdt1.1.0") }, false, 1),
                 "a mismatched id list reached the backend");
        QVERIFY(m_client->polls.isEmpty());
    }

    void aRoomSwitchKeepsThePendingPollsAnswerAndALostBackendEndsIt()
    {
        m_client->pollOp = 7;
        QSignalSpy finished(m_composer, &MessageComposer::pollCreateFinished);
        QVERIFY(m_composer->createPoll(QStringLiteral("Q"),
                                       { QStringLiteral("a"), QStringLiteral("b") },
                                       false, 1));
        m_composer->setRoomId(QStringLiteral("!other:example.org"));
        QVERIFY2(!m_composer->createPoll(QStringLiteral("Q"),
                                         { QStringLiteral("a"), QStringLiteral("b") },
                                         false, 1),
                 "a room switch dropped the pending poll");
        Q_EMIT m_client->roomSendFinished(7, kRoom, true, QString());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), true);
        Q_EMIT m_client->roomSendFinished(7, kRoom, true, QString());
        QCOMPARE(finished.count(), 1);
        finished.clear();
        m_client->pollOp = 8;
        QVERIFY(m_composer->createPoll(QStringLiteral("Q"),
                                       { QStringLiteral("a"), QStringLiteral("b") },
                                       false, 1));
        Q_EMIT m_client->sendsAbandoned();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
    }

    void aSignOutOrAClientSwapAnswersThePendingPoll()
    {
        m_client->pollOp = 7;
        QSignalSpy finished(m_composer, &MessageComposer::pollCreateFinished);
        QVERIFY(m_composer->createPoll(QStringLiteral("Q"),
                                       { QStringLiteral("a"), QStringLiteral("b") },
                                       false, 1));
        m_composer->setClient(nullptr);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
        m_composer->setClient(m_client);
        QVERIFY(m_composer->createPoll(QStringLiteral("Q"),
                                       { QStringLiteral("a"), QStringLiteral("b") },
                                       false, 1));
        m_client->logout();
        QCOMPARE(finished.count(), 2);
        QCOMPARE(finished.last().first().toBool(), false);
    }

    void typingNoticesAreSentByDefault()
    {
        m_composer->setText(QStringLiteral("hello"));
        QVERIFY2(m_client->typingCalls.contains(true),
                 "the default must be unchanged: notices are sent");
    }

    void switchingTypingOffStopsTheNoticesAtTheSource()
    {
        m_composer->setTypingNotificationsEnabled(false);
        m_client->typingCalls.clear();
        m_composer->setText(QStringLiteral("hello"));
        QVERIFY2(!m_client->typingCalls.contains(true),
                 "no typing notice may leave the device while it is off");
    }

    void turningItOffMidNoticeSendsTheStopImmediately()
    {
        m_composer->setText(QStringLiteral("hello"));
        QVERIFY(m_client->typingCalls.contains(true));
        m_client->typingCalls.clear();

        m_composer->setTypingNotificationsEnabled(false);
        QCOMPARE(m_client->typingCalls.size(), 1);
        QCOMPARE(m_client->typingCalls.first(), false);
    }

    void turningItBackOnResumesWithTextAlreadyPresent()
    {
        m_composer->setTypingNotificationsEnabled(false);
        m_composer->setText(QStringLiteral("hello"));
        m_client->typingCalls.clear();

        m_composer->setTypingNotificationsEnabled(true);
        QVERIFY(m_client->typingCalls.contains(true));
    }

    void meSendsAnEmoteThroughTheCurrentContext()
    {
        m_composer->setText(QStringLiteral("/me waves"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        const SendRecord &s = m_client->sends.first();
        QCOMPARE(s.kind, QStringLiteral("text"));
        QCOMPARE(s.body, QStringLiteral("waves"));
        QCOMPARE(s.spec.value(QStringLiteral("msgtype")).toString(),
                 QStringLiteral("emote"));
        QCOMPARE(m_composer->text(), QString());
    }

    void meInsideAThreadStaysInTheThread()
    {
        m_composer->beginThreadReply(QStringLiteral("$root"),
                                     QStringLiteral("preview"));
        m_composer->setText(QStringLiteral("/me waves"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("thread"));
        QCOMPARE(m_client->sends.first().target, QStringLiteral("$root"));
        QCOMPARE(m_client->sends.first().spec
                     .value(QStringLiteral("msgtype")).toString(),
                 QStringLiteral("emote"));
    }

    void missingArgumentsRefuseWithoutDestroyingTheDraft()
    {
        m_composer->setText(QStringLiteral("/me"));
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());
        QVERIFY(!m_composer->commandError().isEmpty());
        QCOMPARE(m_composer->text(), QStringLiteral("/me"));
        m_composer->setText(QStringLiteral("/me x"));
        QVERIFY(m_composer->commandError().isEmpty());
    }

    void unknownCommandIsSentAsTextWithItsSlashIntact()
    {
        m_composer->setText(QStringLiteral("/frobnicate hard"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().body,
                 QStringLiteral("/frobnicate hard"));
        QVERIFY2(m_composer->commandError().isEmpty(),
                 "an unknown command must not raise a refusal any more");
        QCOMPARE(m_composer->text(), QString());
    }

    void aKnownCommandWithMissingArgumentsStillRefuses()
    {
        m_composer->setText(QStringLiteral("/me"));
        m_composer->send();
        QVERIFY2(m_client->sends.isEmpty(),
                 "a known command missing its argument was sent as text");
        QVERIFY(!m_composer->commandError().isEmpty());
        QCOMPARE(m_composer->text(), QStringLiteral("/me"));
    }

    void doubleSlashSendsTheLiteralSingleSlashText()
    {
        m_composer->setText(QStringLiteral("//shrug it off"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().body,
                 QStringLiteral("/shrug it off"));
        QVERIFY(m_client->sends.first().spec.isEmpty());
    }

    void shrugSendsThePlainKaomojiUnmangled()
    {
        m_composer->setText(QStringLiteral("/shrug oh well"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        const SendRecord &s = m_client->sends.first();
        QCOMPARE(s.body, QStringLiteral("oh well ¯\\_(ツ)_/¯"));
        QCOMPARE(s.spec.value(QStringLiteral("format")).toString(),
                 QStringLiteral("plain"));
    }

    void spoilerSendsAnEscapedDataMxSpoilerSpan()
    {
        m_composer->setText(QStringLiteral("/spoiler ends <b>badly</b>"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        const SendRecord &s = m_client->sends.first();
        QCOMPARE(s.body, QStringLiteral("[Spoiler]"));
        QCOMPARE(s.spec.value(QStringLiteral("format")).toString(),
                 QStringLiteral("html"));
        QCOMPARE(s.spec.value(QStringLiteral("html")).toString(),
                 QStringLiteral("<span data-mx-spoiler>"
                                "ends &lt;b&gt;badly&lt;/b&gt;</span>"));
    }

    void moderationCommandsRouteWithReasonAndSendNothing()
    {
        m_composer->setText(
            QStringLiteral("/kick @bob:example.org being rude"));
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());
        QCOMPARE(m_client->calls,
                 QStringList{ QStringLiteral(
                     "kick|!room:example.org|@bob:example.org|being rude") });
        QCOMPARE(m_composer->text(), QString());

        m_composer->setText(QStringLiteral("/ban @bob:example.org"));
        m_composer->send();
        QCOMPARE(m_client->calls.last(),
                 QStringLiteral("ban|!room:example.org|@bob:example.org|"));

        m_composer->setText(QStringLiteral("/invite @carol:example.org"));
        m_composer->send();
        QCOMPARE(m_client->calls.last(),
                 QStringLiteral("invite|!room:example.org|@carol:example.org"));
    }

    void aBadUserIdRefusesInsteadOfCallingTheServer()
    {
        m_composer->setText(QStringLiteral("/kick bob"));
        m_composer->send();
        QVERIFY(m_client->calls.isEmpty());
        QVERIFY(!m_composer->commandError().isEmpty());
        QCOMPARE(m_composer->text(), QStringLiteral("/kick bob"));
    }

    void topicRoomnameAndJoinRouteToTheirVerbs()
    {
        m_composer->setText(QStringLiteral("/topic release day"));
        m_composer->send();
        QCOMPARE(m_client->calls.last(),
                 QStringLiteral("topic|!room:example.org|release day"));

        m_composer->setText(QStringLiteral("/roomname The Bridge"));
        m_composer->send();
        QCOMPARE(m_client->calls.last(),
                 QStringLiteral("roomname|!room:example.org|The Bridge"));

        m_composer->setText(QStringLiteral("/join #matrix:example.org"));
        m_composer->send();
        QCOMPARE(m_client->calls.last(),
                 QStringLiteral("join|#matrix:example.org"));

        m_composer->setText(QStringLiteral("/join somewhere"));
        m_composer->send();
        QVERIFY(!m_composer->commandError().isEmpty());
    }

    void aFailedSlashJoinIsReportedNotSwallowed()
    {
        m_client->joinOp = 41;
        m_composer->setText(QStringLiteral("/join #gone:example.org"));
        m_composer->send();
        QVERIFY(m_composer->commandError().isEmpty());

        Q_EMIT m_client->roomJoinFinished(7, false, QString(),
                                          QStringLiteral("not_found"));
        QVERIFY(m_composer->commandError().isEmpty());

        Q_EMIT m_client->roomJoinFinished(41, false, QString(),
                                          QStringLiteral("forbidden"));
        QVERIFY(m_composer->commandError().contains(
            QStringLiteral("invite-only")));

        m_composer->setText(QStringLiteral("/join #ok:example.org"));
        m_composer->send();
        m_composer->setText(QString());
        Q_EMIT m_client->roomJoinFinished(41, true, QStringLiteral("!ok:x"),
                                          QString());
        QVERIFY(m_composer->commandError().isEmpty());

        m_client->joinOp = 0;
        m_composer->setText(QStringLiteral("/join #gone:example.org"));
        m_composer->send();
        QVERIFY(m_composer->commandError().contains(
            QStringLiteral("not supported by this backend")));

        m_client->joinByAddress = true;
        m_composer->setText(QStringLiteral("/join #down:example.org"));
        m_composer->send();
        QVERIFY(m_composer->commandError().contains(
            QStringLiteral("Could not reach the server")));
    }

    void nickAsksTheOwnerInsteadOfActingItself()
    {
        QSignalSpy asked(m_composer,
                         &MessageComposer::displayNameChangeRequested);
        m_composer->setText(QStringLiteral("/nick Lightning Fan"));
        m_composer->send();
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().first().toString(),
                 QStringLiteral("Lightning Fan"));
        QVERIFY(m_client->sends.isEmpty());
    }

    // The spec's spoiler fallback body omits the hidden text; reopening the
    // edit from it and saving would destroy that text.
    void editingAWholeSpoilerReopensAsASpoilerAndStaysOne()
    {
        m_composer->beginEdit(
            QStringLiteral("$s"), QStringLiteral("[Spoiler]"),
            shown(QStringLiteral("<span data-mx-spoiler>the secret</span>")));
        QVERIFY(m_composer->isEditing());
        QCOMPARE(m_composer->text(), QStringLiteral("/spoiler the secret"));
        m_composer->setText(QStringLiteral("/spoiler the new secret"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        const SendRecord &s = m_client->sends.first();
        QCOMPARE(s.kind, QStringLiteral("edit"));
        QCOMPARE(s.target, QStringLiteral("$s"));
        QCOMPARE(s.spec.value(QStringLiteral("html")).toString(),
                 QStringLiteral("<span data-mx-spoiler>the new secret</span>"));
    }

    void aPartlyHiddenMessageRefusesToOpenForEditing()
    {
        m_composer->beginEdit(
            QStringLiteral("$p"), QStringLiteral("look [Spoiler]"),
            shown(QStringLiteral("look <span data-mx-spoiler>here</span>")));
        QVERIFY(!m_composer->isEditing());
        QVERIFY(!m_composer->commandError().isEmpty());
        QCOMPARE(m_composer->text(), QString());
    }

    void aBodyThatDiffersFromTheFormattedTextIsNotTheSeed()
    {
        m_composer->beginEdit(QStringLiteral("$f"),
                              QStringLiteral("fallback words"),
                              shown(QStringLiteral("<em>real</em> text")));
        QCOMPARE(m_composer->text(), QStringLiteral("*real* text"));

        m_composer->cancelReplyOrEdit();
        m_composer->beginEdit(
            QStringLiteral("$l"), QStringLiteral("- a\n- **b**"),
            shown(QStringLiteral("<ul>\n<li>a</li>\n<li><strong>b</strong></li>\n</ul>")));
        QCOMPARE(m_composer->text(), QStringLiteral("- a\n- **b**"));
    }

    // The pill now shows a different name than the body was sent with; the
    // structure stays, and the mention survives under its present name.
    void aRenamedMentionDoesNotTurnTheBodyIntoAFallback()
    {
        const QString body = QStringLiteral(
            "First @Giuseppe Verdi para\n\n- item one\n- item two");
        m_composer->beginEdit(
            QStringLiteral("$m"), body,
            shown(QStringLiteral(
                "<p>First <a href=\"https://matrix.to/#/@giuseppe:hs\">"
                "@Giuseppe Verdi</a> para</p>\n<ul>\n<li>item one</li>\n"
                "<li>item two</li>\n</ul>")));
        QCOMPARE(m_composer->text(),
                 QStringLiteral("First @giuseppe para\n\n- item one\n- item two"));
        QCOMPARE(m_composer->mentionRanges().size(), 1);
    }

    void aLongFallbackParagraphKeepsItsMentionOnOneLine()
    {
        const QString words = QStringLiteral("word ").repeated(14);
        const QString html = MessageHtml::sanitize(
            QStringLiteral("<p>") + words
                + QStringLiteral("<a href=\"https://matrix.to/#/@giuseppe:hs\">"
                                 "@Giuseppe Verdi</a> and a literal &lt;b&gt; tag</p>"),
            [](const QString &) { return QStringLiteral("Giuseppe Verdi"); }, QString(),
            {}, true);
        m_composer->beginEdit(QStringLiteral("$w"), QStringLiteral("fallback"), html);
        const QString text = m_composer->text();
        QVERIFY2(!text.contains(QLatin1Char('\n')), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("\\<b")), qPrintable(text));
        QVERIFY2(!text.contains(QStringLiteral("\\\\<")), qPrintable(text));
        QCOMPARE(m_composer->mentionRanges().size(), 1);
    }

    void aSpoilerFollowedByALinkIsOnlyPartlyHidden()
    {
        m_composer->beginEdit(
            QStringLiteral("$p"), QStringLiteral("[Spoiler] link"),
            shown(QStringLiteral("<span data-mx-spoiler>a</span> "
                                 "<a href=\"https://example.org\"><span>link</span></a>")));
        QVERIFY(!m_composer->isEditing());
    }

    void markdownTogglesTheModeAndKeepsNothingToSend()
    {
        QSignalSpy asked(m_composer,
                         &MessageComposer::composerModeToggleRequested);
        m_composer->setText(QStringLiteral("/markdown"));
        m_composer->send();
        QCOMPARE(asked.size(), 1);
        QVERIFY(m_client->sends.isEmpty());
        QCOMPARE(m_composer->text(), QString());
    }

    void clearEmptiesTheComposerAndTouchesNoServer()
    {
        m_composer->setText(QStringLiteral("/clear"));
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());
        QVERIFY(m_client->calls.isEmpty());
        QCOMPARE(m_composer->text(), QString());
    }

    void anEditBeginningWithASlashIsTextBeingEditedNotACommand()
    {
        m_composer->beginEdit(QStringLiteral("$target"),
                              QStringLiteral("old body"));
        m_composer->setText(QStringLiteral("/me is edited text"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("edit"));
        QCOMPARE(m_client->sends.first().body,
                 QStringLiteral("/me is edited text"));
        QVERIFY(m_client->calls.isEmpty());
    }

    void completionsFollowTheTypedPrefixAndThePermissionMap()
    {
        m_composer->setText(QStringLiteral("/k"));
        QVariantList comps = m_composer->commandCompletions();
        QCOMPARE(comps.size(), 1);
        QCOMPARE(comps.first().toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("kick"));
        QVERIFY(comps.first().toMap().value(QStringLiteral("enabled")).toBool());

        m_composer->setCommandPermissions(
            { { QStringLiteral("kick"), false } });
        comps = m_composer->commandCompletions();
        QCOMPARE(comps.first().toMap().value(QStringLiteral("enabled")).toBool(),
                 false);
        m_composer->setText(QStringLiteral("/ban"));
        comps = m_composer->commandCompletions();
        QCOMPARE(comps.size(), 1);
        QVERIFY(comps.first().toMap().value(QStringLiteral("enabled")).toBool());
    }

    void anOversizeMessageIsRefusedAndKeepsItsText()
    {
        const QString big(70000, QLatin1Char('x'));
        m_composer->setText(big);
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());
        QCOMPARE(m_composer->text(), big);
        QVERIFY(m_composer->commandError().contains(
            QStringLiteral("too long")));

        const QString wide(25000, QChar(0x2603));
        m_composer->setText(wide);
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());

        m_composer->setText(QStringLiteral("hello"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
    }

    void anExactOptionalArgumentCommandIsMarkedSendable()
    {
        m_composer->setText(QStringLiteral("/shrug"));
        QVariantMap shrug = m_composer->commandCompletions().first().toMap();
        QVERIFY(shrug.value(QStringLiteral("exact")).toBool());
        QCOMPARE(shrug.value(QStringLiteral("requiresArgs")).toBool(), false);

        m_composer->setText(QStringLiteral("/me"));
        QVariantMap me = m_composer->commandCompletions().first().toMap();
        QVERIFY(me.value(QStringLiteral("exact")).toBool());
        QVERIFY(me.value(QStringLiteral("requiresArgs")).toBool());

        m_composer->setText(QStringLiteral("/shru"));
        QCOMPARE(m_composer->commandCompletions().first().toMap()
                     .value(QStringLiteral("exact")).toBool(), false);
    }

    // An edit goes to the timeline that holds the event, not the composer's
    // own room: the live room timeline hides threaded events, so a thread
    // reply's edit must carry the thread's timeline id.
    void anEditIsSentToTheTimelineThatHoldsTheEvent()
    {
        const QString composite =
            MatrixClient::threadTimelineId(kRoom, QStringLiteral("$root"));
        m_composer->beginEdit(QStringLiteral("$reply"),
                              QStringLiteral("before"), QString(), composite);
        m_composer->setText(QStringLiteral("after"));
        m_composer->send();
        QVERIFY(!m_client->sends.isEmpty());
        const auto edit = m_client->sends.last();
        QCOMPARE(edit.kind, QStringLiteral("edit"));
        QCOMPARE(edit.roomId, composite);

        m_client->sends.clear();
        m_composer->beginEdit(QStringLiteral("$plain"),
                              QStringLiteral("before"));
        m_composer->setText(QStringLiteral("after"));
        m_composer->send();
        QVERIFY(!m_client->sends.isEmpty());
        QCOMPARE(m_client->sends.last().roomId, kRoom);
    }

    void anEditFromTheJumpViewIsSentToTheRealRoom()
    {
        m_composer->beginEdit(
            QStringLiteral("$old"), QStringLiteral("before"), QString(),
            MatrixClient::contextTimelineId(kRoom, QStringLiteral("$old")));
        m_composer->setText(QStringLiteral("after"));
        m_composer->send();
        QVERIFY(!m_client->sends.isEmpty());
        QCOMPARE(m_client->sends.last().kind, QStringLiteral("edit"));
        QCOMPARE(m_client->sends.last().roomId, kRoom);
    }

    void anUnchangedEditSendsNothingAndLeavesEditMode()
    {
        m_composer->beginEdit(QStringLiteral("$same"),
                              QStringLiteral("unchanged"));
        QVERIFY(m_composer->isEditing());
        QCOMPARE(m_composer->editOriginalText(), QStringLiteral("unchanged"));
        m_composer->send();
        QVERIFY2(m_client->sends.isEmpty(),
                 "an unchanged edit was sent to the server");
        QVERIFY(!m_composer->isEditing());
        QCOMPARE(m_composer->text(), QString());

        m_composer->beginEdit(QStringLiteral("$changed"),
                              QStringLiteral("unchanged"));
        m_composer->setText(QStringLiteral("changed"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("edit"));
    }

    void anUnchangedRichEditSendsNothing()
    {
        m_composer->beginEdit(QStringLiteral("$rich"),
                              QStringLiteral("same body"));
        m_composer->sendPrepared(QStringLiteral("same body"), QString(),
                                 QStringList());
        QVERIFY2(m_client->sends.isEmpty(),
                 "an unchanged rich edit was sent to the server");
        QVERIFY(!m_composer->isEditing());

        m_composer->beginEdit(QStringLiteral("$rich2"),
                              QStringLiteral("same body"));
        m_composer->setText(QStringLiteral("**same body**"));
        m_composer->sendPrepared(QStringLiteral("same body"),
                                 QStringLiteral("<b>same body</b>"),
                                 QStringList());
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("edit"));

        m_client->sends.clear();
        m_composer->beginEdit(QStringLiteral("$rich3"),
                              QStringLiteral("same body"),
                              QStringLiteral("<b>same body</b>"));
        m_composer->setText(QStringLiteral("same body"));
        m_composer->sendPrepared(QStringLiteral("same body"), QString(),
                                 QStringList());
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("edit"));
    }

    void theEditBannerQuotesWhatTheMessageReadsAs()
    {
        m_composer->beginEdit(QStringLiteral("$fmt"),
                              QStringLiteral("**line one\nline two**"),
                              QStringLiteral("<strong>line one<br/>line two</strong>"));
        QCOMPARE(m_composer->editOriginalText(),
                 QStringLiteral("line one\nline two"));
        m_composer->cancelReplyOrEdit();
        QCOMPARE(m_composer->editOriginalText(), QString());
    }

    void anUnchangedSaveOfAFormattedOriginalSendsNothing_data()
    {
        QTest::addColumn<QString>("html");
        QTest::addColumn<QString>("seed");
        QTest::newRow("seedable") << QStringLiteral("<b>bold</b>")
                                  << QStringLiteral("**bold**");
        QTest::newRow("plain seed") << QStringLiteral("<ul><li><b>bold</b></li></ul>")
                                    << QStringLiteral("bold");
    }
    void anUnchangedSaveOfAFormattedOriginalSendsNothing()
    {
        QFETCH(QString, html);
        QFETCH(QString, seed);
        m_composer->beginEdit(QStringLiteral("$fmt"), QStringLiteral("bold"), html);
        QCOMPARE(m_composer->text(), seed);
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());
        QVERIFY(!m_composer->isEditing());

        m_composer->beginEdit(QStringLiteral("$fmt"), QStringLiteral("bold"), html);
        m_composer->sendPrepared(QStringLiteral("bold"), QString(), QStringList());
        QVERIFY(m_client->sends.isEmpty());

        m_composer->beginEdit(QStringLiteral("$fmt"), QStringLiteral("bold"), html);
        m_composer->setText(QStringLiteral("bold!"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("edit"));
        m_client->sends.clear();
    }

    void aHeldSendWaitsAndUndoKeepsTheText()
    {
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("typo"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 0);
        QVERIFY(m_composer->undoPending());
        QVERIFY(m_composer->text().isEmpty());
        QCOMPARE(m_composer->undoRoomId(), kRoom);
        QVERIFY(m_composer->undoRemainingMs() > 0);

        m_composer->undoPendingSend();
        QVERIFY(!m_composer->undoPending());
        QCOMPARE(m_composer->text(), QStringLiteral("typo"));
        QCOMPARE(m_client->sends.size(), 0);
    }

    void aHeldSendLeavesOnceWhenTheGraceEnds()
    {
        m_composer->setUndoSendSeconds(1);
        m_composer->setText(QStringLiteral("sent after the pause"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(m_client->sends.size(), 1, 3000);
        QVERIFY(!m_composer->undoPending());
        QCOMPARE(m_client->sends.first().body,
                 QStringLiteral("sent after the pause"));
        m_composer->undoPendingSend();
        m_composer->sendPendingNow();
        QCOMPARE(m_client->sends.size(), 1);
    }

    void sendNowDispatchesTheHeldMessageOnce()
    {
        m_composer->setUndoSendSeconds(10);
        m_composer->setText(QStringLiteral("no waiting"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 0);
        m_composer->sendPendingNow();
        QCOMPARE(m_client->sends.size(), 1);
        QVERIFY(!m_composer->undoPending());
        m_composer->sendPendingNow();
        QCOMPARE(m_client->sends.size(), 1);
    }

    void undoKeepsTextTypedDuringTheGrace()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("first"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());
        QVERIFY(m_composer->text().isEmpty());

        m_composer->setText(QStringLiteral("second"));
        QCOMPARE(m_client->sends.size(), 0);
        m_composer->undoPendingSend();
        QCOMPARE(m_composer->text(), QStringLiteral("first"));
        QCOMPARE(m_client->sends.size(), 0);
        bool found = false;
        for (const QVariant &value : drafts.versions(kRoom))
            if (value.toMap().value(QStringLiteral("text")).toString()
                == QStringLiteral("second"))
                found = true;
        QVERIFY2(found, "text typed during the grace was not kept as a version");
        m_composer->setDraftStore(nullptr);
    }

    void aHeldReplyLeavesForItsRoomAfterTheUserMovedOn()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(10);
        m_composer->beginReply(QStringLiteral("$target"), QStringLiteral("Bob"), {});
        m_composer->setText(QStringLiteral("held reply"));
        m_composer->send();
        m_composer->setRoomId(QStringLiteral("!other:example.org"));
        QVERIFY(m_composer->undoPending());
        m_composer->sendPendingNow();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.first().kind, QStringLiteral("reply"));

        // The client could not queue it: it is a draft of its own room again,
        // above what was written there since.
        drafts.save(kRoom, kRoom,
                    { { QStringLiteral("text"), QStringLiteral("written since") } });
        QSignalSpy returned(&drafts, &DraftStore::sendReturned);
        QVERIFY(m_client->sends.first().sendId != 0);
        Q_EMIT m_client->textSendFailed(m_client->sends.first().sendId);
        QTRY_COMPARE(returned.count(), 1);
        QVERIFY(m_composer->text().isEmpty());
        const QVariantMap draft = drafts.load(kRoom);
        QCOMPARE(draft.value(QStringLiteral("text")).toString(),
                 QStringLiteral("held reply\n\nwritten since"));
        QCOMPARE(draft.value(QStringLiteral("replyToEventId")).toString(),
                 QStringLiteral("$target"));
        m_composer->setDraftStore(nullptr);
        m_composer->setRoomId(kRoom);
    }

    void aRefusedTextReturnsToTheOpenComposerAboveNewText()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(0);
        m_composer->setText(QStringLiteral("refused"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QVERIFY(m_composer->text().isEmpty());
        m_composer->setText(QStringLiteral("typed since"));
        Q_EMIT m_client->textSendFailed(m_client->sends.first().sendId);
        QTRY_COMPARE(m_composer->text(), QStringLiteral("refused\n\ntyped since"));

        m_composer->setDraftStore(nullptr);
        m_composer->clear();
    }

    void onlyTheRefusedOneOfTwoEqualTextsComesBack()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(0);
        const auto send = [this](const QString &replyTo) {
            if (!replyTo.isEmpty())
                m_composer->beginReply(replyTo, QStringLiteral("Bob"), {});
            m_composer->setText(QStringLiteral("done"));
            m_composer->send();
        };
        QSignalSpy returned(&drafts, &DraftStore::sendReturned);

        // The first of two equal texts is refused after the second was queued.
        send(QStringLiteral("$target"));
        send(QString());
        QCOMPARE(m_client->sends.size(), 2);
        Q_EMIT m_client->textSendSettled(m_client->sends.at(1).sendId);
        Q_EMIT m_client->textSendFailed(m_client->sends.at(0).sendId);
        QTRY_COMPARE(returned.count(), 1);
        QCOMPARE(drafts.load(kRoom).value(QStringLiteral("replyToEventId")).toString(),
                 QStringLiteral("$target"));

        // Neither a settled text nor one the composer did not send returns.
        QCOMPARE(m_client->textSendId(), quint64(0));
        Q_EMIT m_client->textSendFailed(m_client->sends.at(1).sendId);
        Q_EMIT m_client->textSendFailed(0);
        QCoreApplication::processEvents();
        QCOMPARE(returned.count(), 1);
        m_composer->setDraftStore(nullptr);
        m_composer->clear();
    }

    void undoAfterLeavingKeepsTheDraftWrittenSince()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(10);
        m_composer->setText(QStringLiteral("held"));
        m_composer->send();
        m_composer->setText(QStringLiteral("written since"));
        m_composer->setRoomId(QStringLiteral("!other:example.org"));
        QVERIFY(m_composer->undoPending());
        m_composer->undoPendingSend();
        QCOMPARE(m_client->sends.size(), 0);
        QVERIFY(m_composer->text().isEmpty());
        QCOMPARE(drafts.load(kRoom).value(QStringLiteral("text")).toString(),
                 QStringLiteral("held\n\nwritten since"));
        m_composer->setDraftStore(nullptr);
        m_composer->setRoomId(kRoom);
    }

    void mergedDraftsKeepTheirMentions()
    {
        const auto draft = [](const QString &text, int start) {
            return QVariantMap{
                { QStringLiteral("text"), text },
                { QStringLiteral("mentions"), QVariantList{ QVariantMap{
                    { QStringLiteral("userId"), QStringLiteral("@bob:example.org") },
                    { QStringLiteral("displayText"), QStringLiteral("@Bob") },
                    { QStringLiteral("start"), start },
                    { QStringLiteral("length"), 4 } } } } };
        };
        const QVariantMap merged = DraftStore::merged(
            draft(QStringLiteral("@Bob one"), 0), draft(QStringLiteral("two @Bob"), 4));
        const QString text = merged.value(QStringLiteral("text")).toString();
        const QVariantList mentions = merged.value(QStringLiteral("mentions")).toList();
        QCOMPARE(mentions.size(), 2);
        for (const QVariant &value : mentions) {
            const QVariantMap ref = value.toMap();
            QCOMPARE(text.mid(ref.value(QStringLiteral("start")).toInt(), 4),
                     QStringLiteral("@Bob"));
        }
    }

    void anAccountSwitchKeepsAHeldSendInTheOldAccountsDrafts()
    {
        TestSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        settings.saveSession(QStringLiteral("https://mock.local"), kAccount,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
        DraftStore drafts;
        drafts.setSettings(&settings);
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("held over a switch"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());
        m_composer->setText(QStringLiteral("typed since"));

        // detachSession clears the client's rooms before loggedOut.
        m_client->roomsVisible = false;
        m_client->logout();
        QCOMPARE(m_client->sends.size(), 0);
        QCOMPARE(drafts.load(kRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("held over a switch\n\ntyped since"));
        QCOMPARE(settings.roomDraft(kRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("held over a switch\n\ntyped since"));
        QVERIFY(!m_composer->undoPending());
        m_composer->setDraftStore(nullptr);
    }

    void aSignOutRemovesTheHeldSendWithTheAccount()
    {
        TestSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        settings.saveSession(QStringLiteral("https://mock.local"), kAccount,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
        DraftStore drafts;
        drafts.setSettings(&settings);
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("held over sign out"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());

        // finishSignOut removes the account record before loggedOut.
        m_client->roomsVisible = false;
        QVERIFY(settings.clearSessionForAccount(kAccount));
        m_client->logout();
        QCOMPARE(m_client->sends.size(), 0);
        QVERIFY(drafts.load(kRoom).isEmpty());
        QVERIFY(settings.roomDraft(kRoom).isEmpty());
        QVERIFY(!m_composer->undoPending());
        m_composer->setDraftStore(nullptr);
    }

    void replacingTheClientKeepsAHeldSendAsADraft()
    {
        TestSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        settings.saveSession(QStringLiteral("https://mock.local"), kAccount,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
        DraftStore drafts;
        drafts.setSettings(&settings);
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("held over a client swap"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());

        m_composer->setClient(nullptr);
        QCOMPARE(m_client->sends.size(), 0);
        QCOMPARE(drafts.load(kRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("held over a client swap"));
        QCOMPARE(settings.roomDraft(kRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("held over a client swap"));
        QVERIFY(!m_composer->undoPending());
        m_composer->setDraftStore(nullptr);
    }

    void anEncryptionTransitionBeforeSwitchForgetsTheHeldSend()
    {
        TestSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        settings.saveSession(QStringLiteral("https://mock.local"), kAccount,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
        DraftStore drafts;
        drafts.setSettings(&settings);
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("secret held send"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());

        m_client->setPlainEncrypted(true);
        m_client->roomsVisible = false;
        m_client->logout();
        QCOMPARE(m_client->sends.size(), 0);
        QVERIFY(settings.roomDraft(kRoom).isEmpty());
        QVERIFY(drafts.versions(kRoom).isEmpty());
        for (const QVariant &value : settings.roomDrafts()) {
            const QVariantMap row = value.toMap();
            QVERIFY(!row.value(QStringLiteral("text")).toString()
                         .contains(QStringLiteral("secret held send")));
            for (const QVariant &version
                 : row.value(QStringLiteral("versions")).toList())
                QVERIFY(!version.toMap().value(QStringLiteral("text"))
                             .toString()
                             .contains(QStringLiteral("secret held send")));
        }
        m_composer->setDraftStore(nullptr);
    }

    void aHeldSendInAMemoryOnlyRoomDoesNotOutliveSignOut()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("memory only"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());

        m_client->logout();
        QCOMPARE(m_client->sends.size(), 0);
        QVERIFY(drafts.load(kRoom).isEmpty());
        QVERIFY(!m_composer->undoPending());
        m_composer->setDraftStore(nullptr);
    }

    void aHeldSendDoesNotFollowAWrongActiveAccount()
    {
        TestSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        settings.saveSession(QStringLiteral("https://mock.local"), kAccount,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
        DraftStore drafts;
        drafts.setSettings(&settings);
        drafts.setClient(m_client);
        m_composer->setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setUndoSendSeconds(5);
        m_composer->setText(QStringLiteral("held across accounts"));
        m_composer->send();
        QVERIFY(m_composer->undoPending());

        settings.saveSession(QStringLiteral("https://mock.local"),
                             QStringLiteral("@other:mock.local"),
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
        m_client->logout();
        QCOMPARE(m_client->sends.size(), 0);
        QVERIFY(drafts.load(kRoom).isEmpty());

        settings.setActiveAccountUserId(kAccount);
        QVERIFY(drafts.load(kRoom).isEmpty());
        m_composer->setDraftStore(nullptr);
    }

    void editingAMediaCaptionSupportsAddingUpdatingAndRemoving()
    {
        DraftStore drafts;
        drafts.setClient(m_client);
        m_composer->setDraftStore(&drafts);
        m_composer->setText(QStringLiteral("unfinished draft"));

        // Add a caption to a captionless image.
        m_composer->beginEdit(QStringLiteral("$img"), QString(), QString(),
                              QString(), true, QStringLiteral("cat.png"));
        QVERIFY(m_composer->isEditing());
        QVERIFY(m_composer->editingMediaCaption());
        QVERIFY(!m_composer->canRemoveCaption());
        QVERIFY(!m_composer->canSend());
        QCOMPARE(m_composer->editOriginalText(), QStringLiteral("cat.png"));
        m_composer->send();
        QVERIFY(m_client->sends.isEmpty());
        QVERIFY(m_composer->isEditing());

        m_composer->setText(QStringLiteral("sunset"));
        QVERIFY(m_composer->canSend());
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 1);
        QCOMPARE(m_client->sends.last().kind, QStringLiteral("captionEdit"));
        QCOMPARE(m_client->sends.last().roomId, kRoom);
        QCOMPARE(m_client->sends.last().target, QStringLiteral("$img"));
        QCOMPARE(m_client->sends.last().body, QStringLiteral("sunset"));
        QVERIFY(!m_composer->isEditing());
        QVERIFY(!m_composer->editingMediaCaption());
        QCOMPARE(m_composer->text(), QStringLiteral("unfinished draft"));
        m_composer->setDraftStore(nullptr);

        // Remove an existing caption by clearing the box (plain mode).
        m_composer->beginEdit(QStringLiteral("$img"),
                              QStringLiteral("old caption"), QString(),
                              QString(), true, QStringLiteral("cat.png"));
        QVERIFY(m_composer->editingMediaCaption());
        QVERIFY(m_composer->canRemoveCaption());
        QCOMPARE(m_composer->editOriginalText(), QStringLiteral("old caption"));
        m_composer->setText(QString());
        QVERIFY(m_composer->canSend());
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 2);
        QCOMPARE(m_client->sends.last().kind, QStringLiteral("captionEdit"));
        QCOMPARE(m_client->sends.last().body, QString());
        QVERIFY(m_composer->commandError().isEmpty());
        QVERIFY(!m_composer->isEditing());

        // Remove an existing caption in rich mode (sendPrepared with empty body).
        m_composer->beginEdit(QStringLiteral("$img"),
                              QStringLiteral("old caption"),
                              QStringLiteral("<p><b>old</b> caption</p>"),
                              QString(), true, QStringLiteral("cat.png"));
        m_composer->setText(QString());
        m_composer->sendPrepared(QString(), QString(), {});
        QCOMPARE(m_client->sends.size(), 3);
        QCOMPARE(m_client->sends.last().kind, QStringLiteral("captionEdit"));
        QCOMPARE(m_client->sends.last().body, QString());
        QVERIFY(!m_composer->isEditing());

        // Rich mode empty submit on a captionless media is a no-op.
        m_composer->beginEdit(QStringLiteral("$img"), QString(), QString(),
                              QString(), true, QStringLiteral("cat.png"));
        m_composer->sendPrepared(QString(), QString(), {});
        QCOMPARE(m_client->sends.size(), 3);
        QVERIFY(!m_composer->isEditing());

        // /spoiler works when editing a caption.
        m_composer->beginEdit(QStringLiteral("$img"), QStringLiteral("old"),
                              QString(), QString(), true,
                              QStringLiteral("cat.png"));
        m_composer->setText(QStringLiteral("/spoiler secret"));
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 4);
        QCOMPARE(m_client->sends.last().kind, QStringLiteral("captionEdit"));
        QVERIFY(m_client->sends.last().spec.value(QStringLiteral("html"))
                    .toString().contains(QStringLiteral("data-mx-spoiler")));

        // Regular text edits still refuse empty submissions.
        m_composer->beginEdit(QStringLiteral("$txt"), QStringLiteral("hi"),
                              QString());
        QVERIFY(!m_composer->editingMediaCaption());
        QVERIFY(!m_composer->canRemoveCaption());
        m_composer->setText(QString());
        m_composer->send();
        QCOMPARE(m_client->sends.size(), 4);
        QVERIFY(!m_composer->commandError().isEmpty());
        m_composer->cancelReplyOrEdit();
    }


private:
    static QString shown(const QString &html)
    {
        return MessageHtml::sanitize(
            html, {}, QString(),
            MessageHtml::MentionStyle{ QStringLiteral("#111111"),
                                       QStringLiteral("#222222"),
                                       QStringLiteral("#333333") },
            true);
    }

    RecordingClient *m_client = nullptr;
    MessageComposer *m_composer = nullptr;

};

QTEST_MAIN(SlashCommandComposerTest)
#include "SlashCommandComposerTest.moc"
