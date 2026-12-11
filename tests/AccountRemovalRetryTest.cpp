
#include "app/AppController.h"
#include "accounts/StoreOwnershipRegistry.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RustSdkMatrixClient.h"
#include "storage/AppDataPaths.h"
#include "storage/InMemorySecretStore.h"
#include "storage/SecretStore.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

class FailingSecretStore final : public SecretStore
{
    Q_OBJECT

public:
    explicit FailingSecretStore(QObject *parent = nullptr)
        : SecretStore(parent) {}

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
        if (m_failClear) {
            m_lastError = QStringLiteral("test keyring deletion failure");
            return false;
        }
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_values.begin(); it != m_values.end();) {
            if (it.key().startsWith(prefix))
                it = m_values.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return m_lastError; }
    void setFailClear(bool fail) { m_failClear = fail; }

private:
    QHash<QString, QString> m_values;
    bool m_failClear = false;
    QString m_lastError;
};

// Not named TwoBackendSecretStore: the app library has a class of that name (LibSecretStore's base), and two
// different definitions in one binary make the linker pick one destructor for both.
class FakeTwoBackendSecretStore final : public SecretStore
{
    Q_OBJECT

public:
    explicit FakeTwoBackendSecretStore(QObject *parent = nullptr)
        : SecretStore(parent) {}

    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return m_defaultBackend; }
    QString backendKind() const override { return m_defaultBackend; }

    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        m_values[m_defaultBackend].insert(userId + QLatin1Char('/') + key,
                                          value);
        return true;
    }
    QString readSecret(const QString &userId,
                       const QString &key) const override
    {
        return m_values.value(m_defaultBackend)
            .value(userId + QLatin1Char('/') + key);
    }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        m_values[m_defaultBackend].remove(userId + QLatin1Char('/') + key);
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        QString backend = recordedBackendKind(userId);
        if (backend.isEmpty())
            backend = m_defaultBackend;
        if (m_fail.value(backend)) {
            m_lastError = QStringLiteral("test keyring %1 failure").arg(backend);
            return false;
        }
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_values[backend].begin(); it != m_values[backend].end();) {
            if (it.key().startsWith(prefix))
                it = m_values[backend].erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return m_lastError; }
    void setDefaultBackend(const QString &backend) { m_defaultBackend = backend; }
    void setFailBackend(const QString &backend, bool fail)
    {
        m_fail[backend] = fail;
    }
    QString tokenIn(const QString &backend, const QString &userId) const
    {
        return m_values.value(backend)
            .value(userId + QLatin1Char('/') + QStringLiteral("accessToken"));
    }

private:
    QHash<QString, QHash<QString, QString>> m_values;
    QString m_defaultBackend = QStringLiteral("backend-a");
    QHash<QString, bool> m_fail;
    QString m_lastError;
};

class SharedLegacySecretStore final : public SecretStore
{
    Q_OBJECT

public:
    explicit SharedLegacySecretStore(QObject *parent = nullptr)
        : SecretStore(parent) {}

    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    bool isSharedBetweenInstalls() const override { return true; }
    QString backendName() const override { return QStringLiteral("shared-test"); }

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
    QString readLegacySecret(const QString &userId,
                             const QString &key) const override
    {
        return m_legacy.value(userId + QLatin1Char('/') + key);
    }
    bool deleteLegacySecret(const QString &userId, const QString &key) override
    {
        legacyDeleted.append(userId + QLatin1Char('/') + key);
        m_legacy.remove(userId + QLatin1Char('/') + key);
        return true;
    }
    QString lastError() const override { return {}; }
    void seedLegacy(const QString &userId, const QString &key,
                    const QString &value)
    {
        m_legacy.insert(userId + QLatin1Char('/') + key, value);
    }
    bool hasLegacy(const QString &userId, const QString &key) const
    {
        return m_legacy.contains(userId + QLatin1Char('/') + key);
    }
    QStringList legacyDeleted;

private:
    QHash<QString, QString> m_values;
    QHash<QString, QString> m_legacy;
};

class AccountRemovalRetryTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;

