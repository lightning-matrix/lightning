// Deactivation on a real AppController with the mock backend: local removal
// runs only after the server says the account is gone; a failure (or the
// typed word missing) leaves the saved account and its sign-in untouched.

#include "app/AppController.h"
#include "app/AccountManagementController.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "storage/SecretStore.h"

#include <QCoreApplication>
#include <QHash>
#include <QSettings>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {

const QString kHs = QStringLiteral("https://mock.local");
const QString kAlice = QStringLiteral("@alice:mock.local");

class FakeSecretStore final : public SecretStore
{
    Q_OBJECT
public:
    explicit FakeSecretStore(QObject *parent = nullptr) : SecretStore(parent) {}
    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return QStringLiteral("test"); }
    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        m_values.insert(userId + QLatin1Char('/') + key, value);
        return true;
    }
    QString readSecret(const QString &userId, const QString &key) const override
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

struct Fixture {
    AppController app{AppController::MockBackend};
    FakeSecretStore secrets;
    MockMatrixClient *client = nullptr;

    Fixture()
    {
        app.settings()->setSecretStore(&secrets);
        app.settings()->saveSession(kHs, kAlice, QStringLiteral("ALICEDEV"),
                                    QStringLiteral("alice-token-fixture"));
        app.switchToAccount(kAlice);
        client = qobject_cast<MockMatrixClient *>(app.findChild<MatrixClient *>());
    }
};

}

class DeactivateAccountRemovalTest : public QObject
{
    Q_OBJECT
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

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
            QStringLiteral("deactivate-account-removal-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void serverSuccessRemovesTheLocalAccount()
    {
        Fixture f;
        QVERIFY(f.app.accountManagement() != nullptr);
        QVERIFY(f.client != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(!f.app.accountSwitching(), 8000);
        QCOMPARE(f.app.auth()->currentUserId(), kAlice);
        QVERIFY(f.app.settings()->hasSavedAccount(kAlice));

        QVERIFY(f.app.accountManagement()->deactivateAccount(
            QStringLiteral("deactivate"), true));
        QCOMPARE(f.client->deactivateCalls, 1);
        QVERIFY(f.client->lastDeactivateErase);

        QTRY_VERIFY_WITH_TIMEOUT(
            !f.app.settings()->hasSavedAccount(kAlice), 8000);
        QVERIFY(f.app.settings()->accessTokenFor(kAlice).isEmpty());
    }

    void serverFailureKeepsTheAccount()
    {
        Fixture f;
        QVERIFY(f.client != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(!f.app.accountSwitching(), 8000);
        f.client->mockDeactivateFailCategory = QStringLiteral("network");

        QVERIFY(f.app.accountManagement()->deactivateAccount(
            QStringLiteral("deactivate"), false));
        QTRY_VERIFY_WITH_TIMEOUT(!f.app.accountManagement()->busy(), 8000);
        QVERIFY(!f.app.accountManagement()->deactivateResultOk());
        QVERIFY(f.app.settings()->hasSavedAccount(kAlice));
        QCOMPARE(f.app.auth()->currentUserId(), kAlice);
        QCOMPARE(f.app.settings()->accessTokenFor(kAlice),
                 QStringLiteral("alice-token-fixture"));
    }

    void missingTypedWordNeverReachesTheServerOrRemoval()
    {
        Fixture f;
        QVERIFY(f.client != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(!f.app.accountSwitching(), 8000);

        QVERIFY(!f.app.accountManagement()->deactivateAccount(
            QStringLiteral("yes please"), true));
        QCOMPARE(f.client->deactivateCalls, 0);
        QVERIFY(f.app.settings()->hasSavedAccount(kAlice));
        QCOMPARE(f.app.auth()->currentUserId(), kAlice);
    }
};

QTEST_MAIN(DeactivateAccountRemovalTest)
#include "DeactivateAccountRemovalTest.moc"
