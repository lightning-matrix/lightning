#include "crypto/TrustOnboarding.h"

#include "crypto/CryptoHealthModel.h"
#include "storage/AppDataPaths.h"

#include <QDateTime>
#include <QSettings>

namespace {

QString storeKey(const QString &userId)
{
    const QString slug = matrix::app_data::safeUserSlug(userId.trimmed());
    if (slug.isEmpty())
        return {};
    return QStringLiteral("accounts/") + slug
        + QStringLiteral("/trustOnboarding");
}

}

TrustOnboarding::TrustOnboarding(QObject *parent)
    : QObject(parent)
{
    m_load = [](const QString &userId) {
        const QString key = storeKey(userId);
        return key.isEmpty() ? QVariantMap{}
                             : QSettings().value(key).toMap();
    };
    m_save = [](const QString &userId, const QVariantMap &state) {
        const QString key = storeKey(userId);
        if (key.isEmpty())
            return;
        QSettings settings;
        settings.setValue(key, state);
        settings.sync();
    };
}

void TrustOnboarding::setHealth(CryptoHealthModel *health)
{
    if (m_health == health)
        return;
    if (m_health)
        disconnect(m_health, nullptr, this, nullptr);
    m_health = health;
    if (m_health)
        connect(m_health, &CryptoHealthModel::healthChanged, this,
                &TrustOnboarding::recompute);
    recompute();
}

void TrustOnboarding::setUserId(const QString &userId)
{
    if (m_userId == userId)
        return;
    m_userId = userId;
    load();
}

void TrustOnboarding::setStore(LoadStore load, SaveStore save)
{
    if (load)
        m_load = std::move(load);
    if (save)
        m_save = std::move(save);
    this->load();
}

void TrustOnboarding::load()
{
    m_started = false;
    m_state.clear();
    if (!m_userId.isEmpty() && m_load) {
        m_state = m_load(m_userId);
        m_started = m_state.value(QStringLiteral("started")).toBool();
    }
    recompute();
}

void TrustOnboarding::save() const
{
    if (m_userId.isEmpty() || !m_save)
        return;
    QVariantMap state = m_state;
    state.insert(QStringLiteral("started"), m_started);
    state.insert(QStringLiteral("lastStep"), step());
    state.insert(QStringLiteral("updatedAtMs"),
                 QDateTime::currentMSecsSinceEpoch());
    m_save(m_userId, state);
}

void TrustOnboarding::recompute()
{
    Q_EMIT changed();
}

bool TrustOnboarding::available() const
{
    return m_health && m_health->cryptoSupported() && m_health->cryptoReady();
}

bool TrustOnboarding::sessionVerified() const
{
    return available()
        && m_health->currentDeviceVerified() == CryptoHealthModel::Yes;
}

bool TrustOnboarding::backupUsable() const
{
    return available() && m_health->keyBackupUsable();
}

QString TrustOnboarding::step() const
{
    if (!m_health || !m_health->cryptoSupported())
        return QStringLiteral("unsupported");
    if (!m_health->cryptoReady())
        return QStringLiteral("checking");
    if (sessionVerified() && backupUsable())
        return QStringLiteral("done");
    if (!sessionVerified())
        return QStringLiteral("verify");
    return QStringLiteral("backup");
}

QString TrustOnboarding::nextAction() const
{
    const QString s = step();
    if (s == QLatin1String("verify"))
        return QStringLiteral("verify");
    if (s == QLatin1String("backup"))
        return QStringLiteral("backup");
    return {};
}

QString TrustOnboarding::remainingText() const
{
    const QString s = step();
    if (s == QLatin1String("done"))
        return tr("Setup complete");
    if (s == QLatin1String("verify"))
        return tr("Step 1 of 2");
    if (s == QLatin1String("backup"))
        return tr("Step 2 of 2");
    return {};
}

QString TrustOnboarding::statusText() const
{
    const QString s = step();
    if (s == QLatin1String("unsupported"))
        return tr("This backend does not support end-to-end encryption.");
    if (s == QLatin1String("checking"))
        return tr("Checking this session's encryption state…");
    if (s == QLatin1String("done"))
        return tr("This session is verified and secure backup is ready.");
    if (s == QLatin1String("verify"))
        return tr("This session is not verified. Verify it from another "
                  "signed-in session or with your recovery key.");
    return tr("This session is verified, but secure backup is not ready. "
              "Restore it with your recovery key or create a new one.");
}

void TrustOnboarding::begin()
{
    if (m_started)
        return;
    m_started = true;
    save();
    Q_EMIT changed();
}

void TrustOnboarding::restart()
{
    m_started = false;
    m_state.clear();
    save();
    Q_EMIT changed();
}
