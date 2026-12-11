#include "app/StoreUnlockController.h"

#include "app/RoomKeyExportController.h"
#include "storage/PassphraseSecretStore.h"
#include "storage/SecretProviderMigration.h"

#include <QCoreApplication>
#include <QFile>
#include <QLoggingCategory>
#include <QPointer>
#include <QThreadPool>

#include <utility>

// Categories and outcomes only; never a passphrase or a vault path.
Q_LOGGING_CATEGORY(lcStoreUnlock, "lightning.storage.unlock")

namespace {

void scrub(QString &text)
{
    if (text.isEmpty())
        return;
    text.fill(QChar('\0'));
    text.clear();
}

bool failed(PassphraseSecretStore *store, QString *error)
{
    if (error)
        *error = store ? store->lastError()
                       : QStringLiteral("the passphrase vault is not available");
    return false;
}

} // namespace

PassphraseStoreUnlockBackend::PassphraseStoreUnlockBackend(
    std::unique_ptr<PassphraseSecretStore> store,
    std::unique_ptr<PassphraseVaultCodec> rewrapCodec)
    : m_store(std::move(store))
    , m_rewrapCodec(std::move(rewrapCodec))
{
}

bool PassphraseStoreUnlockBackend::isAvailable() const
{
    const QMutexLocker locker(&m_mutex);
    return m_store && m_store->isAvailable() && m_rewrapCodec;
}

bool PassphraseStoreUnlockBackend::vaultExists() const
{
    const QMutexLocker locker(&m_mutex);
    return m_store && QFile::exists(m_store->vaultPath());
}

bool PassphraseStoreUnlockBackend::isUnlocked() const
{
    const QMutexLocker locker(&m_mutex);
    return m_store && !m_store->isLocked() && m_store->isAvailable();
}

bool PassphraseStoreUnlockBackend::enroll(const QString &passphrase,
                                          QString *error)
{
    const QMutexLocker locker(&m_mutex);
    if (!isAvailable() || !m_store->enroll(passphrase))
        return failed(m_store.get(), error);
    return true;
}

bool PassphraseStoreUnlockBackend::unlock(const QString &passphrase,
                                          QString *error)
{
    const QMutexLocker locker(&m_mutex);
    if (!isAvailable() || !m_store->unlock(passphrase))
        return failed(m_store.get(), error);
    return true;
}

bool PassphraseStoreUnlockBackend::changePassphrase(
    const QString &oldPassphrase, const QString &newPassphrase, QString *error)
{
    const QMutexLocker locker(&m_mutex);
    if (!isAvailable()) {
        if (error)
            *error = QStringLiteral("the passphrase vault is not available");
        return false;
    }
    const bool wasUnlocked = !m_store->isLocked();
    const SecretMigrationResult result = SecretProviderMigration::rewrapPassphrase(
        m_rewrapCodec.get(), m_store->vaultPath(), oldPassphrase, newPassphrase,
        m_store->account());
    if (result.outcome != SecretMigrationOutcome::Complete) {
        if (error)
            *error = result.error;
        return false;
    }
    if (wasUnlocked) {
        // The in-memory copy still holds the old passphrase; reload under the
        // new one so later writes keep using it.
        m_store->lock();
        if (!m_store->unlock(newPassphrase))
            return failed(m_store.get(), error);
    }
    return true;
}

void PassphraseStoreUnlockBackend::lockAndDiscard()
{
    const QMutexLocker locker(&m_mutex);
    if (m_store && !m_store->isLocked())
        m_store->lock();
}

StoreUnlockController::StoreUnlockController(QObject *parent)
    : QObject(parent)
{
}

StoreUnlockController::~StoreUnlockController()
{
    // In-flight workers hold only a QPointer and the backend; the pool may
    // outlive this controller, so retire the epoch first.
    ++m_epoch;
    m_op = 0;
}

bool StoreUnlockController::busy() const
{
    return m_op != 0 || retiredOnCurrentBackend();
}

void StoreUnlockController::retireCurrentOperation()
{
    if (m_op != 0)
        m_retired.append({m_op, m_backend});
}

bool StoreUnlockController::retiredOnCurrentBackend() const
{
    for (const RetiredOperation &retired : m_retired) {
        if (retired.backend == m_backend)
            return true;
    }
    return false;
}

