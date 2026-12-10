#pragma once

#include "ai/AiTypes.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <optional>

class SettingsManager;

namespace lightning::ai {

class AiController;
class DictationAudioInput;
class UtteranceSegmenter;

struct DictationOwner
{
    QString accountId;
    QString paneId;
    QString roomId;
    QString threadRootId;
    quint64 composerGeneration = 0;

    bool isValid() const { return !accountId.isEmpty() && !roomId.isEmpty(); }
    bool isThread() const { return !threadRootId.isEmpty(); }
    QString kind() const;
    QString microphoneKey() const;
    QVariantMap toVariantMap() const;
    static std::optional<DictationOwner> fromVariantMap(const QVariantMap &map);
};

class DictationController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active NOTIFY stateChanged)
    Q_PROPERTY(double level READ level NOTIFY levelChanged)
    Q_PROPERTY(bool processing READ processing NOTIFY stateChanged)
    Q_PROPERTY(QString owner READ owner NOTIFY stateChanged)
    Q_PROPERTY(QString errorId READ errorId NOTIFY errorChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    Q_PROPERTY(QString language READ language WRITE setLanguage
                   NOTIFY languageChanged)

public:
    static constexpr int kCaptureCapMs = 5 * 60 * 1000;

    explicit DictationController(AiController *ai, QObject *parent = nullptr);
    ~DictationController() override;

    bool active() const { return m_active; }
    double level() const { return m_level; }
    bool processing() const { return m_processing; }
    QString owner() const;
    QString errorId() const { return m_errorId; }
    QString errorText() const { return m_errorText; }
    QString language() const;
    void setLanguage(const QString &language);

    Q_INVOKABLE bool start(const QVariantMap &owner);
    Q_INVOKABLE void stop();
    Q_INVOKABLE void cancel();

    void interrupt(const QString &reasonId);
    Q_INVOKABLE void revalidate();
    void callStateChanged();

    void setMicrophoneAcquire(std::function<QString(const QString &)> acquire)
    {
        m_acquire = std::move(acquire);
    }
    void setMicrophoneRelease(std::function<void(const QString &)> release)
    {
        m_release = std::move(release);
    }
    void setOwnerValidator(
        std::function<QString(const DictationOwner &)> validator)
    {
        m_validator = std::move(validator);
    }
    void setPlaybackPause(std::function<void()> pause)
    {
        m_pausePlayback = std::move(pause);
    }
    void setSettingsManager(SettingsManager *settings);

    Q_INVOKABLE void setAudioInputForTest(QObject *input);
    Q_INVOKABLE void setCaptureCapForTest(int milliseconds)
    {
        m_captureCapMs = milliseconds > 0 ? milliseconds : kCaptureCapMs;
    }

Q_SIGNALS:
    void utteranceReady(const QVariantMap &owner, const QString &text);
    void stopped(const QString &reasonId);
    void stateChanged();
    void levelChanged();
    void errorChanged();
    void languageChanged();

private:
    void onPcm(const QByteArray &pcm);
    void onUtterance(const QByteArray &pcm);
    void submitUtterance(const QByteArray &pcm);
    void onResultReady(quint64 jobId);
    void finalizeStop();
    void releaseDevice();
    void cancelPendingJobs();
    void setError(const QString &id);
    void setErrorTextFor(const QString &id);
    void setActive(bool active);
    void setProcessing(bool processing);
    void setLevel(double level);
    void updateLevel(const QByteArray &pcm);
    bool ownerCurrent() const;
    void onSettingsChanged();

    AiController *m_ai = nullptr;
    DictationAudioInput *m_input = nullptr;
    std::unique_ptr<DictationAudioInput> m_ownedInput;
    UtteranceSegmenter *m_segmenter = nullptr;

    DictationOwner m_owner;
    QTimer m_captureTimer;
    QElapsedTimer m_levelClock;
    QHash<quint64, quint64> m_jobs;

    std::function<QString(const QString &)> m_acquire;
    std::function<void(const QString &)> m_release;
    std::function<QString(const DictationOwner &)> m_validator;
    std::function<void()> m_pausePlayback;

    QString m_errorId;
    QString m_errorText;
    QString m_stopReason;
    QString m_micKey;
    double m_level = 0.0;
    int m_captureCapMs = kCaptureCapMs;
    quint64 m_session = 0;
    bool m_active = false;
    bool m_processing = false;
    bool m_micHeld = false;
};

} // namespace lightning::ai
