#include <QtTest/QtTest>

#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>

#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "presence/ActivityPause.h"
#include "presence/PresenceManager.h"
#include "storage/AppDataPaths.h"

namespace {

constexpr qint64 kMinute = 60 * 1000;
const QString kUserA = QStringLiteral("@alice:example.org");
const QString kUserB = QStringLiteral("@bob:example.org");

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

QString accountPauseKey(const QString &userId)
{
    return QStringLiteral("accounts/")
        + matrix::app_data::safeUserSlug(userId)
        + QStringLiteral("/activityPause");
}

struct Fixture {
    struct Seed {
        Seed()
        {
            registerAccount(kUserA, QStringLiteral("DEVA"));
            registerAccount(kUserB, QStringLiteral("DEVB"));
        }
    } seed;
    qint64 nowMs = 1'700'000'000'000;
    MockMatrixClient client;
    SettingsManager settings;
    ActivityPause pause;
    PresenceManager presence;

    Fixture()
    {
        settings.setActiveAccountUserId(kUserA);
        presence.setClient(&client);
        presence.setSettings(&settings);
        pause.setClockForTest([this] { return nowMs; });
        pause.setSettings(&settings);
        pause.setPresence(&presence);
    }

    void seedSharing()
    {
        settings.setSharePresence(true);
        settings.setSendTypingNotifications(true);
        settings.setGameActivityEnabled(true);
        settings.setMusicActivityEnabled(true);
        settings.setReadReceiptMode(0);
    }

    // The app detaches the old session (which clears PresenceManager) before
    // it activates the next account.
    void switchTo(const QString &userId)
    {
        presence.setClient(&client);
        presence.setClient(nullptr);
        settings.setActiveAccountUserId(userId);
    }
};

}