void StoreUnlockController::setBackend(
    std::unique_ptr<StoreUnlockBackend> backend)
{
    retireCurrentOperation();
    ++m_epoch;
    m_op = 0;
    m_backend = std::shared_ptr<StoreUnlockBackend>(std::move(backend));
    m_resultMessage.clear();
    m_resultOk = false;
    refreshCachedState();
    Q_EMIT stateChanged();
}

void StoreUnlockController::setAccount(const QString &userId,
                                       quint64 generation)
{
    if (m_accountId == userId && m_accountGeneration == generation)
        return;
    retireCurrentOperation();
    ++m_epoch;
    m_op = 0;
    m_accountId = userId;
    m_accountGeneration = generation;
    m_mode.clear();
    m_resultMessage.clear();
    m_resultOk = false;
    refreshCachedState();
    Q_EMIT stateChanged();
}

int StoreUnlockController::minimumLength() const
{
    return RoomKeyExportController::kMinimumLength;
}

int StoreUnlockController::requiredStrength() const
{
    return RoomKeyExportController::kRequiredStrength;
}

QString StoreUnlockController::localProblem(const QString &passphrase,
                                            const QString &confirmation) const
{
    return RoomKeyExportController::localProblem(passphrase, confirmation);
}

void StoreUnlockController::refreshCachedState()
{
    m_available = m_backend && m_backend->isAvailable();
    m_vaultExists = m_backend && m_backend->vaultExists();
    m_unlocked = m_backend && m_backend->isUnlocked();
}

bool StoreUnlockController::enroll(const QString &passphrase,
                                   const QString &confirmation)
{
    const QString problem = localProblem(passphrase, confirmation);
    if (!problem.isEmpty()) {
        setResult(false, describe(problem, QStringLiteral("enroll")));
        return false;
    }
    return start(QStringLiteral("enroll"), QString(), passphrase);
}

bool StoreUnlockController::unlock(const QString &passphrase)
{
    if (passphrase.isEmpty()) {
        setResult(false, describe(QStringLiteral("empty"),
                                  QStringLiteral("unlock")));
        return false;
    }
    return start(QStringLiteral("unlock"), QString(), passphrase);
}

bool StoreUnlockController::changePassphrase(const QString &oldPassphrase,
                                             const QString &newPassphrase,
                                             const QString &confirmation)
{
    if (oldPassphrase.isEmpty()) {
        setResult(false, describe(QStringLiteral("empty"),
                                  QStringLiteral("change")));
        return false;
    }
    const QString problem = localProblem(newPassphrase, confirmation);
    if (!problem.isEmpty()) {
        setResult(false, describe(problem, QStringLiteral("change")));
        return false;
    }
    return start(QStringLiteral("change"), oldPassphrase, newPassphrase);
}

bool StoreUnlockController::start(const QString &mode, QString oldPassphrase,
                                  QString newPassphrase)
{
    if (busy())
        return false;
    if (!available()) {
        setResult(false, describe(QStringLiteral("unavailable"), mode));
        return false;
    }
    if (m_accountId.trimmed().isEmpty()) {
        setResult(false, describe(QStringLiteral("no_account"), mode));
        return false;
    }

    const quint64 opId = ++m_nextOp;
    m_op = opId;
    m_mode = mode;
    m_resultMessage.clear();
    m_resultOk = false;
    const quint64 epoch = m_epoch;
    const QString accountId = m_accountId;
    const std::shared_ptr<StoreUnlockBackend> backend = m_backend;
    QPointer<StoreUnlockController> self(this);
    Q_EMIT stateChanged();

    QThreadPool::globalInstance()->start(
        [self, backend, opId, epoch, accountId, mode,
         oldPassphrase = std::move(oldPassphrase),
         newPassphrase = std::move(newPassphrase)]() mutable {
            QString error;
            bool ok = false;
            if (mode == QLatin1String("enroll"))
                ok = backend->enroll(newPassphrase, &error);
            else if (mode == QLatin1String("unlock"))
                ok = backend->unlock(newPassphrase, &error);
            else
                ok = backend->changePassphrase(oldPassphrase, newPassphrase,
                                               &error);
            scrub(oldPassphrase);
            scrub(newPassphrase);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, backend, opId, epoch, accountId, mode, ok,
                 error = std::move(error)]() mutable {
                    if (!self)
                        return;
                    self->finishOperation(opId, epoch, accountId, mode,
                                          ok, error, backend);
                    scrub(error);
                },
                Qt::QueuedConnection);
        });
    return true;
}

