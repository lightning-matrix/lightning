#include "app/ModerationController.h"

#include "app/ReportComposer.h"
#include "matrix/MatrixClient.h"

#include <QCoreApplication>
#include <QUrl>

#include <utility>

namespace {

constexpr int kMaxEvidence = 5;
constexpr int kMaxNoteLength = 1000;

QString categoryLabelFor(const QString &category)
{
    if (category == QLatin1String("spam"))
        return QCoreApplication::translate("ModerationController", "Spam");
    if (category == QLatin1String("harassment"))
        return QCoreApplication::translate("ModerationController",
                                           "Harassment");
    if (category == QLatin1String("illegal"))
        return QCoreApplication::translate("ModerationController",
                                           "Illegal content");
    if (category == QLatin1String("impersonation"))
        return QCoreApplication::translate("ModerationController",
                                           "Impersonation");
    return QCoreApplication::translate("ModerationController", "Other");
}

bool validCategory(const QString &category)
{
    return category == QLatin1String("spam")
        || category == QLatin1String("harassment")
        || category == QLatin1String("illegal")
        || category == QLatin1String("impersonation")
        || category == QLatin1String("other");
}

QString kindLabelFor(const QString &kind)
{
    if (kind == QLatin1String("message"))
        return QCoreApplication::translate("ModerationController", "Message");
    if (kind == QLatin1String("room"))
        return QCoreApplication::translate("ModerationController", "Room");
    if (kind == QLatin1String("user"))
        return QCoreApplication::translate("ModerationController", "User");
    return {};
}

QString canonicalReason(QString reason)
{
    reason.replace(QChar(0), QChar::ReplacementCharacter);
    return reason;
}

}

ModerationController::ModerationController(QObject *parent)
    : QObject(parent)
{
}

void ModerationController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    onLoggedOut();
    if (m_client) {
        connect(m_client, &MatrixClient::ignoreUserFinished, this,
                &ModerationController::onIgnoreFinished);
        connect(m_client, &MatrixClient::ignoredUsersReceived, this,
                &ModerationController::onIgnoredUsersReceived);
        connect(m_client, &MatrixClient::ignoredUsersChanged, this,
                &ModerationController::onIgnoredUsersChanged);
        connect(m_client, &MatrixClient::reportMessageFinished, this,
                &ModerationController::onReportFinished);
        connect(m_client, &MatrixClient::reportRoomFinished, this,
                &ModerationController::onReportRoomFinished);
        connect(m_client, &MatrixClient::reportUserFinished, this,
                &ModerationController::onReportUserFinished);
        connect(m_client, &MatrixClient::reportSupportChanged, this,
                &ModerationController::stateChanged);
        connect(m_client, &MatrixClient::initialSyncDoneChanged, this,
                &ModerationController::onInitialSyncDoneChanged);
        connect(m_client, &MatrixClient::loggedOut, this,
                &ModerationController::onLoggedOut);
    }
    Q_EMIT stateChanged();
}

void ModerationController::setEvidenceSource(ReportEvidenceSource source)
{
    m_evidenceSource = std::move(source);
}

void ModerationController::setRoomEncryptedLookup(
    std::function<bool(const QString &roomId)> lookup)
{
    m_roomEncryptedLookup = std::move(lookup);
}

bool ModerationController::supported() const
{
    return m_client && m_client->supportsIgnoredUsers();
}

bool ModerationController::reportSupported() const
{
    return m_client && m_client->supportsEventReporting();
}

bool ModerationController::roomReportSupported() const
{
    return m_client && m_client->supportsRoomReporting();
}

bool ModerationController::userReportSupported() const
{
    return m_client && m_client->supportsUserReporting();
}

QStringList ModerationController::ignoredUsers() const
{
    return m_ignoredOrdered;
}

bool ModerationController::reportPromptActive() const
{
    return !m_draft.kind.isEmpty() && m_draft.state == QLatin1String("editing");
}

QVariantMap ModerationController::reportDraft() const
{
    if (m_draft.kind.isEmpty())
        return {};
    return draftMap();
}

void ModerationController::ignoreUser(const QString &userId)
{
    if (!supported() || m_ignoreOp != 0 || userId.isEmpty())
        return;
    const quint64 opId = m_client->setUserIgnored(userId, true);
    if (opId == 0) {
        Q_EMIT ignoreActionFinished(
            userId, true, false,
            describeCategory(QStringLiteral("network")));
        return;
    }
    m_ignoreOp = opId;
    Q_EMIT stateChanged();
}

