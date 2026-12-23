#include "media/VideoPosterExtractor.h"
#include "media/EmbeddedCoverArt.h"
#include "media/ShutdownThreadJoin.h"

#include <QBuffer>
#include <QImage>
#include <QLoggingCategory>
#include <QMediaMetaData>
#include <QMediaPlayer>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVideoFrame>
#include <QVideoSink>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcPoster, "lightning.media.poster")

namespace {
constexpr int kExtractTimeoutMs = 6000;
constexpr int kEmbeddedMetaWaitMs = 500;

constexpr int kBlackMaxLuma = 24;
constexpr int kMaxSkippedFrames = 90;

QSize videoResolutionFromPlayer(const QMediaPlayer *player,
                                bool *hasRealVideoTrack = nullptr)
{
    if (hasRealVideoTrack)
        *hasRealVideoTrack = false;
    if (!player)
        return {};
    const QList<QMediaMetaData> tracks = player->videoTracks();
    const bool hasAudio = !player->audioTracks().isEmpty();
    QSize fallback;
    for (const QMediaMetaData &track : tracks) {
        const QSize res = track.value(QMediaMetaData::Resolution).toSize();
        const double fps = track.value(QMediaMetaData::VideoFrameRate).toDouble();
        if (fps > 0.0) {
            if (hasRealVideoTrack)
                *hasRealVideoTrack = true;
            if (res.isValid() && !res.isEmpty())
                return res;
        } else if (res.isValid() && !res.isEmpty() && !fallback.isValid()) {
            fallback = res;
        }
    }
    if (!tracks.isEmpty() && !hasAudio) {
        if (hasRealVideoTrack)
            *hasRealVideoTrack = true;
        if (fallback.isValid())
            return fallback;
        const QSize top = player->metaData().value(QMediaMetaData::Resolution).toSize();
        if (top.isValid() && !top.isEmpty())
            return top;
    }
    return {};
}

bool frameLooksBlack(const QImage &image)
{
    const QImage tiny = image.scaled(8, 8, Qt::IgnoreAspectRatio,
                                     Qt::FastTransformation);
    int maxLuma = 0;
    for (int y = 0; y < tiny.height(); ++y) {
        for (int x = 0; x < tiny.width(); ++x) {
            maxLuma = std::max(maxLuma, qGray(tiny.pixel(x, y)));
        }
    }
    return maxLuma < kBlackMaxLuma;
}

QByteArray encodePoster(const QImage &image, int maxEdge, int quality,
                        QSize *encodedSize = nullptr)
{
    QImage scaled = image;
    if (scaled.width() > maxEdge || scaled.height() > maxEdge)
        scaled = scaled.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    if (!scaled.save(&buffer, "JPG", quality))
        jpeg.clear();
    if (encodedSize)
        *encodedSize = jpeg.isEmpty() ? QSize() : scaled.size();
    return jpeg;
}
}

VideoPosterExtractor::VideoPosterExtractor(QObject *parent)
    : QObject(parent)
    , m_thread(new QThread)
    , m_worker(new VideoPosterWorker)
{
    m_thread->setObjectName(QStringLiteral("lightning-poster"));
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_worker, &VideoPosterWorker::posterReady,
            this, &VideoPosterExtractor::posterReady);
    m_thread->start();
}

void VideoPosterExtractor::retireWithoutWaiting()
{
    cancelPermits();
    if (!m_thread)
        return;
    // quit() still drains the loop and runs the queued deleteLater, so the
    // decoder is destroyed on its own thread. The thread then deletes itself.
    QThread *retiring = m_thread;
    m_thread = nullptr;
    connect(retiring, &QThread::finished, retiring, &QObject::deleteLater);
    retiring->quit();
}

VideoPosterExtractor::~VideoPosterExtractor()
{
    cancelPermits();
    if (!m_thread)
        return;
    if (!lightning::media::quitAndJoinWorkerForShutdown(m_thread, 2000)) {
        qWarning("quit: poster worker exceeded 2000 ms; detaching thread");
        return;
    }
    delete m_thread;
}

void VideoPosterExtractor::setWorkPermits(
    std::shared_ptr<lightning::WorkPermits> permits)
{
    m_permits = std::move(permits);
}

