#include "storage/PassphraseSecretStore.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QTemporaryDir>
#include <QtTest>

namespace {

class FakeVaultCodec final : public PassphraseVaultCodec
{
public:
    struct Entry {
        QString passphrase;
        Account account;
        QHash<QString, QString> secrets;
    };

    struct Shared {
        QHash<QString, Entry> vaults;
        bool available = true;
        bool failWrites = false;
        bool dropWrites = false;
        int writeCount = 0;
    };

    std::shared_ptr<Shared> state = std::make_shared<Shared>();

    bool isAvailable() const override { return state->available; }

    bool read(const QString &path, const QString &passphrase,
              const Account &account, QHash<QString, QString> *out,
              QString *error) override
    {
        const auto it = state->vaults.constFind(path);
        if (it == state->vaults.constEnd()) {
            if (error)
                *error = QStringLiteral("no vault");
            return false;
        }
        if (it->account.recordId != account.recordId
            || it->account.userId != account.userId
            || it->account.providerIdentity != account.providerIdentity) {
            if (error)
                *error = QStringLiteral("account-mismatch");
            return false;
        }
        if (it->passphrase != passphrase) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        if (out)
            *out = it->secrets;
        return true;
    }

    bool write(const QString &path, const QString &passphrase,
               const Account &account, const QHash<QString, QString> &secrets,
               QString *error) override
    {
        ++state->writeCount;
        if (!state->available) {
            if (error)
                *error = QStringLiteral("provider-unavailable");
            return false;
        }
        if (state->failWrites) {
            if (error)
                *error = QStringLiteral("write-failed");
            return false;
        }
        if (!state->dropWrites) {
            Entry entry;
            entry.passphrase = passphrase;
            entry.account = account;
            entry.secrets = secrets;
            state->vaults.insert(path, entry);
            QFile file(path);
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
                file.write("sealed-vault-fixture");
        }
        return true;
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

QString vaultPathIn(const QTemporaryDir &root, const QString &name)
{
    return QDir(root.path()).filePath(name + QStringLiteral(".vault"));
}

PassphraseSecretStore::CodecFactory factoryFor(FakeVaultCodec *codec)
{
    return [codec]() -> std::unique_ptr<PassphraseVaultCodec> {
        FakeVaultCodec *copy = new FakeVaultCodec(*codec);
        return std::unique_ptr<PassphraseVaultCodec>(copy);
    };
}

}

class PassphraseSecretStoreTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void anEnrolledVaultRoundTripsEveryAllowListedSecret();
    void aLockedMissIsInconclusiveAndNeverReportedAsAbsence();
    void aWrongPassphraseLeavesTheVaultLockedAndIntact();
    void aRestartedProviderReadsOnlyAfterUnlock();
    void aFailedWriteKeepsThePreviousSecret();
    void anEmptyStoreClearsTheStaleSecretAndLetsTheNextWriteProceed();
    void anUnconfirmedWriteIsRejected();
    void twoAccountsAndProvidersStayIndependent();
    void aProviderWithoutACodecIsUnavailableAndNeverFallsBack();
    void anUnavailableCodecIsNeverWrittenThroughOrCleared();
    void lockingReleasesTheInMemorySecrets();
    void clearingAnAbsentVaultSucceedsWhileLocked();
    void clearingAnAbsentVaultSucceedsWhileUnlocked();
    void theRecordedProviderKindBelongsToItsAccountOnly();
#ifdef ENABLE_RUST_SDK_BACKEND
    void theRealVaultCodecIsNotPlaintextAndOnlyOpensWithItsPassphrase();
#endif
};

void PassphraseSecretStoreTest::anEnrolledVaultRoundTripsEveryAllowListedSecret()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.isLocked());
    QVERIFY(store.isAvailable());
    QVERIFY(store.missesAreInconclusive());
    QVERIFY(store.enroll(QStringLiteral("correct horse battery")));
    QVERIFY(!store.isLocked());

    const QList<QPair<QString, QString>> secrets = {
        {QStringLiteral("stateStoreKey"), QString(64, QLatin1Char('a'))},
        {QStringLiteral("eventCacheStoreKey"), QString(64, QLatin1Char('b'))},
        {QStringLiteral("cryptoStoreKey"), QString(64, QLatin1Char('c'))},
        {QStringLiteral("mediaStoreKey"), QString(64, QLatin1Char('d'))},
        {QStringLiteral("searchStoreKey"), QString(64, QLatin1Char('e'))},
        {QStringLiteral("accessToken"), QStringLiteral("access-token-fixture")},
        {QStringLiteral("refreshToken"), QStringLiteral("refresh-token-fixture")},
        {QStringLiteral("oauthClientId"), QStringLiteral("oauth-client-fixture")},
        {QStringLiteral("networkRoutePassword"), QStringLiteral("route-password-fixture")},
    };
    for (const auto &secret : secrets)
        QVERIFY2(store.storeSecret(user, secret.first, secret.second),
                 qPrintable(store.lastError()));
    for (const auto &secret : secrets) {
        QCOMPARE(store.readSecret(user, secret.first), secret.second);
        QVERIFY(!store.lastReadFailed());
    }

    QVERIFY(store.storeSecret(user, QStringLiteral("mediaStoreKey"),
                              QString(64, QLatin1Char('f'))));
    QCOMPARE(store.readSecret(user, QStringLiteral("mediaStoreKey")),
             QString(64, QLatin1Char('f')));
    QVERIFY(store.deleteSecret(user, QStringLiteral("mediaStoreKey")));
    QVERIFY(store.readSecret(user, QStringLiteral("mediaStoreKey")).isEmpty());
    QVERIFY(!store.lastReadFailed());
}

