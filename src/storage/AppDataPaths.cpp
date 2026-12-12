#include "storage/AppDataPaths.h"

#include "storage/PortableMode.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1Char>
#include <QLatin1String>
#include <QLoggingCategory>
#include <QStandardPaths>
#include <QThread>
#include <QUrl>

#include <cstdlib>
#include <utility>

namespace matrix::app_data {

namespace {

// Must match setOrganizationName/setApplicationName in src/main.cpp. Changing
// either orphans existing stores; add the old root to legacyRoots() if so.
constexpr QLatin1String kOrganizationName{"MatrixClient"};
constexpr QLatin1String kApplicationName{"matrix-client"};
constexpr QLatin1String kRustStoreName{"matrix-rust-sdk-store"};
constexpr QLatin1String kSmokeSessionName{"matrix-rust-sdk-smoke-session.json"};
constexpr QLatin1String kMarkerName{"lightning-store-protection.json"};
constexpr QLatin1String kCacheDirName{"cache"};
constexpr QLatin1String kEventCacheName{"matrix-sdk-event-cache.sqlite3"};
constexpr QLatin1String kSearchIndexName{"lightning-search.sqlite3"};
constexpr QLatin1String kMediaStoreName{"lightning-media-store"};
constexpr QLatin1String kGenerationsDirName{"generations"};
constexpr QLatin1String kVaultName{"account-vault.age"};
constexpr qint64 kMaxMarkerBytes = 64 * 1024;

QString envValue(const char *name)
{
    const char *v = std::getenv(name);
    return (v && *v) ? QString::fromLocal8Bit(v) : QString();
}

QString appDataBase()
{
#ifdef Q_OS_WIN
    constexpr bool kWindows = true;
#else
    constexpr bool kWindows = false;
#endif
    const QString portableRoot = lightning::portable::dataRoot();
    if (lightning::portable::isPortable() && portableRoot.isEmpty()) {
        // Portable, but the executable directory is unknown: no root, never a
        // fallback to the environment, which would put the SDK store outside
        // the portable folder. Callers refuse an empty root, and main.cpp exits
        // first.
        return {};
    }
    return resolveAppDataBase(kWindows,
                              envValue("XDG_DATA_HOME"),
                              envValue("LOCALAPPDATA"),
                              envValue("USERPROFILE"),
                              envValue("HOME"),
                              portableRoot);
}

bool portableActive()
{
    return lightning::portable::isPortable();
}

bool equalsIgnoringAsciiCase(const QString &a, const QString &b)
{
    if (a.size() != b.size())
        return false;
    for (qsizetype i = 0; i < a.size(); ++i) {
        QChar x = a.at(i);
        QChar y = b.at(i);
        if (x.unicode() < 128 && y.unicode() < 128) {
            if (x.toLatin1() >= 'A' && x.toLatin1() <= 'Z')
                x = QChar(x.unicode() + 32);
            if (y.toLatin1() >= 'A' && y.toLatin1() <= 'Z')
                y = QChar(y.unicode() + 32);
        }
        if (x != y)
            return false;
    }
    return true;
}

bool isSafePathComponent(const QString &value)
{
    return !value.isEmpty()
        && value != QLatin1String(".")
        && value != QLatin1String("..")
        && !value.contains(QLatin1Char('/'))
        && !value.contains(QLatin1Char('\\'))
        && !value.contains(QChar::Null);
}

QString normalizedHomeserver(const QString &input)
{
    QUrl url(input.trimmed());
    if (!url.isValid()
        || (url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) != 0
            && url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) != 0)
        || url.host().isEmpty()
        || !url.userInfo().isEmpty()
        || !url.query().isEmpty()
        || !url.fragment().isEmpty()) {
        return {};
    }

    url.setScheme(url.scheme().toLower());
    url.setHost(url.host().toLower());
    QString path = url.path();
    while (path.size() > 1 && path.endsWith(QLatin1Char('/')))
        path.chop(1);
    if (path == QLatin1String("/"))
        path.clear();
    url.setPath(path);
    return url.toString(QUrl::FullyEncoded);
}

QString serverNameForUrl(const QString &homeserver)
{
    const QUrl url(homeserver);
    QString server = url.host().toLower();
    if (url.port() >= 0)
        server += QLatin1Char(':') + QString::number(url.port());
    return server;
}

bool validLocalpart(const QString &localpart)
{
    if (localpart.isEmpty() || localpart.trimmed() != localpart)
        return false;
    for (const QChar ch : localpart) {
        if (ch.isSpace() || ch == QLatin1Char('/') || ch == QLatin1Char('\\')
            || ch == QLatin1Char(':') || ch == QChar::Null) {
            return false;
        }
    }
    return localpart != QLatin1String(".") && localpart != QLatin1String("..");
}

bool validServerName(const QString &serverName)
{
    if (serverName.isEmpty() || serverName.trimmed() != serverName)
        return false;
    if (serverName.contains(QLatin1Char('/'))
        || serverName.contains(QLatin1Char('\\'))
        || serverName.contains(QLatin1String(".."))) {
        return false;
    }

    const QUrl probe(QLatin1String("https://") + serverName);
    return probe.isValid() && !probe.host().isEmpty()
        && (probe.path().isEmpty() || probe.path() == QLatin1String("/"));
}

