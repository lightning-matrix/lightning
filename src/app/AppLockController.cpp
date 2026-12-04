#include "app/AppLockController.h"

#include "app/SettingsManager.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QEvent>
#include <QKeySequence>
#include <QPointer>
#include <QShortcutEvent>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <cstdint>
#include <utility>

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/rand.h>

namespace {

constexpr int kResetPollMs = 250;
constexpr int kSaltBytes = 32;
constexpr int kHashBytes = 32;
constexpr quint64 kScryptMaxMem = 256ull * 1024 * 1024;

bool constantTimeEquals(const QByteArray &a, const QByteArray &b)
{
    if (a.size() != b.size())
        return false;
    return CRYPTO_memcmp(a.constData(), b.constData(),
                         static_cast<size_t>(a.size())) == 0;
}

QByteArray decodeStrictBase64(const QString &text)
{
    const QByteArray encoded = text.toLatin1();
    if (encoded.isEmpty())
        return {};
    const QByteArray decoded = QByteArray::fromBase64(encoded);
    if (decoded.isEmpty() || decoded.toBase64() != encoded)
        return {};
    return decoded;
}

} // namespace

AppLockController::AppLockController(SettingsManager *settings, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
    , m_timeoutMinutes(normalizedTimeout(
          settings ? settings->appLockTimeoutMinutes() : kDefaultTimeoutMinutes))
    , m_lockWhenHidden(settings ? settings->appLockWhenHidden() : true)
    , m_clearClipboard(settings ? settings->appLockClearClipboard() : true)
    , m_failedAttempts(settings ? settings->appLockFailures() : 0)
    , m_pendingCleanup(settings ? settings->appLockPendingCleanup()
                                : QStringList{})
{
    m_pendingCleanup.removeAll(QString());
    for (int i = int(m_pendingCleanup.size()) - 1; i > 0; --i) {
        if (m_pendingCleanup.indexOf(m_pendingCleanup.at(i)) != i)
            m_pendingCleanup.removeAt(i);
    }
    m_idleTimer.setSingleShot(true);
    m_idleTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_idleTimer, &QTimer::timeout, this, [this] {
        if (enabled())
            lockNow(QStringLiteral("idle"));
    });
    m_retryTimer.setInterval(1000);
    m_retryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_retryTimer, &QTimer::timeout, this, [this] {
        if (!throttled()) {
            m_retryTimer.stop();
            setLastError(QString());
        }
        Q_EMIT retryAfterSecondsChanged();
    });
    m_resetTimer.setInterval(kResetPollMs);
    m_resetTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_resetTimer, &QTimer::timeout, this,
            &AppLockController::advanceReset);

    if (auto *app = QCoreApplication::instance()) {
        app->installEventFilter(this);
        m_filterInstalled = true;
    }
    m_locked = enabled();
    if (m_locked) {
        qInfo("app lock: locked reason=startup");
        startRetryTimer();
    } else {
        startIdleTimer();
    }
}

AppLockController::~AppLockController()
{
    if (m_filterInstalled) {
        if (auto *app = QCoreApplication::instance())
            app->removeEventFilter(this);
    }
}

bool AppLockController::enabled() const
{
    return m_settings && !m_settings->appLockVerifier().isEmpty();
}

QStringList AppLockController::timeoutChoices()
{
    return { QStringLiteral("0"), QStringLiteral("1"), QStringLiteral("5"),
             QStringLiteral("15"), QStringLiteral("30"), QStringLiteral("60") };
}

int AppLockController::normalizedTimeout(int minutes)
{
    switch (minutes) {
    case 0: case 1: case 5: case 15: case 30: case 60:
        return minutes;
    default:
        return kDefaultTimeoutMinutes;
    }
}

qint64 AppLockController::retryDelayMsForFailures(int failures)
{
    if (failures <= kUnthrottledFailures)
        return 0;
    const int doublings = qMin(failures - kUnthrottledFailures - 1, 10);
    return qMin<qint64>(kThrottleCapMs,
                        kThrottleBaseMs * (qint64(1) << doublings));
}

QString AppLockController::operationName(Operation op)
{
    switch (op) {
    case Operation::Unlock:  return QStringLiteral("unlock");
    case Operation::Enable:  return QStringLiteral("enable");
    case Operation::Change:  return QStringLiteral("change");
    case Operation::Disable: return QStringLiteral("disable");
    }
    return {};
}

QString AppLockController::normalized(const QString &passcode) const
{
    return passcode.normalized(QString::NormalizationForm_C);
}

