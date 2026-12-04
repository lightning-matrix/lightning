#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

class PresenceManager;
class SettingsManager;

// A scoped, timed stop on activity sharing. Presence, typing, receipts and
// game/music are device settings, so their pause is one device record. A
// custom status is stored per account: a pause started on one account never
// clears or restores another account's status.
class ActivityPause : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("ActivityPause is exposed via app.activityPause")
    Q_PROPERTY(bool active READ active NOTIFY changed)
    Q_PROPERTY(qint64 untilMs READ untilMs NOTIFY changed)
    Q_PROPERTY(QString scopeText READ scopeText NOTIFY changed)
    Q_PROPERTY(QString remainingText READ remainingText NOTIFY changed)
    Q_PROPERTY(QString audienceText READ audienceText CONSTANT)
    Q_PROPERTY(bool pausesPresence READ pausesPresence NOTIFY changed)
    Q_PROPERTY(bool pausesTyping READ pausesTyping NOTIFY changed)
    Q_PROPERTY(bool pausesActivity READ pausesActivity NOTIFY changed)
    Q_PROPERTY(bool pausesReceipts READ pausesReceipts NOTIFY changed)
    Q_PROPERTY(bool pausesStatus READ pausesStatus NOTIFY changed)

public:
    enum Scope {
        Presence = 1,
        Typing = 2,
        Activity = 4,
        Receipts = 8,
        Status = 16,
        All = Presence | Typing | Activity | Receipts | Status,
    };
    Q_ENUM(Scope)

    explicit ActivityPause(QObject *parent = nullptr);

    void setSettings(SettingsManager *settings);
    void setPresence(PresenceManager *presence);

    bool active() const;
    qint64 untilMs() const;
    QString scopeText() const;
    QString remainingText() const;
    QString audienceText() const;
    bool pausesPresence() const { return (m_deviceScopes & Presence) != 0; }
    bool pausesTyping() const { return (m_deviceScopes & Typing) != 0; }
    bool pausesActivity() const { return (m_deviceScopes & Activity) != 0; }
    bool pausesReceipts() const { return (m_deviceScopes & Receipts) != 0; }
    bool pausesStatus() const;
    QStringList scopes() const;

    void setClockForTest(std::function<qint64()> clock)
    { m_clock = std::move(clock); }

    Q_INVOKABLE void pauseFor(int minutes, const QStringList &scopes);
    Q_INVOKABLE void resumeNow();
    Q_INVOKABLE void checkExpiry();

Q_SIGNALS:
    void changed();

private:
    qint64 now() const;
    QString currentUserId() const;
    void load();
    void armTimer();
    void applyDevice();
    void restoreDevice();
    void applyStatus();
    void restoreStatus();
    void clearStatus();
    bool statusBelongsToCurrentAccount() const;

    SettingsManager *m_settings = nullptr;
    PresenceManager *m_presence = nullptr;
    std::function<qint64()> m_clock;
    qint64 m_deviceUntilMs = 0;
    int m_deviceScopes = 0;
    QVariantMap m_deviceBefore;
    qint64 m_statusUntilMs = 0;
    QVariantMap m_statusBefore;
    QString m_statusUserId;
    QTimer m_timer;
};
