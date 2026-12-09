#pragma once

// Moving-image fixtures from the libavif and libjxl test data (BSD-2-Clause
// and BSD-3-Clause). Embedding them keeps the tests independent of a-file
// path and of an encoder.

#include <QByteArray>

#include <cstring>

namespace animatedfixtures {

inline QByteArray animatedAvif()
{
    return QByteArray::fromBase64(
        "AAAALGZ0eXBhdmlzAAAAAGF2aWZhdmlzbXNmMWlzbzhtaWYxbWlhZk1BMUIAAADybWV0YQAA"
        "AAAAAAAoaGRscgAAAAAAAAAAcGljdAAAAAAAAAAAAAAAAGxpYmF2aWYAAAAADnBpdG0AAAAA"
        "AAEAAAAeaWxvYwAAAABEAAABAAEAAAABAAAD/wAAACcAAAAoaWluZgAAAAAAAQAAABppbmZl"
        "AgAAAAABAABhdjAxQ29sb3IAAAAAamlwcnAAAABLaXBjbwAAABRpc3BlAAAAAAAAAJYAAACW"
        "AAAAEHBpeGkAAAAAAwgICAAAAAxhdjFDgQAMAAAAABNjb2xybmNseAABAA0ABoAAAAAXaXBt"
        "YQAAAAAAAAABAAEEAQKDBAAAAtltb292AAAAeG12aGQBAAAAAAAAAOEeaPkAAAAA4R5o+QAA"
        "AB4AAAAAAAAABQABAAABAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAA"
        "AAAAAEAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABAAACWXRyYWsAAABodGtoZAEA"
        "AAEAAAAA4R5o+QAAAADhHmj5AAAAAQAAAAAAAAAAAAAABQAAAAAAAAAAAAAAAAAAAAAAAQAA"
        "AAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAEAAAAAAlgAAAJYAAAAAACxlZHRzAAAAJGVs"
        "c3QBAAAAAAAAAQAAAAAAAAAFAAAAAAAAAAAAAQAAAAABvW1kaWEAAAAsbWRoZAEAAAAAAAAA"
        "4R5o+QAAAADhHmj5AAAAHgAAAAAAAAAFVcQAAAAAAChoZGxyAAAAAAAAAABwaWN0AAAAAAAA"
        "AAAAAAAAbGliYXZpZgAAAAFhbWluZgAAABR2bWhkAAAAAQAAAAAAAAAAAAAAJGRpbmYAAAAc"
        "ZHJlZgAAAAAAAAABAAAADHVybCAAAAABAAABIXN0YmwAAACVc3RzZAAAAAAAAAABAAAAhWF2"
        "MDEAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAAAlgCWAEgAAABIAAAAAAAAAAEKQU9NIENvZGlu"
        "ZwAAAAAAAAAAAAAAAAAAAAAAAAAAAAAY//8AAAAMYXYxQ4EADAAAAAATY29scm5jbHgAAQAN"
        "AAaAAAAAEGNjc3QAAAAAfAAAAAAAABhzdHRzAAAAAAAAAAEAAAAFAAAAAQAAABxzdHNjAAAA"
        "AAAAAAEAAAABAAAABQAAAAEAAAAoc3RzegAAAAAAAAAAAAAABQAAACcAAABxAAAABQAAAB4A"
        "AAAZAAAAFHN0Y28AAAAAAAAAAQAAA/8AAAAUc3RzcwAAAAAAAAABAAAAAQAAANxtZGF0EgAK"
        "DgAAAAO8rKm18iAhoNCAMhMQAIOAAACAAAAA68WmLgwN0VFAEgAyIygE4EAAACNDMAAAQAAE"
        "AAAI5GaQkUd/bswFI5vBHMZ0y37gMiMoAuCAAACjRMAAAEgABAAAJmbJSe35/O0RIFSFz19J"
        "mBBbIDIjMAPCAACBRoyAAACQAAgAHzrN8rMpo3C2RLHZWpMfPFZgFMQSABoBqBIAMhowBkQJ"
        "gAFGjIAAAJAACAAzocBgRoYgfc/0/BIAMhUwCAARMAFGjIAAAJAACACzLt4uzyA=");
}

inline QByteArray animatedJxl()
{
    return QByteArray::fromBase64(
        "/wp4AmIIArAmCJAAAAAPaTBLAACAAADMB0soMd2M9cFnMDuvEBAQOAICAkqygEgkQpnxZ/J3"
        "cfNd5FmmVeGO6IjYGGOMJGXhFsYYr7LhsL6A8AAAlAkAxo7sDCNY4ychjsBv9r6Ggj75aTdL"
        "v3jcDamgEA53I7CZzPYAesB4clKVBpp3XCQMxyk4gv74gcHHDsiEikXH5VSfhsUpAWyVVosY"
        "P2EDamKmng0vCZHULfDKGS/QFqSqDiCsM05EoUfY01UwwJRcpAxABC9/GI6B0Jv/ad5CeXAk"
        "Z+nInMHrzzbGysrJre/uj+fzMXrjX3cUOklccb7SgSCyauQ4t+hCQaLqFBSdHyq0LQrbo+AJ"
        "lZlndSIqpL6F7uj7H0rkDWdgtw06WNL9FTd8No2QYgwm8hEP8MGOwYfzuxzq1hIPMP5PftgY"
        "Uj8QuXYkq3ekrjqyzdWEFxQA3Yd1hlzsQyqZiH4tjLJAfHZQOPjMeK20/WQizwMpqD32CncQ"
        "WHTlH/PETmRUVqsXPG0MTcmQ1eSo1jFBDCAaw9NHgZXEFWkbW6Q4BELD3mFwPDD3iNlyemYZ"
        "KbbM/7SazisWNf0WV+H/7XzKs33j3x0QTThtnKHRMCzWJBUTmIlCMDmphVIbD/9nkv7hUFRk"
        "0tgO6dZTElXpzoHtOKo0m4OUUqtqHVuAgWYRi+VJ6N8dfZdkRbEIkJAARQYaIpFkAgD4AEsS"
        "hQIFiHBuG2OwvLuACACOOs8KdUcCMRuvPX6qSctq8H7Pm0I5A1+5rf1L2GSEYmsZ/VI+0xXH"
        "y7N4AKgDCJCQYEEGVCLRLAEAAAIAXAFLEoUCBQA1yYkxTv4FZACIaJcScNgSeADk4gHgyJPR"
        "4PUaRUV+zcAqfp3+4nw7q2YP8XZQDHIMRPEccb3+00/dgCcgGxnw/5FaQAnDk5JpbgWj0zkO"
        "Pl0IkJAARQY3IpFkAQAsAUsShQIFiHCWFGOwmvkLyADg+8ULaRMQ/qJSRZbLmABbNcsHLjCp"
        "T5UH7v0EywWHChcfNLsKmJsIjQhHaWadgROz3LxL4/AGKuJNBQ==");
}

// The fixture's sample table runs at 30 fps, which the backdrop pacing rule
// refuses. Rewriting that one delta keeps the same decoded frames and makes a
// calm sequence for the paths that check pacing.
inline QByteArray avifWithFrameDelay(int delta)
{
    QByteArray bytes = animatedAvif();
    const qsizetype type = bytes.indexOf("stts");
    if (type < 4)
        return bytes;
    const qsizetype box = type - 4;
    const auto u32 = [&bytes](qsizetype at) {
        return quint32(static_cast<unsigned char>(bytes.at(at))) << 24
            | quint32(static_cast<unsigned char>(bytes.at(at + 1))) << 16
            | quint32(static_cast<unsigned char>(bytes.at(at + 2))) << 8
            | quint32(static_cast<unsigned char>(bytes.at(at + 3)));
    };
    if (box + 24 > bytes.size() || u32(box) < 24)
        return bytes;
    const qsizetype deltaAt = box + 20;
    bytes[deltaAt] = char((delta >> 24) & 0xff);
    bytes[deltaAt + 1] = char((delta >> 16) & 0xff);
    bytes[deltaAt + 2] = char((delta >> 8) & 0xff);
    bytes[deltaAt + 3] = char(delta & 0xff);
    return bytes;
}

// The fixture's animation header declares 100 ticks per second. Switching
// its denominator selector from Val(1) to Val(1001) keeps every following bit
// in place and turns a one-tick frame into a calm one.
inline QByteArray jxlWithSlowAnimation()
{
    QByteArray bytes = animatedJxl();
    const int selectorBit = 52;
    const int byte = selectorBit / 8;
    bytes[byte] = char(static_cast<unsigned char>(bytes.at(byte))
                       | (1u << (selectorBit % 8)));
    const int next = selectorBit + 1;
    bytes[next / 8] = char(static_cast<unsigned char>(bytes.at(next / 8))
                           & ~(1u << (next % 8)));
    return bytes;
}

inline void appendBe32(QByteArray &out, quint32 value)
{
    out.append(char((value >> 24) & 0xff));
    out.append(char((value >> 16) & 0xff));
    out.append(char((value >> 8) & 0xff));
    out.append(char(value & 0xff));
}

inline void appendBe64(QByteArray &out, quint64 value)
{
    appendBe32(out, quint32(value >> 32));
    appendBe32(out, quint32(value & 0xffffffffu));
}

inline QByteArray box(const char *type, const QByteArray &payload)
{
    QByteArray out;
    appendBe32(out, quint32(8 + payload.size()));
    out.append(type, 4);
    out.append(payload);
    return out;
}

inline QByteArray extendedBox(const char *type, const QByteArray &payload)
{
    QByteArray out;
    appendBe32(out, 1);
    out.append(type, 4);
    appendBe64(out, quint64(16 + payload.size()));
    out.append(payload);
    return out;
}

inline QByteArray extendedBoxWithSize(const char *type, quint64 declared,
                                      const QByteArray &payload)
{
    QByteArray out;
    appendBe32(out, 1);
    out.append(type, 4);
    appendBe64(out, declared);
    out.append(payload);
    return out;
}

inline QByteArray extractBox(const QByteArray &container, const char *type)
{
    qsizetype at = 0;
    while (at + 8 <= container.size()) {
        const quint32 size = quint32(static_cast<unsigned char>(container.at(at))) << 24
            | quint32(static_cast<unsigned char>(container.at(at + 1))) << 16
            | quint32(static_cast<unsigned char>(container.at(at + 2))) << 8
            | quint32(static_cast<unsigned char>(container.at(at + 3)));
        if (size < 8 || at + qsizetype(size) > container.size())
            return {};
        if (std::memcmp(container.constData() + at + 4, type, 4) == 0)
            return container.mid(at, size);
        at += size;
    }
    return {};
}

inline QByteArray jxlContainer(const QByteArray &codestream,
                               const QByteArray &extraBoxes = QByteArray())
{
    QByteArray out;
    out.append(box("JXL ", QByteArray("\x0d\x0a\x87\x0a", 4)));
    out.append(box("ftyp", QByteArray("jxl \0\0\0\0jxl ", 12)));
    out.append(box("jxlc", codestream));
    out.append(extraBoxes);
    return out;
}

}
