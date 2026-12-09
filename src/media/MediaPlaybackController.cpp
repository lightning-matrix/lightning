#include "media/MediaPlaybackController.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>

#include <algorithm>

Q_LOGGING_CATEGORY(lcPlayback, "matrix.media.playback")

namespace {
constexpr qint64 kDuplicateWindowMs = 750;
constexpr int kMaxBookmarkFileBytes = 64 * 1024;
const QString kBookmarksVersion = QStringLiteral("version");
}

MediaPlaybackController::MediaPlaybackController(QObject *parent)
    : QObject(parent)
{
}

void MediaPlaybackController::acquire(const QString &ownerKey)
{
    if (ownerKey.isEmpty() || ownerKey == m_audibleOwner)
        return;
    m_audibleOwner = ownerKey;
    Q_EMIT audibleOwnerChanged();
}

void MediaPlaybackController::release(const QString &ownerKey)
{
    if (ownerKey.isEmpty() || ownerKey != m_audibleOwner)
        return;
    m_audibleOwner.clear();
    Q_EMIT audibleOwnerChanged();
}

bool MediaPlaybackController::owns(const QString &ownerKey) const
{
    return !ownerKey.isEmpty() && ownerKey == m_audibleOwner;
}

void MediaPlaybackController::requestTogglePlayPause()
{
    if (m_audibleOwner.isEmpty())
        return;
    Q_EMIT togglePlayPauseRequested(m_audibleOwner);
}

void MediaPlaybackController::stopAll()
{
    qCDebug(lcPlayback) << "stopAll; had owner:" << !m_audibleOwner.isEmpty();
    m_audibleOwner.clear();
    ++m_stopGeneration;
    Q_EMIT audibleOwnerChanged();
}

void MediaPlaybackController::setVideoPlaybackRate(qreal rate)
{
    if (!(rate > 0.0))
        rate = 1.0;
    rate = std::clamp(rate, 0.25, 4.0);
    if (qFuzzyCompare(rate, m_videoPlaybackRate))
        return;
    m_videoPlaybackRate = rate;
    Q_EMIT videoPlaybackRateChanged();
}

void MediaPlaybackController::storeResume(const QString &mediaKey,
                                          qint64 value)
{
    const auto it = m_resume.constFind(mediaKey);
    if (it != m_resume.cend() && it.value() == value)
        return;
    if (it == m_resume.cend()) {
        m_resumeOrder.append(mediaKey);
        while (m_resumeOrder.size() > kMaxResumeEntries)
            m_resume.remove(m_resumeOrder.takeFirst());
    }
    m_resume.insert(mediaKey, value);
    ++m_resumeRevision;
    Q_EMIT resumePositionsChanged();
}

void MediaPlaybackController::rememberVideoPosition(const QString &mediaKey,
                                                    qint64 positionMs,
                                                    qint64 durationMs)
{
    if (mediaKey.isEmpty())
        return;
    // "Near the end" needs a real position: on a clip shorter than the
    // slack, a stop at 0 would otherwise count as watched.
    if (durationMs > 0 && positionMs > 0
        && positionMs >= durationMs - kEndSlackMs) {
        markVideoFinished(mediaKey);
        return;
    }
    if (positionMs < kMinResumeMs) {
        forgetVideoPosition(mediaKey);
        return;
    }
    storeResume(mediaKey, positionMs);
}

void MediaPlaybackController::markVideoFinished(const QString &mediaKey)
{
    if (mediaKey.isEmpty())
        return;
    storeResume(mediaKey, kFinished);
}

qint64 MediaPlaybackController::videoResumePosition(
    const QString &mediaKey) const
{
    const qint64 value = m_resume.value(mediaKey, 0);
    return value > 0 ? value : 0;
}

bool MediaPlaybackController::videoFinished(const QString &mediaKey) const
{
    return !mediaKey.isEmpty() && m_resume.value(mediaKey, 0) == kFinished;
}

void MediaPlaybackController::forgetVideoPosition(const QString &mediaKey)
{
    if (!m_resume.remove(mediaKey))
        return;
    m_resumeOrder.removeOne(mediaKey);
    ++m_resumeRevision;
    Q_EMIT resumePositionsChanged();
}

void MediaPlaybackController::rememberVideoTracks(const QString &mediaKey,
                                                  int audio, int subtitle)
{
    if (mediaKey.isEmpty())
        return;
    if (!m_tracks.contains(mediaKey)) {
        m_tracksOrder.append(mediaKey);
        while (m_tracksOrder.size() > kMaxResumeEntries)
            m_tracks.remove(m_tracksOrder.takeFirst());
    }
    m_tracks.insert(mediaKey, {audio, subtitle});
}

