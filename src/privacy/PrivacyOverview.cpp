#include "privacy/PrivacyOverview.h"

#include "app/SettingsManager.h"

PrivacyOverview::PrivacyOverview(QObject *parent)
    : QObject(parent)
{
}

void PrivacyOverview::setSettings(SettingsManager *settings)
{
    if (m_settings == settings)
        return;
    if (m_settings)
        disconnect(m_settings, nullptr, this, nullptr);
    m_settings = settings;
    if (m_settings) {
        const auto touch = [this] { Q_EMIT changed(); };
        connect(m_settings, &SettingsManager::autoLoadLinkPreviewsChanged,
                this, touch);
        connect(m_settings, &SettingsManager::loadPreviewsInEncryptedRoomsChanged,
                this, touch);
        connect(m_settings, &SettingsManager::showLinkMediaInlineChanged,
                this, touch);
        connect(m_settings, &SettingsManager::gifPreferredProviderChanged,
                this, touch);
        connect(m_settings, &SettingsManager::readReceiptModeChanged, this,
                touch);
        connect(m_settings, &SettingsManager::sendTypingNotificationsChanged,
                this, touch);
        connect(m_settings, &SettingsManager::sharePresenceChanged, this,
                touch);
        connect(m_settings, &SettingsManager::gameActivityChanged, this,
                touch);
        connect(m_settings, &SettingsManager::musicActivityChanged, this,
                touch);
        connect(m_settings, &SettingsManager::keepMediaOnDeviceChanged, this,
                touch);
        connect(m_settings, &SettingsManager::backgroundIndexingChanged, this,
                touch);
    }
    Q_EMIT changed();
}

