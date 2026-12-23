#pragma once

#include "media/ImageFormatSupport.h"
#include "media/ImageMetadataSize.h"

#include <QBuffer>
#include <QByteArray>
#include <QFile>
#include <QIODevice>
#include <QImage>
#include <QImageReader>
#include <QSize>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace lightning::coverart {

inline constexpr qint64 kMaxCoverBytes = 16 * 1024 * 1024;
inline constexpr qint64 kMaxPosterBytes = 2 * 1024 * 1024;
inline constexpr qint64 kMaxOggPacketBytes = 22 * 1024 * 1024;
inline constexpr qint64 kMaxMetadataScanBytes = 32 * 1024 * 1024;
inline constexpr int kMaxDepth = 16;
inline constexpr int kMaxSteps = 4096;
inline constexpr int kMaxCandidates = 8;

struct ExtractedPoster {
    QByteArray jpeg;
    QSize size;
    bool valid() const { return !jpeg.isEmpty() && size.isValid() && !size.isEmpty(); }
};

namespace detail {

struct Candidate {
    int priority = 0;
    qint64 offset = -1;
    qint64 length = 0;
    QByteArray data;
};

inline quint16 be16(const unsigned char *p)
{
    return quint16((quint16(p[0]) << 8) | quint16(p[1]));
}

inline quint32 be24(const unsigned char *p)
{
    return (quint32(p[0]) << 16) | (quint32(p[1]) << 8) | quint32(p[2]);
}

inline quint32 be32(const unsigned char *p)
{
    return (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
        | (quint32(p[2]) << 8) | quint32(p[3]);
}

inline quint64 be64(const unsigned char *p)
{
    return (quint64(be32(p)) << 32) | quint64(be32(p + 4));
}

inline quint32 le32(const unsigned char *p)
{
    return quint32(p[0]) | (quint32(p[1]) << 8)
        | (quint32(p[2]) << 16) | (quint32(p[3]) << 24);
}

inline bool readSynchsafe32(const unsigned char *p, quint32 &out)
{
    if ((p[0] | p[1] | p[2] | p[3]) & 0x80u)
        return false;
    out = (quint32(p[0]) << 21) | (quint32(p[1]) << 14)
        | (quint32(p[2]) << 7) | quint32(p[3]);
    return true;
}

inline bool readExact(QIODevice &dev, qint64 fileSize, qint64 offset,
                      qint64 len, QByteArray &out)
{
    if (offset < 0 || len < 0 || offset > fileSize || len > fileSize - offset)
        return false;
    if (dev.pos() != offset && !dev.seek(offset))
        return false;
    out = dev.read(len);
    return out.size() == len;
}

inline bool readExactBuf(QIODevice &dev, qint64 fileSize, qint64 offset,
                         qint64 len, unsigned char *buf)
{
    if (offset < 0 || len < 0 || offset > fileSize || len > fileSize - offset)
        return false;
    if (dev.pos() != offset && !dev.seek(offset))
        return false;
    return dev.read(reinterpret_cast<char *>(buf), len) == len;
}

inline bool containsCaseInsensitive(const QByteArray &haystack,
                                    const char *needle)
{
    const QByteArray low = haystack.toLower();
    return low.contains(needle);
}

inline bool mimeRejected(const QByteArray &mime)
{
    if (mime == "-->")
        return true;
    return containsCaseInsensitive(mime, "svg");
}

inline int pictureTypePriority(quint32 pictureType)
{
    // ID3v2 / FLAC: 3 is Cover (front), 4 is Cover (back), 6 is Media.
    if (pictureType == 3)
        return 3;
    if (pictureType == 4 || pictureType == 6 || pictureType == 0)
        return 2;
    return 1;
}

inline void addFileCandidate(std::vector<Candidate> &out, int priority,
                             qint64 offset, qint64 length)
{
    if (length <= 0 || length > kMaxCoverBytes || offset < 0)
        return;
    if (int(out.size()) >= kMaxCandidates * 4)
        return;
    out.push_back({ priority, offset, length, {} });
}

inline void addMemoryCandidate(std::vector<Candidate> &out, int priority,
                               QByteArray data, qint64 &bufferedBytes)
{
    if (data.isEmpty() || data.size() > kMaxCoverBytes)
        return;
    if (bufferedBytes + data.size() > kMaxCoverBytes * 2)
        return;
    if (int(out.size()) >= kMaxCandidates * 4)
        return;
    bufferedBytes += data.size();
    out.push_back({ priority, -1, data.size(), std::move(data) });
}

// --- MP4 / M4A / MOV (moov / [udta /] meta / ilst / covr / data) ------------

struct Mp4Box {
    qint64 offset = 0;
    qint64 payload = 0;
    qint64 size = 0;
    char type[4] = {};
};

inline bool readMp4Box(QIODevice &dev, qint64 fileSize, qint64 offset,
                       qint64 limit, Mp4Box &out)
{
    if (offset < 0 || limit > fileSize || offset > limit || limit - offset < 8)
        return false;
    unsigned char hdr[16];
    if (!readExactBuf(dev, fileSize, offset, 8, hdr))
        return false;
    quint64 size = be32(hdr);
    qint64 headerLen = 8;
    if (size == 1) {
        if (limit - offset < 16)
            return false;
        if (!readExactBuf(dev, fileSize, offset + 8, 8, hdr + 8))
            return false;
        size = be64(hdr + 8);
        headerLen = 16;
    } else if (size == 0) {
        size = quint64(limit - offset);
    }
    const quint64 available = quint64(limit - offset);
    if (size < quint64(headerLen) || size > available)
        return false;
    out.offset = offset;
    out.payload = offset + headerLen;
    out.size = qint64(size);
    std::memcpy(out.type, hdr + 4, 4);
    return true;
}

inline bool mp4TypeIs(const Mp4Box &box, const char *fourcc)
{
    return std::memcmp(box.type, fourcc, 4) == 0;
}

inline bool isPrintableFourcc(const char type[4])
{
    for (int i = 0; i < 4; ++i) {
        const unsigned char c = static_cast<unsigned char>(type[i]);
        if (c < 0x20 || c > 0x7E)
            return false;
    }
    return true;
}

inline bool isKnownTopLevelMp4Box(const Mp4Box &box)
{
    static const char *const kTop[] = {
        "ftyp", "moov", "mdat", "free", "skip", "wide", "pnot", "uuid", "meta"
    };
    for (const char *t : kTop) {
        if (mp4TypeIs(box, t))
            return true;
    }
    return false;
}

inline void scanMp4Covr(QIODevice &dev, qint64 fileSize, qint64 start,
                        qint64 end, int depth, int &steps,
                        std::vector<Candidate> &out)
{
    if (depth >= kMaxDepth)
        return;
    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        Mp4Box box;
        if (!readMp4Box(dev, fileSize, pos, end, box))
            break;
        const qint64 next = box.offset + box.size;
        if (mp4TypeIs(box, "data")) {
            const qint64 payloadSize = next - box.payload;
            // iTunes data atom: 4-byte type indicator + 4-byte locale + bytes.
            if (payloadSize > 8 && payloadSize - 8 <= kMaxCoverBytes)
                addFileCandidate(out, 3, box.payload + 8, payloadSize - 8);
        }
        pos = next;
    }
}

inline void scanMp4Ilst(QIODevice &dev, qint64 fileSize, qint64 start,
                        qint64 end, int depth, int &steps,
                        std::vector<Candidate> &out)
{
    if (depth >= kMaxDepth)
        return;
    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        Mp4Box box;
        if (!readMp4Box(dev, fileSize, pos, end, box))
            break;
        const qint64 next = box.offset + box.size;
        if (mp4TypeIs(box, "covr"))
            scanMp4Covr(dev, fileSize, box.payload, next, depth + 1, steps, out);
        pos = next;
    }
}

