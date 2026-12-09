#include "ai/AudioPcm.h"

#include <QtEndian>

#include <cmath>
#include <cstring>

namespace lightning::ai {

namespace {

double readSample(const char *data, QAudioFormat::SampleFormat format)
{
    switch (format) {
    case QAudioFormat::UInt8: {
        quint8 value = 0;
        std::memcpy(&value, data, sizeof(value));
        return (double(value) - 128.0) / 128.0;
    }
    case QAudioFormat::Int16: {
        qint16 value = 0;
        std::memcpy(&value, data, sizeof(value));
        return double(value) / 32768.0;
    }
    case QAudioFormat::Int32: {
        qint32 value = 0;
        std::memcpy(&value, data, sizeof(value));
        return double(value) / 2147483648.0;
    }
    case QAudioFormat::Float: {
        float value = 0.0f;
        std::memcpy(&value, data, sizeof(value));
        return double(value);
    }
    default:
        return 0.0;
    }
}

bool isSupported(const QAudioFormat &format)
{
    return format.isValid() && format.sampleRate() > 0
        && format.channelCount() > 0
        && format.bytesPerSample() > 0
        && format.sampleFormat() != QAudioFormat::Unknown;
}

} // namespace

QByteArray toMono16k(const QAudioBuffer &buffer)
{
    Mono16kAccumulator accumulator;
    accumulator.append(buffer);
    return accumulator.finish();
}

void Mono16kAccumulator::append(const QAudioBuffer &buffer)
{
    if (!buffer.isValid() || buffer.byteCount() == 0)
        return;
    const QAudioFormat format = buffer.format();
    if (!isSupported(format))
        return;
    if (!m_configured) {
        configure(format);
    } else if (format.sampleRate() != m_inputRate
               || format.channelCount() != m_channels
               || format.sampleFormat() != m_sampleFormat) {
        configure(format);
    }
    if (!m_configured)
        return;
    if (m_passthrough) {
        m_output.append(buffer.constData<char>(), buffer.byteCount());
        return;
    }
    convert(buffer);
    drain();
}

QByteArray Mono16kAccumulator::finish()
{
    if (m_configured && !m_passthrough)
        drain();
    QByteArray output;
    output.swap(m_output);
    reset();
    return output;
}

void Mono16kAccumulator::reset()
{
    m_output.clear();
    m_samples.clear();
    m_position = 0.0;
    m_step = 1.0;
    m_inputRate = 0;
    m_sampleFormat = QAudioFormat::Unknown;
    m_channels = 0;
    m_configured = false;
    m_passthrough = false;
}

void Mono16kAccumulator::configure(const QAudioFormat &format)
{
    m_inputRate = format.sampleRate();
    m_channels = format.channelCount();
    m_sampleFormat = format.sampleFormat();
    m_step = double(m_inputRate) / double(kSampleRate);
    m_position = 0.0;
    m_samples.clear();
    m_passthrough = m_inputRate == kSampleRate && m_channels == 1
        && m_sampleFormat == QAudioFormat::Int16;
    m_configured = true;
}

void Mono16kAccumulator::convert(const QAudioBuffer &buffer)
{
    const char *data = buffer.constData<char>();
    const qsizetype frames = buffer.frameCount();
    const int channels = buffer.format().channelCount();
    const int sampleBytes = buffer.format().bytesPerSample();
    if (!data || frames <= 0 || channels <= 0 || sampleBytes <= 0)
        return;
    m_samples.reserve(m_samples.size() + frames);
    for (qsizetype frame = 0; frame < frames; ++frame) {
        double mixed = 0.0;
        for (int channel = 0; channel < channels; ++channel) {
            const qsizetype offset = (frame * channels + channel) * sampleBytes;
            mixed += readSample(data + offset, m_sampleFormat);
        }
        m_samples.append(mixed / double(channels));
    }
}

void Mono16kAccumulator::drain()
{
    while (m_position < double(m_samples.size())) {
        const qsizetype index = qsizetype(std::floor(m_position));
        const double fraction = m_position - double(index);
        const double current = m_samples.at(index);
        const double next = index + 1 < m_samples.size()
            ? m_samples.at(index + 1) : current;
        appendSample(current + (next - current) * fraction);
        m_position += m_step;
    }
    if (m_samples.size() > 1) {
        const qsizetype drop = m_samples.size() - 1;
        m_samples.erase(m_samples.begin(), m_samples.begin() + drop);
        m_position -= double(drop);
    }
}

void Mono16kAccumulator::appendSample(double sample)
{
    if (!std::isfinite(sample))
        sample = 0.0;
    sample = std::clamp(sample, -1.0, 1.0);
    const long rounded = std::lround(sample * 32768.0);
    const qint16 value = qint16(std::clamp<long>(rounded, -32768, 32767));
    const qint16 little = qToLittleEndian(value);
    m_output.append(reinterpret_cast<const char *>(&little), sizeof(little));
}

} // namespace lightning::ai