bool removeFileOrLink(const QString &path, RemovalSummary *summary)
{
    const QFileInfo info(path);
    if (!info.exists() && !info.isSymLink()) {
        ++summary->missing;
        return true;
    }
    if (QFile::remove(path)) {
        ++summary->deleted;
        return true;
    }
    ++summary->failed;
    return false;
}

}

bool AccountIdentity::isValid() const
{
    return isSafeAccountIdentity(*this);
}

QString resolveAppDataBase(bool windows,
                           const QString &xdgDataHome,
                           const QString &localAppData,
                           const QString &userProfile,
                           const QString &home,
                           const QString &portableRoot)
{
    if (!portableRoot.isEmpty())
        return portableRoot;
    if (!xdgDataHome.isEmpty())
        return xdgDataHome;
    if (windows) {
        if (!localAppData.isEmpty())
            return localAppData;
        if (!userProfile.isEmpty())
            return userProfile + QLatin1String("/AppData/Local");
    }
    if (!home.isEmpty())
        return home + QLatin1String("/.local/share");
    return {};
}

QString composeAppDataRoot(const QString &base, bool portable)
{
    if (base.isEmpty())
        return {};
    if (portable)
        return base + QLatin1String("/matrix");
    return base
        + QLatin1Char('/') + kOrganizationName
        + QLatin1Char('/') + kApplicationName;
}

QString primaryRoot()
{
    return composeAppDataRoot(appDataBase(), portableActive());
}

QString cacheRoot()
{
    if (portableActive())
        return lightning::portable::cacheDir();
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
}

QString safeUserSlug(const QString &userId)
{
    QString s = userId.trimmed();
    if (!s.startsWith(QLatin1Char('@')))
        return {};
    s.remove(0, 1);
    if (s.count(QLatin1Char(':')) < 1)
        return {};
    s.replace(QLatin1Char(':'), QLatin1Char('_'));
    s.replace(QLatin1Char('/'), QLatin1Char('_'));
    s.replace(QLatin1Char('\\'), QLatin1Char('_'));
    return isSafePathComponent(s) ? s : QString{};
}

bool resolveAccountIdentity(const QString &homeserver,
                            const QString &user,
                            AccountIdentity *identity,
                            QString *error)
{
    if (identity)
        *identity = {};
    if (error)
        error->clear();

    const QString hs = normalizedHomeserver(homeserver);
    QString input = user.trimmed();
    if (hs.isEmpty() || input.isEmpty()) {
        if (error) *error = QStringLiteral("invalid homeserver or empty user");
        return false;
    }

    QString localpart;
    QString serverName;
    if (input.startsWith(QLatin1Char('@'))) {
        const qsizetype colon = input.indexOf(QLatin1Char(':'));
        if (colon <= 1 || colon == input.size() - 1) {
            if (error) *error = QStringLiteral("malformed Matrix user id");
            return false;
        }
        localpart = input.mid(1, colon - 1);
        serverName = input.mid(colon + 1).toLower();
    } else {
        if (input.contains(QLatin1Char(':')) || input.startsWith(QLatin1Char('@'))) {
            if (error) *error = QStringLiteral("malformed Matrix localpart");
            return false;
        }
        localpart = input;
        serverName = serverNameForUrl(hs);
    }

    if (!validLocalpart(localpart) || !validServerName(serverName)) {
        if (error) *error = QStringLiteral("unsafe Matrix account identity");
        return false;
    }

    AccountIdentity out;
    out.homeserver = hs;
    out.userId = QStringLiteral("@%1:%2").arg(localpart, serverName);
    out.slug = safeUserSlug(out.userId);
    out.storeSlug = out.slug;
    out.accountRoot = accountRoot(out.userId);
    out.rustStorePath = rustSdkStorePath(out.userId);
    out.rustSmokeSessionPath = rustSdkSmokeSessionPath(out.userId);
    if (!isSafeAccountIdentity(out)) {
        if (error) *error = QStringLiteral("account path is not safely scoped");
        return false;
    }

    if (identity)
        *identity = out;
    return true;
}

QString accountRoot(const QString &userId)
{
    const QString root = primaryRoot();
    const QString slug = safeUserSlug(userId);
    if (root.isEmpty() || slug.isEmpty())
        return {};
    return root + QLatin1Char('/') + slug;
}

QString rustSdkStorePath(const QString &userId)
{
    const QString account = accountRoot(userId);
    if (account.isEmpty())
        return {};
    return account + QLatin1Char('/') + kRustStoreName;
}

bool isValidStoreGeneration(const QString &generation)
{
    if (generation.isEmpty() || generation.size() > 64 || generation == QLatin1String(".")
        || generation == QLatin1String("..") || generation.endsWith(QLatin1Char('.')))
        return false;
    for (const QChar c : generation) {
        const bool ascii = c.unicode() < 128;
        if (!ascii || !(c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_')
                       || c == QLatin1Char('.')))
            return false;
    }
    const qsizetype dot = generation.indexOf(QLatin1Char('.'));
    const QString stem = (dot >= 0 ? generation.left(dot) : generation).toUpper();
    if (stem == QLatin1String("CON") || stem == QLatin1String("PRN")
        || stem == QLatin1String("AUX") || stem == QLatin1String("NUL"))
        return false;
    if (stem.size() == 4
        && (stem.startsWith(QLatin1String("COM")) || stem.startsWith(QLatin1String("LPT")))
        && stem.at(3) >= QLatin1Char('1') && stem.at(3) <= QLatin1Char('9'))
        return false;
    return true;
}

