#include "media/AttachmentArtifact.h"

#include "media/ShutdownThreadJoin.h"
#include "storage/PortableMode.h"
#include "storage/ScratchFile.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QLoggingCategory>
#include <QMutexLocker>
#include <QPointer>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QStringList>
#include <QThread>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcAttachmentArtifact, "lightning.media.artifact")

namespace {

class ArtifactReader final : public QFile
{
public:
    ArtifactReader(const QString &path, std::function<void()> closed)
        : QFile(path)
        , m_closed(std::move(closed))
    {
    }
    ~ArtifactReader() override
    {
        close();
        if (m_closed)
            m_closed();
    }

private:
    std::function<void()> m_closed;
};

struct CopyOutcome
{
    bool ok = false;
    bool abandoned = false;
    QString category;
    QByteArray digest;
    qint64 copied = 0;
};

CopyOutcome copyIntoFile(const AttachmentArtifactJob &job,
                         const std::function<bool()> &cancelled,
                         const std::function<void(qint64)> &chunk,
                         qint64 shortReadAfter)
{
    CopyOutcome out;
    if (cancelled && cancelled()) {
        out.abandoned = true;
        return out;
    }
    const bool fileSource = !job.sourcePath.isEmpty();
    qint64 expectedSize = job.expectedSize;
    QFile source;
    QBuffer buffer;
    QIODevice *input = nullptr;
    if (fileSource) {
        source.setFileName(job.sourcePath);
        if (!source.open(QIODevice::ReadOnly)) {
            out.category = QStringLiteral("unreadable");
            return out;
        }
        expectedSize = source.size();
        if (expectedSize < 0) {
            out.category = QStringLiteral("unreadable");
            return out;
        }
        input = &source;
    } else {
        buffer.setData(job.bytes);
        if (!buffer.open(QIODevice::ReadOnly)) {
            out.category = QStringLiteral("unreadable");
            return out;
        }
        input = &buffer;
    }

    if (!QDir().mkpath(QFileInfo(job.destPath).absolutePath())) {
        out.category = QStringLiteral("write-failed");
        return out;
    }
    QByteArray digest;
    {
        lightning::scratch::ScratchFile file(job.destPath);
        if (!file.open()) {
            out.category = QStringLiteral("write-failed");
            return out;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        while (out.copied < expectedSize) {
            if (cancelled && cancelled()) {
                out.abandoned = true;
                break;
            }
            if (shortReadAfter >= 0 && out.copied >= shortReadAfter) {
                out.category = QStringLiteral("short-read");
                break;
            }
            const qint64 want = std::min(
                AttachmentArtifactStore::kChunkBytes,
                expectedSize - out.copied);
            const QByteArray chunkBytes = input->read(want);
            if (chunkBytes.size() != want) {
                out.category = QStringLiteral("short-read");
                break;
            }
            if (file.write(chunkBytes) != chunkBytes.size()) {
                out.category = QStringLiteral("write-failed");
                break;
            }
            hash.addData(chunkBytes);
            out.copied += chunkBytes.size();
            if (chunk)
                chunk(chunkBytes.size());
        }
        if (cancelled && cancelled())
            out.abandoned = true;
        if (!out.abandoned && out.category.isEmpty() && fileSource
            && !input->read(1).isEmpty()) {
            out.category = QStringLiteral("source-changed");
        }
        if (!out.abandoned && out.category.isEmpty() && file.commit()) {
            out.ok = true;
            digest = hash.result().toHex();
        } else {
            file.cancelWriting();
        }
    }
    out.digest = digest;
    return out;
}

}

AttachmentArtifactStore::AttachmentArtifactStore(QObject *parent)
    : QObject(parent)
    , m_control(std::make_shared<AttachmentArtifactControl>())
    , m_thread(new QThread)
    , m_worker(new AttachmentArtifactWorker(m_control))
{
    m_dir = std::shared_ptr<QTemporaryDir>(new QTemporaryDir(
        lightning::portable::mediaScratchRoot()
        + QStringLiteral("/lightning-attachment-XXXXXX")), [](QTemporaryDir *dir) {
        if (dir->isValid())
            lightning::portable::releaseScratchDir(dir->path());
        delete dir;
    });
    if (m_dir->isValid())
        lightning::portable::holdScratchDirLive(m_dir->path());
    else
        qCWarning(lcAttachmentArtifact, "attachment scratch dir unavailable");

    m_thread->setObjectName(QStringLiteral("lightning-attachment-artifact"));
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_worker, &AttachmentArtifactWorker::copyFinished,
            this, &AttachmentArtifactStore::onCopyFinished);
    connect(m_worker, &AttachmentArtifactWorker::jobRetired,
            this, &AttachmentArtifactStore::onJobRetired);
    m_thread->start();
}

