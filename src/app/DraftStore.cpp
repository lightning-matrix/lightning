#include "app/DraftStore.h"

#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"

#include <QDateTime>
#include <QSet>
#include <QUuid>

#include <utility>

#include <algorithm>

namespace {
const QString kHistorySeparator(QChar(0x1f));
constexpr int kShelfPreviewChars = 160;
}

DraftStore::DraftStore(QObject *parent)
    : QObject(parent)
{
}

void DraftStore::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    saveFailed();
    m_client = client;
    m_memory.clear();
    m_history.clear();
    m_knownThreadKeys.clear();
    m_sent.clear();
    Q_EMIT changed();
    if (m_client) {
        connect(m_client, &MatrixClient::textSendFailed, this,
                &DraftStore::sendFailed);
        connect(m_client, &MatrixClient::textSendSettled, this,
                [this](quint64 sendId) {
                    m_sent.removeIf([sendId](const Sent &sent) {
                        return sent.id == sendId;
                    });
                });
        connect(m_client, &MatrixClient::loggedOut, this, [this] {
            saveFailed();
            m_sent.clear();
            m_memory.clear();
            m_history.clear();
            Q_EMIT changed();
        });
        connect(m_client, &MatrixClient::roomsChanged, this,
                &DraftStore::reconcileEncryption);
        connect(m_client, &MatrixClient::threadListUpdated, this,
                [this](const QString &roomId, const QVariantList &threads,
                       bool, bool) {
                    const qsizetype previousCount = m_knownThreadKeys.size();
                    for (const QVariant &thread : threads) {
                        const QString root = thread.toMap()
                            .value(QStringLiteral("rootEventId")).toString();
                        if (!root.isEmpty())
                            m_knownThreadKeys.insert(
                                MatrixClient::threadTimelineId(roomId, root));
                    }
                    if (m_knownThreadKeys.size() != previousCount) {
                        reconcileEncryption();
                        Q_EMIT changed();
                    }
                });
    }
    reconcileEncryption();
}

bool DraftStore::draftIsEmpty(const QVariantMap &draft)
{
    return draft.value(QStringLiteral("text")).toString().isEmpty()
        && draft.value(QStringLiteral("replyToEventId")).toString().isEmpty();
}

bool DraftStore::roomKnownEncrypted(const QString &realRoomId) const
{
    if (!m_client || realRoomId.isEmpty())
        return false;
    const RoomInfo info = m_client->roomInfo(realRoomId);
    return !info.id.isEmpty() && info.encryptionKnown && info.encrypted;
}

bool DraftStore::persistAllowed(const QString &realRoomId) const
{
    if (!m_client || !m_settings || realRoomId.isEmpty())
        return false;
    if (m_settings->activeAccountUserId().isEmpty())
        return false;
    const RoomInfo info = m_client->roomInfo(realRoomId);
    if (info.id.isEmpty())
        return false;
    // Persist only on an affirmative "not encrypted": a just-joined room reads
    // encrypted=false before its encryption state has synced.
    return info.encryptionKnown && !info.encrypted;
}

QVariantMap DraftStore::contentOf(const QVariantMap &draft)
{
    QVariantMap content = draft;
    content.remove(QStringLiteral("updatedAt"));
    content.remove(QStringLiteral("draftKey"));
    content.remove(QStringLiteral("roomId"));
    return content;
}

QVariantMap DraftStore::versionOf(const QVariantMap &content, qint64 updatedAt)
{
    QVariantMap version = contentOf(content);
    version.insert(QStringLiteral("updatedAt"), updatedAt);
    version.insert(QStringLiteral("revisionId"),
                   QUuid::createUuid().toString(QUuid::WithoutBraces));
    return version;
}

QString DraftStore::historyKey(const QString &draftKey)
{
    return draftKey + kHistorySeparator + QStringLiteral("history");
}

QString DraftStore::roomIdForKey(const QString &draftKey,
                                 const QVariantMap &stored)
{
    const QString storedRoom = stored.value(QStringLiteral("roomId")).toString();
    if (!storedRoom.isEmpty())
        return storedRoom;
    if (MatrixClient::isThreadTimelineId(draftKey))
        return MatrixClient::threadTimelineRoomId(draftKey);
    return draftKey;
}

QString DraftStore::threadRootForKey(const QString &draftKey)
{
    return MatrixClient::isThreadTimelineId(draftKey)
        ? MatrixClient::threadTimelineRootId(draftKey) : QString();
}