private slots:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_DATA_HOME", m_home.path().toUtf8() + "/data");
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8() + "/config");
        qputenv("HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("account-removal-retry-test"));
        QSettings().clear();
    }

    void aPartlyFailedRemovalBecomesARetryCardAndARetryFinishesIt()
    {
        AppController controller(AppController::MockBackend);
        controller.settings()->setSecretStore(nullptr);
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@ivy:example.org");
        controller.settings()->saveSession(server, uid, QStringLiteral("DEVICEONE"),
                                           QStringLiteral("old-token"), QString(),
                                           QStringLiteral("oauth"),
                                           QStringLiteral("client-id"));
        QVERIFY(controller.settings()->hasSavedAccount(uid));

        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString locked = identity.rustStorePath + QStringLiteral("/locked");
        QVERIFY(QDir().mkpath(locked));
        QFile keys(locked + QStringLiteral("/matrix-sdk-crypto.sqlite3"));
        QVERIFY(keys.open(QIODevice::WriteOnly));
        keys.write("keys");
        keys.close();
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto unlock = qScopeGuard([&locked] {
            QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                              | QFileDevice::ExeOwner);
        });
        {
            QFile probe(locked + QStringLiteral("/probe"));
            if (probe.open(QIODevice::WriteOnly)) {
                probe.close();
                probe.remove();
                QSKIP("Permissions do not stop deletion here (running as root?).");
            }
        }

        controller.setLocalSessionFailure(QStringLiteral("existing_store_requires_restore"),
                                          uid, server);
        controller.removeAccount(uid);

        QVERIFY(!controller.settings()->hasSavedAccount(uid));
        QCOMPARE(controller.localSessionFailureReasonCode(),
                 QStringLiteral("removal_incomplete"));
        QCOMPARE(controller.localSessionFailureUserId(), uid);
        const QStringList left = controller.accountRemovalLeftovers();
        QVERIFY2(left.contains(identity.rustStorePath), qPrintable(left.join(QLatin1Char(','))));
        QVERIFY(QFileInfo::exists(keys.fileName()));

        controller.retryAccountRemoval();
        QCOMPARE(controller.localSessionFailureReasonCode(),
                 QStringLiteral("removal_incomplete"));

        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                  | QFileDevice::ExeOwner));
        controller.retryAccountRemoval();
        QCOMPARE(controller.localSessionFailureReasonCode(), QString());
        QVERIFY(controller.accountRemovalLeftovers().isEmpty());
        QVERIFY(!QFileInfo::exists(identity.rustStorePath));
        QVERIFY(!QFileInfo::exists(identity.accountRoot));
    }

    void aRetryNeverTouchesAnAccountThatSignedInAgain()
    {
        AppController controller(AppController::MockBackend);
        controller.settings()->setSecretStore(nullptr);
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@kim:example.org");
        controller.settings()->saveSession(server, uid, QStringLiteral("DEVICEONE"),
                                           QStringLiteral("old-token"), QString(),
                                           QStringLiteral("oauth"),
                                           QStringLiteral("client-id"));
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString locked = identity.rustStorePath + QStringLiteral("/locked");
        QVERIFY(QDir().mkpath(locked));
        QFile keys(locked + QStringLiteral("/matrix-sdk-crypto.sqlite3"));
        QVERIFY(keys.open(QIODevice::WriteOnly));
        keys.write("keys");
        keys.close();
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto unlock = qScopeGuard([&locked] {
            QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                              | QFileDevice::ExeOwner);
        });
        {
            QFile probe(locked + QStringLiteral("/probe"));
            if (probe.open(QIODevice::WriteOnly)) {
                probe.close();
                probe.remove();
                QSKIP("Permissions do not stop deletion here (running as root?).");
            }
        }
        controller.setLocalSessionFailure(QStringLiteral("existing_store_requires_restore"),
                                          uid, server);
        controller.removeAccount(uid);
        QCOMPARE(controller.localSessionFailureReasonCode(),
                 QStringLiteral("removal_incomplete"));

        controller.settings()->saveSession(server, uid, QStringLiteral("DEVICETWO"),
                                           QStringLiteral("new-token"), QString(),
                                           QStringLiteral("oauth"),
                                           QStringLiteral("client-id"));
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                  | QFileDevice::ExeOwner));
        controller.retryAccountRemoval();
        QVERIFY2(QFileInfo::exists(identity.rustStorePath),
                 "a retry deleted the store of an account that signed in again");
        QVERIFY(controller.settings()->hasSavedAccount(uid));
    }

    void removingOneAccountDeletesItsStoreKeysAndLeavesTheOther()
    {
        AppController controller(AppController::MockBackend);
        SharedLegacySecretStore secrets;
        controller.settings()->setSecretStore(&secrets);
        const QString server = QStringLiteral("https://example.org");
        const QString alice = QStringLiteral("@alice:example.org");
        const QString bob = QStringLiteral("@bob:example.org");
        QVERIFY(controller.settings()->saveSession(
            server, alice, QStringLiteral("ALICEDEV"),
            QStringLiteral("alice-token"), QString(),
            QStringLiteral("password")));
        QVERIFY(controller.settings()->saveSession(
            server, bob, QStringLiteral("BOBDEV"),
            QStringLiteral("bob-token"), QString(),
            QStringLiteral("password")));

        const QStringList storeKeys{QStringLiteral("stateStoreKey"),
                                    QStringLiteral("eventCacheStoreKey"),
                                    QStringLiteral("cryptoStoreKey"),
                                    QStringLiteral("mediaStoreKey"),
                                    QStringLiteral("searchStoreKey")};
        for (const QString &key : storeKeys) {
            secrets.storeSecret(alice, key, QStringLiteral("alice-") + key);
            secrets.storeSecret(bob, key, QStringLiteral("bob-") + key);
            secrets.seedLegacy(alice, key, QStringLiteral("alice-") + key);
            secrets.seedLegacy(bob, key, QStringLiteral("bob-") + key);
        }
        secrets.seedLegacy(alice, QStringLiteral("accessToken"),
                           QStringLiteral("alice-token"));
        secrets.seedLegacy(bob, QStringLiteral("accessToken"),
                           QStringLiteral("bob-token"));

        matrix::app_data::AccountIdentity aliceIdentity;
        matrix::app_data::AccountIdentity bobIdentity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, alice,
                                                         &aliceIdentity));
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, bob,
                                                         &bobIdentity));
        const auto writeArtefact = [](const QString &path) {
            if (!QDir().mkpath(QFileInfo(path).absolutePath()))
                return false;
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly))
                return false;
            file.write("fixture");
            file.close();
            return true;
        };
        QVERIFY(writeArtefact(
            matrix::app_data::storeProtectionMarkerPath(aliceIdentity)));
        QVERIFY(writeArtefact(matrix::app_data::searchIndexPath(aliceIdentity)));
        QVERIFY(writeArtefact(aliceIdentity.rustStorePath
                              + QStringLiteral("/generations/gen-0/retired-state")));
        QVERIFY(writeArtefact(
            aliceIdentity.rustStorePath
            + QStringLiteral("/lightning-media-store/matrix-sdk-media.sqlite3")));
        QVERIFY(writeArtefact(
            aliceIdentity.accountRoot
            + QStringLiteral("/matrix-rust-sdk-store.orphaned-old/marker")));
        QVERIFY(writeArtefact(
            matrix::app_data::storeProtectionMarkerPath(bobIdentity)));

        controller.setLocalSessionFailure(
            QStringLiteral("existing_store_requires_restore"), alice, server);
        controller.removeAccount(alice);

        QCOMPARE(controller.localSessionFailureReasonCode(), QString());
        QVERIFY(controller.accountRemovalLeftovers().isEmpty());
        QVERIFY(!controller.settings()->hasSavedAccount(alice));
        QVERIFY(controller.settings()->hasSavedAccount(bob));
        QVERIFY(!QFileInfo::exists(aliceIdentity.rustStorePath));
        QVERIFY(!QFileInfo::exists(aliceIdentity.accountRoot));
        QVERIFY(QFileInfo::exists(
            matrix::app_data::storeProtectionMarkerPath(bobIdentity)));

        QVERIFY(secrets.readSecret(alice, QStringLiteral("accessToken")).isEmpty());
        for (const QString &key : storeKeys) {
            QVERIFY2(secrets.readSecret(alice, key).isEmpty(), qPrintable(key));
            QVERIFY2(!secrets.hasLegacy(alice, key),
                     qPrintable(QStringLiteral("legacy ") + key));
            QCOMPARE(secrets.readSecret(bob, key),
                     QStringLiteral("bob-") + key);
            QVERIFY2(secrets.hasLegacy(bob, key), qPrintable(key));
        }
        QVERIFY(!secrets.hasLegacy(alice, QStringLiteral("accessToken")));
        QVERIFY(secrets.hasLegacy(bob, QStringLiteral("accessToken")));
    }

    void aCompleteRemovalClearsTheCard()
    {
        AppController controller(AppController::MockBackend);
        controller.settings()->setSecretStore(nullptr);
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@jo:example.org");
        controller.settings()->saveSession(server, uid, QStringLiteral("DEVICEONE"),
                                           QStringLiteral("old-token"), QString(),
                                           QStringLiteral("oauth"),
                                           QStringLiteral("client-id"));
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        QVERIFY(QDir().mkpath(identity.rustStorePath));

        controller.setLocalSessionFailure(QStringLiteral("existing_store_requires_restore"),
                                          uid, server);
        controller.removeAccount(uid);
        QCOMPARE(controller.localSessionFailureReasonCode(), QString());
        QVERIFY(controller.accountRemovalLeftovers().isEmpty());
        QVERIFY(!QFileInfo::exists(identity.rustStorePath));
    }

    void removingTheNeverConnectedAccountClearsAStaleErrorStatus()
    {
        AppController controller(AppController::MockBackend);
        controller.settings()->setSecretStore(nullptr);
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@ivy:example.org");
        controller.settings()->saveSession(server, uid, QStringLiteral("DEVICEONE"),
                                           QStringLiteral("old-token"), QString(),
                                           QStringLiteral("oauth"),
                                           QStringLiteral("client-id"));
        QVERIFY(controller.settings()->hasSavedAccount(uid));

        auto *mock = qobject_cast<MockMatrixClient *>(
            controller.findChild<MatrixClient *>());
        QVERIFY(mock);
        mock->failNextRestoreForTest();
        QVERIFY(mock->restoreSession());
        QTRY_COMPARE(controller.connectionStatus(), QStringLiteral("Error"));
        QVERIFY(!mock->isLoggedIn());

        controller.removeAccount(uid);

        QVERIFY(!controller.settings()->hasSavedAccount(uid));
        QCOMPARE(controller.connectionStatus(), QStringLiteral("Not connected"));
    }

    void aForegroundResetRetriesARecordlessFailedCleanupAfterRestart()
    {
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@alice:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString obstruction = identity.rustStorePath;
        QVERIFY(QDir().mkpath(QFileInfo(obstruction).absolutePath()));
        {
            QFile obstructionFile(obstruction);
            QVERIFY(obstructionFile.open(QIODevice::WriteOnly));
            obstructionFile.write("not a directory");
            obstructionFile.close();
        }
        {
            AppController controller(AppController::MockBackend);
            controller.settings()->setSecretStore(nullptr);
            QVERIFY(controller.settings()->saveSession(
                server, uid, QStringLiteral("LOCKDEV"),
                QStringLiteral("lock-token"), QString(),
                QStringLiteral("password")));
            QSignalSpy login(controller.auth(), &AuthManager::loginSucceeded);
            controller.auth()->login(server, QStringLiteral("alice"),
                                     QStringLiteral("fixture-password"));
            QVERIFY(login.count() > 0 || login.wait(8000));
            QTRY_VERIFY(controller.loggedIn());
            QCOMPARE(controller.settings()->activeAccountUserId(), uid);

            auto *lock = controller.appLock();
            lock->setScryptLogNForTest(10);
            QSignalSpy enabled(lock, &AppLockController::operationFinished);
            lock->setPasscode(QStringLiteral("secret1"));
            QVERIFY(enabled.count() > 0 || enabled.wait(8000));
            QTRY_VERIFY(lock->enabled());
            lock->lockNow();
            QVERIFY(lock->locked());

            lock->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
            QTRY_VERIFY_WITH_TIMEOUT(!lock->resetInProgress(), 5000);
            QVERIFY(lock->locked());
            QVERIFY(lock->enabled());
            QVERIFY2(!controller.settings()->hasSavedAccount(uid),
                     "the foreground sign-out should remove the saved record");
            controller.settings()->flushPendingWrites();
        }

        QFile::remove(obstruction);
        AppController restarted(AppController::MockBackend);
        restarted.settings()->setSecretStore(nullptr);
        QVERIFY(restarted.appLock()->enabled());
        QVERIFY(restarted.appLock()->locked());
        restarted.appLock()->resetForForgottenPasscode(
            QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!restarted.appLock()->locked(), 5000);
        QVERIFY(!restarted.appLock()->enabled());
        QVERIFY(!QFileInfo::exists(identity.rustStorePath));
    }

    void aKeyringDeletionFailureAfterSuccessfulFileCleanupKeepsTheLock()
    {
        AppController controller(AppController::MockBackend);
        FailingSecretStore secrets;
        controller.settings()->setSecretStore(&secrets);
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@ivy:example.org");
        QVERIFY(controller.settings()->saveSession(
            server, uid, QStringLiteral("KEYDEV"),
            QStringLiteral("key-token"), QString(),
            QStringLiteral("password")));
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        QVERIFY(QDir().mkpath(identity.rustStorePath));
        QFile storeFile(identity.rustStorePath
                        + QStringLiteral("/matrix-sdk-crypto.sqlite3"));
        QVERIFY(storeFile.open(QIODevice::WriteOnly));
        storeFile.write("keys");
        storeFile.close();

        auto *lock = controller.appLock();
        lock->setScryptLogNForTest(10);
        QSignalSpy enabled(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret1"));
        QVERIFY(enabled.count() > 0 || enabled.wait(8000));
        QTRY_VERIFY(lock->enabled());
        lock->lockNow();
        QVERIFY(lock->locked());

        secrets.setFailClear(true);
        lock->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock->resetInProgress(), 5000);
        QVERIFY(lock->locked());
        QVERIFY(lock->enabled());
        QVERIFY2(lock->resetError().contains(
                     QStringLiteral("local data could not be cleaned up")),
                 qPrintable(lock->resetError()));
        QVERIFY2(!QFileInfo::exists(identity.rustStorePath),
                 "the files should have been removed before the keyring failed");
        QVERIFY(!controller.settings()->hasSavedAccount(uid));

        secrets.setFailClear(false);
        lock->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock->locked(), 5000);
        QVERIFY(!lock->enabled());
    }

    void aRefusedRemovalLeavesNoAutomaticReplayJournal()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        auto &registry = lightning::accounts::StoreOwnershipRegistry::process();
        const auto cleanup = qScopeGuard([&registry] {
            registry.clearForTest();
            registry.setEnforced(false);
        });
        registry.clearForTest();
        registry.setEnforced(true);
        FailingSecretStore secrets;
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@refused:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString marker = identity.rustStorePath + QStringLiteral("/marker");
        QVERIFY(QDir().mkpath(identity.rustStorePath));
        QFile markerFile(marker);
        QVERIFY(markerFile.open(QIODevice::WriteOnly));
        markerFile.write("kept");
        markerFile.close();
        {
            AppController controller(AppController::MockBackend);
            controller.settings()->setSecretStore(&secrets);
            QVERIFY(controller.settings()->saveSession(
                server, uid, QStringLiteral("REFUSEDDEV"),
                QStringLiteral("refused-token"), QString(),
                QStringLiteral("password")));
            const quint64 holder = registry.recordOpen(
                identity.rustStorePath, identity.slug,
                lightning::accounts::StoreOwnershipRegistry::Role::Host);
            registry.noteReleasing(holder);
            QSignalSpy errors(&controller, &AppController::errorReported);

            controller.removeAccount(uid);

            QVERIFY2(controller.settings()->hasSavedAccount(uid),
                     "a refused removal must keep the record");
            QVERIFY2(QFileInfo::exists(marker), "the store was deleted on refusal");
            QVERIFY2(!secrets.readSecret(uid, QStringLiteral("accessToken")).isEmpty(),
                     "the keyring credential was deleted on refusal");
            QVERIFY2(controller.settings()->pendingSignOuts().isEmpty(),
                     "a refused removal left an automatic replay journal");
            QVERIFY(!errors.isEmpty());
            controller.settings()->flushPendingWrites();
            registry.noteClosed(holder, true);
        }

        SettingsManager settings;
        settings.setSecretStore(&secrets);
        {
            RustSdkMatrixClient recovery(&settings);
            Q_UNUSED(recovery);
        }
        QVERIFY2(settings.hasSavedAccount(uid),
                 "Rust startup recovery replayed a refused removal");
        QVERIFY2(QFileInfo::exists(marker), "startup recovery deleted the store");
        QVERIFY2(!secrets.readSecret(uid, QStringLiteral("accessToken")).isEmpty(),
                 "startup recovery deleted the keyring credential");
