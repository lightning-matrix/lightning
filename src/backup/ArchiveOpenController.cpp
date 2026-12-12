#include "backup/ArchiveOpenController.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRandomGenerator>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThreadPool>

#include <array>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix_rust.h"
#endif

namespace {

QJsonObject parseJson(const QString &text)
{
    const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8());
    return doc.isObject() ? doc.object() : QJsonObject{};
}

#ifdef ENABLE_RUST_SDK_BACKEND
QString takeRustString(char *raw)
{
    if (!raw)
        return {};
    const QString value = QString::fromUtf8(raw);
    mx_rust_free_cstring(raw);
    return value;
}
#endif

void scrub(QByteArray &bytes)
{
    if (!bytes.isEmpty())
        bytes.fill('\0');
    bytes.clear();
    bytes.squeeze();
}

} // namespace

ArchiveOpenController::ArchiveOpenController(QObject *parent) : QObject(parent) {}

QByteArray ArchiveOpenController::keyHexForWords(quint64 w0, quint64 w1, quint64 w2, quint64 w3)
{
    QByteArray hex;
    for (const quint64 word : {w0, w1, w2, w3})
        hex += QByteArray::number(word, 16).rightJustified(16, '0');
    return hex;
}

ArchiveOpenController::~ArchiveOpenController()
{
    if (m_job) {
        m_job->cancelled->store(true);
#ifdef ENABLE_RUST_SDK_BACKEND
        mx_rust_archive_open_cancel(m_job->opId);
#endif
        m_job->done->acquire();
        m_job.reset();
    }
    closeArchive();
    removeScratch();
}

QString ArchiveOpenController::scratchPath() const
{
    return m_scratch ? m_scratch->path() : QString{};
}

void ArchiveOpenController::removeScratch()
{
    m_scratch.reset();
}

void ArchiveOpenController::openArchive(const QString &path, const QString &passphrase)
{
    if (m_busy)
        return;
    closeArchive();

    m_scratch = std::make_unique<QTemporaryDir>();
    if (!m_scratch->isValid()) {
        m_error = tr("The archive scratch space is unavailable.");
        Q_EMIT changed();
        Q_EMIT failed(m_error);
        return;
    }
    QFile::setPermissions(m_scratch->path(),
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner
                              | QFileDevice::ExeOwner);

    static std::atomic<quint64> nextOp{1};
    auto job = std::make_shared<ArchiveOpenJob>();
    job->opId = nextOp.fetch_add(1, std::memory_order_relaxed);
    job->hookGeneration = m_nextHookGeneration++;
    job->cancelled = std::make_shared<std::atomic_bool>(false);
    job->done = std::make_shared<QSemaphore>(0);
    job->scratchPath = m_scratch->path();
    m_job = job;
    m_busy = true;
    m_error.clear();
    Q_EMIT changed();

    QPointer<ArchiveOpenController> self(this);
    const std::function<bool(const QString &, const QString &,
                             const std::shared_ptr<std::atomic_bool> &)> hook = m_openHook;
    QByteArray pass = passphrase.toUtf8();
    QThreadPool::globalInstance()->start([self, job, path, pass = std::move(pass), hook]() mutable {
        // The key is generated here and never written next to the database.
        std::array<quint64, 4> words{};
        for (auto &word : words)
            word = QRandomGenerator::system()->generate64();
        QByteArray keyHex = keyHexForWords(words[0], words[1], words[2], words[3]);
        quint64 handle = 0;
        QVariantMap info;
        QString code;
        if (hook) {
            const bool ok = hook(path, job->scratchPath, job->cancelled);
            if (!ok)
                code = job->cancelled->load() ? QStringLiteral("cancelled")
                                              : QStringLiteral("invalid-archive");
            else {
                handle = 1;
                info.insert(QStringLiteral("generation"),
                            QStringLiteral("test-%1").arg(job->hookGeneration));
                info.insert(QStringLiteral("archive_id"), QStringLiteral("test-archive"));
            }
        } else if (job->cancelled->load()) {
            code = QStringLiteral("cancelled");
#ifdef ENABLE_RUST_SDK_BACKEND
        } else {
            const QByteArray pathBytes = path.toUtf8();
            const QByteArray scratchBytes = job->scratchPath.toUtf8();
            const QString reply = takeRustString(mx_rust_archive_open(
                pathBytes.constData(), pass.constData(), keyHex.constData(),
                scratchBytes.constData(), job->opId));
            const QJsonObject object = parseJson(reply);
            if (object.value(QStringLiteral("ok")).toBool()) {
                handle = static_cast<quint64>(object.value(QStringLiteral("handle")).toDouble());
                info = object.toVariantMap();
            } else {
                code = object.value(QStringLiteral("error")).toString(QStringLiteral("io"));
            }
#else
        } else {
            code = QStringLiteral("unsupported");
#endif
        }
        scrub(pass);
        scrub(keyHex);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, job, handle, info, code]() {
                if (!self || self->m_job != job)
                    return;
                self->finishOpen(job, handle, info, code);
            },
            Qt::QueuedConnection);
        job->done->release();
    });
}

