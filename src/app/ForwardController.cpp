#include "app/ForwardController.h"

#include <QDateTime>
#include <QLocale>
#include <QMimeDatabase>
#include <QRegularExpression>

#include <QBuffer>

#include <algorithm>
#include <cstring>
#include <utility>
#include <QImageReader>
#include <QSize>

#include "matrix/EventPreview.h"
#include "matrix/Permalink.h"
#include "models/MessageHtml.h"
#include "models/SendSerial.h"
#include "matrix/MatrixClient.h"
#include "media/ImageFormatSupport.h"
#include "media/ImageMetadataSize.h"
#include "media/MediaBridge.h"

namespace {
constexpr int kMaxSelected = 50;
// Attachment bytes handed to the backend and not yet taken by a send queue.
constexpr qint64 kMaxInFlightBytes = 64 * 1024 * 1024;

// A typed "@room" in a caption notifies the target room, unlike in a forwarded
// text; the word joiner keeps it readable but inert.
QString withoutRoomPing(QString text)
{
    return text.replace(QLatin1String("@room"), QStringLiteral("@\u2060room"));
}
}

ForwardController::ForwardController(QObject *parent)
    : QObject(parent)
{
}

void ForwardController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    onSessionGone();
    if (m_client) {
        connect(m_client, &MatrixClient::loggedOut, this,
                &ForwardController::onSessionGone);
        connect(m_client, &MatrixClient::sendsAbandoned, this,
                &ForwardController::onSessionGone);
        connect(m_client, &MatrixClient::attachmentQueueFinished, this,
                &ForwardController::onAttachmentQueueFinished);
        connect(m_client, &MatrixClient::roomSendFinished, this,
                &ForwardController::onRoomSendFinished);
        connect(m_client, &MatrixClient::roomsChanged, this, [this]() {
            if (!m_sourceRoomId.isEmpty() && (m_selectionActive || m_selecting))
                Q_EMIT changed();
        });
    }
}

void ForwardController::setMediaBridge(MediaBridge *bridge)
{
    if (m_mediaBridge == bridge)
        return;
    if (m_mediaBridge)
        m_mediaBridge->disconnect(this);
    m_mediaBridge = bridge;
    if (m_mediaBridge) {
        connect(m_mediaBridge, &MediaBridge::mediaBytesForStar, this,
                &ForwardController::onMediaBytesForStar);
    }
}

bool ForwardController::snapshotIsMedia(const QVariantMap &snapshot)
{
    return snapshot.value(QStringLiteral("isImage")).toBool()
        || snapshot.value(QStringLiteral("isVideo")).toBool()
        || snapshot.value(QStringLiteral("isAudio")).toBool()
        || snapshot.value(QStringLiteral("isSticker")).toBool()
        || snapshot.value(QStringLiteral("isFile")).toBool();
}

bool ForwardController::captionHasSpoiler(const QVariantMap &snapshot)
{
    return !mediaCaption(snapshot).isEmpty() && snapshotHasTextSpoiler(snapshot);
}

QString ForwardController::refusalFor(const QVariantMap &snapshot)
{
    const auto flag = [&snapshot](const char *name) {
        return snapshot.value(QLatin1String(name)).toBool();
    };
    if (flag("redacted"))
        return tr("This message was deleted.");
    if (flag("undecryptable"))
        return tr("This message couldn't be decrypted.");
    if (flag("isLocalEcho"))
        return tr("This message hasn't been sent yet.");
    if (flag("isPoll"))
        return tr("Polls can't be forwarded.");
    if (flag("isLocation"))
        return tr("Locations can't be forwarded yet.");
    if (flag("isGallery"))
        return tr("Albums can't be forwarded yet.");
    if (flag("isVirtual") || flag("isCallEvent"))
        return tr("This message can't be forwarded.");
    if (snapshotIsMedia(snapshot)) {
        const QString available = QStringLiteral("mediaSourceAvailable");
        if (snapshot.value(QStringLiteral("mediaKey")).toString().isEmpty()
            || (snapshot.contains(available) && !snapshot.value(available).toBool()))
            return tr("This attachment isn't available.");
        if (captionHasSpoiler(snapshot))
            return tr("Spoilers can't be forwarded.");
        return {};
    }
    if (snapshotHasTextSpoiler(snapshot))
        return tr("Spoilers can't be forwarded.");
    if (matrix::preview::stripReplyFallback(
            snapshot.value(QStringLiteral("body")).toString()).trimmed().isEmpty())
        return tr("Nothing to send.");
    return {};
}

QVariantList ForwardController::blockedMessages() const
{
    QVariantList blocked;
    for (const QVariant &value : m_selectionSnapshots) {
        const QVariantMap snapshot = value.toMap();
        const QString reason = refusalFor(snapshot);
        if (reason.isEmpty())
            continue;
        blocked.append(QVariantMap{
            { QStringLiteral("eventId"), snapshot.value(QStringLiteral("eventId")) },
            { QStringLiteral("preview"), buildPreview(snapshot) },
            { QStringLiteral("message"), reason },
        });
    }
    return blocked;
}

// The model's sanitized formattedBody drops data-mx-spoiler and marks a
// spoiler with a spoiler:toggle anchor instead; raw snapshots keep the span.
bool ForwardController::snapshotHasTextSpoiler(const QVariantMap &snapshot)
{
    const auto hasMarker = [](const QString &html) {
        return html.contains(QLatin1String("data-mx-spoiler"),
                             Qt::CaseInsensitive)
            || html.contains(QLatin1String("href=\"spoiler:toggle\""),
                             Qt::CaseInsensitive);
    };
    return hasMarker(snapshot.value(QStringLiteral("formattedBody")).toString())
        || hasMarker(snapshot.value(QStringLiteral("forwardHtml")).toString());
}

