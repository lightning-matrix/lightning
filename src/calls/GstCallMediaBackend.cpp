#include "GstCallMediaBackend.h"

#include "calls/CaptureClock.h"
#include "calls/RgbaVideoFrame.h"
#include "calls/RtpVp8Payloader.h"
#include "calls/SerialSinkSwap.h"
#include "calls/GstBootstrap.h"
#include "calls/SfuVideoRouter.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QVideoFrame>
#include <QVideoFrameFormat>
#include <QVideoSink>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#define GST_USE_UNSTABLE_API
#include <gst/webrtc/webrtc.h>
#include <gst/sdp/sdp.h>

#ifdef Q_OS_LINUX
#include <unistd.h>
#endif

#include <cstring>
#include <initializer_list>
#include <mutex>
#include <utility>

// Coarse lifecycle/category lines only. Never log SDP, candidates, TURN
// credentials, or GStreamer error details that could embed them.
Q_LOGGING_CATEGORY(lcCallMedia, "matrix.calls.media")

unsigned int GstCallMediaBackend::microphoneRtpMtuForTest() const
{
    if (!m_session.pipeline)
        return 0;
    GstElement *pay = gst_bin_get_by_name(GST_BIN(m_session.pipeline), "micpay");
    if (!pay)
        return 0;
    unsigned int mtu = 0;
    g_object_get(pay, "mtu", &mtu, nullptr);
    gst_object_unref(pay);
    return mtu;
}

namespace {

QString cameraSwitchCategory(const QString &category)
{
    if (category == QLatin1String("camera_busy")
        || category == QLatin1String("camera_resource"))
        return QStringLiteral("busy");
    if (category == QLatin1String("camera_unavailable"))
        return QStringLiteral("unplugged");
    if (category == QLatin1String("not_allowed")
        || category == QLatin1String("denied")
        || category == QLatin1String("camera_not_allowed"))
        return QStringLiteral("denied");
    if (category == QLatin1String("timeout")
        || category == QLatin1String("camera_timeout"))
        return QStringLiteral("timeout");
    return QStringLiteral("start_failed");
}

struct SsrcLivenessCtx {
    GstCallMediaBackend *backend = nullptr;
    quintptr token = 0;
};

void freeSsrcLivenessCtx(gpointer data, GClosure *)
{
    delete static_cast<SsrcLivenessCtx *>(data);
}

// GStreamer calls back on its own threads; marshalled lambdas must never run
// against a destroyed backend. The queued invocation uses the backend as
// receiver, so anything in flight when it dies is dropped by Qt.
QMutex g_aliveMutex;
QSet<GstCallMediaBackend *> g_aliveBackends;

template <typename Fn>
void marshal(GstCallMediaBackend *backend, Fn &&fn)
{
    QMutexLocker lock(&g_aliveMutex);
    if (!g_aliveBackends.contains(backend))
        return;
    QMetaObject::invokeMethod(backend, std::forward<Fn>(fn),
                              Qt::QueuedConnection);
}

GstPadProbeReturn dropAllProbe(GstPad *, GstPadProbeInfo *, gpointer)
{
    return GST_PAD_PROBE_DROP;
}

// Only the camera categories the SFU lane also uses may leave the engine.
QString finiteCameraCategory(const QString &category)
{
    static const QSet<QString> categories = {
        QStringLiteral("camera_unavailable"),
        QStringLiteral("camera_list_unavailable"),
        QStringLiteral("camera_failed"),
        QStringLiteral("camera_not_allowed"),
        QStringLiteral("camera_busy"),
        QStringLiteral("camera_no_frames"),
        QStringLiteral("camera_source_closed"),
        QStringLiteral("camera_portal_unavailable"),
        QStringLiteral("camera_portal_no_camera"),
        QStringLiteral("camera_portal_no_picture"),
    };
    return categories.contains(category) ? category
                                         : QStringLiteral("camera_failed");
}

void stopRemovedFrontAsync(GstBin *pipeline, GstElement *front)
{
    gst_object_ref(front);
    const bool locked = g_rec_mutex_trylock(GST_STATE_GET_LOCK(front));
    gst_bin_remove(pipeline, front);
    if (locked)
        GST_STATE_UNLOCK(front);
    gst_element_call_async(
        front,
        [](GstElement *element, gpointer) {
            GST_STATE_LOCK(element);
            gst_element_set_state(element, GST_STATE_NULL);
            GST_STATE_UNLOCK(element);
        },
        nullptr, nullptr);
    gst_object_unref(front);
}

struct CameraRelease {
    GstCallMediaBackend *backend = nullptr;
    quintptr token = 0;
    quint64 sessionSerial = 0;
    quintptr frontToken = 0;
};

void cameraReleaseAsync(GstElement *element, gpointer data)
{
    auto *ctx = static_cast<CameraRelease *>(data);
    GST_STATE_LOCK(element);
    const auto stopped = gst_element_set_state(element, GST_STATE_NULL);
    GST_STATE_UNLOCK(element);
    GstCallMediaBackend *backend = ctx->backend;
    const quintptr token = ctx->token;
    const quint64 sessionSerial = ctx->sessionSerial;
    const quintptr frontToken = ctx->frontToken;
    delete ctx;
    if (stopped != GST_STATE_CHANGE_SUCCESS)
        return;
    marshal(backend, [backend, token, sessionSerial, frontToken] {
        backend->noteCameraFrontReleased(token, sessionSerial, frontToken);
    });
}

void stopRemovedCameraFrontAsync(GstBin *pipeline, GstElement *front,
                                 GstCallMediaBackend *backend, quintptr token,
                                 quint64 sessionSerial, quintptr frontToken)
{
    gst_object_ref(front);
    const bool locked = g_rec_mutex_trylock(GST_STATE_GET_LOCK(front));
    gst_bin_remove(pipeline, front);
    if (locked)
        GST_STATE_UNLOCK(front);
    auto *ctx = new CameraRelease{backend, token, sessionSerial, frontToken};
    gst_element_call_async(front, cameraReleaseAsync, ctx, nullptr);
    gst_object_unref(front);
}

struct FrontStart {
    GstCallMediaBackend *backend = nullptr;
    quint64 serial = 0;
    quint64 frontSerial = 0;
    bool chosen = false;
    std::shared_ptr<std::atomic<bool>> pending;
};

void frontStartAsync(GstElement *front, gpointer data)
{
    auto *ctx = static_cast<FrontStart *>(data);
    QElapsedTimer took;
    took.start();
    // Parent checked and state changed under the front's state lock, which
    // the detach (try) and the stop take: a front already removed is left.
    GST_STATE_LOCK(front);
    bool ok = false;
    if (GstObject *parent = gst_object_get_parent(GST_OBJECT(front))) {
        gst_element_set_locked_state(front, FALSE);
        ok = gst_element_sync_state_with_parent(front);
        gst_object_unref(parent);
    }
    GST_STATE_UNLOCK(front);
    const qint64 ms = took.elapsed();
    ctx->pending->store(false);
    GstCallMediaBackend *backend = ctx->backend;
    const quint64 serial = ctx->serial;
    const quint64 frontSerial = ctx->frontSerial;
    const bool chosen = ctx->chosen;
    marshal(backend, [backend, serial, frontSerial, ok, chosen, ms] {
        backend->noteMicrophoneFrontStarted(serial, frontSerial, ok, chosen,
                                            ms);
    });
}

void frontStartFree(gpointer data)
{
    delete static_cast<FrontStart *>(data);
}

struct PromiseCtx {
    GstCallMediaBackend *backend = nullptr;
    GstElement *webrtc = nullptr;
    QString callId;
};

PromiseCtx *promiseCtxNew(GstCallMediaBackend *backend, GstElement *webrtc,
                          const QString &callId)
{
    auto *ctx = new PromiseCtx;
    ctx->backend = backend;
    ctx->webrtc = GST_ELEMENT(gst_object_ref(webrtc));
    ctx->callId = callId;
    return ctx;
}

void promiseCtxFree(gpointer data)
{
    auto *ctx = static_cast<PromiseCtx *>(data);
    if (ctx->webrtc)
        gst_object_unref(ctx->webrtc);
    delete ctx;
}

QString applyCreatedDescription(GstPromise *promise, GstElement *webrtc,
                                const char *field)
{
    if (gst_promise_wait(promise) != GST_PROMISE_RESULT_REPLIED)
        return {};
    const GstStructure *reply = gst_promise_get_reply(promise);
    if (!reply)
        return {};
    GstWebRTCSessionDescription *description = nullptr;
    gst_structure_get(reply, field, GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
                      &description, nullptr);
    if (!description)
        return {};
    g_signal_emit_by_name(webrtc, "set-local-description", description,
                          nullptr);
    gchar *text = gst_sdp_message_as_text(description->sdp);
    const QString sdp = QString::fromUtf8(text ? text : "");
    g_free(text);
    gst_webrtc_session_description_free(description);
    return sdp;
}

constexpr int kDefaultOpusPayloadType = 111;

int opusPayloadTypeFromSdp(const QString &sdp)
{
    static const QRegularExpression rtpmap(
        QStringLiteral("a=rtpmap:(\\d{1,3})\\s+opus/48000"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = rtpmap.match(sdp);
    if (!match.hasMatch())
        return kDefaultOpusPayloadType;
    bool ok = false;
    const int payload = match.captured(1).toInt(&ok);
    return ok && payload >= 96 && payload <= 127 ? payload
                                                 : kDefaultOpusPayloadType;
}

constexpr int kDefaultVp8PayloadType = 96;
// Two consecutive unchanged valid counter intervals warn; an unusable reply
// is not an interval.
constexpr int kStallStatsReportsBeforeWarning = 2;

int vp8PayloadTypeFromSdp(const QString &sdp)
{
    const qsizetype section = sdp.indexOf(QLatin1String("m=video "));
    if (section < 0)
        return -1;
    const qsizetype next = sdp.indexOf(QLatin1String("\nm="), section);
    const QString video =
        next < 0 ? sdp.mid(section) : sdp.mid(section, next - section);
    // Port 0 rejects a section, except under a=bundle-only: that is how a
    // max-bundle offerer (webrtcbin, so Lightning and Nheko) offers one.
    if (video.startsWith(QLatin1String("m=video 0 "))
        && !video.contains(QLatin1String("a=bundle-only")))
        return -1;
    static const QRegularExpression rtpmap(
        QStringLiteral("a=rtpmap:(\\d{1,3})\\s+VP8/90000"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = rtpmap.match(video);
    if (!match.hasMatch())
        return -1;
    bool ok = false;
    const int payload = match.captured(1).toInt(&ok);
    return ok && payload >= 96 && payload <= 127 ? payload : -1;
}

QString sectionShape(const GstSDPMedia *media)
{
    const char *kind = gst_sdp_media_get_media(media);
    QString out = QString::fromUtf8(kind ? kind : "?").left(16);
    static const char *const kDirections[] = {"sendrecv", "sendonly",
                                              "recvonly", "inactive"};
    const char *direction = "sendrecv";
    for (const char *candidate : kDirections) {
        if (gst_sdp_media_get_attribute_val(media, candidate)) {
            direction = candidate;
            break;
        }
    }
    out += QLatin1Char(':') + QString::fromLatin1(direction);
    if (gst_sdp_media_get_port(media) == 0)
        out += QStringLiteral(":port0");
    return out;
}

QString offeredKind(const GstSDPMessage *sdp, guint mline)
{
    if (!sdp || mline >= gst_sdp_message_medias_len(sdp))
        return {};
    const char *kind =
        gst_sdp_media_get_media(gst_sdp_message_get_media(sdp, mline));
    return QString::fromUtf8(kind ? kind : "");
}

int declineUnhandledSections(GstElement *webrtc, bool video)
{
    GstWebRTCSessionDescription *remote = nullptr;
    g_object_get(webrtc, "remote-description", &remote, nullptr);
    if (!remote)
        return 0;
    int declined = 0;
    for (guint i = 0; i < 32; ++i) {
        GstWebRTCRTPTransceiver *transceiver = nullptr;
        g_signal_emit_by_name(webrtc, "get-transceiver", static_cast<gint>(i),
                              &transceiver);
        if (!transceiver)
            break;
        guint mline = G_MAXUINT;
        g_object_get(transceiver, "mlineindex", &mline, nullptr);
        const QString kind = offeredKind(remote->sdp, mline);
        if (kind != QLatin1String("audio")
            && !(video && kind == QLatin1String("video"))) {
            g_object_set(transceiver, "direction",
                         GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_INACTIVE,
                         nullptr);
            ++declined;
        }
        gst_object_unref(transceiver);
    }
    gst_webrtc_session_description_free(remote);
    return declined;
}

// Whether a receive pad carries Opus audio, the only thing the receive chain
// decodes. No caps at all fails closed: such a pad is drained, since linking
// an unknown track into the Opus chain is what stopped the transport. Absent
// FIELDS are tolerated (a pad's caps may name only application/x-rtp), a
// field naming something else is not.
bool padCarriesOpusAudio(GstPad *pad)
{
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps)
        caps = gst_pad_query_caps(pad, nullptr);
    if (!caps)
        return false;
    bool opus = false;
    if (!gst_caps_is_empty(caps) && !gst_caps_is_any(caps)
        && gst_caps_get_size(caps) > 0) {
        opus = true;
        const GstStructure *structure = gst_caps_get_structure(caps, 0);
        const gchar *media = gst_structure_get_string(structure, "media");
        const gchar *encoding =
            gst_structure_get_string(structure, "encoding-name");
        if (media && g_ascii_strcasecmp(media, "audio") != 0)
            opus = false;
        if (encoding && g_ascii_strcasecmp(encoding, "OPUS") != 0)
            opus = false;
    }
    gst_caps_unref(caps);
    return opus;
}

bool padCarriesVp8Video(GstPad *pad)
{
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps)
        caps = gst_pad_query_caps(pad, nullptr);
    if (!caps)
        return false;
    bool vp8 = false;
    if (!gst_caps_is_empty(caps) && !gst_caps_is_any(caps)
        && gst_caps_get_size(caps) > 0) {
        const GstStructure *structure = gst_caps_get_structure(caps, 0);
        const gchar *media = gst_structure_get_string(structure, "media");
        const gchar *encoding =
            gst_structure_get_string(structure, "encoding-name");
        vp8 = media && encoding && g_ascii_strcasecmp(media, "video") == 0
            && g_ascii_strcasecmp(encoding, "VP8") == 0;
    }
    gst_caps_unref(caps);
    return vp8;
}

struct VideoSinkCtx {
    GstCallMediaBackend *backend = nullptr;
    std::shared_ptr<SfuVideoRouter> router;
    QString key;
    quintptr token = 0;
    bool remote = false;
    int padSerial = 0;
};

void videoSinkCtxFree(void *data, GClosure *)
{
    delete static_cast<VideoSinkCtx *>(data);
}

constexpr auto kRemoteVideoKey = "remote";
constexpr auto kSelfVideoKey = "self";

GstFlowReturn onVideoSample(GstElement *sink, void *userData)
{
    auto *ctx = static_cast<VideoSinkCtx *>(userData);
    GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
    if (!sample)
        return GST_FLOW_OK;
    // Only a remote sink may touch the backend: its pipeline stops before the
    // backend goes. A self-view can outlive it (the front stops on a pool
    // thread), so it has the router it shares and marshal(), which checks.
    if (ctx->remote) {
        ctx->backend->noteRemoteVideoFrame(ctx->token);
        if (!ctx->backend->remoteFrameWanted(ctx->padSerial)) {
            gst_sample_unref(sample);
            return GST_FLOW_OK;
        }
    }
    SfuVideoRouter *router = ctx->router.get();
    if (!router || !router->watching(ctx->key)) {
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }
    const QVideoFrame frame = lightning::calls::rgbaFrameFromSample(sample);
    gst_sample_unref(sample);
    if (!frame.isValid())
        return GST_FLOW_OK;
    if (router->offerFrame(ctx->key, frame)) {
        GstCallMediaBackend *backend = ctx->backend;
        const QString key = ctx->key;
        marshal(backend, [backend, key] {
            backend->videoRouter()->deliverPending(key);
        });
    }
    return GST_FLOW_OK;
}

bool insideBinNamed(GstObject *element, std::initializer_list<const char *> prefixes)
{
    GstObject *walk = element ? GST_OBJECT(gst_object_ref(element)) : nullptr;
    bool found = false;
    while (walk && !found) {
        gchar *name = gst_object_get_name(walk);
        for (const char *prefix : prefixes)
            found = found || (name && g_str_has_prefix(name, prefix));
        g_free(name);
        GstObject *parent = gst_object_get_parent(walk);
        gst_object_unref(walk);
        walk = parent;
    }
    if (walk)
        gst_object_unref(walk);
    return found;
}

/// Pointer value of the nearest enclosing camera front bin, or zero. The
/// front may already be removed from the pipeline, so only its identity is
/// used; the caller compares it with the live session's front.
quintptr cameraFrontTokenOf(GstObject *element)
{
    GstObject *walk = element ? GST_OBJECT(gst_object_ref(element)) : nullptr;
    while (walk) {
        gchar *name = gst_object_get_name(walk);
        const bool front = name && g_str_has_prefix(name, "camfront");
        g_free(name);
        if (front) {
            const quintptr token = reinterpret_cast<quintptr>(walk);
            gst_object_unref(walk);
            return token;
        }
        GstObject *parent = gst_object_get_parent(walk);
        gst_object_unref(walk);
        walk = parent;
    }
    return 0;
}

struct CameraStart {
    GstCallMediaBackend *backend = nullptr;
    quintptr token = 0;
    quint64 sessionSerial = 0;
    quint64 serial = 0;
};

void cameraStartAsync(GstElement *front, gpointer data)
{
    auto *ctx = static_cast<CameraStart *>(data);
    GST_STATE_LOCK(front);
    bool ok = true;
    if (GstObject *parent = gst_object_get_parent(GST_OBJECT(front))) {
        gst_element_set_locked_state(front, FALSE);
        ok = gst_element_sync_state_with_parent(front);
        gst_object_unref(parent);
    }
    GST_STATE_UNLOCK(front);
    GstCallMediaBackend *backend = ctx->backend;
    const quintptr token = ctx->token;
    const quint64 sessionSerial = ctx->sessionSerial;
    const quint64 serial = ctx->serial;
    const quintptr frontToken = reinterpret_cast<quintptr>(front);
    marshal(backend, [backend, token, sessionSerial, frontToken, serial, ok] {
        backend->noteCameraFrontStarted(token, sessionSerial, frontToken,
                                        serial, ok);
    });
}

void cameraStartFree(gpointer data)
{
    delete static_cast<CameraStart *>(data);
}

struct CameraFrame {
    GstCallMediaBackend *backend = nullptr;
    quintptr token = 0;
    quint64 sessionSerial = 0;
    quintptr frontToken = 0;
    quint64 serial = 0;
};

GstPadProbeReturn cameraFirstFrame(GstPad *, GstPadProbeInfo *, gpointer data)
{
    auto *ctx = static_cast<CameraFrame *>(data);
    GstCallMediaBackend *backend = ctx->backend;
    const quintptr token = ctx->token;
    const quint64 sessionSerial = ctx->sessionSerial;
    const quintptr frontToken = ctx->frontToken;
    const quint64 serial = ctx->serial;
    marshal(backend, [backend, token, sessionSerial, frontToken, serial] {
        backend->noteCameraFrontFrame(token, sessionSerial, frontToken, serial);
    });
    return GST_PAD_PROBE_REMOVE;
}

void cameraFrameFree(gpointer data)
{
    delete static_cast<CameraFrame *>(data);
}

GstPadProbeReturn dropWhenDead(GstPad *, GstPadProbeInfo *, gpointer dead)
{
    return static_cast<std::atomic<bool> *>(dead)->load() ? GST_PAD_PROBE_DROP
                                                          : GST_PAD_PROBE_OK;
}

GstPadProbeReturn countSharedPacket(GstPad *, GstPadProbeInfo *, gpointer data)
{
    (*static_cast<std::shared_ptr<std::atomic<int>> *>(data))->fetch_add(1);
    return GST_PAD_PROBE_OK;
}

void sharedCounterFree(gpointer data)
{
    delete static_cast<std::shared_ptr<std::atomic<int>> *>(data);
}

GstPadProbeReturn countPacket(GstPad *, GstPadProbeInfo *, gpointer counter)
{
    static_cast<std::atomic<int> *>(counter)->fetch_add(1);
    return GST_PAD_PROBE_OK;
}

GstPadProbeReturn countDecoded(GstPad *, GstPadProbeInfo *, gpointer counter)
{
    static_cast<std::atomic<quint64> *>(counter)->fetch_add(1);
    return GST_PAD_PROBE_OK;
}

GstPadProbeReturn recordPeak(GstPad *pad, GstPadProbeInfo *info,
                             gpointer peakMilli)
{
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buffer)
        return GST_PAD_PROBE_OK;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    const gchar *format = nullptr;
    if (caps && gst_caps_get_size(caps) > 0)
        format = gst_structure_get_string(gst_caps_get_structure(caps, 0),
                                          "format");
    const bool s16 = g_strcmp0(format, "S16LE") == 0;
    const bool f32 = g_strcmp0(format, "F32LE") == 0;
    if (caps)
        gst_caps_unref(caps);
    if (!s16 && !f32)
        return GST_PAD_PROBE_OK;
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
        return GST_PAD_PROBE_OK;
    double peak = 0;
    if (s16) {
        const auto *samples = reinterpret_cast<const qint16 *>(map.data);
        for (gsize i = 0; i < map.size / 2; ++i)
            peak = qMax(peak, qAbs(double(samples[i])) / 32768.0);
    } else {
        const auto *samples = reinterpret_cast<const float *>(map.data);
        for (gsize i = 0; i < map.size / 4; ++i)
            peak = qMax(peak, qAbs(double(samples[i])));
    }
    gst_buffer_unmap(buffer, &map);
    auto *target = static_cast<std::atomic<int> *>(peakMilli);
    const int milli = int(qMin(peak, 1.0) * 1000.0);
    int seen = target->load();
    while (milli > seen && !target->compare_exchange_weak(seen, milli)) {
    }
    return GST_PAD_PROBE_OK;
}

bool applyBinding(GstElement *bin, const char *name,
                  const lightning::calls::DeviceBinding &binding)
{
    if (binding.isEmpty())
        return true;
    GstElement *element = gst_bin_get_by_name(GST_BIN(bin), name);
    if (!element)
        return false;
    const QByteArray property = binding.property.toUtf8();
    const QByteArray value = binding.value.toUtf8();
    GParamSpec *spec = g_object_class_find_property(
        G_OBJECT_GET_CLASS(element), property.constData());
    bool set = false;
    if (spec && (spec->flags & G_PARAM_WRITABLE)
        && !(spec->flags & G_PARAM_CONSTRUCT_ONLY)) {
        if (spec->value_type == G_TYPE_STRING) {
            g_object_set(element, property.constData(), value.constData(),
                         nullptr);
            set = true;
        } else {
            GValue typed = G_VALUE_INIT;
            g_value_init(&typed, spec->value_type);
            set = gst_value_deserialize(&typed, value.constData())
                && !g_param_value_validate(spec, &typed);
            if (set)
                g_object_set_property(G_OBJECT(element), property.constData(),
                                      &typed);
            g_value_unset(&typed);
        }
    }
    if (set) {
        qCInfo(lcCallMedia) << "audio device bound element=" << name
                            << "property=" << binding.property
                            << "matched-by=" << binding.reason;
    } else {
        qCWarning(lcCallMedia) << "audio element" << name << "did not accept"
                               << binding.property
                               << "- using its default device";
    }
    gst_object_unref(element);
    return set;
}

GstElement *buildReplacementSink(const QByteArray &description,
                                 const lightning::calls::DeviceBinding &binding)
{
    GError *error = nullptr;
    GstElement *next = gst_parse_bin_from_description(description.constData(),
                                                      TRUE, &error);
    if (error || !next) {
        if (error)
            g_error_free(error);
        if (next)
            gst_object_unref(gst_object_ref_sink(next));
        return nullptr;
    }
    next = GST_ELEMENT(gst_object_ref_sink(next));
    g_object_set(next, "async-handling", TRUE, nullptr);
    applyBinding(next, "outsink", binding);
    return next;
}

struct StatsTotals {
    quint64 inboundAudio = 0;
    quint64 inboundAudioBytes = 0;
    qint64 inboundLost = 0;
    quint64 outboundAudio = 0;
    quint64 inboundOther = 0;
    bool inboundAudioObserved = false;
    bool outboundAudioObserved = false;
};

gboolean addStat(GQuark, const GValue *value, gpointer data)
{
    auto *totals = static_cast<StatsTotals *>(data);
    if (!GST_VALUE_HOLDS_STRUCTURE(value))
        return TRUE;
    const GstStructure *s = gst_value_get_structure(value);
    GstWebRTCStatsType type = GST_WEBRTC_STATS_CODEC;
    if (!s
        || !gst_structure_get(s, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type,
                              nullptr))
        return TRUE;
    const gchar *kind = gst_structure_has_field(s, "kind")
        ? gst_structure_get_string(s, "kind")
        : nullptr;
    const bool video = g_strcmp0(kind, "video") == 0;
    guint64 packets = 0;
    if (type == GST_WEBRTC_STATS_INBOUND_RTP) {
        const bool hasPackets =
            gst_structure_has_field(s, "packets-received")
            && gst_structure_get_uint64(s, "packets-received", &packets);
        if (video) {
            totals->inboundOther += packets;
            return TRUE;
        }
        if (hasPackets) {
            totals->inboundAudio += packets;
            totals->inboundAudioObserved = true;
        }
        guint64 bytes = 0;
        if (gst_structure_has_field(s, "bytes-received")
            && gst_structure_get_uint64(s, "bytes-received", &bytes))
            totals->inboundAudioBytes += bytes;
        gint64 lost = 0;
        if (gst_structure_has_field(s, "packets-lost")
            && gst_structure_get_int64(s, "packets-lost", &lost))
            totals->inboundLost += lost;
    } else if (type == GST_WEBRTC_STATS_OUTBOUND_RTP && !video) {
        if (gst_structure_has_field(s, "packets-sent")
            && gst_structure_get_uint64(s, "packets-sent", &packets)) {
            totals->outboundAudio += packets;
            totals->outboundAudioObserved = true;
        }
    }
    return TRUE;
}

struct BusCtx {
    GstCallMediaBackend *backend = nullptr;
    quintptr pipelineToken = 0;
    quint64 sessionSerial = 0;
};

void busCtxFree(gpointer data)
{
    delete static_cast<BusCtx *>(data);
}

GstBusSyncReply busSyncHandler(GstBus *bus, GstMessage *message,
                               gpointer userData)
{
    Q_UNUSED(bus);
    auto *ctx = static_cast<BusCtx *>(userData);
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_STREAM_STATUS) {
        GstStreamStatusType status;
        GstElement *owner = nullptr;
        gst_message_parse_stream_status(message, &status, &owner);
        if (status == GST_STREAM_STATUS_TYPE_ENTER)
            lightning::CallAllocatorHold::noteStreamingThread();
    }
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        // Error details can embed device or address strings: category only.
        // The front identity is captured here, on the streaming thread, so a
        // retired capture's late error is dropped instead of stopping its
        // replacement.
        GstObject *source = GST_MESSAGE_SRC(message);
        const bool received = insideBinNamed(source, {"camrecv"});
        const quintptr frontToken = cameraFrontTokenOf(source);
        const bool camera = received || frontToken != 0
            || insideBinNamed(source, {"camchain"});
        const QString category =
            received ? QStringLiteral("video_receive")
                     : camera ? QStringLiteral("camera_failed")
                              : QStringLiteral("media_pipeline");
        GstCallMediaBackend *backend = ctx->backend;
        const quintptr token = ctx->pipelineToken;
        const quint64 sessionSerial = ctx->sessionSerial;
        if (camera) {
            marshal(backend, [backend, token, sessionSerial, frontToken,
                              category] {
                backend->handleCameraLost(token, sessionSerial, frontToken,
                                          category);
            });
        } else {
            marshal(backend, [backend, token, sessionSerial, category] {
                backend->handleFailure(token, sessionSerial, category);
            });
        }
    }
    gst_message_unref(message);
    return GST_BUS_DROP;
}

}