QString AppLockController::passcodeProblem(const QString &passcode) const
{
    const QString text = normalized(passcode);
    if (text.size() < kMinPasscodeLength)
        return tr("Use at least %1 characters.").arg(kMinPasscodeLength);
    if (text.size() > kMaxPasscodeLength)
        return tr("Use at most %1 characters.").arg(kMaxPasscodeLength);
    return {};
}

AppLockController::ParsedVerifier
AppLockController::parseVerifier(const QString &verifier)
{
    ParsedVerifier out;
    const QStringList parts = verifier.split(QLatin1Char('$'));
    if (parts.size() != 7 || parts.at(0) != QLatin1String("scrypt")
        || parts.at(1) != QLatin1String("1"))
        return out;
    bool ok = false;
    const int logN = parts.at(2).toInt(&ok);
    if (!ok || logN < kMinLogN || logN > kMaxLogN)
        return out;
    const int r = parts.at(3).toInt(&ok);
    if (!ok || r <= 0 || r > 64)
        return out;
    const int p = parts.at(4).toInt(&ok);
    if (!ok || p <= 0 || p > 64)
        return out;
    const QByteArray salt = decodeStrictBase64(parts.at(5));
    const QByteArray hash = decodeStrictBase64(parts.at(6));
    if (salt.size() != kSaltBytes || hash.size() != kHashBytes)
        return out;
    out.valid = true;
    out.logN = logN;
    out.r = r;
    out.p = p;
    out.salt = salt;
    out.hash = hash;
    return out;
}

QString AppLockController::makeVerifier(int logN, int r, int p,
                                        const QByteArray &salt,
                                        const QByteArray &hash)
{
    return QStringLiteral("scrypt$1$%1$%2$%3$%4$%5")
        .arg(logN)
        .arg(r)
        .arg(p)
        .arg(QString::fromLatin1(salt.toBase64()),
             QString::fromLatin1(hash.toBase64()));
}

QByteArray AppLockController::scrypt(const QByteArray &passcode,
                                     const QByteArray &salt, int logN,
                                     int r, int p)
{
    EVP_KDF *kdf = EVP_KDF_fetch(nullptr, "SCRYPT", nullptr);
    if (!kdf)
        return {};
    EVP_KDF_CTX *ctx = EVP_KDF_CTX_new(kdf);
    EVP_KDF_free(kdf);
    if (!ctx)
        return {};

    uint64_t n = uint64_t(1) << logN;
    uint64_t r64 = uint64_t(r);
    uint64_t p64 = uint64_t(p);
    uint64_t maxmem = kScryptMaxMem;
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(
            OSSL_KDF_PARAM_PASSWORD,
            const_cast<char *>(passcode.constData()),
            static_cast<size_t>(passcode.size())),
        OSSL_PARAM_construct_octet_string(
            OSSL_KDF_PARAM_SALT, const_cast<char *>(salt.constData()),
            static_cast<size_t>(salt.size())),
        OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_N, &n),
        OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_R, &r64),
        OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_P, &p64),
        OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_MAXMEM, &maxmem),
        OSSL_PARAM_construct_end(),
    };

    QByteArray derived(kHashBytes, Qt::Uninitialized);
    const int rc = EVP_KDF_derive(
        ctx, reinterpret_cast<unsigned char *>(derived.data()),
        static_cast<size_t>(derived.size()), params);
    EVP_KDF_CTX_free(ctx);
    if (rc <= 0)
        return {};
    return derived;
}

qint64 AppLockController::nowMs() const
{
    return m_testNowMs > 0 ? m_testNowMs
                           : QDateTime::currentMSecsSinceEpoch();
}

bool AppLockController::throttled() const
{
    return m_settings && m_settings->appLockRetryAfterMs() > nowMs();
}

int AppLockController::retryAfterSeconds() const
{
    if (!m_settings)
        return 0;
    const qint64 remaining = m_settings->appLockRetryAfterMs() - nowMs();
    return remaining <= 0 ? 0 : int((remaining + 999) / 1000);
}

void AppLockController::setLastError(const QString &error)
{
    if (m_lastError == error)
        return;
    m_lastError = error;
    Q_EMIT stateChanged();
}

