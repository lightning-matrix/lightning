#include "storage/SecretProviderMigration.h"
#include "storage/PortableSecretStore.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

namespace {

class FakeVaultCodec final : public PassphraseVaultCodec
{
public:
    struct Shared {
        bool failWrites = false;
        bool dropWrites = false;
    };

    std::shared_ptr<Shared> state = std::make_shared<Shared>();

    bool isAvailable() const override { return true; }

    bool read(const QString &path, const QString &passphrase, const Account &account,
              QHash<QString, QString> *out, QString *error) override
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            if (error)
                *error = QStringLiteral("no vault");
            return false;
        }
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        if (!document.isObject()) {
            if (error)
                *error = QStringLiteral("unreadable vault");
            return false;
        }
        const QJsonObject object = document.object();
        if (object.value(QStringLiteral("recordId")).toString() != account.recordId
            || object.value(QStringLiteral("userId")).toString() != account.userId
            || object.value(QStringLiteral("providerIdentity")).toString()
                   != account.providerIdentity) {
            if (error)
                *error = QStringLiteral("account-mismatch");
            return false;
        }
        if (object.value(QStringLiteral("passphrase")).toString() != passphrase) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        if (out) {
            out->clear();
            const QJsonObject secrets = object.value(QStringLiteral("secrets")).toObject();
            for (auto it = secrets.constBegin(); it != secrets.constEnd(); ++it)
                out->insert(it.key(), it.value().toString());
        }
        return true;
    }

    bool write(const QString &path, const QString &passphrase, const Account &account,
               const QHash<QString, QString> &secrets, QString *error) override
    {
        if (state->failWrites) {
            if (error)
                *error = QStringLiteral("write-failed");
            return false;
        }
        if (state->dropWrites)
            return true;
        QJsonObject secretObject;
        for (auto it = secrets.constBegin(); it != secrets.constEnd(); ++it)
            secretObject.insert(it.key(), it.value());
        QJsonObject object;
        object.insert(QStringLiteral("passphrase"), passphrase);
        object.insert(QStringLiteral("recordId"), account.recordId);
        object.insert(QStringLiteral("userId"), account.userId);
        object.insert(QStringLiteral("providerIdentity"), account.providerIdentity);
        object.insert(QStringLiteral("secrets"), secretObject);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error)
                *error = QStringLiteral("write-failed");
            return false;
        }
        file.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
        file.close();
        return file.error() == QFileDevice::NoError;
    }

    QString kind() const override
    {
        return QString::fromLatin1(kPassphraseVaultBackendKind);
    }
};

PassphraseVaultCodec::Account accountFor(const QString &record, const QString &user)
{
    return PassphraseVaultCodec::Account{
        record, QStringLiteral("https://matrix.example.org"), user,
        QStringLiteral("LIGHTNINGDEVICE1"), user};
}

PassphraseSecretStore::CodecFactory factoryFor(FakeVaultCodec *codec)
{
    return [codec]() -> std::unique_ptr<PassphraseVaultCodec> {
        return std::unique_ptr<PassphraseVaultCodec>(new FakeVaultCodec(*codec));
    };
}

class FakeStore final : public SecretStore
{
public:
    explicit FakeStore(QString kind, QObject *parent = nullptr)
        : SecretStore(parent), m_kind(std::move(kind))
    {
    }

