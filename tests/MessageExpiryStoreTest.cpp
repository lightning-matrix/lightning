#include "storage/AppDataPaths.h"
#include "storage/MessageExpiryStore.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <algorithm>
#include <type_traits>
#include <utility>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif
#ifdef Q_OS_WIN
#include <QProcess>
#endif

namespace {
const QString kAccount = QStringLiteral("@me:example.org");
constexpr qint64 kNow = 1'800'000'000'000;

ExpiryJob makeJob(int n, qint64 due = kNow + 60'000)
{
    ExpiryJob job;
    job.schemaVersion = MessageExpiryStore::kSchemaVersion;
    job.jobId = QStringLiteral("job-%1").arg(n);
    job.accountUserId = kAccount;
    job.roomId = QStringLiteral("!room%1:example.org").arg(n);
    job.eventId = QStringLiteral("$event%1:example.org").arg(n);
    job.dueUtcMs = due;
    return job;
}

QJsonObject jobJson(const ExpiryJob &job)
{
    return QJsonObject{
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
        { QStringLiteral("lastCategory"), job.lastCategory },
        { QStringLiteral("requestOpId"), double(job.requestOpId) },
    };
}

bool writeFile(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
}

static_assert(!std::is_copy_constructible_v<MessageExpiryStore>);
static_assert(!std::is_copy_assignable_v<MessageExpiryStore>);

class MessageExpiryStoreTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void aJobRoundTripsAndSurvivesRestart()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path =
            matrix::app_data::messageExpiryFile(root);
        QCOMPARE(path, root + QStringLiteral("/message-expiry.json"));
        QVERIFY(!path.isEmpty());

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::NotFound);