void AppLockController::recordFailure()
{
    ++m_failedAttempts;
    m_settings->setAppLockFailures(m_failedAttempts);
    const qint64 delay = retryDelayMsForFailures(m_failedAttempts);
    if (delay > 0) {
        m_settings->setAppLockRetryAfterMs(nowMs() + delay);
        startRetryTimer();
    }
    Q_EMIT stateChanged();
    Q_EMIT retryAfterSecondsChanged();
}

void AppLockController::clearFailures()
{
    const bool changed = m_failedAttempts != 0
        || m_settings->appLockRetryAfterMs() != 0;
    m_failedAttempts = 0;
    m_settings->setAppLockFailures(0);
    m_settings->setAppLockRetryAfterMs(0);
    stopRetryTimer();
    if (changed) {
        Q_EMIT stateChanged();
        Q_EMIT retryAfterSecondsChanged();
    }
}

void AppLockController::startRetryTimer()
{
    if (throttled() && !m_retryTimer.isActive())
        m_retryTimer.start();
}

void AppLockController::stopRetryTimer()
{
    m_retryTimer.stop();
}

void AppLockController::storeVerifier(const QString &verifier)
{
    m_settings->setAppLockVerifier(verifier);
}

void AppLockController::clearLockMaterial()
{
    m_settings->setAppLockVerifier(QString());
    if (!m_pendingCleanup.isEmpty()) {
        m_pendingCleanup.clear();
        persistPendingCleanup();
    }
    clearFailures();
}

void AppLockController::startOperation(Operation op, const QString &current,
                                       const QString &next)
{
    if (m_verifying)
        return;
    const QString opName = operationName(op);
    if (throttled()) {
        setLastError(QStringLiteral("throttled"));
        if (op == Operation::Unlock)
            qInfo("app lock: unlock throttled");
        Q_EMIT operationFinished(opName, false, QStringLiteral("throttled"));
        return;
    }

    QString nextPasscode;
    QString problem;
    ParsedVerifier parsed;
    if (op == Operation::Enable) {
        if (enabled() || locked()) {
            Q_EMIT operationFinished(opName, false, QString());
            return;
        }
        problem = passcodeProblem(current);
    } else if (op == Operation::Change) {
        if (!enabled()) {
            Q_EMIT operationFinished(opName, false, QString());
            return;
        }
        problem = passcodeProblem(next);
        parsed = parseVerifier(m_settings->appLockVerifier());
        if (!parsed.valid) {
            setLastError(QStringLiteral("invalid_verifier"));
            Q_EMIT operationFinished(opName, false,
                                     QStringLiteral("invalid_verifier"));
            return;
        }
    } else if (op == Operation::Disable) {
        if (!enabled()) {
            Q_EMIT operationFinished(opName, true, QString());
            return;
        }
        parsed = parseVerifier(m_settings->appLockVerifier());
        if (!parsed.valid) {
            setLastError(QStringLiteral("invalid_verifier"));
            Q_EMIT operationFinished(opName, false,
                                     QStringLiteral("invalid_verifier"));
            return;
        }
    } else { // Unlock
        if (!locked()) {
            Q_EMIT operationFinished(opName, true, QString());
            return;
        }
        parsed = parseVerifier(m_settings->appLockVerifier());
        if (!parsed.valid) {
            setLastError(QStringLiteral("invalid_verifier"));
            qInfo("app lock: unlock wrong");
            Q_EMIT operationFinished(opName, false,
                                     QStringLiteral("invalid_verifier"));
            return;
        }
    }
    if (!problem.isEmpty()) {
        Q_EMIT operationFinished(opName, false, problem);
        return;
    }

    const quint64 serial = ++m_operationSerial;
    m_activeOperation = serial;
    m_verifying = true;
    Q_EMIT verifyingChanged();
    Q_EMIT stateChanged();

    QByteArray currentKey = normalized(current).toUtf8();
    nextPasscode = normalized(next);
    QByteArray nextKey = (op == Operation::Enable ? normalized(current)
                                                  : nextPasscode).toUtf8();
    const int verifyLogN = parsed.logN;
    const int verifyR = parsed.r;
    const int verifyP = parsed.p;
    const int newLogN = m_logNForTest > 0 ? m_logNForTest : kDefaultLogN;
    constexpr int newR = 8;
    constexpr int newP = 1;
    const QByteArray salt = parsed.salt;
    const QByteArray storedHash = parsed.hash;
    const int delayMs = m_kdfDelayMs;
    QPointer<AppLockController> self(this);

    QThreadPool::globalInstance()->start(
        [self, serial, op, opName, currentKey, nextKey, verifyLogN, verifyR,
         verifyP, newLogN, salt, storedHash, delayMs]() mutable {
            if (delayMs > 0)
                QThread::msleep(static_cast<unsigned long>(delayMs));
            bool ok = false;
            QString newVerifier;
            if (op == Operation::Enable || op == Operation::Change) {
                bool verified = true;
                if (op == Operation::Change) {
                    QByteArray currentHash = AppLockController::scrypt(
                        currentKey, salt, verifyLogN, verifyR, verifyP);
                    verified = !currentHash.isEmpty()
                        && constantTimeEquals(currentHash, storedHash);
                    OPENSSL_cleanse(currentHash.data(),
                                    static_cast<size_t>(currentHash.size()));
                }
                if (verified) {
                    QByteArray freshSalt(kSaltBytes, Qt::Uninitialized);
                    if (RAND_bytes(
                            reinterpret_cast<unsigned char *>(freshSalt.data()),
                            kSaltBytes) == 1) {
                        QByteArray freshHash = AppLockController::scrypt(
                            nextKey, freshSalt, newLogN, newR, newP);
                        if (!freshHash.isEmpty()) {
                            newVerifier = AppLockController::makeVerifier(
                                newLogN, newR, newP, freshSalt, freshHash);
                            OPENSSL_cleanse(freshHash.data(),
                                            static_cast<size_t>(freshHash.size()));
                            ok = true;
                        }
                    }
                }
            } else {
                QByteArray candidate = AppLockController::scrypt(
                    currentKey, salt, verifyLogN, verifyR, verifyP);
                ok = !candidate.isEmpty()
                    && constantTimeEquals(candidate, storedHash);
                OPENSSL_cleanse(candidate.data(),
                                static_cast<size_t>(candidate.size()));
            }
            OPENSSL_cleanse(currentKey.data(),
                            static_cast<size_t>(currentKey.size()));
            OPENSSL_cleanse(nextKey.data(),
                            static_cast<size_t>(nextKey.size()));
            if (self) {
                QMetaObject::invokeMethod(
                    self.data(),
                    [self, serial, op, opName, ok, newVerifier] {
                        if (self)
                            self->finishOperation(serial, op, ok,
                                                  ok ? QString()
                                                     : QStringLiteral("wrong"),
                                                  newVerifier);
                    },
                    Qt::QueuedConnection);
            }
        });
}