    bool isSecure() const override { return secure; }
    bool isAvailable() const override { return available; }
    QString backendName() const override { return QStringLiteral("fake store"); }
    QString backendKind() const override { return m_kind; }

    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        ++writeCalls;
        if (!available || failWrites) {
            m_lastError = QStringLiteral("write refused");
            return false;
        }
        m_byUser[userId].insert(key, corruptWrites ? value + QLatin1Char('x') : value);
        return true;
    }

    QString readSecret(const QString &userId, const QString &key) const override
    {
        m_lastReadFailed = false;
        if (!available || unreadable) {
            m_lastReadFailed = true;
            m_lastError = QStringLiteral("could not be read");
            return {};
        }
        m_lastError.clear();
        return m_byUser.value(userId).value(key);
    }

    bool deleteSecret(const QString &userId, const QString &key) override
    {
        return m_byUser[userId].remove(key) > 0;
    }

    bool clearAccountSecrets(const QString &userId) override
    {
        ++clearCalls;
        if (failClears) {
            m_lastError = QStringLiteral("clear refused");
            return false;
        }
        m_byUser.remove(userId);
        return true;
    }

    QString lastError() const override { return m_lastError; }
    bool lastReadFailed() const override { return m_lastReadFailed; }

    void put(const QString &userId, const QString &key, const QString &value)
    {
        m_byUser[userId].insert(key, value);
    }
    QString get(const QString &userId, const QString &key) const
    {
        return m_byUser.value(userId).value(key);
    }

    bool secure = true;
    bool available = true;
    bool failWrites = false;
    bool corruptWrites = false;
    bool failClears = false;
    bool unreadable = false;
    int writeCalls = 0;
    int clearCalls = 0;

private:
    QString m_kind;
    QHash<QString, QHash<QString, QString>> m_byUser;
    mutable QString m_lastError;
    mutable bool m_lastReadFailed = false;
};

const QString kAlice = QStringLiteral("@alice:example.org");
const QString kBob = QStringLiteral("@bob:example.org");
const QString kOsKind = QStringLiteral("service");

QHash<QString, QString> expectedSecrets()
{
    QHash<QString, QString> expected;
    expected.insert(QStringLiteral("stateStoreKey"), QString(64, QLatin1Char('a')));
    expected.insert(QStringLiteral("eventCacheStoreKey"), QString(64, QLatin1Char('b')));
    expected.insert(QStringLiteral("cryptoStoreKey"), QString(64, QLatin1Char('c')));
    expected.insert(QStringLiteral("mediaStoreKey"), QString(64, QLatin1Char('d')));
    expected.insert(QStringLiteral("searchStoreKey"), QString(64, QLatin1Char('e')));
    expected.insert(QStringLiteral("accessToken"), QStringLiteral("access-token-fixture"));
    expected.insert(QStringLiteral("refreshToken"), QStringLiteral("refresh-token-fixture"));
    expected.insert(QStringLiteral("oauthClientId"), QStringLiteral("oauth-client-fixture"));
    expected.insert(QStringLiteral("networkRoutePassword"),
                    QStringLiteral("route-password-fixture"));
    return expected;
}

void populate(SecretStore *store, const QString &user)
{
    const QHash<QString, QString> expected = expectedSecrets();
    for (auto it = expected.constBegin(); it != expected.constEnd(); ++it)
        store->storeSecret(user, it.key(), it.value());
}

struct Harness {
    QString recordedKind;
    QList<SecretMigrationPhase> phases;
    QString fingerprint;
    int switchCalls = 0;
    bool current = true;
    bool failSwitch = false;
    SecretMigrationPhase failPhase = SecretMigrationPhase::None;
    bool goStaleAfterDestinationWritten = false;
    std::function<void()> beforeReadBack;
    int stillCurrentCalls = 0;

    SecretProviderMigration::Hooks hooks()
    {
        SecretProviderMigration::Hooks hooks;
        hooks.stillCurrent = [this] {
            // The third check runs after the destination writes, before read-back.
            if (++stillCurrentCalls == 3 && beforeReadBack)
                beforeReadBack();
            return current;
        };
        hooks.persistPhase = [this](SecretMigrationPhase phase, const QString &,
                                    const QString &fp) {
            if (phase == failPhase)
                return false;
            phases.append(phase);
            fingerprint = fp;
            if (goStaleAfterDestinationWritten
                && phase == SecretMigrationPhase::DestinationWritten)
                current = false;
            return true;
        };
        hooks.switchRecordedProvider = [this] {
            ++switchCalls;
            if (failSwitch)
                return false;
            return true;
        };
        hooks.recordedProviderKind = [this] { return recordedKind; };
        return hooks;
    }

