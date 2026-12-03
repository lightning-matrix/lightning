#include "presence/ActivityPause.h"

#include "app/SettingsManager.h"
#include "presence/PresenceManager.h"
#include "storage/AppDataPaths.h"

#include <QDateTime>
#include <QSettings>

namespace {

constexpr auto kDeviceKey = "activityPause/device";

QStringList canonicalScopes()
{
    return { QStringLiteral("presence"), QStringLiteral("typing"),
             QStringLiteral("activity"), QStringLiteral("receipts"),
             QStringLiteral("status") };
}

int scopeBit(const QString &id)
{
    if (id == QLatin1String("presence"))
        return ActivityPause::Presence;
    if (id == QLatin1String("typing"))
        return ActivityPause::Typing;
    if (id == QLatin1String("activity"))
        return ActivityPause::Activity;
    if (id == QLatin1String("receipts"))
        return ActivityPause::Receipts;
    if (id == QLatin1String("status"))
        return ActivityPause::Status;
    return 0;
}

QString accountStatusKey(const QString &userId)
{
    const QString slug = matrix::app_data::safeUserSlug(userId.trimmed());
    if (slug.isEmpty())
        return {};
    return QStringLiteral("accounts/") + slug
        + QStringLiteral("/activityPause");
}

}

ActivityPause::ActivityPause(QObject *parent)
    : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &ActivityPause::checkExpiry);
    m_clock = [] { return QDateTime::currentMSecsSinceEpoch(); };
}

void ActivityPause::setSettings(SettingsManager *settings)
{
    if (m_settings == settings)
        return;
    if (m_settings)
        disconnect(m_settings, nullptr, this, nullptr);
    m_settings = settings;
    if (m_settings) {
        connect(m_settings, &SettingsManager::sessionChanged, this,
                &ActivityPause::load);
    }
    load();
}

void ActivityPause::setPresence(PresenceManager *presence)
{
    if (m_presence == presence)
        return;
    m_presence = presence;
    // A status scope restored before the presence manager existed has to
    // reach it now.
    load();
}

qint64 ActivityPause::now() const
{
    return m_clock ? m_clock() : QDateTime::currentMSecsSinceEpoch();
}

QString ActivityPause::currentUserId() const
{
    return m_settings ? m_settings->userId() : QString();
}

bool ActivityPause::statusBelongsToCurrentAccount() const
{
    return m_statusUntilMs > 0 && !m_statusUserId.isEmpty()
        && m_statusUserId == currentUserId();
}

void ActivityPause::load()
{
    m_deviceUntilMs = 0;
    m_deviceScopes = 0;
    m_deviceBefore.clear();
    m_statusUntilMs = 0;
    m_statusBefore.clear();
    m_statusUserId.clear();
    if (!m_settings) {
        Q_EMIT changed();
        return;
    }

    QSettings store;
    const QVariantMap device = store.value(QLatin1String(kDeviceKey)).toMap();
    const qint64 deviceUntil =
        device.value(QStringLiteral("untilMs")).toLongLong();
    if (deviceUntil > 0) {
        m_deviceUntilMs = deviceUntil;
        for (const QString &id :
             device.value(QStringLiteral("scopes")).toStringList()) {
            if (id != QLatin1String("status"))
                m_deviceScopes |= scopeBit(id);
        }
        m_deviceBefore = device.value(QStringLiteral("before")).toMap();
        if (now() < deviceUntil)
            applyDevice();
        else
            restoreDevice();
    }

    const QString uid = currentUserId();
    const QString statusKey = accountStatusKey(uid);
    if (!statusKey.isEmpty()) {
        const QVariantMap status =
            store.value(statusKey).toMap();
        const qint64 statusUntil =
            status.value(QStringLiteral("untilMs")).toLongLong();
        if (statusUntil > 0) {
            m_statusUntilMs = statusUntil;
            m_statusBefore = status.value(QStringLiteral("statusBefore")).toMap();
            m_statusUserId = uid;
            if (now() < statusUntil)
                applyStatus();
            else if (m_presence)
                restoreStatus();
            // Without a presence manager the record is kept for setPresence().
        }
    }

    armTimer();
    Q_EMIT changed();
}

void ActivityPause::armTimer()
{
    qint64 next = 0;
    if (m_deviceUntilMs > now())
        next = m_deviceUntilMs;
    if (statusBelongsToCurrentAccount() && m_statusUntilMs > now()
        && (next == 0 || m_statusUntilMs < next))
        next = m_statusUntilMs;
    if (next <= 0) {
        m_timer.stop();
        return;
    }
    m_timer.start(static_cast<int>(qMin<qint64>(next - now(),
                                               60 * 60 * 1000)));
}

