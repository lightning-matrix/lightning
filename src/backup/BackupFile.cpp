#include "backup/BackupFile.h"

#include "app/LogExport.h"
#include "settings/SettingsPortable.h"

#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include <aclapi.h>
#include <io.h>
#include <windows.h>
#endif

namespace backup {

namespace {

constexpr auto kStagingPrefix = ".lightning-backup-";

#ifdef LIGHTNING_BACKUP_TEST
testing::Fault g_fault = testing::Fault::None;
#endif

struct DirectoryIdentity
{
    bool valid = false;
#ifdef Q_OS_WIN
    DWORD volume = 0;
    DWORD indexHigh = 0;
    DWORD indexLow = 0;
#else
    quint64 device = 0;
    quint64 inode = 0;
#endif
};

using FileIdentity = DirectoryIdentity;

const QString &manifestName()
{
    static const QString name = QString::fromLatin1(kManifestEntryName);
    return name;
}

const QString &keysName()
{
    static const QString name = QString::fromLatin1(kRoomKeysEntryName);
    return name;
}

const QString &settingsName()
{
    static const QString name = QString::fromLatin1(kSettingsEntryName);
    return name;
}

bool cancelled(const WriteRequest &request)
{
    return request.keepGoing && !request.keepGoing();
}

#ifdef Q_OS_WIN
bool currentUserSid(std::vector<BYTE> *storage, PSID *sid)
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        CloseHandle(token);
        return false;
    }
    storage->resize(size);
    const bool ok = GetTokenInformation(token, TokenUser, storage->data(), size, &size) != 0;
    CloseHandle(token);
    if (!ok)
        return false;
    *sid = reinterpret_cast<TOKEN_USER *>(storage->data())->User.Sid;
    return true;
}

bool applyOwnerOnlyAcl(HANDLE handle)
{
    std::vector<BYTE> storage;
    PSID sid = nullptr;
    if (!currentUserSid(&storage, &sid))
        return false;

    EXPLICIT_ACCESSW access{};
    access.grfAccessPermissions = GENERIC_ALL;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);

    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &access, nullptr, &acl) != ERROR_SUCCESS)
        return false;

    SECURITY_DESCRIPTOR descriptor{};
    const bool described = InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION)
        && SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE)
        && SetSecurityDescriptorOwner(&descriptor, sid, FALSE);
    const DWORD result = described
        ? SetSecurityInfo(handle, SE_FILE_OBJECT,
                          OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION
                              | PROTECTED_DACL_SECURITY_INFORMATION,
                          sid, nullptr, acl, nullptr)
        : ERROR_INVALID_PARAMETER;
    LocalFree(acl);
    return result == ERROR_SUCCESS;
}

bool verifyOwnerOnlyAcl(HANDLE handle)
{
    std::vector<BYTE> storage;
    PSID sid = nullptr;
    if (!currentUserSid(&storage, &sid))
        return false;

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetSecurityInfo(handle, SE_FILE_OBJECT,
                        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
                        &dacl, nullptr, &descriptor)
        != ERROR_SUCCESS)
        return false;

    bool ok = owner && EqualSid(owner, sid) && dacl && dacl->AceCount == 1;
    if (ok) {
        LPVOID raw = nullptr;
        ok = GetAce(dacl, 0, &raw) != 0;
        if (ok) {
            const auto *ace = static_cast<const ACCESS_ALLOWED_ACE *>(raw);
            ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE
                && EqualSid(reinterpret_cast<PSID>(
                                const_cast<DWORD *>(&ace->SidStart)),
                            sid);
        }
    }
    LocalFree(descriptor);
    return ok;
}
#endif

[[maybe_unused]] bool applyPrivatePermissions(const QString &path, bool directory)
{
#ifdef Q_OS_UNIX
    const mode_t mode = directory ? 0700 : 0600;
    if (::chmod(QFile::encodeName(path).constData(), mode) != 0)
        return false;
    struct stat st;
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return false;
    return st.st_uid == ::geteuid() && (st.st_mode & 0777) == mode;
#elif defined(Q_OS_WIN)
    const std::wstring wide = path.toStdWString();
    const DWORD flags = directory ? FILE_FLAG_BACKUP_SEMANTICS : 0;
    HANDLE handle = CreateFileW(wide.c_str(),
                                READ_CONTROL | FILE_READ_ATTRIBUTES | WRITE_DAC | WRITE_OWNER,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    const bool ok = applyOwnerOnlyAcl(handle) && verifyOwnerOnlyAcl(handle);
    CloseHandle(handle);
    return ok;
#else
    const auto permissions = directory
        ? (QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)
        : (QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return QFile::setPermissions(path, permissions);
#endif
}

bool nodeIdentity(const QString &path, DirectoryIdentity *identity, bool follow)
{
#ifdef Q_OS_UNIX
    struct stat st;
    const int result = follow ? ::stat(QFile::encodeName(path).constData(), &st)
                              : ::lstat(QFile::encodeName(path).constData(), &st);
    if (result != 0)
        return false;
    identity->device = quint64(st.st_dev);
    identity->inode = quint64(st.st_ino);
    identity->valid = true;
    return true;
#elif defined(Q_OS_WIN)
    const std::wstring wide = path.toStdWString();
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (!follow)
        flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE handle = CreateFileW(wide.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(handle, &info) != 0;
    CloseHandle(handle);
    if (!ok)
        return false;
    identity->volume = info.dwVolumeSerialNumber;
    identity->indexHigh = info.nFileIndexHigh;
    identity->indexLow = info.nFileIndexLow;
    identity->valid = true;
    return true;
#else
    Q_UNUSED(path);
    Q_UNUSED(identity);
    Q_UNUSED(follow);
    return false;
#endif
}

bool directoryIdentity(const QString &path, DirectoryIdentity *identity)
{
    return nodeIdentity(path, identity, true);
}

bool fileIdentityFromPath(const QString &path, FileIdentity *identity)
{
    return nodeIdentity(path, identity, false);
}

bool fileIdentityFromHandle(int fd, FileIdentity *identity)
{
#ifdef Q_OS_UNIX
    struct stat st;
    if (::fstat(fd, &st) != 0)
        return false;
    identity->device = quint64(st.st_dev);
    identity->inode = quint64(st.st_ino);
    identity->valid = true;
    return true;
#elif defined(Q_OS_WIN)
    HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info))
        return false;
    identity->volume = info.dwVolumeSerialNumber;
    identity->indexHigh = info.nFileIndexHigh;
    identity->indexLow = info.nFileIndexLow;
    identity->valid = true;
    return true;
#else
    Q_UNUSED(fd);
    Q_UNUSED(identity);
    return false;
#endif
}

#ifdef Q_OS_UNIX
bool fileIdentityAt(int dirFd, const QString &leaf, FileIdentity *identity)
{
    struct stat st;
    if (::fstatat(dirFd, QFile::encodeName(leaf).constData(), &st, AT_SYMLINK_NOFOLLOW) != 0)
        return false;
    identity->device = quint64(st.st_dev);
    identity->inode = quint64(st.st_ino);
    identity->valid = true;
    return true;
}
#endif

QByteArray encodeIdentity(const FileIdentity &identity)
{
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << quint8(1);
#ifdef Q_OS_WIN
    stream << quint32(identity.volume) << quint32(identity.indexHigh)
           << quint32(identity.indexLow);
#else
    stream << identity.device << identity.inode;
#endif
    return bytes;
}

bool decodeIdentity(const QByteArray &bytes, FileIdentity *identity)
{
    QDataStream stream(bytes);
    stream.setVersion(QDataStream::Qt_6_0);
    quint8 version = 0;
    stream >> version;
    if (version != 1)
        return false;
#ifdef Q_OS_WIN
    quint32 volume = 0;
    quint32 indexHigh = 0;
    quint32 indexLow = 0;
    stream >> volume >> indexHigh >> indexLow;
    identity->volume = volume;
    identity->indexHigh = indexHigh;
    identity->indexLow = indexLow;
#else
    stream >> identity->device >> identity->inode;
#endif
    if (stream.status() != QDataStream::Ok)
        return false;
    identity->valid = true;
    return true;
}

bool sameIdentity(const DirectoryIdentity &a, const DirectoryIdentity &b)
{
    if (!a.valid || !b.valid)
        return false;
#ifdef Q_OS_WIN
    return a.volume == b.volume && a.indexHigh == b.indexHigh && a.indexLow == b.indexLow;
#else
    return a.device == b.device && a.inode == b.inode;
#endif
}

#ifdef Q_OS_UNIX
bool writeAllFd(int fd, const QByteArray &bytes)
{
    qint64 written = 0;
    while (written < bytes.size()) {
        const ssize_t n =
            ::write(fd, bytes.constData() + written, size_t(bytes.size() - written));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        written += n;
    }
    return true;
}

bool readAllFd(int fd, qint64 maxBytes, QByteArray *out)
{
    QByteArray data;
    char buffer[64 * 1024];
    qint64 total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return false;
        if (n == 0)
            break;
        total += n;
        if (total > maxBytes)
            return false;
        data.append(buffer, int(n));
    }
    *out = data;
    return true;
}