    SecretProviderMigration::Request request(SecretStore *source, SecretStore *destination,
                                             const QString &destinationKind)
    {
        SecretProviderMigration::Request req;
        req.userId = kAlice;
        req.operationId = QStringLiteral("op-1");
        req.source = source;
        req.destination = destination;
        req.destinationKind = destinationKind;
        req.hooks = hooks();
        // The recorded kind flips inside the switch hook below via wrap.
        req.hooks.switchRecordedProvider = [this, destinationKind] {
            ++switchCalls;
            if (failSwitch)
                return false;
            recordedKind = destinationKind;
            return true;
        };
        return req;
    }
};

class VaultFixture
{
public:
    VaultFixture(const QTemporaryDir &root, FakeVaultCodec *codec, const QString &user,
                 const QString &name, const QString &passphrase)
        : path(QDir(root.path()).filePath(name + QStringLiteral(".vault")))
        , store(path, accountFor(user == kAlice ? QStringLiteral("acct-alice")
                                                 : QStringLiteral("acct-bob"),
                                 user),
                factoryFor(codec))
    {
        store.enroll(passphrase);
    }

    QString path;
    PassphraseSecretStore store;
};

void verifyAllPresent(const SecretStore *store, const QString &user)
{
    const QHash<QString, QString> expected = expectedSecrets();
    for (auto it = expected.constBegin(); it != expected.constEnd(); ++it) {
        QCOMPARE(store->readSecret(user, it.key()), it.value());
        QVERIFY(!store->lastReadFailed());
    }
}

void verifyAllAbsentHealthy(const SecretStore *store, const QString &user)
{
    for (const QString &name : SecretProviderMigration::allowListedSecretNames()) {
        QVERIFY2(store->readSecret(user, name).isEmpty(), qPrintable(name));
        QVERIFY2(!store->lastReadFailed(), qPrintable(name));
    }
}

} // namespace

class SecretProviderMigrationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void osToVaultCompletesThroughEveryPhase();
    void osToVaultWriteFailureKeepsSourceAndRecordedProvider();
    void osToVaultReadBackFailureKeepsSourceAndRecordedProvider();
    void osToVaultJournalFailureKeepsSourceAndRecordedProvider();
    void osToVaultSwitchFailureKeepsSourceAuthoritative();
    void osToVaultCleanupFailureIsRetryableWithoutRepeatingTheSwitch();
    void osToVaultResumeAfterDestinationWritten();
    void portableToVaultCompletes();
    void portableToVaultPhaseFailuresKeepSourceAndRecordedProvider();
    void vaultToOsCompletes();
    void vaultToOsPhaseFailuresKeepSourceAndRecordedProvider();
    void unreadableSourceIsNeverOverwritten();
    void destinationBoundToAnotherAccountIsRefused();
    void kindMismatchedDestinationPerformsZeroWrites();
    void resumeCleanupRefusesUnswitchedAndCompleteJournals();
    void destinationWrittenAlreadySwitchedCompletesViaResume();
    void vaultToOsCleanupRetryAfterCompletePersistFailure();
    void staleCompletionCannotSwitchOrTouchAnotherAccount();
    void tamperedDestinationBlocksCleanupRetry();
    void rewrapPreservesEverySecretAndRetiresTheOldPassphrase();
    void rewrapFailureKeepsTheLastReadableVault();
};

void SecretProviderMigrationTest::osToVaultCompletesThroughEveryPhase()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretProviderMigration migration;
    const SecretMigrationResult result = migration.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::Complete);
    QCOMPARE(result.phase, SecretMigrationPhase::Complete);
    QVERIFY(harness.phases == QList<SecretMigrationPhase>(
                {SecretMigrationPhase::DestinationWritten,
                 SecretMigrationPhase::RecordedProviderSwitched,
                 SecretMigrationPhase::Complete}));
    QCOMPARE(harness.recordedKind, QString::fromLatin1(kPassphraseVaultBackendKind));
    verifyAllPresent(&vault.store, kAlice);
    verifyAllAbsentHealthy(&source, kAlice);
}

