#include "models/ScheduledSendController.h"

#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "models/MentionTokenizer.h"

#include <QDateTime>
#include <QRegularExpression>
#include <QTimeZone>
#include <QUuid>

#include <algorithm>

namespace {
constexpr qint64 kMaxTimerMs = 24LL * 60 * 60 * 1000;

// The body keeps the composer's matrix.to links, so its mentions are exactly
// the links still in it; "@room" is plain text and survives only while typed.
int offsetForZoneId(const QString &timeZone, qint64 atMs)
{
    const QTimeZone zone(timeZone.toUtf8());
    if (zone.isValid())
        return zone.offsetFromUtc(QDateTime::fromMSecsSinceEpoch(atMs, zone));
    static const QRegularExpression fixed(
        QStringLiteral("^UTC([+-])(\\d{2}):(\\d{2})$"));
    const QRegularExpressionMatch match = fixed.match(timeZone);
    if (match.hasMatch()) {
        const int sign = match.captured(1) == QLatin1String("-") ? -1 : 1;
        return sign * (match.captured(2).toInt() * 3600
                       + match.captured(3).toInt() * 60);
    }
    return QDateTime::fromMSecsSinceEpoch(atMs).offsetFromUtc();
}

QStringList mentionsIn(const QString &body, const QStringList &previous)
{
    QStringList ids;
    for (const mention::MentionRef &ref : mention::recoverFromBody(body).refs)
        if (!ids.contains(ref.userId))
            ids.append(ref.userId);
    const QString room = QStringLiteral("@room");
    if (previous.contains(room) && body.contains(room))
        ids.append(room);
    return ids;
}
}

ScheduledSendController::ScheduledSendController(QObject *parent)
    : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] { fireDue(); });
}

void ScheduledSendController::setSettings(SettingsManager *settings)
{
    m_settings = settings;
}

