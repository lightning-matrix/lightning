#include "media/SharedPlaybackPlayer.h"

#include "media/MediaBridge.h"
#include "media/MediaPlaybackController.h"
#include "media/QtAudioGate.h"
#include "media/SharedPlaybackController.h"

#include <QAudioOutput>
#include <QLoggingCategory>
#include <QMediaPlayer>
#include <QString>
#include <QUrl>
#include <QVideoSink>

#include <utility>

Q_LOGGING_CATEGORY(lcSharedPlaybackPlayer, "matrix.media.sharedplayback")

namespace {
QLatin1String kPlayablePrefix("full:");
const QString kOwnerKey = QStringLiteral("shared-playback");
const QString kIdle = QStringLiteral("idle");
const QString kFetching = QStringLiteral("fetching");
const QString kFailed = QStringLiteral("failed");

bool isLocalPlayable(const QString &source)
{
    const QUrl url(source);
    return url.isValid() && url.isLocalFile();
}
} // namespace

SharedPlaybackPlayer::SharedPlaybackPlayer(QObject *parent)
    : QObject(parent)
{
}

SharedPlaybackPlayer::~SharedPlaybackPlayer()
{
    dropWaitingStart();
    clearVideoSinks();
    if (m_player) {
        m_player->stop();
        m_player->setSource(QUrl());
        m_player->setVideoOutput(nullptr);
    }
    cancelFetch();
    unpin();
    releaseOwnership();
}

void SharedPlaybackPlayer::setMediaBridge(MediaBridge *bridge)
{
    if (m_bridge == bridge)
        return;
    if (m_bridge)
        disconnect(m_bridge, nullptr, this, nullptr);
    m_bridge = bridge;
    if (!m_bridge)
        return;
    connect(m_bridge, &MediaBridge::playableMediaReady, this,
            [this](const QString &cacheKey) {
                if (!cacheKey.startsWith(kPlayablePrefix))
                    return;
                handlePlayableReady(cacheKey.mid(kPlayablePrefix.size()),
                                    m_loadGeneration);
            });
    connect(m_bridge, &MediaBridge::mediaFetchFailed, this,
            [this](const QString &cacheKey, const QString &category) {
                if (!cacheKey.startsWith(kPlayablePrefix))
                    return;
                handleFetchFailed(cacheKey.mid(kPlayablePrefix.size()),
                                  m_loadGeneration, category);
            });
}

void SharedPlaybackPlayer::setAudibility(MediaPlaybackController *playback)
{
    if (m_audibility == playback)
        return;
    if (m_audibility)
        m_audibility->disconnect(this);
    m_audibility = playback;
    if (!m_audibility)
        return;
    connect(m_audibility, &MediaPlaybackController::audibleOwnerChanged, this,
            &SharedPlaybackPlayer::onAudibleOwnerChanged);
}

void SharedPlaybackPlayer::setSharedPlayback(
    SharedPlaybackController *controller)
{
    if (m_shared == controller)
        return;
    if (m_shared)
        m_shared->disconnect(this);
    m_shared = controller;
    if (!m_shared)
        return;
    connect(m_shared, &SharedPlaybackController::startRequested, this,
            [this](qint64 positionMs) { play(positionMs); });
    connect(m_shared, &SharedPlaybackController::pauseRequested, this,
            &SharedPlaybackPlayer::pause);
    connect(m_shared, &SharedPlaybackController::stateChanged, this,
            &SharedPlaybackPlayer::onControllerStateChanged);
    connect(m_shared, &SharedPlaybackController::sessionChanged, this,
            &SharedPlaybackPlayer::onControllerSessionChanged);
}

void SharedPlaybackPlayer::setAccount(const QString &accountId,
                                      quint64 generation)
{
    if (accountId == m_accountId && generation == m_accountGeneration)
        return;
    if (!m_mediaKey.isEmpty() || m_fetching)
        unload();
    m_accountId = accountId;
    m_accountGeneration = generation;
}

void SharedPlaybackPlayer::setAudioGateForTest(
    lightning::media::QtAudioGate *gate)
{
    m_audioGate = gate;
}

void SharedPlaybackPlayer::setPlayableOpsForTest(PlayableOps ops)
{
    m_ops = std::move(ops);
}

QString SharedPlaybackPlayer::ownerKey() const
{
    return kOwnerKey;
}