void SecretProviderMigrationTest::osToVaultWriteFailureKeepsSourceAndRecordedProvider()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));
    codec.state->failWrites = true;

    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::DestinationFailed);
    QCOMPARE(harness.recordedKind, kOsKind);
    QCOMPARE(harness.switchCalls, 0);
    QVERIFY(harness.phases.isEmpty());
    verifyAllPresent(&source, kAlice);
}

void SecretProviderMigrationTest::osToVaultReadBackFailureKeepsSourceAndRecordedProvider()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    harness.beforeReadBack = [&vault] {
        vault.store.storeSecret(kAlice, QStringLiteral("accessToken"),
                                QStringLiteral("tampered-token"));
    };
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::ReadBackFailed);
    QCOMPARE(harness.recordedKind, kOsKind);
    QCOMPARE(harness.switchCalls, 0);
    verifyAllPresent(&source, kAlice);
}

void SecretProviderMigrationTest::osToVaultJournalFailureKeepsSourceAndRecordedProvider()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    harness.failPhase = SecretMigrationPhase::DestinationWritten;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::JournalFailed);
    QCOMPARE(harness.recordedKind, kOsKind);
    QCOMPARE(harness.switchCalls, 0);
    verifyAllPresent(&source, kAlice);
}

void SecretProviderMigrationTest::osToVaultSwitchFailureKeepsSourceAuthoritative()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    harness.failSwitch = true;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::RecordedSwitchFailed);
    QCOMPARE(result.phase, SecretMigrationPhase::DestinationWritten);
    QCOMPARE(harness.recordedKind, kOsKind);
    verifyAllPresent(&source, kAlice);
    // The destination holds a validated copy, but nothing points at it yet.
    verifyAllPresent(&vault.store, kAlice);
}

void SecretProviderMigrationTest::osToVaultCleanupFailureIsRetryableWithoutRepeatingTheSwitch()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    source.failClears = true;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretProviderMigration migration;
    const SecretMigrationResult result = migration.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::CleanupFailed);
    QVERIFY(result.cleanupPending);
    QCOMPARE(harness.recordedKind, QString::fromLatin1(kPassphraseVaultBackendKind));
    verifyAllPresent(&source, kAlice);
    verifyAllPresent(&vault.store, kAlice);
    QCOMPARE(harness.switchCalls, 1);

    source.failClears = false;
    SecretMigrationJournal journal;
    journal.phase = SecretMigrationPhase::CleanupPending;
    journal.destinationKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    journal.fingerprint = harness.fingerprint;
    const SecretMigrationResult retried = migration.resumeCleanup(req, journal);

    QCOMPARE(retried.outcome, SecretMigrationOutcome::Complete);
    QCOMPARE(harness.switchCalls, 1);
    verifyAllAbsentHealthy(&source, kAlice);
    verifyAllPresent(&vault.store, kAlice);
}

void SecretProviderMigrationTest::osToVaultResumeAfterDestinationWritten()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    harness.failSwitch = true;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretProviderMigration migration;
    QCOMPARE(migration.migrate(req).outcome, SecretMigrationOutcome::RecordedSwitchFailed);

    harness.failSwitch = false;
    SecretMigrationJournal journal;
    journal.phase = SecretMigrationPhase::DestinationWritten;
    journal.destinationKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    journal.fingerprint = harness.fingerprint;
    QCOMPARE(migration.resume(req, journal).outcome, SecretMigrationOutcome::Complete);
    QCOMPARE(harness.recordedKind, QString::fromLatin1(kPassphraseVaultBackendKind));
    verifyAllAbsentHealthy(&source, kAlice);
    verifyAllPresent(&vault.store, kAlice);
}

