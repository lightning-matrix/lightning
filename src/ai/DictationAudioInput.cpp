#include "ai/DictationAudioInput.h"

#include "app/SettingsManager.h"
#include "media/QtAudioGate.h"

#include <QAudio>
#include <QAudioDevice>
#include <QAudioSource>
#include <QIODevice>
#include <QMediaDevices>
#include <QVector>
#include <QtEndian>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace lightning::ai {

namespace {

const QString kMicrophoneUnavailable =
    QStringLiteral("microphone_unavailable");
const QString kUnsupportedFormat = QStringLiteral("unsupported_format");
const QString kMicrophoneFailed = QStringLiteral("microphone_failed");

bool formatSupported(const QAudioFormat &format)
{
    if (!format.isValid())
        return false;
    if (format.channelCount() < 1 || format.channelCount() > 8)
        return false;
    if (format.sampleRate() < 8000 || format.sampleRate() > 384000)
        return false;
    switch (format.sampleFormat()) {
    case QAudioFormat::UInt8:
    case QAudioFormat::Int16:
    case QAudioFormat::Int32:
    case QAudioFormat::Float:
        return format.bytesPerFrame() > 0;
    default:
        return false;
    }
}

class QtCaptureStream final : public DictationAudioInput::CaptureStream
{
public:
    QtCaptureStream(const QAudioDevice &device, const QAudioFormat &format)
        : m_format(format)
    {
        m_source = std::make_unique<QAudioSource>(device, format);
        const QAudioFormat actual = m_source->format();
        if (actual.isValid())
            m_format = actual;
    }

    ~QtCaptureStream() override { stop(); }

    QAudioFormat format() const override { return m_format; }

    void start(std::function<void(const QByteArray &)> data,
               std::function<void()> failed) override
    {
        if (!m_source) {
            if (failed)
                failed();
            return;
        }
        m_data = std::move(data);
        m_failed = std::move(failed);
        m_io = m_source->start();
        if (!m_io || m_source->error() != QAudio::NoError) {
            fail();
            return;
        }
        m_format = m_source->format();
        QObject::connect(m_io, &QIODevice::readyRead, m_source.get(), [this] {
            if (!m_io || !m_data)
                return;
            const QByteArray bytes = m_io->readAll();
            if (!bytes.isEmpty())
                m_data(bytes);
        });
        QObject::connect(m_source.get(), &QAudioSource::stateChanged,
                         m_source.get(), [this](QAudio::State state) {
                             if (state != QAudio::StoppedState || !m_source
                                 || m_source->error() == QAudio::NoError)
                                 return;
                             QMetaObject::invokeMethod(
                                 m_source.get(), [this] { fail(); },
                                 Qt::QueuedConnection);
                         });
    }

    void stop() override
    {
        if (m_released)
            return;
        m_released = true;
        m_data = nullptr;
        m_failed = nullptr;
        m_io = nullptr;
        if (m_source) {
            m_source->stop();
            m_source.release()->deleteLater();
        }
    }

    bool released() const override { return m_released; }

private:
    void fail()
    {
        if (m_released)
            return;
        std::function<void()> failed = std::move(m_failed);
        stop();
        if (failed)
            failed();
    }

    std::unique_ptr<QAudioSource> m_source;
    QAudioFormat m_format;
    QIODevice *m_io = nullptr;
    std::function<void(const QByteArray &)> m_data;
    std::function<void()> m_failed;
    bool m_released = false;
};

void appendSample(QByteArray *out, float sample)
{
    sample = std::clamp(sample, -1.0f, 1.0f);
    const qint16 value = static_cast<qint16>(qRound(sample * 32767.0f));
    const quint16 le = qToLittleEndian<quint16>(static_cast<quint16>(value));
    out->append(char(le & 0xff));
    out->append(char((le >> 8) & 0xff));
}

} // namespace

bool DictationAudioInput::selectCaptureFormat(
    const QAudioFormat &preferredFormat,
    const std::function<bool(const QAudioFormat &)> &deviceSupports,
    QAudioFormat *selected)
{
    if (!selected)
        return false;
    QAudioFormat requested;
    requested.setSampleRate(kSampleRate);
    requested.setChannelCount(kChannels);
    requested.setSampleFormat(QAudioFormat::Int16);

    const auto usable = [&](const QAudioFormat &format) {
        return formatSupported(format) && deviceSupports
            && deviceSupports(format);
    };
    if (usable(requested)) {
        *selected = requested;
        return true;
    }
    if (usable(preferredFormat)) {
        *selected = preferredFormat;
        return true;
    }
    for (QAudioFormat::SampleFormat sampleFormat :
         {QAudioFormat::Int16, QAudioFormat::Float, QAudioFormat::Int32,
          QAudioFormat::UInt8}) {
        QAudioFormat candidate = preferredFormat;
        candidate.setSampleFormat(sampleFormat);
        if (usable(candidate)) {
            *selected = candidate;
            return true;
        }
    }
    return false;
}

