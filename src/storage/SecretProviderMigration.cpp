#include "storage/SecretProviderMigration.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QUuid>

#include <filesystem>
#include <system_error>

#if defined(Q_OS_UNIX)
#include <fcntl.h>
#include <unistd.h>
#endif

Q_LOGGING_CATEGORY(lcSecretMigration, "matrix.secret.migration")

namespace {

void scrubExpected(QHash<QString, QString> &expected)
{
    for (auto it = expected.begin(); it != expected.end(); ++it)
        it.value().fill(QChar('\0'));
    expected.clear();
}

bool current(const SecretProviderMigration::Hooks &hooks)
{
    return !hooks.stillCurrent || hooks.stillCurrent();
}

bool persist(const SecretProviderMigration::Hooks &hooks, SecretMigrationPhase phase,
             const QString &destinationKind, const QString &fingerprint)
{
    return !hooks.persistPhase || hooks.persistPhase(phase, destinationKind, fingerprint);
}

SecretMigrationResult failed(SecretMigrationOutcome outcome, SecretMigrationPhase phase,
                             const QString &error, bool cleanupPending = false)
{
    SecretMigrationResult result;
    result.outcome = outcome;
    result.phase = phase;
    result.error = error;
    result.cleanupPending = cleanupPending;
    return result;
}

// Reads every allow-listed name from `store`. A failed read is reported, never
// read as absence; an empty answer on a healthy read is a confirmed miss.
bool readAll(const SecretStore *store, const QString &userId,
             QHash<QString, QString> *out, QString *error)
{
    out->clear();
    if (!store->isAvailable()) {
        if (error)
            *error = QStringLiteral("the secret provider is unavailable");
        return false;
    }
    for (const QString &name : SecretProviderMigration::allowListedSecretNames()) {
        const QString value = store->readSecret(userId, name);
        if (store->lastReadFailed()) {
            if (error)
                *error = store->lastError().isEmpty()
                             ? QStringLiteral("a secret could not be read")
                             : store->lastError();
            return false;
        }
        if (!value.isEmpty())
            out->insert(name, value);
    }
    return true;
}

bool matchesExpected(const SecretStore *store, const QString &userId,
                     const QHash<QString, QString> &expected, QString *error)
{
    QHash<QString, QString> actual;
    if (!readAll(store, userId, &actual, error))
        return false;
    const bool same = actual == expected;
    scrubExpected(actual);
    if (!same && error)
        *error = QStringLiteral("the destination does not hold the expected secrets");
    return same;
}

bool fingerprintMatches(const SecretStore *store, const QString &userId,
                        const QString &fingerprint, QString *error)
{
    QHash<QString, QString> actual;
    if (!readAll(store, userId, &actual, error))
        return false;
    const bool same = SecretProviderMigration::fingerprintOf(actual) == fingerprint;
    scrubExpected(actual);
    if (!same && error)
        *error = QStringLiteral("the destination no longer holds the expected secrets");
    return same;
}

bool clearSource(const SecretProviderMigration::Request &request, QString *error)
{
    if (!request.source->clearAccountSecrets(request.userId)) {
        if (error)
            *error = request.source->lastError().isEmpty()
                         ? QStringLiteral("the old provider could not be cleared")
                         : request.source->lastError();
        return false;
    }
    // Untouched secrets must not survive a reported success. A cleared vault
    // answers locked, which is inconclusive by construction and empty here.
    for (const QString &name : SecretProviderMigration::allowListedSecretNames()) {
        const QString value = request.source->readSecret(request.userId, name);
        if (!value.isEmpty()) {
            if (error)
                *error = QStringLiteral("the old provider still holds a secret after clearing");
            return false;
        }
        if (request.source->lastReadFailed() && !request.source->missesAreInconclusive()
            && request.source->isAvailable()) {
            if (error)
                *error = QStringLiteral("the old provider could not be re-read after clearing");
            return false;
        }
    }
    return true;
}

SecretMigrationResult finishCleanup(const SecretProviderMigration::Request &request,
                                    const QString &destinationKind,
                                    const QString &fingerprint)
{
    if (!current(request.hooks))
        return failed(SecretMigrationOutcome::StaleAccount,
                      SecretMigrationPhase::CleanupPending,
                      QStringLiteral("the account changed during the migration"), true);

    QString error;
    if (!fingerprintMatches(request.destination, request.userId, fingerprint, &error))
        return failed(SecretMigrationOutcome::ReadBackFailed,
                      SecretMigrationPhase::CleanupPending, error, true);

    if (!clearSource(request, &error)) {
        if (!persist(request.hooks, SecretMigrationPhase::CleanupPending,
                     destinationKind, fingerprint))
            qCWarning(lcSecretMigration)
                << "could not journal the pending cleanup for a migrated account";
        return failed(SecretMigrationOutcome::CleanupFailed,
                      SecretMigrationPhase::CleanupPending, error, true);
    }

    if (!persist(request.hooks, SecretMigrationPhase::Complete,
                 destinationKind, fingerprint))
        qCWarning(lcSecretMigration)
            << "cleanup finished but the completed migration could not be journalled";

    SecretMigrationResult result;
    result.outcome = SecretMigrationOutcome::Complete;
    result.phase = SecretMigrationPhase::Complete;
    return result;
}

bool uniqueSibling(const QString &path, const QString &tag, QString *out)
{
    const QFileInfo info(path);
    const QString candidate =
        info.dir().filePath(info.fileName() + QLatin1String(".") + tag + QLatin1String("-")
                            + QUuid::createUuid().toString(QUuid::WithoutBraces));
    if (QFile::exists(candidate))
        return false;
    *out = candidate;
    return true;
}

void syncFileAndParent(const QString &path)
{
#if defined(Q_OS_UNIX)
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
    const int dirFd =
        ::open(QFile::encodeName(QFileInfo(path).absolutePath()).constData(), O_RDONLY);
    if (dirFd >= 0) {
        ::fsync(dirFd);
        ::close(dirFd);
    }
#else
    Q_UNUSED(path);
#endif
}

bool copyFileDurable(const QString &from, const QString &to, QString *error)
{
    QFile in(from);
    if (!in.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("the vault could not be read for the passphrase change");
        return false;
    }
    const QByteArray bytes = in.readAll();
    in.close();
    QFile out(to);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error)
            *error = QStringLiteral("the vault copy could not be written");
        return false;
    }
    out.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    if (out.write(bytes) != bytes.size() || !out.flush()) {
        if (error)
            *error = QStringLiteral("the vault copy could not be written");
        return false;
    }
    out.close();
    if (out.error() != QFileDevice::NoError)
        return false;
    syncFileAndParent(to);
    return true;
}

} // namespace

