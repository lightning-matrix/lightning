#pragma once

#include <QObject>
#include <QString>

#include <functional>
#include <memory>

// Drives one existing-account store migration to completion asynchronously.
// Completions carry the controller token; a stale token (account switch or
// a newer operation) is dropped instead of reporting into the new account.
class StoreMigrationBackend
{
public:
    using Completion = std::function<void(quint64 token, bool ok, const QString &blocker)>;

    virtual ~StoreMigrationBackend() = default;
    virtual bool isAvailable() const = 0;
    virtual void startMigration(quint64 token, Completion completion) = 0;
    virtual void cancelMigration(quint64 token, Completion completion) = 0;
    virtual void finishCleanup(quint64 token, Completion completion) = 0;
};

// No driver is wired yet: every action refuses with its blocker category
// instead of pretending to move the journal.
class UnavailableStoreMigrationBackend final : public StoreMigrationBackend
{
public:
    bool isAvailable() const override { return false; }
    void startMigration(quint64 token, Completion completion) override
    {
        completion(token, false, QStringLiteral("driver_unavailable"));
    }
    void cancelMigration(quint64 token, Completion completion) override
    {
        completion(token, false, QStringLiteral("driver_unavailable"));
    }
    void finishCleanup(quint64 token, Completion completion) override
    {
        completion(token, false, QStringLiteral("driver_unavailable"));
    }
};

class StoreProtectionController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString phase READ phase NOTIFY stateChanged)
    Q_PROPERTY(QString blocker READ blocker NOTIFY stateChanged)
    Q_PROPERTY(bool canCancel READ canCancel NOTIFY stateChanged)
    Q_PROPERTY(bool canCleanup READ canCleanup NOTIFY stateChanged)
    Q_PROPERTY(bool residualPlaintextCopy READ residualPlaintextCopy NOTIFY stateChanged)
    Q_PROPERTY(QString authoritativeGeneration READ authoritativeGeneration NOTIFY stateChanged)
    Q_PROPERTY(quint64 requiredBytes READ requiredBytes NOTIFY stateChanged)

public:
    explicit StoreProtectionController(QObject *parent = nullptr);
    ~StoreProtectionController() override;

    void setBackend(std::unique_ptr<StoreMigrationBackend> backend);
    // Binds to one account session and its recorded Rust store root. A
    // different account or generation retires any in-flight operation.
    void setAccount(const QString &userId, quint64 generation, const QString &storeRootDir);
    QString accountId() const { return m_accountId; }
    quint64 generation() const { return m_generation; }

    bool available() const;
    bool busy() const { return m_op != 0; }
    QString phase() const { return m_phase; }
    QString blocker() const { return m_blocker; }
    bool canCancel() const;
    bool canCleanup() const;
    bool residualPlaintextCopy() const { return m_residualPlaintextCopy; }
    QString authoritativeGeneration() const { return m_authoritativeGeneration; }
    quint64 requiredBytes() const { return m_requiredBytes; }

    // One in-flight operation: repeated starts return the same token.
    Q_INVOKABLE quint64 startMigration();
    Q_INVOKABLE void cancelMigration();
    Q_INVOKABLE void finishCleanup();
    Q_INVOKABLE void refresh();

signals:
    void stateChanged();

private:
    void readJournal();
    void complete(quint64 token, bool ok, const QString &blocker);

    QString m_accountId;
    quint64 m_generation = 0;
    QString m_storeRootDir;
    std::unique_ptr<StoreMigrationBackend> m_backend;
    quint64 m_nextToken = 0;
    quint64 m_op = 0;
    QString m_phase = QStringLiteral("none");
    QString m_blocker;
    bool m_residualPlaintextCopy = false;
    QString m_authoritativeGeneration;
    quint64 m_requiredBytes = 0;
};
