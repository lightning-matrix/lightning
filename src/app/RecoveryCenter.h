#pragma once

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

// One place for the failures a user can actually act on: sync, encryption
// recovery and notification delivery. Each source contributes a row with its
// scope, the last time it was observed healthy, the one action that helps and
// whether a failure seen this session has since cleared.
class RecoveryCenter : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList items READ items NOTIFY itemsChanged)
    Q_PROPERTY(int actionableCount READ actionableCount NOTIFY itemsChanged)
    Q_PROPERTY(bool allHealthy READ allHealthy NOTIFY itemsChanged)
    Q_PROPERTY(bool hasResolved READ hasResolved NOTIFY itemsChanged)

public:
    enum SyncState { SyncUnknown = 0, SyncHealthy, SyncOffline, SyncError };
    Q_ENUM(SyncState)

    enum NotificationPath { NotificationNone = 0, NotificationDesktop,
                            NotificationTray };
    Q_ENUM(NotificationPath)

    enum Severity { Unknown = 0, Healthy, Warning, Problem };
    Q_ENUM(Severity)

    struct Inputs {
        SyncState sync = SyncUnknown;
        bool syncEverSucceeded = false;
        bool cryptoSupported = false;
        bool cryptoObserved = false;
        bool cryptoError = false;
        bool recoveryRequired = false;
        bool keyBackupUsable = false;
        bool recoveryAvailable = false;
        NotificationPath notificationPath = NotificationNone;
        bool notificationsEnabled = true;
        int failedDownloads = 0;
    };

    using InputsProvider = std::function<Inputs()>;

    explicit RecoveryCenter(QObject *parent = nullptr);

    void setInputsProvider(InputsProvider provider)
    { m_provider = std::move(provider); }
    // Runs a row's recovery action; empty ids are ignored.
    void setActionHandler(std::function<void(const QString &)> handler)
    { m_action = std::move(handler); }
    void setClockForTest(std::function<QDateTime()> clock)
    { m_clock = std::move(clock); }

    QVariantList items() const { return m_items; }
    int actionableCount() const;
    bool allHealthy() const;
    bool hasResolved() const;

    Q_INVOKABLE void refresh();
    Q_INVOKABLE void perform(const QString &id);
    // The active account changed: no row or last-success time carries over.
    Q_INVOKABLE void reset();

    static QVariantList evaluate(const Inputs &inputs);

Q_SIGNALS:
    void itemsChanged();

private:
    struct Health {
        bool failedThisSession = false;
        bool healthy = false;
        QDateTime lastSuccess;
        bool resolved = false;
    };

    void observe(const QString &id, bool healthy, const QDateTime &now);
    static QVariantMap row(const QString &id, Severity severity,
                           const QString &title, const QString &detail,
                           const QString &scope, const QString &actionId,
                           const QString &actionLabel);

    InputsProvider m_provider;
    std::function<void(const QString &)> m_action;
    std::function<QDateTime()> m_clock;
    QVariantList m_items;
    QHash<QString, Health> m_health;
};