QString DraftStore::keyForHash(const QString &hash) const
{
    if (!m_client)
        return {};
    for (const RoomInfo &room : m_client->rooms())
        if (SettingsManager::draftKeyHash(room.id) == hash)
            return room.id;
    for (const QString &key : m_knownThreadKeys)
        if (SettingsManager::draftKeyHash(key) == hash)
            return key;
    return {};
}

void DraftStore::purgeKey(const QString &draftKey)
{
    m_memory.remove(draftKey);
    m_history.remove(draftKey);
    if (m_settings) {
        m_settings->setRoomDraft(draftKey, {});
        m_settings->setRoomDraft(historyKey(draftKey), {});
    }
}

QVariantMap DraftStore::loadRaw(const QString &draftKey) const
{
    const auto it = m_memory.constFind(draftKey);
    if (it != m_memory.constEnd())
        return it.value();
    return m_settings ? m_settings->roomDraft(draftKey) : QVariantMap{};
}

QVariantList DraftStore::loadHistoryRaw(const QString &draftKey) const
{
    if (m_memory.contains(draftKey))
        return m_history.value(draftKey);
    const auto it = m_history.constFind(draftKey);
    if (it != m_history.constEnd())
        return it.value();
    if (!m_settings)
        return {};
    return m_settings->roomDraft(historyKey(draftKey))
        .value(QStringLiteral("versions"))
        .toList();
}

QVariantList DraftStore::loadHistory(const QString &draftKey)
{
    // A memory-only draft's revisions stay memory-only with it.
    if (m_memory.contains(draftKey))
        return m_history.value(draftKey);
    const auto it = m_history.constFind(draftKey);
    if (it != m_history.constEnd())
        return it.value();
    if (!m_settings)
        return {};
    const QVariantMap stored = m_settings->roomDraft(historyKey(draftKey));
    const QString storedRoom = roomIdForKey(draftKey, stored);
    if (roomKnownEncrypted(storedRoom)) {
        purgeKey(draftKey);
        return {};
    }
    return stored.value(QStringLiteral("versions")).toList();
}

void DraftStore::saveHistory(const QString &draftKey, const QString &realRoomId,
                             const QVariantList &history)
{
    if (history.isEmpty()) {
        m_history.remove(draftKey);
        if (m_settings)
            m_settings->setRoomDraft(historyKey(draftKey), {});
        return;
    }
    if (persistAllowed(realRoomId)) {
        m_history.remove(draftKey);
        m_settings->setRoomDraft(
            historyKey(draftKey),
            QVariantMap{ { QStringLiteral("versions"), history },
                         { QStringLiteral("draftKey"), draftKey },
                         { QStringLiteral("roomId"), realRoomId } });
    } else {
        m_history.insert(draftKey, history);
        if (m_settings)
            m_settings->setRoomDraft(historyKey(draftKey), {});
    }
}

void DraftStore::save(const QString &draftKey, const QString &realRoomId,
                      const QVariantMap &draft)
{
    saveInternal(draftKey, realRoomId, draft);
}

void DraftStore::saveOnLogout(const QString &draftKey,
                              const QString &realRoomId,
                              const QVariantMap &draft,
                              const QString &accountId, bool persistable,
                              const QVariantMap &later)
{
    if (draftKey.isEmpty() || accountId.isEmpty() || draftIsEmpty(draft))
        return;
    if (!m_settings || !persistable)
        return;
    if (m_settings->activeAccountUserId() != accountId)
        return;
    QVariantMap current = merged(
        draft, draftIsEmpty(later) ? m_settings->roomDraft(draftKey) : later);
    current.insert(QStringLiteral("updatedAt"),
                   QDateTime::currentMSecsSinceEpoch());
    current.insert(QStringLiteral("draftKey"), draftKey);
    if (!realRoomId.isEmpty())
        current.insert(QStringLiteral("roomId"), realRoomId);
    m_settings->setRoomDraft(draftKey, current);
    Q_EMIT changed();
}

