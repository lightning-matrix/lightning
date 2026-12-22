#pragma once

#include "net/HttpsTransfer.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QString>
#include <QUrl>

#include <optional>

class QFile;
class QNetworkAccessManager;

namespace lightning::update {

using lightning::net::TransferError;

class UpdateDocumentFetcher final : public lightning::net::HttpsTransfer
{
    Q_OBJECT
public:
    explicit UpdateDocumentFetcher(QNetworkAccessManager *network, QObject *parent = nullptr);

    void start(const QUrl &url, qint64 maxBytes, const QByteArray &userAgent);
    QByteArray document() const { return m_buffer; }
    bool permitsForTest(const QUrl &start, const QUrl &hop);

protected:
    // Fixed by the starting URL. Canonical metadata never leaves the canonical
    // host. The mirror pair (the fixed GitHub release slot, now the primary) is served through
    // GitHub's asset redirects, so that transfer may hop within the mirror host
    // list only.
    bool isPermittedUrl(const QUrl &url) const override;
    void onChunk(const QByteArray &chunk) override;
    bool onCompleted(QString *message) override;
    void onRestart() override;

private:
    enum class Role { Canonical, Mirror, GitlabCom };
    static Role roleFor(const QUrl &start);

    QByteArray m_buffer;
    Role m_role = Role::Canonical;
};

class UpdateDownloader final : public lightning::net::HttpsTransfer
{
    Q_OBJECT
public:
    explicit UpdateDownloader(QNetworkAccessManager *network, QObject *parent = nullptr);

    void start(const QUrl &url, qint64 expectedSize, const QString &expectedSha256Hex,
               QFile *target, const QByteArray &userAgent);

    void prepareForTest(QFile *target, qint64 expectedSize,
                        const QString &expectedSha256Hex);
    void restartForTest() { onRestart(); }

    void deliverForTest(const QUrl &url, qint64 expectedSize,
                        const QString &expectedSha256Hex, QFile *target,
                        const std::optional<QByteArray> &bytes);

protected:
    bool isPermittedUrl(const QUrl &url) const override;
    void onChunk(const QByteArray &chunk) override;
    bool onCompleted(QString *message) override;
    void onRestart() override;

private:
    QFile *m_target = nullptr;
    qint64 m_expectedSize = 0;
    QString m_expectedHash;
    QCryptographicHash m_hash{ QCryptographicHash::Sha256 };
    bool m_writeFailed = false;
    bool m_gitlabComRole = false;
};

}