inline void scanMp4Meta(QIODevice &dev, qint64 fileSize, qint64 start,
                        qint64 end, int depth, int &steps,
                        std::vector<Candidate> &out)
{
    if (depth >= kMaxDepth || end - start < 8)
        return;
    // ISO-BMFF `meta` is a FullBox (4-byte version+flags before children);
    // QuickTime `meta` omits those 4 bytes. Probe both safely.
    qint64 childrenStart = -1;
    if (end - start >= 12) {
        unsigned char vf[4];
        Mp4Box probe;
        if (readExactBuf(dev, fileSize, start, 4, vf)
            && vf[0] == 0 && vf[1] == 0 && vf[2] == 0 && vf[3] == 0
            && readMp4Box(dev, fileSize, start + 4, end, probe)
            && isPrintableFourcc(probe.type)) {
            childrenStart = start + 4;
        }
    }
    if (childrenStart < 0) {
        Mp4Box probe;
        if (readMp4Box(dev, fileSize, start, end, probe)
            && isPrintableFourcc(probe.type)) {
            childrenStart = start;
        }
    }
    if (childrenStart < 0)
        return;
    qint64 pos = childrenStart;
    while (pos < end && ++steps <= kMaxSteps) {
        Mp4Box box;
        if (!readMp4Box(dev, fileSize, pos, end, box))
            break;
        const qint64 next = box.offset + box.size;
        if (mp4TypeIs(box, "ilst"))
            scanMp4Ilst(dev, fileSize, box.payload, next, depth + 1, steps, out);
        pos = next;
    }
}

inline void scanMp4Udta(QIODevice &dev, qint64 fileSize, qint64 start,
                        qint64 end, int depth, int &steps,
                        std::vector<Candidate> &out)
{
    if (depth >= kMaxDepth)
        return;
    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        Mp4Box box;
        if (!readMp4Box(dev, fileSize, pos, end, box))
            break;
        const qint64 next = box.offset + box.size;
        if (mp4TypeIs(box, "meta"))
            scanMp4Meta(dev, fileSize, box.payload, next, depth + 1, steps, out);
        pos = next;
    }
}

inline void scanMp4Moov(QIODevice &dev, qint64 fileSize, qint64 start,
                        qint64 end, int depth, int &steps,
                        std::vector<Candidate> &out)
{
    if (depth >= kMaxDepth)
        return;
    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        Mp4Box box;
        if (!readMp4Box(dev, fileSize, pos, end, box))
            break;
        const qint64 next = box.offset + box.size;
        if (mp4TypeIs(box, "udta"))
            scanMp4Udta(dev, fileSize, box.payload, next, depth + 1, steps, out);
        else if (mp4TypeIs(box, "meta"))
            scanMp4Meta(dev, fileSize, box.payload, next, depth + 1, steps, out);
        pos = next;
    }
}