bool GstCallMediaBackend::runtimeAvailable(QString *whyNot)
{
    const bool initOk = lightning::gst::ensureInitialised(whyNot);
    if (!initOk) {
        if (whyNot)
            *whyNot = QStringLiteral("gstreamer_init_failed");
        return false;
    }
    static const char *const kRequired[] = {
        "webrtcbin",    "nicesrc",      "nicesink",     "dtlssrtpenc",
        "dtlssrtpdec",  "opusenc",      "opusdec",      "rtpopuspay",
        "rtpopusdepay", "audioconvert", "audioresample", "audiotestsrc",
        "fakesink",     "autoaudiosrc", "autoaudiosink", "queue",
        "valve",        "volume",
        "capsfilter",
        // Created by webrtcbin and dtlssrtpenc themselves, so nothing above
        // names them: the RTP session and bundling (rtpmanager) and SRTP
        // (needs libsrtp2). A snap without libsrtp2 passed every other entry
        // and carried no media (2026-09-29).
        "rtpbin",       "rtpfunnel",    "srtpenc",      "srtpdec",
    };
    for (const char *name : kRequired) {
        GstElementFactory *factory = gst_element_factory_find(name);
        if (!factory) {
            if (whyNot)
                *whyNot = QStringLiteral("missing_element_")
                    + QString::fromLatin1(name);
            return false;
        }
        gst_object_unref(factory);
    }
    return true;
}

