#pragma once

#include "update/UpdateDownloader.h"

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

class QNetworkAccessManager;

namespace lightning::ai {

// A model file download: catalog hosts only, written to <target>.part until
// the size and SHA-256 match, then renamed into place.
class AiModelDownloader final : public lightning::update::UpdateTransferBase
{
    Q_OBJECT

public:
    AiModelDownloader(QNetworkAccessManager *network, QStringList allowedHosts,
                      QObject *parent = nullptr);
    ~AiModelDownloader() override;

    void start(const QUrl &url, qint64 expectedSize, const QByteArray &expectedSha256,
               const QString &targetPath);
    bool permitsForTest(const QUrl &url) const { return isPermittedUrl(url); }
    void deliverForTest(const QUrl &url, qint64 expectedSize,
                        const QByteArray &expectedSha256, const QString &targetPath,
                        const std::optional<QByteArray> &bytes);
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

    QStringList m_allowedHosts;
    QString m_targetPath;
    QString m_partPath;
    QByteArray m_expectedSha256;
    qint64 m_expectedSize = 0;
    QFile m_file;
    bool m_partOpen = false;
};

} // namespace lightning::ai