QString generationStoreDir(const QString &storeRootDir, const QString &generation)
{
    if (storeRootDir.trimmed().isEmpty() || !isValidStoreGeneration(generation))
        return {};
    if (generation == QLatin1String("gen-1"))
        return storeRootDir;
    return storeRootDir + QLatin1String("/generations/") + generation;
}

QString migrationJournalFile(const QString &storeRootDir)
{
    if (storeRootDir.trimmed().isEmpty())
        return {};
    return storeRootDir + QLatin1String("/lightning-store-migration.json");
}

namespace {
QJsonObject readJsonObject(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 64 * 1024)
        return {};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    return doc.isObject() ? doc.object() : QJsonObject{};
}

bool validAccountRecordId(const QString &id)
{
    if (id.isEmpty() || id.size() > 128)
        return false;
    for (const QChar c : id) {
        const unsigned short u = c.unicode();
        if (u < 0x20 || (u >= 0x7f && u <= 0x9f))
            return false;
    }
    return true;
}

bool validOperationId(const QString &id)
{
    if (id.isEmpty() || id.size() > 64 || id == QLatin1String(".")
        || id == QLatin1String(".."))
        return false;
    for (const QChar c : id) {
        const bool ok = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
            || (c >= QLatin1Char('a') && c <= QLatin1Char('z'))
            || (c >= QLatin1Char('A') && c <= QLatin1Char('Z'))
            || c == QLatin1Char('-') || c == QLatin1Char('_') || c == QLatin1Char('.');
        if (!ok)
            return false;
    }
    return true;
}

bool validKeyFingerprint(const QString &value)
{
    if (value.size() != 32)
        return false;
    for (const QChar c : value) {
        const bool ok = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
            || (c >= QLatin1Char('a') && c <= QLatin1Char('f'));
        if (!ok)
            return false;
    }
    return true;
}

bool hasOnlyKeys(const QJsonObject &object, const QStringList &allowed)
{
    for (const QString &key : object.keys()) {
        if (!allowed.contains(key))
            return false;
    }
    return true;
}
} // namespace

QString resolveActiveGenerationDir(const QString &storeRootDir)
{
    if (storeRootDir.trimmed().isEmpty())
        return {};
    const QJsonObject marker = readJsonObject(
        storeRootDir + QLatin1String("/lightning-store-protection.json"));
    if (!hasOnlyKeys(marker,
                     { QStringLiteral("account_record_id"),
                       QStringLiteral("active_generation"), QStringLiteral("layout_version"),
                       QStringLiteral("stores") }))
        return {};
    const QJsonValue layout = marker.value(QStringLiteral("layout_version"));
    if (!layout.isDouble() || layout.toInt() != 1 || layout.toDouble() != 1.0)
        return {};
    const QJsonValue markerAccount = marker.value(QStringLiteral("account_record_id"));
    if (!markerAccount.isString() || !validAccountRecordId(markerAccount.toString()))
        return {};
    const QString markerGeneration = marker.value(QStringLiteral("active_generation")).toString();
    if (!marker.value(QStringLiteral("active_generation")).isString()
        || !isValidStoreGeneration(markerGeneration))
        return {};
    const QString journalPath = migrationJournalFile(storeRootDir);
    if (!QFileInfo::exists(journalPath))
        return generationStoreDir(storeRootDir, markerGeneration);
    const QJsonObject journal = readJsonObject(journalPath);
    if (!hasOnlyKeys(journal,
                     { QStringLiteral("version"), QStringLiteral("account_record_id"),
                       QStringLiteral("operation_id"), QStringLiteral("from_generation"),
                       QStringLiteral("to_generation"), QStringLiteral("phase"),
                       QStringLiteral("key_record_fingerprint") }))
        return {};
    const QJsonValue version = journal.value(QStringLiteral("version"));
    if (!version.isDouble() || version.toInt() != 1 || version.toDouble() != 1.0)
        return {};
    const QJsonValue journalAccount = journal.value(QStringLiteral("account_record_id"));
    if (!journalAccount.isString() || !validAccountRecordId(journalAccount.toString())
        || journalAccount.toString() != markerAccount.toString())
        return {};
    const QJsonValue operation = journal.value(QStringLiteral("operation_id"));
    if (!operation.isString() || !validOperationId(operation.toString()))
        return {};
    const QString from = journal.value(QStringLiteral("from_generation")).toString();
    const QString to = journal.value(QStringLiteral("to_generation")).toString();
    const QString phase = journal.value(QStringLiteral("phase")).toString();
    if (!journal.value(QStringLiteral("from_generation")).isString()
        || !journal.value(QStringLiteral("to_generation")).isString()
        || !journal.value(QStringLiteral("phase")).isString()
        || !isValidStoreGeneration(from) || !isValidStoreGeneration(to) || from == to)
        return {};
    const bool activated = phase == QLatin1String("activated")
        || phase == QLatin1String("cleanup_pending") || phase == QLatin1String("complete");
    const bool known = activated || phase == QLatin1String("planned")
        || phase == QLatin1String("copied") || phase == QLatin1String("verified");
    if (!known)
        return {};
    const QJsonValue fingerprint = journal.value(QStringLiteral("key_record_fingerprint"));
    if (activated) {
        if (!fingerprint.isString() || !validKeyFingerprint(fingerprint.toString()))
            return {};
    } else if (journal.contains(QStringLiteral("key_record_fingerprint"))
               && (!fingerprint.isString() || !validKeyFingerprint(fingerprint.toString()))) {
        return {};
    }
    if (activated)
        return (markerGeneration == from || markerGeneration == to)
            ? generationStoreDir(storeRootDir, to)
            : QString{};
    return markerGeneration == from ? generationStoreDir(storeRootDir, from) : QString{};
}