DictationAudioInput::DictationAudioInput(QObject *parent)
    : QObject(parent)
{
}

DictationAudioInput::~DictationAudioInput()
{
    ++m_generation;
    if (m_stream) {
        m_stream->stop();
        m_stream.reset();
    }
}

QtDictationAudioInput::QtDictationAudioInput(QObject *parent)
    : DictationAudioInput(parent)
{
}

void DictationAudioInput::setSettingsManager(SettingsManager *settings)
{
    m_settings = settings;
}

void DictationAudioInput::setAudioGateForTest(
    lightning::media::QtAudioGate *gate)
{
    m_gate = gate;
}

void DictationAudioInput::setStreamFactoryForTest(StreamFactory factory)
{
    m_factory = std::move(factory);
}

bool DictationAudioInput::start(const QByteArray &deviceId)
{
    if (m_active || m_stream)
        return false;
    const quint64 generation = ++m_generation;
    m_deviceId = deviceId;
    m_errorId.clear();
    m_pendingRaw.clear();
    resetConverter();
    m_active = true;
    m_released = false;

    lightning::media::QtAudioGate *gate =
        m_gate ? m_gate.data() : lightning::media::QtAudioGate::current();
    if (gate && !gate->checkNow()) {
        gate->whenReady(
            this,
            [this, generation] {
                if (generation == m_generation && m_active)
                    startNow(generation);
            },
            [this, generation] {
                if (generation == m_generation && m_active)
                    noteFailed(kMicrophoneUnavailable);
            });
        return true;
    }
    startNow(generation);
    return m_active;
}

void DictationAudioInput::startNow(quint64 generation)
{
    if (generation != m_generation || !m_active)
        return;
    QString error;
    std::unique_ptr<CaptureStream> created =
        m_factory ? m_factory(m_deviceId, &error)
                  : createProductionStream(m_deviceId, &error);
    if (!created) {
        if (generation == m_generation)
            noteFailed(error.isEmpty() ? kMicrophoneUnavailable : error);
        return;
    }
    if (!formatSupported(created->format())) {
        created->stop();
        if (generation == m_generation)
            noteFailed(kUnsupportedFormat);
        return;
    }
    m_format = created->format();
    m_stream = std::shared_ptr<CaptureStream>(std::move(created));
    m_stream->start(
        [this, generation](const QByteArray &data) {
            if (generation == m_generation && m_stream)
                onData(data);
        },
        [this, generation] {
            if (generation == m_generation && m_stream)
                noteFailed(kMicrophoneFailed);
        });
    if (generation != m_generation || !m_stream)
        return;
    const QAudioFormat actual = m_stream->format();
    if (!formatSupported(actual)) {
        noteFailed(kUnsupportedFormat);
        return;
    }
    m_format = actual;
}

void DictationAudioInput::stop()
{
    lightning::media::QtAudioGate *gate =
        m_gate ? m_gate.data() : lightning::media::QtAudioGate::current();
    if (gate)
        gate->cancel(this);
    if (!m_active && !m_stream && m_released)
        return;
    m_active = false;
    ++m_generation;
    stopStream();
    m_released = true;
    m_errorId.clear();
    m_pendingRaw.clear();
    resetConverter();
}

void DictationAudioInput::noteFailed(const QString &errorId)
{
    if (!m_active && !m_stream && m_errorId == errorId)
        return;
    m_errorId = errorId;
    m_active = false;
    ++m_generation;
    stopStream();
    m_released = true;
    m_pendingRaw.clear();
    resetConverter();
    Q_EMIT failed(errorId);
}

void DictationAudioInput::stopStream()
{
    if (!m_stream)
        return;
    // Stop the physical stream now; keep the wrapper alive until the event
    // loop so a callback already on the stack cannot touch freed memory.
    std::shared_ptr<CaptureStream> retired = std::move(m_stream);
    m_stream.reset();
    retired->stop();
    QMetaObject::invokeMethod(
        this,
        [retired]() mutable { retired.reset(); },
        Qt::QueuedConnection);
}