#else
        QSKIP("Rust startup recovery exists on the Rust backend only.");
#endif
    }

    void aRecordGoneRetryUsesTheRecordedKeyringBackend()
    {
        FakeTwoBackendSecretStore secrets;
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@routed:example.org");
        {
            AppController controller(AppController::MockBackend);
            controller.settings()->setSecretStore(&secrets);
            QVERIFY(controller.settings()->saveSession(
                server, uid, QStringLiteral("ROUTEDDEV"),
                QStringLiteral("routed-token"), QString(),
                QStringLiteral("password")));
            matrix::app_data::AccountIdentity identity;
            QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
            QVERIFY(QDir().mkpath(identity.rustStorePath));

            auto *lock = controller.appLock();
            lock->setScryptLogNForTest(10);
            QSignalSpy enabled(lock, &AppLockController::operationFinished);
            lock->setPasscode(QStringLiteral("secret1"));
            QVERIFY(enabled.count() > 0 || enabled.wait(8000));
            QTRY_VERIFY(lock->enabled());
            lock->lockNow();

            secrets.setFailBackend(QStringLiteral("backend-a"), true);
            lock->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
            QTRY_VERIFY_WITH_TIMEOUT(!lock->resetInProgress(), 5000);
            QVERIFY(lock->locked());
            QVERIFY(lock->enabled());
            QVERIFY(!controller.settings()->hasSavedAccount(uid));
            QVERIFY2(!secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty(),
                     "the recorded backend still has the credential");
            controller.settings()->flushPendingWrites();
        }

        secrets.setDefaultBackend(QStringLiteral("backend-b"));
        AppController restarted(AppController::MockBackend);
        restarted.settings()->setSecretStore(&secrets);
        QVERIFY(restarted.appLock()->enabled());
        QVERIFY(restarted.appLock()->locked());

        restarted.appLock()->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!restarted.appLock()->resetInProgress(), 5000);
        QVERIFY2(restarted.appLock()->locked(),
                 "the other backend must not be treated as the recorded route");
        QVERIFY2(!secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty(),
                 "the recorded backend credential was not deleted");

        secrets.setFailBackend(QStringLiteral("backend-a"), false);
        restarted.appLock()->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!restarted.appLock()->locked(), 5000);
        QVERIFY(!restarted.appLock()->enabled());
        QVERIFY(secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty());
    }

    void startupRecoveryUsesThePendingSignoutsRecordedKeyringBackend()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        FakeTwoBackendSecretStore secrets;
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@routed-recovery:example.org");
        matrix::app_data::AccountIdentity identity;
        {
            SettingsManager settings;
            settings.setSecretStore(&secrets);
            QVERIFY(settings.saveSession(
                server, uid, QStringLiteral("ROUTEDRECDEV"),
                QStringLiteral("routed-recovery-token"), QString(),
                QStringLiteral("password")));
            QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid,
                                                             &identity));
            QVERIFY(QDir().mkpath(identity.rustStorePath));
            settings.recordPendingSignOut(identity);
            secrets.setFailBackend(QStringLiteral("backend-a"), true);
            QVERIFY2(!settings.clearSessionForAccount(uid),
                     "the failing backend must report the incomplete deletion");
            QVERIFY(!settings.hasSavedAccount(uid));
            QVERIFY2(!secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty(),
                     "the test needs the credential left in backend A");
            settings.flushPendingWrites();
        }

        secrets.setDefaultBackend(QStringLiteral("backend-b"));
        {
            SettingsManager settings;
            settings.setSecretStore(&secrets);
            QVERIFY(!settings.pendingSignOuts().isEmpty());
            RustSdkMatrixClient recovery(&settings);
            QVERIFY2(!settings.pendingSignOuts().isEmpty(),
                     "startup recovery forgot the journal although backend A "
                     "still held the credential");
            QVERIFY2(!secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty(),
                     "startup recovery deleted from the new default backend");
        }

        secrets.setFailBackend(QStringLiteral("backend-a"), false);
        {
            SettingsManager settings;
            settings.setSecretStore(&secrets);
            RustSdkMatrixClient recovery(&settings);
            QVERIFY2(settings.pendingSignOuts().isEmpty(),
                     "a finished routed deletion kept the journal");
            QVERIFY2(secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty(),
                     "the recorded backend's credential was not removed");
        }