        ExpiryJob job = makeJob(1);
        job.threadRootId = QStringLiteral("$root:example.org");
        job.state = ExpiryJob::State::WaitingConnection;
        job.nextRetryUtcMs = kNow + 90'000;
        job.attempts = 2;
        job.lastCategory = QStringLiteral("rate_limited");
        job.requestOpId = (quint64(1) << 53) + 1;
        QCOMPARE(store.schedule(job), ScheduleResult::Ok);
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, job.jobId);
        QCOMPARE(store.jobs().first().state, job.state);
        store.close();

        MessageExpiryStore restarted;
        restarted.setAccountUserId(kAccount);
        restarted.setAccountRoot(root);
        QVERIFY(restarted.open(path));
        QCOMPARE(restarted.openStatus(), ExpiryOpenStatus::Ok);
        QCOMPARE(restarted.jobs().size(), 1);
        const ExpiryJob stored = restarted.jobs().first();
        QCOMPARE(stored.schemaVersion, job.schemaVersion);
        QCOMPARE(stored.jobId, job.jobId);
        QCOMPARE(stored.accountUserId, job.accountUserId);
        QCOMPARE(stored.roomId, job.roomId);
        QCOMPARE(stored.eventId, job.eventId);
        QCOMPARE(stored.threadRootId, job.threadRootId);
        QCOMPARE(stored.dueUtcMs, job.dueUtcMs);
        QCOMPARE(stored.state, job.state);
        QCOMPARE(stored.nextRetryUtcMs, job.nextRetryUtcMs);
        QCOMPARE(stored.attempts, job.attempts);
        QCOMPARE(stored.lastCategory, job.lastCategory);
        QCOMPARE(stored.requestOpId, job.requestOpId);
    }

    void restartPreservesEveryPendingState()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QVector<ExpiryJob::State> states{
            ExpiryJob::State::Scheduled,
            ExpiryJob::State::WaitingAccount,
            ExpiryJob::State::WaitingConnection,
            ExpiryJob::State::RetryWait,
            ExpiryJob::State::Confirmed,
            ExpiryJob::State::Failed,
            ExpiryJob::State::Cancelled,
            ExpiryJob::State::OutcomeUnknown,
        };

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        for (int i = 0; i < states.size(); ++i) {
            ExpiryJob job = makeJob(i);
            job.state = states.at(i);
            QCOMPARE(store.schedule(job), ScheduleResult::Ok);
        }
        store.close();

        MessageExpiryStore restarted;
        restarted.setAccountUserId(kAccount);
        restarted.setAccountRoot(root);
        QVERIFY(restarted.open(path));
        QCOMPARE(restarted.jobs().size(), states.size());
        for (int i = 0; i < states.size(); ++i)
            QCOMPARE(restarted.jobs().at(i).state, states.at(i));
    }

    void aDuplicateRoomEventIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);

        ExpiryJob duplicate = makeJob(1);
        duplicate.jobId = QStringLiteral("another-job");
        QCOMPARE(store.schedule(duplicate), ScheduleResult::Duplicate);
        QCOMPARE(store.jobs().size(), 1);

        store.close();
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
    }

    void theThousandAndFirstJobIsRefusedWithoutDroppingAny()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        for (int i = 0; i < MessageExpiryStore::kMaxJobs; ++i)
            QCOMPARE(store.schedule(makeJob(i)), ScheduleResult::Ok);
        QCOMPARE(store.jobs().size(), MessageExpiryStore::kMaxJobs);

        QCOMPARE(store.schedule(makeJob(MessageExpiryStore::kMaxJobs)),
                 ScheduleResult::Full);
        QCOMPARE(store.jobs().size(), MessageExpiryStore::kMaxJobs);
        QCOMPARE(store.jobs().constLast().jobId,
                 QStringLiteral("job-%1").arg(MessageExpiryStore::kMaxJobs - 1));
    }

    void loadingMoreThanTheQueueCapDropsTheExcess()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QJsonArray records;
        for (int i = 0; i <= MessageExpiryStore::kMaxJobs; ++i)
            records.append(jobJson(makeJob(i)));
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"), records },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), MessageExpiryStore::kMaxJobs);
        QCOMPARE(store.droppedRecords(), 1);
        QCOMPARE(store.jobs().constFirst().jobId, QStringLiteral("job-0"));
        QCOMPARE(store.jobs().constLast().jobId,
                 QStringLiteral("job-%1").arg(MessageExpiryStore::kMaxJobs - 1));
    }

    void invalidIdsTimesAndAccountsAreRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));

        QVector<ExpiryJob> invalid;
        ExpiryJob job = makeJob(1);
        job.jobId.clear();
        invalid.append(job);
        job = makeJob(1);
        job.roomId = QStringLiteral("room");
        invalid.append(job);
        job = makeJob(1);
        job.eventId.clear();
        invalid.append(job);
        job = makeJob(1);
        job.eventId = QStringLiteral("~local-echo");
        invalid.append(job);
        job = makeJob(1);
        job.threadRootId = QStringLiteral("not-an-event");
        invalid.append(job);
        job = makeJob(1);
        job.dueUtcMs = 0;
        invalid.append(job);
        job = makeJob(1);
        job.dueUtcMs = -1;
        invalid.append(job);
        job = makeJob(1);
        job.dueUtcMs = MessageExpiryStore::kMaxDueUtcMs + 1;
        invalid.append(job);
        job = makeJob(1);
        job.accountUserId.clear();
        invalid.append(job);
        job = makeJob(1);
        job.accountUserId = QStringLiteral("@other:example.org");
        invalid.append(job);
        job = makeJob(1);
        job.state = static_cast<ExpiryJob::State>(99);
        invalid.append(job);
        job = makeJob(1);
        job.attempts = -1;
        invalid.append(job);
        job = makeJob(1);
        job.nextRetryUtcMs = -1;
        invalid.append(job);

        for (const ExpiryJob &candidate : std::as_const(invalid)) {
            QCOMPARE(store.schedule(candidate), ScheduleResult::Invalid);
            QCOMPARE(store.jobs().size(), 0);
        }
        QVERIFY(!QFile::exists(path));
    }

    void aFailedCommitLeavesTheOldFileAndMemoryUntouched()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
        const QByteArray oldBytes = readFile(path);
        QVERIFY(!oldBytes.isEmpty());

        store.setCommitFailureForTest(true);
        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::PersistFailed);
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, QStringLiteral("job-1"));
        QCOMPARE(readFile(path), oldBytes);

        ExpiryJob changed = store.jobs().first();
        changed.state = ExpiryJob::State::Confirmed;
        QVERIFY(!store.update(changed));
        QCOMPARE(store.jobs().first().state, ExpiryJob::State::Scheduled);
        QVERIFY(!store.remove(QStringLiteral("job-1")));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(readFile(path), oldBytes);
    }

    void aStorePathOccupiedByADirectoryIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QVERIFY(QDir().mkpath(path));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Corrupt);
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);
        QVERIFY(store.jobs().isEmpty());
        QVERIFY(QFileInfo(path).isDir());
    }

    void anUnsupportedSchemaIsLeftByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QByteArray original =
            QByteArrayLiteral("{\"version\":2,\"jobs\":[]}");
        QVERIFY(writeFile(path, original));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::UnsupportedVersion);
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(readFile(path), original);
    }

    void aCorruptFileIsLeftByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QByteArray original = QByteArrayLiteral("{this is not json");
        QVERIFY(writeFile(path, original));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Corrupt);
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(readFile(path), original);
    }

    void aLoadedRequestingJobBecomesOutcomeUnknown()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        ExpiryJob job = makeJob(1);
        job.state = ExpiryJob::State::Requesting;
        job.requestOpId = 9;
        QCOMPARE(store.schedule(job), ScheduleResult::Ok);
        store.close();

        MessageExpiryStore restarted;
        restarted.setAccountUserId(kAccount);
        restarted.setAccountRoot(root);
        QVERIFY(restarted.open(path));
        QCOMPARE(restarted.jobs().size(), 1);
        QCOMPARE(restarted.jobs().first().state,
                 ExpiryJob::State::OutcomeUnknown);
    }

    void onlyTheAllowlistedMetadataKeysArePersisted()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        ExpiryJob job = makeJob(1);
        job.threadRootId = QStringLiteral("$root:example.org");
        job.lastCategory = QStringLiteral("rejected");
        QCOMPARE(store.schedule(job), ScheduleResult::Ok);
        store.close();

        const QByteArray bytes = readFile(path);
        QVERIFY(!bytes.isEmpty());
        const QJsonObject rootObject =
            QJsonDocument::fromJson(bytes).object();
        const QJsonObject stored =
            rootObject.value(QStringLiteral("jobs")).toArray().at(0).toObject();
        QStringList keys = stored.keys();
        keys.sort();
        QCOMPARE(keys,
                 (QStringList{
                     QStringLiteral("accountUserId"),
                     QStringLiteral("attempts"),
                     QStringLiteral("dueUtcMs"),
                     QStringLiteral("eventId"),
                     QStringLiteral("jobId"),
                     QStringLiteral("lastCategory"),
                     QStringLiteral("nextRetryUtcMs"),
                     QStringLiteral("requestOpId"),
                     QStringLiteral("roomId"),
                     QStringLiteral("schemaVersion"),
                     QStringLiteral("state"),
                     QStringLiteral("threadRootId"),
                 }));
    }

    void plantedMessageTextCannotReachDisk()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QByteArray body =
            QByteArrayLiteral("PRIVATE-BODY-MUST-NOT-REACH-DISK");
        ExpiryJob seeded = makeJob(1);
        QJsonObject record = jobJson(seeded);
        record.insert(QStringLiteral("lastCategory"), QString::fromLatin1(body));
        record.insert(QStringLiteral("body"), QString::fromLatin1(body));
        record.insert(QStringLiteral("preview"), QString::fromLatin1(body));
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"), QJsonArray{ record } },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().lastCategory, QStringLiteral("other"));
        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::Ok);

        const QByteArray bytes = readFile(path);
        QVERIFY(!bytes.isEmpty());
        QVERIFY2(!bytes.contains(body), bytes.constData());
    }

    void anUnknownRecordSchemaIsLeftByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QJsonObject record = jobJson(makeJob(1));
        record.insert(QStringLiteral("schemaVersion"), 99);
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"), QJsonArray{ record } },
        };
        const QByteArray original =
            QJsonDocument(document).toJson(QJsonDocument::Compact);
        QVERIFY(writeFile(path, original));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::UnsupportedVersion);
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(readFile(path), original);
    }

    void anOversizedFileIsRefusedAndLeftIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QByteArray original = QByteArrayLiteral("{\"version\":1,\"jobs\":[]}");
        original.append(QByteArray(
            int(MessageExpiryStore::kMaxStoreBytes) + 1 - original.size(), ' '));
        QVERIFY(original.size() > MessageExpiryStore::kMaxStoreBytes);
        QVERIFY(writeFile(path, original));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Corrupt);
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(readFile(path), original);
    }

    void serializedQueueOverTheByteLimitIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));

        const QString filler(
            int(MessageExpiryStore::kMaxStoreBytes / 3) + 4096,
            QLatin1Char('a'));
        auto bigJob = [&filler](int n) {
            ExpiryJob job = makeJob(n);
            job.jobId = filler + QString::number(n);
            return job;
        };
        const ExpiryJob first = bigJob(1);
        const ExpiryJob second = bigJob(2);
        QCOMPARE(store.schedule(first), ScheduleResult::Ok);
        QCOMPARE(store.schedule(second), ScheduleResult::Ok);
        const QByteArray oldBytes = readFile(path);
        QVERIFY(!oldBytes.isEmpty());

        QCOMPARE(store.schedule(bigJob(3)), ScheduleResult::PersistFailed);
        QCOMPARE(store.jobs().size(), 2);
        QCOMPARE(store.jobs().constLast().jobId, second.jobId);
        QCOMPARE(readFile(path), oldBytes);
        store.close();

        QVERIFY(store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Ok);
        QCOMPARE(store.jobs().size(), 2);
    }

    void aNonRegularStoreFileIsRefused()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QVERIFY(QDir().mkpath(root));
        QVERIFY(::mkfifo(QFile::encodeName(path).constData(), 0600) == 0);

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Corrupt);
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);
        QVERIFY(QFileInfo(path).exists());
