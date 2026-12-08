#pragma once

#include <QAudioBuffer>
#include <QAudioFormat>
#include <QByteArray>
#include <QList>

namespace lightning::ai {

// Converts decoded audio into the s16le mono 16 kHz payload the runtime expects.
QByteArray toMono16k(const QAudioBuffer &buffer);

class Mono16kAccumulator
{
public:
    void append(const QAudioBuffer &buffer);
    QByteArray finish();
    void reset();

    qsizetype byteCount() const { return m_output.size(); }

    static constexpr int kSampleRate = 16000;

private:
    void configure(const QAudioFormat &format);
    void convert(const QAudioBuffer &buffer);
    void drain();
    void appendSample(double sample);

    QByteArray m_output;
    QList<double> m_samples;
    double m_position = 0.0;
    double m_step = 1.0;
    QAudioFormat::SampleFormat m_sampleFormat = QAudioFormat::Unknown;
    int m_inputRate = 0;
    int m_channels = 0;
    bool m_configured = false;
    bool m_passthrough = false;
};

} // namespace lightning::ai
