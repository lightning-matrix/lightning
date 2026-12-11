#include "storage/PassphraseSecretStore.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLatin1String>
#include <QLoggingCategory>
#include <QSet>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix_rust.h"
#endif

Q_LOGGING_CATEGORY(lcPassphraseSecret, "matrix.secret.passphrase")

namespace {

bool allowedSecretName(const QString &key)
{
    static const QSet<QString> names = {
        QStringLiteral("stateStoreKey"),
        QStringLiteral("eventCacheStoreKey"),
        QStringLiteral("cryptoStoreKey"),
        QStringLiteral("mediaStoreKey"),
        QStringLiteral("searchStoreKey"),
        QStringLiteral("accessToken"),
        QStringLiteral("refreshToken"),
        QStringLiteral("oauthClientId"),
        QStringLiteral("networkRoutePassword"),
    };
    return names.contains(key);
}

void scrub(QString &text)
{
    if (text.isEmpty())
        return;
    text.fill(QChar('\0'));
    text.clear();
}

void scrubSecrets(QHash<QString, QString> &secrets)
{
    for (auto it = secrets.begin(); it != secrets.end(); ++it)
        it.value().fill(QChar('\0'));
    secrets.clear();
}

#ifdef ENABLE_RUST_SDK_BACKEND

void scrub(QByteArray &bytes)
{
    if (bytes.isEmpty())
        return;
    bytes.fill('\0');
    bytes.clear();
}

QString takeRustString(char *raw)
{
    if (!raw)
        return {};
    const QString value = QString::fromUtf8(raw);
    mx_rust_free_cstring(raw);
    return value;
}

class RustPassphraseVaultCodec final : public PassphraseVaultCodec
{
public:
    bool isAvailable() const override { return true; }

    bool read(const QString &path, const QString &passphrase,
              const Account &account, QHash<QString, QString> *out,
              QString *error) override
    {
        const QByteArray pathBytes = path.toUtf8();
        const QByteArray passBytes = passphrase.toUtf8();
        const QByteArray record = account.recordId.toUtf8();
        const QByteArray homeserver = account.homeserver.toUtf8();
        const QByteArray user = account.userId.toUtf8();
        const QByteArray device = account.deviceId.toUtf8();
        const QByteArray provider = account.providerIdentity.toUtf8();
        const QString reply = takeRustString(mx_rust_passphrase_vault_open(
            pathBytes.constData(), passBytes.constData(), record.constData(),
            homeserver.constData(), user.constData(), device.constData(),
            provider.constData()));
        return parseReply(reply, out, error);
    }

    bool write(const QString &path, const QString &passphrase,
               const Account &account, const QHash<QString, QString> &secrets,
               QString *error) override
    {
        QJsonObject entries;
        for (auto it = secrets.constBegin(); it != secrets.constEnd(); ++it)
            entries.insert(it.key(), it.value());
        QByteArray payload = QJsonDocument(entries).toJson(QJsonDocument::Compact);

        const QByteArray pathBytes = path.toUtf8();
        const QByteArray passBytes = passphrase.toUtf8();
        const QByteArray record = account.recordId.toUtf8();
        const QByteArray homeserver = account.homeserver.toUtf8();
        const QByteArray user = account.userId.toUtf8();
        const QByteArray device = account.deviceId.toUtf8();
        const QByteArray provider = account.providerIdentity.toUtf8();
        const QString reply = takeRustString(mx_rust_passphrase_vault_write(
            pathBytes.constData(), passBytes.constData(), record.constData(),
            homeserver.constData(), user.constData(), device.constData(),
            provider.constData(), payload.constData()));
        scrub(payload);
        QHash<QString, QString> ignored;
        return parseReply(reply, &ignored, error);
    }

