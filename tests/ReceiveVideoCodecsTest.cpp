#include <QtTest/QtTest>

#include "calls/ReceiveVideoCodecs.h"

using namespace lightning::calls;

class ReceiveVideoCodecsTest : public QObject
{
    Q_OBJECT

    static QStringList encodings(const QList<QByteArray> &present)
    {
        QStringList out;
        for (const ReceiveVideoCodec &codec : receivableVideoCodecs(
                 [&](const QByteArray &name) { return present.contains(name); }))
            out << codec.encoding;
        return out;
    }

    static QStringList encodings(const QList<QByteArray> &present, bool encrypted)
    {
        QStringList out;
        for (const ReceiveVideoCodec &codec : receivableVideoCodecs(
                 [&](const QByteArray &name) { return present.contains(name); },
                 encrypted))
            out << codec.encoding;
        return out;
    }

private Q_SLOTS:
    void aCodecIsOfferedOnlyWhenItsWholeChainExists()
    {
        const QList<QByteArray> base{"rtpvp8depay", "vp8dec"};
        QCOMPARE(encodings(base), QStringList{"VP8"});
        QCOMPARE(encodings(base + QList<QByteArray>{"rtpvp9depay", "vp9dec"}),
                 (QStringList{"VP8", "VP9"}));
        QCOMPARE(encodings(base + QList<QByteArray>{"rtpvp9depay", "avdec_vp9"}),
                 (QStringList{"VP8", "VP9"}));
        QCOMPARE(encodings(base + QList<QByteArray>{"rtph264depay", "h264parse",
                                                    "openh264dec", "rtpvp9depay",
                                                    "vp9dec"}),
                 (QStringList{"VP8", "H264", "VP9"}));

        QCOMPARE(encodings(base + QList<QByteArray>{"vp9dec"}), QStringList{"VP8"});
        QCOMPARE(encodings(base + QList<QByteArray>{"rtpvp9depay"}),
                 QStringList{"VP8"});
        QCOMPARE(encodings(base + QList<QByteArray>{"rtph264depay",
                                                    "avdec_h264"}),
                 QStringList{"VP8"});
    }

    void anEncryptedCallReceivesEveryCodecWhoseChainExists()
    {
        const QList<QByteArray> all{"rtpvp8depay", "vp8dec",
                                   "rtph264depay", "h264parse", "avdec_h264",
                                   "rtpvp9depay", "vp9dec"};
        QCOMPARE(encodings(all, true), (QStringList{"VP8", "H264", "VP9"}));
        QCOMPARE(encodings(all + QList<QByteArray>{"avdec_vp9"}, true),
                 (QStringList{"VP8", "H264", "VP9"}));
    }

    void anUnencryptedCallDoesNotReceiveVp9()
    {
        const QList<QByteArray> all{"rtpvp8depay", "vp8dec",
                                   "rtph264depay", "h264parse", "avdec_h264",
                                   "rtpvp9depay", "vp9dec"};
        QCOMPARE(encodings(all, false), (QStringList{"VP8", "H264"}));
        QCOMPARE(encodings({"rtpvp8depay", "vp8dec", "rtpvp9depay", "vp9dec"},
                           false),
                 QStringList{"VP8"});
    }

    void aMissingVp9FactoryDropsVp9OnAnEncryptedCall()
    {
        const QList<QByteArray> h264{"rtph264depay", "h264parse", "avdec_h264"};
        const QList<QByteArray> base = QList<QByteArray>{"rtpvp8depay", "vp8dec"}
            + h264;
        QCOMPARE(encodings(base + QList<QByteArray>{"vp9dec"}, true),
                 (QStringList{"VP8", "H264"}));
        QCOMPARE(encodings(base + QList<QByteArray>{"rtpvp9depay"}, true),
                 (QStringList{"VP8", "H264"}));
        QCOMPARE(encodings(base + QList<QByteArray>{"rtpvp9depay", "vp9dec"},
                           true),
                 (QStringList{"VP8", "H264", "VP9"}));
        QCOMPARE(encodings({"rtpvp8depay", "vp8dec"}, true),
                 QStringList{"VP8"});
    }

    void av1IsNeverReceivedOnAnyCall()
    {
        const QList<QByteArray> av1{"rtpav1depay", "av1parse", "dav1ddec",
                                   "av1dec", "avdec_av1"};
        const QList<QByteArray> base{"rtpvp8depay", "vp8dec",
                                    "rtph264depay", "h264parse", "avdec_h264",
                                    "rtpvp9depay", "vp9dec"};
        QCOMPARE(encodings(base + av1, true),
                 (QStringList{"VP8", "H264", "VP9"}));
        QCOMPARE(encodings(base + av1, false), (QStringList{"VP8", "H264"}));
        QCOMPARE(encodings(av1, true), QStringList{});
    }

