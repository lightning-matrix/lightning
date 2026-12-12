// CacheStore plaintext security. Decrypted encrypted-room plaintext is
// memory-only: every write path refuses a TimelineEvent with isEncrypted set
// (even decrypted, and for local echoes, edits and reply previews), and the
// marker body never appears in the cache.sqlite file.

#include "storage/CacheStore.h"

#include <QDirIterator>
#include <QFile>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {

const QString kRoom = QStringLiteral("!secure:example.org");
const QString kMarker = QStringLiteral("LIGHTNING_CACHE_TEST_057");

TimelineEvent plainEvent(const QString &eventId, const QString &body)
{
    TimelineEvent e;
    e.eventId = eventId;
    e.roomId = kRoom;
    e.sender = QStringLiteral("@alice:example.org");
    e.body = body;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);
    return e;
}

TimelineEvent encryptedEvent(const QString &eventId, const QString &body)
{
    TimelineEvent e = plainEvent(eventId, body);
    e.isEncrypted = true;
    e.isDecrypted = true;
    return e;
}

}

class CacheStoreSecurityTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();

    void plainEventRoundTrips();
    void encryptedDecryptedEventNotPersisted();
    void encryptedUndecryptableEventNotPersisted();
    void encryptedLocalEchoNotPersisted();
    void encryptedEditNotPersisted();
    void encryptedReplacementPurgesPlaceholder();
    void encryptedReplyPreviewNotPersisted();
    void encryptedMediaMetadataNotPersisted();
    void markerNeverAppearsInDatabaseFile();
    void aRedactedEventScrubsReplyAndMediaFields();
    void aStaleUpdateCannotRestoreARedactedRowAcrossReopen();
    void anAlreadyRedactedRowIsScrubbedOnInsert();
    void redactionAtTheUpsertBoundaryWinsOverAStaleUpdate();

private:
    QString databaseFilePath() const;

    QTemporaryDir m_dataDir;
    CacheStore *m_store = nullptr;
};

void CacheStoreSecurityTest::initTestCase()
{
    QVERIFY(m_dataDir.isValid());
    qputenv("XDG_DATA_HOME", m_dataDir.path().toUtf8());
}

void CacheStoreSecurityTest::init()
{
    m_store = new CacheStore(this);
    QVERIFY(m_store->openFor(QStringLiteral("@cache-test:example.org")));
}

void CacheStoreSecurityTest::cleanup()
{
    m_store->clearAll();
    m_store->close();
    delete m_store;
    m_store = nullptr;
}

QString CacheStoreSecurityTest::databaseFilePath() const
{
    QDirIterator it(m_dataDir.path(), { QStringLiteral("cache.sqlite") },
                    QDir::Files, QDirIterator::Subdirectories);
    return it.hasNext() ? it.next() : QString();
}

void CacheStoreSecurityTest::plainEventRoundTrips()
{
    // The unencrypted path (HTTP/mock backends) is unchanged.
    m_store->appendEvent(plainEvent(QStringLiteral("$plain"),
                                    QStringLiteral("plain body")));
    const auto loaded = m_store->loadTimeline(kRoom);
    QCOMPARE(loaded.size(), 1);
    QCOMPARE(loaded.first().body, QStringLiteral("plain body"));
}

void CacheStoreSecurityTest::encryptedDecryptedEventNotPersisted()
{
    m_store->appendEvent(encryptedEvent(QStringLiteral("$enc1"), kMarker));
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());

    m_store->updateEvent(encryptedEvent(QStringLiteral("$enc1"), kMarker));
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());
}

void CacheStoreSecurityTest::encryptedUndecryptableEventNotPersisted()
{
    TimelineEvent e = encryptedEvent(QStringLiteral("$utd"),
                                     QStringLiteral("[unable to decrypt yet]"));
    e.isDecrypted = false;
    e.undecryptable = true;
    m_store->appendEvent(e);
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());
}

void CacheStoreSecurityTest::encryptedLocalEchoNotPersisted()
{
    TimelineEvent echo = encryptedEvent(QStringLiteral("$echo"), kMarker);
    echo.status = TimelineEvent::Sending;
    echo.isLocalEcho = true;
    echo.transactionId = QStringLiteral("txn1");
    m_store->appendEvent(echo);
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());
}