QStringList SecretProviderMigration::allowListedSecretNames()
{
    return {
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
}

QString SecretProviderMigration::fingerprintOf(const QHash<QString, QString> &expected)
{
    QStringList names = expected.keys();
    names.sort();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QString &name : names) {
        QByteArray chunk = name.toUtf8();
        chunk.append('\0');
        chunk.append(expected.value(name).toUtf8());
        chunk.append('\n');
        hash.addData(chunk);
    }
    return QString::fromLatin1(hash.result().toHex());
}

SecretMigrationResult SecretProviderMigration::migrate(const Request &request) const
{
    const QString userId = request.userId.trimmed();
    if (userId.isEmpty() || !request.source || !request.destination
        || request.source == request.destination || !request.hooks.switchRecordedProvider) {
        return failed(SecretMigrationOutcome::Refused, SecretMigrationPhase::None,
                      QStringLiteral("the migration is not bound to an account and two providers"));
    }
    if (!current(request.hooks))
        return failed(SecretMigrationOutcome::StaleAccount, SecretMigrationPhase::None,
                      QStringLiteral("the account changed before the migration started"));

    QHash<QString, QString> expected;
    QString error;
    if (!readAll(request.source, userId, &expected, &error))
        return failed(SecretMigrationOutcome::SourceUnreadable, SecretMigrationPhase::None, error);
    if (expected.isEmpty()) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::SourceUnreadable, SecretMigrationPhase::None,
                      QStringLiteral("no account secrets could be read from the current provider"));
    }
    const QString fingerprint = fingerprintOf(expected);

    if (!current(request.hooks)) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::StaleAccount, SecretMigrationPhase::None,
                      QStringLiteral("the account changed during the migration"));
    }

    const QString boundKind = request.destination->backendKindFor(userId);
    if (!boundKind.isEmpty() && boundKind != request.destinationKind) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::Refused, SecretMigrationPhase::None,
                      QStringLiteral("the destination is bound to another account or provider"));
    }

    for (auto it = expected.constBegin(); it != expected.constEnd(); ++it) {
        if (!request.destination->storeSecret(userId, it.key(), it.value())) {
            error = request.destination->lastError();
            scrubExpected(expected);
            return failed(SecretMigrationOutcome::DestinationFailed,
                          SecretMigrationPhase::None,
                          error.isEmpty()
                              ? QStringLiteral("a secret could not be written to the new provider")
                              : error);
        }
    }

    if (!current(request.hooks)) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::StaleAccount,
                      SecretMigrationPhase::DestinationWritten,
                      QStringLiteral("the account changed during the migration"));
    }
    if (!matchesExpected(request.destination, userId, expected, &error)) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::ReadBackFailed,
                      SecretMigrationPhase::DestinationWritten, error);
    }
    if (!persist(request.hooks, SecretMigrationPhase::DestinationWritten,
                 request.destinationKind, fingerprint)) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::JournalFailed,
                      SecretMigrationPhase::DestinationWritten,
                      QStringLiteral("the migration phase could not be recorded"));
    }

    if (!current(request.hooks)) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::StaleAccount,
                      SecretMigrationPhase::DestinationWritten,
                      QStringLiteral("the account changed during the migration"));
    }
    if (!request.hooks.switchRecordedProvider()) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::RecordedSwitchFailed,
                      SecretMigrationPhase::DestinationWritten,
                      QStringLiteral("the recorded provider could not be switched"));
    }
    if (!persist(request.hooks, SecretMigrationPhase::RecordedProviderSwitched,
                 request.destinationKind, fingerprint))
        qCWarning(lcSecretMigration)
            << "the recorded provider switched but the phase could not be journalled;"
               "resume reconciles from the recorded provider";

    SecretMigrationResult result = finishCleanup(request, request.destinationKind, fingerprint);
    scrubExpected(expected);
    return result;
}

