#pragma once

#include <QObject>
#include <QString>

class CallMediaBackend : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;

    enum class TransportHealth : quint8 {
        Connected,
        Disconnected,
        Failed,
    };
    Q_ENUM(TransportHealth)

    virtual void createOffer(const QString &callId) = 0;

    virtual void createAnswer(const QString &callId,
                              const QString &remoteOfferSdp) = 0;

    virtual void setRemoteAnswer(const QString &callId,
                                 const QString &remoteAnswerSdp) = 0;

    virtual void addRemoteCandidate(const QString &callId,
                                    const QString &candidate,
                                    const QString &sdpMid,
                                    int sdpMLineIndex) = 0;

    // ICE servers from the homeserver's /voip/turnServer only (no third-party
    // STUN that would leak the user's IP). The credentials are short-lived
    // TURN secrets: apply, never log or persist.
    virtual void setIceServers(const QStringList &uris,
                               const QString &username,
                               const QString &password) = 0;

    // Microphone mute must stop publishing, not lower a local volume: the peer
    // must receive nothing. The default no-op is safe because the UI gates on
    // supportsMuteControl().
    virtual void setMicrophoneMuted(const QString &callId, bool muted)
    { Q_UNUSED(callId); Q_UNUSED(muted); }

    virtual void setOutputMuted(const QString &callId, bool muted)
    { Q_UNUSED(callId); Q_UNUSED(muted); }

    virtual bool supportsMuteControl() const { return false; }

    virtual bool supportsVideo() const { return false; }

    virtual void prepareCall(const QString &callId, bool video, bool cameraOn)
    { Q_UNUSED(callId); Q_UNUSED(video); Q_UNUSED(cameraOn); }

    virtual void setCameraEnabled(const QString &callId, bool on)
    { Q_UNUSED(callId); Q_UNUSED(on); }

    // A different camera was chosen while the call is live. A backend that
    // can replace only its capture keeps the transport; serial names the
    // request so a late completion cannot revive an old source.
    virtual void cameraSelectionChanged(const QString &callId, quint64 serial)
    { Q_UNUSED(callId); Q_UNUSED(serial); }

    // The same choice is attempted again after a failed switch or a camera-off.
    // Returns whether a capture was started for this serial.
    virtual bool retryCameraSelection(const QString &callId, quint64 serial)
    { Q_UNUSED(callId); Q_UNUSED(serial); return false; }

    virtual void applyNegotiation(const QString &callId, const QString &type,
                                  const QString &sdp)
    { Q_UNUSED(callId); Q_UNUSED(type); Q_UNUSED(sdp); }

    virtual QString localStreamId() const { return {}; }

    virtual void attachVideoSink(bool self, QObject *sink)
    { Q_UNUSED(self); Q_UNUSED(sink); }

    // A backend without a transport reports nothing; the controller treats
    // that as unknown.
    virtual void requestTransportHealth(const QString &callId)
    { Q_UNUSED(callId); }

    // After wake, the retained connection-state value can still repeat the
    // pre-wake result. A backend with a real transport must confirm peer
    // traffic received after this request and report that observation, tagged
    // with probeId, on transportHealthProbeResult.
    virtual void requestTransportHealthAfterResume(const QString &callId,
                                                   quint64 probeId)
    {
        Q_UNUSED(probeId);
        requestTransportHealth(callId);
    }

    virtual void close(const QString &callId) = 0;

Q_SIGNALS:
    void offerReady(const QString &callId, const QString &sdp);
    void answerReady(const QString &callId, const QString &sdp);
    void localCandidate(const QString &callId, const QString &candidate,
                        const QString &sdpMid, int sdpMLineIndex);
    void gatheringComplete(const QString &callId);
    void connected(const QString &callId);
    void transportHealthChanged(const QString &callId,
                                TransportHealth state);
    void transportHealthProbeResult(const QString &callId, quint64 probeId,
                                    TransportHealth state);
    void packetStallChanged(const QString &callId, bool stalled);
    void negotiationReady(const QString &callId, const QString &type,
                          const QString &sdp);
    void remoteVideoChanged(const QString &callId, bool receiving);
    void cameraFailed(const QString &callId, const QString &category);
    void failed(const QString &callId, const QString &category);
};