QVariantMap DraftStore::merged(const QVariantMap &first,
                               const QVariantMap &later)
{
    const QVariantMap above = contentOf(first);
    const QVariantMap below = contentOf(later);
    if (draftIsEmpty(below) || above == below)
        return above;
    if (draftIsEmpty(above))
        return below;
    const QString upper = above.value(QStringLiteral("text")).toString();
    const QString lower = below.value(QStringLiteral("text")).toString();
    const QString text = upper.isEmpty() || lower.isEmpty()
        ? upper + lower : upper + QStringLiteral("\n\n") + lower;
    QVariantList mentions = above.value(QStringLiteral("mentions")).toList();
    const int shift = static_cast<int>(text.size() - lower.size());
    for (const QVariant &value : below.value(QStringLiteral("mentions")).toList()) {
        QVariantMap ref = value.toMap();
        ref.insert(QStringLiteral("start"),
                   ref.value(QStringLiteral("start")).toInt() + shift);
        mentions.append(ref);
    }
    const auto threadOfReply = [](const QVariantMap &draft) {
        return draft.value(QStringLiteral("replyThreadRootId")).toString();
    };
    // Text of a reply in a thread must not follow a later reply elsewhere.
    const bool keepReply = !threadOfReply(above).isEmpty()
        && threadOfReply(above) != threadOfReply(below);
    QVariantMap out = keepReply
            || below.value(QStringLiteral("replyToEventId")).toString().isEmpty()
        ? above : below;
    out.insert(QStringLiteral("text"), text);
    // Text written for a thread must not end up in the room: a thread wins.
    const QString targetKey = QStringLiteral("threadTargetRootId");
    const QString target = above.value(targetKey).toString().isEmpty()
        ? below.value(targetKey).toString() : above.value(targetKey).toString();
    if (!target.isEmpty()) {
        out.insert(targetKey, target);
        const QString reply = out.value(QStringLiteral("replyToEventId")).toString();
        if (!reply.isEmpty() && reply != target
            && out.value(QStringLiteral("replyThreadRootId")).toString() != target) {
            for (const char *key : { "replyToEventId", "replyToSender", "replyToPreview",
                                     "replyToMediaKey", "replyThreadRootId" })
                out.remove(QLatin1String(key));
        }
    }
    if (mentions.isEmpty())
        out.remove(QStringLiteral("mentions"));
    else
        out.insert(QStringLiteral("mentions"), mentions);
    return out;
}

quint64 DraftStore::noteSent(const QString &draftKey, const QString &realRoomId,
                             const QVariantMap &draft)
{
    if (draftKey.isEmpty() || draftIsEmpty(draft))
        return 0;
    // Shared by every store: an answer may arrive after an account switch.
    static quint64 lastId = 0;
    Sent sent;
    sent.id = ++lastId;
    sent.draftKey = draftKey;
    sent.roomId = realRoomId;
    sent.draft = contentOf(draft);
    m_sent.append(sent);
    while (m_sent.size() > kMaxSent)
        m_sent.removeFirst();
    return sent.id;
}

void DraftStore::sendFailed(quint64 sendId)
{
    for (qsizetype i = 0; sendId != 0 && i < m_sent.size(); ++i) {
        if (m_sent.at(i).id != sendId)
            continue;
        Sent sent = m_sent.takeAt(i);
        sent.persistable = persistAllowed(sent.roomId);
        sent.accountId = m_settings ? m_settings->activeAccountUserId()
                                    : QString();
        m_failed.append(sent);
        // Later: a refusal can come from inside the send, before the editor
        // has cleared the text it just handed over.
        QMetaObject::invokeMethod(this, &DraftStore::returnFailed,
                                  Qt::QueuedConnection);
        return;
    }
}

void DraftStore::returnFailed()
{
    const QList<Sent> failed = std::exchange(m_failed, {});
    for (const Sent &sent : failed) {
        Q_EMIT aboutToReturnSend(sent.draftKey);
        save(sent.draftKey, sent.roomId, merged(sent.draft, load(sent.draftKey)));
        Q_EMIT sendReturned(sent.draftKey);
    }
}

// The session ends before the refused texts are back in their editors.
void DraftStore::saveFailed()
{
    const QList<Sent> failed = std::exchange(m_failed, {});
    for (const Sent &sent : failed)
        saveOnLogout(sent.draftKey, sent.roomId, sent.draft, sent.accountId,
                     sent.persistable);
}

bool DraftStore::hasUnsavedReturn() const
{
    return std::any_of(m_failed.cbegin(), m_failed.cend(),
                       [](const Sent &sent) { return !sent.persistable; });
}

