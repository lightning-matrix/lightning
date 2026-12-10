
#include "app/DraftStore.h"
#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "storage/SecretStore.h"
#include "threads/ThreadController.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {
constexpr int kSignalTimeoutMs = 3000;
// Seeded mock rooms: !general is unencrypted, !devs is encrypted.
const QString kPlainRoom = QStringLiteral("!general:mock.local");
const QString kEncryptedRoom = QStringLiteral("!devs:mock.local");

class DraftFakeSecretStore final : public SecretStore
{
public:
    explicit DraftFakeSecretStore(QObject *parent = nullptr)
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

QVariantMap textDraft(const QString &text)
{
    QVariantMap draft;
    draft.insert(QStringLiteral("text"), text);
    return draft;
}
}

class DraftStoreTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;

    static bool login(MockMatrixClient &client)
    {
        QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
        client.login(QStringLiteral("https://mock.local"),
                     QStringLiteral("alice"), QStringLiteral("x"));
        if (!spy.wait(kSignalTimeoutMs))
            return false;
        client.startSync();
        return true;
    }

    static void activateAccount(SettingsManager &settings,
                                const QString &userId)
    {
        settings.saveSession(QStringLiteral("https://mock.local"), userId,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("draft-store-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void imageMetadataModeDefaultsRoundTripsAndNeverReadsAsKeep()
    {
        SettingsManager settings;
        QCOMPARE(settings.imageMetadataMode(), QStringLiteral("location"));
        QSignalSpy changed(&settings, &SettingsManager::imageMetadataModeChanged);
        settings.setImageMetadataMode(QStringLiteral("all"));
        QCOMPARE(settings.imageMetadataMode(), QStringLiteral("all"));
        settings.setImageMetadataMode(QStringLiteral("keep"));
        QCOMPARE(settings.imageMetadataMode(), QStringLiteral("keep"));
        QVERIFY(changed.count() >= 2);
        settings.setImageMetadataMode(QStringLiteral("something-newer"));
        QCOMPARE(settings.imageMetadataMode(), QStringLiteral("location"));
        {
            QSettings raw;
            raw.setValue(QStringLiteral("composer/imageMetadataMode"),
                         QStringLiteral("garbage"));
            raw.sync();
        }
        QCOMPARE(settings.imageMetadataMode(), QStringLiteral("location"));
    }

    void textAsCaptionIsOnUnlessTheUserTurnedItOff()
    {
        {
            SettingsManager settings;
            QVERIFY(settings.sendTextAsCaption());
            settings.setSendTextAsCaption(false);
            QVERIFY(!settings.sendTextAsCaption());
        }
        SettingsManager reopened;
        QVERIFY(!reopened.sendTextAsCaption());
        {
            QSettings raw;
            raw.remove(QStringLiteral("composer/textAsCaption"));
            raw.sync();
        }
        QVERIFY(reopened.sendTextAsCaption());
    }

    void settingsRoundTripRequiresAnActiveAccount()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        settings.setRoomDraft(kPlainRoom, textDraft(QStringLiteral("lost")));
        QVERIFY(settings.roomDraft(kPlainRoom).isEmpty());

        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        settings.setRoomDraft(kPlainRoom, textDraft(QStringLiteral("kept")));
        QCOMPARE(settings.roomDraft(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("kept"));
        settings.setRoomDraft(kPlainRoom, {});
        QVERIFY(settings.roomDraft(kPlainRoom).isEmpty());
    }

    void encryptedAndUnknownRoomsNeverPersist()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));

        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);

        store.save(kPlainRoom, kPlainRoom, textDraft(QStringLiteral("plain")));
        store.clearMemoryDrafts();
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("plain"));

        store.save(kEncryptedRoom, kEncryptedRoom,
                   textDraft(QStringLiteral("secret sentence")));
        QCOMPARE(store.load(kEncryptedRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("secret sentence"));
        QVERIFY(settings.roomDraft(kEncryptedRoom).isEmpty());
        store.clearMemoryDrafts();
        QVERIFY(store.load(kEncryptedRoom).isEmpty());

        const QString unknown = QStringLiteral("!nowhere:mock.local");
        store.save(unknown, unknown, textDraft(QStringLiteral("limbo")));
        QVERIFY(settings.roomDraft(unknown).isEmpty());
        store.clearMemoryDrafts();
        QVERIFY(store.load(unknown).isEmpty());

        const QString fresh = QStringLiteral("!fresh:mock.local");
        QSignalSpy joined(&client, &MatrixClient::roomJoinFinished);
        client.joinRoomByIdOrAlias(fresh, {});
        QTRY_VERIFY(joined.count() >= 1);
        QVERIFY(!client.roomInfo(fresh).id.isEmpty());
        store.save(fresh, fresh, textDraft(QStringLiteral("first words")));
        QVERIFY(settings.roomDraft(fresh).isEmpty());
        QCOMPARE(store.load(fresh)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("first words"));
        store.clearMemoryDrafts();
        QVERIFY(store.load(fresh).isEmpty());
    }

    void composerSavesAndRestoresAcrossRoomSwitches()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("half-written thought"));
        composer.setRoomId(kEncryptedRoom);
        QVERIFY(composer.text().isEmpty());
        composer.setText(QStringLiteral("encrypted-room words"));
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("half-written thought"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("half-written thought"));
        composer.setRoomId(kEncryptedRoom);
        QCOMPARE(composer.text(), QStringLiteral("encrypted-room words"));
    }

    void sendAndExplicitClearRetireTheDraftEvenAgainstTheTimer()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("about to send"));
        composer.send();
        QVERIFY(composer.text().isEmpty());
        QTest::qWait(1300);
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QVERIFY(composer.text().isEmpty());

        composer.setText(QStringLiteral("typed then cleared"));
        composer.clear();
        QTest::qWait(1300);
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QVERIFY(composer.text().isEmpty());
    }

    void staleTimerCannotWriteAcrossRooms()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("room A text"));
        composer.setRoomId(kEncryptedRoom);
        QTest::qWait(1300);
        QVERIFY(store.load(kEncryptedRoom).isEmpty());
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("room A text"));
    }

    void replyTargetRestoresAndEditModeNeverSaves()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.beginReply(QStringLiteral("$target"),
                            QStringLiteral("Bob"),
                            QStringLiteral("the original"),
                            QStringLiteral("$target"));
        composer.setText(QStringLiteral("replying to that"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("replying to that"));
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$target"));
        QCOMPARE(composer.replyingToSender(), QStringLiteral("Bob"));
        QCOMPARE(composer.replyingToMediaKey(), QStringLiteral("$target"));

        composer.beginEdit(QStringLiteral("$edited"),
                           QStringLiteral("old message body"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QVERIFY(composer.text() != QStringLiteral("old message body"));
    }

    void aRedactionDropsTheReplyChipAndItsPersistedExcerpt()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.beginReply(QStringLiteral("$target"), QStringLiteral("Bob"),
                            QStringLiteral("the removed words"),
                            QStringLiteral("$target"));
        composer.setText(QStringLiteral("an answer"));
        // Leaving and re-entering the room forces the draft to disk.
        composer.setRoomId(QString());
        QCOMPARE(settings.roomDraft(kPlainRoom)
                     .value(QStringLiteral("replyToPreview")).toString(),
                 QStringLiteral("the removed words"));
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.replyingToPreview(),
                 QStringLiteral("the removed words"));

        QSignalSpy replySpy(&composer, &MessageComposer::replyStateChanged);
        Q_EMIT client.eventRedacted(kPlainRoom, QStringLiteral("$target"));
        QVERIFY(!composer.isReplying());
        QVERIFY(composer.replyingToPreview().isEmpty());
        QVERIFY(composer.replyingToMediaKey().isEmpty());
        QVERIFY(replySpy.count() >= 1);
        const QVariantMap after = settings.roomDraft(kPlainRoom);
        QVERIFY2(after.value(QStringLiteral("replyToPreview")).toString().isEmpty(),
                 "the removed excerpt stayed in the persisted draft");
        QVERIFY2(after.value(QStringLiteral("replyToEventId")).toString().isEmpty(),
                 "the removed event stayed as the draft's reply target");

        composer.beginEdit(QStringLiteral("$edited"),
                           QStringLiteral("old message body"));
        QVERIFY(composer.isEditing());
        Q_EMIT client.eventRedacted(kPlainRoom, QStringLiteral("$edited"));
        QVERIFY2(!composer.isEditing(),
                 "an edit of a removed message stayed open");

        // The Rust SDK rewrites the row instead of signalling a redaction.
        composer.beginReply(QStringLiteral("$rewritten"),
                            QStringLiteral("Bob"),
                            QStringLiteral("removed later"),
                            QStringLiteral("$rewritten"));
        QVERIFY(composer.isReplying());
        TimelineEvent rewritten;
        rewritten.eventId = QStringLiteral("$rewritten");
        rewritten.roomId = kPlainRoom;
        rewritten.redacted = true;
        Q_EMIT client.eventChangedAt(kPlainRoom, 0, rewritten);
        QVERIFY2(!composer.isReplying(),
                 "an in-place redaction left the reply chip armed");
    }

    void mentionRefsRestoreFailClosed()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);

        QVariantMap draft;
        draft.insert(QStringLiteral("text"),
                     QStringLiteral("hi @Bob and @Eve"));
        QVariantList refs;
        refs.append(QVariantMap{
            { QStringLiteral("userId"), QStringLiteral("@bob:mock.local") },
            { QStringLiteral("displayText"), QStringLiteral("@Bob") },
            { QStringLiteral("start"), 3 },
            { QStringLiteral("length"), 4 },
        });
        refs.append(QVariantMap{
            { QStringLiteral("userId"), QStringLiteral("@eve:mock.local") },
            { QStringLiteral("displayText"), QStringLiteral("@Someone") },
            { QStringLiteral("start"), 12 },
            { QStringLiteral("length"), 4 },
        });
        draft.insert(QStringLiteral("mentions"), refs);
        store.save(kPlainRoom, kPlainRoom, draft);

        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("hi @Bob and @Eve"));
        QCOMPARE(composer.mentionRanges().size(), 1);
    }

    void threadDraftsAreScopedPerThreadAndRetiredOnSend()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        ThreadController thread;
        thread.setClient(&client);
        thread.setDraftStore(&store);

        thread.openThread(kPlainRoom, QStringLiteral("$root1"));
        thread.setText(QStringLiteral("thread one draft"));
        thread.openThread(kPlainRoom, QStringLiteral("$root2"));
        QVERIFY(thread.text().isEmpty());
        thread.setText(QStringLiteral("thread two draft"));
        thread.openThread(kPlainRoom, QStringLiteral("$root1"));
        QCOMPARE(thread.text(), QStringLiteral("thread one draft"));
        thread.close();
        thread.openThread(kPlainRoom, QStringLiteral("$root1"));
        QCOMPARE(thread.text(), QStringLiteral("thread one draft"));
        thread.sendText(thread.text());
        QVERIFY(thread.text().isEmpty());
        thread.close();
        thread.openThread(kPlainRoom, QStringLiteral("$root1"));
        QVERIFY(thread.text().isEmpty());
    }

    void inlineThreadTargetsKeepPerConversationDrafts()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("room text"));
        composer.beginReply(QStringLiteral("$target"),
                            QStringLiteral("Bob"),
                            QStringLiteral("the original"),
                            QStringLiteral("$target"));

        composer.setThreadTargetRootId(QStringLiteral("$rootA"));
        QVERIFY2(composer.text().isEmpty(),
                 "the room draft followed the composer into thread A");
        QVERIFY2(composer.replyingToEventId().isEmpty(),
                 "the room's reply chip followed the composer into thread A");
        QCOMPARE(composer.draftKey(),
                 MatrixClient::threadTimelineId(kPlainRoom,
                                                QStringLiteral("$rootA")));
        composer.setText(QStringLiteral("thread A text"));

        composer.setThreadTargetRootId(QStringLiteral("$rootB"));
        QVERIFY2(composer.text().isEmpty(),
                 "thread A's draft appeared in thread B");
        composer.setText(QStringLiteral("thread B text"));

        composer.setThreadTargetRootId(QStringLiteral("$rootA"));
        QCOMPARE(composer.text(), QStringLiteral("thread A text"));

        composer.setThreadTargetRootId(QString());
        QCOMPARE(composer.text(), QStringLiteral("room text"));
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$target"));

        composer.setThreadTargetRootId(QStringLiteral("$rootB"));
        composer.setRoomId(kEncryptedRoom);
        QVERIFY(composer.threadTargetRootId().isEmpty());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("room text"));

        ThreadController thread;
        thread.setClient(&client);
        thread.setDraftStore(&store);
        thread.openThread(kPlainRoom, QStringLiteral("$rootB"));
        QCOMPARE(thread.text(), QStringLiteral("thread B text"));
    }

    void leavingEditModeRestoresThePreEditDraft()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("half-written reply"));
        composer.beginEdit(QStringLiteral("$edited"),
                           QStringLiteral("old message body"));
        QCOMPARE(composer.text(), QStringLiteral("old message body"));
        composer.cancelReplyOrEdit();
        QCOMPARE(composer.text(), QStringLiteral("half-written reply"));

        composer.beginEdit(QStringLiteral("$edited"),
                           QStringLiteral("old message body"));
        composer.setText(QStringLiteral("new message body"));
        composer.send();
        QVERIFY(!composer.isEditing());
        QCOMPARE(composer.text(), QStringLiteral("half-written reply"));
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("half-written reply"));
    }

    void accountsAreIsolated()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);

        store.save(kPlainRoom, kPlainRoom,
                   textDraft(QStringLiteral("alice draft")));
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("alice draft"));

        activateAccount(settings, QStringLiteral("@second:mock.local"));
        store.clearMemoryDrafts();
        QVERIFY(store.load(kPlainRoom).isEmpty());
        store.save(kPlainRoom, kPlainRoom,
                   textDraft(QStringLiteral("second draft")));
        settings.setActiveAccountUserId(QStringLiteral("@alice:mock.local"));
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("alice draft"));
    }

    void replyThreadRootSurvivesTheDraftRoundTrip()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.beginReply(QStringLiteral("$child"), QStringLiteral("Bob"),
                            QStringLiteral("in a thread"), QString(),
                            QStringLiteral("$root"));
        composer.setText(QStringLiteral("child reply draft"));
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$root"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$child"));
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$root"));
        QVariantMap composed = composer.composedMessage();
        QCOMPARE(composed.value(QStringLiteral("threadRootId")).toString(),
                 QStringLiteral("$root"));
        QCOMPARE(composed.value(QStringLiteral("replyToEventId")).toString(),
                 QStringLiteral("$child"));

        // A reply to the thread root is the thread itself: no separate reply.
        composer.beginReply(QStringLiteral("$root"), QStringLiteral("Bob"),
                            QStringLiteral("root"), QString(),
                            QStringLiteral("$root"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$root"));
        QVariantMap rootComposed = composer.composedMessage();
        QCOMPARE(rootComposed.value(QStringLiteral("threadRootId")).toString(),
                 QStringLiteral("$root"));
        QVERIFY(rootComposed.value(QStringLiteral("replyToEventId"))
                    .toString()
                    .isEmpty());

        // An ordinary reply restores as an ordinary reply, not a thread send.
        composer.beginReply(QStringLiteral("$plain"), QStringLiteral("Bob"),
                            QStringLiteral("hi"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$plain"));
        QVERIFY(composer.sendThreadRootId().isEmpty());
        QVERIFY(composer.composedMessage()
                    .value(QStringLiteral("threadRootId"))
                    .toString()
                    .isEmpty());

        // Cancelling clears the routing without dropping the text.
        composer.beginReply(QStringLiteral("$child"), QStringLiteral("Bob"),
                            QStringLiteral("x"), QString(),
                            QStringLiteral("$root"));
        composer.cancelReplyOrEdit();
        QVERIFY(!composer.isReplying());
        QVERIFY(composer.sendThreadRootId().isEmpty());
        QCOMPARE(composer.text(), QStringLiteral("child reply draft"));
    }

    void replyThreadRootRestoresFailClosed()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);

        // Routing metadata without a target is meaningless and must not turn
        // the restored composer into a thread send.
        QVariantMap orphan;
        orphan.insert(QStringLiteral("text"), QStringLiteral("orphan draft"));
        orphan.insert(QStringLiteral("replyThreadRootId"),
                      QStringLiteral("$root"));
        store.save(kPlainRoom, kPlainRoom, orphan);

        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("orphan draft"));
        QVERIFY(composer.replyingToEventId().isEmpty());
        QVERIFY(composer.sendThreadRootId().isEmpty());
    }

    void encryptedReplyThreadRootStaysInMemory()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kEncryptedRoom);
        composer.beginReply(QStringLiteral("$child"), QStringLiteral("Bob"),
                            QStringLiteral("x"), QString(),
                            QStringLiteral("$root"));
        composer.setText(QStringLiteral("secret child reply"));
        composer.setRoomId(kPlainRoom);
        QVERIFY(settings.roomDraft(kEncryptedRoom).isEmpty());
        composer.setRoomId(kEncryptedRoom);
        QCOMPARE(composer.text(), QStringLiteral("secret child reply"));
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$root"));
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$child"));
        QCOMPARE(store.load(kEncryptedRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("secret child reply"));
        QVERIFY(settings.roomDraft(kEncryptedRoom).isEmpty());

        store.clearMemoryDrafts();
        QVERIFY(store.load(kEncryptedRoom).isEmpty());
    }

    void mentionInsertionRearmsTheDraftDebounce()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("hi @bo"));
        QTest::qWait(1300);
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("hi @bo"));

        // No typing follows the pick, so only the insertion can rearm the save.
        composer.insertMention(QStringLiteral("@bob:mock.local"),
                               QStringLiteral("Bob"), 3, 6);
        QCOMPARE(composer.text(), QStringLiteral("hi @Bob "));
        QTest::qWait(1300);
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("hi @Bob "));
    }

    void encryptedMentionInsertionUpdatesMemoryOnly()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kEncryptedRoom);
        composer.setText(QStringLiteral("hi @bo"));
        QTest::qWait(1300);
        composer.insertMention(QStringLiteral("@bob:mock.local"),
                               QStringLiteral("Bob"), 3, 6);
        QTest::qWait(1300);
        QCOMPARE(store.load(kEncryptedRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("hi @Bob "));
        QVERIFY(settings.roomDraft(kEncryptedRoom).isEmpty());
    }

    void threadDraftRoundTripKeepsRelationAndMentions()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setThreadTargetRootId(QStringLiteral("$rootA"));
        composer.beginReply(QStringLiteral("$child"), QStringLiteral("Bob"),
                            QStringLiteral("x"));
        composer.setText(QStringLiteral("hi @bo"));
        composer.insertMention(QStringLiteral("@bob:mock.local"),
                               QStringLiteral("Bob"), 3, 6);
        QCOMPARE(composer.text(), QStringLiteral("hi @Bob "));
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$rootA"));

        composer.setThreadTargetRootId(QStringLiteral("$rootB"));
        QVERIFY(composer.text().isEmpty());
        QVERIFY(composer.mentionRanges().isEmpty());
        composer.setThreadTargetRootId(QStringLiteral("$rootA"));
        QCOMPARE(composer.text(), QStringLiteral("hi @Bob "));
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$child"));
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$rootA"));
        QCOMPARE(composer.mentionRanges().size(), 1);

        // Cancelling the reply keeps the text and the mention in the thread.
        composer.cancelReplyOrEdit();
        QVERIFY(!composer.isReplying());
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$rootA"));
        QCOMPARE(composer.text(), QStringLiteral("hi @Bob "));
        QCOMPARE(composer.mentionRanges().size(), 1);
    }

    void startingAReplyFromAnEditRestoresThePreEditDraft()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("compose draft"));
        composer.beginEdit(QStringLiteral("$edited"),
                           QStringLiteral("old message body"));
        QCOMPARE(composer.text(), QStringLiteral("old message body"));

        composer.beginReply(QStringLiteral("$child"), QStringLiteral("Bob"),
                            QStringLiteral("hi"), QString(),
                            QStringLiteral("$root"));
        QCOMPARE(composer.text(), QStringLiteral("compose draft"));
        QVERIFY(!composer.isEditing());
        QCOMPARE(composer.replyingToEventId(), QStringLiteral("$child"));
        QCOMPARE(composer.sendThreadRootId(), QStringLiteral("$root"));

        composer.setRoomId(QString());
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("compose draft"));
    }

    void startingAThreadReplyFromAnEditRestoresThePreEditDraft()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        MockMatrixClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("compose draft"));
        composer.beginEdit(QStringLiteral("$edited"),
                           QStringLiteral("old message body"));
        composer.beginThreadReply(QStringLiteral("$root"),
                                  QStringLiteral("preview"));
        QCOMPARE(composer.text(), QStringLiteral("compose draft"));
        QVERIFY(composer.inThread());
        QVERIFY(!composer.isEditing());
        QVERIFY(!composer.isReplying());
    }
};

QTEST_MAIN(DraftStoreTest)
#include "DraftStoreTest.moc"
