
#include "app/SettingsManager.h"
#include "matrix/MediaStoreKey.h"
#include "storage/AppDataPaths.h"
#include "storage/InsecureFallbackSecretStore.h"
#include "storage/SecretStore.h"
#include "storage/StoreKeyCustody.h"

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QSet>
#include <QSettings>
#include <QTemporaryDir>
#include <QtTest>

#include <utility>

namespace msk = matrix::media_store_key;
namespace stk = matrix::store_key;

namespace {

const QString kUser = QStringLiteral("@rokas:media.example");
const QString kOther = QStringLiteral("@other:media.example");
const QString kHs = QStringLiteral("https://media.example");

class FakeStore final : public SecretStore
{
public:
    using SecretStore::SecretStore;

    bool isSecure() const override { return secure; }
    bool isAvailable() const override { return available; }
    QString backendName() const override { return QStringLiteral("fake"); }
    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        ++writes;
        if (locked || failWrites)
            return false;
        m_values.insert(mapKey(userId, key), value);
        return true;
    }
    QString readSecret(const QString &userId, const QString &key) const override
    {
        if (silentWhileLocked && locked) {
            m_lastReadFailed = false;
            return {};
        }
        if (failReads) {
            m_lastReadFailed = true;
            return {};
        }
        m_lastReadFailed = locked;
        if (locked)
            return {};
        const QString mapped = mapKey(userId, key);
        const int seen = ++m_reads[mapped];
        if (seen == 2) {
            const auto it = m_secondRead.constFind(mapped);
            if (it != m_secondRead.constEnd())
                return it.value();
        }
        return m_values.value(mapped);
    }
    bool unlockedForWriting() override { return !locked; }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        if (locked)
            return false;
        m_values.remove(mapKey(userId, key));
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        if (locked)
            return false;
        const QString prefix = userId + QLatin1Char('\x1f');
        for (auto it = m_values.begin(); it != m_values.end();) {
            if (it.key().startsWith(prefix))
                it = m_values.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return {}; }
    bool lastReadFailed() const override { return m_lastReadFailed; }
    bool missesAreInconclusive() const override { return inconclusive; }

    void put(const QString &userId, const QString &key, const QString &value)
    {
        m_values.insert(mapKey(userId, key), value);
    }
    QString get(const QString &userId, const QString &key) const
    {
        return m_values.value(mapKey(userId, key));
    }
    void answerSecondReadWith(const QString &userId, const QString &key,
                              const QString &value)
    {
        m_secondRead.insert(mapKey(userId, key), value);
    }

    bool secure = true;
    bool available = true;
    bool locked = false;
    bool silentWhileLocked = false;
    bool failWrites = false;
    bool failReads = false;
    bool inconclusive = false;
    int writes = 0;

private:
    static QString mapKey(const QString &userId, const QString &key)
    {
        return userId + QLatin1Char('\x1f') + key;
    }

    QHash<QString, QString> m_values;
    QHash<QString, QString> m_secondRead;
    mutable QHash<QString, int> m_reads;
    mutable bool m_lastReadFailed = false;
};

const QString kName = QLatin1String(msk::kSecretName);

void seedToken(FakeStore &store, const QString &userId)
{
    store.put(userId, QLatin1String(msk::kAccessTokenName),
              QStringLiteral("syt_token_") + userId);
}

}

class MediaStoreKeyTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();

    void anAbsentKeyIsCreatedOnceAndThenReused();
    void aLockedKeyringNeverGetsANewKey();
    void aKeyringThatAnswersNothingWhileLockedGetsNoKeyEither();
    void aSecureStoreWhoseMissesAreInconclusiveGetsNoKey();
    void anUnavailableBackendGetsNoKey();
    void whileTheBackendCannotTellAnExistingKeyIsUsedButNoneIsMade();
    void aFallbackGroupHoldingAMediaKeyStillMigratesWhole();
    void aDamagedRecordIsNeverOverwritten();
    void aKeyThatWasNotStoredIsNotUsed();
    void noAccountMeansNoKeyAndNoWrite();
    void theKeyNeverReachesALogLine();
    void signingOutDeletesTheMediaKeyWithTheTokens();
    void removingOneAccountLeavesTheOthersKey();
    void theCreationPolicyNeverOverridesABackendThatCannotAnswer();
    void aDesktopWithNoKeyringKeepsAKeyForUnencryptedRoomsOnly();
    void aFallbackHoldingNothingForTheAccountMakesNoKey();
    void everyStoreKindGetsIndependentBytes();
    void anUnavailableProviderOrInconclusiveMissGeneratesNothing();
    void absenceWithoutFreshOwnershipMakesNoKey();
    void theCustodyStatesStayDistinguishable();
    void aKeyWhoseReadBackDiffersIsNeverCreated();
    void theMediaKindAliasesTheExistingMediaStoreKey();
    void searchDecisionCoversEveryCustodyAndProtectionState();
    void searchDecisionNeverSelectsPlaintextWithoutAnAnswer();
    void protectionMarkerClassificationIsAccountScoped();
    void searchDecisionLeavesStoreFilesUntouched();