void ModerationController::unignoreUser(const QString &userId)
{
    if (!supported() || m_ignoreOp != 0 || userId.isEmpty())
        return;
    const quint64 opId = m_client->setUserIgnored(userId, false);
    if (opId == 0) {
        Q_EMIT ignoreActionFinished(
            userId, false, false,
            describeCategory(QStringLiteral("network")));
        return;
    }
    m_ignoreOp = opId;
    Q_EMIT stateChanged();
}

void ModerationController::refreshIgnoredUsers()
{
    if (!supported() || m_listOp != 0)
        return;
    const quint64 opId = m_client->requestIgnoredUsers();
    if (opId != 0)
        m_listOp = opId;
}

void ModerationController::beginReport(const QString &roomId,
                                       const QString &eventId)
{
    beginMessageReport(roomId, eventId);
}

void ModerationController::beginMessageReport(const QString &roomId,
                                              const QString &eventId)
{
    if (!reportSupported() || roomId.isEmpty() || eventId.isEmpty()
        || m_reportOp != 0) {
        return;
    }
    Draft draft;
    draft.kind = QStringLiteral("message");
    draft.roomId = roomId;
    draft.eventId = eventId;
    draft.state = QStringLiteral("editing");
    const bool fromRoom = m_roomEncryptedLookup && m_roomEncryptedLookup(roomId);
    if (m_evidenceSource)
        draft.evidence = m_evidenceSource(roomId, eventId);
    if (draft.evidence.isEmpty()) {
        ReportEvidenceItem item;
        item.eventId = eventId;
        item.preview = eventId;
        item.encrypted = fromRoom;
        draft.evidence.append(item);
    }
    bool reportedFound = false;
    for (const ReportEvidenceItem &item : draft.evidence) {
        if (item.encrypted)
            draft.encrypted = true;
        if (item.eventId == eventId)
            reportedFound = true;
    }
    if (!reportedFound) {
        ReportEvidenceItem item;
        item.eventId = eventId;
        item.preview = eventId;
        item.encrypted = fromRoom;
        draft.evidence.prepend(item);
    }
    if (!draft.encrypted)
        draft.encrypted = fromRoom;
    draft.selectedIds = QStringList{eventId};
    beginDraft(std::move(draft));
}

void ModerationController::beginRoomReport(const QString &roomId)
{
    if (!m_client || !m_client->supportsRoomReporting() || roomId.isEmpty()
        || m_reportOp != 0) {
        return;
    }
    Draft draft;
    draft.kind = QStringLiteral("room");
    draft.roomId = roomId;
    draft.state = QStringLiteral("editing");
    beginDraft(std::move(draft));
}

void ModerationController::beginUserReport(const QString &userId,
                                           const QString &roomId)
{
    if (!m_client || !m_client->supportsUserReporting() || userId.isEmpty()
        || userId == m_client->currentUserId() || m_reportOp != 0) {
        return;
    }
    Draft draft;
    draft.kind = QStringLiteral("user");
    draft.userId = userId;
    draft.roomId = roomId;
    draft.state = QStringLiteral("editing");
    beginDraft(std::move(draft));
}

void ModerationController::setCategory(const QString &category)
{
    if (m_draft.kind.isEmpty() || !validCategory(category))
        return;
    if (m_draft.category == category)
        return;
    m_draft.category = category;
    m_draft.error.clear();
    markDraftEdited();
    refreshDraft();
}

void ModerationController::setEvidence(const QStringList &extraEventIds)
{
    if (m_draft.kind != QLatin1String("message"))
        return;
    const QString reported = m_draft.eventId;
    QStringList selected;
    if (!reported.isEmpty())
        selected.append(reported);
    for (const ReportEvidenceItem &item : m_draft.evidence) {
        if (item.eventId == reported || !item.includable)
            continue;
        if (selected.size() >= kMaxEvidence)
            break;
        if (extraEventIds.contains(item.eventId))
            selected.append(item.eventId);
    }
    if (selected == m_draft.selectedIds)
        return;
    m_draft.selectedIds = selected;
    markDraftEdited();
    refreshDraft();
}

void ModerationController::setIncludeText(bool on)
{
    if (m_draft.kind != QLatin1String("message") || m_draft.includeText == on)
        return;
    m_draft.includeText = on;
    markDraftEdited();
    refreshDraft();
}

void ModerationController::setNote(const QString &note)
{
    if (m_draft.kind.isEmpty())
        return;
    const QString capped = note.left(kMaxNoteLength);
    if (m_draft.note == capped)
        return;
    m_draft.note = capped;
    markDraftEdited();
    refreshDraft();
}

