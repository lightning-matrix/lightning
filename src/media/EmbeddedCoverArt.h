#pragma once

#include "media/ImageFormatSupport.h"
#include "media/ImageMetadataSize.h"

#include <QBuffer>
#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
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

inline constexpr qint64 kMaxCoverBytes = 8 * 1024 * 1024;
inline constexpr qint64 kMaxPosterBytes = 2 * 1024 * 1024;
inline constexpr qint64 kMaxOggPacketBytes = 11 * 1024 * 1024;
inline constexpr qint64 kMaxTotalBytesRead = 16 * 1024 * 1024;
inline constexpr qint64 kMaxParseMs = 250;
inline constexpr int kMaxDepth = 16;
inline constexpr int kMaxSteps = 1024;
inline constexpr int kMaxCandidates = 4;
inline constexpr int kMaxImageDimension = 16384;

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

struct Reader {
    QIODevice &dev;
    qint64 fileSize = 0;
    qint64 bytesRead = 0;
    int steps = 0;
    QElapsedTimer timer;

    Reader(QIODevice &d, qint64 size)
        : dev(d)
        , fileSize(size)
    {
        timer.start();
    }

    bool expired() const
    {
        return steps >= kMaxSteps || bytesRead >= kMaxTotalBytesRead
            || timer.elapsed() >= kMaxParseMs;
    }

    bool step()
    {
        if (expired())
            return false;
        ++steps;
        return true;
    }

    bool readExactBuf(qint64 offset, qint64 len, unsigned char *buf)
    {
        if (expired() || offset < 0 || len < 0 || offset > fileSize
            || len > fileSize - offset || len > kMaxTotalBytesRead - bytesRead)
            return false;
        if (len == 0)
            return true;
        if (dev.pos() != offset && !dev.seek(offset))
            return false;
        if (dev.pos() != offset)
            return false;
        bytesRead += len;
        return dev.read(reinterpret_cast<char *>(buf), len) == len;
    }

    bool readExact(qint64 offset, qint64 len, QByteArray &out)
    {
        if (expired() || offset < 0 || len < 0 || offset > fileSize
            || len > fileSize - offset || len > kMaxTotalBytesRead - bytesRead)
            return false;
        if (len == 0) {
            out.clear();
            return true;
        }
        if (dev.pos() != offset && !dev.seek(offset))
            return false;
        if (dev.pos() != offset)
            return false;
        bytesRead += len;
        out = dev.read(len);
        return out.size() == len;
    }
};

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

inline bool mimeRejected(const QByteArray &mime)
{
    return mime == "-->" || mime.toLower().contains("svg");
}

inline int pictureTypePriority(quint32 pictureType)
{
    if (pictureType == 3) // Cover (front)
        return 3;
    if (pictureType == 4 || pictureType == 6 || pictureType == 0)
        return 2;
    return 1;
}