private:
    QTemporaryDir m_configHome;
};

void MediaStoreKeyTest::initTestCase()
{
    QVERIFY(m_configHome.isValid());
    qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(QStringLiteral("media-store-key-test"));
}

void MediaStoreKeyTest::init()
{
    QSettings settings;
    settings.clear();
    settings.sync();
}

void MediaStoreKeyTest::anAbsentKeyIsCreatedOnceAndThenReused()
{
    FakeStore store;
    seedToken(store, kUser);
    const msk::Resolution first = msk::resolve(&store, kUser);
    QVERIFY(first.created);
    QCOMPARE(first.key.size(), msk::kKeyBytes);
    QCOMPARE(store.get(kUser, kName), QString::fromLatin1(first.key.toHex()));

    const int writesBefore = store.writes;
    const msk::Resolution second = msk::resolve(&store, kUser);
    QVERIFY(!second.created);
    QCOMPARE(second.found, msk::Found::Present);
    QCOMPARE(second.key, first.key);
    QCOMPARE(store.writes, writesBefore);

    FakeStore otherStore;
    seedToken(otherStore, kUser);
    QVERIFY(msk::resolve(&otherStore, kUser).key != first.key);
}

void MediaStoreKeyTest::aLockedKeyringNeverGetsANewKey()
{
    FakeStore store;
    seedToken(store, kUser);
    const QString existing(64, QLatin1Char('a'));
    store.put(kUser, kName, existing);
    store.locked = true;

    const msk::Resolution r = msk::resolve(&store, kUser);
    QCOMPARE(r.found, msk::Found::Unreadable);
    QVERIFY(r.key.isEmpty());
    QVERIFY(!r.created);
    QCOMPARE(store.writes, 0);
    store.locked = false;
    QCOMPARE(store.get(kUser, kName), existing);
}

void MediaStoreKeyTest::aKeyringThatAnswersNothingWhileLockedGetsNoKeyEither()
{
    FakeStore store;
    seedToken(store, kUser);
    const QString existing(64, QLatin1Char('b'));
    store.put(kUser, kName, existing);
    store.locked = true;
    store.silentWhileLocked = true;

    const msk::Resolution r = msk::resolve(&store, kUser);
    QVERIFY(r.key.isEmpty());
    QVERIFY(!r.created);
    QCOMPARE(store.writes, 0);
    store.locked = false;
    QCOMPARE(store.get(kUser, kName), existing);
}

void MediaStoreKeyTest::aSecureStoreWhoseMissesAreInconclusiveGetsNoKey()
{
    FakeStore store;
    seedToken(store, kUser);
    store.inconclusive = true;
    const msk::Resolution r = msk::resolve(&store, kUser);
    QCOMPARE(r.found, msk::Found::Unreadable);
    QVERIFY(r.key.isEmpty());
    QCOMPARE(store.writes, 0);
}

void MediaStoreKeyTest::anUnavailableBackendGetsNoKey()
{
    FakeStore store;
    seedToken(store, kUser);
    store.available = false;
    const msk::Resolution r = msk::resolve(&store, kUser);
    QVERIFY(r.key.isEmpty());
    QCOMPARE(r.found, msk::Found::Unreadable);
    QCOMPARE(store.writes, 0);
}

