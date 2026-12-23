#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>

class MediaBridge;
namespace lightning::media {
class QtAudioGate;
}
class MediaPlaybackController;
class QAudioDecoder;
class QAudioOutput;
class QMediaDevices;
class QMediaPlayer;
class SettingsManager;

// The one app-owned player for voice messages and audio files.
//
// Timeline rows are views: they are destroyed and rebuilt on every room switch,
// so a player inside a row cannot survive one. This owns the QMediaPlayer, the
// decrypted playable file's pin and the in-flight fetch, and rows (and the
// "now playing" strip or floating card, qml/VoicePlayerBar.qml and
// qml/VoiceMiniPlayer.qml, hosted by Main.qml and TimelinePane) bind to it by
// event id.
//
// A room switch leaves it alone. Sign-out, account switch, shutdown and a
// redaction of the playing event stop it (AppController). A call going live
// pauses it, and the end of that call resumes it if nothing else touched it
// (pausedForCall). The end of a clip clears it, so the bar goes away and the
// row returns to idle; for a voice message, AppController then starts the
// next one from `upNext`, the run of voice messages that followed it in its
// OWN timeline, snapshotted while that timeline was loaded, so the chain does
// not depend on which room is on screen (GitHub #36, design-media B3).
// A partly heard voice message resumes where it was left; its natural end,
// a redaction and an account switch forget that position.
//
// Speed is per kind: voice messages play at the remembered
// SettingsManager::voicePlaybackRate; an audio file starts at 1x and its
// speed belongs to that clip (`rate`).
//
// Media still arrives only through MediaBridge's validated playable path: the
// source is the session-scoped temp file it materialised, never a homeserver
// URL (CLAUDE.md §6). Logs carry no event ids, room ids or media keys.
class VoicePlaybackController : public QObject
{
    Q_OBJECT
    Q_MOC_INCLUDE(<QAudioOutput>)
    Q_MOC_INCLUDE(<QMediaPlayer>)
    Q_PROPERTY(QString eventId READ eventId NOTIFY currentChanged)
    Q_PROPERTY(QString roomId READ roomId NOTIFY currentChanged)
    Q_PROPERTY(QString roomName READ roomName NOTIFY currentChanged)
    Q_PROPERTY(QString threadRootId READ threadRootId NOTIFY currentChanged)
    Q_PROPERTY(QString senderName READ senderName NOTIFY currentChanged)
    Q_PROPERTY(QString senderId READ senderId NOTIFY currentChanged)
    Q_PROPERTY(QString senderAvatarMxc READ senderAvatarMxc
                   NOTIFY currentChanged)
    Q_PROPERTY(QString mediaKey READ mediaKey NOTIFY currentChanged)
    Q_PROPERTY(QString filename READ filename NOTIFY currentChanged)
    Q_PROPERTY(bool isVoice READ isVoice NOTIFY currentChanged)
    Q_PROPERTY(QVariantList waveform READ waveform NOTIFY currentChanged)
    Q_PROPERTY(bool active READ active NOTIFY currentChanged)
    Q_PROPERTY(bool loaded READ loaded NOTIFY loadedChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY playingChanged)
    Q_PROPERTY(QString fetchState READ fetchState NOTIFY fetchStateChanged)
    Q_PROPERTY(QString failureCategory READ failureCategory
                   NOTIFY failureChanged)
    Q_PROPERTY(QString failureReason READ failureReason NOTIFY failureChanged)
    Q_PROPERTY(bool failureRetryable READ failureRetryable
                   NOTIFY failureChanged)
    Q_PROPERTY(qint64 position READ position NOTIFY positionChanged)
    Q_PROPERTY(qint64 duration READ duration NOTIFY durationChanged)
    Q_PROPERTY(bool seekable READ seekable NOTIFY seekableChanged)
    Q_PROPERTY(QString ownerKey READ ownerKey NOTIFY currentChanged)
    Q_PROPERTY(QMediaPlayer *player READ player NOTIFY playerChanged)
    Q_PROPERTY(QAudioOutput *audioOutput READ audioOutput NOTIFY playerChanged)
    Q_PROPERTY(qreal rate READ rate NOTIFY rateChanged)
    Q_PROPERTY(QVariantList upNext READ upNext NOTIFY upNextChanged)
    Q_PROPERTY(bool hasNext READ hasNext NOTIFY upNextChanged)
    Q_PROPERTY(bool pausedForCall READ pausedForCall
                   NOTIFY pausedForCallChanged)
    Q_PROPERTY(bool pausedForDeviceLoss READ pausedForDeviceLoss
                   NOTIFY pausedForDeviceLossChanged)
    // What the player would move to on the next resume; empty when the
    // system names no output. Shown before an explicit resume.
    Q_PROPERTY(QString newOutputName READ newOutputName
                   NOTIFY pausedForDeviceLossChanged)
    Q_PROPERTY(QString trackTitle READ trackTitle NOTIFY metadataChanged)
    Q_PROPERTY(QString trackArtist READ trackArtist NOTIFY metadataChanged)
    Q_PROPERTY(QString artworkSource READ artworkSource
                   NOTIFY metadataChanged)
    Q_PROPERTY(int clipInfoRevision READ clipInfoRevision
                   NOTIFY metadataChanged)
    // Files whose loading goes on after play moved to another one.
    Q_PROPERTY(QStringList keptLoads READ keptLoads NOTIFY keptLoadsChanged)
    Q_PROPERTY(bool rowOnScreen READ rowOnScreen NOTIFY rowOnScreenChanged)
    Q_PROPERTY(QObject *visibleRow READ visibleRow NOTIFY rowOnScreenChanged)
    // Briefly true after playback jumped over a detected silence, so the
    // player can say why the clock moved.
    Q_PROPERTY(bool silenceSkippedRecently READ silenceSkippedRecently
                   NOTIFY silenceSkippedRecentlyChanged)

public:
    using SourceResolver = std::function<QString(const QString &mediaKey)>;
    using RoomNameResolver = std::function<QString(const QString &roomId)>;