#else
        QSKIP("Rust startup recovery exists on the Rust backend only.");
#endif
    }

    void aPendingSignOutWithoutAJournalBackendUsesTheSavedRecord()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        FakeTwoBackendSecretStore secrets;
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@unrouted-recovery:example.org");
        matrix::app_data::AccountIdentity identity;
        {
            SettingsManager settings;
            settings.setSecretStore(&secrets);
            QVERIFY(settings.saveSession(
                server, uid, QStringLiteral("UNROUTEDDEV"),
                QStringLiteral("unrouted-token"), QString(),
                QStringLiteral("password")));
            QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid,
                                                             &identity));
            QVERIFY(QDir().mkpath(identity.rustStorePath));
            settings.flushPendingWrites();
        }
        // An entry written before the journal carried a backend.
        {
            QSettings raw;
            const QString base = QStringLiteral("pendingSignOut/")
                + identity.slug + QLatin1Char('/');
            raw.setValue(base + QStringLiteral("userId"), identity.userId);
            raw.setValue(base + QStringLiteral("homeserver"), identity.homeserver);
            raw.setValue(base + QStringLiteral("storeSlug"),
                         identity.effectiveStoreSlug());
            raw.setValue(base + QStringLiteral("storePath"),
                         QDir::cleanPath(QFileInfo(identity.rustStorePath)
                                             .absoluteFilePath()));
            raw.sync();
        }

        secrets.setDefaultBackend(QStringLiteral("backend-b"));
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        QVERIFY(!settings.pendingSignOuts().isEmpty());
        RustSdkMatrixClient recovery(&settings);
        QVERIFY2(settings.pendingSignOuts().isEmpty(),
                 "an old journal entry without a backend was not replayed");
        QVERIFY2(secrets.tokenIn(QStringLiteral("backend-a"), uid).isEmpty(),
                 "the saved record's backend was not used");