void SecretProviderMigrationTest::portableToVaultCompletes()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    FakeVaultCodec codec;
    const QString secretsDir = QDir(root.path()).filePath(QStringLiteral("secrets"));
    PortableSecretStore source(secretsDir);
    QVERIFY(source.isAvailable());
    populate(&source, kAlice);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = QStringLiteral("portable");
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::Complete);
    QCOMPARE(harness.recordedKind, QString::fromLatin1(kPassphraseVaultBackendKind));
    verifyAllPresent(&vault.store, kAlice);
    verifyAllAbsentHealthy(&source, kAlice);
}

void SecretProviderMigrationTest::portableToVaultPhaseFailuresKeepSourceAndRecordedProvider()
{
    const auto runWith = [](bool corrupt, bool journalFail, bool switchFail,
                                bool cleanupFail) {
        QTemporaryDir root;
        FakeVaultCodec codec;
        const QString secretsDir = QDir(root.path()).filePath(QStringLiteral("secrets"));
        PortableSecretStore source(secretsDir);
        QVERIFY(source.isAvailable());
        populate(&source, kAlice);
        VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                           QStringLiteral("vault passphrase"));
        if (corrupt)
            codec.state->dropWrites = true;
        if (cleanupFail) {
            const QString dataFile =
                QDir(secretsDir).filePath(PortableSecretStore::dataFileName());
            QVERIFY(QFile::remove(dataFile));
            QVERIFY(QDir().mkdir(dataFile));
        }

        Harness harness;
        harness.recordedKind = QStringLiteral("portable");
        harness.failSwitch = switchFail;
        if (journalFail)
            harness.failPhase = SecretMigrationPhase::DestinationWritten;
        const auto req = harness.request(&source, &vault.store,
                                         QString::fromLatin1(kPassphraseVaultBackendKind));
        const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);
        QCOMPARE(harness.recordedKind,
                 cleanupFail ? QString::fromLatin1(kPassphraseVaultBackendKind)
                             : QStringLiteral("portable"));
        if (cleanupFail) {
            QCOMPARE(result.outcome, SecretMigrationOutcome::CleanupFailed);
            QVERIFY(result.cleanupPending);
        }
        verifyAllPresent(&source, kAlice);
    };

    runWith(true, false, false, false);
    runWith(false, true, false, false);
    runWith(false, false, true, false);
    runWith(false, false, false, true);
}

void SecretProviderMigrationTest::vaultToOsCompletes()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));
    populate(&vault.store, kAlice);
    FakeStore destination(kOsKind);

    Harness harness;
    harness.recordedKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    const auto req = harness.request(&vault.store, &destination, kOsKind);
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::Complete);
    QCOMPARE(harness.recordedKind, kOsKind);
    verifyAllPresent(&destination, kAlice);
    QVERIFY(!QFile::exists(vault.path));
}

void SecretProviderMigrationTest::vaultToOsPhaseFailuresKeepSourceAndRecordedProvider()
{
    const auto runWith = [](bool writeFail, bool corrupt, bool journalFail, bool switchFail,
                            bool cleanupFail) {
        QTemporaryDir root;
        FakeVaultCodec codec;
        VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                           QStringLiteral("vault passphrase"));
        populate(&vault.store, kAlice);
        FakeStore destination(kOsKind);
        destination.failWrites = writeFail;
        destination.corruptWrites = corrupt;
        if (cleanupFail) {
            QVERIFY(QFile::remove(vault.path));
            QVERIFY(QDir().mkdir(vault.path));
        }

        Harness harness;
        harness.recordedKind = QString::fromLatin1(kPassphraseVaultBackendKind);
        harness.failSwitch = switchFail;
        if (journalFail)
            harness.failPhase = SecretMigrationPhase::DestinationWritten;
        const auto req = harness.request(&vault.store, &destination, kOsKind);
        const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);
        QCOMPARE(harness.recordedKind,
                 cleanupFail ? kOsKind
                             : QString::fromLatin1(kPassphraseVaultBackendKind));
        if (cleanupFail) {
            QCOMPARE(result.outcome, SecretMigrationOutcome::CleanupFailed);
            QVERIFY(result.cleanupPending);
            verifyAllPresent(&destination, kAlice);
        }
        verifyAllPresent(&vault.store, kAlice);
    };

    runWith(true, false, false, false, false);
    runWith(false, true, false, false, false);
    runWith(false, false, true, false, false);
    runWith(false, false, false, true, false);
    runWith(false, false, false, false, true);
}

