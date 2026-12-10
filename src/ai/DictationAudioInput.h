#pragma once

#include <QAudioFormat>
#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>
#include <memory>

class SettingsManager;
namespace lightning::media {
class QtAudioGate;
}

namespace lightning::ai {

class DictationAudioInput : public QObject
{
    Q_OBJECT

public:
    static constexpr int kSampleRate = 16000;
    static constexpr int kChannels = 1;
    static constexpr int kBytesPerSample = 2;

    struct CaptureStream
    {
        virtual ~CaptureStream() = default;
        virtual QAudioFormat format() const = 0;
        virtual void start(std::function<void(const QByteArray &)> data,
                           std::function<void()> failed) = 0;
        virtual void stop() = 0;
        virtual bool released() const = 0;
    };

    using StreamFactory = std::function<std::unique_ptr<CaptureStream>(
        const QByteArray &deviceId, QString *errorId)>;

    static bool selectCaptureFormat(
        const QAudioFormat &preferredFormat,
        const std::function<bool(const QAudioFormat &)> &deviceSupports,
        QAudioFormat *selected);

    explicit DictationAudioInput(QObject *parent = nullptr);
    ~DictationAudioInput() override;

    virtual bool start(const QByteArray &deviceId = QByteArray());
    virtual void stop();

    bool active() const { return m_active; }
    bool released() const { return m_released; }
    QString errorId() const { return m_errorId; }
    qint64 bufferedBytesForTest() const { return m_pendingRaw.size(); }

    void setSettingsManager(SettingsManager *settings);
    void setAudioGateForTest(lightning::media::QtAudioGate *gate);
    void setStreamFactoryForTest(StreamFactory factory);

Q_SIGNALS:
    void pcm(const QByteArray &s16le16kMono);
    void failed(const QString &errorId);

private:
    void startNow(quint64 generation);
    void noteFailed(const QString &errorId);
    void stopStream();
    std::unique_ptr<CaptureStream> createProductionStream(
        const QByteArray &deviceId, QString *errorId);
    void onData(const QByteArray &raw);
    bool convert(const QByteArray &raw, const QAudioFormat &format,
                 QByteArray *out);
    void resetConverter();

    QPointer<SettingsManager> m_settings;
    QPointer<lightning::media::QtAudioGate> m_gate;
    StreamFactory m_factory;
    std::shared_ptr<CaptureStream> m_stream;
    QAudioFormat m_format;
    QByteArray m_deviceId;
    QByteArray m_pendingRaw;
    QByteArray m_output;
    QString m_errorId;
    quint64 m_generation = 0;
    double m_resamplePos = 0.0;
    int m_resampleRate = 0;
    bool m_haveLastSample = false;
    float m_lastSample = 0.0f;
    bool m_active = false;
    bool m_released = true;
};

class QtDictationAudioInput : public DictationAudioInput
{
    Q_OBJECT

public:
    explicit QtDictationAudioInput(QObject *parent = nullptr);
};

} // namespace lightning::ai
