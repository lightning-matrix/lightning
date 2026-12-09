#pragma once

#include "ai/AiTypes.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <optional>

namespace lightning::ai {

class AiResultStore
{
public:
    void put(const JobResult &result, const QString &paramsKey = {});
    std::optional<JobResult> get(const QString &accountId, const QString &roomId,
                                 const QStringList &eventIds, Capability capability,
                                 const QString &paramsKey = {},
                                 const QString &viewRootId = {},
                                 const QString &paneId = {});

    void removeEvent(const QString &roomId, const QString &eventId);
    void removeEventCapability(const QString &roomId, const QString &eventId,
                               Capability capability);
    void removeEventView(const QString &roomId, const QString &eventId,
                         const QString &viewRootId);
    void removeEventViewCapability(const QString &accountId, const QString &roomId,
                                   const QString &eventId,
                                   Capability capability,
                                   const QString &viewRootId,
                                   const QString &paneId);
    void removeRoom(const QString &roomId);
    void clearAccount(const QString &accountId);
    void clearAll();

    int size() const { return int(m_entries.size()); }
    qint64 textBytes() const { return m_textBytes; }

private:
    struct Entry {
        JobResult result;
        qint64 bytes = 0;
        quint64 used = 0;
    };

    static QString keyFor(const JobSource &source, Capability capability,
                          const QString &paramsKey);
    static qint64 textBytesOf(const JobResult &result);
    void evict();

    QHash<QString, Entry> m_entries;
    qint64 m_textBytes = 0;
    quint64 m_clock = 0;
};

} // namespace lightning::ai
