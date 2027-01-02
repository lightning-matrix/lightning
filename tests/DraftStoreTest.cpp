
#include "app/DraftStore.h"
#include "app/ScratchpadController.h"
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
// Seeded mock rooms: !general and !dm-bob are unencrypted, !devs is encrypted.
const QString kPlainRoom = QStringLiteral("!general:mock.local");
const QString kEncryptedRoom = QStringLiteral("!devs:mock.local");
const QString kDmRoom = QStringLiteral("!dm-bob:mock.local");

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

class ToggleEncryptionClient final : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool plainEncrypted = false;

    void setPlainEncrypted(bool on)
    {
        plainEncrypted = on;
        Q_EMIT roomsChanged();
    }

    QList<RoomInfo> rooms() const override
    {
        QList<RoomInfo> all = MockMatrixClient::rooms();
        if (plainEncrypted) {
            for (RoomInfo &info : all) {
                if (info.id == kPlainRoom) {
                    info.encrypted = true;
                    info.encryptionKnown = true;
                }
            }
        }
        return all;
    }
};

// Takes thread texts and lets the test decide how each one ends.
class HeldThreadClient final : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    using MockMatrixClient::sendThreadReplyTo;

    struct Text { quint64 id; QString root; QString replyTo; QString body; };
    QList<Text> texts;

    void sendThreadReplyTo(const QString &, const QString &root,
                           const QString &replyTo, const QString &body,
                           const QStringList &, const QVariantMap &) override
    {
        texts.append({ textSendId(), root, replyTo, body });
    }
};

class FileTargetClient final : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    using MockMatrixClient::sendAttachment;
    using MockMatrixClient::sendThreadAttachment;

    struct File { quint64 op; QString root; QString caption; QString replyTo; };
    QList<File> files;

    quint64 sendAttachment(const QString &, const QString &, const QString &,
                           const QString &, const QString &caption, int, int,
                           bool, qint64, const QString &replyTo) override
    {
        files.append({ ++m_nextOp, QString(), caption, replyTo });
        return m_nextOp;
    }
    quint64 sendThreadAttachment(const QString &, const QString &root,
                                 const QString &, const QString &,
                                 const QString &, const QString &caption, int,
                                 int, bool, qint64,
                                 const QString &replyTo) override
    {
        files.append({ ++m_nextOp, root, caption, replyTo });
        return m_nextOp;
    }
    void finishLast(bool ok)
    {
        Q_EMIT attachmentQueueFinished(files.constLast().op, kPlainRoom, ok,
                                       QString());
    }

private:
    quint64 m_nextOp = 900000;
};

// A composer in the plain room with a chosen thread and one file.
struct FileTargetFixture
{
    DraftFakeSecretStore secrets;
    SettingsManager settings;
    FileTargetClient client;
    DraftStore store;
    QTemporaryDir dir;
    MessageComposer composer;

    bool attach(const QString &name)
    {
        const QString path = dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("notes") != 5)
            return false;
        file.close();
        const int before = composer.attachments()->rowCount();
        composer.addAttachment(QUrl::fromLocalFile(path));
        return QTest::qWaitFor([&] {
            const auto &entries = composer.attachments()->entries();
            return entries.size() == before + 1
                && entries.constLast().state == QLatin1String("queued")
                && !entries.constLast().artifactPending;
        }, kSignalTimeoutMs);
    }
};