#else
        QSKIP("Rust startup recovery exists on the Rust backend only.");
#endif
    }

    void aSavedAccountRemovalFailureKeepsAReplayableIdentity()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@saved-residue:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString residue = identity.accountRoot + QStringLiteral("/residue");
        QVERIFY(QDir().mkpath(identity.rustStorePath));
        QFile residueFile(residue);
        QVERIFY(residueFile.open(QIODevice::WriteOnly));
        residueFile.write("outside the rust store");
        residueFile.close();
        {
            AppController controller(AppController::MockBackend);
            controller.settings()->setSecretStore(nullptr);
            QVERIFY(controller.settings()->saveSession(
                server, uid, QStringLiteral("SAVEDDEV"),
                QStringLiteral("saved-token"), QString(),
                QStringLiteral("password")));
            controller.setAccountRootCleanupFailureForTest(true);
            controller.removeAccount(uid);
            QVERIFY(!controller.settings()->hasSavedAccount(uid));
            QVERIFY2(QFileInfo::exists(residue),
                     "the test needs the account-root residue to survive");
            QVERIFY2(!controller.settings()->pendingSignOuts().isEmpty(),
                     "an authorised removal that failed left no replay identity");
            controller.settings()->flushPendingWrites();
        }

        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient recovery(&settings);
        QVERIFY2(settings.pendingSignOuts().isEmpty(),
                 "startup recovery did not finish the saved-account removal");
        QVERIFY2(!QFileInfo::exists(residue),
                 "startup recovery left the account-root residue");
