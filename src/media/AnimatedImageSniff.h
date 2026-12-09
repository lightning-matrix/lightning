#pragma once

#include "media/BmffBox.h"

#include <QBuffer>
#include <QByteArray>
#include <QElapsedTimer>
#include <QImageIOHandler>
#include <QImageReader>
#include <QSize>
#include <QString>

#include <cstring>

namespace lightning::animsniff {

inline bool isGif(const QByteArray &bytes)
{
    return bytes.size() >= 13
        && (bytes.startsWith("GIF87a") || bytes.startsWith("GIF89a"));
}

inline bool isAnimatedWebp(const QByteArray &bytes)
{
    return bytes.size() >= 30 && bytes.startsWith("RIFF")
        && std::memcmp(bytes.constData() + 8, "WEBP", 4) == 0
        && std::memcmp(bytes.constData() + 12, "VP8X", 4) == 0
        && (static_cast<unsigned char>(bytes.at(20)) & 0x02u) != 0;
}

inline int gifFrameCount(const QByteArray &bytes, int stopAt = 2)
{
    if (!isGif(bytes))
        return 0;
    const qsizetype n = bytes.size();
    const auto u8 = [&bytes](qsizetype i) {
        return static_cast<unsigned char>(bytes.at(i));
    };
    qsizetype p = 13;
    const unsigned char screenFlags = u8(10);
    if (screenFlags & 0x80u)
        p += 3 * (qsizetype(1) << ((screenFlags & 0x07u) + 1));
    const auto skipSubBlocks = [&](qsizetype &q) {
        while (q < n) {
            const int len = u8(q);
            ++q;
            if (len == 0)
                return true;
            q += len;
        }
        return false;
    };
    int frames = 0;
    while (p < n) {
        const unsigned char tag = u8(p++);
        if (tag == 0x3B)
            break;
        if (tag == 0x21) {
            ++p;
            if (!skipSubBlocks(p))
                break;
        } else if (tag == 0x2C) {
            if (p + 9 > n)
                break;
            const unsigned char imageFlags = u8(p + 8);
            p += 9;
            if (imageFlags & 0x80u)
                p += 3 * (qsizetype(1) << ((imageFlags & 0x07u) + 1));
            ++p;
            if (p > n || !skipSubBlocks(p))
                break;
            if (++frames >= stopAt)
                return frames;
        } else {
            break;
        }
    }
    return frames;
}

// How fast an animation is paced, read from its own block structure (the GIF
// graphic-control extension, the WebP ANMF duration), never from a decoder:
// Qt's GIF handler rewrites a 0 or 1 cs delay to 100 ms, the way browsers do,
// so what it reports cannot tell very fast pacing from an ordinary file.
//   * GIF: a delay of 0 or 1 cs (0..10 ms) plays at 100 ms everywhere, so it
//     is NOT fast; 2 to 4 cs (20..40 ms) really is 25-50 fps.
//   * WebP: no such rule is shown for its handler, so 0 to 49 ms all count.
// This catches very fast pacing; it is not a photosensitivity test (content
// can flash at a slow rate). The protections for that are reduced motion and
// the autoplay setting, both of which stop the animation.
struct AnimationTiming {
    int frames = 0;
    int counted = 0;
    int flashing = 0;
    bool verified = false;
};
constexpr int kTimingStop = 100000;
constexpr int kMaxSaneFrames = 300;
constexpr int kFlashingBelowMs = 50;

inline bool timingTooBusy(const AnimationTiming &t)
{
    return t.frames > kMaxSaneFrames
        || (t.counted > 0 && t.flashing * 2 > t.counted);
}

struct AvifTiming {
    int frames = 0;
    int counted = 0;
    int flashing = 0;
    bool parsed = false;
};

inline AvifTiming avifTiming(const QByteArray &bytes);
inline bool isAvifSequence(const QByteArray &bytes);
inline bool isAnimatedJxl(const QByteArray &bytes);

// JPEG XL frame durations live in frame headers, not in the animation header,
// so the only practical way to verify pacing is to let the image decoder step
// the frames it is going to play. Anything it cannot step stays unverified.
struct DecodedPacing {
    bool verified = false;
    int frames = 0;
    int counted = 0;
    int flashing = 0;
};

inline DecodedPacing decodedPacing(const QByteArray &bytes,
                                   const QByteArray &format)
{
    DecodedPacing out;
    QByteArray copy = bytes;
    QBuffer buffer(&copy);
    if (!buffer.open(QIODevice::ReadOnly))
        return out;
    QImageReader reader(&buffer, format);
    const int total = reader.imageCount();
    // A prefix is not a verification: a format that cannot report its frame
    // count, or reports one frame, stays unavailable.
    if (total <= 1)
        return out;
    if (total > kMaxSaneFrames) {
        // The frame-count limit settles the policy without reading frames.
        out.verified = true;
        out.frames = qMin(total, kTimingStop);
        return out;
    }
    // Decode every frame, not just a sample, so a calm prefix cannot hide a
    // busy tail. Scaled reads and a wall-clock bound keep the check finite;
    // running out of either leaves the timing unverified.
    constexpr int kVerifyEdge = 8;
    constexpr qint64 kVerifyMs = 2000;
    const QSize natural = reader.size();
    if (natural.isValid()
        && (natural.width() > kVerifyEdge || natural.height() > kVerifyEdge))
        reader.setScaledSize(natural.scaled(kVerifyEdge, kVerifyEdge,
                                            Qt::KeepAspectRatio));
    QElapsedTimer clock;
    clock.start();
    int frames = 0;
    int counted = 0;
    int flashing = 0;
    while (frames < total) {
        if (clock.elapsed() > kVerifyMs)
            return out;
        if (reader.read().isNull())
            return out;
        ++frames;
        const int delay = reader.nextImageDelay();
        if (delay < 0)
            return out;
        ++counted;
        if (delay > 0 && delay < kFlashingBelowMs)
            ++flashing;
    }
    out.verified = true;
    out.frames = total;
    out.counted = counted;
    out.flashing = flashing;
    return out;
}

inline AnimationTiming animationTiming(const QByteArray &bytes)
{
    AnimationTiming t;
    const qsizetype n = bytes.size();
    const auto u8 = [&bytes](qsizetype i) {
        return static_cast<unsigned int>(static_cast<unsigned char>(bytes.at(i)));
    };
    if (isGif(bytes) && n >= 13) {
        qsizetype p = 13;
        if (u8(10) & 0x80u)
            p += 3 * (qsizetype(1) << ((u8(10) & 0x07u) + 1));
        const auto skipSubBlocks = [&](qsizetype &q) {
            while (q < n) {
                const int len = int(u8(q));
                ++q;
                if (len == 0)
                    return true;
                q += len;
            }
            return false;
        };
        // A decoder applies the LAST graphic-control extension before each
        // image, so that delay is held until the image descriptor arrives. A
        // frame with none of its own inherits the previous one's (100 ms
        // before any), and an extension after the last frame is never used.
        int delayMs = 100;
        while (p < n && t.frames < kTimingStop) {
            const unsigned int tag = u8(p++);
            if (tag == 0x3B)
                break;
            if (tag == 0x21) {
                if (p >= n)
                    break;
                const unsigned int label = u8(p++);
                if (label == 0xF9 && p + 4 <= n && u8(p) >= 4)
                    delayMs = int(u8(p + 2) | (u8(p + 3) << 8)) * 10;
                if (!skipSubBlocks(p))
                    break;
            } else if (tag == 0x2C) {
                if (p + 9 > n)
                    break;
                const unsigned int flags = u8(p + 8);
                p += 9;
                if (flags & 0x80u)
                    p += 3 * (qsizetype(1) << ((flags & 0x07u) + 1));
                ++p;
                if (p > n || !skipSubBlocks(p))
                    break;
                ++t.frames;
                ++t.counted;
                if (delayMs > 10 && delayMs < kFlashingBelowMs)
                    ++t.flashing;
            } else {
                break;
            }
        }
        t.verified = t.frames > 0;
    } else if (isAnimatedWebp(bytes)) {
        const qsizetype riff = qsizetype(u8(4) | (u8(5) << 8) | (u8(6) << 16)
                                         | (quint32(u8(7)) << 24));
        const qsizetype end = qMin(n, qsizetype(8) + riff);
        qsizetype p = 12;
        while (p + 8 <= end && t.frames < kTimingStop) {
            const quint32 size = u8(p + 4) | (u8(p + 5) << 8) | (u8(p + 6) << 16)
                | (quint32(u8(p + 7)) << 24);
            if (std::memcmp(bytes.constData() + p, "ANMF", 4) == 0) {
                ++t.frames;
                if (size >= 16 && p + 8 + 15 <= end) {
                    const int ms = int(u8(p + 8 + 12) | (u8(p + 8 + 13) << 8)
                                       | (u8(p + 8 + 14) << 16));
                    ++t.counted;
                    if (ms < kFlashingBelowMs)
                        ++t.flashing;
                }
            }
            p += 8 + qsizetype(size) + (size & 1u);
        }
        t.verified = t.frames > 0;
    } else if (isAvifSequence(bytes)) {
        const AvifTiming a = avifTiming(bytes);
        t.frames = a.frames;
        t.counted = a.counted;
        t.flashing = a.flashing;
        t.verified = a.parsed;
    } else if (isAnimatedJxl(bytes)) {
        const DecodedPacing pacing = decodedPacing(bytes, "jxl");
        t.frames = pacing.frames;
        t.counted = pacing.counted;
        t.flashing = pacing.flashing;
        t.verified = pacing.verified;
    }
    return t;
}

inline bool backdropAnimationAllowed(const QByteArray &bytes)
{
    const AnimationTiming t = animationTiming(bytes);
    return t.verified && !timingTooBusy(t);
}

// ---- AVIF sequences ----
//
// An AVIF image sequence carries the "avis" brand in its ftyp box and stores
// its frames as samples of one video track. The box extents are the only
// lengths trusted here: a size that runs past the buffer or a brand outside
// the declared ftyp extent is refused.

inline bool isAvifSequence(const QByteArray &bytes)
{
    return bmff::ftypHasBrand(bytes, "avis");
}

inline bool findChildBox(const QByteArray &bytes, const bmff::Box &parent,
                         qsizetype payloadSkip, const char *type,
                         bmff::Box &out)
{
    if (!parent.ok)
        return false;
    const qsizetype end = parent.offset + parent.size;
    qsizetype at = parent.payload + payloadSkip;
    while (at + 8 <= end) {
        bmff::Box child;
        if (!bmff::readBox(bytes, at, end, child))
            return false;
        if (bmff::typeIs(bytes, child, type)) {
            out = child;
            return true;
        }
        if (child.size <= 0)
            return false;
        at = child.offset + child.size;
    }
    return false;
}

inline bool findTopBox(const QByteArray &bytes, const char *type,
                       bmff::Box &out)
{
    qsizetype at = 0;
    while (at + 8 <= bytes.size()) {
        bmff::Box box;
        if (!bmff::readBox(bytes, at, bytes.size(), box))
            return false;
        if (bmff::typeIs(bytes, box, type)) {
            out = box;
            return true;
        }
        if (box.size <= 0)
            return false;
        at = box.offset + box.size;
    }
    return false;
}

// A sequence whose sample table cannot be parsed is not offered as an
// animation: keeping the bytes without knowing their frame count would let a
// broken file reach an upload as "animated".
inline AvifTiming avifTiming(const QByteArray &bytes)
{
    AvifTiming out;
    bmff::Box moov;
    if (!findTopBox(bytes, "moov", moov))
        return out;
    const qsizetype moovEnd = moov.offset + moov.size;
    qsizetype at = moov.payload;
    while (at + 8 <= moovEnd) {
        bmff::Box trak;
        if (!bmff::readBox(bytes, at, moovEnd, trak))
            break;
        if (bmff::typeIs(bytes, trak, "trak")) {
            bmff::Box mdia;
            bmff::Box minf;
            bmff::Box stbl;
            bmff::Box sample;
            bmff::Box mdhd;
            if (findChildBox(bytes, trak, 0, "mdia", mdia)
                && findChildBox(bytes, mdia, 0, "minf", minf)
                && findChildBox(bytes, minf, 0, "stbl", stbl)
                && (findChildBox(bytes, stbl, 0, "stsz", sample)
                    || findChildBox(bytes, stbl, 0, "stz2", sample))
                && findChildBox(bytes, mdia, 0, "mdhd", mdhd)) {
                const qsizetype sampleEnd = sample.offset + sample.size;
                if (sample.payload + 12 <= sampleEnd) {
                    const quint32 count =
                        bmff::be32(bytes, sample.payload + 8);
                    if (count >= 2) {
                        out.frames = int(qMin<quint32>(count, kTimingStop));
                        out.parsed = true;
                        const qsizetype mdhdEnd = mdhd.offset + mdhd.size;
                        const bool v1 = mdhd.payload + 4 <= mdhdEnd
                            && static_cast<unsigned char>(
                                   bytes.at(mdhd.payload))
                                == 1;
                        const qsizetype tsAt =
                            mdhd.payload + (v1 ? 20 : 12);
                        if (tsAt + 4 <= mdhdEnd) {
                            const quint32 scale = bmff::be32(bytes, tsAt);
                            bmff::Box stts;
                            if (scale > 0
                                && findChildBox(bytes, stbl, 0, "stts", stts)) {
                                const qsizetype sttsEnd =
                                    stts.offset + stts.size;
                                if (stts.payload + 8 <= sttsEnd) {
                                    const quint32 entries =
                                        bmff::be32(bytes, stts.payload + 4);
                                    qsizetype p = stts.payload + 8;
                                    for (quint32 i = 0;
                                         i < entries && p + 8 <= sttsEnd; ++i) {
                                        const quint32 n = bmff::be32(bytes, p);
                                        const quint32 delta =
                                            bmff::be32(bytes, p + 4);
                                        const quint64 ms =
                                            quint64(delta) * 1000 / scale;
                                        const int add = int(qMin<quint32>(
                                            n, quint32(kTimingStop)));
                                        out.counted = qMin(out.counted + add,
                                                           kTimingStop);
                                        if (ms > 0
                                            && ms < quint64(kFlashingBelowMs))
                                            out.flashing = qMin(
                                                out.flashing + add,
                                                kTimingStop);
                                        p += 8;
                                    }
                                }
                            }
                        }
                        return out;
                    }
                }
            }
        }
        if (trak.size <= 0)
            break;
        at = trak.offset + trak.size;
    }
    return out;
}

inline bool isAnimatedAvif(const QByteArray &bytes)
{
    return isAvifSequence(bytes) && avifTiming(bytes).parsed;
}

inline void collectAvifIspe(const QByteArray &bytes, qsizetype begin,
                            qsizetype end, int depth, QSize &best)
{
    if (depth > 8)
        return;
    qsizetype at = begin;
    while (at + 8 <= end) {
        bmff::Box box;
        if (!bmff::readBox(bytes, at, end, box))
            return;
        if (bmff::typeIs(bytes, box, "ispe")
            && bmff::payloadSize(box) >= 12) {
            const quint32 w = bmff::be32(bytes, box.payload + 4);
            const quint32 h = bmff::be32(bytes, box.payload + 8);
            if (w > 0 && h > 0 && w <= 65535 && h <= 65535
                && qint64(w) * h > qint64(best.width()) * best.height())
                best = QSize(int(w), int(h));
        } else if (bmff::typeIs(bytes, box, "meta")
                   || bmff::typeIs(bytes, box, "iprp")
                   || bmff::typeIs(bytes, box, "ipco")
                   || bmff::typeIs(bytes, box, "moov")
                   || bmff::typeIs(bytes, box, "trak")
                   || bmff::typeIs(bytes, box, "mdia")
                   || bmff::typeIs(bytes, box, "minf")
                   || bmff::typeIs(bytes, box, "stbl")) {
            const qsizetype skip =
                bmff::typeIs(bytes, box, "meta") ? 4 : 0;
            if (box.payload + skip < box.offset + box.size)
                collectAvifIspe(bytes, box.payload + skip,
                                box.offset + box.size, depth + 1, best);
        }
        if (box.size <= 0)
            return;
        at = box.offset + box.size;
    }
}

inline QSize avifCanvasSize(const QByteArray &bytes)
{
    QSize best;
    collectAvifIspe(bytes, 0, bytes.size(), 0, best);
    return best;
}

// Exif/XMP are item types inside the meta box. Rewriting the item tables to
// drop them would mean relocating iloc offsets; keeping an uncleaned sequence
// would put public metadata on an avatar, so a sequence that carries one is
// refused instead (the still path re-encodes and drops it).
inline bool avifHasPrivateMetadata(const QByteArray &bytes)
{
    bmff::Box meta;
    if (!findTopBox(bytes, "meta", meta))
        return true;
    const qsizetype len = meta.size - (meta.payload - meta.offset);
    const QByteArray body = bytes.mid(meta.payload, len);
    return body.contains("Exif") || body.contains("XMP")
        || body.contains("xml ");
}

// ---- JPEG XL animation ----
//
// The container's codestream header has an ImageMetadata flag. JPEG XL bits
// are read least-significant-bit first.

struct LsbReader {
    const QByteArray &bytes;
    qsizetype bit = 0;
    bool ok = true;

