#include "app/DocumentController.h"

#include "matrix/MatrixClient.h"

#include <QByteArray>
#include <QUuid>

#include <utility>

DocumentController::DocumentController(QObject *parent)
    : QObject(parent)
{
    m_idleTimer.setSingleShot(true);
    m_maxTimer.setSingleShot(true);
    connect(&m_idleTimer, &QTimer::timeout, this, &DocumentController::flush);
    connect(&m_maxTimer, &QTimer::timeout, this, &DocumentController::flush);
}

void DocumentController::setClient(MatrixClient *client)
{
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    if (!m_client)
        return;
    m_finished = connect(
        m_client, &MatrixClient::productEventFinished, this,
        [this](quint64 opId, int kind, const QString &roomId,
               const QString &documentId, const QString &sessionId,
               quint64 viewGeneration, bool ok, bool shared,
               const QString &stage, const QString &eventId,
               const QString &category) {
            Q_UNUSED(documentId);
            Q_UNUSED(sessionId);
            onProductEventFinished(opId, kind, roomId, documentId, sessionId,
                                   viewGeneration, ok, shared, stage, eventId,
                                   category);
        });
}

bool DocumentController::canEdit() const
{
    return !m_documentId.isEmpty() && m_status != QLatin1String("failed")
        && m_status != QLatin1String("unavailable");
}

bool DocumentController::createDocument(const QString &roomId,
                                        const QString &title,
                                        const QString &initChangeBase64)
{
    if (!m_client || !m_client->supportsProductEvents()
        || roomId.isEmpty() || initChangeBase64.isEmpty()) {
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("unsupported"));
        return false;
    }
    if (m_rootOp != 0 || !m_documentId.isEmpty()) {
        setStatus(QStringLiteral("failed"), QStringLiteral("already_open"));
        return false;
    }
    m_roomId = roomId;
    m_docUuid = QUuid::createUuid().toString(QUuid::Id128);
    m_actorNonce = QUuid::createUuid().toString(QUuid::Id128);
    m_rootOp = m_client->createDocument(roomId, m_docUuid, title,
                                        m_actorNonce, initChangeBase64, 0);
    if (m_rootOp == 0) {
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("unsupported"));
        return false;
    }
    m_batches.insert(m_rootOp, Batch{ BatchKind::Root, BatchState::Saving });
    setStatus(QStringLiteral("creating"));
    return true;
}

bool DocumentController::appendEdits(const QStringList &base64Changes)
{
    if (base64Changes.isEmpty())
        return false;
    if (!canEdit()) {
        setStatus(m_status, QStringLiteral("no_root"));
        return false;
    }
    if (m_buffer.size() + base64Changes.size() > kMaxBufferedChanges) {
        setStatus(QStringLiteral("failed"), QStringLiteral("buffer_full"));
        return false;
    }
    for (const QString &change : base64Changes) {
        const QByteArray decoded = QByteArray::fromBase64(
            change.toUtf8(), QByteArray::AbortOnBase64DecodingErrors);
        if (decoded.isEmpty() || decoded.size() > kMaxBatchBytes) {
            setStatus(QStringLiteral("failed"),
                      QStringLiteral("change_too_large"));
            return false;
        }
    }
    m_buffer += base64Changes;
    m_idleTimer.start(300);
    if (!m_maxTimer.isActive())
        m_maxTimer.start(2000);
    return true;
}

void DocumentController::flush()
{
    flushBuffered();
}

void DocumentController::close()
{
    m_idleTimer.stop();
    m_maxTimer.stop();
    m_rootOp = 0;
    m_batches.clear();
    m_buffer.clear();
    m_roomId.clear();
    m_docUuid.clear();
    m_actorNonce.clear();
    m_documentId.clear();
    m_status = QStringLiteral("unavailable");
    m_error.clear();
    Q_EMIT changed();
}

bool DocumentController::splitBatches(const QStringList &changes,
                                      QVector<QStringList> *batches)
{
    batches->clear();
    QStringList current;
    qsizetype bytes = 0;
    for (const QString &change : changes) {
        const QByteArray decoded = QByteArray::fromBase64(
            change.toUtf8(), QByteArray::AbortOnBase64DecodingErrors);
        if (decoded.isEmpty() || decoded.size() > kMaxBatchBytes)
            return false;
        if (!current.isEmpty()
            && (current.size() == kMaxBatchChanges
                || bytes + decoded.size() > kMaxBatchBytes)) {
            batches->append(current);
            current.clear();
            bytes = 0;
        }
        bytes += decoded.size();
        current.append(change);
    }
    if (!current.isEmpty())
        batches->append(current);
    return !batches->isEmpty();
}