void StoreUnlockController::finishOperation(
    quint64 opId, quint64 epoch, const QString &accountId,
    const QString &mode, bool ok, const QString &error,
    const std::shared_ptr<StoreUnlockBackend> &backend)
{
    if (opId == 0 || opId != m_op || epoch != m_epoch
        || accountId != m_accountId) {
        bool retiredHere = false;
        for (int i = m_retired.size() - 1; i >= 0; --i) {
            if (m_retired.at(i).opId == opId) {
                retiredHere = retiredHere
                              || m_retired.at(i).backend == m_backend;
                m_retired.removeAt(i);
            }
        }
        if (backend)
            backend->lockAndDiscard();
        const bool stillCurrent = accountId == m_accountId
                                  && backend == m_backend;
        if (stillCurrent)
            refreshCachedState();
        if (stillCurrent || retiredHere)
            Q_EMIT stateChanged();
        return;
    }
    m_op = 0;
    m_mode.clear();
    refreshCachedState();
    setResult(ok, describe(ok ? QString()
                              : (error.isEmpty()
                                     ? QStringLiteral("failed")
                                     : error),
                           mode));
    qCInfo(lcStoreUnlock) << "operation finished mode=" << mode
                          << "ok=" << ok;
    Q_EMIT finished(ok, mode);
}

void StoreUnlockController::cancel()
{
    if (m_op == 0)
        return;
    const QString mode = m_mode;
    retireCurrentOperation();
    ++m_epoch;
    m_op = 0;
    m_mode.clear();
    setResult(false, describe(QStringLiteral("cancelled"), mode));
    qCInfo(lcStoreUnlock) << "operation cancelled mode=" << mode;
}

void StoreUnlockController::clearResult()
{
    if (m_resultMessage.isEmpty() && !m_resultOk)
        return;
    m_resultMessage.clear();
    m_resultOk = false;
    Q_EMIT stateChanged();
}

void StoreUnlockController::setResult(bool ok, const QString &message)
{
    m_resultOk = ok;
    m_resultMessage = message;
    Q_EMIT stateChanged();
}

QString StoreUnlockController::describe(const QString &category,
                                        const QString &mode)
{
    if (category.isEmpty()) {
        if (mode == QLatin1String("enroll"))
            return tr("A passphrase vault was created for this account.");
        if (mode == QLatin1String("change"))
            return tr("The passphrase was changed. The new one is required "
                      "from the next start.");
        return tr("The passphrase vault is unlocked.");
    }
    if (category == QLatin1String("empty"))
        return tr("Enter the passphrase.");
    if (category == QLatin1String("mismatch"))
        return tr("The passphrases do not match.");
    if (category == QLatin1String("too_short"))
        return tr("Use at least %1 characters.")
            .arg(RoomKeyExportController::kMinimumLength);
    if (category == QLatin1String("too_weak"))
        return tr("This passphrase is too weak. Use at least 12 characters, "
                  "or 10 that mix upper and lower case, digits or symbols.");
    if (category == QLatin1String("cancelled")) {
        if (mode == QLatin1String("enroll"))
            return tr("Cancelled. If a vault was created by this attempt, "
                      "unlock it with the passphrase you entered.");
        if (mode == QLatin1String("change"))
            return tr("Cancelled. If the change had already finished, use "
                      "the new passphrase.");
        return tr("Cancelled. Any finished attempt is discarded and the "
                  "vault is locked again.");
    }
    if (category == QLatin1String("unavailable"))
        return tr("Passphrase storage is not available in this build. Your "
                  "system credential store remains unchanged.");
    if (category == QLatin1String("no_account"))
        return tr("Sign in before using a passphrase for local storage.");
    if (category == QLatin1String("vault exists")
        || category.contains(QStringLiteral("already exists")))
        return tr("This account already has a passphrase vault. Unlock it, "
                  "or change its passphrase instead.");
    if (category == QLatin1String("wrong-passphrase")
        || category.contains(QStringLiteral("incorrect"))
        || category.contains(QStringLiteral("could not be opened"))
        || category.contains(QStringLiteral("no vault"))
        || category.contains(QStringLiteral("does not"))
        || category.contains(QStringLiteral("invalid")))
        return tr("That passphrase does not open this account's vault. "
                  "Nothing was changed; try again.");
    if (category.contains(QStringLiteral("locked")))
        return tr("The vault is locked. Unlock it with its passphrase first.");
    return tr("The passphrase operation failed. Nothing was changed; you "
              "can try again.");
}