bool GstCallMediaBackend::videoRuntimeAvailable()
{
    if (!lightning::gst::ensureInitialised(nullptr))
        return false;
    static const char *const kRequired[] = {
        "vp8enc",       "vp8dec",     "rtpvp8pay", "rtpvp8depay",
        "videoconvert", "appsink",    "tee",
    };
    for (const char *name : kRequired) {
        GstElementFactory *factory = gst_element_factory_find(name);
        if (!factory)
            return false;
        gst_object_unref(factory);
    }
    return true;
}

bool GstCallMediaBackend::supportsVideo() const
{
    static const bool available = videoRuntimeAvailable();
    return available;
}

QString GstCallMediaBackend::sdpSectionShape(const QString &sdp)
{
    GstSDPMessage *message = nullptr;
    if (gst_sdp_message_new_from_text(sdp.toUtf8().constData(), &message)
        != GST_SDP_OK) {
        if (message)
            gst_sdp_message_free(message);
        return QStringLiteral("unparsable");
    }
    QStringList sections;
    const guint count = qMin<guint>(gst_sdp_message_medias_len(message), 16);
    for (guint i = 0; i < count; ++i)
        sections.append(sectionShape(gst_sdp_message_get_media(message, i)));
    gst_sdp_message_free(message);
    return sections.isEmpty() ? QStringLiteral("none")
                              : sections.join(QLatin1Char(' '));
}

int GstCallMediaBackend::offerPromiseErrorReplyContextRefsForTest()
{
    if (!lightning::gst::ensureInitialised())
        return -1;
    GstElement *webrtc = gst_element_factory_make("webrtcbin", nullptr);
    if (!webrtc)
        return -1;
    GstPromise *promise = gst_promise_new_with_change_func(
        onOfferCreated,
        promiseCtxNew(nullptr, webrtc,
                      QStringLiteral("promise-ctx-lifetime-probe")),
        promiseCtxFree);
    GError *error = g_error_new(g_quark_from_static_string("lightning-test"),
                                0, "no description");
    gst_promise_reply(promise,
                      gst_structure_new("application/x-gst-promise-error",
                                        "error", G_TYPE_ERROR, error,
                                        nullptr));
    g_clear_error(&error);
    const int refs = static_cast<int>(GST_OBJECT_REFCOUNT_VALUE(webrtc));
    gst_object_unref(webrtc);
    return refs;
}

GstCallMediaBackend::GstCallMediaBackend(QObject *parent)
    : CallMediaBackend(parent)
{
    m_videoRouter = std::make_shared<SfuVideoRouter>();
    QMutexLocker lock(&g_aliveMutex);
    g_aliveBackends.insert(this);
}

GstCallMediaBackend::~GstCallMediaBackend()
{
    {
        QMutexLocker lock(&g_aliveMutex);
        g_aliveBackends.remove(this);
    }
    if (m_sessionActive)
        destroySessionLocked();
    m_retirer.drain(lightning::webrtc::Retirer::kQuitBudgetMs);
}

void GstCallMediaBackend::prepareCall(const QString &callId, bool video,
                                      bool cameraOn)
{
    m_preparedCallId = callId;
    m_preparedVideo = video;
    m_preparedCamera = cameraOn;
}

bool GstCallMediaBackend::startSession(const QString &callId, bool offerer,
                                       int opusPayloadType, int vp8PayloadType)
{
    if (m_sessionActive) {
        qCWarning(lcCallMedia) << "session already active; refusing new call";
        return false;
    }
    const AudioDevicePlan plan = resolveDevices();
    {
        QMutexLocker lock(&m_planMutex);
        m_plan = plan;
    }
    const int payload = qBound(96, opusPayloadType, 127);
    const quint32 ssrc = QRandomGenerator::global()->bounded(1u, 0xFFFFFFFFu);
    const QString description = QStringLiteral(
        "webrtcbin name=wb bundle-policy=max-bundle latency=100 "
        // valve name=micvalve: drop=true stops buffers before the encoder, so
        // nothing is published while muted (lowering volume would still send).
        "valve name=micvalve drop=false "
        "! audio/x-raw,format=S16LE,layout=interleaved,rate=48000,channels=1 "
        "! opusenc "
        "! rtpopuspay name=micpay pt=%1 ssrc=%2 mtu=%3 "
        "! application/x-rtp,media=audio,encoding-name=OPUS,payload=%1,"
        "ssrc=(uint)%2 "
        "! wb. ").arg(payload).arg(ssrc).arg(lightning::rtp::kRtpPayloadMtu);
    GError *error = nullptr;
    GstElement *pipeline =
        gst_parse_launch(description.toUtf8().constData(), &error);
    if (error) {
        qCWarning(lcCallMedia) << "pipeline construction failed";
        g_error_free(error);
        if (pipeline)
            gst_object_unref(pipeline);
        return false;
    }
    GstElement *webrtc = gst_bin_get_by_name(GST_BIN(pipeline), "wb");
    if (!webrtc) {
        gst_object_unref(pipeline);
        return false;
    }
    if (GstClock *clock = gst_system_clock_obtain()) {
        gst_pipeline_use_clock(GST_PIPELINE(pipeline), clock);
        gst_object_unref(clock);
    }
    GstElement *front = buildMicrophoneFront(plan);
    if (!front && plan.microphoneBinding.requireIdentity) {
        AudioDevicePlan waiting = plan;
        waiting.microphoneBinding.refused = true;
        front = buildMicrophoneFront(waiting);
    } else if (!front && !plan.microphoneFront.isEmpty()) {
        qCWarning(lcCallMedia)
            << "the chosen microphone's capture could not be built; using "
               "the system default";
        front = buildMicrophoneFront(AudioDevicePlan{});
    }
    GstElement *valveForFront =
        gst_bin_get_by_name(GST_BIN(pipeline), "micvalve");
    bool frontLinked = false;
    if (front && valveForFront && gst_bin_add(GST_BIN(pipeline), front)) {
        frontLinked = gst_element_link(front, valveForFront);
    } else if (front) {
        gst_object_unref(front);
        front = nullptr;
    }
    if (valveForFront)
        gst_object_unref(valveForFront);
    if (!frontLinked) {
        qCWarning(lcCallMedia) << "pipeline construction failed (capture)";
        gst_object_unref(webrtc);
        gst_object_unref(pipeline);
        return false;
    }

    m_session = Session();
    m_receivedAudioPackets.store(0);
    m_drainedPads.store(0);
    m_session.callId = callId;
    m_session.pipeline = pipeline;
    m_session.webrtc = webrtc;
    m_session.offerer = offerer;
    m_session.micFront = front;
    m_session.streamId = QUuid::createUuid().toString(QUuid::Id128);
    m_session.serial = ++m_sessionSerial;
    m_receivedVideoPackets.store(0);
    m_decodedVideoFrames.store(0);
    m_sentVideoFrames->store(0);
    m_videoReceiveDead.store(false);
    m_remoteVideoReceiving = false;
    m_lastRemoteFrameMs.store(0);
    m_remoteVideoPads.store(0);
    m_lastNewestPadFrameMs.store(0);
    setPadStreamId(webrtc, "sink_0", m_session.streamId);
    if (GstPad *audioPad = gst_element_get_static_pad(webrtc, "sink_0")) {
        statePadCaps(audioPad,
                     QStringLiteral("application/x-rtp,media=audio,"
                                    "encoding-name=OPUS,clock-rate=(int)48000,"
                                    "encoding-params=(string)2,payload=(int)%1")
                         .arg(payload));
        gst_object_unref(audioPad);
    }
    if (GstElement *valve = gst_bin_get_by_name(GST_BIN(pipeline),
                                                "micvalve")) {
        m_session.micValve = valve;
        gst_object_unref(valve);
    }
    {
        GstElement *micsrc = gst_bin_get_by_name(GST_BIN(pipeline), "micsrc");
        GstElement *micpay = gst_bin_get_by_name(GST_BIN(pipeline), "micpay");
        GstPad *captured =
            micsrc ? gst_element_get_static_pad(micsrc, "src") : nullptr;
        GstPad *rtp = micpay ? gst_element_get_static_pad(micpay, "src") : nullptr;
        if (captured && rtp) {
            auto hold = std::make_shared<lightning::calls::CaptureClockHold>();
            hold->report = [](quint64 count, qint64 leadMs) {
                qCWarning(lcCallMedia)
                    << "microphone timestamps ran" << leadMs
                    << "ms ahead of the pipeline clock; its packets are "
                       "released on time (packets held so far:"
                    << count << ")";
            };
            lightning::calls::holdCaptureToClock(captured, rtp, hold);
            m_session.clockHold = hold;
        }
        if (captured)
            gst_object_unref(captured);
        if (rtp)
            gst_object_unref(rtp);
        if (micsrc)
            gst_object_unref(micsrc);
        if (micpay)
            gst_object_unref(micpay);
    }
    m_sessionActive = true;
    m_callAllocator.engage();
    lightning::webrtc::installGate(webrtc);
    if (GstElement *rtpbin = gst_bin_get_by_name(GST_BIN(webrtc), "rtpbin")) {
        auto *ctx =
            new SsrcLivenessCtx{this, reinterpret_cast<quintptr>(webrtc)};
        g_signal_connect_data(rtpbin, "on-ssrc-active",
                              G_CALLBACK(onRtpSsrcActive), ctx,
                              freeSsrcLivenessCtx, G_CONNECT_DEFAULT);
        gst_object_unref(rtpbin);
    }

    applyIceConfigLocked();

    m_offerWanted.store(offerer);
    g_signal_connect(webrtc, "on-negotiation-needed",
                     G_CALLBACK(onNegotiationNeeded), this);
    g_signal_connect(webrtc, "on-ice-candidate",
                     G_CALLBACK(onIceCandidateGst), this);
    g_signal_connect(webrtc, "notify::ice-gathering-state",
                     G_CALLBACK(onIceGatheringNotify), this);
    g_signal_connect(webrtc, "notify::connection-state",
                     G_CALLBACK(onConnectionNotify), this);
    g_signal_connect(webrtc, "pad-added", G_CALLBACK(onPadAdded), this);

    GstBus *bus = gst_element_get_bus(pipeline);
    auto *busCtx = new BusCtx;
    busCtx->backend = this;
    busCtx->pipelineToken = reinterpret_cast<quintptr>(pipeline);
    busCtx->sessionSerial = m_session.serial;
    gst_bus_set_sync_handler(bus, busSyncHandler, busCtx, busCtxFree);
    gst_object_unref(bus);

    const bool prepared = m_preparedCallId == callId;
    if (vp8PayloadType > 0 && supportsVideo()
        && !addVideoChainLocked(vp8PayloadType)) {
        qCWarning(lcCallMedia) << "the video chain did not build; this call "
                                  "carries audio only";
    }
    m_session.cameraWanted = prepared && m_preparedCamera;
    m_acceptVideo.store(m_session.camInput != nullptr);
    if (m_session.cameraWanted && !m_session.camInput) {
        m_session.cameraWanted = false;
        QMetaObject::invokeMethod(
            this,
            [this, callId] {
                Q_EMIT cameraFailed(callId, QStringLiteral("camera_unavailable"));
            },
            Qt::QueuedConnection);
    }
    m_preparedCallId.clear();

    gst_element_set_locked_state(front, TRUE);
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING)
        == GST_STATE_CHANGE_FAILURE) {
        qCWarning(lcCallMedia) << "pipeline refused to start";
        destroySessionLocked();
        return false;
    }
    startMicrophoneFrontAsync(front, !plan.microphoneFront.isEmpty());
    if (m_session.camInput && m_session.cameraWanted)
        startCameraLocked();
    if (offerer)
        onNegotiationNeeded(webrtc, this);
    if (!m_negotiationTimer) {
        m_negotiationTimer = new QTimer(this);
        m_negotiationTimer->setSingleShot(true);
        connect(m_negotiationTimer, &QTimer::timeout, this,
                &GstCallMediaBackend::onNegotiationTimeout);
        m_offerDelayTimer = new QTimer(this);
        m_offerDelayTimer->setSingleShot(true);
        connect(m_offerDelayTimer, &QTimer::timeout, this, [this] {
            if (m_sessionActive && m_session.offerDelayed)
                sendOfferLocked();
        });
    }
    qCInfo(lcCallMedia) << "media session started offerer=" << offerer
                        << "video=" << (m_session.camInput != nullptr)
                        << "testTone=" << m_testTone
                        << "chosenMicrophone=" << !plan.microphoneFront.isEmpty()
                        << "chosenSpeaker=" << !plan.speakerSink.isEmpty();
    m_decodedBuffers.store(0);
    if (!m_statsTimer) {
        m_statsTimer = new QTimer(this);
        m_statsTimer->setInterval(5000);
        connect(m_statsTimer, &QTimer::timeout, this,
                &GstCallMediaBackend::requestStats);
    }
    m_statsTimer->start();
    return true;
}

void GstCallMediaBackend::destroySessionLocked()
{
    if (!m_sessionActive)
        return;
    if (m_session.webrtc)
        g_signal_handlers_disconnect_by_data(m_session.webrtc, this);
    if (m_session.pipeline) {
        GstBus *bus = gst_element_get_bus(m_session.pipeline);
        if (bus) {
            gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
            gst_object_unref(bus);
        }
    }
    if (m_statsTimer)
        m_statsTimer->stop();
    if (m_negotiationTimer) {
        m_negotiationTimer->stop();
        m_offerDelayTimer->stop();
    }
    detachStartingFront();
    stopCameraLocked();
    if (m_cameraReleaseTimer)
        m_cameraReleaseTimer->stop();
    if (GstElement *front = m_session.micFront; front && m_session.pipeline) {
        if (GstPad *out = gst_element_get_static_pad(front, "src")) {
            gst_pad_add_probe(out, GST_PAD_PROBE_TYPE_DATA_DOWNSTREAM,
                              dropAllProbe, nullptr, nullptr);
            gst_object_unref(out);
        }
        stopRemovedFrontAsync(GST_BIN(m_session.pipeline), front);
        m_session.micFront = nullptr;
    }
    // Never a plain set_state(NULL) (GitHub #3): the pipeline stops here, its
    // webrtcbin once ICE gathering has ended. Takes both references.
    m_retirer.retire(m_session.pipeline, m_session.webrtc);
    m_session = Session();
    m_wakeProbeId.store(0, std::memory_order_relaxed);
    m_wakeProbeAnswered.store(false, std::memory_order_relaxed);
    m_sessionActive = false;
    m_callAllocator.release();
    m_outputMuted.store(false);
    m_acceptVideo.store(false);
    m_offerWanted.store(false);
    m_remoteVideoReceiving = false;
    qCInfo(lcCallMedia) << "media session destroyed";
}