SecretMigrationResult SecretProviderMigration::resumeCleanup(
    const Request &request, const SecretMigrationJournal &journal) const
{
    const QString userId = request.userId.trimmed();
    if (userId.isEmpty() || !request.source || !request.destination
        || request.source == request.destination || !journal.isValid()
        || journal.fingerprint.isEmpty()) {
        return failed(SecretMigrationOutcome::Refused, journal.phase,
                      QStringLiteral("there is no interrupted migration to finish"));
    }
    if (!journal.destinationKind.isEmpty()
        && !request.destinationKind.isEmpty()
        && journal.destinationKind != request.destinationKind) {
        return failed(SecretMigrationOutcome::Refused, journal.phase,
                      QStringLiteral("the interrupted migration names another destination"));
    }
    const QString effectiveKind = !request.destinationKind.isEmpty()
                                      ? request.destinationKind
                                      : journal.destinationKind;
    if (effectiveKind.isEmpty() || journal.phase == SecretMigrationPhase::Complete) {
        return failed(SecretMigrationOutcome::Refused, journal.phase,
                      QStringLiteral("there is no interrupted cleanup to finish"));
    }
    const QString recorded =
        request.hooks.recordedProviderKind ? request.hooks.recordedProviderKind() : QString();
    const bool phaseAllowsCleanup =
        journal.phase == SecretMigrationPhase::RecordedProviderSwitched
        || journal.phase == SecretMigrationPhase::CleanupPending;
    if (!phaseAllowsCleanup && recorded != effectiveKind) {
        return failed(SecretMigrationOutcome::Refused, journal.phase,
                      QStringLiteral("the recorded provider is not the migration destination"));
    }
    return finishCleanup(request, effectiveKind, journal.fingerprint);
}