AttachmentArtifactStore::~AttachmentArtifactStore()
{
    clearAccount();
    if (!lightning::media::quitAndJoinWorkerForShutdown(m_thread, 2000)) {
        qCWarning(lcAttachmentArtifact)
            << "quit: attachment copy worker exceeded 2000 ms; detaching thread";
        return;
    }
    delete m_thread;
}

QString AttachmentArtifactStore::newId()
{
    const quint64 high = QRandomGenerator::system()->generate64();
    const quint64 low = QRandomGenerator::system()->generate64();
    return QStringLiteral("%1%2")
        .arg(high, 16, 16, QLatin1Char('0'))
        .arg(low, 16, 16, QLatin1Char('0'));
}

QString AttachmentArtifactStore::beginFromFile(const QString &path,
                                               const QString &mime,
                                               const QString &displayName)
{
    if (!m_dir || !m_dir->isValid() || path.isEmpty()
        || m_liveTasks.size() >= kMaxPendingCopies)
        return {};
    const QString id = newId();
    Entry entry;
    entry.mime = mime;
    entry.nextRevision = 2;
    m_entries.insert(id, entry);
    enqueueJob(id, 1, path, {}, 0, m_generation, displayName);
    return id;
}

QString AttachmentArtifactStore::beginFromBytes(const QByteArray &bytes,
                                                const QString &mime,
                                                const QString &displayName)
{
    if (!m_dir || !m_dir->isValid()
        || m_liveTasks.size() >= kMaxPendingCopies)
        return {};
    const QString id = newId();
    Entry entry;
    entry.mime = mime;
    entry.nextRevision = 2;
    m_entries.insert(id, entry);
    enqueueJob(id, 1, {}, bytes, bytes.size(), m_generation, displayName);
    return id;
}

QString AttachmentArtifactStore::beginFromFileNow(const QString &path,
                                                  const QString &mime,
                                                  const QString &displayName,
                                                  QString *category)
{
    if (!m_dir || !m_dir->isValid() || path.isEmpty()) {
        if (category)
            *category = QStringLiteral("unreadable");
        return {};
    }
    const QString id = newId();
    Entry entry;
    entry.mime = mime;
    entry.nextRevision = 2;
    m_entries.insert(id, entry);

    AttachmentArtifactJob job;
    job.serial = m_nextSerial++;
    job.id = id;
    job.revision = 1;
    job.sourcePath = path;
    job.expectedSize = 0;
    job.destPath = destinationPath(id, 1, displayName);
    job.generation = m_generation;

    qint64 shortAfter = -1;
    {
        QMutexLocker locker(&m_control->mutex);
        shortAfter = m_control->shortReadAfter;
    }
    const CopyOutcome out = copyIntoFile(job, {}, {}, shortAfter);
    if (!out.ok) {
        m_entries.remove(id);
        if (category)
            *category = out.category.isEmpty()
                ? QStringLiteral("write-failed") : out.category;
        return {};
    }
    storeRevision(id, 1, job.destPath, out.copied, out.digest);
    return id;
}

QString AttachmentArtifactStore::beginFromBytesNow(const QByteArray &bytes,
                                                   const QString &mime,
                                                   const QString &displayName,
                                                   QString *category)
{
    if (!m_dir || !m_dir->isValid()) {
        if (category)
            *category = QStringLiteral("write-failed");
        return {};
    }
    const QString id = newId();
    Entry entry;
    entry.mime = mime;
    entry.nextRevision = 2;
    m_entries.insert(id, entry);

    AttachmentArtifactJob job;
    job.serial = m_nextSerial++;
    job.id = id;
    job.revision = 1;
    job.bytes = bytes;
    job.expectedSize = bytes.size();
    job.destPath = destinationPath(id, 1, displayName);
    job.generation = m_generation;

    qint64 shortAfter = -1;
    {
        QMutexLocker locker(&m_control->mutex);
        shortAfter = m_control->shortReadAfter;
    }
    const CopyOutcome out = copyIntoFile(job, {}, {}, shortAfter);
    if (!out.ok) {
        m_entries.remove(id);
        if (category)
            *category = out.category.isEmpty()
                ? QStringLiteral("write-failed") : out.category;
        return {};
    }
    storeRevision(id, 1, job.destPath, out.copied, out.digest);
    return id;
}

