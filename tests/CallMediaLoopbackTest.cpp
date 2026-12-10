// The real WebRTC handshake, no mocks: two GstCallMediaBackend instances in
// one process exchange SDP and trickled ICE as CallController wires them over
// Matrix, and must reach CONNECTED over loopback host candidates with
// DTLS-SRTP and Opus RTP flowing (test-tone mode, so no audio device is
// needed). Without the GStreamer plugins the suite skips: an absent engine is
// a supported configuration.
//
// Also the video offers Element and Nheko send to a legacy call: this engine
// is audio only, and it used to accept the video section and link the video
// track into the Opus chain, which stopped the whole transport.
#include <QtTest/QtTest>

#include <QMutex>
#include <QColor>
#include <QPointer>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStringList>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoSink>

#include <gst/gst.h>
#define GST_USE_UNSTABLE_API
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

#include <atomic>

#if defined(Q_OS_UNIX)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "calls/GstCallMediaBackend.h"
#include "calls/RtpVp8Payloader.h"

namespace {

class SilentUdpPort
{
public:
    SilentUdpPort()
    {
#if defined(Q_OS_UNIX)
        m_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (m_fd < 0)
            return;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof address;
        if (::bind(m_fd, reinterpret_cast<sockaddr *>(&address), length) == 0
            && ::getsockname(m_fd, reinterpret_cast<sockaddr *>(&address),
                             &length)
                == 0) {
            m_port = ntohs(address.sin_port);
        }
#endif
    }
    ~SilentUdpPort()
    {
#if defined(Q_OS_UNIX)
        if (m_fd >= 0)
            ::close(m_fd);
#endif
    }
    int port() const { return m_port; }
    QStringList asStunServer() const
    {
        return { QStringLiteral("stun:127.0.0.1:%1").arg(m_port) };
    }

private:
    int m_fd = -1;
    int m_port = 0;
};

constexpr int kRetiredOnceGatheringEndsWithinMs =
    lightning::webrtc::Retirer::kGatheringBoundMs + 3000;
static_assert(kRetiredOnceGatheringEndsWithinMs
                  < lightning::webrtc::Retirer::kGatheringHardBoundMs,
              "the wait is meant to be shorter than the hard bound");

const char kElementVideoOffer[] = R"SDP(v=0
o=- 3875380875183614964 2 IN IP4 127.0.0.1
s=-
t=0 0
a=group:BUNDLE 0 1
a=extmap-allow-mixed
a=msid-semantic: WMS 0bef0d1b-a1ca-49bd-8192-f665f62d73e3
m=audio 9 UDP/TLS/RTP/SAVPF 111 63 9 0 8 13 110 126
c=IN IP4 0.0.0.0
a=rtcp:9 IN IP4 0.0.0.0
a=ice-ufrag:TtgY
a=ice-pwd:0123456789abcdefghijklmn
a=ice-options:trickle
a=fingerprint:sha-256 7C:1C:49:0F:43:DE:EA:64:BB:80:AD:AB:0A:23:90:E7:9C:67:48:D6:A2:58:7F:AB:56:9A:56:65:27:CB:C6:43
a=setup:actpass
a=mid:0
a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level
a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time
a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01
a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid
a=sendrecv
a=msid:0bef0d1b-a1ca-49bd-8192-f665f62d73e3 17aaf9df-0588-40fc-907e-4885e0bfdb82
a=rtcp-mux
a=rtcp-rsize
a=rtcp-xr:rcvr-rtt=all
a=rtcp-fb:111 rrtr
a=rtcp-fb:63 rrtr
a=rtcp-fb:9 rrtr
a=rtcp-fb:0 rrtr
a=rtcp-fb:8 rrtr
a=rtcp-fb:13 rrtr
a=rtcp-fb:110 rrtr
a=rtcp-fb:126 rrtr
a=rtpmap:111 opus/48000/2
a=rtcp-fb:111 transport-cc
a=fmtp:111 minptime=10;usedtx=1;useinbandfec=1
a=rtpmap:63 red/48000/2
a=fmtp:63 111/111
a=rtpmap:9 G722/8000
a=rtpmap:0 PCMU/8000
a=rtpmap:8 PCMA/8000
a=rtpmap:13 CN/8000
a=rtpmap:110 telephone-event/48000
a=rtpmap:126 telephone-event/8000
a=ssrc:1211291690 cname:4ZKh4Wl2LSfpuzHr
a=ssrc:1211291690 msid:0bef0d1b-a1ca-49bd-8192-f665f62d73e3 17aaf9df-0588-40fc-907e-4885e0bfdb82
m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 104 107 108 109 114 115 116 117 39 40 45 46 98 99 100 101 118 119 120
c=IN IP4 0.0.0.0
a=rtcp:9 IN IP4 0.0.0.0
a=ice-ufrag:TtgY
a=ice-pwd:0123456789abcdefghijklmn
a=ice-options:trickle
a=fingerprint:sha-256 7C:1C:49:0F:43:DE:EA:64:BB:80:AD:AB:0A:23:90:E7:9C:67:48:D6:A2:58:7F:AB:56:9A:56:65:27:CB:C6:43
a=setup:actpass
a=mid:1
a=extmap:14 urn:ietf:params:rtp-hdrext:toffset
a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time
a=extmap:13 urn:3gpp:video-orientation
a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01
a=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay
a=extmap:6 http://www.webrtc.org/experiments/rtp-hdrext/video-content-type
a=extmap:7 http://www.webrtc.org/experiments/rtp-hdrext/video-timing
a=extmap:8 http://www.webrtc.org/experiments/rtp-hdrext/color-space
a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid
a=extmap:10 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id
a=extmap:11 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id
a=sendrecv
a=msid:0bef0d1b-a1ca-49bd-8192-f665f62d73e3 f83065b8-c935-47a8-9e53-59e6c6143507
a=rtcp-mux
a=rtcp-rsize
a=rtcp-xr:rcvr-rtt=all
a=rtcp-fb:96 rrtr
a=rtcp-fb:97 rrtr
a=rtcp-fb:102 rrtr
a=rtcp-fb:103 rrtr
a=rtcp-fb:104 rrtr
a=rtcp-fb:107 rrtr
a=rtcp-fb:108 rrtr
a=rtcp-fb:109 rrtr
a=rtcp-fb:114 rrtr
a=rtcp-fb:115 rrtr
a=rtcp-fb:116 rrtr
a=rtcp-fb:117 rrtr
a=rtcp-fb:39 rrtr
a=rtcp-fb:40 rrtr
a=rtcp-fb:45 rrtr
a=rtcp-fb:46 rrtr
a=rtcp-fb:98 rrtr
a=rtcp-fb:99 rrtr
a=rtcp-fb:100 rrtr
a=rtcp-fb:101 rrtr
a=rtcp-fb:118 rrtr
a=rtcp-fb:119 rrtr
a=rtcp-fb:120 rrtr
a=rtpmap:96 VP8/90000
a=rtcp-fb:96 goog-remb
a=rtcp-fb:96 transport-cc
a=rtcp-fb:96 ccm fir
a=rtcp-fb:96 nack
a=rtcp-fb:96 nack pli
a=rtpmap:97 rtx/90000
a=fmtp:97 apt=96
a=rtpmap:102 H264/90000
a=rtcp-fb:102 goog-remb
a=rtcp-fb:102 transport-cc
a=rtcp-fb:102 ccm fir
a=rtcp-fb:102 nack
a=rtcp-fb:102 nack pli
a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f
a=rtpmap:103 rtx/90000
a=fmtp:103 apt=102
a=rtpmap:104 H264/90000
a=rtcp-fb:104 goog-remb
a=rtcp-fb:104 transport-cc
a=rtcp-fb:104 ccm fir
a=rtcp-fb:104 nack
a=rtcp-fb:104 nack pli
a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42001f
a=rtpmap:107 rtx/90000
a=fmtp:107 apt=104
a=rtpmap:108 H264/90000
a=rtcp-fb:108 goog-remb
a=rtcp-fb:108 transport-cc
a=rtcp-fb:108 ccm fir
a=rtcp-fb:108 nack
a=rtcp-fb:108 nack pli
a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f
a=rtpmap:109 rtx/90000
a=fmtp:109 apt=108
a=rtpmap:114 H264/90000
a=rtcp-fb:114 goog-remb
a=rtcp-fb:114 transport-cc
a=rtcp-fb:114 ccm fir
a=rtcp-fb:114 nack
a=rtcp-fb:114 nack pli
a=fmtp:114 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42e01f
a=rtpmap:115 rtx/90000
a=fmtp:115 apt=114
a=rtpmap:116 H264/90000
a=rtcp-fb:116 goog-remb
a=rtcp-fb:116 transport-cc
a=rtcp-fb:116 ccm fir
a=rtcp-fb:116 nack
a=rtcp-fb:116 nack pli
a=fmtp:116 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d001f
a=rtpmap:117 rtx/90000
a=fmtp:117 apt=116
a=rtpmap:39 H264/90000
a=rtcp-fb:39 goog-remb
a=rtcp-fb:39 transport-cc
a=rtcp-fb:39 ccm fir
a=rtcp-fb:39 nack
a=rtcp-fb:39 nack pli
a=fmtp:39 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=4d001f
a=rtpmap:40 rtx/90000
a=fmtp:40 apt=39
a=rtpmap:45 AV1/90000
a=rtcp-fb:45 goog-remb
a=rtcp-fb:45 transport-cc
a=rtcp-fb:45 ccm fir
a=rtcp-fb:45 nack
a=rtcp-fb:45 nack pli
a=fmtp:45 level-idx=5;profile=0;tier=0
a=rtpmap:46 rtx/90000
a=fmtp:46 apt=45
a=rtpmap:98 VP9/90000
a=rtcp-fb:98 goog-remb
a=rtcp-fb:98 transport-cc
a=rtcp-fb:98 ccm fir
a=rtcp-fb:98 nack
a=rtcp-fb:98 nack pli
a=fmtp:98 profile-id=0
a=rtpmap:99 rtx/90000
a=fmtp:99 apt=98
a=rtpmap:100 VP9/90000
a=rtcp-fb:100 goog-remb
a=rtcp-fb:100 transport-cc
a=rtcp-fb:100 ccm fir
a=rtcp-fb:100 nack
a=rtcp-fb:100 nack pli
a=fmtp:100 profile-id=2
a=rtpmap:101 rtx/90000
a=fmtp:101 apt=100
a=rtpmap:118 red/90000
a=rtpmap:119 rtx/90000
a=fmtp:119 apt=118
a=rtpmap:120 ulpfec/90000
a=ssrc-group:FID 859673104 379345268
a=ssrc:859673104 cname:4ZKh4Wl2LSfpuzHr
a=ssrc:859673104 msid:0bef0d1b-a1ca-49bd-8192-f665f62d73e3 f83065b8-c935-47a8-9e53-59e6c6143507
a=ssrc:379345268 cname:4ZKh4Wl2LSfpuzHr
a=ssrc:379345268 msid:0bef0d1b-a1ca-49bd-8192-f665f62d73e3 f83065b8-c935-47a8-9e53-59e6c6143507)SDP";

QString crlf(const char *text)
{
    QString sdp = QString::fromUtf8(text);
    sdp.replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
    return sdp + QStringLiteral("\r\n");
}

GstPadProbeReturn countBuffer(GstPad *, GstPadProbeInfo *, gpointer counter)
{
    static_cast<std::atomic<int> *>(counter)->fetch_add(1);
    return GST_PAD_PROBE_OK;
}

QColor centreColour(QVideoFrame frame)
{
    if (!frame.isValid() || !frame.map(QVideoFrame::ReadOnly))
        return {};
    QColor colour;
    const uchar *bits = frame.bits(0);
    if (bits) {
        const int x = frame.width() / 2;
        const int y = frame.height() / 2;
        const uchar *pixel =
            bits + y * frame.bytesPerLine(0) + x * 4;
        colour = QColor(pixel[0], pixel[1], pixel[2], pixel[3]);
    }
    frame.unmap();
    return colour;
}

bool looksRed(const QColor &colour)
{
    return colour.isValid() && colour.red() > 120 && colour.green() < 100
        && colour.blue() < 100;
}

bool looksGreen(const QColor &colour)
{
    return colour.isValid() && colour.green() > 120 && colour.red() < 100
        && colour.blue() < 100;
}

bool looksBlue(const QColor &colour)
{
    return colour.isValid() && colour.blue() > 120 && colour.red() < 100
        && colour.green() < 100;
}

[[maybe_unused]] int unusedFd()
{
#if defined(Q_OS_LINUX)
    return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
#else
    return -1;
#endif
}

[[maybe_unused]] bool fdIsClosed(int fd)
{
#if defined(Q_OS_LINUX)
    return fd >= 0 && ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
#else
    Q_UNUSED(fd);
    return true;
#endif
}

class AvOfferer : public QObject
{
    Q_OBJECT
public:
    AvOfferer()
    {
        GError *error = nullptr;
        m_pipeline = gst_parse_launch(
            "webrtcbin name=w bundle-policy=max-compat "
            "audiotestsrc is-live=true freq=600 ! opusenc "
            "! rtpopuspay pt=111 "
            "! application/x-rtp,media=audio,encoding-name=OPUS,payload=111 "
            "! w. "
            "videotestsrc is-live=true "
            "! video/x-raw,width=320,height=240,framerate=15/1 "
            "! vp8enc deadline=1 ! rtpvp8pay pt=96 "
            "! application/x-rtp,media=video,encoding-name=VP8,payload=96 "
            "! w. ",
            &error);
        if (error) {
            g_error_free(error);
            if (m_pipeline)
                gst_object_unref(m_pipeline);
            m_pipeline = nullptr;
            return;
        }
        m_webrtc = gst_bin_get_by_name(GST_BIN(m_pipeline), "w");
        g_signal_connect(m_webrtc, "pad-added", G_CALLBACK(onPadAdded), this);
        g_signal_connect(m_webrtc, "on-ice-candidate",
                         G_CALLBACK(onIceCandidate), this);
        gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    }
    ~AvOfferer() override
    {
        if (!m_pipeline)
            return;
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        g_signal_handlers_disconnect_by_data(m_webrtc, this);
        gst_object_unref(m_webrtc);
        gst_object_unref(m_pipeline);
    }
    bool valid() const { return m_pipeline != nullptr; }
    int audioPacketsReceived() const { return m_audioPackets.load(); }

