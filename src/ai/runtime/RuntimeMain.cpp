#include "ai/runtime/RuntimeMain.h"

#include "ai/runtime/AiFrame.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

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

bool requestIdValue(const QJsonValue &value, qint64 *id)
{
    constexpr qint64 invalid = std::numeric_limits<qint64>::min();
    const qint64 parsed = value.toInteger(invalid);
    if (parsed == invalid || parsed <= 0)
        return false;
    *id = parsed;
    return true;
}

constexpr size_t kMaxQueuedTasks = 32;

struct WorkItem {
    enum class Kind { Probe, Load, Unload, Run };

    Kind kind = Kind::Probe;
    QJsonValue requestId;
    Capability capability = Capability::Transcription;
    QString modelPath;
    int threads = 0;
    QJsonArray models;
    QJsonObject params;
    QJsonObject payloadInfo;
    QByteArray payload;
    qint64 job = 0;
};

void writeRequestReply(const OutputPtr &output, const QJsonValue &requestId,
                       QJsonObject object)
{
    if (!requestId.isUndefined())
        object.insert(QStringLiteral("re"), requestId);
    writeFrame(output, object);
}

constexpr qsizetype kResultHeaderBudget = kMaxHeaderBytes - 512;
constexpr qsizetype kScalarBytes = 512;
constexpr qsizetype kExtraBytes = 2048;

qsizetype encodedSize(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact).size();
}

QString utf8Prefix(const QString &text, qsizetype maxBytes)
{
    const QByteArray bytes = text.toUtf8();
    if (bytes.size() <= maxBytes)
        return text;
    qsizetype keep = qBound<qsizetype>(qsizetype(0), maxBytes, bytes.size());
    while (keep > 0 && keep < bytes.size()
           && (quint8(bytes.at(keep)) & 0xc0) == 0x80) {
        --keep;
    }
    return QString::fromUtf8(bytes.constData(), keep);
}

QString scalar(const QString &value)
{
    return utf8Prefix(value, kScalarBytes);
}