    bool read(int n, quint32 &out)
    {
        if (n < 0 || n > 32 || bit + n > qsizetype(bytes.size()) * 8) {
            ok = false;
            return false;
        }
        quint64 value = 0;
        for (int i = 0; i < n; ++i) {
            const quint64 b =
                (quint64(static_cast<unsigned char>(bytes.at((bit + i) / 8)))
                 >> ((bit + i) % 8)) & 1u;
            value |= b << i;
        }
        out = quint32(value);
        bit += n;
        return true;
    }
};

struct U32Distr {
    bool direct = false;
    quint32 value = 0;
    int bits = 0;
    quint32 offset = 0;
};

inline bool readJxlU32(LsbReader &r, const U32Distr (&table)[4], quint32 &out)
{
    quint32 selector = 0;
    if (!r.read(2, selector))
        return false;
    const U32Distr &d = table[selector & 3u];
    if (d.direct) {
        out = d.value;
        return true;
    }
    quint32 v = 0;
    if (!r.read(d.bits, v))
        return false;
    out = d.offset + v;
    return true;
}

inline bool readJxlSizeHeader(LsbReader &r, quint32 &xsize, quint32 &ysize)
{
    static const U32Distr kLong[4] = {
        { false, 0, 9, 1 }, { false, 0, 13, 1 },
        { false, 0, 18, 1 }, { false, 0, 30, 1 } };
    quint32 small = 0;
    if (!r.read(1, small))
        return false;
    quint32 y = 0;
    if (small) {
        quint32 v = 0;
        if (!r.read(5, v))
            return false;
        y = (v + 1) * 8;
    } else {
        if (!readJxlU32(r, kLong, y))
            return false;
    }
    quint32 ratio = 0;
    if (!r.read(3, ratio))
        return false;
    if (ratio == 0) {
        quint32 x = 0;
        if (small) {
            quint32 v = 0;
            if (!r.read(5, v))
                return false;
            x = (v + 1) * 8;
        } else {
            if (!readJxlU32(r, kLong, x))
                return false;
        }
        xsize = x;
        ysize = y;
    } else {
        static const quint32 kNum[7] = { 1, 12, 4, 3, 16, 5, 2 };
        static const quint32 kDen[7] = { 1, 10, 3, 2, 9, 4, 1 };
        if (ratio > 7)
            return false;
        xsize = quint32(quint64(y) * kNum[ratio - 1] / kDen[ratio - 1]);
        ysize = y;
    }
    return xsize > 0 && ysize > 0;
}

inline bool skipJxlPreviewHeader(LsbReader &r)
{
    static const U32Distr kDiv8[4] = {
        { true, 16, 0, 0 }, { true, 32, 0, 0 },
        { false, 0, 5, 1 }, { false, 0, 9, 33 } };
    static const U32Distr kFull[4] = {
        { false, 0, 6, 1 }, { false, 0, 8, 65 },
        { false, 0, 10, 321 }, { false, 0, 12, 1345 } };
    quint32 div8 = 0;
    if (!r.read(1, div8))
        return false;
    quint32 v = 0;
    if (!(div8 ? readJxlU32(r, kDiv8, v) : readJxlU32(r, kFull, v)))
        return false;
    quint32 ratio = 0;
    if (!r.read(3, ratio))
        return false;
    if (ratio == 0) {
        if (!(div8 ? readJxlU32(r, kDiv8, v) : readJxlU32(r, kFull, v)))
            return false;
    }
    return true;
}

struct JxlHeader {
    bool animated = false;
    QSize canvas;
};

inline bool parseJxlHeader(const QByteArray &codestream, JxlHeader &out)
{
    if (codestream.size() < 2
        || static_cast<unsigned char>(codestream.at(0)) != 0xFF
        || static_cast<unsigned char>(codestream.at(1)) != 0x0A)
        return false;
    LsbReader r{ codestream };
    r.bit = 16;
    quint32 xsize = 0;
    quint32 ysize = 0;
    if (!readJxlSizeHeader(r, xsize, ysize))
        return false;
    out.canvas = QSize(int(xsize), int(ysize));
    quint32 allDefault = 0;
    if (!r.read(1, allDefault))
        return false;
    if (allDefault)
        return true;
    quint32 extra = 0;
    if (!r.read(1, extra))
        return false;
    if (extra) {
        quint32 ignored = 0;
        if (!r.read(3, ignored))
            return false;
        quint32 haveIntrinsic = 0;
        if (!r.read(1, haveIntrinsic))
            return false;
        if (haveIntrinsic) {
            quint32 sx = 0;
            quint32 sy = 0;
            if (!readJxlSizeHeader(r, sx, sy))
                return false;
        }
        quint32 havePreview = 0;
        if (!r.read(1, havePreview))
            return false;
        if (havePreview && !skipJxlPreviewHeader(r))
            return false;
        quint32 haveAnimation = 0;
        if (!r.read(1, haveAnimation))
            return false;
        out.animated = haveAnimation != 0;
    }
    return true;
}

inline bool isBareJxl(const QByteArray &bytes)
{
    return bytes.size() >= 2
        && static_cast<unsigned char>(bytes.at(0)) == 0xFF
        && static_cast<unsigned char>(bytes.at(1)) == 0x0A;
}

inline QByteArray jxlCodestream(const QByteArray &bytes)
{
    if (isBareJxl(bytes))
        return bytes;
    if (bytes.size() < 12
        || std::memcmp(bytes.constData() + 4, "JXL ", 4) != 0)
        return {};
    QByteArray complete;
    QByteArray partial;
    qsizetype at = 0;
    while (at + 8 <= bytes.size()) {
        bmff::Box box;
        if (!bmff::readBox(bytes, at, bytes.size(), box))
            return {};
        if (bmff::typeIs(bytes, box, "jxlc")) {
            const qsizetype len = bmff::payloadSize(box);
            complete = len > 0 ? bytes.mid(box.payload, len) : QByteArray{};
        } else if (bmff::typeIs(bytes, box, "jxlp")) {
            const qsizetype len = bmff::payloadSize(box);
            if (len < 4)
                return {};
            partial.append(bytes.mid(box.payload + 4, len - 4));
        }
        at = box.offset + box.size;
    }
    if (at != bytes.size())
        return {};
    return complete.isEmpty() ? partial : complete;
}

inline bool isAnimatedJxl(const QByteArray &bytes)
{
    const QByteArray codestream = jxlCodestream(bytes);
    JxlHeader header;
    return !codestream.isEmpty() && parseJxlHeader(codestream, header)
        && header.animated;
}

inline QSize jxlCanvasSize(const QByteArray &bytes)
{
    const QByteArray codestream = jxlCodestream(bytes);
    JxlHeader header;
    return !codestream.isEmpty() && parseJxlHeader(codestream, header)
        ? header.canvas
        : QSize();
}

inline QByteArray stripJxlMetadata(const QByteArray &in)
{
    if (isBareJxl(in))
        return in;
    if (in.size() < 12
        || std::memcmp(in.constData() + 4, "JXL ", 4) != 0)
        return {};
    QByteArray out;
    qsizetype at = 0;
    bool haveCodestream = false;
    while (at + 8 <= in.size()) {
        bmff::Box box;
        if (!bmff::readBox(in, at, in.size(), box))
            return {};
        const bool keep = bmff::typeIs(in, box, "JXL ")
            || bmff::typeIs(in, box, "ftyp")
            || bmff::typeIs(in, box, "jxll")
            || bmff::typeIs(in, box, "jxlc")
            || bmff::typeIs(in, box, "jxlp");
        if (keep) {
            out.append(in.constData() + box.offset, box.size);
            if (bmff::typeIs(in, box, "jxlc")
                || bmff::typeIs(in, box, "jxlp"))
                haveCodestream = true;
        }
        at = box.offset + box.size;
    }
    if (at != in.size() || !haveCodestream)
        return {};
    return out;
}

inline bool isAnimation(const QByteArray &bytes)
{
    return isAnimatedWebp(bytes) || gifFrameCount(bytes, 2) >= 2
        || isAnimatedAvif(bytes) || isAnimatedJxl(bytes);
}

inline QString animationSuffix(const QByteArray &bytes)
{
    if (isAnimatedWebp(bytes))
        return QStringLiteral("webp");
    if (gifFrameCount(bytes, 2) >= 2)
        return QStringLiteral("gif");
    if (isAnimatedAvif(bytes))
        return QStringLiteral("avif");
    if (isAnimatedJxl(bytes))
        return QStringLiteral("jxl");
    return {};
}

inline QSize canvasSize(const QByteArray &bytes)
{
    const auto u8 = [&bytes](qsizetype i) {
        return static_cast<unsigned int>(
            static_cast<unsigned char>(bytes.at(i)));
    };
    if (isGif(bytes))
        return QSize(int(u8(6) | (u8(7) << 8)), int(u8(8) | (u8(9) << 8)));
    if (bytes.size() >= 30 && bytes.startsWith("RIFF")
        && std::memcmp(bytes.constData() + 8, "WEBP", 4) == 0
        && std::memcmp(bytes.constData() + 12, "VP8X", 4) == 0) {
        const int w = int(u8(24) | (u8(25) << 8) | (u8(26) << 16)) + 1;
        const int h = int(u8(27) | (u8(28) << 8) | (u8(29) << 16)) + 1;
        return QSize(w, h);
    }
    if (isAnimatedAvif(bytes))
        return avifCanvasSize(bytes);
    if (isAnimatedJxl(bytes))
        return jxlCanvasSize(bytes);
    return {};
}

constexpr qint64 kAvatarMaxPixels = 512LL * 512;
constexpr qint64 kBannerMaxPixels = 4LL * 1024 * 1024;

inline bool canvasWithin(const QByteArray &bytes, qint64 maxPixels)
{
    const QSize s = canvasSize(bytes);
    return s.isValid() && s.width() > 0 && s.height() > 0
        && qint64(s.width()) * s.height() <= maxPixels;
}

// ---- Metadata stripping (uploads) ----
//
// A kept animation is uploaded as its original bytes, and avatars and banners
// are public to every room the account is in. The still path re-encodes and so
// drops EXIF/GPS; this does the same for an animation without touching its
// frames. What goes:
//   * GIF: comment extensions (0xFE), plain-text extensions (0x01; Qt does not
//     draw them) and every application extension except the looping ones
//     (NETSCAPE2.0, ANIMEXTS1.0), which is where XMP ("XMP DataXMP") and ICC
//     profiles live; and anything after the trailer.
//   * WebP: every chunk but the ones an animation is made of (VP8X, ANIM,
//     ANMF, ALPH, VP8, VP8L, ICCP), so EXIF, "XMP " and any unknown or
//     vendor chunk go, with the EXIF/XMP VP8X flags cleared and the RIFF size
//     rewritten; and anything after the RIFF payload.
// Every length is checked before it is used. Anything malformed or truncated
// returns an empty array rather than a partial copy: skipping what cannot be
// parsed is exactly how metadata would slip through.

inline QByteArray stripGifMetadata(const QByteArray &in)
{
    if (!isGif(in))
        return {};
    const qsizetype n = in.size();
    const auto u8 = [&in](qsizetype i) {
        return static_cast<unsigned char>(in.at(i));
    };
    qsizetype p = 13;
    const unsigned char screenFlags = u8(10);
    if (screenFlags & 0x80u)
        p += 3 * (qsizetype(1) << ((screenFlags & 0x07u) + 1));
    if (p > n)
        return {};
    const auto chainEnd = [&](qsizetype q) -> qsizetype {
        while (q < n) {
            const int len = u8(q);
            ++q;
            if (len == 0)
                return q;
            q += len;
        }
        return -1;
    };
    QByteArray out;
    out.reserve(n);
    out.append(in.constData(), p);
    while (p < n) {
        const unsigned char tag = u8(p);
        if (tag == 0x3B) {
            out.append(char(0x3B));
            return out;
        }
        qsizetype end = -1;
        bool keep = false;
        if (tag == 0x21) {
            if (p + 2 > n)
                return {};
            const unsigned char label = u8(p + 1);
            if (label == 0xFF) {
                if (p + 3 + 11 > n || u8(p + 2) != 11)
                    return {};
                const QByteArray id = in.mid(p + 3, 11);
                keep = id == QByteArrayLiteral("NETSCAPE2.0")
                    || id == QByteArrayLiteral("ANIMEXTS1.0");
                end = chainEnd(p + 3 + 11);
            } else {
                keep = label == 0xF9;
                end = chainEnd(p + 2);
            }
        } else if (tag == 0x2C) {
            if (p + 10 > n)
                return {};
            const unsigned char imageFlags = u8(p + 9);
            qsizetype q = p + 10;
            if (imageFlags & 0x80u)
                q += 3 * (qsizetype(1) << ((imageFlags & 0x07u) + 1));
            ++q;
            if (q > n)
                return {};
            end = chainEnd(q);
            keep = true;
        } else {
            return {};
        }
        if (end < 0)
            return {};
        if (keep)
            out.append(in.constData() + p, end - p);
        p = end;
    }
    return {};
}

inline QByteArray stripWebpMetadata(const QByteArray &in)
{
    if (in.size() < 12 || !in.startsWith("RIFF")
        || std::memcmp(in.constData() + 8, "WEBP", 4) != 0)
        return {};
    const auto le32 = [](const QByteArray &b, qsizetype i) {
        return quint32(static_cast<unsigned char>(b.at(i)))
            | (quint32(static_cast<unsigned char>(b.at(i + 1))) << 8)
            | (quint32(static_cast<unsigned char>(b.at(i + 2))) << 16)
            | (quint32(static_cast<unsigned char>(b.at(i + 3))) << 24);
    };
    const qsizetype end = 8 + qsizetype(le32(in, 4));
    if (end < 12 || end > in.size())
        return {};
    QByteArray out = in.left(12);
    qsizetype vp8x = -1;
    qsizetype p = 12;
    while (p < end) {
        if (p + 8 > end)
            return {};
        const quint32 size = le32(in, p + 4);
        const qsizetype next = p + 8 + qsizetype(size) + qsizetype(size & 1u);
        if (next > end)
            return {};
        const QByteArray fourcc = in.mid(p, 4);
        static const QByteArrayList kept{
            QByteArrayLiteral("VP8X"), QByteArrayLiteral("ANIM"),
            QByteArrayLiteral("ANMF"), QByteArrayLiteral("ALPH"),
            QByteArrayLiteral("VP8 "), QByteArrayLiteral("VP8L"),
            QByteArrayLiteral("ICCP") };
        if (kept.contains(fourcc)) {
            if (fourcc == QByteArrayLiteral("VP8X")) {
                if (size < 10 || vp8x >= 0)
                    return {};
                vp8x = out.size();
            }
            out.append(in.constData() + p, next - p);
        }
        p = next;
    }
    if (vp8x < 0)
        return {};
    out[vp8x + 8] = char(static_cast<unsigned char>(out.at(vp8x + 8)) & ~0x0Cu);
    const quint32 riff = quint32(out.size() - 8);
    for (int i = 0; i < 4; ++i)
        out[4 + i] = char((riff >> (8 * i)) & 0xffu);
    return out;
}

inline QByteArray stripAnimationMetadata(const QByteArray &bytes)
{
    if (isGif(bytes))
        return stripGifMetadata(bytes);
    if (bytes.startsWith("RIFF"))
        return stripWebpMetadata(bytes);
    if (isAnimatedAvif(bytes))
        return avifHasPrivateMetadata(bytes) ? QByteArray{} : bytes;
    if (isAnimatedJxl(bytes))
        return stripJxlMetadata(bytes);
    return {};
}

}