void ScheduledSendController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    clearAll();
    m_serverScheduling = -1;
    Q_EMIT supportChanged();
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::delayedEventsSupportReceived, this,
            [this](bool supported, bool) {
        const int next = supported ? 1 : 0;
        if (next == m_serverScheduling)
            return;
        m_serverScheduling = next;
        Q_EMIT supportChanged();
    });
    connect(m_client, &MatrixClient::scheduledSendFinished, this,
            [this](quint64 opId, const QString &, bool ok,
                   const QString &delayId, const QString &category) {
        for (Entry &e : m_entries) {
            if (e.op == 0 || e.op != opId)
                continue;
            e.op = 0;
            if (ok && !delayId.isEmpty()) {
                e.delayId = delayId;
                e.status = QStringLiteral("pending");
                e.error.clear();
                applyDeferredChanges(e);
            } else if (category == QLatin1String("encrypted_unsupported")) {
                e.isVolatile = true;
                becomeLocal(e);
                e.error = tr("Kept in Lightning instead: the server cannot "
                             "hold an encrypted message.");
                armTimer();
            } else {
                e.status = QStringLiteral("failed");
                e.error = tr("The server refused to schedule this message.");
                e.cancelRequested = false;
                e.resubmitAfterCancel = false;
            }
            persist();
            Q_EMIT pendingChanged();
            return;
        }
    });
    connect(m_client, &MatrixClient::scheduledUpdateFinished, this,
            [this](quint64 opId, const QString &, const QString &action,
                   bool ok, const QString &category) {
        for (int i = 0; i < m_entries.size(); ++i) {
            Entry &e = m_entries[i];
            if (e.op == 0 || e.op != opId)
                continue;
            e.op = 0;
            if (action == QLatin1String("cancel")) {
                if (!ok) {
                    // Never resubmit after a failed cancel: the server may
                    // still hold (or have sent) the original, and a replacement
                    // would deliver it twice.
                    e.status = QStringLiteral("failed");
                    if (category == QLatin1String("not_found")) {
                        e.delayId.clear();
                        e.error = tr("The server no longer holds this message; it "
                                     "may already have been sent. Check the room "
                                     "before scheduling it again.");
                    } else {
                        e.error = tr("The server did not cancel this message.");
                    }
                    e.resubmitAfterCancel = false;
                    e.cancelRequested = false;
                    e.nextSendAtMs = -1;
                    e.hasNextText = false;
                } else if (e.resubmitAfterCancel) {
                    e.resubmitAfterCancel = false;
                    e.delayId.clear();
                    if (e.nextSendAtMs >= 0)
                        e.sendAtMs = e.nextSendAtMs;
                    if (e.hasNextText) {
                        e.body = e.nextBody;
                        e.html = e.nextHtml;
                        e.mentionIds = e.nextMentionIds;
                        e.txnId = QUuid::createUuid().toString(QUuid::WithoutBraces);
                    }
                    e.nextSendAtMs = -1;
                    e.hasNextText = false;
                    e.nextBody.clear();
                    e.nextHtml.clear();
                    e.nextMentionIds.clear();
                    e.status = QStringLiteral("pending");
                    e.error.clear();
                    submitServer(e);
                    if (e.mode == QLatin1String("local"))
                        armTimer();
                } else {
                    m_entries.removeAt(i);
                }
            } else if (action == QLatin1String("send")) {
                if (ok)
                    m_entries.removeAt(i);
                else {
                    e.status = QStringLiteral("failed");
                    e.error = tr("The server did not send this message.");
                }
            }
            persist();
            Q_EMIT pendingChanged();
            return;
        }
    });
    connect(m_client, &MatrixClient::roomSendFinished, this,
            [this](quint64 opId, const QString &, bool ok, const QString &category) {
        for (int i = 0; i < m_entries.size(); ++i) {
            Entry &e = m_entries[i];
            if (e.sendOp == 0 || e.sendOp != opId)
                continue;
            e.sendOp = 0;
            if (ok) {
                e.sendNowRequested = false;
                if (advanceRepeat(e))
                    armTimer();
                else
                    m_entries.removeAt(i);
            } else if ((category == QLatin1String("network")
                        || category == QLatin1String("rate_limited"))
                       && ++e.transientFailures < m_maxTransientFailures) {
                // Keep this occurrence pending; recurrence waits for acceptance.
                e.status = QStringLiteral("pending");
                e.retryAtMs = QDateTime::currentMSecsSinceEpoch() + m_retryDelayMs;
                e.error = tr("Not sent yet: the connection failed. Lightning "
                             "will try again.");
            } else if (category == QLatin1String("network")
                       || category == QLatin1String("rate_limited")
                       || category == QLatin1String("unknown")) {
                // It may have reached the room; saying "not sent" could be false.
                e.status = QStringLiteral("failed");
                e.error = tr("This message could not be sent. Check the room "
                             "before sending it again.");
            } else {
                e.status = QStringLiteral("failed");
                e.error = tr("The room did not accept this message. It was "
                             "not sent.");
            }
            persist();
            armTimer();
            Q_EMIT pendingChanged();
            return;
        }
    });
    connect(m_client, &MatrixClient::scheduledMediaPrepared, this,
            [this](quint64 opId, const QString &roomId, bool ok, bool encrypted,
                   const QString &content) {
        for (int i = 0; i < m_entries.size(); ++i) {
            Entry &e = m_entries[i];
            if (e.prepareOp == 0 || e.prepareOp != opId)
                continue;
            e.prepareOp = 0;
            // Content built for another room must never be sent here: its
            // file keys or plain media follow that room's encryption.
            if (!ok || content.isEmpty() || roomId != e.roomId) {
                m_entries.removeAt(i);
            } else {
                e.content = content;
                e.isVolatile = e.isVolatile || encrypted;
                if (e.mode == QLatin1String("server") && !e.isVolatile)
                    submitServer(e);
                else
                    becomeLocal(e);
            }
            persist();
            armTimer();
            Q_EMIT pendingChanged();
            return;
        }
    });
    connect(m_client, &MatrixClient::connectionStateChanged, this,
            [this](MatrixClient::ConnectionState state) {
        if (state == MatrixClient::Syncing)
            onConnected();
    });
    connect(m_client, &MatrixClient::homeserverReachable, this,
            &ScheduledSendController::onConnected);
    connect(m_client, &MatrixClient::loggedOut, this, [this] {
        clearAll();
        m_serverScheduling = -1;
        Q_EMIT supportChanged();
    });
}

QSet<QString> ScheduledSendController::roomsSending() const
{
    QSet<QString> rooms;
    // An entry still uploading holds the room too: it may be due first.
    for (const Entry &e : m_entries)
        if (e.sendOp != 0 || e.prepareOp != 0)
            rooms.insert(e.roomId);
    return rooms;
}

// A room whose earliest overdue entry waits to retry holds its later entries,
// so they never overtake it.
QHash<QString, qint64> ScheduledSendController::roomHolds(qint64 now) const
{
    QHash<QString, const Entry *> first;
    for (const Entry &e : m_entries) {
        if (e.mode != QLatin1String("local") || e.status != QLatin1String("pending")
            || e.sendAtMs > now)
            continue;
        const Entry *f = first.value(e.roomId);
        if (!f || e.sendAtMs < f->sendAtMs)
            first.insert(e.roomId, &e);
    }
    QHash<QString, qint64> holds;
    for (auto it = first.cbegin(); it != first.cend(); ++it)
        if (it.value()->retryAtMs > now)
            holds.insert(it.key(), it.value()->retryAtMs);
    return holds;
}

