#include "app/DocumentController.h"

#include "matrix/MatrixClient.h"

#include <QByteArray>
#include <QUuid>

#include <utility>

DocumentController::DocumentController(QObject *parent)
    : QObject(parent)
    , m_versions(new DocumentVersionsModel(this))
{
    m_idleTimer.setSingleShot(true);
    m_maxTimer.setSingleShot(true);
    connect(&m_idleTimer, &QTimer::timeout, this, &DocumentController::flush);
    connect(&m_maxTimer, &QTimer::timeout, this, &DocumentController::flush);
}

void DocumentController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    clearScope();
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
            onProductEventFinished(opId, kind, roomId, documentId, sessionId,
                                   viewGeneration, ok, shared, stage, eventId,
                                   category);
        });
    connect(m_client, &MatrixClient::productEventReceived, this,
            [this](int kind, const QString &roomId, const QString &documentId,
                   const QString &, const QString &eventId,
                   const QString &senderId, const QVariantMap &content,
                   quint64 viewGeneration) {
                if (kind != int(MatrixClient::ProductEventKind::DocumentVersion))
                    return;
                handleVersionEvent(roomId, documentId, eventId, senderId,
                                   content, viewGeneration);
            });
}

bool DocumentController::canEdit() const
{
    return !m_documentId.isEmpty() && m_status != QLatin1String("failed")
        && m_status != QLatin1String("unavailable")
        && m_status != QLatin1String("loading")
        && m_status != QLatin1String("creating");
}

int DocumentController::pendingBatches() const
{
    return int(m_batches.size()) + bufferedBatchCount();
}

int DocumentController::bufferedBatchCount() const
{
    if (m_buffer.isEmpty())
        return 0;
    QVector<QStringList> batches;
    return splitBatches(m_buffer, &batches) ? int(batches.size()) : 1;
}

void DocumentController::resetState()
{
    clearScope();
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
    if (m_client->currentUserId().isEmpty()) {
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("account_mismatch"));
        return false;
    }
    m_accountId = m_client->currentUserId();
    m_roomId = roomId;
    m_docUuid = QUuid::createUuid().toString(QUuid::Id128);
    m_actorNonce = QUuid::createUuid().toString(QUuid::Id128);
    m_rootOp = m_client->createDocument(roomId, m_docUuid, title,
                                        m_actorNonce, initChangeBase64, 0);
    if (m_rootOp == 0) {
        m_accountId.clear();
        m_roomId.clear();
        m_docUuid.clear();
        m_actorNonce.clear();
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("unsupported"));
        Q_EMIT scopeChanged();
        return false;
    }
    m_batches.insert(m_rootOp,
                     Batch{ BatchKind::Root, BatchState::Saving,
                            { initChangeBase64 }, false, ++m_nextSeq });
    setStatus(QStringLiteral("creating"));
    Q_EMIT scopeChanged();
    return true;
}

bool DocumentController::openDocument(const QString &accountId,
                                      const QString &roomId,
                                      const QString &rootEventId,
                                      const QString &docUuid,
                                      const QString &actorNonce)
{
    if (!m_client || !m_client->supportsProductEvents() || roomId.isEmpty()
        || rootEventId.isEmpty() || docUuid.isEmpty()
        || actorNonce.isEmpty()) {
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("unsupported"));
        return false;
    }
    const QString capturedAccount =
        accountId.isEmpty() ? m_client->currentUserId() : accountId;
    if (capturedAccount.isEmpty()
        || capturedAccount != m_client->currentUserId()) {
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("account_mismatch"));
        return false;
    }
    if (!m_documentId.isEmpty() || m_rootOp != 0 || !m_text.isEmpty())
        close();
    m_accountId = capturedAccount;
    m_roomId = roomId;
    m_documentId = rootEventId;
    m_docUuid = docUuid;
    m_actorNonce = actorNonce;
    if (!subscribeToCaptured()) {
        m_accountId.clear();
        m_roomId.clear();
        m_documentId.clear();
        m_docUuid.clear();
        m_actorNonce.clear();
        setStatus(QStringLiteral("unavailable"),
                  QStringLiteral("unsupported"));
        Q_EMIT scopeChanged();
        return false;
    }
    setStatus(QStringLiteral("loading"));
    Q_EMIT scopeChanged();
    Q_EMIT textChanged();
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
    updateStatus();
    return true;
}