QString starredGifsDir(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/starred-gifs");
}

QString bridgeLabelsFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/bridge-labels.json");
}

QString scrollPositionsFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/scroll-positions.json");
}

QString remindersFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/reminders.json");
}

QString messageExpiryFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    const QString native = QDir::fromNativeSeparators(accountRootDir);
    if (native.split(QLatin1Char('/'), Qt::SkipEmptyParts)
            .contains(QStringLiteral("..")))
        return {};
    const QString clean = QDir::cleanPath(native);
    if (clean.isEmpty() || !QDir::isAbsolutePath(clean))
        return {};
    return clean + QLatin1String("/message-expiry.json");
}

QString followUpsFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/follow-ups.json");
}

QString savedSearchesFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/saved-searches.json");
}

QString savedMessageMetaFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/saved-message-meta.json");
}

QString meetingNotesFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/meeting-notes.json");
}

QString mediaBookmarksFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/media-bookmarks.json");
}

QString roomKnowledgeFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/room-knowledge.json");
}

QString readingShelfFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/reading-shelf.json");
}

QString automationRulesFile(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/automation-rules.json");
}

LegacyMove adoptLegacyEntry(const QString &legacyPath,
                            const QString &recordedPath)
{
    if (legacyPath.isEmpty() || recordedPath.isEmpty()
        || legacyPath == recordedPath)
        return LegacyMove::Absent;
    const QFileInfo legacy(legacyPath);
    if (legacy.isSymLink())
        return LegacyMove::Kept;
    if (!legacy.exists())
        return LegacyMove::Absent;
    const QFileInfo recorded(recordedPath);
    if (recorded.exists() || recorded.isSymLink())
        return LegacyMove::Kept;
    if (!QDir().mkpath(recorded.absolutePath()))
        return LegacyMove::Failed;
    return QDir().rename(legacyPath, recordedPath) ? LegacyMove::Moved
                                                   : LegacyMove::Failed;
}

QString customAppIconFile()
{
    const QString root = primaryRoot();
    if (root.isEmpty())
        return {};
    return root + QLatin1String("/branding/custom-app-icon.png");
}

DirRemoval removeAppDataDir(const QString &dir)
{
    if (dir.trimmed().isEmpty())
        return DirRemoval::Absent;
    const QFileInfo info(dir);
    if (!info.exists() && !info.isSymLink())
        return DirRemoval::Absent;
    if (info.isSymLink()) {
        // Never recurse through a symlink; remove only the link.
        return QFile::remove(dir) ? DirRemoval::Deleted : DirRemoval::Failed;
    }
    return QDir(dir).removeRecursively() ? DirRemoval::Deleted
                                         : DirRemoval::Failed;
}

QString personalBackgroundsDir(const QString &accountRootDir)
{
    if (accountRootDir.trimmed().isEmpty())
        return {};
    return accountRootDir + QLatin1String("/backgrounds");
}

RemovalSummary removePersonalBackgrounds(const AccountIdentity &identity,
                                         bool includeCanonical)
{
    RemovalSummary summary;
    QStringList dirs;
    const QString recorded = personalBackgroundsDir(identity.accountRoot);
    if (!recorded.isEmpty())
        dirs.append(recorded);
    const QString canonical = includeCanonical
        ? personalBackgroundsDir(accountRoot(identity.userId))
        : QString();
    if (!canonical.isEmpty() && !dirs.contains(canonical))
        dirs.append(canonical);
    for (const QString &dir : std::as_const(dirs)) {
        switch (removeAppDataDir(dir)) {
        case DirRemoval::Deleted: ++summary.deleted; break;
        case DirRemoval::Absent: ++summary.missing; break;
        case DirRemoval::Failed: ++summary.failed; break;
        }
    }
    return summary;
}

