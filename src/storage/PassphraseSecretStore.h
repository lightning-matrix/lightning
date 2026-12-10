#pragma once

#include "storage/SecretStore.h"

#include <QHash>
#include <QString>

#include <functional>
#include <memory>

// The reviewed age vault codec, kept behind one narrow seam so the provider's
// state machine is testable without the Rust backend. Never implement the
// envelope here.
class PassphraseVaultCodec
{
public:
    struct Account {
        QString recordId;
        QString homeserver;
        QString userId;
        QString deviceId;
        QString providerIdentity;

        bool isBound() const
        {
            return !recordId.trimmed().isEmpty() && !homeserver.trimmed().isEmpty()
                   && !userId.trimmed().isEmpty() && !deviceId.trimmed().isEmpty()
                   && !providerIdentity.trimmed().isEmpty();
        }
    };

    virtual ~PassphraseVaultCodec() = default;

    virtual bool isAvailable() const = 0;

    // Replaces `out` only with a fully authenticated document bound to
    // `account`; a wrong passphrase or substituted account/provider leaves it
    // untouched and returns false with a category in `error`.
    virtual bool read(const QString &path, const QString &passphrase,
                      const Account &account, QHash<QString, QString> *out,
                      QString *error) = 0;

    // Atomically replaces the vault file. The caller re-reads to confirm.
    virtual bool write(const QString &path, const QString &passphrase,
                       const Account &account,
                       const QHash<QString, QString> &secrets, QString *error) = 0;

    virtual QString kind() const = 0;
};

std::unique_ptr<PassphraseVaultCodec> createPassphraseVaultCodec();

// A keyringless account's secrets in one passphrase-encrypted age document.
// It starts locked: a miss before unlock is never absence, and no write, clear
// or plaintext fallback happens until the vault is unlocked.
class PassphraseSecretStore final : public SecretStore
{
    Q_OBJECT
public:
    enum class State { Locked, Unlocked, Unavailable };

    using CodecFactory = std::function<std::unique_ptr<PassphraseVaultCodec>()>;

    explicit PassphraseSecretStore(QString vaultPath,
                                   PassphraseVaultCodec::Account account,
                                   CodecFactory codecFactory = {},
                                   QObject *parent = nullptr);
    ~PassphraseSecretStore() override;

    PassphraseVaultCodec::Account account() const { return m_account; }
    QString vaultPath() const { return m_path; }

    // Creates a new empty vault and leaves it unlocked. An existing file is
    // never overwritten.
    bool enroll(const QString &passphrase);
    bool unlock(const QString &passphrase);

    // Clears the in-memory passphrase and secrets. The caller may call this
    // only after every store owner has closed; this class cannot see owners.
    bool lock();
    bool isLocked() const { return m_state == State::Locked; }

    bool isSecure() const override { return true; }
    bool isAvailable() const override;
    QString backendName() const override;
    QString backendKind() const override;
    QString backendKindFor(const QString &userId) const override;

    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override;
    QString readSecret(const QString &userId, const QString &key) const override;
    bool deleteSecret(const QString &userId, const QString &key) override;
    bool clearAccountSecrets(const QString &userId) override;

    QString lastError() const override { return m_lastError; }
    bool lastReadFailed() const override { return m_lastReadFailed; }
    bool unlockedForWriting() override { return m_state == State::Unlocked; }
    bool missesAreInconclusive() const override { return m_state != State::Unlocked; }

private:
    bool usable() const;
    bool boundTo(const QString &userId) const;
    bool persist(const QHash<QString, QString> &candidate);
    void eraseSecrets();
    void fail(const QString &error) const { m_lastError = error; }

    const QString m_path;
    PassphraseVaultCodec::Account m_account;
    std::unique_ptr<PassphraseVaultCodec> m_codec;
    State m_state = State::Unavailable;
    QString m_passphrase;
    QHash<QString, QString> m_secrets;
    mutable bool m_lastReadFailed = false;
    mutable QString m_lastError;
};