void AppLockController::finishOperation(quint64 serial, Operation op, bool ok,
                                        const QString &error,
                                        const QString &newVerifier)
{
    if (serial != m_activeOperation)
        return;
    m_verifying = false;
    Q_EMIT verifyingChanged();
    const QString opName = operationName(op);

    if (!ok) {
        if (op == Operation::Unlock || op == Operation::Change
            || op == Operation::Disable) {
            recordFailure();
            if (error == QLatin1String("invalid_verifier"))
                setLastError(QStringLiteral("invalid_verifier"));
            else
                setLastError(throttled() ? QStringLiteral("throttled")
                                         : QStringLiteral("wrong"));
            if (op == Operation::Unlock)
                qInfo("app lock: unlock wrong");
        }
        Q_EMIT operationFinished(opName, false,
                                 error.isEmpty() ? QStringLiteral("wrong")
                                                 : error);
        Q_EMIT stateChanged();
        return;
    }

    clearFailures();
    setLastError(QString());
    switch (op) {
    case Operation::Enable:
    case Operation::Change:
        storeVerifier(newVerifier);
        startIdleTimer();
        break;
    case Operation::Disable:
        clearLockMaterial();
        setLocked(false);
        break;
    case Operation::Unlock:
        setLocked(false);
        qInfo("app lock: unlock ok");
        break;
    }
    Q_EMIT operationFinished(opName, true, QString());
    Q_EMIT stateChanged();
}

void AppLockController::setPasscode(const QString &passcode)
{
    startOperation(Operation::Enable, passcode, QString());
}

void AppLockController::changePasscode(const QString &current,
                                       const QString &next)
{
    startOperation(Operation::Change, current, next);
}

void AppLockController::disable(const QString &passcode)
{
    startOperation(Operation::Disable, passcode, QString());
}

void AppLockController::unlock(const QString &passcode)
{
    startOperation(Operation::Unlock, passcode, QString());
}

void AppLockController::lockNow()
{
    lockNow(QStringLiteral("manual"));
}

void AppLockController::lockNow(const QString &reason)
{
    if (!enabled() || locked())
        return;
    qInfo("app lock: locked reason=%s", reason.toUtf8().constData());
    setLocked(true);
}