void MediaStoreKeyTest::whileTheBackendCannotTellAnExistingKeyIsUsedButNoneIsMade()
{
    FakeStore store;
    seedToken(store, kUser);
    const msk::Resolution absent = msk::resolve(&store, kUser, false);
    QVERIFY(absent.key.isEmpty());
    QVERIFY(!absent.created);
    QCOMPARE(store.writes, 0);

    const msk::Resolution made = msk::resolve(&store, kUser);
    QVERIFY(made.created);
    const msk::Resolution reused = msk::resolve(&store, kUser, false);
    QCOMPARE(reused.found, msk::Found::Present);
    QCOMPARE(reused.key, made.key);
}

void MediaStoreKeyTest::aFallbackGroupHoldingAMediaKeyStillMigratesWhole()
{
    const QString slug = matrix::app_data::safeUserSlug(kUser);
    const QString mediaKey(64, QLatin1Char('c'));
    const QString group = QStringLiteral("secrets/") + kUser + QLatin1Char('/');
    {
        QSettings seed;
        const QString base = QStringLiteral("accounts/") + slug + QLatin1Char('/');
        seed.setValue(base + QStringLiteral("userId"), kUser);
        seed.setValue(base + QStringLiteral("homeserver"), kHs);
        seed.setValue(base + QStringLiteral("deviceId"), QStringLiteral("DEVICE"));
        seed.setValue(base + QStringLiteral("authType"), QStringLiteral("password"));
        seed.setValue(base + QStringLiteral("addedAt"),
                      QStringLiteral("2026-09-01T00:00:00"));
        seed.setValue(QStringLiteral("accounts/active"), kUser);
        seed.setValue(group + QLatin1String(msk::kAccessTokenName),
                      QStringLiteral("syt_plaintext"));
        seed.setValue(group + kName, mediaKey);
        seed.sync();
    }

    FakeStore secure;
    SettingsManager settings;
    settings.setSecretStore(&secure);

    QCOMPARE(secure.get(kUser, QLatin1String(msk::kAccessTokenName)),
             QStringLiteral("syt_plaintext"));
    QCOMPARE(secure.get(kUser, kName), mediaKey);
    QSettings after;
    QVERIFY2(!after.contains(group + QLatin1String(msk::kAccessTokenName)),
             "the access token was left in plaintext");
    QVERIFY2(!after.contains(group + kName), "the media key was left in plaintext");
    const msk::Resolution r = msk::read(&secure, kUser);
    QCOMPARE(r.found, msk::Found::Present);
    QCOMPARE(QString::fromLatin1(r.key.toHex()), mediaKey);
}

void MediaStoreKeyTest::aDamagedRecordIsNeverOverwritten()
{
    for (const QString &damaged : { QString(63, QLatin1Char('a')),
                                    QString(64, QLatin1Char('A')),
                                    QString(64, QLatin1Char('g')),
                                    QStringLiteral("not a key") }) {
        FakeStore store;
        seedToken(store, kUser);
        store.put(kUser, kName, damaged);
        const msk::Resolution r = msk::resolve(&store, kUser);
        QVERIFY2(r.key.isEmpty(), qPrintable(damaged));
        QCOMPARE(r.found, msk::Found::Unreadable);
        QCOMPARE(store.writes, 0);
        QCOMPARE(store.get(kUser, kName), damaged);
    }
}

void MediaStoreKeyTest::aKeyThatWasNotStoredIsNotUsed()
{
    FakeStore store;
    seedToken(store, kUser);
    store.failWrites = true;
    const msk::Resolution r = msk::resolve(&store, kUser);
    QVERIFY(r.key.isEmpty());
    QVERIFY(!r.created);
    QCOMPARE(store.writes, 1);
}

void MediaStoreKeyTest::noAccountMeansNoKeyAndNoWrite()
{
    FakeStore store;
    QVERIFY(msk::resolve(&store, QString()).key.isEmpty());
    QVERIFY(msk::resolve(nullptr, kUser).key.isEmpty());
    QVERIFY(msk::resolve(&store, kUser).key.isEmpty());
    QCOMPARE(store.writes, 0);
}

void MediaStoreKeyTest::theKeyNeverReachesALogLine()
{
    static QStringList captured;
    captured.clear();
    const QtMessageHandler previous = qInstallMessageHandler(
        [](QtMsgType, const QMessageLogContext &, const QString &message) {
            captured << message;
        });
    FakeStore store;
    seedToken(store, kUser);
    const msk::Resolution created = msk::resolve(&store, kUser);
    const msk::Resolution again = msk::resolve(&store, kUser);
    qInstallMessageHandler(previous);
    QCOMPARE(created.key.size(), msk::kKeyBytes);
    const QString hex = QString::fromLatin1(created.key.toHex());
    for (const QString &line : std::as_const(captured))
        QVERIFY2(!line.contains(hex.left(16)), "the key was logged");
    QCOMPARE(QString::fromLatin1(msk::describe(created)), QStringLiteral("created"));
    QCOMPARE(QString::fromLatin1(msk::describe(again)), QStringLiteral("present"));
}