bool ActivityPause::active() const
{
    if (m_deviceUntilMs > now() && m_deviceScopes != 0)
        return true;
    return statusBelongsToCurrentAccount() && m_statusUntilMs > now();
}

qint64 ActivityPause::untilMs() const
{
    qint64 next = 0;
    if (m_deviceUntilMs > now() && m_deviceScopes != 0)
        next = m_deviceUntilMs;
    if (statusBelongsToCurrentAccount() && m_statusUntilMs > now()
        && (next == 0 || m_statusUntilMs < next))
        next = m_statusUntilMs;
    return next;
}

void ActivityPause::applyDevice()
{
    if (!m_settings)
        return;
    if (m_deviceScopes & Presence)
        m_settings->setSharePresence(false);
    if (m_deviceScopes & Typing)
        m_settings->setSendTypingNotifications(false);
    if (m_deviceScopes & Activity) {
        m_settings->setGameActivityEnabled(false);
        m_settings->setMusicActivityEnabled(false);
    }
    if (m_deviceScopes & Receipts)
        m_settings->setReadReceiptMode(1);
}

void ActivityPause::restoreDevice()
{
    if (!m_settings) {
        m_deviceUntilMs = 0;
        m_deviceScopes = 0;
        m_deviceBefore.clear();
        QSettings().remove(QLatin1String(kDeviceKey));
        return;
    }
    if ((m_deviceScopes & Presence) && !m_settings->sharePresence())
        m_settings->setSharePresence(
            m_deviceBefore.value(QStringLiteral("presence")).toBool());
    if ((m_deviceScopes & Typing) && !m_settings->sendTypingNotifications())
        m_settings->setSendTypingNotifications(
            m_deviceBefore.value(QStringLiteral("typing")).toBool());
    if ((m_deviceScopes & Activity) && !m_settings->gameActivityEnabled())
        m_settings->setGameActivityEnabled(
            m_deviceBefore.value(QStringLiteral("game")).toBool());
    if ((m_deviceScopes & Activity) && !m_settings->musicActivityEnabled())
        m_settings->setMusicActivityEnabled(
            m_deviceBefore.value(QStringLiteral("music")).toBool());
    if ((m_deviceScopes & Receipts) && m_settings->readReceiptMode() == 1)
        m_settings->setReadReceiptMode(
            m_deviceBefore.value(QStringLiteral("receipts")).toInt());
    m_deviceUntilMs = 0;
    m_deviceScopes = 0;
    m_deviceBefore.clear();
    QSettings store;
    store.remove(QLatin1String(kDeviceKey));
}

void ActivityPause::applyStatus()
{
    if (m_presence && statusBelongsToCurrentAccount())
        m_presence->clearOwnStatus();
}

void ActivityPause::clearStatus()
{
    if (!m_statusUserId.isEmpty()) {
        const QString key = accountStatusKey(m_statusUserId);
        if (!key.isEmpty()) {
            QSettings store;
            store.remove(key);
        }
    }
    m_statusUntilMs = 0;
    m_statusBefore.clear();
    m_statusUserId.clear();
}

void ActivityPause::restoreStatus()
{
    if (!m_presence || !statusBelongsToCurrentAccount())
        return;
    if (m_presence->ownStatusText().isEmpty()
        && m_presence->ownStatusEmoji().isEmpty()) {
        if (!m_statusBefore.isEmpty()) {
            m_presence->setOwnStatus(
                m_statusBefore.value(QStringLiteral("emoji")).toString(),
                m_statusBefore.value(QStringLiteral("text")).toString(),
                m_statusBefore.value(QStringLiteral("expiresAtMs")).toLongLong());
        }
    }
    clearStatus();
}

