#include "app/SavedMessagesController.h"
#include "app/UrlLauncher.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

class SavedFakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;
    QString user = QStringLiteral("@one:example.org");
    QVariantMap lastWrite;
    QString lastType;
    QString requestedRoom;
    QString requestedEvent;
    int reads = 0;
    bool supportsAccountPrefs() const override { return true; }
    bool isLoggedIn() const override { return !user.isEmpty(); }
    QString currentUserId() const override { return user; }
    QString homeserverUrl() const override { return {}; }
    void readAccountPref(const QString &type) override { lastType = type; ++reads; }
    void writeAccountPref(const QString &type, const QVariantMap &content) override
    { lastType = type; lastWrite = content; }
    bool useOps = false;
    quint64 lastOp = 0;
    QStringList requested;
    QHash<QString, quint64> opFor;
    quint64 requestEventSource(const QString &roomId, const QString &eventId) override
    {
        requestedRoom = roomId;
        requestedEvent = eventId;
        requested << eventId;
        const quint64 op = useOps ? ++lastOp : 0;
        opFor.insert(eventId, op);
        return op;
    }
    void answer(const QString &eventId, quint64 op, const QString &body,
                const QVariantMap &edited = {}, bool editUnreadable = false)
    {
        const QString json = QStringLiteral(
            "{\"type\":\"m.room.message\",\"sender\":\"@bob:example.org\","
            "\"content\":{\"msgtype\":\"m.text\",\"body\":\"%1\"}}").arg(body);
        Q_EMIT eventSourceReceived(QStringLiteral("!room:example.org"), eventId, true,
                                   json, QVariantMap{
                                       { QStringLiteral("opId"), op },
                                       { QStringLiteral("effectiveContent"), edited },
                                       { QStringLiteral("editUnreadable"), editUnreadable },
                                   });
    }
    void fail(const QString &eventId, bool retryable = false)
    {
        Q_EMIT eventSourceReceived(QStringLiteral("!room:example.org"), eventId, false, {},
                                   QVariantMap{{QStringLiteral("opId"), opFor.value(eventId)},
                                               {QStringLiteral("retryable"), retryable}});
    }
    void answerAll(int from = 0)
    {
        for (int i = from; i < requested.size(); ++i)
            answer(requested.at(i), opFor.value(requested.at(i)), QStringLiteral("body"));
    }
    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { user.clear(); Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    RoomInfo roomInfo(const QString &roomId) const override
    { RoomInfo r; r.id = roomId; r.name = QStringLiteral("Room"); return r; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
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

namespace {
QString ucs4(uint codePoint)
{
    return QString::fromUcs4(&codePoint, 1);
}
QVariantMap savedRef(const QString &room, const QString &event, qint64 at)
{
    return {{QStringLiteral("room_id"), room}, {QStringLiteral("event_id"), event},
            {QStringLiteral("thread_root_id"), QString()},
            {QStringLiteral("saved_at_ms"), at}};
}

QVariantMap savedList(const QVariantList &entries)
{
    return {{QStringLiteral("version"), 1}, {QStringLiteral("entries"), entries}};
}

QVariantMap entryFor(const SavedMessagesController &saved, const QString &event)
{
    for (const QVariant &v : saved.entries())
        if (v.toMap().value(QStringLiteral("eventId")) == event)
            return v.toMap();
    return {};
}

QVariantMap manyRefs(int count)
{
    QVariantList refs;
    for (int i = 0; i < count; ++i)
        refs << savedRef(QStringLiteral("!room:example.org"), QStringLiteral("$%1").arg(i),
                         1000 - i);
    return savedList(refs);
}

bool setNow(SavedMessagesController &saved, qint64 ms)
{
    return QMetaObject::invokeMethod(&saved, "setNowForTest", Q_ARG(qint64, ms));
}
}

class SavedMessagesControllerTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void collectionsAndNotesAreLocalAndNeverJoinAccountData()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.openMetaStore(dir.filePath(QStringLiteral("saved-message-meta.json")));
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(1));
        QVERIFY(saved.isSaved(QStringLiteral("!room:example.org"),
                              QStringLiteral("$0")));
        QVERIFY(saved.setCollectionsFor(QStringLiteral("!room:example.org"),
                                        QStringLiteral("$0"),
                                        { QStringLiteral("Project Alpha") }));
        QVERIFY(saved.setNoteFor(QStringLiteral("!room:example.org"),
                                 QStringLiteral("$0"),
                                 QStringLiteral("Ask about the launch date")));
        QCOMPARE(saved.collectionsFor(QStringLiteral("!room:example.org"),
                                      QStringLiteral("$0")),
                 QStringList{ QStringLiteral("Project Alpha") });
        QCOMPARE(saved.noteFor(QStringLiteral("!room:example.org"),
                               QStringLiteral("$0")),
                 QStringLiteral("Ask about the launch date"));
        const QVariantMap row = entryFor(saved, QStringLiteral("$0"));
        QCOMPARE(row.value(QStringLiteral("collections")).toStringList(),
                 QStringList{ QStringLiteral("Project Alpha") });
        QCOMPARE(row.value(QStringLiteral("note")).toString(),
                 QStringLiteral("Ask about the launch date"));

        const QString accountData =
            QString::fromUtf8(QJsonDocument(
                QJsonObject::fromVariantMap(client.lastWrite))
                .toJson(QJsonDocument::Compact));
        QVERIFY(!accountData.contains(QStringLiteral("Project Alpha")));
        QVERIFY(!accountData.contains(QStringLiteral("launch date")));

        QFile file(saved.metaStorePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray local = file.readAll();
        QVERIFY(local.contains("Project Alpha"));
        QVERIFY(local.contains("launch date"));
        QCOMPARE(file.permissions() & (QFileDevice::ReadOwner
                                       | QFileDevice::WriteOwner),
                 QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QCOMPARE(file.permissions() & (QFileDevice::ReadGroup
                                       | QFileDevice::WriteGroup
                                       | QFileDevice::ReadOther
                                       | QFileDevice::WriteOther),
                 QFileDevice::Permissions{});
    }

    void collectionsSurviveAnotherDeviceDroppingAndReaddingTheReference()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.openMetaStore(dir.filePath(QStringLiteral("saved-message-meta.json")));
        saved.setClient(&client);
        const auto one = manyRefs(1);
        Q_EMIT client.accountPrefRead(client.lastType, true, one);
        QVERIFY(saved.setCollectionsFor(QStringLiteral("!room:example.org"),
                                        QStringLiteral("$0"),
                                        { QStringLiteral("Reading") }));
        QVERIFY(saved.setNoteFor(QStringLiteral("!room:example.org"),
                                 QStringLiteral("$0"),
                                 QStringLiteral("keep me")));
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList({}));
        QVERIFY(saved.entries().isEmpty());
        Q_EMIT client.accountPrefRead(client.lastType, true, one);
        QCOMPARE(saved.entries().size(), 1);
        QCOMPARE(entryFor(saved, QStringLiteral("$0"))
                     .value(QStringLiteral("collections")).toStringList(),
                 QStringList{ QStringLiteral("Reading") });
        QCOMPARE(entryFor(saved, QStringLiteral("$0"))
                     .value(QStringLiteral("note")).toString(),
                 QStringLiteral("keep me"));
    }

    void aRedactedSavedMessageKeepsItsNoteAndDropsItsPreview()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.openMetaStore(dir.filePath(QStringLiteral("saved-message-meta.json")));
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(1));
        QVERIFY(saved.setNoteFor(QStringLiteral("!room:example.org"),
                                 QStringLiteral("$0"),
                                 QStringLiteral("my own words")));
        Q_EMIT client.eventRedacted(QStringLiteral("!room:example.org"),
                                    QStringLiteral("$0"));
        const QVariantMap row = entryFor(saved, QStringLiteral("$0"));
        QCOMPARE(row.value(QStringLiteral("note")).toString(),
                 QStringLiteral("my own words"));
        QCOMPARE(row.value(QStringLiteral("available")).toBool(), false);
        QCOMPARE(row.value(QStringLiteral("resolved")).toBool(), true);
    }

    void collectionFilterNarrowsTheListAndNothingElse()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.openMetaStore(dir.filePath(QStringLiteral("saved-message-meta.json")));
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(2));
        QVERIFY(saved.setCollectionsFor(QStringLiteral("!room:example.org"),
                                        QStringLiteral("$0"),
                                        { QStringLiteral("Reading") }));
        QCOMPARE(saved.entries().size(), 2);
        QCOMPARE(saved.collectionNames(), QStringList{ QStringLiteral("Reading") });
        saved.setCollectionFilter(QStringLiteral("Reading"));
        QCOMPARE(saved.entries().size(), 1);
        QCOMPARE(saved.entries().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$0"));
        saved.clearFilters();
        QCOMPARE(saved.entries().size(), 2);
        QVERIFY(saved.collectionFilter().isEmpty());
    }

    void collectionsCannotAttachToAMessageThatIsNotSaved()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.openMetaStore(dir.filePath(QStringLiteral("saved-message-meta.json")));
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(1));
        QVERIFY(!saved.setCollectionsFor(QStringLiteral("!room:example.org"),
                                         QStringLiteral("$missing"),
                                         { QStringLiteral("Reading") }));
        QVERIFY(!saved.setNoteFor(QStringLiteral("!room:example.org"),
                                  QStringLiteral("$missing"),
                                  QStringLiteral("x")));
        QVERIFY(saved.collectionNames().isEmpty());
    }

    void nearCapacityFeedbackUsesBothLimits()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(89));
        QVERIFY(saved.capacityNotice().isEmpty());
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(90));
        QVERIFY(!saved.capacityNotice().isEmpty());
        QVariantList large;
        for (int i = 0; i < 48; ++i)
            large << savedRef(QStringLiteral("!room:example.org"),
                             QStringLiteral("$%1").arg(i) + QString(235, QLatin1Char('a')), 42);
        const auto payload = savedList(large);
        const auto bytes = QJsonDocument(QJsonObject::fromVariantMap(payload)).toJson(QJsonDocument::Compact).size();
        QVERIFY(bytes <= 16384 && bytes > 14746);
        Q_EMIT client.accountPrefRead(client.lastType, true, payload);
        QVERIFY(saved.capacityNotice().contains(QString::number(16384 - bytes)));
        large += QVariantList(large);
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList(large));
        QVERIFY(!saved.loaded());
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$new"), {});
        QVERIFY(client.lastWrite.isEmpty());
    }

    void aFullSaveKeepsTheServersListNotAStaleCopy()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(1));
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$new"), {});
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(100));
        QVERIFY(client.lastWrite.isEmpty());
        QCOMPARE(saved.count(), 100);
        QVERIFY(saved.isSaved(QStringLiteral("!room:example.org"), QStringLiteral("$99")));
        QVERIFY(!saved.isSaved(QStringLiteral("!room:example.org"), QStringLiteral("$new")));
    }

    void racingWriteThatRestoresARemovalIsReported()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        const auto old = manyRefs(1);
        Q_EMIT client.accountPrefRead(client.lastType, true, old);
        saved.remove(QStringLiteral("!room:example.org"), QStringLiteral("$0"));
        Q_EMIT client.accountPrefRead(client.lastType, true, old);
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList({}));
        QVERIFY(saved.error().isEmpty());
        Q_EMIT client.accountPrefRead(client.lastType, true, old);
        QCOMPARE(saved.count(), 1);
        QVERIFY(!saved.error().isEmpty());
    }

    void mergesFreshServerListAndKeepsLocalRemoval()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        const auto ref = [](const QString &event) {
            return QVariantMap{{QStringLiteral("room_id"), QStringLiteral("!room:example.org")},
                {QStringLiteral("event_id"), event},
                {QStringLiteral("thread_root_id"), QString()},
                {QStringLiteral("saved_at_ms"), 42}};
        };
        const auto content = [](const QVariantList &entries) {
            return QVariantMap{{QStringLiteral("version"), 1},
                               {QStringLiteral("entries"), entries}};
        };
        Q_EMIT client.accountPrefRead(client.lastType, true,
                                      content({ref(QStringLiteral("$old"))}));
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$local"), {});
        QCOMPARE(client.reads, 2);
        QVERIFY(client.lastWrite.isEmpty());
        Q_EMIT client.accountPrefRead(client.lastType, true,
            content({ref(QStringLiteral("$old")), ref(QStringLiteral("$remote"))}));
        QCOMPARE(client.lastWrite.value(QStringLiteral("entries")).toList().size(), 3);
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        Q_EMIT client.accountPrefRead(client.lastType, true,
            content({ref(QStringLiteral("$old")), ref(QStringLiteral("$remote")),
                     ref(QStringLiteral("$local"))}));
        saved.remove(QStringLiteral("!room:example.org"), QStringLiteral("$old"));
        Q_EMIT client.accountPrefRead(client.lastType, true,
            content({ref(QStringLiteral("$old")), ref(QStringLiteral("$remote")),
                     ref(QStringLiteral("$local")), ref(QStringLiteral("$new"))}));
        const auto written = client.lastWrite.value(QStringLiteral("entries")).toList();
        QCOMPARE(written.size(), 3);
        for (const QVariant &item : written)
            QVERIFY(item.toMap().value(QStringLiteral("event_id")) != QStringLiteral("$old"));
        QCOMPARE(saved.count(), 3);
    }

    void aSaveDoesNotResurrectAnItemAnotherDeviceRemoved()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        const auto ref = [](const QString &event) {
            return QVariantMap{{QStringLiteral("room_id"), QStringLiteral("!room:example.org")},
                {QStringLiteral("event_id"), event},
                {QStringLiteral("thread_root_id"), QString()},
                {QStringLiteral("saved_at_ms"), 42}};
        };
        const auto content = [](const QVariantList &entries) {
            return QVariantMap{{QStringLiteral("version"), 1},
                               {QStringLiteral("entries"), entries}};
        };
        Q_EMIT client.accountPrefRead(client.lastType, true,
            content({ref(QStringLiteral("$keep")), ref(QStringLiteral("$gone"))}));
        QCOMPARE(saved.count(), 2);
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$y"), {});
        Q_EMIT client.accountPrefRead(client.lastType, true,
            content({ref(QStringLiteral("$keep"))}));
        QStringList written;
        for (const QVariant &item : client.lastWrite.value(QStringLiteral("entries")).toList())
            written << item.toMap().value(QStringLiteral("event_id")).toString();
        written.sort();
        QCOMPARE(written, (QStringList{QStringLiteral("$keep"), QStringLiteral("$y")}));
    }

    void anEmptyObjectIsAnEmptyList()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, QVariantMap{});
        QCOMPARE(saved.count(), 0);
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$y"), {});
        Q_EMIT client.accountPrefRead(client.lastType, true, QVariantMap{});
        QCOMPARE(client.lastWrite.value(QStringLiteral("entries")).toList().size(), 1);
    }

    void invalidFreshServerListIsNeverOverwritten()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$local"), {});
        Q_EMIT client.accountPrefRead(client.lastType, true,
            QVariantMap{{QStringLiteral("version"), 1},
                        {QStringLiteral("entries"), QVariantList{QVariantMap{
                            {QStringLiteral("body"), QStringLiteral("secret")}}}}});
        QVERIFY(client.lastWrite.isEmpty());
        QVERIFY(!saved.busy());
        QCOMPARE(saved.count(), 0);
    }

    void concurrentSaveAtCapacityDoesNotEvictServerEntries()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$local"), {});
        QVariantList remote;
        for (int i = 0; i < 100; ++i) {
            remote.append(QVariantMap{
                {QStringLiteral("room_id"), QStringLiteral("!room:example.org")},
                {QStringLiteral("event_id"), QStringLiteral("$remote%1").arg(i)},
                {QStringLiteral("thread_root_id"), QString()},
                {QStringLiteral("saved_at_ms"), 42},
            });
        }
        Q_EMIT client.accountPrefRead(client.lastType, true,
            QVariantMap{{QStringLiteral("version"), 1},
                        {QStringLiteral("entries"), remote}});
        QVERIFY(client.lastWrite.isEmpty());
        QVERIFY(!saved.busy());
        QVERIFY(!saved.error().isEmpty());
    }

    void onlyReferencesAreWrittenAndAccountsAreIsolated()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        QCOMPARE(client.lastType, SavedMessagesController::eventType());
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        QVERIFY(saved.loaded());
        QSignalSpy savedNotice(&saved, &SavedMessagesController::saveSucceeded);
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$reply"),
                   QStringLiteral("$root"));
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        QCOMPARE(client.lastWrite.value(QStringLiteral("version")).toInt(), 1);
        const QVariantList refs = client.lastWrite.value(QStringLiteral("entries")).toList();
        QCOMPARE(refs.size(), 1);
        const QVariantMap ref = refs.first().toMap();
        QCOMPARE(ref.size(), 4);
        QCOMPARE(ref.value(QStringLiteral("room_id")).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(ref.value(QStringLiteral("event_id")).toString(),
                 QStringLiteral("$reply"));
        QCOMPARE(ref.value(QStringLiteral("thread_root_id")).toString(),
                 QStringLiteral("$root"));
        QVERIFY(!QJsonDocument(QJsonObject::fromVariantMap(client.lastWrite))
                    .toJson().contains("secret body"));
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        QCOMPARE(savedNotice.size(), 1);
        QSignalSpy opened(&saved, &SavedMessagesController::openRequested);
        saved.open(QStringLiteral("!room:example.org"), QStringLiteral("$reply"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().at(2).toString(), QStringLiteral("$root"));
        client.logout();
        QCOMPARE(saved.count(), 0);
        QVERIFY(!saved.loaded());
        client.user = QStringLiteral("@two:example.org");
        Q_EMIT client.loginSucceeded(client.user);
        QCOMPARE(saved.count(), 0);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        QVERIFY(!saved.isSaved(QStringLiteral("!room:example.org"),
                               QStringLiteral("$reply")));
    }

    void removalUndoAndRedactionNeverRestoreCachedText()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$event"), {});
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        Q_EMIT client.accountPrefRead(client.lastType, true, client.lastWrite);
        saved.resolveVisible();
        QCOMPARE(client.requestedEvent, QStringLiteral("$event"));
        Q_EMIT client.eventSourceReceived(QStringLiteral("!room:example.org"),
                                          QStringLiteral("$event"), true,
            QStringLiteral("{\"type\":\"m.room.message\",\"sender\":\"@bob:example.org\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"secret body\"}}"), {});
        QCOMPARE(saved.entries().first().toMap().value(QStringLiteral("preview"))
                     .toString(), QStringLiteral("secret body"));
        Q_EMIT client.eventRedacted(QStringLiteral("!room:example.org"),
                                    QStringLiteral("$event"));
        const QVariantMap redacted = saved.entries().first().toMap();
        QVERIFY(!redacted.value(QStringLiteral("available")).toBool());
        QVERIFY(redacted.value(QStringLiteral("preview")).toString().isEmpty());
        saved.remove(QStringLiteral("!room:example.org"), QStringLiteral("$event"));
        Q_EMIT client.accountPrefRead(client.lastType, true, client.lastWrite);
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        QCOMPARE(saved.count(), 0);
        Q_EMIT client.accountPrefRead(client.lastType, true, client.lastWrite);
        saved.undoRemove();
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        QCOMPARE(saved.count(), 1);
        QVERIFY(!QJsonDocument(QJsonObject::fromVariantMap(client.lastWrite))
                    .toJson().contains("secret body"));
        QVERIFY(saved.entries().first().toMap().value(QStringLiteral("preview"))
                    .toString().isEmpty());
    }

    void failedWriteRestoresThePriorList()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$event"), {});
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        QCOMPARE(saved.count(), 1);
        Q_EMIT client.accountPrefWritten(client.lastType, false,
                                          QStringLiteral("timeout"));
        QCOMPARE(saved.count(), 0);
        QVERIFY(!saved.busy());
        QVERIFY(!saved.error().isEmpty());
    }

    void aWriteRefusedAfterAnInferredAbsenceRereadsOnceAndWritesTheMergedList()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$mine"), {});
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        QCOMPARE(saved.count(), 1);
        const int readsBefore = client.reads;
        Q_EMIT client.accountPrefWritten(client.lastType, false,
                                          QStringLiteral("stale_absence"));
        QVERIFY(saved.busy());
        QCOMPARE(client.reads, readsBefore + 1);
        client.lastWrite.clear();
        const QVariantMap theirs{
            { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
            { QStringLiteral("event_id"), QStringLiteral("$theirs") },
            { QStringLiteral("thread_root_id"), QString() },
            { QStringLiteral("saved_at_ms"), 5 },
        };
        Q_EMIT client.accountPrefRead(client.lastType, true,
            { { QStringLiteral("version"), 1 },
              { QStringLiteral("entries"), QVariantList{ theirs } } });
        QCOMPARE(client.lastWrite.value(QStringLiteral("entries")).toList().size(), 2);
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        QVERIFY(!saved.busy());
        QCOMPARE(saved.count(), 2);

        // a second refusal in the same action is surfaced, not retried again
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$more"), {});
        Q_EMIT client.accountPrefRead(client.lastType, true, client.lastWrite);
        Q_EMIT client.accountPrefWritten(client.lastType, false, QStringLiteral("stale_absence"));
        Q_EMIT client.accountPrefRead(client.lastType, true, client.lastWrite);
        Q_EMIT client.accountPrefWritten(client.lastType, false, QStringLiteral("stale_absence"));
        QVERIFY(!saved.busy());
        QVERIFY(!saved.error().isEmpty());
    }

    void redactionWinsOverAnInFlightResolution()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        saved.save(QStringLiteral("!room:example.org"), QStringLiteral("$event"), {});
        Q_EMIT client.accountPrefRead(client.lastType, false, {});
        Q_EMIT client.accountPrefWritten(client.lastType, true, {});
        saved.resolveVisible();
        Q_EMIT client.eventRedacted(QStringLiteral("!room:example.org"),
                                    QStringLiteral("$event"));
        Q_EMIT client.eventSourceReceived(QStringLiteral("!room:example.org"),
                                          QStringLiteral("$event"), true,
            QStringLiteral("{\"type\":\"m.room.message\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"stale secret\"}}"), {});
        const QVariantMap ref = saved.entries().first().toMap();
        QVERIFY(ref.value(QStringLiteral("resolved")).toBool());
        QVERIFY(!ref.value(QStringLiteral("available")).toBool());
        QVERIFY(ref.value(QStringLiteral("preview")).toString().isEmpty());
    }

    void aRedactedRowIsNotRestoredByAReferenceReread()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        const QString event = QStringLiteral("$event");
        Q_EMIT client.accountPrefRead(
            client.lastType, true, savedList({ savedRef(room, event, 1000) }));
        QCOMPARE(saved.count(), 1);
        saved.resolveVisible();
        client.answer(event, client.opFor.value(event),
                      QStringLiteral("secret body"));
        QCOMPARE(entryFor(saved, event).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("secret body"));

        Q_EMIT client.eventRedacted(room, event);
        QVERIFY(!entryFor(saved, event).value(QStringLiteral("available")).toBool());
        QVERIFY(entryFor(saved, event).value(QStringLiteral("preview"))
                    .toString().isEmpty());

        Q_EMIT client.accountPrefRead(
            client.lastType, true, savedList({ savedRef(room, event, 1000) }));
        QCOMPARE(saved.count(), 1);
        const QVariantMap after = entryFor(saved, event);
        QVERIFY(after.value(QStringLiteral("resolved")).toBool());
        QVERIFY(!after.value(QStringLiteral("available")).toBool());
        QVERIFY(after.value(QStringLiteral("preview")).toString().isEmpty());
    }

    void aReplacementRequestGetsItsOwnTimeoutBudget()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        QVERIFY(setNow(saved, 0));
        const QString room = QStringLiteral("!room:example.org");
        QVariantList refs;
        for (int i = 1; i <= 5; ++i)
            refs << savedRef(room, QStringLiteral("$%1").arg(i), 100 - i);
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList(refs));
        saved.resolveVisible();
        QCOMPARE(client.requested, (QStringList{QStringLiteral("$1"), QStringLiteral("$2"),
                                                QStringLiteral("$3"), QStringLiteral("$4")}));

        QVERIFY(setNow(saved, 14000));
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("one"));
        QCOMPARE(client.requested.last(), QStringLiteral("$5"));

        QVERIFY(setNow(saved, 15000));
        QVERIFY(entryFor(saved, QStringLiteral("$2")).value(QStringLiteral("failed")).toBool());
        QVERIFY(!entryFor(saved, QStringLiteral("$5")).value(QStringLiteral("resolved")).toBool());

        QVERIFY(setNow(saved, 16000));
        client.answer(QStringLiteral("$5"), client.opFor.value(QStringLiteral("$5")),
                      QStringLiteral("five"));
        QCOMPARE(entryFor(saved, QStringLiteral("$5")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("five"));

        const quint64 expiredOp = client.opFor.value(QStringLiteral("$2"));
        client.answer(QStringLiteral("$2"), expiredOp, QStringLiteral("too late"));
        QVERIFY(!entryFor(saved, QStringLiteral("$2")).value(QStringLiteral("available")).toBool());
        QVERIFY(entryFor(saved, QStringLiteral("$2")).value(QStringLiteral("failed")).toBool());

        const int before = client.requested.size();
        QVERIFY(QMetaObject::invokeMethod(&saved, "retryPreview", Q_ARG(QString, room),
                                          Q_ARG(QString, QStringLiteral("$2"))));
        QCOMPARE(client.requested.size(), before + 1);
        QVERIFY(!entryFor(saved, QStringLiteral("$2")).value(QStringLiteral("failed")).toBool());
        client.answer(QStringLiteral("$2"), expiredOp, QStringLiteral("too late"));
        QVERIFY(!entryFor(saved, QStringLiteral("$2")).value(QStringLiteral("available")).toBool());
        client.answer(QStringLiteral("$2"), client.opFor.value(QStringLiteral("$2")),
                      QStringLiteral("two"));
        QCOMPARE(entryFor(saved, QStringLiteral("$2")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("two"));
    }

    void anAccountSwitchMidResolveDropsLateAnswersAndPreviews()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"), QStringLiteral("$1"), 9)}));
        saved.resolveVisible();
        const quint64 op = client.opFor.value(QStringLiteral("$1"));
        client.user = QStringLiteral("@two:example.org");
        Q_EMIT client.loginSucceeded(client.user);
        Q_EMIT client.accountPrefRead(client.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"), QStringLiteral("$1"), 9)}));
        client.answer(QStringLiteral("$1"), op, QStringLiteral("account one secret"));
        QVERIFY(entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview"))
                    .toString().isEmpty());
    }

    void filtersFollowTheAccountAndTheRoomsThatAreStillSaved()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QVariantMap both = savedList({
            savedRef(QStringLiteral("!a:example.org"), QStringLiteral("$1"), 9),
            savedRef(QStringLiteral("!b:example.org"), QStringLiteral("$2"), 8)});
        Q_EMIT client.accountPrefRead(client.lastType, true, both);
        saved.setRoomFilter(QStringLiteral("!a:example.org"));
        saved.setTypeFilter(QStringLiteral("media"));
        saved.setQuery(QStringLiteral("x"));
        saved.refresh();
        Q_EMIT client.accountPrefRead(client.lastType, true, both);
        QCOMPARE(saved.roomFilter(), QStringLiteral("!a:example.org"));
        QCOMPARE(saved.query(), QStringLiteral("x"));

        saved.setTypeFilter(QString());
        saved.setQuery(QString());
        saved.refresh();
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList({
            savedRef(QStringLiteral("!b:example.org"), QStringLiteral("$2"), 8)}));
        QCOMPARE(saved.roomFilter(), QString());
        QCOMPARE(saved.entries().size(), 1);

        saved.setRoomFilter(QStringLiteral("!b:example.org"));
        saved.setTypeFilter(QStringLiteral("text"));
        saved.setQuery(QStringLiteral("y"));
        client.user = QStringLiteral("@two:example.org");
        Q_EMIT client.loginSucceeded(client.user);
        QCOMPARE(saved.roomFilter(), QString());
        QCOMPARE(saved.typeFilter(), QString());
        QCOMPARE(saved.query(), QString());
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList({
            savedRef(QStringLiteral("!c:example.org"), QStringLiteral("$3"), 7)}));
        QCOMPARE(saved.entries().size(), 1);

        saved.setQuery(QStringLiteral("nothing matches"));
        QCOMPARE(saved.entries().size(), 0);
        QVERIFY(QMetaObject::invokeMethod(&saved, "clearFilters"));
        QCOMPARE(saved.entries().size(), 1);
    }

    void aFoldedQueryFindsAccentedAndMarkedPreviews()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        Q_EMIT client.accountPrefRead(client.lastType, true,
                                      savedList({savedRef(room, QStringLiteral("$1"), 9)}));
        saved.resolveVisible();
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("Café Zürich"));
        saved.resolveVisible();
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QString::fromUtf8("\xd8\xb3\xd9\x8e\xd9\x84\xd8\xa7\xd9\x85"));

        saved.setQuery(QStringLiteral("cafe"));
        QCOMPARE(saved.entries().size(), 1);
        saved.setQuery(QStringLiteral("zurich"));
        QCOMPARE(saved.entries().size(), 1);
        // Word tokens in any order, and punctuation never has to be typed.
        saved.setQuery(QStringLiteral("zurich cafe"));
        QCOMPARE(saved.entries().size(), 1);
        // The preview keeps the exact text; the fold is matching only.
        QCOMPARE(entryFor(saved, QStringLiteral("$1"))
                     .value(QStringLiteral("preview")).toString(),
                 QStringLiteral("Caf\u00e9 Z\u00fcrich"));
        saved.setQuery(QStringLiteral("cafe:zurich!"));
        QCOMPARE(saved.entries().size(), 1);
        saved.setQuery(QStringLiteral("zurich rome"));
        QCOMPARE(saved.entries().size(), 0);

        Q_EMIT client.eventEdited(room, QStringLiteral("$1"));
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QString::fromUtf8("\xd8\xb3\xd9\x8e\xd9\x84\xd8\xa7\xd9\x85"));
        saved.setQuery(QString::fromUtf8("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85"));
        QCOMPARE(saved.entries().size(), 1);
        saved.setQuery(QStringLiteral("salah"));
        QCOMPARE(saved.entries().size(), 0);
    }

    void aPersonalNameFindsAnEntryThatKeepsThePublicOne()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        QString own = QStringLiteral("Zorro Bee");
        saved.setPersonalNames([&own](const QString &userId) {
            return userId == QLatin1String("@bob:example.org") ? own : QString();
        });
        Q_EMIT client.accountPrefRead(client.lastType, true, savedList({
            savedRef(QStringLiteral("!room:example.org"), QStringLiteral("$1"), 9)}));
        saved.resolveVisible();
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("hello"));

        saved.setQuery(QStringLiteral("zorro"));
        QCOMPARE(saved.entries().size(), 1);
        const QVariantMap entry = saved.entries().constFirst().toMap();
        for (const QVariant &value : entry)
            QVERIFY(!value.toString().contains(QStringLiteral("Zorro")));
        QSignalSpy changed(&saved, &SavedMessagesController::changed);
        own.clear();
        saved.personalNamesChanged();
        QCOMPARE(changed.count(), 1);
        QCOMPARE(saved.entries().size(), 0);
    }

    void aSupplementaryLetterQueryMatchesOnlyItsRow()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        Q_EMIT client.accountPrefRead(client.lastType, true,
                                      savedList({savedRef(room, QStringLiteral("$1"), 9),
                                                 savedRef(room, QStringLiteral("$2"), 8)}));
        saved.resolveVisible();
        // Deseret long I, outside the BMP: one row has it, one does not.
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      ucs4(0x10400) + QStringLiteral(" note"));
        client.answer(QStringLiteral("$2"), client.opFor.value(QStringLiteral("$2")),
                      QStringLiteral("plain note"));

        saved.setQuery(ucs4(0x10400));
        QCOMPARE(saved.entries().size(), 1);
        QCOMPARE(saved.entries().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$1"));
        // The same letter typed in its other case still finds it.
        saved.setQuery(ucs4(0x10428));
        QCOMPARE(saved.entries().size(), 1);
        QCOMPARE(saved.entries().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$1"));
        saved.setQuery(QStringLiteral("plain"));
        QCOMPARE(saved.entries().size(), 1);
        QCOMPARE(saved.entries().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$2"));
    }

    void anEditReplacesTheResolvedPreviewAndItsFilterMatch()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        Q_EMIT client.accountPrefRead(client.lastType, true,
                                      savedList({savedRef(room, QStringLiteral("$1"), 9)}));
        saved.resolveVisible();
        const quint64 first = client.opFor.value(QStringLiteral("$1"));
        client.answer(QStringLiteral("$1"), first, QStringLiteral("teh typo"));
        saved.setQuery(QStringLiteral("typo"));
        QCOMPARE(saved.entries().size(), 1);

        Q_EMIT client.eventEdited(room, QStringLiteral("$1"));
        QCOMPARE(client.requested.size(), 2);
        QCOMPARE(entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("teh typo"));
        const quint64 second = client.opFor.value(QStringLiteral("$1"));
        client.answer(QStringLiteral("$1"), second, QStringLiteral("teh typo"),
                      QVariantMap{{QStringLiteral("msgtype"), QStringLiteral("m.text")},
                                  {QStringLiteral("body"), QStringLiteral("the fix")}});
        QCOMPARE(saved.entries().size(), 0);
        saved.setQuery(QStringLiteral("fix"));
        QCOMPARE(entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("the fix"));

        client.answer(QStringLiteral("$1"), first, QStringLiteral("teh typo"));
        QCOMPARE(entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("the fix"));

        TimelineEvent edited;
        edited.eventId = QStringLiteral("$1");
        edited.edited = true;
        edited.body = QStringLiteral("encrypted edit");
        Q_EMIT client.eventChangedAt(MatrixClient::threadTimelineId(room, QStringLiteral("$root")),
                                     0, edited);
        QCOMPARE(client.requested.size(), 3);
        Q_EMIT client.eventChangedAt(room, 0, edited);
        QCOMPARE(client.requested.size(), 3);
        saved.setQuery(QString());
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("teh typo"), {}, true);
        const QString unreadable =
            entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview")).toString();
        QVERIFY(!unreadable.isEmpty());
        QVERIFY(!unreadable.contains(QStringLiteral("typo")));

        Q_EMIT client.eventEdited(room, QStringLiteral("$1"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$1"));
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("resurrected"));
        QVERIFY(saved.entries().first().toMap().value(QStringLiteral("preview"))
                    .toString().isEmpty());
        QVERIFY(!saved.entries().first().toMap().value(QStringLiteral("available")).toBool());
    }

    void reopeningRereadsPreviewsAndKeepsTheirTextMeanwhile()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"), QStringLiteral("$1"), 9)}));
        saved.resolveVisible();
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("before"));
        QVERIFY(QMetaObject::invokeMethod(&saved, "refreshPreviews"));
        QCOMPARE(client.requested.size(), 2);
        QCOMPARE(entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("before"));
        client.answer(QStringLiteral("$1"), client.opFor.value(QStringLiteral("$1")),
                      QStringLiteral("after"));
        QCOMPARE(entryFor(saved, QStringLiteral("$1")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("after"));
    }

    void malformedAccountDataCannotBecomeABookmark()
    {
        SavedFakeClient client;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, QVariantMap{
            { QStringLiteral("version"), 1 },
            { QStringLiteral("entries"), QVariantList{QVariantMap{
                { QStringLiteral("room_id"), QStringLiteral("!r:example.org\x1f" "thread") },
                { QStringLiteral("event_id"), QStringLiteral("$e") },
                { QStringLiteral("thread_root_id"), QStringLiteral("$root") },
                { QStringLiteral("saved_at_ms"), 42 },
            }} },
        });
        QVERIFY(!saved.loaded());
        QCOMPARE(saved.count(), 0);
        QVERIFY(!saved.error().isEmpty());
    }

    void theFirstViewportFetchesOnlyItsPrefetchWindow_data()
    {
        QTest::addColumn<int>("count");
        QTest::newRow("10") << 10;
        QTest::newRow("50") << 50;
        QTest::newRow("100") << 100;
    }

    void theFirstViewportFetchesOnlyItsPrefetchWindow()
    {
        QFETCH(int, count);
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(count));
        saved.resolveVisible();
        client.answerAll();
        qInfo().noquote() << "requests after opening" << count << "saved messages:"
                          << client.requested.size();
        QCOMPARE(client.requested.size(), qMin(count, 9));

        QVERIFY(QMetaObject::invokeMethod(&saved, "resolveVisible", Q_ARG(int, 4),
                                          Q_ARG(int, 9)));
        client.answerAll();
        QCOMPARE(client.requested.size(), qMin(count, 18));
        QCOMPARE(client.requested.last(), QStringLiteral("$%1").arg(qMin(count, 18) - 1));
    }

    void closingStopsDispatchWhileInFlightAnswersStillLand()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(20));
        saved.resolveVisible();
        QCOMPARE(client.requested.size(), 4);
        QMetaObject::invokeMethod(&saved, "pauseResolving");
        client.answerAll();
        QCOMPARE(client.requested.size(), 4);
        QCOMPARE(entryFor(saved, QStringLiteral("$3")).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("body"));
        Q_EMIT client.eventEdited(QStringLiteral("!room:example.org"), QStringLiteral("$0"));
        QCOMPARE(client.requested.size(), 4);

        saved.resolveVisible();
        QCOMPARE(client.requested.size(), 8);
        QCOMPARE(client.requested.at(4), QStringLiteral("$0"));
    }

    void aFilterLoadsTheRestCancellablyAndReportsWhatItCannotSearch()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(30));
        saved.resolveVisible();
        client.answerAll();
        QCOMPARE(client.requested.size(), 9);
        QCOMPARE(saved.property("unsearchedCount").toInt(), 21);

        saved.setQuery(QStringLiteral("needle"));
        QCOMPARE(client.requested.size(), 13);
        QVERIFY(saved.property("searchLoading").toBool());
        QVERIFY(saved.setProperty("searchPaused", true));
        client.answerAll(9);
        QCOMPARE(client.requested.size(), 13);
        QCOMPARE(saved.property("unsearchedCount").toInt(), 17);
        QVERIFY(!saved.property("searchLoading").toBool());

        QVERIFY(saved.setProperty("searchPaused", false));
        client.answerAll(13);
        QCOMPARE(client.requested.size(), 30);
        QCOMPARE(saved.property("unsearchedCount").toInt(), 0);
        QVERIFY(!saved.property("searchLoading").toBool());
    }

    void linkShelfListsResolvedLinksAndPersistsOnlyReadState()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("reading-shelf.json"));
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setReadStatePath(path);
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"),
                                QStringLiteral("$link"), 42),
                       savedRef(QStringLiteral("!room:example.org"),
                                QStringLiteral("$plain"), 41)}));
        QCOMPARE(saved.links().size(), 0);
        saved.setTypeFilter(QStringLiteral("links"));
        saved.resolveVisible();
        QCOMPARE(client.requested.size(), 2);
        client.answer(QStringLiteral("$link"), client.opFor.value(QStringLiteral("$link")),
                      QStringLiteral("Read https://github.com/octo/repo/issues/7 now"));
        client.answer(QStringLiteral("$plain"), client.opFor.value(QStringLiteral("$plain")),
                      QStringLiteral("ordinary words"));
        QCOMPARE(saved.links().size(), 1);
        const QVariantMap link = saved.links().first().toMap();
        QCOMPARE(link.value(QStringLiteral("roomId")).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(link.value(QStringLiteral("eventId")).toString(), QStringLiteral("$link"));
        QCOMPARE(link.value(QStringLiteral("url")).toString(),
                 QStringLiteral("https://github.com/octo/repo/issues/7"));
        QCOMPARE(link.value(QStringLiteral("read")).toBool(), false);
        QVERIFY(lightning::urls::isOpenableExternally(
            QUrl(link.value(QStringLiteral("url")).toString())));
        QVERIFY(!saved.linkRead(QStringLiteral("!room:example.org"),
                                QStringLiteral("$link")));
        saved.setLinkRead(QStringLiteral("!room:example.org"),
                          QStringLiteral("$link"), true);
        QVERIFY(saved.linkRead(QStringLiteral("!room:example.org"),
                               QStringLiteral("$link")));
        QCOMPARE(saved.links().first().toMap().value(QStringLiteral("read")).toBool(),
                 true);
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray stored = file.readAll();
        QVERIFY(!stored.contains("github"));
        QVERIFY(!stored.contains("Read "));
        QVERIFY(stored.contains("$link"));
        file.close();

        SavedFakeClient restartedClient;
        SavedMessagesController restarted;
        restarted.setReadStatePath(path);
        restarted.setClient(&restartedClient);
        Q_EMIT restartedClient.accountPrefRead(restartedClient.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"),
                                QStringLiteral("$link"), 42)}));
        QVERIFY(restarted.linkRead(QStringLiteral("!room:example.org"),
                                   QStringLiteral("$link")));
        restarted.setLinkRead(QStringLiteral("!room:example.org"),
                              QStringLiteral("$link"), false);
        QVERIFY(!QFile::exists(path));
    }

    void aRedactedLinkLeavesTheShelfAndItsReadState()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("reading-shelf.json"));
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setReadStatePath(path);
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"),
                                QStringLiteral("$link"), 42)}));
        saved.resolveVisible();
        client.answer(QStringLiteral("$link"), client.opFor.value(QStringLiteral("$link")),
                      QStringLiteral("https://github.com/octo/repo/pull/9"));
        QCOMPARE(saved.links().size(), 1);
        saved.setLinkRead(QStringLiteral("!room:example.org"),
                          QStringLiteral("$link"), true);
        QVERIFY(QFile::exists(path));
        Q_EMIT client.eventRedacted(QStringLiteral("!room:example.org"),
                                    QStringLiteral("$link"));
        QVERIFY(saved.links().isEmpty());
        QVERIFY(!saved.linkRead(QStringLiteral("!room:example.org"),
                                QStringLiteral("$link")));
        QVERIFY(!QFile::exists(path));
    }

    void aLinkTheReaderCannotOpenStaysANormalReference()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true,
            savedList({savedRef(QStringLiteral("!room:example.org"),
                                QStringLiteral("$private"), 42)}));
        saved.resolveVisible();
        client.answer(QStringLiteral("$private"),
                      client.opFor.value(QStringLiteral("$private")),
                      QStringLiteral("https://user:secret@github.com/o/r/issues/1"));
        QVERIFY(saved.links().isEmpty());
        QVERIFY(!saved.openLink(QStringLiteral("!room:example.org"),
                                QStringLiteral("$private")));
        QCOMPARE(saved.count(), 1);
    }

    void unavailableReferencesAreEachAskedOnce()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        Q_EMIT client.accountPrefRead(client.lastType, true, manyRefs(100));
        saved.setTypeFilter(QStringLiteral("text"));
        saved.resolveVisible();
        for (int i = 0; i < client.requested.size(); ++i)
            client.fail(client.requested.at(i));
        QCOMPARE(client.requested.size(), 100);
        QCOMPARE(QSet<QString>(client.requested.cbegin(), client.requested.cend()).size(), 100);
        QCOMPARE(saved.property("unsearchedCount").toInt(), 0);
        QVERIFY(!saved.property("searchLoading").toBool());
    }

    void aTransientLookupFailureOffersRetryAndIsNotReportedAsRedacted()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        const QString event = QStringLiteral("$1");
        Q_EMIT client.accountPrefRead(client.lastType, true,
                                      savedList({savedRef(room, event, 9)}));
        saved.resolveVisible();
        client.fail(event, true);
        const QVariantMap failed = entryFor(saved, event);
        QVERIFY2(failed.value(QStringLiteral("failed")).toBool(),
                 "a transport failure must be retryable, not read as redacted");
        QVERIFY(failed.value(QStringLiteral("resolved")).toBool());
        QVERIFY(!failed.value(QStringLiteral("available")).toBool());

        const int before = client.requested.size();
        QVERIFY(QMetaObject::invokeMethod(&saved, "retryPreview", Q_ARG(QString, room),
                                          Q_ARG(QString, event)));
        QCOMPARE(client.requested.size(), before + 1);
        QVERIFY(!entryFor(saved, event).value(QStringLiteral("failed")).toBool());
        client.answer(event, client.opFor.value(event), QStringLiteral("now readable"));
        QCOMPARE(entryFor(saved, event).value(QStringLiteral("preview")).toString(),
                 QStringLiteral("now readable"));
        QVERIFY(!entryFor(saved, event).value(QStringLiteral("failed")).toBool());
    }

    void aPermanentLookupFailureIsUnavailableAndIsNotRetried()
    {
        SavedFakeClient client;
        client.useOps = true;
        SavedMessagesController saved;
        saved.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        const QString event = QStringLiteral("$1");
        Q_EMIT client.accountPrefRead(client.lastType, true,
                                      savedList({savedRef(room, event, 9)}));
        saved.resolveVisible();
        client.fail(event, false);
        const QVariantMap gone = entryFor(saved, event);
        QVERIFY(!gone.value(QStringLiteral("failed")).toBool());
        QVERIFY(gone.value(QStringLiteral("resolved")).toBool());
        QVERIFY(!gone.value(QStringLiteral("available")).toBool());
        const int before = client.requested.size();
        QVERIFY(QMetaObject::invokeMethod(&saved, "retryPreview", Q_ARG(QString, room),
                                          Q_ARG(QString, event)));
        QCOMPARE(client.requested.size(), before);
    }
};

QTEST_GUILESS_MAIN(SavedMessagesControllerTest)
#include "SavedMessagesControllerTest.moc"