qint64 ScheduledSendController::dueAt(const Entry &e,
                                      const QHash<QString, qint64> &holds,
                                      qint64 now)
{
    const qint64 base = e.sendNowRequested ? now : e.sendAtMs;
    return qMax(qMax(base, e.retryAtMs), holds.value(e.roomId, 0));
}

bool ScheduledSendController::connected() const
{
    return m_client && m_client->syncRunning();
}

void ScheduledSendController::onConnected()
{
    load();
    if (!connected())
        return;
    for (Entry &e : m_entries)
        e.retryAtMs = 0;
    probeSupport();
    fireDue();
}

void ScheduledSendController::clearAll()
{
    m_entries.clear();
    m_loaded = false;
    m_timer.stop();
    Q_EMIT pendingChanged();
}

QVariantMap ScheduledSendController::bodySpecFor(const Entry &e) const
{
    if (e.html.isEmpty())
        return {};
    return QVariantMap{
        { QStringLiteral("format"), QStringLiteral("html") },
        { QStringLiteral("html"), e.html },
    };
}

bool ScheduledSendController::roomIsEncrypted(const QString &roomId) const
{
    if (!m_client)
        return true;
    const RoomInfo info = m_client->roomInfo(roomId);
    return info.encrypted || !info.encryptionKnown;
}

bool ScheduledSendController::wouldUseServer(const QString &roomId,
                                             const QString &threadRootId,
                                             const QString &replyToEventId) const
{
    return m_serverScheduling == 1 && !roomIsEncrypted(roomId)
        && threadRootId.isEmpty() && replyToEventId.isEmpty();
}

bool ScheduledSendController::busy(const Entry &e) const
{
    return e.op != 0 || e.sendOp != 0 || e.prepareOp != 0 || e.cancelRequested
        || e.status == QLatin1String("sending");
}

QString ScheduledSendController::localTimeZone() const
{
    return QString::fromUtf8(QTimeZone::systemTimeZoneId());
}

qint64 ScheduledSendController::nextOccurrenceFor(qint64 sendAtMs,
                                                  const QString &repeat,
                                                  const QString &timeZone) const
{
    return nextOccurrence(sendAtMs, repeat,
                          QDateTime::currentMSecsSinceEpoch(), timeZone,
                          offsetForZoneId(timeZone, sendAtMs));
}

qint64 ScheduledSendController::nextOccurrence(qint64 sendAtMs,
                                               const QString &repeat,
                                               qint64 nowMs,
                                               const QString &timeZone,
                                               int utcOffsetSeconds)
{
    if (repeat != QLatin1String("daily")
        && repeat != QLatin1String("weekly"))
        return sendAtMs;
    QTimeZone zone(timeZone.toUtf8());
    const bool local = timeZone.isEmpty()
        || timeZone == QString::fromUtf8(QTimeZone::systemTimeZoneId());
    if (!zone.isValid() && !local)
        zone = QTimeZone::fromSecondsAheadOfUtc(utcOffsetSeconds);
    QDateTime at = zone.isValid()
        ? QDateTime::fromMSecsSinceEpoch(sendAtMs, zone)
        : QDateTime::fromMSecsSinceEpoch(sendAtMs);
    const int days = repeat == QLatin1String("weekly") ? 7 : 1;
    do {
        at = at.addDays(days);
    } while (at.toMSecsSinceEpoch() <= nowMs);
    return at.toMSecsSinceEpoch();
}

bool ScheduledSendController::advanceRepeat(Entry &e)
{
    if (e.repeat != QLatin1String("daily")
        && e.repeat != QLatin1String("weekly"))
        return false;
    // Missed occurrences are skipped; the next occurrence is in the future.
    e.sendAtMs = nextOccurrence(e.sendAtMs, e.repeat,
                                QDateTime::currentMSecsSinceEpoch(),
                                e.timeZone, e.utcOffsetSeconds);
    e.status = QStringLiteral("pending");
    e.error.clear();
    e.txnId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    e.transientFailures = 0;
    e.retryAtMs = 0;
    e.sendOp = 0;
    return true;
}