EmptyDirRemoval removeAccountRootIfEmpty(const QString &dir)
{
    const QString primary = primaryRoot();
    if (dir.trimmed().isEmpty() || primary.isEmpty())
        return EmptyDirRemoval::Refused;
    const QFileInfo info(dir);
    if (info.isSymLink())
        return EmptyDirRemoval::Refused;
    if (!info.exists())
        return EmptyDirRemoval::Absent;
    if (!info.isDir())
        return EmptyDirRemoval::Refused;
    const QString root = QDir::cleanPath(QFileInfo(primary).absoluteFilePath());
    const QFileInfo target(QDir::cleanPath(info.absoluteFilePath()));
    const QString name = target.fileName();
    if (target.path() != root || !isSafePathComponent(name))
        return EmptyDirRemoval::Refused;
    if (!QDir(target.absoluteFilePath())
             .isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden
                      | QDir::System))
        return EmptyDirRemoval::NotEmpty;
    return QDir(root).rmdir(name) ? EmptyDirRemoval::Deleted
                                  : EmptyDirRemoval::Failed;
}

QString rustSdkSmokeSessionPath(const QString &userId)
{
    const QString account = accountRoot(userId);
    if (account.isEmpty())
        return {};
    return account + QLatin1Char('/') + kSmokeSessionName;
}

QString rustSdkSmokeSessionTempPath(const QString &userId)
{
    const QString session = rustSdkSmokeSessionPath(userId);
    return session.isEmpty() ? QString{} : session + QLatin1String(".tmp");
}

bool isSafeAccountIdentity(const AccountIdentity &identity)
{
    const QString primary = primaryRoot();
    if (primary.isEmpty())
        return false;
    const QString root = QDir::cleanPath(QFileInfo(primary).absoluteFilePath());
    const QString account = QDir::cleanPath(QFileInfo(identity.accountRoot).absoluteFilePath());
    const QString store = QDir::cleanPath(QFileInfo(identity.rustStorePath).absoluteFilePath());
    const QString session = QDir::cleanPath(
        QFileInfo(identity.rustSmokeSessionPath).absoluteFilePath());
    const QFileInfo rootInfo(root);
    // Paths use the recorded store slug, which may differ from the identity
    // slug. Both are validated: the identity slug against the user id, the
    // store slug as a safe direct child of primaryRoot().
    const QString storeSlug = identity.effectiveStoreSlug();

    if (root.isEmpty() || !isSafePathComponent(identity.slug)
        || !isSafePathComponent(storeSlug)
        || safeUserSlug(identity.userId) != identity.slug
        || account != root + QLatin1Char('/') + storeSlug
        || store != account + QLatin1Char('/') + kRustStoreName
        || session != account + QLatin1Char('/') + kSmokeSessionName
        || account == root || account == QDir::rootPath()
        || rootInfo.isSymLink()) {
        return false;
    }

    const QFileInfo accountInfo(account);
    return !accountInfo.isSymLink();
}

namespace {
Q_LOGGING_CATEGORY(lcStoreRemoval, "matrix.appdatapaths.removal")

bool defaultRemoveDir(const QString &path, void *)
{
    return QDir(path).removeRecursively();
}

struct RetryBudget {
    QElapsedTimer clock;
    qint64 totalMs = 0;
    int attempts = 1;
    int retryDelayMs = 0;

    bool allowsAnotherTry() const
    {
        return retryDelayMs == 0 || clock.elapsed() + retryDelayMs <= totalMs;
    }
};

void removeStoreDirWithRetry(const QString &path, RemoveDirFn removeDir,
                             void *ctx, const RetryBudget &budget,
                             RemovalSummary *summary)
{
    const int tries = qMax(1, budget.attempts);
    int attempt = 0;
    for (; attempt < tries; ++attempt) {
        if (attempt > 0) {
            if (!budget.allowsAnotherTry())
                break;
            if (budget.retryDelayMs > 0)
                QThread::msleep(static_cast<unsigned long>(budget.retryDelayMs));
        }
        if (removeDir(path, ctx) && !QFileInfo::exists(path)) {
            ++summary->deleted;
            if (attempt > 0) {
                qCInfo(lcStoreRemoval)
                    << "store removed after retrying attempts=" << attempt + 1;
            }
            return;
        }
    }
    qCWarning(lcStoreRemoval)
        << "store could not be removed (still in use, or not writable)"
        << "attempts=" << attempt;
    ++summary->failed;
}
}

QString storeProtectionMarkerPath(const AccountIdentity &identity)
{
    return identity.rustStorePath.isEmpty()
        ? QString{}
        : identity.rustStorePath + QLatin1Char('/') + kMarkerName;
}

QString searchIndexPath(const AccountIdentity &identity)
{
    return identity.rustStorePath.isEmpty()
        ? QString{}
        : identity.rustStorePath + QLatin1Char('/') + kSearchIndexName;
}

QString passphraseVaultPath(const AccountIdentity &identity)
{
    return identity.accountRoot.isEmpty()
        ? QString{}
        : identity.accountRoot + QLatin1Char('/') + kVaultName;
}