#else
        QSKIP("Rust startup recovery exists on the Rust backend only.");
#endif
    }

    void aRustForegroundCompletionKeepsTheRootCleanupReplayable()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@rust-completion:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString residue = identity.accountRoot + QStringLiteral("/residue");
        QVERIFY(QDir().mkpath(identity.rustStorePath));
        QFile residueFile(residue);
        QVERIFY(residueFile.open(QIODevice::WriteOnly));
        residueFile.write("outside the rust store");
        residueFile.close();
        {
            AppController controller(
                AppController::RustBackend, false,
                [](QObject *parent) -> std::unique_ptr<SecretStore> {
                    return std::make_unique<InMemorySecretStore>(parent);
                });
            QVERIFY(controller.settings()->saveSession(
                server, uid, QStringLiteral("RUSTCOMPDEV"),
                QStringLiteral("rust-completion-token"), QString(),
                QStringLiteral("password")));
            auto *rust = controller.findChild<RustSdkMatrixClient *>();
            QVERIFY(rust);
            rust->m_loggedIn = true;
            rust->m_userId = uid;
            rust->m_homeserver = server;
            bool journalAtBackendCompletion = false;
            QObject::connect(rust, &RustSdkMatrixClient::loggedOut, &controller,
                             [&] {
                                 journalAtBackendCompletion =
                                     !controller.settings()
                                          ->pendingSignOuts().isEmpty();
                             });
            controller.setAccountRootCleanupFailureForTest(true);
            controller.removeAccount(uid);

            QVERIFY2(journalAtBackendCompletion,
                     "the backend finished without leaving the controller a "
                     "journal");
            // The real Rust cleanup removed the record and credentials. The
            // journal must still be there because the root cleanup failed.
            QTRY_VERIFY_WITH_TIMEOUT(
                !controller.settings()->hasSavedAccount(uid), 5000);
            QVERIFY2(QFileInfo::exists(residue),
                     "the test needs the account-root residue to survive");
            QVERIFY2(!controller.settings()->pendingSignOuts().isEmpty(),
                     "the Rust handoff dropped the root-cleanup identity");
            controller.settings()->flushPendingWrites();
        }

        AppController restarted(
            AppController::RustBackend, false,
            [](QObject *parent) -> std::unique_ptr<SecretStore> {
                return std::make_unique<InMemorySecretStore>(parent);
            });
        QVERIFY2(restarted.settings()->pendingSignOuts().isEmpty(),
                 "the restarted app did not finish the completion journal");
        QVERIFY2(!QFileInfo::exists(residue),
                 "the restarted app left the account-root residue");