std::unique_ptr<DictationAudioInput::CaptureStream>
DictationAudioInput::createProductionStream(const QByteArray &deviceId,
                                            QString *errorId)
{
    const QList<QAudioDevice> inputs = QMediaDevices::audioInputs();
    if (inputs.isEmpty()) {
        if (errorId)
            *errorId = kMicrophoneUnavailable;
        return nullptr;
    }

    QByteArray wanted = deviceId;
    if (wanted.isEmpty() && m_settings)
        wanted = m_settings->preferredMicrophoneId().toUtf8();

    QAudioDevice chosen;
    if (!wanted.isEmpty()) {
        for (const QAudioDevice &device : inputs) {
            if (device.id() == wanted) {
                chosen = device;
                break;
            }
        }
    }
    if (chosen.isNull())
        chosen = QMediaDevices::defaultAudioInput();
    if (chosen.isNull()) {
        if (errorId)
            *errorId = kMicrophoneUnavailable;
        return nullptr;
    }
    QAudioFormat selected;
    if (!selectCaptureFormat(
            chosen.preferredFormat(),
            [&chosen](const QAudioFormat &format) {
                return chosen.isFormatSupported(format);
            },
            &selected)) {
        if (errorId)
            *errorId = kUnsupportedFormat;
        return nullptr;
    }
    return std::make_unique<QtCaptureStream>(chosen, selected);
}

void DictationAudioInput::onData(const QByteArray &raw)
{
    if (!m_active || !m_stream)
        return;
    QByteArray converted;
    if (!convert(raw, m_format, &converted)) {
        noteFailed(kUnsupportedFormat);
        return;
    }
    if (!converted.isEmpty())
        Q_EMIT pcm(converted);
}

bool DictationAudioInput::convert(const QByteArray &raw,
                                  const QAudioFormat &format, QByteArray *out)
{
    if (!formatSupported(format))
        return false;

    if (m_resampleRate != format.sampleRate()) {
        m_resampleRate = format.sampleRate();
        m_resamplePos = 0.0;
        m_haveLastSample = false;
        m_lastSample = 0.0f;
    }

    m_pendingRaw.append(raw);
    const int frameBytes = format.bytesPerFrame();
    const qsizetype complete =
        (m_pendingRaw.size() / frameBytes) * frameBytes;
    const int channels = format.channelCount();
    const int bytesPerSample = format.bytesPerSample();
    QVector<float> mono;
    mono.reserve(complete / frameBytes);

    const char *data = m_pendingRaw.constData();
    for (qsizetype at = 0; at < complete; at += frameBytes) {
        float sum = 0.0f;
        for (int channel = 0; channel < channels; ++channel) {
            const char *sample =
                data + at + channel * bytesPerSample;
            switch (format.sampleFormat()) {
            case QAudioFormat::UInt8: {
                quint8 value = 0;
                std::memcpy(&value, sample, sizeof(value));
                sum += (float(value) - 128.0f) / 128.0f;
                break;
            }
            case QAudioFormat::Int16: {
                qint16 value = 0;
                std::memcpy(&value, sample, sizeof(value));
                sum += float(value) / 32768.0f;
                break;
            }
            case QAudioFormat::Int32: {
                qint32 value = 0;
                std::memcpy(&value, sample, sizeof(value));
                sum += float(double(value) / 2147483648.0);
                break;
            }
            case QAudioFormat::Float: {
                float value = 0.0f;
                std::memcpy(&value, sample, sizeof(value));
                sum += value;
                break;
            }
            default:
                return false;
            }
        }
        mono.append(sum / channels);
    }
    m_pendingRaw.remove(0, complete);

    if (mono.isEmpty())
        return true;

    const double step = double(format.sampleRate()) / kSampleRate;
    QVector<float> window;
    window.reserve(mono.size() + (m_haveLastSample ? 1 : 0));
    if (m_haveLastSample)
        window.append(m_lastSample);
    const int offset = m_haveLastSample ? -1 : 0;
    window += mono;

    double local = m_resamplePos;
    while (true) {
        const double floorLocal = std::floor(local);
        const int index = int(floorLocal) - offset;
        if (index < 0) {
            local += step;
            continue;
        }
        if (index + 1 >= window.size())
            break;
        const double fraction = local - floorLocal;
        appendSample(out, float(window[index] * (1.0 - fraction)
                               + window[index + 1] * fraction));
        local += step;
    }
    m_resamplePos = local - mono.size();
    m_haveLastSample = true;
    m_lastSample = mono.last();
    return true;
}

void DictationAudioInput::resetConverter()
{
    m_resampleRate = 0;
    m_resamplePos = 0.0;
    m_haveLastSample = false;
    m_lastSample = 0.0f;
}

} // namespace lightning::ai
