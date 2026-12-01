#include "ai/runtime/RuntimeMain.h"

#include "ai/runtime/AiFrame.h"

#include <QJsonArray>
#include <QJsonValue>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace lightning::ai::runtime {

namespace {

struct Output {
    std::mutex mutex;
};

using OutputPtr = std::shared_ptr<Output>;

bool writeFrame(const OutputPtr &output, const QJsonObject &header,
                const QByteArray &payload = {})
{
    const QByteArray frame = encodeFrame(header, payload);
    if (frame.isEmpty())
        return false;
    std::lock_guard<std::mutex> lock(output->mutex);
    if (std::fwrite(frame.constData(), 1, size_t(frame.size()), stdout)
        != size_t(frame.size()))
        return false;
    std::fflush(stdout);
    return true;
}

QJsonObject resultHeader(const JobResult &result, qint64 job)
{
    QJsonObject header;
    header.insert(QStringLiteral("job"), QJsonValue(double(job)));
    header.insert(QStringLiteral("ok"), result.error == ErrorCode::None);
    header.insert(QStringLiteral("text"), result.text);
    header.insert(QStringLiteral("language"), result.language);
    header.insert(QStringLiteral("confidence"), result.confidence);
    header.insert(QStringLiteral("extra"), result.extra);
    if (result.error != ErrorCode::None)
        header.insert(QStringLiteral("error"), errorId(result.error));
    if (!result.engineId.isEmpty())
        header.insert(QStringLiteral("engine"), result.engineId);
    if (!result.engineVersion.isEmpty())
        header.insert(QStringLiteral("engineVersion"), result.engineVersion);
    if (!result.modelId.isEmpty())
        header.insert(QStringLiteral("model"), result.modelId);

    QJsonArray segments;
    for (const Segment &segment : result.segments) {
        QJsonObject entry;
        entry.insert(QStringLiteral("startMs"), segment.startMs);
        entry.insert(QStringLiteral("endMs"), segment.endMs);
        entry.insert(QStringLiteral("text"), segment.text);
        entry.insert(QStringLiteral("confidence"), segment.confidence);
        segments.append(entry);
    }
    header.insert(QStringLiteral("segments"), segments);
    return header;
}

struct RunTask {
    qint64 job = 0;
    Capability capability = Capability::Transcription;
    QJsonObject params;
    QJsonObject payloadInfo;
    QByteArray payload;
};

// A single worker runs jobs in arrival order: the native context is not
// re-entered while a previous job is still decoding.
struct RunQueue {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<RunTask> tasks;
    std::unordered_map<qint64, std::shared_ptr<std::atomic_bool>> cancellations;
    bool stopping = false;
};

void startRunWorker(const std::shared_ptr<EngineBackend> &backend,
                    const OutputPtr &output, const std::shared_ptr<RunQueue> &queue)
{
    std::thread([backend, output, queue] {
        std::unique_lock<std::mutex> lock(queue->mutex);
        while (true) {
            queue->changed.wait(lock, [&queue] {
                return queue->stopping || !queue->tasks.empty();
            });
            if (queue->tasks.empty())
                return;
            RunTask task = std::move(queue->tasks.front());
            queue->tasks.pop_front();
            const auto flag = queue->cancellations.find(task.job);
            if (flag == queue->cancellations.end())
                continue;
            const std::shared_ptr<std::atomic_bool> cancelled = flag->second;
            lock.unlock();

            const qint64 job = task.job;
            auto lastProgress = std::make_shared<std::chrono::steady_clock::time_point>(
                std::chrono::steady_clock::now() - std::chrono::milliseconds(1000));
            auto progress = [output, job, lastProgress](double fraction) {
                const auto now = std::chrono::steady_clock::now();
                if (fraction < 1.0
                    && now - *lastProgress < std::chrono::milliseconds(100))
                    return;
                *lastProgress = now;
                writeFrame(output,
                           QJsonObject{{QStringLiteral("job"), QJsonValue(double(job))},
                            {QStringLiteral("fraction"), fraction}});
            };
            auto partial = [output, job](const QString &text) {
                writeFrame(output,
                           QJsonObject{{QStringLiteral("job"), QJsonValue(double(job))},
                            {QStringLiteral("text"), text}});
            };
            RunContext context{*cancelled, std::move(progress), std::move(partial)};
            const JobResult result = backend->run(
                task.capability, task.params, task.payloadInfo, task.payload, context);
            writeFrame(output, resultHeader(result, job));

            lock.lock();
            queue->cancellations.erase(job);
        }
    }).detach();
}

} // namespace

