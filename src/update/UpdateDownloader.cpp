#include "update/UpdateDownloader.h"

#include "update/UpdateEndpoints.h"

#include <QFile>
#include <QNetworkAccessManager>

namespace lightning::update {

UpdateDocumentFetcher::UpdateDocumentFetcher(QNetworkAccessManager *network, QObject *parent)
    : HttpsTransfer(network, parent)
{
}

UpdateDocumentFetcher::Role UpdateDocumentFetcher::roleFor(const QUrl &start)
{
    if (isAllowedGitlabComUrl(start))
        return Role::GitlabCom;
    if (!isAllowedManifestUrl(start) && isAllowedFallbackManifestUrl(start))
        return Role::Mirror;
    return Role::Canonical;
}

void UpdateDocumentFetcher::start(const QUrl &url, qint64 maxBytes, const QByteArray &userAgent)
{
    m_buffer.clear();
    m_role = roleFor(url);
    beginTransfer(url, userAgent, maxBytes);
}

bool UpdateDocumentFetcher::permitsForTest(const QUrl &start, const QUrl &hop)
{
    m_role = roleFor(start);
    return isPermittedUrl(hop);
}

bool UpdateDocumentFetcher::isPermittedUrl(const QUrl &url) const
{
    // The starting host fixes the set a redirect may hop within. Nothing is
    // trusted until the signature verifies.
    switch (m_role) {
    case Role::GitlabCom:
        return isAllowedGitlabComUrl(url);
    case Role::Mirror:
        return isAllowedFallbackManifestUrl(url);
    case Role::Canonical:
        break;
    }
    return isAllowedManifestUrl(url);
}

void UpdateDocumentFetcher::onChunk(const QByteArray &chunk)
{
    m_buffer.append(chunk);
}

bool UpdateDocumentFetcher::onCompleted(QString *)
{
    return true;
}

void UpdateDocumentFetcher::onRestart()
{
    m_buffer.clear();
}

UpdateDownloader::UpdateDownloader(QNetworkAccessManager *network, QObject *parent)
    : HttpsTransfer(network, parent)
{
}

void UpdateDownloader::start(const QUrl &url, qint64 expectedSize,
                             const QString &expectedSha256Hex, QFile *target,
                             const QByteArray &userAgent)
{
    m_target = target;
    m_expectedSize = expectedSize;
    m_expectedHash = expectedSha256Hex.toLower();
    m_hash.reset();
    m_writeFailed = false;
    m_gitlabComRole = isAllowedGitlabComUrl(url);

    resetTerminalStateForReuse();

    if (!target || !target->isOpen() || !target->isWritable()) {
        fail(TransferError::FileError);
        return;
    }
    if (expectedSize <= 0 || m_expectedHash.size() != 64) {
        fail(TransferError::SizeMismatch);
        return;
    }
    beginTransfer(url, userAgent, expectedSize);
}

void UpdateDownloader::prepareForTest(QFile *target, qint64 expectedSize,
                                      const QString &expectedSha256Hex)
{
    m_target = target;
    m_expectedSize = expectedSize;
    m_expectedHash = expectedSha256Hex.toLower();
    m_hash.reset();
    m_writeFailed = false;
}

void UpdateDownloader::deliverForTest(const QUrl &url, qint64 expectedSize,
                                      const QString &expectedSha256Hex, QFile *target,
                                      const std::optional<QByteArray> &bytes)
{
    prepareForTest(target, expectedSize, expectedSha256Hex);
    m_gitlabComRole = isAllowedGitlabComUrl(url);
    resetTerminalStateForReuse();
    if (!target || !target->isOpen() || !target->isWritable()) {
        fail(TransferError::FileError);
        return;
    }
    if (expectedSize <= 0 || m_expectedHash.size() != 64) {
        fail(TransferError::SizeMismatch);
        return;
    }
    deliverOfflineForTest(url, expectedSize, bytes);
}

bool UpdateDownloader::isPermittedUrl(const QUrl &url) const
{
    return m_gitlabComRole ? isAllowedGitlabComUrl(url) : isAllowedArtifactUrl(url);
}

void UpdateDownloader::onChunk(const QByteArray &chunk)
{
    if (m_writeFailed)
        return;
    if (!m_target || m_target->write(chunk) != chunk.size()) {
        m_writeFailed = true;
        abortReply();
        fail(TransferError::FileError);
        return;
    }
    m_hash.addData(chunk);
}

bool UpdateDownloader::onCompleted(QString *message)
{
    Q_UNUSED(message)
    if (m_writeFailed)
        return false;
    if (!m_target) {
        fail(TransferError::FileError);
        return false;
    }
    if (!m_target->flush()) {
        fail(TransferError::FileError);
        return false;
    }
    if (receivedBytes() != m_expectedSize) {
        fail(TransferError::SizeMismatch);
        return false;
    }
    const QString actual = QString::fromLatin1(m_hash.result().toHex());
    if (!lightning::net::hashesEqual(m_expectedHash, actual)) {
        fail(TransferError::HashMismatch);
        return false;
    }
    return true;
}

void UpdateDownloader::onRestart()
{
    m_hash.reset();
    if (!m_target || !m_target->isOpen()) {
        m_writeFailed = true;
        abortReply();
        fail(TransferError::FileError);
        return;
    }
    if (!m_target->resize(0) || !m_target->seek(0)) {
        m_writeFailed = true;
        abortReply();
        fail(TransferError::FileError);
    }
}

}