#else
        QSKIP("a POSIX FIFO needs a Unix host");
#endif
    }

    void fractionalAndOutOfRangeNumbersAreDropped()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QJsonArray records;
        records.append(jobJson(makeJob(1)));
        auto add = [&records](int n, const QString &key, const QJsonValue &value) {
            QJsonObject object = jobJson(makeJob(n));
            object.insert(key, value);
            records.append(object);
        };
        add(2, QStringLiteral("dueUtcMs"), 1e300);
        add(3, QStringLiteral("dueUtcMs"), double(kNow) + 0.5);
        add(4, QStringLiteral("attempts"), 1.5);
        add(5, QStringLiteral("state"), 2.5);
        add(6, QStringLiteral("nextRetryUtcMs"), 1e300);
        add(7, QStringLiteral("requestOpId"), 1.5);
        add(8, QStringLiteral("requestOpId"), 1e30);
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"), records },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, QStringLiteral("job-1"));
        QCOMPARE(store.droppedRecords(), 7);
    }

    void bareIdentifierPrefixesAreRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));

        QVector<ExpiryJob> invalid;
        ExpiryJob job = makeJob(1);
        job.roomId = QStringLiteral("!");
        invalid.append(job);
        job = makeJob(1);
        job.eventId = QStringLiteral("$");
        invalid.append(job);
        job = makeJob(1);
        job.threadRootId = QStringLiteral("$");
        invalid.append(job);
        job = makeJob(1);
        job.accountUserId = QStringLiteral("@");
        invalid.append(job);
        for (const ExpiryJob &candidate : std::as_const(invalid)) {
            QCOMPARE(store.schedule(candidate), ScheduleResult::Invalid);
            QCOMPARE(store.jobs().size(), 0);
        }
        QVERIFY(!QFile::exists(path));
    }

    void duplicateJobIdsAreRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);

        ExpiryJob shared = makeJob(2);
        shared.jobId = QStringLiteral("job-1");
        QCOMPARE(store.schedule(shared), ScheduleResult::Duplicate);
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().eventId, makeJob(1).eventId);

        store.close();
        QJsonObject first = jobJson(makeJob(1));
        QJsonObject second = jobJson(makeJob(2));
        second.insert(QStringLiteral("jobId"), QStringLiteral("job-1"));
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"), QJsonArray{ first, second } },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().eventId, makeJob(1).eventId);
        QCOMPARE(store.droppedRecords(), 1);

        ExpiryJob changed = store.jobs().first();
        changed.state = ExpiryJob::State::Confirmed;
        QVERIFY(store.update(changed));
        QCOMPARE(store.jobs().first().state, ExpiryJob::State::Confirmed);
        QVERIFY(store.remove(QStringLiteral("job-1")));
        QVERIFY(store.jobs().isEmpty());
    }

    void aLinkedExpiryFileIsRefused()
    {
#ifdef Q_OS_WIN
        QSKIP("symlink creation needs elevated privileges on Windows");
#endif
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QVERIFY(QDir().mkpath(root));
        const QString outside = dir.filePath(QStringLiteral("outside.json"));
        QVERIFY(writeFile(outside, QByteArrayLiteral("{\"version\":1,\"jobs\":[]}")));
        QVERIFY(QFile::link(outside, path));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::PathRejected);
        QVERIFY(store.jobs().isEmpty());
        QVERIFY(QFileInfo(path).isSymLink());
        QCOMPARE(readFile(outside), QByteArrayLiteral("{\"version\":1,\"jobs\":[]}"));
    }

    void aLinkedAccountDirectoryIsRefused()
    {
#ifdef Q_OS_WIN
        QSKIP("symlink creation needs elevated privileges on Windows");
#endif
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString realRoot = dir.filePath(QStringLiteral("real"));
        QVERIFY(QDir().mkpath(realRoot));
        const QString linkedRoot = dir.filePath(QStringLiteral("account"));
        QVERIFY(QFile::link(realRoot, linkedRoot));
        const QString path = matrix::app_data::messageExpiryFile(linkedRoot);

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(linkedRoot);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::PathRejected);
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);
        QVERIFY(!QFile::exists(realRoot + QStringLiteral("/message-expiry.json")));
    }

    void aLinkedAncestorIsRefused()
    {
#ifdef Q_OS_WIN
        QSKIP("symlink creation needs elevated privileges on Windows");
#endif
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString realBase = dir.filePath(QStringLiteral("real"));
        QVERIFY(QDir().mkpath(realBase + QStringLiteral("/mid/account")));
        const QString linkedBase = dir.filePath(QStringLiteral("linked"));
        QVERIFY(QFile::link(realBase, linkedBase));
        const QString root =
            linkedBase + QStringLiteral("/mid/account");
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QString target =
            realBase + QStringLiteral("/mid/account/message-expiry.json");
        QVERIFY(writeFile(target, QByteArrayLiteral("outside-keep")));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::PathRejected);
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);
        QCOMPARE(MessageExpiryStore::removeStore(root, path),
                 StoreRemoval::Refused);
        QCOMPARE(readFile(target), QByteArrayLiteral("outside-keep"));
    }

    void changingTheAccountDirectoryAfterOpenRefusesWrites()
    {
#ifdef Q_OS_WIN
        QSKIP("symlink creation needs elevated privileges on Windows");
#endif
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString moved = dir.filePath(QStringLiteral("moved"));
        const QString outsideDir = dir.filePath(QStringLiteral("outside"));
        QVERIFY(QDir().mkpath(outsideDir));
        const QString outsideFile =
            outsideDir + QStringLiteral("/message-expiry.json");
        QVERIFY(writeFile(outsideFile, QByteArrayLiteral("outside-keep")));
        const QString path = matrix::app_data::messageExpiryFile(root);

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
        const QByteArray oldBytes = readFile(path);
        QVERIFY(!oldBytes.isEmpty());

        QVERIFY(QDir().rename(root, moved));
        QVERIFY(QFile::link(outsideDir, root));

        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::PersistFailed);
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, QStringLiteral("job-1"));
        ExpiryJob changed = store.jobs().first();
        changed.state = ExpiryJob::State::Confirmed;
        QVERIFY(!store.update(changed));
        QCOMPARE(store.jobs().first().state, ExpiryJob::State::Scheduled);
        QVERIFY(!store.remove(QStringLiteral("job-1")));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(readFile(moved + QStringLiteral("/message-expiry.json")),
                 oldBytes);
        QCOMPARE(readFile(outsideFile), QByteArrayLiteral("outside-keep"));
        QCOMPARE(MessageExpiryStore::removeStore(root, path),
                 StoreRemoval::Refused);
        QCOMPARE(readFile(outsideFile), QByteArrayLiteral("outside-keep"));
    }

    void aDirectoryChangeAfterValidationIsRefused()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString moved = dir.filePath(QStringLiteral("moved"));
        const QString outsideDir = dir.filePath(QStringLiteral("outside"));
        QVERIFY(QDir().mkpath(outsideDir));
        const QString outsideFile =
            outsideDir + QStringLiteral("/message-expiry.json");
        QVERIFY(writeFile(outsideFile, QByteArrayLiteral("outside-keep")));
        const QString path = matrix::app_data::messageExpiryFile(root);

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
        const QByteArray oldBytes = readFile(path);
        QVERIFY(!oldBytes.isEmpty());

        bool hookRan = false;
        store.setBeforeWriteForTest([&] {
            hookRan = true;
            QDir().rename(root, moved);
            QFile::link(outsideDir, root);
        });
        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::PersistFailed);
        QVERIFY(hookRan);
        store.setBeforeWriteForTest({});

        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, QStringLiteral("job-1"));
        QCOMPARE(readFile(moved + QStringLiteral("/message-expiry.json")),
                 oldBytes);
        QCOMPARE(readFile(outsideFile), QByteArrayLiteral("outside-keep"));