bool settingsContainText(SettingsManager &settings, const QString &needle)
{
    for (const QVariant &value : settings.roomDrafts()) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("text")).toString().contains(needle))
            return true;
        for (const QVariant &version : row.value(QStringLiteral("versions")).toList())
            if (version.toMap().value(QStringLiteral("text")).toString()
                    .contains(needle))
                return true;
    }
    return false;
}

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

    static bool openFixture(FileTargetFixture &f)
    {
        f.settings.setSecretStore(&f.secrets);
        activateAccount(f.settings, QStringLiteral("@alice:mock.local"));
        if (!f.dir.isValid() || !login(f.client))
            return false;
        f.store.setSettings(&f.settings);
        f.store.setClient(&f.client);
        f.composer.setClient(&f.client);
        f.composer.setDraftStore(&f.store);
        f.composer.setRoomId(kPlainRoom);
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

    void aDraftThatBecomesEncryptedTakesItsHistoryOffDisk()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        ToggleEncryptionClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("plain current"));
        QTRY_COMPARE(settings.roomDraft(kPlainRoom)
                         .value(QStringLiteral("text")).toString(),
                     QStringLiteral("plain current"));
        composer.setText(QStringLiteral("plain revised"));
        QTRY_COMPARE(settings.roomDraft(kPlainRoom)
                         .value(QStringLiteral("text")).toString(),
                     QStringLiteral("plain revised"));
        QVERIFY(store.versions(kPlainRoom).size() >= 1);
        QVERIFY(settingsContainText(settings, QStringLiteral("plain current")));

        client.plainEncrypted = true;
        composer.setText(QStringLiteral("secret current"));
        QTRY_COMPARE(store.load(kPlainRoom)
                         .value(QStringLiteral("text")).toString(),
                     QStringLiteral("secret current"));
        QVERIFY(settings.roomDraft(kPlainRoom).isEmpty());
        QVERIFY(!settingsContainText(settings, QStringLiteral("plain current")));
        QVERIFY(!settingsContainText(settings, QStringLiteral("plain revised")));
        QVERIFY(!settingsContainText(settings, QStringLiteral("secret current")));
        QVERIFY(store.versions(kPlainRoom).isEmpty());

        DraftStore reopened;
        reopened.setSettings(&settings);
        reopened.setClient(&client);
        QVERIFY(reopened.load(kPlainRoom).isEmpty());
        QVERIFY(reopened.versions(kPlainRoom).isEmpty());
        QVERIFY(!settingsContainText(settings, QStringLiteral("plain current")));
        QVERIFY(!settingsContainText(settings, QStringLiteral("plain revised")));
        QVERIFY(!settingsContainText(settings, QStringLiteral("secret current")));
    }

    void legacyDraftsResolveByRouteAndWithholdEncryptedText()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        ToggleEncryptionClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);

        settings.setRoomDraft(kPlainRoom,
                              { { QStringLiteral("text"),
                                  QStringLiteral("legacy room") } });
        const QString root = QStringLiteral("$thread-root");
        const QString threadKey =
            MatrixClient::threadTimelineId(kPlainRoom, root);
        Q_EMIT client.threadListUpdated(
            kPlainRoom,
            { QVariantMap{ { QStringLiteral("rootEventId"), root } } },
            true, false);
        settings.setRoomDraft(threadKey,
                              { { QStringLiteral("text"),
                                  QStringLiteral("legacy thread") } });

        const QVariantList shelf = store.shelf();
        bool roomSeen = false;
        bool threadSeen = false;
        for (const QVariant &value : shelf) {
            const QVariantMap row = value.toMap();
            if (row.value(QStringLiteral("draftKey")).toString() == kPlainRoom) {
                roomSeen = true;
                QCOMPARE(row.value(QStringLiteral("roomId")).toString(),
                         kPlainRoom);
            }
            if (row.value(QStringLiteral("draftKey")).toString() == threadKey) {
                threadSeen = true;
                QCOMPARE(row.value(QStringLiteral("threadRootId")).toString(),
                         root);
            }
        }
        QVERIFY(roomSeen);
        QVERIFY(threadSeen);
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("legacy room"));
        QCOMPARE(store.load(threadKey)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("legacy thread"));

        const QString encryptedThreadKey =
            MatrixClient::threadTimelineId(kEncryptedRoom, root);
        settings.setRoomDraft(encryptedThreadKey,
                              { { QStringLiteral("text"),
                                  QStringLiteral("legacy thread secret") } });
        QSignalSpy changed(&store, &DraftStore::changed);
        Q_EMIT client.threadListUpdated(
            kEncryptedRoom,
            { QVariantMap{ { QStringLiteral("rootEventId"), root } } },
            true, false);
        QVERIFY(!changed.isEmpty());
        QVERIFY(settings.roomDraft(encryptedThreadKey).isEmpty());

        settings.setRoomDraft(kEncryptedRoom,
                              { { QStringLiteral("text"),
                                  QStringLiteral("legacy secret") } });
        QVERIFY(store.load(kEncryptedRoom).isEmpty());
        QVERIFY(settings.roomDraft(kEncryptedRoom).isEmpty());
        QVERIFY(!settingsContainText(settings, QStringLiteral("legacy secret")));
        for (const QVariant &value : store.shelf())
            QVERIFY(value.toMap().value(QStringLiteral("draftKey")).toString()
                    != kEncryptedRoom);
    }

    void aKnownEncryptionTransitionPurgesPersistedDraftsWithoutAnEdit()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        ToggleEncryptionClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("persisted current"));
        QTRY_COMPARE(settings.roomDraft(kPlainRoom)
                         .value(QStringLiteral("text")).toString(),
                     QStringLiteral("persisted current"));
        composer.setText(QStringLiteral("persisted revised"));
        QTRY_COMPARE(settings.roomDraft(kPlainRoom)
                         .value(QStringLiteral("text")).toString(),
                     QStringLiteral("persisted revised"));
        QVERIFY(store.versions(kPlainRoom).size() >= 1);

        client.setPlainEncrypted(true);
        QTRY_VERIFY(settings.roomDraft(kPlainRoom).isEmpty());
        QVERIFY(!settingsContainText(settings,
                                     QStringLiteral("persisted current")));
        QVERIFY(!settingsContainText(settings,
                                     QStringLiteral("persisted revised")));
        QVERIFY(store.shelf().isEmpty());
        QVERIFY(store.versions(kPlainRoom).isEmpty());
        QVERIFY(store.load(kPlainRoom).isEmpty());

        DraftStore reopened;
        reopened.setSettings(&settings);
        reopened.setClient(&client);
        QVERIFY(reopened.shelf().isEmpty());
        QVERIFY(reopened.versions(kPlainRoom).isEmpty());
        QVERIFY(reopened.load(kPlainRoom).isEmpty());
    }

    void aThreadReplyRestoresItsExplicitThreadRoute()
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
        composer.beginReply(QStringLiteral("$in-thread"),
                            QStringLiteral("Bob"),
                            QStringLiteral("the original"),
                            QString(),
                            QStringLiteral("$thread-root"));
        composer.setText(QStringLiteral("thread reply draft"));
        composer.setRoomId(QString());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.replyingToEventId(),
                 QStringLiteral("$in-thread"));
        QCOMPARE(composer.sendThreadRootId(),
                 QStringLiteral("$thread-root"));
    }

    void replacingADraftKeepsBoundedRestorableVersions()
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
                   textDraft(QStringLiteral("one")));
        store.save(kPlainRoom, kPlainRoom,
                   textDraft(QStringLiteral("two")));
        store.save(kPlainRoom, kPlainRoom,
                   textDraft(QStringLiteral("three")));
        const QVariantList versions = store.versions(kPlainRoom);
        QCOMPARE(versions.size(), 2);
        QCOMPARE(versions.at(0).toMap().value(QStringLiteral("text")).toString(),
                 QStringLiteral("two"));
        QVERIFY(store.restoreVersion(kPlainRoom, 0));
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("two"));
        QCOMPARE(store.versions(kPlainRoom)
                     .at(0).toMap().value(QStringLiteral("text")).toString(),
                 QStringLiteral("three"));

        for (int i = 0; i < DraftStore::kMaxVersions + 4; ++i)
            store.save(kPlainRoom, kPlainRoom,
                       textDraft(QStringLiteral("draft %1").arg(i)));
        QCOMPARE(store.versions(kPlainRoom).size(), DraftStore::kMaxVersions);
    }

    void theShelfListsRoomAndThreadDraftsMostRecentFirst()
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
                   textDraft(QStringLiteral("room draft")));
        QTest::qWait(5);
        const QString threadKey = MatrixClient::threadTimelineId(
            kPlainRoom, QStringLiteral("$root"));
        store.save(threadKey, kPlainRoom,
                   textDraft(QStringLiteral("thread draft")));
        const QVariantList shelf = store.shelf();
        QCOMPARE(shelf.size(), 2);
        QCOMPARE(shelf.at(0).toMap().value(QStringLiteral("draftKey")).toString(),
                 threadKey);
        QCOMPARE(shelf.at(1).toMap().value(QStringLiteral("draftKey")).toString(),
                 kPlainRoom);
        QVERIFY(shelf.at(0).toMap().value(QStringLiteral("updatedAt")).toLongLong()
                > 0);

        settings.clearSessionForAccount(QStringLiteral("@alice:mock.local"));
        store.clearMemoryDrafts();
        QVERIFY(store.shelf().isEmpty());
        QVERIFY(store.versions(kPlainRoom).isEmpty());
    }

    void anEncryptedDraftsHistoryStaysInMemory()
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

        store.save(kEncryptedRoom, kEncryptedRoom,
                   textDraft(QStringLiteral("first secret")));
        store.save(kEncryptedRoom, kEncryptedRoom,
                   textDraft(QStringLiteral("second secret")));
        QCOMPARE(store.versions(kEncryptedRoom).size(), 1);
        store.clearMemoryDrafts();
        QVERIFY(store.versions(kEncryptedRoom).isEmpty());
        QVERIFY(store.load(kEncryptedRoom).isEmpty());
        QVERIFY(!settings.roomDrafts().contains(QVariantMap{
            { QStringLiteral("text"), QStringLiteral("second secret") } }));
    }

    void insertingAMentionRestartsTheIdleDraftSave()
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
        QTRY_COMPARE_WITH_TIMEOUT(store.load(kPlainRoom)
                                      .value(QStringLiteral("text"))
                                      .toString(),
                                  QStringLiteral("hi @bo"), 3000);
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("mentions"))
                     .toList()
                     .size(),
                 0);
        composer.insertMention(QStringLiteral("@bob:mock.local"),
                               QStringLiteral("Bob"), 3, 6);
        QTRY_COMPARE_WITH_TIMEOUT(store.load(kPlainRoom)
                                      .value(QStringLiteral("mentions"))
                                      .toList()
                                      .size(),
                                  1, 3000);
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

    void scratchpadPersistsPerAccountAndReloadsOnAccountSwitch()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);

        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setScratchpadText(QStringLiteral("typed while signed out"));
        QCOMPARE(pad.scratchpadText(),
                 QStringLiteral("typed while signed out"));
        QVERIFY(settings.scratchpadText().isEmpty());

        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        QCOMPARE(pad.scratchpadText(), QString());
        pad.setScratchpadText(QStringLiteral("alice note"));
        QCOMPARE(settings.scratchpadText(), QStringLiteral("alice note"));

        activateAccount(settings, QStringLiteral("@second:mock.local"));
        QCOMPARE(pad.scratchpadText(), QString());
        pad.setScratchpadText(QStringLiteral("second note"));
        QCOMPARE(settings.scratchpadText(), QStringLiteral("second note"));

        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        QCOMPARE(pad.scratchpadText(), QStringLiteral("alice note"));
        QCOMPARE(settings.scratchpadText(), QStringLiteral("alice note"));
    }

    void moveToDraftCreatesAReviewedDraftInTheChosenRoom()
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
        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setClient(&client);
        pad.setDrafts(&store);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);
        composer.setRoomId(kEncryptedRoom);
        composer.setText(QStringLiteral("encrypted words"));

        const int sendsBefore = client.property("roomTextSends").toInt();
        pad.setScratchpadText(QStringLiteral("note for general"));
        QVERIFY(pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.moveRefusal(), QString());
        QVERIFY(pad.lastMoveDraftPersisted());
        QCOMPARE(pad.scratchpadText(), QString());
        QCOMPARE(client.property("roomTextSends").toInt(), sendsBefore);
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("note for general"));
        QCOMPARE(settings.roomDraft(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("note for general"));

        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.text(), QStringLiteral("note for general"));
        QCOMPARE(composer.replyingToEventId(), QString());
        composer.send();
        QCOMPARE(client.property("roomTextSends").toInt(), sendsBefore + 1);
        QVERIFY(composer.text().isEmpty());
        QVERIFY(store.load(kPlainRoom).isEmpty());
        QCOMPARE(pad.scratchpadText(), QString());
    }

    void moveToDraftStagesIntoTheOpenRoomsComposer()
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
        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setClient(&client);
        pad.setDrafts(&store);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);
        pad.setComposer(&composer);

        composer.setRoomId(kPlainRoom);
        QVERIFY(composer.text().isEmpty());
        pad.setScratchpadText(QStringLiteral("staged note"));
        QVERIFY(pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.moveRefusal(), QString());
        QVERIFY(pad.lastMoveDraftPersisted());
        QCOMPARE(pad.scratchpadText(), QString());
        QCOMPARE(composer.text(), QStringLiteral("staged note"));
        QTest::qWait(1300);
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("staged note"));
        QCOMPARE(settings.roomDraft(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("staged note"));
    }

    void moveToDraftRefusesABusyOpenComposerAndKeepsTheNote()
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
        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setClient(&client);
        pad.setDrafts(&store);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);
        pad.setComposer(&composer);

        composer.setRoomId(kPlainRoom);
        composer.setText(QStringLiteral("already writing"));
        pad.setScratchpadText(QStringLiteral("keep me"));
        QVERIFY(!pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.moveRefusal(), QStringLiteral("composer-busy"));
        QCOMPARE(pad.scratchpadText(), QStringLiteral("keep me"));
        QCOMPARE(composer.text(), QStringLiteral("already writing"));

        composer.clear();
        composer.beginReply(QStringLiteral("$t"), QStringLiteral("Bob"),
                            QStringLiteral("the original"),
                            QStringLiteral("$t"));
        QVERIFY(!pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.moveRefusal(), QStringLiteral("composer-busy"));
        QCOMPARE(pad.scratchpadText(), QStringLiteral("keep me"));

        composer.cancelReplyOrEdit();
        QVERIFY(pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.scratchpadText(), QString());
        QCOMPARE(composer.text(), QStringLiteral("keep me"));
        QTest::qWait(1300);

        // A thread-targeted message box is not the room draft either.
        pad.setScratchpadText(QStringLiteral("keep me two"));
        composer.setThreadTargetRootId(QStringLiteral("$rootA"));
        QVERIFY(!pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.moveRefusal(), QStringLiteral("composer-busy"));
        QCOMPARE(pad.scratchpadText(), QStringLiteral("keep me two"));
        QCOMPARE(store.load(kPlainRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("keep me"));
    }

    void moveToDraftIntoEncryptedRoomNeverPersistsPlainText()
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
        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setClient(&client);
        pad.setDrafts(&store);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        pad.setScratchpadText(QStringLiteral("secret scratch sentence"));
        QVERIFY(pad.moveToRoomDraft(kEncryptedRoom));
        QCOMPARE(pad.moveRefusal(), QString());
        QVERIFY2(!pad.lastMoveDraftPersisted(),
                 "an encrypted-room draft reads as persisted, so the panel "
                 "promises it survives a restart");
        QVERIFY(settings.roomDraft(kEncryptedRoom).isEmpty());
        QCOMPARE(pad.scratchpadText(), QString());
        QCOMPARE(store.load(kEncryptedRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("secret scratch sentence"));

        composer.setRoomId(kEncryptedRoom);
        QCOMPARE(composer.text(), QStringLiteral("secret scratch sentence"));
        QCOMPARE(composer.replyingToEventId(), QString());
        store.clearMemoryDrafts();
        QVERIFY(store.load(kEncryptedRoom).isEmpty());
        QVERIFY(store.load(kEncryptedRoom).isEmpty());
    }

    void moveToDraftRefusesEmptyTextUnknownRoomsAndSignedOut()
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
        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setClient(&client);
        pad.setDrafts(&store);

        QVERIFY(!pad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(pad.moveRefusal(), QStringLiteral("empty-note"));
        pad.setScratchpadText(QStringLiteral("kept note"));
        QVERIFY(!pad.moveToRoomDraft(QStringLiteral("!nowhere:mock.local")));
        QCOMPARE(pad.moveRefusal(), QStringLiteral("unknown-room"));
        QCOMPARE(pad.scratchpadText(), QStringLiteral("kept note"));

        ScratchpadController signedOutPad;
        signedOutPad.setSettings(&settings);
        signedOutPad.setScratchpadText(QStringLiteral("no session"));
        QVERIFY(!signedOutPad.moveToRoomDraft(kPlainRoom));
        QCOMPARE(signedOutPad.moveRefusal(), QStringLiteral("signed-out"));
        QCOMPARE(signedOutPad.scratchpadText(), QStringLiteral("no session"));
    }

    void moveToDraftNeverReplacesAnExistingDraftInTheTargetRoom()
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
        ScratchpadController pad;
        pad.setSettings(&settings);
        pad.setClient(&client);
        pad.setDrafts(&store);

        // The target room's own draft is someone's unsent reply.
        QVariantMap existing;
        existing.insert(QStringLiteral("text"),
                        QStringLiteral("half-written reply"));
        existing.insert(QStringLiteral("replyToEventId"),
                        QStringLiteral("$target"));
        existing.insert(QStringLiteral("replyToSender"),
                        QStringLiteral("Bob"));
        existing.insert(QStringLiteral("replyToPreview"),
                        QStringLiteral("the original"));
        store.save(kDmRoom, kDmRoom, existing);

        pad.setScratchpadText(QStringLiteral("note for bob"));
        QVERIFY(!pad.moveToRoomDraft(kDmRoom));
        QCOMPARE(pad.moveRefusal(), QStringLiteral("target-has-draft"));
        QCOMPARE(pad.scratchpadText(), QStringLiteral("note for bob"));

        const QVariantMap kept = store.load(kDmRoom);
        QCOMPARE(kept.value(QStringLiteral("text")).toString(),
                 QStringLiteral("half-written reply"));
        QCOMPARE(kept.value(QStringLiteral("replyToEventId")).toString(),
                 QStringLiteral("$target"));
        QCOMPARE(kept.value(QStringLiteral("replyToSender")).toString(),
                 QStringLiteral("Bob"));
        QCOMPARE(kept.value(QStringLiteral("replyToPreview")).toString(),
                 QStringLiteral("the original"));

        // Once that draft is sent/cleared the note may go there.
        store.clear(kDmRoom);
        QVERIFY(pad.moveToRoomDraft(kDmRoom));
        QCOMPARE(pad.scratchpadText(), QString());
        QCOMPARE(store.load(kDmRoom)
                     .value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("note for bob"));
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

    void aChosenThreadIsForOneMessageAndComesBackWithAFailedOne()
    {
        DraftFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        HeldThreadClient client;
        QVERIFY(login(client));
        DraftStore store;
        store.setSettings(&settings);
        store.setClient(&client);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);
        composer.setRoomId(kPlainRoom);
        const QString rootA = QStringLiteral("$rootA");
        const QString rootB = QStringLiteral("$rootB");

        composer.setText(QStringLiteral("for A"));
        composer.chooseThreadTarget(rootA);
        QCOMPARE(composer.text(), QStringLiteral("for A"));
        QCOMPARE(composer.draftKey(), kPlainRoom);
        composer.send();
        QCOMPARE(client.texts.size(), 1);
        QCOMPARE(client.texts.constFirst().root, rootA);
        QCOMPARE(client.roomTextSendsForTest(), 0);
        QCOMPARE(composer.sendThreadRootId(), QString());
        QVERIFY(composer.text().isEmpty());

        // Refused while the box is idle, with another thread chosen meanwhile.
        composer.chooseThreadTarget(rootB);
        Q_EMIT client.textSendFailed(client.texts.constFirst().id);
        QTRY_COMPARE(composer.text(), QStringLiteral("for A"));
        QCOMPARE(composer.sendThreadRootId(), rootA);

        // Refused after something was typed for the room: both texts stay, and
        // neither may reach the room from here.
        composer.send();
        QCOMPARE(client.texts.size(), 2);
        composer.setText(QStringLiteral("for the room"));
        Q_EMIT client.textSendFailed(client.texts.constLast().id);
        QTRY_VERIFY(composer.text().contains(QStringLiteral("for A")));
        QVERIFY(composer.text().contains(QStringLiteral("for the room")));
        QCOMPARE(composer.sendThreadRootId(), rootA);
        QCOMPARE(client.roomTextSendsForTest(), 0);

        // Another room has neither the draft nor the destination.
        composer.setRoomId(kEncryptedRoom);
        QCOMPARE(composer.sendThreadRootId(), QString());
        QVERIFY(composer.text().isEmpty());
        composer.setRoomId(kPlainRoom);
        QCOMPARE(composer.sendThreadRootId(), rootA);

        // A reply goes where its message is; cancelling it brings A back.
        composer.beginReply(QStringLiteral("$plain"), QStringLiteral("Bob"),
                            QStringLiteral("hi"));
        QCOMPARE(composer.sendThreadRootId(), QString());
        composer.cancelReplyOrEdit();
        QCOMPARE(composer.sendThreadRootId(), rootA);
        composer.beginReply(QStringLiteral("$inB"), QStringLiteral("Bob"),
                            QStringLiteral("hi"), QString(), rootB);
        QCOMPARE(composer.sendThreadRootId(), rootB);
        composer.chooseThreadTarget(rootA);
        QVERIFY(!composer.isReplying());
        QCOMPARE(composer.sendThreadRootId(), rootA);

        // A room command is no message, so it does not use the choice up.
        composer.setText(QStringLiteral("/topic new topic"));
        composer.send();
        QCOMPARE(composer.sendThreadRootId(), rootA);
        composer.setText(QStringLiteral("/me waves"));
        composer.send();
        QCOMPARE(client.texts.size(), 3);
        QCOMPARE(client.texts.constLast().root, rootA);
        QCOMPARE(composer.sendThreadRootId(), QString());

        // Undo brings the text back together with its thread.
        composer.setUndoSendSeconds(10);
        composer.setText(QStringLiteral("held"));
        composer.chooseThreadTarget(rootB);
        composer.send();
        QCOMPARE(composer.sendThreadRootId(), QString());
        composer.undoPendingSend();
        QCOMPARE(composer.text(), QStringLiteral("held"));
        QCOMPARE(composer.sendThreadRootId(), rootB);
        QCOMPARE(client.texts.size(), 3);
    }

    void aFileStagedForAThreadKeepsItAcrossARoomSwitch()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        const QString rootA = QStringLiteral("$rootA");
        f.composer.chooseThreadTarget(rootA);
        QVERIFY(f.attach(QStringLiteral("notes.txt")));

        f.composer.setRoomId(kEncryptedRoom);
        QCOMPARE(f.composer.sendThreadRootId(), QString());
        QVERIFY(!f.composer.hasAttachments());
        f.composer.setRoomId(kPlainRoom);
        QCOMPARE(f.composer.sendThreadRootId(), rootA);
        f.composer.send();
        QCOMPARE(f.client.files.size(), 1);
        QCOMPARE(f.client.files.constLast().root, rootA);
        f.client.finishLast(true);
        QCOMPARE(f.composer.sendThreadRootId(), QString());

        // Choosing the room afterwards still wins over what the file carries.
        f.composer.chooseThreadTarget(rootA);
        QVERIFY(f.attach(QStringLiteral("more.txt")));
        f.composer.setRoomId(kEncryptedRoom);
        f.composer.setRoomId(kPlainRoom);
        f.composer.chooseThreadTarget(QString());
        f.composer.send();
        QCOMPARE(f.client.files.size(), 2);
        QCOMPARE(f.client.files.constLast().root, QString());
    }

    void retryOfAThreadFileLeavesTheRoomTextAlone()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        f.composer.setSendTextAsCaption(true);
        const QString rootA = QStringLiteral("$rootA");
        f.composer.chooseThreadTarget(rootA);
        QVERIFY(f.attach(QStringLiteral("notes.txt")));
        f.composer.send();
        QCOMPARE(f.client.files.size(), 1);
        QCOMPARE(f.composer.sendThreadRootId(), QString());
        f.composer.setText(QStringLiteral("for the room"));
        f.client.finishLast(false);
        QCOMPARE(f.composer.sendThreadRootId(), QString());

        f.composer.retryAttachment(0);
        QCOMPARE(f.client.files.size(), 2);
        QCOMPARE(f.client.files.constLast().root, rootA);
        QCOMPARE(f.client.files.constLast().caption, QString());
        QCOMPARE(f.composer.text(), QStringLiteral("for the room"));
        QCOMPARE(f.client.roomTextSendsForTest(), 0);

        // Send with such a file waiting: the text is no caption for it.
        f.client.finishLast(false);
        f.composer.attachments()->retryAt(0);
        f.composer.send();
        QCOMPARE(f.client.files.size(), 3);
        QCOMPARE(f.client.files.constLast().root, rootA);
        QCOMPARE(f.client.files.constLast().caption, QString());
        QCOMPARE(f.client.roomTextSendsForTest(), 1);
    }

    void retryFollowsAPlaceChosenAfterTheFailure()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        const QString rootA = QStringLiteral("$rootA");
        const QString rootB = QStringLiteral("$rootB");
        QVERIFY(f.attach(QStringLiteral("notes.txt")));
        f.composer.send();
        QCOMPARE(f.client.files.constLast().root, QString());
        f.client.finishLast(false);

        f.composer.chooseThreadTarget(rootA);
        f.composer.retryAttachment(0);
        QCOMPARE(f.client.files.size(), 2);
        QCOMPARE(f.client.files.constLast().root, rootA);
        f.client.finishLast(false);
        QCOMPARE(f.composer.sendThreadRootId(), rootA);

        f.composer.chooseThreadTarget(rootB);
        f.composer.retryAttachment(0);
        QCOMPARE(f.client.files.size(), 3);
        QCOMPARE(f.client.files.constLast().root, rootB);

        // A choice made while the file was on its way is for the next message.
        f.composer.chooseThreadTarget(rootA);
        f.client.finishLast(false);
        QCOMPARE(f.composer.sendThreadRootId(), rootA);
        f.composer.retryAttachment(0);
        QCOMPARE(f.client.files.size(), 4);
        QCOMPARE(f.client.files.constLast().root, rootB);
        QCOMPARE(f.composer.sendThreadRootId(), rootA);
    }

    void aStagedFileStillFollowsAReplyAfterARoomSwitch()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        f.composer.chooseThreadTarget(QStringLiteral("$rootA"));
        QVERIFY(f.attach(QStringLiteral("notes.txt")));
        f.composer.setRoomId(kEncryptedRoom);
        f.composer.setRoomId(kPlainRoom);
        f.composer.beginReply(QStringLiteral("$plain"), QStringLiteral("Bob"),
                              QStringLiteral("hi"));
        QCOMPARE(f.composer.sendThreadRootId(), QString());
        f.composer.send();
        QCOMPARE(f.client.files.size(), 1);
        QCOMPARE(f.client.files.constLast().root, QString());
        QCOMPARE(f.client.files.constLast().replyTo, QStringLiteral("$plain"));
    }

    void undoOfARoomTextLeavesAStagedFileInItsThread()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        f.composer.setUndoSendSeconds(10);
        const QString rootA = QStringLiteral("$rootA");
        f.composer.setText(QStringLiteral("room text"));
        f.composer.send();
        f.composer.chooseThreadTarget(rootA);
        QVERIFY(f.attach(QStringLiteral("notes.txt")));
        f.composer.undoPendingSend();
        QCOMPARE(f.composer.text(), QStringLiteral("room text"));
        QCOMPARE(f.composer.sendThreadRootId(), QString());
        f.composer.send();
        QCOMPARE(f.client.files.size(), 1);
        QCOMPARE(f.client.files.constLast().root, rootA);
        QCOMPARE(f.client.roomTextSendsForTest(), 1);
    }

    void undoOfAThreadTextLeavesARoomFileInTheRoom()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        f.composer.setUndoSendSeconds(10);
        const QString rootA = QStringLiteral("$rootA");
        f.composer.chooseThreadTarget(rootA);
        f.composer.setText(QStringLiteral("thread text"));
        f.composer.send();
        QCOMPARE(f.composer.sendThreadRootId(), QString());
        QVERIFY(f.attach(QStringLiteral("notes.txt")));
        f.composer.undoPendingSend();
        QCOMPARE(f.composer.text(), QStringLiteral("thread text"));
        QCOMPARE(f.composer.sendThreadRootId(), rootA);
        f.composer.send();
        f.composer.sendPendingNow();
        QCOMPARE(f.client.files.size(), 1);
        QCOMPARE(f.client.files.constLast().root, QString());
        QCOMPARE(f.client.lastThreadSendRootForTest(), rootA);
    }

    void anOlderRoomTextLeavesTheThreadChosenSince()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        f.composer.setText(QStringLiteral("for the room"));
        f.composer.preserveDraft();
        f.composer.setText(QString());
        f.composer.chooseThreadTarget(QStringLiteral("$rootA"));
        f.store.save(f.composer.draftKey(), f.composer.roomId(),
                     QVariantMap{ { QStringLiteral("text"),
                                    QStringLiteral("for the room") } });
        f.composer.reloadDraft();
        QCOMPARE(f.composer.text(), QStringLiteral("for the room"));
        QCOMPARE(f.composer.sendThreadRootId(), QString());
    }

    void aReplyWithNoEditOpenAnnouncesNoEditChange()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        f.composer.setText(QStringLiteral("half a sentence"));
        QSignalSpy edits(&f.composer, &MessageComposer::editStateChanged);
        f.composer.beginReply(QStringLiteral("$m"), QStringLiteral("Bob"),
                              QStringLiteral("hi"));
        QVERIFY(f.composer.isReplying());
        QCOMPARE(edits.count(), 0);
    }

    void aLateFailureInAThreadDoesNotTakeARoomFileAlong()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        QVERIFY(f.attach(QStringLiteral("notes.txt")));
        f.composer.returnThreadTarget(QStringLiteral("$rootA"));
        QCOMPARE(f.composer.sendThreadRootId(), QString());
        f.composer.send();
        QCOMPARE(f.client.files.size(), 1);
        QCOMPARE(f.client.files.constLast().root, QString());
    }

    void anOpenRecordingKeepsItsChosenThread()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        const QString rootA = QStringLiteral("$rootA");
        f.composer.chooseThreadTarget(rootA);
        f.composer.setVoiceWaiting(true);
        f.composer.setText(QStringLiteral("text first"));
        f.composer.send();
        QCOMPARE(f.client.lastThreadSendRootForTest(), rootA);
        QCOMPARE(f.composer.sendThreadRootId(), rootA);
        // Send clears the preview first, and still finds the thread.
        f.composer.setVoiceWaiting(false);
        QCOMPARE(f.composer.voiceTargetThreadRootId(), rootA);
        // A dropped recording gives the box back to the room.
        QTRY_COMPARE(f.composer.sendThreadRootId(), QString());
    }

    void aThreadReplyIsNotJoinedToAReplyInTheRoom()
    {
        const QString replyTo = QStringLiteral("replyToEventId");
        const QString thread = QStringLiteral("replyThreadRootId");
        QVariantMap first = textDraft(QStringLiteral("for the thread"));
        first.insert(replyTo, QStringLiteral("$inA"));
        first.insert(thread, QStringLiteral("$rootA"));
        QVariantMap later = textDraft(QStringLiteral("for the room"));
        later.insert(replyTo, QStringLiteral("$plain"));
        const QVariantMap joined = DraftStore::merged(first, later);
        QCOMPARE(joined.value(replyTo).toString(), QStringLiteral("$inA"));
        QCOMPARE(joined.value(thread).toString(), QStringLiteral("$rootA"));
        QVERIFY(joined.value(QStringLiteral("text")).toString()
                    .contains(QStringLiteral("for the room")));
    }

    void aTextRefusedAsTheSessionEndsIsKept()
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

        const quint64 plain = store.noteSent(
            kPlainRoom, kPlainRoom, textDraft(QStringLiteral("refused plain")));
        const quint64 secret = store.noteSent(
            kEncryptedRoom, kEncryptedRoom,
            textDraft(QStringLiteral("refused secret")));
        QVERIFY(plain != 0 && secret != 0 && plain != secret);
        Q_EMIT client.textSendFailed(plain);
        QVERIFY(!store.hasUnsavedReturn());
        Q_EMIT client.textSendFailed(secret);
        QVERIFY(store.hasUnsavedReturn());

        // No event loop turn between the refusal and the end of the session.
        Q_EMIT client.loggedOut();
        QVERIFY(settingsContainText(settings, QStringLiteral("refused plain")));
        QVERIFY(!settingsContainText(settings, QStringLiteral("refused secret")));
        QVERIFY(!store.hasUnsavedReturn());
    }

    void untouchedSecondComposerOnSameRoomNeitherRevivesNorClearsDraft()
    {
        FileTargetFixture f;
        QVERIFY(openFixture(f));
        MessageComposer other;
        other.setClient(&f.client);
        other.setDraftStore(&f.store);

        f.composer.setText(QStringLiteral("shared draft"));
        f.composer.preserveDraft();
        other.setRoomId(kPlainRoom);
        QCOMPARE(other.text(), QStringLiteral("shared draft"));

        f.composer.send();
        QVERIFY(f.composer.text().isEmpty());
        QVERIFY(f.store.load(kPlainRoom).isEmpty());

        other.setRoomId(kDmRoom);
        QVERIFY(f.store.load(kPlainRoom).isEmpty());
        other.setRoomId(kPlainRoom);
        QVERIFY(other.text().isEmpty());

        f.composer.setText(QStringLiteral("sent before retire"));
        f.composer.preserveDraft();
        other.setRoomId(kDmRoom);
        other.setRoomId(kPlainRoom);
        QCOMPARE(other.text(), QStringLiteral("sent before retire"));
        f.composer.send();
        other.preserveDraft();
        QVERIFY(f.store.load(kPlainRoom).isEmpty());
        other.detachForRetirement();
        QVERIFY(f.store.load(kPlainRoom).isEmpty());

        MessageComposer bystander;
        bystander.setClient(&f.client);
        bystander.setDraftStore(&f.store);
        bystander.setRoomId(kPlainRoom);
        QVERIFY(bystander.text().isEmpty());

        f.composer.setText(QStringLiteral("active draft"));
        f.composer.preserveDraft();
        bystander.preserveDraft();
        QCOMPARE(f.store.load(kPlainRoom)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("active draft"));
        bystander.clear();
        QCOMPARE(f.store.load(kPlainRoom)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("active draft"));
        bystander.setRoomId(kDmRoom);
        QCOMPARE(f.store.load(kPlainRoom)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("active draft"));
        bystander.setRoomId(kPlainRoom);
        bystander.detachForRetirement();
        QCOMPARE(f.store.load(kPlainRoom)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("active draft"));

        f.composer.clear();
        QVERIFY(f.store.load(kPlainRoom).isEmpty());
        MessageComposer fileOnly;
        fileOnly.setClient(&f.client);
        fileOnly.setDraftStore(&f.store);
        fileOnly.setRoomId(kPlainRoom);
        f.composer.setText(QStringLiteral("keep across file send"));
        f.composer.preserveDraft();
        const QString filePath = f.dir.filePath(QStringLiteral("empty.txt"));
        {
            QFile file(filePath);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("notes"), qint64(5));
        }
        fileOnly.addAttachment(QUrl::fromLocalFile(filePath));
        QVERIFY(QTest::qWaitFor([&] {
            const auto &entries = fileOnly.attachments()->entries();
            return entries.size() == 1
                && entries.constLast().state == QLatin1String("queued")
                && !entries.constLast().artifactPending;
        }, kSignalTimeoutMs));
        fileOnly.send();
        QCOMPARE(f.store.load(kPlainRoom)
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("keep across file send"));

        MessageComposer editor;
        editor.setClient(&f.client);
        editor.setDraftStore(&f.store);
        editor.setRoomId(kPlainRoom);
        QCOMPARE(editor.text(), QStringLiteral("keep across file send"));
        editor.setText(QString());
        editor.setRoomId(kDmRoom);
        QVERIFY(f.store.load(kPlainRoom).isEmpty());

        f.composer.beginReply(QStringLiteral("$target"), QStringLiteral("Bob"),
                              QStringLiteral("orig"), QStringLiteral("$target"));
        f.composer.setText(QStringLiteral("replied text"));
        f.composer.preserveDraft();
        editor.setRoomId(kPlainRoom);
        QCOMPARE(editor.replyingToEventId(), QStringLiteral("$target"));
        f.composer.send();
        QVERIFY(f.store.load(kPlainRoom).isEmpty());
        Q_EMIT f.client.eventRedacted(kPlainRoom, QStringLiteral("$target"));
        QVERIFY(!editor.isReplying());
        QVERIFY(f.store.load(kPlainRoom).isEmpty());

        f.composer.beginReply(QStringLiteral("$target2"), QStringLiteral("Bob"),
                              QStringLiteral("orig"), QString());
        f.composer.setText(QStringLiteral("old reply text"));
        f.composer.preserveDraft();
        editor.setRoomId(kDmRoom);
        editor.setRoomId(kPlainRoom);
        editor.setText(QStringLiteral("updated reply text"));
        editor.preserveDraft();
        Q_EMIT f.client.eventRedacted(kPlainRoom, QStringLiteral("$target2"));
        QVERIFY(!f.composer.isReplying());
        QVERIFY(!editor.isReplying());
        const QVariantMap afterRedact = f.store.load(kPlainRoom);
        QCOMPARE(afterRedact.value(QStringLiteral("text")).toString(),
                 QStringLiteral("updated reply text"));
        QVERIFY(afterRedact.value(QStringLiteral("replyToEventId"))
                    .toString().isEmpty());

        f.composer.clear();
        f.composer.setText(QStringLiteral("v1"));
        f.composer.preserveDraft();
        editor.setRoomId(kDmRoom);
        editor.setRoomId(kPlainRoom);
        QCOMPARE(editor.text(), QStringLiteral("v1"));
        f.composer.setText(QStringLiteral("v2"));
        f.composer.preserveDraft();
        f.composer.setText(QStringLiteral("v3"));
        f.composer.preserveDraft();
        QVERIFY(editor.restoreDraftVersion(kPlainRoom, 0));
        QCOMPARE(editor.text(), QStringLiteral("v2"));
        const QVariantList history = f.store.versions(kPlainRoom);
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value(QStringLiteral("text")).toString(),
                 QStringLiteral("v3"));
        QCOMPARE(history.at(1).toMap().value(QStringLiteral("text")).toString(),
                 QStringLiteral("v1"));
    }

    void untouchedThreadControllerAndInlineComposerShareThreadDraftSafely()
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

        const QString root = QStringLiteral("$rootShared");
        const QString threadKey =
            MatrixClient::threadTimelineId(kPlainRoom, root);

        ThreadController threadA;
        threadA.setClient(&client);
        threadA.setDraftStore(&store);
        ThreadController threadB;
        threadB.setClient(&client);
        threadB.setDraftStore(&store);
        MessageComposer composer;
        composer.setClient(&client);
        composer.setDraftStore(&store);

        threadA.openThread(kPlainRoom, root);
        threadA.setText(QStringLiteral("thread draft"));
        threadA.preserveDraft();

        threadB.openThread(kPlainRoom, root);
        QCOMPARE(threadB.text(), QStringLiteral("thread draft"));
        composer.setRoomId(kPlainRoom);
        composer.setThreadTargetRootId(root);
        QCOMPARE(composer.text(), QStringLiteral("thread draft"));

        threadA.sendText(threadA.text());
        QVERIFY(store.load(threadKey).isEmpty());

        threadB.preserveDraft();
        QVERIFY(store.load(threadKey).isEmpty());
        threadB.close();
        QVERIFY(store.load(threadKey).isEmpty());
        threadB.detachForRetirement();
        QVERIFY(store.load(threadKey).isEmpty());

        composer.preserveDraft();
        QVERIFY(store.load(threadKey).isEmpty());
        composer.setThreadTargetRootId(QString());
        QVERIFY(store.load(threadKey).isEmpty());
        composer.setRoomId(kDmRoom);
        QVERIFY(store.load(threadKey).isEmpty());

        ThreadController threadC;
        threadC.setClient(&client);
        threadC.setDraftStore(&store);
        threadC.openThread(kPlainRoom, root);
        QVERIFY(threadC.text().isEmpty());

        composer.setRoomId(kPlainRoom);
        composer.setThreadTargetRootId(root);
        composer.setText(QStringLiteral("inline thread text"));
        composer.preserveDraft();

        threadC.preserveDraft();
        QCOMPARE(store.load(threadKey).value(QStringLiteral("text")).toString(),
                 QStringLiteral("inline thread text"));
        threadC.close();
        QCOMPARE(store.load(threadKey).value(QStringLiteral("text")).toString(),
                 QStringLiteral("inline thread text"));

        threadC.openThread(kPlainRoom, root);
        QCOMPARE(threadC.text(), QStringLiteral("inline thread text"));
        threadC.setText(QString());
        threadC.close();
        QVERIFY(store.load(threadKey).isEmpty());

        composer.setText(QStringLiteral("before slash clear"));
        composer.preserveDraft();
        threadC.openThread(kPlainRoom, root);
        threadC.setText(QStringLiteral("/clear"));
        threadC.sendText(threadC.text());
        QVERIFY(threadC.text().isEmpty());
        QVERIFY(store.load(threadKey).isEmpty());
        composer.setText(QStringLiteral("after slash clear"));
        composer.preserveDraft();
        threadC.close();
        QCOMPARE(store.load(threadKey).value(QStringLiteral("text")).toString(),
                 QStringLiteral("after slash clear"));

        threadC.openThread(kPlainRoom, root);
        threadC.setText(QStringLiteral("/markdown"));
        threadC.sendText(threadC.text());
        QVERIFY(threadC.text().isEmpty());
        QVERIFY(store.load(threadKey).isEmpty());
        composer.setText(QStringLiteral("after slash markdown"));
        composer.preserveDraft();
        threadC.close();
        QCOMPARE(store.load(threadKey).value(QStringLiteral("text")).toString(),
                 QStringLiteral("after slash markdown"));
    }
};

QTEST_MAIN(DraftStoreTest)
#include "DraftStoreTest.moc"
