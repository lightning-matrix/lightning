#include "storage/MessageExpiryStore.h"

#include "storage/AppDataPaths.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
const QString kStoreFile = QStringLiteral("message-expiry.json");

bool hasTraversal(const QString &path)
{
    return QDir::fromNativeSeparators(path)
        .split(QLatin1Char('/'), Qt::SkipEmptyParts)
        .contains(QStringLiteral(".."));
}

bool saneTime(qint64 ms)
{
    return ms > 0 && ms <= MessageExpiryStore::kMaxDueUtcMs;
}

bool nonEmptyId(const QString &id, QLatin1Char prefix)
{
    return id.size() > 1 && id.startsWith(prefix);
}

bool validAccountId(const QString &id)
{
    if (!id.startsWith(QLatin1Char('@')))
        return false;
    const qsizetype colon = id.indexOf(QLatin1Char(':'));
    return colon > 1 && colon < id.size() - 1;
}

// JSON stores every number as a double; refuse a value that cannot be an
// exact integer before converting it.
bool integralNumber(const QJsonValue &value, qint64 minimum, qint64 maximum,
                    qint64 *out)
{
    if (!value.isDouble())
        return false;
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::trunc(number) != number
        || number < double(minimum) || number > double(maximum))
        return false;
    *out = qint64(number);
    return true;
}

bool unsignedIntegralNumber(const QJsonValue &value, quint64 *out)
{
    constexpr double kMaxExact = 9007199254740991.0; // 2^53 - 1
    if (!value.isDouble())
        return false;
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::trunc(number) != number || number < 0
        || number > kMaxExact)
        return false;
    *out = quint64(number);
    return true;
}

// Rejects a redirect anywhere in the recorded root, so a linked or junctioned
// ancestor cannot move the store outside the account boundary.
bool resolveBoundary(const QString &root, QString *resolved)
{
    const QStringList prefixes =
        MessageExpiryStore::boundaryPrefixes(root);
    if (prefixes.size() < 2)
        return false;
    for (const QString &prefix : prefixes) {
        const QFileInfo info(prefix);
        if (info.isSymLink())
            return false;
#ifdef Q_OS_WIN
        if (info.isJunction())
            return false;
#endif
        if (info.exists() && !info.isDir())
            return false;
    }
    *resolved = QDir::cleanPath(root);
    return true;
}

bool reclaimedState(ExpiryJob::State state)
{
    return state == ExpiryJob::State::Confirmed
        || state == ExpiryJob::State::Cancelled;
}

// Drops the oldest terminal rows beyond the history bound. Returns how many
// were removed so load() can report them.
int pruneTerminalHistory(QVector<ExpiryJob> *jobs)
{
    int terminal = 0;
    for (const ExpiryJob &job : std::as_const(*jobs))
        terminal += reclaimedState(job.state) ? 1 : 0;
    int remove = terminal - MessageExpiryStore::kMaxTerminalHistory;
    int removed = 0;
    for (qsizetype i = 0; i < jobs->size() && remove > 0;) {
        if (reclaimedState(jobs->at(i).state)) {
            jobs->removeAt(i);
            --remove;
            ++removed;
        } else {
            ++i;
        }
    }
    return removed;
}