void identityFromStat(const struct stat &st, FileIdentity *identity)
{
    identity->device = quint64(st.st_dev);
    identity->inode = quint64(st.st_ino);
    identity->valid = true;
}
#endif

#ifndef Q_OS_UNIX
bool writeAll(QIODevice &device, const QByteArray &bytes)
{
    qint64 written = 0;
    while (written < bytes.size()) {
        const qint64 n = device.write(bytes.constData() + written, bytes.size() - written);
        if (n <= 0)
            return false;
        written += n;
    }
    return true;
}
#endif

struct StagingState
{
    QString directory;
    DirectoryIdentity identity;
    QHash<QString, FileIdentity> entries;
#ifdef LIGHTNING_BACKUP_TEST
    std::function<void()> beforePublishCommit;
    std::function<void(const QString &)> beforeEntryRemoval;
    std::function<void()> beforeRemove;
#endif
#ifdef Q_OS_UNIX
    int dirFd = -1;
    int parentFd = -1;
    QString leaf;
    ~StagingState()
    {
        if (dirFd >= 0)
            ::close(dirFd);
        if (parentFd >= 0)
            ::close(parentFd);
    }
#endif
};

bool stagingUnchanged(const StagingState &state)
{
    if (state.directory.isEmpty())
        return false;
#ifdef Q_OS_UNIX
    FileIdentity fdIdentity;
    if (state.dirFd < 0 || !fileIdentityFromHandle(state.dirFd, &fdIdentity)
        || !sameIdentity(fdIdentity, state.identity))
        return false;
    FileIdentity leafIdentity;
    if (state.parentFd < 0 || !fileIdentityAt(state.parentFd, state.leaf, &leafIdentity)
        || !sameIdentity(leafIdentity, state.identity))
        return false;
#endif
    DirectoryIdentity current;
    return directoryIdentity(state.directory, &current)
        && sameIdentity(state.identity, current);
}

bool entryUnchanged(const StagingState &state, const QString &name)
{
    const auto it = state.entries.constFind(name);
    if (it == state.entries.constEnd())
        return false;
    FileIdentity current;
#ifdef Q_OS_UNIX
    if (!fileIdentityAt(state.dirFd, name, &current))
        return false;
#else
    if (!fileIdentityFromPath(QDir(state.directory).filePath(name), &current))
        return false;
#endif
    return sameIdentity(it.value(), current);
}

void rememberEntry(StagingState *state, const QString &name, const QString &path)
{
    FileIdentity identity;
#ifdef Q_OS_UNIX
    if (!fileIdentityAt(state->dirFd, name, &identity))
        return;
#else
    if (!fileIdentityFromPath(path, &identity))
        return;
#endif
    state->entries.insert(name, identity);
}

