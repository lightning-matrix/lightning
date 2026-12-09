#include "ai/AiModelDownloader.h"

#include "ai/AiLog.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QNetworkAccessManager>

#include <memory>

namespace lightning::ai {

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

AiModelDownloader::AiModelDownloader(QNetworkAccessManager *network,
                                     QStringList allowedHosts, QObject *parent)
    : UpdateTransferBase(network, parent)
    , m_allowedHosts(std::move(allowedHosts))
{
    connect(this, &UpdateTransferBase::finished, this,
            [this](bool ok, lightning::update::TransferError, const QString &) {
                if (!ok)
                    removePart();
            });
}

AiModelDownloader::~AiModelDownloader()
{
    m_file.close();
}

bool AiModelDownloader::isPermittedUrl(const QUrl &url) const
{
    return url.scheme() == QLatin1String("https")
        && allowedHost(m_allowedHosts, url.host());
}

void AiModelDownloader::start(const QUrl &url, qint64 expectedSize,
                              const QByteArray &expectedSha256,
                              const QString &targetPath)
{
    m_targetPath = targetPath;
    m_partPath = targetPath + QStringLiteral(".part");
    m_expectedSize = expectedSize;
    m_expectedSha256 = expectedSha256;
    m_file.close();
    removePart();
    beginTransfer(url, QByteArrayLiteral("Lightning model download"),
                  expectedSize > 0 ? expectedSize : 0);
}

void AiModelDownloader::deliverForTest(const QUrl &url, qint64 expectedSize,
                                       const QByteArray &expectedSha256,
                                       const QString &targetPath,
                                       const std::optional<QByteArray> &bytes)
{
    m_targetPath = targetPath;
    m_partPath = targetPath + QStringLiteral(".part");
    m_expectedSize = expectedSize;
    m_expectedSha256 = expectedSha256;
    m_file.close();
    removePart();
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
        fail(lightning::update::TransferError::FileError);
        return;
    }
    if (m_file.write(chunk) != chunk.size()) {
        removePart();
        fail(lightning::update::TransferError::FileError);
    }
}

bool AiModelDownloader::onCompleted(QString *message)
{
    if (!m_file.flush()) {
        removePart();
        fail(lightning::update::TransferError::FileError);
        return false;
    }
    m_file.close();
    m_partOpen = false;

    const qint64 size = QFileInfo(m_partPath).size();
    if (m_expectedSize > 0 && size != m_expectedSize) {
        removePart();
        fail(lightning::update::TransferError::SizeMismatch);
        return false;
    }

    if (!m_expectedSha256.isEmpty()) {
        QFile file(m_partPath);
        if (!file.open(QIODevice::ReadOnly)) {
            removePart();
            fail(lightning::update::TransferError::FileError);
            return false;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!hash.addData(&file)) {
            removePart();
            fail(lightning::update::TransferError::FileError);
            return false;
        }
        const QString actual = QString::fromLatin1(hash.result().toHex());
        if (!lightning::update::hashesEqual(
                QString::fromLatin1(m_expectedSha256), actual)) {
            removePart();
            fail(lightning::update::TransferError::HashMismatch);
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
        fail(lightning::update::TransferError::FileError);
        return false;
    }
    if (message)
        *message = QString();
    return true;
}

void AiModelDownloader::onRestart()
{
    m_file.close();
    m_partOpen = false;
    removePart();
}

} // namespace lightning::ai