void AppLockController::setLocked(bool locked)
{
    if (m_locked == locked)
        return;
    m_locked = locked;
    if (m_locked) {
        stopIdleTimer();
        startRetryTimer();
    } else {
        startIdleTimer();
    }
    Q_EMIT lockedChanged();
    Q_EMIT stateChanged();
}

void AppLockController::setWindowHidden(bool hidden)
{
    if (hidden && m_lockWhenHidden && enabled() && !locked())
        lockNow(QStringLiteral("hidden"));
}

void AppLockController::setTimeoutMinutes(int minutes)
{
    const int next = normalizedTimeout(minutes);
    if (m_timeoutMinutes == next)
        return;
    m_timeoutMinutes = next;
    if (m_settings)
        m_settings->setAppLockTimeoutMinutes(next);
    if (next == 0)
        stopIdleTimer();
    else if (!m_locked)
        startIdleTimer();
    Q_EMIT stateChanged();
}

void AppLockController::setLockWhenHidden(bool on)
{
    if (m_lockWhenHidden == on)
        return;
    m_lockWhenHidden = on;
    if (m_settings)
        m_settings->setAppLockWhenHidden(on);
    Q_EMIT stateChanged();
}

void AppLockController::setClearClipboard(bool on)
{
    if (m_clearClipboard == on)
        return;
    m_clearClipboard = on;
    if (m_settings)
        m_settings->setAppLockClearClipboard(on);
    Q_EMIT stateChanged();
}

int AppLockController::idleIntervalMs() const
{
    if (m_testIdleMs >= 0)
        return m_testIdleMs;
    return m_timeoutMinutes * 60000;
}

void AppLockController::startIdleTimer()
{
    if (!enabled() || m_locked || m_timeoutMinutes == 0
        || idleIntervalMs() <= 0) {
        m_idleTimer.stop();
        return;
    }
    m_idleTimer.start(idleIntervalMs());
}

void AppLockController::stopIdleTimer()
{
    m_idleTimer.stop();
}

void AppLockController::noteActivity()
{
    if (m_locked || !m_idleTimer.isActive())
        return;
    m_idleTimer.start(idleIntervalMs());
}