bool writeStagedFile(StagingState &state, const QString &name, const QByteArray &bytes,
                     FileIdentity *identity)
{
#ifdef Q_OS_UNIX
    if (!stagingUnchanged(state))
        return false;
    const QByteArray leaf = QFile::encodeName(name);
    int fd = ::openat(state.dirFd, leaf.constData(),
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    struct stat st{};
    bool ok = ::fchmod(fd, 0600) == 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
        && (st.st_mode & 0777) == 0600;
    if (ok) {
        identityFromStat(st, identity);
        ok = writeAllFd(fd, bytes) && ::fsync(fd) == 0;
    }
    ::close(fd);
    if (!ok) {
        FileIdentity current;
        if (identity->valid && fileIdentityAt(state.dirFd, name, &current)
            && sameIdentity(*identity, current))
            ::unlinkat(state.dirFd, leaf.constData(), 0);
        return false;
    }
    return true;
#else
    const QString path = QDir(state.directory).filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    if (!applyPrivatePermissions(path, false)) {
        file.close();
        QFile::remove(path);
        return false;
    }
    bool ok = true;
    qint64 written = 0;
    while (written < bytes.size()) {
        const qint64 n = file.write(bytes.constData() + written, bytes.size() - written);
        if (n <= 0) {
            ok = false;
            break;
        }
        written += n;
    }
    ok = ok && file.flush();
    file.close();
    if (!ok || !fileIdentityFromPath(path, identity)) {
        QFile::remove(path);
        return false;
    }
    return true;
#endif
}

bool readStagedFile(const StagingState &state, const QString &name,
                    const FileIdentity &expected, qint64 maxBytes, QByteArray *out)
{
#ifdef Q_OS_UNIX
    if (!entryUnchanged(state, name))
        return false;
    const QByteArray leaf = QFile::encodeName(name);
    int fd = ::openat(state.dirFd, leaf.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st{};
    FileIdentity current;
    bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    if (ok) {
        identityFromStat(st, &current);
        ok = sameIdentity(current, expected);
    }
    if (ok)
        ok = readAllFd(fd, maxBytes, out);
    ::close(fd);
    return ok;
#else
    if (!entryUnchanged(state, name))
        return false;
    const QString path = QDir(state.directory).filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray bytes = file.read(maxBytes + 1);
    const bool ok = file.error() == QFileDevice::NoError && bytes.size() <= maxBytes;
    file.close();
    if (!ok)
        return false;
    FileIdentity current;
    if (!fileIdentityFromPath(path, &current) || !sameIdentity(current, expected))
        return false;
    *out = bytes;
    return true;
#endif
}

#ifdef Q_OS_WIN
HANDLE openVerifiedHandle(const QString &path, bool directory, const FileIdentity &expected,
                          DWORD access);
bool removeVerifiedHandle(HANDLE handle);
bool removeVerifiedPath(const QString &path, const FileIdentity &identity, bool directory);
#endif

bool removeStaging(StagingState &state)
{
    if (state.directory.isEmpty())
        return true;
    if (!stagingUnchanged(state))
        return false;
    bool ok = true;
    for (auto it = state.entries.constBegin(); it != state.entries.constEnd(); ++it) {
#ifdef Q_OS_UNIX
        FileIdentity current;
        const QByteArray leaf = QFile::encodeName(it.key());
        if (!fileIdentityAt(state.dirFd, it.key(), &current)) {
            continue;
        }
        if (!sameIdentity(it.value(), current)) {
            ok = false;
            continue;
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (state.beforeEntryRemoval)
            state.beforeEntryRemoval(it.key());
#endif
        if (::unlinkat(state.dirFd, leaf.constData(), 0) != 0)
            ok = false;
#else
        const QString path = QDir(state.directory).filePath(it.key());
#ifdef Q_OS_WIN
        HANDLE handle = openVerifiedHandle(path, false, it.value(), DELETE);
        if (handle == INVALID_HANDLE_VALUE) {
            const QFileInfo info(path);
            if (info.exists() || info.isSymLink())
                ok = false;
            continue;
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (state.beforeEntryRemoval)
            state.beforeEntryRemoval(it.key());
#endif
        if (!removeVerifiedHandle(handle))
            ok = false;
        CloseHandle(handle);
#else
        FileIdentity current;
        if (!fileIdentityFromPath(path, &current)) {
            const QFileInfo info(path);
            if (info.exists() || info.isSymLink())
                ok = false;
            continue;
        }
        if (!sameIdentity(it.value(), current)) {
            ok = false;
            continue;
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (state.beforeEntryRemoval)
            state.beforeEntryRemoval(it.key());
#endif
        if (!QFile::remove(path))
            ok = false;
#endif
#endif
    }
    if (!ok)
        return false;
#ifdef LIGHTNING_BACKUP_TEST
    if (state.beforeRemove)
        state.beforeRemove();
#endif
    if (!stagingUnchanged(state))
        return false;
#ifdef Q_OS_UNIX
    return state.parentFd >= 0
        && ::unlinkat(state.parentFd, QFile::encodeName(state.leaf).constData(), AT_REMOVEDIR)
        == 0;
#elif defined(Q_OS_WIN)
    return removeVerifiedPath(state.directory, state.identity, true);
#else
    return QDir().rmdir(state.directory);
#endif
}

bool validTarget(const WriteRequest &request, bool *existed, FileIdentity *identity,
                 WriteResult *result)
{
    if (request.targetPath.isEmpty()) {
        result->status = WriteStatus::InvalidRequest;
        result->error = QStringLiteral("invalid_path");
        return false;
    }
    const QFileInfo target(request.targetPath);
    if (target.fileName().isEmpty()) {
        result->status = WriteStatus::InvalidRequest;
        result->error = QStringLiteral("invalid_path");
        return false;
    }
    if (target.isSymLink()) {
        result->status = WriteStatus::SymlinkRefused;
        result->error = QStringLiteral("symlink_target");
        return false;
    }
    if (!request.expectedTargetSet) {
        result->status = WriteStatus::InvalidRequest;
        result->error = QStringLiteral("expected_target");
        return false;
    }
    *existed = request.expectedTarget.exists;
    const bool currentExists = target.exists();
    if (request.expectedTarget.exists) {
        if (!request.overwrite) {
            result->status = currentExists ? WriteStatus::TargetExists
                                           : WriteStatus::TargetChanged;
            result->error = currentExists ? QStringLiteral("target_exists")
                                          : QStringLiteral("target_changed");
            return false;
        }
        if (!currentExists || !target.isFile()) {
            result->status = WriteStatus::TargetChanged;
            result->error = QStringLiteral("target_changed");
            return false;
        }
        FileIdentity expected;
        FileIdentity current;
        if (!decodeIdentity(request.expectedTarget.identity, &expected)) {
            result->status = WriteStatus::InvalidRequest;
            result->error = QStringLiteral("expected_target");
            return false;
        }
        if (!fileIdentityFromPath(request.targetPath, &current)
            || !sameIdentity(current, expected)) {
            result->status = WriteStatus::TargetChanged;
            result->error = QStringLiteral("target_changed");
            return false;
        }
        *existed = true;
        *identity = expected;
    } else {
        if (currentExists) {
            result->status = WriteStatus::TargetExists;
            result->error = QStringLiteral("target_exists");
            return false;
        }
        *existed = false;
    }
    const QFileInfo parent(target.absolutePath());
    if (!parent.isDir()) {
        result->status = WriteStatus::StagingFailed;
        result->error = QStringLiteral("no_parent");
        return false;
    }
    return true;
}

bool validSettings(const QByteArray &settings, QString *error)
{
    if (settings.size() > kMaxSettingsBytes) {
        *error = QStringLiteral("settings_too_large");
        return false;
    }
    const settingsport::ParseResult parsed = settingsport::parseDocument(settings);
    if (!parsed.ok) {
        *error = parsed.error.isEmpty() ? QStringLiteral("settings_invalid") : parsed.error;
        return false;
    }
    if (parsed.newerVersion || !parsed.rejected.isEmpty() || !parsed.unknown.isEmpty()
        || !parsed.shortcutsRejected.isEmpty()) {
        *error = QStringLiteral("settings_not_allowed");
        return false;
    }
    return true;
}

bool buildManifestBytes(const WriteRequest &request, const QByteArray &keys,
                        const QByteArray &settings, QByteArray *out)
{
    Manifest manifest;
    manifest.createdAt = request.createdAt.isEmpty()
        ? QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)
        : request.createdAt;
    manifest.appVersion = request.appVersion;
    manifest.scope = request.scope;
    manifest.selectedRoomCount = request.scope == Scope::AllRooms ? 0
                                                                  : request.selectedRoomCount;
    manifest.omissions = { Omission::MessageBodies, Omission::Media };
    if (settings.isEmpty())
        manifest.omissions.append(Omission::Settings);
    if (manifest.scope == Scope::SelectedRooms)
        manifest.omissions.append(Omission::UnselectedRooms);

    Entry entry;
    if (!makeEntry(keysName(), keys, &entry))
        return false;
    manifest.entries.append(entry);
    if (!settings.isEmpty()) {
        if (!makeEntry(settingsName(), settings, &entry))
            return false;
        manifest.entries.append(entry);
    }

    *out = buildManifest(manifest, nullptr);
    return !out->isEmpty();
}

bool strictZipCheck(const QByteArray &zip)
{
    lightning::logexport::ZipLimits limits;
    limits.maxArchiveBytes = kMaxBundleBytes;
    limits.maxEntryBytes = kMaxKeyExportBytes;
    limits.maxTotalBytes = kMaxBundleBytes;
    limits.maxEntries = 3;
    limits.allowedNames = { manifestName(), keysName(), settingsName() };
    limits.requiredNames = { manifestName(), keysName() };
    limits.perEntryBytes.insert(manifestName(), kMaxManifestBytes);
    limits.perEntryBytes.insert(keysName(), kMaxKeyExportBytes);
    limits.perEntryBytes.insert(settingsName(), kMaxSettingsBytes);

    bool ok = false;
    const QList<lightning::logexport::ZipEntry> entries =
        lightning::logexport::readZip(zip, limits, nullptr, &ok);
    if (!ok || entries.size() < 2)
        return false;

    QByteArray manifestBytes;
    QByteArray keyBytes;
    QByteArray settingsBytes;
    for (const lightning::logexport::ZipEntry &entry : entries) {
        if (entry.name == manifestName())
            manifestBytes = entry.data;
        else if (entry.name == keysName())
            keyBytes = entry.data;
        else if (entry.name == settingsName())
            settingsBytes = entry.data;
        else
            return false;
    }
    const ParseResult parsed = parseManifest(manifestBytes);
    if (!parsed.ok || keyBytes.isEmpty())
        return false;
    bool hasKeys = false;
    bool hasSettings = false;
    for (const Entry &entry : parsed.manifest.entries) {
        const QByteArray *data = nullptr;
        if (entry.name == keysName()) {
            data = &keyBytes;
            hasKeys = true;
        } else if (entry.name == settingsName()) {
            data = &settingsBytes;
            hasSettings = true;
        } else {
            return false;
        }
        if (data->isEmpty() || !entryMatches(entry, *data))
            return false;
    }
    return hasKeys && hasSettings == !settingsBytes.isEmpty();
}

#if !defined(Q_OS_UNIX) && !defined(Q_OS_WIN)
bool replaceFile(const QString &from, const QString &to)
{
    return QFile::rename(from, to);
}

bool exclusivePublish(const QString &from, const QString &to, WriteStatus *status)
{
    if (QFileInfo::exists(to)) {
        *status = WriteStatus::TargetExists;
        return false;
    }
    if (!QFile::rename(from, to)) {
        *status = WriteStatus::RenameFailed;
        return false;
    }
    return true;
}
#endif

#ifdef Q_OS_WIN
// A pathname is only a name; hold the verified object so the commit and the
// cleanup act on the bytes that were checked, not on a late substitute.
HANDLE openVerifiedHandle(const QString &path, bool directory, const FileIdentity &expected,
                          DWORD access)
{
    const std::wstring wide = path.toStdWString();
    DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT;
    if (directory)
        flags |= FILE_FLAG_BACKUP_SEMANTICS;
    HANDLE handle = CreateFileW(wide.c_str(), access, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION info{};
    FileIdentity current;
    const bool ok = GetFileInformationByHandle(handle, &info) != 0;
    if (ok) {
        current.volume = info.dwVolumeSerialNumber;
        current.indexHigh = info.nFileIndexHigh;
        current.indexLow = info.nFileIndexLow;
        current.valid = true;
    }
    if (!ok || !sameIdentity(current, expected)) {
        CloseHandle(handle);
        return INVALID_HANDLE_VALUE;
    }
    return handle;
}

bool renameVerifiedHandle(HANDLE handle, const QString &to, bool replace, DWORD *error)
{
    const std::wstring wide =
        QDir::toNativeSeparators(QFileInfo(to).absoluteFilePath()).toStdWString();
    const DWORD nameBytes = DWORD(wide.size() * sizeof(wchar_t));
    std::vector<BYTE> buffer(sizeof(FILE_RENAME_INFO) + nameBytes);
    auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
    std::memset(info, 0, buffer.size());
    info->ReplaceIfExists = replace ? TRUE : FALSE;
    info->RootDirectory = nullptr;
    info->FileNameLength = nameBytes;
    std::memcpy(info->FileName, wide.data(), nameBytes);
    if (SetFileInformationByHandle(handle, FileRenameInfo, info, DWORD(buffer.size())))
        return true;
    if (error)
        *error = GetLastError();
    return false;
}

bool removeVerifiedHandle(HANDLE handle)
{
    FILE_DISPOSITION_INFO info{};
    info.DeleteFile = TRUE;
    return SetFileInformationByHandle(handle, FileDispositionInfo, &info, sizeof(info)) != 0;
}

bool removeVerifiedPath(const QString &path, const FileIdentity &identity, bool directory)
{
    HANDLE handle = openVerifiedHandle(path, directory, identity, DELETE);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    const bool removed = removeVerifiedHandle(handle);
    CloseHandle(handle);
    return removed;
}
#endif

class AtomicDestination
{
public:
    AtomicDestination(QString target, bool overwrite, bool targetExisted,
                      const FileIdentity &targetIdentity, StagingState &staging)
        : m_target(std::move(target))
        , m_targetIdentity(targetIdentity)
        , m_staging(&staging)
        , m_replace(overwrite && targetExisted)
    {
    }
    ~AtomicDestination() { cancel(); }
    AtomicDestination(const AtomicDestination &) = delete;
    AtomicDestination &operator=(const AtomicDestination &) = delete;

    bool open()
    {
        m_targetLeaf = QFileInfo(m_target).fileName();
#ifdef Q_OS_UNIX
        if (!stagingUnchanged(*m_staging)) {
            m_error = QStringLiteral("staging_changed");
            return false;
        }
        for (int attempt = 0; attempt < 32; ++attempt) {
            m_tempLeaf = QStringLiteral(".destination.tmp-%1")
                             .arg(QString::number(
                                 QRandomGenerator::global()->generate64(), 36));
            const QByteArray leaf = QFile::encodeName(m_tempLeaf);
            m_fd = ::openat(m_staging->dirFd, leaf.constData(),
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (m_fd >= 0)
                break;
            if (errno != EEXIST)
                break;
        }
        if (m_fd < 0) {
            m_error = QStringLiteral("open");
            return false;
        }
        m_open = true;
        struct stat st{};
        bool ok = ::fstat(m_fd, &st) == 0 && S_ISREG(st.st_mode);
        if (ok)
            identityFromStat(st, &m_tempIdentity);
        ok = ok && ::fchmod(m_fd, 0600) == 0 && ::fstat(m_fd, &st) == 0
            && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600;
        if (ok)
            identityFromStat(st, &m_tempIdentity);
#ifdef LIGHTNING_BACKUP_TEST
        if (ok && g_fault == testing::Fault::Permissions)
            ok = false;
#endif
        if (!ok) {
            m_error = QStringLiteral("permissions");
            closeFd();
            removeTempEntry();
            m_open = false;
            return false;
        }
#else
        m_temp = QDir(m_staging->directory)
                     .filePath(QStringLiteral(".destination.tmp-XXXXXX"));
        m_file.setFileTemplate(m_temp);
        m_file.setAutoRemove(false);
        if (!m_file.open()) {
            m_error = QStringLiteral("open");
            return false;
        }
        m_open = true;
        m_temp = m_file.fileName();
        if (!fileIdentityFromHandle(m_file.handle(), &m_tempIdentity)) {
            m_error = QStringLiteral("identity");
            m_file.close();
            QFile::remove(m_temp);
            m_open = false;
            m_temp.clear();
            return false;
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (g_fault == testing::Fault::Permissions) {
            m_error = QStringLiteral("permissions");
            cancel();
            return false;
        }
#endif
        if (!applyPrivatePermissions(m_temp, false)) {
            m_error = QStringLiteral("permissions");
            cancel();
            return false;
        }
#endif
        return true;
    }

    const QString &error() const { return m_error; }

    bool write(const QByteArray &bytes)
    {
#ifdef Q_OS_UNIX
        return writeAllFd(m_fd, bytes);
#else
        return writeAll(m_file, bytes);
#endif
    }

    bool flush()
    {
#ifdef Q_OS_UNIX
        if (::fsync(m_fd) != 0)
            return false;
        FileIdentity current;
        return fileIdentityFromHandle(m_fd, &current)
            && sameIdentity(current, m_tempIdentity);
#else
        if (!m_file.flush())
            return false;
#ifdef Q_OS_WIN
        if (FlushFileBuffers(reinterpret_cast<HANDLE>(_get_osfhandle(m_file.handle()))) == 0)
            return false;
#endif
        FileIdentity current;
        if (!fileIdentityFromHandle(m_file.handle(), &current)
            || !sameIdentity(current, m_tempIdentity))
            return false;
        m_file.close();
        return true;
#endif
    }

    bool preparePublish()
    {
#ifdef Q_OS_UNIX
        if (!stagingUnchanged(*m_staging)) {
            m_error = QStringLiteral("staging_changed");
            return false;
        }
        FileIdentity current;
        if (m_fd < 0 || !fileIdentityFromHandle(m_fd, &current)
            || !sameIdentity(current, m_tempIdentity))
            return false;
        FileIdentity source;
        if (!fileIdentityAt(m_staging->dirFd, m_tempLeaf, &source)
            || !sameIdentity(source, m_tempIdentity))
            return false;
        for (int attempt = 0; attempt < 32; ++attempt) {
            m_publishLeaf = QStringLiteral(".publish.tmp-%1")
                                .arg(QString::number(
                                    QRandomGenerator::global()->generate64(), 36));
            const QByteArray target = QFile::encodeName(m_publishLeaf);
            if (::linkat(m_staging->dirFd, QFile::encodeName(m_tempLeaf).constData(),
                         m_staging->dirFd, target.constData(), 0)
                == 0) {
                FileIdentity linked;
                if (fileIdentityAt(m_staging->dirFd, m_publishLeaf, &linked)
                    && sameIdentity(linked, m_tempIdentity))
                    return true;
                ::unlinkat(m_staging->dirFd, target.constData(), 0);
            }
            if (errno != EEXIST) {
                m_publishLeaf.clear();
                return false;
            }
        }
        m_publishLeaf.clear();
        return false;
#else
        if (!temporaryUnchanged())
            return false;
        for (int attempt = 0; attempt < 32; ++attempt) {
            m_publishLeaf = QStringLiteral(".publish.tmp-%1")
                                .arg(QString::number(
                                    QRandomGenerator::global()->generate64(), 36));
            const QString publishPath =
                QDir(m_staging->directory).filePath(m_publishLeaf);
            std::error_code error;
            std::filesystem::create_hard_link(
                QFileInfo(m_temp).filesystemAbsoluteFilePath(),
                QFileInfo(publishPath).filesystemAbsoluteFilePath(), error);
            if (error)
                continue;
            FileIdentity linked;
            if (fileIdentityFromPath(publishPath, &linked)
                && sameIdentity(linked, m_tempIdentity))
                return true;
        }
        m_publishLeaf.clear();
        return false;
#endif
    }

    bool publish(WriteStatus *status)
    {
        if (!m_open)
            return false;
#ifdef Q_OS_UNIX
        if (!stagingUnchanged(*m_staging)) {
            *status = WriteStatus::TemporaryChanged;
            return false;
        }
        FileIdentity current;
        if (m_fd < 0 || !fileIdentityFromHandle(m_fd, &current)
            || !sameIdentity(current, m_tempIdentity) || m_publishLeaf.isEmpty()) {
            *status = WriteStatus::TemporaryChanged;
            return false;
        }
        FileIdentity linked;
        if (!fileIdentityAt(m_staging->dirFd, m_publishLeaf, &linked)
            || !sameIdentity(linked, m_tempIdentity)) {
            *status = WriteStatus::TemporaryChanged;
            return false;
        }
        const QByteArray protectedLeaf = QFile::encodeName(m_publishLeaf);
        const QByteArray targetLeaf = QFile::encodeName(m_targetLeaf);
        if (m_replace) {
            FileIdentity currentTarget;
            if (!fileIdentityAt(m_staging->parentFd, m_targetLeaf, &currentTarget)
                || !sameIdentity(currentTarget, m_targetIdentity)) {
                *status = WriteStatus::TargetChanged;
                return false;
            }
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (m_staging->beforePublishCommit)
            m_staging->beforePublishCommit();
#endif
        if (m_replace) {
            if (::renameat(m_staging->dirFd, protectedLeaf.constData(), m_staging->parentFd,
                           targetLeaf.constData())
                != 0) {
                *status = WriteStatus::RenameFailed;
                return false;
            }
        } else {
#ifdef Q_OS_LINUX
            const QByteArray sourcePath =
                QByteArrayLiteral("/proc/self/fd/") + QByteArray::number(m_fd);
            if (::linkat(AT_FDCWD, sourcePath.constData(), m_staging->parentFd,
                         targetLeaf.constData(), AT_SYMLINK_FOLLOW)
                != 0) {
                *status = errno == EEXIST ? WriteStatus::TargetExists
                                          : WriteStatus::WriteFailed;
                return false;
            }
#else
            if (::linkat(m_staging->dirFd, protectedLeaf.constData(), m_staging->parentFd,
                         targetLeaf.constData(), 0)
                != 0) {
                *status = errno == EEXIST ? WriteStatus::TargetExists
                                          : WriteStatus::WriteFailed;
                return false;
            }
#endif
        }
        removeTempEntry();
        ::fsync(m_staging->parentFd);
        closeFd();
        m_published = true;
        return true;
#else
        if (m_file.isOpen())
            m_file.close();
        if (!temporaryUnchanged() || m_publishLeaf.isEmpty()) {
            *status = WriteStatus::TemporaryChanged;
            return false;
        }
        const QString publishPath = QDir(m_staging->directory).filePath(m_publishLeaf);
#ifdef Q_OS_WIN
        HANDLE source = openVerifiedHandle(publishPath, false, m_tempIdentity, DELETE);
        if (source == INVALID_HANDLE_VALUE) {
            *status = WriteStatus::TemporaryChanged;
            return false;
        }
        if (m_replace) {
            FileIdentity currentTarget;
            if (!fileIdentityFromPath(m_target, &currentTarget)
                || !sameIdentity(currentTarget, m_targetIdentity)) {
                CloseHandle(source);
                *status = WriteStatus::TargetChanged;
                return false;
            }
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (m_staging->beforePublishCommit)
            m_staging->beforePublishCommit();
#endif
        DWORD renameError = 0;
        if (!renameVerifiedHandle(source, m_target, m_replace, &renameError)) {
            CloseHandle(source);
            *status = !m_replace && (renameError == ERROR_ALREADY_EXISTS
                                     || renameError == ERROR_FILE_EXISTS)
                ? WriteStatus::TargetExists
                : WriteStatus::RenameFailed;
            return false;
        }
        CloseHandle(source);
#else
        FileIdentity linked;
        if (!fileIdentityFromPath(publishPath, &linked)
            || !sameIdentity(linked, m_tempIdentity)) {
            *status = WriteStatus::TemporaryChanged;
            return false;
        }
        if (m_replace) {
            FileIdentity currentTarget;
            if (!fileIdentityFromPath(m_target, &currentTarget)
                || !sameIdentity(currentTarget, m_targetIdentity)) {
                *status = WriteStatus::TargetChanged;
                return false;
            }
        }
#ifdef LIGHTNING_BACKUP_TEST
        if (m_staging->beforePublishCommit)
            m_staging->beforePublishCommit();
#endif
        if (m_replace) {
            if (!replaceFile(publishPath, m_target)) {
                *status = WriteStatus::RenameFailed;
                return false;
            }
        } else if (!exclusivePublish(publishPath, m_target, status)) {
            return false;
        }
#endif
        removeOwnedPath(m_temp, m_tempIdentity);
        m_published = true;
        return true;
#endif
    }

    void cancel()
    {
#ifdef Q_OS_UNIX
        closeFd();
        if (m_open && !m_published)
            removeTempEntry();
        m_open = false;
        m_published = false;
        m_tempLeaf.clear();
        m_publishLeaf.clear();
#else
        if (m_file.isOpen())
            m_file.close();
        if (m_open && !m_published) {
            removeOwnedPath(m_temp, m_tempIdentity);
            if (!m_publishLeaf.isEmpty())
                removeOwnedPath(QDir(m_staging->directory).filePath(m_publishLeaf),
                                m_tempIdentity);
        }
        m_open = false;
        m_published = false;
        m_temp.clear();
        m_publishLeaf.clear();
#endif
    }

private:
#ifdef Q_OS_UNIX
    void closeFd()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    void removeOwnedEntry(const QString &leaf, const FileIdentity &identity)
    {
        if (leaf.isEmpty() || !identity.valid)
            return;
        FileIdentity current;
        if (fileIdentityAt(m_staging->dirFd, leaf, &current)
            && sameIdentity(current, identity))
            ::unlinkat(m_staging->dirFd, QFile::encodeName(leaf).constData(), 0);
    }

    void removeTempEntry()
    {
        removeOwnedEntry(m_tempLeaf, m_tempIdentity);
        removeOwnedEntry(m_publishLeaf, m_tempIdentity);
    }
#else
    void removeOwnedPath(const QString &path, const FileIdentity &identity)
    {
        if (path.isEmpty() || !identity.valid)
            return;
#ifdef Q_OS_WIN
        removeVerifiedPath(path, identity, false);
#else
        FileIdentity current;
        if (fileIdentityFromPath(path, &current) && sameIdentity(current, identity))
            QFile::remove(path);
#endif
    }

    bool temporaryUnchanged()
    {
        FileIdentity current;
        if (!fileIdentityFromPath(m_temp, &current))
            return false;
        return sameIdentity(current, m_tempIdentity);
    }
#endif

    QString m_target;
    QString m_targetLeaf;
    QString m_error;
    FileIdentity m_tempIdentity;
    FileIdentity m_targetIdentity;
    StagingState *m_staging = nullptr;
#ifdef Q_OS_UNIX
    int m_fd = -1;
    QString m_tempLeaf;
#else
    QString m_temp;
    QTemporaryFile m_file;
#endif
    QString m_publishLeaf;
    bool m_replace = false;
    bool m_open = false;
    bool m_published = false;
};

WriteResult fail(WriteResult result, StagingState &staging)
{
    if (!staging.directory.isEmpty() && !removeStaging(staging))
        result.cleanupFailed = true;
    return result;
}

}  // namespace

bool snapshotTarget(const QString &path, TargetSnapshot *snapshot, QString *error)
{
    if (!snapshot)
        return false;
    *snapshot = {};
    if (path.isEmpty()) {
        if (error)
            *error = QStringLiteral("invalid_path");
        return false;
    }
    const QFileInfo info(path);
    if (info.isSymLink()) {
        if (error)
            *error = QStringLiteral("symlink_target");
        return false;
    }
    snapshot->exists = info.exists();
    if (!snapshot->exists)
        return true;
    FileIdentity identity;
    if (!fileIdentityFromPath(path, &identity)) {
        if (error)
            *error = QStringLiteral("identity");
        return false;
    }
    snapshot->identity = encodeIdentity(identity);
    return true;
}

bool publishCompletedFile(const QString &tempPath, const QString &targetPath,
                          const TargetSnapshot &expectedTarget, bool expectedTargetSet,
                          bool overwrite, QString *error)
{
    const auto fail = [error](const char *code) {
        if (error)
            *error = QString::fromLatin1(code);
        return false;
    };
    const QFileInfo tempInfo(tempPath);
    if (tempPath.isEmpty() || tempInfo.isSymLink() || !tempInfo.isFile())
        return fail("temporary");
    if (QFileInfo(targetPath).isSymLink())
        return fail("symlink_target");
    bool replace = overwrite;
    if (expectedTargetSet) {
        TargetSnapshot current;
        if (!snapshotTarget(targetPath, &current, error))
            return false;
        if (current.exists != expectedTarget.exists)
            return fail(current.exists ? "target_exists" : "target_changed");
        if (current.exists) {
            if (!overwrite)
                return fail("target_exists");
            if (current.identity != expectedTarget.identity)
                return fail("target_changed");
        }
        replace = overwrite && expectedTarget.exists;
    } else if (!overwrite && QFileInfo::exists(targetPath)) {
        return fail("target_exists");
    }
    if (replace) {
        std::error_code ec;
        std::filesystem::rename(QFile::encodeName(tempPath).constData(),
                                QFile::encodeName(targetPath).constData(), ec);
        return ec ? fail("rename_failed") : true;
    }
#ifdef Q_OS_UNIX
    const QByteArray from = QFile::encodeName(tempPath);
    const QByteArray to = QFile::encodeName(targetPath);
    if (::link(from.constData(), to.constData()) != 0)
        return fail(errno == EEXIST ? "target_exists" : "rename_failed");
    ::unlink(from.constData());
    return true;
#else
    if (QFileInfo::exists(targetPath))
        return fail("target_exists");
    return QFile::rename(tempPath, targetPath) ? true : fail("rename_failed");
#endif
}

WriteResult writeBundle(const WriteRequest &request)
{
    WriteResult result;
    if (!request.writeKeys) {
        result.status = WriteStatus::InvalidRequest;
        result.error = QStringLiteral("no_key_writer");
        return result;
    }
    if (request.appVersion.isEmpty() || request.appVersion.size() > 64) {
        result.status = WriteStatus::InvalidRequest;
        result.error = QStringLiteral("app_version");
        return result;
    }
    if (request.scope == Scope::SelectedRooms
        && (request.selectedRoomCount <= 0
            || request.selectedRoomCount > kMaxSelectedRoomCount)) {
        result.status = WriteStatus::InvalidRequest;
        result.error = QStringLiteral("selected_room_count");
        return result;
    }
    if (request.scope == Scope::AllRooms && request.selectedRoomCount != 0) {
        result.status = WriteStatus::InvalidRequest;
        result.error = QStringLiteral("selected_room_count");
        return result;
    }
    if (!request.settings.isEmpty()) {
        QString error;
        if (!validSettings(request.settings, &error)) {
            result.status = WriteStatus::SettingsRejected;
            result.error = error;
            return result;
        }
    }
    bool targetExisted = false;
    FileIdentity targetIdentity;
    const bool targetOk = validTarget(request, &targetExisted, &targetIdentity, &result);
    result.targetExisted = targetExisted;
    if (!targetOk)
        return result;
    if (cancelled(request)) {
        result.status = WriteStatus::WriteFailed;
        result.error = QStringLiteral("cancelled");
        return result;
    }

    const QFileInfo target(request.targetPath);
    const QString parent = target.absolutePath();
    StagingState staging;
#ifdef Q_OS_UNIX
    staging.parentFd = ::open(QFile::encodeName(parent).constData(), O_RDONLY | O_CLOEXEC);
    if (staging.parentFd < 0) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_parent");
        return result;
    }
    for (int attempt = 0; attempt < 32; ++attempt) {
        staging.leaf = QString::fromLatin1(kStagingPrefix)
            + QString::number(QRandomGenerator::global()->generate64(), 36);
        if (::mkdirat(staging.parentFd, QFile::encodeName(staging.leaf).constData(), 0700) == 0)
            break;
        if (errno != EEXIST) {
            staging.leaf.clear();
            break;
        }
    }
    if (staging.leaf.isEmpty()) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_create");
        return result;
    }
    staging.directory = QDir(parent).filePath(staging.leaf);
#ifdef LIGHTNING_BACKUP_TEST
    if (g_fault == testing::Fault::StagingAcquire) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_acquire");
        result.cleanupFailed = true;
        return result;
    }
#endif
    staging.dirFd = ::openat(staging.parentFd, QFile::encodeName(staging.leaf).constData(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (staging.dirFd < 0) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_open");
        result.cleanupFailed = true;
        return result;
    }
    struct stat st{};
    if (::fstat(staging.dirFd, &st) != 0 || !S_ISDIR(st.st_mode)
        || st.st_uid != ::geteuid()) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_identity");
        result.cleanupFailed = true;
        return result;
    }
    identityFromStat(st, &staging.identity);
    if (::fchmod(staging.dirFd, 0700) != 0 || ::fstat(staging.dirFd, &st) != 0
        || !S_ISDIR(st.st_mode) || (st.st_mode & 0777) != 0700) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_permissions");
        return fail(result, staging);
    }
#else
    QTemporaryDir stagingDir(QDir(parent).filePath(QString::fromLatin1(kStagingPrefix)
                                                   + QStringLiteral("XXXXXX")));
    if (!stagingDir.isValid()) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging");
        return result;
    }
    stagingDir.setAutoRemove(false);
    staging.directory = stagingDir.path();
#ifdef LIGHTNING_BACKUP_TEST
    if (g_fault == testing::Fault::StagingAcquire) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_acquire");
        result.cleanupFailed = true;
        return result;
    }
#endif
    if (!directoryIdentity(staging.directory, &staging.identity)) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_identity");
        result.cleanupFailed = true;
        return result;
    }
    if (!applyPrivatePermissions(staging.directory, true)) {
        result.status = WriteStatus::StagingFailed;
        result.error = QStringLiteral("staging_permissions");
        return fail(result, staging);
    }
#endif
#ifdef LIGHTNING_BACKUP_TEST
    staging.beforePublishCommit = request.beforePublishCommit;
    staging.beforeEntryRemoval = request.beforeEntryRemoval;
    staging.beforeRemove = request.beforeStagingRemoval;
#endif
    if (!stagingUnchanged(staging)) {
        result.status = WriteStatus::StagingReplaced;
        result.error = QStringLiteral("staging_changed");
        return fail(result, staging);
    }

    const QString keyPath = QDir(staging.directory).filePath(keysName());
    QString writerError;
    if (!request.writeKeys(keyPath, &writerError)) {
        if (!stagingUnchanged(staging))
            return fail({ WriteStatus::StagingReplaced, QStringLiteral("staging_changed") },
                        staging);
        rememberEntry(&staging, keysName(), keyPath);
        return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_export") }, staging);
    }
    if (!stagingUnchanged(staging)) {
        result.status = WriteStatus::StagingReplaced;
        result.error = QStringLiteral("staging_changed");
        return fail(result, staging);
    }
    rememberEntry(&staging, keysName(), keyPath);
    if (cancelled(request))
        return fail({ WriteStatus::WriteFailed, QStringLiteral("cancelled") }, staging);

    QByteArray keys;
#ifdef Q_OS_UNIX
    {
        const QByteArray leaf = QFile::encodeName(keysName());
        const int fd =
            ::openat(staging.dirFd, leaf.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_open") }, staging);
        struct stat st{};
        FileIdentity keyIdentity;
        const auto remembered = staging.entries.constFind(keysName());
        bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
        if (ok) {
            identityFromStat(st, &keyIdentity);
            ok = remembered != staging.entries.constEnd()
                && sameIdentity(keyIdentity, remembered.value());
        }
        ok = ok && ::fchmod(fd, 0600) == 0 && ::fstat(fd, &st) == 0
            && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600;
        if (ok) {
            identityFromStat(st, &keyIdentity);
            ok = sameIdentity(keyIdentity, remembered.value());
        }
        if (!ok) {
            ::close(fd);
            return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_permissions") },
                        staging);
        }
        staging.entries.insert(keysName(), keyIdentity);
        if (!stagingUnchanged(staging) || !entryUnchanged(staging, keysName())) {
            ::close(fd);
            return fail({ WriteStatus::StagingReplaced, QStringLiteral("staging_changed") },
                        staging);
        }
        const bool readOk = readAllFd(fd, kMaxKeyExportBytes, &keys) && !keys.isEmpty();
        ::close(fd);
        if (!readOk)
            return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_export") }, staging);
    }
#else
    const QFileInfo keyInfo(keyPath);
    if (keyInfo.isSymLink() || !keyInfo.isFile()) {
        rememberEntry(&staging, keysName(), keyPath);
        return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_export") }, staging);
    }
    FileIdentity keyIdentity;
    if (!fileIdentityFromPath(keyPath, &keyIdentity))
        return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_identity") }, staging);
    staging.entries.insert(keysName(), keyIdentity);
    if (!applyPrivatePermissions(keyPath, false))
        return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_permissions") }, staging);
    FileIdentity keyNow;
    if (!fileIdentityFromPath(keyPath, &keyNow) || !sameIdentity(keyIdentity, keyNow))
        return fail({ WriteStatus::StagingReplaced, QStringLiteral("key_replaced") }, staging);
    if (!stagingUnchanged(staging) || !entryUnchanged(staging, keysName()))
        return fail({ WriteStatus::StagingReplaced, QStringLiteral("staging_changed") }, staging);
    const bool readOk = readStagedFile(staging, keysName(),
                                       staging.entries.value(keysName()),
                                       kMaxKeyExportBytes, &keys);
    if (!readOk || keys.isEmpty())
        return fail({ WriteStatus::KeyExportFailed, QStringLiteral("key_export") }, staging);
#endif

    if (!request.settings.isEmpty()) {
        FileIdentity settingsIdentity;
        if (!writeStagedFile(staging, settingsName(), request.settings, &settingsIdentity))
            return fail({ WriteStatus::SettingsRejected, QStringLiteral("settings_write") },
                        staging);
        staging.entries.insert(settingsName(), settingsIdentity);
    }

    QByteArray manifest;
    if (!buildManifestBytes(request, keys, request.settings, &manifest))
        return fail({ WriteStatus::ManifestFailed, QStringLiteral("manifest") }, staging);
    FileIdentity manifestIdentity;
    if (!writeStagedFile(staging, manifestName(), manifest, &manifestIdentity))
        return fail({ WriteStatus::ManifestFailed, QStringLiteral("manifest_write") }, staging);
    staging.entries.insert(manifestName(), manifestIdentity);

    if (!stagingUnchanged(staging))
        return fail({ WriteStatus::StagingReplaced, QStringLiteral("staging_changed") }, staging);
    QByteArray storedManifest;
    if (!readStagedFile(staging, manifestName(), manifestIdentity, kMaxManifestBytes,
                        &storedManifest)
        || storedManifest != manifest)
        return fail({ WriteStatus::ManifestFailed, QStringLiteral("manifest_read") }, staging);
    const ParseResult parsed = parseManifest(storedManifest);
    if (!parsed.ok)
        return fail({ WriteStatus::ManifestFailed, QStringLiteral("manifest_invalid") }, staging);
    for (const Entry &entry : parsed.manifest.entries) {
        QByteArray data;
        if (entry.name == keysName()) {
            data = keys;
        } else if (entry.name == settingsName()) {
            const auto settingsEntry = staging.entries.constFind(settingsName());
            if (settingsEntry == staging.entries.constEnd())
                return fail({ WriteStatus::StagingReplaced, QStringLiteral("staging_changed") },
                            staging);
            if (!readStagedFile(staging, settingsName(), settingsEntry.value(), kMaxSettingsBytes,
                                &data))
                return fail({ WriteStatus::SettingsRejected, QStringLiteral("settings_read") },
                            staging);
        } else {
            return fail({ WriteStatus::ManifestFailed, QStringLiteral("manifest_entry") }, staging);
        }
        if (!entryMatches(entry, data))
            return fail({ WriteStatus::ManifestFailed, QStringLiteral("manifest_digest") },
                        staging);
    }

    QList<lightning::logexport::ZipEntry> entries;
    entries.append({ manifestName(), manifest });
    entries.append({ keysName(), keys });
    if (!request.settings.isEmpty())
        entries.append({ settingsName(), request.settings });
    const QByteArray zip = lightning::logexport::writeZip(entries, QDateTime::currentDateTimeUtc());
    if (zip.isEmpty() || zip.size() > kMaxBundleBytes)
        return fail({ WriteStatus::WriteFailed, QStringLiteral("bundle_too_large") }, staging);

    if (cancelled(request))
        return fail({ WriteStatus::WriteFailed, QStringLiteral("cancelled") }, staging);
    if (!strictZipCheck(zip))
        return fail({ WriteStatus::ManifestFailed, QStringLiteral("bundle_invalid") }, staging);

    AtomicDestination destination(request.targetPath, request.overwrite, targetExisted,
                                  targetIdentity, staging);
    if (!destination.open())
        return fail({ WriteStatus::WriteFailed, destination.error() }, staging);
#ifdef LIGHTNING_BACKUP_TEST
    if (g_fault == testing::Fault::DiskFull) {
        destination.write(zip.left(zip.size() / 2));
        destination.cancel();
        return fail({ WriteStatus::WriteFailed, QStringLiteral("disk_full") }, staging);
    }
#endif
    if (!destination.write(zip)) {
        destination.cancel();
        return fail({ WriteStatus::WriteFailed, QStringLiteral("write") }, staging);
    }
    if (cancelled(request)) {
        destination.cancel();
        return fail({ WriteStatus::WriteFailed, QStringLiteral("cancelled") }, staging);
    }
    if (!destination.flush()) {
        destination.cancel();
        return fail({ WriteStatus::FlushFailed, QStringLiteral("flush") }, staging);
    }
#ifdef LIGHTNING_BACKUP_TEST
    if (g_fault == testing::Fault::Flush) {
        destination.cancel();
        return fail({ WriteStatus::FlushFailed, QStringLiteral("flush") }, staging);
    }
    if (g_fault == testing::Fault::Rename) {
        destination.cancel();
        return fail({ WriteStatus::RenameFailed, QStringLiteral("rename") }, staging);
    }
#endif
    if (!destination.preparePublish()) {
        destination.cancel();
        return fail({ WriteStatus::WriteFailed, QStringLiteral("publish_prepare") }, staging);
    }
#ifdef LIGHTNING_BACKUP_TEST
    if (request.beforePublish)
        request.beforePublish();
#endif
    if (cancelled(request)) {
        destination.cancel();
        return fail({ WriteStatus::WriteFailed, QStringLiteral("cancelled") }, staging);
    }
    const QFileInfo arriving(request.targetPath);
    if (arriving.isSymLink()) {
        destination.cancel();
        return fail({ WriteStatus::SymlinkRefused, QStringLiteral("symlink_target") }, staging);
    }
    WriteStatus publishStatus = WriteStatus::RenameFailed;
    if (!destination.publish(&publishStatus)) {
        destination.cancel();
        result.status = publishStatus;
        if (publishStatus == WriteStatus::TargetExists) {
            result.error = QStringLiteral("target_exists");
            result.targetExisted = true;
        } else if (publishStatus == WriteStatus::TemporaryChanged) {
            result.error = QStringLiteral("temporary_changed");
        } else if (publishStatus == WriteStatus::TargetChanged) {
            result.error = QStringLiteral("target_changed");
        } else {
            result.error = QStringLiteral("rename");
        }
        return fail(result, staging);
    }

    WriteResult done;
    done.status = WriteStatus::Ok;
    done.targetExisted = targetExisted;
    if (!removeStaging(staging))
        done.cleanupFailed = true;
    return done;
}

#ifdef LIGHTNING_BACKUP_TEST
namespace testing {
void setFault(Fault fault)
{
    g_fault = fault;
}

bool verifyPrivatePermissions(const QString &path, bool directory)
{
    return applyPrivatePermissions(path, directory);
}
}
#endif

}
