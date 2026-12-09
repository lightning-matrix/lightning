#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace lightning::calls {

struct ReceiveVideoCodec {
    QString encoding;
    /// Depayloader (named recvdepay) through decoder (named videodec).
    QString chain;
    /// VP8 and H.264 leave a codec header in the clear; livekit-client
    /// encrypts a VP9 frame whole.
    bool encryptedWhole = false;
};

/// The video codecs this runtime can receive, by SDP encoding name. `has`
/// answers whether an element factory exists. No AV1: livekit-client will not
/// encrypt it, and an unencrypted publisher has a VP8 backup by default.
inline QList<ReceiveVideoCodec> receivableVideoCodecs(
    const std::function<bool(const QByteArray &)> &has)
{
    struct Spec {
        const char *encoding;
        const char *depay;
        const char *parse;
        QList<QByteArray> needs;
        QList<QByteArray> decoders;
        bool encryptedWhole;
    };
    // A frame decoded against a reference that never arrived is the speckled
    // picture of GitHub #68; freeze instead and ask the sender for a keyframe.
    static const char *const recovery =
        "request-keyframe=true wait-for-keyframe=true ";
    static const QList<Spec> specs{
        {"VP8", "rtpvp8depay", "", {}, {"vp8dec"}, false},
        {"H264", "rtph264depay",
         "! video/x-h264,stream-format=byte-stream,alignment=au ! h264parse ",
         {"h264parse"}, {"avdec_h264", "openh264dec"}, false},
        {"VP9", "rtpvp9depay", "", {}, {"vp9dec", "avdec_vp9"}, true},
    };
    QList<ReceiveVideoCodec> out;
    for (const Spec &spec : specs) {
        bool usable = has(spec.depay);
        for (const QByteArray &need : spec.needs)
            usable = usable && has(need);
        QByteArray decoder;
        for (const QByteArray &candidate : spec.decoders) {
            if (decoder.isEmpty() && has(candidate))
                decoder = candidate;
        }
        if (!usable || decoder.isEmpty())
            continue;
        out.append({QLatin1String(spec.encoding),
                    QStringLiteral("%1 name=recvdepay %2%3! %4 name=videodec ")
                        .arg(QLatin1String(spec.depay),
                             QLatin1String(recovery),
                             QLatin1String(spec.parse),
                             QLatin1String(decoder)),
                    spec.encryptedWhole});
    }
    return out;
}

/// `encrypted` gates VP9: an unencrypted publisher has a VP8 backup, so VP9 is
/// only answered on an encrypted call.
inline QList<ReceiveVideoCodec> receivableVideoCodecs(
    const std::function<bool(const QByteArray &)> &has, bool encrypted)
{
    auto codecs = receivableVideoCodecs(has);
    if (!encrypted)
        codecs.removeIf([](const ReceiveVideoCodec &codec) {
            return codec.encoding == QLatin1String("VP9");
        });
    return codecs;
}

/// The encodings this policy would accept if the runtime had every factory.
inline QStringList policyVideoCodecs(bool encrypted)
{
    QStringList names{QStringLiteral("VP8"), QStringLiteral("H264")};
    if (encrypted)
        names << QStringLiteral("VP9");
    return names;
}

struct UnsupportedVideo {
    QString codec;
    QString reason;
};

/// The codec and reason to show when none of a track's codecs can be
/// received, else empty. `available` is what the factories provide without the
/// VP8-only policy filter, so a filtered codec is not called a missing decoder.
inline UnsupportedVideo unsupportedVideo(const QStringList &mimes,
                                         const QStringList &receivable,
                                         const QStringList &available,
                                         bool encrypted)
{
    const QStringList policy = policyVideoCodecs(encrypted);
    QString first;
    QString missing;
    QString filtered;
    for (const QString &mime : mimes) {
        const QString name = mime.section(QLatin1Char('/'), -1).toUpper();
        if (name.isEmpty())
            continue;
        if (receivable.contains(name))
            return {};
        const QString shown = name == QLatin1String("H264")
            ? QStringLiteral("H.264") : name;
        if (first.isEmpty())
            first = shown;
        if (!policy.contains(name))
            continue;
        if (!available.contains(name) && missing.isEmpty())
            missing = shown;
        if (available.contains(name) && filtered.isEmpty())
            filtered = shown;
    }
    if (!missing.isEmpty())
        return {missing, QStringLiteral("missing_plugin")};
    if (!filtered.isEmpty())
        return {filtered, QStringLiteral("unsupported_codec")};
    if (!first.isEmpty())
        return {first, QStringLiteral("unsupported_codec")};
    return {};
}

inline UnsupportedVideo unsupportedVideo(const QStringList &mimes,
                                         const QStringList &receivable,
                                         bool encrypted)
{
    return unsupportedVideo(mimes, receivable, receivable, encrypted);
}

/// The codec to name when none of a track's codecs can be received, else
/// empty. `mimes` are LiveKit's ("video/VP9").
inline QString unsupportedVideoCodec(const QStringList &mimes,
                                     const QStringList &receivable,
                                     bool encrypted = true)
{
    return unsupportedVideo(mimes, receivable, encrypted).codec;
}

inline QString unsupportedVideoCodec(const QStringList &mimes,
                                     const QStringList &receivable,
                                     const QStringList &available,
                                     bool encrypted)
{
    return unsupportedVideo(mimes, receivable, available, encrypted).codec;
}

/// Why none of a track's codecs can be received, else empty. Kept beside the
/// codec so both name the same offered encoding.
inline QString unsupportedVideoReason(const QStringList &mimes,
                                      const QStringList &receivable,
                                      bool encrypted)
{
    return unsupportedVideo(mimes, receivable, encrypted).reason;
}

inline QString unsupportedVideoReason(const QStringList &mimes,
                                      const QStringList &receivable,
                                      const QStringList &available,
                                      bool encrypted)
{
    return unsupportedVideo(mimes, receivable, available, encrypted).reason;
}

/// True when a VP9 RTP payload ends a spatial layer's frame (the E bit).
inline bool vp9PayloadEndsFrame(const unsigned char *payload, qsizetype size)
{
    return payload && size > 0 && (payload[0] & 0x04) != 0;
}

}
