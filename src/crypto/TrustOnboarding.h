#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

class CryptoHealthModel;

// Sequences the existing verification and recovery screens around one goal.
// Every claim is read from CryptoHealthModel: a saved step or a finished UI
// flow never promotes this session to verified or its backup to restored.
class TrustOnboarding : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("TrustOnboarding is exposed via app.trustOnboarding")
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(bool started READ started NOTIFY changed)
    Q_PROPERTY(QString step READ step NOTIFY changed)
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(QString nextAction READ nextAction NOTIFY changed)
    Q_PROPERTY(QString remainingText READ remainingText NOTIFY changed)
    Q_PROPERTY(bool sessionVerified READ sessionVerified NOTIFY changed)
    Q_PROPERTY(bool backupUsable READ backupUsable NOTIFY changed)

public:
    using LoadStore = std::function<QVariantMap(const QString &userId)>;
    using SaveStore =
        std::function<void(const QString &userId, const QVariantMap &state)>;

    explicit TrustOnboarding(QObject *parent = nullptr);

    void setHealth(CryptoHealthModel *health);
    void setUserId(const QString &userId);
    void setStore(LoadStore load, SaveStore save);

    bool available() const;
    bool started() const { return m_started; }
    QString step() const;
    QString statusText() const;
    QString nextAction() const;
    QString remainingText() const;
    bool sessionVerified() const;
    bool backupUsable() const;
    QString userId() const { return m_userId; }

    Q_INVOKABLE void begin();
    Q_INVOKABLE void restart();

Q_SIGNALS:
    void changed();

private:
    void load();
    void save() const;
    void recompute();

    LoadStore m_load;
    SaveStore m_save;
    CryptoHealthModel *m_health = nullptr;
    QString m_userId;
    bool m_started = false;
    QVariantMap m_state;
};