void MediaStoreKeyTest::signingOutDeletesTheMediaKeyWithTheTokens()
{
    FakeStore store;
    SettingsManager settings;
    settings.setSecretStore(&store);
    settings.saveSession(kHs, kUser, QStringLiteral("DEVICE"),
                         QStringLiteral("syt_access"));
    const msk::Resolution r = msk::resolve(&store, kUser);
    QVERIFY(r.created);
    QVERIFY(!store.get(kUser, kName).isEmpty());

    QVERIFY(settings.clearSessionForAccount(kUser));
    QVERIFY2(store.get(kUser, kName).isEmpty(),
             "the media key outlived the account's sign-out");
    settings.saveSession(kHs, kUser, QStringLiteral("DEVICE2"),
                         QStringLiteral("syt_access2"));
    const msk::Resolution next = msk::resolve(&store, kUser);
    QVERIFY(next.created);
    QVERIFY(next.key != r.key);
}

void MediaStoreKeyTest::removingOneAccountLeavesTheOthersKey()
{
    FakeStore store;
    SettingsManager settings;
    settings.setSecretStore(&store);
    settings.saveSession(kHs, kUser, QStringLiteral("DEVICE"),
                         QStringLiteral("syt_one"));
    settings.saveSession(kHs, kOther, QStringLiteral("DEVICE"),
                         QStringLiteral("syt_two"));
    const QByteArray mine = msk::resolve(&store, kUser).key;
    const QByteArray theirs = msk::resolve(&store, kOther).key;
    QCOMPARE(mine.size(), msk::kKeyBytes);
    QCOMPARE(theirs.size(), msk::kKeyBytes);

    QVERIFY(settings.clearSessionForAccount(kUser));
    QVERIFY(store.get(kUser, kName).isEmpty());
    const msk::Resolution kept = msk::resolve(&store, kOther);
    QCOMPARE(kept.found, msk::Found::Present);
    QCOMPARE(kept.key, theirs);
}

void MediaStoreKeyTest::theCreationPolicyNeverOverridesABackendThatCannotAnswer()
{
    for (const bool inconclusive : { false, true }) {
        for (const bool secure : { false, true })
            QVERIFY(!msk::mayCreate(true, inconclusive, secure));
    }
    QVERIFY(msk::mayCreate(false, false, true));
    QVERIFY(msk::mayCreate(false, false, false));
    QVERIFY(msk::mayCreate(false, true, false));
    QVERIFY(!msk::mayCreate(false, true, true));

    msk::Resolution withKey;
    withKey.key = QByteArray(msk::kKeyBytes, '\x01');
    QVERIFY(msk::admitsEncryptedRooms(withKey, true));
    QVERIFY(!msk::admitsEncryptedRooms(withKey, false));
    QVERIFY(!msk::admitsEncryptedRooms(msk::Resolution{}, true));
}

void MediaStoreKeyTest::aDesktopWithNoKeyringKeepsAKeyForUnencryptedRoomsOnly()
{
    InsecureFallbackSecretStore store(nullptr,true);
    QVERIFY(store.missesAreInconclusive());
    QVERIFY(!store.isSecure());
    QVERIFY(store.storeSecret(kUser, QLatin1String(msk::kAccessTokenName),
                              QStringLiteral("syt_no_keyring")));
    QCOMPARE(store.readSecret(kUser, QLatin1String(msk::kAccessTokenName)),
             QStringLiteral("syt_no_keyring"));
    const bool unavailable = !store.isAvailable() || store.lastReadFailed();
    const bool mayCreate =
        msk::mayCreate(unavailable, store.missesAreInconclusive(), store.isSecure());
    QVERIFY(mayCreate);

    const msk::Resolution first = msk::resolve(&store, kUser, mayCreate);
    QVERIFY2(first.created, msk::describe(first));
    QCOMPARE(first.key.size(), msk::kKeyBytes);
    QVERIFY(!msk::admitsEncryptedRooms(first, store.isSecure()));

    InsecureFallbackSecretStore again(nullptr, true);
    const msk::Resolution second = msk::resolve(&again, kUser, mayCreate);
    QCOMPARE(second.found, msk::Found::Present);
    QCOMPARE(second.key, first.key);
    QVERIFY(!msk::admitsEncryptedRooms(second, again.isSecure()));
}