namespace {

bool validGenerationName(const QString &name)
{
    return isValidStoreGeneration(name);
}

bool pathPresent(const QString &path)
{
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

void addArtefact(QList<CleanupArtefact> *out, const QString &category,
                 const QString &path)
{
    if (path.isEmpty())
        return;
    for (const CleanupArtefact &existing : *out) {
        if (existing.path == path)
            return;
    }
    out->append({category, path, pathPresent(path)});
}

} // namespace

StoreProtectionRecord storeProtectionRecord(const AccountIdentity &identity)
{
    StoreProtectionRecord record;
    const QString path = storeProtectionMarkerPath(identity);
    if (path.isEmpty())
        return record;
    const QFileInfo info(path);
    if (!info.exists() || info.isSymLink() || !info.isFile())
        return record;
    record.markerPresent = true;
    if (info.size() <= 0 || info.size() > kMaxMarkerBytes)
        return record;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return record;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject())
        return record;
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("layout_version")).toInt(-1) != 1)
        return record;
    const QJsonObject stores = root.value(QStringLiteral("stores")).toObject();
    record.markerValid = true;
    const QString generation =
        root.value(QStringLiteral("active_generation")).toString();
    if (validGenerationName(generation))
        record.activeGeneration = generation;
    for (auto it = stores.constBegin(); it != stores.constEnd(); ++it) {
        const QString mode = it.value().toObject()
                                 .value(QStringLiteral("mode")).toString();
        if (!mode.isEmpty() && mode != QLatin1String("plain"))
            record.keyedKinds.append(it.key());
    }
    record.keyedKinds.sort();
    return record;
}

QList<CleanupArtefact> accountCleanupInventory(const AccountIdentity &identity)
{
    QList<CleanupArtefact> out;
    if (!isSafeAccountIdentity(identity))
        return out;
    const QString &store = identity.rustStorePath;
    const QString cacheDir = store + QLatin1Char('/') + kCacheDirName;
    addArtefact(&out, QStringLiteral("store"), store);
    addArtefact(&out, QStringLiteral("marker"),
                storeProtectionMarkerPath(identity));
    addArtefact(&out, QStringLiteral("marker"),
                storeProtectionMarkerPath(identity) + QLatin1String(".tmp"));
    addArtefact(&out, QStringLiteral("event-cache"),
                cacheDir + QLatin1Char('/') + kEventCacheName);
    addArtefact(&out, QStringLiteral("event-cache"),
                store + QLatin1Char('/') + kEventCacheName);
    addArtefact(&out, QStringLiteral("search-index"),
                searchIndexPath(identity));
    addArtefact(&out, QStringLiteral("media-store"),
                store + QLatin1Char('/') + kMediaStoreName);
    addArtefact(&out, QStringLiteral("media-store"),
                cacheDir + QLatin1Char('/') + kMediaStoreName);

    const StoreProtectionRecord protection = storeProtectionRecord(identity);
    const QDir generations(store + QLatin1Char('/') + kGenerationsDirName);
    if (generations.exists() && !QFileInfo(generations.path()).isSymLink()) {
        const QStringList dirs = generations.entryList(
            QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &name : dirs) {
            const QString category =
                (!protection.activeGeneration.isEmpty()
                 && name != protection.activeGeneration)
                ? QStringLiteral("retired-generation")
                : QStringLiteral("generation");
            addArtefact(&out, category,
                        generations.absoluteFilePath(name));
        }
    }

    addArtefact(&out, QStringLiteral("vault"),
                passphraseVaultPath(identity));
    const QString canonicalRoot = accountRoot(identity.userId);
    if (!canonicalRoot.isEmpty() && canonicalRoot != identity.accountRoot) {
        addArtefact(&out, QStringLiteral("vault"),
                    canonicalRoot + QLatin1Char('/') + kVaultName);
    }

    addArtefact(&out, QStringLiteral("session"), identity.rustSmokeSessionPath);
    addArtefact(&out, QStringLiteral("session"),
                identity.rustSmokeSessionPath + QLatin1String(".tmp"));

    const QDir account(identity.accountRoot);
    if (account.exists() && !QFileInfo(identity.accountRoot).isSymLink()) {
        const QStringList quarantined = account.entryList(
            {QFileInfo(store).fileName() + QLatin1String(".orphaned-*")},
            QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &name : quarantined)
            addArtefact(&out, QStringLiteral("quarantine"),
                        account.absoluteFilePath(name));
    }
    return out;
}

RemovalSummary removeAccountRustState(const AccountIdentity &identity)
{
#ifdef Q_OS_WIN
    return removeAccountRustStateWith(identity, &defaultRemoveDir, nullptr, 6,
                                      300);
#else
    return removeAccountRustStateWith(identity, &defaultRemoveDir, nullptr, 1,
                                      0);
#endif
}

