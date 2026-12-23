#include "gif/GifSendController.h"

#include "gif/GifRecentModel.h"
#include "gif/GifStoredModel.h"
#include "matrix/MatrixClient.h"
#include "models/SendSerial.h"

GifSendController::GifSendController(QObject *parent)
    : QObject(parent)
{
}

void GifSendController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client) {
        m_client->disconnect(this);
        cancelAll();
    }
    m_client = client;
    if (m_client) {
        connect(m_client, &MatrixClient::gifDownloadFinished, this,
                &GifSendController::onGifDownloadFinished);
        connect(m_client, &MatrixClient::loggedOut, this,
                &GifSendController::cancelAll);
        // Signing in over a running session emits only this one.
        connect(m_client, &MatrixClient::sendsAbandoned, this,
                &GifSendController::cancelAll);
        connect(m_client, &MatrixClient::attachmentQueueFinished, this,
                [this](quint64 opId) { m_sending.remove(opId); });
    }
}

QSet<quint64> GifSendController::unstoredSends() const
{
    QSet<quint64> serials(m_sending.cbegin(), m_sending.cend());
    for (const Pending &pending : m_pending)
        serials.insert(pending.serial);
    return serials;
}

QString GifSendController::safeFilename(const gif::GifResult &r, const QString &ext)
{
    QString id;
    for (const QChar c : r.id) {
        if (c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_'))
            id.append(c);
        if (id.size() >= 40)
            break;
    }
    const QString provider = r.provider.isEmpty() ? QStringLiteral("gif")
                                                  : r.provider;
    const QString suffix = ext.isEmpty() ? QStringLiteral("gif") : ext;
    if (r.provider == QLatin1String("local"))
        return (suffix == QLatin1String("gif") ? QStringLiteral("animated.")
                                               : QStringLiteral("image."))
               + suffix;
    return id.isEmpty()
        ? QStringLiteral("animated.") + suffix
        : provider + QLatin1Char('-') + id + QLatin1Char('.') + suffix;
}

void GifSendController::sendToRoom(const QString &roomId,
                                   const QVariantMap &resultMap,
                                   const QString &replyToEventId)
{
    Pending p;
    p.roomId = roomId;
    p.isThread = false;
    p.replyToEventId = replyToEventId;
    p.result = GifStoredModel::fromVariantMap(resultMap);
    start(std::move(p));
}

void GifSendController::sendToThread(const QString &roomId,
                                     const QString &rootId,
                                     const QVariantMap &resultMap,
                                     const QString &replyToEventId)
{
    Pending p;
    p.roomId = roomId;
    p.isThread = true;
    p.rootId = rootId;
    p.replyToEventId = replyToEventId;
    p.result = GifStoredModel::fromVariantMap(resultMap);
    start(std::move(p));
}

bool GifSendController::hasIdenticalPending(const Pending &candidate) const
{
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        const Pending &p = it.value();
        if (p.roomId == candidate.roomId && p.isThread == candidate.isThread
            && p.rootId == candidate.rootId
            && p.result.provider == candidate.result.provider
            && p.result.id == candidate.result.id)
            return true;
    }
    return false;
}

void GifSendController::start(Pending pending)
{
    pending.serial = nextSendSerial();
    if (!m_client || pending.roomId.isEmpty()) {
        Q_EMIT sendFailed(QStringLiteral("unavailable"), pending.isThread);
        return;
    }
    if (pending.result.provider == QLatin1String("local")) {
        startLocal(std::move(pending));
        return;
    }
    if (pending.result.gifUrl.isEmpty()) {
        Q_EMIT sendFailed(QStringLiteral("unavailable"), pending.isThread);
        return;
    }
    if (!gif::isSendableGifUrlForHosts(
            pending.result.gifUrl,
            { QStringLiteral(".giphy.com"), QStringLiteral(".klipy.com") })) {
        Q_EMIT sendFailed(QStringLiteral("unavailable"), pending.isThread);
        return;
    }
    if (hasIdenticalPending(pending))
        return;
    const quint64 opId = m_client->gifDownload(pending.result.gifUrl);
    if (opId == 0) {
        Q_EMIT sendFailed(QStringLiteral("unavailable"), pending.isThread);
        return;
    }
    pending.sendPlace = m_client->reserveSendPlace(
        pending.roomId, pending.isThread ? pending.rootId : QString());
    m_pending.insert(opId, std::move(pending));
    Q_EMIT activeCountChanged();
    Q_EMIT sendStarted(m_pending.value(opId).isThread);
}

