#pragma once

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>

#include <optional>

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

namespace lightning::net {

enum class TransferError {
    None,
    Cancelled,
    Network,
    InsecureUrl,
    ForeignHost,
    TooManyRedirects,
    SizeExceeded,
    SizeMismatch,
    HashMismatch,
    FileError,
    Stalled,
    HttpRejected,
};

QString transferErrorText(TransferError error);

// Only "the source did not answer" (transport failure, timeout, 404, 5xx) lets
// a check or download move to the next source. Everything else is final.
bool isSourceUnavailable(TransferError error);

bool hashesEqual(const QString &expectedHex, const QString &actualHex);

class HttpsTransfer : public QObject
{
    Q_OBJECT
public:
    ~HttpsTransfer() override;

    void cancel();
    bool isRunning() const { return m_reply != nullptr; }

Q_SIGNALS:
    void progress(qint64 receivedBytes, qint64 totalBytes);
    void finished(bool ok, lightning::net::TransferError error, const QString &message);

protected:
    explicit HttpsTransfer(QNetworkAccessManager *network, QObject *parent = nullptr);

    void beginTransfer(const QUrl &url, const QByteArray &userAgent, qint64 maxBytes);
    void deliverOfflineForTest(const QUrl &url, qint64 maxBytes,
                               const std::optional<QByteArray> &bytes);
    void fail(TransferError error, const QString &detail = QString());
    void succeed();
    void abortReply();

    virtual bool isPermittedUrl(const QUrl &url) const = 0;
    virtual void onChunk(const QByteArray &chunk) = 0;
    virtual bool onCompleted(QString *message) = 0;
    virtual void onRestart() = 0;

    qint64 receivedBytes() const { return m_received; }

    void resetTerminalStateForReuse();

public:
    void setDeadlineMsForTest(int ms) { m_deadlineOverrideMs = ms; }

private:
    void issueRequest(const QUrl &url);
    void handleReadyRead();
    void handleFinished();

    QPointer<QNetworkAccessManager> m_network;
    QNetworkReply *m_reply = nullptr;
    QTimer *m_stallTimer = nullptr;
    QTimer *m_deadlineTimer = nullptr;
    int m_deadlineOverrideMs = 0;
    qint64 m_redirectBodyBytes = 0;
    QUrl m_url;
    QByteArray m_userAgent;
    qint64 m_maxBytes = 0;
    qint64 m_received = 0;
    qint64 m_declaredTotal = -1;
    int m_redirects = 0;
    bool m_cancelled = false;
    bool m_done = false;

    static constexpr int kMaxRedirects = 4;
    static constexpr int kStallTimeoutMs = 60000;
    // Whole transfer including redirects: a fixed allowance plus maxBytes at
    // this floor rate, so a trickle that beats the stall timer still ends.
    static constexpr qint64 kDeadlineBaseMs = 5 * 60 * 1000;
    static constexpr qint64 kDeadlineMinBytesPerSec = 32 * 1024;
    static constexpr qint64 kMaxRedirectBodyBytes = 64 * 1024;
};

}
