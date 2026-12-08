#include "ai/AudioPcm.h"

#include <QAudioBuffer>
#include <QAudioFormat>
#include <QByteArray>
#include <QList>
#include <QString>
#include <QtEndian>
#include <QtTest>

#include <cmath>
#include <cstring>

using lightning::ai::Mono16kAccumulator;
using lightning::ai::toMono16k;

namespace {

constexpr double kPi = 3.14159265358979323846;

QAudioFormat formatFor(int sampleRate, int channels,
                       QAudioFormat::SampleFormat sampleFormat)
{
    QAudioFormat format;
    format.setSampleRate(sampleRate);
    format.setChannelCount(channels);
    format.setSampleFormat(sampleFormat);
    return format;
}

QByteArray stereoFloatSine(int sampleRate, int frames, double frequency,
                           double amplitude)
{
    const QAudioFormat format = formatFor(sampleRate, 2, QAudioFormat::Float);
    QByteArray data(frames * format.bytesPerFrame(), Qt::Uninitialized);
    auto *samples = reinterpret_cast<float *>(data.data());
    for (int frame = 0; frame < frames; ++frame) {
        const double value = amplitude
            * std::sin(2.0 * kPi * frequency * frame / double(sampleRate));
        samples[frame * 2] = float(value);
        samples[frame * 2 + 1] = float(value);
    }
    return data;
}

QByteArray monoInt16(int sampleRate, const QList<qint16> &values)
{
    const QAudioFormat format = formatFor(sampleRate, 1, QAudioFormat::Int16);
    QByteArray data(values.size() * format.bytesPerSample(), Qt::Uninitialized);
    for (qsizetype i = 0; i < values.size(); ++i)
        qToLittleEndian(values.at(i), data.data() + i * 2);
    return data;
}

double rmsOfS16(const QByteArray &pcm)
{
    const qsizetype count = pcm.size() / 2;
    if (count == 0)
        return 0.0;
    double sum = 0.0;
    for (qsizetype i = 0; i < count; ++i)
        sum += std::pow(double(qFromLittleEndian<qint16>(pcm.constData() + i * 2))
                            / 32768.0,
                        2.0);
    return std::sqrt(sum / double(count));
}

} // namespace

class AudioPcmTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void stereoFloat48kResamplesToMono16k()
    {
        const QAudioFormat format = formatFor(48000, 2, QAudioFormat::Float);
        const QByteArray input = stereoFloatSine(48000, 48000, 440.0, 0.5);
        const QAudioBuffer buffer(input, format);

        const QByteArray pcm = toMono16k(buffer);
        QVERIFY(!pcm.isEmpty());
        const qsizetype frames = pcm.size() / 2;
        QVERIFY2(std::abs(frames - 16000) <= 1,
                 qPrintable(QStringLiteral("frames=%1").arg(frames)));

        const double inputRms = 0.5 / std::sqrt(2.0);
        const double outputRms = rmsOfS16(pcm);
        QVERIFY(outputRms > 0.0);
        const double gainDb = 20.0 * std::log10(outputRms / inputRms);
        QVERIFY2(std::abs(gainDb) <= 1.0,
                 qPrintable(QStringLiteral("gain=%1 dB").arg(gainDb)));
    }

    void int16Mono16kPassesThroughUnchanged()
    {
        const QAudioFormat format = formatFor(16000, 1, QAudioFormat::Int16);
        const QList<qint16> values{ -32768, -1234, 0, 1234, 32767 };
        const QByteArray input = monoInt16(16000, values);
        const QAudioBuffer buffer(input, format);
        QCOMPARE(toMono16k(buffer), input);
    }

    void accumulatorKeepsFrameCountAcrossBuffers()
    {
        const QAudioFormat format = formatFor(48000, 2, QAudioFormat::Float);
        const QByteArray input = stereoFloatSine(48000, 48000, 440.0, 0.5);
        const qsizetype half = input.size() / 2;

        Mono16kAccumulator accumulator;
        accumulator.append(QAudioBuffer(input.left(half), format));
        accumulator.append(QAudioBuffer(input.mid(half), format));
        const QByteArray pcm = accumulator.finish();
        QVERIFY2(std::abs(pcm.size() / 2 - 16000) <= 1,
                 qPrintable(QStringLiteral("frames=%1").arg(pcm.size() / 2)));
    }

    void otherFormatsAreScaledToS16()
    {
        {
            const QAudioFormat format = formatFor(16000, 1, QAudioFormat::Int32);
            QByteArray input(4, Qt::Uninitialized);
            qToLittleEndian<qint32>(1073741824, input.data());
            const QByteArray pcm = toMono16k(QAudioBuffer(input, format));
            QCOMPARE(pcm.size(), qsizetype(2));
            QCOMPARE(qFromLittleEndian<qint16>(pcm.constData()), qint16(16384));
        }
        {
            const QAudioFormat format = formatFor(16000, 1, QAudioFormat::UInt8);
            QByteArray input(1, char(192));
            const QByteArray pcm = toMono16k(QAudioBuffer(input, format));
            QCOMPARE(pcm.size(), qsizetype(2));
            QCOMPARE(qFromLittleEndian<qint16>(pcm.constData()), qint16(16384));
        }
        {
            const QAudioFormat format = formatFor(16000, 1, QAudioFormat::Float);
            QByteArray input(4, Qt::Uninitialized);
            const float value = 0.25f;
            std::memcpy(input.data(), &value, sizeof(value));
            const QByteArray pcm = toMono16k(QAudioBuffer(input, format));
            QCOMPARE(pcm.size(), qsizetype(2));
            QCOMPARE(qFromLittleEndian<qint16>(pcm.constData()), qint16(8192));
        }
    }

    void invalidBufferProducesNothing()
    {
        QVERIFY(toMono16k(QAudioBuffer()).isEmpty());
        const QAudioFormat format = formatFor(0, 0, QAudioFormat::Unknown);
        QVERIFY(toMono16k(QAudioBuffer(QByteArrayLiteral("x"), format)).isEmpty());
    }
};

QTEST_GUILESS_MAIN(AudioPcmTest)
#include "AudioPcmTest.moc"