void ModerationController::submitReportDraft()
{
    if (m_draft.kind.isEmpty() || m_reportOp != 0 || !m_client)
        return;
    if (m_draft.state != QLatin1String("editing")
        && m_draft.state != QLatin1String("failed")) {
        return;
    }
    submitDraft();
}

void ModerationController::submitReport(const QString &reason)
{
    if (m_draft.kind.isEmpty())
        return;
    setNote(reason);
    submitReportDraft();
}

void ModerationController::cancelReport()
{
    if (m_draft.kind.isEmpty())
        return;
    clearDraft();
}

void ModerationController::beginDraft(Draft draft)
{
    m_draft = std::move(draft);
    Q_EMIT reportPromptChanged();
    Q_EMIT reportDraftChanged();
    Q_EMIT stateChanged();
}

void ModerationController::markDraftEdited()
{
    if (m_draft.state != QLatin1String("failed"))
        return;
    m_draft.state = QStringLiteral("editing");
    m_draft.submittedReason.clear();
    m_draft.error.clear();
    Q_EMIT reportPromptChanged();
}

void ModerationController::refreshDraft()
{
    Q_EMIT reportDraftChanged();
    if (m_draft.state == QLatin1String("editing"))
        Q_EMIT reportPromptChanged();
}

void ModerationController::clearDraft()
{
    m_draft = Draft();
    Q_EMIT reportPromptChanged();
    Q_EMIT reportDraftChanged();
    Q_EMIT stateChanged();
}

QList<ReportEvidenceItem> ModerationController::selectedEvidence() const
{
    QList<ReportEvidenceItem> selected;
    const QString reported = m_draft.eventId;
    const auto appendById = [&](const QString &id) {
        for (const ReportEvidenceItem &item : m_draft.evidence) {
            if (item.eventId == id) {
                selected.append(item);
                return;
            }
        }
    };
    if (!reported.isEmpty() && m_draft.selectedIds.contains(reported))
        appendById(reported);
    for (const ReportEvidenceItem &item : m_draft.evidence) {
        if (item.eventId == reported || !m_draft.selectedIds.contains(item.eventId))
            continue;
        selected.append(item);
    }
    return selected;
}

QString ModerationController::composeCurrentReason() const
{
    QList<report::Evidence> evidence;
    for (const ReportEvidenceItem &item : selectedEvidence()) {
        report::Evidence entry;
        entry.permalink = item.permalink;
        entry.text = item.includable ? item.text : QString();
        entry.reported = item.eventId == m_draft.eventId;
        evidence.append(entry);
    }
    return canonicalReason(report::composeReason(
        m_draft.category, m_draft.note, evidence, m_draft.includeText));
}

QString ModerationController::currentReason() const
{
    return m_draft.submittedReason.isEmpty() ? composeCurrentReason()
                                             : m_draft.submittedReason;
}

QString ModerationController::reportedEventId() const
{
    return m_draft.eventId;
}

QString ModerationController::recipientServer() const
{
    if (!m_client)
        return {};
    const QString own = m_client->currentUserId();
    const int colon = own.indexOf(QLatin1Char(':'), 1);
    if (colon > 1)
        return own.mid(colon + 1);
    return QUrl(m_client->homeserverUrl()).host();
}