void MediaStoreKeyTest::aFallbackHoldingNothingForTheAccountMakesNoKey()
{
    InsecureFallbackSecretStore store(nullptr,true);
    QVERIFY(store.storeSecret(kOther, QLatin1String(msk::kAccessTokenName),
                              QStringLiteral("syt_other")));
    const msk::Resolution r = msk::resolve(
        &store, kUser, msk::mayCreate(false, store.missesAreInconclusive(), store.isSecure()));
    QVERIFY(r.key.isEmpty());
    QVERIFY(!r.created);
    QCOMPARE(r.found, msk::Found::Unreadable);
    QSettings settings;
    QVERIFY2(!settings.contains(QStringLiteral("secrets/") + kUser + QLatin1Char('/') + kName),
             "a key was written for an account the fallback does not hold");
}

void MediaStoreKeyTest::everyStoreKindGetsIndependentBytes()
{
    FakeStore store;
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    const stk::StoreKeyKind kinds[] = {
        stk::StoreKeyKind::State, stk::StoreKeyKind::EventCache,
        stk::StoreKeyKind::Crypto, stk::StoreKeyKind::Media,
        stk::StoreKeyKind::Search,
    };
    QSet<QString> names;
    QSet<QString> bytes;
    for (const stk::StoreKeyKind kind : kinds) {
        const QString name = QLatin1String(stk::secretName(kind));
        QVERIFY(!name.isEmpty());
        names.insert(name);
        const stk::Resolution made = stk::resolve(&store, account, kind, true);
        QVERIFY2(made.created, stk::describe(made.state));
        QCOMPARE(made.state, stk::ResolutionState::Present);
        QCOMPARE(made.key.size(), stk::kKeyBytes);
        const QString hex = QString::fromLatin1(made.key.toHex());
        QVERIFY(!bytes.contains(hex));
        bytes.insert(hex);
        QCOMPARE(store.get(kUser, name), hex);

        const stk::Resolution again = stk::read(&store, account, kind);
        QCOMPARE(again.state, stk::ResolutionState::Present);
        QCOMPARE(again.key, made.key);
        QVERIFY(!again.created);
    }
    QCOMPARE(names.size(), 5);
    QCOMPARE(bytes.size(), 5);
    QCOMPARE(store.writes, 5);
}

void MediaStoreKeyTest::anUnavailableProviderOrInconclusiveMissGeneratesNothing()
{
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };

    FakeStore unavailable;
    unavailable.available = false;
    const stk::Resolution noBackend =
        stk::resolve(&unavailable, account, stk::StoreKeyKind::State, true);
    QCOMPARE(noBackend.state, stk::ResolutionState::Unreadable);
    QVERIFY(noBackend.key.isEmpty());
    QVERIFY(!noBackend.created);
    QCOMPARE(unavailable.writes, 0);

    for (bool secure : {true, false}) {
        FakeStore inconclusive;
        inconclusive.secure = secure;
        inconclusive.inconclusive = true;
        const stk::Resolution noAnswer =
            stk::resolve(&inconclusive, account, stk::StoreKeyKind::State, true);
        QCOMPARE(noAnswer.state, stk::ResolutionState::Unreadable);
        QVERIFY(noAnswer.key.isEmpty());
        QVERIFY(!noAnswer.created);
        QCOMPARE(inconclusive.writes, 0);
    }

    FakeStore insecure;
    insecure.secure = false;
    const stk::Resolution unsupported =
        stk::resolve(&insecure, account, stk::StoreKeyKind::State, true);
    QCOMPARE(unsupported.state, stk::ResolutionState::Unsupported);
    QVERIFY(unsupported.key.isEmpty());
    QVERIFY(!unsupported.created);
    QCOMPARE(insecure.writes, 0);
}