void DocumentController::acknowledgeLocalEdits(int count)
{
    if (count <= 0 || m_pendingSpans == 0)
        return;
    m_pendingSpans = qMax(0, m_pendingSpans - count);
    Q_EMIT textChanged();
    updateStatus();
}

bool DocumentController::applyLocalEdit(int startUtf16, int deleteCountUtf16,
                                        const QString &insertedText)
{
    if (m_applyingRemote)
        return false;
    if (!canEdit()) {
        setStatus(m_status, QStringLiteral("no_root"));
        return false;
    }
    const int length = int(m_text.size());
    if (startUtf16 < 0 || startUtf16 > length || deleteCountUtf16 < 0
        || deleteCountUtf16 > length - startUtf16) {
        setStatus(m_status, QStringLiteral("invalid_edit"));
        return false;
    }
    const int endUtf16 = startUtf16 + deleteCountUtf16;
    if (!isUtf16Boundary(m_text, startUtf16)
        || !isUtf16Boundary(m_text, endUtf16)
        || hasUnpairedSurrogate(insertedText)
        || m_pendingSpans >= kMaxPendingSpans) {
        setStatus(m_status, QStringLiteral("invalid_edit"));
        return false;
    }
    QString next = m_text;
    next.replace(startUtf16, deleteCountUtf16, insertedText);
    if (next.toUtf8().size() > kMaxTextUtf8Bytes) {
        setStatus(m_status, QStringLiteral("text_too_large"));
        return false;
    }
    m_text = next;
    m_selectionStart = m_selectionEnd = startUtf16 + int(insertedText.size());
    ++m_pendingSpans;
    setStatus(m_status == QLatin1String("shared") ? QStringLiteral("saving")
                                                  : m_status,
              QString());
    Q_EMIT textChanged();
    Q_EMIT localEditRequested(startUtf16, deleteCountUtf16, insertedText);
    return true;
}

void DocumentController::setSelection(int startUtf16, int endUtf16)
{
    int start = qBound(0, startUtf16, int(m_text.size()));
    int end = qBound(0, endUtf16, int(m_text.size()));
    if (start > end)
        std::swap(start, end);
    start = snapToBoundary(m_text, start);
    end = snapToBoundary(m_text, end);
    if (start == m_selectionStart && end == m_selectionEnd)
        return;
    m_selectionStart = start;
    m_selectionEnd = end;
    Q_EMIT textChanged();
}

bool DocumentController::applyRemotePatch(const QString &newText,
                                          const QStringList &newHeads,
                                          quint64 viewGeneration)
{
    if (m_documentId.isEmpty() || m_rootOp != 0 || m_viewGeneration == 0)
        return false;
    if (viewGeneration != m_viewGeneration)
        return false;
    if (newText.toUtf8().size() > kMaxTextUtf8Bytes
        || newHeads.size() > kMaxHeads || hasUnpairedSurrogate(newText)) {
        setStatus(m_status, QStringLiteral("invalid_patch"));
        return false;
    }
    const int oldLength = int(m_text.size());
    int prefix = 0;
    const int common = qMin(oldLength, int(newText.size()));
    while (prefix < common && m_text.at(prefix) == newText.at(prefix))
        ++prefix;
    int suffix = 0;
    while (suffix < common - prefix
           && m_text.at(oldLength - 1 - suffix)
                  == newText.at(int(newText.size()) - 1 - suffix))
        ++suffix;
    struct RemoteGuard {
        bool *flag;
        ~RemoteGuard() { *flag = false; }
    };
    m_applyingRemote = true;
    const RemoteGuard guard{ &m_applyingRemote };
    m_text = newText;
    m_selectionStart = snapToBoundary(
        m_text,
        mapPositionAcrossPatch(m_selectionStart, oldLength, prefix, suffix,
                               int(newText.size())));
    m_selectionEnd = snapToBoundary(
        m_text,
        mapPositionAcrossPatch(m_selectionEnd, oldLength, prefix, suffix,
                               int(newText.size())));
    if (m_selectionStart > m_selectionEnd)
        std::swap(m_selectionStart, m_selectionEnd);
    bool restoreWentStale = false;
    if (m_hasRestorePreview && !headsEqual(newHeads, m_restoreExpectedHeads)) {
        m_restoreStale = true;
        m_restoreCurrentText = newText;
        restoreWentStale = true;
    }
    m_heads = newHeads;
    if (m_status == QLatin1String("loading"))
        setStatus(QStringLiteral("shared"));
    else if (!m_error.isEmpty())
        setStatus(m_status, QString());
    Q_EMIT textChanged();
    if (restoreWentStale)
        Q_EMIT restoreChanged();
    if (!m_pendingRestoreCheckpoint.isEmpty() && newText == m_pendingRestoreText
        && !headsEqual(newHeads, m_pendingRestoreHeads)) {
        const QString checkpoint = m_pendingRestoreCheckpoint;
        if (saveVersion(checkpoint)) {
            m_pendingRestoreCheckpoint.clear();
            m_pendingRestoreText.clear();
            m_pendingRestoreHeads.clear();
        }
    }
    return true;
}