// MSC2530: without a separate file name the body is the file name. Bridges
// also send captions that way, so only a body shaped like one counts.
QString ForwardController::mediaFileName(const QVariantMap &snapshot)
{
    const QString name =
        snapshot.value(QStringLiteral("mediaFilename")).toString().trimmed();
    if (!name.isEmpty()
        || !snapshot.value(QStringLiteral("formattedBody")).toString().isEmpty())
        return name;
    const QString body =
        snapshot.value(QStringLiteral("body")).toString().trimmed();
    if (body.isEmpty() || body.size() > 255 || body.contains(QLatin1Char('\n')))
        return {};
    const QMimeType guess =
        QMimeDatabase().mimeTypeForFile(body, QMimeDatabase::MatchExtension);
    const auto isAv = [](const QString &mime) {
        return mime.startsWith(QLatin1String("video/"))
            || mime.startsWith(QLatin1String("audio/"));
    };
    const QString mime =
        snapshot.value(QStringLiteral("mediaMimetype")).toString();
    const bool matches = mime.startsWith(QLatin1String("image/"))
        ? guess.name().startsWith(QLatin1String("image/"))
        : isAv(mime) ? isAv(guess.name()) : !guess.isDefault();
    return matches ? body : QString();
}

// The body is a caption when there is no file name or it differs from it;
// a legacy reply fallback is not part of the caption. A sticker's body only
// describes the picture.
QString ForwardController::mediaCaption(const QVariantMap &snapshot)
{
    if (snapshot.value(QStringLiteral("isSticker")).toBool())
        return {};
    const QString body = matrix::preview::stripReplyFallback(
        snapshot.value(QStringLiteral("body")).toString()).trimmed();
    const QString name = mediaFileName(snapshot);
    if (body.isEmpty()
        || (!name.isEmpty()
            && body.compare(name, Qt::CaseInsensitive) == 0))
        return {};
    return withoutRoomPing(body);
}

// The plain body drops the address of a link whose text is not the address,
// which is how bridges relay links; keep the URL in the plain fallback too.
QString ForwardController::bodyWithLinks(QString body, const QString &html)
{
    if (html.isEmpty() || !html.contains(QLatin1String("<a"), Qt::CaseInsensitive))
        return body;

    static const QRegularExpression anchor(
        QStringLiteral("<a\\s[^>]*?href=\"([^\"]*)\"[^>]*>(.*?)</a>"),
        QRegularExpression::DotMatchesEverythingOption
            | QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression tag(QStringLiteral("<[^>]*>"));
    const auto unescape = [](QString t) {
        t.replace(QLatin1String("&lt;"), QLatin1String("<"));
        t.replace(QLatin1String("&gt;"), QLatin1String(">"));
        t.replace(QLatin1String("&quot;"), QLatin1String("\""));
        t.replace(QLatin1String("&#39;"), QLatin1String("'"));
        t.replace(QLatin1String("&amp;"), QLatin1String("&"));
        return t;
    };

    qsizetype cursor = 0;
    QStringList unplaced;
    auto it = anchor.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        const QString href = unescape(m.captured(1));
        if (!href.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)
            && !href.startsWith(QLatin1String("http://"), Qt::CaseInsensitive))
            continue;
        if (body.contains(href))
            continue;
        QString text = unescape(QString(m.captured(2)).remove(tag)).trimmed();
        QString target = href;
        target.replace(QLatin1Char(' '), QLatin1String("%20"));
        target.replace(QLatin1Char('('), QLatin1String("%28"));
        target.replace(QLatin1Char(')'), QLatin1String("%29"));
        if (text.isEmpty()) {
            unplaced << target;
            continue;
        }
        const qsizetype at = body.indexOf(text, cursor);
        QString label = text;
        label.replace(QLatin1Char('['), QLatin1String("\\["));
        label.replace(QLatin1Char(']'), QLatin1String("\\]"));
        const QString link =
            QStringLiteral("[%1](%2)").arg(label, target);
        if (at < 0) {
            unplaced << link;
            continue;
        }
        body.replace(at, text.size(), link);
        cursor = at + link.size();
    }
    if (!unplaced.isEmpty())
        body += QLatin1Char('\n') + unplaced.join(QLatin1Char('\n'));
    return body;
}

QString ForwardController::ContextAttribution::plainPrefix() const
{
    if (!line.isEmpty() && !permalink.isEmpty())
        return line + QStringLiteral(" · ") + permalink + QLatin1Char('\n');
    if (!line.isEmpty())
        return line + QLatin1Char('\n');
    if (!permalink.isEmpty())
        return ForwardController::tr("Forwarded from %1").arg(permalink)
            + QLatin1Char('\n');
    return {};
}

QString ForwardController::ContextAttribution::htmlHeader() const
{
    const QString linkHtml = permalink.isEmpty()
        ? QString()
        : QStringLiteral("<a href=\"%1\">%1</a>")
              .arg(permalink.toHtmlEscaped());
    if (!line.isEmpty() && !linkHtml.isEmpty()) {
        return QStringLiteral("<p>") + line.toHtmlEscaped()
            + QStringLiteral(" · ") + linkHtml + QStringLiteral("</p>");
    }
    if (!line.isEmpty())
        return QStringLiteral("<p>") + line.toHtmlEscaped()
            + QStringLiteral("</p>");
    if (!linkHtml.isEmpty()) {
        const QString marker = QStringLiteral("\x1f");
        return QStringLiteral("<p>")
            + ForwardController::tr("Forwarded from %1")
                  .arg(marker)
                  .toHtmlEscaped()
                  .replace(marker, linkHtml)
            + QStringLiteral("</p>");
    }
    return {};
}

