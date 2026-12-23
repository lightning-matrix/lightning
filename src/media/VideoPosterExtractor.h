#pragma once

#include "app/WorkPermits.h"

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QSize>
#include <QString>
#include <memory>

class QMediaPlayer;
class QThread;
class QTimer;
class QVideoSink;
class VideoPosterWorker;

class VideoPosterExtractor : public QObject
{
    Q_OBJECT

public:
    explicit VideoPosterExtractor(QObject *parent = nullptr);
    ~VideoPosterExtractor() override;

    void retireWithoutWaiting();

    void requestPoster(const QString &tag, const QString &filePath,
                       bool interactive = false);
    void prioritize(const QString &tag);
    void setWorkPermits(std::shared_ptr<lightning::WorkPermits> permits);
    // Drops a queued job, or stops the active one; its result is never emitted.
    void cancel(const QString &tag);

    void warmUp();

    static constexpr int kMaxEdge = 640;
    static constexpr int kJpegQuality = 85;

Q_SIGNALS:
    void posterReady(const QString &tag, const QByteArray &jpeg,
                     const QSize &posterSize, const QSize &sourceSize,
                     qint64 durationMs);

private:
    void cancelPermits();

    QThread *m_thread = nullptr;
    VideoPosterWorker *m_worker = nullptr;
    std::shared_ptr<lightning::WorkPermits> m_permits;
    QHash<QString, lightning::WorkPermits::QueuedRequest> m_permitRequests;
};

// The decoding half, living on the worker thread. Declared here only because
// the build has no per-translation-unit moc; internal to VideoPosterExtractor.
class VideoPosterWorker : public QObject
{
    Q_OBJECT

public:
    explicit VideoPosterWorker(QObject *parent = nullptr);
    ~VideoPosterWorker() override;

    void enqueue(const QString &tag, const QString &filePath,
                 std::shared_ptr<lightning::WorkPermits::Permit> permit = {});

public Q_SLOTS:
    void cancel(const QString &tag);
    void warmUp();

public:
    QString activeTagForTest() const { return m_active ? m_activeTag : QString(); }
    int queuedCountForTest() const { return static_cast<int>(m_queue.size()); }

Q_SIGNALS:
    void posterReady(const QString &tag, const QByteArray &jpeg,
                     const QSize &posterSize, const QSize &sourceSize,
                     qint64 durationMs);

private:
    void startNext();
    void finishActive(const QByteArray &jpeg, const QSize &posterSize,
                      const QSize &sourceSize, qint64 durationMs);
    void finishWithBestAvailable();
    void teardownPlayer();

    struct Job {
        QString tag;
        QString path;
        std::shared_ptr<lightning::WorkPermits::Permit> permit;
    };
    QList<Job> m_queue;
    bool m_active = false;
    QString m_activeTag;
    std::shared_ptr<lightning::WorkPermits::Permit> m_activePermit;
    bool m_frameSeen = false;
    int m_skippedFrames = 0;
    QImage m_fallbackFrame;
    QImage m_bestFrame;
    QByteArray m_embeddedPoster;
    QSize m_embeddedPosterSize;
    QSize m_metaSourceSize;
    qint64 m_durationMs = 0;
    std::unique_ptr<QMediaPlayer> m_player;
    std::unique_ptr<QVideoSink> m_sink;
    // A child, so moveToThread() carries it along; a plain member keeps the old
    // affinity and cannot be started, silently disabling the timeout.
    QTimer *m_timeout = nullptr;
    QTimer *m_embeddedWait = nullptr;
    bool m_warmed = false;
};
