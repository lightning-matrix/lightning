#include "net/HttpsTransfer.h"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QVariant>

#include <climits>

namespace lightning::net {
namespace {

bool isRedirectStatus(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

}

QString transferErrorText(TransferError error)
{
    switch (error) {
    case TransferError::None:
        return QStringLiteral("No error");
    case TransferError::Cancelled:
        return QStringLiteral("The transfer was cancelled");
    case TransferError::Network:
        return QStringLiteral("The download could not be completed");
    case TransferError::InsecureUrl:
        return QStringLiteral("The download address is not a secure HTTPS address");
    case TransferError::ForeignHost:
        return QStringLiteral("The download address points at an untrusted host");
    case TransferError::TooManyRedirects:
        return QStringLiteral("The download was redirected too many times");
    case TransferError::SizeExceeded:
        return QStringLiteral("The download is larger than the update information declared");
    case TransferError::SizeMismatch:
        return QStringLiteral("The download size does not match the update information");
    case TransferError::HashMismatch:
        return QStringLiteral("The downloaded file failed its integrity check");
    case TransferError::FileError:
        return QStringLiteral("The downloaded file could not be written");
    case TransferError::Stalled:
        return QStringLiteral("The download stopped responding");
    case TransferError::HttpRejected:
        return QStringLiteral("The server refused the request");
    }
    return QStringLiteral("Unknown download error");
}

bool isSourceUnavailable(TransferError error)
{
    return error == TransferError::Network || error == TransferError::Stalled;
}

bool hashesEqual(const QString &expectedHex, const QString &actualHex)
{
    // Length is public; the byte comparison does not short-circuit.
    if (expectedHex.size() != actualHex.size() || expectedHex.isEmpty())
        return false;
    const QByteArray expected = expectedHex.toLower().toLatin1();
    const QByteArray actual = actualHex.toLower().toLatin1();
    if (expected.size() != actual.size())
        return false;
    unsigned char diff = 0;
    for (qsizetype i = 0; i < expected.size(); ++i)
        diff |= static_cast<unsigned char>(expected.at(i) ^ actual.at(i));
    return diff == 0;
}

HttpsTransfer::HttpsTransfer(QNetworkAccessManager *network, QObject *parent)
    : QObject(parent)
    , m_network(network)
{
}

HttpsTransfer::~HttpsTransfer()
{
    abortReply();
}

void HttpsTransfer::resetTerminalStateForReuse()
{
    m_done = false;
    m_cancelled = false;
}

void HttpsTransfer::abortReply()
{
    if (!m_reply)
        return;
    QNetworkReply *reply = m_reply;
    m_reply = nullptr;
    reply->disconnect(this);
    reply->abort();
    reply->deleteLater();
}

void HttpsTransfer::cancel()
{
    if (m_done)
        return;
    m_cancelled = true;
    abortReply();
    fail(TransferError::Cancelled);
}

void HttpsTransfer::beginTransfer(const QUrl &url, const QByteArray &userAgent,
                                       qint64 maxBytes)
{
    m_userAgent = userAgent;
    m_maxBytes = maxBytes;
    m_received = 0;
    m_declaredTotal = -1;
    m_redirects = 0;
    m_redirectBodyBytes = 0;
    m_cancelled = false;
    m_done = false;
    m_url = url;

    if (!m_network) {
        fail(TransferError::Network);
        return;
    }
    if (!isPermittedUrl(url)) {
        fail(url.scheme() == QLatin1String("https") ? TransferError::ForeignHost
                                                    : TransferError::InsecureUrl);
        return;
    }
    if (!m_deadlineTimer) {
        m_deadlineTimer = new QTimer(this);
        m_deadlineTimer->setSingleShot(true);
        connect(m_deadlineTimer, &QTimer::timeout, this, [this]() {
            if (m_done)
                return;
            abortReply();
            fail(TransferError::Stalled);
        });
    }
    const qint64 deadlineMs = m_deadlineOverrideMs > 0
        ? m_deadlineOverrideMs
        : kDeadlineBaseMs + qMax<qint64>(0, maxBytes) * 1000 / kDeadlineMinBytesPerSec;
    m_deadlineTimer->start(static_cast<int>(qMin<qint64>(deadlineMs, INT_MAX)));
    issueRequest(url);
}

void HttpsTransfer::deliverOfflineForTest(const QUrl &url, qint64 maxBytes,
                                               const std::optional<QByteArray> &bytes)
{
    m_userAgent.clear();
    m_maxBytes = maxBytes;
    m_received = 0;
    m_declaredTotal = -1;
    m_redirects = 0;
    m_cancelled = false;
    m_done = false;

    if (!isPermittedUrl(url)) {
        fail(url.scheme() == QLatin1String("https") ? TransferError::ForeignHost
                                                    : TransferError::InsecureUrl);
        return;
    }
    m_url = url;
    if (!bytes) {
        fail(TransferError::Network);
        return;
    }

    const QByteArray &body = *bytes;
    constexpr qsizetype kChunk = 64 * 1024;
    for (qsizetype offset = 0; offset < body.size(); offset += kChunk) {
        const QByteArray chunk = body.mid(offset, kChunk);
        m_received += chunk.size();
        if (m_maxBytes > 0 && m_received > m_maxBytes) {
            fail(TransferError::SizeExceeded);
            return;
        }
        onChunk(chunk);
        if (m_done)
            return;
    }
    Q_EMIT progress(m_received, m_maxBytes > 0 ? m_maxBytes : m_received);

    QString message;
    if (!onCompleted(&message))
        return;
    succeed();
}

void HttpsTransfer::issueRequest(const QUrl &url)
{
    QNetworkRequest request(url);
    request.setRawHeader(QByteArrayLiteral("User-Agent"), m_userAgent);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         int(QNetworkRequest::ManualRedirectPolicy));
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,
                         int(QNetworkRequest::AlwaysNetwork));
    request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute,
                         int(QNetworkRequest::Manual));
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute,
                         int(QNetworkRequest::Manual));
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute,
                         int(QNetworkRequest::Manual));

    m_reply = m_network->get(request);
    if (!m_reply) {
        fail(TransferError::Network);
        return;
    }
    connect(m_reply, &QNetworkReply::readyRead, this, &HttpsTransfer::handleReadyRead);
    connect(m_reply, &QNetworkReply::finished, this, &HttpsTransfer::handleFinished);

    if (!m_stallTimer) {
        m_stallTimer = new QTimer(this);
        m_stallTimer->setSingleShot(true);
        connect(m_stallTimer, &QTimer::timeout, this, [this]() {
            if (m_done)
                return;
            abortReply();
            fail(TransferError::Stalled);
        });
    }
    m_stallTimer->start(kStallTimeoutMs);
}

