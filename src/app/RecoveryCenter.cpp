#include "app/RecoveryCenter.h"

RecoveryCenter::RecoveryCenter(QObject *parent)
    : QObject(parent)
{
}

QVariantMap RecoveryCenter::row(const QString &id, Severity severity,
                                const QString &title, const QString &detail,
                                const QString &scope, const QString &actionId,
                                const QString &actionLabel)
{
    QVariantMap entry;
    entry.insert(QStringLiteral("id"), id);
    entry.insert(QStringLiteral("severity"), static_cast<int>(severity));
    entry.insert(QStringLiteral("title"), title);
    entry.insert(QStringLiteral("detail"), detail);
    entry.insert(QStringLiteral("scope"), scope);
    entry.insert(QStringLiteral("actionId"), actionId);
    entry.insert(QStringLiteral("actionLabel"), actionLabel);
    return entry;
}

QVariantList RecoveryCenter::evaluate(const Inputs &inputs)
{
    QVariantList rows;

    switch (inputs.sync) {
    case SyncHealthy:
        rows.append(row(QStringLiteral("sync"), Healthy,
                        tr("Sync is working"),
                        tr("Messages are up to date."),
                        tr("This account"), {}, {}));
        break;
    case SyncOffline:
        rows.append(row(QStringLiteral("sync"), Warning,
                        tr("Sync is offline"),
                        tr("Lightning will try again when the network is "
                           "back. Retrying is safe and never sends a message "
                           "twice."),
                        tr("This account"), QStringLiteral("retry_sync"),
                        tr("Retry now")));
        break;
    case SyncError:
        rows.append(row(QStringLiteral("sync"), Problem,
                        tr("Sync stopped"),
                        tr("The last sync attempt failed. Retrying is safe "
                           "and will not resend messages already queued."),
                        tr("This account"), QStringLiteral("retry_sync"),
                        tr("Retry now")));
        break;
    case SyncUnknown:
        rows.append(row(QStringLiteral("sync"), Unknown,
                        tr("Sync has not started"),
                        inputs.syncEverSucceeded
                            ? tr("Waiting for the connection to come back.")
                            : tr("Sign in to start syncing."),
                        tr("This account"), {}, {}));
        break;
    }

    if (inputs.cryptoSupported) {
        if (inputs.cryptoError) {
            rows.append(row(QStringLiteral("keys"), Problem,
                            tr("Encryption is not ready"),
                            tr("The encryption client failed to initialise. "
                               "Open security settings to check this "
                               "session."),
                            tr("This account"), QStringLiteral("open_recovery"),
                            tr("Open security settings")));
        } else if (inputs.recoveryRequired) {
            rows.append(row(QStringLiteral("keys"), Warning,
                            tr("Recovery key setup is incomplete"),
                            tr("Set up a recovery key again so this account "
                               "can be restored on a new device."),
                            tr("This account"), QStringLiteral("open_recovery"),
                            tr("Open security settings")));
        } else if (inputs.keyBackupUsable || inputs.recoveryAvailable) {
            rows.append(row(QStringLiteral("keys"), Healthy,
                            tr("Recovery key is working"),
                            tr("New sessions can restore this account's "
                               "history."),
                            tr("This account"), {}, {}));
        } else {
            rows.append(row(QStringLiteral("keys"), Warning,
                            tr("No usable recovery key"),
                            tr("This session can read current messages but "
                               "cannot restore history on a new device."),
                            tr("This account"), QStringLiteral("open_recovery"),
                            tr("Open security settings")));
        }
    }

    if (!inputs.notificationsEnabled) {
        rows.append(row(QStringLiteral("notifications"), Warning,
                        tr("Notifications are turned off"),
                        tr("Lightning will not show desktop notifications "
                           "until you turn them back on."),
                        tr("This device"),
                        QStringLiteral("open_notifications"),
                        tr("Open notification settings")));
    } else if (inputs.notificationPath == NotificationNone) {
        rows.append(row(QStringLiteral("notifications"), Problem,
                        tr("Notifications cannot be delivered"),
                        tr("No desktop notification service is available. "
                           "Run the notification troubleshooter to find out "
                           "why."),
                        tr("This device"),
                        QStringLiteral("open_notifications"),
                        tr("Open notification settings")));
    } else {
        rows.append(row(QStringLiteral("notifications"), Healthy,
                        tr("Notifications can be delivered"),
                        inputs.notificationPath == NotificationTray
                            ? tr("Through the system tray.")
                            : tr("Through the desktop notification service."),
                        tr("This device"), {}, {}));
    }

    if (inputs.failedDownloads > 0) {
        rows.append(row(QStringLiteral("downloads"), Warning,
                        tr("A download did not finish"),
                        tr("Interrupted transfers are listed in Downloads, "
                           "where each one can be retried."),
                        tr("This account"),
                        QStringLiteral("retry_downloads"),
                        tr("Open downloads")));
    }

    return rows;
}

void RecoveryCenter::observe(const QString &id, bool healthy,
                             const QDateTime &now)
{
    Health &health = m_health[id];
    if (healthy) {
        health.lastSuccess = now;
        if (health.failedThisSession) {
            health.failedThisSession = false;
            health.resolved = true;
        }
    } else {
        health.failedThisSession = true;
        health.resolved = false;
    }
}

void RecoveryCenter::refresh()
{
    const Inputs inputs = m_provider ? m_provider() : Inputs{};
    const QDateTime now = m_clock ? m_clock() : QDateTime::currentDateTimeUtc();

    QVariantList rows = evaluate(inputs);
    for (const QVariant &value : rows) {
        QVariantMap entry = value.toMap();
        const int severity = entry.value(QStringLiteral("severity")).toInt();
        if (severity == Unknown)
            continue;
        observe(entry.value(QStringLiteral("id")).toString(),
                severity == Healthy, now);
    }
    for (QVariant &value : rows) {
        QVariantMap entry = value.toMap();
        const Health health = m_health.value(
            entry.value(QStringLiteral("id")).toString());
        entry.insert(QStringLiteral("lastSuccess"), health.lastSuccess);
        entry.insert(QStringLiteral("hasLastSuccess"),
                     health.lastSuccess.isValid());
        entry.insert(QStringLiteral("resolved"), health.resolved);
        value = entry;
    }
    m_items = rows;
    Q_EMIT itemsChanged();
}

int RecoveryCenter::actionableCount() const
{
    int count = 0;
    for (const QVariant &value : m_items) {
        const QVariantMap entry = value.toMap();
        if (!entry.value(QStringLiteral("actionId")).toString().isEmpty()
            && entry.value(QStringLiteral("severity")).toInt() >= Warning) {
            ++count;
        }
    }
    return count;
}

bool RecoveryCenter::hasResolved() const
{
    for (auto it = m_health.constBegin(); it != m_health.constEnd(); ++it) {
        if (it->resolved)
            return true;
    }
    return false;
}

void RecoveryCenter::reset()
{
    m_health.clear();
    m_items.clear();
    Q_EMIT itemsChanged();
}

void RecoveryCenter::perform(const QString &id)
{
    if (id.isEmpty() || !m_action)
        return;
    for (const QVariant &value : m_items) {
        const QVariantMap entry = value.toMap();
        if (entry.value(QStringLiteral("actionId")).toString() == id
            && entry.value(QStringLiteral("severity")).toInt() >= Warning) {
            m_action(id);
            return;
        }
    }
}