ForwardController::TextPayload ForwardController::prepareTextPayload(
    const QVariantMap &snapshot, const ContextAttribution &attribution)
{
    const QString rawBody = snapshot.value(QStringLiteral("body")).toString();
    QString cleanBody = matrix::preview::stripReplyFallback(rawBody);
    const QString rawHtml = snapshot.contains(QStringLiteral("forwardHtml"))
        ? snapshot.value(QStringLiteral("forwardHtml")).toString()
        : snapshot.value(QStringLiteral("formattedBody")).toString();
    QString html = MessageHtml::sanitizeForForward(rawHtml);
    cleanBody = bodyWithLinks(cleanBody, html);

    TextPayload out;
    out.body = attribution.plainPrefix() + cleanBody;
    if (!html.isEmpty()) {
        const QString header = attribution.htmlHeader();
        if (!header.isEmpty())
            html = header + html;
        out.bodySpec = QVariantMap{
            { QStringLiteral("format"), QStringLiteral("html") },
            { QStringLiteral("html"), html },
        };
    } else {
        // Explicit plain prevents Markdown re-parsing of plain messages or attribution.
        out.bodySpec = QVariantMap{
            { QStringLiteral("format"), QStringLiteral("plain") },
        };
    }
    return out;
}

QString ForwardController::buildPreview(const QVariantMap &snapshot)
{
    const QString sender =
        snapshot.value(QStringLiteral("senderDisplayName")).toString();

    QString kind;
    if (snapshot.value(QStringLiteral("isImage")).toBool())
        kind = tr("Photo");
    else if (snapshot.value(QStringLiteral("isVideo")).toBool())
        kind = tr("Video");
    else if (snapshot.value(QStringLiteral("isAudio")).toBool())
        kind = snapshot.value(QStringLiteral("mediaIsVoice")).toBool()
                   ? tr("Voice message") : tr("Audio");
    else if (snapshot.value(QStringLiteral("isSticker")).toBool())
        kind = tr("Sticker");
    else if (snapshot.value(QStringLiteral("isFile")).toBool())
        kind = tr("File");

    if (!kind.isEmpty()) {
        const QString filename =
            snapshot.value(QStringLiteral("mediaFilename")).toString().trimmed();
        if (!filename.isEmpty())
            kind = tr("%1 (%2)").arg(kind, filename);
    } else {
        // previewBody is the model's concealed text: the delegate's
        // formattedBody is sanitized and no longer marks its spoilers.
        const QString html =
            snapshot.value(QStringLiteral("formattedBody")).toString();
        QString body;
        if (snapshot.contains(QStringLiteral("previewBody")))
            body = snapshot.value(QStringLiteral("previewBody")).toString().trimmed();
        else if (html.contains(QLatin1String("data-mx-spoiler"), Qt::CaseInsensitive))
            body = MessageHtml::plainTextConcealingSpoilers(
                       html, QStringLiteral("\u2588\u2588\u2588\u2588\u2588"))
                       .trimmed();
        else
            body = snapshot.value(QStringLiteral("body")).toString().trimmed();
        body.replace(QLatin1Char('\n'), QLatin1Char(' '));
        if (body.size() > 140) {
            body.truncate(140);
            body += QStringLiteral("…");
        }
        kind = body;
    }

    return sender.isEmpty() ? kind : tr("%1 — %2").arg(sender, kind);
}

void ForwardController::begin(const QString &sourceRoomId,
                              const QString &sourceEventId,
                              const QVariantMap &snapshot)
{
    if (refuseWhileQueued())
        return;
    resetToIdle();

    if (!m_client || sourceRoomId.isEmpty() || sourceEventId.isEmpty()) {
        setError(tr("This message can't be forwarded."));
        return;
    }

    if (snapshot.value(QStringLiteral("redacted")).toBool()
        || snapshot.value(QStringLiteral("isLocalEcho")).toBool()
        || snapshot.value(QStringLiteral("undecryptable")).toBool()
        || snapshot.value(QStringLiteral("isVirtual")).toBool()) {
        setError(tr("This message can't be forwarded."));
        return;
    }

    if (snapshot.value(QStringLiteral("isLocation")).toBool()) {
        setError(tr("Locations can't be forwarded yet."));
        return;
    }

    const bool isMedia = snapshotIsMedia(snapshot);
    if (isMedia) {
        if (snapshot.value(QStringLiteral("mediaKey")).toString().isEmpty()) {
            setError(tr("This message can't be forwarded."));
            return;
        }
    } else if (matrix::preview::stripReplyFallback(
                   snapshot.value(QStringLiteral("body")).toString())
                   .trimmed().isEmpty()) {
        setError(tr("This message can't be forwarded."));
        return;
    }

    m_sourceRoomId = sourceRoomId;
    m_sourceEventId = sourceEventId;
    m_snapshot = snapshot;
    m_previewText = buildPreview(snapshot);
    m_error.clear();
    m_active = true;
    Q_EMIT changed();
}

void ForwardController::cancel()
{
    resetToIdle();
    Q_EMIT changed();
}

void ForwardController::setSelecting(bool selecting)
{
    if (m_selecting == selecting)
        return;
    Q_EMIT selectingAboutToChange();
    m_selecting = selecting;
}

void ForwardController::beginSelecting(const QString &sourceRoomId)
{
    if (refuseWhileQueued())
        return;
    setSelecting(true);
    m_sourceRoomId = sourceRoomId;
    if (batchRunning())
        detachBatch();
    dropBatch();
    m_selectedIds.clear();
    m_selectionSnapshots.clear();
    m_selectionActive = false;
    m_error.clear();
    Q_EMIT changed();
}