void HttpsTransfer::handleReadyRead()
{
    if (m_done || !m_reply)
        return;
    if (m_stallTimer)
        m_stallTimer->start(kStallTimeoutMs);

    const int status =
        m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (isRedirectStatus(status)) {
        while (m_reply && m_reply->bytesAvailable() > 0) {
            const QByteArray discarded = m_reply->read(16 * 1024);
            if (discarded.isEmpty())
                break;
            m_redirectBodyBytes += discarded.size();
            if (m_redirectBodyBytes > kMaxRedirectBodyBytes) {
                abortReply();
                fail(TransferError::Network);
                return;
            }
        }
        return;
    }

    while (m_reply && m_reply->bytesAvailable() > 0) {
        const QByteArray chunk = m_reply->read(64 * 1024);
        if (chunk.isEmpty())
            break;
        m_received += chunk.size();
        if (m_maxBytes > 0 && m_received > m_maxBytes) {
            abortReply();
            fail(TransferError::SizeExceeded);
            return;
        }
        onChunk(chunk);
        if (m_done)
            return;
    }

    if (m_reply) {
        const qint64 declared =
            m_reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
        if (declared > 0)
            m_declaredTotal = declared;
    }
    Q_EMIT progress(m_received, m_maxBytes > 0 ? m_maxBytes : m_declaredTotal);
}

void HttpsTransfer::handleFinished()
{
    if (m_done)
        return;
    if (!m_reply)
        return;

    QNetworkReply *reply = m_reply;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QNetworkReply::NetworkError networkError = reply->error();

    if (isRedirectStatus(status)) {
        const QUrl location =
            reply->header(QNetworkRequest::LocationHeader).toUrl();
        const QUrl resolved = location.isRelative() ? reply->url().resolved(location) : location;
        m_reply = nullptr;
        reply->disconnect(this);
        reply->deleteLater();

        if (++m_redirects > kMaxRedirects) {
            fail(TransferError::TooManyRedirects);
            return;
        }
        if (resolved.scheme() != QLatin1String("https")) {
            fail(TransferError::InsecureUrl);
            return;
        }
        if (!isPermittedUrl(resolved)) {
            fail(TransferError::ForeignHost);
            return;
        }
        m_received = 0;
        onRestart();
        if (m_done)
            return;
        issueRequest(resolved);
        return;
    }

    m_reply = nullptr;
    reply->disconnect(this);
    reply->deleteLater();
    if (m_stallTimer)
        m_stallTimer->stop();

    if (m_cancelled) {
        fail(TransferError::Cancelled);
        return;
    }
    if (status != 0 && (status < 200 || status >= 300)) {
        // 401/403 are a private or rate-limited host, not a verdict on the bytes.
        const bool unavailable = status == 401 || status == 403 || status == 404
            || status == 408 || status == 429 || status >= 500;
        fail(unavailable ? TransferError::Network : TransferError::HttpRejected);
        return;
    }
    if (networkError != QNetworkReply::NoError) {
        fail(TransferError::Network);
        return;
    }

    QString message;
    if (!onCompleted(&message))
        return;
    succeed();
}

void HttpsTransfer::fail(TransferError error, const QString &detail)
{
    if (m_done)
        return;
    m_done = true;
    if (m_stallTimer)
        m_stallTimer->stop();
    if (m_deadlineTimer)
        m_deadlineTimer->stop();
    const QString message = detail.isEmpty()
        ? transferErrorText(error)
        : transferErrorText(error) + QStringLiteral(": ") + detail;
    Q_EMIT finished(false, error, message);
}

void HttpsTransfer::succeed()
{
    if (m_done)
        return;
    m_done = true;
    if (m_stallTimer)
        m_stallTimer->stop();
    if (m_deadlineTimer)
        m_deadlineTimer->stop();
    Q_EMIT finished(true, TransferError::None, QString());
}

}