void DocumentController::flush()
{
    flushBuffered();
}

bool DocumentController::saveVersion(const QString &label)
{
    if (!m_client || !m_client->supportsProductEvents()
        || m_documentId.isEmpty() || m_rootOp != 0
        || m_status == QLatin1String("loading")
        || m_status == QLatin1String("creating")
        || m_status == QLatin1String("failed")
        || m_status == QLatin1String("unavailable")) {
        setVersionError(QStringLiteral("unavailable"));
        return false;
    }
    const int chars = scalarCount(label);
    if (chars == 0 || chars > 80) {
        setVersionError(QStringLiteral("invalid_label"));
        return false;
    }
    if (m_heads.isEmpty()) {
        setVersionError(QStringLiteral("no_heads"));
        return false;
    }
    if (!validHeads(m_heads)) {
        setVersionError(QStringLiteral("invalid_heads"));
        return false;
    }
    if (m_versions->rowCount() >= DocumentVersionsModel::kMaxVersions) {
        setVersionError(QStringLiteral("limit_exceeded"));
        return false;
    }
    flushBuffered();
    const quint64 op = m_client->saveDocumentVersion(
        m_roomId, m_documentId, label, m_heads, m_viewGeneration);
    if (op == 0) {
        setVersionError(QStringLiteral("unavailable"));
        return false;
    }
    m_batches.insert(op,
                     Batch{ BatchKind::Version, BatchState::Saving, {}, false, 0,
                            label, m_heads });
    setVersionError(QString());
    updateStatus();
    return true;
}

bool DocumentController::selectVersion(const QString &eventId)
{
    const quint64 selection = ++m_versionSelection;
    const QString capturedAccount = m_accountId;
    const QString capturedRoom = m_roomId;
    const QString capturedDocument = m_documentId;
    const quint64 capturedGeneration = m_viewGeneration;
    clearVersionView();
    if (!m_client || capturedDocument.isEmpty() || capturedRoom.isEmpty()) {
        setVersionError(QStringLiteral("unavailable"));
        return false;
    }
    const DocumentVersionEntry *entry = m_versions->entryFor(eventId);
    if (!entry) {
        setVersionError(QStringLiteral("unknown_version"));
        return false;
    }
    const QString label = entry->label;
    const QString sender = entry->sender;
    const qint64 timestampMs = entry->timestampMs;
    QString text;
    QString category;
    const bool ok = m_client->documentVersionText(
        capturedRoom, capturedDocument, eventId, &text, &category);
    if (selection != m_versionSelection || capturedAccount != m_accountId
        || capturedRoom != m_roomId || capturedDocument != m_documentId
        || capturedGeneration != m_viewGeneration)
        return false;
    if (!ok) {
        setVersionError(category.isEmpty() ? QStringLiteral("unavailable") : category);
        return false;
    }
    if (text.toUtf8().size() > kMaxTextUtf8Bytes || hasUnpairedSurrogate(text)) {
        setVersionError(QStringLiteral("unknown_head"));
        return false;
    }
    m_versionText = text;
    m_versionId = eventId;
    m_versionLabel = label;
    m_versionSender = sender;
    m_versionTimestampMs = timestampMs;
    m_versionError.clear();
    Q_EMIT versionChanged();
    return true;
}