class ActivityPauseTest : public QObject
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
            QStringLiteral("LightningActivityPauseTest"));
        QCoreApplication::setApplicationName(QStringLiteral("activity-pause"));
    }

    void init()
    {
        QSettings().clear();
        QSettings().sync();
    }

    void aPauseTurnsSelectedSharingOffAndRestoresItExactly()
    {
        Fixture f;
        f.seedSharing();
        f.pause.pauseFor(30, { QStringLiteral("presence"),
                               QStringLiteral("typing"),
                               QStringLiteral("activity"),
                               QStringLiteral("receipts") });
        QVERIFY(f.pause.active());
        QVERIFY(!f.settings.sharePresence());
        QVERIFY(!f.settings.sendTypingNotifications());
        QVERIFY(!f.settings.gameActivityEnabled());
        QVERIFY(!f.settings.musicActivityEnabled());
        QCOMPARE(f.settings.readReceiptMode(), 1);
        QVERIFY(f.pause.scopeText().contains(QStringLiteral("online status")));
        QVERIFY(f.pause.scopeText().contains(
            QStringLiteral("public read receipts")));

        f.nowMs += 30 * kMinute;
        f.pause.checkExpiry();
        QVERIFY(!f.pause.active());
        QVERIFY(f.settings.sharePresence());
        QVERIFY(f.settings.sendTypingNotifications());
        QVERIFY(f.settings.gameActivityEnabled());
        QVERIFY(f.settings.musicActivityEnabled());
        QCOMPARE(f.settings.readReceiptMode(), 0);
    }

    void expiryNeverEnablesAFeatureThatWasOriginallyOff()
    {
        Fixture f;
        f.seedSharing();
        f.settings.setGameActivityEnabled(false);
        f.settings.setMusicActivityEnabled(false);
        f.pause.pauseFor(15, { QStringLiteral("presence"),
                               QStringLiteral("activity") });
        QVERIFY(!f.settings.sharePresence());
        f.nowMs += 16 * kMinute;
        f.pause.checkExpiry();
        QVERIFY(f.settings.sharePresence());
        QVERIFY(!f.settings.gameActivityEnabled());
        QVERIFY(!f.settings.musicActivityEnabled());
    }

    void aValueTheUserChangedDuringThePauseWins()
    {
        Fixture f;
        f.seedSharing();
        f.settings.setSharePresence(false);
        f.pause.pauseFor(10, { QStringLiteral("presence"),
                               QStringLiteral("typing") });
        QVERIFY(!f.settings.sharePresence());
        f.settings.setSharePresence(true);
        f.nowMs += 11 * kMinute;
        f.pause.checkExpiry();
        QVERIFY(f.settings.sharePresence());
    }

    void thePauseSurvivesARestartAndExpiresWhileClosed()
    {
        qint64 nowMs = 1'700'000'000'000;
        {
            registerAccount(kUserA, QStringLiteral("DEVA"));
            SettingsManager settings;
            settings.setActiveAccountUserId(kUserA);
            settings.setSharePresence(true);
            settings.setSendTypingNotifications(true);
            ActivityPause pause;
            pause.setClockForTest([&] { return nowMs; });
            pause.setSettings(&settings);
            pause.pauseFor(60, { QStringLiteral("presence"),
                                 QStringLiteral("typing") });
            QVERIFY(pause.active());
        }

        nowMs += 10 * kMinute;
        SettingsManager settings;
        QVERIFY(!settings.sharePresence());
        QVERIFY(!settings.sendTypingNotifications());
        QCOMPARE(settings.userId(), kUserA);
        ActivityPause resumed;
        resumed.setClockForTest([&] { return nowMs; });
        resumed.setSettings(&settings);
        QVERIFY(resumed.active());
        QVERIFY(!settings.sharePresence());

        nowMs += 51 * kMinute;
        resumed.checkExpiry();
        QVERIFY(!resumed.active());
        QVERIFY(settings.sharePresence());
        QVERIFY(settings.sendTypingNotifications());
    }

    void receiptsOnlyDowngradeToPrivateAndRestoreTheOldMode()
    {
        Fixture f;
        f.settings.setReadReceiptMode(0);
        f.pause.pauseFor(5, { QStringLiteral("receipts") });
        QCOMPARE(f.settings.readReceiptMode(), 1);
        QVERIFY(f.pause.audienceText().contains(
            QStringLiteral("own devices")));
        f.nowMs += 6 * kMinute;
        f.pause.checkExpiry();
        QCOMPARE(f.settings.readReceiptMode(), 0);

        f.settings.setReadReceiptMode(1);
        f.pause.pauseFor(5, { QStringLiteral("receipts") });
        QCOMPARE(f.settings.readReceiptMode(), 1);
        f.nowMs += 6 * kMinute;
        f.pause.checkExpiry();
        QCOMPARE(f.settings.readReceiptMode(), 1);
    }

    void aCustomStatusIsWithdrawnAndRestored()
    {
        Fixture f;
        f.presence.setOwnStatus(QString::fromUtf8("\xF0\x9F\x8C\x99"),
                                QStringLiteral("in a meeting"), 0);
        QVERIFY(!f.presence.ownStatusText().isEmpty());

        f.pause.pauseFor(15, { QStringLiteral("status") });
        QVERIFY(f.presence.ownStatusText().isEmpty());
        QVERIFY(f.presence.ownStatusEmoji().isEmpty());

        f.nowMs += 16 * kMinute;
        f.pause.checkExpiry();
        QCOMPARE(f.presence.ownStatusEmoji(),
                 QString::fromUtf8("\xF0\x9F\x8C\x99"));
        QVERIFY(f.presence.ownStatusText().contains(
            QStringLiteral("in a meeting")));
    }

    void anUnknownScopeIsIgnored()
    {
        Fixture f;
        f.seedSharing();
        f.pause.pauseFor(10, { QStringLiteral("presence"),
                               QStringLiteral("not-a-scope") });
        QVERIFY(f.pause.active());
        QVERIFY(f.pause.pausesPresence());
        QVERIFY(!f.pause.pausesTyping());
        QCOMPARE(f.pause.scopes().size(), 1);
        QCOMPARE(f.pause.scopes().first(), QStringLiteral("presence"));
    }

    void durationsAreBoundedToOneMinuteToADay()
    {
        Fixture f;
        f.seedSharing();
        f.pause.pauseFor(0, { QStringLiteral("presence") });
        QVERIFY(f.pause.untilMs() >= f.nowMs + kMinute);
        QVERIFY(f.pause.untilMs() <= f.nowMs + kMinute + 1000);
        f.pause.resumeNow();

        f.pause.pauseFor(999999, { QStringLiteral("presence") });
        QVERIFY(f.pause.untilMs() >= f.nowMs + 24 * 60 * kMinute - 1000);
        QVERIFY(f.pause.untilMs() <= f.nowMs + 24 * 60 * kMinute);
    }

    void resumeNowRestoresWithoutWaiting()
    {
        Fixture f;
        f.seedSharing();
        f.pause.pauseFor(60, { QStringLiteral("presence"),
                               QStringLiteral("typing") });
        QVERIFY(!f.settings.sharePresence());
        f.pause.resumeNow();
        QVERIFY(!f.pause.active());
        QVERIFY(f.settings.sharePresence());
        QVERIFY(f.settings.sendTypingNotifications());
    }

    void anExpiredDeviceRecordIsRestoredAtLoad()
    {
        qint64 nowMs = 1'700'000'000'000;
        registerAccount(kUserA, QStringLiteral("DEVA"));
        SettingsManager settings;
        settings.setActiveAccountUserId(kUserA);
        settings.setSharePresence(false);
        QSettings().setValue(
            QStringLiteral("activityPause/device"),
            QVariantMap{
                { QStringLiteral("untilMs"), nowMs - 1000 },
                { QStringLiteral("scopes"),
                  QStringList{ QStringLiteral("presence") } },
                { QStringLiteral("before"),
                  QVariantMap{ { QStringLiteral("presence"), true } } },
            });
        ActivityPause pause;
        pause.setClockForTest([&] { return nowMs; });
        pause.setSettings(&settings);
        QVERIFY(!pause.active());
        QVERIFY(settings.sharePresence());
        QVERIFY(!QSettings().contains(QStringLiteral("activityPause/device")));
    }

    void aStatusPauseIsScopedToItsAccountAcrossASwitch()
    {
        Fixture f;
        f.presence.setOwnStatus(QString::fromUtf8("\xF0\x9F\x8C\x99"),
                                QStringLiteral("A is away"), 0);
        f.pause.pauseFor(60, { QStringLiteral("status") });
        QVERIFY(f.presence.ownStatusText().isEmpty());
        QVERIFY(f.settings.ownPresenceStatus().isEmpty());
        QVERIFY(QSettings().contains(accountPauseKey(kUserA)));

        f.switchTo(kUserB);
        f.presence.setOwnStatus(QString::fromUtf8("\xE2\x8F\xB0"),
                                QStringLiteral("B is free"), 0);
        const QString bStatus = f.presence.ownStatusText();
        QVERIFY(bStatus.contains(QStringLiteral("B is free")));

        f.nowMs += 61 * kMinute;
        f.pause.checkExpiry();
        QCOMPARE(f.presence.ownStatusText(), bStatus);
        QCOMPARE(f.settings.ownPresenceStatus().value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("B is free"));
        QVERIFY(QSettings().contains(accountPauseKey(kUserA)));

        f.switchTo(kUserA);
        QVERIFY(f.presence.ownStatusText().contains(
            QStringLiteral("A is away")));
        QCOMPARE(f.settings.ownPresenceStatus().value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("A is away"));
        QVERIFY(!QSettings().contains(accountPauseKey(kUserA)));

        f.settings.setActiveAccountUserId(kUserB);
        QCOMPARE(f.settings.ownPresenceStatus().value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("B is free"));
    }

    void anExpiredStatusPauseWaitsForThePresenceManager()
    {
        qint64 nowMs = 1'700'000'000'000;
        registerAccount(kUserA, QStringLiteral("DEVA"));
        SettingsManager settings;
        settings.setActiveAccountUserId(kUserA);
        QSettings().setValue(
            accountPauseKey(kUserA),
            QVariantMap{
                { QStringLiteral("untilMs"), nowMs - 1000 },
                { QStringLiteral("statusBefore"),
                  QVariantMap{
                      { QStringLiteral("emoji"),
                        QString::fromUtf8("\xF0\x9F\x8C\x99") },
                      { QStringLiteral("text"),
                        QStringLiteral("offline status") },
                      { QStringLiteral("expiresAtMs"), 0 },
                  } },
            });

        ActivityPause pause;
        pause.setClockForTest([&] { return nowMs; });
        pause.setSettings(&settings);
        QVERIFY(!pause.active());
        QVERIFY(!pause.pausesStatus());
        QVERIFY(QSettings().contains(accountPauseKey(kUserA)));
        QVERIFY(settings.ownPresenceStatus().isEmpty());

        PresenceManager presence;
        presence.setSettings(&settings);
        pause.setPresence(&presence);
        QVERIFY(presence.ownStatusText().contains(
            QStringLiteral("offline status")));
        QCOMPARE(settings.ownPresenceStatus().value(QStringLiteral("text"))
                     .toString(),
                 QStringLiteral("offline status"));
        QVERIFY(!QSettings().contains(accountPauseKey(kUserA)));
    }
};

QTEST_GUILESS_MAIN(ActivityPauseTest)
#include "ActivityPauseTest.moc"