inline bool parseMp4(QIODevice &dev, qint64 fileSize,
                     std::vector<Candidate> &out)
{
    Mp4Box first;
    if (!readMp4Box(dev, fileSize, 0, fileSize, first)
        || !isKnownTopLevelMp4Box(first))
        return false;
    int steps = 0;
    qint64 pos = 0;
    while (pos < fileSize && ++steps <= kMaxSteps) {
        Mp4Box box;
        if (!readMp4Box(dev, fileSize, pos, fileSize, box))
            break;
        const qint64 next = box.offset + box.size;
        if (mp4TypeIs(box, "moov"))
            scanMp4Moov(dev, fileSize, box.payload, next, 1, steps, out);
        pos = next;
    }
    return true;
}

// --- ID3v2 (APIC in v2.3/v2.4, PIC in v2.2) ---------------------------------

inline QByteArray deunsync(const QByteArray &in)
{
    QByteArray out;
    out.reserve(in.size());
    for (qsizetype i = 0; i < in.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(in.at(i));
        out.append(char(c));
        if (c == 0xFF && i + 1 < in.size()
            && static_cast<unsigned char>(in.at(i + 1)) == 0x00) {
            ++i;
        }
    }
    return out;
}

inline qsizetype skipNullTerminated(const QByteArray &buf, qsizetype pos,
                                    unsigned char encoding)
{
    if (encoding == 1 || encoding == 2) {
        for (qsizetype i = pos; i + 1 < buf.size(); i += 2) {
            if (buf.at(i) == '\0' && buf.at(i + 1) == '\0')
                return i + 2;
        }
        return -1;
    }
    const qsizetype nul = buf.indexOf('\0', pos);
    return nul >= 0 ? nul + 1 : -1;
}

inline bool parseApicHeader(const QByteArray &head, bool isV22,
                            int &priorityOut, qsizetype &imageOffsetOut)
{
    if (head.size() < (isV22 ? 6 : 4))
        return false;
    const unsigned char encoding = static_cast<unsigned char>(head.at(0));
    if (encoding > 3)
        return false;
    qsizetype pos = 1;
    QByteArray mime;
    if (isV22) {
        mime = head.mid(1, 3);
        pos = 4;
    } else {
        const qsizetype nul = head.indexOf('\0', 1);
        if (nul < 0 || nul - 1 > 256)
            return false;
        mime = head.mid(1, nul - 1);
        pos = nul + 1;
    }
    if (mimeRejected(mime))
        return false;
    if (pos >= head.size())
        return false;
    const unsigned char picType = static_cast<unsigned char>(head.at(pos));
    ++pos;
    const qsizetype afterDesc = skipNullTerminated(head, pos, encoding);
    if (afterDesc < 0)
        return false;
    priorityOut = pictureTypePriority(picType);
    imageOffsetOut = afterDesc;
    return true;
}

