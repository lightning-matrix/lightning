#pragma once

#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantList>

class CryptoManager : public QObject
{
    Q_OBJECT

    // Which backend is currently in use ("mock" / "http" / "rust").
    Q_PROPERTY(QString backendName READ backendName NOTIFY backendChanged)

    Q_PROPERTY(QString backendDescription READ backendDescription NOTIFY backendChanged)

    Q_PROPERTY(bool supportsE2ee READ supportsE2ee NOTIFY backendChanged)

    Q_PROPERTY(bool supportsEncryptedMedia READ supportsEncryptedMedia NOTIFY backendChanged)
    Q_PROPERTY(bool supportsDeviceVerification READ supportsDeviceVerification NOTIFY backendChanged)

    Q_PROPERTY(QString statusString READ statusString NOTIFY backendChanged)

public:
    explicit CryptoManager(QObject *parent = nullptr);

    void setBackendName(const QString &backendName);

    QString backendName() const { return m_backendName; }
    bool supportsE2ee() const;
    bool supportsEncryptedMedia() const;
    bool supportsDeviceVerification() const;
    QString backendDescription() const;
    QString statusString() const;

    // Currently always false. For UX badges only; QML must never gate crypto
    // decisions on these.
    Q_INVOKABLE bool isDeviceVerified(const QString &userId, const QString &deviceId) const;
    Q_INVOKABLE bool isRoomEncrypted(const QString &roomId) const;

    // Own-device handoff trust. True only for a device the account owner
    // cross-signed in the latest successful SDK device list of the current
    // account generation. Never derived from isDeviceVerified or the display
    // `trusted` flag; Rust rechecks before each control message.
    Q_INVOKABLE bool isOwnDeviceHandoffEligible(const QString &deviceId) const;

    // Arms the cache for the next SDK device-list answer. Returns false when a
    // retired answer is still outstanding: the request is queued and issued
    // only after that answer drains, so it can never settle the replacement.
    bool noteOwnDeviceTrustListRequest();
    // Settles the one outstanding request. Returns true when a queued request
    // is now current and must be sent.
    bool applyOwnDeviceTrustList(bool ok, const QVariantList &devices);
    // Identity or device change: drop trust but keep the outstanding request,
    // so its late answer is drained and cannot settle a replacement.
    void clearOwnDeviceTrust();
    // Account retirement: drop trust and the outstanding request; the bridge
    // lifecycle rejects any late answer from the old session.
    void retireOwnDeviceTrust();

Q_SIGNALS:
    void backendChanged();

private:
    QString m_backendName;
    QSet<QString> m_handoffEligibleDevices;
    quint64 m_trustGeneration = 1;
    quint64 m_requestGeneration = 0;
    bool m_requestInFlight = false;
    bool m_queuedRequest = false;
};
