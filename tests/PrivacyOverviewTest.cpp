#include <QtTest/QtTest>

#include <QCoreApplication>
#include <QSet>
#include <QSettings>
#include <QTemporaryDir>

#include "app/SettingsManager.h"
#include "privacy/PrivacyOverview.h"

namespace {

QSet<QString> passiveIds(const PrivacyOverview &overview)
{
    const QStringList ids = overview.passiveEgressIds();
    return QSet<QString>(ids.begin(), ids.end());
}

// An independent model of which passive egresses the settings allow. It reads
// the same public settings the client reads, but not the overview's flows.
QSet<QString> audit(SettingsManager &settings)
{
    QSet<QString> out;
    if (settings.autoLoadLinkPreviews())
        out.insert(QStringLiteral("link-previews"));
    if (settings.autoLoadLinkPreviews()
        && settings.loadPreviewsInEncryptedRooms())
        out.insert(QStringLiteral("link-previews-encrypted"));
    if (settings.autoLoadLinkPreviews() && settings.showLinkMediaInline())
        out.insert(QStringLiteral("link-media"));
    out.insert(QStringLiteral("read-receipts"));
    if (settings.sendTypingNotifications())
        out.insert(QStringLiteral("typing"));
    if (settings.sharePresence())
        out.insert(QStringLiteral("presence"));
    if (settings.sharePresence() && settings.gameActivityEnabled())
        out.insert(QStringLiteral("game-activity"));
    if (settings.sharePresence() && settings.musicActivityEnabled())
        out.insert(QStringLiteral("music-activity"));
    return out;
}

}