#else
        QSKIP("the directory-descriptor race hook is POSIX-only");
#endif
    }

    void aChangeBeforeFirstBindingIsRefused()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString outsideDir = dir.filePath(QStringLiteral("outside"));
        QVERIFY(QDir().mkpath(outsideDir));
        const QString outsideFile =
            outsideDir + QStringLiteral("/message-expiry.json");
        QVERIFY(writeFile(outsideFile, QByteArrayLiteral("outside-keep")));
        const QString path = matrix::app_data::messageExpiryFile(root);

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::NotFound);

        bool hookRan = false;
        store.setBeforeBindForTest([&] {
            hookRan = true;
            QFile::link(outsideDir, root);
        });
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);
        QVERIFY(hookRan);
        store.setBeforeBindForTest({});

        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(readFile(outsideFile), QByteArrayLiteral("outside-keep"));
#else
        QSKIP("the directory-chain bind is POSIX-only");
#endif
    }

    void startupReadIsRefusedAfterValidation()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        QVERIFY(QDir().mkpath(root));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QVERIFY(writeFile(path, QByteArrayLiteral("{\"version\":1,\"jobs\":[]}")));
        const QString outside = dir.filePath(QStringLiteral("outside.json"));
        QVERIFY(writeFile(outside, QByteArrayLiteral("outside-keep")));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        store.setBeforeReadForTest([&] {
            QVERIFY(QFile::remove(path));
            QVERIFY(QFile::link(outside, path));
        });
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::PathRejected);
        store.setBeforeReadForTest({});
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(readFile(outside), QByteArrayLiteral("outside-keep"));
#else
        QSKIP("the startup read is bound by a POSIX directory descriptor");