    static constexpr qint64 kMinResumeMs = 2000;
    static constexpr qint64 kEndSlackMs = 2000;
    static constexpr int kMaxResumeEntries = 256;

    explicit VoicePlaybackController(QObject *parent = nullptr);
    ~VoicePlaybackController() override;

    void setMediaBridge(MediaBridge *bridge);
    void setAudibility(MediaPlaybackController *playback);
    void setSettings(SettingsManager *settings);
    void setRoomNameResolver(RoomNameResolver resolver);
    void setSourceResolverForTest(SourceResolver resolver);
    // Tests: the audio gate to ask before play() (QtAudioGate.h). Production
    // uses the process's installed gate.
    // Out of line: QPointer needs the complete type to assign.
    void setAudioGateForTest(lightning::media::QtAudioGate *gate);
    int playerStartsForTest() const { return m_playerStarts; }
    // Tests: pretend playback is bound to a device with this id, as
    // QAudioOutput would report on a machine with audio devices.
    void setOutputRouteForTest(const QString &deviceId);

    QString eventId() const { return m_eventId; }
    QString roomId() const { return m_roomId; }
    QString roomName() const { return m_roomName; }
    QString threadRootId() const { return m_threadRootId; }
    QString senderName() const { return m_senderName; }
    QString senderId() const { return m_senderId; }
    QString senderAvatarMxc() const { return m_senderAvatarMxc; }
    QString mediaKey() const { return m_mediaKey; }
    QString filename() const { return m_filename; }
    bool isVoice() const { return m_isVoice; }
    QVariantList waveform() const { return m_waveform; }
    bool active() const { return !m_eventId.isEmpty(); }
    bool loaded() const { return m_loaded; }
    bool playing() const;
    QString fetchState() const { return m_fetchState; }
    QString failureCategory() const { return m_failureCategory; }
    QString failureReason() const { return m_failureReason; }
    bool failureRetryable() const;
    qint64 position() const;
    qint64 duration() const;
    bool seekable() const;
    QString ownerKey() const;
    QMediaPlayer *player() const { return m_player.get(); }
    QAudioOutput *audioOutput() const { return m_output.get(); }
    qreal rate() const;
    QVariantList upNext() const { return m_upNext; }
    bool hasNext() const { return !m_upNext.isEmpty(); }
    bool pausedForCall() const { return m_pausedForCall; }
    bool pausedForDeviceLoss() const { return m_pausedForDeviceLoss; }
    QString newOutputName() const { return m_newRouteName; }
    bool silenceSkippedRecently() const { return m_silenceFlash; }
    QString trackTitle() const;
    QString trackArtist() const;
    QString artworkSource() const;
    int clipInfoRevision() const { return m_clipInfoRevision; }
    QStringList keptLoads() const;
    bool rowOnScreen() const;
    QObject *visibleRow() const;