void DraftStore::saveInternal(const QString &draftKey,
                              const QString &realRoomId,
                              const QVariantMap &draft)
{
    if (draftKey.isEmpty())
        return;
    if (!m_client || !m_client->isLoggedIn())
        return;
    if (draftIsEmpty(draft)) {
        clear(draftKey);
        return;
    }
    const bool persist = persistAllowed(realRoomId);
    const bool wasMemory = m_memory.contains(draftKey);
    const QVariantMap old = loadRaw(draftKey);
    QVariantList history = loadHistoryRaw(draftKey);
    if (!persist && !wasMemory)
        history.clear();
    const QVariantMap content = contentOf(draft);
    if (!old.isEmpty() && contentOf(old) != content) {
        history.prepend(versionOf(old, old.value(QStringLiteral("updatedAt"))
                                         .toLongLong()));
        while (history.size() > kMaxVersions)
            history.removeLast();
    }
    QVariantMap current = content;
    current.insert(QStringLiteral("updatedAt"),
                   QDateTime::currentMSecsSinceEpoch());
    current.insert(QStringLiteral("draftKey"), draftKey);
    if (!realRoomId.isEmpty())
        current.insert(QStringLiteral("roomId"), realRoomId);
    if (persist) {
        m_memory.remove(draftKey);
        m_settings->setRoomDraft(draftKey, current);
    } else {
        m_memory.insert(draftKey, current);
        if (m_settings)
            m_settings->setRoomDraft(draftKey, {});
    }
    saveHistory(draftKey, realRoomId, history);
    Q_EMIT changed();
}

QVariantMap DraftStore::load(const QString &draftKey)
{
    if (draftKey.isEmpty())
        return {};
    const auto it = m_memory.constFind(draftKey);
    if (it != m_memory.constEnd())
        return it.value();
    if (!m_settings)
        return {};
    QVariantMap stored = m_settings->roomDraft(draftKey);
    if (stored.isEmpty())
        return {};
    const QString storedRoom = roomIdForKey(draftKey, stored);
    if (roomKnownEncrypted(storedRoom)) {
        purgeKey(draftKey);
        return {};
    }
    if (!stored.contains(QStringLiteral("draftKey"))
        || stored.value(QStringLiteral("roomId")).toString() != storedRoom) {
        stored.insert(QStringLiteral("draftKey"), draftKey);
        if (!storedRoom.isEmpty())
            stored.insert(QStringLiteral("roomId"), storedRoom);
        if (persistAllowed(storedRoom))
            m_settings->setRoomDraft(draftKey, stored);
    }
    return stored;
}

void DraftStore::clear(const QString &draftKey)
{
    if (draftKey.isEmpty())
        return;
    m_memory.remove(draftKey);
    m_history.remove(draftKey);
    if (m_settings) {
        m_settings->setRoomDraft(draftKey, {});
        m_settings->setRoomDraft(historyKey(draftKey), {});
    }
    Q_EMIT changed();
}

QVariantList DraftStore::versions(const QString &draftKey)
{
    if (draftKey.isEmpty())
        return {};
    return loadHistory(draftKey);
}

bool DraftStore::restoreVersion(const QString &draftKey, int versionIndex)
{
    return restoreVersionPreserving(draftKey, QString(), QVariantMap{},
                                    versionIndex);
}

bool DraftStore::restoreVersionPreserving(const QString &draftKey,
                                          const QString &realRoomId,
                                          const QVariantMap &liveDraft,
                                          int versionIndex)
{
    if (draftKey.isEmpty())
        return false;
    QVariantList history = loadHistory(draftKey);
    if (versionIndex < 0 || versionIndex >= history.size())
        return false;
    const QVariantMap chosen = history.at(versionIndex).toMap();
    const QString chosenId = chosen.value(QStringLiteral("revisionId")).toString();
    for (int i = 0; i < history.size(); ++i) {
        const QVariantMap row = history.at(i).toMap();
        const bool same = chosenId.isEmpty()
            ? contentOf(row) == contentOf(chosen)
            : row.value(QStringLiteral("revisionId")).toString() == chosenId;
        if (same) {
            history.removeAt(i);
            break;
        }
    }
    const QVariantMap old = load(draftKey);
    const QString roomId = realRoomId.isEmpty()
        ? roomIdForKey(draftKey, old) : realRoomId;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const auto keep = [&](const QVariantMap &draft, qint64 updatedAt) {
        if (draftIsEmpty(draft) || contentOf(draft) == contentOf(chosen))
            return;
        history.prepend(versionOf(draft, updatedAt));
    };
    keep(old, old.value(QStringLiteral("updatedAt")).toLongLong());
    if (contentOf(liveDraft) != contentOf(old))
        keep(liveDraft, now);
    while (history.size() > kMaxVersions)
        history.removeLast();

    const bool persist = persistAllowed(roomId);
    QVariantMap current = contentOf(chosen);
    current.insert(QStringLiteral("updatedAt"), now);
    current.insert(QStringLiteral("draftKey"), draftKey);
    if (!roomId.isEmpty())
        current.insert(QStringLiteral("roomId"), roomId);
    if (persist) {
        m_memory.remove(draftKey);
        m_settings->setRoomDraft(draftKey, current);
    } else {
        m_memory.insert(draftKey, current);
        if (m_settings)
            m_settings->setRoomDraft(draftKey, {});
    }
    saveHistory(draftKey, roomId, history);
    Q_EMIT changed();
    return true;
}

