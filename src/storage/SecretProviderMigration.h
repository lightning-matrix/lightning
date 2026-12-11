#pragma once

#include "storage/PassphraseSecretStore.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <functional>

// Transactional credential-provider migration for one account: the
// destination is written and read back in full before the recorded provider
// flips, and the old copy is cleared only after that. A failure at any phase
// leaves the previous provider authoritative with its secrets intact; a
// cleanup failure leaves the new provider authoritative and retryable.
// Durable phase/fingerprint storage and the recorded-provider flip belong to
// the caller (SettingsManager) through the hooks; this class owns no record.
enum class SecretMigrationPhase {
    None,
    DestinationWritten,
    RecordedProviderSwitched,
    CleanupPending,
    Complete,
};

inline const char *secretMigrationPhaseName(SecretMigrationPhase phase)
{
    switch (phase) {
    case SecretMigrationPhase::None:
        return "none";
    case SecretMigrationPhase::DestinationWritten:
        return "destination-written";
    case SecretMigrationPhase::RecordedProviderSwitched:
        return "recorded-provider-switched";
    case SecretMigrationPhase::CleanupPending:
        return "cleanup-pending";
    case SecretMigrationPhase::Complete:
        return "complete";
    }
    return "unknown";
}

inline SecretMigrationPhase secretMigrationPhaseFromName(const QString &name)
{
    if (name == QLatin1String("destination-written"))
        return SecretMigrationPhase::DestinationWritten;
    if (name == QLatin1String("recorded-provider-switched"))
        return SecretMigrationPhase::RecordedProviderSwitched;
    if (name == QLatin1String("cleanup-pending"))
        return SecretMigrationPhase::CleanupPending;
    if (name == QLatin1String("complete"))
        return SecretMigrationPhase::Complete;
    return SecretMigrationPhase::None;
}

enum class SecretMigrationOutcome {
    Complete,
    Refused,
    SourceUnreadable,
    DestinationFailed,
    ReadBackFailed,
    JournalFailed,
    RecordedSwitchFailed,
    CleanupFailed,
    StaleAccount,
};

struct SecretMigrationResult {
    SecretMigrationOutcome outcome = SecretMigrationOutcome::Refused;
    SecretMigrationPhase phase = SecretMigrationPhase::None;
    bool cleanupPending = false;
    QString error;
};

struct SecretMigrationJournal {
    SecretMigrationPhase phase = SecretMigrationPhase::None;
    QString sourceKind;
    QString destinationKind;
    QString fingerprint;
    QString operationId;

    bool isValid() const { return phase != SecretMigrationPhase::None; }
};

class SecretProviderMigration
{
public:
    struct Hooks {
        // Account record still present and unchanged (generation/device).
        std::function<bool()> stillCurrent;
        // Durably record a phase transition; false aborts before the next step.
        std::function<bool(SecretMigrationPhase phase, const QString &destinationKind,
                           const QString &fingerprint)>
            persistPhase;
        // Durably flip the recorded provider to the destination.
        std::function<bool()> switchRecordedProvider;
        // The provider currently recorded for the account, if known.
        std::function<QString()> recordedProviderKind;
    };

    struct Request {
        QString userId;
        QString operationId;
        SecretStore *source = nullptr;
        SecretStore *destination = nullptr;
        QString destinationKind;
        Hooks hooks;
    };

    static QStringList allowListedSecretNames();
    static QString fingerprintOf(const QHash<QString, QString> &expected);

    SecretMigrationResult migrate(const Request &request) const;
    SecretMigrationResult resume(const Request &request,
                                 const SecretMigrationJournal &journal) const;
    SecretMigrationResult resumeCleanup(const Request &request,
                                        const SecretMigrationJournal &journal) const;

    // Rewraps the vault at `path` from the old to the new passphrase,
    // preserving every secret byte. The last readable file is kept until the
    // replacement is read back at its final path.
    static SecretMigrationResult rewrapPassphrase(
        PassphraseVaultCodec *codec, const QString &path,
        const QString &oldPassphrase, const QString &newPassphrase,
        const PassphraseVaultCodec::Account &account,
        const std::function<bool()> &stillCurrent = {});
};