QVariantList MediaPlaybackController::videoTracks(const QString &mediaKey) const
{
    const auto picked = m_tracks.value(mediaKey, {-1, -2});
    return {picked.first, picked.second};
}

void MediaPlaybackController::forgetResumePositions()
{
    m_tracks.clear();
    m_tracksOrder.clear();
    if (m_resume.isEmpty())
        return;
    qCDebug(lcPlayback) << "forgetting resume positions:" << m_resume.size();
    m_resume.clear();
    m_resumeOrder.clear();
    ++m_resumeRevision;
    Q_EMIT resumePositionsChanged();
}

bool MediaPlaybackController::validMediaKey(const QString &roomId,
                                            const QString &eventId)
{
    return roomId.startsWith(QLatin1Char('!')) && roomId.size() <= 255
        && !roomId.contains(QChar(0x1f))
        && eventId.startsWith(QLatin1Char('$')) && eventId.size() <= 255
        && !eventId.contains(QChar(0x1f));
}

QString MediaPlaybackController::mediaBookmarkKey(const QString &roomId,
                                                  const QString &eventId)
{
    return roomId + QChar(0x1f) + eventId;
}

void MediaPlaybackController::openMediaBookmarksFor(const QString &path)
{
    if (m_bookmarksPath == path && !path.isEmpty())
        return;
    m_bookmarksPath = path;
    m_mediaBookmarks.clear();
    loadMediaBookmarks();
    notifyMediaBookmarksChanged();
}

void MediaPlaybackController::closeMediaBookmarks()
{
    const bool had = !m_bookmarksPath.isEmpty() || !m_mediaBookmarks.isEmpty();
    m_bookmarksPath.clear();
    m_mediaBookmarks.clear();
    if (had)
        notifyMediaBookmarksChanged();
}

void MediaPlaybackController::loadMediaBookmarks()
{
    if (m_bookmarksPath.isEmpty())
        return;
    QFile file(m_bookmarksPath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    if (file.size() > kMaxBookmarkFileBytes) {
        qCWarning(lcPlayback) << "ignoring an oversized media bookmark file";
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    const QJsonArray items = root.value(QStringLiteral("bookmarks")).toArray();
    for (const QJsonValue &value : items) {
        if (m_mediaBookmarks.size() >= kMaxMediaBookmarks)
            break;
        const QJsonObject o = value.toObject();
        MediaBookmark bookmark{
            o.value(QStringLiteral("room")).toString(),
            o.value(QStringLiteral("event")).toString(),
            qint64(o.value(QStringLiteral("position")).toDouble()),
            qint64(o.value(QStringLiteral("created")).toDouble()),
            o.value(QStringLiteral("label")).toString()
                .left(kMediaBookmarkLabelChars) };
        if (!validMediaKey(bookmark.roomId, bookmark.eventId)
            || bookmark.positionMs < 0 || bookmark.createdAtMs <= 0)
            continue;
        bookmark.label.remove(QChar(0x1f));
        m_mediaBookmarks.append(bookmark);
    }
    if (m_mediaBookmarks.size() > kMaxMediaBookmarks)
        m_mediaBookmarks = m_mediaBookmarks.mid(0, kMaxMediaBookmarks);
}

void MediaPlaybackController::writeMediaBookmarks()
{
    if (m_bookmarksPath.isEmpty())
        return;
    if (m_mediaBookmarks.isEmpty()) {
        QFile::remove(m_bookmarksPath);
        return;
    }
    QJsonArray items;
    for (const MediaBookmark &bookmark : std::as_const(m_mediaBookmarks)) {
        QJsonObject o{ { QStringLiteral("room"), bookmark.roomId },
                       { QStringLiteral("event"), bookmark.eventId },
                       { QStringLiteral("position"), double(bookmark.positionMs) },
                       { QStringLiteral("created"), double(bookmark.createdAtMs) } };
        if (!bookmark.label.isEmpty())
            o.insert(QStringLiteral("label"), bookmark.label);
        items.append(o);
    }
    QDir().mkpath(QFileInfo(m_bookmarksPath).absolutePath());
    QSaveFile file(m_bookmarksPath);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject{
        { kBookmarksVersion, 1 }, { QStringLiteral("bookmarks"), items } })
                   .toJson(QJsonDocument::Compact));
    if (!file.commit())
        qCWarning(lcPlayback) << "could not write the media bookmark file";
}