QVariantMap ScheduledSendController::toMap(const Entry &e) const
{
    QString roomName;
    if (m_client)
        roomName = m_client->roomInfo(e.roomId).name;
    return QVariantMap{
        { QStringLiteral("id"), e.id },
        { QStringLiteral("roomId"), e.roomId },
        { QStringLiteral("roomName"), roomName.isEmpty() ? e.roomId : roomName },
        { QStringLiteral("body"), e.body },
        { QStringLiteral("html"), e.html },
        { QStringLiteral("sendAtMs"), e.sendAtMs },
        { QStringLiteral("mode"), e.mode },
        { QStringLiteral("repeat"), e.repeat },
        { QStringLiteral("timeZone"), e.timeZone },
        { QStringLiteral("utcOffsetSeconds"), e.utcOffsetSeconds },
        { QStringLiteral("status"), e.status },
        { QStringLiteral("busy"), busy(e) },
        { QStringLiteral("error"), e.error },
        { QStringLiteral("volatile"), e.isVolatile },
        { QStringLiteral("delayId"), e.delayId },
        { QStringLiteral("threadRootId"), e.threadRootId },
        { QStringLiteral("replyToEventId"), e.replyToEventId },
        { QStringLiteral("media"), e.mediaName },
        { QStringLiteral("uploading"), e.prepareOp != 0 },
    };
}

QVariantList ScheduledSendController::pending() const
{
    QList<Entry> sorted = m_entries;
    std::sort(sorted.begin(), sorted.end(),
              [](const Entry &a, const Entry &b) { return a.sendAtMs < b.sendAtMs; });
    QVariantList out;
    for (const Entry &e : sorted)
        out.append(toMap(e));
    return out;
}

int ScheduledSendController::pendingCount() const
{
    int n = 0;
    for (const Entry &e : m_entries)
        if (e.status == QLatin1String("pending"))
            ++n;
    return n;
}

QVariantList ScheduledSendController::pendingForRoom(const QString &roomId) const
{
    QVariantList out;
    for (const QVariant &v : pending())
        if (v.toMap().value(QStringLiteral("roomId")).toString() == roomId)
            out.append(v);
    return out;
}

ScheduledSendController::Entry *ScheduledSendController::find(const QString &id)
{
    for (Entry &e : m_entries)
        if (e.id == id)
            return &e;
    return nullptr;
}

int ScheduledSendController::indexOf(const QString &id) const
{
    for (int i = 0; i < m_entries.size(); ++i)
        if (m_entries.at(i).id == id)
            return i;
    return -1;
}

void ScheduledSendController::probeSupport()
{
    if (m_client)
        m_client->probeDelayedEvents();
}

void ScheduledSendController::persist()
{
    if (!m_settings)
        return;
    QVariantList rows;
    for (const Entry &e : m_entries) {
        if (e.isVolatile || (!e.mediaName.isEmpty() && e.content.isEmpty()))
            continue;
        QVariantMap m = toMap(e);
        m.remove(QStringLiteral("roomName"));
        m.remove(QStringLiteral("busy"));
        m.remove(QStringLiteral("uploading"));
        m.insert(QStringLiteral("mentionIds"), e.mentionIds);
        m.insert(QStringLiteral("txnId"), e.txnId);
        m.insert(QStringLiteral("retryAtMs"), e.retryAtMs);
        m.insert(QStringLiteral("transientFailures"), e.transientFailures);
        m.insert(QStringLiteral("repeat"), e.repeat);
        m.insert(QStringLiteral("timeZone"), e.timeZone);
        m.insert(QStringLiteral("utcOffsetSeconds"), e.utcOffsetSeconds);
        m.insert(QStringLiteral("sendNowRequested"), e.sendNowRequested);
        if (!e.content.isEmpty())
            m.insert(QStringLiteral("content"), e.content);
        rows.append(m);
    }
    m_settings->setScheduledSends(rows);
}