inline bool isId3FrameId(const unsigned char *p, int len)
{
    for (int i = 0; i < len; ++i) {
        const unsigned char c = p[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
            return false;
    }
    return true;
}

// Returns the byte offset immediately after the ID3v2 tag if one was present,
// else 0 (allowing a FLAC file with a prepended ID3v2 tag to be checked too).
inline qint64 parseId3v2(QIODevice &dev, qint64 fileSize,
                         std::vector<Candidate> &out, qint64 &bufferedBytes)
{
    if (fileSize < 10)
        return 0;
    unsigned char hdr[10];
    if (!readExactBuf(dev, fileSize, 0, 10, hdr))
        return 0;
    if (std::memcmp(hdr, "ID3", 3) != 0)
        return 0;
    const unsigned char verMajor = hdr[3];
    const unsigned char verMinor = hdr[4];
    const unsigned char flags = hdr[5];
    if (verMajor < 2 || verMajor > 4 || verMinor == 0xFF)
        return 0;
    quint32 tagSize = 0;
    if (!readSynchsafe32(hdr + 6, tagSize) || tagSize == 0)
        return 0;
    if (qint64(tagSize) > fileSize - 10)
        return 0;

    const qint64 tagEnd = 10 + qint64(tagSize);
    const qint64 scanEnd = std::min(tagEnd, qint64(10) + kMaxMetadataScanBytes);
    qint64 pos = 10;

    if ((flags & 0x40) && verMajor >= 3) {
        unsigned char ext[4];
        if (pos + 4 > scanEnd || !readExactBuf(dev, fileSize, pos, 4, ext))
            return tagEnd;
        quint32 extSize = 0;
        if (verMajor == 4) {
            if (!readSynchsafe32(ext, extSize) || extSize < 6
                || qint64(extSize) > scanEnd - pos)
                return tagEnd;
            pos += qint64(extSize);
        } else {
            extSize = be32(ext);
            if (qint64(extSize) > scanEnd - (pos + 4))
                return tagEnd;
            pos += 4 + qint64(extSize);
        }
    }

    int steps = 0;
    const bool tagUnsync = (flags & 0x80) != 0;
    while (pos < scanEnd && ++steps <= kMaxSteps) {
        if (verMajor == 2) {
            if (scanEnd - pos < 6)
                break;
            unsigned char fhdr[6];
            if (!readExactBuf(dev, fileSize, pos, 6, fhdr))
                break;
            if (fhdr[0] == 0)
                break;
            if (!isId3FrameId(fhdr, 3))
                break;
            const quint32 frameSize = be24(fhdr + 3);
            const qint64 frameStart = pos + 6;
            if (frameSize == 0 || qint64(frameSize) > tagEnd - frameStart)
                break;
            pos = frameStart + qint64(frameSize);
            if (std::memcmp(fhdr, "PIC", 3) != 0)
                continue;
            if (qint64(frameSize) > kMaxCoverBytes + 4096)
                continue;
            if (tagUnsync) {
                QByteArray raw;
                if (!readExact(dev, fileSize, frameStart, qint64(frameSize), raw))
                    continue;
                raw = deunsync(raw);
                int prio = 0;
                qsizetype imgOff = 0;
                if (parseApicHeader(raw, true, prio, imgOff)
                    && imgOff < raw.size()) {
                    addMemoryCandidate(out, prio, raw.mid(imgOff), bufferedBytes);
                }
            } else {
                const qint64 headLen = std::min<qint64>(frameSize, 4096);
                QByteArray head;
                if (!readExact(dev, fileSize, frameStart, headLen, head))
                    continue;
                int prio = 0;
                qsizetype imgOff = 0;
                if (parseApicHeader(head, true, prio, imgOff)
                    && qint64(imgOff) < qint64(frameSize)) {
                    addFileCandidate(out, prio, frameStart + qint64(imgOff),
                                     qint64(frameSize) - qint64(imgOff));
                }
            }
            continue;
        }

        if (scanEnd - pos < 10)
            break;
        unsigned char fhdr[10];
        if (!readExactBuf(dev, fileSize, pos, 10, fhdr))
            break;
        if (fhdr[0] == 0)
            break;
        if (!isId3FrameId(fhdr, 4))
            break;
        quint32 frameSize = 0;
        if (verMajor == 4) {
            if (!readSynchsafe32(fhdr + 4, frameSize))
                break;
        } else {
            frameSize = be32(fhdr + 4);
        }
        const qint64 frameStart = pos + 10;
        if (frameSize == 0 || qint64(frameSize) > tagEnd - frameStart)
            break;
        pos = frameStart + qint64(frameSize);
        if (std::memcmp(fhdr, "APIC", 4) != 0)
            continue;

        const unsigned char fmtFlags = fhdr[9];
        qint64 extraSkip = 0;
        bool frameUnsync = false;
        if (verMajor == 3) {
            if (fmtFlags & 0xC0) // compressed or encrypted
                continue;
            if (fmtFlags & 0x20) // grouping identity
                extraSkip = 1;
            frameUnsync = tagUnsync;
        } else {
            if (fmtFlags & 0x0C) // compressed or encrypted
                continue;
            if (fmtFlags & 0x40) // grouping identity
                extraSkip += 1;
            if (fmtFlags & 0x01) // data length indicator
                extraSkip += 4;
            frameUnsync = tagUnsync || ((fmtFlags & 0x02) != 0);
        }
        if (extraSkip >= qint64(frameSize)
            || qint64(frameSize) - extraSkip > kMaxCoverBytes + 4096)
            continue;

        const qint64 bodyStart = frameStart + extraSkip;
        const qint64 bodyLen = qint64(frameSize) - extraSkip;
        if (frameUnsync) {
            QByteArray raw;
            if (!readExact(dev, fileSize, bodyStart, bodyLen, raw))
                continue;
            raw = deunsync(raw);
            int prio = 0;
            qsizetype imgOff = 0;
            if (parseApicHeader(raw, false, prio, imgOff)
                && imgOff < raw.size()) {
                addMemoryCandidate(out, prio, raw.mid(imgOff), bufferedBytes);
            }
        } else {
            const qint64 headLen = std::min<qint64>(bodyLen, 4096);
            QByteArray head;
            if (!readExact(dev, fileSize, bodyStart, headLen, head))
                continue;
            int prio = 0;
            qsizetype imgOff = 0;
            if (parseApicHeader(head, false, prio, imgOff)
                && qint64(imgOff) < bodyLen) {
                addFileCandidate(out, prio, bodyStart + qint64(imgOff),
                                 bodyLen - qint64(imgOff));
            }
        }
    }
    return tagEnd;
}

// --- FLAC PICTURE block (shared with Ogg/Opus METADATA_BLOCK_PICTURE) -------

inline bool parseFlacPictureBlockBytes(const QByteArray &block,
                                       int &priorityOut,
                                       QByteArray &imageOut)
{
    if (block.size() < 32)
        return false;
    const auto *p = reinterpret_cast<const unsigned char *>(block.constData());
    const qsizetype total = block.size();
    const quint32 picType = be32(p);
    const quint32 mimeLen = be32(p + 4);
    if (quint64(mimeLen) > quint64(total - 32) || mimeLen > 256)
        return false;
    const QByteArray mime(block.constData() + 8, qsizetype(mimeLen));
    if (mimeRejected(mime))
        return false;
    qsizetype off = 8 + qsizetype(mimeLen);
    if (total - off < 24)
        return false;
    const quint32 descLen = be32(p + off);
    off += 4;
    if (quint64(descLen) > quint64(total - off - 20))
        return false;
    off += qsizetype(descLen);
    // Skip width, height, color depth, indexed colors (4 x uint32).
    off += 16;
    const quint32 dataLen = be32(p + off);
    off += 4;
    if (dataLen == 0 || quint64(dataLen) > quint64(kMaxCoverBytes)
        || quint64(dataLen) > quint64(total - off))
        return false;
    priorityOut = pictureTypePriority(picType);
    imageOut = block.mid(off, qsizetype(dataLen));
    return true;
}

inline bool parseFlacPictureFromFile(QIODevice &dev, qint64 fileSize,
                                     qint64 blockStart, qint64 blockLen,
                                     std::vector<Candidate> &out)
{
    if (blockLen < 32 || blockLen > kMaxCoverBytes + 4096)
        return false;
    unsigned char hdr[8];
    if (!readExactBuf(dev, fileSize, blockStart, 8, hdr))
        return false;
    const quint32 picType = be32(hdr);
    const quint32 mimeLen = be32(hdr + 4);
    if (qint64(mimeLen) > blockLen - 32 || mimeLen > 256)
        return false;
    QByteArray mime;
    if (!readExact(dev, fileSize, blockStart + 8, qint64(mimeLen), mime))
        return false;
    if (mimeRejected(mime))
        return false;
    qint64 rel = 8 + qint64(mimeLen);
    unsigned char u32[4];
    if (!readExactBuf(dev, fileSize, blockStart + rel, 4, u32))
        return false;
    const quint32 descLen = be32(u32);
    rel += 4;
    if (qint64(descLen) > blockLen - rel - 20)
        return false;
    rel += qint64(descLen) + 16;
    if (!readExactBuf(dev, fileSize, blockStart + rel, 4, u32))
        return false;
    const quint32 dataLen = be32(u32);
    rel += 4;
    if (dataLen == 0 || qint64(dataLen) > kMaxCoverBytes
        || qint64(dataLen) > blockLen - rel)
        return false;
    addFileCandidate(out, pictureTypePriority(picType),
                     blockStart + rel, qint64(dataLen));
    return true;
}

inline bool parseFlac(QIODevice &dev, qint64 fileSize, qint64 flacOffset,
                      std::vector<Candidate> &out)
{
    if (flacOffset < 0 || fileSize - flacOffset < 8)
        return false;
    unsigned char magic[4];
    if (!readExactBuf(dev, fileSize, flacOffset, 4, magic)
        || std::memcmp(magic, "fLaC", 4) != 0)
        return false;
    qint64 pos = flacOffset + 4;
    int steps = 0;
    while (pos + 4 <= fileSize && ++steps <= kMaxSteps) {
        unsigned char bhdr[4];
        if (!readExactBuf(dev, fileSize, pos, 4, bhdr))
            break;
        const bool isLast = (bhdr[0] & 0x80) != 0;
        const unsigned char blockType = bhdr[0] & 0x7F;
        const quint32 blockLen = be24(bhdr + 1);
        if (blockType == 127)
            break;
        const qint64 blockStart = pos + 4;
        if (qint64(blockLen) > fileSize - blockStart)
            break;
        if (blockType == 6)
            parseFlacPictureFromFile(dev, fileSize, blockStart,
                                     qint64(blockLen), out);
        pos = blockStart + qint64(blockLen);
        if (isLast)
            break;
    }
    return true;
}

// --- Ogg Vorbis / Opus (METADATA_BLOCK_PICTURE in comment header) -----------

inline void parseVorbisComments(const QByteArray &packet, qsizetype prefixLen,
                                std::vector<Candidate> &out,
                                qint64 &bufferedBytes)
{
    const qsizetype total = packet.size();
    if (total < prefixLen + 8)
        return;
    const auto *p = reinterpret_cast<const unsigned char *>(packet.constData());
    qsizetype off = prefixLen;
    const quint32 vendorLen = le32(p + off);
    off += 4;
    if (quint64(vendorLen) > quint64(total - off - 4))
        return;
    off += qsizetype(vendorLen);
    const quint32 count = le32(p + off);
    off += 4;
    const quint32 limit = std::min<quint32>(count, kMaxSteps);
    static constexpr qsizetype kKeyLen = 23; // "METADATA_BLOCK_PICTURE="
    for (quint32 i = 0; i < limit && total - off >= 4; ++i) {
        const quint32 len = le32(p + off);
        off += 4;
        if (quint64(len) > quint64(total - off))
            break;
        if (qsizetype(len) > kKeyLen
            && qstrnicmp(packet.constData() + off, "METADATA_BLOCK_PICTURE=",
                         size_t(kKeyLen)) == 0) {
            const qsizetype b64Len = qsizetype(len) - kKeyLen;
            if (b64Len > 0 && b64Len <= kMaxOggPacketBytes) {
                const QByteArray decoded = QByteArray::fromBase64(
                    QByteArray::fromRawData(packet.constData() + off + kKeyLen,
                                            b64Len));
                int prio = 0;
                QByteArray image;
                if (parseFlacPictureBlockBytes(decoded, prio, image))
                    addMemoryCandidate(out, prio, std::move(image),
                                       bufferedBytes);
            }
        }
        off += qsizetype(len);
    }
}

inline bool parseOgg(QIODevice &dev, qint64 fileSize,
                     std::vector<Candidate> &out, qint64 &bufferedBytes)
{
    if (fileSize < 27)
        return false;
    unsigned char hdr[27];
    if (!readExactBuf(dev, fileSize, 0, 27, hdr)
        || std::memcmp(hdr, "OggS", 4) != 0)
        return false;

    enum class StreamKind { Unknown, Vorbis, Opus };
    StreamKind kind = StreamKind::Unknown;
    quint32 targetSerial = 0;
    bool haveSerial = false;
    int packetIndex = 0;
    QByteArray idPacket;
    QByteArray commentPacket;
    bool commentDone = false;

    qint64 pos = 0;
    int steps = 0;
    while (pos < fileSize && !commentDone && ++steps <= kMaxSteps) {
        if (fileSize - pos < 27 || !readExactBuf(dev, fileSize, pos, 27, hdr))
            break;
        if (std::memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0)
            break;
        const quint32 serial = le32(hdr + 14);
        const int numSegments = int(hdr[26]);
        const qint64 segStart = pos + 27;
        if (fileSize - segStart < numSegments)
            break;
        unsigned char segTable[255];
        if (numSegments > 0
            && !readExactBuf(dev, fileSize, segStart, numSegments, segTable))
            break;
        qint64 bodySize = 0;
        for (int i = 0; i < numSegments; ++i)
            bodySize += segTable[i];
        const qint64 bodyStart = segStart + numSegments;
        if (bodySize > fileSize - bodyStart)
            break;
        const qint64 nextPage = bodyStart + bodySize;

        if (!haveSerial) {
            targetSerial = serial;
            haveSerial = true;
        }
        if (serial != targetSerial) {
            pos = nextPage;
            continue;
        }

        qint64 segOffset = bodyStart;
        for (int i = 0; i < numSegments; ++i) {
            const int segLen = int(segTable[i]);
            if (packetIndex == 0) {
                const qint64 take = std::min<qint64>(segLen, 64 - idPacket.size());
                if (take > 0) {
                    QByteArray chunk;
                    if (!readExact(dev, fileSize, segOffset, take, chunk))
                        return true;
                    idPacket.append(chunk);
                }
            } else if (packetIndex == 1) {
                if (commentPacket.size() + segLen > kMaxOggPacketBytes)
                    return true;
                if (segLen > 0) {
                    QByteArray chunk;
                    if (!readExact(dev, fileSize, segOffset, segLen, chunk))
                        return true;
                    commentPacket.append(chunk);
                }
            }
            segOffset += segLen;
            if (segLen < 255) {
                if (packetIndex == 0) {
                    if (idPacket.startsWith("\x01vorbis"))
                        kind = StreamKind::Vorbis;
                    else if (idPacket.startsWith("OpusHead"))
                        kind = StreamKind::Opus;
                    else
                        return true;
                } else if (packetIndex == 1) {
                    commentDone = true;
                    break;
                }
                ++packetIndex;
            }
        }
        pos = nextPage;
    }

    if (!commentDone)
        return true;
    if (kind == StreamKind::Vorbis && commentPacket.startsWith("\x03vorbis"))
        parseVorbisComments(commentPacket, 7, out, bufferedBytes);
    else if (kind == StreamKind::Opus && commentPacket.startsWith("OpusTags"))
        parseVorbisComments(commentPacket, 8, out, bufferedBytes);
    return true;
}

// --- Matroska / WebM (EBML -> Segment -> [SeekHead ->] Attachments) ---------

struct EbmlElement {
    quint32 id = 0;
    qint64 payload = 0;
    qint64 size = 0;
    bool unknownSize = false;
};

inline bool readEbmlVint(QIODevice &dev, qint64 fileSize, qint64 pos,
                         qint64 limit, int maxBytes, bool keepMarker,
                         quint64 &valueOut, bool &allOnesOut,
                         qint64 &nextPosOut)
{
    if (pos < 0 || limit > fileSize || pos >= limit)
        return false;
    unsigned char first = 0;
    if (!readExactBuf(dev, fileSize, pos, 1, &first) || first == 0)
        return false;
    int len = 1;
    unsigned char mask = 0x80;
    while (len <= maxBytes && (first & mask) == 0) {
        mask >>= 1;
        ++len;
    }
    if (len > maxBytes || limit - pos < len)
        return false;
    unsigned char raw[8];
    raw[0] = first;
    if (len > 1 && !readExactBuf(dev, fileSize, pos + 1, len - 1, raw + 1))
        return false;
    quint64 v = keepMarker ? quint64(raw[0]) : quint64(raw[0] & (mask - 1));
    for (int i = 1; i < len; ++i)
        v = (v << 8) | quint64(raw[i]);
    const quint64 maxVal = (len == 8)
        ? ((quint64(1) << 56) - 1)
        : ((quint64(1) << (7 * len)) - 1);
    allOnesOut = !keepMarker && (v == maxVal);
    valueOut = v;
    nextPosOut = pos + len;
    return true;
}

inline bool readEbmlElement(QIODevice &dev, qint64 fileSize, qint64 pos,
                            qint64 limit, bool allowUnknownSize,
                            EbmlElement &out)
{
    quint64 idVal = 0;
    bool unusedOnes = false;
    qint64 afterId = 0;
    if (!readEbmlVint(dev, fileSize, pos, limit, 4, true,
                      idVal, unusedOnes, afterId))
        return false;
    quint64 sizeVal = 0;
    bool unknown = false;
    qint64 payload = 0;
    if (!readEbmlVint(dev, fileSize, afterId, limit, 8, false,
                      sizeVal, unknown, payload))
        return false;
    if (unknown) {
        if (!allowUnknownSize)
            return false;
        out.id = quint32(idVal);
        out.payload = payload;
        out.size = limit - payload;
        out.unknownSize = true;
        return true;
    }
    if (sizeVal > quint64(limit - payload))
        return false;
    out.id = quint32(idVal);
    out.payload = payload;
    out.size = qint64(sizeVal);
    out.unknownSize = false;
    return true;
}

inline quint64 readUnsignedBe(const QByteArray &bytes)
{
    quint64 v = 0;
    for (char c : bytes)
        v = (v << 8) | quint64(static_cast<unsigned char>(c));
    return v;
}

inline int matroskaCoverPriority(const QByteArray &fileName)
{
    const QByteArray low = fileName.toLower();
    if (low == "cover" || low.startsWith("cover."))
        return 3;
    if (low.contains("cover") || low.contains("folder") || low.contains("front"))
        return 2;
    return 1;
}

inline void parseMatroskaAttachedFile(QIODevice &dev, qint64 fileSize,
                                      qint64 start, qint64 end, int &steps,
                                      std::vector<Candidate> &out)
{
    QByteArray fileName;
    QByteArray mimeType;
    qint64 dataOffset = -1;
    qint64 dataSize = 0;

    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        EbmlElement elem;
        if (!readEbmlElement(dev, fileSize, pos, end, false, elem))
            break;
        const qint64 next = elem.payload + elem.size;
        if (elem.id == 0x466E) { // FileName
            if (elem.size <= 512)
                readExact(dev, fileSize, elem.payload, elem.size, fileName);
        } else if (elem.id == 0x4660) { // FileMimeType
            if (elem.size <= 128)
                readExact(dev, fileSize, elem.payload, elem.size, mimeType);
        } else if (elem.id == 0x465C) { // FileData
            if (elem.size > 0 && elem.size <= kMaxCoverBytes) {
                dataOffset = elem.payload;
                dataSize = elem.size;
            }
        }
        pos = next;
    }

    if (dataOffset < 0 || dataSize <= 0)
        return;
    if (mimeRejected(mimeType))
        return;
    if (!mimeType.isEmpty()
        && !mimeType.toLower().startsWith("image/"))
        return;
    addFileCandidate(out, matroskaCoverPriority(fileName), dataOffset, dataSize);
}