void MediaPlaybackController::notifyMediaBookmarksChanged()
{
    ++m_bookmarksRevision;
    Q_EMIT mediaBookmarksChanged();
}

bool MediaPlaybackController::addMediaBookmark(const QString &roomId,
                                               const QString &eventId,
                                               qint64 positionMs,
                                               qint64 durationMs,
                                               const QString &label)
{
    if (!validMediaKey(roomId, eventId) || positionMs < 0)
        return false;
    if (durationMs > 0)
        positionMs = std::clamp<qint64>(positionMs, 0, durationMs);
    const QString cleanLabel =
        label.left(kMediaBookmarkLabelChars).remove(QChar(0x1f)).trimmed();
    auto sameEvent = [&](const MediaBookmark &bookmark) {
        return bookmark.roomId == roomId && bookmark.eventId == eventId;
    };
    for (MediaBookmark &bookmark : m_mediaBookmarks) {
        if (!sameEvent(bookmark))
            continue;
        if (qAbs(bookmark.positionMs - positionMs) <= kDuplicateWindowMs) {
            bookmark.positionMs = positionMs;
            bookmark.createdAtMs = QDateTime::currentMSecsSinceEpoch();
            bookmark.label = cleanLabel;
            writeMediaBookmarks();
            notifyMediaBookmarksChanged();
            return true;
        }
    }
    int forEvent = 0;
    for (const MediaBookmark &bookmark : std::as_const(m_mediaBookmarks))
        forEvent += sameEvent(bookmark) ? 1 : 0;
    if (forEvent >= kMaxMediaBookmarksPerEvent)
        return false;
    if (m_mediaBookmarks.size() >= kMaxMediaBookmarks)
        m_mediaBookmarks.removeFirst();
    m_mediaBookmarks.append(
        { roomId, eventId, positionMs,
          QDateTime::currentMSecsSinceEpoch(), cleanLabel });
    writeMediaBookmarks();
    notifyMediaBookmarksChanged();
    return true;
}

QVariantList MediaPlaybackController::mediaBookmarks(
    const QString &roomId, const QString &eventId) const
{
    QVariantList out;
    for (const MediaBookmark &bookmark : m_mediaBookmarks) {
        if (bookmark.roomId != roomId || bookmark.eventId != eventId)
            continue;
        out.append(QVariantMap{
            { QStringLiteral("positionMs"), bookmark.positionMs },
            { QStringLiteral("createdAtMs"), bookmark.createdAtMs },
            { QStringLiteral("label"), bookmark.label },
        });
    }
    return out;
}

qint64 MediaPlaybackController::mediaBookmarkPosition(
    const QString &roomId, const QString &eventId, int index,
    qint64 durationMs) const
{
    int seen = 0;
    for (const MediaBookmark &bookmark : m_mediaBookmarks) {
        if (bookmark.roomId != roomId || bookmark.eventId != eventId)
            continue;
        if (seen++ != index)
            continue;
        return durationMs > 0
            ? std::clamp<qint64>(bookmark.positionMs, 0, durationMs)
            : bookmark.positionMs;
    }
    return -1;
}

bool MediaPlaybackController::removeMediaBookmark(const QString &roomId,
                                                  const QString &eventId,
                                                  int index)
{
    int seen = 0;
    for (auto it = m_mediaBookmarks.begin(); it != m_mediaBookmarks.end(); ++it) {
        if (it->roomId != roomId || it->eventId != eventId)
            continue;
        if (seen++ != index)
            continue;
        m_mediaBookmarks.erase(it);
        writeMediaBookmarks();
        notifyMediaBookmarksChanged();
        return true;
    }
    return false;
}

void MediaPlaybackController::forgetMediaBookmarks(const QString &roomId,
                                                   const QString &eventId)
{
    const auto before = m_mediaBookmarks.size();
    m_mediaBookmarks.removeIf([&](const MediaBookmark &bookmark) {
        return bookmark.roomId == roomId && bookmark.eventId == eventId;
    });
    if (m_mediaBookmarks.size() == before)
        return;
    writeMediaBookmarks();
    notifyMediaBookmarksChanged();
}

int MediaPlaybackController::mediaBookmarkCount(const QString &roomId,
                                                const QString &eventId) const
{
    int count = 0;
    for (const MediaBookmark &bookmark : m_mediaBookmarks)
        count += bookmark.roomId == roomId && bookmark.eventId == eventId ? 1 : 0;
    return count;
}
