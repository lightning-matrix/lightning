#include "ai/AiResultStore.h"

#include <QStringList>

namespace lightning::ai {

namespace {

constexpr int kMaxEntries = 200;
constexpr qint64 kMaxTextBytes = 4 * 1024 * 1024;

} // namespace

QString AiResultStore::keyFor(const JobSource &source, Capability capability,
                              const QString &paramsKey)
{
    QStringList eventIds = source.eventIds;
    eventIds.sort();
    return source.accountId + QChar(0x1f) + source.roomId + QChar(0x1f)
        + eventIds.join(QChar(0x1e)) + QChar(0x1f) + capabilityId(capability)
        + QChar(0x1f) + paramsKey + QChar(0x1f) + source.threadRootId
        + QChar(0x1f) + source.paneId;
}

qint64 AiResultStore::textBytesOf(const JobResult &result)
{
    qint64 bytes = result.text.toUtf8().size();
    for (const Segment &segment : result.segments)
        bytes += segment.text.toUtf8().size();
    return bytes;
}

void AiResultStore::put(const JobResult &result, const QString &paramsKey)
{
    const QString key = keyFor(result.source, result.capability, paramsKey);

    auto existing = m_entries.find(key);
    if (existing != m_entries.end()) {
        m_textBytes -= existing->bytes;
        m_entries.erase(existing);
    }

    Entry entry;
    entry.result = result;
    entry.bytes = textBytesOf(result);
    entry.used = ++m_clock;
    m_entries.insert(key, entry);
    m_textBytes += entry.bytes;
    evict();
}

std::optional<JobResult> AiResultStore::get(const QString &accountId,
                                            const QString &roomId,
                                            const QStringList &eventIds,
                                            Capability capability,
                                            const QString &paramsKey,
                                            const QString &viewRootId,
                                            const QString &paneId)
{
    JobSource source;
    source.accountId = accountId;
    source.roomId = roomId;
    source.eventIds = eventIds;
    source.threadRootId = viewRootId;
    source.paneId = paneId;

    const QString key = keyFor(source, capability, paramsKey);
    auto it = m_entries.find(key);
    if (it == m_entries.end())
        return std::nullopt;
    it->used = ++m_clock;
    return it->result;
}

void AiResultStore::removeEvent(const QString &roomId, const QString &eventId)
{
    const auto keys = m_entries.keys();
    for (const QString &key : keys) {
        auto it = m_entries.find(key);
        if (it == m_entries.end())
            continue;
        if (it->result.source.roomId == roomId
            && it->result.source.eventIds.contains(eventId)) {
            m_textBytes -= it->bytes;
            m_entries.erase(it);
        }
    }
}

void AiResultStore::removeEventCapability(const QString &roomId,
                                          const QString &eventId,
                                          Capability capability)
{
    const auto keys = m_entries.keys();
    for (const QString &key : keys) {
        auto it = m_entries.find(key);
        if (it == m_entries.end())
            continue;
        if (it->result.capability == capability
            && it->result.source.roomId == roomId
            && it->result.source.eventIds.contains(eventId)) {
            m_textBytes -= it->bytes;
            m_entries.erase(it);
        }
    }
}

void AiResultStore::removeEventViewCapability(const QString &accountId,
                                              const QString &roomId,
                                              const QString &eventId,
                                              Capability capability,
                                              const QString &viewRootId,
                                              const QString &paneId)
{
    const QString key = keyFor(JobSource{ accountId, 0, roomId, viewRootId,
                                          { eventId }, {}, {}, paneId },
                               capability, {});
    auto it = m_entries.find(key);
    if (it == m_entries.end())
        return;
    m_textBytes -= it->bytes;
    m_entries.erase(it);
}

void AiResultStore::removeEventView(const QString &roomId,
                                    const QString &eventId,
                                    const QString &viewRootId)
{
    const auto keys = m_entries.keys();
    for (const QString &key : keys) {
        auto it = m_entries.find(key);
        if (it == m_entries.end())
            continue;
        if (it->result.source.roomId == roomId
            && it->result.source.threadRootId == viewRootId
            && it->result.source.eventIds.contains(eventId)) {
            m_textBytes -= it->bytes;
            m_entries.erase(it);
        }
    }
}

void AiResultStore::removeRoom(const QString &roomId)
{
    const auto keys = m_entries.keys();
    for (const QString &key : keys) {
        auto it = m_entries.find(key);
        if (it != m_entries.end() && it->result.source.roomId == roomId) {
            m_textBytes -= it->bytes;
            m_entries.erase(it);
        }
    }
}

void AiResultStore::clearAccount(const QString &accountId)
{
    const auto keys = m_entries.keys();
    for (const QString &key : keys) {
        auto it = m_entries.find(key);
        if (it != m_entries.end() && it->result.source.accountId == accountId) {
            m_textBytes -= it->bytes;
            m_entries.erase(it);
        }
    }
}

void AiResultStore::clearAll()
{
    m_entries.clear();
    m_textBytes = 0;
}

void AiResultStore::evict()
{
    while (!m_entries.isEmpty()
           && (m_entries.size() > kMaxEntries || m_textBytes > kMaxTextBytes)) {
        auto oldest = m_entries.begin();
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
            if (it->used < oldest->used)
                oldest = it;
        }
        m_textBytes -= oldest->bytes;
        m_entries.erase(oldest);
    }
}

} // namespace lightning::ai
