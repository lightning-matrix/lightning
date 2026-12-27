#include "app/SavedMessagesController.h"

#include "app/UrlLauncher.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/LinkPreview.h"
#include "models/TextFold.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <algorithm>
#include <utility>

namespace {
const QString kType = QStringLiteral("org.lightning_matrix.saved_messages");
constexpr int kMaxRefs = 100;
constexpr int kMaxBytes = 16 * 1024;
constexpr qint64 kResolveTimeoutMs = 15000;
constexpr int kPrefetchRows = 8;
constexpr int kMaxMetaEntries = 500;
constexpr int kMaxNoteChars = 2000;
constexpr int kMaxCollections = 10;
constexpr int kMaxCollectionName = 40;
constexpr qsizetype kMaxMetaBytes = 4 * 1024 * 1024;
constexpr int kMaxReadMarks = 1000;

bool validId(const QString &id, QChar sigil)
{
    return id.size() > 1 && id.at(0) == sigil && id.size() <= 255
        && !id.contains(QChar(0x1f));
}
}

const QString &SavedMessagesController::eventType() { return kType; }

bool SavedMessagesController::supported() const
{ return m_client && m_client->supportsAccountPrefs(); }

SavedMessagesController::SavedMessagesController(QObject *parent) : QObject(parent)
{
    m_clock.start();
    m_resolveTimeout.setSingleShot(true);
    connect(&m_resolveTimeout, &QTimer::timeout, this,
            &SavedMessagesController::expireResolves);
}

qint64 SavedMessagesController::nowMs() const
{ return m_nowForTest >= 0 ? m_nowForTest : m_clock.elapsed(); }

void SavedMessagesController::setNowForTest(qint64 ms)
{
    m_nowForTest = ms;
    expireResolves();
}

void SavedMessagesController::armResolveTimer()
{
    qint64 earliest = -1;
    for (const Ref &ref : std::as_const(m_refs)) {
        if (m_resolving.contains(key(ref.roomId, ref.eventId))
            && (earliest < 0 || ref.deadlineMs < earliest))
            earliest = ref.deadlineMs;
    }
    if (earliest < 0)
        m_resolveTimeout.stop();
    else
        m_resolveTimeout.start(int(qMax<qint64>(0, earliest - nowMs())));
}

void SavedMessagesController::expireResolves()
{
    const qint64 now = nowMs();
    bool expired = false;
    for (Ref &ref : m_refs) {
        const QString id = key(ref.roomId, ref.eventId);
        if (!m_resolving.contains(id) || ref.deadlineMs > now)
            continue;
        m_resolving.remove(id);
        ref.op = 0;
        ref.resolved = true;
        ref.available = false;
        ref.failed = true;
        ref.preview.clear();
        ref.sender.clear();
        ref.kind.clear();
        expired = true;
    }
    if (expired)
        emitChanged();
    pumpResolve();
}

QString SavedMessagesController::key(const QString &roomId, const QString &eventId)
{ return roomId + QChar(0x1f) + eventId; }

bool SavedMessagesController::validRef(const Ref &ref)
{
    return ref.roomId.startsWith(QLatin1Char('!')) && ref.roomId.size() <= 255
        && !MatrixClient::isThreadTimelineId(ref.roomId)
        && !ref.roomId.contains(QChar(0x1f))
        && ref.eventId.startsWith(QLatin1Char('$')) && ref.eventId.size() <= 255
        && !ref.eventId.contains(QChar(0x1f))
        && (ref.rootId.isEmpty()
            || (ref.rootId.startsWith(QLatin1Char('$')) && ref.rootId.size() <= 255
                && !ref.rootId.contains(QChar(0x1f))))
        && ref.savedAtMs > 0;
}

int SavedMessagesController::indexOf(const QString &roomId, const QString &eventId) const
{
    for (int i = 0; i < m_refs.size(); ++i)
        if (m_refs.at(i).roomId == roomId && m_refs.at(i).eventId == eventId)
            return i;
    return -1;
}

void SavedMessagesController::emitChanged()
{
    if (!m_roomFilter.isEmpty()
        && std::none_of(m_refs.cbegin(), m_refs.cend(), [this](const Ref &ref) {
               return ref.roomId == m_roomFilter;
           }))
        m_roomFilter.clear();
    if (!m_collectionFilter.isEmpty()
        && std::none_of(m_refs.cbegin(), m_refs.cend(), [this](const Ref &ref) {
               return m_meta.value(metaKey(ref.roomId, ref.eventId))
                   .collections.contains(m_collectionFilter);
           }))
        m_collectionFilter.clear();
    ++m_revision;
    Q_EMIT changed();
}

void SavedMessagesController::reset()
{
    m_refs.clear();
    m_beforeWrite.clear();
    m_desiredBeforeMerge.clear();
    m_removed.clear();
    m_undo = {};
    m_undoValid = false;
    m_loaded = false;
    m_busy = false;
    m_saving = false;
    m_fetchingForWrite = false;
    m_pendingReads = 0;
    m_reloadOwed = false;
    m_error.clear();
    m_resolving.clear();
    m_attempted.clear();
    m_redacted.clear();
    m_resolveTimeout.stop();
    m_query.clear();
    m_roomFilter.clear();
    m_typeFilter.clear();
    m_collectionFilter.clear();
    m_searchPaused = false;
    m_visibleFirst = 0;
    m_visibleLast = 0;
    emitChanged();
}

void SavedMessagesController::openMetaStore(const QString &path)
{
    if (m_metaPath == path && m_metaLoaded)
        return;
    m_metaPath = path;
    m_meta.clear();
    m_metaUser.clear();
    m_metaError.clear();
    m_metaLoaded = false;
    m_collectionFilter.clear();
    loadMeta();
    emitChanged();
}

