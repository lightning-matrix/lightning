#include "ai/DictationAudioInput.h"
#include "ai/UtteranceSegmenter.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QSignalSpy>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

using lightning::ai::DictationAudioInput;
using lightning::ai::UtteranceSegmenter;

namespace {

constexpr double kPi = 3.14159265358979323846;

QByteArray silenceS16(int ms)
{
    return QByteArray(ms * UtteranceSegmenter::kSampleRate / 1000
                          * DictationAudioInput::kBytesPerSample,
                      '\0');
}

QByteArray toneS16(int ms, double amplitude, double frequency = 440.0)
{
    const int samples = ms * UtteranceSegmenter::kSampleRate / 1000;
    QByteArray out(samples * DictationAudioInput::kBytesPerSample, '\0');
    auto *dst = reinterpret_cast<qint16 *>(out.data());
    for (int i = 0; i < samples; ++i) {
        const double value =
            amplitude * std::sin(2.0 * kPi * frequency * i
                                 / UtteranceSegmenter::kSampleRate);
        dst[i] = static_cast<qint16>(
            std::lround(std::clamp(value, -1.0, 1.0) * 32767.0));
    }
    return out;
}

QByteArray noiseS16(int ms, double amplitude)
{
    const int samples = ms * UtteranceSegmenter::kSampleRate / 1000;
    QByteArray out(samples * DictationAudioInput::kBytesPerSample, '\0');
    auto *dst = reinterpret_cast<qint16 *>(out.data());
    quint32 state = 0x12345678u;
    for (int i = 0; i < samples; ++i) {
        state = state * 1664525u + 1013904223u;
        const double unit = double(state >> 8) / double(1u << 24);
        const double value = (unit * 2.0 - 1.0) * amplitude;
        dst[i] = static_cast<qint16>(std::lround(value * 32767.0));
    }
    return out;
}

QAudioFormat audioFormat(int sampleRate, int channels,
                         QAudioFormat::SampleFormat sampleFormat)
{
    QAudioFormat format;
    format.setSampleRate(sampleRate);
    format.setChannelCount(channels);
    format.setSampleFormat(sampleFormat);
    return format;
}

QAudioFormat s16Format()
{
    return audioFormat(16000, 1, QAudioFormat::Int16);
}

struct FakeCaptureState
{
    QAudioFormat format;
    std::function<void(const QByteArray &)> data;
    std::function<void()> failed;
    std::function<void(const QByteArray &)> retainedData;
    std::function<void()> retainedFailed;
    bool started = false;
    bool released = false;

    void deliver(const QByteArray &bytes)
    {
        if (data)
            data(bytes);
    }

    void fail()
    {
        const std::function<void()> callback = failed;
        if (callback)
            callback();
    }
};

class FakeCaptureStream final : public DictationAudioInput::CaptureStream
{
public:
    explicit FakeCaptureStream(std::shared_ptr<FakeCaptureState> state)
        : m_state(std::move(state))
    {
    }

    QAudioFormat format() const override { return m_state->format; }

    void start(std::function<void(const QByteArray &)> data,
               std::function<void()> failed) override
    {
        m_state->data = std::move(data);
        m_state->failed = std::move(failed);
        m_state->retainedData = m_state->data;
        m_state->retainedFailed = m_state->failed;
        m_state->started = true;
    }

    void stop() override
    {
        m_state->released = true;
        m_state->retainedData = m_state->data;
        m_state->retainedFailed = m_state->failed;
        m_state->data = nullptr;
        m_state->failed = nullptr;
    }

    bool released() const override { return m_state->released; }

private:
    std::shared_ptr<FakeCaptureState> m_state;
};

void drainEvents()
{
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    QCoreApplication::processEvents(QEventLoop::AllEvents);
}

} // namespace

class UtteranceSegmenterTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void silenceProducesNoUtterance()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(2000));

        QCOMPARE(ready.count(), 0);
        QVERIFY(!segmenter.inUtterance());
        QCOMPARE(segmenter.bufferedBytesForTest(), qint64(0));
    }

    void oneBurstBetweenSilencesProducesOneUtterance()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(400));
        segmenter.push(toneS16(1000, 0.3));
        segmenter.push(silenceS16(1000));

        QCOMPARE(ready.count(), 1);
        const QByteArray utterance = ready.at(0).at(0).toByteArray();
        const qint64 expected = 1000 * DictationAudioInput::kSampleRate
            / 1000 * DictationAudioInput::kBytesPerSample;
        QVERIFY(qAbs(utterance.size() - expected) <= 3200);
        QCOMPARE(segmenter.lastUtteranceEndMsForTest()
                     - segmenter.lastUtteranceStartMsForTest(),
                 qint64(1000));
    }

    void testClockDrivesUtteranceBounds()
    {
        UtteranceSegmenter segmenter;
        qint64 now = 100000;
        segmenter.setClockForTest([&now] {
            const qint64 value = now;
            now += UtteranceSegmenter::kFrameMs;
            return value;
        });
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(400));
        segmenter.push(toneS16(1000, 0.3));
        segmenter.push(silenceS16(1000));

        QCOMPARE(ready.count(), 1);
        QCOMPARE(segmenter.lastUtteranceStartMsForTest(), qint64(100400));
        QCOMPARE(segmenter.lastUtteranceEndMsForTest(), qint64(101400));
    }

    void continuousToneSplitsAtThirtySeconds()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(400));
        segmenter.push(toneS16(40000, 0.3));
        segmenter.push(silenceS16(1000));

        QCOMPARE(ready.count(), 2);
        const qint64 bytesPerSecond = DictationAudioInput::kSampleRate
            * DictationAudioInput::kBytesPerSample;
        QCOMPARE(ready.at(0).at(0).toByteArray().size(),
                 qsizetype(30 * bytesPerSecond));
        QVERIFY(qAbs(ready.at(1).at(0).toByteArray().size()
                     - qsizetype(10 * bytesPerSecond))
                <= 3200);
    }

    void noiseFloorAdaptsToSteadyBackground()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(noiseS16(2000, 0.01));
        QCOMPARE(ready.count(), 0);
        QVERIFY(!segmenter.inUtterance());

        segmenter.push(toneS16(1000, 0.3));
        segmenter.push(silenceS16(1000));

        QCOMPARE(ready.count(), 1);
        QVERIFY(qAbs(ready.at(0).at(0).toByteArray().size()
                     - qsizetype(32000))
                <= 3200);
    }

    void steadyBackgroundAboveBootstrapDoesNotStart()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(noiseS16(3000, 0.05));
        segmenter.push(silenceS16(1000));
        QCOMPARE(ready.count(), 0);

        segmenter.push(toneS16(1000, 0.3));
        segmenter.push(silenceS16(1000));
        QCOMPARE(ready.count(), 1);
    }

    void quietBackgroundAfterDigitalSilenceDoesNotStart()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(1000));
        for (int i = 0; i < 3; ++i) {
            segmenter.push(noiseS16(1000, 0.01));
            segmenter.push(silenceS16(800));
        }
        QCOMPARE(ready.count(), 0);

        segmenter.push(toneS16(1000, 0.3));
        segmenter.push(silenceS16(1000));
        QCOMPARE(ready.count(), 1);
    }

    void receiverResetDuringFirstUtteranceStopsOldChunk()
    {
        UtteranceSegmenter segmenter;
        int ready = 0;
        connect(&segmenter, &UtteranceSegmenter::utteranceReady, &segmenter,
                [&](const QByteArray &) {
                    ++ready;
                    if (ready == 1)
                        segmenter.reset();
                });

        QByteArray chunk;
        chunk += toneS16(1000, 0.3);
        chunk += silenceS16(1000);
        chunk += toneS16(1000, 0.3);
        chunk += silenceS16(1000);
        segmenter.push(chunk);

        QCOMPARE(ready, 1);
        QCOMPARE(segmenter.bufferedBytesForTest(), qint64(0));
        QVERIFY(!segmenter.inUtterance());
    }

    void receiverResetAtLimitDropsTheResumingFrame()
    {
        UtteranceSegmenter segmenter(2000);
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);
        connect(&segmenter, &UtteranceSegmenter::utteranceReady, &segmenter,
                &UtteranceSegmenter::reset);

        segmenter.push(toneS16(1900, 0.3));
        segmenter.push(silenceS16(200));
        segmenter.push(toneS16(20, 0.3));

        QCOMPARE(ready.count(), 1);
        QCOMPARE(segmenter.bufferedBytesForTest(), qint64(0));
    }

    void flushFinishesActiveUtterance()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(400));
        segmenter.push(toneS16(1000, 0.3));
        QCOMPARE(ready.count(), 0);

        segmenter.flush();

        QCOMPARE(ready.count(), 1);
        QCOMPARE(segmenter.bufferedBytesForTest(), qint64(0));
        QVERIFY(!segmenter.inUtterance());
    }

    void resetDropsBufferedAudio()
    {
        UtteranceSegmenter segmenter;
        QSignalSpy ready(&segmenter, &UtteranceSegmenter::utteranceReady);

        segmenter.push(silenceS16(400));
        segmenter.push(toneS16(500, 0.3));
        QVERIFY(segmenter.bufferedBytesForTest() > 0);

        segmenter.reset();

        QCOMPARE(segmenter.bufferedBytesForTest(), qint64(0));
        QCOMPARE(ready.count(), 0);
        QVERIFY(!segmenter.inUtterance());
    }

    void selectsRequestedCaptureFormatWhenSupported()
    {
        QAudioFormat selected;
        QVERIFY(DictationAudioInput::selectCaptureFormat(
            QAudioFormat(), [](const QAudioFormat &) { return true; },
            &selected));
        QCOMPARE(selected.sampleRate(), 16000);
        QCOMPARE(selected.channelCount(), 1);
        QCOMPARE(selected.sampleFormat(), QAudioFormat::Int16);
    }

    void fallsBackToDevicePreferredCaptureFormat()
    {
        const QAudioFormat preferred =
            audioFormat(48000, 2, QAudioFormat::Float);
        const auto supports = [](const QAudioFormat &format) {
            return format.sampleRate() == 48000
                && format.channelCount() == 2;
        };
        QAudioFormat selected;
        QVERIFY(DictationAudioInput::selectCaptureFormat(preferred, supports,
                                                         &selected));
        QCOMPARE(selected.sampleRate(), 48000);
        QCOMPARE(selected.channelCount(), 2);
        QCOMPARE(selected.sampleFormat(), QAudioFormat::Float);
    }

    void reportsNoUsableCaptureFormat()
    {
        QAudioFormat selected;
        QVERIFY(!DictationAudioInput::selectCaptureFormat(
            QAudioFormat(), [](const QAudioFormat &) { return false; },
            &selected));
    }

    void stopIsSynchronousAndRestartRejectsStaleCallbacks()
    {
        DictationAudioInput input;
        auto first = std::make_shared<FakeCaptureState>();
        first->format = s16Format();
        auto second = std::make_shared<FakeCaptureState>();
        second->format = s16Format();
        int streams = 0;
        input.setStreamFactoryForTest(
            [&](const QByteArray &, QString *) {
                ++streams;
                return std::make_unique<FakeCaptureStream>(
                    streams == 1 ? first : second);
            });
        QSignalSpy failed(&input, &DictationAudioInput::failed);
        QByteArray captured;
        connect(&input, &DictationAudioInput::pcm, this,
                [&captured](const QByteArray &bytes) { captured += bytes; });

        QVERIFY(input.start());
        QVERIFY(!input.start());
        QCOMPARE(streams, 1);
        QVERIFY(!input.released());

        input.stop();
        QVERIFY(first->released);
        QVERIFY(input.released());
        QVERIFY(!input.active());

        QVERIFY(input.start());
        QCOMPARE(streams, 2);
        QVERIFY(second->started);
        QVERIFY(!input.released());

        const qsizetype before = captured.size();
        first->retainedData(toneS16(100, 0.3));
        first->retainedFailed();
        QCOMPARE(captured.size(), before);
        QCOMPARE(failed.count(), 0);

        second->deliver(toneS16(100, 0.3));
        QVERIFY(captured.size() > before);

        input.stop();
        QVERIFY(second->released);
        QVERIFY(input.released());
        drainEvents();
    }

    void unsupportedCaptureFormatFailsWithoutLeakingStream()
    {
        DictationAudioInput input;
        auto state = std::make_shared<FakeCaptureState>();
        input.setStreamFactoryForTest(
            [state](const QByteArray &, QString *) {
                return std::make_unique<FakeCaptureStream>(state);
            });
        QSignalSpy failed(&input, &DictationAudioInput::failed);

        QVERIFY(!input.start());

        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(),
                 QStringLiteral("unsupported_format"));
        QVERIFY(!state->started);
        QVERIFY(state->released);
        QVERIFY(input.released());
        QCOMPARE(input.bufferedBytesForTest(), qint64(0));
    }

    void deviceFailureReleasesAndClearsBufferedAudio()
    {
        DictationAudioInput input;
        auto state = std::make_shared<FakeCaptureState>();
        state->format = s16Format();
        input.setStreamFactoryForTest(
            [state](const QByteArray &, QString *) {
                return std::make_unique<FakeCaptureStream>(state);
            });
        QSignalSpy failed(&input, &DictationAudioInput::failed);
        QByteArray captured;
        connect(&input, &DictationAudioInput::pcm, this,
                [&captured](const QByteArray &bytes) { captured += bytes; });

        QVERIFY(input.start());
        QVERIFY(state->started);
        state->deliver(QByteArray(1, '\0'));
        QCOMPARE(input.bufferedBytesForTest(), qint64(1));

        state->fail();
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(),
                 QStringLiteral("microphone_failed"));
        QVERIFY(input.released());
        drainEvents();

        QVERIFY(state->released);
        QCOMPARE(input.bufferedBytesForTest(), qint64(0));
        QVERIFY(captured.isEmpty());
    }

    void stopCancelsAndIgnoresLateAudio()
    {
        DictationAudioInput input;
        auto state = std::make_shared<FakeCaptureState>();
        state->format = s16Format();
        input.setStreamFactoryForTest(
            [state](const QByteArray &, QString *) {
                return std::make_unique<FakeCaptureStream>(state);
            });
        QByteArray captured;
        connect(&input, &DictationAudioInput::pcm, this,
                [&captured](const QByteArray &bytes) { captured += bytes; });

        QVERIFY(input.start());
        state->deliver(toneS16(100, 0.3));
        QVERIFY(!captured.isEmpty());

        input.stop();
        drainEvents();

        QVERIFY(state->released);
        QVERIFY(input.released());
        QCOMPARE(input.bufferedBytesForTest(), qint64(0));
        const qsizetype before = captured.size();
        state->deliver(toneS16(100, 0.3));
        QCOMPARE(captured.size(), before);
    }

    void convertsFloatStereo48kToMono16k()
    {
        DictationAudioInput input;
        auto state = std::make_shared<FakeCaptureState>();
        state->format = audioFormat(48000, 2, QAudioFormat::Float);
        input.setStreamFactoryForTest(
            [state](const QByteArray &, QString *) {
                return std::make_unique<FakeCaptureStream>(state);
            });
        QByteArray captured;
        connect(&input, &DictationAudioInput::pcm, this,
                [&captured](const QByteArray &bytes) { captured += bytes; });

        QVERIFY(input.start());
        QByteArray raw(48000 * 2 * int(sizeof(float)), '\0');
        auto *samples = reinterpret_cast<float *>(raw.data());
        for (int i = 0; i < 48000 * 2; ++i)
            samples[i] = 0.5f;
        state->deliver(raw);

        QCOMPARE(captured.size(), qsizetype(32000));
        const auto *out = reinterpret_cast<const qint16 *>(captured.constData());
        QVERIFY(qAbs(out[0] - 16384) <= 1);
        input.stop();
        drainEvents();
    }
};

QTEST_GUILESS_MAIN(UtteranceSegmenterTest)
#include "UtteranceSegmenterTest.moc"
