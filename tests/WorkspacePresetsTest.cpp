#include <QtTest/QtTest>

#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>

#include "accounts/WorkspacePresets.h"
#include "app/SettingsManager.h"
#include "crypto/TrustOnboarding.h"
#include "storage/AppDataPaths.h"

void registerAccount(const QString &userId, const QString &deviceId)
{
    QSettings store;
    const QString slug = matrix::app_data::safeUserSlug(userId);
    store.setValue(QStringLiteral("accounts/") + slug
                       + QStringLiteral("/userId"),
                   userId);
    store.setValue(QStringLiteral("accounts/") + slug
                       + QStringLiteral("/homeserver"),
                   QStringLiteral("https://example.org"));
    store.setValue(QStringLiteral("accounts/") + slug
                       + QStringLiteral("/deviceId"),
                   deviceId);
    store.sync();
}

class WorkspacePresetsTest : public QObject
{
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> m_config;

private Q_SLOTS:
    void initTestCase()
    {
        m_config = std::make_unique<QTemporaryDir>();
        QVERIFY(m_config->isValid());
        qputenv("XDG_CONFIG_HOME", m_config->path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("LightningWorkspacePresetsTest"));
        QCoreApplication::setApplicationName(QStringLiteral("workspaces"));
    }

    void init()
    {
        QSettings().clear();
        QSettings().sync();
    }

    void presetsAreScopedToTheirAccount()
    {
        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@work:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("green"));
        presets.setPreset(QStringLiteral("@me:example.org"),
                          QStringLiteral("Personal"),
                          QStringLiteral("violet"));

