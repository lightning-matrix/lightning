#include "crypto/CryptoManager.h"

CryptoManager::CryptoManager(QObject *parent)
    : QObject(parent)
{
}

void CryptoManager::setBackendName(const QString &backendName)
{
    if (m_backendName == backendName)
        return;
    m_backendName = backendName;
    Q_EMIT backendChanged();
}

bool CryptoManager::supportsE2ee() const
{
    // The single source of truth for whether the UI may claim E2EE support.
    // False unless the Rust backend is compiled with RUST_SDK_E2EE_WIRED.
#ifdef ENABLE_RUST_SDK_BACKEND
#  ifdef RUST_SDK_E2EE_WIRED
    return m_backendName == QLatin1String("rust");
#  else
    return false;
#  endif
#else
    return false;
#endif
}

bool CryptoManager::supportsEncryptedMedia() const
{
    return supportsE2ee();
}

bool CryptoManager::supportsDeviceVerification() const
{
    return false;
}

QString CryptoManager::backendDescription() const
{
    if (m_backendName == QLatin1String("mock")) {
        return QStringLiteral(
            "Mock backend. Encrypted room UI is simulated only — no real "
            "cryptography is performed. Do not use for real conversations.");
    }
    if (m_backendName == QLatin1String("http")) {
        return QStringLiteral(
            "C++ HTTP backend. Talks plain Matrix Client-Server API. Cannot "
            "encrypt or decrypt room messages; encrypted rooms are read-only "
            "placeholders. Use the Rust SDK backend for E2EE.");
    }
    if (m_backendName == QLatin1String("rust")) {
#ifdef ENABLE_RUST_SDK_BACKEND
#  ifdef RUST_SDK_E2EE_WIRED
        return QStringLiteral(
            "Matrix Rust SDK backend. End-to-end encryption, device "
            "verification, cross-signing, Secure Backup recovery and room-key "
            "import are provided by the official Matrix SDK.");
#  else
        return QStringLiteral(
            "Matrix Rust SDK backend. Login, restore, joined-room sync, and "
            "plain text send are wired through matrix-sdk. E2EE remains "
            "disabled until encrypted read/send are verified.");
#  endif
#else
        return QStringLiteral(
            "Rust SDK backend requested but not compiled in. Configure with "
            "-DENABLE_RUST_SDK_BACKEND=ON.");
#endif
    }
    return QStringLiteral("No backend selected.");
}

QString CryptoManager::statusString() const
{
    if (supportsE2ee())
        return tr("E2EE active (Rust SDK)");
    if (m_backendName == QLatin1String("rust"))
        return tr("Rust backend active (E2EE not yet verified)");
    return tr("E2EE not available on this backend");
}

bool CryptoManager::isDeviceVerified(const QString &, const QString &) const
{
    return false;
}

bool CryptoManager::isRoomEncrypted(const QString &) const
{
    return false;
}

bool CryptoManager::isOwnDeviceHandoffEligible(const QString &deviceId) const
{
    return !deviceId.isEmpty() && m_handoffEligibleDevices.contains(deviceId);
}

bool CryptoManager::noteOwnDeviceTrustListRequest()
{
    if (m_requestInFlight) {
        m_queuedRequest = true;
        return false;
    }
    m_requestInFlight = true;
    m_requestGeneration = m_trustGeneration;
    return true;
}

bool CryptoManager::applyOwnDeviceTrustList(bool ok, const QVariantList &devices)
{
    if (!m_requestInFlight)
        return false;
    const bool current = m_requestGeneration == m_trustGeneration;
    m_requestInFlight = false;
    m_requestGeneration = 0;
    m_handoffEligibleDevices.clear();
    if (current && ok) {
        for (const QVariant &value : devices) {
            const QVariantMap row = value.toMap();
            // A row without SDK crypto identity cannot carry an owner
            // signature, and `verified`/`trusted` are display facts, not
            // owner cross-signing.
            if (!row.value(QStringLiteral("hasCryptoIdentity")).toBool())
                continue;
            if (!row.value(QStringLiteral("crossSigned")).toBool())
                continue;
            const QString deviceId =
                row.value(QStringLiteral("deviceId")).toString();
            if (!deviceId.isEmpty())
                m_handoffEligibleDevices.insert(deviceId);
        }
    }
    if (!m_queuedRequest)
        return false;
    m_queuedRequest = false;
    m_requestInFlight = true;
    m_requestGeneration = m_trustGeneration;
    return true;
}

void CryptoManager::clearOwnDeviceTrust()
{
    ++m_trustGeneration;
    m_handoffEligibleDevices.clear();
}

void CryptoManager::retireOwnDeviceTrust()
{
    ++m_trustGeneration;
    m_handoffEligibleDevices.clear();
    m_requestInFlight = false;
    m_requestGeneration = 0;
    m_queuedRequest = false;
}