class PrivacyOverviewTest : public QObject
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
            QStringLiteral("LightningPrivacyOverviewTest"));
        QCoreApplication::setApplicationName(QStringLiteral("privacy-overview"));
    }

    void init()
    {
        QSettings().clear();
        QSettings().sync();
    }

    void everyFlowNamesASafeDestinationAndItsControl()
    {
        SettingsManager settings;
        PrivacyOverview overview;
        overview.setSettings(&settings);
        const QVariantList flows = overview.flows();
        QVERIFY(!flows.isEmpty());
        for (const QVariant &entry : flows) {
            const QVariantMap flow = entry.toMap();
            QVERIFY(!flow.value(QStringLiteral("id")).toString().isEmpty());
            QVERIFY(!flow.value(QStringLiteral("title")).toString().isEmpty());
            QVERIFY(!flow.value(QStringLiteral("destination")).toString().isEmpty());
            QVERIFY(!flow.value(QStringLiteral("control")).toString().isEmpty());
            QVERIFY(!flow.value(QStringLiteral("summary")).toString().isEmpty());
            QVERIFY(flow.contains(QStringLiteral("enabled")));
            const QString category =
                flow.value(QStringLiteral("category")).toString();
            QVERIFY(category == QLatin1String("matrix")
                    || category == QLatin1String("external")
                    || category == QLatin1String("local"));
            const QString destination =
                flow.value(QStringLiteral("destination")).toString();
            QVERIFY2(!destination.contains(QLatin1String("http")),
                     qPrintable(destination));
            QVERIFY2(!destination.contains(QLatin1Char('@')),
                     qPrintable(destination));
        }
    }

    void changingASettingChangesItsConcreteFlowDescription()
    {
        SettingsManager settings;
        PrivacyOverview overview;
        overview.setSettings(&settings);

        const auto row = [&](const QString &id) {
            return overview.flow(id);
        };
        const QString linkBefore =
            row(QStringLiteral("link-previews"))
                .value(QStringLiteral("summary")).toString();
        settings.setAutoLoadLinkPreviews(!settings.autoLoadLinkPreviews());
        QVERIFY(row(QStringLiteral("link-previews"))
                    .value(QStringLiteral("summary")).toString() != linkBefore);
        QVERIFY(row(QStringLiteral("link-previews"))
                    .value(QStringLiteral("enabled")).toBool()
                == settings.autoLoadLinkPreviews());

        settings.setAutoLoadLinkPreviews(true);
        const QString encryptedBefore =
            row(QStringLiteral("link-previews-encrypted"))
                .value(QStringLiteral("summary")).toString();
        settings.setLoadPreviewsInEncryptedRooms(
            !settings.loadPreviewsInEncryptedRooms());
        QVERIFY(row(QStringLiteral("link-previews-encrypted"))
                    .value(QStringLiteral("summary")).toString()
                != encryptedBefore);

        settings.setAutoLoadLinkPreviews(true);
        const QString mediaBefore =
            row(QStringLiteral("link-media"))
                .value(QStringLiteral("summary")).toString();
        settings.setShowLinkMediaInline(!settings.showLinkMediaInline());
        QVERIFY(row(QStringLiteral("link-media"))
                    .value(QStringLiteral("summary")).toString() != mediaBefore);

        settings.setGifPreferredProvider(QStringLiteral("klipy"));
        QVERIFY(row(QStringLiteral("gif-search"))
                    .value(QStringLiteral("destination")).toString()
                    .contains(QLatin1String("KLIPY")));
        settings.setGifPreferredProvider(QStringLiteral("giphy"));
        QVERIFY(row(QStringLiteral("gif-search"))
                    .value(QStringLiteral("destination")).toString()
                    .contains(QLatin1String("GIPHY")));

        const QString receiptBefore =
            row(QStringLiteral("read-receipts"))
                .value(QStringLiteral("summary")).toString();
        settings.setReadReceiptMode(
            settings.readReceiptMode() == 0 ? 1 : 0);
        QVERIFY(row(QStringLiteral("read-receipts"))
                    .value(QStringLiteral("summary")).toString()
                != receiptBefore);

        const QString typingBefore =
            row(QStringLiteral("typing"))
                .value(QStringLiteral("summary")).toString();
        settings.setSendTypingNotifications(
            !settings.sendTypingNotifications());
        QVERIFY(row(QStringLiteral("typing"))
                    .value(QStringLiteral("summary")).toString() != typingBefore);

        const QString presenceBefore =
            row(QStringLiteral("presence"))
                .value(QStringLiteral("summary")).toString();
        settings.setSharePresence(!settings.sharePresence());
        QVERIFY(row(QStringLiteral("presence"))
                    .value(QStringLiteral("summary")).toString()
                != presenceBefore);

        settings.setSharePresence(true);
        const QString gameBefore =
            row(QStringLiteral("game-activity"))
                .value(QStringLiteral("summary")).toString();
        settings.setGameActivityEnabled(!settings.gameActivityEnabled());
        QVERIFY(row(QStringLiteral("game-activity"))
                    .value(QStringLiteral("summary")).toString() != gameBefore);

        settings.setSharePresence(true);
        const QString musicBefore =
            row(QStringLiteral("music-activity"))
                .value(QStringLiteral("summary")).toString();
        settings.setMusicActivityEnabled(!settings.musicActivityEnabled());
        QVERIFY(row(QStringLiteral("music-activity"))
                    .value(QStringLiteral("summary")).toString()
                != musicBefore);

        const QString searchBefore =
            row(QStringLiteral("search-index"))
                .value(QStringLiteral("summary")).toString();
        settings.setBackgroundIndexing(!settings.backgroundIndexing());
        QVERIFY(row(QStringLiteral("search-index"))
                    .value(QStringLiteral("summary")).toString()
                != searchBefore);

        const QString mediaCacheBefore =
            row(QStringLiteral("media-cache"))
                .value(QStringLiteral("summary")).toString();
        settings.setKeepMediaOnDevice(!settings.keepMediaOnDevice());
        QVERIFY(row(QStringLiteral("media-cache"))
                    .value(QStringLiteral("summary")).toString()
                != mediaCacheBefore);
    }

    void theDisplayedPolicyAgreesWithASyntheticNetworkAudit()
    {
        SettingsManager settings;
        PrivacyOverview overview;
        overview.setSettings(&settings);

        for (int mask = 0; mask < 64; ++mask) {
            settings.setAutoLoadLinkPreviews(mask & 1);
            settings.setLoadPreviewsInEncryptedRooms(mask & 2);
            settings.setShowLinkMediaInline(mask & 4);
            settings.setSendTypingNotifications(mask & 8);
            settings.setSharePresence(mask & 16);
            settings.setGameActivityEnabled(mask & 32);
            settings.setMusicActivityEnabled(mask & 32);

            const QSet<QString> shown = passiveIds(overview);
            const QSet<QString> expected = audit(settings);
            QVERIFY2(shown == expected,
                     qPrintable(QStringLiteral("mask %1: shown [%2] audit [%3]")
                                    .arg(mask)
                                    .arg(QStringList(shown.begin(), shown.end())
                                             .join(QLatin1Char(',')))
                                    .arg(QStringList(expected.begin(),
                                                     expected.end())
                                             .join(QLatin1Char(',')))));
        }
    }

    void theGifPickerIsOnlySentWhenTheUserSearches()
    {
        SettingsManager settings;
        PrivacyOverview overview;
        overview.setSettings(&settings);
        const QVariantMap gif = overview.flow(QStringLiteral("gif-search"));
        QVERIFY(gif.value(QStringLiteral("userInitiated")).toBool());
        QVERIFY(!passiveIds(overview).contains(QStringLiteral("gif-search")));
    }

    void storesThatStayLocalAreNeverCountedAsEgress()
    {
        SettingsManager settings;
        settings.setBackgroundIndexing(true);
        settings.setKeepMediaOnDevice(true);
        PrivacyOverview overview;
        overview.setSettings(&settings);
        const QSet<QString> egress = passiveIds(overview);
        QVERIFY(!egress.contains(QStringLiteral("search-index")));
        QVERIFY(!egress.contains(QStringLiteral("media-cache")));
        QCOMPARE(overview.flow(QStringLiteral("search-index"))
                     .value(QStringLiteral("category")).toString(),
                 QStringLiteral("local"));
    }

    void anUnknownFlowIsEmpty()
    {
        SettingsManager settings;
        PrivacyOverview overview;
        overview.setSettings(&settings);
        QVERIFY(overview.flow(QStringLiteral("no-such-flow")).isEmpty());
        QVERIFY(!overview.passiveEgressIds().contains(
            QStringLiteral("no-such-flow")));
    }
};

QTEST_GUILESS_MAIN(PrivacyOverviewTest)
#include "PrivacyOverviewTest.moc"
