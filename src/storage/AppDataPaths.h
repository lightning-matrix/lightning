#pragma once

#include <QString>
#include <QStringList>

namespace matrix::app_data {

struct AccountIdentity {
    QString homeserver;
    QString userId;
    QString slug;
    // Where this account's SDK store actually lives, recorded at login rather
    // than re-derived: the typed localpart and the server-canonical user id
    // (and, under .well-known delegation, the server name) can yield different
    // slugs. Restore, logout, reset and removal all use this one directory.
    // Empty means "same as slug".
    QString storeSlug;
    QString accountRoot;
    QString rustStorePath;
    QString rustSmokeSessionPath;

    bool isValid() const;
    QString effectiveStoreSlug() const {
        return storeSlug.isEmpty() ? slug : storeSlug;
    }
};

struct RemovalSummary {
    int deleted = 0;
    int missing = 0;
    int failed = 0;

    bool ok() const { return failed == 0; }
    // True only when something was actually removed. A missing target counts as
    // `missing` (idempotent), which must never be reported as a completed
    // reset.
    bool removedAnything() const { return deleted > 0; }
};

QString primaryRoot();

QString resolveAppDataBase(bool windows,
                           const QString &xdgDataHome,
                           const QString &localAppData,
                           const QString &userProfile,
                           const QString &home,
                           const QString &portableRoot = QString());

QString composeAppDataRoot(const QString &base, bool portable);

QString cacheRoot();

QString safeUserSlug(const QString &userId);

bool resolveAccountIdentity(const QString &homeserver,
                            const QString &user,
                            AccountIdentity *identity,
                            QString *error = nullptr);

QString accountRoot(const QString &userId);

QString rustSdkStorePath(const QString &userId);

// One store generation under the recorded Rust store root: the legacy
// generation is the root itself, later ones live in generations/<name>.
// Empty when the name is not a safe relative generation identifier.
bool isValidStoreGeneration(const QString &generation);
QString generationStoreDir(const QString &storeRootDir, const QString &generation);
QString migrationJournalFile(const QString &storeRootDir);
// The single authoritative generation directory from the protection marker
// and migration journal in the store root, resolved once per startup.
// Empty on missing/inconsistent records; never a guessed fallback.
QString resolveActiveGenerationDir(const QString &storeRootDir);

// includeCanonical: false when the canonical root is another account's store.
RemovalSummary removePersonalBackgrounds(const AccountIdentity &identity,
                                         bool includeCanonical);

// These live under the account's recorded root, like its store.
QString personalBackgroundsDir(const QString &accountRootDir);

QString starredGifsDir(const QString &accountRootDir);

QString bridgeLabelsFile(const QString &accountRootDir);

QString scrollPositionsFile(const QString &accountRootDir);

QString remindersFile(const QString &accountRootDir);

QString messageExpiryFile(const QString &accountRootDir);

QString followUpsFile(const QString &accountRootDir);

QString savedSearchesFile(const QString &accountRootDir);

QString savedMessageMetaFile(const QString &accountRootDir);

QString meetingNotesFile(const QString &accountRootDir);

QString mediaBookmarksFile(const QString &accountRootDir);

QString roomKnowledgeFile(const QString &accountRootDir);

QString readingShelfFile(const QString &accountRootDir);

QString automationRulesFile(const QString &accountRootDir);

enum class LegacyMove { Moved, Absent, Kept, Failed };

// Moves an entry from the root derived from the user id to the recorded root
// by one rename, so an interrupted move leaves it whole in one place. Kept:
// the recorded entry already exists, or the old one is a symlink; both stay.
LegacyMove adoptLegacyEntry(const QString &legacyPath, const QString &recordedPath);

inline const char *legacyMoveName(LegacyMove outcome)
{
    switch (outcome) {
    case LegacyMove::Moved: return "moved";
    case LegacyMove::Absent: return "absent";
    case LegacyMove::Kept: return "kept_both";
    case LegacyMove::Failed: return "failed";
    }
    return "failed";
}

QString customAppIconFile();

enum class DirRemoval { Deleted, Absent, Failed };

DirRemoval removeAppDataDir(const QString &dir);

enum class EmptyDirRemoval {
    Deleted,
    Absent,
    NotEmpty,
    Refused,
    Failed,
};

// Removes an account root ONLY when it is empty. Sign-out deletes the store
// and its sidecars but used to leave the directory that held them, named
// after the account (VM test, 2026-10-07). Never recursive, so it cannot
// delete data: a directory with anything in it is NotEmpty and untouched.
// Refuses a symlink, a non-directory, and anything that is not a direct,
// safely named child of primaryRoot(). The caller passes a RECORDED root
// (AccountIdentity::accountRoot) or the canonical accountRoot(userId); this
// never derives one.
EmptyDirRemoval removeAccountRootIfEmpty(const QString &dir);

inline const char *emptyDirRemovalName(EmptyDirRemoval outcome)
{
    switch (outcome) {
    case EmptyDirRemoval::Deleted: return "deleted";
    case EmptyDirRemoval::Absent: return "absent";
    case EmptyDirRemoval::NotEmpty: return "kept_not_empty";
    case EmptyDirRemoval::Refused: return "refused";
    case EmptyDirRemoval::Failed: return "failed";
    }
    return "failed";
}

QString rustSdkSmokeSessionPath(const QString &userId);

QString rustSdkSmokeSessionTempPath(const QString &userId);

// Validate that the identity and every deletion target are scoped to exactly
// one direct child of primaryRoot(). Existing symlinked account roots are
// rejected so recursive deletion cannot escape through a link.
bool isSafeAccountIdentity(const AccountIdentity &identity);

// One artefact an explicit account removal must delete, named by category so
// a failed cleanup can report exactly what is left.
struct CleanupArtefact {
    QString category;
    QString path;
    bool exists = false;
};

// Every protected-store artefact of the recorded account: the SDK store and
// its marker, both event-cache placements, the search index, both media
// stores, generation directories, the passphrase vault, the smoke session
// and quarantined stores. Paths are derived only from the recorded identity.
QList<CleanupArtefact> accountCleanupInventory(const AccountIdentity &identity);

QString storeProtectionMarkerPath(const AccountIdentity &identity);
QString searchIndexPath(const AccountIdentity &identity);
QString passphraseVaultPath(const AccountIdentity &identity);

struct StoreProtectionRecord {
    bool markerPresent = false;
    bool markerValid = false;
    QString activeGeneration;
    // Rust marker store names ("state", "event_cache", ...) whose recorded
    // mode needs a key.
    QStringList keyedKinds;
};

// Bounded read of lightning-store-protection.json beside the recorded store.
// An unreadable or malformed marker reports markerPresent without validity
// and never yields a generation or kinds.
StoreProtectionRecord storeProtectionRecord(const AccountIdentity &identity);

RemovalSummary removeAccountRustState(const AccountIdentity &identity);

using RemoveDirFn = bool (*)(const QString &path, void *ctx);
RemovalSummary removeAccountRustStateWith(const AccountIdentity &identity,
                                          RemoveDirFn removeDir, void *ctx,
                                          int attempts, int retryDelayMs);

RemovalSummary removeAttemptRustStore(const AccountIdentity &identity);

RemovalSummary quarantineAccountRustState(const AccountIdentity &identity);

enum class QuarantineFailure { None, InUse, Permission };
QString quarantineRustStore(const AccountIdentity &identity,
                            QuarantineFailure *failure = nullptr);

using RenameFn = bool (*)(const QString &from, const QString &to, void *ctx);
QString quarantineRustStoreWith(const AccountIdentity &identity, RenameFn rename,
                                void *ctx, int attempts, int retryDelayMs,
                                QuarantineFailure *failure = nullptr);

QStringList legacyRoots();

QStringList allRoots();

QStringList findRustStoresIn(const QString &root);

bool bindStoreSlug(AccountIdentity *identity, const QString &storeSlug);

QStringList findCaseVariantStoreSlugs(const AccountIdentity &identity);

QString delegatedHomeserverStoreSlug(const AccountIdentity &identity);

}