void VideoPosterExtractor::requestPoster(const QString &tag,
                                         const QString &filePath,
                                         bool interactive)
{
    if (!m_worker || tag.isEmpty() || filePath.isEmpty())
        return;
    if (m_permitRequests.contains(tag)) {
        if (interactive)
            prioritize(tag);
        return;
    }
    const auto dispatch = [this, tag, filePath](lightning::WorkPermits::Permit permit) {
        m_permitRequests.remove(tag);
        auto held = permit
            ? std::make_shared<lightning::WorkPermits::Permit>(std::move(permit))
            : nullptr;
        QMetaObject::invokeMethod(m_worker, [worker = m_worker, tag, filePath, held]() mutable {
            worker->enqueue(tag, filePath, std::move(held));
        });
    };
    if (!m_permits) {
        dispatch({});
        return;
    }
    const quint64 request = m_permits->request(interactive, dispatch);
    if (m_permits->isQueued(request))
        m_permitRequests.insert(tag, {m_permits, request});
}

void VideoPosterExtractor::prioritize(const QString &tag)
{
    m_permitRequests.value(tag).promote();
}

void VideoPosterExtractor::cancel(const QString &tag)
{
    if (!m_worker || tag.isEmpty())
        return;
    if (const auto request = m_permitRequests.take(tag)) {
        request.cancel();
        return;
    }
    QMetaObject::invokeMethod(m_worker, [worker = m_worker, tag] {
        worker->cancel(tag);
    });
}

void VideoPosterExtractor::cancelPermits()
{
    for (const auto &request : std::as_const(m_permitRequests))
        request.cancel();
    m_permitRequests.clear();
}

void VideoPosterExtractor::warmUp()
{
    QMetaObject::invokeMethod(m_worker,
                              [worker = m_worker] { worker->warmUp(); });
}

VideoPosterWorker::VideoPosterWorker(QObject *parent)
    : QObject(parent)
    , m_timeout(new QTimer(this))
    , m_embeddedWait(new QTimer(this))
{
    m_timeout->setSingleShot(true);
    m_timeout->setInterval(kExtractTimeoutMs);
    connect(m_timeout, &QTimer::timeout, this, [this] {
        qCDebug(lcPoster, "poster extraction timed out");
        finishWithBestAvailable();
    });
    m_embeddedWait->setSingleShot(true);
    m_embeddedWait->setInterval(kEmbeddedMetaWaitMs);
    connect(m_embeddedWait, &QTimer::timeout, this, [this] {
        finishWithBestAvailable();
    });
}

VideoPosterWorker::~VideoPosterWorker()
{
    teardownPlayer();
}

void VideoPosterWorker::enqueue(
    const QString &tag, const QString &filePath,
    std::shared_ptr<lightning::WorkPermits::Permit> permit)
{
    if (tag.isEmpty() || filePath.isEmpty())
        return;
    if (m_active && m_activeTag == tag)
        return;
    for (const Job &job : std::as_const(m_queue)) {
        if (job.tag == tag)
            return;
    }
    m_queue.append({tag, filePath, std::move(permit)});
    if (!m_active)
        startNext();
}

void VideoPosterWorker::cancel(const QString &tag)
{
    m_queue.removeIf([&](const Job &job) { return job.tag == tag; });
    if (!m_active || m_activeTag != tag)
        return;
    m_timeout->stop();
    m_embeddedWait->stop();
    m_active = false;
    m_activeTag.clear();
    m_embeddedPoster.clear();
    m_embeddedPosterSize = {};
    m_metaSourceSize = {};
    m_durationMs = 0;
    teardownPlayer();
    m_activePermit.reset();
    startNext();
}

void VideoPosterWorker::warmUp()
{
    if (m_warmed)
        return;
    m_warmed = true;
    QVideoSink probe;
    Q_UNUSED(probe);
}