inline void parseMatroskaAttachments(QIODevice &dev, qint64 fileSize,
                                     qint64 start, qint64 end, int &steps,
                                     std::vector<Candidate> &out)
{
    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        EbmlElement elem;
        if (!readEbmlElement(dev, fileSize, pos, end, false, elem))
            break;
        const qint64 next = elem.payload + elem.size;
        if (elem.id == 0x61A7) // AttachedFile
            parseMatroskaAttachedFile(dev, fileSize, elem.payload, next,
                                      steps, out);
        pos = next;
    }
}

inline void parseMatroskaSeekHead(QIODevice &dev, qint64 fileSize,
                                  qint64 start, qint64 end,
                                  qint64 segmentStart, qint64 segmentEnd,
                                  int &steps, qint64 &attachmentsHintOut)
{
    if (end - start > 256 * 1024)
        return;
    qint64 pos = start;
    while (pos < end && ++steps <= kMaxSteps) {
        EbmlElement seek;
        if (!readEbmlElement(dev, fileSize, pos, end, false, seek))
            break;
        const qint64 nextSeek = seek.payload + seek.size;
        if (seek.id == 0x4DBB) { // Seek
            quint64 seekId = 0;
            bool haveId = false;
            quint64 seekPos = 0;
            bool havePos = false;
            qint64 sp = seek.payload;
            while (sp < nextSeek && ++steps <= kMaxSteps) {
                EbmlElement field;
                if (!readEbmlElement(dev, fileSize, sp, nextSeek, false, field))
                    break;
                if (field.id == 0x53AB && field.size >= 1 && field.size <= 4) {
                    QByteArray b;
                    if (readExact(dev, fileSize, field.payload, field.size, b)) {
                        seekId = readUnsignedBe(b);
                        haveId = true;
                    }
                } else if (field.id == 0x53AC && field.size >= 1
                           && field.size <= 8) {
                    QByteArray b;
                    if (readExact(dev, fileSize, field.payload, field.size, b)) {
                        seekPos = readUnsignedBe(b);
                        havePos = true;
                    }
                }
                sp = field.payload + field.size;
            }
            if (haveId && havePos && seekId == 0x1941A469
                && seekPos <= quint64(segmentEnd - segmentStart)) {
                attachmentsHintOut = segmentStart + qint64(seekPos);
            }
        }
        pos = nextSeek;
    }
}

