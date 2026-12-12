#pragma once

#include "backup/BackupManifest.h"

#include <QByteArray>
#include <QString>

#include <functional>

// Writes the recovery bundle: the encrypted key export and optional portable
// settings are staged in a private directory, the manifest is built from the
// completed entries, and the ZIP is committed over the destination only once
// the whole bundle is ready.
namespace backup {

enum class WriteStatus {
    Ok,
    InvalidRequest,
    TargetExists,
    TargetChanged,
    SymlinkRefused,
    StagingFailed,
    KeyExportFailed,
    SettingsRejected,
    ManifestFailed,
    StagingReplaced,
    TemporaryChanged,
    WriteFailed,
    FlushFailed,
    RenameFailed,
};

struct TargetSnapshot
{
    bool exists = false;
    QByteArray identity;
};

// Capture the destination when the user confirms overwrite (or confirms it is
// absent). writeBundle never turns a later file into overwrite consent.
bool snapshotTarget(const QString &path, TargetSnapshot *snapshot,
                    QString *error = nullptr);

// Publishes a completed staging file: the expected snapshot is rechecked
// immediately before the commit, consent to replace a snapshotted file is a
// single atomic rename (never an unlink first), and without consent the
// publish is exclusive so a late-created target is never overwritten.
bool publishCompletedFile(const QString &tempPath, const QString &targetPath,
                          const TargetSnapshot &expectedTarget, bool expectedTargetSet,
                          bool overwrite, QString *error = nullptr);

struct WriteRequest {
    QString targetPath;
    TargetSnapshot expectedTarget;
    bool expectedTargetSet = false;
    QString createdAt;
    QString appVersion;
    Scope scope = Scope::AllRooms;
    qint64 selectedRoomCount = 0;
    QByteArray settings;
    bool overwrite = false;
    // Writes the SDK's encrypted key export to path. The caller must use the
    // SDK's strict staging route; path is already inside private staging.
    std::function<bool(const QString &path, QString *error)> writeKeys;
    std::function<bool()> keepGoing;
#ifdef LIGHTNING_BACKUP_TEST
    // Runs after staging and checks, immediately before publication.
    std::function<void()> beforePublish;
    // Runs after the publication source has been verified and immediately
    // before it is committed to the target.
    std::function<void()> beforePublishCommit;
    // Runs after a staged entry has been verified and immediately before it is
    // removed.
    std::function<void(const QString &name)> beforeEntryRemoval;
    // Runs after staged entries are checked, immediately before the final
    // staging-directory removal.
    std::function<void()> beforeStagingRemoval;
#endif
};

struct WriteResult {
    WriteStatus status = WriteStatus::InvalidRequest;
    QString error;
    bool targetExisted = false;
    bool cleanupFailed = false;
};

WriteResult writeBundle(const WriteRequest &request);

#ifdef LIGHTNING_BACKUP_TEST
namespace testing {
enum class Fault { None, DiskFull, Flush, Rename, Permissions, StagingAcquire };
void setFault(Fault fault);
bool verifyPrivatePermissions(const QString &path, bool directory);
}
#endif

}