void GifSendController::onGifDownloadFinished(quint64 opId, bool ok,
                                              const QByteArray &bytes,
                                              const QString &mime, int width,
                                              int height, qint64,
                                              const QString &category)
{
    const auto it = m_pending.constFind(opId);
    if (it == m_pending.constEnd())
        return;
    const Pending p = it.value();
    m_pending.erase(it);
    const bool isGif = mime == QLatin1String("image/gif") && !bytes.isEmpty();
    quint64 sendOp = 0;
    {
        // Ends before any signal: a send made by a listener must not take it.
        const SendPlaceScope place(m_client, p.sendPlace);
        const QString filename = safeFilename(p.result);
        if (ok && isGif && !p.isThread) {
            sendOp = m_client->sendAttachmentBytes(
                p.roomId, bytes, filename, mime, width, height,
                p.replyToEventId);
        } else if (ok && isGif && !p.rootId.isEmpty()) {
            sendOp = m_client->sendThreadAttachmentBytes(
                p.roomId, p.rootId, bytes, filename, mime, width, height,
                p.replyToEventId);
        }
    }
    if (sendOp != 0)
        m_sending.insert(sendOp, p.serial);
    Q_EMIT activeCountChanged();

    if (!ok) {
        Q_EMIT sendFailed(category.isEmpty() ? QStringLiteral("failed")
                                             : category,
                          p.isThread);
        return;
    }
    if (!isGif) {
        Q_EMIT sendFailed(QStringLiteral("not_a_gif"), p.isThread);
        return;
    }
    if (sendOp == 0) {
        Q_EMIT sendFailed(QStringLiteral("send_failed"), p.isThread);
        return;
    }
    if (m_recent)
        m_recent->recordSent(p.result);
    Q_EMIT sendSucceeded(p.isThread);
}

void GifSendController::startLocal(Pending pending)
{
    if (pending.result.id.isEmpty() || !m_localGifReader) {
        Q_EMIT sendFailed(QStringLiteral("unavailable"), pending.isThread);
        return;
    }
    Q_EMIT sendStarted(pending.isThread);
    const QByteArray bytes = m_localGifReader(pending.result.id);
    const gif::RasterByteValidation v = gif::validateRasterBytes(bytes);
    if (!v.ok) {
        Q_EMIT sendFailed(bytes.isEmpty() ? QStringLiteral("unavailable")
                                          : v.category,
                          pending.isThread);
        return;
    }
    if (pending.isThread && pending.rootId.isEmpty()) {
        Q_EMIT sendFailed(QStringLiteral("unavailable"), pending.isThread);
        return;
    }
    const QString filename = safeFilename(pending.result, v.ext);
    const quint64 sendOp = pending.isThread
        ? m_client->sendThreadAttachmentBytes(
              pending.roomId, pending.rootId, bytes, filename,
              v.mime, v.width, v.height, pending.replyToEventId)
        : m_client->sendAttachmentBytes(
              pending.roomId, bytes, filename, v.mime,
              v.width, v.height, pending.replyToEventId);
    if (sendOp == 0) {
        Q_EMIT sendFailed(QStringLiteral("send_failed"), pending.isThread);
        return;
    }
    m_sending.insert(sendOp, pending.serial);
    // Not recorded in Recents: that store is global, while saved images are
    // account-scoped, and a "local:<hash>" reference must not cross accounts.
    Q_EMIT sendSucceeded(pending.isThread);
}

void GifSendController::cancelAll()
{
    m_sending.clear();
    if (m_pending.isEmpty())
        return;
    for (const Pending &pending : std::as_const(m_pending)) {
        if (m_client && pending.sendPlace != 0)
            m_client->endSendPlace(pending.sendPlace);
    }
    m_pending.clear();
    Q_EMIT activeCountChanged();
}