void CacheStoreSecurityTest::encryptedEditNotPersisted()
{
    TimelineEvent edit = encryptedEvent(QStringLiteral("$edited"), kMarker);
    edit.edited = true;
    m_store->updateEvent(edit);
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());
}

void CacheStoreSecurityTest::encryptedReplacementPurgesPlaceholder()
{
    m_store->appendEvent(plainEvent(QStringLiteral("local:txn9"),
                                    QStringLiteral("placeholder")));
    QCOMPARE(m_store->loadTimeline(kRoom).size(), 1);
    m_store->replaceEventId(QStringLiteral("local:txn9"),
                            encryptedEvent(QStringLiteral("$real"), kMarker));
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());
}

void CacheStoreSecurityTest::encryptedReplyPreviewNotPersisted()
{
    TimelineEvent reply = encryptedEvent(QStringLiteral("$reply"), kMarker);
    reply.replyToEventId = QStringLiteral("$orig");
    reply.replyToSender = QStringLiteral("@bob:example.org");
    reply.replyToPreview = kMarker;
    m_store->appendEvent(reply);
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());
}

void CacheStoreSecurityTest::encryptedMediaMetadataNotPersisted()
{
    const QString marker = QStringLiteral("LIGHTNING_MEDIA_CACHE_TEST_059");
    TimelineEvent media = encryptedEvent(QStringLiteral("$encmedia"), marker);
    media.type = TimelineEvent::Image;
    media.mediaFilename = marker + QStringLiteral(".png");
    media.mediaKey = QStringLiteral("$encmedia");
    media.mediaMimetype = QStringLiteral("image/png");
    media.mediaSourceAvailable = true;
    m_store->appendEvent(media);
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());

    m_store->updateEvent(media);
    QVERIFY(m_store->loadTimeline(kRoom).isEmpty());

    m_store->close();
    const QString path = databaseFilePath();
    QVERIFY(!path.isEmpty());
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray raw = file.readAll();
    QVERIFY(!raw.contains(marker.toUtf8()));
    QVERIFY(m_store->openFor(QStringLiteral("@cache-test:example.org")));
}