void VideoPosterWorker::startNext()
{
    if (m_active || m_queue.isEmpty())
        return;
    m_warmed = true;
    Job job = m_queue.takeFirst();
    m_active = true;
    m_activeTag = job.tag;
    m_activePermit = std::move(job.permit);
    m_frameSeen = false;

    m_sink = std::make_unique<QVideoSink>();
    m_player = std::make_unique<QMediaPlayer>();
    m_player->setVideoSink(m_sink.get());

    const QString jobTag = m_activeTag;
    m_skippedFrames = 0;
    m_fallbackFrame = QImage();
    m_bestFrame = QImage();
    m_embeddedPoster.clear();
    m_embeddedPosterSize = {};
    m_metaSourceSize = {};
    m_durationMs = 0;
    m_embeddedWait->stop();

    const lightning::coverart::ExtractedPoster cover =
        lightning::coverart::extractPosterFromFile(
            job.path, VideoPosterExtractor::kMaxEdge,
            VideoPosterExtractor::kJpegQuality);
    if (cover.valid()) {
        m_embeddedPoster = cover.jpeg;
        m_embeddedPosterSize = cover.size;
    }

    connect(m_player.get(), &QMediaPlayer::durationChanged, this,
            [this, jobTag](qint64 durationMs) {
                if (m_active && m_activeTag == jobTag && durationMs > 0)
                    m_durationMs = durationMs;
            });
    connect(m_sink.get(), &QVideoSink::videoFrameChanged, this,
            [this, jobTag](const QVideoFrame &frame) {
                if (!m_active || m_activeTag != jobTag || m_frameSeen
                    || !frame.isValid())
                    return;
                if (!m_embeddedPoster.isEmpty()) {
                    const QSize frameSize = frame.size();
                    if (!frameSize.isValid() || frameSize.isEmpty())
                        return;
                    if (!m_metaSourceSize.isValid())
                        m_metaSourceSize = frameSize;
                    if (!m_embeddedWait->isActive())
                        return;
                    m_frameSeen = true;
                    const QByteArray jpeg = m_embeddedPoster;
                    const QSize posterSize = m_embeddedPosterSize;
                    const QSize sourceSize = m_metaSourceSize;
                    const qint64 duration = std::max(
                        m_durationMs, m_player ? m_player->duration() : qint64(0));
                    QMetaObject::invokeMethod(
                        this,
                        [this, jobTag, jpeg, posterSize, sourceSize, duration] {
                            if (m_active && m_activeTag == jobTag)
                                finishActive(jpeg, posterSize, sourceSize,
                                             duration);
                        },
                        Qt::QueuedConnection);
                    return;
                }
                const QImage image = frame.toImage();
                if (image.isNull())
                    return;
                ++m_skippedFrames;
                if (frameLooksBlack(image)) {
                    if (m_bestFrame.isNull())
                        m_fallbackFrame = image;
                } else {
                    m_bestFrame = image;
                }
                const qint64 durationMs =
                    m_player ? m_player->duration() : 0;
                const qint64 targetUs = 1000
                    * std::min<qint64>(2000, durationMs > 0
                                                 ? durationMs * 2 / 5 : 800);
                const bool reached = frame.startTime() >= 0
                    ? frame.startTime() >= targetUs
                    : m_skippedFrames >= kMaxSkippedFrames;
                if (!reached || m_bestFrame.isNull())
                    return;
                m_frameSeen = true;
                QSize posterSize;
                const QByteArray jpeg = encodePoster(
                    m_bestFrame, VideoPosterExtractor::kMaxEdge,
                    VideoPosterExtractor::kJpegQuality, &posterSize);
                const QSize sourceSize = m_bestFrame.size();
                // Queued: never tear the player down from its own frame
                // callback.
                QMetaObject::invokeMethod(
                    this,
                    [this, jobTag, jpeg, posterSize, sourceSize] {
                        if (m_active && m_activeTag == jobTag)
                            finishActive(jpeg, posterSize, sourceSize,
                                         m_durationMs);
                    },
                    Qt::QueuedConnection);
            });
    connect(m_player.get(), &QMediaPlayer::mediaStatusChanged, this,
            [this, jobTag](QMediaPlayer::MediaStatus status) {
                if (status == QMediaPlayer::LoadedMedia
                    && !m_embeddedPoster.isEmpty() && !m_frameSeen) {
                    const qint64 dur = m_player ? m_player->duration() : 0;
                    if (dur > 0)
                        m_durationMs = dur;
                    bool hasRealVideo = false;
                    const QSize res = videoResolutionFromPlayer(
                        m_player.get(), &hasRealVideo);
                    if (res.isValid() && !res.isEmpty())
                        m_metaSourceSize = res;
                    else if (!hasRealVideo)
                        m_metaSourceSize = {};
                    if (!hasRealVideo || m_metaSourceSize.isValid()) {
                        m_frameSeen = true;
                        const QByteArray jpeg = m_embeddedPoster;
                        const QSize posterSize = m_embeddedPosterSize;
                        const QSize sourceSize = m_metaSourceSize;
                        const qint64 duration = m_durationMs;
                        QMetaObject::invokeMethod(
                            this,
                            [this, jobTag, jpeg, posterSize, sourceSize,
                             duration] {
                                if (m_active && m_activeTag == jobTag)
                                    finishActive(jpeg, posterSize, sourceSize,
                                                 duration);
                            },
                            Qt::QueuedConnection);
                    } else if (!m_embeddedWait->isActive()) {
                        m_embeddedWait->start();
                    }
                    return;
                }
                if (status != QMediaPlayer::EndOfMedia)
                    return;
                QMetaObject::invokeMethod(
                    this,
                    [this, jobTag] {
                        if (m_active && m_activeTag == jobTag && !m_frameSeen)
                            finishWithBestAvailable();
                    },
                    Qt::QueuedConnection);
            });
    connect(m_player.get(), &QMediaPlayer::errorOccurred, this,
            [this, jobTag](QMediaPlayer::Error, const QString &) {
                qCDebug(lcPoster, "poster extraction failed (decoder error)");
                QMetaObject::invokeMethod(
                    this,
                    [this, jobTag] {
                        if (m_active && m_activeTag == jobTag) {
                            if (!m_embeddedPoster.isEmpty())
                                finishActive(m_embeddedPoster,
                                             m_embeddedPosterSize,
                                             m_metaSourceSize, m_durationMs);
                            else
                                finishActive({}, {}, {}, 0);
                        }
                    },
                    Qt::QueuedConnection);
            });

    m_timeout->start();
    m_player->setSource(QUrl::fromLocalFile(job.path));
    m_player->play();
}