void SecretProviderMigrationTest::unreadableSourceIsNeverOverwritten()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));
    populate(&vault.store, kAlice);
    QVERIFY(vault.store.lock());
    FakeStore destination(kOsKind);

    Harness harness;
    harness.recordedKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    const auto req = harness.request(&vault.store, &destination, kOsKind);
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::SourceUnreadable);
    QCOMPARE(harness.recordedKind, QString::fromLatin1(kPassphraseVaultBackendKind));
    QCOMPARE(destination.writeCalls, 0);
    verifyAllAbsentHealthy(&destination, kAlice);

    QVERIFY(vault.store.unlock(QStringLiteral("vault passphrase")));
    verifyAllPresent(&vault.store, kAlice);
}

void SecretProviderMigrationTest::destinationBoundToAnotherAccountIsRefused()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    VaultFixture bobsVault(root, &codec, kBob, QStringLiteral("bob"),
                           QStringLiteral("bob passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &bobsVault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::DestinationFailed);
    QCOMPARE(harness.recordedKind, kOsKind);
    verifyAllPresent(&source, kAlice);
    verifyAllAbsentHealthy(&bobsVault.store, kBob);
}

void SecretProviderMigrationTest::kindMismatchedDestinationPerformsZeroWrites()
{
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    FakeStore destination(kOsKind);

    Harness wrongKind;
    wrongKind.recordedKind = kOsKind;
    const auto wrongReq = wrongKind.request(
        &source, &destination, QString::fromLatin1(kPassphraseVaultBackendKind));
    QCOMPARE(SecretProviderMigration{}.migrate(wrongReq).outcome,
             SecretMigrationOutcome::Refused);
    QCOMPARE(destination.writeCalls, 0);
    QCOMPARE(wrongKind.recordedKind, kOsKind);
    verifyAllPresent(&source, kAlice);

    Harness emptyKind;
    emptyKind.recordedKind = kOsKind;
    const auto emptyReq = emptyKind.request(&source, &destination, QString());
    QCOMPARE(SecretProviderMigration{}.migrate(emptyReq).outcome,
             SecretMigrationOutcome::Refused);
    QCOMPARE(destination.writeCalls, 0);
    verifyAllPresent(&source, kAlice);
}

void SecretProviderMigrationTest::resumeCleanupRefusesUnswitchedAndCompleteJournals()
{
    const SecretProviderMigration migration;
    const QString fingerprint = SecretProviderMigration::fingerprintOf(expectedSecrets());

    const QString vaultKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    for (const bool emptyKinds : {false, true}) {
        FakeStore source(vaultKind);
        populate(&source, kAlice);
        FakeStore destination(kOsKind);
        Harness harness;
        harness.recordedKind = vaultKind;
        const auto req = harness.request(&source, &destination,
                                         emptyKinds ? QString() : kOsKind);
        SecretMigrationJournal journal;
        journal.phase = SecretMigrationPhase::DestinationWritten;
        journal.destinationKind = emptyKinds ? QString() : kOsKind;
        journal.fingerprint = fingerprint;
        QCOMPARE(migration.resumeCleanup(req, journal).outcome,
                 SecretMigrationOutcome::Refused);
        QCOMPARE(source.clearCalls, 0);
        QCOMPARE(harness.switchCalls, 0);
        verifyAllPresent(&source, kAlice);
    }

    FakeStore source(vaultKind);
    populate(&source, kAlice);
    FakeStore destination(kOsKind);
    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &destination, kOsKind);
    SecretMigrationJournal journal;
    journal.phase = SecretMigrationPhase::Complete;
    journal.destinationKind = kOsKind;
    journal.fingerprint = fingerprint;
    QCOMPARE(migration.resumeCleanup(req, journal).outcome, SecretMigrationOutcome::Refused);
    QCOMPARE(source.clearCalls, 0);
    verifyAllPresent(&source, kAlice);
}