void MediaStoreKeyTest::absenceWithoutFreshOwnershipMakesNoKey()
{
    FakeStore store;
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    const stk::Resolution r =
        stk::resolve(&store, account, stk::StoreKeyKind::Crypto, false);
    QCOMPARE(r.state, stk::ResolutionState::AbsentConfirmed);
    QVERIFY(r.key.isEmpty());
    QVERIFY(!r.created);
    QCOMPARE(store.writes, 0);
}

void MediaStoreKeyTest::theCustodyStatesStayDistinguishable()
{
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    const QString name = QLatin1String(stk::secretName(stk::StoreKeyKind::State));

    FakeStore present;
    present.put(kUser, name, QString(64, QLatin1Char('a')));
    const stk::Resolution shown = stk::read(&present, account, stk::StoreKeyKind::State);
    QCOMPARE(shown.state, stk::ResolutionState::Present);
    QCOMPARE(shown.key.size(), stk::kKeyBytes);
    QVERIFY(!shown.created);

    FakeStore absent;
    QCOMPARE(stk::read(&absent, account, stk::StoreKeyKind::State).state,
             stk::ResolutionState::AbsentConfirmed);

    FakeStore locked;
    locked.put(kUser, name, QString(64, QLatin1Char('b')));
    locked.locked = true;
    QCOMPARE(stk::read(&locked, account, stk::StoreKeyKind::State).state,
             stk::ResolutionState::Locked);

    FakeStore silentLocked;
    silentLocked.put(kUser, name, QString(64, QLatin1Char('c')));
    silentLocked.locked = true;
    silentLocked.silentWhileLocked = true;
    QCOMPARE(stk::read(&silentLocked, account, stk::StoreKeyKind::State).state,
             stk::ResolutionState::Locked);

    FakeStore unreadable;
    unreadable.failReads = true;
    QCOMPARE(stk::read(&unreadable, account, stk::StoreKeyKind::State).state,
             stk::ResolutionState::Unreadable);

    FakeStore corrupt;
    corrupt.put(kUser, name, QStringLiteral("not-a-key"));
    const stk::Resolution damaged = stk::read(&corrupt, account, stk::StoreKeyKind::State);
    QCOMPARE(damaged.state, stk::ResolutionState::Corrupt);
    QVERIFY(damaged.key.isEmpty());

    FakeStore unsupported;
    QCOMPARE(stk::read(&unsupported, account,
                       static_cast<stk::StoreKeyKind>(99)).state,
             stk::ResolutionState::Unsupported);
    QCOMPARE(stk::read(&unsupported, stk::AccountBinding{},
                       stk::StoreKeyKind::State).state,
             stk::ResolutionState::Unsupported);
    QCOMPARE(unsupported.writes, 0);
    QVERIFY(!stk::secretName(static_cast<stk::StoreKeyKind>(99)));
}

void MediaStoreKeyTest::aKeyWhoseReadBackDiffersIsNeverCreated()
{
    FakeStore store;
    seedToken(store, kUser);
    const msk::Resolution media = msk::resolve(&store, kUser);
    QVERIFY(media.created);
    const QString mediaHex =
        store.get(kUser, QLatin1String(msk::kSecretName));
    QCOMPARE(QString::fromLatin1(media.key.toHex()), mediaHex);
    const int writesBefore = store.writes;

    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    const QString stateName =
        QLatin1String(stk::secretName(stk::StoreKeyKind::State));
    store.answerSecondReadWith(kUser, stateName, QString(64, QLatin1Char('f')));

    const stk::Resolution r =
        stk::resolve(&store, account, stk::StoreKeyKind::State, true);
    QVERIFY(!r.created);
    QVERIFY(r.key.isEmpty());
    QCOMPARE(r.state, stk::ResolutionState::Corrupt);
    QCOMPARE(store.writes, writesBefore + 1);
    QCOMPARE(store.get(kUser, QLatin1String(msk::kSecretName)), mediaHex);
}

