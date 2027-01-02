#pragma once

#include "ai/AiCatalog.h"
#include "net/HttpsTransfer.h"

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <atomic>
#include <memory>
#include <optional>

class QNetworkAccessManager;

namespace lightning::ai {

// A model file download: catalog hosts only, written to <target>.part until
// the size and SHA-256 match, then renamed into place.
class AiModelDownloader final : public lightning::net::HttpsTransfer
{
    Q_OBJECT

public:
    AiModelDownloader(QNetworkAccessManager *network, QStringList allowedHosts,
                      QObject *parent = nullptr);
    ~AiModelDownloader() override;

    void start(const CatalogFile &file, const QString &targetPath);
    bool permitsForTest(const QUrl &url) const { return isPermittedUrl(url); }
    void deliverForTest(const QUrl &url, qint64 expectedSize,
                        const QByteArray &expectedSha256, const QString &targetPath,
                        const std::optional<QByteArray> &bytes,
                        const std::optional<GzipIntegrity> &gzip = std::nullopt);
    static lightning::net::TransferError unpackGzip(
        QFile &source, const QString &target, qint64 limit,
        const std::optional<GzipIntegrity> &expected, qint64 *size = nullptr,
        QByteArray *sha256 = nullptr, const std::atomic_bool *cancelled = nullptr);
    qint64 bytesReceived() const { return receivedBytes(); }
    void writePartialForTest(const QByteArray &chunk) { onChunk(chunk); }
    void setTargetForTest(const QString &targetPath)
    {
        m_targetPath = targetPath;
        m_partPath = targetPath + QStringLiteral(".part");
    }
    QString partPath() const { return m_partPath; }

protected:
    bool isPermittedUrl(const QUrl &url) const override;
    void onChunk(const QByteArray &chunk) override;
    bool onCompleted(QString *message) override;
    void onRestart() override;

private:
    bool openPart();
    void removePart();
    void startUnpack();
    void cancelUnpack();
    void prepare(const QString &targetPath, qint64 expectedSize,
                 const QByteArray &expectedSha256, const std::optional<GzipIntegrity> &gzip);

    QStringList m_allowedHosts;
    QString m_targetPath;
    QString m_partPath;
    QByteArray m_expectedSha256;
    qint64 m_expectedSize = 0;
    std::optional<GzipIntegrity> m_gzip;
    struct Unpacking;
    std::shared_ptr<Unpacking> m_unpacking;
    QFile m_file;
    bool m_partOpen = false;
};

} // namespace lightning::ai