bool AppLockController::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Shortcut && m_locked) {
        auto *shortcut = static_cast<QShortcutEvent *>(event);
        if (!m_shortcutAllowed
            || !m_shortcutAllowed(shortcut->key().toString(
                QKeySequence::PortableText))) {
            return true;
        }
    }
    switch (event->type()) {
    case QEvent::KeyPress:
    case QEvent::MouseButtonPress:
    case QEvent::MouseMove:
    case QEvent::Wheel:
    case QEvent::TouchBegin:
    case QEvent::TouchUpdate:
        noteActivity();
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

void AppLockController::setAccountSource(std::function<QStringList()> source)
{
    m_accountSource = std::move(source);
    refreshAccountCount();
}

void AppLockController::setAccountRemover(
    std::function<void(const QString &)> remover)
{
    m_accountRemover = std::move(remover);
}

void AppLockController::setCleanupRetrier(
    std::function<bool(const QString &)> retrier)
{
    m_cleanupRetrier = std::move(retrier);
}

void AppLockController::persistPendingCleanup()
{
    if (m_settings)
        m_settings->setAppLockPendingCleanup(m_pendingCleanup);
}

void AppLockController::refreshAccountCount()
{
    const int next = m_accountSource ? m_accountSource().size() : 0;
    if (next == m_accountCount)
        return;
    m_accountCount = next;
    Q_EMIT accountCountChanged();
}

void AppLockController::rememberClipboardHash(const QByteArray &hash)
{
    if (hash.isEmpty())
        return;
    if (m_clipboardHashes.contains(hash))
        return;
    m_clipboardHashes.append(hash);
    while (m_clipboardHashes.size() > 16)
        m_clipboardHashes.removeFirst();
}

bool AppLockController::shouldClearClipboard(const QByteArray &hash) const
{
    return m_clearClipboard && !hash.isEmpty()
        && m_clipboardHashes.contains(hash);
}

void AppLockController::forgetClipboardHashes()
{
    m_clipboardHashes.clear();
}

void AppLockController::setPendingActivation(
    const QString &accountUserId, const QString &roomId,
    const QString &eventId, const QString &threadRootId)
{
    m_pending = { accountUserId, roomId, eventId, threadRootId };
}

void AppLockController::invalidatePendingOperationForTest()
{
    ++m_operationSerial;
    m_activeOperation = m_operationSerial;
    m_verifying = false;
    Q_EMIT verifyingChanged();
}

AppLockController::PendingActivation AppLockController::takePendingActivation()
{
    if (m_locked)
        return {};
    return std::exchange(m_pending, {});
}

void AppLockController::resetForForgottenPasscode(
    const QString &confirmation)
{
    if (!m_locked || !enabled() || m_resetInProgress)
        return;
    if (confirmation != QCoreApplication::translate("LockScreen", "SIGN OUT"))
        return;
    m_resetError.clear();
    m_resetRemoved = 0;
    m_resetCleanupIncomplete = false;
    m_resetInProgress = true;
    m_resetPendingId.clear();
    m_resetElapsed.start();
    m_resetTimer.start();
    Q_EMIT stateChanged();
    advanceReset();
}

void AppLockController::advanceReset()
{
    if (!m_resetInProgress)
        return;
    if (!m_resetPendingId.isEmpty()) {
        if (m_resetElapsed.elapsed() >= m_resetTimeoutMs)
            failReset();
        return;
    }
    const QStringList current = m_accountSource ? m_accountSource()
                                                : QStringList{};
    if (!current.isEmpty()) {
        if (!m_accountRemover) {
            failReset();
            return;
        }
        m_resetPendingId = current.first();
        if (!m_pendingCleanup.contains(m_resetPendingId)) {
            m_pendingCleanup.append(m_resetPendingId);
            persistPendingCleanup();
        }
        m_resetElapsed.restart();
        m_accountRemover(m_resetPendingId);
        return;
    }
    while (!m_pendingCleanup.isEmpty()) {
        const QString userId = m_pendingCleanup.first();
        if (!m_cleanupRetrier || !m_cleanupRetrier(userId)) {
            m_resetCleanupIncomplete = true;
            failReset();
            return;
        }
        m_pendingCleanup.removeFirst();
        persistPendingCleanup();
    }
    finishReset();
}

void AppLockController::accountRemovalFinished(const QString &userId, bool ok,
                                               bool cleanupIncomplete)
{
    const bool inReset = m_resetInProgress && m_resetPendingId == userId;
    if (!inReset && !m_pendingCleanup.contains(userId))
        return;
    if (!ok) {
        if (!m_pendingCleanup.contains(userId)) {
            m_pendingCleanup.append(userId);
            persistPendingCleanup();
        }
        if (inReset) {
            m_resetCleanupIncomplete = cleanupIncomplete;
            failReset();
        } else {
            Q_EMIT stateChanged();
        }
        return;
    }
    if (m_pendingCleanup.removeAll(userId) > 0)
        persistPendingCleanup();
    if (!inReset) {
        // A confirmed reset outlives its UI wait: a late success finishes it
        // when nothing else is left, while a late failure keeps the verifier.
        if (!m_resetInProgress && m_locked && enabled()
            && m_pendingCleanup.isEmpty()
            && (!m_accountSource || m_accountSource().isEmpty())) {
            finishReset();
        } else {
            Q_EMIT stateChanged();
        }
        return;
    }
    ++m_resetRemoved;
    m_resetPendingId.clear();
    m_resetElapsed.restart();
    advanceReset();
}

void AppLockController::finishReset()
{
    m_resetTimer.stop();
    m_resetPendingId.clear();
    m_resetInProgress = false;
    m_resetError.clear();
    m_resetRemoved = 0;
    m_resetCleanupIncomplete = false;
    if (!m_pendingCleanup.isEmpty()) {
        m_pendingCleanup.clear();
        persistPendingCleanup();
    }
    clearLockMaterial();
    setLocked(false);
    Q_EMIT stateChanged();
}

void AppLockController::failReset()
{
    m_resetTimer.stop();
    m_resetPendingId.clear();
    m_resetInProgress = false;
    if (m_resetCleanupIncomplete) {
        m_resetError = tr("The account was signed out, but its local data "
                          "could not be cleaned up. Lightning stays locked.");
    } else if (m_resetRemoved > 0) {
        m_resetError = tr("%n account(s) were signed out before the reset "
                          "stopped; Lightning stays locked.", nullptr,
                          m_resetRemoved);
    } else {
        m_resetError = tr("The accounts could not be signed out. Nothing was "
                          "deleted, and Lightning stays locked.");
    }
    Q_EMIT stateChanged();
}