void DocumentController::closeVersionView()
{
    ++m_versionSelection;
    clearVersionView();
    setVersionError(QString());
}

void DocumentController::refreshVersions()
{
    if (!m_client || m_roomId.isEmpty() || m_documentId.isEmpty())
        return;
    QVariantList snapshot;
    if (!m_client->namedDocumentVersions(m_roomId, m_documentId, &snapshot))
        return;
    QStringList snapshotIds;
    for (const QVariant &value : snapshot) {
        const QVariantMap map = value.toMap();
        DocumentVersionEntry entry;
        entry.eventId = map.value(QStringLiteral("event_id")).toString();
        entry.label = map.value(QStringLiteral("label")).toString();
        entry.sender = map.value(QStringLiteral("sender")).toString();
        const QVariant ts = map.value(QStringLiteral("origin_server_ts_ms"));
        entry.timestampMs = ts.isValid() ? ts.toLongLong() : -1;
        entry.heads = map.value(QStringLiteral("heads")).toStringList();
        const int chars = scalarCount(entry.label);
        if (entry.eventId.isEmpty() || entry.sender.isEmpty() || chars == 0
            || chars > 80 || !dedupHeads(&entry.heads))
            continue;
        snapshotIds.append(entry.eventId);
        const QString eventId = entry.eventId;
        const QString label = entry.label;
        const QString sender = entry.sender;
        const qint64 timestampMs = entry.timestampMs;
        m_versions->upsertVersion(entry);
        if (!m_versionId.isEmpty() && eventId == m_versionId
            && (label != m_versionLabel || sender != m_versionSender
                || timestampMs != m_versionTimestampMs)) {
            m_versionLabel = label;
            m_versionSender = sender;
            m_versionTimestampMs = timestampMs;
            Q_EMIT versionChanged();
        }
    }
    QStringList knownIds;
    for (int row = 0; row < m_versions->rowCount(); ++row)
        knownIds.append(m_versions->entryAt(row)->eventId);
    for (const QString &id : std::as_const(knownIds)) {
        if (!snapshotIds.contains(id))
            m_versions->removeVersion(id);
    }
    if (!m_versionId.isEmpty() && !m_versions->entryFor(m_versionId)) {
        clearVersionView();
        setVersionError(QStringLiteral("unknown_version"));
    }
}

bool DocumentController::prepareRestore(const QString &versionEventId)
{
    clearRestorePreview();
    const QString capturedAccount = m_accountId;
    const QString capturedRoom = m_roomId;
    const QString capturedDocument = m_documentId;
    const quint64 capturedGeneration = m_viewGeneration;
    if (!m_client || !m_client->supportsProductEvents() || capturedDocument.isEmpty()
        || capturedRoom.isEmpty() || !canEdit()) {
        setRestoreError(QStringLiteral("unavailable"));
        return false;
    }
    if (m_heads.isEmpty()) {
        setRestoreError(QStringLiteral("no_heads"));
        return false;
    }
    const DocumentVersionEntry *entry = m_versions->entryFor(versionEventId);
    if (!entry) {
        setRestoreError(QStringLiteral("unknown_version"));
        return false;
    }
    const QString label = entry->label;
    QString text;
    QString category;
    const bool ok = m_client->documentVersionText(
        capturedRoom, capturedDocument, versionEventId, &text, &category);
    if (capturedAccount != m_accountId || capturedRoom != m_roomId
        || capturedDocument != m_documentId
        || capturedGeneration != m_viewGeneration)
        return false;
    if (!ok) {
        setRestoreError(category.isEmpty() ? QStringLiteral("unavailable") : category);
        return false;
    }
    if (text.toUtf8().size() > kMaxTextUtf8Bytes || hasUnpairedSurrogate(text)) {
        setRestoreError(QStringLiteral("unknown_head"));
        return false;
    }
    m_hasRestorePreview = true;
    m_restoreVersionId = versionEventId;
    m_restoreVersionLabel = label;
    m_restoreCurrentText = m_text;
    m_restoreVersionText = text;
    m_restoreExpectedHeads = m_heads;
    m_restoreStale = false;
    m_restoreGeneration = capturedGeneration;
    m_restoreError.clear();
    Q_EMIT restoreChanged();
    return true;
}