bool ForwardController::forwardSelectedAttachment()
{
    if (m_selectionSnapshots.size() != 1 || m_selectedIds.size() != 1)
        return false;
    const QVariantMap snapshot = m_selectionSnapshots.constFirst().toMap();
    if (!snapshotIsMedia(snapshot)
        || snapshot.value(QStringLiteral("mediaKey")).toString().isEmpty())
        return false;
    const QString roomId = m_sourceRoomId;
    const QString eventId = m_selectedIds.constFirst();
    cancelSelecting();
    begin(roomId, eventId, snapshot);
    return true;
}

void ForwardController::cancelSelecting()
{
    if (!m_selecting && m_selectionSnapshots.isEmpty() && m_selectedIds.isEmpty())
        return;
    setSelecting(false);
    m_selectedIds.clear();
    m_selectionSnapshots.clear();
    m_failedPairs.clear();
    m_selectionActive = false;
    Q_EMIT changed();
}

bool ForwardController::isSelected(const QString &eventId) const
{
    return m_selectedIds.contains(eventId);
}

void ForwardController::toggleSelected(const QString &eventId,
                                       const QVariantMap &snapshot)
{
    if (eventId.isEmpty() || !m_queue.isEmpty())
        return;
    const int at = m_selectedIds.indexOf(eventId);
    if (at >= 0) {
        m_selectedIds.removeAt(at);
        m_selectionSnapshots.removeAt(at);
    } else {
        if (snapshot.value(QStringLiteral("isLocation")).toBool()) {
            setError(tr("Locations can't be forwarded yet."));
            Q_EMIT changed();
            return;
        }
        if (!snapshotIsMedia(snapshot) && snapshotHasTextSpoiler(snapshot)) {
            setError(tr("Spoilers can't be forwarded."));
            return;
        }
        if (m_selectedIds.size() >= kMaxSelected) {
            setError(tr("You can forward up to %1 messages at once.")
                         .arg(kMaxSelected));
            return;
        }
        QVariantMap captured = snapshot;
        captured.insert(QStringLiteral("eventId"), eventId);
        m_selectedIds.append(eventId);
        m_selectionSnapshots.append(captured);
        m_error.clear();
    }
    m_selectionActive = !m_selectionSnapshots.isEmpty();
    Q_EMIT changed();
}

void ForwardController::beginSelection(const QString &sourceRoomId,
                                       const QVariantList &snapshots)
{
    if (refuseWhileQueued())
        return;
    resetToIdle();
    if (batchRunning())
        detachBatch();
    dropBatch();
    m_busy = false;
    m_sourceRoomId = sourceRoomId;
    setSelecting(false);
    m_selectedIds.clear();
    m_selectionSnapshots.clear();
    m_selectionActive = false;
    if (snapshots.size() > kMaxSelected) {
        setError(tr("You can forward up to %1 messages at once.").arg(kMaxSelected));
        return;
    }
    if (snapshots.isEmpty() || sourceRoomId.isEmpty()) {
        setError(tr("Nothing was selected to forward."));
        return;
    }
    m_selectionSnapshots = snapshots;
    m_selectionActive = true;
    Q_EMIT changed();
}

void ForwardController::setForwardMode(const QString &mode)
{
    m_mode = (mode == QLatin1String("context")) ? mode
                                                : QStringLiteral("content");
    Q_EMIT changed();
}

RoomInfo ForwardController::sourceRoomInfo() const
{
    if (!m_client || m_sourceRoomId.isEmpty())
        return {};
    const QString realRoomId = m_sourceRoomId.contains(QChar(0x1f))
        ? MatrixClient::threadTimelineRoomId(m_sourceRoomId)
        : m_sourceRoomId;
    return m_client->roomInfo(realRoomId);
}

bool ForwardController::sourceRoomAllowsLink(const RoomInfo &room)
{
    if (room.id.isEmpty() || !room.encryptionKnown)
        return false;
    const bool oneToOne = room.isDirect
        && room.directUserIds.size() <= 1
        && (room.activeMemberCount <= 0 || room.activeMemberCount <= 2);
    if (oneToOne)
        return false;
    if (room.encrypted) {
        const QString rule = room.joinRule.trimmed().toLower();
        return rule == QLatin1String("public") || rule == QLatin1String("restricted")
            || rule == QLatin1String("knock") || rule == QLatin1String("knock_restricted");
    }
    return true;
}

bool ForwardController::sourceAllowsLink() const
{
    return sourceRoomAllowsLink(sourceRoomInfo());
}

QString ForwardController::sourcePermalinkFor(const QString &eventId) const
{
    if (eventId.isEmpty() || eventId.startsWith(QLatin1String("local:")))
        return {};
    const RoomInfo info = sourceRoomInfo();
    if (!sourceRoomAllowsLink(info))
        return {};
    return matrix::permalink::eventLink(
        info.id, eventId, matrix::permalink::serversFor(info, info.id));
}

ForwardController::ContextAttribution ForwardController::contextAttributionFor(
    const QVariantMap &snapshot) const
{
    const QString sender = withoutRoomPing(
        snapshot.value(QStringLiteral("senderName")).toString());
    const QString room = withoutRoomPing(
        snapshot.value(QStringLiteral("sourceRoomName")).toString());
    const qint64 ts = snapshot.value(QStringLiteral("timestampMs")).toLongLong();
    QStringList bits;
    if (!sender.isEmpty())
        bits << sender;
    if (!room.isEmpty())
        bits << tr("in %1").arg(room);
    if (ts > 0) {
        bits << QLocale().toString(
            QDateTime::fromMSecsSinceEpoch(ts).toLocalTime(),
            QStringLiteral("d MMM yyyy hh:mm"));
    }
    ContextAttribution out;
    if (!bits.isEmpty())
        out.line = tr("Forwarded from %1").arg(bits.join(QStringLiteral(" · ")));
    out.permalink = sourcePermalinkFor(
        snapshot.value(QStringLiteral("eventId")).toString());
    return out;
}