void PassphraseSecretStoreTest::aLockedMissIsInconclusiveAndNeverReportedAsAbsence()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.readSecret(user, QStringLiteral("accessToken")).isEmpty());
    QVERIFY(store.lastReadFailed());
    QVERIFY(store.missesAreInconclusive());
    QVERIFY(!store.unlockedForWriting());
    QVERIFY(!store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("fixture")));
    QVERIFY(!store.deleteSecret(user, QStringLiteral("accessToken")));
    QVERIFY(store.clearAccountSecrets(user));
    QVERIFY(store.isLocked());
}

void PassphraseSecretStoreTest::aWrongPassphraseLeavesTheVaultLockedAndIntact()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.enroll(QStringLiteral("right passphrase")));
    QVERIFY(store.storeSecret(user, QStringLiteral("accessToken"),
                              QStringLiteral("access-token-fixture")));
    QVERIFY(store.lock());
    QVERIFY(store.isLocked());
    QVERIFY(!store.unlock(QStringLiteral("wrong passphrase")));
    QVERIFY(store.isLocked());
    QVERIFY(store.readSecret(user, QStringLiteral("accessToken")).isEmpty());
    QVERIFY(store.lastReadFailed());
    QVERIFY(store.unlock(QStringLiteral("right passphrase")));
    QCOMPARE(store.readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("access-token-fixture"));
}

void PassphraseSecretStoreTest::aRestartedProviderReadsOnlyAfterUnlock()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = vaultPathIn(root, QStringLiteral("alice"));
    {
        PassphraseSecretStore first(path, accountFor(QStringLiteral("acct-alice"), user),
                                    factoryFor(&codec));
        QVERIFY(first.enroll(QStringLiteral("restart passphrase")));
        QVERIFY(first.storeSecret(user, QStringLiteral("refreshToken"),
                                  QStringLiteral("refresh-token-fixture")));
        QVERIFY(first.lock());
    }
    PassphraseSecretStore restarted(path, accountFor(QStringLiteral("acct-alice"), user),
                                    factoryFor(&codec));
    QVERIFY(restarted.isLocked());
    QVERIFY(restarted.readSecret(user, QStringLiteral("refreshToken")).isEmpty());
    QVERIFY(restarted.lastReadFailed());
    QVERIFY(restarted.unlock(QStringLiteral("restart passphrase")));
    QCOMPARE(restarted.readSecret(user, QStringLiteral("refreshToken")),
             QStringLiteral("refresh-token-fixture"));
}

void PassphraseSecretStoreTest::aFailedWriteKeepsThePreviousSecret()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.enroll(QStringLiteral("write passphrase")));
    QVERIFY(store.storeSecret(user, QStringLiteral("accessToken"),
                              QStringLiteral("first-value")));
    codec.state->failWrites = true;
    QVERIFY(!store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("second-value")));
    QCOMPARE(store.readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("first-value"));
}

void PassphraseSecretStoreTest::anEmptyStoreClearsTheStaleSecretAndLetsTheNextWriteProceed()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.enroll(QStringLiteral("empty passphrase")));
    QVERIFY(store.storeSecret(user, QStringLiteral("refreshToken"),
                              QStringLiteral("stale-refresh-token")));
    QVERIFY2(store.storeSecret(user, QStringLiteral("refreshToken"), QString()),
             qPrintable(store.lastError()));
    QVERIFY(store.readSecret(user, QStringLiteral("refreshToken")).isEmpty());
    QVERIFY(!store.lastReadFailed());
    QVERIFY2(store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("new-access-token")),
             qPrintable(store.lastError()));
    QCOMPARE(store.readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("new-access-token"));
}