bool DocumentController::confirmRestore(const QString &checkpointLabel)
{
    if (!m_hasRestorePreview) {
        setRestoreError(QStringLiteral("no_preview"));
        return false;
    }
    if (!m_client || !m_client->supportsProductEvents() || m_documentId.isEmpty()
        || m_rootOp != 0 || m_viewGeneration != m_restoreGeneration || !canEdit()) {
        setRestoreError(QStringLiteral("unavailable"));
        return false;
    }
    const QString trimmedLabel = checkpointLabel.trimmed();
    if (!trimmedLabel.isEmpty()) {
        const int chars = scalarCount(trimmedLabel);
        if (chars == 0 || chars > 80) {
            setRestoreError(QStringLiteral("invalid_label"));
            return false;
        }
    }
    flushBuffered();
    if (!headsEqual(m_heads, m_restoreExpectedHeads)) {
        m_restoreCurrentText = m_text;
        m_restoreExpectedHeads = m_heads;
        m_restoreStale = true;
        setRestoreError(QStringLiteral("stale_heads"));
        return false;
    }
    const QString target = m_restoreVersionText;
    const QString versionId = m_restoreVersionId;
    const QString versionLabel = m_restoreVersionLabel;
    const QString currentText = m_restoreCurrentText;
    const QStringList expectedHeads = m_restoreExpectedHeads;
    const quint64 generation = m_restoreGeneration;
    if (m_text == target) {
        if (!trimmedLabel.isEmpty() && !saveVersion(trimmedLabel)) {
            setRestoreError(m_versionError.isEmpty()
                                ? QStringLiteral("unavailable")
                                : m_versionError);
            return false;
        }
        clearRestorePreview();
        return true;
    }
    clearRestorePreview();
    if (!trimmedLabel.isEmpty()) {
        m_pendingRestoreCheckpoint = trimmedLabel;
        m_pendingRestoreText = target;
        m_pendingRestoreHeads = expectedHeads;
    }
    int start = 0;
    int deleteCount = 0;
    QString inserted;
    if (!spanBetween(m_text, target, &start, &deleteCount, &inserted)
        || !applyLocalEdit(start, deleteCount, inserted)) {
        m_pendingRestoreCheckpoint.clear();
        m_pendingRestoreText.clear();
        m_pendingRestoreHeads.clear();
        m_hasRestorePreview = true;
        m_restoreVersionId = versionId;
        m_restoreVersionLabel = versionLabel;
        m_restoreCurrentText = currentText;
        m_restoreVersionText = target;
        m_restoreExpectedHeads = expectedHeads;
        m_restoreGeneration = generation;
        Q_EMIT restoreChanged();
        setRestoreError(QStringLiteral("invalid_edit"));
        return false;
    }
    return true;
}

void DocumentController::cancelRestore()
{
    clearRestorePreview();
}

void DocumentController::clearRestorePreview()
{
    const bool hadPreview = m_hasRestorePreview || !m_restoreVersionId.isEmpty()
        || !m_restoreVersionText.isEmpty() || m_restoreStale
        || !m_restoreError.isEmpty();
    m_hasRestorePreview = false;
    m_restoreVersionId.clear();
    m_restoreVersionLabel.clear();
    m_restoreCurrentText.clear();
    m_restoreVersionText.clear();
    m_restoreExpectedHeads.clear();
    m_restoreStale = false;
    m_restoreError.clear();
    m_restoreGeneration = 0;
    if (hadPreview)
        Q_EMIT restoreChanged();
}

void DocumentController::setRestoreError(const QString &error)
{
    if (error == m_restoreError)
        return;
    m_restoreError = error;
    Q_EMIT restoreChanged();
}