SecretMigrationResult SecretProviderMigration::resume(
    const Request &request, const SecretMigrationJournal &journal) const
{
    const QString userId = request.userId.trimmed();
    if (userId.isEmpty() || !request.source || !request.destination
        || request.source == request.destination || !journal.isValid()) {
        return failed(SecretMigrationOutcome::Refused, journal.phase,
                      QStringLiteral("there is no interrupted migration to resume"));
    }
    const QString recorded =
        request.hooks.recordedProviderKind ? request.hooks.recordedProviderKind() : QString();
    const QString destinationKind =
        request.destinationKind.isEmpty() ? journal.destinationKind : request.destinationKind;
    const bool alreadySwitched =
        !destinationKind.isEmpty() && recorded == destinationKind;

    switch (journal.phase) {
    case SecretMigrationPhase::RecordedProviderSwitched:
    case SecretMigrationPhase::CleanupPending:
        return resumeCleanup(request, journal);
    case SecretMigrationPhase::DestinationWritten:
        break;
    default:
        return failed(SecretMigrationOutcome::Refused, journal.phase,
                      QStringLiteral("the interrupted migration phase is not resumable"));
    }

    if (alreadySwitched)
        return resumeCleanup(request, journal);

    if (!current(request.hooks))
        return failed(SecretMigrationOutcome::StaleAccount, journal.phase,
                      QStringLiteral("the account changed during the migration"));

    QHash<QString, QString> expected;
    QString error;
    if (!readAll(request.source, userId, &expected, &error))
        return failed(SecretMigrationOutcome::SourceUnreadable, journal.phase, error);
    if (expected.isEmpty() || fingerprintOf(expected) != journal.fingerprint) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::SourceUnreadable, journal.phase,
                      QStringLiteral("the current provider no longer holds the expected secrets"));
    }
    if (!matchesExpected(request.destination, userId, expected, &error)) {
        scrubExpected(expected);
        return failed(SecretMigrationOutcome::ReadBackFailed, journal.phase, error);
    }
    scrubExpected(expected);

    if (!current(request.hooks))
        return failed(SecretMigrationOutcome::StaleAccount, journal.phase,
                      QStringLiteral("the account changed during the migration"));
    if (!request.hooks.switchRecordedProvider) {
        return failed(SecretMigrationOutcome::RecordedSwitchFailed, journal.phase,
                      QStringLiteral("the recorded provider could not be switched"));
    }
    if (!request.hooks.switchRecordedProvider())
        return failed(SecretMigrationOutcome::RecordedSwitchFailed, journal.phase,
                      QStringLiteral("the recorded provider could not be switched"));
    if (!persist(request.hooks, SecretMigrationPhase::RecordedProviderSwitched,
                 destinationKind, journal.fingerprint))
        qCWarning(lcSecretMigration)
            << "the recorded provider switched but the phase could not be journalled";
    return finishCleanup(request, destinationKind, journal.fingerprint);
}