    Q_INVOKABLE bool isCurrent(const QString &eventId) const;
    Q_INVOKABLE void play(const QString &eventId, const QString &roomId,
                          const QString &mediaKey, const QVariantMap &meta);
    Q_INVOKABLE void toggle(const QString &eventId, const QString &roomId,
                            const QString &mediaKey, const QVariantMap &meta);
    Q_INVOKABLE void togglePlayPause();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void resume();
    Q_INVOKABLE void seek(qint64 positionMs);
    Q_INVOKABLE void stop();
    Q_INVOKABLE void retry();
    void clearSession();
    Q_INVOKABLE bool playNext();
    Q_INVOKABLE void restart();
    Q_INVOKABLE     void setRate(qreal rate);
    qreal volume() const;
    // Connected to QMediaDevices::audioOutputsChanged; tests call it directly
    // to simulate a device change.
    void handleAudioOutputsChanged();
    Q_INVOKABLE void setVolume(qreal volume);
    Q_INVOKABLE QVariantMap clipInfo(const QString &mediaKey) const;
    Q_INVOKABLE void rememberEventCover(const QString &mediaKey,
                                        const QString &source);
    Q_INVOKABLE void reportRowVisible(QObject *row, const QString &eventId,
                                      bool visible);

    void reclaimAudibility();
    void setUpNext(const QVariantList &queue);
    void pauseForCall();
    void resumeAfterCall();
    void handleRedaction(const QString &roomId, const QString &eventId);

Q_SIGNALS:
    void keptLoadsChanged();
    /// A clip played to its end on its own (not stopped, paused, replaced or
    /// redacted). Emitted after the player was cleared, so a listener may
    /// start the next clip. AppController uses it for auto-play-next.
    /// `upNext` is the run that followed it, as it stood when it ended.
    void clipFinished(const QString &eventId, const QString &roomId,
                      const QString &threadRootId, bool isVoice,
                      const QVariantList &upNext = {});
    void currentChanged();
    void loadedChanged();
    void playingChanged();
    void fetchStateChanged();
    void failureChanged();
    void positionChanged();
    void durationChanged();
    void seekableChanged();
    void playerChanged();
    void rateChanged();
    void upNextChanged();
    void pausedForCallChanged();
    void pausedForDeviceLossChanged();
    void metadataChanged();
    void rowOnScreenChanged();
    void silenceSkippedRecentlyChanged();

private:
    void ensurePlayer();
    void startOrFetch();
    void startSource(const QString &url);
    void playGated();
    void dropWaitingStart();
    void setFetchState(const QString &state);
    void clearFailure();
    void failWith(const QString &category);
    static QString reasonForCategory(const QString &category);
    void setLoaded(bool loaded);
    void cancelFetch();
    void unpin();
    void applySettings();
    void onAudibleOwnerChanged();
    void onToggleRequested(const QString &ownerKey);
    void onPlayableReady(const QString &cacheKey);
    void onFetchFailed(const QString &cacheKey, const QString &category);
    void onMediaStatus(int status);
    void readMetadata();
    void extractEmbeddedArtwork(const QString &mediaKey,
                                const QString &localFile);
    void applyPendingSeek();
    void setPausedForCall(bool paused);
    void pauseForDeviceLoss();
    void setPausedForDeviceLoss(bool paused);
    void maybeSkipSilence(qint64 positionMs);
    void maybeAnalyze();
    void stopAnalysis();
    void finishAnalysis(quint64 tag);
    void applyVolumeGain();
    void onRowDestroyed(QObject *row);
    void rememberResumePosition();
    void forgetResumePosition(const QString &eventId);
    QString cacheKey() const;