void ScheduledSendController::load()
{
    if (m_loaded || !m_settings)
        return;
    m_loaded = true;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const QVariantList rows = m_settings->scheduledSends();
    bool changed = false;
    for (const QVariant &v : rows) {
        const QVariantMap m = v.toMap();
        Entry e;
        e.id = m.value(QStringLiteral("id")).toString();
        e.roomId = m.value(QStringLiteral("roomId")).toString();
        e.body = m.value(QStringLiteral("body")).toString();
        e.html = m.value(QStringLiteral("html")).toString();
        e.mentionIds = m.value(QStringLiteral("mentionIds")).toStringList();
        e.threadRootId = m.value(QStringLiteral("threadRootId")).toString();
        e.replyToEventId = m.value(QStringLiteral("replyToEventId")).toString();
        e.sendAtMs = m.value(QStringLiteral("sendAtMs")).toLongLong();
        e.mode = m.value(QStringLiteral("mode")).toString();
        e.status = m.value(QStringLiteral("status")).toString();
        e.error = m.value(QStringLiteral("error")).toString();
        e.delayId = m.value(QStringLiteral("delayId")).toString();
        e.mediaName = m.value(QStringLiteral("media")).toString();
        e.content = m.value(QStringLiteral("content")).toString();
        e.txnId = m.value(QStringLiteral("txnId"), e.id).toString();
        e.retryAtMs = m.value(QStringLiteral("retryAtMs")).toLongLong();
        e.transientFailures = m.value(QStringLiteral("transientFailures")).toInt();
        e.repeat = m.value(QStringLiteral("repeat")).toString();
        e.timeZone = m.value(QStringLiteral("timeZone")).toString();
        e.utcOffsetSeconds = m.value(QStringLiteral("utcOffsetSeconds")).toInt();
        e.sendNowRequested = m.value(QStringLiteral("sendNowRequested")).toBool();
        if (e.timeZone.isEmpty())
            e.timeZone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
        if (!m.contains(QStringLiteral("utcOffsetSeconds")))
            e.utcOffsetSeconds =
                QDateTime::fromMSecsSinceEpoch(e.sendAtMs).offsetFromUtc();
        if (e.repeat != QLatin1String("daily")
            && e.repeat != QLatin1String("weekly"))
            e.repeat.clear();
        if (!e.repeat.isEmpty()) {
            // A repeating entry is always local: a server-held delay cannot be
            // listed or rescheduled after delivery.
            e.mode = QStringLiteral("local");
            e.delayId.clear();
        }
        if (e.id.isEmpty() || e.roomId.isEmpty()
            || (e.mediaName.isEmpty() ? e.body.isEmpty() : e.content.isEmpty()))
            continue;
        if (e.mode == QLatin1String("server")) {
            if (e.delayId.isEmpty()) {
                // Persisted before the server answered and never confirmed: it
                // may or may not exist and cannot be cancelled. Reported, never
                // resubmitted on a guess.
                if (e.status != QLatin1String("failed")) {
                    e.status = QStringLiteral("failed");
                    e.error = tr("Lightning closed before the server confirmed "
                                 "this message. Check the room before "
                                 "scheduling it again.");
                    changed = true;
                }
            } else if (e.sendAtMs + kServerRetireGraceMs < now) {
                changed = true;
                continue;
            }
        } else if (e.status == QLatin1String("sending")) {
            e.status = QStringLiteral("failed");
            e.error = tr("Lightning closed while sending this. Check the room "
                         "before sending it again.");
            changed = true;
        }
        m_entries.append(e);
    }
    if (changed)
        persist();
    armTimer();
    Q_EMIT pendingChanged();
}

ScheduledSendController::Entry ScheduledSendController::newEntry(
    const QString &roomId, const QString &threadRootId,
    const QString &replyToEventId, qint64 sendAtMs) const
{
    Entry e;
    e.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    e.txnId = e.id;
    e.roomId = roomId;
    e.threadRootId = threadRootId;
    e.replyToEventId = replyToEventId;
    e.sendAtMs = sendAtMs;
    e.timeZone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    e.isVolatile = roomIsEncrypted(roomId);
    e.status = QStringLiteral("pending");
    e.mode = wouldUseServer(roomId, threadRootId, replyToEventId)
        ? QStringLiteral("server")
        : QStringLiteral("local");
    return e;
}

