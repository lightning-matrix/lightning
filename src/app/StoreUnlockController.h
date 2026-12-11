#pragma once

#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>

#include <memory>

// One passphrase-vault operation, run off the GUI thread. Errors are short
// categories from the vault layer, never passphrase material.
class StoreUnlockBackend
{
public:
    virtual ~StoreUnlockBackend() = default;

    virtual bool isAvailable() const = 0;
    virtual bool vaultExists() const = 0;
    virtual bool isUnlocked() const = 0;
    virtual bool enroll(const QString &passphrase, QString *error) = 0;
    virtual bool unlock(const QString &passphrase, QString *error) = 0;
    virtual bool changePassphrase(const QString &oldPassphrase,
                                  const QString &newPassphrase,
                                  QString *error) = 0;
    // A discarded attempt must leave no usable secrets behind.
    virtual void lockAndDiscard() = 0;
};

class PassphraseSecretStore;
class PassphraseVaultCodec;

// The real provider: enrollment and unlock go through PassphraseSecretStore,
// a passphrase change rewraps the same secrets and reloads them under the
// new passphrase.
class PassphraseStoreUnlockBackend final : public StoreUnlockBackend
{
public:
    PassphraseStoreUnlockBackend(
        std::unique_ptr<PassphraseSecretStore> store,
        std::unique_ptr<PassphraseVaultCodec> rewrapCodec);

    bool isAvailable() const override;
    bool vaultExists() const override;
    bool isUnlocked() const override;
    bool enroll(const QString &passphrase, QString *error) override;
    bool unlock(const QString &passphrase, QString *error) override;
    bool changePassphrase(const QString &oldPassphrase,
                          const QString &newPassphrase,
                          QString *error) override;
    void lockAndDiscard() override;

private:
    std::unique_ptr<PassphraseSecretStore> m_store;
    std::unique_ptr<PassphraseVaultCodec> m_rewrapCodec;
    mutable QRecursiveMutex m_mutex;
};

class StoreUnlockController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(bool vaultExists READ vaultExists NOTIFY stateChanged)
    Q_PROPERTY(bool unlocked READ unlocked NOTIFY stateChanged)
    Q_PROPERTY(QString mode READ mode NOTIFY stateChanged)
    Q_PROPERTY(QString resultMessage READ resultMessage NOTIFY stateChanged)
    Q_PROPERTY(bool resultOk READ resultOk NOTIFY stateChanged)
    Q_PROPERTY(int minimumLength READ minimumLength CONSTANT)
    Q_PROPERTY(int requiredStrength READ requiredStrength CONSTANT)

public:
    explicit StoreUnlockController(QObject *parent = nullptr);
    ~StoreUnlockController() override;

    void setBackend(std::unique_ptr<StoreUnlockBackend> backend);
    // Binds the controller to one account session; a different account or
    // generation retires any in-flight operation before it can report back.
    void setAccount(const QString &userId, quint64 generation);
    QString accountId() const { return m_accountId; }
    quint64 generation() const { return m_accountGeneration; }

    bool available() const { return m_available; }
    bool busy() const;
    bool vaultExists() const { return m_vaultExists; }
    bool unlocked() const { return m_unlocked; }
    QString mode() const { return m_mode; }
    QString resultMessage() const { return m_resultMessage; }
    bool resultOk() const { return m_resultOk; }
    int minimumLength() const;
    int requiredStrength() const;

    // The current passphrase policy (RoomKeyExportController), by category:
    // empty, mismatch, too_short, too_weak, or empty when acceptable.
    Q_INVOKABLE QString localProblem(const QString &passphrase,
                                     const QString &confirmation) const;
    Q_INVOKABLE bool enroll(const QString &passphrase,
                            const QString &confirmation);
    Q_INVOKABLE bool unlock(const QString &passphrase);
    Q_INVOKABLE bool changePassphrase(const QString &oldPassphrase,
                                      const QString &newPassphrase,
                                      const QString &confirmation);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void clearResult();

    static QString describe(const QString &category, const QString &mode);

Q_SIGNALS:
    void stateChanged();
    void finished(bool ok, const QString &mode);

private:
    struct RetiredOperation {
        quint64 opId = 0;
        std::shared_ptr<StoreUnlockBackend> backend;
    };

    void retireCurrentOperation();
    bool retiredOnCurrentBackend() const;
    void refreshCachedState();
    bool start(const QString &mode, QString oldPassphrase,
               QString newPassphrase);
    void setResult(bool ok, const QString &message);
    void finishOperation(quint64 opId, quint64 epoch,
                         const QString &accountId, const QString &mode,
                         bool ok, const QString &error,
                         const std::shared_ptr<StoreUnlockBackend> &backend);

    std::shared_ptr<StoreUnlockBackend> m_backend;
    QList<RetiredOperation> m_retired;
    QString m_accountId;
    quint64 m_accountGeneration = 0;
    quint64 m_epoch = 0;
    quint64 m_op = 0;
    quint64 m_nextOp = 0;
    bool m_available = false;
    bool m_vaultExists = false;
    bool m_unlocked = false;
    QString m_mode;
    QString m_resultMessage;
    bool m_resultOk = false;
};