int runtimeMain(int argc, char **argv, std::unique_ptr<EngineBackend> backend)
{
    Q_UNUSED(argc);
    Q_UNUSED(argv);
    if (!backend)
        return 2;

#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    const auto output = std::make_shared<Output>();
    auto backendPtr = std::shared_ptr<EngineBackend>(std::move(backend));
    auto runs = std::make_shared<RunQueue>();
    startRunWorker(backendPtr, output, runs);
    FrameReader reader;
    char buffer[64 * 1024];

    while (true) {
        // read(2), not fread: stdio keeps reading a pipe until the full
        // buffer is filled, so a request would sit unprocessed.
#ifdef _WIN32
        const int got = _read(_fileno(stdin), buffer, int(sizeof(buffer)));
#else
        const ssize_t got = ::read(STDIN_FILENO, buffer, sizeof(buffer));
#endif
        if (got <= 0)
            break;
        reader.feed(QByteArray(buffer, int(got)));

        while (auto frame = reader.next()) {
            const QJsonObject header = frame->header;
            const QString op = header.value(QStringLiteral("op")).toString();
            const QJsonValue requestId = header.value(QStringLiteral("re"));

            auto reply = [&](QJsonObject object, const QByteArray &payload = {}) {
                if (!requestId.isUndefined())
                    object.insert(QStringLiteral("re"), requestId);
                writeFrame(output, object, payload);
            };

            if (op == QLatin1String("hello")) {
                reply(backendPtr->hello());
                continue;
            }
            if (op == QLatin1String("probe")) {
                const auto capability =
                    capabilityFromId(header.value(QStringLiteral("capability")).toString());
                if (!capability) {
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), QStringLiteral("unsupported_format")}});
                    continue;
                }
                reply(backendPtr->probe(
                    header.value(QStringLiteral("modelPath")).toString(), *capability));
                continue;
            }
            if (op == QLatin1String("load")) {
                const auto capability =
                    capabilityFromId(header.value(QStringLiteral("capability")).toString());
                if (!capability) {
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), QStringLiteral("unsupported_format")}});
                    continue;
                }
                const int threads = header.value(QStringLiteral("threads")).toInt(0);
                const QJsonArray models = header.value(QStringLiteral("models")).toArray();
                QString error;
                bool ok = true;
                if (!models.isEmpty()) {
                    for (const QJsonValue &model : models) {
                        if (!backendPtr->load(model.toString(), *capability, threads, &error)) {
                            ok = false;
                            break;
                        }
                    }
                } else {
                    ok = backendPtr->load(
                        header.value(QStringLiteral("modelPath")).toString(), *capability,
                        threads, &error);
                }
                QJsonObject object{{QStringLiteral("ok"), ok}};
                if (!ok) {
                    object.insert(QStringLiteral("error"),
                                  error.isEmpty() ? QStringLiteral("engine_failed") : error);
                }
                reply(object);
                continue;
            }
            if (op == QLatin1String("unload")) {
                backendPtr->unload();
                reply(QJsonObject{{QStringLiteral("ok"), true}});
                continue;
            }
            if (op == QLatin1String("cancel")) {
                const qint64 job = header.value(QStringLiteral("job")).toInteger();
                std::lock_guard<std::mutex> lock(runs->mutex);
                const auto it = runs->cancellations.find(job);
                if (it != runs->cancellations.end())
                    it->second->store(true);
                continue;
            }
            if (op == QLatin1String("shutdown")) {
                reply(QJsonObject{{QStringLiteral("ok"), true}});
                std::fflush(stdout);
                {
                    std::lock_guard<std::mutex> lock(runs->mutex);
                    runs->stopping = true;
                }
                runs->changed.notify_all();
                return 0;
            }
            if (op == QLatin1String("run")) {
                const auto capability =
                    capabilityFromId(header.value(QStringLiteral("capability")).toString());
                if (!capability) {
                    reply(QJsonObject{{QStringLiteral("job"), header.value(QStringLiteral("job"))},
                           {QStringLiteral("ok"), false},
                           {QStringLiteral("error"), QStringLiteral("unsupported_format")}});
                    continue;
                }
                RunTask task;
                task.job = header.value(QStringLiteral("job")).toInteger();
                task.capability = *capability;
                task.params = header.value(QStringLiteral("params")).toObject();
                task.payloadInfo = header.value(QStringLiteral("payloadInfo")).toObject();
                task.payload = frame->payload;

                {
                    std::lock_guard<std::mutex> lock(runs->mutex);
                    runs->cancellations[task.job] =
                        std::make_shared<std::atomic_bool>(false);
                    runs->tasks.push_back(std::move(task));
                }
                runs->changed.notify_one();
                continue;
            }

            reply(QJsonObject{{QStringLiteral("ok"), false},
                   {QStringLiteral("error"), QStringLiteral("engine_failed")}});
        }

        if (reader.failed())
            return 2;
    }

    return 0;
}

} // namespace lightning::ai::runtime