#else
        QSKIP("The Rust foreground completion exists on the Rust backend only.");
#endif
    }

    void anOrdinarySignOutReplayKeepsUnrelatedRootContent()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@ordinary-replay:example.org");
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        QVERIFY(settings.saveSession(
            server, uid, QStringLiteral("ORDINARYDEV"),
            QStringLiteral("ordinary-token"), QString(),
            QStringLiteral("password")));
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        QVERIFY(QDir().mkpath(identity.rustStorePath));
        const QString unrelated = identity.accountRoot
            + QStringLiteral("/not-the-rust-store");
        QFile unrelatedFile(unrelated);
        QVERIFY(unrelatedFile.open(QIODevice::WriteOnly));
        unrelatedFile.write("kept by an ordinary sign-out");
        unrelatedFile.close();
        settings.recordPendingSignOut(identity);
        settings.flushPendingWrites();

        {
            RustSdkMatrixClient recovery(&settings);
            Q_UNUSED(recovery);
        }
        QVERIFY2(QFileInfo::exists(unrelated),
                 "ordinary sign-out replay removed unrelated root content");
        QVERIFY2(settings.pendingSignOuts().isEmpty(),
                 "a finished ordinary sign-out kept its journal");
#else
        QSKIP("Rust startup recovery exists on the Rust backend only.");