QJsonObject buildHeader(const JobResult &result, qint64 job, const QString &text,
                        int segmentCount, const QJsonObject &extra)
{
    QJsonObject header;
    header.insert(QStringLiteral("job"), QJsonValue(double(job)));
    header.insert(QStringLiteral("ok"), result.error == ErrorCode::None);
    header.insert(QStringLiteral("text"), text);
    header.insert(QStringLiteral("language"), scalar(result.language));
    header.insert(QStringLiteral("confidence"), result.confidence);
    header.insert(QStringLiteral("extra"), extra);
    if (result.error != ErrorCode::None)
        header.insert(QStringLiteral("error"), errorId(result.error));
    if (!result.engineId.isEmpty())
        header.insert(QStringLiteral("engine"), scalar(result.engineId));
    if (!result.engineVersion.isEmpty())
        header.insert(QStringLiteral("engineVersion"), scalar(result.engineVersion));
    if (!result.modelId.isEmpty())
        header.insert(QStringLiteral("model"), scalar(result.modelId));

    QJsonArray segments;
    const int count = qMin(segmentCount, int(result.segments.size()));
    for (int index = 0; index < count; ++index) {
        const Segment &segment = result.segments.at(index);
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

struct WorkQueue {
    std::mutex mutex;
    std::condition_variable condition;
    std::deque<WorkItem> items;
    bool stopping = false;
};

} // namespace

QJsonObject resultHeader(const JobResult &result, qint64 job)
{
    QJsonObject extra = result.extra;
    if (encodedSize(extra) > kExtraBytes)
        extra = QJsonObject{{QStringLiteral("truncated"), true}};

    QJsonObject header =
        buildHeader(result, job, result.text, int(result.segments.size()), extra);
    if (encodedSize(header) <= kResultHeaderBudget)
        return header;

    extra.insert(QStringLiteral("truncated"), true);
    const QByteArray fullText = result.text.toUtf8();
    qsizetype low = 0;
    qsizetype high = fullText.size();
    while (low < high) {
        const qsizetype middle = (low + high + 1) / 2;
        const QJsonObject candidate =
            buildHeader(result, job, utf8Prefix(result.text, middle), 0, extra);
        if (encodedSize(candidate) <= kResultHeaderBudget)
            low = middle;
        else
            high = middle - 1;
    }
    const QString text = utf8Prefix(result.text, low);

    int segmentLow = 0;
    int segmentHigh = int(result.segments.size());
    while (segmentLow < segmentHigh) {
        const int middle = (segmentLow + segmentHigh + 1) / 2;
        const QJsonObject candidate = buildHeader(result, job, text, middle, extra);
        if (encodedSize(candidate) <= kResultHeaderBudget)
            segmentLow = middle;
        else
            segmentHigh = middle - 1;
    }

    header = buildHeader(result, job, text, segmentLow, extra);
    if (encodedSize(header) <= kResultHeaderBudget)
        return header;

    QJsonObject fallback;
    fallback.insert(QStringLiteral("job"), QJsonValue(double(job)));
    fallback.insert(QStringLiteral("ok"), result.error == ErrorCode::None);
    fallback.insert(QStringLiteral("text"), QString());
    fallback.insert(QStringLiteral("segments"), QJsonArray{});
    fallback.insert(QStringLiteral("extra"),
                    QJsonObject{{QStringLiteral("truncated"), true}});
    if (result.error != ErrorCode::None)
        fallback.insert(QStringLiteral("error"), errorId(result.error));
    return fallback;
}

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
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    auto currentJob = std::make_shared<std::atomic<qint64>>(0);
    auto runActive = std::make_shared<std::atomic_bool>(false);
    const auto queue = std::make_shared<WorkQueue>();
    FrameReader reader;
    qint64 lastRequestId = 0;
    char buffer[64 * 1024];

    // One backend worker keeps probe/load/unload/run ordered; the reader thread
    // stays free to see cancel and shutdown while a run holds the backend.
    std::thread worker([queue, backendPtr, output, cancelled, currentJob, runActive] {
        for (;;) {
            WorkItem item;
            {
                std::unique_lock<std::mutex> lock(queue->mutex);
                queue->condition.wait(
                    lock, [&queue] { return queue->stopping || !queue->items.empty(); });
                if (queue->stopping)
                    return;
                item = std::move(queue->items.front());
                queue->items.pop_front();
            }

            switch (item.kind) {
            case WorkItem::Kind::Probe:
                writeRequestReply(output, item.requestId,
                                  backendPtr->probe(item.modelPath, item.capability));
                break;
            case WorkItem::Kind::Load: {
                QString error;
                bool ok = true;
                if (!item.models.isEmpty()) {
                    QStringList paths;
                    for (const QJsonValue &model : item.models)
                        paths.append(model.toString());
                    ok = backendPtr->loadModels(paths, item.capability,
                                                item.threads, &error);
                } else {
                    ok = backendPtr->load(item.modelPath, item.capability, item.threads,
                                          &error);
                }
                QJsonObject object{{QStringLiteral("ok"), ok}};
                if (!ok) {
                    object.insert(QStringLiteral("error"),
                                  error.isEmpty() ? QStringLiteral("engine_failed")
                                                  : error);
                }
                writeRequestReply(output, item.requestId, std::move(object));
                break;
            }
            case WorkItem::Kind::Unload:
                backendPtr->unload();
                writeRequestReply(output, item.requestId,
                                  QJsonObject{{QStringLiteral("ok"), true}});
                break;
            case WorkItem::Kind::Run: {
                auto lastProgress =
                    std::make_shared<std::chrono::steady_clock::time_point>(
                        std::chrono::steady_clock::now() - std::chrono::milliseconds(1000));
                auto progress = [output, job = item.job, lastProgress](double fraction) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - *lastProgress < std::chrono::milliseconds(100))
                        return;
                    *lastProgress = now;
                    writeFrame(output,
                               QJsonObject{
                                   {QStringLiteral("job"), QJsonValue(double(job))},
                                   {QStringLiteral("fraction"), fraction}});
                };
                auto partial = [output, job = item.job](const QString &text) {
                    writeFrame(output,
                               QJsonObject{
                                   {QStringLiteral("job"), QJsonValue(double(job))},
                                   {QStringLiteral("text"), text}});
                };
                RunContext context{*cancelled, std::move(progress), std::move(partial)};
                JobResult result;
                try {
                    result = backendPtr->run(item.capability, item.params,
                                             item.payloadInfo, item.payload, context);
                } catch (...) {
                    result.capability = item.capability;
                    result.error = ErrorCode::EngineFailed;
                }
                // Clear the active job before publishing so a run accepted
                // from the next read batch cannot be overwritten.
                currentJob->store(0);
                runActive->store(false);
                // OCR keeps a flagged, truncated result; other capabilities
                // fail with input_too_large instead of dropping content.
                const QJsonObject terminal = item.capability == Capability::Ocr
                    ? resultHeader(result, item.job)
                    : buildHeader(result, item.job, result.text,
                                  int(result.segments.size()), result.extra);
                if (!writeFrame(output, terminal)) {
                    JobResult fallback;
                    fallback.capability = item.capability;
                    fallback.error = ErrorCode::InputTooLarge;
                    writeFrame(output, resultHeader(fallback, item.job));
                }
                break;
            }
            }
        }
    });

    const auto stopWorker = [queue, &worker] {
        {
            std::lock_guard<std::mutex> lock(queue->mutex);
            queue->stopping = true;
        }
        queue->condition.notify_all();
        worker.detach();
    };

    const auto enqueue = [queue](WorkItem item) {
        std::lock_guard<std::mutex> lock(queue->mutex);
        if (queue->stopping || queue->items.size() >= kMaxQueuedTasks)
            return false;
        queue->items.push_back(std::move(item));
        queue->condition.notify_one();
        return true;
    };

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

            if (!requestId.isUndefined()) {
                qint64 id = 0;
                if (!requestIdValue(requestId, &id)) {
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), QStringLiteral("invalid_request")}});
                    continue;
                }
                if (id <= lastRequestId) {
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), QStringLiteral("duplicate_request")}});
                    continue;
                }
                lastRequestId = id;
            }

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
                WorkItem item;
                item.kind = WorkItem::Kind::Probe;
                item.requestId = requestId;
                item.capability = *capability;
                item.modelPath = header.value(QStringLiteral("modelPath")).toString();
                if (!enqueue(std::move(item)))
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), errorId(ErrorCode::Busy)}});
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
                WorkItem item;
                item.kind = WorkItem::Kind::Load;
                item.requestId = requestId;
                item.capability = *capability;
                item.threads = header.value(QStringLiteral("threads")).toInt(0);
                item.models = header.value(QStringLiteral("models")).toArray();
                item.modelPath = header.value(QStringLiteral("modelPath")).toString();
                if (!enqueue(std::move(item)))
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), errorId(ErrorCode::Busy)}});
                continue;
            }
            if (op == QLatin1String("unload")) {
                WorkItem item;
                item.kind = WorkItem::Kind::Unload;
                item.requestId = requestId;
                if (!enqueue(std::move(item)))
                    reply(QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), errorId(ErrorCode::Busy)}});
                continue;
            }
            if (op == QLatin1String("cancel")) {
                const qint64 job = header.value(QStringLiteral("job")).toInteger();
                if (job != 0 && job == currentJob->load())
                    cancelled->store(true);
                continue;
            }
            if (op == QLatin1String("shutdown")) {
                reply(QJsonObject{{QStringLiteral("ok"), true}});
                stopWorker();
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
                const qint64 job = header.value(QStringLiteral("job")).toInteger();
                if (runActive->exchange(true)) {
                    reply(QJsonObject{
                        {QStringLiteral("job"), QJsonValue(double(job))},
                        {QStringLiteral("ok"), false},
                        {QStringLiteral("error"), errorId(ErrorCode::Busy)}});
                    continue;
                }
                WorkItem item;
                item.kind = WorkItem::Kind::Run;
                item.job = job;
                item.capability = *capability;
                item.params = header.value(QStringLiteral("params")).toObject();
                item.payloadInfo =
                    header.value(QStringLiteral("payloadInfo")).toObject();
                item.payload = frame->payload;
                currentJob->store(job);
                cancelled->store(false);
                if (!enqueue(std::move(item))) {
                    currentJob->store(0);
                    runActive->store(false);
                    reply(QJsonObject{
                        {QStringLiteral("job"), QJsonValue(double(job))},
                        {QStringLiteral("ok"), false},
                        {QStringLiteral("error"), errorId(ErrorCode::Busy)}});
                }
                continue;
            }

            reply(QJsonObject{{QStringLiteral("ok"), false},
                   {QStringLiteral("error"), QStringLiteral("engine_failed")}});
        }

        if (reader.failed()) {
            stopWorker();
            return 2;
        }
    }

    stopWorker();
    return reader.failed() || !reader.atFrameBoundary() ? 2 : 0;
}

} // namespace lightning::ai::runtime