#endif
    }

    void aChangedTargetDuringRemovalIsRefused()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        QVERIFY(QDir().mkpath(root));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QVERIFY(writeFile(path, QByteArrayLiteral("previous")));
        const QString outside = dir.filePath(QStringLiteral("outside.json"));
        QVERIFY(writeFile(outside, QByteArrayLiteral("outside-keep")));

        bool hookRan = false;
        MessageExpiryStore::setBeforeRemovalForTest([&] {
            hookRan = true;
            QVERIFY(QFile::remove(path));
            QVERIFY(QFile::link(outside, path));
        });
        QCOMPARE(MessageExpiryStore::removeStore(root, path),
                 StoreRemoval::Refused);
        MessageExpiryStore::setBeforeRemovalForTest({});
        QVERIFY(hookRan);
        QCOMPARE(readFile(outside), QByteArrayLiteral("outside-keep"));
        QVERIFY(QFileInfo(path).isSymLink());
#else
        QSKIP("removal is bound by a POSIX directory descriptor");
#endif
    }

    void aWindowsChangeAfterValidationIsRefused()
    {
#ifdef Q_OS_WIN
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        QVERIFY(QDir().mkpath(root));
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QByteArray original =
            QJsonDocument(QJsonObject{
                { QStringLiteral("version"),
                  MessageExpiryStore::kSchemaVersion },
                { QStringLiteral("jobs"), QJsonArray{ jobJson(makeJob(1)) } },
            }).toJson(QJsonDocument::Compact);
        QVERIFY(writeFile(path, original));

        const QString moved = dir.filePath(QStringLiteral("moved"));
        const QString outsideDir = dir.filePath(QStringLiteral("outside"));
        QVERIFY(QDir().mkpath(outsideDir));
        const QString outsideFile =
            outsideDir + QStringLiteral("/message-expiry.json");
        QVERIFY(writeFile(outsideFile, QByteArrayLiteral("outside-keep")));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Ok);
        QCOMPARE(store.jobs().size(), 1);

        bool hookRan = false;
        store.setBeforeWriteForTest([&] {
            hookRan = true;
            QVERIFY(QDir().rename(root, moved));
            QProcess mklink;
            mklink.start(QStringLiteral("cmd"),
                         QStringList{ QStringLiteral("/c"),
                                      QStringLiteral("mklink"),
                                      QStringLiteral("/J"),
                                      QDir::toNativeSeparators(root),
                                      QDir::toNativeSeparators(outsideDir) });
            QVERIFY(mklink.waitForFinished(15000));
            QCOMPARE(mklink.exitCode(), 0);
        });
        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::PersistFailed);
        QVERIFY(hookRan);
        store.setBeforeWriteForTest({});

        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, QStringLiteral("job-1"));
        QCOMPARE(readFile(moved + QStringLiteral("/message-expiry.json")),
                 original);
        QCOMPARE(readFile(outsideFile), QByteArrayLiteral("outside-keep"));