inline bool parseMatroska(QIODevice &dev, qint64 fileSize,
                          std::vector<Candidate> &out)
{
    if (fileSize < 12)
        return false;
    unsigned char magic[4];
    if (!readExactBuf(dev, fileSize, 0, 4, magic))
        return false;
    if (magic[0] != 0x1A || magic[1] != 0x45
        || magic[2] != 0xDF || magic[3] != 0xA3)
        return false;

    EbmlElement ebmlHdr;
    if (!readEbmlElement(dev, fileSize, 0, fileSize, false, ebmlHdr)
        || ebmlHdr.id != 0x1A45DFA3)
        return false;

    EbmlElement segment;
    const qint64 segElemPos = ebmlHdr.payload + ebmlHdr.size;
    if (!readEbmlElement(dev, fileSize, segElemPos, fileSize, true, segment)
        || segment.id != 0x18538067)
        return false;

    const qint64 segStart = segment.payload;
    const qint64 segEnd = segment.payload + segment.size;
    qint64 attachmentsHint = -1;
    bool parsedAttachments = false;
    int steps = 0;
    qint64 pos = segStart;
    while (pos < segEnd && ++steps <= kMaxSteps) {
        EbmlElement elem;
        if (!readEbmlElement(dev, fileSize, pos, segEnd, true, elem))
            break;
        if (elem.id == 0x114D9B74 && !elem.unknownSize) { // SeekHead
            parseMatroskaSeekHead(dev, fileSize, elem.payload,
                                  elem.payload + elem.size,
                                  segStart, segEnd, steps, attachmentsHint);
        } else if (elem.id == 0x1941A469 && !elem.unknownSize) { // Attachments
            parseMatroskaAttachments(dev, fileSize, elem.payload,
                                     elem.payload + elem.size, steps, out);
            parsedAttachments = true;
            break;
        } else if (elem.id == 0x1F43B675) { // Cluster
            if (attachmentsHint >= 0)
                break;
            if (elem.unknownSize)
                break;
        } else if (elem.unknownSize) {
            break;
        }
        pos = elem.payload + elem.size;
    }

    if (!parsedAttachments && attachmentsHint >= segStart
        && attachmentsHint < segEnd) {
        EbmlElement att;
        if (readEbmlElement(dev, fileSize, attachmentsHint, segEnd, false, att)
            && att.id == 0x1941A469) {
            parseMatroskaAttachments(dev, fileSize, att.payload,
                                     att.payload + att.size, steps, out);
        }
    }
    return true;
}

} // namespace detail