void PassphraseSecretStoreTest::anUnconfirmedWriteIsRejected()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.enroll(QStringLiteral("confirm passphrase")));
    QVERIFY(store.storeSecret(user, QStringLiteral("accessToken"),
                              QStringLiteral("first-value")));
    codec.state->dropWrites = true;
    QVERIFY(!store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("second-value")));
    QVERIFY(store.lastError().contains(QStringLiteral("confirm")));
    QCOMPARE(store.readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("first-value"));
}

void PassphraseSecretStoreTest::twoAccountsAndProvidersStayIndependent()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString alice = QStringLiteral("@alice:example.org");
    const QString bob = QStringLiteral("@bob:example.org");
    PassphraseSecretStore aliceStore(vaultPathIn(root, QStringLiteral("alice")),
                                     accountFor(QStringLiteral("acct-alice"), alice),
                                     factoryFor(&codec));
    PassphraseSecretStore bobStore(vaultPathIn(root, QStringLiteral("bob")),
                                   accountFor(QStringLiteral("acct-bob"), bob),
                                   factoryFor(&codec));

    QVERIFY(aliceStore.enroll(QStringLiteral("alice passphrase")));
    QVERIFY(bobStore.enroll(QStringLiteral("bob passphrase")));
    QVERIFY(aliceStore.storeSecret(alice, QStringLiteral("accessToken"),
                                   QStringLiteral("alice-token")));
    QVERIFY(bobStore.storeSecret(bob, QStringLiteral("accessToken"),
                                 QStringLiteral("bob-token")));
    QCOMPARE(aliceStore.readSecret(alice, QStringLiteral("accessToken")),
             QStringLiteral("alice-token"));
    QCOMPARE(bobStore.readSecret(bob, QStringLiteral("accessToken")),
             QStringLiteral("bob-token"));

    QVERIFY(aliceStore.readSecret(bob, QStringLiteral("accessToken")).isEmpty());
    QVERIFY(aliceStore.lastReadFailed());
    QVERIFY(!aliceStore.storeSecret(bob, QStringLiteral("accessToken"),
                                    QStringLiteral("intruder")));
    QVERIFY(!aliceStore.clearAccountSecrets(bob));
    QCOMPARE(bobStore.readSecret(bob, QStringLiteral("accessToken")),
             QStringLiteral("bob-token"));
}

void PassphraseSecretStoreTest::aProviderWithoutACodecIsUnavailableAndNeverFallsBack()
{
    QTemporaryDir root;
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = vaultPathIn(root, QStringLiteral("alice"));
    PassphraseSecretStore store(path, accountFor(QStringLiteral("acct-alice"), user),
                                [] { return std::unique_ptr<PassphraseVaultCodec>(); });

    QVERIFY(store.isSecure());
    QVERIFY(!store.isAvailable());
    QVERIFY(store.missesAreInconclusive());
    QVERIFY(!store.enroll(QStringLiteral("passphrase")));
    QVERIFY(!store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("fixture")));
    QVERIFY(!store.clearAccountSecrets(user));
    QVERIFY(!QFile::exists(path));
}

void PassphraseSecretStoreTest::anUnavailableCodecIsNeverWrittenThroughOrCleared()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));
    codec.state->available = false;
    QVERIFY(!store.isAvailable());
    QVERIFY(!store.enroll(QStringLiteral("passphrase")));
    QVERIFY(!store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("fixture")));
    QVERIFY(!store.clearAccountSecrets(user));
    QCOMPARE(codec.state->writeCount, 0);
}

void PassphraseSecretStoreTest::lockingReleasesTheInMemorySecrets()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));

    QVERIFY(store.enroll(QStringLiteral("lock passphrase")));
    QVERIFY(store.storeSecret(user, QStringLiteral("accessToken"),
                              QStringLiteral("access-token-fixture")));
    QVERIFY(store.lock());
    QVERIFY(store.isLocked());
    QVERIFY(store.readSecret(user, QStringLiteral("accessToken")).isEmpty());
    QVERIFY(store.lastReadFailed());
    QVERIFY(!store.lock());
}