void GstCallMediaBackend::applyIceConfigLocked()
{
    if (!m_session.webrtc)
        return;
    bool stunApplied = false;
    const QByteArray user =
        QUrl::toPercentEncoding(m_iceUsername);
    const QByteArray password =
        QUrl::toPercentEncoding(m_icePassword);
    // Homeserver-supplied but still remote input assembled into a
    // credential-bearing URI: refuse '@', '/', '\\', whitespace and control
    // characters.
    const auto saneServerUri = [](const QString &uri) {
        if (uri.size() > 512)
            return false;
        for (const QChar ch : uri) {
            if (ch.unicode() < 0x21 || ch == QLatin1Char('@')
                || ch == QLatin1Char('/') || ch == QLatin1Char('\\'))
                return false;
        }
        return true;
    };
    for (const QString &uri : m_iceUris) {
        if (!saneServerUri(uri))
            continue;
        if (uri.startsWith(QLatin1String("stun:"))) {
            if (stunApplied)
                continue;
            const QString value =
                QStringLiteral("stun://") + uri.mid(5);
            g_object_set(m_session.webrtc, "stun-server",
                         value.toUtf8().constData(), nullptr);
            stunApplied = true;
        } else if (uri.startsWith(QLatin1String("turn:"))
                   || uri.startsWith(QLatin1String("turns:"))) {
            const bool secure = uri.startsWith(QLatin1String("turns:"));
            const QString rest = uri.mid(secure ? 6 : 5);
            const QString value = (secure ? QStringLiteral("turns://")
                                          : QStringLiteral("turn://"))
                + QString::fromUtf8(user) + QLatin1Char(':')
                + QString::fromUtf8(password) + QLatin1Char('@') + rest;
            gboolean added = FALSE;
            g_signal_emit_by_name(m_session.webrtc, "add-turn-server",
                                  value.toUtf8().constData(), &added);
        }
    }
}

void GstCallMediaBackend::setIceServers(const QStringList &uris,
                                        const QString &username,
                                        const QString &password)
{
    m_iceUris = uris;
    m_iceUsername = username;
    m_icePassword = password;
}

void GstCallMediaBackend::createOffer(const QString &callId)
{
    const bool video = m_preparedCallId == callId && m_preparedVideo;
    if (!startSession(callId,true, kDefaultOpusPayloadType,
                      video ? kDefaultVp8PayloadType : -1))
        Q_EMIT failed(callId, QStringLiteral("media_init"));
}

void GstCallMediaBackend::createAnswer(const QString &callId,
                                       const QString &remoteOfferSdp)
{
    if (!startSession(callId,false,
                      opusPayloadTypeFromSdp(remoteOfferSdp),
                      vp8PayloadTypeFromSdp(remoteOfferSdp))) {
        Q_EMIT failed(callId, QStringLiteral("media_init"));
        return;
    }
    GstSDPMessage *message = nullptr;
    if (gst_sdp_message_new_from_text(remoteOfferSdp.toUtf8().constData(),
                                      &message)
            != GST_SDP_OK
        || gst_sdp_message_medias_len(message) == 0) {
        if (message)
            gst_sdp_message_free(message);
        destroySessionLocked();
        Q_EMIT failed(callId, QStringLiteral("bad_remote_offer"));
        return;
    }
    qCInfo(lcCallMedia) << "remote offer sections="
                        << sdpSectionShape(remoteOfferSdp);
    GstWebRTCSessionDescription *offer = gst_webrtc_session_description_new(
        GST_WEBRTC_SDP_TYPE_OFFER, message);
    GstPromise *promise = gst_promise_new_with_change_func(
        onRemoteOfferSet, promiseCtxNew(this, m_session.webrtc, callId),
        promiseCtxFree);
    g_signal_emit_by_name(m_session.webrtc, "set-remote-description", offer,
                          promise);
    gst_webrtc_session_description_free(offer);
}

void GstCallMediaBackend::setRemoteAnswer(const QString &callId,
                                          const QString &remoteAnswerSdp)
{
    if (!m_sessionActive || m_session.callId != callId || !m_session.webrtc)
        return;
    GstSDPMessage *message = nullptr;
    if (gst_sdp_message_new_from_text(remoteAnswerSdp.toUtf8().constData(),
                                      &message)
            != GST_SDP_OK
        || gst_sdp_message_medias_len(message) == 0) {
        if (message)
            gst_sdp_message_free(message);
        Q_EMIT failed(callId, QStringLiteral("bad_remote_answer"));
        return;
    }
    GstWebRTCSessionDescription *answer = gst_webrtc_session_description_new(
        GST_WEBRTC_SDP_TYPE_ANSWER, message);
    GstPromise *promise = gst_promise_new_with_change_func(
        onRemoteAnswerSet, promiseCtxNew(this, m_session.webrtc, callId),
        promiseCtxFree);
    g_signal_emit_by_name(m_session.webrtc, "set-remote-description", answer,
                          promise);
    gst_webrtc_session_description_free(answer);
}

void GstCallMediaBackend::statePadCaps(GstPad *sink, const QString &caps)
{
    GstWebRTCRTPTransceiver *transceiver = nullptr;
    g_object_get(sink, "transceiver", &transceiver, nullptr);
    GstCaps *rtp = gst_caps_from_string(caps.toUtf8().constData());
    if (transceiver && rtp) {
        g_object_set(transceiver, "codec-preferences", rtp, "direction",
                     GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDRECV, nullptr);
    }
    if (rtp)
        gst_caps_unref(rtp);
    if (transceiver)
        gst_object_unref(transceiver);
}

void GstCallMediaBackend::setPadStreamId(GstElement *webrtc, const char *pad,
                                         const QString &streamId)
{
    GstPad *sink = gst_element_get_static_pad(webrtc, pad);
    if (!sink)
        return;
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "msid"))
        g_object_set(sink, "msid", streamId.toUtf8().constData(), nullptr);
    else
        m_session.streamId.clear();
    gst_object_unref(sink);
}

bool GstCallMediaBackend::addVideoChainLocked(int payloadType)
{
    if (m_session.camInput)
        return true;
    if (!m_session.pipeline || !m_session.webrtc)
        return false;
    const quint32 ssrc = QRandomGenerator::global()->bounded(1u, 0xFFFFFFFFu);
    const QString description = QStringLiteral(
        "queue name=caminput max-size-buffers=0 max-size-bytes=0 "
        "max-size-time=100000000 leaky=downstream "
        "! videoconvert ! video/x-raw,format=I420 "
        "! vp8enc deadline=1 lag-in-frames=0 threads=4 cpu-used=2 "
        "static-threshold=0 keyframe-max-dist=30 end-usage=cbr "
        "target-bitrate=1700000 "
        "! rtpvp8pay name=vidpay pt=%1 ssrc=%2 mtu=%3 picture-id-mode=15-bit "
        "! capsfilter caps=\"application/x-rtp,media=video,encoding-name=VP8,"
        "clock-rate=(int)90000,payload=(int)%1,ssrc=(uint)%2,"
        "rtcp-fb-nack-pli=(boolean)true,rtcp-fb-ccm-fir=(boolean)true,"
        "rtcp-fb-nack=(boolean)true\"")
                                    .arg(payloadType)
                                    .arg(ssrc)
                                    .arg(lightning::rtp::kRtpPayloadMtu);
    GError *error = nullptr;
    GstElement *bin = gst_parse_bin_from_description(
        description.toUtf8().constData(), TRUE, &error);
    if (error) {
        g_error_free(error);
        if (bin)
            gst_object_unref(bin);
        return false;
    }
    gst_element_set_name(bin, "camchain");
    if (!gst_bin_add(GST_BIN(m_session.pipeline), bin))
        return false;
    GstPad *sink = gst_element_request_pad_simple(m_session.webrtc, "sink_%u");
    GstPad *out = gst_element_get_static_pad(bin, "src");
    bool linked = sink && out && gst_pad_link(out, sink) == GST_PAD_LINK_OK;
    if (sink && linked && !m_session.streamId.isEmpty()
        && g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "msid")) {
        g_object_set(sink, "msid", m_session.streamId.toUtf8().constData(),
                     nullptr);
    }
    if (sink && linked) {
        statePadCaps(sink,
                     QStringLiteral("application/x-rtp,media=video,"
                                    "encoding-name=VP8,clock-rate=(int)90000,"
                                    "payload=(int)%1,"
                                    "rtcp-fb-nack-pli=(boolean)true,"
                                    "rtcp-fb-ccm-fir=(boolean)true,"
                                    "rtcp-fb-nack=(boolean)true")
                         .arg(payloadType));
    }
    if (out)
        gst_object_unref(out);
    if (sink)
        gst_object_unref(sink);
    if (!linked) {
        gst_element_set_state(bin, GST_STATE_NULL);
        gst_bin_remove(GST_BIN(m_session.pipeline), bin);
        return false;
    }
    gst_element_sync_state_with_parent(bin);
    m_session.camInput = bin;
    return true;
}

GstElement *GstCallMediaBackend::buildCameraFront(CameraPlan plan)
{
    QString front = plan.front;
    if (front.isEmpty() && m_testTone) {
        front = QStringLiteral("videotestsrc is-live=true pattern=ball "
                               "name=capsrc "
                               "! video/x-raw,width=320,height=180,"
                               "framerate=(fraction)15/1");
    }
    if (front.isEmpty())
        return nullptr;
    if (plan.chooseEntry && !plan.probe.isEmpty()) {
        GError *error = nullptr;
        GstElement *probe = gst_parse_bin_from_description(
            plan.probe.toUtf8().constData(), FALSE, &error);
        if (error) {
            g_error_free(error);
            if (probe)
                gst_object_unref(probe);
            return nullptr;
        }
        probe = GST_ELEMENT(gst_object_ref_sink(probe));
        applyBinding(probe, "capsrc", plan.binding);
        front.replace(QStringLiteral("@ENTRY@"), plan.chooseEntry(probe));
        gst_element_set_state(probe, GST_STATE_NULL);
        gst_object_unref(probe);
    }
    front += QStringLiteral(
        " ! tee name=camt "
        "camt. ! queue max-size-buffers=2 leaky=downstream ! videoconvert "
        "! video/x-raw,format=RGBA ! appsink name=selfvidsink "
        "emit-signals=true sync=false async=false max-buffers=1 drop=true "
        "camt. ! queue max-size-buffers=2 leaky=downstream "
        "! identity name=camfrontout");
    GError *error = nullptr;
    GstElement *bin = gst_parse_bin_from_description(
        front.toUtf8().constData(), TRUE, &error);
    if (error) {
        qCWarning(lcCallMedia) << "camera description did not parse code="
                               << error->code;
        g_error_free(error);
        if (bin)
            gst_object_unref(bin);
        return nullptr;
    }
    if (!bin)
        return nullptr;
    static std::atomic<int> serial{0};
    const QByteArray name =
        QByteArray("camfront") + QByteArray::number(serial.fetch_add(1));
    gst_element_set_name(bin, name.constData());
    applyBinding(bin, "capsrc", plan.binding);
    if (GstElement *self = gst_bin_get_by_name(GST_BIN(bin), "selfvidsink")) {
        auto *ctx = new VideoSinkCtx{
            this, m_videoRouter, QString::fromLatin1(kSelfVideoKey), 0, false};
        g_signal_connect_data(self, "new-sample", G_CALLBACK(onVideoSample),
                              ctx, videoSinkCtxFree, GConnectFlags(0));
        gst_object_unref(self);
    }
    if (GstElement *out = gst_bin_get_by_name(GST_BIN(bin), "camfrontout")) {
        if (GstPad *pad = gst_element_get_static_pad(out, "src")) {
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, countSharedPacket,
                              new std::shared_ptr<std::atomic<int>>(
                                  m_sentVideoFrames),
                              sharedCounterFree);
            gst_object_unref(pad);
        }
        gst_object_unref(out);
    }
    return bin;
}

bool GstCallMediaBackend::startCameraLocked()
{
    if (m_session.camFront || !m_session.camInput || !m_session.pipeline)
        return m_session.camFront != nullptr;
    const auto fail = [this](const QString &category) {
        const quint64 serial = std::exchange(m_session.cameraSwitchSerial, 0);
        m_session.cameraPendingStartSerial = 0;
        m_session.cameraAppliedSerial = 0;
        m_session.cameraWanted = false;
        clearCameraFrameDeadlineLocked();
        closePortalFdLocked();
        if (serial != 0)
            Q_EMIT cameraSelectionFailed(m_session.callId, serial,
                                         cameraSwitchCategory(category));
        Q_EMIT cameraFailed(m_session.callId, finiteCameraCategory(category));
        return false;
    };
    if (m_session.cameraReleasingFront != 0)
        return fail(QStringLiteral("camera_busy"));
    const CameraPlan plan = m_resolveCamera
        ? m_resolveCamera(m_session.cameraPortalFd)
        : CameraPlan{};
    if (plan.needsPortal) {
        Q_EMIT cameraAccessNeeded(m_session.callId,
                                  m_session.cameraSwitchSerial);
        return true;
    }
    if (!plan.refusal.isEmpty())
        return fail(plan.refusal);
    GstElement *front = buildCameraFront(plan);
    if (!front)
        return fail(QStringLiteral("camera_failed"));
    if (!gst_bin_add(GST_BIN(m_session.pipeline), front)
        || !gst_element_link(front, m_session.camInput)) {
        if (GST_OBJECT_PARENT(front))
            gst_bin_remove(GST_BIN(m_session.pipeline), front);
        return fail(QStringLiteral("camera_failed"));
    }
    m_session.camFront = front;
    gst_element_set_locked_state(front, TRUE);
    if (GstElement *out = gst_bin_get_by_name(GST_BIN(front), "camfrontout")) {
        if (GstPad *outPad = gst_element_get_static_pad(out, "src")) {
            auto *ctx = new CameraFrame{
                this, reinterpret_cast<quintptr>(m_session.pipeline),
                m_session.serial, reinterpret_cast<quintptr>(front),
                m_session.cameraSwitchSerial};
            gst_pad_add_probe(outPad, GST_PAD_PROBE_TYPE_BUFFER,
                              cameraFirstFrame, ctx, cameraFrameFree);
            gst_object_unref(outPad);
        }
        gst_object_unref(out);
    }
    gst_element_call_async(
        front, cameraStartAsync,
        new CameraStart{this, reinterpret_cast<quintptr>(m_session.pipeline),
                        m_session.serial, m_session.cameraSwitchSerial},
        cameraStartFree);
    clearCameraFrameDeadlineLocked();
    if (m_session.cameraSwitchSerial != 0) {
        if (!m_cameraFrameTimer) {
            m_cameraFrameTimer = new QTimer(this);
            m_cameraFrameTimer->setSingleShot(true);
            connect(m_cameraFrameTimer, &QTimer::timeout, this,
                    &GstCallMediaBackend::onCameraFrameTimeout);
        }
        m_session.cameraFrameSerial = m_session.cameraSwitchSerial;
        m_session.cameraFrameFront = reinterpret_cast<quintptr>(front);
        m_cameraFrameTimer->start(m_cameraFrameTimeoutMs);
    }
    qCInfo(lcCallMedia) << "camera started";
    return true;
}

void GstCallMediaBackend::clearCameraFrameDeadlineLocked()
{
    m_session.cameraFrameSerial = 0;
    m_session.cameraFrameFront = 0;
    if (m_cameraFrameTimer)
        m_cameraFrameTimer->stop();
}