void MediaStoreKeyTest::theMediaKindAliasesTheExistingMediaStoreKey()
{
    QCOMPARE(QString::fromLatin1(stk::secretName(stk::StoreKeyKind::Media)),
             QString::fromLatin1(msk::kSecretName));

    FakeStore store;
    seedToken(store, kUser);
    const msk::Resolution media = msk::resolve(&store, kUser);
    QVERIFY(media.created);
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    const stk::Resolution typed =
        stk::read(&store, account, stk::StoreKeyKind::Media);
    QCOMPARE(typed.state, stk::ResolutionState::Present);
    QCOMPARE(typed.key, media.key);

    const int writesBefore = store.writes;
    const stk::Resolution reused =
        stk::resolve(&store, account, stk::StoreKeyKind::Media, true);
    QCOMPARE(reused.state, stk::ResolutionState::Present);
    QCOMPARE(reused.key, media.key);
    QVERIFY(!reused.created);
    QCOMPARE(store.writes, writesBefore);

    FakeStore fresh;
    const stk::Resolution created =
        stk::resolve(&fresh, account, stk::StoreKeyKind::Media, true);
    QVERIFY(created.created);
    const msk::Resolution legacy = msk::read(&fresh, kUser);
    QCOMPARE(legacy.found, msk::Found::Present);
    QCOMPARE(legacy.key, created.key);
}

void MediaStoreKeyTest::searchDecisionCoversEveryCustodyAndProtectionState()
{
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    stk::Resolution present;
    present.state = stk::ResolutionState::Present;
    present.key = QByteArray(stk::kKeyBytes, 'k');
    stk::Resolution absent;
    absent.state = stk::ResolutionState::AbsentConfirmed;
    stk::Resolution locked;
    locked.state = stk::ResolutionState::Locked;
    stk::Resolution unreadable;
    unreadable.state = stk::ResolutionState::Unreadable;
    stk::Resolution corrupt;
    corrupt.state = stk::ResolutionState::Corrupt;
    stk::Resolution unsupported;
    unsupported.state = stk::ResolutionState::Unsupported;

    const auto decide = [&](const stk::Resolution &search,
                            stk::AccountProtection protection,
                            bool backend = true) {
        return stk::decideSearchKey(account, search, backend, protection);
    };

    QCOMPARE(stk::searchKeyFfiState(decide(present, stk::AccountProtection::Unprotected)), 1);
    QCOMPARE(stk::searchKeyFfiState(decide(present, stk::AccountProtection::Protected)), 1);
    QCOMPARE(decide(present, stk::AccountProtection::Protected).key, present.key);

    QCOMPARE(stk::searchKeyFfiState(decide(absent, stk::AccountProtection::Unprotected)), 0);
    QCOMPARE(stk::searchKeyFfiState(decide(absent, stk::AccountProtection::Protected)), 2);
    for (const stk::Resolution *bad : {&locked, &unreadable, &corrupt, &unsupported}) {
        QCOMPARE(stk::searchKeyFfiState(decide(*bad, stk::AccountProtection::Unprotected)), 2);
        QCOMPARE(stk::searchKeyFfiState(decide(*bad, stk::AccountProtection::Protected)), 2);
        QVERIFY(decide(*bad, stk::AccountProtection::Unprotected).key.isEmpty());
    }
    QCOMPARE(stk::searchKeyFfiState(
                 decide(absent, stk::AccountProtection::Unknown)), 2);
    QCOMPARE(stk::searchKeyFfiState(
                 decide(present, stk::AccountProtection::Unknown)), 2);
    const stk::AccountBinding unbound{ QString(), QString() };
    QCOMPARE(stk::searchKeyFfiState(stk::decideSearchKey(
                 unbound, absent, true, stk::AccountProtection::Unprotected)), 2);
}

void MediaStoreKeyTest::searchDecisionNeverSelectsPlaintextWithoutAnAnswer()
{
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    stk::Resolution absent;
    absent.state = stk::ResolutionState::AbsentConfirmed;
    stk::Resolution present;
    present.state = stk::ResolutionState::Present;
    present.key = QByteArray(stk::kKeyBytes, 'k');
    for (const stk::Resolution *search : {&absent, &present}) {
        QCOMPARE(stk::searchKeyFfiState(stk::decideSearchKey(
                     account, *search, false,
                     stk::AccountProtection::Unprotected)), 2);
    }
    FakeStore unavailable;
    unavailable.available = false;
    const stk::Resolution read =
        stk::read(&unavailable, account, stk::StoreKeyKind::Search);
    QCOMPARE(read.state, stk::ResolutionState::Unreadable);
    QCOMPARE(stk::searchKeyFfiState(stk::decideSearchKey(
                 account, read, unavailable.isAvailable(),
                 stk::AccountProtection::Protected)), 2);
    QCOMPARE(unavailable.writes, 0);
}

