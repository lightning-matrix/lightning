#include "SummaryNetworkProbe.h"

#include <QNetworkAccessManager>
#include <QNetworkProxyFactory>
#include <QNetworkRequest>

#include <atomic>

namespace {

std::atomic<int> requestCount{-1};

bool recordRequest()
{
    int count = requestCount.load();
    while (count >= 0) {
        if (requestCount.compare_exchange_weak(count, count + 1))
            return true;
    }
    return false;
}

class RecordingProxyFactory final : public QNetworkProxyFactory
{
public:
    QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery &query) override
    {
        if (query.queryType() == QNetworkProxyQuery::UrlRequest)
            recordRequest();
        QNetworkProxy proxy(QNetworkProxy::HttpProxy);
        proxy.setCapabilities({});
        return {proxy};
    }
};

} // namespace

SummaryNetworkProbe::SummaryNetworkProbe()
    : m_systemProxy(QNetworkProxyFactory::usesSystemConfiguration())
    , m_previousProxy(QNetworkProxy::applicationProxy())
{
    Q_ASSERT(requestCount.load() == -1);
    requestCount.store(0);
    QNetworkProxyFactory::setApplicationProxyFactory(new RecordingProxyFactory);
}

SummaryNetworkProbe::~SummaryNetworkProbe()
{
    QNetworkProxy::setApplicationProxy(m_previousProxy);
    if (m_systemProxy)
        QNetworkProxyFactory::setUseSystemConfiguration(true);
    requestCount.store(-1);
}

int SummaryNetworkProbe::count() const
{
    return requestCount.load();
}

#ifdef LIGHTNING_WRAP_SUMMARY_NAM
extern "C" QNetworkReply *__real__ZN21QNetworkAccessManager3getERK15QNetworkRequest(
    QNetworkAccessManager *, const QNetworkRequest &);

namespace {

QNetworkReply *interceptRequest(QNetworkAccessManager *manager)
{
    if (!recordRequest())
        return nullptr;
    return __real__ZN21QNetworkAccessManager3getERK15QNetworkRequest(
        manager, QNetworkRequest(QUrl(QStringLiteral("data:,"))));
}

} // namespace

// --wrap catches even a short-lived manager or a request that bypasses proxy selection.
#define WRAP_REQUEST(symbol, declaration, arguments) \
    extern "C" QNetworkReply *__real__ZN21QNetworkAccessManager##symbol declaration; \
    extern "C" QNetworkReply *__wrap__ZN21QNetworkAccessManager##symbol declaration \
    { \
        if (auto *reply = interceptRequest(manager)) \
            return reply; \
        return __real__ZN21QNetworkAccessManager##symbol arguments; \
    }

WRAP_REQUEST(4headERK15QNetworkRequest,
             (QNetworkAccessManager *manager, const QNetworkRequest &request),
             (manager, request))
WRAP_REQUEST(3getERK15QNetworkRequest,
             (QNetworkAccessManager *manager, const QNetworkRequest &request),
             (manager, request))
WRAP_REQUEST(14deleteResourceERK15QNetworkRequest,
             (QNetworkAccessManager *manager, const QNetworkRequest &request),
             (manager, request))

#define WRAP_BODY_REQUEST(symbol, type) \
    WRAP_REQUEST(symbol, \
                 (QNetworkAccessManager *manager, const QNetworkRequest &request, type body), \
                 (manager, request, body))

WRAP_BODY_REQUEST(4postERK15QNetworkRequestP9QIODevice, QIODevice *)
WRAP_BODY_REQUEST(4postERK15QNetworkRequestRK10QByteArray, const QByteArray &)
WRAP_BODY_REQUEST(4postERK15QNetworkRequestP14QHttpMultiPart, QHttpMultiPart *)
WRAP_BODY_REQUEST(3putERK15QNetworkRequestP9QIODevice, QIODevice *)
WRAP_BODY_REQUEST(3putERK15QNetworkRequestRK10QByteArray, const QByteArray &)
WRAP_BODY_REQUEST(3putERK15QNetworkRequestP14QHttpMultiPart, QHttpMultiPart *)
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
WRAP_BODY_REQUEST(3getERK15QNetworkRequestP9QIODevice, QIODevice *)
WRAP_BODY_REQUEST(3getERK15QNetworkRequestRK10QByteArray, const QByteArray &)
#endif

#define WRAP_CUSTOM_REQUEST(symbol, type) \
    WRAP_REQUEST(symbol, \
                 (QNetworkAccessManager *manager, const QNetworkRequest &request, \
                  const QByteArray &verb, type body), \
                 (manager, request, verb, body))

WRAP_CUSTOM_REQUEST(17sendCustomRequestERK15QNetworkRequestRK10QByteArrayP9QIODevice,
                    QIODevice *)
WRAP_CUSTOM_REQUEST(17sendCustomRequestERK15QNetworkRequestRK10QByteArrayS5_,
                    const QByteArray &)
WRAP_CUSTOM_REQUEST(17sendCustomRequestERK15QNetworkRequestRK10QByteArrayP14QHttpMultiPart,
                    QHttpMultiPart *)

#undef WRAP_CUSTOM_REQUEST
#undef WRAP_BODY_REQUEST
#undef WRAP_REQUEST
#endif