RemovalSummary removeAccountRustStateWith(const AccountIdentity &identity,
                                          RemoveDirFn removeDir, void *ctx,
                                          int attempts, int retryDelayMs)
{
    RemovalSummary summary;
    if (!isSafeAccountIdentity(identity) || !removeDir) {
        summary.failed = 1;
        return summary;
    }
    RetryBudget budget;
    budget.attempts = qMax(1, attempts);
    budget.retryDelayMs = qMax(0, retryDelayMs);
    budget.totalMs = qint64(budget.attempts - 1) * budget.retryDelayMs;
    budget.clock.start();

    const QFileInfo storeInfo(identity.rustStorePath);
    if (!storeInfo.exists() && !storeInfo.isSymLink()) {
        ++summary.missing;
    } else if (storeInfo.isSymLink()) {
        removeFileOrLink(identity.rustStorePath, &summary);
    } else if (storeInfo.isDir()) {
        removeStoreDirWithRetry(identity.rustStorePath, removeDir, ctx, budget,
                                &summary);
    } else {
        ++summary.failed;
    }

    removeFileOrLink(identity.rustSmokeSessionPath, &summary);
    removeFileOrLink(identity.rustSmokeSessionPath + QLatin1String(".tmp"),
                     &summary);

    const QFileInfo storePath(identity.rustStorePath);
    QDir accountDir(storePath.absolutePath());
    const QString quarantinePattern =
        storePath.fileName() + QLatin1String(".orphaned-*");
    const auto quarantined = accountDir.entryInfoList(
        {quarantinePattern}, QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &entry : quarantined) {
        if (entry.isSymLink())
            removeFileOrLink(entry.absoluteFilePath(), &summary);
        else
            removeStoreDirWithRetry(entry.absoluteFilePath(), removeDir, ctx,
                                    budget, &summary);
    }
    return summary;
}

RemovalSummary removeAttemptRustStore(const AccountIdentity &identity)
{
    RemovalSummary summary;
    if (!isSafeAccountIdentity(identity)) {
        summary.failed = 1;
        return summary;
    }
    const QFileInfo storeInfo(identity.rustStorePath);
    if (!storeInfo.exists() && !storeInfo.isSymLink())
        ++summary.missing;
    else if (storeInfo.isSymLink())
        removeFileOrLink(identity.rustStorePath, &summary);
    else if (storeInfo.isDir() && QDir(identity.rustStorePath).removeRecursively())
        ++summary.deleted;
    else
        ++summary.failed;
    if (summary.failed == 0
        && removeAccountRootIfEmpty(identity.accountRoot) == EmptyDirRemoval::Failed)
        qCWarning(lcStoreRemoval) << "a failed attempt's empty account directory "
                                     "could not be removed";
    return summary;
}

RemovalSummary quarantineAccountRustState(const AccountIdentity &identity)
{
    RemovalSummary summary;
    if (!isSafeAccountIdentity(identity)) {
        summary.failed = 1;
        return summary;
    }

    const QFileInfo storeInfo(identity.rustStorePath);
    if (!storeInfo.exists() && !storeInfo.isSymLink()) {
        ++summary.missing;
    } else if (storeInfo.isSymLink()) {
        removeFileOrLink(identity.rustStorePath, &summary);
    } else if (storeInfo.isDir()) {
        if (quarantineRustStore(identity).isEmpty())
            ++summary.failed;
        else
            ++summary.deleted;
    } else {
        ++summary.failed;
    }

    removeFileOrLink(identity.rustSmokeSessionPath, &summary);
    removeFileOrLink(identity.rustSmokeSessionPath + QLatin1String(".tmp"),
                     &summary);
    return summary;
}

namespace {
Q_LOGGING_CATEGORY(lcAppDataPaths, "matrix.appdatapaths")

bool defaultRename(const QString &from, const QString &to, void *)
{
    return QDir().rename(from, to);
}

bool moveStoreOnce(const QString &storePath, const QString &target,
                   RenameFn rename, void *ctx, bool *rollbackFailed)
{
    if (rename(storePath, target, ctx))
        return true;

    QDir parent(QFileInfo(storePath).absolutePath());
    if (!parent.mkpath(QFileInfo(target).fileName()))
        return false;
    const QDir source(storePath);
    const QDir destination(target);
    const QStringList names = source.entryList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    QStringList moved;
    for (const QString &name : names) {
        if (!rename(source.absoluteFilePath(name),
                    destination.absoluteFilePath(name), ctx)) {
            int notRestored = 0;
            for (const QString &done : std::as_const(moved)) {
                if (!rename(destination.absoluteFilePath(done),
                            source.absoluteFilePath(done), ctx))
                    ++notRestored;
            }
            if (notRestored > 0) {
                qCWarning(lcAppDataPaths)
                    << "store rollback incomplete; entries left in the aside "
                       "directory:" << notRestored;
                if (rollbackFailed)
                    *rollbackFailed = true;
            }
            parent.rmdir(QFileInfo(target).fileName());
            return false;
        }
        moved.append(name);
    }
    parent.rmdir(QFileInfo(storePath).fileName());
    return true;
}
}

QString quarantineRustStoreWith(const AccountIdentity &identity, RenameFn rename,
                                void *ctx, int attempts, int retryDelayMs,
                                QuarantineFailure *failure)
{
    if (failure)
        *failure = QuarantineFailure::None;
    if (!isSafeAccountIdentity(identity))
        return {};
    const QFileInfo storeInfo(identity.rustStorePath);
    if (!storeInfo.exists() || !storeInfo.isDir() || storeInfo.isSymLink())
        return {};

    const QString stamp = QDateTime::currentDateTimeUtc()
                              .toString(QStringLiteral("yyyyMMdd-hhmmsszzz"));
    const QString target = identity.rustStorePath
        + QLatin1String(".orphaned-") + stamp;
    if (QFileInfo::exists(target))
        return {};

    bool rollbackFailed = false;
    for (int attempt = 0; attempt < qMax(1, attempts); ++attempt) {
        if (attempt > 0 && retryDelayMs > 0)
            QThread::msleep(static_cast<unsigned long>(retryDelayMs));
        if (moveStoreOnce(identity.rustStorePath, target, rename, ctx,
                          &rollbackFailed))
            return target;
    }
    if (failure) {
        const QFileInfo parentInfo(
            QFileInfo(identity.rustStorePath).absolutePath());
        *failure = (rollbackFailed || parentInfo.isWritable())
            ? QuarantineFailure::InUse
                                           : QuarantineFailure::Permission;
    }
    return {};
}