SecretMigrationResult SecretProviderMigration::rewrapPassphrase(
    PassphraseVaultCodec *codec, const QString &path, const QString &oldPassphrase,
    const QString &newPassphrase, const PassphraseVaultCodec::Account &account,
    const std::function<bool()> &stillCurrent)
{
    if (!codec || path.isEmpty() || oldPassphrase.isEmpty() || newPassphrase.isEmpty()
        || !account.isBound()) {
        return failed(SecretMigrationOutcome::Refused, SecretMigrationPhase::None,
                      QStringLiteral("the passphrase change is not fully bound to an account"));
    }
    if (stillCurrent && !stillCurrent())
        return failed(SecretMigrationOutcome::StaleAccount, SecretMigrationPhase::None,
                      QStringLiteral("the account changed during the passphrase change"));

    QHash<QString, QString> secrets;
    QString error;
    if (!codec->read(path, oldPassphrase, account, &secrets, &error))
        return failed(SecretMigrationOutcome::SourceUnreadable, SecretMigrationPhase::None,
                      error.isEmpty() ? QStringLiteral("the vault could not be opened") : error);

    QString staging;
    QString backup;
    if (!uniqueSibling(path, QStringLiteral("rewrap"), &staging)
        || !uniqueSibling(path, QStringLiteral("backup"), &backup)) {
        scrubExpected(secrets);
        return failed(SecretMigrationOutcome::DestinationFailed, SecretMigrationPhase::None,
                      QStringLiteral("a temporary vault file could not be named"));
    }

    const auto discard = [&](const QString &candidate) {
        return candidate.isEmpty() || !QFile::exists(candidate) || QFile::remove(candidate);
    };

    if (!codec->write(staging, newPassphrase, account, secrets, &error)) {
        scrubExpected(secrets);
        discard(staging);
        return failed(SecretMigrationOutcome::DestinationFailed, SecretMigrationPhase::None,
                      error.isEmpty()
                          ? QStringLiteral("the rewrapped vault could not be written")
                          : error);
    }
    QHash<QString, QString> staged;
    if (!codec->read(staging, newPassphrase, account, &staged, &error)
        || staged != secrets) {
        scrubExpected(staged);
        scrubExpected(secrets);
        discard(staging);
        return failed(SecretMigrationOutcome::ReadBackFailed, SecretMigrationPhase::None,
                      error.isEmpty()
                          ? QStringLiteral("the rewrapped vault did not read back as written")
                          : error);
    }
    scrubExpected(staged);

    if (!copyFileDurable(path, backup, &error)) {
        scrubExpected(secrets);
        discard(staging);
        discard(backup);
        return failed(SecretMigrationOutcome::DestinationFailed, SecretMigrationPhase::None,
                      error);
    }
    QHash<QString, QString> kept;
    if (!codec->read(backup, oldPassphrase, account, &kept, &error) || kept != secrets) {
        scrubExpected(kept);
        scrubExpected(secrets);
        discard(staging);
        discard(backup);
        return failed(SecretMigrationOutcome::ReadBackFailed, SecretMigrationPhase::None,
                      QStringLiteral("the retained vault copy could not be verified"));
    }
    scrubExpected(kept);

    if (stillCurrent && !stillCurrent()) {
        scrubExpected(secrets);
        discard(staging);
        discard(backup);
        return failed(SecretMigrationOutcome::StaleAccount, SecretMigrationPhase::None,
                      QStringLiteral("the account changed during the passphrase change"));
    }

    std::error_code renameError;
    std::filesystem::rename(staging.toStdString(), path.toStdString(), renameError);
    if (renameError) {
        scrubExpected(secrets);
        discard(staging);
        discard(backup);
        return failed(SecretMigrationOutcome::DestinationFailed, SecretMigrationPhase::None,
                      QStringLiteral("the rewrapped vault could not replace the current one"));
    }
    syncFileAndParent(path);

    QHash<QString, QString> confirmed;
    if (!codec->read(path, newPassphrase, account, &confirmed, &error)
        || confirmed != secrets) {
        // Put the last readable copy back before reporting the failure.
        std::error_code restoreError;
        std::filesystem::rename(backup.toStdString(), path.toStdString(), restoreError);
        if (!restoreError)
            syncFileAndParent(path);
        scrubExpected(confirmed);
        scrubExpected(secrets);
        if (!restoreError)
            return failed(SecretMigrationOutcome::ReadBackFailed,
                          SecretMigrationPhase::None,
                          QStringLiteral("the rewrapped vault did not confirm at its final path; "
                                         "the previous vault was restored"));
        return failed(SecretMigrationOutcome::CleanupFailed, SecretMigrationPhase::None,
                      QStringLiteral("the rewrapped vault did not confirm and the previous "
                                     "vault could not be restored"),
                      true);
    }
    scrubExpected(confirmed);
    scrubExpected(secrets);
    if (!discard(backup)) {
        return failed(SecretMigrationOutcome::CleanupFailed, SecretMigrationPhase::Complete,
                      QStringLiteral("the rewrapped vault confirmed but the retained copy "
                                     "could not be removed"),
                      true);
    }

    SecretMigrationResult result;
    result.outcome = SecretMigrationOutcome::Complete;
    result.phase = SecretMigrationPhase::Complete;
    return result;
}