void GstCallMediaBackend::dropCameraOutputsLocked(GstElement *front)
{
    if (!front)
        return;
    if (GstPad *out = gst_element_get_static_pad(front, "src")) {
        gst_pad_add_probe(out, GST_PAD_PROBE_TYPE_DATA_DOWNSTREAM,
                          dropAllProbe, nullptr, nullptr);
        gst_object_unref(out);
    }
    if (GstElement *self = gst_bin_get_by_name(GST_BIN(front), "selfvidsink")) {
        if (GstPad *sink = gst_element_get_static_pad(self, "sink")) {
            gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, dropAllProbe,
                              nullptr, nullptr);
            gst_object_unref(sink);
        }
        gst_object_unref(self);
    }
}

void GstCallMediaBackend::retireCameraFrontLocked()
{
    m_session.cameraAppliedSerial = 0;
    clearCameraFrameDeadlineLocked();
    closePortalFdLocked();
    GstElement *front = std::exchange(m_session.camFront, nullptr);
    if (!front || !m_session.pipeline)
        return;
    dropCameraOutputsLocked(front);
    const quintptr frontToken = reinterpret_cast<quintptr>(front);
    m_session.cameraReleasingFront = frontToken;
    stopRemovedCameraFrontAsync(
        GST_BIN(m_session.pipeline), front, this,
        reinterpret_cast<quintptr>(m_session.pipeline), m_session.serial,
        frontToken);
    if (!m_cameraReleaseTimer) {
        m_cameraReleaseTimer = new QTimer(this);
        m_cameraReleaseTimer->setSingleShot(true);
        connect(m_cameraReleaseTimer, &QTimer::timeout, this,
                &GstCallMediaBackend::onCameraReleaseTimeout);
    }
    m_cameraReleaseTimer->start(m_cameraReleaseTimeoutMs);
    qCInfo(lcCallMedia) << "camera retiring";
}

void GstCallMediaBackend::stopCameraLocked()
{
    m_session.cameraPendingStartSerial = 0;
    retireCameraFrontLocked();
}

bool GstCallMediaBackend::canReplaceCamera(const QString &callId) const
{
    return m_sessionActive && m_session.callId == callId
        && m_session.cameraWanted && m_session.camInput && m_session.pipeline;
}

void GstCallMediaBackend::cameraSelectionChanged(const QString &callId,
                                                 quint64 serial)
{
    if (!m_sessionActive || m_session.callId != callId || serial == 0)
        return;
    // With the camera off, or no video chain yet, the resolver reads the new
    // choice when the camera is enabled; there is no renegotiation here.
    if (!m_session.cameraWanted || !m_session.camInput || !m_session.pipeline)
        return;
    m_session.cameraSwitchSerial = serial;
    m_session.cameraPendingStartSerial = serial;
    if (m_session.camFront) {
        retireCameraFrontLocked();
        return;
    }
    if (m_session.cameraReleasingFront != 0)
        return;
    m_session.cameraPendingStartSerial = 0;
    startCameraLocked();
}

bool GstCallMediaBackend::retryCameraSelection(const QString &callId,
                                               quint64 serial)
{
    if (!m_sessionActive || m_session.callId != callId || serial == 0
        || !m_session.camInput || !m_session.pipeline)
        return false;
    m_session.cameraWanted = true;
    m_session.cameraSwitchSerial = serial;
    stopCameraLocked();
    return startCameraLocked();
}

void GstCallMediaBackend::closePortalFdLocked()
{
#ifdef Q_OS_LINUX
    if (m_session.cameraPortalFd >= 0)
        ::close(m_session.cameraPortalFd);
#endif
    m_session.cameraPortalFd = -1;
}

void GstCallMediaBackend::providePortalCamera(const QString &callId,
                                              quint64 serial, int fd,
                                              const QString &category)
{
    const bool live = m_sessionActive && m_session.callId == callId
        && m_session.cameraWanted && serial == m_session.cameraSwitchSerial;
    if (!live) {
#ifdef Q_OS_LINUX
        if (fd >= 0)
            ::close(fd);
#endif
        return;
    }
    if (fd < 0) {
        const quint64 pending =
            std::exchange(m_session.cameraSwitchSerial, 0);
        m_session.cameraPendingStartSerial = 0;
        m_session.cameraAppliedSerial = 0;
        m_session.cameraWanted = false;
        clearCameraFrameDeadlineLocked();
        const QString why = category.isEmpty()
            ? QStringLiteral("camera_unavailable") : category;
        if (pending != 0)
            Q_EMIT cameraSelectionFailed(callId, pending,
                                         cameraSwitchCategory(why));
        Q_EMIT cameraFailed(callId, finiteCameraCategory(why));
        return;
    }
    closePortalFdLocked();
    m_session.cameraPortalFd = fd;
    startCameraLocked();
}

void GstCallMediaBackend::setCameraEnabled(const QString &callId, bool on)
{
    if (!m_sessionActive || m_session.callId != callId)
        return;
    m_session.cameraWanted = on;
    if (!on) {
        m_session.cameraSwitchSerial = 0;
        stopCameraLocked();
        return;
    }
    if (m_session.camInput) {
        startCameraLocked();
        if (m_session.videoUnconfirmed && !m_session.negotiating)
            requestOfferLocked();
        return;
    }
    if (!supportsVideo() || !m_session.remoteDescriptionSet
        || m_session.negotiating) {
        m_session.cameraWanted = false;
        Q_EMIT cameraFailed(callId, QStringLiteral("camera_unavailable"));
        return;
    }
    if (!addVideoChainLocked(kDefaultVp8PayloadType)) {
        m_session.cameraWanted = false;
        Q_EMIT cameraFailed(callId, QStringLiteral("camera_failed"));
        return;
    }
    m_acceptVideo.store(true);
    m_session.videoUnconfirmed = true;
    startCameraLocked();
    requestOfferLocked();
}

void GstCallMediaBackend::requestOfferLocked()
{
    m_session.negotiating = true;
    m_session.localOfferSet = false;
    m_negotiationTimer->start(m_negotiationTimeoutMs);
    // Two offers that cross cannot be undone: webrtcbin takes a rollback and
    // then aborts the process answering the next offer (measured, 1.28.6,
    // `_create_answer_task: (g_strcmp0 (mid, last_mid) == 0)`, and a peer
    // could trigger that at will). So the callee waits a moment before it
    // offers, and a caller's offer arriving meanwhile serves both.
    if (!m_session.offerer) {
        m_session.offerDelayed = true;
        m_offerDelayTimer->start(m_calleeOfferDelayMs);
        return;
    }
    sendOfferLocked();
}

void GstCallMediaBackend::sendOfferLocked()
{
    m_session.offerDelayed = false;
    m_offerWanted.store(true);
    onNegotiationNeeded(m_session.webrtc, this);
}

void GstCallMediaBackend::onNegotiationTimeout()
{
    if (!m_sessionActive || !m_session.negotiating)
        return;
    qCWarning(lcCallMedia) << "a renegotiation went unanswered";
    m_session.negotiating = false;
    m_session.offerDelayed = false;
    m_offerDelayTimer->stop();
    if (m_session.cameraWanted) {
        stopCameraLocked();
        m_session.cameraWanted = false;
        Q_EMIT cameraFailed(m_session.callId,
                            QStringLiteral("camera_unavailable"));
    }
}

void GstCallMediaBackend::applyNegotiation(const QString &callId,
                                           const QString &type,
                                           const QString &sdp)
{
    if (!m_sessionActive || m_session.callId != callId || !m_session.webrtc)
        return;
    const bool offer = type == QLatin1String("offer");
    if (!offer && type != QLatin1String("answer"))
        return;
    if (offer && m_session.offerDelayed && vp8PayloadTypeFromSdp(sdp) > 0) {
        m_offerDelayTimer->stop();
        m_negotiationTimer->stop();
        m_session.offerDelayed = false;
        m_session.negotiating = false;
        m_session.videoUnconfirmed = false;
    }
    if (offer && m_session.offerDelayed) {
        m_offerDelayTimer->start(m_calleeOfferDelayMs);
        applyRemoteOfferLocked(sdp);
        return;
    }
    if (offer && (m_session.negotiating || m_session.localOfferSet)) {
        qCInfo(lcCallMedia) << "an offer into our own open one was ignored";
        return;
    }
    if (!offer && !m_session.negotiating) {
        qCInfo(lcCallMedia) << "an unasked-for renegotiation answer was ignored";
        return;
    }
    if (offer) {
        applyRemoteOfferLocked(sdp);
        return;
    }
    GstSDPMessage *message = nullptr;
    if (gst_sdp_message_new_from_text(sdp.toUtf8().constData(), &message)
            != GST_SDP_OK
        || gst_sdp_message_medias_len(message) == 0) {
        if (message)
            gst_sdp_message_free(message);
        qCWarning(lcCallMedia) << "an unusable renegotiation was ignored";
        return;
    }
    qCInfo(lcCallMedia) << "renegotiation answered sections="
                        << sdpSectionShape(sdp);
    m_session.negotiating = false;
    m_session.localOfferSet = false;
    m_session.videoUnconfirmed = false;
    m_negotiationTimer->stop();
    GstWebRTCSessionDescription *description =
        gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_ANSWER,
                                           message);
    GstPromise *promise = gst_promise_new_with_change_func(
        onRemoteAnswerSet, promiseCtxNew(this, m_session.webrtc, callId),
        promiseCtxFree);
    g_signal_emit_by_name(m_session.webrtc, "set-remote-description",
                          description, promise);
    gst_webrtc_session_description_free(description);
}

void GstCallMediaBackend::applyRemoteOfferLocked(const QString &sdp)
{
    GstSDPMessage *message = nullptr;
    if (gst_sdp_message_new_from_text(sdp.toUtf8().constData(), &message)
            != GST_SDP_OK
        || gst_sdp_message_medias_len(message) == 0) {
        if (message)
            gst_sdp_message_free(message);
        qCWarning(lcCallMedia) << "an unusable renegotiation was ignored";
        return;
    }
    qCInfo(lcCallMedia) << "renegotiation offered sections="
                        << sdpSectionShape(sdp);
    const int payload = vp8PayloadTypeFromSdp(sdp);
    if (payload > 0 && supportsVideo() && addVideoChainLocked(payload))
        m_acceptVideo.store(true);
    GstWebRTCSessionDescription *description =
        gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_OFFER,
                                           message);
    GstPromise *promise = gst_promise_new_with_change_func(
        onRemoteOfferSet,
        promiseCtxNew(this, m_session.webrtc, m_session.callId),
        promiseCtxFree);
    g_signal_emit_by_name(m_session.webrtc, "set-remote-description",
                          description, promise);
    gst_webrtc_session_description_free(description);
}

void GstCallMediaBackend::failCameraForTest()
{
    handleCameraLost(reinterpret_cast<quintptr>(m_session.pipeline),
                     m_session.serial,
                     reinterpret_cast<quintptr>(m_session.camFront),
                     QStringLiteral("camera_failed"));
}

void GstCallMediaBackend::failVideoReceiveForTest()
{
    handleCameraLost(reinterpret_cast<quintptr>(m_session.pipeline),
                     m_session.serial, 0,
                     QStringLiteral("video_receive"));
}

void GstCallMediaBackend::postCameraFrontErrorForTest()
{
    if (!m_sessionActive || !m_session.camFront)
        return;
    GError *error = g_error_new_literal(GST_CORE_ERROR,
                                        GST_CORE_ERROR_FAILED,
                                        "camera front test error");
    GstMessage *message = gst_message_new_error(
        GST_OBJECT(m_session.camFront), error, "camera front test error");
    gst_element_post_message(m_session.camFront, message);
}

void GstCallMediaBackend::attachVideoSink(bool self, QObject *sink)
{
    auto *videoSink = qobject_cast<QVideoSink *>(sink);
    const QString key = QString::fromLatin1(self ? kSelfVideoKey
                                                 : kRemoteVideoKey);
    if (videoSink)
        m_videoRouter->attachSink(key, videoSink);
}

void GstCallMediaBackend::noteRemoteVideoFrame(quintptr token)
{
    m_decodedVideoFrames.fetch_add(1);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastRemoteFrameMs.exchange(now) != 0)
        return;
    GstCallMediaBackend *backend = this;
    marshal(backend, [backend, token] {
        if (!backend->tokenMatchesLiveSession(token)
            || backend->m_remoteVideoReceiving)
            return;
        backend->m_remoteVideoReceiving = true;
        Q_EMIT backend->remoteVideoChanged(backend->m_session.callId, true);
    });
}

bool GstCallMediaBackend::remoteFrameWanted(int padSerial)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (padSerial == m_remoteVideoPads.load()) {
        m_lastNewestPadFrameMs.store(now);
        return true;
    }
    return now - m_lastNewestPadFrameMs.load() > kNewestPadQuietMs;
}

void GstCallMediaBackend::noteCameraFrontStarted(quintptr token,
                                                 quint64 sessionSerial,
                                                 quintptr frontToken,
                                                 quint64 serial, bool ok)
{
    if (!tokenMatchesLiveSession(token) || sessionSerial != m_session.serial)
        return;
    if (frontToken == 0
        || frontToken != reinterpret_cast<quintptr>(m_session.camFront))
        return;
    if (serial == 0) {
        if (!ok)
            handleCameraLost(token, sessionSerial, frontToken,
                             QStringLiteral("camera_failed"));
        return;
    }
    if (serial != m_session.cameraSwitchSerial)
        return;
    if (!ok) {
        handleCameraLost(token, sessionSerial, frontToken,
                         QStringLiteral("camera_failed"));
        return;
    }
    // A completed state change is not yet media: Applied waits for the
    // current front's first buffer.
}

void GstCallMediaBackend::noteCameraFrontFrame(quintptr token,
                                               quint64 sessionSerial,
                                               quintptr frontToken,
                                               quint64 serial)
{
    if (!tokenMatchesLiveSession(token) || sessionSerial != m_session.serial)
        return;
    if (frontToken == 0
        || frontToken != reinterpret_cast<quintptr>(m_session.camFront))
        return;
    if (serial == 0 || serial != m_session.cameraSwitchSerial)
        return;
    clearCameraFrameDeadlineLocked();
    m_session.cameraSwitchSerial = 0;
    m_session.cameraPendingStartSerial = 0;
    m_session.cameraAppliedSerial = serial;
    Q_EMIT cameraSelectionApplied(m_session.callId, serial);
}

void GstCallMediaBackend::noteCameraFrontReleased(quintptr token,
                                                  quint64 sessionSerial,
                                                  quintptr frontToken)
{
    if (!tokenMatchesLiveSession(token) || sessionSerial != m_session.serial)
        return;
    if (frontToken == 0 || frontToken != m_session.cameraReleasingFront)
        return;
    m_session.cameraReleasingFront = 0;
    if (m_cameraReleaseTimer)
        m_cameraReleaseTimer->stop();
    const quint64 serial = m_session.cameraPendingStartSerial;
    if (serial == 0 || !m_session.cameraWanted
        || serial != m_session.cameraSwitchSerial)
        return;
    m_session.cameraPendingStartSerial = 0;
    startCameraLocked();
}