#else
        QSKIP("the fail-closed Windows writer is Windows-only");
#endif
    }

    void boundaryPrefixesPreserveNativeRoots()
    {
#ifdef Q_OS_WIN
        const QStringList drive =
            MessageExpiryStore::boundaryPrefixes(
                QStringLiteral("C:\\Users\\me\\account"));
        QVERIFY(!drive.isEmpty());
        QCOMPARE(drive.first(), QStringLiteral("C:/"));
        QCOMPARE(drive.last(), QStringLiteral("C:/Users/me/account"));

        const QStringList unc =
            MessageExpiryStore::boundaryPrefixes(
                QStringLiteral("//server/share/team/account"));
        QVERIFY(!unc.isEmpty());
        QCOMPARE(unc.first(), QStringLiteral("//server/share"));
        QCOMPARE(unc.last(), QStringLiteral("//server/share/team/account"));

        QVERIFY(MessageExpiryStore::boundaryPrefixes(
                    QStringLiteral("C:\\data\\..\\account"))
                    .isEmpty());
#else
        QSKIP("this case asserts native Windows drive and UNC prefixes");
#endif
    }

    void boundaryPrefixesNormalizeRedundantSeparators()
    {
#ifndef Q_OS_WIN
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QStringList plain = MessageExpiryStore::boundaryPrefixes(root);
        const QStringList redundant =
            MessageExpiryStore::boundaryPrefixes(root + QStringLiteral("//"));
        QCOMPARE(plain, redundant);
        QCOMPARE(plain.constLast(), QDir::cleanPath(root));
        QVERIFY(MessageExpiryStore::boundaryPrefixes(
                    root + QStringLiteral("/../outside"))
                    .isEmpty());
#endif
    }

    void aWindowsJunctionAncestorIsRefused()
    {
#ifdef Q_OS_WIN
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString realBase = dir.filePath(QStringLiteral("real"));
        QVERIFY(QDir().mkpath(realBase + QStringLiteral("/mid/account")));
        const QString linkedBase = dir.filePath(QStringLiteral("linked"));
        QProcess mklink;
        mklink.start(QStringLiteral("cmd"),
                     { QStringLiteral("/c"), QStringLiteral("mklink"),
                       QStringLiteral("/J"),
                       QDir::toNativeSeparators(linkedBase),
                       QDir::toNativeSeparators(realBase) });
        QVERIFY(mklink.waitForFinished(15000));
        QCOMPARE(mklink.exitCode(), 0);
        QVERIFY(QFileInfo(linkedBase).isJunction());

        const QString root = linkedBase + QStringLiteral("/mid/account");
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QString target =
            realBase + QStringLiteral("/mid/account/message-expiry.json");
        QVERIFY(writeFile(target, QByteArrayLiteral("outside-keep")));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::PathRejected);
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);
        QCOMPARE(MessageExpiryStore::removeStore(root, path),
                 StoreRemoval::Refused);
        QCOMPARE(readFile(target), QByteArrayLiteral("outside-keep"));
#else
        QSKIP("directory junctions are a Windows filesystem feature");