    void createOffer()
    {
        g_signal_emit_by_name(
            m_webrtc, "create-offer", nullptr,
            gst_promise_new_with_change_func(onOffer, this, nullptr));
    }
    void setRemoteAnswer(const QString &sdp)
    {
        GstSDPMessage *message = nullptr;
        if (gst_sdp_message_new_from_text(sdp.toUtf8().constData(), &message)
            != GST_SDP_OK) {
            if (message)
                gst_sdp_message_free(message);
            return;
        }
        GstWebRTCSessionDescription *answer =
            gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_ANSWER,
                                               message);
        g_signal_emit_by_name(m_webrtc, "set-remote-description", answer,
                              nullptr);
        gst_webrtc_session_description_free(answer);
    }
    void addRemoteCandidate(int mline, const QString &candidate)
    {
        if (candidate.trimmed().isEmpty())
            return;
        g_signal_emit_by_name(m_webrtc, "add-ice-candidate",
                              static_cast<guint>(qMax(0, mline)),
                              candidate.toUtf8().constData());
    }

Q_SIGNALS:
    void offerReady(const QString &sdp, int sections);
    void localCandidate(int mline, const QString &candidate);

private:
    static void onOffer(GstPromise *promise, gpointer data)
    {
        auto *self = static_cast<AvOfferer *>(data);
        GstWebRTCSessionDescription *offer = nullptr;
        if (gst_promise_wait(promise) == GST_PROMISE_RESULT_REPLIED) {
            gst_structure_get(gst_promise_get_reply(promise), "offer",
                              GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer,
                              nullptr);
        }
        gst_promise_unref(promise);
        if (!offer)
            return;
        const int sections =
            static_cast<int>(gst_sdp_message_medias_len(offer->sdp));
        gchar *text = gst_sdp_message_as_text(offer->sdp);
        const QString sdp = QString::fromUtf8(text);
        g_free(text);
        if (sections >= 2) {
            g_signal_emit_by_name(self->m_webrtc, "set-local-description",
                                  offer, nullptr);
        }
        gst_webrtc_session_description_free(offer);
        QPointer<AvOfferer> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, sdp, sections] {
                if (guard)
                    Q_EMIT guard->offerReady(sdp, sections);
            },
            Qt::QueuedConnection);
    }
    static void onIceCandidate(GstElement *, guint mline, gchar *candidate,
                               gpointer data)
    {
        auto *self = static_cast<AvOfferer *>(data);
        QPointer<AvOfferer> guard(self);
        const QString line = QString::fromUtf8(candidate);
        const int index = static_cast<int>(mline);
        QMetaObject::invokeMethod(
            self,
            [guard, index, line] {
                if (guard)
                    Q_EMIT guard->localCandidate(index, line);
            },
            Qt::QueuedConnection);
    }
    static void onPadAdded(GstElement *, GstPad *pad, gpointer data)
    {
        auto *self = static_cast<AvOfferer *>(data);
        if (GST_PAD_DIRECTION(pad) != GST_PAD_SRC)
            return;
        GstCaps *caps = gst_pad_get_current_caps(pad);
        if (!caps)
            caps = gst_pad_query_caps(pad, nullptr);
        bool audio = false;
        if (caps && gst_caps_get_size(caps) > 0) {
            const gchar *media = gst_structure_get_string(
                gst_caps_get_structure(caps, 0), "media");
            audio = g_strcmp0(media, "audio") == 0;
        }
        if (caps)
            gst_caps_unref(caps);
        GstElement *bin = gst_parse_bin_from_description(
            audio ? "rtpopusdepay ! opusdec ! fakesink sync=false"
                  : "fakesink sync=false async=false",
            TRUE, nullptr);
        gst_bin_add(GST_BIN(self->m_pipeline), bin);
        gst_element_sync_state_with_parent(bin);
        GstPad *sink = gst_element_get_static_pad(bin, "sink");
        if (audio) {
            gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, countBuffer,
                              &self->m_audioPackets, nullptr);
        }
        gst_pad_link(pad, sink);
        gst_object_unref(sink);
    }

    GstElement *m_pipeline = nullptr;
    GstElement *m_webrtc = nullptr;
    std::atomic<int> m_audioPackets{0};
};

}

namespace {
struct SlowStartMic11 {
    GstBin parent;
};
struct SlowStartMic11Class {
    GstBinClass parent_class;
};
G_DEFINE_TYPE(SlowStartMic11, slow_start_mic11, GST_TYPE_BIN)

constexpr int kSlowMicStartMs = 2500;

GstStateChangeReturn slowStartMic11ChangeState(GstElement *element,
                                               GstStateChange transition)
{
    if (transition == GST_STATE_CHANGE_READY_TO_PAUSED)
        g_usleep(gulong(kSlowMicStartMs) * 1000);
    return GST_ELEMENT_CLASS(slow_start_mic11_parent_class)
        ->change_state(element, transition);
}

void slow_start_mic11_init(SlowStartMic11 *self)
{
    GstElement *device = gst_element_factory_make("audiotestsrc", nullptr);
    g_object_set(device, "is-live", TRUE, "volume", 0.05, nullptr);
    gst_bin_add(GST_BIN(self), device);
    GstPad *inner = gst_element_get_static_pad(device, "src");
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("src", inner));
    gst_object_unref(inner);
}

void slow_start_mic11_class_init(SlowStartMic11Class *klass)
{
    gst_element_class_set_static_metadata(
        GST_ELEMENT_CLASS(klass), "Slow-start microphone (test)",
        "Source/Audio", "A capture whose sound server answers late",
        "Lightning");
    GST_ELEMENT_CLASS(klass)->change_state = slowStartMic11ChangeState;
}

bool registerSlowStartMic11()
{
    static const bool registered = gst_element_register(
        nullptr, "lightningslowstartmic11", GST_RANK_NONE,
        slow_start_mic11_get_type());
    return registered;
}

const QString kSlowFront = QStringLiteral(
    "lightningslowstartmic11 name=micsrc ! audioconvert ! audioresample");

struct SlowStopMic11 {
    GstBin parent;
};
struct SlowStopMic11Class {
    GstBinClass parent_class;
};
G_DEFINE_TYPE(SlowStopMic11, slow_stop_mic11, GST_TYPE_BIN)

GstStateChangeReturn slowStopMic11ChangeState(GstElement *element,
                                              GstStateChange transition)
{
    if (transition == GST_STATE_CHANGE_PAUSED_TO_READY)
        g_usleep(gulong(kSlowMicStartMs) * 1000);
    return GST_ELEMENT_CLASS(slow_stop_mic11_parent_class)
        ->change_state(element, transition);
}

void slow_stop_mic11_init(SlowStopMic11 *self)
{
    GstElement *device = gst_element_factory_make("audiotestsrc", nullptr);
    g_object_set(device, "is-live", TRUE, "volume", 0.05, nullptr);
    gst_bin_add(GST_BIN(self), device);
    GstPad *inner = gst_element_get_static_pad(device, "src");
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("src", inner));
    gst_object_unref(inner);
}

void slow_stop_mic11_class_init(SlowStopMic11Class *klass)
{
    gst_element_class_set_static_metadata(
        GST_ELEMENT_CLASS(klass), "Slow-stop microphone (test)",
        "Source/Audio", "A capture whose sound server stopped answering",
        "Lightning");
    GST_ELEMENT_CLASS(klass)->change_state = slowStopMic11ChangeState;
}

struct SlowOpenSink11 {
    GstBin parent;
};
struct SlowOpenSink11Class {
    GstBinClass parent_class;
};
G_DEFINE_TYPE(SlowOpenSink11, slow_open_sink11, GST_TYPE_BIN)

GstStateChangeReturn slowOpenSink11ChangeState(GstElement *element,
                                               GstStateChange transition)
{
    if (transition == GST_STATE_CHANGE_NULL_TO_READY)
        g_usleep(gulong(kSlowMicStartMs) * 1000);
    return GST_ELEMENT_CLASS(slow_open_sink11_parent_class)
        ->change_state(element, transition);
}

void slow_open_sink11_init(SlowOpenSink11 *self)
{
    GstElement *sink = gst_element_factory_make("fakesink", nullptr);
    g_object_set(sink, "sync", FALSE, nullptr);
    gst_bin_add(GST_BIN(self), sink);
    GstPad *inner = gst_element_get_static_pad(sink, "sink");
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("sink", inner));
    gst_object_unref(inner);
}

void slow_open_sink11_class_init(SlowOpenSink11Class *klass)
{
    gst_element_class_set_static_metadata(
        GST_ELEMENT_CLASS(klass), "Slow-open output (test)", "Sink/Audio",
        "An output whose sound server answers late", "Lightning");
    GST_ELEMENT_CLASS(klass)->change_state = slowOpenSink11ChangeState;
}

bool registerSlowOpenSink11()
{
    static const bool registered = gst_element_register(
        nullptr, "lightningslowopensink11", GST_RANK_NONE,
        slow_open_sink11_get_type());
    return registered;
}

bool registerSlowStopMic11()
{
    static const bool registered = gst_element_register(
        nullptr, "lightningslowstopmic11", GST_RANK_NONE,
        slow_stop_mic11_get_type());
    return registered;
}

class FakeMediaBackend : public CallMediaBackend
{
public:
    using CallMediaBackend::CallMediaBackend;
    void createOffer(const QString &) override {}
    void createAnswer(const QString &, const QString &) override {}
    void setRemoteAnswer(const QString &, const QString &) override {}
    void addRemoteCandidate(const QString &, const QString &, const QString &,
                            int) override {}
    void setIceServers(const QStringList &, const QString &,
                       const QString &) override {}
    void close(const QString &) override {}
    void deliverHealth(const QString &callId, TransportHealth health)
    { Q_EMIT transportHealthChanged(callId, health); }
};

struct FailStartMic11 {
    GstBin parent;
};
struct FailStartMic11Class {
    GstBinClass parent_class;
};
G_DEFINE_TYPE(FailStartMic11, fail_start_mic11, GST_TYPE_BIN)

GstStateChangeReturn failStartMic11ChangeState(GstElement *element,
                                               GstStateChange transition)
{
    if (transition == GST_STATE_CHANGE_READY_TO_PAUSED)
        return GST_STATE_CHANGE_FAILURE;
    return GST_ELEMENT_CLASS(fail_start_mic11_parent_class)
        ->change_state(element, transition);
}

void fail_start_mic11_init(FailStartMic11 *self)
{
    GstElement *device = gst_element_factory_make("audiotestsrc", nullptr);
    g_object_set(device, "is-live", TRUE, "volume", 0.05, nullptr);
    gst_bin_add(GST_BIN(self), device);
    GstPad *inner = gst_element_get_static_pad(device, "src");
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("src", inner));
    gst_object_unref(inner);
}

void fail_start_mic11_class_init(FailStartMic11Class *klass)
{
    gst_element_class_set_static_metadata(
        GST_ELEMENT_CLASS(klass), "Never-starting microphone (test)",
        "Source/Audio", "A capture that refuses to start", "Lightning");
    GST_ELEMENT_CLASS(klass)->change_state = failStartMic11ChangeState;
}

bool registerFailStartMic11()
{
    static const bool registered = gst_element_register(
        nullptr, "lightningfailstartmic11", GST_RANK_NONE,
        fail_start_mic11_get_type());
    return registered;
}

const QString kFailStartFront = QStringLiteral(
    "lightningfailstartmic11 name=micsrc ! audioconvert ! audioresample");

std::atomic<bool> g_gateReached{false};
std::atomic<bool> g_gateOpen{false};

struct GateFailSink11 {
    GstBin parent;
};
struct GateFailSink11Class {
    GstBinClass parent_class;
};
G_DEFINE_TYPE(GateFailSink11, gate_fail_sink11, GST_TYPE_BIN)

GstStateChangeReturn gateFailSink11ChangeState(GstElement *element,
                                               GstStateChange transition)
{
    if (transition == GST_STATE_CHANGE_NULL_TO_READY) {
        g_gateReached.store(true);
        for (int i = 0; i < 20000 && !g_gateOpen.load(); ++i)
            g_usleep(1000);
        return GST_STATE_CHANGE_FAILURE;
    }
    return GST_ELEMENT_CLASS(gate_fail_sink11_parent_class)
        ->change_state(element, transition);
}

void gate_fail_sink11_init(GateFailSink11 *self)
{
    GstElement *sink = gst_element_factory_make("fakesink", nullptr);
    g_object_set(sink, "sync", FALSE, nullptr);
    gst_bin_add(GST_BIN(self), sink);
    GstPad *inner = gst_element_get_static_pad(sink, "sink");
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("sink", inner));
    gst_object_unref(inner);
}

void gate_fail_sink11_class_init(GateFailSink11Class *klass)
{
    gst_element_class_set_static_metadata(
        GST_ELEMENT_CLASS(klass), "Gated failing output (test)", "Sink/Audio",
        "An output that fails when the test lets it", "Lightning");
    GST_ELEMENT_CLASS(klass)->change_state = gateFailSink11ChangeState;
}

bool registerGateFailSink11()
{
    static const bool registered = gst_element_register(
        nullptr, "lightninggatefailsink11", GST_RANK_NONE,
        gate_fail_sink11_get_type());
    g_gateReached.store(false);
    g_gateOpen.store(false);
    return registered;
}

class WarningCapture
{
public:
    WarningCapture()
    {
        {
            QMutexLocker lock(&m_mutex);
            m_warnings.clear();
        }
        m_previous = qInstallMessageHandler(&WarningCapture::record);
    }
    ~WarningCapture() { qInstallMessageHandler(m_previous); }