        QCOMPARE(presets.displayNameFor(QStringLiteral("@work:example.org")),
                 QStringLiteral("Work"));
        QCOMPARE(presets.accentFor(QStringLiteral("@work:example.org")),
                 QStringLiteral("green"));
        QCOMPARE(presets.displayNameFor(QStringLiteral("@me:example.org")),
                 QStringLiteral("Personal"));
        QCOMPARE(presets.accentFor(QStringLiteral("@me:example.org")),
                 QStringLiteral("violet"));
        QCOMPARE(presets.displayNameFor(QStringLiteral("@other:example.org")),
                 QString());
        QCOMPARE(presets.presets().size(), 2);
    }

    void aPresetSurvivesANewInstance()
    {
        {
            WorkspacePresets presets;
            presets.setPreset(QStringLiteral("@work:example.org"),
                              QStringLiteral("Work"),
                              QStringLiteral("blue"));
        }
        WorkspacePresets reloaded;
        QCOMPARE(reloaded.displayNameFor(QStringLiteral("@work:example.org")),
                 QStringLiteral("Work"));
        QCOMPARE(reloaded.accentFor(QStringLiteral("@work:example.org")),
                 QStringLiteral("blue"));
    }

    void namesAreTrimmedAndBounded()
    {
        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("  Work\n\tand  play  "),
                          QStringLiteral("orange"));
        QCOMPARE(presets.displayNameFor(QStringLiteral("@a:example.org")),
                 QStringLiteral("Work and play"));

        presets.setPreset(QStringLiteral("@b:example.org"),
                          QString(80, QLatin1Char('x')),
                          QStringLiteral("red"));
        QCOMPARE(presets.displayNameFor(QStringLiteral("@b:example.org")).size(),
                 32);
    }

    void anUnknownAccentIsRefused()
    {
        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("chartreuse"));
        QVERIFY(presets.displayNameFor(QStringLiteral("@a:example.org"))
                    .isEmpty());
        QVERIFY(presets.presetFor(QStringLiteral("@a:example.org")).isEmpty());

        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("green"));
        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("Other"),
                          QStringLiteral("chartreuse"));
        QCOMPARE(presets.displayNameFor(QStringLiteral("@a:example.org")),
                 QStringLiteral("Work"));
        QCOMPARE(presets.accentFor(QStringLiteral("@a:example.org")),
                 QStringLiteral("green"));
    }

    void anEmptyNameAndAccentClearsThePreset()
    {
        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("green"));
        presets.setPreset(QStringLiteral("@b:example.org"),
                          QStringLiteral("Personal"),
                          QStringLiteral("violet"));
        presets.setPreset(QStringLiteral("@a:example.org"), QString(),
                          QString());
        QVERIFY(presets.displayNameFor(QStringLiteral("@a:example.org"))
                    .isEmpty());
        QCOMPARE(presets.displayNameFor(QStringLiteral("@b:example.org")),
                 QStringLiteral("Personal"));
    }

    void clearingOneAccountLeavesTheOther()
    {
        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("green"));
        presets.setPreset(QStringLiteral("@b:example.org"),
                          QStringLiteral("Personal"),
                          QStringLiteral("violet"));
        presets.clearPreset(QStringLiteral("@a:example.org"));
        QVERIFY(presets.displayNameFor(QStringLiteral("@a:example.org"))
                    .isEmpty());
        QCOMPARE(presets.displayNameFor(QStringLiteral("@b:example.org")),
                 QStringLiteral("Personal"));
    }

    void aPresetChangeTouchesNoSecretOrDraft()
    {
        QSettings seeded;
        const QString sessionKey = QStringLiteral("session/userId");
        const QString draftKey =
            QStringLiteral("drafts/%1/room1").arg(QStringLiteral("@a_example.org"));
        const QString accessKey = QStringLiteral("accounts/a/session/accessToken");
        seeded.setValue(sessionKey, QStringLiteral("@a:example.org"));
        seeded.setValue(draftKey, QStringLiteral("half-typed message"));
        seeded.setValue(accessKey, QStringLiteral("fixture-not-a-real-token"));
        seeded.sync();

        const QStringList beforeKeys = seeded.allKeys();
        QVariantMap before;
        for (const QString &key : beforeKeys)
            before.insert(key, seeded.value(key));

        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@a:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("green"));

        QSettings after;
        QCOMPARE(after.value(sessionKey), before.value(sessionKey));
        QCOMPARE(after.value(draftKey), before.value(draftKey));
        QCOMPARE(after.value(accessKey), before.value(accessKey));
        const QString presetKey =
            QStringLiteral("accounts/")
            + matrix::app_data::safeUserSlug(QStringLiteral("@a:example.org"))
            + QStringLiteral("/workspacePreset");
        for (const QString &key : after.allKeys()) {
            if (before.contains(key))
                continue;
            QVERIFY2(key == presetKey, qPrintable(key));
        }
        QVERIFY(after.contains(presetKey));
    }

    void theCueFollowsTheSelectedAccount()
    {
        WorkspacePresets presets;
        presets.setPreset(QStringLiteral("@work:example.org"),
                          QStringLiteral("Work"),
                          QStringLiteral("green"));
        presets.setPreset(QStringLiteral("@me:example.org"),
                          QStringLiteral("Personal"),
                          QStringLiteral("violet"));

        QString active = QStringLiteral("@work:example.org");
        QCOMPARE(presets.displayNameFor(active), QStringLiteral("Work"));
        QCOMPARE(presets.accentFor(active), QStringLiteral("green"));
        active = QStringLiteral("@me:example.org");
        QCOMPARE(presets.displayNameFor(active), QStringLiteral("Personal"));
        QCOMPARE(presets.accentFor(active), QStringLiteral("violet"));
    }

    void removingTheAccountRemovesItsWorkspaceLabel()
    {
        const QString user = QStringLiteral("@work:example.org");
        const QString key = QStringLiteral("accounts/")
            + matrix::app_data::safeUserSlug(user)
            + QStringLiteral("/workspacePreset");
        registerAccount(user, QStringLiteral("DEVWORK"));
        SettingsManager settings;
        settings.setActiveAccountUserId(user);
        WorkspacePresets presets;
        presets.setPreset(user, QStringLiteral("Work"),
                          QStringLiteral("green"));
        QCOMPARE(presets.displayNameFor(user), QStringLiteral("Work"));
        QVERIFY(QSettings().contains(key));

        QVERIFY(settings.clearSessionForAccount(user));
        WorkspacePresets after;
        QVERIFY(after.displayNameFor(user).isEmpty());
        QVERIFY(!QSettings().contains(key));
    }

    void removingTheAccountRemovesTrustOnboardingProgress()
    {
        const QString user = QStringLiteral("@work:example.org");
        const QString key = QStringLiteral("accounts/")
            + matrix::app_data::safeUserSlug(user)
            + QStringLiteral("/trustOnboarding");
        registerAccount(user, QStringLiteral("DEVWORK"));
        SettingsManager settings;
        settings.setActiveAccountUserId(user);

        TrustOnboarding onboarding;
        onboarding.setUserId(user);
        onboarding.begin();
        QVERIFY(onboarding.started());
        QVERIFY(QSettings().contains(key));

        QVERIFY(settings.clearSessionForAccount(user));
        TrustOnboarding after;
        after.setUserId(user);
        QVERIFY(!after.started());
        QVERIFY(!QSettings().contains(key));
    }

    void allowedAccentsAreStable()
    {
        QCOMPARE(WorkspacePresets::allowedAccents().size(), 6);
        QVERIFY(WorkspacePresets::allowedAccents().contains(
            QStringLiteral("bolt")));
    }
};

QTEST_GUILESS_MAIN(WorkspacePresetsTest)
#include "WorkspacePresetsTest.moc"