void MediaStoreKeyTest::protectionMarkerClassificationIsAccountScoped()
{
    const QString account = QStringLiteral("record-one");
    const QByteArray plain = R"({"layout_version":1,"account_record_id":"record-one","active_generation":"g1","stores":{"state":{"mode":"plain"},"search":{"mode":"plain"}}})";
    const QByteArray protectedStore = R"({"layout_version":1,"account_record_id":"record-one","active_generation":"g1","stores":{"state":{"mode":"sdk-values-v1","key_id":"00112233445566778899aabbccddeeff"},"search":{"mode":"plain"}}})";
    const QByteArray sqlcipher = R"({"layout_version":1,"account_record_id":"record-one","active_generation":"g1","stores":{"search":{"mode":"sqlcipher-v4-v1","key_id":"00112233445566778899aabbccddeeff"}}})";
    QVERIFY(stk::classifyProtectionMarker(plain, account)
            == stk::AccountProtection::Unprotected);
    QVERIFY(stk::classifyProtectionMarker(protectedStore, account)
            == stk::AccountProtection::Protected);
    QVERIFY(stk::classifyProtectionMarker(sqlcipher, account)
            == stk::AccountProtection::Protected);
    QVERIFY(stk::classifyProtectionMarker(plain, QStringLiteral("record-two"))
            == stk::AccountProtection::Unknown);
    QVERIFY(stk::classifyProtectionMarker(QByteArrayLiteral("not json"), account)
            == stk::AccountProtection::Unknown);
    QVERIFY(stk::classifyProtectionMarker(
                QByteArrayLiteral("{\"layout_version\":2,\"account_record_id\":\"record-one\",\"stores\":{}}"),
                account)
            == stk::AccountProtection::Unknown);
    QVERIFY(stk::classifyProtectionMarker(
                QByteArrayLiteral("{\"layout_version\":1,\"account_record_id\":\"record-one\",\"stores\":{\"search\":{\"mode\":\"new-mode\"}}}"),
                account)
            == stk::AccountProtection::Unknown);
    QVERIFY(stk::classifyProtectionMarker(QByteArray(), account)
            == stk::AccountProtection::Unknown);
    const QByteArray emptyStores =
        R"({"layout_version":1,"account_record_id":"record-one","stores":{}})";
    const auto emptyProtection = stk::classifyProtectionMarker(emptyStores, account);
    QVERIFY(emptyProtection == stk::AccountProtection::Unknown);
    stk::Resolution absent;
    absent.state = stk::ResolutionState::AbsentConfirmed;
    QCOMPARE(stk::searchKeyFfiState(stk::decideSearchKey(
                 stk::AccountBinding{ account, kUser }, absent, true,
                 emptyProtection)), 2);
}

void MediaStoreKeyTest::searchDecisionLeavesStoreFilesUntouched()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray main = QByteArrayLiteral("main-bytes");
    const QByteArray wal = QByteArrayLiteral("wal-bytes");
    const QByteArray shm = QByteArrayLiteral("shm-bytes");
    for (const auto &pair : {std::pair<QString, QByteArray>{QStringLiteral("lightning-search.sqlite3"), main},
                             std::pair<QString, QByteArray>{QStringLiteral("lightning-search.sqlite3-wal"), wal},
                             std::pair<QString, QByteArray>{QStringLiteral("lightning-search.sqlite3-shm"), shm}}) {
        QFile file(dir.filePath(pair.first));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(pair.second), static_cast<qint64>(pair.second.size()));
    }
    const stk::AccountBinding account{ QStringLiteral("record-one"), kUser };
    stk::Resolution absent;
    absent.state = stk::ResolutionState::AbsentConfirmed;
    QCOMPARE(stk::searchKeyFfiState(stk::decideSearchKey(
                 account, absent, true, stk::AccountProtection::Protected)), 2);
    const auto read = [&](const QString &name) {
        QFile file(dir.filePath(name));
        if (!file.open(QIODevice::ReadOnly))
            return QByteArray();
        return file.readAll();
    };
    QCOMPARE(read(QStringLiteral("lightning-search.sqlite3")), main);
    QCOMPARE(read(QStringLiteral("lightning-search.sqlite3-wal")), wal);
    QCOMPARE(read(QStringLiteral("lightning-search.sqlite3-shm")), shm);
}

QTEST_GUILESS_MAIN(MediaStoreKeyTest)
#include "MediaStoreKeyTest.moc"