QVariantMap ModerationController::draftMap() const
{
    QVariantMap map;
    map.insert(QStringLiteral("kind"), m_draft.kind);
    map.insert(QStringLiteral("roomId"), m_draft.roomId);
    map.insert(QStringLiteral("eventId"), m_draft.eventId);
    map.insert(QStringLiteral("userId"), m_draft.userId);
    map.insert(QStringLiteral("category"), m_draft.category);
    map.insert(QStringLiteral("categoryLabel"), categoryLabelFor(m_draft.category));
    map.insert(QStringLiteral("note"), m_draft.note);
    map.insert(QStringLiteral("includeText"), m_draft.includeText);
    map.insert(QStringLiteral("encrypted"), m_draft.encrypted);
    map.insert(QStringLiteral("state"), m_draft.state);
    map.insert(QStringLiteral("error"), m_draft.error);
    map.insert(QStringLiteral("recipient"), recipientServer());
    const QString reason = currentReason();
    map.insert(QStringLiteral("previewText"), reason);

    QVariantList request;
    const auto addRow = [&request](const QString &label, const QString &value) {
        request.append(QVariantMap{
            { QStringLiteral("label"), label },
            { QStringLiteral("value"), value },
        });
    };
    addRow(QCoreApplication::translate("ModerationController", "Recipient"),
           QCoreApplication::translate("ModerationController",
                                       "Administrators of %1")
               .arg(recipientServer()));
    addRow(QCoreApplication::translate("ModerationController", "Report type"),
           kindLabelFor(m_draft.kind));
    if (m_draft.kind != QLatin1String("user")) {
        addRow(QCoreApplication::translate("ModerationController", "Room ID"),
               m_draft.roomId);
        if (m_draft.kind == QLatin1String("message"))
            addRow(QCoreApplication::translate("ModerationController", "Event ID"),
                   m_draft.eventId);
    }
    if (m_draft.kind == QLatin1String("user"))
        addRow(QCoreApplication::translate("ModerationController", "User ID"),
               m_draft.userId);
    addRow(QCoreApplication::translate("ModerationController", "Reason"), reason);
    map.insert(QStringLiteral("request"), request);

    QString target;
    if (m_draft.kind == QLatin1String("room"))
        target = m_draft.roomId;
    else if (m_draft.kind == QLatin1String("user"))
        target = m_draft.userId;
    else {
        for (const ReportEvidenceItem &item : m_draft.evidence) {
            if (item.eventId != m_draft.eventId)
                continue;
            target = item.sender.isEmpty() ? item.preview : item.sender;
            break;
        }
    }
    map.insert(QStringLiteral("target"), target);

    QVariantList evidence;
    for (const ReportEvidenceItem &item : m_draft.evidence) {
        QVariantMap entry;
        entry.insert(QStringLiteral("eventId"), item.eventId);
        entry.insert(QStringLiteral("permalink"), item.permalink);
        entry.insert(QStringLiteral("sender"), item.sender);
        entry.insert(QStringLiteral("preview"),
                     item.preview.isEmpty() ? item.eventId : item.preview);
        entry.insert(QStringLiteral("includable"), item.includable);
        entry.insert(QStringLiteral("reason"), item.reason);
        entry.insert(QStringLiteral("included"),
                     item.eventId == m_draft.eventId
                         || m_draft.selectedIds.contains(item.eventId));
        evidence.append(entry);
    }
    map.insert(QStringLiteral("evidence"), evidence);

    return map;
}

void ModerationController::submitDraft()
{
    const QString reason = currentReason();
    m_draft.submittedReason = reason;
    quint64 opId = 0;
    if (m_draft.kind == QLatin1String("room"))
        opId = m_client->reportRoom(m_draft.roomId, reason);
    else if (m_draft.kind == QLatin1String("user"))
        opId = m_client->reportUser(m_draft.userId, reason);
    else if (!m_draft.roomId.isEmpty() && !m_draft.eventId.isEmpty())
        opId = m_client->reportMessage(m_draft.roomId, m_draft.eventId, reason);

    if (opId == 0) {
        m_draft.state = QStringLiteral("failed");
        m_draft.error = describeCategory(QStringLiteral("network"));
        Q_EMIT reportFinished(false, m_draft.error);
        Q_EMIT reportDraftChanged();
        Q_EMIT reportPromptChanged();
        Q_EMIT stateChanged();
        return;
    }
    m_reportOp = opId;
    m_draft.state = QStringLiteral("sending");
    m_draft.error.clear();
    Q_EMIT reportDraftChanged();
    Q_EMIT reportPromptChanged();
    Q_EMIT stateChanged();
}

void ModerationController::finishDraft(bool ok, const QString &category)
{
    m_draft.error.clear();
    QString message;
    if (ok) {
        m_draft.state = QStringLiteral("sent");
        const QString server = recipientServer();
        message = server.isEmpty()
            ? QCoreApplication::translate(
                  "ModerationController",
                  "Report sent to the administrators of your homeserver.")
            : QCoreApplication::translate(
                  "ModerationController",
                  "Report sent to the administrators of %1.").arg(server);
    } else {
        m_draft.state = QStringLiteral("failed");
        if (category == QLatin1String("unsupported"))
            m_draft.error = describeUnsupported(m_draft.kind);
        else
            m_draft.error = describeCategory(category);
        if (category == QLatin1String("network")) {
            m_draft.error += QLatin1Char(' ')
                + QCoreApplication::translate(
                    "ModerationController",
                    "The server may still have received it.");
        }
        message = m_draft.error;
    }
    Q_EMIT reportFinished(ok, message);
    Q_EMIT reportDraftChanged();
    Q_EMIT reportPromptChanged();
    Q_EMIT stateChanged();
}

