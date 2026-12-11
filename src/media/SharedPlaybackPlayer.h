#pragma once

#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <functional>
#include <memory>

class MediaBridge;
class MediaPlaybackController;
class SharedPlaybackController;
class QAudioOutput;
class QMediaPlayer;
class QVideoSink;
namespace lightning::media {
class QtAudioGate;
}

// The one app-owned player for a joined shared-playback session. Timeline
// rows come and go, so this is held by the application and loads only a
// MediaBridge-validated local playable file. It owns exactly one fetch and
// one pin for the current source and releases both when the session, the
// source or the account goes away.
class SharedPlaybackPlayer : public QObject
{
    Q_OBJECT
    Q_MOC_INCLUDE(<QAudioOutput>)
    Q_MOC_INCLUDE(<QMediaPlayer>)
    Q_MOC_INCLUDE(<QVideoSink>)
    Q_PROPERTY(bool loaded READ loaded NOTIFY loadedChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY playingChanged)
    Q_PROPERTY(qint64 position READ position NOTIFY positionChanged)
    Q_PROPERTY(qint64 duration READ duration NOTIFY durationChanged)
    Q_PROPERTY(bool seekable READ seekable NOTIFY seekableChanged)
    Q_PROPERTY(QString fetchState READ fetchState NOTIFY fetchStateChanged)
    Q_PROPERTY(QMediaPlayer *player READ player NOTIFY playerChanged)
    Q_PROPERTY(QAudioOutput *audioOutput READ audioOutput NOTIFY playerChanged)
    Q_PROPERTY(QVideoSink *videoSink READ videoSink NOTIFY playerChanged)

public:
    using SourceResolver = std::function<QString(const QString &mediaKey)>;
    struct PlayableOps {
        SourceResolver resolve;
        std::function<void(const QString &)> pin;
        std::function<void(const QString &)> unpin;
        std::function<void(const QString &)> cancel;
    };

    explicit SharedPlaybackPlayer(QObject *parent = nullptr);
    ~SharedPlaybackPlayer() override;

    void setMediaBridge(MediaBridge *bridge);
    void setAudibility(MediaPlaybackController *playback);
    void setSharedPlayback(SharedPlaybackController *controller);
    // The account the app has bound this player to; a source load is refused
    // while the joined controller names a different account.
    void setAccount(const QString &accountId, quint64 generation);
    // Tests: the audio gate to ask before play() (QtAudioGate.h). Production
    // uses the process's installed gate.
    void setAudioGateForTest(lightning::media::QtAudioGate *gate);
    // Tests: the playable source and its pin/fetch operations, so the
    // counters can be asserted without a real MediaBridge fetch.
    void setPlayableOpsForTest(PlayableOps ops);

    // Starts a paused load for a join generation. Returns the load
    // generation, or 0 when the arguments cannot name a source.
    Q_INVOKABLE quint64 load(quint64 joinGeneration, const QString &mediaKey);
    Q_INVOKABLE void unload();
    Q_INVOKABLE void play(qint64 positionMs = 0);
    Q_INVOKABLE void pause();
    Q_INVOKABLE void seek(qint64 positionMs);

    // Point the session's player at a view's VideoOutput (or a QVideoSink).
    // Views stack: the last attached renders, and detaching it returns the
    // picture to the view below or to the player's own sink.
    Q_INVOKABLE bool attachSink(QObject *output);
    Q_INVOKABLE void detachSink(QObject *output);
    int attachedSinkCountForTest() const { return m_videoSinks.size(); }

    // A redaction, edit or other invalidation of the joined source stops
    // and clears the player and reports the failure to the join.
    void handleSourceInvalidated(const QString &category = {});
    // Delivers the MediaBridge result; a result from a retired load is
    // ignored.
    void handlePlayableReady(const QString &mediaKey, quint64 generation);
    void handleFetchFailed(const QString &mediaKey, quint64 generation,
                           const QString &category);

    bool loaded() const { return m_loaded; }
    bool playing() const;
    qint64 position() const;
    qint64 duration() const;
    bool seekable() const;
    QString fetchState() const { return m_fetchState; }
    QString mediaKey() const { return m_mediaKey; }
    QString ownerKey() const;
    QMediaPlayer *player() const { return m_player.get(); }
    QAudioOutput *audioOutput() const { return m_output.get(); }
    QVideoSink *videoSink() const { return m_videoSink.get(); }

    // Test seams.
    quint64 loadGenerationForTest() const { return m_loadGeneration; }
    QString accountIdForTest() const { return m_accountId; }
    quint64 accountGenerationForTest() const { return m_accountGeneration; }
    int playerStartsForTest() const { return m_playerStarts; }
    int pauseCountForTest() const { return m_pauseCount; }
    int pinCountForTest() const { return m_pinCount; }
    int unpinCountForTest() const { return m_unpinCount; }
    int fetchCancelCountForTest() const { return m_fetchCancelCount; }

Q_SIGNALS:
    void loadedChanged();
    void playingChanged();
    void positionChanged();
    void durationChanged();
    void seekableChanged();
    void fetchStateChanged();
    void playerChanged();
    void mediaEnded();

private:
    void ensurePlayer();
    void applyVideoSink();
    void clearVideoSinks();
    void requestSource();
    bool startSource(const QString &url);
    void failLoad(const QString &category);
    void setLoaded(bool loaded);
    void setFetchState(const QString &state);
    void cancelFetch();
    void unpin();
    void releaseOwnership();
    void playGated();
    void dropWaitingStart();
    void applyPendingPosition();
    void onAudibleOwnerChanged();
    void onControllerStateChanged();
    void onControllerSessionChanged();
    void onMediaStatus(int status);
    void onPlayerError(int error);
    QString resolveSource(const QString &mediaKey) const;
    void pinSource(const QString &mediaKey);
    void unpinSource(const QString &mediaKey);
    void cancelSource(const QString &mediaKey);

    QPointer<MediaBridge> m_bridge;
    QPointer<MediaPlaybackController> m_audibility;
    QPointer<SharedPlaybackController> m_shared;
    QPointer<lightning::media::QtAudioGate> m_audioGate;
    PlayableOps m_ops;

    std::unique_ptr<QAudioOutput> m_output;
    std::unique_ptr<QMediaPlayer> m_player;
    std::unique_ptr<QVideoSink> m_videoSink;
    QList<QPointer<QObject>> m_videoSinks;

    QString m_accountId;
    quint64 m_accountGeneration = 0;
    QString m_mediaKey;
    QString m_pinnedMediaKey;
    quint64 m_joinGeneration = 0;
    quint64 m_loadGeneration = 0;
    quint64 m_loadAccountGeneration = 0;
    quint64 m_nextLoadGeneration = 0;
    bool m_loaded = false;
    bool m_fetching = false;
    bool m_startWhenLoaded = false;
    QString m_fetchState = QStringLiteral("idle");
    qint64 m_pendingPositionMs = -1;
    quint64 m_playTag = 0;
    bool m_gateWaiting = false;
    int m_playerStarts = 0;
    int m_pauseCount = 0;
    int m_pinCount = 0;
    int m_unpinCount = 0;
    int m_fetchCancelCount = 0;
};