void CacheStoreSecurityTest::aRedactedEventScrubsReplyAndMediaFields()
{
    TimelineEvent media = plainEvent(QStringLiteral("$media"),
                                     QStringLiteral("secret caption"));
    media.type = TimelineEvent::Image;
    media.edited = true;
    media.replyToEventId = QStringLiteral("$orig");
    media.replyToSender = QStringLiteral("@bob:example.org");
    media.replyToPreview = QStringLiteral("quoted secret");
    media.mediaMxcUrl = QStringLiteral("mxc://example.org/secret");
    media.mediaMimetype = QStringLiteral("image/png");
    media.mediaFilename = QStringLiteral("secret.png");
    media.mediaSize = 4242;
    media.mediaWidth = 640;
    media.mediaHeight = 480;
    media.mediaThumbnailMxcUrl = QStringLiteral("mxc://example.org/thumb");
    media.mediaKey = QStringLiteral("$media");
    Reaction reaction;
    reaction.key = QStringLiteral("thumbsup");
    reaction.count = 1;
    reaction.byMe = true;
    reaction.myEventId = QStringLiteral("$react");
    media.reactions.append(reaction);
    m_store->appendEvent(media);
    m_store->appendEvent(plainEvent(QStringLiteral("$other"),
                                    QStringLiteral("still here")));

    m_store->markEventRedacted(QStringLiteral("$media"));

    TimelineEvent redacted;
    TimelineEvent other;
    for (const TimelineEvent &e : m_store->loadTimeline(kRoom)) {
        if (e.eventId == QStringLiteral("$media"))
            redacted = e;
        else if (e.eventId == QStringLiteral("$other"))
            other = e;
    }
    QVERIFY(redacted.redacted);
    QVERIFY(!redacted.edited);
    QCOMPARE(redacted.body, QString());
    QCOMPARE(redacted.replyToEventId, QString());
    QCOMPARE(redacted.replyToSender, QString());
    QCOMPARE(redacted.replyToPreview, QString());
    QVERIFY(redacted.mediaMxcUrl.isEmpty());
    QVERIFY(redacted.mediaMimetype.isEmpty());
    QVERIFY(redacted.mediaFilename.isEmpty());
    QCOMPARE(redacted.mediaSize, qint64(0));
    QCOMPARE(redacted.mediaWidth, 0);
    QCOMPARE(redacted.mediaHeight, 0);
    QVERIFY(redacted.mediaThumbnailMxcUrl.isEmpty());
    QVERIFY(redacted.reactions.isEmpty());
    QCOMPARE(other.body, QStringLiteral("still here"));

    const auto find = [this](const QString &eventId) {
        for (const TimelineEvent &e : m_store->loadTimeline(kRoom)) {
            if (e.eventId == eventId)
                return e;
        }
        return TimelineEvent{};
    };
    const auto assertScrubbed = [](const TimelineEvent &e) {
        QVERIFY(e.redacted);
        QVERIFY(!e.edited);
        QCOMPARE(e.body, QString());
        QCOMPARE(e.replyToEventId, QString());
        QCOMPARE(e.replyToSender, QString());
        QCOMPARE(e.replyToPreview, QString());
        QVERIFY(e.mediaMxcUrl.isEmpty());
        QVERIFY(e.mediaMimetype.isEmpty());
        QVERIFY(e.mediaFilename.isEmpty());
        QCOMPARE(e.mediaSize, qint64(0));
        QCOMPARE(e.mediaWidth, 0);
        QCOMPARE(e.mediaHeight, 0);
        QVERIFY(e.mediaThumbnailMxcUrl.isEmpty());
        QVERIFY(e.reactions.isEmpty());
    };

    TimelineEvent stale = media;
    stale.body = QStringLiteral("stale secret");
    stale.replyToPreview = QStringLiteral("stale quote");
    stale.mediaFilename = QStringLiteral("stale.png");
    stale.reactions = media.reactions;
    m_store->updateEvent(stale);
    m_store->appendEvent(stale);
    assertScrubbed(find(QStringLiteral("$media")));

    TimelineEvent already = media;
    already.eventId = QStringLiteral("$already");
    already.redacted = true;
    m_store->appendEvent(already);
    assertScrubbed(find(QStringLiteral("$already")));

    m_store->close();
    QVERIFY(m_store->openFor(QStringLiteral("@cache-test:example.org")));
    assertScrubbed(find(QStringLiteral("$media")));
    assertScrubbed(find(QStringLiteral("$already")));
    QCOMPARE(find(QStringLiteral("$other")).body, QStringLiteral("still here"));
}

void CacheStoreSecurityTest::redactionAtTheUpsertBoundaryWinsOverAStaleUpdate()
{
    TimelineEvent stale = plainEvent(QStringLiteral("$race"),
                                     QStringLiteral("stale body"));
    stale.edited = true;
    stale.replyToPreview = QStringLiteral("stale reply");
    stale.mediaMxcUrl = QStringLiteral("mxc://example.org/stale");
    stale.mediaFilename = QStringLiteral("stale.png");
    stale.mediaSize = 42;
    m_store->appendEvent(stale);

    const QString connection = QStringLiteral("cache-redaction-trigger-test");
    const auto removeConnection = qScopeGuard([&] {
        QSqlDatabase::removeDatabase(connection);
    });
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    db.setDatabaseName(databaseFilePath());
    QVERIFY(db.open());
    QSqlQuery query(db);
    QVERIFY(query.exec(QStringLiteral(
        "CREATE TRIGGER redact_on_upsert BEFORE INSERT ON events "
        "WHEN NEW.event_id='$race' BEGIN "
        "UPDATE events SET redacted=1, body='', reply_preview='', "
        "media_mxc=NULL, media_filename=NULL, media_size=0, edited=0 "
        "WHERE event_id=NEW.event_id; END")));
    const auto dropTrigger = qScopeGuard([&] {
        query.exec(QStringLiteral("DROP TRIGGER redact_on_upsert"));
    });

    m_store->updateEvent(stale);
    const auto loaded = m_store->loadTimeline(kRoom);
    QCOMPARE(loaded.size(), 1);
    const TimelineEvent &redacted = loaded.first();
    QVERIFY(redacted.redacted);
    QVERIFY(!redacted.edited);
    QVERIFY(redacted.body.isEmpty());
    QVERIFY(redacted.replyToPreview.isEmpty());
    QVERIFY(redacted.mediaMxcUrl.isEmpty());
    QVERIFY(redacted.mediaFilename.isEmpty());
    QCOMPARE(redacted.mediaSize, qint64(0));
}