#ifdef Q_OS_UNIX
// Opens the whole account-root chain from the filesystem root with O_NOFOLLOW
// at every component, creating missing components only when asked.
bool openDirectoryChain(const QString &root, bool create, int *outFd)
{
    const QString clean = QDir::cleanPath(root);
    if (clean.isEmpty() || !QDir::isAbsolutePath(clean) || hasTraversal(root))
        return false;
    const QStringList parts =
        clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return false;
    int fd = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    for (const QString &part : parts) {
        const QByteArray name = QFile::encodeName(part);
        int next = ::openat(fd, name.constData(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create) {
            if (::mkdirat(fd, name.constData(), 0700) != 0 && errno != EEXIST) {
                ::close(fd);
                return false;
            }
            next = ::openat(fd, name.constData(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) {
            ::close(fd);
            return false;
        }
        ::close(fd);
        fd = next;
    }
    *outFd = fd;
    return true;
}
#endif
}

std::function<void()> MessageExpiryStore::s_beforeRemovalForTest;

MessageExpiryStore::~MessageExpiryStore()
{
    close();
}

void MessageExpiryStore::setBeforeRemovalForTest(std::function<void()> hook)
{
    s_beforeRemovalForTest = std::move(hook);
}

QStringList MessageExpiryStore::boundaryPrefixes(const QString &path)
{
    QStringList out;
    if (path.isEmpty() || hasTraversal(path) || !QDir::isAbsolutePath(path))
        return out;
    QString current = QDir::cleanPath(path);
    if (current.isEmpty())
        return out;
    while (!current.isEmpty()) {
        out.prepend(current);
        const QFileInfo info(current);
        bool volumeRoot = info.isRoot();
#ifdef Q_OS_WIN
        if (!volumeRoot && current.startsWith(QLatin1String("//"))) {
            volumeRoot = current.split(QLatin1Char('/'), Qt::SkipEmptyParts)
                             .size() <= 2;
        }
#endif
        if (volumeRoot)
            break;
        const QString parent = info.absolutePath();
        if (parent.isEmpty() || parent == current)
            break;
        current = parent;
    }
    return out;
}

bool MessageExpiryStore::pathAllowed(const QString &cleanPath) const
{
    if (!m_enforceAccountRoot)
        return false;
    if (m_accountRoot.isEmpty() || !QDir::isAbsolutePath(m_accountRoot))
        return false;
    return cleanPath == m_accountRoot + QLatin1Char('/') + kStoreFile;
}

bool MessageExpiryStore::bindDirectory(bool create)
{
#ifdef Q_OS_UNIX
    if (m_dirFd >= 0)
        return true;
    if (m_beforeBindForTest)
        m_beforeBindForTest();
    int fd = -1;
    if (!openDirectoryChain(m_accountRoot, create, &fd))
        return false;
    m_dirFd = fd;
    return true;
#else
    Q_UNUSED(create);
    return false;
#endif
}

bool MessageExpiryStore::directoryMatchesPath()
{
#ifdef Q_OS_UNIX
    if (m_dirFd < 0)
        return false;
    struct stat fdStat {};
    struct stat pathStat {};
    if (::fstat(m_dirFd, &fdStat) != 0)
        return false;
    const QByteArray path = QFile::encodeName(m_accountRoot);
    if (::stat(path.constData(), &pathStat) != 0)
        return false;
    return fdStat.st_dev == pathStat.st_dev && fdStat.st_ino == pathStat.st_ino;
#else
    return true;
#endif
}

bool MessageExpiryStore::open(const QString &filePath)
{
    close();
    m_openStatus = ExpiryOpenStatus::NotOpened;
    if (!validAccountId(m_accountUserId) || !m_enforceAccountRoot) {
        m_openStatus = ExpiryOpenStatus::Unbound;
        return false;
    }
    if (filePath.isEmpty()) {
        m_openStatus = ExpiryOpenStatus::PathRejected;
        return false;
    }
    const QString clean = QDir::cleanPath(filePath);
    QString resolved;
    if (clean.isEmpty() || !QDir::isAbsolutePath(clean)
        || !pathAllowed(clean)
        || !resolveBoundary(m_accountRoot, &resolved)) {
        m_openStatus = ExpiryOpenStatus::PathRejected;
        return false;
    }
    QByteArray bytes;
#ifdef Q_OS_UNIX
    if (QFileInfo(m_accountRoot).exists()) {
        if (!bindDirectory()) {
            m_openStatus = ExpiryOpenStatus::PathRejected;
            return false;
        }
    }
    if (m_beforeReadForTest)
        m_beforeReadForTest();
    if (m_dirFd < 0) {
        m_path = clean;
        m_resolvedRoot = resolved;
        m_openStatus = ExpiryOpenStatus::NotFound;
        return true;
    }
    const QByteArray name = kStoreFile.toUtf8();
    const int fd = ::openat(m_dirFd, name.constData(),
                            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) {
            m_path = clean;
            m_resolvedRoot = resolved;
            m_openStatus = ExpiryOpenStatus::NotFound;
            return true;
        }
        m_openStatus = errno == ELOOP ? ExpiryOpenStatus::PathRejected
                                      : ExpiryOpenStatus::Corrupt;
        return false;
    }
    struct stat fileStat {};
    const bool regular =
        ::fstat(fd, &fileStat) == 0 && S_ISREG(fileStat.st_mode);
    if (!regular || fileStat.st_size > kMaxStoreBytes) {
        ::close(fd);
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
    char buffer[64 * 1024];
    while (bytes.size() <= kMaxStoreBytes) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0) {
            ::close(fd);
            m_openStatus = ExpiryOpenStatus::Corrupt;
            return false;
        }
        if (count == 0)
            break;
        bytes.append(buffer, int(count));
    }
    ::close(fd);
    if (bytes.size() > kMaxStoreBytes) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
#else
    const QFileInfo info(clean);
    if (info.isSymLink()) {
        m_openStatus = ExpiryOpenStatus::PathRejected;
        return false;
    }
    if (info.exists() && !info.isFile()) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
    if (!info.exists()) {
        m_path = clean;
        m_resolvedRoot = resolved;
        m_openStatus = ExpiryOpenStatus::NotFound;
        return true;
    }
    QFile file(clean);
    if (!file.open(QIODevice::ReadOnly)) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
    if (file.size() > kMaxStoreBytes) {
        file.close();
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
    bytes = file.read(kMaxStoreBytes + 1);
    file.close();
    if (bytes.size() > kMaxStoreBytes) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
#endif
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
    const QJsonObject root = document.object();
    const QJsonValue version = root.value(QStringLiteral("version"));
    qint64 fileVersion = 0;
    if (!integralNumber(version, std::numeric_limits<int>::min(),
                        std::numeric_limits<int>::max(), &fileVersion)
        || fileVersion != kSchemaVersion) {
        m_openStatus = ExpiryOpenStatus::UnsupportedVersion;
        return false;
    }
    const QJsonValue records = root.value(QStringLiteral("jobs"));
    if (!records.isArray()) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
    int activeJobs = 0;
    for (const QJsonValue &value : records.toArray()) {
        if (!value.isObject()) {
            ++m_droppedRecords;
            continue;
        }
        const QJsonObject object = value.toObject();
        if (object.contains(QStringLiteral("schemaVersion"))) {
            qint64 schema = 0;
            if (!integralNumber(object.value(QStringLiteral("schemaVersion")),
                                std::numeric_limits<int>::min(),
                                std::numeric_limits<int>::max(), &schema)
                || schema != kSchemaVersion) {
                m_jobs.clear();
                m_openStatus = ExpiryOpenStatus::UnsupportedVersion;
                return false;
            }
        }
        ExpiryJob job;
        if (!decodeJob(object, &job)) {
            ++m_droppedRecords;
            continue;
        }
        if (job.state == ExpiryJob::State::Requesting)
            job.state = ExpiryJob::State::OutcomeUnknown;
        const bool active = !reclaimedState(job.state);
        const bool duplicate =
            std::any_of(m_jobs.cbegin(), m_jobs.cend(),
                        [&job, active](const ExpiryJob &existing) {
                            if (existing.jobId == job.jobId)
                                return true;
                            return active && !reclaimedState(existing.state)
                                && existing.roomId == job.roomId
                                && existing.eventId == job.eventId;
                        });
        if (duplicate) {
            ++m_droppedRecords;
            continue;
        }
        if (active) {
            if (activeJobs >= m_maxJobs) {
                ++m_droppedRecords;
                continue;
            }
            ++activeJobs;
        }
        m_jobs.append(job);
    }
    m_droppedRecords += pruneTerminalHistory(&m_jobs);
    m_path = clean;
    m_resolvedRoot = resolved;
    m_openStatus = ExpiryOpenStatus::Ok;
    return true;
}

void MessageExpiryStore::close()
{
#ifdef Q_OS_UNIX
    if (m_dirFd >= 0) {
        ::close(m_dirFd);
        m_dirFd = -1;
    }
#endif
    m_jobs.clear();
    m_path.clear();
    m_resolvedRoot.clear();
    m_openStatus = ExpiryOpenStatus::NotOpened;
    m_droppedRecords = 0;
}

QString MessageExpiryStore::sanitizedCategory(const QString &category)
{
    static const QStringList kSupported{
        QStringLiteral("rate_limited"), QStringLiteral("forbidden"),
        QStringLiteral("not_found"),       QStringLiteral("network"),
        QStringLiteral("rejected"),        QStringLiteral("timeout"),
        QStringLiteral("already_redacted"), QStringLiteral("not_own"),
    };
    if (category.isEmpty())
        return {};
    return kSupported.contains(category) ? category
                                        : QStringLiteral("other");
}

bool MessageExpiryStore::decodeJob(const QJsonObject &object, ExpiryJob *job) const
{
    qint64 schema = 0;
    if (!integralNumber(object.value(QStringLiteral("schemaVersion")),
                        std::numeric_limits<int>::min(),
                        std::numeric_limits<int>::max(), &schema)
        || schema != kSchemaVersion)
        return false;

    ExpiryJob decoded;
    decoded.schemaVersion = kSchemaVersion;
    decoded.jobId = object.value(QStringLiteral("jobId")).toString();
    decoded.accountUserId =
        object.value(QStringLiteral("accountUserId")).toString();
    decoded.roomId = object.value(QStringLiteral("roomId")).toString();
    decoded.eventId = object.value(QStringLiteral("eventId")).toString();
    decoded.threadRootId =
        object.value(QStringLiteral("threadRootId")).toString();

    if (decoded.jobId.isEmpty() || !validAccountId(decoded.accountUserId))
        return false;
    if (!m_accountUserId.isEmpty()
        && decoded.accountUserId != m_accountUserId)
        return false;
    if (!nonEmptyId(decoded.roomId, QLatin1Char('!'))
        || !nonEmptyId(decoded.eventId, QLatin1Char('$')))
        return false;
    if (!decoded.threadRootId.isEmpty()
        && !nonEmptyId(decoded.threadRootId, QLatin1Char('$')))
        return false;

    qint64 due = 0;
    if (!integralNumber(object.value(QStringLiteral("dueUtcMs")), 1,
                        kMaxDueUtcMs, &due))
        return false;
    decoded.dueUtcMs = due;

    qint64 state = 0;
    if (!integralNumber(object.value(QStringLiteral("state")),
                        int(ExpiryJob::State::Scheduled),
                        int(ExpiryJob::State::OutcomeUnknown), &state))
        return false;
    decoded.state = static_cast<ExpiryJob::State>(state);

    qint64 nextRetry = 0;
    if (!integralNumber(object.value(QStringLiteral("nextRetryUtcMs")), 0,
                        kMaxDueUtcMs, &nextRetry))
        return false;
    decoded.nextRetryUtcMs = nextRetry;

    qint64 attempts = 0;
    if (!integralNumber(object.value(QStringLiteral("attempts")), 0,
                        std::numeric_limits<int>::max(), &attempts))
        return false;
    decoded.attempts = int(attempts);

    decoded.lastCategory = sanitizedCategory(
        object.value(QStringLiteral("lastCategory")).toString());

    const QJsonValue opValue = object.value(QStringLiteral("requestOpId"));
    quint64 opId = 0;
    if (opValue.isString()) {
        bool ok = false;
        opId = opValue.toString().toULongLong(&ok);
        if (!ok)
            return false;
    } else if (!unsignedIntegralNumber(opValue, &opId)) {
        return false;
    }
    decoded.requestOpId = opId;

    *job = decoded;
    return true;
}

bool MessageExpiryStore::validateForSchedule(const ExpiryJob &job) const
{
    if (job.jobId.isEmpty() || !validAccountId(job.accountUserId))
        return false;
    if (!m_accountUserId.isEmpty() && job.accountUserId != m_accountUserId)
        return false;
    if (!nonEmptyId(job.roomId, QLatin1Char('!'))
        || !nonEmptyId(job.eventId, QLatin1Char('$')))
        return false;
    if (!job.threadRootId.isEmpty()
        && !nonEmptyId(job.threadRootId, QLatin1Char('$')))
        return false;
    if (!saneTime(job.dueUtcMs))
        return false;
    if (job.state < ExpiryJob::State::Scheduled
        || job.state > ExpiryJob::State::OutcomeUnknown)
        return false;
    if (job.nextRetryUtcMs < 0 || job.nextRetryUtcMs > kMaxDueUtcMs)
        return false;
    if (job.attempts < 0)
        return false;
    return true;
}

ScheduleResult MessageExpiryStore::schedule(const ExpiryJob &job)
{
    const ScheduleBatchOutcome outcome = scheduleBatch(QVector<ExpiryJob>{ job });
    if (outcome.persistFailed)
        return ScheduleResult::PersistFailed;
    if (outcome.accepted > 0)
        return ScheduleResult::Ok;
    if (outcome.duplicates > 0)
        return ScheduleResult::Duplicate;
    if (outcome.full > 0)
        return ScheduleResult::Full;
    return ScheduleResult::Invalid;
}

ScheduleBatchOutcome MessageExpiryStore::scheduleBatch(
    const QVector<ExpiryJob> &jobs)
{
    ScheduleBatchOutcome outcome;
    if (m_path.isEmpty()) {
        outcome.persistFailed = true;
        return outcome;
    }

    // Confirmed and cancelled records are history: they keep their row but no
    // longer consume capacity or block the same event from being scheduled.
    int used = 0;
    for (const ExpiryJob &existing : std::as_const(m_jobs)) {
        if (!reclaimedState(existing.state))
            ++used;
    }

    QVector<ExpiryJob> added;
    for (const ExpiryJob &job : jobs) {
        if (!validateForSchedule(job)) {
            ++outcome.invalid;
            continue;
        }
        const auto clashes = [&job](const ExpiryJob &existing) {
            return !reclaimedState(existing.state)
                && (existing.jobId == job.jobId
                    || (existing.roomId == job.roomId
                        && existing.eventId == job.eventId));
        };
        if (std::any_of(m_jobs.cbegin(), m_jobs.cend(), clashes)
            || std::any_of(added.cbegin(), added.cend(), clashes)) {
            ++outcome.duplicates;
            continue;
        }
        if (used + int(added.size()) >= m_maxJobs) {
            ++outcome.full;
            continue;
        }
        ExpiryJob stored = job;
        stored.schemaVersion = kSchemaVersion;
        stored.lastCategory = sanitizedCategory(job.lastCategory);
        added.append(stored);
    }
    outcome.accepted = int(added.size());
    if (added.isEmpty())
        return outcome;

    const QVector<ExpiryJob> before = m_jobs;
    m_jobs += added;
    pruneTerminalHistory(&m_jobs);
    if (!write()) {
        m_jobs = before;
        outcome.accepted = 0;
        outcome.persistFailed = true;
        return outcome;
    }
    return outcome;
}

bool MessageExpiryStore::update(const ExpiryJob &job)
{
    if (m_path.isEmpty() || !validateForSchedule(job))
        return false;
    qsizetype index = -1;
    for (qsizetype i = 0; i < m_jobs.size(); ++i) {
        if (m_jobs.at(i).jobId == job.jobId) {
            index = i;
            break;
        }
    }
    if (index < 0)
        return false;
    const bool active = !reclaimedState(job.state);
    if (active) {
        for (qsizetype i = 0; i < m_jobs.size(); ++i) {
            if (i == index || reclaimedState(m_jobs.at(i).state))
                continue;
            if (m_jobs.at(i).roomId == job.roomId
                && m_jobs.at(i).eventId == job.eventId)
                return false;
        }
    }

    const QVector<ExpiryJob> before = m_jobs;
    ExpiryJob stored = job;
    stored.schemaVersion = kSchemaVersion;
    stored.lastCategory = sanitizedCategory(job.lastCategory);
    m_jobs[index] = stored;
    pruneTerminalHistory(&m_jobs);
    if (!write()) {
        m_jobs = before;
        return false;
    }
    return true;
}

bool MessageExpiryStore::remove(const QString &jobId)
{
    if (m_path.isEmpty() || jobId.isEmpty())
        return false;
    qsizetype index = -1;
    for (qsizetype i = 0; i < m_jobs.size(); ++i) {
        if (m_jobs.at(i).jobId == jobId) {
            index = i;
            break;
        }
    }
    if (index < 0)
        return false;

    const QVector<ExpiryJob> before = m_jobs;
    m_jobs.removeAt(index);
    if (!write()) {
        m_jobs = before;
        return false;
    }
    return true;
}

bool MessageExpiryStore::write()
{
    if (m_path.isEmpty() || m_writeFailureForTest)
        return false;
    QString resolved;
    if (!pathAllowed(m_path) || !resolveBoundary(m_accountRoot, &resolved)
        || resolved != m_resolvedRoot)
        return false;
    const QFileInfo current(m_path);
    if (current.isSymLink()
        || (current.exists() && !current.isFile()))
        return false;
    if (m_writeFailureAfterForTest >= 0) {
        if (m_writeFailureAfterForTest == 0)
            return false;
        --m_writeFailureAfterForTest;
    }

    QJsonArray records;
    for (const ExpiryJob &job : std::as_const(m_jobs)) {
        records.append(QJsonObject{
            { QStringLiteral("schemaVersion"), job.schemaVersion },
            { QStringLiteral("jobId"), job.jobId },
            { QStringLiteral("accountUserId"), job.accountUserId },
            { QStringLiteral("roomId"), job.roomId },
            { QStringLiteral("eventId"), job.eventId },
            { QStringLiteral("threadRootId"), job.threadRootId },
            { QStringLiteral("dueUtcMs"), double(job.dueUtcMs) },
            { QStringLiteral("state"), int(job.state) },
            { QStringLiteral("nextRetryUtcMs"), double(job.nextRetryUtcMs) },
            { QStringLiteral("attempts"), job.attempts },
            { QStringLiteral("lastCategory"),
              sanitizedCategory(job.lastCategory) },
            { QStringLiteral("requestOpId"), QString::number(job.requestOpId) },
        });
    }
    const QJsonObject root{
        { QStringLiteral("version"), kSchemaVersion },
        { QStringLiteral("jobs"), records },
    };
    const QByteArray bytes =
        QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (bytes.size() > kMaxStoreBytes)
        return false;

#ifdef Q_OS_UNIX
    if (!bindDirectory(true) || !directoryMatchesPath())
        return false;
    if (m_beforeWriteForTest)
        m_beforeWriteForTest();
    if (!directoryMatchesPath())
        return false;

    const QByteArray finalName = kStoreFile.toUtf8();
    QByteArray tempName;
    int fd = -1;
    for (int attempt = 0; attempt < 16 && fd < 0; ++attempt) {
        tempName = QByteArrayLiteral(".message-expiry.json.tmp-")
            + QByteArray::number(::getpid()) + '-'
            + QByteArray::number(++m_tempCounter);
        fd = ::openat(m_dirFd, tempName.constData(),
                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST)
            return false;
    }
    if (fd < 0)
        return false;
    qsizetype written = 0;
    while (written < bytes.size()) {
        const ssize_t count =
            ::write(fd, bytes.constData() + written,
                    size_t(bytes.size() - written));
        if (count <= 0) {
            ::close(fd);
            ::unlinkat(m_dirFd, tempName.constData(), 0);
            return false;
        }
        written += count;
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        ::unlinkat(m_dirFd, tempName.constData(), 0);
        return false;
    }
    ::close(fd);
    if (m_commitFailureForTest) {
        ::unlinkat(m_dirFd, tempName.constData(), 0);
        return false;
    }
    if (::renameat(m_dirFd, tempName.constData(),
                   m_dirFd, finalName.constData()) != 0) {
        ::unlinkat(m_dirFd, tempName.constData(), 0);
        return false;
    }
    ::fsync(m_dirFd);
    return true;
#else
    // Windows has no directory-relative replace primitive in the Qt API used
    // here; a path check before QSaveFile is racy, so fail closed until a
    // handle-bound writer exists.
    Q_UNUSED(bytes);
    if (m_beforeWriteForTest)
        m_beforeWriteForTest();
    return false;
#endif
}

StoreRemoval MessageExpiryStore::removeStore(const QString &accountRootDir,
                                             const QString &filePath)
{
    const QString expected =
        matrix::app_data::messageExpiryFile(accountRootDir);
    QString resolved;
    if (expected.isEmpty() || QDir::cleanPath(filePath) != expected
        || !resolveBoundary(accountRootDir, &resolved))
        return StoreRemoval::Refused;
#ifdef Q_OS_UNIX
    if (!QFileInfo(accountRootDir).exists())
        return StoreRemoval::Absent;
    const QByteArray dirPath = QFile::encodeName(accountRootDir);
    int fd = -1;
    if (!openDirectoryChain(accountRootDir, false, &fd))
        return StoreRemoval::Refused;
    struct stat fdStat {};
    struct stat pathStat {};
    const bool sameDirectory =
        ::fstat(fd, &fdStat) == 0
        && ::stat(dirPath.constData(), &pathStat) == 0
        && fdStat.st_dev == pathStat.st_dev && fdStat.st_ino == pathStat.st_ino;
    if (!sameDirectory) {
        ::close(fd);
        return StoreRemoval::Refused;
    }
#ifdef Q_OS_LINUX
    const QByteArray procPath =
        QByteArrayLiteral("/proc/self/fd/") + QByteArray::number(fd);
    char linkTarget[PATH_MAX + 1];
    const ssize_t length = ::readlink(
        procPath.constData(), linkTarget, sizeof(linkTarget) - 1);
    if (length <= 0) {
        ::close(fd);
        return StoreRemoval::Refused;
    }
    linkTarget[length] = '\0';
    const QString opened =
        QDir::cleanPath(QFile::decodeName(QByteArray(linkTarget, length)));
    const QString validated =
        QDir::cleanPath(QFileInfo(resolved).absoluteFilePath());
    if (opened != validated) {
        ::close(fd);
        return StoreRemoval::Refused;
    }
#endif
    if (s_beforeRemovalForTest)
        s_beforeRemovalForTest();
    const QByteArray name = kStoreFile.toUtf8();
    struct stat fileStat {};
    if (::fstatat(fd, name.constData(), &fileStat, AT_SYMLINK_NOFOLLOW) != 0) {
        const int error = errno;
        ::close(fd);
        return error == ENOENT ? StoreRemoval::Absent
                               : StoreRemoval::Failed;
    }
    if (!S_ISREG(fileStat.st_mode)) {
        ::close(fd);
        return StoreRemoval::Refused;
    }
    const int result = ::unlinkat(fd, name.constData(), 0);
    const int error = errno;
    ::close(fd);
    if (result == 0)
        return StoreRemoval::Deleted;
    return error == ENOENT ? StoreRemoval::Absent : StoreRemoval::Failed;
#else
    // No directory-handle-bound unlink on Windows in this path: refuse rather
    // than race a path-based removal.
    Q_UNUSED(expected);
    return StoreRemoval::Refused;
#endif
}

bool MessageExpiryStore::setAccountUserId(const QString &userId)
{
    if (!m_path.isEmpty())
        return false;
    m_accountUserId = userId;
    return true;
}

bool MessageExpiryStore::setAccountRoot(const QString &accountRootDir)
{
    if (!m_path.isEmpty())
        return false;
    if (hasTraversal(accountRootDir))
        return false;
    m_enforceAccountRoot = !accountRootDir.isEmpty();
    m_accountRoot = QDir::cleanPath(accountRootDir);
    return true;
}