void ArchiveOpenController::finishOpen(const std::shared_ptr<ArchiveOpenJob> &job,
                                       quint64 handle, const QVariantMap &info,
                                       const QString &errorCode)
{
    m_job.reset();
    m_busy = false;
    if (job->cancelled->load() || errorCode == QLatin1String("cancelled")) {
        if (handle != 0) {
#ifdef ENABLE_RUST_SDK_BACKEND
            if (!m_openHook)
                (void)takeRustString(mx_rust_archive_close(handle));
#endif
        }
        removeScratch();
        m_error = tr("Opening the archive was cancelled.");
        Q_EMIT changed();
        Q_EMIT openCancelled();
        return;
    }
    if (handle == 0) {
        removeScratch();
        if (errorCode == QLatin1String("wrong-passphrase"))
            m_error = tr("Wrong passphrase for this archive.");
        else if (errorCode == QLatin1String("tampered"))
            m_error = tr("This archive has been altered or damaged and cannot be opened.");
        else if (errorCode == QLatin1String("truncated"))
            m_error = tr("This archive is incomplete and cannot be opened.");
        else if (errorCode == QLatin1String("unsupported"))
            m_error = tr("This build cannot open encrypted archives.");
        else if (errorCode == QLatin1String("invalid-archive"))
            m_error = tr("This is not a valid Lightning archive.");
        else
            m_error = tr("The archive could not be opened.");
        Q_EMIT changed();
        Q_EMIT failed(m_error);
        return;
    }
    m_handle = handle;
    m_archiveId = info.value(QStringLiteral("archive_id")).toString();
    m_generation = info.value(QStringLiteral("generation")).toString();
    m_coverage = info.value(QStringLiteral("coverage")).toMap();
#ifdef ENABLE_RUST_SDK_BACKEND
    if (!m_openHook) {
        const QJsonObject rooms = parseJson(takeRustString(mx_rust_archive_rooms(handle)));
        const QVariantList list = rooms.value(QStringLiteral("rooms")).toArray().toVariantList();
        m_rooms = list;
        const QString gen = rooms.value(QStringLiteral("generation")).toString();
        if (!gen.isEmpty())
            m_generation = gen;
    }
#endif
    Q_EMIT changed();
    Q_EMIT archiveOpened();
}

void ArchiveOpenController::cancelOpen()
{
    if (!m_job)
        return;
    m_job->cancelled->store(true);
#ifdef ENABLE_RUST_SDK_BACKEND
    mx_rust_archive_open_cancel(m_job->opId);
#endif
}

void ArchiveOpenController::closeArchive()
{
    if (m_job) {
        // The worker owns the scratch dir until finishOpen runs on it.
        m_job->cancelled->store(true);
#ifdef ENABLE_RUST_SDK_BACKEND
        mx_rust_archive_open_cancel(m_job->opId);
#endif
        m_generation.clear();
        m_archiveId.clear();
        m_rooms.clear();
        m_coverage.clear();
        Q_EMIT changed();
        return;
    }
    if (m_handle != 0) {
#ifdef ENABLE_RUST_SDK_BACKEND
        if (!m_openHook)
            (void)takeRustString(mx_rust_archive_close(m_handle));
#endif
        m_handle = 0;
    }
    m_generation.clear();
    m_archiveId.clear();
    m_rooms.clear();
    m_coverage.clear();
    removeScratch();
    Q_EMIT changed();
}

QVariantList ArchiveOpenController::page(qint64 roomOrdinal, qint64 offset, qint64 limit)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_handle == 0 || m_openHook)
        return {};
    const QJsonObject object = parseJson(
        takeRustString(mx_rust_archive_page(m_handle, roomOrdinal, offset, limit)));
    if (object.value(QStringLiteral("generation")).toString() != m_generation)
        return {};
    return object.value(QStringLiteral("messages")).toArray().toVariantList();
#else
    Q_UNUSED(roomOrdinal); Q_UNUSED(offset); Q_UNUSED(limit);
    return {};
#endif
}

QVariantList ArchiveOpenController::search(const QString &query, qint64 offset, qint64 limit)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_handle == 0 || m_openHook)
        return {};
    const QByteArray bytes = query.toUtf8();
    const QJsonObject object = parseJson(
        takeRustString(mx_rust_archive_search(m_handle, bytes.constData(), offset, limit)));
    if (object.value(QStringLiteral("generation")).toString() != m_generation)
        return {};
    return object.value(QStringLiteral("messages")).toArray().toVariantList();
#else
    Q_UNUSED(query); Q_UNUSED(offset); Q_UNUSED(limit);
    return {};
#endif
}

QByteArray ArchiveOpenController::media(qint64 ordinal)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_handle == 0 || m_openHook)
        return {};
    size_t length = 0;
    unsigned char *raw = mx_rust_archive_media(m_handle, ordinal, &length);
    if (!raw)
        return {};
    QByteArray bytes(reinterpret_cast<const char *>(raw), static_cast<qsizetype>(length));
    mx_rust_archive_media_free(raw, length);
    return bytes;
#else
    Q_UNUSED(ordinal);
    return {};
#endif
}

qint64 ArchiveOpenController::mediaSize(qint64 ordinal)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_handle == 0 || m_openHook)
        return -1;
    return static_cast<qint64>(mx_rust_archive_media_size(m_handle, ordinal));
#else
    Q_UNUSED(ordinal);
    return -1;
#endif
}

bool ArchiveOpenController::hasMedia(qint64 ordinal)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_handle == 0 || m_openHook)
        return false;
    return mx_rust_archive_has_media(m_handle, ordinal) != 0;
#else
    Q_UNUSED(ordinal);
    return false;
#endif
}