#endif
    }

    void anExplicitRemovalReplayRemovesOnlyTheValidatedRoots()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@explicit-replay:example.org");
        const QString otherUid = QStringLiteral("@other-root:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        matrix::app_data::AccountIdentity other;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, otherUid, &other));
        {
            SettingsManager setup;
            setup.setSecretStore(nullptr);
            QVERIFY(setup.saveSession(
                server, otherUid, QStringLiteral("OTHERDEV"),
                QStringLiteral("other-token"), QString(),
                QStringLiteral("password")));
            setup.flushPendingWrites();
        }
        QVERIFY(QDir().mkpath(identity.accountRoot));
        QVERIFY(QDir().mkpath(other.accountRoot));
        const QString residue = identity.accountRoot + QStringLiteral("/residue");
        const QString otherMarker = other.accountRoot + QStringLiteral("/keep");
        const QString primary = matrix::app_data::primaryRoot();
        QVERIFY(!primary.isEmpty());
        const QString sibling = primary + QStringLiteral("/unrelated-root-entry");
        for (const QString &path : {residue, otherMarker, sibling}) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("keep");
            file.close();
        }

        {
            // The journal an explicit account removal persists.
            QSettings raw;
            const QString base = QStringLiteral("pendingSignOut/")
                + identity.slug + QLatin1Char('/');
            raw.setValue(base + QStringLiteral("userId"), identity.userId);
            raw.setValue(base + QStringLiteral("homeserver"), identity.homeserver);
            raw.setValue(base + QStringLiteral("storeSlug"),
                         identity.effectiveStoreSlug());
            raw.setValue(base + QStringLiteral("storePath"),
                         QDir::cleanPath(QFileInfo(identity.rustStorePath)
                                             .absoluteFilePath()));
            raw.setValue(base + QStringLiteral("removeAccountRoot"), true);
            raw.sync();
        }

        SettingsManager settings;
        settings.setSecretStore(nullptr);
        {
            RustSdkMatrixClient recovery(&settings);
            Q_UNUSED(recovery);
        }
        QVERIFY2(!QFileInfo::exists(residue),
                 "explicit removal replay left the account-root residue");
        QVERIFY2(QFileInfo::exists(otherMarker),
                 "explicit removal replay deleted another account's root");
        QVERIFY2(QFileInfo::exists(sibling),
                 "explicit removal replay deleted data outside the roots");
        QVERIFY2(settings.pendingSignOuts().isEmpty(),
                 "a finished explicit removal kept its journal");
#else
        QSKIP("Rust startup recovery exists on the Rust backend only.");
#endif
    }

    void anAccountRootResidueKeepsTheVerifierUntilRetryRemovesIt()
    {
        AppController controller(AppController::MockBackend);
        controller.settings()->setSecretStore(nullptr);
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@residue:example.org");
        QVERIFY(controller.settings()->saveSession(
            server, uid, QStringLiteral("RESIDUEDEV"),
            QStringLiteral("residue-token"), QString(),
            QStringLiteral("password")));
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        const QString residuePath = identity.accountRoot
            + QStringLiteral("/residue");
        QVERIFY(QDir().mkpath(identity.accountRoot));
        {
            QFile residue(residuePath);
            QVERIFY(residue.open(QIODevice::WriteOnly));
            residue.write("outside the rust store");
            residue.close();
        }
        controller.setAccountRootCleanupFailureForTest(true);

        auto *lock = controller.appLock();
        lock->setScryptLogNForTest(10);
        QSignalSpy enabled(lock, &AppLockController::operationFinished);
        lock->setPasscode(QStringLiteral("secret1"));
        QVERIFY(enabled.count() > 0 || enabled.wait(8000));
        QTRY_VERIFY(lock->enabled());
        lock->lockNow();

        lock->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock->resetInProgress(), 5000);
        QVERIFY(lock->locked());
        QVERIFY(lock->enabled());
        QVERIFY(!controller.settings()->hasSavedAccount(uid));
        QVERIFY2(QFileInfo::exists(residuePath),
                 "the test needs the account-root residue to survive");

        controller.setAccountRootCleanupFailureForTest(false);
        lock->resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock->locked(), 5000);
        QVERIFY(!lock->enabled());
        QVERIFY(!QFileInfo::exists(residuePath));
    }

    void aConfirmedCleanupPersistedBeforeAcknowledgementFinishesAfterRestart()
    {
        const QString server = QStringLiteral("https://example.org");
        const QString uid = QStringLiteral("@acked:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(server, uid, &identity));
        {
            AppController controller(AppController::MockBackend);
            controller.settings()->setSecretStore(nullptr);
            QVERIFY(controller.settings()->saveSession(
                server, uid, QStringLiteral("ACKEDDEV"),
                QStringLiteral("acked-token"), QString(),
                QStringLiteral("password")));
            auto *lock = controller.appLock();
            lock->setScryptLogNForTest(10);
            QSignalSpy enabled(lock, &AppLockController::operationFinished);
            lock->setPasscode(QStringLiteral("secret1"));
            QVERIFY(enabled.count() > 0 || enabled.wait(8000));
            QTRY_VERIFY(lock->enabled());
            lock->lockNow();
            QVERIFY(lock->locked());

            // The cleanup finished but the controller has not acknowledged
            // it: only the durable identity and pending marker remain.
            QVERIFY(controller.settings()->clearSessionForAccount(uid));
            controller.settings()->recordAppLockCleanupIdentity(identity);
            controller.settings()->setAppLockPendingCleanup({ uid });
            controller.settings()->flushPendingWrites();
        }

        AppController restarted(AppController::MockBackend);
        restarted.settings()->setSecretStore(nullptr);
        QVERIFY(restarted.appLock()->enabled());
        QVERIFY(restarted.appLock()->locked());
        restarted.appLock()->resetForForgottenPasscode(
            QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!restarted.appLock()->locked(), 5000);
        QVERIFY(!restarted.appLock()->enabled());
    }
};

QTEST_MAIN(AccountRemovalRetryTest)
#include "AccountRemovalRetryTest.moc"
