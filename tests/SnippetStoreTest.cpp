#include "app/SettingsManager.h"
#include "app/SnippetStore.h"
#include "storage/SecretStore.h"

#include <QSettings>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {
class SnippetFakeSecretStore final : public SecretStore
{
public:
    explicit SnippetFakeSecretStore(QObject *parent = nullptr)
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
}

class SnippetStoreTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;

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
        QCoreApplication::setApplicationName(QStringLiteral("snippet-store-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void snippetsAreAccountScoped()
    {
        SnippetFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        SnippetStore store;
        store.setSettings(&settings);
        const QString id = store.saveSnippet(
            QString(), QStringLiteral("Greeting"),
            QStringLiteral("Hello {{name}}"));
        QVERIFY(!id.isEmpty());
        QCOMPARE(store.snippets().size(), 1);

        activateAccount(settings, QStringLiteral("@bob:mock.local"));
        store.setSettings(nullptr);
        store.setSettings(&settings);
        QVERIFY(store.snippets().isEmpty());

        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        store.setSettings(nullptr);
        store.setSettings(&settings);
        QCOMPARE(store.snippets().size(), 1);
        QCOMPARE(store.snippets().first()
                     .toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("Greeting"));
    }

    void placeholdersAreExplicitAndMissingValuesStayVisible()
    {
        SnippetStore store;
        const QString body = QStringLiteral(
            "Hi {{ name }}, about {{topic}} and {{name}}.");
        QCOMPARE(store.placeholders(body),
                 (QStringList{ QStringLiteral("name"),
                               QStringLiteral("topic") }));
        const QVariantMap values{
            { QStringLiteral("name"), QStringLiteral("Bob") },
        };
        QCOMPARE(store.render(body, values),
                 QStringLiteral("Hi Bob, about {{topic}} and Bob."));
        QCOMPARE(store.render(QStringLiteral("no fields"), {}),
                 QStringLiteral("no fields"));
    }

    void aCommandLikeSnippetIsInsertedLiterally()
    {
        SnippetStore store;
        QCOMPARE(store.insertableText(QStringLiteral("/me waves"), {}, true),
                 QStringLiteral("//me waves"));
        QCOMPARE(store.insertableText(QStringLiteral("/me waves"), {}, false),
                 QStringLiteral("/me waves"));
        QCOMPARE(store.insertableText(QStringLiteral("//already escaped"), {},
                                      true),
                 QStringLiteral("//already escaped"));
        QCOMPARE(store.insertableText(QStringLiteral("path /me"), {}, false),
                 QStringLiteral("path /me"));
        QCOMPARE(store.insertableText(QStringLiteral("typed /me waves"), {},
                                      false),
                 QStringLiteral("typed /me waves"));
        QCOMPARE(store.insertableText(QStringLiteral("/me {{who}}"),
                                      { { QStringLiteral("who"),
                                          QStringLiteral("Bob") } }, true),
                 QStringLiteral("//me Bob"));
        QCOMPARE(store.insertableText(QStringLiteral("/me {{who}}"),
                                      { { QStringLiteral("who"),
                                          QStringLiteral("Bob") } }, false),
                 QStringLiteral("/me Bob"));
        QCOMPARE(store.insertableText(QStringLiteral("  /me waves"), {}, true),
                 QStringLiteral("  //me waves"));
        QCOMPARE(store.insertableText(QStringLiteral("\n\t/me waves"), {},
                                      true),
                 QStringLiteral("\n\t//me waves"));
        QCOMPARE(store.insertableText(QStringLiteral("  //already"), {}, true),
                 QStringLiteral("  //already"));
    }

    void multilineAndRightToLeftTextSurviveStorage()
    {
        SnippetStore store;
        SnippetFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        store.setSettings(&settings);
        const QString body = QStringLiteral(
            "\u0627\u0644\u0633\u0644\u0627\u0645 \u0639\u0644\u064a\u0643\u0645\n"
            "Second line with {{value}}\nThird line.");
        const QString id = store.saveSnippet(QString(), QStringLiteral("RTL"),
                                             body);
        QVERIFY(!id.isEmpty());
        QCOMPARE(store.snippets().first()
                     .toMap().value(QStringLiteral("body")).toString(),
                 body);
        QCOMPARE(store.render(body, { { QStringLiteral("value"),
                                        QStringLiteral("42") } }),
                 QStringLiteral(
                     "\u0627\u0644\u0633\u0644\u0627\u0645 \u0639\u0644\u064a\u0643\u0645\n"
                     "Second line with 42\nThird line."));
    }

    void badSnippetsAreRefusedAndSavingReplacesByName()
    {
        SnippetFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        SnippetStore store;
        store.setSettings(&settings);

        QVERIFY(store.saveSnippet(QString(), QString(), QStringLiteral("body"))
                    .isEmpty());
        QVERIFY(store.saveSnippet(QString(), QStringLiteral("name"),
                                  QStringLiteral("   "))
                    .isEmpty());
        QVERIFY(store.snippets().isEmpty());

        const QString id = store.saveSnippet(
            QString(), QStringLiteral("Name"), QStringLiteral("first"));
        QVERIFY(!id.isEmpty());
        QCOMPARE(store.saveSnippet(id, QStringLiteral("Name"),
                                   QStringLiteral("second")),
                 id);
        QCOMPARE(store.snippets().size(), 1);
        QCOMPARE(store.snippets().first()
                     .toMap().value(QStringLiteral("body")).toString(),
                 QStringLiteral("second"));
        store.removeSnippet(id);
        QVERIFY(store.snippets().isEmpty());
    }

    void searchMatchesNameAndBody()
    {
        SnippetFakeSecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        activateAccount(settings, QStringLiteral("@alice:mock.local"));
        SnippetStore store;
        store.setSettings(&settings);
        store.saveSnippet(QString(), QStringLiteral("Address"),
                          QStringLiteral("1 Main Street"));
        store.saveSnippet(QString(), QStringLiteral("Support"),
                          QStringLiteral("Thanks for writing"));
        QCOMPARE(store.search(QStringLiteral("main")).size(), 1);
        QCOMPARE(store.search(QStringLiteral("SUPPORT")).size(), 1);
        QCOMPARE(store.search(QString()).size(), 2);
        QCOMPARE(store.search(QStringLiteral("missing")).size(), 0);
    }
};

QTEST_MAIN(SnippetStoreTest)
#include "SnippetStoreTest.moc"