void GstCallMediaBackend::onCameraReleaseTimeout()
{
    if (!m_sessionActive || m_session.cameraReleasingFront == 0
        || m_session.cameraPendingStartSerial == 0)
        return;
    const quint64 serial = std::exchange(m_session.cameraPendingStartSerial, 0);
    m_session.cameraSwitchSerial = 0;
    m_session.cameraAppliedSerial = 0;
    m_session.cameraWanted = false;
    clearCameraFrameDeadlineLocked();
    qCWarning(lcCallMedia) << "camera release timed out";
    if (serial != 0)
        Q_EMIT cameraSelectionFailed(m_session.callId, serial,
                                     QStringLiteral("timeout"));
    Q_EMIT cameraFailed(m_session.callId, QStringLiteral("camera_timeout"));
}

void GstCallMediaBackend::onCameraFrameTimeout()
{
    if (!m_sessionActive)
        return;
    const quint64 serial = m_session.cameraFrameSerial;
    const quintptr front = m_session.cameraFrameFront;
    if (serial == 0 || serial != m_session.cameraSwitchSerial
        || front != reinterpret_cast<quintptr>(m_session.camFront))
        return;
    clearCameraFrameDeadlineLocked();
    m_session.cameraSwitchSerial = 0;
    m_session.cameraAppliedSerial = 0;
    m_session.cameraWanted = false;
    stopCameraLocked();
    qCWarning(lcCallMedia) << "camera supplied no first frame";
    if (serial != 0)
        Q_EMIT cameraSelectionFailed(m_session.callId, serial,
                                     QStringLiteral("timeout"));
    Q_EMIT cameraFailed(m_session.callId, QStringLiteral("camera_timeout"));
}

void GstCallMediaBackend::handleCameraLost(quintptr token,
                                           quint64 sessionSerial,
                                           quintptr frontToken,
                                           const QString &category)
{
    if (!tokenMatchesLiveSession(token) || sessionSerial != m_session.serial)
        return;
    if (frontToken != 0
        && frontToken != reinterpret_cast<quintptr>(m_session.camFront))
        return;
    qCWarning(lcCallMedia) << "the camera failed category=" << category
                           << "; the call goes on without it";
    if (category == QLatin1String("video_receive")) {
        m_videoReceiveDead.store(true);
        if (m_remoteVideoReceiving) {
            m_remoteVideoReceiving = false;
            m_lastRemoteFrameMs.store(0);
            Q_EMIT remoteVideoChanged(m_session.callId, false);
        }
        return;
    }
    const quint64 pending = std::exchange(m_session.cameraSwitchSerial, 0);
    const quint64 applied = std::exchange(m_session.cameraAppliedSerial, 0);
    const quint64 serial = pending != 0 ? pending : applied;
    if (!m_session.camFront && !m_session.cameraWanted) {
        if (serial != 0)
            Q_EMIT cameraSelectionFailed(m_session.callId, serial,
                                         cameraSwitchCategory(category));
        return;
    }
    stopCameraLocked();
    m_session.cameraWanted = false;
    if (serial != 0)
        Q_EMIT cameraSelectionFailed(m_session.callId, serial,
                                     cameraSwitchCategory(category));
    Q_EMIT cameraFailed(m_session.callId, finiteCameraCategory(category));
}

void GstCallMediaBackend::addRemoteCandidate(const QString &callId,
                                             const QString &candidate,
                                             const QString &sdpMid,
                                             int sdpMLineIndex)
{
    Q_UNUSED(sdpMid);
    if (!m_sessionActive || m_session.callId != callId || !m_session.webrtc)
        return;
    if (candidate.trimmed().isEmpty())
        return;
    if (!m_session.remoteDescriptionSet) {
        if (m_session.pendingRemoteCandidates.size() < 64)
            m_session.pendingRemoteCandidates.append(
                qMakePair(sdpMLineIndex, candidate));
        return;
    }
    g_signal_emit_by_name(m_session.webrtc, "add-ice-candidate",
                          static_cast<guint>(qMax(0, sdpMLineIndex)),
                          candidate.toUtf8().constData());
}

void GstCallMediaBackend::setAudioDeviceResolver(AudioDeviceResolver resolver)
{
    m_resolveDevices = std::move(resolver);
}

void GstCallMediaBackend::setCameraResolver(CameraResolver resolver)
{
    m_resolveCamera = std::move(resolver);
}

GstCallMediaBackend::AudioDevicePlan GstCallMediaBackend::resolveDevices() const
{
    return m_resolveDevices ? m_resolveDevices() : AudioDevicePlan{};
}

QString GstCallMediaBackend::receiveSinkDescription(
    const AudioDevicePlan &plan) const
{
    if (!plan.speakerSink.isEmpty())
        return plan.speakerSink;
    return m_testTone ? QStringLiteral("fakesink sync=false name=outsink")
                      : QStringLiteral("autoaudiosink name=outsink");
}

GstElement *GstCallMediaBackend::buildMicrophoneFront(
    const AudioDevicePlan &plan) const
{
    const bool pinned = plan.microphoneBinding.requireIdentity;
    const bool waiting = pinned && (plan.microphoneBinding.isEmpty() || plan.microphoneBinding.refused);
    QString front = waiting ? QStringLiteral("audiotestsrc is-live=true wave=silence name=micsrc "
                                             "! audioconvert ! audioresample")
                            : plan.microphoneFront;
    if (front.isEmpty()) {
        front = m_testTone
            ? (m_testFront.isEmpty()
                   ? QStringLiteral("audiotestsrc is-live=true wave=sine "
                                    "freq=440 volume=0.05 name=micsrc "
                                    "! audioconvert ! audioresample")
                   : m_testFront)
            // autoaudiosrc for "system default", which keeps following the
            // default. Bounded and leaky: a default queue holds a second and
            // never drains it, which becomes permanent latency.
            : QStringLiteral("autoaudiosrc name=micsrc "
                             "! queue max-size-buffers=0 max-size-bytes=0 "
                             "max-size-time=100000000 leaky=downstream "
                             "! audioconvert ! audioresample");
    }
    // The shared front ends in a caps shorthand ("! audio/x-raw,..."), which
    // the parser accepts only BETWEEN two elements: as the last item it is
    // read as an element called "audio" (GST_PARSE_ERROR_NO_SUCH_ELEMENT).
    // A pass-through element after it makes the caps a real filter.
    front += QStringLiteral(" ! identity name=micfrontout");
    GError *error = nullptr;
    GstElement *bin =
        gst_parse_bin_from_description(front.toUtf8().constData(), TRUE,
                                       &error);
    if (error) {
        qCWarning(lcCallMedia) << "capture description did not parse code="
                               << error->code << "description=" << front;
        g_error_free(error);
        if (bin)
            gst_object_unref(bin);
        return nullptr;
    }
    if (!bin)
        return nullptr;
    static std::atomic<int> serial{0};
    const QByteArray name =
        QByteArray("micfront") + QByteArray::number(serial.fetch_add(1));
    gst_element_set_name(bin, name.constData());
    if (!waiting && !applyBinding(bin, "micsrc", plan.microphoneBinding) && pinned) {
        gst_object_unref(bin);
        return nullptr;
    }
    return bin;
}

void GstCallMediaBackend::audioDevicesChanged()
{
    if (!m_sessionActive || !m_session.pipeline)
        return;
    const AudioDevicePlan plan = resolveDevices();
    AudioDevicePlan current;
    {
        QMutexLocker lock(&m_planMutex);
        current = m_plan;
    }
    const auto sameBinding = [](const lightning::calls::DeviceBinding &a,
                                const lightning::calls::DeviceBinding &b) {
        return a.property == b.property && a.value == b.value;
    };
    const bool micChanged = plan.microphoneFront != current.microphoneFront
        || !sameBinding(plan.microphoneBinding, current.microphoneBinding)
        || plan.microphoneBinding.requireIdentity != current.microphoneBinding.requireIdentity
        || plan.microphoneBinding.refused != current.microphoneBinding.refused;
    const bool speakerChanged = plan.speakerSink != current.speakerSink
        || !sameBinding(plan.speakerBinding, current.speakerBinding);
    if (!micChanged && !speakerChanged)
        return;
    {
        QMutexLocker lock(&m_planMutex);
        if (micChanged) {
            m_plan.microphoneFront = plan.microphoneFront;
            m_plan.microphoneBinding = plan.microphoneBinding;
        }
        if (speakerChanged) {
            m_plan.speakerSink = plan.speakerSink;
            m_plan.speakerBinding = plan.speakerBinding;
        }
    }
    if (micChanged) {
        const bool ok = swapMicrophoneLocked(plan);
        qCInfo(lcCallMedia) << "microphone switched mid-call ok=" << ok
                            << "chosen=" << !plan.microphoneFront.isEmpty();
    }
    if (speakerChanged) {
        swapSpeakersLocked(plan);
        qCInfo(lcCallMedia) << "speaker switch requested mid-call chosen="
                            << !plan.speakerSink.isEmpty();
    }
}

bool GstCallMediaBackend::swapMicrophoneLocked(const AudioDevicePlan &plan)
{
    GstElement *pipeline = m_session.pipeline;
    GstElement *valve = m_session.micValve;
    if (!pipeline || !valve)
        return false;
    GstElement *next = buildMicrophoneFront(plan);
    if (!next && plan.microphoneBinding.requireIdentity && !plan.microphoneBinding.refused) {
        AudioDevicePlan waiting = plan;
        waiting.microphoneBinding.refused = true;
        return swapMicrophoneLocked(waiting);
    }
    if (!next && !plan.microphoneBinding.requireIdentity) {
        qCWarning(lcCallMedia) << "microphone switch: the new capture could "
                                  "not be built; keeping the current one";
        return false;
    }
    if (m_session.frontStarting && m_session.frontStarting->load()) {
        detachStartingFront();
    } else if (GstElement *old = m_session.micFront) {
        if (GstPad *out = gst_element_get_static_pad(old, "src")) {
            gst_pad_add_probe(out, GST_PAD_PROBE_TYPE_DATA_DOWNSTREAM,
                              dropAllProbe, nullptr, nullptr);
            gst_object_unref(out);
        }
        stopRemovedFrontAsync(GST_BIN(pipeline), old);
        m_session.micFront = nullptr;
    }
    const auto install = [&](GstElement *front) {
        if (!gst_bin_add(GST_BIN(pipeline), front))
            return false;
        if (!gst_element_link(front, valve)) {
            gst_bin_remove(GST_BIN(pipeline), front);
            return false;
        }
        m_session.micFront = front;
        return true;
    };
    const bool chosen = !plan.microphoneFront.isEmpty() && !plan.microphoneBinding.refused;
    bool ok = next && install(next);
    if (!ok && chosen && !plan.microphoneBinding.requireIdentity) {
        qCWarning(lcCallMedia) << "microphone switch: the chosen device would "
                                  "not link; using the system default";
        if (GstElement *fallback = buildMicrophoneFront(AudioDevicePlan{}))
            install(fallback);
    }
    if (!m_session.micFront)
        return false;
    startMicrophoneFrontAsync(m_session.micFront, ok && chosen);
    if (GstElement *source =
            gst_bin_get_by_name(GST_BIN(m_session.micFront), "micsrc")) {
        if (GstPad *pad = gst_element_get_static_pad(source, "src")) {
            lightning::calls::watchReplacementCapture(pad,
                                                      m_session.clockHold);
            gst_object_unref(pad);
        }
        gst_object_unref(source);
    }
    if (ok)
        m_micSwaps.fetch_add(1);
    return ok;
}

QStringList GstCallMediaBackend::receiveOutputsForTest() const
{
    QStringList out;
    if (!m_session.pipeline)
        return out;
    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(m_session.pipeline));
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
        auto *element = GST_ELEMENT(g_value_get_object(&item));
        gchar *name = gst_element_get_name(element);
        if (g_strcmp0(name, "outsink") == 0) {
            GstElementFactory *factory = gst_element_get_factory(element);
            out << QString::fromUtf8(factory ? GST_OBJECT_NAME(factory)
                                             : "?");
        }
        g_free(name);
        g_value_reset(&item);
    }
    g_value_unset(&item);
    gst_iterator_free(it);
    return out;
}

void GstCallMediaBackend::startMicrophoneFrontAsync(GstElement *front,
                                                    bool chosenDevice)
{
    auto pending = std::make_shared<std::atomic<bool>>(true);
    m_session.frontStarting = pending;
    m_session.frontSerial = ++m_frontSerial;
    auto *ctx = new FrontStart{this, m_session.serial, m_session.frontSerial,
                               chosenDevice, pending};
    gst_element_call_async(front, frontStartAsync, ctx, frontStartFree);
}

void GstCallMediaBackend::detachStartingFront()
{
    if (!m_session.frontStarting || !m_session.frontStarting->load()
        || !m_session.micFront || !m_session.pipeline)
        return;
    qCInfo(lcCallMedia) << "the microphone is still starting; it is detached "
                           "and stopped off the GUI thread";
    stopRemovedFrontAsync(GST_BIN(m_session.pipeline), m_session.micFront);
    m_session.micFront = nullptr;
    m_session.frontStarting.reset();
    m_session.frontSerial = 0;
}

void GstCallMediaBackend::noteMicrophoneFrontStarted(quint64 serial,
                                                     quint64 frontSerial,
                                                     bool ok,
                                                     bool chosenDevice,
                                                     qint64 tookMs)
{
    if (!m_sessionActive || serial != m_session.serial
        || frontSerial != m_session.frontSerial || !m_session.micFront)
        return;
    ++m_frontStartsReported;
    if (tookMs >= 500) {
        qCWarning(lcCallMedia)
            << "call diagnosis: starting the microphone took" << tookMs
            << "ms (the sound server was slow to answer); the window stayed "
               "responsive meanwhile";
    }
    if (ok)
        return;
    if (chosenDevice) {
        AudioDevicePlan fallback;
        {
            QMutexLocker lock(&m_planMutex);
            fallback = m_plan;
        }
        if (fallback.microphoneBinding.requireIdentity) {
            fallback.microphoneBinding.refused = true;
        } else {
            fallback.microphoneFront.clear();
            fallback.microphoneBinding = {};
        }
        if (swapMicrophoneLocked(fallback))
            return;
    }
    qCWarning(lcCallMedia) << "the microphone never started; ending the "
                              "call rather than publishing silence";
    handleFailure(reinterpret_cast<quintptr>(m_session.pipeline),
                  m_session.serial, QStringLiteral("audio_source_failed"));
}