QVariantList PrivacyOverview::flows() const
{
    if (!m_settings)
        return {};

    const bool previews = m_settings->autoLoadLinkPreviews();
    const QString provider = m_settings->gifPreferredProvider();
    const bool privateReceipts = m_settings->readReceiptMode() != 0;
    const bool presence = m_settings->sharePresence();

    QVariantList out;
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("link-previews") },
        { QStringLiteral("title"), tr("Link previews") },
        { QStringLiteral("destination"), tr("The linked website") },
        { QStringLiteral("category"), QStringLiteral("external") },
        { QStringLiteral("control"), tr("Automatically load previews in unencrypted rooms") },
        { QStringLiteral("enabled"), previews },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), previews
              ? tr("When a message contains a link, this device asks the "
                   "linked site for a title and a preview image.")
              : tr("Links are not fetched. This device shows the address "
                   "until you open the link yourself.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("link-previews-encrypted") },
        { QStringLiteral("title"), tr("Link previews in encrypted rooms") },
        { QStringLiteral("destination"), tr("The linked website") },
        { QStringLiteral("category"), QStringLiteral("external") },
        { QStringLiteral("control"), tr("Load previews in encrypted rooms") },
        { QStringLiteral("enabled"), previews && m_settings->loadPreviewsInEncryptedRooms() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), previews && m_settings->loadPreviewsInEncryptedRooms()
              ? tr("Links in encrypted rooms are fetched too. The message "
                   "stays encrypted on the Matrix side, but the linked site "
                   "learns that a preview was requested.")
              : tr("Links in encrypted rooms are not fetched; no request "
                   "reaches the linked site.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("link-media") },
        { QStringLiteral("title"), tr("Media embedded in links") },
        { QStringLiteral("destination"), tr("The linked website") },
        { QStringLiteral("category"), QStringLiteral("external") },
        { QStringLiteral("control"), tr("Show images and videos from links inline") },
        { QStringLiteral("enabled"), previews && m_settings->showLinkMediaInline() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), previews && m_settings->showLinkMediaInline()
              ? tr("Images and videos embedded in a link are loaded from the "
                   "linked site when they are shown.")
              : tr("Embedded link media is not loaded from the linked site.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("gif-search") },
        { QStringLiteral("title"), tr("GIF search") },
        { QStringLiteral("destination"), provider == QLatin1String("klipy")
              ? QStringLiteral("KLIPY (klipy.com)")
              : QStringLiteral("GIPHY (giphy.com)") },
        { QStringLiteral("category"), QStringLiteral("external") },
        { QStringLiteral("control"), tr("Preferred GIF provider") },
        { QStringLiteral("enabled"), true },
        { QStringLiteral("userInitiated"), true },
        { QStringLiteral("summary"), tr("Only the words you type in the GIF "
              "picker are sent to %1. Your Matrix id, rooms and messages are "
              "not sent.").arg(provider == QLatin1String("klipy")
                                   ? QStringLiteral("KLIPY")
                                   : QStringLiteral("GIPHY")) },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("read-receipts") },
        { QStringLiteral("title"), tr("Read receipts") },
        { QStringLiteral("destination"), tr("Your Matrix homeserver") },
        { QStringLiteral("category"), QStringLiteral("matrix") },
        { QStringLiteral("control"), tr("Read receipts") },
        { QStringLiteral("enabled"), true },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), privateReceipts
              ? tr("Read receipts go to your Matrix homeserver for your own "
                   "devices only. Other members do not see them, but the "
                   "server still receives the receipt.")
              : tr("Read receipts go to your Matrix homeserver and are shared "
                   "with the room, so other members can see that you read a "
                   "message.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("typing") },
        { QStringLiteral("title"), tr("Typing notices") },
        { QStringLiteral("destination"), tr("Your Matrix homeserver") },
        { QStringLiteral("category"), QStringLiteral("matrix") },
        { QStringLiteral("control"), tr("Let others see when I am typing") },
        { QStringLiteral("enabled"), m_settings->sendTypingNotifications() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), m_settings->sendTypingNotifications()
              ? tr("Typing notices go to your Matrix homeserver and are "
                   "shared with the room you are typing in.")
              : tr("No typing notices are sent.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("presence") },
        { QStringLiteral("title"), tr("Online status") },
        { QStringLiteral("destination"), tr("Your Matrix homeserver") },
        { QStringLiteral("category"), QStringLiteral("matrix") },
        { QStringLiteral("control"), tr("Share my online status") },
        { QStringLiteral("enabled"), presence },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), presence
              ? tr("Your online status is published account-wide to your "
                   "Matrix homeserver. Rooms cannot be excluded; anyone who "
                   "can see your presence may read it.")
              : tr("No presence is published; other users see you as offline.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("game-activity") },
        { QStringLiteral("title"), tr("Game activity") },
        { QStringLiteral("destination"), tr("Your Matrix homeserver") },
        { QStringLiteral("category"), QStringLiteral("matrix") },
        { QStringLiteral("control"), tr("Share the game I am playing") },
        { QStringLiteral("enabled"), presence && m_settings->gameActivityEnabled() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), presence && m_settings->gameActivityEnabled()
              ? tr("The name of the game you are playing is published in your "
                   "Matrix presence status. It is account-wide, not limited "
                   "to a room.")
              : tr("Game activity is not detected or published.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("music-activity") },
        { QStringLiteral("title"), tr("Music activity") },
        { QStringLiteral("destination"), tr("Your Matrix homeserver") },
        { QStringLiteral("category"), QStringLiteral("matrix") },
        { QStringLiteral("control"), tr("Share what I am listening to") },
        { QStringLiteral("enabled"), presence && m_settings->musicActivityEnabled() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), presence && m_settings->musicActivityEnabled()
              ? tr("The track you are listening to is published in your "
                   "Matrix presence status. It is account-wide, not limited "
                   "to a room.")
              : tr("Music activity is not detected or published.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("search-index") },
        { QStringLiteral("title"), tr("Message search index") },
        { QStringLiteral("destination"), tr("This device only") },
        { QStringLiteral("category"), QStringLiteral("local") },
        { QStringLiteral("control"), tr("Index older messages in the background") },
        { QStringLiteral("enabled"), m_settings->backgroundIndexing() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), m_settings->backgroundIndexing()
              ? tr("The search index stays in this account's local store on "
                   "this device. It is never uploaded.")
              : tr("No search index is built in the background. Message text "
                   "stays only where it already is.") },
    });
    out.append(QVariantMap{
        { QStringLiteral("id"), QStringLiteral("media-cache") },
        { QStringLiteral("title"), tr("Downloaded media") },
        { QStringLiteral("destination"), tr("This device only") },
        { QStringLiteral("category"), QStringLiteral("local") },
        { QStringLiteral("control"), tr("Keep downloaded media on this device") },
        { QStringLiteral("enabled"), m_settings->keepMediaOnDevice() },
        { QStringLiteral("userInitiated"), false },
        { QStringLiteral("summary"), m_settings->keepMediaOnDevice()
              ? tr("Downloaded media stays in this device's cache. It is not "
                   "uploaded anywhere.")
              : tr("Downloaded media is removed after viewing and is not kept "
                   "on this device.") },
    });
    return out;
}

QVariantMap PrivacyOverview::flow(const QString &id) const
{
    const QVariantList all = flows();
    for (const QVariant &entry : all) {
        const QVariantMap map = entry.toMap();
        if (map.value(QStringLiteral("id")).toString() == id)
            return map;
    }
    return {};
}

QStringList PrivacyOverview::passiveEgressIds() const
{
    QStringList out;
    const QVariantList all = flows();
    for (const QVariant &entry : all) {
        const QVariantMap map = entry.toMap();
        if (!map.value(QStringLiteral("enabled")).toBool())
            continue;
        if (map.value(QStringLiteral("userInitiated")).toBool())
            continue;
        if (map.value(QStringLiteral("category")).toString()
            == QLatin1String("local"))
            continue;
        out.append(map.value(QStringLiteral("id")).toString());
    }
    return out;
}