void DocumentController::flushBuffered()
{
    m_idleTimer.stop();
    m_maxTimer.stop();
    if (m_buffer.isEmpty() || !m_client || m_documentId.isEmpty())
        return;
    QVector<QStringList> batches;
    if (!splitBatches(m_buffer, &batches)) {
        setStatus(QStringLiteral("failed"), QStringLiteral("change_too_large"));
        return;
    }
    QStringList remaining;
    bool failed = false;
    for (const QStringList &batch : std::as_const(batches)) {
        const quint64 op = m_client->sendDocumentChanges(
            m_roomId, m_documentId, m_docUuid, m_actorNonce, batch, 0);
        if (op == 0) {
            failed = true;
            remaining += batch;
            continue;
        }
        m_batches.insert(op, Batch{ BatchKind::Change, BatchState::Saving });
    }
    m_buffer = remaining;
    if (failed)
        setStatus(QStringLiteral("failed"), QStringLiteral("queue_write_failed"));
    else
        updateStatus();
}

void DocumentController::onProductEventFinished(
    quint64 opId, int kind, const QString &roomId, const QString &documentId,
    const QString &sessionId, quint64 viewGeneration, bool ok, bool shared,
    const QString &stage, const QString &eventId, const QString &category)
{
    Q_UNUSED(kind);
    Q_UNUSED(documentId);
    Q_UNUSED(sessionId);
    Q_UNUSED(viewGeneration);
    Q_UNUSED(shared);
    if (!roomId.isEmpty() && roomId != m_roomId)
        return;
    auto it = m_batches.find(opId);
    if (it == m_batches.end())
        return;
    if (stage == QLatin1String("sent")) {
        if (!ok || eventId.isEmpty()) {
            it->state = BatchState::Failed;
            setStatus(QStringLiteral("failed"),
                      category.isEmpty() ? QStringLiteral("send_failed")
                                         : category);
            return;
        }
        if (it->state == BatchState::Shared)
            return;
        const BatchKind kind = it->kind;
        if (kind == BatchKind::Root) {
            m_documentId = eventId;
            m_rootOp = 0;
        }
        m_batches.erase(it);
        updateStatus();
        if (kind == BatchKind::Root && !m_buffer.isEmpty())
            flushBuffered();
        return;
    }
    if (stage == QLatin1String("queued")) {
        it->state = BatchState::SavedLocally;
        updateStatus();
        return;
    }
    if (stage == QLatin1String("saving") || stage == QLatin1String("retry")) {
        it->state = BatchState::Saving;
        updateStatus();
        return;
    }
    it->state = BatchState::Failed;
    setStatus(QStringLiteral("failed"),
              category.isEmpty() ? stage : category);
}

void DocumentController::updateStatus()
{
    bool anyFailed = false;
    bool anySaving = false;
    bool anySaved = false;
    bool anyShared = false;
    for (const Batch &batch : std::as_const(m_batches)) {
        switch (batch.state) {
        case BatchState::Failed:
            anyFailed = true;
            break;
        case BatchState::Saving:
            anySaving = true;
            break;
        case BatchState::SavedLocally:
            anySaved = true;
            break;
        case BatchState::Shared:
            anyShared = true;
            break;
        }
    }
    if (anyFailed) {
        setStatus(QStringLiteral("failed"), m_error);
        return;
    }
    const auto root = m_batches.find(m_rootOp);
    if (m_rootOp != 0 && root != m_batches.end()
        && root->state != BatchState::Shared) {
        setStatus(QStringLiteral("creating"));
    } else if (anySaving) {
        setStatus(QStringLiteral("saving"));
    } else if (anySaved) {
        setStatus(QStringLiteral("saved_locally"));
    } else if (anyShared || !m_documentId.isEmpty()) {
        setStatus(QStringLiteral("shared"));
    } else {
        setStatus(QStringLiteral("unavailable"));
    }
}

void DocumentController::setStatus(const QString &status, const QString &error)
{
    if (status == m_status && error == m_error)
        return;
    m_status = status;
    m_error = error;
    Q_EMIT changed();
}