bool DocumentController::headsEqual(const QStringList &left, const QStringList &right)
{
    if (left.size() != right.size())
        return false;
    QStringList sortedLeft = left;
    QStringList sortedRight = right;
    sortedLeft.sort();
    sortedRight.sort();
    return sortedLeft == sortedRight;
}

bool DocumentController::spanBetween(const QString &before, const QString &after,
                                     int *start, int *deleteCount, QString *inserted)
{
    const int oldLength = int(before.size());
    const int newLength = int(after.size());
    const int common = qMin(oldLength, newLength);
    int prefix = 0;
    while (prefix < common && before.at(prefix) == after.at(prefix))
        ++prefix;
    int suffix = 0;
    while (suffix < common - prefix
           && before.at(oldLength - 1 - suffix) == after.at(newLength - 1 - suffix))
        ++suffix;
    if (prefix > 0 && prefix < common && before.at(prefix - 1).isHighSurrogate()
        && before.at(prefix).isLowSurrogate()) {
        --prefix;
        if (suffix > 0)
            --suffix;
    }
    if (suffix > 0 && oldLength - suffix > 0
        && before.at(oldLength - suffix - 1).isHighSurrogate()
        && before.at(oldLength - suffix).isLowSurrogate())
        --suffix;
    if (suffix > 0 && newLength - suffix > 0
        && after.at(newLength - suffix - 1).isHighSurrogate()
        && after.at(newLength - suffix).isLowSurrogate())
        --suffix;
    *start = prefix;
    *deleteCount = oldLength - prefix - suffix;
    *inserted = after.mid(prefix, newLength - prefix - suffix);
    return true;
}

bool DocumentController::handleVersionEvent(const QString &roomId,
                                            const QString &documentId,
                                            const QString &eventId,
                                            const QString &senderId,
                                            const QVariantMap &content,
                                            quint64 viewGeneration)
{
    if (m_documentId.isEmpty() || m_rootOp != 0)
        return false;
    if (!roomId.isEmpty() && roomId != m_roomId)
        return false;
    if (!documentId.isEmpty() && documentId != m_documentId)
        return false;
    if (m_viewGeneration != 0 && viewGeneration != 0
        && viewGeneration != m_viewGeneration)
        return false;
    if (eventId.isEmpty() || senderId.isEmpty())
        return false;
    DocumentVersionEntry entry;
    entry.eventId = eventId;
    entry.label = content.value(QStringLiteral("label")).toString();
    entry.sender = senderId;
    entry.heads = content.value(QStringLiteral("heads")).toStringList();
    const int chars = scalarCount(entry.label);
    if (chars == 0 || chars > 80 || !dedupHeads(&entry.heads))
        return false;
    // Refresh first so an authoritative snapshot cannot drop the entry this
    // event is admitting before the backend has admitted it.
    refreshVersions();
    return m_versions->addVersion(entry);
}

void DocumentController::clearVersionView()
{
    if (m_versionText.isEmpty() && m_versionId.isEmpty()
        && m_versionLabel.isEmpty() && m_versionSender.isEmpty()
        && m_versionTimestampMs < 0)
        return;
    m_versionText.clear();
    m_versionId.clear();
    m_versionLabel.clear();
    m_versionSender.clear();
    m_versionTimestampMs = -1;
    Q_EMIT versionChanged();
}

void DocumentController::setVersionError(const QString &error)
{
    if (error == m_versionError)
        return;
    m_versionError = error;
    Q_EMIT versionChanged();
}

int DocumentController::scalarCount(const QString &text)
{
    int count = 0;
    for (int i = 0; i < text.size(); ++i) {
        if (text.at(i).isHighSurrogate() && i + 1 < text.size()
            && text.at(i + 1).isLowSurrogate())
            ++i;
        ++count;
    }
    return count;
}

bool DocumentController::validHeads(const QStringList &heads)
{
    if (heads.isEmpty() || heads.size() > kMaxHeads)
        return false;
    for (const QString &head : std::as_const(heads)) {
        if (head.size() != 64)
            return false;
        for (const QChar ch : head) {
            if (!(ch.isDigit() || (ch >= QLatin1Char('a') && ch <= QLatin1Char('f'))))
                return false;
        }
    }
    return true;
}