void SavedMessagesController::closeMetaStore()
{
    if (m_metaPath.isEmpty() && m_meta.isEmpty() && !m_metaLoaded)
        return;
    m_metaPath.clear();
    m_meta.clear();
    m_metaUser.clear();
    m_metaError.clear();
    m_metaLoaded = false;
    m_collectionFilter.clear();
    emitChanged();
}

QString SavedMessagesController::metaKey(const QString &roomId,
                                         const QString &eventId) const
{
    return key(roomId, eventId);
}

QStringList SavedMessagesController::sanitizedCollections(
    const QStringList &values) const
{
    QStringList out;
    for (const QString &raw : values) {
        QString name;
        for (const QChar c : raw) {
            const char16_t u = c.unicode();
            if (u < 0x20 || u == 0x7f || (u >= 0x202a && u <= 0x202e)
                || (u >= 0x2066 && u <= 0x2069))
                continue;
            name.append(c);
        }
        name = name.trimmed();
        if (name.isEmpty() || name.size() > kMaxCollectionName)
            continue;
        bool duplicate = false;
        for (const QString &existing : std::as_const(out)) {
            if (existing.compare(name, Qt::CaseInsensitive) == 0) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            out.append(name);
        if (out.size() >= kMaxCollections)
            break;
    }
    return out;
}

void SavedMessagesController::loadMeta()
{
    m_metaLoaded = true;
    if (m_metaPath.isEmpty())
        return;
    QFile file(m_metaPath);
    if (!file.exists())
        return;
    if (!file.open(QIODevice::ReadOnly)) {
        m_metaLoaded = false;
        m_metaError =
            tr("Saved message tags and notes could not be read. The file was left untouched.");
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.value(QStringLiteral("version")).toInt() != 1
        || !root.value(QStringLiteral("entries")).isArray()) {
        m_metaLoaded = false;
        m_metaError =
            tr("Saved message tags and notes could not be read. The file was left untouched.");
        return;
    }
    const QString storedUser = root.value(QStringLiteral("user")).toString();
    const QString current = m_client ? m_client->currentUserId() : m_userId;
    if (!storedUser.isEmpty() && !current.isEmpty() && storedUser != current) {
        m_metaLoaded = false;
        m_metaError = tr("Saved message tags and notes belong to another account.");
        return;
    }
    m_metaUser = storedUser.isEmpty() ? current : storedUser;
    for (const QJsonValue &value : root.value(QStringLiteral("entries")).toArray()) {
        const QJsonObject obj = value.toObject();
        Ref ref;
        ref.roomId = obj.value(QStringLiteral("room_id")).toString();
        ref.eventId = obj.value(QStringLiteral("event_id")).toString();
        if (!validRef(Ref{ ref.roomId, ref.eventId, {}, 1 })
            || m_meta.size() >= kMaxMetaEntries)
            continue;
        LocalMeta meta;
        for (const QJsonValue &name :
             obj.value(QStringLiteral("collections")).toArray()) {
            meta.collections.append(name.toString());
        }
        meta.collections = sanitizedCollections(meta.collections);
        meta.note = obj.value(QStringLiteral("note")).toString();
        if (meta.note.size() > kMaxNoteChars)
            continue;
        meta.updatedMs = qint64(obj.value(QStringLiteral("updated_ms")).toDouble());
        const QString id = metaKey(ref.roomId, ref.eventId);
        if ((meta.collections.isEmpty() && meta.note.isEmpty())
            || m_meta.contains(id))
            continue;
        m_meta.insert(id, meta);
    }
}

bool SavedMessagesController::writeMeta()
{
    if (m_metaPath.isEmpty())
        return true;
    if (!m_metaLoaded) {
        m_metaError = tr("Saved message tags and notes could not be read. Nothing was written.");
        return false;
    }
    const QString current = m_client ? m_client->currentUserId() : m_userId;
    if (!m_metaUser.isEmpty() && !current.isEmpty() && m_metaUser != current) {
        m_metaError = tr("Saved message tags and notes belong to another account.");
        return false;
    }
    QJsonArray entries;
    for (auto it = m_meta.constBegin(); it != m_meta.constEnd(); ++it) {
        const QStringList ids = it.key().split(QChar(0x1f));
        if (ids.size() != 2)
            continue;
        entries.append(QJsonObject{
            { QStringLiteral("room_id"), ids.at(0) },
            { QStringLiteral("event_id"), ids.at(1) },
            { QStringLiteral("collections"), QJsonArray::fromStringList(it.value().collections) },
            { QStringLiteral("note"), it.value().note },
            { QStringLiteral("updated_ms"), double(it.value().updatedMs) },
        });
    }
    const QJsonObject root{
        { QStringLiteral("version"), 1 },
        { QStringLiteral("user"),
          m_metaUser.isEmpty() ? current : m_metaUser },
        { QStringLiteral("entries"), entries },
    };
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (payload.size() > kMaxMetaBytes) {
        m_metaError = tr("Saved message tags and notes are full.");
        return false;
    }
    const QFileInfo info(m_metaPath);
    if (!QDir().mkpath(info.absolutePath())) {
        m_metaError = tr("Saved message tags and notes could not be saved.");
        return false;
    }
    QSaveFile file(m_metaPath);
    if (!file.open(QIODevice::WriteOnly)
        || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || file.write(payload) != payload.size() || !file.commit()) {
        m_metaError = tr("Saved message tags and notes could not be saved.");
        return false;
    }
    QFile stored(m_metaPath);
    if (!stored.setPermissions(QFileDevice::ReadOwner
                               | QFileDevice::WriteOwner)) {
        m_metaError = tr("Saved message tags and notes could not be saved.");
        return false;
    }
    m_metaError.clear();
    return true;
}

QStringList SavedMessagesController::collectionsFor(const QString &roomId,
                                                   const QString &eventId) const
{
    return m_meta.value(metaKey(roomId, eventId)).collections;
}

QString SavedMessagesController::noteFor(const QString &roomId,
                                         const QString &eventId) const
{
    return m_meta.value(metaKey(roomId, eventId)).note;
}

QStringList SavedMessagesController::collectionNames() const
{
    QSet<QString> names;
    for (const Ref &ref : m_refs) {
        for (const QString &name : m_meta.value(metaKey(ref.roomId, ref.eventId)).collections)
            names.insert(name);
    }
    QStringList out(names.cbegin(), names.cend());
    std::sort(out.begin(), out.end(), [](const QString &a, const QString &b) {
        return a.compare(b, Qt::CaseInsensitive) < 0;
    });
    return out;
}

void SavedMessagesController::setCollectionFilter(const QString &value)
{
    if (m_collectionFilter == value)
        return;
    m_collectionFilter = value;
    emitChanged();
}

bool SavedMessagesController::setMeta(const QString &roomId,
                                      const QString &eventId,
                                      const LocalMeta &meta)
{
    const QString id = metaKey(roomId, eventId);
    const bool had = m_meta.contains(id);
    const LocalMeta before = m_meta.value(id);
    const bool empty = meta.collections.isEmpty() && meta.note.isEmpty();
    if (empty)
        m_meta.remove(id);
    else
        m_meta.insert(id, meta);
    if (!writeMeta()) {
        if (had) m_meta.insert(id, before);
        else m_meta.remove(id);
        emitChanged();
        return false;
    }
    emitChanged();
    return true;
}

bool SavedMessagesController::setCollectionsFor(const QString &roomId,
                                                const QString &eventId,
                                                const QStringList &values)
{
    if (!isSaved(roomId, eventId))
        return false;
    LocalMeta meta = m_meta.value(metaKey(roomId, eventId));
    meta.collections = sanitizedCollections(values);
    meta.updatedMs = QDateTime::currentMSecsSinceEpoch();
    return setMeta(roomId, eventId, meta);
}

bool SavedMessagesController::setNoteFor(const QString &roomId,
                                         const QString &eventId,
                                         const QString &note)
{
    if (!isSaved(roomId, eventId) || note.size() > kMaxNoteChars)
        return false;
    LocalMeta meta = m_meta.value(metaKey(roomId, eventId));
    meta.note = note;
    meta.updatedMs = QDateTime::currentMSecsSinceEpoch();
    return setMeta(roomId, eventId, meta);
}

void SavedMessagesController::setClient(MatrixClient *client)
{
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    m_userId.clear();
    reset();
    if (!client)
        return;
    connect(client, &MatrixClient::loggedOut, this, [this] {
        m_userId.clear();
        setReadStatePath({});
        reset();
    });
    connect(client, &MatrixClient::loginSucceeded, this,
            [this](const QString &userId) {
        m_userId = userId;
        reset();
        refresh();
    });
    connect(client, &MatrixClient::initialSyncDoneChanged, this, [this] {
        if (m_client && m_client->initialSyncDone())
            refresh();
    });
    connect(client, &MatrixClient::accountPrefChanged, this,
            [this](const QString &type) {
        if (type != kType)
            return;
        if (m_busy) m_reloadOwed = true;
        else refresh();
    });
    connect(client, &MatrixClient::accountPrefRead, this,
            [this](const QString &type, bool present, const QVariantMap &content) {
        if (type != kType) return;
        if (m_pendingReads > 0) --m_pendingReads;
        if (m_busy && !m_fetchingForWrite) {
            if (m_pendingReads == 0) {
                m_fetchingForWrite = true;
                ++m_pendingReads;
                m_client->readAccountPref(kType);
            }
            return;
        }
        const QVariantMap current = present ? content : QVariantMap{};
        if (!m_fetchingForWrite) {
            if (!m_busy) receive(current, present);
            return;
        }
        m_fetchingForWrite = false;
        QVector<Ref> remote;
        if (!parseRefs(current, present, remote)) {
            failWrite(tr("Saved messages data is unavailable."));
            return;
        }
        // Apply only THIS operation's change to the fresh server list: what
        // it added (in m_refs, not in m_beforeWrite) and what it removed (the
        // reverse). Re-adding the whole local copy would resurrect an item
        // another device removed after our last read.
        m_desiredBeforeMerge = m_refs;
        QSet<QString> before;
        QSet<QString> desired;
        for (const Ref &ref : std::as_const(m_beforeWrite))
            before.insert(key(ref.roomId, ref.eventId));
        for (const Ref &ref : std::as_const(m_refs))
            desired.insert(key(ref.roomId, ref.eventId));
        QVector<Ref> merged;
        QSet<QString> seen;
        for (const Ref &ref : std::as_const(remote)) {
            const QString id = key(ref.roomId, ref.eventId);
            const bool locallyRemoved = before.contains(id) && !desired.contains(id);
            if (!locallyRemoved && !seen.contains(id)) {
                merged.append(ref);
                seen.insert(id);
            }
        }
        for (const Ref &ref : std::as_const(m_refs)) {
            const QString id = key(ref.roomId, ref.eventId);
            const bool locallyAdded = !before.contains(id);
            if (locallyAdded && !seen.contains(id)) {
                merged.append(ref);
                seen.insert(id);
            }
        }
        if (merged.size() > kMaxRefs) {
            m_beforeWrite = remote;
            failWrite(tr("Saved messages are full. Remove an older item first."));
            return;
        }
        std::sort(merged.begin(), merged.end(), [](const Ref &a, const Ref &b) {
            return a.savedAtMs > b.savedAtMs;
        });
        m_refs = std::move(merged);
        sendWrite(remote);
    });
    connect(client, &MatrixClient::accountPrefReadFailed, this,
            [this](const QString &type, const QString &) {
        if (type != kType)
            return;
        if (m_pendingReads > 0) --m_pendingReads;
        if (m_busy && !m_fetchingForWrite) {
            if (m_pendingReads == 0) {
                m_fetchingForWrite = true;
                ++m_pendingReads;
                m_client->readAccountPref(kType);
            }
            return;
        }
        if (m_fetchingForWrite) {
            m_fetchingForWrite = false;
            failWrite(tr("Saved messages could not be updated. Retry."));
            return;
        }
        if (m_busy) return;
        m_error = tr("Saved messages could not be loaded. Retry.");
        emitChanged();
    });
    connect(client, &MatrixClient::accountPrefWritten, this,
            [this](const QString &type, bool ok, const QString &category) {
        if (type != kType || !m_busy)
            return;
        if (!ok && category == QLatin1String("stale_absence") && !m_staleRetried) {
            m_staleRetried = true;
            m_refs = m_desiredBeforeMerge;
            m_fetchingForWrite = true;
            ++m_pendingReads;
            m_client->readAccountPref(kType);
            return;
        }
        m_busy = false;
        if (!ok) {
            m_refs = std::move(m_beforeWrite);
            m_undoValid = false;
            m_error = tr("Saved messages could not be updated. Retry.");
            Q_EMIT actionFailed(m_error);
        } else {
            m_error.clear();
            if (m_undoValid) {
                m_removed.append(qMakePair(key(m_undo.roomId, m_undo.eventId), m_undo.savedAtMs));
                while (m_removed.size() > kMaxRefs)
                    m_removed.removeFirst();
            } else if (!m_saving) {
                m_removed.removeAll(qMakePair(key(m_undo.roomId, m_undo.eventId), m_undo.savedAtMs));
            }
            if (m_saving)
                Q_EMIT saveSucceeded();
        }
        m_saving = false;
        m_beforeWrite.clear();
        emitChanged();
        if (ok || m_reloadOwed) {
            m_reloadOwed = false;
            refresh();
        }
    });
    connect(client, &MatrixClient::eventSourceReceived, this,
            [this](const QString &roomId, const QString &eventId, bool ok,
                   const QString &json, const QVariantMap &meta) {
        receiveSource(roomId, eventId, ok, json, meta);
    });
    connect(client, &MatrixClient::eventEdited, this,
            &SavedMessagesController::invalidatePreview);
    connect(client, &MatrixClient::eventChangedAt, this,
            [this](const QString &timelineId, int, const TimelineEvent &event) {
        if (!event.edited)
            return;
        const int i = indexOf(MatrixClient::threadTimelineRoomId(timelineId),
                              event.eventId);
        if (i < 0 || m_refs.at(i).timelineBody == event.body)
            return;
        m_refs[i].timelineBody = event.body;
        invalidatePreview(m_refs.at(i).roomId, event.eventId);
    });
    connect(client, &MatrixClient::eventRedacted, this,
            [this](const QString &roomId, const QString &eventId) {
        const int i = indexOf(roomId, eventId);
        if (i < 0) return;
        Ref &ref = m_refs[i];
        ref.preview.clear();
        ref.sender.clear();
        ref.linkUrl.clear();
        ref.available = false;
        ref.resolved = true;
        const QString id = key(roomId, eventId);
        m_resolving.remove(id);
        ref.op = 0;
        ref.failed = false;
        m_attempted.insert(id);
        m_redacted.insert(id);
        forgetReadState(roomId, eventId);
        emitChanged();
        pumpResolve();
    });
    if (client->isLoggedIn() && !client->currentUserId().isEmpty()) {
        m_userId = client->currentUserId();
        refresh();
    }
}

void SavedMessagesController::refresh()
{
    if (m_busy) { m_reloadOwed = true; return; }
    if (!m_client || !m_client->supportsAccountPrefs()
        || m_userId.isEmpty() || m_client->currentUserId() != m_userId)
        return;
    ++m_pendingReads;
    m_client->readAccountPref(kType);
    emitChanged();
}

void SavedMessagesController::receive(const QVariantMap &content, bool present)
{
    if (!m_client || m_userId.isEmpty()
        || m_client->currentUserId() != m_userId)
        return;
    QVector<Ref> next;
    if (!parseRefs(content, present, next)) {
        m_loaded = false;
        m_error = tr("Saved messages data is unavailable.");
        emitChanged();
        return;
    }
    m_refs = std::move(next);
    m_loaded = true;
    m_error.clear();
    QSet<QString> live;
    for (const Ref &ref : std::as_const(m_refs))
        live.insert(key(ref.roomId, ref.eventId));
    bool pruned = false;
    for (auto it = m_read.begin(); it != m_read.end();) {
        if (live.contains(*it)) {
            ++it;
        } else {
            it = m_read.erase(it);
            pruned = true;
        }
    }
    if (pruned)
        saveReadState();
    for (const Ref &ref : std::as_const(m_refs)) {
        if (m_removed.contains(qMakePair(key(ref.roomId, ref.eventId), ref.savedAtMs))) {
            m_error = tr("Another device restored a removed saved message. Review the list and remove it again if needed.");
            break;
        }
    }
    m_resolving.clear();
    m_attempted.clear();
    for (Ref &ref : m_refs) {
        if (m_redacted.contains(key(ref.roomId, ref.eventId))) {
            ref.resolved = true;
            ref.available = false;
            m_attempted.insert(key(ref.roomId, ref.eventId));
        }
    }
    m_resolveTimeout.stop();
    emitChanged();
}

bool SavedMessagesController::parseRefs(const QVariantMap &content, bool present,
                                        QVector<Ref> &next) const
{
    const QVariantList raw = content.value(QStringLiteral("entries")).toList();
    if (!content.isEmpty()
        && (content.size() != 2
            || !content.value(QStringLiteral("entries")).canConvert<QVariantList>()
            || content.value(QStringLiteral("version")).toInt() != 1
            || QJsonDocument(QJsonObject::fromVariantMap(content)).toJson(QJsonDocument::Compact).size() > kMaxBytes
            || raw.size() > kMaxRefs)) {
        return false;
    }
    QSet<QString> seen;
    for (const QVariant &v : raw) {
        const QVariantMap item = v.toMap();
        if (item.size() != 4) {
            return false;
        }
        Ref ref;
        ref.roomId = item.value(QStringLiteral("room_id")).toString();
        ref.eventId = item.value(QStringLiteral("event_id")).toString();
        ref.rootId = item.value(QStringLiteral("thread_root_id")).toString();
        ref.savedAtMs = item.value(QStringLiteral("saved_at_ms")).toLongLong();
        if (!validRef(ref)) {
            return false;
        }
        const QString id = key(ref.roomId, ref.eventId);
        if (!seen.contains(id)) {
            next.append(ref);
            seen.insert(id);
        }
    }
    std::sort(next.begin(), next.end(), [](const Ref &a, const Ref &b) {
        return a.savedAtMs > b.savedAtMs;
    });
    return true;
}

bool SavedMessagesController::isSaved(const QString &roomId, const QString &eventId) const
{ return indexOf(roomId, eventId) >= 0; }

void SavedMessagesController::write()
{
    if (!m_client || m_userId.isEmpty()
        || m_client->currentUserId() != m_userId)
        return;
    m_busy = true;
    m_staleRetried = false;
    m_fetchingForWrite = m_pendingReads == 0;
    m_error.clear();
    emitChanged();
    if (m_fetchingForWrite) {
        ++m_pendingReads;
        m_client->readAccountPref(kType);
    }
}

void SavedMessagesController::failWrite(const QString &message)
{
    m_busy = false;
    m_saving = false;
    m_fetchingForWrite = false;
    m_refs = std::move(m_beforeWrite);
    m_beforeWrite.clear();
    m_undoValid = false;
    m_error = message;
    Q_EMIT actionFailed(m_error);
    emitChanged();
}

QVariantMap SavedMessagesController::referenceContent() const
{
    QVariantList entries;
    for (const Ref &ref : std::as_const(m_refs))
        entries.append(QVariantMap{
            { QStringLiteral("room_id"), ref.roomId },
            { QStringLiteral("event_id"), ref.eventId },
            { QStringLiteral("thread_root_id"), ref.rootId },
            { QStringLiteral("saved_at_ms"), ref.savedAtMs },
        });
    return {
        { QStringLiteral("version"), 1 },
        { QStringLiteral("entries"), entries },
    };
}

QString SavedMessagesController::capacityNotice() const
{
    if (!m_loaded)
        return {};
    const int freeSlots = kMaxRefs - count();
    const auto bytes = kMaxBytes - QJsonDocument(QJsonObject::fromVariantMap(referenceContent()))
                                       .toJson(QJsonDocument::Compact).size();
    if (freeSlots > 10 && bytes > kMaxBytes / 10)
        return {};
    return tr("Saved message capacity remaining: %n slot(s), %1 bytes.", "", freeSlots)
        .arg(qMax<qsizetype>(0, bytes));
}

void SavedMessagesController::sendWrite(const QVector<Ref> &remote)
{
    const QVariantMap content = referenceContent();
    if (QJsonDocument(QJsonObject::fromVariantMap(content))
            .toJson(QJsonDocument::Compact).size() > kMaxBytes) {
        m_beforeWrite = remote;
        failWrite(tr("Saved messages are full. Remove an older item first."));
        return;
    }
    m_client->writeAccountPref(kType, content);
}

void SavedMessagesController::save(const QString &roomId,
                                   const QString &eventId,
                                   const QString &threadRootId)
{
    if (!m_loaded || m_busy || isSaved(roomId, eventId)) return;
    Ref ref{roomId, eventId, threadRootId,
            QDateTime::currentMSecsSinceEpoch()};
    if (!validRef(ref)) return;
    if (m_refs.size() >= kMaxRefs) {
        m_error = tr("Saved messages are full. Remove an older item first.");
        Q_EMIT actionFailed(m_error);
        emitChanged();
        return;
    }
    m_beforeWrite = m_refs;
    m_refs.prepend(ref);
    m_saving = true;
    m_undoValid = false;
    write();
}

void SavedMessagesController::remove(const QString &roomId,
                                     const QString &eventId)
{
    if (!m_loaded || m_busy) return;
    const int i = indexOf(roomId, eventId);
    if (i < 0) return;
    m_beforeWrite = m_refs;
    m_undo = m_refs.takeAt(i);
    m_saving = false;
    m_undoValid = true;
    write();
}

void SavedMessagesController::undoRemove()
{
    if (!m_loaded || m_busy || !m_undoValid
        || isSaved(m_undo.roomId, m_undo.eventId)) return;
    m_beforeWrite = m_refs;
    m_refs.append(m_undo);
    m_saving = false;
    std::sort(m_refs.begin(), m_refs.end(), [](const Ref &a, const Ref &b) {
        return a.savedAtMs > b.savedAtMs;
    });
    m_undoValid = false;
    write();
}

void SavedMessagesController::clearFilters()
{
    if (m_query.isEmpty() && m_roomFilter.isEmpty() && m_typeFilter.isEmpty()
        && m_collectionFilter.isEmpty())
        return;
    m_query.clear();
    m_roomFilter.clear();
    m_typeFilter.clear();
    m_collectionFilter.clear();
    m_searchPaused = false;
    emitChanged();
    pumpResolve();
}

void SavedMessagesController::setQuery(const QString &value)
{
    if (value == m_query) return;
    m_query = value;
    m_searchPaused = false;
    emitChanged();
    pumpResolve();
}
void SavedMessagesController::setRoomFilter(const QString &value)
{ if (value != m_roomFilter) { m_roomFilter = value; emitChanged(); pumpResolve(); } }
void SavedMessagesController::setTypeFilter(const QString &value)
{
    if (value == m_typeFilter) return;
    m_typeFilter = value;
    m_searchPaused = false;
    emitChanged();
    pumpResolve();
}

void SavedMessagesController::setSearchPaused(bool paused)
{
    if (paused == m_searchPaused) return;
    m_searchPaused = paused;
    emitChanged();
    pumpResolve();
}

void SavedMessagesController::setPersonalNames(PersonalNameLookup lookup)
{
    m_personalNames = std::move(lookup);
    personalNamesChanged();
}

void SavedMessagesController::personalNamesChanged()
{
    if (!m_query.isEmpty())
        emitChanged();
}

bool SavedMessagesController::searching() const
{ return !m_query.isEmpty() || !m_typeFilter.isEmpty(); }

QString SavedMessagesController::roomNameOf(const Ref &ref) const
{
    const RoomInfo room = m_client ? m_client->roomInfo(ref.roomId) : RoomInfo{};
    return room.name.isEmpty() ? ref.roomId : room.name;
}

bool SavedMessagesController::shown(const Ref &ref, const QString &roomName) const
{
    if (!m_roomFilter.isEmpty() && ref.roomId != m_roomFilter) return false;
    if (!m_collectionFilter.isEmpty()
        && !m_meta.value(metaKey(ref.roomId, ref.eventId))
                .collections.contains(m_collectionFilter))
        return false;
    if (m_typeFilter == QLatin1String("text")
        && ref.kind != QLatin1String("m.text")
        && ref.kind != QLatin1String("m.notice")
        && ref.kind != QLatin1String("m.emote")) return false;
    if (m_typeFilter == QLatin1String("media")
        && (ref.kind.isEmpty() || ref.kind == QLatin1String("m.text")
            || ref.kind == QLatin1String("m.notice")
            || ref.kind == QLatin1String("m.emote"))) return false;
    if (m_typeFilter == QLatin1String("links") && ref.linkUrl.isEmpty())
        return false;
    if (m_query.isEmpty())
        return true;
    // The shared human-readable policy: the fold plus word tokens, every token
    // present in the room name, preview, sender or note. Identifiers never fold here.
    const QStringList tokens = textfold::searchTokens(m_query);
    if (tokens.isEmpty())
        return true;
    QString personal;
    if (m_personalNames) {
        personal = m_personalNames(ref.sender) + QLatin1Char(' ');
        if (m_client)
            personal += m_personalNames(m_client->roomInfo(ref.roomId).namePeerId);
    }
    const QString hay = textfold::foldForSearch(
        roomName + QLatin1Char(' ') + ref.preview + QLatin1Char(' ')
        + ref.sender + QLatin1Char(' ') + personal + QLatin1Char(' ')
        + m_meta.value(metaKey(ref.roomId, ref.eventId)).note);
    for (const QString &token : tokens)
        if (!hay.contains(token))
            return false;
    return true;
}

int SavedMessagesController::unsearchedCount() const
{
    return int(std::count_if(m_refs.cbegin(), m_refs.cend(), [this](const Ref &ref) {
        return (m_roomFilter.isEmpty() || ref.roomId == m_roomFilter)
            && (!ref.resolved || ref.failed);
    }));
}

bool SavedMessagesController::searchLoading() const
{
    if (!m_active || m_searchPaused || !searching()) return false;
    return std::any_of(m_refs.cbegin(), m_refs.cend(), [this](const Ref &ref) {
        return (m_roomFilter.isEmpty() || ref.roomId == m_roomFilter) && !ref.resolved;
    });
}

QVariantList SavedMessagesController::entries() const
{
    QVariantList out;
    for (const Ref &ref : m_refs) {
        const QString roomName = roomNameOf(ref);
        if (!shown(ref, roomName)) continue;
        out.append(QVariantMap{
            { QStringLiteral("roomId"), ref.roomId },
            { QStringLiteral("roomName"), roomName },
            { QStringLiteral("eventId"), ref.eventId },
            { QStringLiteral("threadRootId"), ref.rootId },
            { QStringLiteral("savedAtMs"), ref.savedAtMs },
            { QStringLiteral("sender"), ref.sender },
            { QStringLiteral("senderName"),
              m_client && !ref.sender.isEmpty()
                  ? m_client->displayNameFor(ref.roomId, ref.sender) : QString() },
            { QStringLiteral("preview"), ref.preview },
            { QStringLiteral("kind"), ref.kind },
            { QStringLiteral("resolved"), ref.resolved },
            { QStringLiteral("available"), ref.available },
            { QStringLiteral("failed"), ref.failed },
            { QStringLiteral("collections"),
              m_meta.value(metaKey(ref.roomId, ref.eventId)).collections },
            { QStringLiteral("note"),
              m_meta.value(metaKey(ref.roomId, ref.eventId)).note },
            { QStringLiteral("linkUrl"), ref.linkUrl },
            { QStringLiteral("linkRead"),
              m_read.contains(key(ref.roomId, ref.eventId)) },
        });
    }
    return out;
}

QVariantList SavedMessagesController::links() const
{
    QVariantList out;
    for (const Ref &ref : m_refs) {
        if (ref.linkUrl.isEmpty())
            continue;
        out.append(QVariantMap{
            { QStringLiteral("roomId"), ref.roomId },
            { QStringLiteral("roomName"), roomNameOf(ref) },
            { QStringLiteral("eventId"), ref.eventId },
            { QStringLiteral("threadRootId"), ref.rootId },
            { QStringLiteral("savedAtMs"), ref.savedAtMs },
            { QStringLiteral("sender"), ref.sender },
            { QStringLiteral("senderName"),
              m_client && !ref.sender.isEmpty()
                  ? m_client->displayNameFor(ref.roomId, ref.sender) : QString() },
            { QStringLiteral("preview"), ref.preview },
            { QStringLiteral("url"), ref.linkUrl },
            { QStringLiteral("read"), linkRead(ref.roomId, ref.eventId) },
        });
    }
    return out;
}

QVariantList SavedMessagesController::rooms() const
{
    QVariantList out;
    QSet<QString> seen;
    for (const Ref &ref : m_refs) {
        if (seen.contains(ref.roomId)) continue;
        seen.insert(ref.roomId);
        const RoomInfo room = m_client ? m_client->roomInfo(ref.roomId) : RoomInfo{};
        out.append(QVariantMap{
            { QStringLiteral("roomId"), ref.roomId },
            { QStringLiteral("name"), room.name.isEmpty() ? ref.roomId : room.name },
        });
    }
    return out;
}

void SavedMessagesController::resolveVisible(int first, int last)
{
    m_active = true;
    m_visibleFirst = qMax(0, first);
    m_visibleLast = qMax(m_visibleFirst, last);
    pumpResolve();
}

void SavedMessagesController::pauseResolving()
{
    // Requests already sent retire through their answer or their deadline.
    m_active = false;
}

void SavedMessagesController::refreshPreviews()
{
    const QVector<Ref> refs = m_refs;
    for (const Ref &ref : refs)
        if (ref.resolved)
            invalidatePreview(ref.roomId, ref.eventId);
    pumpResolve();
}

void SavedMessagesController::retryPreview(const QString &roomId,
                                           const QString &eventId)
{
    const int i = indexOf(roomId, eventId);
    if (i >= 0 && m_refs.at(i).failed)
        invalidatePreview(roomId, eventId);
}

void SavedMessagesController::invalidatePreview(const QString &roomId,
                                                const QString &eventId)
{
    const int i = indexOf(roomId, eventId);
    if (i < 0)
        return;
    const QString id = key(roomId, eventId);
    Ref &ref = m_refs[i];
    if (m_redacted.contains(id) || (!ref.resolved && !m_resolving.contains(id)))
        return;
    // Dropping the in-flight op makes its late answer stale; the text already
    // shown stays until the new answer replaces it.
    m_resolving.remove(id);
    m_attempted.remove(id);
    ref.op = 0;
    ref.resolved = false;
    if (ref.failed) {
        ref.failed = false;
        emitChanged();
    }
    pumpResolve();
}

void SavedMessagesController::pumpResolve()
{
    if (!m_client || !m_loaded || m_userId != m_client->currentUserId()) return;
    QSet<QString> present;
    for (const Ref &ref : std::as_const(m_refs))
        present.insert(key(ref.roomId, ref.eventId));
    m_resolving.intersect(present);
    const bool everything = searching() && !m_searchPaused;
    const int windowEnd = m_visibleLast + kPrefetchRows;
    while (m_active && m_resolving.size() < 4) {
        int next = -1;
        int row = 0;
        for (int i = 0; i < m_refs.size() && (everything || row <= windowEnd); ++i) {
            const Ref &ref = m_refs.at(i);
            bool wanted = everything
                && (m_roomFilter.isEmpty() || ref.roomId == m_roomFilter);
            if (shown(ref, roomNameOf(ref)))
                wanted = (row++ >= m_visibleFirst) || wanted;
            const QString id = key(ref.roomId, ref.eventId);
            if (wanted && !ref.resolved && !m_attempted.contains(id)
                && !m_redacted.contains(id)) {
                next = i;
                break;
            }
        }
        if (next < 0) break;
        const QString roomId = m_refs.at(next).roomId;
        const QString eventId = m_refs.at(next).eventId;
        const QString id = key(roomId, eventId);
        m_attempted.insert(id);
        m_resolving.insert(id);
        m_refs[next].deadlineMs = nowMs() + kResolveTimeoutMs;
        const quint64 op = m_client->requestEventSource(roomId, eventId);
        const int i = indexOf(roomId, eventId);
        if (i >= 0 && m_resolving.contains(id))
            m_refs[i].op = op;
    }
    armResolveTimer();
}

void SavedMessagesController::receiveSource(const QString &roomId,
                                            const QString &eventId, bool ok,
                                            const QString &json,
                                            const QVariantMap &meta)
{
    const QString id = key(roomId, eventId);
    if (m_redacted.contains(id) || !m_resolving.contains(id)) return;
    const int i = indexOf(roomId, eventId);
    if (i >= 0 && meta.value(QStringLiteral("opId")).toULongLong() != m_refs.at(i).op)
        return;
    m_resolving.remove(id);
    if (i >= 0) {
        Ref &ref = m_refs[i];
        ref.op = 0;
        ref.resolved = true;
        // A redaction is final; only a transient lookup failure may be retried.
        ref.failed = !ok && meta.value(QStringLiteral("retryable")).toBool();
        ref.available = false;
        ref.preview.clear();
        ref.sender.clear();
        ref.kind.clear();
        ref.linkUrl.clear();
        if (ok) {
            const QJsonObject object = QJsonDocument::fromJson(json.toUtf8()).object();
            QJsonObject content = object.value(QStringLiteral("content")).toObject();
            const bool redacted = object.value(QStringLiteral("unsigned"))
                .toObject().value(QStringLiteral("redacted_because")).isObject();
            if (!redacted && object.value(QStringLiteral("type")).toString()
                    == QLatin1String("m.sticker") && !content.isEmpty()) {
                ref.sender = object.value(QStringLiteral("sender")).toString();
                ref.kind = QStringLiteral("m.sticker");
                ref.preview = tr("Sticker");
                ref.available = true;
            }
            if (!redacted && object.value(QStringLiteral("type")).toString()
                    == QLatin1String("m.room.message") && !content.isEmpty()) {
                // The backend already applied the replacement validity rules.
                const QVariantMap edited =
                    meta.value(QStringLiteral("effectiveContent")).toMap();
                if (!edited.isEmpty())
                    content = QJsonObject::fromVariantMap(edited);
                const QString msgtype = content.value(QStringLiteral("msgtype")).toString();
                ref.sender = object.value(QStringLiteral("sender")).toString();
                ref.kind = msgtype;
                ref.available = true;
                if (meta.value(QStringLiteral("editUnreadable")).toBool())
                    ref.preview = tr("Edited message. The latest version cannot be decrypted.");
                else if (msgtype == QLatin1String("m.image")) ref.preview = tr("Image");
                else if (msgtype == QLatin1String("m.video")) ref.preview = tr("Video");
                else if (msgtype == QLatin1String("m.audio")) ref.preview = tr("Audio");
                else if (msgtype == QLatin1String("m.file")) ref.preview = tr("File");
                else ref.preview = content.value(QStringLiteral("body"))
                    .toString().simplified().left(140);
                if (!ref.preview.isEmpty())
                    ref.linkUrl = matrix::link_preview::firstPreviewableUrl(
                        content.value(QStringLiteral("body")).toString());
            }
        }
        emitChanged();
    }
    pumpResolve();
}

void SavedMessagesController::open(const QString &roomId,
                                   const QString &eventId)
{
    const int i = indexOf(roomId, eventId);
    if (i < 0) return;
    const Ref &ref = m_refs.at(i);
    Q_EMIT openRequested(ref.roomId, ref.eventId, ref.rootId);
}

void SavedMessagesController::openRoot(const QString &roomId,
                                       const QString &eventId)
{
    const int i = indexOf(roomId, eventId);
    if (i < 0 || m_refs.at(i).rootId.isEmpty()) return;
    Q_EMIT openRequested(roomId, m_refs.at(i).rootId, QString());
}

void SavedMessagesController::openRoom(const QString &roomId)
{
    for (const Ref &ref : std::as_const(m_refs)) {
        if (ref.roomId == roomId) {
            Q_EMIT openRequested(roomId, QString(), QString());
            return;
        }
    }
}

void SavedMessagesController::setReadStatePath(const QString &path)
{
    if (m_readStatePath == path)
        return;
    m_readStatePath = path;
    m_read.clear();
    m_readStateLoaded = false;
    loadReadState();
    emitChanged();
}

void SavedMessagesController::loadReadState()
{
    m_readStateLoaded = true;
    if (m_readStatePath.isEmpty())
        return;
    QFile file(m_readStatePath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.value(QStringLiteral("version")).toInt() != 1)
        return;
    for (const QJsonValue &value :
         root.value(QStringLiteral("entries")).toArray()) {
        const QJsonObject entry = value.toObject();
        const QString roomId = entry.value(QStringLiteral("room_id")).toString();
        const QString eventId = entry.value(QStringLiteral("event_id")).toString();
        if (m_read.size() >= kMaxReadMarks || !validId(roomId, QLatin1Char('!'))
            || !validId(eventId, QLatin1Char('$')))
            continue;
        m_read.insert(key(roomId, eventId));
    }
}

void SavedMessagesController::saveReadState()
{
    if (m_readStatePath.isEmpty())
        return;
    if (m_read.isEmpty()) {
        QFile::remove(m_readStatePath);
        return;
    }
    QJsonArray entries;
    for (const QString &id : std::as_const(m_read)) {
        const qsizetype split = id.indexOf(QChar(0x1f));
        if (split <= 0)
            continue;
        entries.append(QJsonObject{
            { QStringLiteral("room_id"), id.left(split) },
            { QStringLiteral("event_id"), id.mid(split + 1) },
        });
    }
    QDir().mkpath(QFileInfo(m_readStatePath).absolutePath());
    QSaveFile file(m_readStatePath);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject{
                    { QStringLiteral("version"), 1 },
                    { QStringLiteral("entries"), entries },
                }).toJson(QJsonDocument::Compact));
    file.commit();
}

void SavedMessagesController::forgetReadState(const QString &roomId,
                                              const QString &eventId)
{
    if (m_read.remove(key(roomId, eventId)))
        saveReadState();
}

bool SavedMessagesController::linkRead(const QString &roomId,
                                       const QString &eventId) const
{
    return m_read.contains(key(roomId, eventId));
}

void SavedMessagesController::setLinkRead(const QString &roomId,
                                          const QString &eventId, bool read)
{
    if (!m_readStateLoaded || indexOf(roomId, eventId) < 0)
        return;
    const QString id = key(roomId, eventId);
    if (m_read.contains(id) == read)
        return;
    if (read)
        m_read.insert(id);
    else
        m_read.remove(id);
    saveReadState();
    emitChanged();
}

bool SavedMessagesController::openLink(const QString &roomId,
                                       const QString &eventId)
{
    const int i = indexOf(roomId, eventId);
    if (i < 0 || m_refs.at(i).linkUrl.isEmpty())
        return false;
    return lightning::urls::openExternally(QUrl(m_refs.at(i).linkUrl));
}