void PassphraseSecretStoreTest::clearingAnAbsentVaultSucceedsWhileLocked()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = vaultPathIn(root, QStringLiteral("alice"));
    {
        PassphraseSecretStore store(path, accountFor(QStringLiteral("acct-alice"), user),
                                    factoryFor(&codec));
        QVERIFY(store.isLocked());
        QVERIFY2(store.clearAccountSecrets(user), qPrintable(store.lastError()));
    }
    {
        PassphraseSecretStore store(path, accountFor(QStringLiteral("acct-alice"), user),
                                    factoryFor(&codec));
        QVERIFY(store.enroll(QStringLiteral("absent passphrase")));
        QVERIFY(store.storeSecret(user, QStringLiteral("accessToken"),
                                  QStringLiteral("access-token-fixture")));
        QVERIFY(QFile::remove(path));
        QVERIFY(store.lock());
        QVERIFY2(store.clearAccountSecrets(user), qPrintable(store.lastError()));
    }
}

void PassphraseSecretStoreTest::clearingAnAbsentVaultSucceedsWhileUnlocked()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = vaultPathIn(root, QStringLiteral("alice"));
    PassphraseSecretStore store(path, accountFor(QStringLiteral("acct-alice"), user),
                                factoryFor(&codec));
    QVERIFY(store.enroll(QStringLiteral("absent passphrase")));
    QVERIFY(store.storeSecret(user, QStringLiteral("accessToken"),
                              QStringLiteral("access-token-fixture")));
    QVERIFY(QFile::remove(path));
    QVERIFY(!store.isLocked());
    QVERIFY2(store.clearAccountSecrets(user), qPrintable(store.lastError()));
    QVERIFY(store.isLocked());
    QVERIFY(store.readSecret(user, QStringLiteral("accessToken")).isEmpty());
    QVERIFY(store.lastReadFailed());
    QVERIFY2(store.clearAccountSecrets(user), qPrintable(store.lastError()));
}

void PassphraseSecretStoreTest::theRecordedProviderKindBelongsToItsAccountOnly()
{
    QTemporaryDir root;
    FakeVaultCodec codec;
    const QString alice = QStringLiteral("@alice:example.org");
    const QString bob = QStringLiteral("@bob:example.org");
    PassphraseSecretStore store(vaultPathIn(root, QStringLiteral("alice")),
                                accountFor(QStringLiteral("acct-alice"), alice),
                                factoryFor(&codec));

    QVERIFY(store.isSecure());
    QCOMPARE(store.backendKind(), QString::fromLatin1(kPassphraseVaultBackendKind));
    QCOMPARE(store.backendKindFor(alice), store.backendKind());
    QVERIFY(store.backendKindFor(bob).isEmpty());
}

#ifdef ENABLE_RUST_SDK_BACKEND
void PassphraseSecretStoreTest::theRealVaultCodecIsNotPlaintextAndOnlyOpensWithItsPassphrase()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = vaultPathIn(root, QStringLiteral("alice"));
    PassphraseSecretStore store(path, accountFor(QStringLiteral("acct-alice"), user));

    QVERIFY2(store.enroll(QStringLiteral("real vault passphrase")),
             qPrintable(store.lastError()));
    QVERIFY2(store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("very-secret-access-token")),
             qPrintable(store.lastError()));
    QVERIFY(store.storeSecret(user, QStringLiteral("mediaStoreKey"),
                              QString(64, QLatin1Char('a'))));
    QVERIFY(store.lock());

    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray encrypted = file.readAll();
    file.close();
    QVERIFY(!encrypted.contains("very-secret-access-token"));
    QVERIFY(encrypted.startsWith("age-encryption.org/"));

    QVERIFY(!store.unlock(QStringLiteral("wrong real passphrase")));
    QVERIFY(store.isLocked());
    QVERIFY(store.readSecret(user, QStringLiteral("accessToken")).isEmpty());
    QVERIFY(store.lastReadFailed());

    QVERIFY(store.unlock(QStringLiteral("real vault passphrase")));
    QCOMPARE(store.readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("very-secret-access-token"));
    QCOMPARE(store.readSecret(user, QStringLiteral("mediaStoreKey")),
             QString(64, QLatin1Char('a')));
    QVERIFY2(store.storeSecret(user, QStringLiteral("refreshToken"),
                               QStringLiteral("stale-refresh-token")),
             qPrintable(store.lastError()));
    QVERIFY2(store.storeSecret(user, QStringLiteral("refreshToken"), QString()),
             qPrintable(store.lastError()));
    QVERIFY(store.readSecret(user, QStringLiteral("refreshToken")).isEmpty());
    QVERIFY(!store.lastReadFailed());
    QVERIFY2(store.storeSecret(user, QStringLiteral("accessToken"),
                               QStringLiteral("new-access-token")),
             qPrintable(store.lastError()));
    QCOMPARE(store.readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("new-access-token"));
}
#endif

QTEST_GUILESS_MAIN(PassphraseSecretStoreTest)
#include "PassphraseSecretStoreTest.moc"