void GstCallMediaBackend::swapSpeakersLocked(const AudioDevicePlan &plan)
{
    if (!m_session.pipeline)
        return;
    const quint64 generation = m_audioDeviceGeneration->fetch_add(1) + 1;
    const QByteArray description = receiveSinkDescription(plan).toUtf8();
    QList<GstElement *> volumes;
    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(m_session.pipeline));
    if (!it)
        return;
    GValue item = G_VALUE_INIT;
    bool done = false;
    int resyncsLeft = 8;
    while (!done) {
        switch (gst_iterator_next(it, &item)) {
        case GST_ITERATOR_OK: {
            auto *element = GST_ELEMENT(g_value_get_object(&item));
            gchar *name = element ? gst_element_get_name(element) : nullptr;
            if (g_strcmp0(name, "outvol") == 0)
                volumes.append(GST_ELEMENT(gst_object_ref(element)));
            g_free(name);
            g_value_reset(&item);
            break;
        }
        case GST_ITERATOR_RESYNC:
            for (GstElement *volume : volumes)
                gst_object_unref(volume);
            volumes.clear();
            if (resyncsLeft-- <= 0) {
                done = true;
                break;
            }
            gst_iterator_resync(it);
            break;
        case GST_ITERATOR_ERROR:
        case GST_ITERATOR_DONE:
            done = true;
            break;
        }
    }
    g_value_unset(&item);
    gst_iterator_free(it);
    for (GstElement *volume : volumes) {
        GstObject *bin = gst_object_get_parent(GST_OBJECT(volume));
        GstPad *pad = gst_element_get_static_pad(volume, "src");
        if (bin && pad) {
            lightning::calls::sinkswap::Request request;
            const lightning::calls::DeviceBinding binding = plan.speakerBinding;
            request.build = [description, binding] {
                return buildReplacementSink(description, binding);
            };
            request.swaps = m_speakerSwaps;
            request.warn = [generation, newest = m_audioDeviceGeneration](
                               const char *why) {
                if (newest->load() != generation) {
                    qCInfo(lcCallMedia)
                        << "speaker switch: a replaced output failed late; "
                           "ignored";
                    return;
                }
                qCWarning(lcCallMedia)
                    << "speaker switch: category=audio_output_failed"
                    << "reason=" << why;
            };
            lightning::calls::sinkswap::request(GST_ELEMENT(bin), pad,
                                                std::move(request));
        }
        if (bin)
            gst_object_unref(bin);
        if (pad)
            gst_object_unref(pad);
        gst_object_unref(volume);
    }
}

void GstCallMediaBackend::setMicrophoneMuted(const QString &callId,
                                             bool muted)
{
    if (!m_sessionActive || m_session.callId != callId)
        return;
    m_session.micMuted = muted;
    if (!m_session.micValve)
        return;
    g_object_set(m_session.micValve, "drop", muted ? TRUE : FALSE, nullptr);
}

void GstCallMediaBackend::setOutputMuted(const QString &callId, bool muted)
{
    if (!m_sessionActive || m_session.callId != callId)
        return;
    m_session.outputMuted = muted;
    m_outputMuted.store(muted);
    if (!m_session.pipeline)
        return;
    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(m_session.pipeline));
    if (!it)
        return;
    GValue item = G_VALUE_INIT;
    bool done = false;
    int resyncsLeft = 8;
    while (!done) {
        switch (gst_iterator_next(it, &item)) {
        case GST_ITERATOR_OK: {
            auto *element = GST_ELEMENT(g_value_get_object(&item));
            if (element) {
                gchar *name = gst_element_get_name(element);
                if (g_strcmp0(name, "outvol") == 0)
                    g_object_set(element, "mute", muted ? TRUE : FALSE,
                                 nullptr);
                g_free(name);
            }
            g_value_reset(&item);
            break;
        }
        case GST_ITERATOR_RESYNC:
            if (resyncsLeft-- <= 0) {
                done = true;
                break;
            }
            gst_iterator_resync(it);
            break;
        case GST_ITERATOR_ERROR:
        case GST_ITERATOR_DONE:
            done = true;
            break;
        }
    }
    g_value_unset(&item);
    gst_iterator_free(it);
}

void GstCallMediaBackend::close(const QString &callId)
{
    if (!m_sessionActive || m_session.callId != callId)
        return;
    destroySessionLocked();
}

bool GstCallMediaBackend::tokenMatchesLiveSession(quintptr token) const
{
    if (!m_sessionActive)
        return false;
    return token == reinterpret_cast<quintptr>(m_session.webrtc)
        || token == reinterpret_cast<quintptr>(m_session.pipeline);
}

void GstCallMediaBackend::handleLocalDescription(quintptr token, bool offer,
                                                 const QString &sdp)
{
    if (!tokenMatchesLiveSession(token))
        return;
    const bool renegotiation = m_session.answerSent || m_session.offerSent;
    if (sdp.isEmpty()) {
        if (renegotiation) {
            qCWarning(lcCallMedia) << "a renegotiation produced no description";
            m_session.negotiating = false;
            m_negotiationTimer->stop();
            if (m_session.cameraWanted && offer) {
                stopCameraLocked();
                m_session.cameraWanted = false;
                Q_EMIT cameraFailed(m_session.callId,
                                    QStringLiteral("camera_failed"));
            }
            return;
        }
        handleFailure(token, m_session.serial,
                      QStringLiteral("description_failed"));
        return;
    }
    qCInfo(lcCallMedia) << (offer ? "local offer sections="
                                  : "local answer sections=")
                        << sdpSectionShape(sdp);
    if (renegotiation) {
        if (offer)
            m_session.localOfferSet = true;
        Q_EMIT negotiationReady(m_session.callId,
                                offer ? QStringLiteral("offer")
                                      : QStringLiteral("answer"),
                                sdp);
        return;
    }
    if (offer) {
        m_session.offerSent = true;
        Q_EMIT offerReady(m_session.callId, sdp);
    } else {
        m_session.answerSent = true;
        Q_EMIT answerReady(m_session.callId, sdp);
    }
}

void GstCallMediaBackend::handleRemoteDescriptionApplied(quintptr token)
{
    if (!tokenMatchesLiveSession(token))
        return;
    m_session.remoteDescriptionSet = true;
    flushPendingCandidatesLocked();
}

void GstCallMediaBackend::flushPendingCandidatesLocked()
{
    if (!m_session.webrtc)
        return;
    const auto pending = m_session.pendingRemoteCandidates;
    m_session.pendingRemoteCandidates.clear();
    for (const auto &entry : pending) {
        g_signal_emit_by_name(m_session.webrtc, "add-ice-candidate",
                              static_cast<guint>(qMax(0, entry.first)),
                              entry.second.toUtf8().constData());
    }
}

void GstCallMediaBackend::handleIceCandidate(quintptr token, int mlineIndex,
                                             const QString &candidate)
{
    if (!tokenMatchesLiveSession(token))
        return;
    Q_EMIT localCandidate(m_session.callId, candidate, QString(),
                          mlineIndex);
}

void GstCallMediaBackend::handleGatheringComplete(quintptr token)
{
    if (!tokenMatchesLiveSession(token))
        return;
    Q_EMIT gatheringComplete(m_session.callId);
}

void GstCallMediaBackend::requestStats()
{
    if (!m_sessionActive || !m_session.webrtc)
        return;
    struct StatsCtx {
        GstCallMediaBackend *backend = nullptr;
        quintptr token = 0;
    };
    auto *ctx = new StatsCtx{this, reinterpret_cast<quintptr>(m_session.webrtc)};
    GstPromise *promise = gst_promise_new_with_change_func(
        [](GstPromise *promise, gpointer data) {
            auto *ctx = static_cast<StatsCtx *>(data);
            GstCallMediaBackend *backend = ctx->backend;
            const quintptr token = ctx->token;
            StatsTotals totals;
            const bool sampleValid =
                gst_promise_wait(promise) == GST_PROMISE_RESULT_REPLIED;
            if (sampleValid) {
                if (const GstStructure *reply = gst_promise_get_reply(promise))
                    gst_structure_foreach(reply, addStat, &totals);
            }
            gst_promise_unref(promise);
            marshal(backend, [backend, token, totals, sampleValid] {
                int ice = -1;
                if (backend->tokenMatchesLiveSession(token)
                    && backend->m_session.webrtc) {
                    GstWebRTCICEConnectionState state =
                        GST_WEBRTC_ICE_CONNECTION_STATE_NEW;
                    g_object_get(backend->m_session.webrtc,
                                 "ice-connection-state", &state, nullptr);
                    ice = int(state);
                }
                backend->handleStats(token, totals.inboundAudio,
                                     totals.inboundAudioBytes,
                                     totals.inboundLost, totals.outboundAudio,
                                     totals.inboundOther, ice, sampleValid,
                                     totals.inboundAudioObserved,
                                     totals.outboundAudioObserved);
            });
        },
        ctx, [](gpointer data) { delete static_cast<StatsCtx *>(data); });
    g_signal_emit_by_name(m_session.webrtc, "get-stats", nullptr, promise);
}

void GstCallMediaBackend::handleStats(quintptr token, quint64 inboundAudio,
                                      quint64 inboundAudioBytes,
                                      qint64 inboundLost,
                                      quint64 outboundAudio,
                                      quint64 inboundOther, int iceState,
                                      bool sampleValid,
                                      bool inboundAudioObserved,
                                      bool outboundAudioObserved)
{
    if (!tokenMatchesLiveSession(token))
        return;
    const int report = m_session.statsReports++;
    const bool transportUp = iceState == GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED
        || iceState == GST_WEBRTC_ICE_CONNECTION_STATE_COMPLETED;
    bool inStalled = false;
    bool outStalled = false;
    bool eligible = false;
    if (sampleValid) {
        if (inboundAudioObserved) {
            if (m_session.haveInboundAudioBaseline) {
                eligible = true;
                inStalled = transportUp
                    && inboundAudio == m_session.lastInboundAudioPackets;
            }
            m_session.lastInboundAudioPackets = inboundAudio;
            m_session.haveInboundAudioBaseline = true;
        }
        if (outboundAudioObserved) {
            if (m_session.haveOutboundAudioBaseline) {
                eligible = true;
                outStalled = transportUp && !m_session.micMuted
                    && outboundAudio == m_session.lastOutboundAudioPackets;
            }
            m_session.lastOutboundAudioPackets = outboundAudio;
            m_session.haveOutboundAudioBaseline = true;
        }
        if (eligible) {
            const bool stalled = inStalled || outStalled;
            m_session.stalledStatsReports =
                stalled ? m_session.stalledStatsReports + 1 : 0;
            const bool warn =
                m_session.stalledStatsReports >= kStallStatsReportsBeforeWarning;
            if (warn != m_session.packetStallWarning) {
                m_session.packetStallWarning = warn;
                const QString callId = m_session.callId;
                Q_EMIT packetStallChanged(callId, warn);
                if (!tokenMatchesLiveSession(token))
                    return;
            }
        }
    }
    if (m_remoteVideoReceiving
        && QDateTime::currentMSecsSinceEpoch() - m_lastRemoteFrameMs.load()
            > kRemoteVideoStallMs) {
        m_remoteVideoReceiving = false;
        m_lastRemoteFrameMs.store(0);
        Q_EMIT remoteVideoChanged(m_session.callId, false);
    }
    if (report >= 6 && report % 12 != 0 && !inStalled && !outStalled)
        return;
    const QString counts =
        QStringLiteral("inbound audio packets=%1 bytes=%2 lost=%3 decoded=%4 "
                       "outbound audio packets=%5 inbound other packets=%6 "
                       "ice=%7 video frames decoded=%8 sent=%9")
            .arg(inboundAudio)
            .arg(inboundAudioBytes)
            .arg(inboundLost)
            .arg(m_decodedBuffers.load())
            .arg(outboundAudio)
            .arg(inboundOther)
            .arg(iceState)
            .arg(m_decodedVideoFrames.load())
            .arg(m_sentVideoFrames->load());
    if (inStalled || outStalled) {
        qCWarning(lcCallMedia).noquote()
            << "rtp stats:" << (inStalled ? "no audio arriving;" : "")
            << (outStalled ? "no audio leaving;" : "") << counts;
    } else {
        qCInfo(lcCallMedia).noquote() << "rtp stats" << counts;
    }
}

namespace {
bool transportHealthForState(int state,
                             CallMediaBackend::TransportHealth *health)
{
    switch (static_cast<GstWebRTCPeerConnectionState>(state)) {
    case GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED:
        *health = CallMediaBackend::TransportHealth::Connected;
        return true;
    case GST_WEBRTC_PEER_CONNECTION_STATE_DISCONNECTED:
    case GST_WEBRTC_PEER_CONNECTION_STATE_CLOSED:
        *health = CallMediaBackend::TransportHealth::Disconnected;
        return true;
    case GST_WEBRTC_PEER_CONNECTION_STATE_FAILED:
        *health = CallMediaBackend::TransportHealth::Failed;
        return true;
    default:
        return false;
    }
}
}

void GstCallMediaBackend::reportTransportHealth(quintptr token, int state)
{
    if (!tokenMatchesLiveSession(token))
        return;
    TransportHealth health;
    if (!transportHealthForState(state, &health))
        return;
    // A health slot may close or replace the session before the emit returns.
    const QString callId = m_session.callId;
    Q_EMIT transportHealthChanged(callId, health);
}

void GstCallMediaBackend::requestTransportHealth(const QString &callId)
{
    if (!m_sessionActive || m_session.callId != callId || !m_session.webrtc)
        return;
    // The caller's string can change while the health observers run.
    const QString liveCallId = m_session.callId;
    GstWebRTCPeerConnectionState state =
        GST_WEBRTC_PEER_CONNECTION_STATE_NEW;
    g_object_get(m_session.webrtc, "connection-state", &state, nullptr);
    TransportHealth health;
    if (!transportHealthForState(static_cast<int>(state), &health))
        health = TransportHealth::Disconnected;
    Q_EMIT transportHealthChanged(liveCallId, health);
}

void GstCallMediaBackend::requestTransportHealthAfterResume(
    const QString &callId, quint64 probeId)
{
    if (!m_sessionActive || m_session.callId != callId || !m_session.webrtc
        || probeId == 0)
        return;
    // A replied local stats query or the retained connection property cannot
    // show peer reachability; only transport traffic received after this point
    // can. Leave the controller's deadline running until then.
    m_wakeProbeAnswered.store(false, std::memory_order_relaxed);
    m_wakeProbeId.store(probeId, std::memory_order_relaxed);
}

void GstCallMediaBackend::handleTransportLiveness(quintptr token,
                                                  quint64 probeId)
{
    if (!tokenMatchesLiveSession(token) || probeId == 0
        || probeId != m_wakeProbeId.load(std::memory_order_relaxed))
        return;
    if (m_wakeProbeAnswered.exchange(true, std::memory_order_relaxed))
        return;
    // A slot may close or replace the session before the emit returns.
    const QString callId = m_session.callId;
    Q_EMIT transportHealthProbeResult(callId, probeId,
                                      TransportHealth::Connected);
}

void GstCallMediaBackend::onRtpSsrcActive(GstElement *rtpbin,
                                          unsigned int session,
                                          unsigned int ssrc, void *userData)
{
    Q_UNUSED(rtpbin);
    Q_UNUSED(session);
    Q_UNUSED(ssrc);
    auto *ctx = static_cast<SsrcLivenessCtx *>(userData);
    GstCallMediaBackend *backend = ctx->backend;
    if (backend->m_transportLivenessSuppressed.load(std::memory_order_relaxed))
        return;
    const quint64 probeId =
        backend->m_wakeProbeId.load(std::memory_order_relaxed);
    if (probeId == 0)
        return;
    const quintptr token = ctx->token;
    marshal(backend, [backend, token, probeId] {
        backend->handleTransportLiveness(token, probeId);
    });
}