void ActivityPause::pauseFor(int minutes, const QStringList &scopes)
{
    if (!m_settings)
        return;
    if (m_deviceUntilMs > 0)
        restoreDevice();
    if (statusBelongsToCurrentAccount() && m_statusUntilMs > 0)
        restoreStatus();

    const QString uid = currentUserId();
    const int bounded = qBound(1, minutes, 24 * 60);
    const qint64 until = now() + static_cast<qint64>(bounded) * 60 * 1000;

    int deviceScopes = 0;
    QStringList deviceIds;
    for (const QString &id : canonicalScopes()) {
        if (id == QLatin1String("status") || !scopes.contains(id))
            continue;
        deviceScopes |= scopeBit(id);
        deviceIds.append(id);
    }
    if (deviceScopes != 0) {
        m_deviceScopes = deviceScopes;
        m_deviceUntilMs = until;
        m_deviceBefore = QVariantMap{
            { QStringLiteral("presence"), m_settings->sharePresence() },
            { QStringLiteral("typing"), m_settings->sendTypingNotifications() },
            { QStringLiteral("game"), m_settings->gameActivityEnabled() },
            { QStringLiteral("music"), m_settings->musicActivityEnabled() },
            { QStringLiteral("receipts"), m_settings->readReceiptMode() },
        };
        QSettings store;
        store.setValue(QLatin1String(kDeviceKey), QVariantMap{
            { QStringLiteral("untilMs"), m_deviceUntilMs },
            { QStringLiteral("scopes"), deviceIds },
            { QStringLiteral("before"), m_deviceBefore },
        });
        applyDevice();
    }

    if (scopes.contains(QStringLiteral("status")) && m_presence && !uid.isEmpty()) {
        const QString emoji = m_presence->ownStatusEmoji();
        QString text = m_presence->ownStatusText();
        if (!emoji.isEmpty() && text.startsWith(emoji))
            text = text.mid(emoji.size()).trimmed();
        QVariantMap before;
        if (!emoji.isEmpty() || !text.isEmpty()) {
            before = QVariantMap{
                { QStringLiteral("emoji"), emoji },
                { QStringLiteral("text"), text },
                { QStringLiteral("expiresAtMs"),
                  m_presence->ownStatusExpiresAtMs() },
            };
        }
        const QString key = accountStatusKey(uid);
        if (!key.isEmpty()) {
            m_statusUserId = uid;
            m_statusUntilMs = until;
            m_statusBefore = before;
            QSettings store;
            store.setValue(key, QVariantMap{
                { QStringLiteral("untilMs"), until },
                { QStringLiteral("statusBefore"), before },
            });
            applyStatus();
        }
    }

    armTimer();
    Q_EMIT changed();
}

void ActivityPause::resumeNow()
{
    if (m_deviceUntilMs > 0)
        restoreDevice();
    if (statusBelongsToCurrentAccount() && m_statusUntilMs > 0)
        restoreStatus();
    armTimer();
    Q_EMIT changed();
}

void ActivityPause::checkExpiry()
{
    bool touched = false;
    if (m_deviceUntilMs > 0 && now() >= m_deviceUntilMs) {
        restoreDevice();
        touched = true;
    }
    if (statusBelongsToCurrentAccount() && m_statusUntilMs > 0
        && now() >= m_statusUntilMs) {
        if (m_presence) {
            restoreStatus();
            touched = true;
        }
        // Otherwise keep the record until setPresence() can restore it.
    }
    armTimer();
    if (touched)
        Q_EMIT changed();
}

QStringList ActivityPause::scopes() const
{
    QStringList out;
    if (m_deviceScopes & Presence)
        out.append(QStringLiteral("presence"));
    if (m_deviceScopes & Typing)
        out.append(QStringLiteral("typing"));
    if (m_deviceScopes & Activity)
        out.append(QStringLiteral("activity"));
    if (m_deviceScopes & Receipts)
        out.append(QStringLiteral("receipts"));
    if (pausesStatus())
        out.append(QStringLiteral("status"));
    return out;
}

bool ActivityPause::pausesStatus() const
{
    return statusBelongsToCurrentAccount() && m_statusUntilMs > now();
}

QString ActivityPause::scopeText() const
{
    QStringList labels;
    if (m_deviceScopes & Presence)
        labels.append(tr("online status"));
    if (m_deviceScopes & Typing)
        labels.append(tr("typing notices"));
    if (m_deviceScopes & Activity)
        labels.append(tr("game and music activity"));
    if (m_deviceScopes & Receipts)
        labels.append(tr("public read receipts"));
    if (pausesStatus())
        labels.append(tr("this account's status message"));
    if (labels.isEmpty())
        return tr("Nothing is paused.");
    return tr("Paused: %1.").arg(labels.join(QStringLiteral(", ")));
}

QString ActivityPause::remainingText() const
{
    const qint64 until = untilMs();
    if (until <= 0)
        return {};
    const qint64 minutes = qMax<qint64>(1, (until - now() + 59999) / 60000);
    return tr("Resumes automatically in %n minute(s).", nullptr,
              static_cast<int>(minutes));
}

QString ActivityPause::audienceText() const
{
    return tr("Matrix presence is account-wide and cannot be limited to one "
              "room. Presence, typing, receipts and game/music are device "
              "settings and are paused for this device. A custom status is "
              "paused only for the account it was started on. Anyone who can "
              "see your presence may read it; private read receipts still "
              "reach your own devices and the homeserver.");
}