void VideoPosterWorker::finishWithBestAvailable()
{
    if (!m_embeddedPoster.isEmpty()) {
        const qint64 dur = m_player ? m_player->duration() : 0;
        if (dur > 0)
            m_durationMs = dur;
        finishActive(m_embeddedPoster, m_embeddedPosterSize, m_metaSourceSize,
                     m_durationMs);
        return;
    }
    const QImage &frame = !m_bestFrame.isNull() ? m_bestFrame : m_fallbackFrame;
    if (frame.isNull()) {
        finishActive({}, {}, {}, m_durationMs);
        return;
    }
    QSize posterSize;
    const QByteArray jpeg =
        encodePoster(frame, VideoPosterExtractor::kMaxEdge,
                     VideoPosterExtractor::kJpegQuality, &posterSize);
    finishActive(jpeg, posterSize, frame.size(), m_durationMs);
}

void VideoPosterWorker::finishActive(const QByteArray &jpeg,
                                     const QSize &posterSize,
                                     const QSize &sourceSize,
                                     qint64 durationMs)
{
    if (!m_active)
        return;
    m_timeout->stop();
    m_embeddedWait->stop();
    const QString tag = m_activeTag;
    m_active = false;
    m_activeTag.clear();
    m_embeddedPoster.clear();
    m_embeddedPosterSize = {};
    m_metaSourceSize = {};
    m_durationMs = 0;
    teardownPlayer();
    m_activePermit.reset();
    if (jpeg.isEmpty())
        Q_EMIT posterReady(tag, {}, {}, {}, durationMs);
    else
        Q_EMIT posterReady(tag, jpeg, posterSize, sourceSize, durationMs);
    startNext();
}

void VideoPosterWorker::teardownPlayer()
{
    if (m_player) {
        m_player->stop();
        m_player->setVideoSink(nullptr);
    }
    m_player.reset();
    m_sink.reset();
}