void SecretProviderMigrationTest::destinationWrittenAlreadySwitchedCompletesViaResume()
{
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    FakeStore destination(kOsKind);
    populate(&destination, kAlice);

    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &destination, kOsKind);
    SecretMigrationJournal journal;
    journal.phase = SecretMigrationPhase::DestinationWritten;
    journal.destinationKind = kOsKind;
    journal.fingerprint = SecretProviderMigration::fingerprintOf(expectedSecrets());

    QCOMPARE(SecretProviderMigration{}.resume(req, journal).outcome,
             SecretMigrationOutcome::Complete);
    QCOMPARE(harness.switchCalls, 0);
    verifyAllAbsentHealthy(&source, kAlice);
    verifyAllPresent(&destination, kAlice);
}

void SecretProviderMigrationTest::vaultToOsCleanupRetryAfterCompletePersistFailure()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));
    populate(&vault.store, kAlice);
    FakeStore destination(kOsKind);

    Harness harness;
    harness.recordedKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    harness.failPhase = SecretMigrationPhase::Complete;
    const auto req = harness.request(&vault.store, &destination, kOsKind);
    const SecretProviderMigration migration;
    QCOMPARE(migration.migrate(req).outcome, SecretMigrationOutcome::Complete);
    QCOMPARE(harness.recordedKind, kOsKind);
    QVERIFY(!QFile::exists(vault.path));
    verifyAllPresent(&destination, kAlice);

    harness.failPhase = SecretMigrationPhase::None;
    SecretMigrationJournal journal;
    journal.phase = SecretMigrationPhase::CleanupPending;
    journal.destinationKind = kOsKind;
    journal.fingerprint = harness.fingerprint;
    QCOMPARE(migration.resumeCleanup(req, journal).outcome, SecretMigrationOutcome::Complete);
    verifyAllPresent(&destination, kAlice);
}

void SecretProviderMigrationTest::staleCompletionCannotSwitchOrTouchAnotherAccount()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    populate(&source, kBob);
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));
    VaultFixture bobsVault(root, &codec, kBob, QStringLiteral("bob"),
                           QStringLiteral("bob passphrase"));
    populate(&bobsVault.store, kBob);

    Harness harness;
    harness.recordedKind = kOsKind;
    harness.goStaleAfterDestinationWritten = true;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult result = SecretProviderMigration{}.migrate(req);

    QCOMPARE(result.outcome, SecretMigrationOutcome::StaleAccount);
    QCOMPARE(harness.recordedKind, kOsKind);
    QCOMPARE(harness.switchCalls, 0);
    verifyAllPresent(&source, kAlice);
    verifyAllPresent(&source, kBob);
    verifyAllPresent(&bobsVault.store, kBob);

    Harness stale;
    stale.recordedKind = kOsKind;
    stale.current = false;
    const auto staleReq = stale.request(&source, &vault.store,
                                        QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretMigrationResult staleResult = SecretProviderMigration{}.migrate(staleReq);
    QCOMPARE(staleResult.outcome, SecretMigrationOutcome::StaleAccount);
    QCOMPARE(stale.recordedKind, kOsKind);
    QCOMPARE(stale.switchCalls, 0);
}