    QStringList warnings()
    {
        QMutexLocker lock(&m_mutex);
        return m_warnings;
    }
    bool contains(const QString &text)
    {
        const QStringList all = warnings();
        for (const QString &line : all)
            if (line.contains(text))
                return true;
        return false;
    }

private:
    static void record(QtMsgType type, const QMessageLogContext &,
                       const QString &message)
    {
        if (type != QtWarningMsg)
            return;
        QMutexLocker lock(&m_mutex);
        m_warnings.append(message);
    }

    static QMutex m_mutex;
    static QStringList m_warnings;
    QtMessageHandler m_previous = nullptr;
};

QMutex WarningCapture::m_mutex;
QStringList WarningCapture::m_warnings;

struct SlowStopCamera11 {
    GstBin parent;
};
struct SlowStopCamera11Class {
    GstBinClass parent_class;
};
G_DEFINE_TYPE(SlowStopCamera11, slow_stop_camera11, GST_TYPE_BIN)

GstStateChangeReturn slowStopCamera11ChangeState(GstElement *element,
                                                 GstStateChange transition)
{
    if (transition == GST_STATE_CHANGE_PAUSED_TO_READY)
        g_usleep(gulong(kSlowMicStartMs) * 1000);
    return GST_ELEMENT_CLASS(slow_stop_camera11_parent_class)
        ->change_state(element, transition);
}

void slow_stop_camera11_init(SlowStopCamera11 *self)
{
    GstElement *source = gst_element_factory_make("videotestsrc", nullptr);
    g_object_set(source, "is-live", TRUE, nullptr);
    gst_bin_add(GST_BIN(self), source);
    GstPad *inner = gst_element_get_static_pad(source, "src");
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("src", inner));
    gst_object_unref(inner);
}

void slow_stop_camera11_class_init(SlowStopCamera11Class *klass)
{
    gst_element_class_set_static_metadata(
        GST_ELEMENT_CLASS(klass), "Slow-stop camera (test)", "Source/Video",
        "A capture whose device stays open while it is retired", "Lightning");
    GST_ELEMENT_CLASS(klass)->change_state = slowStopCamera11ChangeState;
}

bool registerSlowStopCamera11()
{
    static const bool registered = gst_element_register(
        nullptr, "lightningslowstopcamera11", GST_RANK_NONE,
        slow_stop_camera11_get_type());
    return registered;
}


}

struct WiredPair {
    GstCallMediaBackend caller;
    GstCallMediaBackend callee;
    QString callId;
    QString failure;
    QString offerShape;
    QString answerShape;
    QString renegotiationShape;
    bool connected = false;
    int negotiations = 0;
    bool dropNegotiations = false;
    QObject guard;

    explicit WiredPair(const QString &id) : callId(id)
    {
        caller.setTestToneMode(true);
        callee.setTestToneMode(true);
        QObject::connect(&caller, &CallMediaBackend::offerReady, &guard,
                         [this](const QString &, const QString &sdp) {
                             offerShape =
                                 GstCallMediaBackend::sdpSectionShape(sdp);
                             callee.createAnswer(callId, sdp);
                         });
        QObject::connect(&callee, &CallMediaBackend::answerReady, &guard,
                         [this](const QString &, const QString &sdp) {
                             answerShape =
                                 GstCallMediaBackend::sdpSectionShape(sdp);
                             caller.setRemoteAnswer(callId, sdp);
                         });
        const auto cross = [this](GstCallMediaBackend *from,
                                  GstCallMediaBackend *to) {
            QObject::connect(
                from, &CallMediaBackend::localCandidate, &guard,
                [to](const QString &id, const QString &candidate,
                     const QString &mid, int mline) {
                    to->addRemoteCandidate(id, candidate, mid, mline);
                });
            QObject::connect(
                from, &CallMediaBackend::negotiationReady, &guard,
                [this, to](const QString &, const QString &type,
                           const QString &sdp) {
                    if (dropNegotiations)
                        return;
                    ++negotiations;
                    renegotiationShape =
                        GstCallMediaBackend::sdpSectionShape(sdp);
                    to->applyNegotiation(callId, type, sdp);
                });
            QObject::connect(from, &CallMediaBackend::failed, &guard,
                             [this](const QString &, const QString &why) {
                                 failure = why;
                             });
        };
        cross(&caller, &callee);
        cross(&callee, &caller);
        QObject::connect(&caller, &CallMediaBackend::connected, &guard,
                         [this](const QString &) { connected = true; });
    }
    ~WiredPair()
    {
        caller.close(callId);
        callee.close(callId);
    }
};

class CallMediaLoopbackTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QString whyNot;
        if (!GstCallMediaBackend::runtimeAvailable(&whyNot))
            QSKIP(qPrintable(
                QStringLiteral("webrtc runtime unavailable: ") + whyNot));
    }

    void runtimeProbeIsStable()
    {
        QVERIFY(GstCallMediaBackend::runtimeAvailable());
    }

    void theProbeNamesElementsWebrtcbinCreatesItself()
    {
        GstRegistry *registry = gst_registry_get();
        for (const char *name : { "srtpenc", "srtpdec", "rtpbin", "rtpfunnel" }) {
            GstPluginFeature *feature =
                gst_registry_lookup_feature(registry, name);
            if (!feature)
                QSKIP(qPrintable(QStringLiteral("%1 is not installed here")
                                     .arg(QString::fromLatin1(name))));
            gst_registry_remove_feature(registry, feature);
            QString why;
            const bool available = GstCallMediaBackend::runtimeAvailable(&why);
            gst_registry_add_feature(registry, feature);
            gst_object_unref(feature);
            QVERIFY2(!available,
                     qPrintable(QStringLiteral("the probe passed without %1")
                                    .arg(QString::fromLatin1(name))));
            QCOMPARE(why, QStringLiteral("missing_element_")
                              + QString::fromLatin1(name));
        }
        QVERIFY(GstCallMediaBackend::runtimeAvailable());
    }

    void aPromiseChangeFunctionOutlivesItsOwnContext()
    {
        const int refs =
            GstCallMediaBackend::offerPromiseErrorReplyContextRefsForTest();
        if (refs < 0)
            QSKIP("webrtcbin could not be instantiated here");
        QVERIFY2(refs == 1,
                 qPrintable(QStringLiteral(
                     "the promise context survived its change function "
                     "(%1 references left, expected 1): if that ever becomes "
                     "true the reads below the unref would be safe, and this "
                     "case is the record of why they are hoisted")
                                .arg(refs)));
    }

    void theMicrophonePayloaderUsesTheSharedMtu()
    {
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        const QString callId = QStringLiteral("mtu-test");
        engine.createOffer(callId);
        const unsigned int mtu = engine.microphoneRtpMtuForTest();
        engine.close(callId);
        QCOMPARE(mtu, lightning::rtp::kRtpPayloadMtu);
    }

    void loopbackCallReachesConnectedBothWays()
    {
        const QString callId = QStringLiteral("loopback-1");
        GstCallMediaBackend caller;
        GstCallMediaBackend callee;
        caller.setTestToneMode(true);
        callee.setTestToneMode(true);

        bool callerConnected = false;
        bool calleeConnected = false;
        QString failureCategory;

        bool sawAudioOffer = false;
        bool sawAudioAnswer = false;
        connect(&caller, &CallMediaBackend::offerReady, &callee,
                [&](const QString &id, const QString &sdp) {
                    if (id != callId)
                        return;
                    sawAudioOffer = sdp.contains(QStringLiteral("m=audio"));
                    callee.createAnswer(callId, sdp);
                });
        connect(&callee, &CallMediaBackend::answerReady, &caller,
                [&](const QString &id, const QString &sdp) {
                    if (id != callId)
                        return;
                    sawAudioAnswer = sdp.contains(QStringLiteral("m=audio"));
                    caller.setRemoteAnswer(callId, sdp);
                });
        connect(&caller, &CallMediaBackend::localCandidate, &callee,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    callee.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&callee, &CallMediaBackend::localCandidate, &caller,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    caller.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&caller, &CallMediaBackend::connected, this,
                [&](const QString &id) {
                    if (id == callId)
                        callerConnected = true;
                });
        connect(&callee, &CallMediaBackend::connected, this,
                [&](const QString &id) {
                    if (id == callId)
                        calleeConnected = true;
                });
        const auto noteFailure = [&](const QString &, const QString &why) {
            failureCategory = why;
        };
        connect(&caller, &CallMediaBackend::failed, this, noteFailure);
        connect(&callee, &CallMediaBackend::failed, this, noteFailure);

        caller.createOffer(callId);

        QTRY_VERIFY2_WITH_TIMEOUT(
            callerConnected && calleeConnected,
            qPrintable(QStringLiteral("no connection; failure=%1")
                           .arg(failureCategory)),
            45000);
        QVERIFY(failureCategory.isEmpty());
        QVERIFY(sawAudioOffer);
        QVERIFY(sawAudioAnswer);

        caller.close(callId);
        callee.close(callId);

        const QString second = QStringLiteral("loopback-2");
        callerConnected = false;
        calleeConnected = false;
        bool secondOffered = false;
        connect(&caller, &CallMediaBackend::offerReady, this,
                [&](const QString &id, const QString &) {
                    if (id == second)
                        secondOffered = true;
                });
        caller.createOffer(second);
        QTRY_VERIFY_WITH_TIMEOUT(secondOffered, 15000);
        caller.close(second);
        QTRY_COMPARE_WITH_TIMEOUT(caller.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QTRY_COMPARE_WITH_TIMEOUT(callee.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QCOMPARE(caller.teardownsWhileGatheringForTest(), 0);
        QCOMPARE(callee.teardownsWhileGatheringForTest(), 0);
    }

    void aDeviceSwitchReachesTheLiveCall()
    {
        const QString callId = QStringLiteral("device-switch-1");
        GstCallMediaBackend caller;
        GstCallMediaBackend callee;
        caller.setTestToneMode(true);
        callee.setTestToneMode(true);
        bool loudMicrophone = false;
        bool secondSpeaker = false;
        caller.setAudioDeviceResolver([&loudMicrophone] {
            GstCallMediaBackend::AudioDevicePlan plan;
            plan.microphoneFront = loudMicrophone
                ? QStringLiteral("audiotestsrc is-live=true wave=sine "
                                 "freq=1000 volume=0.5 name=micsrc "
                                 "! audioconvert ! audioresample "
                                 "! audio/x-raw,channels=1")
                : QStringLiteral("audiotestsrc is-live=true wave=silence "
                                 "name=micsrc ! audioconvert ! audioresample");
            return plan;
        });
        callee.setAudioDeviceResolver([&secondSpeaker] {
            GstCallMediaBackend::AudioDevicePlan plan;
            plan.speakerSink = secondSpeaker
                ? QStringLiteral("fakesink sync=false async=false "
                                 "name=outsink")
                : QStringLiteral("fakesink sync=false name=outsink");
            return plan;
        });

        int offers = 0;
        bool callerConnected = false;
        bool calleeConnected = false;
        QString failure;
        connect(&caller, &CallMediaBackend::offerReady, &callee,
                [&](const QString &id, const QString &sdp) {
                    ++offers;
                    callee.createAnswer(id, sdp);
                });
        connect(&callee, &CallMediaBackend::answerReady, &caller,
                [&](const QString &id, const QString &sdp) {
                    caller.setRemoteAnswer(id, sdp);
                });
        connect(&caller, &CallMediaBackend::localCandidate, &callee,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    callee.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&callee, &CallMediaBackend::localCandidate, &caller,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    caller.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&caller, &CallMediaBackend::connected, this,
                [&](const QString &) { callerConnected = true; });
        connect(&callee, &CallMediaBackend::connected, this,
                [&](const QString &) { calleeConnected = true; });
        const auto noteFailure = [&](const QString &, const QString &why) {
            failure = why;
        };
        connect(&caller, &CallMediaBackend::failed, this, noteFailure);
        connect(&callee, &CallMediaBackend::failed, this, noteFailure);

        caller.createOffer(callId);
        QTRY_VERIFY2_WITH_TIMEOUT(
            (callerConnected && calleeConnected) || !failure.isEmpty(),
            qPrintable(QStringLiteral("no connection; failure=%1")
                           .arg(failure)),
            45000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QTRY_VERIFY_WITH_TIMEOUT(callee.receivedAudioPacketsForTest() > 50,
                                 15000);

        callee.resetReceivedPeakForTest();
        QTest::qWait(1000);
        QVERIFY2(callee.receivedPeakForTest() < 0.02,
                 qPrintable(QString::number(callee.receivedPeakForTest())));

        loudMicrophone = true;
        caller.audioDevicesChanged();
        QCOMPARE(caller.microphoneSwapsForTest(), 1);
        callee.resetReceivedPeakForTest();
        QTRY_VERIFY2_WITH_TIMEOUT(
            callee.receivedPeakForTest() > 0.2 || !failure.isEmpty(),
            qPrintable(QStringLiteral("far end peak %1 after the switch; "
                                      "failure=%2")
                           .arg(callee.receivedPeakForTest())
                           .arg(failure)),
            10000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));

        caller.audioDevicesChanged();
        QCOMPARE(caller.microphoneSwapsForTest(), 1);

        secondSpeaker = true;
        callee.audioDevicesChanged();
        QTRY_COMPARE_WITH_TIMEOUT(callee.speakerSwapsForTest(), 1, 5000);
        callee.resetReceivedPeakForTest();
        QTRY_VERIFY2_WITH_TIMEOUT(
            callee.receivedPeakForTest() > 0.2 || !failure.isEmpty(),
            qPrintable(QStringLiteral("playback stalled after the speaker "
                                      "switch; failure=%1")
                           .arg(failure)),
            10000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QCOMPARE(offers, 1);

        caller.close(callId);
        callee.close(callId);
    }

    void aVideoCallCarriesPictureAndSoundBothWays()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("video-both-ways"));
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, true);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QCOMPARE(pair.offerShape,
                 QStringLiteral("audio:sendrecv video:sendrecv:port0"));
        QCOMPARE(pair.answerShape,
                 QStringLiteral("audio:sendrecv video:sendrecv"));
        QTRY_VERIFY2_WITH_TIMEOUT(
            pair.caller.decodedVideoFramesForTest() > 20
                && pair.callee.decodedVideoFramesForTest() > 20,
            qPrintable(QStringLiteral("frames caller=%1 callee=%2 sent=%3/%4")
                           .arg(pair.caller.decodedVideoFramesForTest())
                           .arg(pair.callee.decodedVideoFramesForTest())
                           .arg(pair.caller.sentVideoFramesForTest())
                           .arg(pair.callee.sentVideoFramesForTest())),
            30000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.caller.receivedAudioPacketsForTest() > 100
                                     && pair.callee.receivedAudioPacketsForTest()
                                         > 100,
                                 15000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void theCameraTogglesWithoutRenegotiating()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-toggle"));
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(
            pair.callee.decodedVideoFramesForTest() > 10
                || !pair.failure.isEmpty(),
            qPrintable(QStringLiteral("frames=%1 answer=%2")
                           .arg(pair.callee.decodedVideoFramesForTest())
                           .arg(pair.answerShape)),
            45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QCOMPARE(pair.answerShape,
                 QStringLiteral("audio:sendrecv video:sendrecv"));
        QVERIFY(!pair.callee.cameraFrontLiveForTest());
        QCOMPARE(pair.caller.decodedVideoFramesForTest(), 0);

        pair.callee.setCameraEnabled(pair.callId, true);
        QTRY_VERIFY_WITH_TIMEOUT(pair.caller.decodedVideoFramesForTest() > 10,
                                 20000);
        pair.callee.setCameraEnabled(pair.callId, false);
        QVERIFY(!pair.callee.cameraFrontLiveForTest());
        QTest::qWait(600);
        const int settled = pair.caller.decodedVideoFramesForTest();
        QTest::qWait(1000);
        QCOMPARE(pair.caller.decodedVideoFramesForTest(), settled);
        pair.callee.setCameraEnabled(pair.callId, true);
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.caller.decodedVideoFramesForTest() > settled + 10, 20000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void selectingAnotherCameraReplacesTheLivePicture()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-replace"));
        QString camera = QStringLiteral("red");
        pair.caller.setCameraResolver([&camera](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=%1 name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1")
                .arg(camera);
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 10,
                                 20000);

        QVideoSink sink;
        QColor shown;
        QObject::connect(&sink, &QVideoSink::videoFrameChanged, &pair.guard,
                         [&shown](const QVideoFrame &frame) {
                             shown = centreColour(frame);
                         });
        pair.callee.attachVideoSink(false, &sink);
        QTRY_VERIFY2_WITH_TIMEOUT(
            looksRed(shown),
            qPrintable(QStringLiteral("far end colour %1").arg(shown.name())),
            15000);
        QCOMPARE(pair.negotiations, 0);

        camera = QStringLiteral("green");
        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        pair.caller.cameraSelectionChanged(pair.callId, 101);
        QTRY_COMPARE_WITH_TIMEOUT(applied.count(), 1, 6000);
        QTRY_VERIFY2_WITH_TIMEOUT(
            looksGreen(shown),
            qPrintable(QStringLiteral("far end colour %1 after the switch")
                           .arg(shown.name())),
            10000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void tearingDownDuringACameraSwitchLeavesNoCapture()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-teardown-switch"));
        pair.caller.setCameraResolver([](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=red name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.decodedVideoFramesForTest() > 5
                || !pair.failure.isEmpty(),
            45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        pair.caller.cameraSelectionChanged(pair.callId, 111);
        pair.caller.close(pair.callId);
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        QTest::qWait(500);
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        QCOMPARE(applied.count(), 0);
    }

    void rapidCameraSwitchesApplyOnlyTheLastChoice()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-rapid"));
        QString camera = QStringLiteral("red");
        pair.caller.setCameraResolver([&camera](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=%1 name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1")
                .arg(camera);
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 10,
                                 20000);

        QVideoSink sink;
        QColor shown;
        QObject::connect(&sink, &QVideoSink::videoFrameChanged, &pair.guard,
                         [&shown](const QVideoFrame &frame) {
                             shown = centreColour(frame);
                         });
        pair.callee.attachVideoSink(false, &sink);
        QTRY_VERIFY_WITH_TIMEOUT(looksRed(shown), 15000);

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        camera = QStringLiteral("green");
        pair.caller.cameraSelectionChanged(pair.callId, 121);
        camera = QStringLiteral("blue");
        pair.caller.cameraSelectionChanged(pair.callId, 122);
        QTRY_COMPARE_WITH_TIMEOUT(applied.count(), 1, 6000);
        QCOMPARE(applied.at(0).at(1).toULongLong(), quint64(122));
        QCOMPARE(failed.count(), 0);
        QTRY_VERIFY2_WITH_TIMEOUT(
            looksBlue(shown),
            qPrintable(QStringLiteral("far end colour %1 after the rapid "
                                      "switch")
                           .arg(shown.name())),
            15000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void aFailingCameraSwitchLeavesTheCameraOffAndAudioRunning()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-switch-failure"));
        bool broken = false;
        pair.caller.setCameraResolver([&broken](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = broken
                ? QStringLiteral(
                      "videotestsrc is-live=true name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1 ! no-such-element")
                : QStringLiteral(
                      "videotestsrc is-live=true pattern=red name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5,
                                 20000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        QString cameraFailure;
        connect(&pair.caller, &CallMediaBackend::cameraFailed, &pair.guard,
                [&cameraFailure](const QString &, const QString &why) {
                    cameraFailure = why;
                });
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        broken = true;
        pair.caller.cameraSelectionChanged(pair.callId, 131);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 6000);
        QCOMPARE(failed.at(0).at(2).toString(), QStringLiteral("start_failed"));
        QCOMPARE(cameraFailure, QStringLiteral("camera_failed"));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > audio + 20, 10000);
        QVERIFY(pair.failure.isEmpty());
    }

    void aRefusedRetryStartsNothingWithTheCaptureAlreadyOff()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        bool broken = false;
        engine.setCameraResolver([&broken](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = broken
                ? QStringLiteral(
                      "videotestsrc is-live=true name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1 ! no-such-element")
                : QStringLiteral(
                      "videotestsrc is-live=true pattern=red name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1");
            return plan;
        });
        const QString callId = QStringLiteral("camera-retry-refusal");
        engine.prepareCall(callId, true, true);
        engine.createOffer(callId);
        QTRY_VERIFY_WITH_TIMEOUT(engine.cameraFrontLiveForTest(), 15000);

        engine.setCameraEnabled(callId, false);
        QVERIFY(!engine.cameraFrontLiveForTest());
        QTRY_VERIFY_WITH_TIMEOUT(!engine.cameraReleasePendingForTest(), 5000);

        broken = true;
        QSignalSpy failed(&engine,
                          &GstCallMediaBackend::cameraSelectionFailed);
        QSignalSpy cameraFailed(&engine, &CallMediaBackend::cameraFailed);
        QVERIFY2(!engine.retryCameraSelection(callId, 41),
                 "a retry whose capture refused synchronously claimed to "
                 "have started");
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(1).toULongLong(), quint64(41));
        QCOMPARE(failed.at(0).at(2).toString(),
                 QStringLiteral("start_failed"));
        QCOMPARE(cameraFailed.count(), 1);
        QVERIFY(!engine.cameraFrontLiveForTest());
        engine.close(callId);
    }

    void aFailedSwitchKeepsItsCategoryBeforeTheCameraTurnsOff()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-failure-order"));
        bool broken = false;
        pair.caller.setCameraResolver([&broken](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = broken
                ? QStringLiteral(
                      "videotestsrc is-live=true name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1 ! no-such-element")
                : QStringLiteral(
                      "videotestsrc is-live=true pattern=red name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5,
                                 20000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        QStringList order;
        QString category;
        connect(&pair.caller, &GstCallMediaBackend::cameraSelectionFailed,
                &pair.guard,
                [&order, &category](const QString &, quint64,
                                    const QString &why) {
                    order.append(QStringLiteral("selection"));
                    category = why;
                });
        connect(&pair.caller, &CallMediaBackend::cameraFailed, &pair.guard,
                [&order](const QString &, const QString &) {
                    order.append(QStringLiteral("camera"));
                });

        broken = true;
        pair.caller.cameraSelectionChanged(pair.callId, 401);
        QTRY_VERIFY_WITH_TIMEOUT(order.size() >= 2, 6000);
        QCOMPARE(order.at(0), QStringLiteral("selection"));
        QCOMPARE(order.at(1), QStringLiteral("camera"));
        QCOMPARE(category, QStringLiteral("start_failed"));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > audio + 20, 10000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void aFrontWithoutAFrameIsNeverApplied()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-no-frame"));
        QString camera = QStringLiteral("red");
        pair.caller.setCameraResolver([&camera](int) {
            GstCallMediaBackend::CameraPlan plan;
            if (camera == QLatin1String("no-frame")) {
                plan.front = QStringLiteral(
                    "videotestsrc is-live=true name=capsrc "
                    "! valve drop=true name=novid");
            } else {
                plan.front = QStringLiteral(
                    "videotestsrc is-live=true pattern=%1 name=capsrc "
                    "! video/x-raw,width=160,height=120,"
                    "framerate=(fraction)15/1")
                    .arg(camera);
            }
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5,
                                 20000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        pair.caller.setCameraFrameTimeoutForTest(500);
        camera = QStringLiteral("no-frame");
        pair.caller.cameraSelectionChanged(pair.callId, 402);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 6000);
        QCOMPARE(failed.at(0).at(1).toULongLong(), quint64(402));
        QCOMPARE(failed.at(0).at(2).toString(), QStringLiteral("timeout"));
        QCOMPARE(applied.count(), 0);
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > audio + 20, 10000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void aProvenCameraFailureClearsItsAppliedState()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-proven-loss"));
        QString camera = QStringLiteral("red");
        pair.caller.setCameraResolver([&camera](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=%1 name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1")
                .arg(camera);
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5,
                                 20000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        camera = QStringLiteral("green");
        pair.caller.cameraSelectionChanged(pair.callId, 403);
        QTRY_COMPARE_WITH_TIMEOUT(applied.count(), 1, 6000);
        QCOMPARE(applied.at(0).at(1).toULongLong(), quint64(403));

        pair.caller.postCameraFrontErrorForTest();
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 6000);
        QCOMPARE(failed.at(0).at(1).toULongLong(), quint64(403));
        QCOMPARE(failed.at(0).at(2).toString(), QStringLiteral("start_failed"));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > audio + 20, 10000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void aRetiredCamerasErrorCannotStopItsReplacement()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-retired-error"));
        QString camera = QStringLiteral("red");
        pair.caller.setCameraResolver([&camera](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=%1 name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1")
                .arg(camera);
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 10,
                                 20000);

        QVideoSink sink;
        QColor shown;
        QObject::connect(&sink, &QVideoSink::videoFrameChanged, &pair.guard,
                         [&shown](const QVideoFrame &frame) {
                             shown = centreColour(frame);
                         });
        pair.callee.attachVideoSink(false, &sink);
        QTRY_VERIFY_WITH_TIMEOUT(looksRed(shown), 15000);

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        camera = QStringLiteral("green");
        pair.caller.cameraSelectionChanged(pair.callId, 201);
        QTRY_VERIFY_WITH_TIMEOUT(applied.count() >= 1, 6000);
        QCOMPARE(applied.at(0).at(1).toULongLong(), quint64(201));
        QTRY_VERIFY_WITH_TIMEOUT(looksGreen(shown), 10000);

        // B posts a bus error while it is still current; the queued camera
        // loss is delivered after C replaced it.
        pair.caller.postCameraFrontErrorForTest();
        camera = QStringLiteral("blue");
        pair.caller.cameraSelectionChanged(pair.callId, 202);
        QTRY_VERIFY_WITH_TIMEOUT(applied.count() >= 2, 6000);
        int appliedToC = 0;
        for (const QList<QVariant> &args : applied) {
            if (args.at(1).toULongLong() == quint64(202))
                ++appliedToC;
        }
        QCOMPARE(appliedToC, 1);
        QCOMPARE(failed.count(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(looksBlue(shown), 10000);

        QTest::qWait(800);
        QVERIFY2(pair.caller.cameraFrontLiveForTest(),
                 "a retired front's late error stopped its replacement");
        QTRY_VERIFY_WITH_TIMEOUT(looksBlue(shown), 3000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void aPortalGrantForARetiredRequestIsClosed()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
#ifndef Q_OS_LINUX
        QSKIP("the camera portal is Linux-only");
#else
        WiredPair pair(QStringLiteral("portal-supersede"));
        pair.caller.setCameraResolver([](int fd) {
            GstCallMediaBackend::CameraPlan plan;
            if (fd < 0) {
                plan.needsPortal = true;
                return plan;
            }
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=blue name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        QSignalSpy access(&pair.caller,
                          &GstCallMediaBackend::cameraAccessNeeded);
        pair.caller.cameraSelectionChanged(pair.callId, 301);
        pair.caller.cameraSelectionChanged(pair.callId, 302);
        QCOMPARE(access.count(), 2);
        QCOMPARE(access.at(0).at(1).toULongLong(), quint64(301));
        QCOMPARE(access.at(1).at(1).toULongLong(), quint64(302));

        const int stale = unusedFd();
        QVERIFY(stale >= 0);
        pair.caller.providePortalCamera(pair.callId, 301, stale, QString());
        QVERIFY2(fdIsClosed(stale),
                 "a retired request's grant leaked its descriptor");
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        const int granted = unusedFd();
        QVERIFY(granted >= 0);
        pair.caller.providePortalCamera(pair.callId, 302, granted, QString());
        QTRY_COMPARE_WITH_TIMEOUT(applied.count(), 1, 6000);
        QCOMPARE(applied.at(0).at(1).toULongLong(), quint64(302));
        QVERIFY(pair.caller.cameraFrontLiveForTest());
        pair.caller.close(pair.callId);
        QVERIFY2(fdIsClosed(granted),
                 "the granted portal descriptor outlived the call");
#endif
    }

    void aPortalGrantAfterCameraOffOrCallEndIsClosed()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
#ifndef Q_OS_LINUX
        QSKIP("the camera portal is Linux-only");
#else
        WiredPair pair(QStringLiteral("portal-stale"));
        pair.caller.setCameraResolver([](int fd) {
            GstCallMediaBackend::CameraPlan plan;
            if (fd < 0) {
                plan.needsPortal = true;
                return plan;
            }
            plan.front = QStringLiteral(
                "videotestsrc is-live=true pattern=blue name=capsrc "
                "! video/x-raw,width=160,height=120,"
                "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));

        const int afterOff = unusedFd();
        QVERIFY(afterOff >= 0);
        pair.caller.setCameraEnabled(pair.callId, false);
        pair.caller.providePortalCamera(pair.callId, 0, afterOff, QString());
        QVERIFY2(fdIsClosed(afterOff),
                 "a grant arriving after camera-off leaked its descriptor");
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        pair.caller.setCameraEnabled(pair.callId, true);
        const int afterClose = unusedFd();
        QVERIFY(afterClose >= 0);
        pair.caller.close(pair.callId);
        pair.caller.providePortalCamera(pair.callId, 0, afterClose, QString());
        QVERIFY2(fdIsClosed(afterClose),
                 "a grant arriving after the call ended leaked its descriptor");
#endif
    }

    void aGrantedPortalFdClosesWhenTheFrontCannotBeBuilt()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
#ifndef Q_OS_LINUX
        QSKIP("the camera portal is Linux-only");
#else
        WiredPair pair(QStringLiteral("portal-build-failure"));
        QString camera = QStringLiteral("good");
        pair.caller.setCameraResolver([&camera](int fd) {
            GstCallMediaBackend::CameraPlan plan;
            if (fd < 0) {
                plan.needsPortal = true;
                return plan;
            }
            if (camera == QLatin1String("bad")) {
                plan.front = QStringLiteral(
                    "videotestsrc is-live=true name=capsrc "
                    "! video/x-raw,width=160,height=120,"
                    "framerate=(fraction)15/1 ! no-such-element");
            } else {
                plan.front = QStringLiteral(
                    "videotestsrc is-live=true pattern=blue name=capsrc "
                    "! video/x-raw,width=160,height=120,"
                    "framerate=(fraction)15/1");
            }
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));

        QSignalSpy access(&pair.caller,
                          &GstCallMediaBackend::cameraAccessNeeded);
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        pair.caller.cameraSelectionChanged(pair.callId, 601);
        QCOMPARE(access.count(), 1);
        QCOMPARE(access.at(0).at(1).toULongLong(), quint64(601));

        camera = QStringLiteral("bad");
        const int granted = unusedFd();
        QVERIFY(granted >= 0);
        pair.caller.providePortalCamera(pair.callId, 601, granted, QString());
        QVERIFY2(fdIsClosed(granted),
                 "a granted portal descriptor survived a front that would "
                 "not build");
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(1).toULongLong(), quint64(601));
        QCOMPARE(failed.at(0).at(2).toString(), QStringLiteral("start_failed"));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());

        access.clear();
        pair.caller.setCameraEnabled(pair.callId, true);
        QCOMPARE(access.count(), 1);
        QCOMPARE(access.at(0).at(1).toULongLong(), quint64(0));
#endif
    }

    void aDelayedReleaseStartsOnlyTheLatestChoice()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        QVERIFY(registerSlowStopCamera11());
        WiredPair pair(QStringLiteral("camera-release-gate"));
        QString camera = QStringLiteral("slow");
        QStringList resolved;
        pair.caller.setCameraResolver([&camera, &resolved](int) {
            resolved.append(camera);
            GstCallMediaBackend::CameraPlan plan;
            if (camera == QLatin1String("slow")) {
                plan.front = QStringLiteral(
                    "lightningslowstopcamera11 name=capsrc "
                    "! video/x-raw,width=160,height=120,"
                    "framerate=(fraction)15/1");
            } else {
                plan.front = QStringLiteral(
                    "videotestsrc is-live=true pattern=%1 name=capsrc "
                    "! video/x-raw,width=160,height=120,"
                    "framerate=(fraction)15/1")
                    .arg(camera);
            }
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5,
                                 20000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        QVideoSink remoteSink;
        QColor shown;
        QObject::connect(&remoteSink, &QVideoSink::videoFrameChanged,
                         &pair.guard, [&shown](const QVideoFrame &frame) {
                             shown = centreColour(frame);
                         });
        pair.callee.attachVideoSink(false, &remoteSink);

        QVideoSink selfSink;
        int selfFrames = 0;
        QObject::connect(&selfSink, &QVideoSink::videoFrameChanged,
                         &pair.guard,
                         [&selfFrames](const QVideoFrame &) { ++selfFrames; });
        pair.caller.attachVideoSink(true, &selfSink);
        QTRY_VERIFY_WITH_TIMEOUT(selfFrames > 0, 5000);

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        camera = QStringLiteral("green");
        pair.caller.cameraSelectionChanged(pair.callId, 501);
        QTest::qWait(200);
        QVERIFY2(!resolved.contains(QStringLiteral("green")),
                 "the superseded B capture started before the old one "
                 "released");

        camera = QStringLiteral("blue");
        pair.caller.cameraSelectionChanged(pair.callId, 502);
        QTest::qWait(200);
        QVERIFY2(!resolved.contains(QStringLiteral("blue")),
                 "C started before the old capture released");

        QTest::qWait(200);
        const int previewBefore = selfFrames;
        QTest::qWait(300);
        QCOMPARE(selfFrames, previewBefore);

        QTRY_VERIFY_WITH_TIMEOUT(applied.count() >= 1, 8000);
        QCOMPARE(applied.at(0).at(1).toULongLong(), quint64(502));
        QVERIFY(resolved.contains(QStringLiteral("blue")));
        QVERIFY2(!resolved.contains(QStringLiteral("green")),
                 "the superseded B capture was started");
        QTRY_VERIFY_WITH_TIMEOUT(looksBlue(shown), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(selfFrames > previewBefore, 5000);

        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > audio + 20, 10000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void aReleaseTimeoutFailsWithoutStarting()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        QVERIFY(registerSlowStopCamera11());
        WiredPair pair(QStringLiteral("camera-release-timeout"));
        QString camera = QStringLiteral("slow");
        QStringList resolved;
        pair.caller.setCameraResolver([&camera, &resolved](int) {
            resolved.append(camera);
            GstCallMediaBackend::CameraPlan plan;
            plan.front = camera == QLatin1String("slow")
                ? QStringLiteral(
                      "lightningslowstopcamera11 name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1")
                : QStringLiteral(
                      "videotestsrc is-live=true pattern=green name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        pair.caller.setCameraReleaseTimeoutForTest(300);
        QSignalSpy failed(&pair.caller,
                          &GstCallMediaBackend::cameraSelectionFailed);
        camera = QStringLiteral("green");
        pair.caller.cameraSelectionChanged(pair.callId, 521);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 3000);
        QCOMPARE(failed.at(0).at(1).toULongLong(), quint64(521));
        QCOMPARE(failed.at(0).at(2).toString(), QStringLiteral("timeout"));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        QVERIFY2(!resolved.contains(QStringLiteral("green")),
                 "a capture started after the release deadline passed");

        pair.caller.setCameraEnabled(pair.callId, false);
        pair.caller.setCameraEnabled(pair.callId, true);
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        QVERIFY(!resolved.contains(QStringLiteral("green")));

        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > audio + 20, 10000);
        QCOMPARE(pair.negotiations, 0);
        QVERIFY(pair.failure.isEmpty());
    }

    void closingDuringADelayedReleaseStartsNothing()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        QVERIFY(registerSlowStopCamera11());
        WiredPair pair(QStringLiteral("camera-release-teardown"));
        QString camera = QStringLiteral("slow");
        QStringList resolved;
        pair.caller.setCameraResolver([&camera, &resolved](int) {
            resolved.append(camera);
            GstCallMediaBackend::CameraPlan plan;
            plan.front = camera == QLatin1String("slow")
                ? QStringLiteral(
                      "lightningslowstopcamera11 name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1")
                : QStringLiteral(
                      "videotestsrc is-live=true pattern=green name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  qPrintable(pair.failure), 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        QSignalSpy applied(&pair.caller,
                           &GstCallMediaBackend::cameraSelectionApplied);
        camera = QStringLiteral("green");
        pair.caller.cameraSelectionChanged(pair.callId, 511);
        QTest::qWait(200);
        pair.caller.close(pair.callId);
        QTest::qWait(3000);
        QCOMPARE(applied.count(), 0);
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        QVERIFY2(!resolved.contains(QStringLiteral("green")),
                 "a replacement started after the call was torn down");
    }

    void aVoiceCallUpgradesToVideoFromEitherEnd_data()
    {
        QTest::addColumn<bool>("callerUpgrades");
        QTest::newRow("caller") << true;
        QTest::newRow("callee") << false;
    }
    void aVoiceCallUpgradesToVideoFromEitherEnd()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        QFETCH(bool, callerUpgrades);
        WiredPair pair(QStringLiteral("upgrade"));
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QCOMPARE(pair.offerShape, QStringLiteral("audio:sendrecv"));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 50,
                                 15000);

        GstCallMediaBackend &up = callerUpgrades ? pair.caller : pair.callee;
        GstCallMediaBackend &far = callerUpgrades ? pair.callee : pair.caller;
        up.setCameraEnabled(pair.callId, true);
        QTRY_VERIFY2_WITH_TIMEOUT(
            pair.negotiations >= 2 || !pair.failure.isEmpty(),
            qPrintable(QStringLiteral("negotiations=%1")
                           .arg(pair.negotiations)),
            15000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QCOMPARE(pair.negotiations, 2);
        QVERIFY2(pair.renegotiationShape.contains(QLatin1String("video:")),
                 qPrintable(pair.renegotiationShape));
        QTRY_VERIFY2_WITH_TIMEOUT(
            far.decodedVideoFramesForTest() > 15,
            qPrintable(QStringLiteral("frames=%1 sent=%2 packets=%3")
                           .arg(far.decodedVideoFramesForTest())
                           .arg(up.sentVideoFramesForTest())
                           .arg(far.receivedVideoPacketsForTest())),
            30000);
        const int before = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > before + 25, 10000);

        far.setCameraEnabled(pair.callId, true);
        QTRY_VERIFY_WITH_TIMEOUT(up.decodedVideoFramesForTest() > 15, 30000);
        QCOMPARE(pair.negotiations, 2);
        QVERIFY(pair.failure.isEmpty());
    }

    void offersThatCrossSettleOnTheCallersAndBothCamerasStillWork()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("crossed"));
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);
        pair.caller.setCameraEnabled(pair.callId, true);
        pair.callee.setCameraEnabled(pair.callId, true);
        QTRY_VERIFY2_WITH_TIMEOUT(
            (pair.caller.decodedVideoFramesForTest() > 15
             && pair.callee.decodedVideoFramesForTest() > 15)
                || !pair.failure.isEmpty(),
            qPrintable(QStringLiteral("frames caller=%1 callee=%2 negotiations=%3")
                           .arg(pair.caller.decodedVideoFramesForTest())
                           .arg(pair.callee.decodedVideoFramesForTest())
                           .arg(pair.negotiations)),
            30000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
    }

    void anUnansweredOfferFailsTheCameraAndCanBeRetried()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("unanswered"));
        pair.caller.setNegotiationTimeoutForTest(500);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QString cameraFailure;
        connect(&pair.caller, &CallMediaBackend::cameraFailed, this,
                [&](const QString &, const QString &why) {
                    cameraFailure = why;
                });
        pair.dropNegotiations = true;
        pair.caller.setCameraEnabled(pair.callId, true);
        QTRY_VERIFY_WITH_TIMEOUT(!cameraFailure.isEmpty(), 5000);
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        QTRY_VERIFY_WITH_TIMEOUT(!pair.caller.cameraReleasePendingForTest(), 5000);
        pair.dropNegotiations = false;
        pair.caller.setCameraEnabled(pair.callId, true);
        QVERIFY(pair.caller.cameraFrontLiveForTest());
        QTRY_VERIFY2_WITH_TIMEOUT(
            pair.callee.decodedVideoFramesForTest() > 10,
            qPrintable(QStringLiteral("negotiations=%1 failure=%2")
                           .arg(pair.negotiations)
                           .arg(pair.failure)),
            20000);
        QVERIFY(pair.failure.isEmpty());
    }

    void aFailedVideoReceiveLeavesTheAudioRunning()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("receive-failure"));
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5
                                     || !pair.failure.isEmpty(),
                                 45000);
        pair.callee.failVideoReceiveForTest();
        QTest::qWait(300);
        const int frames = pair.callee.decodedVideoFramesForTest();
        const int audio = pair.callee.receivedAudioPacketsForTest();
        QTest::qWait(1000);
        QCOMPARE(pair.callee.decodedVideoFramesForTest(), frames);
        QVERIFY(pair.callee.receivedAudioPacketsForTest() > audio + 20);
        QVERIFY(pair.failure.isEmpty());
    }

    void aFailedCameraLeavesThePeersPictureArriving()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-only"));
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, true);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.decodedVideoFramesForTest() > 5
                                     || !pair.failure.isEmpty(),
                                 45000);
        pair.callee.failCameraForTest();
        QVERIFY(!pair.callee.cameraFrontLiveForTest());
        QTest::qWait(300);
        const int frames = pair.callee.decodedVideoFramesForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.decodedVideoFramesForTest() > frames + 5, 5000);
    }

    void aFailedCameraLeavesTheCallRunning()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("camera-failure"));
        pair.caller.setCameraResolver([](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.front = QStringLiteral(
                "videotestsrc is-live=true num-buffers=5 name=camsrc "
                "! video/x-raw,width=64,height=36,framerate=(fraction)30/1 "
                "! fakesrc-does-not-exist");
            return plan;
        });
        QString cameraFailure;
        connect(&pair.caller, &CallMediaBackend::cameraFailed, this,
                [&](const QString &, const QString &why) {
                    cameraFailure = why;
                });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QCOMPARE(cameraFailure, QStringLiteral("camera_failed"));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 50,
                                 15000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
    }

    void aMicrophoneThatNeverStartsEndsTheCallWithOneCategory()
    {
        QVERIFY(registerFailStartMic11());
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setMicrophoneFrontForTest(kFailStartFront);
        QSignalSpy failed(&engine, &CallMediaBackend::failed);
        const QString callId = QStringLiteral("mic-never-starts");
        engine.createOffer(callId);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 8000);
        QCOMPARE(failed.first().at(0).toString(), callId);
        QCOMPARE(failed.first().at(1).toString(),
                 QStringLiteral("audio_source_failed"));
        QTest::qWait(200);
        QCOMPARE(failed.count(), 1);
    }

    void aRefusedPortalReportsOneFiniteCategoryAndKeepsTheAudio()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("portal-refused"));
        pair.caller.setCameraResolver([](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.needsPortal = true;
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        QSignalSpy cameraFailed(&pair.caller, &CallMediaBackend::cameraFailed);
        QSignalSpy access(&pair.caller,
                          &GstCallMediaBackend::cameraAccessNeeded);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);
        QVERIFY(cameraFailed.isEmpty());
        const quint64 serial =
            access.isEmpty() ? 0 : access.last().at(1).toULongLong();
        pair.caller.providePortalCamera(pair.callId, serial, -1,
                                        QStringLiteral("cancelled"));
        QTRY_COMPARE_WITH_TIMEOUT(cameraFailed.count(), 1, 5000);
        QCOMPARE(cameraFailed.first().at(1).toString(),
                 QStringLiteral("camera_failed"));
        QVERIFY(!pair.caller.cameraFrontLiveForTest());
        const int before = pair.callee.receivedAudioPacketsForTest();
        QTRY_VERIFY_WITH_TIMEOUT(
            pair.callee.receivedAudioPacketsForTest() > before + 20, 10000);
        QTest::qWait(200);
        QCOMPARE(cameraFailed.count(), 1);
    }

    void aCameraRefusalNeverLeaksItsRawText()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        WiredPair pair(QStringLiteral("raw-camera-refusal"));
        pair.caller.setCameraResolver([](int) {
            GstCallMediaBackend::CameraPlan plan;
            plan.refusal = QStringLiteral(
                "v4l2src: /dev/video9 is busy (raw plugin text)");
            return plan;
        });
        pair.caller.prepareCall(pair.callId, true, true);
        pair.callee.prepareCall(pair.callId, true, false);
        QSignalSpy cameraFailed(&pair.caller, &CallMediaBackend::cameraFailed);
        pair.caller.createOffer(pair.callId);
        QTRY_COMPARE_WITH_TIMEOUT(cameraFailed.count(), 1, 5000);
        QCOMPARE(cameraFailed.first().at(1).toString(),
                 QStringLiteral("camera_failed"));
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
    }

    void aFailedSinkSwapReportsOneCategoryAndKeepsTheOldOutput()
    {
        QVERIFY(registerGateFailSink11());
        WiredPair pair(QStringLiteral("failed-sink-swap"));
        QString speaker = QStringLiteral("fakesink sync=false name=outsink");
        pair.callee.setAudioDeviceResolver([&speaker] {
            GstCallMediaBackend::AudioDevicePlan plan;
            plan.speakerSink = speaker;
            return plan;
        });
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);
        QCOMPARE(pair.callee.receiveOutputsForTest(),
                 QStringList{ QStringLiteral("fakesink") });

        WarningCapture warnings;
        speaker = QStringLiteral("lightninggatefailsink11 name=outsink");
        pair.callee.audioDevicesChanged();
        QTRY_VERIFY_WITH_TIMEOUT(g_gateReached.load(), 5000);
        QVERIFY(!warnings.contains(QStringLiteral("speaker switch:")));
        g_gateOpen.store(true);
        QTRY_VERIFY2_WITH_TIMEOUT(
            warnings.contains(QStringLiteral("category=audio_output_failed")),
            qPrintable(warnings.warnings().join(QStringLiteral(" | "))),
            8000);
        QCOMPARE(pair.callee.speakerSwapsForTest(), 0);
        QCOMPARE(pair.callee.receiveOutputsForTest(),
                 QStringList{ QStringLiteral("fakesink") });
    }

    void aLateFailureFromAReplacedSinkIsIgnored()
    {
        QVERIFY(registerGateFailSink11());
        WiredPair pair(QStringLiteral("stale-sink-swap"));
        QString speaker = QStringLiteral("fakesink sync=false name=outsink");
        pair.callee.setAudioDeviceResolver([&speaker] {
            GstCallMediaBackend::AudioDevicePlan plan;
            plan.speakerSink = speaker;
            return plan;
        });
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        QTRY_VERIFY_WITH_TIMEOUT(pair.callee.receivedAudioPacketsForTest() > 20,
                                 15000);

        WarningCapture warnings;
        speaker = QStringLiteral("lightninggatefailsink11 name=outsink");
        pair.callee.audioDevicesChanged();
        QTRY_VERIFY_WITH_TIMEOUT(g_gateReached.load(), 5000);
        speaker = QStringLiteral("fakesink sync=false async=false name=outsink");
        pair.callee.audioDevicesChanged();
        QVERIFY(!warnings.contains(QStringLiteral("speaker switch:")));
        g_gateOpen.store(true);
        QTRY_COMPARE_WITH_TIMEOUT(pair.callee.speakerSwapsForTest(), 1, 15000);
        QTest::qWait(300);
        QVERIFY2(!warnings.contains(QStringLiteral("speaker switch:")),
                 qPrintable(warnings.warnings().join(QStringLiteral(" | "))));
        QCOMPARE(pair.callee.speakerSwapsForTest(), 1);
        QCOMPARE(pair.callee.receiveOutputsForTest(),
                 QStringList{ QStringLiteral("fakesink") });
    }

    void aCallPlacedWhileMutedStillMakesItsOffer()
    {
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setMicrophoneFrontForTest(QStringLiteral(
            "audiotestsrc is-live=true name=micsrc ! valve drop=true "
            "! audioconvert ! audioresample"));
        QString offer;
        connect(&engine, &CallMediaBackend::offerReady, this,
                [&](const QString &, const QString &sdp) { offer = sdp; });
        engine.createOffer(QStringLiteral("muted-offer"));
        QTRY_VERIFY2_WITH_TIMEOUT(!offer.isEmpty(), "no offer", 6000);
        QCOMPARE(GstCallMediaBackend::sdpSectionShape(offer),
                 QStringLiteral("audio:sendrecv"));
        QVERIFY(offer.contains(QStringLiteral("OPUS/48000/2"),
                               Qt::CaseInsensitive));
        QVERIFY(offer.contains(QRegularExpression(
            QStringLiteral("a=ssrc:[1-9][0-9]* cname:"))));
        engine.close(QStringLiteral("muted-offer"));
    }

    void aFakeBackendDeliversEachTransportStateOnce()
    {
        FakeMediaBackend backend;
        QSignalSpy health(&backend,
                          &CallMediaBackend::transportHealthChanged);
        const QString callId = QStringLiteral("fake-call");
        backend.requestTransportHealth(callId);
        QCOMPARE(health.count(), 0);
        backend.deliverHealth(callId,
                              CallMediaBackend::TransportHealth::Connected);
        backend.deliverHealth(callId,
                              CallMediaBackend::TransportHealth::Disconnected);
        backend.deliverHealth(callId,
                              CallMediaBackend::TransportHealth::Failed);
        QCOMPARE(health.count(), 3);
        const QList<CallMediaBackend::TransportHealth> expected = {
            CallMediaBackend::TransportHealth::Connected,
            CallMediaBackend::TransportHealth::Disconnected,
            CallMediaBackend::TransportHealth::Failed,
        };
        for (int i = 0; i < health.count(); ++i) {
            QCOMPARE(health.at(i).at(0).toString(), callId);
            QCOMPARE(health.at(i).at(1)
                         .value<CallMediaBackend::TransportHealth>(),
                     expected.at(i));
        }
    }

    void aStaleMediaTokenDeliversNoTransportHealth()
    {
        const QString callId = QStringLiteral("stale-health");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QSignalSpy health(&engine,
                          &CallMediaBackend::transportHealthChanged);
        engine.createOffer(callId);
        const quintptr token = engine.mediaTokenForTest();
        QVERIFY(token != 0);
        const int disconnected =
            static_cast<int>(GST_WEBRTC_PEER_CONNECTION_STATE_DISCONNECTED);
        engine.reportConnectionStateForTest(token, disconnected);
        QCOMPARE(health.count(), 1);
        QCOMPARE(health.at(0).at(1).value<CallMediaBackend::TransportHealth>(),
                 CallMediaBackend::TransportHealth::Disconnected);
        engine.reportConnectionStateForTest(token, disconnected);
        QCOMPARE(health.count(), 2);
        engine.reportConnectionStateForTest(quintptr(1), disconnected);
        QCOMPARE(health.count(), 2);
        engine.close(callId);
        engine.reportConnectionStateForTest(token, disconnected);
        QCOMPARE(health.count(), 2);
    }

    void aFreshHealthRequestReportsTheLiveTransport()
    {
        WiredPair pair(QStringLiteral("health-request"));
        QSignalSpy health(&pair.caller,
                          &CallMediaBackend::transportHealthChanged);
        pair.caller.createOffer(pair.callId);
        QTRY_VERIFY2_WITH_TIMEOUT(pair.connected || !pair.failure.isEmpty(),
                                  "no connection", 45000);
        QVERIFY2(pair.failure.isEmpty(), qPrintable(pair.failure));
        health.clear();
        pair.caller.requestTransportHealth(pair.callId);
        QCOMPARE(health.count(), 1);
        QCOMPARE(health.at(0).at(0).toString(), pair.callId);
        QCOMPARE(health.at(0).at(1).value<CallMediaBackend::TransportHealth>(),
                 CallMediaBackend::TransportHealth::Connected);
        pair.caller.requestTransportHealth(QStringLiteral("other-call"));
        QCOMPARE(health.count(), 1);

        pair.caller.setMicrophoneMuted(pair.callId, true);
        pair.callee.setMicrophoneMuted(pair.callId, true);

        // The retained property still says Connected, but a probe must not
        // take that as peer reachability. Suppress the peer's RTCP reports so
        // no fresh transport evidence can arrive.
        pair.caller.setTransportLivenessSuppressedForTest(true);
        QSignalSpy probe(&pair.caller,
                         &CallMediaBackend::transportHealthProbeResult);
        pair.caller.requestTransportHealthAfterResume(pair.callId, 77);
        // Longer than the peer's RTCP interval, so a live report would have
        // arrived and been dropped here.
        QTest::qWait(8000);
        QCOMPARE(probe.count(), 0);
        QCOMPARE(health.count(), 1);

        // RTCP received after the request proves the transport is live even
        // with both microphones muted.
        pair.caller.setTransportLivenessSuppressedForTest(false);
        pair.caller.requestTransportHealthAfterResume(pair.callId, 78);
        QTRY_VERIFY_WITH_TIMEOUT(probe.count() > 0, 12000);
        QCOMPARE(probe.at(0).at(0).toString(), pair.callId);
        QCOMPARE(probe.at(0).at(1).toULongLong(), quint64(78));
        QCOMPARE(probe.at(0).at(2).value<CallMediaBackend::TransportHealth>(),
                 CallMediaBackend::TransportHealth::Connected);

        pair.caller.close(pair.callId);
        pair.caller.requestTransportHealth(pair.callId);
        QCOMPARE(health.count(), 1);
    }

    void anUntaggedPreWakeConnectionStateCannotAnswerTheResumeProbe()
    {
        using Health = CallMediaBackend::TransportHealth;
        const QString callId = QStringLiteral("stale-resume-health");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.createOffer(callId);
        const quintptr token = engine.mediaTokenForTest();
        QVERIFY(token != 0);
        QSignalSpy results(&engine,
                           &CallMediaBackend::transportHealthProbeResult);
        engine.requestTransportHealthAfterResume(callId, 91);
        engine.reportConnectionStateForTest(
            token,
            static_cast<int>(GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED));
        QCOMPARE(results.count(), 0);
        engine.reportTransportLivenessForTest(token);
        QCOMPARE(results.count(), 1);
        QCOMPARE(results.at(0).at(0).toString(), callId);
        QCOMPARE(results.at(0).at(1).toULongLong(), quint64(91));
        QCOMPARE(results.at(0).at(2).value<Health>(), Health::Connected);
        engine.close(callId);
    }

    void aFreshProbeKeepsTheMatchedIdWhenItsObserverMutatesTheArgument()
    {
        using Health = CallMediaBackend::TransportHealth;
        const QString callId = QStringLiteral("health-probe");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.createOffer(callId);
        QString probeCallId = callId;
        QStringList laterHealth;
        bool mutated = false;
        QObject guard;
        QObject::connect(&engine, &CallMediaBackend::transportHealthChanged,
                         &guard,
                         [&](const QString &, Health) {
                             if (mutated)
                                 return;
                             mutated = true;
                             probeCallId = QStringLiteral("mutated-probe");
                         });
        QObject::connect(&engine, &CallMediaBackend::transportHealthChanged,
                         &guard,
                         [&](const QString &observed, Health) {
                             laterHealth.append(observed);
                         });
        engine.requestTransportHealth(probeCallId);
        QCOMPARE(laterHealth, QStringList{ callId });
        engine.close(callId);
    }

    void aHealthObserverThatReplacesTheCallCannotRetargetTheOldNotification()
    {
        using Health = CallMediaBackend::TransportHealth;
        const QString callId = QStringLiteral("health-reentrant");
        const QString replacementId = QStringLiteral("health-replacement");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QSignalSpy connected(&engine, &CallMediaBackend::connected);
        QStringList laterHealth;
        bool replaced = false;
        QObject guard;
        QObject::connect(&engine, &CallMediaBackend::transportHealthChanged,
                         &guard,
                         [&](const QString &, Health state) {
                             if (state != Health::Connected || replaced)
                                 return;
                             replaced = true;
                             engine.close(callId);
                             engine.createOffer(replacementId);
                         });
        QObject::connect(&engine, &CallMediaBackend::transportHealthChanged,
                         &guard,
                         [&](const QString &observed, Health) {
                             laterHealth.append(observed);
                         });
        engine.createOffer(callId);
        const quintptr token = engine.mediaTokenForTest();
        QVERIFY(token != 0);
        engine.reportConnectionStateForTest(
            token,
            static_cast<int>(GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED));
        QCOMPARE(laterHealth, QStringList{ callId });
        QCOMPARE(connected.count(), 0);
        QVERIFY(engine.mediaTokenForTest() != 0);
        engine.close(replacementId);
    }

    void repeatedStalledStatsWarnOnceAndRecoverOnPackets()
    {
        const QString callId = QStringLiteral("stall-stats");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QSignalSpy stall(&engine, &CallMediaBackend::packetStallChanged);
        QSignalSpy health(&engine,
                          &CallMediaBackend::transportHealthChanged);
        QSignalSpy failed(&engine, &CallMediaBackend::failed);
        engine.createOffer(callId);
        const quintptr token = engine.mediaTokenForTest();
        QVERIFY(token != 0);
        const int connected =
            static_cast<int>(GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED);
        // Replied stats without usable audio counters are not a baseline.
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected, true,
                                  false, false);
        QCOMPARE(stall.count(), 0);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected, true,
                                  false, false);
        QCOMPARE(stall.count(), 0);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected, false);
        QCOMPARE(stall.count(), 0);
        // A real zero baseline needs two valid unchanged intervals to warn.
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 0);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 0);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected, true,
                                  false, false);
        QCOMPARE(stall.count(), 0);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 1);
        QCOMPARE(stall.at(0).at(0).toString(), callId);
        QCOMPARE(stall.at(0).at(1).toBool(), true);
        engine.reportStatsForTest(token, 9, 900, 0, 9, 0, connected, false);
        QCOMPARE(stall.count(), 1);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected, true,
                                  false, false);
        QCOMPARE(stall.count(), 1);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 1);
        engine.reportStatsForTest(token, 5, 100, 0, 5, 0, connected);
        QCOMPARE(stall.count(), 2);
        QCOMPARE(stall.at(1).at(1).toBool(), false);

        engine.setMicrophoneMuted(callId, true);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 2);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 3);
        QCOMPARE(stall.at(2).at(1).toBool(), true);
        engine.reportStatsForTest(token, 3, 100, 0, 0, 0, connected);
        QCOMPARE(stall.count(), 4);
        QCOMPARE(stall.at(3).at(1).toBool(), false);
        QCOMPARE(health.count(), 0);
        QCOMPARE(failed.count(), 0);
        engine.close(callId);

        const QString inboundCallId = QStringLiteral("stall-inbound-only");
        GstCallMediaBackend inboundEngine;
        inboundEngine.setTestToneMode(true);
        QSignalSpy inboundStall(&inboundEngine,
                                &CallMediaBackend::packetStallChanged);
        QSignalSpy inboundHealth(&inboundEngine,
                                 &CallMediaBackend::transportHealthChanged);
        QSignalSpy inboundFailed(&inboundEngine, &CallMediaBackend::failed);
        inboundEngine.createOffer(inboundCallId);
        const quintptr inboundToken = inboundEngine.mediaTokenForTest();
        QVERIFY(inboundToken != 0);
        // An inbound-only baseline needs two unchanged intervals to warn.
        inboundEngine.reportStatsForTest(inboundToken, 0, 0, 0, 0, 0,
                                         connected, true, true, false);
        inboundEngine.reportStatsForTest(inboundToken, 0, 0, 0, 0, 0,
                                         connected, true, true, false);
        QCOMPARE(inboundStall.count(), 0);
        inboundEngine.reportStatsForTest(inboundToken, 0, 0, 0, 0, 0,
                                         connected, true, true, false);
        QCOMPARE(inboundStall.count(), 1);
        QCOMPARE(inboundStall.at(0).at(0).toString(), inboundCallId);
        QCOMPARE(inboundStall.at(0).at(1).toBool(), true);
        // The first outbound-only observation has no earlier outbound
        // baseline and must not clear the inbound warning.
        inboundEngine.reportStatsForTest(inboundToken, 0, 0, 0, 0, 0,
                                         connected, true, false, true);
        QCOMPARE(inboundStall.count(), 1);
        // A later comparable outbound observation keeps it while inbound
        // remains stalled.
        inboundEngine.reportStatsForTest(inboundToken, 0, 0, 0, 0, 0,
                                         connected, true, false, true);
        QCOMPARE(inboundStall.count(), 1);
        // Comparable packet progress clears it once.
        inboundEngine.reportStatsForTest(inboundToken, 4, 80, 0, 4, 0,
                                         connected, true, true, true);
        QCOMPARE(inboundStall.count(), 2);
        QCOMPARE(inboundStall.at(1).at(1).toBool(), false);
        QCOMPARE(inboundHealth.count(), 0);
        QCOMPARE(inboundFailed.count(), 0);
        inboundEngine.close(inboundCallId);
    }

    void silentAudioAndAMutedMicrophoneNeverLookDisconnected()
    {
        const QString callId = QStringLiteral("silent-stats");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QSignalSpy health(&engine,
                          &CallMediaBackend::transportHealthChanged);
        QSignalSpy failed(&engine, &CallMediaBackend::failed);
        engine.createOffer(callId);
        const quintptr token = engine.mediaTokenForTest();
        QVERIFY(token != 0);
        const int connected =
            static_cast<int>(GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED);
        engine.setMicrophoneMuted(callId, true);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        engine.reportStatsForTest(token, 0, 0, 0, 0, 0, connected);
        QCOMPARE(health.count(), 0);
        QCOMPARE(failed.count(), 0);
        engine.close(callId);
    }

    void aVp8OfferIsAnsweredWithItsVideo()
    {
        if (!GstCallMediaBackend::videoRuntimeAvailable())
            QSKIP("VP8 elements unavailable here");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QString answer;
        QString failure;
        connect(&engine, &CallMediaBackend::answerReady, this,
                [&](const QString &, const QString &sdp) { answer = sdp; });
        connect(&engine, &CallMediaBackend::failed, this,
                [&](const QString &, const QString &why) { failure = why; });
        engine.prepareCall(QStringLiteral("vp8-offer"), true, false);
        engine.createAnswer(QStringLiteral("vp8-offer"),
                            crlf(kElementVideoOffer));
        QTRY_VERIFY2_WITH_TIMEOUT(!answer.isEmpty() || !failure.isEmpty(),
                                  "no answer", 15000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QCOMPARE(GstCallMediaBackend::sdpSectionShape(answer),
                 QStringLiteral("audio:sendrecv video:sendrecv"));
        const QString stream = engine.localStreamId();
        QVERIFY(!stream.isEmpty());
        QVERIFY2(answer.count(QStringLiteral(" msid:") + stream) == 2,
                 qPrintable(answer));
        QVERIFY(answer.contains(QStringLiteral("VP8/90000"),
                                Qt::CaseInsensitive));
        engine.close(QStringLiteral("vp8-offer"));
    }

    void aVideoOfferIsAnsweredWithTheVideoDeclined()
    {
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QString answer;
        QString failure;
        connect(&engine, &CallMediaBackend::answerReady, this,
                [&](const QString &, const QString &sdp) { answer = sdp; });
        connect(&engine, &CallMediaBackend::failed, this,
                [&](const QString &, const QString &why) { failure = why; });
        const QString offer = crlf(kElementVideoOffer)
                                  .replace(QStringLiteral("VP8/90000"),
                                           QStringLiteral("H265/90000"));
        QCOMPARE(GstCallMediaBackend::sdpSectionShape(offer),
                 QStringLiteral("audio:sendrecv video:sendrecv"));

        engine.createAnswer(QStringLiteral("video-offer-1"), offer);
        QTRY_VERIFY2_WITH_TIMEOUT(!answer.isEmpty() || !failure.isEmpty(),
                                  "no answer", 15000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));

        const QString shape = GstCallMediaBackend::sdpSectionShape(answer);
        const bool declined =
            shape == QLatin1String("audio:sendrecv video:inactive")
            || (shape.startsWith(QLatin1String("audio:sendrecv video:"))
                && shape.endsWith(QLatin1String(":port0")));
        QVERIFY2(declined, qPrintable(shape));
        QVERIFY(answer.contains(QStringLiteral("a=rtpmap:111 OPUS/48000"),
                                Qt::CaseInsensitive));
        engine.close(QStringLiteral("video-offer-1"));
    }

    void anAnswerNamesItsSsrcBeforeTheMicrophoneDelivers()
    {
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setAudioDeviceResolver([] {
            GstCallMediaBackend::AudioDevicePlan plan;
            plan.microphoneFront = QStringLiteral(
                "audiotestsrc is-live=true name=micsrc ! valve drop=true "
                "! audioconvert ! audioresample ! audio/x-raw,channels=1");
            return plan;
        });
        QString answer;
        QString failure;
        connect(&engine, &CallMediaBackend::answerReady, this,
                [&](const QString &, const QString &sdp) { answer = sdp; });
        connect(&engine, &CallMediaBackend::failed, this,
                [&](const QString &, const QString &why) { failure = why; });
        engine.createAnswer(QStringLiteral("ssrc-1"), crlf(kElementVideoOffer));
        QTRY_VERIFY2_WITH_TIMEOUT(!answer.isEmpty() || !failure.isEmpty(),
                                  "no answer", 15000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        const int video = answer.indexOf(QStringLiteral("m=video"));
        const QString audioSection =
            video > 0 ? answer.left(video) : answer;
        QVERIFY2(audioSection.contains(QRegularExpression(
                     QStringLiteral("a=ssrc:[1-9][0-9]* cname:"))),
                 qPrintable(audioSection));
        engine.close(QStringLiteral("ssrc-1"));
    }

    void aVideoCallerHearsAndIsHeardOverTheAudioLane()
    {
        AvOfferer peer;
        if (!peer.valid())
            QSKIP("vp8enc or videotestsrc unavailable here");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        const QString callId = QStringLiteral("video-call-1");
        QString failure;
        QString answerShape;
        bool connectedOk = false;
        bool answered = false;

        connect(&peer, &AvOfferer::offerReady, this,
                [&](const QString &sdp, int sections) {
                    if (answered)
                        return;
                    if (sections < 2) {
                        QTimer::singleShot(250, &peer,
                                           [&peer] { peer.createOffer(); });
                        return;
                    }
                    answered = true;
                    engine.createAnswer(callId, sdp);
                });
        connect(&engine, &CallMediaBackend::answerReady, this,
                [&](const QString &, const QString &sdp) {
                    answerShape = GstCallMediaBackend::sdpSectionShape(sdp);
                    peer.setRemoteAnswer(sdp);
                });
        connect(&peer, &AvOfferer::localCandidate, this,
                [&](int mline, const QString &candidate) {
                    engine.addRemoteCandidate(callId, candidate, QString(),
                                              mline);
                });
        connect(&engine, &CallMediaBackend::localCandidate, this,
                [&](const QString &, const QString &candidate,
                    const QString &, int mline) {
                    peer.addRemoteCandidate(mline, candidate);
                });
        connect(&engine, &CallMediaBackend::connected, this,
                [&](const QString &) { connectedOk = true; });
        connect(&engine, &CallMediaBackend::failed, this,
                [&](const QString &, const QString &why) { failure = why; });

        peer.createOffer();
        QTRY_VERIFY2_WITH_TIMEOUT(
            connectedOk || !failure.isEmpty(),
            qPrintable(QStringLiteral("no connection; answer=%1")
                           .arg(answerShape)),
            45000);
        QTRY_VERIFY2_WITH_TIMEOUT(
            (engine.receivedAudioPacketsForTest() > 150
             && peer.audioPacketsReceived() > 150) || !failure.isEmpty(),
            qPrintable(QStringLiteral("audio in=%1 out=%2 failure=%3")
                           .arg(engine.receivedAudioPacketsForTest())
                           .arg(peer.audioPacketsReceived())
                           .arg(failure)),
            30000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QVERIFY2(answerShape.startsWith(QLatin1String("audio:sendrecv video:"))
                     && answerShape != QLatin1String(
                         "audio:sendrecv video:recvonly"),
                 qPrintable(answerShape));
        if (engine.drainedReceivePadsForTest() == 0) {
            qWarning("the peer sent no video after the inactive answer, so "
                     "the receive drain was not exercised in this run");
        }
        engine.close(callId);
    }

    void badRemoteOfferFailsCleanly()
    {
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        QSignalSpy failed(&engine, &CallMediaBackend::failed);
        engine.createAnswer(QStringLiteral("bad-1"),
                            QStringLiteral("this is not sdp"));
        QTRY_VERIFY_WITH_TIMEOUT(failed.count() >= 1, 10000);
        QCOMPARE(failed.first().at(1).toString(),
                 QStringLiteral("bad_remote_offer"));
        bool offered = false;
        connect(&engine, &CallMediaBackend::offerReady, this,
                [&](const QString &, const QString &) { offered = true; });
        engine.createOffer(QStringLiteral("good-after-bad"));
        QTRY_VERIFY_WITH_TIMEOUT(offered, 15000);
        engine.close(QStringLiteral("good-after-bad"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QCOMPARE(engine.teardownsWhileGatheringForTest(), 0);
    }

    void closingWhileIceGathersStopsWebrtcbinOnlyAfterGathering()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setIceServers(stun.asStunServer(), QString(), QString());
        const QString callId = QStringLiteral("close-on-first-candidate");
        bool closed = false;
        connect(&engine, &CallMediaBackend::localCandidate, this,
                [&](const QString &id, const QString &, const QString &, int) {
                    if (id != callId || closed)
                        return;
                    closed = true;
                    engine.close(callId);
                });
        engine.createOffer(callId);
        QTRY_VERIFY_WITH_TIMEOUT(closed, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QCOMPARE(engine.teardownsWhileGatheringForTest(), 0);
        QVERIFY2(engine.retiresThatWaitedOnGatheringForTest() == 1,
                 "gathering had already ended when the call closed, so this "
                 "run proved nothing: the silent STUN server did not hold it "
                 "open (no IPv4 host candidate to discover from?)");
        QCOMPARE(engine.retireBoundExpiriesForTest(), 0);
    }

    void closingTheMomentTheOfferIsReadyWaitsForGatheringToo()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setIceServers(stun.asStunServer(), QString(), QString());
        const QString callId = QStringLiteral("close-on-offer");
        bool closed = false;
        connect(&engine, &CallMediaBackend::offerReady, this,
                [&](const QString &id, const QString &) {
                    if (id != callId || closed)
                        return;
                    closed = true;
                    engine.close(callId);
                });
        engine.createOffer(callId);
        QTRY_VERIFY_WITH_TIMEOUT(closed, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QCOMPARE(engine.teardownsWhileGatheringForTest(), 0);
        QVERIFY2(engine.retiresThatWaitedOnGatheringForTest() == 1,
                 "the close did not see the gathering the offer started");
        QCOMPARE(engine.retireBoundExpiriesForTest(), 0);
    }

    void closingBeforeTheAnswerExistsStartsNoGathering()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        int clean = 0;
        for (int attempt = 0; attempt < 3 && clean == 0; ++attempt) {
            GstCallMediaBackend engine;
            engine.setTestToneMode(true);
            engine.setIceServers(stun.asStunServer(), QString(), QString());
            const QString callId =
                QStringLiteral("close-before-answer-%1").arg(attempt);
            engine.createAnswer(callId, crlf(kElementVideoOffer));
            engine.close(callId);
            const bool settled = QTest::qWaitFor(
                [&engine] { return engine.retiringWebrtcForTest() == 0; },
                1500);
            if (settled && engine.retiresThatWaitedOnGatheringForTest() == 0
                && engine.teardownsWhileGatheringForTest() == 0)
                ++clean;
        }
        QVERIFY2(clean > 0,
                 "every close before the answer still started a gathering");
    }

    void aWebrtcbinStillGatheringAtTheBoundIsStoppedAnyway()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setRetireBoundForTest(300);
        engine.setIceServers(stun.asStunServer(), QString(), QString());
        const QString callId = QStringLiteral("close-past-the-bound");
        bool closed = false;
        connect(&engine, &CallMediaBackend::localCandidate, this,
                [&](const QString &id, const QString &, const QString &, int) {
                    if (id != callId || closed)
                        return;
                    closed = true;
                    engine.close(callId);
                });
        engine.createOffer(callId);
        QTRY_VERIFY_WITH_TIMEOUT(closed, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0, 1500);
        QCOMPARE(engine.retireBoundExpiriesForTest(), 1);
        QCOMPARE(engine.teardownsWhileGatheringForTest(), 1);
    }

    void aWebrtcbinStillGatheringPastTheSoftBoundKeepsWaiting()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setRetireSoftBoundForTest(300);
        engine.setIceServers(stun.asStunServer(), QString(), QString());
        const QString callId = QStringLiteral("close-past-the-soft-bound");
        bool closed = false;
        connect(&engine, &CallMediaBackend::localCandidate, this,
                [&](const QString &id, const QString &, const QString &, int) {
                    if (id != callId || closed)
                        return;
                    closed = true;
                    engine.close(callId);
                });
        engine.createOffer(callId);
        QTRY_VERIFY_WITH_TIMEOUT(closed, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QVERIFY2(engine.retiresThatWaitedOnGatheringForTest() == 1,
                 "gathering had already ended at the close, so this run "
                 "proved nothing");
        QCOMPARE(engine.retiresPastTheSoftBoundForTest(), 1);
        QCOMPARE(engine.retireBoundExpiriesForTest(), 0);
        QCOMPARE(engine.teardownsWhileGatheringForTest(), 0);
    }

    void aWebrtcbinStillGatheringAtQuitIsLeftRatherThanStopped()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setIceServers(stun.asStunServer(), QString(), QString());
        const QString callId = QStringLiteral("quit-while-gathering");
        bool closed = false;
        connect(&engine, &CallMediaBackend::localCandidate, this,
                [&](const QString &id, const QString &, const QString &, int) {
                    if (id != callId || closed)
                        return;
                    closed = true;
                    engine.close(callId);
                });
        engine.createOffer(callId);
        QTRY_VERIFY_WITH_TIMEOUT(closed, 15000);
        engine.drainRetiredForTest(100);
        if (engine.retiresLeftRunningAtQuitForTest() == 0
            && engine.teardownsWhileGatheringForTest() == 0)
            QSKIP("gathering had already ended before the budget ran out");
        QCOMPARE(engine.teardownsWhileGatheringForTest(), 0);
        QCOMPARE(engine.retiresLeftRunningAtQuitForTest(), 1);
        QCOMPARE(engine.retiringWebrtcForTest(), 0);
    }

    void theOneToOneMicrophoneIsStartedOffTheGuiThread()
    {
        QVERIFY(registerSlowStartMic11());
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setMicrophoneFrontForTest(kSlowFront);
        const QString callId = QStringLiteral("slow-mic-call");
        QElapsedTimer took;
        took.start();
        engine.createOffer(callId);
        QVERIFY2(took.elapsed() < kSlowMicStartMs / 2,
                 qPrintable(QStringLiteral("createOffer() blocked %1 ms on "
                                           "the microphone's start")
                                .arg(took.elapsed())));
        QVERIFY(engine.microphoneFrontStartingForTest());
        QTRY_COMPARE_WITH_TIMEOUT(engine.microphoneFrontStartsReportedForTest(),
                                  1, 3 * kSlowMicStartMs);
        QVERIFY(!engine.microphoneFrontStartingForTest());
        engine.close(callId);
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
    }

    void closingAOneToOneCallNeverWaitsOnTheCapturesStop()
    {
        QVERIFY(registerSlowStopMic11());
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setMicrophoneFrontForTest(QStringLiteral(
            "lightningslowstopmic11 name=micsrc ! audioconvert "
            "! audioresample"));
        const QString callId = QStringLiteral("slow-stop-hangup");
        engine.createOffer(callId);
        QTRY_COMPARE_WITH_TIMEOUT(engine.microphoneFrontStartsReportedForTest(),
                                  1, 5000);
        QElapsedTimer took;
        took.start();
        engine.close(callId);
        QVERIFY2(took.elapsed() < kSlowMicStartMs / 2,
                 qPrintable(QStringLiteral("close() waited %1 ms on the "
                                           "capture's stop")
                                .arg(took.elapsed())));
        QTest::qWait(kSlowMicStartMs + 500);
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
    }

    void twoOneToOneSpeakerPicksNeverBlockAndTheLastWins()
    {
        QVERIFY(registerSlowOpenSink11());
        const QString callId = QStringLiteral("speaker-race-1");
        GstCallMediaBackend caller;
        GstCallMediaBackend callee;
        caller.setTestToneMode(true);
        callee.setTestToneMode(true);
        QString speaker = QStringLiteral("fakesink sync=false name=outsink");
        callee.setAudioDeviceResolver([&speaker] {
            GstCallMediaBackend::AudioDevicePlan plan;
            plan.speakerSink = speaker;
            return plan;
        });
        bool callerConnected = false;
        bool calleeConnected = false;
        QString failure;
        connect(&caller, &CallMediaBackend::offerReady, &callee,
                [&](const QString &id, const QString &sdp) {
                    callee.createAnswer(id, sdp);
                });
        connect(&callee, &CallMediaBackend::answerReady, &caller,
                [&](const QString &id, const QString &sdp) {
                    caller.setRemoteAnswer(id, sdp);
                });
        connect(&caller, &CallMediaBackend::localCandidate, &callee,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    callee.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&callee, &CallMediaBackend::localCandidate, &caller,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    caller.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&caller, &CallMediaBackend::connected, this,
                [&](const QString &) { callerConnected = true; });
        connect(&callee, &CallMediaBackend::connected, this,
                [&](const QString &) { calleeConnected = true; });
        const auto noteFailure = [&](const QString &, const QString &why) {
            failure = why;
        };
        connect(&caller, &CallMediaBackend::failed, this, noteFailure);
        connect(&callee, &CallMediaBackend::failed, this, noteFailure);
        caller.createOffer(callId);
        QTRY_VERIFY2_WITH_TIMEOUT(
            (callerConnected && calleeConnected) || !failure.isEmpty(),
            qPrintable(QStringLiteral("no connection; failure=%1")
                           .arg(failure)),
            45000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QTRY_VERIFY_WITH_TIMEOUT(callee.receivedAudioPacketsForTest() > 50,
                                 15000);
        QCOMPARE(callee.receiveOutputsForTest(),
                 QStringList{ QStringLiteral("fakesink") });

        QElapsedTimer took;
        took.start();
        speaker = QStringLiteral("lightningslowopensink11 name=outsink");
        callee.audioDevicesChanged();
        speaker = QStringLiteral("fakesink sync=false async=false "
                                 "name=outsink");
        callee.audioDevicesChanged();
        QVERIFY2(took.elapsed() < kSlowMicStartMs / 2,
                 qPrintable(QStringLiteral("two speaker picks held the GUI "
                                           "thread %1 ms")
                                .arg(took.elapsed())));
        QTRY_COMPARE_WITH_TIMEOUT(callee.speakerSwapsForTest(), 1,
                                  3 * kSlowMicStartMs);
        QTest::qWait(500);
        QCOMPARE(callee.speakerSwapsForTest(), 1);
        QCOMPARE(callee.receiveOutputsForTest(),
                 QStringList{ QStringLiteral("fakesink") });
        callee.resetReceivedPeakForTest();
        QTRY_VERIFY_WITH_TIMEOUT(callee.receivedPeakForTest() > 0.0, 10000);
        caller.close(callId);
        callee.close(callId);
    }

    void closingAOneToOneCallWhileItsMicrophoneStartsDoesNotWait()
    {
        QVERIFY(registerSlowStartMic11());
        GstCallMediaBackend engine;
        engine.setTestToneMode(true);
        engine.setMicrophoneFrontForTest(kSlowFront);
        const QString callId = QStringLiteral("slow-mic-hangup");
        engine.createOffer(callId);
        QVERIFY(engine.microphoneFrontStartingForTest());
        QElapsedTimer took;
        took.start();
        engine.close(callId);
        QVERIFY2(took.elapsed() < kSlowMicStartMs / 2,
                 qPrintable(QStringLiteral("close() waited %1 ms for the "
                                           "microphone's start")
                                .arg(took.elapsed())));
        engine.setMicrophoneFrontForTest(QString());
        engine.createOffer(QStringLiteral("next-call"));
        QTest::qWait(kSlowMicStartMs + 1000);
        QCOMPARE(engine.microphoneFrontStartsReportedForTest(), 1);
        engine.close(QStringLiteral("next-call"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
    }

    void aClosedCallsMediaStopsAtOnceWhileWebrtcbinWaits()
    {
        SilentUdpPort stun;
        if (stun.port() == 0)
            QSKIP("no loopback UDP socket for the silent STUN server");
        const QString callId = QStringLiteral("media-stops-at-once");
        GstCallMediaBackend caller;
        GstCallMediaBackend callee;
        caller.setTestToneMode(true);
        callee.setTestToneMode(true);
        callee.setIceServers(stun.asStunServer(), QString(), QString());
        QString failure;
        connect(&caller, &CallMediaBackend::offerReady, &callee,
                [&](const QString &id, const QString &sdp) {
                    callee.createAnswer(id, sdp);
                });
        connect(&callee, &CallMediaBackend::answerReady, &caller,
                [&](const QString &id, const QString &sdp) {
                    caller.setRemoteAnswer(id, sdp);
                });
        connect(&caller, &CallMediaBackend::localCandidate, &callee,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    callee.addRemoteCandidate(id, candidate, mid, mline);
                });
        connect(&callee, &CallMediaBackend::localCandidate, &caller,
                [&](const QString &id, const QString &candidate,
                    const QString &mid, int mline) {
                    caller.addRemoteCandidate(id, candidate, mid, mline);
                });
        const auto noteFailure = [&](const QString &, const QString &why) {
            failure = why;
        };
        connect(&caller, &CallMediaBackend::failed, this, noteFailure);
        connect(&callee, &CallMediaBackend::failed, this, noteFailure);

        caller.createOffer(callId);
        QTRY_VERIFY2_WITH_TIMEOUT(
            callee.receivedAudioPacketsForTest() > 10 || !failure.isEmpty(),
            qPrintable(QStringLiteral("no audio reached the callee; "
                                      "failure=%1").arg(failure)),
            30000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));

        callee.close(callId);
        const int atClose = callee.receivedAudioPacketsForTest();
        QTest::qWait(400);
        const bool webrtcbinStillWaiting = callee.retiringWebrtcForTest() == 1;
        QCOMPARE(callee.receivedAudioPacketsForTest(), atClose);
        if (!webrtcbinStillWaiting) {
            qWarning("the callee's gathering had ended before the check, so "
                     "the stop was not observed alongside a waiting webrtcbin "
                     "in this run");
        }
        caller.close(callId);
        QTRY_COMPARE_WITH_TIMEOUT(callee.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QTRY_COMPARE_WITH_TIMEOUT(caller.retiringWebrtcForTest(), 0,
                                  kRetiredOnceGatheringEndsWithinMs);
        QCOMPARE(callee.teardownsWhileGatheringForTest(), 0);
        QCOMPARE(caller.teardownsWhileGatheringForTest(), 0);
    }
};

QTEST_GUILESS_MAIN(CallMediaLoopbackTest)
#include "CallMediaLoopbackTest.moc"