inline void addFileCandidate(std::vector<Candidate> &out, int priority,
                             qint64 offset, qint64 length)
{
    if (offset < 0 || length <= 0 || length > kMaxCoverBytes)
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
    if (bufferedBytes > kMaxCoverBytes * 2 - data.size())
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

inline bool readMp4Box(Reader &r, qint64 offset, qint64 limit, Mp4Box &out)
{
    if (offset < 0 || limit > r.fileSize || offset > limit || limit - offset < 8)
        return false;
    unsigned char hdr[16];
    if (!r.readExactBuf(offset, 8, hdr))
        return false;
    quint64 size = be32(hdr);
    qint64 headerLen = 8;
    if (size == 1) {
        if (limit - offset < 16 || !r.readExactBuf(offset + 8, 8, hdr + 8))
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

template <typename Fn>
inline void scanMp4Children(Reader &r, qint64 start, qint64 end, int depth,
                            Fn &&onBox)
{
    if (depth >= kMaxDepth || start < 0 || end > r.fileSize || start >= end)
        return;
    qint64 pos = start;
    while (pos < end && r.step()) {
        Mp4Box box;
        if (!readMp4Box(r, pos, end, box))
            break;
        const qint64 next = box.offset + box.size;
        if (next <= pos || next > end)
            break;
        onBox(box, next);
        pos = next;
    }
}

inline void scanMp4Meta(Reader &r, qint64 start, qint64 end, int depth,
                        std::vector<Candidate> &out)
{
    if (depth >= kMaxDepth || end - start < 8)
        return;
    // ISO-BMFF `meta` has a 4-byte FullBox header; QuickTime `meta` omits it.
    qint64 childrenStart = -1;
    if (end - start >= 12) {
        unsigned char vf[4];
        Mp4Box probe;
        if (r.readExactBuf(start, 4, vf)
            && vf[0] == 0 && vf[1] == 0 && vf[2] == 0 && vf[3] == 0
            && readMp4Box(r, start + 4, end, probe)
            && isPrintableFourcc(probe.type)) {
            childrenStart = start + 4;
        }
    }
    if (childrenStart < 0) {
        Mp4Box probe;
        if (readMp4Box(r, start, end, probe) && isPrintableFourcc(probe.type))
            childrenStart = start;
    }
    if (childrenStart < 0)
        return;
    scanMp4Children(r, childrenStart, end, depth + 1, [&](const Mp4Box &box, qint64 next) {
        if (!mp4TypeIs(box, "ilst"))
            return;
        scanMp4Children(r, box.payload, next, depth + 2, [&](const Mp4Box &item, qint64 itemEnd) {
            if (!mp4TypeIs(item, "covr"))
                return;
            scanMp4Children(r, item.payload, itemEnd, depth + 3,
                            [&](const Mp4Box &data, qint64 dataEnd) {
                if (!mp4TypeIs(data, "data"))
                    return;
                const qint64 payloadSize = dataEnd - data.payload;
                // iTunes data atom: 4-byte type indicator + 4-byte locale + image.
                if (payloadSize > 8 && payloadSize - 8 <= kMaxCoverBytes)
                    addFileCandidate(out, 3, data.payload + 8, payloadSize - 8);
            });
        });
    });
}

inline bool parseMp4(Reader &r, std::vector<Candidate> &out)
{
    Mp4Box first;
    if (!readMp4Box(r, 0, r.fileSize, first))
        return false;
    static const char *const kTop[] = {
        "ftyp", "moov", "mdat", "free", "skip", "wide", "pnot", "uuid", "meta"
    };
    bool known = false;
    for (const char *t : kTop) {
        if (mp4TypeIs(first, t)) {
            known = true;
            break;
        }
    }
    if (!known)
        return false;
    scanMp4Children(r, 0, r.fileSize, 0, [&](const Mp4Box &box, qint64 next) {
        if (!mp4TypeIs(box, "moov"))
            return;
        scanMp4Children(r, box.payload, next, 1, [&](const Mp4Box &child, qint64 childEnd) {
            if (mp4TypeIs(child, "meta")) {
                scanMp4Meta(r, child.payload, childEnd, 2, out);
            } else if (mp4TypeIs(child, "udta")) {
                scanMp4Children(r, child.payload, childEnd, 2,
                                [&](const Mp4Box &u, qint64 uEnd) {
                    if (mp4TypeIs(u, "meta"))
                        scanMp4Meta(r, u.payload, uEnd, 3, out);
                });
            }
        });
    });
    return true;
}

// --- MP3 / ID3v2 (APIC in v2.3 / v2.4) --------------------------------------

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

inline bool parseApicHeader(const QByteArray &head, int &priorityOut,
                            qsizetype &imageOffsetOut)
{
    if (head.size() < 4)
        return false;
    const unsigned char encoding = static_cast<unsigned char>(head.at(0));
    if (encoding > 3)
        return false;
    const qsizetype nul = head.indexOf('\0', 1);
    if (nul < 0 || nul - 1 > 128)
        return false;
    if (mimeRejected(head.mid(1, nul - 1)))
        return false;
    const qsizetype typePos = nul + 1;
    if (typePos >= head.size())
        return false;
    const unsigned char picType = static_cast<unsigned char>(head.at(typePos));
    const qsizetype afterDesc = skipNullTerminated(head, typePos + 1, encoding);
    if (afterDesc < 0)
        return false;
    priorityOut = pictureTypePriority(picType);
    imageOffsetOut = afterDesc;
    return true;
}

inline bool isId3FrameId(const unsigned char *p)
{
    for (int i = 0; i < 4; ++i) {
        if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
            return false;
    }
    return true;
}

// Returns byte offset immediately after the ID3v2 tag if present, else 0.
inline qint64 parseId3v2(Reader &r, std::vector<Candidate> &out)
{
    unsigned char hdr[10];
    if (r.fileSize < 10 || !r.readExactBuf(0, 10, hdr)
        || std::memcmp(hdr, "ID3", 3) != 0)
        return 0;
    const unsigned char verMajor = hdr[3];
    const unsigned char flags = hdr[5];
    if ((verMajor != 3 && verMajor != 4) || hdr[4] == 0xFF)
        return 0;
    quint32 tagSize = 0;
    if (!readSynchsafe32(hdr + 6, tagSize) || tagSize == 0
        || qint64(tagSize) > r.fileSize - 10)
        return 0;

    const qint64 tagEnd = 10 + qint64(tagSize);
    if (flags & 0x80) // tag-level unsynchronisation not parsed
        return tagEnd;
    qint64 pos = 10;

    if (flags & 0x40) { // extended header
        unsigned char ext[4];
        if (tagEnd - pos < 4 || !r.readExactBuf(pos, 4, ext))
            return tagEnd;
        quint32 extSize = 0;
        if (verMajor == 4) {
            if (!readSynchsafe32(ext, extSize) || extSize < 6
                || qint64(extSize) > tagEnd - pos)
                return tagEnd;
            pos += qint64(extSize);
        } else {
            extSize = be32(ext);
            if (qint64(extSize) > tagEnd - (pos + 4))
                return tagEnd;
            pos += 4 + qint64(extSize);
        }
    }

    while (pos < tagEnd && r.step()) {
        if (tagEnd - pos < 10)
            break;
        unsigned char fhdr[10];
        if (!r.readExactBuf(pos, 10, fhdr) || fhdr[0] == 0
            || !isId3FrameId(fhdr))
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
        const qint64 next = frameStart + qint64(frameSize);
        if (next <= pos || next > tagEnd)
            break;
        pos = next;
        if (std::memcmp(fhdr, "APIC", 4) != 0)
            continue;

        const unsigned char fmtFlags = fhdr[9];
        qint64 extraSkip = 0;
        if (verMajor == 3) {
            if (fmtFlags & 0xC0) // compressed or encrypted
                continue;
            if (fmtFlags & 0x20) // grouping identity
                extraSkip = 1;
        } else {
            if (fmtFlags & 0x0E) // compressed, encrypted, or unsynchronised
                continue;
            if (fmtFlags & 0x40) // grouping identity
                extraSkip += 1;
            if (fmtFlags & 0x01) // data length indicator
                extraSkip += 4;
        }
        if (extraSkip >= qint64(frameSize))
            continue;
        const qint64 bodyStart = frameStart + extraSkip;
        const qint64 bodyLen = qint64(frameSize) - extraSkip;
        if (bodyLen > kMaxCoverBytes + 4096)
            continue;
        QByteArray head;
        if (!r.readExact(bodyStart, std::min<qint64>(bodyLen, 4096), head))
            continue;
        int prio = 0;
        qsizetype imgOff = 0;
        if (parseApicHeader(head, prio, imgOff) && qint64(imgOff) < bodyLen) {
            addFileCandidate(out, prio, bodyStart + qint64(imgOff),
                             bodyLen - qint64(imgOff));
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
    if (mimeLen > 128 || quint64(mimeLen) > quint64(total - 32))
        return false;
    if (mimeRejected(QByteArray(block.constData() + 8, qsizetype(mimeLen))))
        return false;
    qsizetype off = 8 + qsizetype(mimeLen);
    if (total - off < 24)
        return false;
    const quint32 descLen = be32(p + off);
    off += 4;
    if (quint64(descLen) > quint64(total - off - 20))
        return false;
    off += qsizetype(descLen) + 16; // skip description + width/height/depth/colors
    const quint32 dataLen = be32(p + off);
    off += 4;
    if (dataLen == 0 || quint64(dataLen) > quint64(kMaxCoverBytes)
        || quint64(dataLen) > quint64(total - off))
        return false;
    priorityOut = pictureTypePriority(picType);
    imageOut = block.mid(off, qsizetype(dataLen));
    return true;
}

inline bool parseFlacPictureFromFile(Reader &r, qint64 blockStart,
                                     qint64 blockLen,
                                     std::vector<Candidate> &out)
{
    if (blockLen < 32 || blockLen > kMaxCoverBytes + 4096)
        return false;
    unsigned char hdr[8];
    if (!r.readExactBuf(blockStart, 8, hdr))
        return false;
    const quint32 picType = be32(hdr);
    const quint32 mimeLen = be32(hdr + 4);
    if (mimeLen > 128 || quint64(mimeLen) > quint64(blockLen - 32))
        return false;
    QByteArray mime;
    if (!r.readExact(blockStart + 8, qint64(mimeLen), mime) || mimeRejected(mime))
        return false;
    qint64 rel = 8 + qint64(mimeLen);
    unsigned char u32[4];
    if (!r.readExactBuf(blockStart + rel, 4, u32))
        return false;
    const quint32 descLen = be32(u32);
    rel += 4;
    if (quint64(descLen) > quint64(blockLen - rel - 20))
        return false;
    rel += qint64(descLen) + 16;
    if (!r.readExactBuf(blockStart + rel, 4, u32))
        return false;
    const quint32 dataLen = be32(u32);
    rel += 4;
    if (dataLen == 0 || quint64(dataLen) > quint64(kMaxCoverBytes)
        || quint64(dataLen) > quint64(blockLen - rel))
        return false;
    addFileCandidate(out, pictureTypePriority(picType),
                     blockStart + rel, qint64(dataLen));
    return true;
}

inline bool parseFlac(Reader &r, qint64 flacOffset, std::vector<Candidate> &out)
{
    if (flacOffset < 0 || r.fileSize - flacOffset < 8)
        return false;
    unsigned char magic[4];
    if (!r.readExactBuf(flacOffset, 4, magic)
        || std::memcmp(magic, "fLaC", 4) != 0)
        return false;
    qint64 pos = flacOffset + 4;
    while (pos <= r.fileSize - 4 && r.step()) {
        unsigned char bhdr[4];
        if (!r.readExactBuf(pos, 4, bhdr))
            break;
        const bool isLast = (bhdr[0] & 0x80) != 0;
        const unsigned char blockType = bhdr[0] & 0x7F;
        const quint32 blockLen = be24(bhdr + 1);
        const qint64 blockStart = pos + 4;
        if (blockType == 127 || qint64(blockLen) > r.fileSize - blockStart)
            break;
        const qint64 next = blockStart + qint64(blockLen);
        if (next <= pos || next > r.fileSize)
            break;
        if (blockType == 6)
            parseFlacPictureFromFile(r, blockStart, qint64(blockLen), out);
        pos = next;
        if (isLast)
            break;
    }
    return true;
}

// --- Ogg Vorbis / Opus (METADATA_BLOCK_PICTURE in comment header) -----------

inline void parseVorbisComments(Reader &r, const QByteArray &packet,
                                qsizetype prefixLen,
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
    static constexpr qsizetype kKeyLen = 23; // "METADATA_BLOCK_PICTURE="
    for (quint32 i = 0; i < count && total - off >= 4 && r.step(); ++i) {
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
                if (decoded.size() <= kMaxCoverBytes + 4096
                    && parseFlacPictureBlockBytes(decoded, prio, image)) {
                    addMemoryCandidate(out, prio, std::move(image),
                                       bufferedBytes);
                }
            }
        }
        off += qsizetype(len);
    }
}

inline bool parseOgg(Reader &r, std::vector<Candidate> &out,
                     qint64 &bufferedBytes)
{
    unsigned char hdr[27];
    if (r.fileSize < 27 || !r.readExactBuf(0, 27, hdr)
        || std::memcmp(hdr, "OggS", 4) != 0)
        return false;

    enum class StreamKind { Unknown, Vorbis, Opus };
    StreamKind kind = StreamKind::Unknown;
    quint32 targetSerial = 0;
    bool haveSerial = false;
    int packetIndex = 0;
    QByteArray commentPacket;
    bool commentDone = false;

    qint64 pos = 0;
    while (pos < r.fileSize && !commentDone && r.step()) {
        if (r.fileSize - pos < 27 || !r.readExactBuf(pos, 27, hdr)
            || std::memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0)
            break;
        const unsigned char headerType = hdr[5];
        const quint32 serial = le32(hdr + 14);
        const int numSegments = int(hdr[26]);
        const qint64 segStart = pos + 27;
        if (r.fileSize - segStart < numSegments)
            break;
        unsigned char segTable[255];
        if (numSegments > 0 && !r.readExactBuf(segStart, numSegments, segTable))
            break;
        qint64 bodySize = 0;
        for (int i = 0; i < numSegments; ++i)
            bodySize += segTable[i];
        const qint64 bodyStart = segStart + numSegments;
        if (bodySize > r.fileSize - bodyStart)
            break;
        const qint64 nextPage = bodyStart + bodySize;
        if (nextPage <= pos || nextPage > r.fileSize)
            break;

        if (!haveSerial) {
            if ((headerType & 0x02) == 0) // first page must be BOS
                return true;
            targetSerial = serial;
            haveSerial = true;
        } else if (serial != targetSerial) {
            pos = nextPage;
            continue;
        } else if (packetIndex == 1 && !commentPacket.isEmpty()
                   && (headerType & 0x01) == 0) {
            // Expected continuation page for in-progress comment packet.
            return true;
        }

        qint64 segOffset = bodyStart;
        for (int i = 0; i < numSegments; ++i) {
            const int segLen = int(segTable[i]);
            if (packetIndex == 0) {
                // OpusHead (19 B) and Vorbis ID header (30 B) fit in one segment.
                if (segLen == 255)
                    return true;
                QByteArray idPacket;
                if (!r.readExact(segOffset, segLen, idPacket))
                    return true;
                if (idPacket.startsWith("\x01vorbis"))
                    kind = StreamKind::Vorbis;
                else if (idPacket.startsWith("OpusHead"))
                    kind = StreamKind::Opus;
                else
                    return true;
                packetIndex = 1;
            } else if (packetIndex == 1) {
                if (segLen > kMaxOggPacketBytes - commentPacket.size())
                    return true;
                if (segLen > 0) {
                    QByteArray chunk;
                    if (!r.readExact(segOffset, segLen, chunk))
                        return true;
                    commentPacket.append(chunk);
                }
                if (segLen < 255) {
                    commentDone = true;
                    break;
                }
            }
            segOffset += segLen;
        }
        pos = nextPage;
    }

    if (!commentDone)
        return true;
    if (kind == StreamKind::Vorbis && commentPacket.startsWith("\x03vorbis"))
        parseVorbisComments(r, commentPacket, 7, out, bufferedBytes);
    else if (kind == StreamKind::Opus && commentPacket.startsWith("OpusTags"))
        parseVorbisComments(r, commentPacket, 8, out, bufferedBytes);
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
    if (!natural.isValid() || natural.isEmpty()
        || natural.width() > kMaxImageDimension
        || natural.height() > kMaxImageDimension)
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
    if (dev.isSequential())
        return {};
    const qint64 fileSize = dev.size();
    if (fileSize < 8)
        return {};

    detail::Reader reader(dev, fileSize);
    std::vector<detail::Candidate> candidates;
    qint64 bufferedBytes = 0;

    if (const qint64 afterId3 = detail::parseId3v2(reader, candidates);
        afterId3 > 0) {
        if (candidates.empty())
            detail::parseFlac(reader, afterId3, candidates);
    } else if (!detail::parseFlac(reader, 0, candidates)
               && !detail::parseOgg(reader, candidates, bufferedBytes)) {
        detail::parseMp4(reader, candidates);
    }

    if (candidates.empty())
        return {};

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const detail::Candidate &a, const detail::Candidate &b) {
                         return a.priority > b.priority;
                     });

    int tried = 0;
    for (const detail::Candidate &c : candidates) {
        if (++tried > kMaxCandidates || reader.expired())
            break;
        QByteArray raw;
        if (!c.data.isEmpty()) {
            raw = c.data;
        } else if (!reader.readExact(c.offset, c.length, raw)) {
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
    const QFileInfo info(filePath);
    if (!info.isFile())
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