#endif
    }

    void anOpenStoreCannotBeRebound()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString otherRoot = dir.filePath(QStringLiteral("other"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        QVERIFY(store.setAccountUserId(kAccount));
        QVERIFY(store.setAccountRoot(root));
        QVERIFY(store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::NotFound);

        QVERIFY(!store.setAccountUserId(QStringLiteral("@other:example.org")));
        QVERIFY(!store.setAccountRoot(otherRoot));
        QCOMPARE(store.filePath(), path);
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);

        store.close();
        QVERIFY(store.setAccountUserId(QStringLiteral("@other:example.org")));
        QVERIFY(store.setAccountRoot(otherRoot));
        QVERIFY(store.open(matrix::app_data::messageExpiryFile(otherRoot)));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::NotFound);
        ExpiryJob other = makeJob(2);
        other.accountUserId = QStringLiteral("@other:example.org");
        QCOMPARE(store.schedule(other), ScheduleResult::Ok);
        QCOMPARE(store.jobs().first().accountUserId,
                 QStringLiteral("@other:example.org"));
    }

    void foreignAccountRecordsAreDropped()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        ExpiryJob own = makeJob(1);
        ExpiryJob foreign = makeJob(2);
        foreign.accountUserId = QStringLiteral("@other:example.org");
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"),
              QJsonArray{ jobJson(own), jobJson(foreign) } },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, own.jobId);
        QCOMPARE(store.droppedRecords(), 1);
    }

    void malformedRecordsAreDroppedWithACounter()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        ExpiryJob badRoom = makeJob(1);
        badRoom.roomId = QStringLiteral("room");
        ExpiryJob badEvent = makeJob(2);
        badEvent.eventId = QStringLiteral("event");
        ExpiryJob badTime = makeJob(3);
        badTime.dueUtcMs = 0;
        ExpiryJob badThread = makeJob(4);
        badThread.threadRootId = QStringLiteral("root");
        ExpiryJob good = makeJob(5);
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"),
              QJsonArray{ jobJson(badRoom), jobJson(badEvent), jobJson(badTime),
                          jobJson(badThread), jobJson(good) } },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().jobId, good.jobId);
        QCOMPARE(store.droppedRecords(), 4);
    }

    void aPathOutsideTheRecordedRootIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString outside =
            dir.filePath(QStringLiteral("outside/message-expiry.json"));
        QCOMPARE(matrix::app_data::messageExpiryFile(root),
                 root + QStringLiteral("/message-expiry.json"));
        QVERIFY(matrix::app_data::messageExpiryFile(
                    root + QStringLiteral("/../outside")).isEmpty());
        QVERIFY(matrix::app_data::messageExpiryFile(QString()).isEmpty());

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(!store.open(outside));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::PathRejected);
        QVERIFY(store.jobs().isEmpty());
        QVERIFY(!QFile::exists(outside));
        QVERIFY(store.open(matrix::app_data::messageExpiryFile(root)));
    }

    void messageExpiryPathAcceptsRedundantSeparatorsButNotTraversal()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString expected = root + QStringLiteral("/message-expiry.json");
        QCOMPARE(matrix::app_data::messageExpiryFile(root + QStringLiteral("/")),
                 expected);
        QCOMPARE(matrix::app_data::messageExpiryFile(root + QStringLiteral("//")),
                 expected);
        QVERIFY(matrix::app_data::messageExpiryFile(
                    root + QStringLiteral("/../outside")).isEmpty());
        const QString native = QDir::toNativeSeparators(root);
        QCOMPARE(matrix::app_data::messageExpiryFile(
                     native + QDir::separator()),
                 expected);
    }

    void setAccountRootRejectsTraversal()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        MessageExpiryStore store;
        QVERIFY(!store.setAccountRoot(root + QStringLiteral("/../outside")));
        QVERIFY(store.setAccountRoot(root));
    }

    void anUnboundStoreRefusesToOpen()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);

        MessageExpiryStore store;
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Unbound);
        QVERIFY(store.jobs().isEmpty());
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::PersistFailed);

        store.setAccountUserId(kAccount);
        QVERIFY(!store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::Unbound);

        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.openStatus(), ExpiryOpenStatus::NotFound);
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
    }

    void removeStoreDeletesOnlyThatFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        const QString sibling = root + QStringLiteral("/other.json");
        const QString outside = dir.filePath(QStringLiteral("outside.json"));
        QVERIFY(writeFile(path, QByteArrayLiteral("{\"version\":1,\"jobs\":[]}")));
        QVERIFY(writeFile(sibling, QByteArrayLiteral("keep")));
        QVERIFY(writeFile(outside, QByteArrayLiteral("keep")));

        QCOMPARE(MessageExpiryStore::removeStore(root, sibling),
                 StoreRemoval::Refused);
        QCOMPARE(MessageExpiryStore::removeStore(root, outside),
                 StoreRemoval::Refused);
        QCOMPARE(MessageExpiryStore::removeStore(
                     root + QStringLiteral("/../"), path),
                 StoreRemoval::Refused);
        QCOMPARE(readFile(sibling), QByteArrayLiteral("keep"));
        QCOMPARE(readFile(outside), QByteArrayLiteral("keep"));

        QCOMPARE(MessageExpiryStore::removeStore(root, path),
                 StoreRemoval::Deleted);
        QVERIFY(!QFile::exists(path));
        QCOMPARE(readFile(sibling), QByteArrayLiteral("keep"));
        QCOMPARE(MessageExpiryStore::removeStore(root, path),
                 StoreRemoval::Absent);
        QCOMPARE(readFile(sibling), QByteArrayLiteral("keep"));
    }

    void updateAndRemoveReachTheFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::Ok);

        ExpiryJob changed = store.jobs().first();
        changed.state = ExpiryJob::State::Confirmed;
        QVERIFY(store.update(changed));
        QVERIFY(store.remove(QStringLiteral("job-2")));
        QVERIFY(!store.remove(QStringLiteral("missing")));
        store.close();

        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(store.jobs().first().state, ExpiryJob::State::Confirmed);
    }

    void aBatchCommitFailureAddsNothing()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
        const QByteArray oldBytes = readFile(path);

        store.setCommitFailureForTest(true);
        const ScheduleBatchOutcome outcome =
            store.scheduleBatch({ makeJob(2), makeJob(3) });
        QVERIFY(outcome.persistFailed);
        QCOMPARE(outcome.accepted, 0);
        QCOMPARE(store.jobs().size(), 1);
        QCOMPARE(readFile(path), oldBytes);

        MessageExpiryStore reopened;
        reopened.setAccountUserId(kAccount);
        reopened.setAccountRoot(root);
        QVERIFY(reopened.open(path));
        QCOMPARE(reopened.jobs().size(), 1);
        QCOMPARE(reopened.jobs().first().jobId, QStringLiteral("job-1"));
    }

    void aBatchReportsDuplicatesAndInvalidJobsSeparately()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);

        ExpiryJob invalid = makeJob(9);
        invalid.eventId = QStringLiteral("not-an-event");
        const ScheduleBatchOutcome outcome =
            store.scheduleBatch({ makeJob(1), makeJob(2), invalid });
        QCOMPARE(outcome.accepted, 1);
        QCOMPARE(outcome.duplicates, 1);
        QCOMPARE(outcome.invalid, 1);
        QCOMPARE(store.jobs().size(), 2);
    }

    void aBatchReclaimsConfirmedCapacity()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        store.setMaxJobsForTest(2);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);
        QCOMPARE(store.schedule(makeJob(2)), ScheduleResult::Ok);
        QCOMPARE(store.schedule(makeJob(3)), ScheduleResult::Full);

        ExpiryJob done = store.jobs().first();
        done.state = ExpiryJob::State::Confirmed;
        QVERIFY(store.update(done));
        const ScheduleBatchOutcome outcome = store.scheduleBatch({ makeJob(4) });
        QCOMPARE(outcome.accepted, 1);
        // History is kept, but the confirmed row no longer blocks capacity.
        QCOMPARE(store.jobs().size(), 3);
        QCOMPARE(store.jobs().first().state, ExpiryJob::State::Confirmed);
    }

    void aCancelledRowDoesNotHideItsReplacementAfterRestart()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        QVERIFY(store.open(path));
        QCOMPARE(store.schedule(makeJob(1)), ScheduleResult::Ok);

        ExpiryJob cancelled = store.jobs().first();
        cancelled.state = ExpiryJob::State::Cancelled;
        QVERIFY(store.update(cancelled));
        ExpiryJob replacement = makeJob(1);
        replacement.jobId = QStringLiteral("replacement");
        QCOMPARE(store.schedule(replacement), ScheduleResult::Ok);
        QCOMPARE(store.jobs().size(), 2);
        store.close();

        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(), 2);
        bool sawReplacement = false;
        bool sawCancelled = false;
        for (const ExpiryJob &job : store.jobs()) {
            if (job.jobId == QStringLiteral("replacement")) {
                sawReplacement = true;
                QCOMPARE(job.state, ExpiryJob::State::Scheduled);
            } else if (job.jobId == QStringLiteral("job-1")) {
                sawCancelled = true;
                QCOMPARE(job.state, ExpiryJob::State::Cancelled);
            }
        }
        QVERIFY(sawReplacement);
        QVERIFY(sawCancelled);
    }

    void activeRowsSurviveATerminalHeavyFileAtTheCapacityBoundary()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("account"));
        const QString path = matrix::app_data::messageExpiryFile(root);
        QJsonArray records;
        records.append(jobJson(makeJob(0)));
        records.append(jobJson(makeJob(1)));
        for (int i = 0;
             i < MessageExpiryStore::kMaxTerminalHistory + 5; ++i) {
            ExpiryJob terminal = makeJob(100 + i);
            terminal.state = ExpiryJob::State::Confirmed;
            records.append(jobJson(terminal));
        }
        const QJsonObject document{
            { QStringLiteral("version"), MessageExpiryStore::kSchemaVersion },
            { QStringLiteral("jobs"), records },
        };
        QVERIFY(writeFile(path,
                          QJsonDocument(document).toJson(QJsonDocument::Compact)));

        MessageExpiryStore store;
        store.setAccountUserId(kAccount);
        store.setAccountRoot(root);
        store.setMaxJobsForTest(2);
        QVERIFY(store.open(path));
        QCOMPARE(store.jobs().size(),
                 2 + MessageExpiryStore::kMaxTerminalHistory);
        QCOMPARE(store.droppedRecords(), 5);
        int active = 0;
        bool sawZero = false;
        bool sawOne = false;
        for (const ExpiryJob &job : store.jobs()) {
            if (job.state == ExpiryJob::State::Confirmed)
                continue;
            ++active;
            sawZero = sawZero || job.jobId == QStringLiteral("job-0");
            sawOne = sawOne || job.jobId == QStringLiteral("job-1");
        }
        QCOMPARE(active, 2);
        QVERIFY(sawZero);
        QVERIFY(sawOne);
    }
};

QTEST_GUILESS_MAIN(MessageExpiryStoreTest)
#include "MessageExpiryStoreTest.moc"
