#pragma once

#include "calls/captions/CallCaptionModel.h"
#include "calls/captions/CaptionAudioMixer.h"
#include "calls/captions/CaptionRecognizer.h"

#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <memory>

class CallCaptionController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString stateText READ stateText NOTIFY stateChanged)
    Q_PROPERTY(QString availabilityDetail READ availabilityDetail NOTIFY availabilityDetailChanged)
    Q_PROPERTY(bool active READ active NOTIFY stateChanged)
    Q_PROPERTY(bool gap READ gap NOTIFY gapChanged)
    Q_PROPERTY(QObject *segments READ segments CONSTANT)
    Q_PROPERTY(QString language READ language WRITE setLanguage NOTIFY
                   languageChanged)

public:
    explicit CallCaptionController(QObject *parent = nullptr);

    QString state() const { return m_state; }
    QString stateText() const;
    QString availabilityDetail() const;
    bool active() const { return wantsAudio(); }
    bool gap() const { return m_gap; }
    QObject *segments() { return &m_model; }
    QString language() const { return m_language; }

    Q_INVOKABLE void setEnabledForCall(bool enabled);
    Q_INVOKABLE void retry();
    Q_INVOKABLE void setLanguage(const QString &language);

    void setRecognizer(CaptionRecognizer *recognizer);
    void setCallContext(quint64 accountEpoch, quint64 callGeneration,
                        bool callActive);
    CaptionAudioMixer *mixer() const { return m_mixer.get(); }
    const std::shared_ptr<CaptionAudioMixer> &sharedMixer() const { return m_mixer; }
    bool wantsAudio() const;
    // The tap captures this at attach time and passes it to every push().
    CaptionStreamId streamId() const;
    bool drainActive() const { return m_timer.isActive(); }

Q_SIGNALS:
    void stateChanged();
    void availabilityDetailChanged();
    void gapChanged();
    void languageChanged();
    void announcementStreamReset();
    void finalSegmentReady(const QString &text);

private:
    void drain();
    void setState(const QString &state);
    void setGap(bool gap);
    void startStream();
    void beginSession();
    void restartSession(bool clearModel);
    void stopStream();
    void updateIdleState();
    void onAvailabilityChanged();
    void onLoading(const CaptionStreamId &id);
    void onRunning(const CaptionStreamId &id);
    void onSegment(const CaptionSegment &segment);
    void onLagging(const CaptionStreamId &id, bool lagging);
    void onFailed(const CaptionStreamId &id, const QString &category);
    void onRecognizerDestroyed();
    static QString sanitize(const QString &text);

    QPointer<CaptionRecognizer> m_recognizer;
    quint64 m_accountEpoch = 0;
    quint64 m_callGeneration = 0;
    quint64 m_requestSerial = 0;
    bool m_callActive = false;
    bool m_userEnabled = false;
    bool m_streamStarted = false;
    bool m_gap = false;
    QString m_state = QStringLiteral("unavailable");
    QString m_language = QStringLiteral("auto");
    std::shared_ptr<CaptionAudioMixer> m_mixer = std::make_shared<CaptionAudioMixer>();
    CallCaptionModel m_model;
    QTimer m_timer;
};
