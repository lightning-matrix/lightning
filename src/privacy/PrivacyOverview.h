#pragma once

#include <QObject>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

class SettingsManager;

// What this client sends off the device, who receives it and which setting
// changes it. Destination names are fixed service categories: never a room
// id, a user id or a URL the user supplied.
class PrivacyOverview : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("PrivacyOverview is exposed via app.privacyOverview")
    Q_PROPERTY(QVariantList flows READ flows NOTIFY changed)

public:
    explicit PrivacyOverview(QObject *parent = nullptr);

    void setSettings(SettingsManager *settings);

    QVariantList flows() const;
    Q_INVOKABLE QVariantMap flow(const QString &id) const;

    // Flows that leave the device without a fresh user action. Read receipts
    // and presence are included; the GIF picker is not, because it only runs
    // when the user searches.
    Q_INVOKABLE QStringList passiveEgressIds() const;

Q_SIGNALS:
    void changed();

private:
    SettingsManager *m_settings = nullptr;
};