void ForwardController::sendSelection(const QVariantList &targets)
{
    if (!m_selectionActive || !m_client || m_busy || m_progressTotal > 0
        || targets.isEmpty())
        return;
    dropBatch();
    m_batchSerial = nextSendSerial();
    const bool attributed = m_mode == QLatin1String("context");
    QVariantList ordered = m_selectionSnapshots;
    // Only pointer selections arrive in click order; keyboard ranges already
    // follow the timeline, which need not agree with event timestamps.
    if (m_selecting) {
        std::stable_sort(ordered.begin(), ordered.end(),
                         [](const QVariant &a, const QVariant &b) {
            const QString key = QStringLiteral("timestampMs");
            return a.toMap().value(key).toLongLong()
                < b.toMap().value(key).toLongLong();
        });
    }
    for (const QVariant &snapValue : ordered) {
        const QVariantMap snapshot = snapValue.toMap();
        const ContextAttribution attribution =
            attributed ? contextAttributionFor(snapshot) : ContextAttribution{};
        for (const QVariant &targetValue : targets) {
            const QVariantMap target = targetValue.toMap();
            const QString roomId =
                target.value(QStringLiteral("roomId")).toString();
            if (roomId.isEmpty())
                continue;
            m_queue.append(Pending{
                snapshot,
                snapshot.value(QStringLiteral("eventId")).toString(),
                roomId,
                target.value(QStringLiteral("threadRootId")).toString(),
                attribution,
                int(m_queue.size()),
                0,
            });
        }
    }
    m_progressTotal = int(m_queue.size());
    m_busy = m_progressTotal > 0;
    Q_EMIT changed();
    pumpQueue();
}

void ForwardController::retryFailures()
{
    if (m_failedPairs.isEmpty() || !m_client || m_busy)
        return;
    QList<Pending> again = std::exchange(m_failedPairs, {});
    std::sort(again.begin(), again.end(), [](const Pending &a, const Pending &b) {
        return a.index < b.index;
    });
    dropBatch();
    m_batchSerial = nextSendSerial();
    m_queue = again;
    m_progressTotal = int(m_queue.size());
    m_busy = true;
    Q_EMIT changed();
    pumpQueue();
}

void ForwardController::cancelSending()
{
    abandonQueue(tr("Not sent: forwarding was stopped."), false);
}

void ForwardController::settleInBackground()
{
    if (!batchRunning() && m_progressTotal == 0)
        return;
    if (m_queue.isEmpty()) {
        detachBatch();
        Q_EMIT changed();
    } else {
        m_background = true;
    }
}

QSet<quint64> ForwardController::unstoredSends() const
{
    QSet<quint64> serials;
    if (!m_queue.isEmpty())
        serials.insert(m_batchSerial);
    for (const Pending &pair : m_inFlight) {
        if (snapshotIsMedia(pair.snapshot))
            serials.insert(m_batchSerial);
    }
    for (const quint64 serial : m_detachedOps)
        serials.insert(serial);
    for (const Dispatched &sent : m_dispatchedSends)
        serials.insert(sent.serial);
    if (!m_pendingMediaKey.isEmpty())
        serials.insert(m_pendingSerial);
    serials.remove(0);
    return serials;
}

// Copies not yet handed over would be lost to, or mixed with, a new forward.
bool ForwardController::refuseWhileQueued()
{
    if (m_queue.isEmpty())
        return false;
    Q_EMIT notice(tr("Another forward is still running."));
    return true;
}

// Ends the batch while copies already handed over still await their answer.
void ForwardController::detachBatch()
{
    for (auto it = m_inFlight.cbegin(); it != m_inFlight.cend(); ++it) {
        m_detachedOps.insert(
            it.key(), snapshotIsMedia(it.value().snapshot) ? m_batchSerial : 0);
    }
    m_detachedFailed += m_unseenFailures;
    m_detachedUnconfirmed += m_unconfirmed;
    dropBatch();
    m_busy = false;
    reportDetached();
}

bool ForwardController::settleDetached(quint64 opId, bool ok, bool unconfirmed)
{
    if (m_detachedOps.remove(opId) == 0)
        return false;
    if (unconfirmed)
        ++m_detachedUnconfirmed;
    else if (!ok)
        ++m_detachedFailed;
    reportDetached();
    return true;
}

void ForwardController::reportDetached()
{
    if (!m_detachedOps.isEmpty())
        return;
    const int failed = std::exchange(m_detachedFailed, 0);
    const int unconfirmed = std::exchange(m_detachedUnconfirmed, 0);
    QStringList parts;
    if (failed > 0)
        parts << tr("%n message(s) could not be forwarded.", "", failed);
    if (unconfirmed > 0) {
        parts << tr("%n copy(ies) not confirmed — check the room before "
                    "sending again.", "", unconfirmed);
    }
    if (!parts.isEmpty())
        Q_EMIT notice(parts.join(QLatin1Char(' ')));
}

void ForwardController::dropBatch()
{
    m_queue.clear();
    m_inFlight.clear();
    m_inFlightBytes = 0;
    m_barrierOp = 0;
    m_batchFetchKey.clear();
    m_batchMedia = {};
    m_unseenFailures = 0;
    m_background = false;
    m_failures.clear();
    m_failedPairs.clear();
    m_unconfirmed = 0;
    m_progressDone = 0;
    m_progressTotal = 0;
}

void ForwardController::abandonQueue(const QString &message, bool unseen)
{
    m_batchFetchKey.clear();
    m_batchMedia = {};
    const QList<Pending> unsent = std::exchange(m_queue, {});
    if (unsent.isEmpty())
        return;
    for (const Pending &pair : unsent)
        addFailure(pair, message, true, unseen);
    m_progressDone += int(unsent.size());
    if (m_progressDone >= m_progressTotal)
        m_busy = false;
    Q_EMIT changed();
}

