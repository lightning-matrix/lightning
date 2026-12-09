#pragma once

#include "matrix/TimelineEvent.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>

// Synthetic payloads for redaction-staleness tests: show an item, redact it,
// then deliver an older page, search or decryption answer.
namespace redaction_fixture {

inline const QString kRoom = QStringLiteral("!redaction-fixture:example.org");
inline const QString kOtherRoom =
    QStringLiteral("!redaction-fixture-other:example.org");
inline const QString kEvent = QStringLiteral("$redaction-fixture:example.org");
inline const QString kOlderEvent =
    QStringLiteral("$redaction-fixture-older:example.org");
inline const QString kSender =
    QStringLiteral("@redaction-fixture:example.org");
inline constexpr qint64 kTimestampMs = 1700000000000;

inline TimelineEvent event(const QString &eventId = kEvent,
                           const QString &body = QStringLiteral("fixture body"),
                           const QString &roomId = kRoom)
{
    TimelineEvent e;
    e.eventId = eventId;
    e.roomId = roomId;
    e.sender = kSender;
    e.senderDisplayName = QStringLiteral("Fixture sender");
    e.body = body;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(kTimestampMs);
    return e;
}

inline QJsonObject item(const QString &eventId = kEvent,
                        const QString &body = QStringLiteral("fixture body"),
                        bool redacted = false)
{
    return QJsonObject{
        { QStringLiteral("item_id"), eventId },
        { QStringLiteral("kind"), QStringLiteral("event") },
        { QStringLiteral("event_id"), eventId },
        { QStringLiteral("sender"), kSender },
        { QStringLiteral("msgtype"), QStringLiteral("m.text") },
        { QStringLiteral("body"), body },
        { QStringLiteral("timestamp_ms"), double(kTimestampMs) },
        { QStringLiteral("redacted"), redacted },
    };
}

inline QJsonObject timelineReset(const QString &roomId, const QJsonArray &items,
                                 quint64 generation = 1)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("timeline_reset") },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("room_generation"), double(generation) },
        { QStringLiteral("items"), items },
    };
}

inline QJsonObject timelineDiff(const QString &roomId, quint64 generation,
                                const QString &op, int index,
                                const QJsonObject &changed)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("timeline_diff") },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("room_generation"), double(generation) },
        { QStringLiteral("op"), op },
        { QStringLiteral("index"), index },
        { QStringLiteral("item"), changed },
    };
}

inline QJsonObject redaction(const QString &eventId = kEvent,
                             const QString &roomId = kRoom)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("event_redacted") },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("redacts"), eventId },
        { QStringLiteral("redaction_event_id"),
          eventId + QStringLiteral("-redaction") },
    };
}

inline QJsonObject decryption(const QJsonObject &payload,
                              const QString &roomId = kRoom)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("event_decrypted") },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("event"), payload },
    };
}

inline QVariantMap searchHit(const QString &eventId = kEvent,
                             const QString &body = QStringLiteral("fixture body"),
                             const QString &roomId = kRoom)
{
    return QVariantMap{
        { QStringLiteral("roomId"), roomId },
        { QStringLiteral("eventId"), eventId },
        { QStringLiteral("sender"), kSender },
        { QStringLiteral("senderDisplayName"),
          QStringLiteral("Fixture sender") },
        { QStringLiteral("timestampMs"), kTimestampMs },
        { QStringLiteral("msgtype"), QStringLiteral("m.text") },
        { QStringLiteral("body"), body },
    };
}

}