quint64 SharedPlaybackPlayer::load(quint64 joinGeneration,
                                   const QString &mediaKey)
{
    if (joinGeneration == 0 || mediaKey.isEmpty())
        return 0;
    if (!m_accountId.isEmpty() && m_shared
        && m_shared->accountId() != m_accountId) {
        return 0;
    }
    if (m_shared && m_shared->sessionGeneration() != 0
        && joinGeneration != m_shared->sessionGeneration()) {
        return 0;
    }
    if (m_joinGeneration == joinGeneration && m_mediaKey == mediaKey
        && (m_loaded || m_fetching)) {
        return m_loadGeneration;
    }
    unload();
    m_joinGeneration = joinGeneration;
    m_mediaKey = mediaKey;
    m_loadGeneration = ++m_nextLoadGeneration;
    m_loadAccountGeneration = m_accountGeneration;
    m_pendingPositionMs = -1;
    requestSource();
    return m_loadGeneration;
}

void SharedPlaybackPlayer::unload()
{
    dropWaitingStart();
    clearVideoSinks();
    if (m_player) {
        m_player->stop();
        m_player->setSource(QUrl());
        m_player->setVideoOutput(nullptr);
    }
    cancelFetch();
    unpin();
    releaseOwnership();
    const bool hadSource = m_loaded || !m_mediaKey.isEmpty();
    m_loaded = false;
    m_fetching = false;
    m_mediaKey.clear();
    m_joinGeneration = 0;
    m_loadGeneration = ++m_nextLoadGeneration;
    m_pendingPositionMs = -1;
    setFetchState(kIdle);
    if (hadSource)
        Q_EMIT loadedChanged();
}

void SharedPlaybackPlayer::play(qint64 positionMs)
{
    if (m_mediaKey.isEmpty())
        return;
    if (positionMs >= 0)
        m_pendingPositionMs = positionMs;
    m_startWhenLoaded = true;
    if (!m_loaded)
        return;
    if (m_audibility)
        m_audibility->acquire(ownerKey());
    applyPendingPosition();
    playGated();
}

void SharedPlaybackPlayer::pause()
{
    dropWaitingStart();
    ++m_pauseCount;
    if (m_player && m_player->playbackState() != QMediaPlayer::StoppedState)
        m_player->pause();
}

bool SharedPlaybackPlayer::attachSink(QObject *output)
{
    if (!output)
        return false;
    if (!qobject_cast<QVideoSink *>(output)
        && output->metaObject()->indexOfProperty("videoSink") < 0) {
        return false;
    }
    ensurePlayer();
    m_videoSinks.removeAll(output);
    m_videoSinks.append(output);
    connect(output, &QObject::destroyed, this,
            &SharedPlaybackPlayer::applyVideoSink, Qt::UniqueConnection);
    applyVideoSink();
    return true;
}

void SharedPlaybackPlayer::detachSink(QObject *output)
{
    if (!output)
        return;
    m_videoSinks.removeAll(output);
    applyVideoSink();
}

void SharedPlaybackPlayer::applyVideoSink()
{
    for (auto it = m_videoSinks.begin(); it != m_videoSinks.end();) {
        if (it->isNull())
            it = m_videoSinks.erase(it);
        else
            ++it;
    }
    if (!m_player)
        return;
    QObject *top = nullptr;
    if (!m_videoSinks.isEmpty())
        top = m_videoSinks.last().data();
    else if (!m_mediaKey.isEmpty() || m_loaded)
        top = m_videoSink.get();
    if (m_player->videoOutput() != top)
        m_player->setVideoOutput(top);
}

void SharedPlaybackPlayer::clearVideoSinks()
{
    m_videoSinks.clear();
    applyVideoSink();
}

void SharedPlaybackPlayer::seek(qint64 positionMs)
{
    if (m_mediaKey.isEmpty())
        return;
    m_pendingPositionMs = qMax<qint64>(0, positionMs);
    applyPendingPosition();
}

bool SharedPlaybackPlayer::playing() const
{
    return m_player
        && m_player->playbackState() == QMediaPlayer::PlayingState;
}

qint64 SharedPlaybackPlayer::position() const
{
    return m_player && m_loaded ? m_player->position() : 0;
}

qint64 SharedPlaybackPlayer::duration() const
{
    return m_player && m_loaded ? m_player->duration() : 0;
}

bool SharedPlaybackPlayer::seekable() const
{
    return m_player && m_loaded && m_player->isSeekable();
}

void SharedPlaybackPlayer::handleSourceInvalidated(const QString &category)
{
    const quint64 join = m_joinGeneration;
    if (join != 0 && m_shared && !m_shared->sessionId().isEmpty())
        m_shared->sourceFailed(join, category);
    unload();
}