// Nothing kept here may be sent from whichever account signs in next.
void ForwardController::onSessionGone()
{
    abandonQueue(tr("Not signed in."), true);
    m_failedPairs.clear();
    settleInFlightAsUnconfirmed();
    m_detachedUnconfirmed += int(m_detachedOps.size());
    m_detachedOps.clear();
    if (m_background)
        detachBatch();
    else
        reportDetached();
    m_dispatchedSends.clear();
    resetToIdle();
    cancelSelecting();
    Q_EMIT changed();
}

ForwardController::Pending ForwardController::takeInFlight(quint64 opId)
{
    const Pending pair = m_inFlight.take(opId);
    m_inFlightBytes -= pair.bytes;
    if (m_barrierOp == opId)
        m_barrierOp = 0;
    return pair;
}

void ForwardController::notePairResult(const Pending &pair, bool ok,
                                       const QString &message, bool retryable,
                                       bool unseen)
{
    ++m_progressDone;
    if (!ok)
        addFailure(pair, message, retryable, unseen);
    if (m_progressDone >= m_progressTotal)
        m_busy = false;
    Q_EMIT changed();
}

void ForwardController::addFailure(const Pending &pair, const QString &message,
                                   bool retryable, bool unseen)
{
    if (retryable)
        m_failedPairs.append(pair);
    if (unseen)
        ++m_unseenFailures;
    m_failures.append(QVariantMap{
        { QStringLiteral("roomId"), pair.targetRoomId },
        { QStringLiteral("eventId"), pair.eventId },
        { QStringLiteral("message"), message },
        { QStringLiteral("preview"), buildPreview(pair.snapshot) },
        { QStringLiteral("retryable"), retryable },
    });
}

void ForwardController::noteUnconfirmed(int pairs)
{
    m_progressDone += pairs;
    m_unconfirmed += pairs;
    if (m_progressDone >= m_progressTotal)
        m_busy = false;
    Q_EMIT changed();
}

void ForwardController::settleInFlightAsUnconfirmed()
{
    if (m_inFlight.isEmpty())
        return;
    const int pairs = int(m_inFlight.size());
    m_inFlight.clear();
    m_inFlightBytes = 0;
    m_barrierOp = 0;
    noteUnconfirmed(pairs);
}

void ForwardController::pumpQueue()
{
    // Sends and downloads can answer synchronously; the running loop picks
    // the change up.
    if (m_pumpBusy)
        return;
    m_pumpBusy = true;
    while (!m_queue.isEmpty() && m_barrierOp == 0) {
        const QString refusal = refusalFor(m_queue.constFirst().snapshot);
        if (!refusal.isEmpty()) {
            notePairResult(m_queue.takeFirst(), false, refusal, false, false);
        } else if (!m_client) {
            notePairResult(m_queue.takeFirst(), false, tr("Not signed in."));
        } else if (!snapshotIsMedia(m_queue.constFirst().snapshot)) {
            sendTextPair(m_queue.takeFirst());
        } else if (!pumpMedia()) {
            break;
        }
    }
    if (m_queue.isEmpty())
        m_batchMedia = {};
    m_pumpBusy = false;
    if (m_background && m_queue.isEmpty()) {
        detachBatch();
        Q_EMIT changed();
    }
}

// Handles the attachment at the head of the queue. False: wait for a download
// or for earlier attachments to be taken.
bool ForwardController::pumpMedia()
{
    const Pending head = m_queue.constFirst();
    QString caption = mediaCaption(head.snapshot);
    ContextAttribution attribution = head.attribution;
    if (!attribution.permalink.isEmpty() && !sourceAllowsLink())
        attribution.permalink.clear();
    if (!attribution.isEmpty())
        caption = (attribution.plainPrefix() + caption).trimmed();
    const QString refusal =
        mediaSendRefusal(head.snapshot, head.threadRootId, caption);
    if (!refusal.isEmpty()) {
        m_queue.removeFirst();
        notePairResult(head, false, refusal, false);
        return true;
    }

    const QString key = head.snapshot.value(QStringLiteral("mediaKey")).toString();
    if (m_batchMedia.key != key) {
        if (m_batchFetchKey == key)
            return false;
        m_batchMedia = {};
        if (m_inFlightBytes > kMaxInFlightBytes)
            return false;
        if (m_mediaBridge) {
            m_batchFetchKey = key;
            m_mediaBridge->fetchFullForStar(key);
        } else {
            m_batchMedia.key = key;
            m_batchMedia.error = tr("Media isn't available right now.");
        }
        return true;
    }

    const qint64 size = m_batchMedia.bytes.size();
    if (m_inFlightBytes > 0 && m_inFlightBytes + size > kMaxInFlightBytes)
        return false;

    Pending pair = m_queue.takeFirst();
    if (!m_batchMedia.error.isEmpty()) {
        notePairResult(pair, false, m_batchMedia.error, m_batchMedia.retryable);
        return true;
    }
    const quint64 op = sendMedia(pair.snapshot, m_batchMedia, pair.targetRoomId,
                                 pair.threadRootId, caption);
    if (op == 0) {
        notePairResult(pair, false, tr("Couldn't send to this room."));
        return true;
    }
    pair.bytes = size;
    m_inFlightBytes += size;
    m_inFlight.insert(op, pair);
    if (pair.snapshot.value(QStringLiteral("mediaSpoiler")).toBool())
        m_barrierOp = op;
    return true;
}