QString ScheduledSendController::schedule(const QVariantMap &message,
                                          qint64 sendAtMs)
{
    if (!m_client)
        return {};
    load();
    const QString roomId = message.value(QStringLiteral("roomId")).toString();
    const QString body = message.value(QStringLiteral("body")).toString().trimmed();
    const QVariantList media = message.value(QStringLiteral("media")).toList();
    QString repeat = message.value(QStringLiteral("repeat")).toString();
    if (repeat != QLatin1String("daily") && repeat != QLatin1String("weekly"))
        repeat.clear();
    QString timeZone = message.value(QStringLiteral("timeZone")).toString();
    if (timeZone.isEmpty())
        timeZone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    const int utcOffsetSeconds = offsetForZoneId(timeZone, sendAtMs);
    // A repeating attachment would re-send the same file on every occurrence;
    // only text has a reviewable repeated schedule.
    if (!repeat.isEmpty() && !media.isEmpty())
        return {};
    if (roomId.isEmpty() || (body.isEmpty() && media.isEmpty()))
        return {};
    // Attachments are already uploading, so refusing here would lose them: a
    // deadline passed meanwhile just fires at once.
    if (media.isEmpty()
        && (sendAtMs <= QDateTime::currentMSecsSinceEpoch()
            || m_entries.size() >= kMaxEntries))
        return {};
    QString firstId;
    // A millisecond apart, so the server keeps tray order with the text last;
    // the local queue sends one entry per room at a time (fireDue).
    qint64 at = sendAtMs;
    for (const QVariant &v : media) {
        const QVariantMap m = v.toMap();
        Entry e = newEntry(roomId, m.value(QStringLiteral("threadRootId")).toString(),
                           m.value(QStringLiteral("replyToEventId")).toString(), at++);
        e.prepareOp = m.value(QStringLiteral("op")).toULongLong();
        e.mediaName = m.value(QStringLiteral("fileName")).toString();
        e.body = m.value(QStringLiteral("caption")).toString();
        e.repeat = repeat;
        e.timeZone = timeZone;
        e.utcOffsetSeconds = utcOffsetSeconds;
        if (!repeat.isEmpty()) {
            e.mode = QStringLiteral("local");
            e.isVolatile = roomIsEncrypted(roomId);
        }
        if (e.prepareOp == 0)
            continue;
        if (e.mediaName.isEmpty())
            e.mediaName = tr("Attachment");
        m_entries.append(e);
        if (firstId.isEmpty())
            firstId = e.id;
    }
    if (!body.isEmpty()) {
        Entry e = newEntry(roomId,
                           message.value(QStringLiteral("threadRootId")).toString(),
                           message.value(QStringLiteral("replyToEventId")).toString(),
                           at);
        e.body = body;
        e.html = message.value(QStringLiteral("html")).toString();
        e.mentionIds = message.value(QStringLiteral("mentionIds")).toStringList();
        e.repeat = repeat;
        e.timeZone = timeZone;
        e.utcOffsetSeconds = utcOffsetSeconds;
        if (!repeat.isEmpty()) {
            // The server holds one delayed event with no handle after delivery,
            // so it cannot carry the next occurrence.
            e.mode = QStringLiteral("local");
            e.isVolatile = roomIsEncrypted(roomId);
        }
        m_entries.append(e);
        if (e.mode == QLatin1String("server"))
            submitServer(m_entries.last());
        if (firstId.isEmpty())
            firstId = e.id;
    }
    persist();
    armTimer();
    Q_EMIT pendingChanged();
    return firstId;
}

void ScheduledSendController::becomeLocal(Entry &e)
{
    e.mode = QStringLiteral("local");
    e.status = QStringLiteral("pending");
    e.delayId.clear();
    e.op = 0;
    e.cancelRequested = false;
    e.resubmitAfterCancel = false;
    e.nextSendAtMs = -1;
    e.hasNextText = false;
    e.nextBody.clear();
    e.nextHtml.clear();
    e.nextMentionIds.clear();
}

void ScheduledSendController::submitServer(Entry &e)
{
    const qint64 delay = e.sendAtMs - QDateTime::currentMSecsSinceEpoch();
    if (delay <= 0 || !m_client) {
        becomeLocal(e);
        return;
    }
    const quint64 op = e.content.isEmpty()
        ? m_client->scheduleMessage(e.roomId, e.body, bodySpecFor(e), e.mentionIds,
                                    delay)
        : m_client->scheduleContent(e.roomId, e.content, delay);
    if (op == 0) {
        becomeLocal(e);
        return;
    }
    e.op = op;
}

void ScheduledSendController::beginServerCancel(Entry &e)
{
    const quint64 op = m_client
        ? m_client->updateScheduledMessage(e.delayId, QStringLiteral("cancel"))
        : 0;
    if (op == 0) {
        e.status = QStringLiteral("failed");
        e.error = tr("The server could not be asked to cancel this message.");
        e.resubmitAfterCancel = false;
        e.cancelRequested = false;
        return;
    }
    e.op = op;
    e.status = QStringLiteral("sending");
}

void ScheduledSendController::applyDeferredChanges(Entry &e)
{
    if (e.cancelRequested) {
        e.cancelRequested = false;
        e.resubmitAfterCancel = false;
        beginServerCancel(e);
        return;
    }
    if (e.nextSendAtMs >= 0 || e.hasNextText) {
        e.resubmitAfterCancel = true;
        beginServerCancel(e);
    }
}