quint64 AttachmentArtifactStore::newRevision(const QString &id,
                                             const QByteArray &bytes)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it.value().released
        || m_liveTasks.size() >= kMaxPendingCopies)
        return 0;
    const quint64 revision = it.value().nextRevision++;
    enqueueJob(id, revision, {}, bytes, bytes.size(), m_generation, {});
    return revision;
}

quint64 AttachmentArtifactStore::newRevisionFromFile(const QString &id,
                                                     const QString &path)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it.value().released || path.isEmpty()
        || m_liveTasks.size() >= kMaxPendingCopies)
        return 0;
    const quint64 revision = it.value().nextRevision++;
    enqueueJob(id, revision, path, {}, 0, m_generation, {});
    return revision;
}

void AttachmentArtifactStore::enqueueJob(const QString &id, quint64 revision,
                                         const QString &sourcePath,
                                         const QByteArray &bytes,
                                         qint64 expectedSize,
                                         quint64 generation,
                                         const QString &displayName)
{
    AttachmentArtifactJob job;
    job.serial = m_nextSerial++;
    job.id = id;
    job.revision = revision;
    job.displayName = displayName;
    job.sourcePath = sourcePath;
    job.bytes = bytes;
    job.destPath = destinationPath(id, revision, displayName);
    job.expectedSize = expectedSize;
    job.generation = generation;
    m_liveTasks.insert(job.serial, id);
    const auto dispatch = [this, job](lightning::WorkPermits::Permit permit) {
        m_permitRequests.remove(job.serial);
        auto held = permit
            ? std::make_shared<lightning::WorkPermits::Permit>(std::move(permit))
            : nullptr;
        QMetaObject::invokeMethod(m_worker, [worker = m_worker, job, held] {
            worker->copy(job);
        });
    };
    if (!m_permits) {
        dispatch({});
        return;
    }
    const quint64 requestId = m_permits->request(
        false, [this, job](lightning::WorkPermits::Permit permit) {
            m_permitRequests.remove(job.serial);
            if (!m_worker || !m_liveTasks.contains(job.serial)
                || job.generation != m_generation)
                return;
            m_jobPermits.insert(
                job.serial,
                std::make_shared<lightning::WorkPermits::Permit>(
                    std::move(permit)));
            QMetaObject::invokeMethod(m_worker, [worker = m_worker, job] {
                worker->copy(job);
            });
        });
    if (requestId != 0 && !m_jobPermits.contains(job.serial))
        m_permitRequests.insert(job.serial, {m_permits, requestId});
}

void AttachmentArtifactStore::setWorkPermits(
    std::shared_ptr<lightning::WorkPermits> permits)
{
    m_permits = std::move(permits);
}

void AttachmentArtifactStore::prioritize(const QString &id)
{
    if (id.isEmpty())
        return;
    for (auto task = m_liveTasks.cbegin(); task != m_liveTasks.cend(); ++task) {
        if (task.value() == id)
            m_permitRequests.value(task.key()).promote();
    }
}

QString AttachmentArtifactStore::destinationPath(const QString &id,
                                                 quint64 revision,
                                                 const QString &displayName) const
{
    const QString directory = m_dir->filePath(
        QStringLiteral("artifact-%1-%2").arg(id).arg(revision));
    QString leaf = QFileInfo(displayName).fileName();
    leaf.remove(QLatin1Char('/'));
    leaf.remove(QLatin1Char('\\'));
    if (leaf.isEmpty())
        leaf = QStringLiteral("payload");
    return QDir(directory).filePath(leaf);
}