void ForwardController::sendTextPair(const Pending &pair)
{
    ContextAttribution attribution = pair.attribution;
    if (!attribution.permalink.isEmpty() && !sourceAllowsLink())
        attribution.permalink.clear();
    const TextPayload payload =
        prepareTextPayload(pair.snapshot, attribution);
    if (m_client->supportsAcknowledgedTextSend()) {
        // A thread target stays on the thread-focused path (§8).
        const quint64 op = pair.threadRootId.isEmpty()
            ? m_client->sendRoomTextAcked(pair.targetRoomId, payload.body,
                                          payload.bodySpec)
            : m_client->sendThreadTextAcked(pair.targetRoomId,
                                            pair.threadRootId, payload.body,
                                            payload.bodySpec);
        if (op == 0)
            notePairResult(pair, false, tr("Couldn't send to this room."));
        else
            m_inFlight.insert(op, pair);
        return;
    }
    // shortcut: the mock and HTTP backends report no send result, so a
    // copy counts at dispatch there.
    if (!pair.threadRootId.isEmpty()) {
        m_client->sendThreadReplyTo(pair.targetRoomId, pair.threadRootId,
                                    QString(), payload.body, QStringList(),
                                    payload.bodySpec);
    } else {
        m_client->sendTextMessage(pair.targetRoomId, payload.body,
                                  QStringList(), payload.bodySpec);
    }
    notePairResult(pair, true, QString());
}

void ForwardController::forwardTo(const QString &targetRoomId)
{
    if (!m_active || m_busy || targetRoomId.isEmpty() || !m_client)
        return;

    m_error.clear();
    m_busy = true;
    Q_EMIT changed();

    if (!snapshotIsMedia(m_snapshot)) {
        if (snapshotHasTextSpoiler(m_snapshot)) {
            m_busy = !m_inFlight.isEmpty();
            setError(tr("Spoilers can't be forwarded."));
            return;
        }
        // Neither send path attaches a relation; HTML goes through the same
        // outgoing sanitizer subset as the composer.
        const TextPayload payload = prepareTextPayload(m_snapshot);
        if (m_client->supportsAcknowledgedTextSend()) {
            const quint64 op = m_client->sendRoomTextAcked(
                targetRoomId, payload.body, payload.bodySpec);
            if (op == 0) {
                m_busy = !m_inFlight.isEmpty();
                setError(tr("Couldn't forward this message."));
                return;
            }
            m_dispatchedSends.insert(op, { targetRoomId, 0 });
        } else {
            m_client->sendTextMessage(targetRoomId, payload.body,
                                      QStringList(), payload.bodySpec);
        }
        const QString target = targetRoomId;
        resetToIdle();
        Q_EMIT changed();
        Q_EMIT forwarded(target);
        return;
    }

    const QString refusal =
        mediaSendRefusal(m_snapshot, QString(), mediaCaption(m_snapshot));
    if (!refusal.isEmpty() || !m_mediaBridge) {
        m_busy = false;
        setError(refusal.isEmpty() ? tr("Media isn't available right now.")
                                   : refusal);
        return;
    }
    m_pendingSerial = nextSendSerial();
    ++m_generation;
    m_pendingGeneration = m_generation;
    m_pendingMediaKey = m_snapshot.value(QStringLiteral("mediaKey")).toString();
    m_pendingTargetRoomId = targetRoomId;
    m_mediaBridge->fetchFullForStar(m_pendingMediaKey);
}

void ForwardController::onMediaBytesForStar(const QString &mediaKey, bool ok,
                                            const QByteArray &bytes,
                                            const QString &category)
{
    if (!m_batchFetchKey.isEmpty() && mediaKey == m_batchFetchKey) {
        m_batchFetchKey.clear();
        if (!m_queue.isEmpty()) {
            m_batchMedia =
                prepareMedia(m_queue.constFirst().snapshot, ok, bytes, category);
        }
        pumpQueue();
    }

    if (m_pendingMediaKey.isEmpty() || mediaKey != m_pendingMediaKey)
        return;

    const quint64 generation = m_pendingGeneration;
    const QString targetRoomId = m_pendingTargetRoomId;
    m_pendingMediaKey.clear();
    m_pendingTargetRoomId.clear();

    if (generation != m_generation)
        return;

    const PreparedMedia media = prepareMedia(m_snapshot, ok, bytes, category);
    if (!media.error.isEmpty()) {
        m_busy = false;
        setError(media.error);
        return;
    }
    const quint64 opId = sendMedia(m_snapshot, media, targetRoomId, QString(),
                                   mediaCaption(m_snapshot));
    if (opId == 0) {
        m_busy = false;
        setError(tr("Couldn't forward this message."));
        return;
    }

    m_dispatchedSends.insert(opId, { targetRoomId, m_pendingSerial });
    resetToIdle();
    Q_EMIT changed();
    Q_EMIT forwarded(targetRoomId);
}

ForwardController::PreparedMedia ForwardController::prepareMedia(
    const QVariantMap &snapshot, bool ok, const QByteArray &bytes,
    const QString &category)
{
    PreparedMedia media;
    media.key = snapshot.value(QStringLiteral("mediaKey")).toString();
    if (!ok || bytes.isEmpty()) {
        media.error = category == QLatin1String("unavailable")
            ? tr("This media is no longer available.")
            : tr("Couldn't download this media.");
        return media;
    }
    media.filename = sanitizedForwardFilename(mediaFileName(snapshot));
    if (media.filename.isEmpty())
        media.filename = QStringLiteral("forwarded");
    media.mime = snapshot.value(QStringLiteral("mediaMimetype")).toString();
    media.width = snapshot.value(QStringLiteral("mediaWidth")).toInt();
    media.height = snapshot.value(QStringLiteral("mediaHeight")).toInt();

    const QString identified = lightning::imagefmt::sniffRasterMime(bytes);
    if (!identified.isEmpty()) {
        media.mime = identified;
        QByteArray probe = bytes;
        QBuffer buffer(&probe);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        const QSize size = imagemeta::displayedSize(reader);
        if (size.isValid() && size.width() > 0 && size.height() > 0) {
            media.width = size.width();
            media.height = size.height();
        }
    } else if (media.mime.startsWith(QLatin1String("image/"))) {
        // Claims to be an image but is not a known raster format (SVG
        // included, which must never enter a media path): refuse.
        media.error = tr("This media can't be forwarded.");
        media.retryable = false;
        return media;
    }
    if (media.mime.isEmpty())
        media.mime = QStringLiteral("application/octet-stream");
    media.bytes = bytes;
    return media;
}