void ModerationController::onIgnoreFinished(quint64 opId,
                                            const QString &userId,
                                            bool ignored, bool ok,
                                            const QString &category)
{
    if (opId == 0 || opId != m_ignoreOp)
        return;
    m_ignoreOp = 0;
    if (ok) {
        if (ignored) {
            if (!m_ignored.contains(userId)) {
                m_ignored.insert(userId);
                m_ignoredOrdered.append(userId);
            }
        } else {
            m_ignored.remove(userId);
            m_ignoredOrdered.removeAll(userId);
        }
        ++m_revision;
        Q_EMIT ignoreActionFinished(
            userId, ignored, true,
            ignored ? QCoreApplication::translate(
                          "ModerationController",
                          "%1 is now ignored. You will no longer see "
                          "their messages.")
                          .arg(userId)
                    : QCoreApplication::translate(
                          "ModerationController",
                          "%1 is no longer ignored. New messages will "
                          "appear again.")
                          .arg(userId));
    } else {
        Q_EMIT ignoreActionFinished(userId, ignored, false,
                                    describeCategory(category));
    }
    Q_EMIT reportDraftChanged();
    Q_EMIT stateChanged();
}

void ModerationController::onIgnoredUsersReceived(quint64 opId, bool ok,
                                                  const QStringList &users)
{
    if (opId == 0 || opId != m_listOp)
        return;
    m_listOp = 0;
    if (!ok)
        return;
    applyIgnoredList(users);
}

void ModerationController::onIgnoredUsersChanged(const QStringList &users)
{
    // The sync push is authoritative for local AND remote changes.
    applyIgnoredList(users);
}

void ModerationController::onReportFinished(quint64 opId, const QString &,
                                            const QString &, bool ok,
                                            const QString &category)
{
    if (opId == 0 || opId != m_reportOp)
        return;
    m_reportOp = 0;
    finishDraft(ok, category);
}

void ModerationController::onReportRoomFinished(quint64 opId, const QString &,
                                                bool ok, const QString &category)
{
    if (opId == 0 || opId != m_reportOp)
        return;
    m_reportOp = 0;
    finishDraft(ok, category);
}

void ModerationController::onReportUserFinished(quint64 opId, const QString &,
                                                bool ok, const QString &category)
{
    if (opId == 0 || opId != m_reportOp)
        return;
    m_reportOp = 0;
    finishDraft(ok, category);
}

void ModerationController::onInitialSyncDoneChanged()
{
    if (m_client && m_client->initialSyncDone() && !m_initialListLoaded) {
        m_initialListLoaded = true;
        refreshIgnoredUsers();
        m_client->probeReportSupport();
    }
}

void ModerationController::onLoggedOut()
{
    m_ignored.clear();
    m_ignoredOrdered.clear();
    m_ignoreOp = 0;
    m_listOp = 0;
    m_reportOp = 0;
    m_initialListLoaded = false;
    ++m_revision;
    m_draft = Draft();
    Q_EMIT reportPromptChanged();
    Q_EMIT reportDraftChanged();
    Q_EMIT stateChanged();
}

void ModerationController::applyIgnoredList(const QStringList &users)
{
    QSet<QString> next(users.cbegin(), users.cend());
    if (next == m_ignored)
        return;
    m_ignored = next;
    m_ignoredOrdered = users;
    ++m_revision;
    Q_EMIT reportDraftChanged();
    Q_EMIT stateChanged();
}

QString ModerationController::describeCategory(const QString &category)
{
    if (category == QLatin1String("forbidden")) {
        return QCoreApplication::translate(
            "ModerationController", "The server refused this action.");
    }
    if (category == QLatin1String("not_found")) {
        return QCoreApplication::translate(
            "ModerationController",
            "That message no longer exists on the server.");
    }
    if (category == QLatin1String("rate_limited")) {
        return QCoreApplication::translate(
            "ModerationController",
            "The server is rate limiting this action. Try again shortly.");
    }
    if (category == QLatin1String("unsupported")) {
        return QCoreApplication::translate(
            "ModerationController",
            "This server does not support this kind of report.");
    }
    return QCoreApplication::translate(
        "ModerationController", "Could not reach the server. Try again.");
}

QString ModerationController::describeUnsupported(const QString &kind)
{
    if (kind == QLatin1String("room")) {
        return QCoreApplication::translate(
            "ModerationController",
            "This server does not accept room reports. You can still report "
            "a message in the room instead.");
    }
    if (kind == QLatin1String("user")) {
        return QCoreApplication::translate(
            "ModerationController",
            "This server does not accept user reports. You can still report "
            "a message from them instead.");
    }
    return describeCategory(QStringLiteral("unsupported"));
}