bool DocumentController::dedupHeads(QStringList *heads)
{
    if (!validHeads(*heads))
        return false;
    QStringList unique;
    for (const QString &head : std::as_const(*heads)) {
        if (!unique.contains(head))
            unique.append(head);
    }
    *heads = unique;
    return true;
}

void DocumentController::close()
{
    flushBuffered();
    clearScope();
}

void DocumentController::handleRoomLeft()
{
    retireScope(QStringLiteral("left_room"));
}

void DocumentController::handleAccountRetired()
{
    retireScope(QStringLiteral("account_retired"));
}

void DocumentController::clearScope()
{
    m_idleTimer.stop();
    m_maxTimer.stop();
    unsubscribeCaptured();
    m_rootOp = 0;
    m_batches.clear();
    m_buffer.clear();
    m_bufferFailed = false;
    m_nextSeq = 0;
    m_accountId.clear();
    m_roomId.clear();
    m_docUuid.clear();
    m_actorNonce.clear();
    m_documentId.clear();
    m_text.clear();
    m_selectionStart = m_selectionEnd = 0;
    m_heads.clear();
    m_pendingSpans = 0;
    m_applyingRemote = false;
    m_status = QStringLiteral("unavailable");
    m_error.clear();
    ++m_versionSelection;
    clearVersionView();
    m_versionError.clear();
    m_pendingRestoreCheckpoint.clear();
    m_pendingRestoreText.clear();
    m_pendingRestoreHeads.clear();
    clearRestorePreview();
    if (m_versions)
        m_versions->clear();
    Q_EMIT versionChanged();
    Q_EMIT scopeChanged();
    Q_EMIT textChanged();
    Q_EMIT changed();
}

void DocumentController::retireScope(const QString &error)
{
    if (m_documentId.isEmpty() && m_rootOp == 0 && m_text.isEmpty()) {
        setStatus(QStringLiteral("unavailable"), error);
        return;
    }
    clearScope();
    m_error = error;
    Q_EMIT changed();
}

bool DocumentController::subscribeToCaptured()
{
    // The bridge holds one product view, so opening a document replaces any playback subscription (arbitration deferred to pj-doc-11).
    m_viewGeneration = 0;
    if (!m_client || m_roomId.isEmpty() || m_documentId.isEmpty())
        return false;
    m_viewGeneration =
        m_client->subscribeProductEvents(m_roomId, m_documentId, QString());
    return m_viewGeneration != 0;
}

void DocumentController::unsubscribeCaptured()
{
    if (m_client && m_viewGeneration != 0)
        m_client->unsubscribeProductEvents(m_viewGeneration);
    m_viewGeneration = 0;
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

bool DocumentController::isUtf16Boundary(const QString &text, int pos)
{
    if (pos < 0 || pos > text.size())
        return false;
    if (pos == 0 || pos == text.size())
        return true;
    return !(text.at(pos - 1).isHighSurrogate() && text.at(pos).isLowSurrogate());
}

int DocumentController::snapToBoundary(const QString &text, int pos)
{
    int snapped = qBound(0, pos, int(text.size()));
    while (snapped < text.size() && !isUtf16Boundary(text, snapped))
        ++snapped;
    return snapped;
}

bool DocumentController::hasUnpairedSurrogate(const QString &text)
{
    for (int i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate()) {
            if (i + 1 >= text.size() || !text.at(i + 1).isLowSurrogate())
                return true;
            ++i;
        } else if (ch.isLowSurrogate()) {
            return true;
        }
    }
    return false;
}

int DocumentController::mapPositionAcrossPatch(int pos, int oldLength,
                                               int prefix, int suffix,
                                               int newLength)
{
    if (pos <= prefix)
        return pos;
    if (pos >= oldLength - suffix)
        return pos + (newLength - oldLength);
    return prefix + (newLength - prefix - suffix);
}