    QString kind() const override
    {
        return QString::fromLatin1(kPassphraseVaultBackendKind);
    }

private:
    static bool parseReply(const QString &reply, QHash<QString, QString> *out,
                           QString *error)
    {
        if (reply.isEmpty()) {
            if (error)
                *error = QStringLiteral("the passphrase vault returned no answer");
            return false;
        }
        if (reply.startsWith(QLatin1String("error: "))) {
            if (error)
                *error = reply.mid(7);
            return false;
        }
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(reply.toUtf8(), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            if (error)
                *error = QStringLiteral("the passphrase vault returned an unreadable answer");
            return false;
        }
        const QJsonObject object = document.object();
        if (!object.value(QLatin1String("ok")).toBool()) {
            if (error)
                *error = object.value(QLatin1String("error")).toString(
                    QStringLiteral("the passphrase vault refused the operation"));
            return false;
        }
        if (!out)
            return true;
        out->clear();
        const QJsonObject secrets = object.value(QLatin1String("secrets")).toObject();
        for (auto it = secrets.constBegin(); it != secrets.constEnd(); ++it) {
            if (it.value().isString())
                out->insert(it.key(), it.value().toString());
        }
        return true;
    }
};

#endif

}

std::unique_ptr<PassphraseVaultCodec> createPassphraseVaultCodec()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    return std::make_unique<RustPassphraseVaultCodec>();
#else
    return nullptr;
#endif
}

PassphraseSecretStore::PassphraseSecretStore(QString vaultPath,
                                             PassphraseVaultCodec::Account account,
                                             CodecFactory codecFactory, QObject *parent)
    : SecretStore(parent)
    , m_path(std::move(vaultPath))
    , m_account(std::move(account))
    , m_codec(codecFactory ? codecFactory() : createPassphraseVaultCodec())
{
    if (!m_codec || !m_account.isBound() || m_path.isEmpty()) {
        m_state = State::Unavailable;
        fail(QStringLiteral("the passphrase vault is not available in this build or account"));
    } else {
        m_state = State::Locked;
    }
}

PassphraseSecretStore::~PassphraseSecretStore()
{
    eraseSecrets();
}

bool PassphraseSecretStore::usable() const
{
    return m_state != State::Unavailable && m_codec && m_codec->isAvailable()
           && m_account.isBound() && !m_path.isEmpty();
}

bool PassphraseSecretStore::boundTo(const QString &userId) const
{
    const QString trimmed = userId.trimmed();
    return !trimmed.isEmpty()
           && (trimmed == m_account.providerIdentity || trimmed == m_account.userId);
}

bool PassphraseSecretStore::isAvailable() const
{
    return m_codec && m_codec->isAvailable() && m_state != State::Unavailable;
}

QString PassphraseSecretStore::backendName() const
{
    return QStringLiteral("passphrase vault (age)");
}

QString PassphraseSecretStore::backendKind() const
{
    return QString::fromLatin1(kPassphraseVaultBackendKind);
}

QString PassphraseSecretStore::backendKindFor(const QString &userId) const
{
    return boundTo(userId) ? backendKind() : QString();
}

bool PassphraseSecretStore::enroll(const QString &passphrase)
{
    if (!usable()) {
        fail(QStringLiteral("the passphrase vault is not available"));
        return false;
    }
    if (QFile::exists(m_path)) {
        fail(QStringLiteral("a passphrase vault already exists for this account"));
        return false;
    }
    if (passphrase.isEmpty()) {
        fail(QStringLiteral("the passphrase is empty"));
        return false;
    }
    m_passphrase = passphrase;
    m_state = State::Unlocked;
    m_secrets.clear();
    if (!persist(m_secrets)) {
        m_state = State::Locked;
        eraseSecrets();
        return false;
    }
    qCInfo(lcPassphraseSecret) << "created the passphrase vault";
    return true;
}

bool PassphraseSecretStore::unlock(const QString &passphrase)
{
    if (m_state == State::Unlocked)
        return true;
    if (!usable()) {
        fail(QStringLiteral("the passphrase vault is not available"));
        return false;
    }
    if (passphrase.isEmpty()) {
        fail(QStringLiteral("the passphrase is empty"));
        return false;
    }
    if (!QFile::exists(m_path)) {
        m_state = State::Locked;
        m_lastReadFailed = true;
        fail(QStringLiteral("no passphrase vault exists for this account"));
        return false;
    }

    QHash<QString, QString> loaded;
    QString error;
    if (!m_codec->read(m_path, passphrase, m_account, &loaded, &error)) {
        m_state = State::Locked;
        m_lastReadFailed = true;
        fail(error);
        return false;
    }
    eraseSecrets();
    m_secrets = loaded;
    scrubSecrets(loaded);
    m_passphrase = passphrase;
    m_state = State::Unlocked;
    m_lastReadFailed = false;
    m_lastError.clear();
    qCInfo(lcPassphraseSecret) << "unlocked the passphrase vault";
    return true;
}