void ScheduledSendController::cancel(const QString &id)
{
    Entry *e = find(id);
    if (!e)
        return;
    // While uploading nothing is scheduled anywhere yet.
    if (e->prepareOp == 0 && e->mode == QLatin1String("server")) {
        if (e->op != 0 && e->delayId.isEmpty()) {
            e->cancelRequested = true;
            e->status = QStringLiteral("sending");
            Q_EMIT pendingChanged();
            return;
        }
        if (busy(*e))
            return;
        if (!e->delayId.isEmpty()) {
            e->resubmitAfterCancel = false;
            beginServerCancel(*e);
            persist();
            Q_EMIT pendingChanged();
            return;
        }
    } else if (e->sendOp != 0) {
        return;
    }
    m_entries.removeIf([&id](const Entry &x) { return x.id == id; });
    persist();
    armTimer();
    Q_EMIT pendingChanged();
}

void ScheduledSendController::sendNow(const QString &id)
{
    Entry *e = find(id);
    if (!e || busy(*e))
        return;
    if (e->mode == QLatin1String("server") && !e->delayId.isEmpty() && m_client) {
        const quint64 op = m_client->updateScheduledMessage(e->delayId,
                                                            QStringLiteral("send"));
        if (op != 0) {
            e->op = op;
            e->status = QStringLiteral("sending");
            Q_EMIT pendingChanged();
            return;
        }
        // The server holds this message and is unreachable. Falling through to
        // the local queue would clear delayId, losing the only handle to an
        // event the server will still send at its deadline (double delivery,
        // and no way to cancel). Refuse and keep the delay id; the schedule is
        // still live.
        e->error = tr("Lightning could not reach the server to send this now. "
                      "It is still scheduled.");
        Q_EMIT pendingChanged();
        return;
    }
    if (e->mode == QLatin1String("server"))
        becomeLocal(*e);
    // Send now sends this occurrence; a repeat keeps its future schedule.
    e->sendNowRequested = true;
    e->status = QStringLiteral("pending");
    e->error.clear();
    persist();
    dispatchLocal(*e);
}

void ScheduledSendController::reschedule(const QString &id, qint64 sendAtMs)
{
    Entry *e = find(id);
    if (!e || sendAtMs <= QDateTime::currentMSecsSinceEpoch())
        return;
    if (e->mode == QLatin1String("server")) {
        if (e->op != 0 && e->delayId.isEmpty()) {
            e->nextSendAtMs = sendAtMs;
            Q_EMIT pendingChanged();
            return;
        }
        if (busy(*e))
            return;
        if (!e->delayId.isEmpty()) {
            e->nextSendAtMs = sendAtMs;
            e->resubmitAfterCancel = true;
            beginServerCancel(*e);
            persist();
            Q_EMIT pendingChanged();
            return;
        }
        becomeLocal(*e);
    } else if (e->sendOp != 0) {
        return;
    }
    e->sendAtMs = sendAtMs;
    e->sendNowRequested = false;
    e->status = QStringLiteral("pending");
    e->error.clear();
    persist();
    armTimer();
    Q_EMIT pendingChanged();
}

void ScheduledSendController::updateText(const QString &id, const QString &body,
                                         const QString &html)
{
    Entry *e = find(id);
    if (!e || !e->mediaName.isEmpty() || body.trimmed().isEmpty())
        return;
    const QString trimmed = body.trimmed();
    const QStringList mentionIds = mentionsIn(trimmed, e->mentionIds);
    if (e->mode == QLatin1String("server")) {
        if (e->op != 0 && e->delayId.isEmpty()) {
            e->hasNextText = true;
            e->nextBody = trimmed;
            e->nextHtml = html;
            e->nextMentionIds = mentionIds;
            Q_EMIT pendingChanged();
            return;
        }
        if (busy(*e))
            return;
        if (!e->delayId.isEmpty()) {
            e->hasNextText = true;
            e->nextBody = trimmed;
            e->nextHtml = html;
            e->nextMentionIds = mentionIds;
            e->resubmitAfterCancel = true;
            beginServerCancel(*e);
            persist();
            Q_EMIT pendingChanged();
            return;
        }
        becomeLocal(*e);
    } else if (e->sendOp != 0) {
        return;
    }
    if (e->body != trimmed || e->html != html || e->mentionIds != mentionIds) {
        e->txnId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        e->transientFailures = 0;
    }
    e->body = trimmed;
    e->html = html;
    e->mentionIds = mentionIds;
    persist();
    Q_EMIT pendingChanged();
}