bool AttachmentArtifactStore::storeRevision(const QString &id, quint64 revision,
                                            const QString &path,
                                            qint64 byteLength,
                                            const QByteArray &sha256)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it.value().released)
        return false;
    if (it.value().currentRevision && it.value().currentRevision != revision) {
        auto previous = it.value().revisions.find(it.value().currentRevision);
        if (previous != it.value().revisions.end()) {
            previous.value().superseded = true;
            if (previous.value().readers == 0) {
                it.value().revisions.erase(previous);
            }
        }
    }
    Revision stored;
    stored.path = path;
    stored.file = std::shared_ptr<const QString>(new QString(path),
        [dir = m_dir](const QString *ownedPath) {
            (void)dir;
            QFile::remove(*ownedPath);
            delete ownedPath;
        });
    stored.length = byteLength;
    stored.sha256 = sha256;
    it.value().revisions.insert(revision, stored);
    it.value().currentRevision = revision;
    return true;
}

QString AttachmentArtifactStore::pathFor(const QString &id,
                                         quint64 revision) const
{
    const auto it = m_entries.constFind(id);
    if (it == m_entries.constEnd() || it.value().released)
        return {};
    const auto rit = it.value().revisions.constFind(revision);
    return rit == it.value().revisions.constEnd() ? QString() : rit.value().path;
}

std::shared_ptr<const void> AttachmentArtifactStore::retainRevision(
    const QString &id, quint64 revision) const
{
    const auto it = m_entries.constFind(id);
    if (it == m_entries.constEnd() || it.value().released)
        return {};
    const auto rit = it.value().revisions.constFind(revision);
    return rit == it.value().revisions.constEnd()
        ? std::shared_ptr<const void>{} : rit.value().file;
}

std::unique_ptr<QIODevice> AttachmentArtifactStore::openReader(
    const QString &id, quint64 revision)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it.value().released)
        return {};
    auto rit = it.value().revisions.find(revision);
    if (rit == it.value().revisions.end())
        return {};

    QPointer<AttachmentArtifactStore> guard(this);
    auto reader = std::make_unique<ArtifactReader>(
        rit.value().path, [guard, id, revision, file = rit.value().file] {
            (void)file;
            if (guard)
                guard->closeReader(id, revision);
        });
    if (!reader->open(QIODevice::ReadOnly))
        return {};
    ++rit.value().readers;
    return reader;
}

void AttachmentArtifactStore::closeReader(const QString &id, quint64 revision)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end())
        return;
    auto rit = it.value().revisions.find(revision);
    if (rit == it.value().revisions.end())
        return;
    if (rit.value().readers > 0)
        --rit.value().readers;
    if (rit.value().readers == 0 && rit.value().superseded) {
        it.value().revisions.erase(rit);
    }
    if (it.value().revisions.isEmpty())
        m_entries.erase(it);
}

bool AttachmentArtifactStore::release(const QString &id)
{
    return discardEntry(id);
}

void AttachmentArtifactStore::cancel(const QString &id)
{
    discardEntry(id);
}

bool AttachmentArtifactStore::discardEntry(const QString &id)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end())
        return false;

    QList<quint64> queued;
    {
        QMutexLocker locker(&m_control->mutex);
        for (auto task = m_liveTasks.cbegin(); task != m_liveTasks.cend(); ++task) {
            if (task.value() != id)
                continue;
            m_control->cancelled.insert(task.key());
            if (m_permitRequests.contains(task.key()))
                queued.append(task.key());
        }
    }
    for (quint64 serial : queued) {
        m_permitRequests.take(serial).cancel();
        onJobRetired(serial);
    }
    it.value().released = true;
    for (auto revision = it.value().revisions.begin();
         revision != it.value().revisions.end();) {
        revision.value().superseded = true;
        if (revision.value().readers == 0) {
            revision = it.value().revisions.erase(revision);
        } else {
            ++revision;
        }
    }
    if (it.value().revisions.isEmpty())
        m_entries.erase(it);
    return true;
}

void AttachmentArtifactStore::clearAccount()
{
    ++m_generation;
    const auto queued = m_permitRequests.keys();
    {
        QMutexLocker locker(&m_control->mutex);
        for (auto task = m_liveTasks.cbegin(); task != m_liveTasks.cend(); ++task)
            m_control->cancelled.insert(task.key());
    }
    for (quint64 serial : queued) {
        m_permitRequests.take(serial).cancel();
        onJobRetired(serial);
    }
    m_entries.clear();
}