void CacheStoreSecurityTest::aStaleUpdateCannotRestoreARedactedRowAcrossReopen()
{
    TimelineEvent media = plainEvent(QStringLiteral("$stale"),
                                     QStringLiteral("secret caption"));
    media.type = TimelineEvent::Image;
    media.replyToEventId = QStringLiteral("$orig");
    media.replyToSender = QStringLiteral("@bob:example.org");
    media.replyToPreview = QStringLiteral("quoted secret");
    media.mediaMxcUrl = QStringLiteral("mxc://example.org/secret");
    media.mediaFilename = QStringLiteral("secret.png");
    media.mediaMimetype = QStringLiteral("image/png");
    Reaction reaction;
    reaction.key = QStringLiteral("thumbsup");
    reaction.count = 1;
    media.reactions.append(reaction);
    m_store->appendEvent(media);
    m_store->markEventRedacted(QStringLiteral("$stale"));

    m_store->close();
    QVERIFY(m_store->openFor(QStringLiteral("@cache-test:example.org")));

    // A page, edit or decryption answer that was in flight before the
    // redaction must not resurrect what the tombstone removed.
    m_store->updateEvent(media);
    const auto loaded = m_store->loadTimeline(kRoom);
    QCOMPARE(loaded.size(), 1);
    const TimelineEvent &again = loaded.first();
    QCOMPARE(again.eventId, QStringLiteral("$stale"));
    QVERIFY(again.redacted);
    QCOMPARE(again.body, QString());
    QCOMPARE(again.replyToEventId, QString());
    QCOMPARE(again.replyToPreview, QString());
    QVERIFY(again.mediaMxcUrl.isEmpty());
    QVERIFY(again.mediaFilename.isEmpty());
    QVERIFY(again.mediaMimetype.isEmpty());
    QVERIFY(again.reactions.isEmpty());
}

void CacheStoreSecurityTest::anAlreadyRedactedRowIsScrubbedOnInsert()
{
    auto event = plainEvent(QStringLiteral("$redacted-first"),
                            QStringLiteral("old caption"));
    event.type = TimelineEvent::Image;
    event.redacted = true;
    event.replyToPreview = QStringLiteral("old reply");
    event.mediaMxcUrl = QStringLiteral("mxc://example.org/redacted");
    event.mediaFilename = QStringLiteral("old.png");
    m_store->updateEvent(event);

    const auto loaded = m_store->loadTimeline(kRoom);
    QCOMPARE(loaded.size(), 1);
    QVERIFY(loaded.first().redacted);
    QVERIFY(loaded.first().body.isEmpty());
    QVERIFY(loaded.first().replyToPreview.isEmpty());
    QVERIFY(loaded.first().mediaMxcUrl.isEmpty());
    QVERIFY(loaded.first().mediaFilename.isEmpty());
}

void CacheStoreSecurityTest::markerNeverAppearsInDatabaseFile()
{
    m_store->appendEvent(encryptedEvent(QStringLiteral("$final"), kMarker));
    RoomInfo encryptedRoom;
    encryptedRoom.id = kRoom;
    encryptedRoom.name = QStringLiteral("Encrypted room");
    encryptedRoom.encrypted = true;
    encryptedRoom.lastMessagePreview =
        QStringLiteral("LIGHTNING_ROOM_PREVIEW_CACHE_TEST_058");
    m_store->saveRoom(encryptedRoom);
    m_store->close();

    const QString dbPath = databaseFilePath();
    QVERIFY2(!dbPath.isEmpty(), "cache.sqlite not found under test data dir");
    QFile db(dbPath);
    QVERIFY(db.open(QIODevice::ReadOnly));
    const QByteArray raw = db.readAll();
    QVERIFY2(!raw.contains(kMarker.toUtf8()),
             "encrypted-room plaintext leaked into cache.sqlite");

    QVERIFY(m_store->openFor(QStringLiteral("@cache-test:example.org")));
}

QTEST_GUILESS_MAIN(CacheStoreSecurityTest)
#include "CacheStoreSecurityTest.moc"