bool PassphraseSecretStore::lock()
{
    if (m_state != State::Unlocked) {
        fail(QStringLiteral("the passphrase vault is already locked"));
        return false;
    }
    eraseSecrets();
    m_state = State::Locked;
    m_lastReadFailed = true;
    m_lastError.clear();
    return true;
}

bool PassphraseSecretStore::persist(const QHash<QString, QString> &candidate)
{
    if (!usable() || m_state != State::Unlocked) {
        fail(QStringLiteral("the passphrase vault is locked"));
        return false;
    }
    QString error;
    if (!m_codec->write(m_path, m_passphrase, m_account, candidate, &error)) {
        fail(error);
        return false;
    }
    QHash<QString, QString> verified;
    if (!m_codec->read(m_path, m_passphrase, m_account, &verified, &error)) {
        fail(error);
        return false;
    }
    if (verified != candidate) {
        fail(QStringLiteral("the passphrase vault did not confirm the write"));
        return false;
    }
    m_secrets = candidate;
    m_lastReadFailed = false;
    m_lastError.clear();
    return true;
}

bool PassphraseSecretStore::storeSecret(const QString &userId, const QString &key,
                                        const QString &value)
{
    if (!boundTo(userId)) {
        fail(QStringLiteral("the passphrase vault belongs to another account"));
        return false;
    }
    if (m_state != State::Unlocked) {
        fail(QStringLiteral("the passphrase vault is locked"));
        return false;
    }
    if (!allowedSecretName(key)) {
        fail(QStringLiteral("the passphrase vault has no slot for this secret"));
        return false;
    }
    QHash<QString, QString> candidate = m_secrets;
    if (value.isEmpty())
        candidate.remove(key);
    else
        candidate.insert(key, value);
    return persist(candidate);
}

QString PassphraseSecretStore::readSecret(const QString &userId,
                                          const QString &key) const
{
    m_lastReadFailed = false;
    if (!boundTo(userId)) {
        m_lastReadFailed = true;
        fail(QStringLiteral("the passphrase vault belongs to another account"));
        return {};
    }
    if (m_state != State::Unlocked) {
        m_lastReadFailed = true;
        fail(QStringLiteral("the passphrase vault is locked"));
        return {};
    }
    if (!allowedSecretName(key)) {
        m_lastReadFailed = true;
        fail(QStringLiteral("the passphrase vault has no slot for this secret"));
        return {};
    }
    m_lastError.clear();
    return m_secrets.value(key);
}

bool PassphraseSecretStore::deleteSecret(const QString &userId, const QString &key)
{
    if (!boundTo(userId)) {
        fail(QStringLiteral("the passphrase vault belongs to another account"));
        return false;
    }
    if (m_state != State::Unlocked) {
        fail(QStringLiteral("the passphrase vault is locked"));
        return false;
    }
    if (!allowedSecretName(key)) {
        fail(QStringLiteral("the passphrase vault has no slot for this secret"));
        return false;
    }
    if (!m_secrets.contains(key)) {
        fail(QStringLiteral("no secret was stored under that name"));
        return false;
    }
    QHash<QString, QString> candidate = m_secrets;
    candidate.remove(key);
    return persist(candidate);
}

bool PassphraseSecretStore::clearAccountSecrets(const QString &userId)
{
    if (!boundTo(userId)) {
        fail(QStringLiteral("the passphrase vault belongs to another account"));
        return false;
    }
    if (!QFile::exists(m_path) && m_codec && m_codec->isAvailable()
        && (m_state == State::Locked || m_state == State::Unlocked)) {
        eraseSecrets();
        m_state = State::Locked;
        m_lastReadFailed = false;
        m_lastError.clear();
        return true;
    }
    if (m_state != State::Unlocked) {
        fail(QStringLiteral("the passphrase vault is locked; nothing was removed"));
        return false;
    }
    if (!QFile::remove(m_path)) {
        fail(QStringLiteral("the passphrase vault could not be removed"));
        return false;
    }
    eraseSecrets();
    m_state = State::Locked;
    m_lastReadFailed = false;
    m_lastError.clear();
    return true;
}

void PassphraseSecretStore::eraseSecrets()
{
    scrubSecrets(m_secrets);
    scrub(m_passphrase);
}
