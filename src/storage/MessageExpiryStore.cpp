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
#include <QSaveFile>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace {
const QString kStoreFile = QStringLiteral("message-expiry.json");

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

// Rejects a symlink anywhere in the recorded root, so a linked ancestor cannot
// redirect the store outside the account boundary.
bool resolveBoundary(const QString &root, QString *resolved)
{
    if (root.isEmpty() || !QDir::isAbsolutePath(root))
        return false;
    const QString clean = QDir::cleanPath(root);
    if (clean.isEmpty() || clean == QDir::rootPath())
        return false;
    QString prefix = QDir::rootPath();
    const QStringList parts =
        clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        prefix = QDir(prefix).filePath(part);
        const QFileInfo info(prefix);
        if (info.isSymLink())
            return false;
        if (info.exists() && !info.isDir())
            return false;
    }
    *resolved = clean;
    return true;
}
}

bool MessageExpiryStore::pathAllowed(const QString &cleanPath) const
{
    if (!m_enforceAccountRoot)
        return false;
    if (m_accountRoot.isEmpty() || !QDir::isAbsolutePath(m_accountRoot))
        return false;
    return cleanPath == m_accountRoot + QLatin1Char('/') + kStoreFile;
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
    const QByteArray bytes = file.read(kMaxStoreBytes + 1);
    file.close();
    if (bytes.size() > kMaxStoreBytes) {
        m_openStatus = ExpiryOpenStatus::Corrupt;
        return false;
    }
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
        const bool duplicate =
            std::any_of(m_jobs.cbegin(), m_jobs.cend(),
                        [&job](const ExpiryJob &existing) {
                            return existing.jobId == job.jobId
                                || (existing.roomId == job.roomId
                                    && existing.eventId == job.eventId);
                        });
        if (duplicate) {
            ++m_droppedRecords;
            continue;
        }
        if (m_jobs.size() >= kMaxJobs) {
            ++m_droppedRecords;
            continue;
        }
        if (job.state == ExpiryJob::State::Requesting)
            job.state = ExpiryJob::State::OutcomeUnknown;
        m_jobs.append(job);
    }
    m_path = clean;
    m_resolvedRoot = resolved;
    m_openStatus = ExpiryOpenStatus::Ok;
    return true;
}

void MessageExpiryStore::close()
{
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

    // Confirmed and cancelled records no longer need capacity; reclaim them in
    // the same transaction that adds the accepted batch.
    QVector<ExpiryJob> active;
    active.reserve(m_jobs.size() + jobs.size());
    bool pruned = false;
    for (const ExpiryJob &existing : std::as_const(m_jobs)) {
        if (existing.state == ExpiryJob::State::Confirmed
            || existing.state == ExpiryJob::State::Cancelled) {
            pruned = true;
            continue;
        }
        active.append(existing);
    }

    QVector<ExpiryJob> added;
    for (const ExpiryJob &job : jobs) {
        if (!validateForSchedule(job)) {
            ++outcome.invalid;
            continue;
        }
        const auto clashes = [&job](const ExpiryJob &existing) {
            return existing.jobId == job.jobId
                || (existing.roomId == job.roomId
                    && existing.eventId == job.eventId);
        };
        if (std::any_of(active.cbegin(), active.cend(), clashes)
            || std::any_of(added.cbegin(), added.cend(), clashes)) {
            ++outcome.duplicates;
            continue;
        }
        if (active.size() + added.size() >= m_maxJobs) {
            ++outcome.full;
            continue;
        }
        ExpiryJob stored = job;
        stored.schemaVersion = kSchemaVersion;
        stored.lastCategory = sanitizedCategory(job.lastCategory);
        added.append(stored);
    }
    outcome.accepted = int(added.size());
    if (added.isEmpty() && !pruned)
        return outcome;

    const QVector<ExpiryJob> before = m_jobs;
    m_jobs = active;
    m_jobs += added;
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
    for (qsizetype i = 0; i < m_jobs.size(); ++i) {
        if (i == index)
            continue;
        if (m_jobs.at(i).roomId == job.roomId
            && m_jobs.at(i).eventId == job.eventId)
            return false;
    }

    const QVector<ExpiryJob> before = m_jobs;
    ExpiryJob stored = job;
    stored.schemaVersion = kSchemaVersion;
    stored.lastCategory = sanitizedCategory(job.lastCategory);
    m_jobs[index] = stored;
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

    if (!QDir().mkpath(QFileInfo(m_path).absolutePath()))
        return false;
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        return false;
    }
    if (m_commitFailureForTest) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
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
    const QFileInfo info(expected);
    if (info.isSymLink() || (info.exists() && !info.isFile()))
        return StoreRemoval::Refused;
    if (!info.exists())
        return StoreRemoval::Absent;
    return QFile::remove(expected) ? StoreRemoval::Deleted
                                   : StoreRemoval::Failed;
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
    m_enforceAccountRoot = !accountRootDir.isEmpty();
    m_accountRoot = QDir::cleanPath(accountRootDir);
    return true;
}