void DraftStore::clearVersions(const QString &draftKey)
{
    if (draftKey.isEmpty())
        return;
    m_history.remove(draftKey);
    if (m_settings)
        m_settings->setRoomDraft(historyKey(draftKey), {});
    Q_EMIT changed();
}

QVariantList DraftStore::shelf()
{
    if (!m_settings && m_memory.isEmpty())
        return {};
    QVariantList rows;
    QSet<QString> seen;
    const auto add = [&](const QVariantMap &draft, const QString &key,
                         const QString &roomId, bool persisted) {
        if (key.isEmpty() || seen.contains(key) || draftIsEmpty(draft))
            return;
        if (persisted && roomKnownEncrypted(roomId)) {
            purgeKey(key);
            return;
        }
        seen.insert(key);
        QString preview = draft.value(QStringLiteral("text")).toString();
        preview = preview.left(kShelfPreviewChars);
        rows.append(QVariantMap{
            { QStringLiteral("draftKey"), key },
            { QStringLiteral("roomId"), roomId },
            { QStringLiteral("threadRootId"), threadRootForKey(key) },
            { QStringLiteral("preview"), preview },
            { QStringLiteral("updatedAt"),
              draft.value(QStringLiteral("updatedAt")) },
            { QStringLiteral("hasReply"),
              !draft.value(QStringLiteral("replyToEventId")).toString().isEmpty() },
        });
    };
    for (auto it = m_memory.constBegin(); it != m_memory.constEnd(); ++it) {
        const QVariantMap draft = it.value();
        const QString key = draft.value(QStringLiteral("draftKey")).toString();
        add(draft, key, roomIdForKey(key, draft), false);
    }
    if (m_settings) {
        const QVariantList persisted = m_settings->roomDraftEntries();
        for (const QVariant &value : persisted) {
            const QVariantMap entry = value.toMap();
            QVariantMap draft = entry.value(QStringLiteral("draft")).toMap();
            if (!draft.contains(QStringLiteral("text"))
                && !draft.contains(QStringLiteral("replyToEventId")))
                continue;
            QString key = draft.value(QStringLiteral("draftKey")).toString();
            if (key.isEmpty())
                key = keyForHash(entry.value(QStringLiteral("hash")).toString());
            if (key.isEmpty())
                continue;
            const QString roomId = roomIdForKey(key, draft);
            if (roomKnownEncrypted(roomId)) {
                purgeKey(key);
                continue;
            }
            if (!draft.contains(QStringLiteral("draftKey"))
                && persistAllowed(roomId)) {
                draft.insert(QStringLiteral("draftKey"), key);
                draft.insert(QStringLiteral("roomId"), roomId);
                m_settings->setRoomDraft(key, draft);
            }
            add(draft, key, roomId, true);
        }
    }
    std::sort(rows.begin(), rows.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value(QStringLiteral("updatedAt")).toLongLong()
            > b.toMap().value(QStringLiteral("updatedAt")).toLongLong();
    });
    return rows;
}

void DraftStore::reconcileEncryption()
{
    if (!m_settings)
        return;
    QSet<QString> victims;
    for (const QVariant &value : m_settings->roomDraftEntries()) {
        const QVariantMap entry = value.toMap();
        const QVariantMap row = entry.value(QStringLiteral("draft")).toMap();
        QString key = row.value(QStringLiteral("draftKey")).toString();
        if (key.isEmpty())
            key = keyForHash(entry.value(QStringLiteral("hash")).toString());
        if (key.isEmpty())
            continue;
        const QString roomId = roomIdForKey(key, row);
        if (roomKnownEncrypted(roomId))
            victims.insert(key);
    }
    if (victims.isEmpty())
        return;
    for (const QString &key : std::as_const(victims))
        purgeKey(key);
    Q_EMIT changed();
}

void DraftStore::clearMemoryDrafts()
{
    m_sent.clear();
    m_failed.clear();
    m_memory.clear();
    m_history.clear();
    Q_EMIT changed();
}