void GstCallMediaBackend::handleConnectionState(quintptr token, int state)
{
    if (!tokenMatchesLiveSession(token))
        return;
    qCInfo(lcCallMedia) << "call media connection state=" << state;
    reportTransportHealth(token, state);
    // Its observers may have closed or replaced this session.
    if (!tokenMatchesLiveSession(token))
        return;
    switch (static_cast<GstWebRTCPeerConnectionState>(state)) {
    case GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED:
        qCInfo(lcCallMedia) << "call media connected";
        Q_EMIT connected(m_session.callId);
        break;
    case GST_WEBRTC_PEER_CONNECTION_STATE_FAILED:
        handleFailure(token, m_session.serial,
                      QStringLiteral("media_connection"));
        break;
    default:
        break;
    }
}

void GstCallMediaBackend::handleFailure(quintptr token, quint64 sessionSerial,
                                        const QString &category)
{
    if (!tokenMatchesLiveSession(token) || sessionSerial != m_session.serial)
        return;
    const QString callId = m_session.callId;
    qCWarning(lcCallMedia) << "call media failed category=" << category;
    destroySessionLocked();
    Q_EMIT failed(callId, category);
}

void GstCallMediaBackend::onNegotiationNeeded(GstElement *webrtc,
                                              void *userData)
{
    const lightning::webrtc::CallbackScope scope(webrtc);
    if (!scope.live())
        return;
    auto *backend = static_cast<GstCallMediaBackend *>(userData);
    if (!backend->m_offerWanted.exchange(false))
        return;
    GstPromise *promise = gst_promise_new_with_change_func(
        onOfferCreated, promiseCtxNew(backend, webrtc, QString()),
        promiseCtxFree);
    g_signal_emit_by_name(webrtc, "create-offer", nullptr, promise);
}

void GstCallMediaBackend::onOfferCreated(GstPromise *promise, void *userData)
{
    auto *ctx = static_cast<PromiseCtx *>(userData);
    const lightning::webrtc::CallbackScope scope(ctx->webrtc);
    if (!scope.live()) {
        gst_promise_unref(promise);
        return;
    }
    GstCallMediaBackend *backend = ctx->backend;
    const quintptr token = reinterpret_cast<quintptr>(ctx->webrtc);
    const QString sdp =
        applyCreatedDescription(promise, ctx->webrtc, "offer");
    gst_promise_unref(promise);
    marshal(backend, [backend, token, sdp] {
        backend->handleLocalDescription(token,true, sdp);
    });
}

void GstCallMediaBackend::onRemoteOfferSet(GstPromise *promise,
                                           void *userData)
{
    auto *ctx = static_cast<PromiseCtx *>(userData);
    const lightning::webrtc::CallbackScope scope(ctx->webrtc);
    if (!scope.live()) {
        gst_promise_unref(promise);
        return;
    }
    GstCallMediaBackend *backend = ctx->backend;
    GstElement *webrtc = GST_ELEMENT(gst_object_ref(ctx->webrtc));
    const QString callId = ctx->callId;
    const quintptr token = reinterpret_cast<quintptr>(webrtc);
    const bool replied =
        gst_promise_wait(promise) == GST_PROMISE_RESULT_REPLIED;
    gst_promise_unref(promise);
    if (!replied) {
        gst_object_unref(webrtc);
        return;
    }
    marshal(backend, [backend, token] {
        backend->handleRemoteDescriptionApplied(token);
    });
    const int declined =
        declineUnhandledSections(webrtc, backend->m_acceptVideo.load());
    if (declined > 0) {
        qCInfo(lcCallMedia) << "declining" << declined
                            << "offered section(s) this call does not carry";
    }
    GstPromise *answerPromise = gst_promise_new_with_change_func(
        onAnswerCreated, promiseCtxNew(backend, webrtc, callId),
        promiseCtxFree);
    g_signal_emit_by_name(webrtc, "create-answer", nullptr, answerPromise);
    gst_object_unref(webrtc);
}

void GstCallMediaBackend::onAnswerCreated(GstPromise *promise,
                                          void *userData)
{
    auto *ctx = static_cast<PromiseCtx *>(userData);
    const lightning::webrtc::CallbackScope scope(ctx->webrtc);
    if (!scope.live()) {
        gst_promise_unref(promise);
        return;
    }
    GstCallMediaBackend *backend = ctx->backend;
    const quintptr token = reinterpret_cast<quintptr>(ctx->webrtc);
    const QString sdp =
        applyCreatedDescription(promise, ctx->webrtc, "answer");
    gst_promise_unref(promise);
    marshal(backend, [backend, token, sdp] {
        backend->handleLocalDescription(token,false, sdp);
    });
}

void GstCallMediaBackend::onRemoteAnswerSet(GstPromise *promise,
                                            void *userData)
{
    auto *ctx = static_cast<PromiseCtx *>(userData);
    GstCallMediaBackend *backend = ctx->backend;
    const quintptr token = reinterpret_cast<quintptr>(ctx->webrtc);
    const bool replied =
        gst_promise_wait(promise) == GST_PROMISE_RESULT_REPLIED;
    gst_promise_unref(promise);
    if (!replied)
        return;
    marshal(backend, [backend, token] {
        backend->handleRemoteDescriptionApplied(token);
    });
}

void GstCallMediaBackend::onIceCandidateGst(GstElement *webrtc,
                                            unsigned mlineIndex,
                                            char *candidate, void *userData)
{
    auto *backend = static_cast<GstCallMediaBackend *>(userData);
    const quintptr token = reinterpret_cast<quintptr>(webrtc);
    const QString line = QString::fromUtf8(candidate ? candidate : "");
    const int index = static_cast<int>(mlineIndex);
    marshal(backend, [backend, token, index, line] {
        backend->handleIceCandidate(token, index, line);
    });
}

void GstCallMediaBackend::onIceGatheringNotify(GstElement *webrtc,
                                               void *pspec, void *userData)
{
    Q_UNUSED(pspec);
    auto *backend = static_cast<GstCallMediaBackend *>(userData);
    const quintptr token = reinterpret_cast<quintptr>(webrtc);
    GstWebRTCICEGatheringState state;
    g_object_get(webrtc, "ice-gathering-state", &state, nullptr);
    if (state != GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE)
        return;
    marshal(backend, [backend, token] {
        backend->handleGatheringComplete(token);
    });
}

void GstCallMediaBackend::onConnectionNotify(GstElement *webrtc, void *pspec,
                                             void *userData)
{
    Q_UNUSED(pspec);
    auto *backend = static_cast<GstCallMediaBackend *>(userData);
    const quintptr token = reinterpret_cast<quintptr>(webrtc);
    GstWebRTCPeerConnectionState state;
    g_object_get(webrtc, "connection-state", &state, nullptr);
    const int value = static_cast<int>(state);
    marshal(backend, [backend, token, value] {
        backend->handleConnectionState(token, value);
    });
}

void GstCallMediaBackend::onPadAdded(GstElement *webrtc, void *pad,
                                     void *userData)
{
    const lightning::webrtc::CallbackScope scope(webrtc);
    if (!scope.live())
        return;
    auto *backend = static_cast<GstCallMediaBackend *>(userData);
    GstPad *srcPad = GST_PAD(pad);
    if (GST_PAD_DIRECTION(srcPad) != GST_PAD_SRC)
        return;
    GstElement *pipeline =
        GST_ELEMENT(gst_element_get_parent(webrtc));
    if (!pipeline)
        return;
    const quintptr token = reinterpret_cast<quintptr>(webrtc);
    if (backend->m_acceptVideo.load() && padCarriesVp8Video(srcPad)) {
        // Bounded, not leaky: this is RTP into a depayloader, and a dropped
        // packet corrupts the VP8 bitstream downstream of webrtcbin. Latency
        // is bounded by the appsink's drop=true instead. The depayloader asks
        // for a keyframe on a gap, which webrtcbin sends as a PLI.
        GError *error = nullptr;
        GstElement *bin = gst_parse_bin_from_description(
            "queue max-size-buffers=0 max-size-bytes=0 max-size-time=200000000 "
            "! rtpvp8depay request-keyframe=true wait-for-keyframe=true "
            "! vp8dec ! videoconvert ! video/x-raw,format=RGBA "
            "! appsink name=vidsink emit-signals=true sync=false async=false "
            "max-buffers=1 drop=true",
            TRUE, &error);
        bool ok = !error && bin;
        if (error)
            g_error_free(error);
        if (ok) {
            static std::atomic<int> receiveSerial{0};
            const QByteArray name = QByteArray("camrecv")
                + QByteArray::number(receiveSerial.fetch_add(1));
            gst_element_set_name(bin, name.constData());
            GstElement *sink = gst_bin_get_by_name(GST_BIN(bin), "vidsink");
            auto *ctx = new VideoSinkCtx{
                backend, backend->m_videoRouter,
                QString::fromLatin1(kRemoteVideoKey), token, true,
                backend->m_remoteVideoPads.fetch_add(1) + 1};
            g_signal_connect_data(sink, "new-sample",
                                  G_CALLBACK(onVideoSample), ctx,
                                  videoSinkCtxFree, GConnectFlags(0));
            gst_object_unref(sink);
            ok = gst_bin_add(GST_BIN(pipeline), bin);
            if (ok) {
                gst_element_sync_state_with_parent(bin);
                GstPad *sinkPad = gst_element_get_static_pad(bin, "sink");
                gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_BUFFER,
                                  countPacket,
                                  &backend->m_receivedVideoPackets, nullptr);
                gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_BUFFER,
                                  dropWhenDead, &backend->m_videoReceiveDead,
                                  nullptr);
                ok = gst_pad_link(srcPad, sinkPad) == GST_PAD_LINK_OK;
                gst_object_unref(sinkPad);
                if (!ok) {
                    gst_element_set_state(bin, GST_STATE_NULL);
                    gst_bin_remove(GST_BIN(pipeline), bin);
                }
            }
        } else if (bin) {
            gst_object_unref(bin);
        }
        if (ok) {
            gst_object_unref(pipeline);
            qCInfo(lcCallMedia) << "a VP8 receive track is linked";
            return;
        }
        qCWarning(lcCallMedia) << "the VP8 receive chain did not build";
    }
    if (!padCarriesOpusAudio(srcPad)) {
        backend->m_drainedPads.fetch_add(1);
        qCInfo(lcCallMedia) << "a receive track that is not Opus audio is "
                               "discarded";
        GError *error = nullptr;
        GstElement *drain = gst_parse_bin_from_description(
            "fakesink sync=false async=false", TRUE, &error);
        bool ok = !error && drain;
        if (error)
            g_error_free(error);
        if (ok && !gst_bin_add(GST_BIN(pipeline), drain)) {
            drain = nullptr;
            ok = false;
        }
        if (ok) {
            gst_element_sync_state_with_parent(drain);
            GstPad *sinkPad = gst_element_get_static_pad(drain, "sink");
            ok = sinkPad && gst_pad_link(srcPad, sinkPad) == GST_PAD_LINK_OK;
            if (sinkPad)
                gst_object_unref(sinkPad);
        } else if (drain) {
            gst_object_unref(drain);
        }
        gst_object_unref(pipeline);
        if (!ok) {
            marshal(backend, [backend, token] {
                backend->handleFailure(token, backend->m_session.serial,
                                       QStringLiteral("media_receive"));
            });
        }
        return;
    }
    AudioDevicePlan plan;
    {
        QMutexLocker lock(&backend->m_planMutex);
        plan = backend->m_plan;
    }
    const QString sink = backend->receiveSinkDescription(plan);
    const QString recvQueue = QStringLiteral(
        "queue max-size-buffers=0 max-size-bytes=0 "
        "max-size-time=200000000 leaky=downstream ");
    const QString descriptionString = recvQueue
        + QStringLiteral("! rtpopusdepay ! opusdec name=recvdec ! audioconvert "
                         "! audioresample ! volume name=outvol ! %1")
              .arg(sink);
    const QByteArray descriptionUtf8 = descriptionString.toUtf8();
    const char *description = descriptionUtf8.constData();
    GError *error = nullptr;
    GstElement *bin =
        gst_parse_bin_from_description(description, TRUE, &error);
    if (error) {
        g_error_free(error);
        if (bin)
            gst_object_unref(bin);
        gst_object_unref(pipeline);
        marshal(backend, [backend, token] {
            backend->handleFailure(token, backend->m_session.serial,
                                   QStringLiteral("media_receive"));
        });
        return;
    }
    if (!gst_bin_add(GST_BIN(pipeline), bin)) {
        gst_object_unref(pipeline);
        marshal(backend, [backend, token] {
            backend->handleFailure(token, backend->m_session.serial,
                                   QStringLiteral("media_receive"));
        });
        return;
    }
    applyBinding(bin, "outsink", plan.speakerBinding);
    if (GstElement *vol = gst_bin_get_by_name(GST_BIN(bin), "outvol")) {
        g_object_set(vol, "mute",
                     backend->m_outputMuted.load() ? TRUE : FALSE, nullptr);
        if (backend->m_testTone) {
            if (GstPad *out = gst_element_get_static_pad(vol, "src")) {
                gst_pad_add_probe(out, GST_PAD_PROBE_TYPE_BUFFER, recordPeak,
                                  &backend->m_receivedPeakMilli, nullptr);
                gst_object_unref(out);
            }
        }
        gst_object_unref(vol);
    }
    if (GstElement *dec = gst_bin_get_by_name(GST_BIN(bin), "recvdec")) {
        if (GstPad *out = gst_element_get_static_pad(dec, "src")) {
            gst_pad_add_probe(out, GST_PAD_PROBE_TYPE_BUFFER, countDecoded,
                              &backend->m_decodedBuffers, nullptr);
            gst_object_unref(out);
        }
        gst_object_unref(dec);
    }
    gst_element_sync_state_with_parent(bin);
    GstPad *sinkPad = gst_element_get_static_pad(bin, "sink");
    if (backend->m_testTone) {
        gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_BUFFER, countPacket,
                          &backend->m_receivedAudioPackets, nullptr);
    }
    const GstPadLinkReturn linked = gst_pad_link(srcPad, sinkPad);
    gst_object_unref(sinkPad);
    gst_object_unref(pipeline);
    if (linked != GST_PAD_LINK_OK) {
        marshal(backend, [backend, token] {
            backend->handleFailure(token, backend->m_session.serial,
                                   QStringLiteral("media_receive"));
        });
        return;
    }
    gchar *padName = gst_pad_get_name(srcPad);
    qCInfo(lcCallMedia) << "an Opus receive track is linked pad="
                        << (padName ? padName : "?")
                        << "chosenSpeaker=" << !plan.speakerSink.isEmpty();
    g_free(padName);
}