void SharedPlaybackPlayer::handlePlayableReady(const QString &mediaKey,
                                               quint64 generation)
{
    if (mediaKey != m_mediaKey || generation != m_loadGeneration
        || m_accountGeneration != m_loadAccountGeneration || !m_fetching) {
        return;
    }
    m_fetching = false;
    const QString url = resolveSource(mediaKey);
    if (generation != m_loadGeneration || mediaKey != m_mediaKey)
        return;
    if (url.isEmpty()) {
        failLoad(QStringLiteral("fetch"));
        return;
    }
    if (!startSource(url))
        failLoad(QStringLiteral("unsupported"));
}

void SharedPlaybackPlayer::handleFetchFailed(const QString &mediaKey,
                                             quint64 generation,
                                             const QString &category)
{
    if (mediaKey != m_mediaKey || generation != m_loadGeneration
        || m_accountGeneration != m_loadAccountGeneration || !m_fetching) {
        return;
    }
    m_fetching = false;
    failLoad(category.isEmpty() ? QStringLiteral("fetch") : category);
}

QString SharedPlaybackPlayer::resolveSource(const QString &mediaKey) const
{
    if (m_ops.resolve)
        return m_ops.resolve(mediaKey);
    return m_bridge ? m_bridge->playableSource(mediaKey) : QString();
}

void SharedPlaybackPlayer::pinSource(const QString &mediaKey)
{
    ++m_pinCount;
    if (m_ops.pin) {
        m_ops.pin(mediaKey);
    } else if (m_bridge) {
        m_bridge->pinPlayable(mediaKey);
    }
}

void SharedPlaybackPlayer::unpinSource(const QString &mediaKey)
{
    ++m_unpinCount;
    if (m_ops.unpin) {
        m_ops.unpin(mediaKey);
    } else if (m_bridge) {
        m_bridge->unpinPlayable(mediaKey);
    }
}

void SharedPlaybackPlayer::cancelSource(const QString &mediaKey)
{
    ++m_fetchCancelCount;
    if (m_ops.cancel) {
        m_ops.cancel(mediaKey);
    } else if (m_bridge) {
        m_bridge->cancelPlayable(mediaKey);
    }
}

void SharedPlaybackPlayer::requestSource()
{
    const quint64 generation = m_loadGeneration;
    const QString key = m_mediaKey;
    m_fetching = true;
    const QString url = resolveSource(key);
    if (generation != m_loadGeneration || key != m_mediaKey || !m_fetching)
        return;
    if (url.isEmpty()) {
        setFetchState(kFetching);
        return;
    }
    m_fetching = false;
    if (!startSource(url))
        failLoad(QStringLiteral("unsupported"));
}

bool SharedPlaybackPlayer::startSource(const QString &url)
{
    if (!isLocalPlayable(url) || m_mediaKey.isEmpty())
        return false;
    ensurePlayer();
    if (m_pinnedMediaKey != m_mediaKey) {
        unpin();
        pinSource(m_mediaKey);
        m_pinnedMediaKey = m_mediaKey;
    }
    m_player->setSource(QUrl(url));
    m_fetching = false;
    setLoaded(true);
    setFetchState(kIdle);
    if (m_shared && m_joinGeneration != 0)
        m_shared->sourceReady(m_joinGeneration);
    if (m_startWhenLoaded)
        play(m_pendingPositionMs);
    return true;
}

void SharedPlaybackPlayer::failLoad(const QString &category)
{
    const quint64 join = m_joinGeneration;
    unload();
    if (join != 0 && m_shared)
        m_shared->sourceFailed(join, category);
    setFetchState(kFailed);
}

void SharedPlaybackPlayer::setLoaded(bool loaded)
{
    if (m_loaded == loaded)
        return;
    m_loaded = loaded;
    Q_EMIT loadedChanged();
}

void SharedPlaybackPlayer::setFetchState(const QString &state)
{
    if (m_fetchState == state)
        return;
    m_fetchState = state;
    Q_EMIT fetchStateChanged();
}

void SharedPlaybackPlayer::cancelFetch()
{
    if (!m_fetching)
        return;
    m_fetching = false;
    const QString key = m_mediaKey;
    if (!key.isEmpty())
        cancelSource(key);
}

void SharedPlaybackPlayer::unpin()
{
    if (m_pinnedMediaKey.isEmpty())
        return;
    const QString key = m_pinnedMediaKey;
    m_pinnedMediaKey.clear();
    unpinSource(key);
}

void SharedPlaybackPlayer::releaseOwnership()
{
    if (m_audibility && m_audibility->owns(ownerKey()))
        m_audibility->release(ownerKey());
}