QString quarantineRustStore(const AccountIdentity &identity,
                            QuarantineFailure *failure)
{
    return quarantineRustStoreWith(identity, &defaultRename, nullptr, 6, 300,
                                   failure);
}

QStringList legacyRoots()
{
    QStringList out;
    if (portableActive())
        return out;
    const QString base = appDataBase();
    if (base.isEmpty()) return out;

    const QString legacyDirect = base + QLatin1Char('/') + kApplicationName;
    const QString primary = primaryRoot();
    if (!legacyDirect.isEmpty() && legacyDirect != primary)
        out.append(legacyDirect);

    return out;
}

QStringList allRoots()
{
    QStringList out;
    const QString p = primaryRoot();
    if (!p.isEmpty()) out.append(p);
    for (const auto &r : legacyRoots()) {
        if (!r.isEmpty() && !out.contains(r))
            out.append(r);
    }
    return out;
}

QStringList findCaseVariantStoreSlugs(const AccountIdentity &identity)
{
    QStringList out;
    const QString root = primaryRoot();
    if (root.isEmpty() || !isSafeAccountIdentity(identity))
        return out;

    QDir dir(root);
    if (!dir.exists() || QFileInfo(root).isSymLink())
        return out;

    const auto accounts = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot,
                                        QDir::Name);
    for (const QString &slug : accounts) {
        if (slug == identity.effectiveStoreSlug())
            continue;
        if (!equalsIgnoringAsciiCase(slug, identity.slug))
            continue;
        if (!isSafePathComponent(slug))
            continue;
        const QString accountPath = root + QLatin1Char('/') + slug;
        if (QFileInfo(accountPath).isSymLink())
            continue;
        const QFileInfo storeInfo(accountPath + QLatin1Char('/') + kRustStoreName);
        if (storeInfo.exists() && storeInfo.isDir() && !storeInfo.isSymLink())
            out.append(slug);
    }
    return out;
}

QString delegatedHomeserverStoreSlug(const AccountIdentity &identity)
{
    if (identity.slug.isEmpty() || identity.homeserver.isEmpty())
        return {};
    const QString userId = identity.userId.trimmed();
    const qsizetype colon = userId.indexOf(QLatin1Char(':'));
    if (!userId.startsWith(QLatin1Char('@')) || colon <= 1)
        return {};
    const QString localpart = userId.mid(1, colon - 1);

    const QString urlServer = serverNameForUrl(identity.homeserver);
    if (urlServer.isEmpty() || !validServerName(urlServer)
        || !validLocalpart(localpart)) {
        return {};
    }
    const QString slug = safeUserSlug(
        QStringLiteral("@%1:%2").arg(localpart, urlServer));
    return slug == identity.slug ? QString{} : slug;
}

bool bindStoreSlug(AccountIdentity *identity, const QString &storeSlug)
{
    if (!identity || identity->slug.isEmpty())
        return false;

    const QString root = primaryRoot();
    if (root.isEmpty())
        return false;

    const QString slug = storeSlug.trimmed().isEmpty() ? identity->slug
                                                       : storeSlug.trimmed();
    if (!isSafePathComponent(slug))
        return false;

    AccountIdentity probe = *identity;
    probe.storeSlug = slug;
    probe.accountRoot = root + QLatin1Char('/') + slug;
    probe.rustStorePath =
        probe.accountRoot + QLatin1Char('/') + kRustStoreName;
    probe.rustSmokeSessionPath =
        probe.accountRoot + QLatin1Char('/') + kSmokeSessionName;
    if (!isSafeAccountIdentity(probe))
        return false;

    *identity = probe;
    return true;
}

QStringList findRustStoresIn(const QString &root)
{
    QStringList out;
    if (root.isEmpty()) return out;
    QDir dir(root);
    if (!dir.exists() || QFileInfo(root).isSymLink()) return out;
    const auto accounts = dir.entryList(
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const auto &acct : accounts) {
        if (!isSafePathComponent(acct))
            continue;
        const QString accountPath = root + QLatin1Char('/') + acct;
        if (QFileInfo(accountPath).isSymLink())
            continue;
        const QString cryptoPath = root
            + QLatin1Char('/') + acct
            + QLatin1Char('/') + kRustStoreName;
        const QFileInfo storeInfo(cryptoPath);
        if (storeInfo.exists() && storeInfo.isDir() && !storeInfo.isSymLink())
            out.append(cryptoPath);
    }
    return out;
}

}