void DocumentController::flushBuffered()
{
    m_idleTimer.stop();
    m_maxTimer.stop();
    if (m_buffer.isEmpty() || !m_client || m_documentId.isEmpty())
        return;
    QVector<QStringList> batches;
    if (!splitBatches(m_buffer, &batches)) {
        m_bufferFailed = true;
        setStatus(QStringLiteral("failed"), QStringLiteral("change_too_large"));
        return;
    }
    QStringList remaining;
    bool failed = false;
    for (int index = 0; index < batches.size(); ++index) {
        if (m_batches.size() >= kMaxInFlightBatches) {
            for (int rest = index; rest < batches.size(); ++rest)
                remaining += batches.at(rest);
            m_idleTimer.start(300);
            break;
        }
        const QStringList &batch = batches.at(index);
        const quint64 op = m_client->sendDocumentChanges(
            m_roomId, m_documentId, m_docUuid, m_actorNonce, batch,
            m_viewGeneration);
        if (op == 0) {
            failed = true;
            remaining += batch;
            continue;
        }
        m_batches.insert(op,
                         Batch{ BatchKind::Change, BatchState::Saving, batch,
                                false, ++m_nextSeq });
    }
    m_buffer = remaining;
    if (failed) {
        m_bufferFailed = true;
        setStatus(QStringLiteral("failed"), QStringLiteral("queue_write_failed"));
    } else {
        if (m_buffer.isEmpty())
            m_bufferFailed = false;
        else if (m_batches.size() >= kMaxInFlightBatches)
            m_idleTimer.start(300);
        updateStatus();
    }
}

void DocumentController::onProductEventFinished(
    quint64 opId, int kind, const QString &roomId, const QString &documentId,
    const QString &sessionId, quint64 viewGeneration, bool ok, bool shared,
    const QString &stage, const QString &eventId, const QString &category)
{
    Q_UNUSED(kind);
    Q_UNUSED(sessionId);
    Q_UNUSED(shared);
    if (!roomId.isEmpty() && roomId != m_roomId)
        return;
    if (m_viewGeneration != 0 && viewGeneration != m_viewGeneration)
        return;
    if (!documentId.isEmpty() && documentId != m_documentId
        && documentId != m_docUuid)
        return;
    auto it = m_batches.find(opId);
    if (it == m_batches.end())
        return;
    const QString expectedId =
        it->kind == BatchKind::Root ? m_docUuid : m_documentId;
    if (!documentId.isEmpty() && !expectedId.isEmpty()
        && documentId != expectedId)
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
        const BatchKind batchKind = it->kind;
        if (batchKind == BatchKind::Version) {
            m_versions->upsertVersion(
                DocumentVersionEntry{ eventId, it->label, m_accountId, -1, it->heads });
        }
        if (batchKind == BatchKind::Root) {
            m_documentId = eventId;
            m_rootOp = 0;
            subscribeToCaptured();
            Q_EMIT scopeChanged();
        }
        m_batches.erase(it);
        updateStatus();
        if (!m_buffer.isEmpty())
            flushBuffered();
        return;
    }
    if (stage == QLatin1String("queued")) {
        it->admitted = true;
        it->changes.clear();
        it->state = BatchState::SavedLocally;
        updateStatus();
        return;
    }
    if (stage == QLatin1String("saving") || stage == QLatin1String("retry")) {
        it->state = BatchState::Saving;
        updateStatus();
        return;
    }
    const bool preAdmission =
        it->kind == BatchKind::Change && !it->admitted
        && (stage == QLatin1String("refused")
            || (stage == QLatin1String("failed")
                && (category == QLatin1String("rejected")
                    || category == QLatin1String("queue_unavailable"))));
    if (preAdmission) {
        const QStringList restored = it->changes;
        m_batches.erase(it);
        m_buffer = restored + m_buffer;
        m_bufferFailed = true;
        setStatus(QStringLiteral("failed"),
                  category.isEmpty() ? stage : category);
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
    if (!m_buffer.isEmpty()) {
        if (m_bufferFailed) {
            setStatus(QStringLiteral("failed"),
                      m_error.isEmpty() ? QStringLiteral("queue_write_failed")
                                        : m_error);
        } else {
            setStatus(QStringLiteral("saving"));
        }
        return;
    }
    const auto root = m_batches.find(m_rootOp);
    if (m_rootOp != 0 && root != m_batches.end()
        && root->state != BatchState::Shared) {
        setStatus(QStringLiteral("creating"));
    } else if (anySaving || m_pendingSpans > 0) {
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