    QPointer<MediaBridge> m_bridge;
    QPointer<MediaPlaybackController> m_audibility;
    QPointer<SettingsManager> m_settings;
    RoomNameResolver m_roomNameResolver;
    SourceResolver m_testSourceResolver;

    std::unique_ptr<QAudioOutput> m_output;
    std::unique_ptr<QMediaPlayer> m_player;
    std::unique_ptr<QMediaDevices> m_devices;
    // The output device id playback is bound to, and the system default it
    // was, so a later device event can be judged against them. Empty when
    // the system named no device (headless CI): then nothing pauses.
    QString m_routeId;
    QString m_defaultRouteId;
    QString m_newRouteName;
    bool m_pausedForDeviceLoss = false;

    QString m_eventId;
    QString m_roomId;
    QString m_roomName;
    QString m_threadRootId;
    QString m_senderName;
    QString m_senderId;
    QString m_senderAvatarMxc;
    QString m_mediaKey;
    QString m_filename;
    bool m_isVoice = false;
    QVariantList m_waveform;
    qint64 m_declaredDurationMs = 0;
    bool m_loaded = false;
    QString m_fetchState = QStringLiteral("idle");
    QString m_failureCategory;
    QString m_failureReason;
    // The media key with an outstanding fetch, and the one pinned against LRU
    // eviction while the player holds its file open.
    QString m_fetchingKey;
    QString m_pinnedKey;
    QPointer<lightning::media::QtAudioGate> m_audioGate;
    // Bumped by every play request, pause and stop: a start the gate released
    // late runs only if it is still the newest request.
    quint64 m_playTag = 0;
    int m_playerStarts = 0;
    bool m_gateWaiting = false;

    QVariantList m_upNext;
    qreal m_clipRate = 1.0;
    bool m_pausedForCall = false;
    bool m_callPausing = false;
    qint64 m_pendingSeekMs = -1;
    QSet<QObject *> m_visibleRows;
    QHash<QString, QVariantMap> m_clipInfo;
    QStringList m_clipInfoOrder;
    int m_clipInfoRevision = 0;
    QSet<QString> m_embeddedArtChecked;
    quint64 m_coverSession = 0;
    // Where each partly heard voice message was left, for this account/session
    // only (clearSession drops it). Keyed by event id, bounded like clipInfo.
    QHash<QString, qint64> m_resume;
    QStringList m_resumeOrder;

    // Local-only listening assistance for voice messages. The decoder never
    // leaves this process and only ever reads the session's playable temp
    // file; analysis is bounded to the clip's first minutes.
    std::unique_ptr<QAudioDecoder> m_analyzer;
    quint64 m_analysisTag = 0;
    bool m_analyzeSilence = false;
    bool m_analyzeLevel = false;
    bool m_anFormatBad = false;
    int m_anBlocks = 0;
    int m_anN = 0;
    double m_anSq = 0.0;
    QList<float> m_anRms;
    QList<QPair<qint64, qint64>> m_silences;
    qreal m_levelGain = 1.0;
    bool m_silenceFlash = false;
    QTimer m_silenceFlashTimer;
};