inline QImage decodeCoverImage(const QByteArray &raw, int maxEdge)
{
    if (raw.isEmpty() || raw.size() > kMaxCoverBytes)
        return {};
    const lightning::imagefmt::RasterFormat *sniffed =
        lightning::imagefmt::sniffRaster(raw);
    if (!sniffed)
        return {};
    QBuffer buffer;
    buffer.setData(raw);
    if (!buffer.open(QIODevice::ReadOnly))
        return {};
    QImageReader reader(&buffer, QByteArray(sniffed->qtFormat));
    reader.setAutoDetectImageFormat(false);
    reader.setAutoTransform(true);

    const QSize natural = reader.size();
    if (!natural.isValid() || natural.isEmpty())
        return {};
    QSize target = natural;
    if (maxEdge > 0 && (target.width() > maxEdge || target.height() > maxEdge))
        target = target.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio);
    target = imagemeta::decodeSizeWithinBudget(
        reader, target, imagemeta::kMediaPreviewDecodeBudgetBytes);
    if (!imagemeta::decodeFitsBudget(reader, target,
                                     imagemeta::kMediaPreviewDecodeBudgetBytes))
        return {};
    if (target.isValid() && !target.isEmpty() && target != natural)
        reader.setScaledSize(target);

    QImage image = reader.read();
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return {};
    if (maxEdge > 0 && (image.width() > maxEdge || image.height() > maxEdge))
        image = image.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio,
                             Qt::SmoothTransformation);
    return image;
}