    void aMissingDecoderIsNotTheSameShapeAsAnUnsupportedCodec()
    {
        QCOMPARE(unsupportedVideoReason({"video/VP8"}, {"VP8"}, true),
                 QString());
        QCOMPARE(unsupportedVideoCodec({"video/VP8"}, {"VP8"}, true),
                 QString());
        QCOMPARE(unsupportedVideoCodec(
                     {"video/H264"},
                     {"VP8"}, true),
                 QStringLiteral("H.264"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/H264"},
                     {"VP8"}, true),
                 QStringLiteral("missing_plugin"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/VP9"},
                     {"VP8"}, true),
                 QStringLiteral("missing_plugin"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/VP9"},
                     {"VP8"}, false),
                 QStringLiteral("unsupported_codec"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/AV1"},
                     {"VP8", "H264", "VP9"}, true),
                 QStringLiteral("unsupported_codec"));
        // AV1 comes first, but the pair must name the offer whose plugin is
        // actually absent.
        QCOMPARE(unsupportedVideoCodec(
                     {"video/AV1", "video/H264"},
                     {"VP8"}, true),
                 QStringLiteral("H.264"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/AV1", "video/H264"},
                     {"VP8"}, true),
                 QStringLiteral("missing_plugin"));
        QCOMPARE(unsupportedVideoCodec(
                     {"video/AV1", "video/H264"},
                     {}, true),
                 QStringLiteral("H.264"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/AV1", "video/H264"},
                     {}, true),
                 QStringLiteral("missing_plugin"));
        QCOMPARE(unsupportedVideoCodec(
                     {"video/AV1"},
                     {}, true),
                 QStringLiteral("AV1"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/AV1"},
                     {}, true),
                 QStringLiteral("unsupported_codec"));
        // Factories present, but the VP8-only override removed the codec from
        // what may be negotiated: that is not a missing decoder.
        QCOMPARE(unsupportedVideoCodec(
                     {"video/H264"},
                     {"VP8"}, {"VP8", "H264"}, true),
                 QStringLiteral("H.264"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/H264"},
                     {"VP8"}, {"VP8", "H264"}, true),
                 QStringLiteral("unsupported_codec"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/VP9"},
                     {"VP8"}, {"VP8", "VP9"}, true),
                 QStringLiteral("unsupported_codec"));
        QCOMPARE(unsupportedVideoReason(
                     {"video/H264"},
                     {"VP8"}, {"VP8"}, true),
                 QStringLiteral("missing_plugin"));
        QCOMPARE(unsupportedVideoReason({}, {"VP8"}, true), QString());
        QCOMPARE(unsupportedVideoReason({}, {}, true), QString());
    }

    void av1IsNeverOfferedEvenWithAWholeChain()
    {
        QCOMPARE(encodings({"rtpvp8depay", "vp8dec", "rtpav1depay", "dav1ddec",
                            "av1dec", "avdec_av1", "av1parse"}),
                 QStringList{"VP8"});
    }

    void aChainNamesTheDecoderThatExists()
    {
        const auto codecs = receivableVideoCodecs([](const QByteArray &name) {
            return name == "rtpvp8depay" || name == "vp8dec"
                || name == "rtpvp9depay" || name == "avdec_vp9";
        });
        QCOMPARE(codecs.size(), 2);
        for (const ReceiveVideoCodec &codec : codecs)
            QVERIFY2(codec.chain.startsWith(QLatin1String("rtp"))
                         && codec.chain.section(QLatin1Char(' '), 0, 0)
                                .endsWith(QLatin1String("depay")),
                     qPrintable(codec.chain));
        QCOMPARE(codecs[0].chain,
                 QStringLiteral("rtpvp8depay name=recvdepay request-keyframe=true "
                                "wait-for-keyframe=true ! vp8dec name=videodec "));
        QVERIFY(!codecs[0].encryptedWhole);
        QCOMPARE(codecs[1].chain,
                 QStringLiteral("rtpvp9depay name=recvdepay request-keyframe=true "
                                "wait-for-keyframe=true ! avdec_vp9 name=videodec "));
        QVERIFY(codecs[1].encryptedWhole);
    }

    void aTrackIsUnsupportedOnlyWhenNoneOfItsCodecsCanBeReceived()
    {
        const QStringList receivable{"VP8", "H264", "VP9"};
        QCOMPARE(unsupportedVideoCodec({"video/AV1"}, receivable),
                 QStringLiteral("AV1"));
        QCOMPARE(unsupportedVideoCodec({"video/av1"}, receivable),
                 QStringLiteral("AV1"));
        QCOMPARE(unsupportedVideoCodec({"video/H264"}, {"VP8"}),
                 QStringLiteral("H.264"));
        QCOMPARE(unsupportedVideoCodec({"video/VP9", "video/VP8"}, {"VP8"}),
                 QString());
        QCOMPARE(unsupportedVideoCodec({"video/VP9"}, receivable), QString());
        QCOMPARE(unsupportedVideoCodec({}, receivable), QString());
        QCOMPARE(unsupportedVideoCodec({QString()}, receivable), QString());
    }

    void onlyTheEBitEndsAVp9Frame()
    {
        const unsigned char end[] = {0x04};
        const unsigned char middle[] = {0xfb};
        QVERIFY(vp9PayloadEndsFrame(end, 1));
        QVERIFY(!vp9PayloadEndsFrame(middle, 1));
        QVERIFY(!vp9PayloadEndsFrame(end, 0));
        QVERIFY(!vp9PayloadEndsFrame(nullptr, 1));
    }
};

QTEST_APPLESS_MAIN(ReceiveVideoCodecsTest)
#include "ReceiveVideoCodecsTest.moc"
