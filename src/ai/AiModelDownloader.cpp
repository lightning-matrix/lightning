#include "ai/AiModelDownloader.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QNetworkAccessManager>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QtConcurrent/QtConcurrentRun>

#include <array>

#ifdef LIGHTNING_AI_HAVE_ZLIB
#include <zlib.h>
#endif

namespace lightning::ai {

using lightning::net::TransferError;

namespace {

bool allowedHost(const QStringList &hosts, const QString &host)
{
    const QString candidate = host.toLower();
    for (const QString &allowed : hosts) {
        if (allowed.trimmed().toLower() == candidate)
            return true;
    }
    return false;
}

} // namespace

struct AiModelDownloader::Unpacking
{
    explicit Unpacking(const QString &path) : directory(path) {}

    QTemporaryDir directory;
    std::atomic_bool cancelled{false};
};

AiModelDownloader::AiModelDownloader(QNetworkAccessManager *network,
                                     QStringList allowedHosts, QObject *parent)
    : HttpsTransfer(network, parent)
    , m_allowedHosts(std::move(allowedHosts))
{
    connect(this, &HttpsTransfer::finished, this,
            [this](bool ok, lightning::net::TransferError, const QString &) {
                if (!ok) {
                    cancelUnpack();
                    removePart();
                }
            });
}

AiModelDownloader::~AiModelDownloader()
{
    cancelUnpack();
    m_file.close();
}

bool AiModelDownloader::isPermittedUrl(const QUrl &url) const
{
    return url.scheme() == QLatin1String("https")
        && allowedHost(m_allowedHosts, url.host());
}

void AiModelDownloader::prepare(const QString &targetPath, qint64 expectedSize,
                                const QByteArray &expectedSha256,
                                const std::optional<GzipIntegrity> &gzip)
{
    cancelUnpack();
    m_targetPath = targetPath;
    m_partPath = targetPath + QStringLiteral(".part");
    m_expectedSize = expectedSize;
    m_expectedSha256 = expectedSha256;
    m_gzip = gzip;
    removePart();
}

void AiModelDownloader::start(const CatalogFile &file, const QString &targetPath)
{
    prepare(targetPath, file.size, file.sha256.toLatin1(), file.gzip);
    beginTransfer(QUrl(file.url), QByteArrayLiteral("Lightning model download"),
                  file.size);
}

void AiModelDownloader::deliverForTest(const QUrl &url, qint64 expectedSize,
                                       const QByteArray &expectedSha256,
                                       const QString &targetPath,
                                       const std::optional<QByteArray> &bytes,
                                       const std::optional<GzipIntegrity> &gzip)
{
    prepare(targetPath, expectedSize, expectedSha256, gzip);
    deliverOfflineForTest(url, expectedSize, bytes);
}

bool AiModelDownloader::openPart()
{
    if (m_partOpen)
        return true;
    if (m_partPath.isEmpty())
        return false;
    QDir().mkpath(QFileInfo(m_partPath).absolutePath());
    m_file.setFileName(m_partPath);
    m_partOpen = m_file.open(QIODevice::WriteOnly | QIODevice::Truncate);
    return m_partOpen;
}

void AiModelDownloader::removePart()
{
    m_file.close();
    m_partOpen = false;
    if (!m_partPath.isEmpty())
        QFile::remove(m_partPath);
}

void AiModelDownloader::onChunk(const QByteArray &chunk)
{
    if (!openPart()) {
        fail(lightning::net::TransferError::FileError);
        return;
    }
    if (m_file.write(chunk) != chunk.size()) {
        removePart();
        fail(lightning::net::TransferError::FileError);
    }
}

bool AiModelDownloader::onCompleted(QString *message)
{
    if (!m_partOpen) {
        fail(TransferError::SizeMismatch);
        return false;
    }
    if (!m_file.flush()) {
        removePart();
        fail(lightning::net::TransferError::FileError);
        return false;
    }
    m_file.close();
    m_partOpen = false;

    const qint64 size = QFileInfo(m_partPath).size();
    if (m_expectedSize > 0 && size != m_expectedSize) {
        removePart();
        fail(lightning::net::TransferError::SizeMismatch);
        return false;
    }

    if (!m_expectedSha256.isEmpty() || m_gzip) {
        QFile file(m_partPath);
        if (!file.open(QIODevice::ReadOnly)) {
            removePart();
            fail(lightning::net::TransferError::FileError);
            return false;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!hash.addData(&file)) {
            file.close();
            fail(lightning::net::TransferError::FileError);
            return false;
        }
        const QString actual = QString::fromLatin1(hash.result().toHex());
        if (!lightning::net::hashesEqual(
                QString::fromLatin1(m_expectedSha256), actual)) {
            file.close();
            fail(lightning::net::TransferError::HashMismatch);
            return false;
        }
        if (m_gzip) {
            file.close();
            startUnpack();
            return false;
        }
    }

    if (m_targetPath.isEmpty() || m_targetPath == m_partPath) {
        if (message)
            *message = QString();
        return true;
    }

    QDir().mkpath(QFileInfo(m_targetPath).absolutePath());
    QFile::remove(m_targetPath);
    if (!QFile::rename(m_partPath, m_targetPath)) {
        removePart();
        fail(lightning::net::TransferError::FileError);
        return false;
    }
    if (message)
        *message = QString();
    return true;
}

void AiModelDownloader::cancelUnpack()
{
    if (!m_unpacking)
        return;
    m_unpacking->cancelled.store(true);
    m_unpacking.reset();
}

void AiModelDownloader::startUnpack()
{
    const QDir directory(QFileInfo(m_targetPath).absolutePath());
    const auto work = std::make_shared<Unpacking>(
        directory.filePath(QStringLiteral(".unpack-XXXXXX")));
    const QString archive = work->directory.filePath(QStringLiteral("archive.gz"));
    const QString unpacked = work->directory.filePath(QStringLiteral("unpacked"));
    if (!work->directory.isValid() || !QFile::rename(m_partPath, archive)) {
        fail(TransferError::FileError);
        return;
    }
    m_unpacking = work;
    auto *watcher = new QFutureWatcher<TransferError>(this);
    connect(watcher, &QFutureWatcher<TransferError>::finished, this,
            [this, watcher, work, unpacked] {
                watcher->deleteLater();
                if (m_unpacking != work)
                    return;
                m_unpacking.reset();
                const TransferError error = watcher->result();
                if (error != TransferError::None) {
                    fail(error, tr("The model archive could not be unpacked."));
                    return;
                }
                QFile::remove(m_targetPath);
                if (!QFile::rename(unpacked, m_targetPath)) {
                    fail(TransferError::FileError);
                    return;
                }
                succeed();
            });
    watcher->setFuture(QtConcurrent::run([work, archive, unpacked, expected = *m_gzip] {
        QFile source(archive);
        if (!source.open(QIODevice::ReadOnly))
            return TransferError::FileError;
        const auto result = unpackGzip(source, unpacked, expected.size, expected,
                                       nullptr, nullptr, &work->cancelled);
        source.close();
        QFile::remove(archive);
        return result;
    }));
}

TransferError AiModelDownloader::unpackGzip(
    QFile &source, const QString &target, qint64 limit,
    const std::optional<GzipIntegrity> &expected, qint64 *size, QByteArray *sha256,
    const std::atomic_bool *cancelled)
{
#ifdef LIGHTNING_AI_HAVE_ZLIB
    if (limit < 0)
        return TransferError::SizeExceeded;
    QSaveFile output(target);
    if (!output.open(QIODevice::WriteOnly))
        return TransferError::FileError;

    z_stream stream{};
    if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
        return TransferError::FileError;
    struct EndInflate {
        z_stream &stream;
        ~EndInflate() { inflateEnd(&stream); }
    } end{stream};

    std::array<char, 64 * 1024> input;
    std::array<char, 64 * 1024> buffer;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 written = 0;
    qint64 remainingInput = source.size();
    int status;
    do {
        if (cancelled && cancelled->load())
            return TransferError::Cancelled;
        if (!stream.avail_in) {
            const qint64 count = source.read(input.data(),
                                             qMin<qint64>(remainingInput, input.size()));
            if (count < 0)
                return TransferError::FileError;
            remainingInput -= count;
            stream.next_in = reinterpret_cast<Bytef *>(input.data());
            stream.avail_in = static_cast<uInt>(count);
        }
        stream.next_out = reinterpret_cast<Bytef *>(buffer.data());
        const auto capacity = static_cast<uInt>(
            qMin<qint64>(limit - written, buffer.size() - 1) + 1);
        stream.avail_out = capacity;
        status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END)
            return TransferError::HashMismatch;

        const qint64 count = capacity - stream.avail_out;
        if (count > limit - written)
            return TransferError::SizeExceeded;
        if (output.write(buffer.data(), count) != count)
            return TransferError::FileError;
        hash.addData(QByteArrayView(buffer.data(), count));
        written += count;
    } while (status != Z_STREAM_END);

    if (stream.avail_in || remainingInput || !source.atEnd())
        return TransferError::HashMismatch;
    if (!written || (expected && written != expected->size))
        return TransferError::SizeMismatch;
    const QByteArray digest = hash.result();
    if (expected && !lightning::net::hashesEqual(
            expected->sha256, QString::fromLatin1(digest.toHex())))
        return TransferError::HashMismatch;
    if (!output.commit())
        return TransferError::FileError;
    if (size)
        *size = written;
    if (sha256)
        *sha256 = digest;
    return TransferError::None;
#else
    Q_UNUSED(source);
    Q_UNUSED(target);
    Q_UNUSED(limit);
    Q_UNUSED(expected);
    Q_UNUSED(size);
    Q_UNUSED(sha256);
    Q_UNUSED(cancelled);
    return TransferError::FileError;
#endif
}

void AiModelDownloader::onRestart()
{
    m_file.close();
    m_partOpen = false;
    removePart();
}

} // namespace lightning::ai