// A cover or a caption the copy would lose is refused, never dropped.
QString ForwardController::mediaSendRefusal(const QVariantMap &snapshot,
                                            const QString &threadRootId,
                                            const QString &caption) const
{
    if (captionHasSpoiler(snapshot))
        return tr("Spoilers can't be forwarded.");
    if (snapshot.value(QStringLiteral("mediaSpoiler")).toBool()) {
        return m_client->supportsSpoilerMedia()
            ? QString() : tr("This spoiler can't be forwarded with its cover.");
    }
    const bool carriesCaption = m_client->supportsCaptionedAttachmentBytes()
        || (threadRootId.isEmpty() && m_client->supportsRoomScopedAttachmentSend());
    return caption.isEmpty() || carriesCaption
        ? QString() : tr("This attachment can't be forwarded with its text.");
}

quint64 ForwardController::sendMedia(const QVariantMap &snapshot,
                                     const PreparedMedia &media,
                                     const QString &roomId,
                                     const QString &threadRootId,
                                     const QString &caption)
{
    if (snapshot.value(QStringLiteral("mediaSpoiler")).toBool()) {
        return m_client->sendSpoilerMedia(
            roomId, threadRootId, QString(), media.bytes, media.filename,
            media.mime, caption, media.width, media.height, 0,
            media.mime == QLatin1String("image/gif"), QByteArray(), 0, 0,
            QString());
    }
    if (threadRootId.isEmpty() && m_client->supportsRoomScopedAttachmentSend()) {
        return m_client->sendAttachmentBytesToRoom(
            roomId, media.bytes, media.filename, media.mime, caption,
            media.width, media.height);
    }
    if (!caption.isEmpty()) {
        return m_client->sendCaptionedAttachmentBytes(
            roomId, threadRootId, media.bytes, media.filename, media.mime,
            caption, media.width, media.height, QString());
    }
    return threadRootId.isEmpty()
        ? m_client->sendAttachmentBytes(roomId, media.bytes, media.filename,
                                        media.mime, media.width, media.height,
                                        QString())
        : m_client->sendThreadAttachmentBytes(
              roomId, threadRootId, media.bytes, media.filename, media.mime,
              media.width, media.height, QString());
}

// Keeps the leaf name only and strips leading dots, so a forward cannot carry
// path structure or produce a hidden file.
QString ForwardController::sanitizedForwardFilename(const QString &raw)
{
    QString name = raw;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const int slash = name.lastIndexOf(QLatin1Char('/'));
    if (slash >= 0)
        name = name.mid(slash + 1);
    name.removeIf([](QChar c) { return c.category() == QChar::Other_Control; });
    name = name.trimmed();
    while (name.startsWith(QLatin1Char('.')))
        name.remove(0, 1);
    name = name.trimmed();
    if (name.size() > 128)
        name = name.left(128);
    return name;
}

void ForwardController::onAttachmentQueueFinished(quint64 opId,
                                                 const QString &roomId,
                                                 bool ok,
                                                 const QString &category)
{
    Q_UNUSED(category);
    if (settleDetached(opId, ok, false))
        return;
    if (m_inFlight.contains(opId)) {
        const Pending pair = takeInFlight(opId);
        notePairResult(pair, ok,
                       ok ? QString() : tr("Couldn't send to this room."));
        pumpQueue();
        return;
    }
    const auto entry = m_dispatchedSends.constFind(opId);
    if (entry == m_dispatchedSends.constEnd())
        return;
    const QString target = entry.value().roomId;
    m_dispatchedSends.erase(entry);
    if (ok)
        return;
    Q_EMIT forwardFailed(roomId.isEmpty() ? target : roomId,
                         tr("That message could not be forwarded."));
}

void ForwardController::onRoomSendFinished(quint64 opId,
                                           const QString &roomId, bool ok,
                                           const QString &category)
{
    const bool unconfirmed = !ok && category == QLatin1String("pending");
    if (settleDetached(opId, ok, unconfirmed))
        return;
    if (!m_inFlight.contains(opId)) {
        if (unconfirmed)
            m_dispatchedSends.remove(opId);
        else
            onAttachmentQueueFinished(opId, roomId, ok, category);
        return;
    }
    const Pending pair = takeInFlight(opId);
    if (unconfirmed) {
        noteUnconfirmed(1);
        return;
    }
    notePairResult(pair, ok,
                   ok ? QString()
                   : category == QLatin1String("forbidden")
                       ? tr("You can't send messages in that room.")
                       : tr("Couldn't send to this room."));
}

void ForwardController::resetToIdle()
{
    ++m_generation;
    m_pendingGeneration = 0;
    m_pendingMediaKey.clear();
    m_pendingTargetRoomId.clear();
    m_active = false;
    m_busy = batchRunning();
    m_error.clear();
    m_sourceRoomId.clear();
    m_sourceEventId.clear();
    m_previewText.clear();
    m_snapshot.clear();
}

void ForwardController::setError(const QString &message)
{
    m_error = message;
    Q_EMIT changed();
}