void SecretProviderMigrationTest::tamperedDestinationBlocksCleanupRetry()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    FakeStore source(kOsKind);
    populate(&source, kAlice);
    source.failClears = true;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("vault passphrase"));

    Harness harness;
    harness.recordedKind = kOsKind;
    const auto req = harness.request(&source, &vault.store,
                                     QString::fromLatin1(kPassphraseVaultBackendKind));
    const SecretProviderMigration migration;
    QCOMPARE(migration.migrate(req).outcome, SecretMigrationOutcome::CleanupFailed);

    QVERIFY(vault.store.storeSecret(kAlice, QStringLiteral("accessToken"),
                                    QStringLiteral("tampered-token")));
    source.failClears = false;
    const int clearsBefore = source.clearCalls;
    SecretMigrationJournal journal;
    journal.phase = SecretMigrationPhase::CleanupPending;
    journal.destinationKind = QString::fromLatin1(kPassphraseVaultBackendKind);
    journal.fingerprint = harness.fingerprint;
    const SecretMigrationResult retried = migration.resumeCleanup(req, journal);

    QCOMPARE(retried.outcome, SecretMigrationOutcome::ReadBackFailed);
    QVERIFY(retried.cleanupPending);
    QCOMPARE(source.clearCalls, clearsBefore);
    verifyAllPresent(&source, kAlice);
}

void SecretProviderMigrationTest::rewrapPreservesEverySecretAndRetiresTheOldPassphrase()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("old passphrase"));
    populate(&vault.store, kAlice);

    FakeVaultCodec rewrapCodec;
    rewrapCodec.state = codec.state;
    const SecretMigrationResult result = SecretProviderMigration::rewrapPassphrase(
        &rewrapCodec, vault.path, QStringLiteral("old passphrase"),
        QStringLiteral("new passphrase"), accountFor(QStringLiteral("acct-alice"), kAlice));

    QCOMPARE(result.outcome, SecretMigrationOutcome::Complete);

    PassphraseSecretStore reopened(vault.path, accountFor(QStringLiteral("acct-alice"), kAlice),
                                   factoryFor(&codec));
    QVERIFY(!reopened.unlock(QStringLiteral("old passphrase")));
    QVERIFY(reopened.unlock(QStringLiteral("new passphrase")));
    verifyAllPresent(&reopened, kAlice);
    QCOMPARE(QDir(root.path()).entryList(QDir::Files), QStringList({QStringLiteral("alice.vault")}));
}

void SecretProviderMigrationTest::rewrapFailureKeepsTheLastReadableVault()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    VaultFixture vault(root, &codec, kAlice, QStringLiteral("alice"),
                       QStringLiteral("old passphrase"));
    populate(&vault.store, kAlice);

    FakeVaultCodec rewrapCodec;
    rewrapCodec.state = codec.state;
    codec.state->failWrites = true;
    SecretMigrationResult result = SecretProviderMigration::rewrapPassphrase(
        &rewrapCodec, vault.path, QStringLiteral("old passphrase"),
        QStringLiteral("new passphrase"), accountFor(QStringLiteral("acct-alice"), kAlice));
    QCOMPARE(result.outcome, SecretMigrationOutcome::DestinationFailed);
    codec.state->failWrites = false;

    result = SecretProviderMigration::rewrapPassphrase(
        &rewrapCodec, vault.path, QStringLiteral("wrong passphrase"),
        QStringLiteral("new passphrase"), accountFor(QStringLiteral("acct-alice"), kAlice));
    QCOMPARE(result.outcome, SecretMigrationOutcome::SourceUnreadable);

    result = SecretProviderMigration::rewrapPassphrase(
        &rewrapCodec, vault.path, QStringLiteral("old passphrase"), QString(),
        accountFor(QStringLiteral("acct-alice"), kAlice));
    QCOMPARE(result.outcome, SecretMigrationOutcome::Refused);

    PassphraseSecretStore reopened(vault.path, accountFor(QStringLiteral("acct-alice"), kAlice),
                                   factoryFor(&codec));
    QVERIFY(reopened.unlock(QStringLiteral("old passphrase")));
    verifyAllPresent(&reopened, kAlice);
    QCOMPARE(QDir(root.path()).entryList(QDir::Files), QStringList({QStringLiteral("alice.vault")}));
}

QTEST_GUILESS_MAIN(SecretProviderMigrationTest)
#include "SecretProviderMigrationTest.moc"