void ScheduledSendController::armTimer()
{
    m_timer.stop();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 earliest = -1;
    const QSet<QString> sending = roomsSending();
    // Offline, local entries wait for the Syncing transition (fireDue), not a timer.
    const bool online = connected();
    const QHash<QString, qint64> holds = roomHolds(now);
    for (const Entry &e : m_entries) {
        qint64 at = -1;
        if (e.prepareOp != 0 || (e.sendOp == 0 && sending.contains(e.roomId)))
            continue;
        if (online && e.mode == QLatin1String("local")
            && e.status == QLatin1String("pending"))
            at = dueAt(e, holds, now);
        else if (e.mode == QLatin1String("server") && !e.delayId.isEmpty()
                 && e.status == QLatin1String("pending"))
            at = e.sendAtMs + kServerRetireGraceMs;
        if (at < 0)
            continue;
        if (earliest < 0 || at < earliest)
            earliest = at;
    }
    if (earliest < 0)
        return;
    m_timer.start(static_cast<int>(qBound<qint64>(0, earliest - now, kMaxTimerMs)));
}

void ScheduledSendController::fireDue()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool retired = false;
    for (int i = m_entries.size() - 1; i >= 0; --i) {
        const Entry &e = m_entries.at(i);
        if (e.mode == QLatin1String("server") && !e.delayId.isEmpty()
            && e.status == QLatin1String("pending") && e.op == 0
            && e.sendAtMs + kServerRetireGraceMs < now) {
            m_entries.removeAt(i);
            retired = true;
        }
    }
    if (retired) {
        persist();
        Q_EMIT pendingChanged();
    }
    if (!connected()) {
        armTimer();
        return;
    }
    // One send per room at a time, earliest deadline first (ties keep creation
    // order), so entries due together leave in the order the list shows.
    QSet<QString> sending = roomsSending();
    QSet<QString> tried;
    const QHash<QString, qint64> holds = roomHolds(now);
    for (;;) {
        int next = -1;
        for (int i = 0; i < m_entries.size(); ++i) {
            const Entry &e = m_entries.at(i);
            if (e.mode == QLatin1String("local") && e.status == QLatin1String("pending")
                && dueAt(e, holds, now) <= now && !sending.contains(e.roomId)
                && !tried.contains(e.id)
                && (next < 0 || e.sendAtMs < m_entries.at(next).sendAtMs))
                next = i;
        }
        if (next < 0)
            break;
        const QString id = m_entries.at(next).id;
        const QString roomId = m_entries.at(next).roomId;
        tried.insert(id);
        dispatchLocal(m_entries[next]);
        const int at = indexOf(id);
        if (at >= 0 && m_entries.at(at).sendOp != 0)
            sending.insert(roomId);
    }
    armTimer();
}

void ScheduledSendController::dispatchLocal(Entry &e)
{
    if (!m_client || e.sendOp != 0 || e.prepareOp != 0)
        return;
    if (e.status != QLatin1String("pending") && e.status != QLatin1String("failed"))
        return;
    if (!connected()) {
        e.error = tr("Waiting for the connection.");
        Q_EMIT pendingChanged();
        return;
    }
    e.status = QStringLiteral("sending");
    e.error.clear();
    persist();
    Q_EMIT pendingChanged();
    if (!e.content.isEmpty()) {
        e.sendOp = m_client->sendRoomContent(e.roomId, e.content, e.txnId);
        if (e.sendOp == 0) {
            e.status = QStringLiteral("failed");
            e.error = tr("The attachment could not be sent.");
            persist();
            Q_EMIT pendingChanged();
        }
        return;
    }
    const QVariantMap spec = bodySpecFor(e);
    const quint64 op = m_client->sendRoomMessage(e.roomId, e.body, spec, e.mentionIds,
                                                 e.replyToEventId, e.threadRootId, e.txnId);
    if (op != 0) {
        e.sendOp = op;
        return;
    }
    // Backends without the room-level send (mock / HTTP) use the timeline
    // sends, which report nothing back.
    if (!e.threadRootId.isEmpty())
        m_client->sendThreadReplyTo(e.roomId, e.threadRootId, e.replyToEventId,
                                    e.body, e.mentionIds, spec);
    else if (!e.replyToEventId.isEmpty())
        m_client->sendReply(e.roomId, e.replyToEventId, e.body, e.mentionIds, spec);
    else
        m_client->sendTextMessage(e.roomId, e.body, e.mentionIds, spec);
    const QString id = e.id;
    const int remaining = indexOf(id);
    if (remaining >= 0)
        m_entries[remaining].sendNowRequested = false;
    if (remaining >= 0 && !advanceRepeat(m_entries[remaining]))
        m_entries.removeAt(remaining);
    persist();
    armTimer();
    Q_EMIT pendingChanged();
}