void SharedPlaybackPlayer::ensurePlayer()
{
    if (m_player) {
        if (!m_videoSink)
            m_videoSink = std::make_unique<QVideoSink>();
        applyVideoSink();
        return;
    }
    m_output = std::make_unique<QAudioOutput>();
    m_videoSink = std::make_unique<QVideoSink>();
    m_player = std::make_unique<QMediaPlayer>();
    m_player->setAudioOutput(m_output.get());
    m_player->setVideoOutput(m_videoSink.get());
    connect(m_player.get(), &QMediaPlayer::playbackStateChanged, this,
            &SharedPlaybackPlayer::playingChanged);
    connect(m_player.get(), &QMediaPlayer::positionChanged, this,
            &SharedPlaybackPlayer::positionChanged);
    connect(m_player.get(), &QMediaPlayer::durationChanged, this,
            &SharedPlaybackPlayer::durationChanged);
    connect(m_player.get(), &QMediaPlayer::seekableChanged, this,
            &SharedPlaybackPlayer::seekableChanged);
    connect(m_player.get(), &QMediaPlayer::mediaStatusChanged, this,
            [this](QMediaPlayer::MediaStatus status) {
                onMediaStatus(int(status));
            });
    connect(m_player.get(), &QMediaPlayer::errorOccurred, this,
            [this](QMediaPlayer::Error error, const QString &) {
                onPlayerError(int(error));
            });
    Q_EMIT playerChanged();
}

void SharedPlaybackPlayer::playGated()
{
    using lightning::media::QtAudioGate;
    QtAudioGate *gate =
        m_audioGate ? m_audioGate.data() : QtAudioGate::current();
    const quint64 tag = ++m_playTag;
    if (!gate) {
        ++m_playerStarts;
        m_player->play();
        return;
    }
    gate->cancel(this);
    m_gateWaiting = true;
    gate->whenReady(
        this,
        [this, tag] {
            if (tag != m_playTag || !m_player || !m_loaded)
                return;
            m_gateWaiting = false;
            ++m_playerStarts;
            m_player->play();
        },
        [this, tag] {
            if (tag != m_playTag || !m_loaded)
                return;
            m_gateWaiting = false;
            failLoad(QStringLiteral("audio"));
        });
}

void SharedPlaybackPlayer::dropWaitingStart()
{
    ++m_playTag;
    m_gateWaiting = false;
    m_startWhenLoaded = false;
    using lightning::media::QtAudioGate;
    if (QtAudioGate *gate =
            m_audioGate ? m_audioGate.data() : QtAudioGate::current())
        gate->cancel(this);
}

void SharedPlaybackPlayer::applyPendingPosition()
{
    if (!m_player || !m_loaded || m_pendingPositionMs < 0)
        return;
    if (!m_player->isSeekable())
        return;
    m_player->setPosition(m_pendingPositionMs);
    m_pendingPositionMs = -1;
}

void SharedPlaybackPlayer::onAudibleOwnerChanged()
{
    if (!m_audibility)
        return;
    const QString owner = m_audibility->audibleOwner();
    if (owner.isEmpty() || owner == ownerKey())
        return;
    dropWaitingStart();
    if (m_player && m_player->playbackState() == QMediaPlayer::PlayingState)
        m_player->pause();
    // Another player took the output: this is a local pause, not a room
    // control, so no pause is broadcast to the joined session.
    if (m_shared && !m_shared->sessionId().isEmpty())
        m_shared->pauseLocally();
}

void SharedPlaybackPlayer::onControllerStateChanged()
{
    if (!m_shared)
        return;
    const auto state = m_shared->state();
    if (state == SharedPlaybackController::State::Idle
        || state == SharedPlaybackController::State::Ended
        || state == SharedPlaybackController::State::Error) {
        unload();
    }
}

void SharedPlaybackPlayer::onControllerSessionChanged()
{
    if (!m_shared)
        return;
    if (m_shared->sessionId().isEmpty())
        unload();
}

void SharedPlaybackPlayer::onMediaStatus(int status)
{
    if (!m_loaded)
        return;
    if (status == int(QMediaPlayer::LoadedMedia)
        || status == int(QMediaPlayer::BufferingMedia)
        || status == int(QMediaPlayer::BufferedMedia)) {
        applyPendingPosition();
        return;
    }
    if (status == int(QMediaPlayer::EndOfMedia)) {
        dropWaitingStart();
        if (m_player->playbackState() != QMediaPlayer::StoppedState)
            m_player->pause();
        Q_EMIT mediaEnded();
        return;
    }
    if (status == int(QMediaPlayer::InvalidMedia))
        failLoad(QStringLiteral("decode"));
}

void SharedPlaybackPlayer::onPlayerError(int error)
{
    if (error == int(QMediaPlayer::NoError) || !m_loaded)
        return;
    qCWarning(lcSharedPlaybackPlayer) << "player error" << error;
    failLoad(QStringLiteral("decode"));
}
