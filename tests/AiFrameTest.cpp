#include "ai/runtime/AiFrame.h"

#include <QJsonObject>
#include <QtTest>

using lightning::ai::runtime::Frame;
using lightning::ai::runtime::FrameReader;
using lightning::ai::runtime::encodeFrame;

namespace {

void appendU32(QByteArray &out, quint32 value)
{
    out.append(char((value >> 24) & 0xff));
    out.append(char((value >> 16) & 0xff));
    out.append(char((value >> 8) & 0xff));
    out.append(char(value & 0xff));
}

QByteArray rawFrame(quint32 headerLength, const QByteArray &header,
                    quint32 payloadLength)
{
    QByteArray bytes;
    appendU32(bytes, headerLength);
    bytes.append(header);
    appendU32(bytes, payloadLength);
    return bytes;
}

} // namespace

class AiFrameTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void roundTrip_data();
    void roundTrip();
    void splitFeedingYieldsTheSameFrames();
    void oversizedHeaderFailsWithoutBuffering();
    void oversizedPayloadFailsWithoutAllocating();
    void malformedHeaderFails();
};

void AiFrameTest::roundTrip_data()
{
    QTest::addColumn<int>("payloadSize");
    QTest::newRow("empty-payload") << 0;
    QTest::newRow("one-megabyte") << 1024 * 1024;
}

void AiFrameTest::roundTrip()
{
    QFETCH(int, payloadSize);

    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("run"));
    header.insert(QStringLiteral("job"), 7);
    const QByteArray payload(payloadSize, 'x');

    const QByteArray wire = encodeFrame(header, payload);
    QVERIFY(!wire.isEmpty());

    FrameReader reader;
    reader.feed(wire);
    QVERIFY(!reader.failed());

    const std::optional<Frame> frame = reader.next();
    QVERIFY(frame.has_value());
    QCOMPARE(frame->header, header);
    QCOMPARE(frame->payload, payload);
    QVERIFY(!reader.next().has_value());
}

void AiFrameTest::splitFeedingYieldsTheSameFrames()
{
    const QByteArray first = encodeFrame({{QStringLiteral("op"), QStringLiteral("hello")}},
                                         QByteArrayLiteral("one"));
    const QByteArray second = encodeFrame({{QStringLiteral("op"), QStringLiteral("run")}},
                                          QByteArrayLiteral("two"));
    QVERIFY(!first.isEmpty());
    QVERIFY(!second.isEmpty());

    const QByteArray wire = first + second;
    FrameReader reader;
    QList<Frame> frames;
    for (int i = 0; i < wire.size(); ++i) {
        reader.feed(wire.mid(i, 1));
        while (auto frame = reader.next())
            frames.append(*frame);
    }

    QVERIFY(!reader.failed());
    QCOMPARE(frames.size(), 2);
    QCOMPARE(frames.at(0).payload, QByteArrayLiteral("one"));
    QCOMPARE(frames.at(1).payload, QByteArrayLiteral("two"));
    QCOMPARE(frames.at(0).header.value(QStringLiteral("op")).toString(),
             QStringLiteral("hello"));
    QCOMPARE(frames.at(1).header.value(QStringLiteral("op")).toString(),
             QStringLiteral("run"));
}

void AiFrameTest::oversizedHeaderFailsWithoutBuffering()
{
    QByteArray wire;
    appendU32(wire, quint32(64 * 1024 + 1));
    wire.append(QByteArray(1024 * 1024, 'x'));

    FrameReader reader;
    reader.feed(wire);
    QVERIFY(reader.failed());
    QVERIFY(reader.bufferedBytes() < 1024 * 1024);
    QVERIFY(!reader.next().has_value());
}

void AiFrameTest::oversizedPayloadFailsWithoutAllocating()
{
    const QByteArray header = QByteArrayLiteral("{\"op\":\"run\"}");
    const quint32 payloadLength = quint32(256u * 1024u * 1024u + 1u);
    const QByteArray wire = rawFrame(quint32(header.size()), header, payloadLength);

    FrameReader reader;
    reader.feed(wire);
    QVERIFY(reader.failed());
    QVERIFY(reader.bufferedBytes() < 1024 * 1024);
}

void AiFrameTest::malformedHeaderFails()
{
    QByteArray wire;
    appendU32(wire, 1);
    wire.append('{');
    appendU32(wire, 0);

    FrameReader reader;
    reader.feed(wire);
    QVERIFY(reader.failed());
}

QTEST_GUILESS_MAIN(AiFrameTest)
#include "AiFrameTest.moc"