inline ExtractedPoster encodeCoverPoster(const QImage &image, int maxEdge,
                                         int quality)
{
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return {};
    QImage scaled = image;
    if (maxEdge > 0 && (scaled.width() > maxEdge || scaled.height() > maxEdge))
        scaled = scaled.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
    const int qualities[] = { quality, 70, 55 };
    for (int q : qualities) {
        if (q > quality)
            continue;
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        buffer.open(QIODevice::WriteOnly);
        if (scaled.save(&buffer, "JPG", q) && !jpeg.isEmpty()
            && jpeg.size() <= kMaxPosterBytes) {
            return { std::move(jpeg), scaled.size() };
        }
    }
    return {};
}

inline QImage extractImage(QIODevice &dev, int maxEdge)
{
    const qint64 fileSize = dev.size();
    if (fileSize < 8)
        return {};

    std::vector<detail::Candidate> candidates;
    qint64 bufferedBytes = 0;

    if (const qint64 afterId3 = detail::parseId3v2(dev, fileSize, candidates,
                                                   bufferedBytes);
        afterId3 > 0) {
        if (candidates.empty())
            detail::parseFlac(dev, fileSize, afterId3, candidates);
    } else if (!detail::parseFlac(dev, fileSize, 0, candidates)
               && !detail::parseOgg(dev, fileSize, candidates, bufferedBytes)
               && !detail::parseMatroska(dev, fileSize, candidates)) {
        detail::parseMp4(dev, fileSize, candidates);
    }

    if (candidates.empty())
        return {};

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const detail::Candidate &a, const detail::Candidate &b) {
                         return a.priority > b.priority;
                     });

    int tried = 0;
    for (const detail::Candidate &c : candidates) {
        if (++tried > kMaxCandidates)
            break;
        QByteArray raw;
        if (!c.data.isEmpty()) {
            raw = c.data;
        } else if (!detail::readExact(dev, fileSize, c.offset, c.length, raw)) {
            continue;
        }
        QImage img = decodeCoverImage(raw, maxEdge);
        if (!img.isNull())
            return img;
    }
    return {};
}

inline QImage extractImageFromFile(const QString &filePath, int maxEdge)
{
    if (filePath.isEmpty())
        return {};
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return extractImage(file, maxEdge);
}

inline ExtractedPoster extractPosterFromFile(const QString &filePath,
                                             int maxEdge, int quality)
{
    const QImage image = extractImageFromFile(filePath, maxEdge);
    if (image.isNull())
        return {};
    return encodeCoverPoster(image, maxEdge, quality);
}

} // namespace lightning::coverart