void AttachmentArtifactStore::setChunkHookForTest(
    AttachmentArtifactChunkHook hook)
{
    QMutexLocker locker(&m_control->mutex);
    m_control->chunkHook = std::move(hook);
}

void AttachmentArtifactStore::setShortReadAfterForTest(qint64 bytes)
{
    QMutexLocker locker(&m_control->mutex);
    m_control->shortReadAfter = bytes;
}

QString AttachmentArtifactStore::scratchDirForTest() const
{
    return m_dir ? m_dir->path() : QString();
}

int AttachmentArtifactStore::ownedFileCountForTest() const
{
    if (!m_dir || !m_dir->isValid())
        return 0;
    const QDir root(m_dir->path());
    int count = 0;
    const QStringList dirs = root.entryList(
        QStringList{QStringLiteral("artifact-*")},
        QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
    for (const QString &dir : dirs)
        count += int(QDir(root.filePath(dir))
                         .entryList(QDir::Files | QDir::Hidden)
                         .size());
    return count;
}

void AttachmentArtifactStore::onCopyFinished(
    quint64 serial, const QString &id, quint64 revision, bool ok,
    const QString &path, qint64 byteLength, const QByteArray &sha256,
    const QString &category, quint64 generation)
{
    const auto removeOwned = [&path] {
        if (!path.isEmpty())
            QFile::remove(path);
    };
    m_permitRequests.remove(serial);
    m_jobPermits.remove(serial);
    const auto task = m_liveTasks.constFind(serial);
    if (task == m_liveTasks.cend() || task.value() != id) {
        removeOwned();
        return;
    }
    m_liveTasks.erase(task);
    if (generation != m_generation) {
        removeOwned();
        return;
    }
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it.value().released) {
        removeOwned();
        return;
    }
    if (!ok) {
        removeOwned();
        Q_EMIT failed(id, category);
        return;
    }

    if (!storeRevision(id, revision, path, byteLength, sha256)) {
        removeOwned();
        return;
    }
    Q_EMIT ready(id, revision, byteLength, sha256);
}

void AttachmentArtifactStore::onJobRetired(quint64 serial)
{
    {
        QMutexLocker locker(&m_control->mutex);
        m_control->cancelled.remove(serial);
    }
    m_liveTasks.remove(serial);
    m_permitRequests.remove(serial);
    m_jobPermits.remove(serial);
}

AttachmentArtifactWorker::AttachmentArtifactWorker(
    std::shared_ptr<AttachmentArtifactControl> control, QObject *parent)
    : QObject(parent)
    , m_control(std::move(control))
{
}

void AttachmentArtifactWorker::copy(const AttachmentArtifactJob &job)
{
    const qint64 shortAfter = shortReadAfter();
    const CopyOutcome out = copyIntoFile(
        job,
        [this, serial = job.serial] { return cancelled(serial); },
        [this](qint64 bytes) { runChunkHook(bytes); },
        shortAfter);
    retire(job.serial);
    if (!out.abandoned) {
        QString category = out.category;
        if (!out.ok && category.isEmpty())
            category = QStringLiteral("write-failed");
        Q_EMIT copyFinished(job.serial, job.id, job.revision, out.ok, job.destPath,
                        out.copied, out.digest, category, job.generation);
    }
    Q_EMIT jobRetired(job.serial);
}

bool AttachmentArtifactWorker::cancelled(quint64 serial) const
{
    QMutexLocker locker(&m_control->mutex);
    return m_control->cancelled.contains(serial);
}

void AttachmentArtifactWorker::retire(quint64 serial)
{
    QMutexLocker locker(&m_control->mutex);
    m_control->cancelled.remove(serial);
}

void AttachmentArtifactWorker::runChunkHook(qint64 chunkBytes) const
{
    AttachmentArtifactChunkHook hook;
    {
        QMutexLocker locker(&m_control->mutex);
        hook = m_control->chunkHook;
    }
    if (hook)
        hook(chunkBytes);
}

qint64 AttachmentArtifactWorker::shortReadAfter() const
{
    QMutexLocker locker(&m_control->mutex);
    return m_control->shortReadAfter;
}
