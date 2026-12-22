#include "ai/runtimes/whisper/WhisperCppEngine.h"

#include "ai/runtimes/whisper/WhisperParams.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <whisper.h>

#include "ai/runtimes/GgmlBackends.h"

#include <algorithm>
#include <mutex>
#include <thread>
#include <vector>

namespace lightning::ai::whisper {

namespace {

constexpr int kMaxThreads = 8;

void silentLog(ggml_log_level, const char *, void *) {}

void silenceWhisperLogging()
{
    static std::once_flag once;
    std::call_once(once, [] { whisper_log_set(silentLog, nullptr); });
}

bool abortThunk(void *userData)
{
    return static_cast<const std::atomic_bool *>(userData)->load();
}

struct ProgressState
{
    const std::function<void(double)> *progress = nullptr;
};

void progressThunk(whisper_context *, whisper_state *, int progress, void *userData)
{
    ProgressState *state = static_cast<ProgressState *>(userData);
    if (state && state->progress && *state->progress && progress >= 0)
        (*state->progress)(double(progress) / 100.0);
}

int defaultThreads()
{
    const unsigned available = std::thread::hardware_concurrency();
    return int(std::clamp(available == 0 ? 1u : available, 1u,
                          unsigned(kMaxThreads)));
}

class WhisperCppEngine final : public WhisperEngine
{
public:
    ~WhisperCppEngine() override { unload(); }

    bool load(const QString &modelPath, int threads, QString *errorId) override
    {
        silenceWhisperLogging();
        unload();
        if (!loadGgmlBackends(LIGHTNING_AI_GGML_BACKEND_DIR)) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }

        whisper_context_params params = whisper_context_default_params();
        params.use_gpu = false;
        const QByteArray path = modelPath.toUtf8();
        m_context = whisper_init_from_file_with_params(path.constData(), params);
        if (!m_context) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        m_threads = threads > 0 ? std::min(threads, kMaxThreads) : defaultThreads();
        m_languages = QStringList();
        if (whisper_is_multilingual(m_context) != 0) {
            const int count = whisper_lang_max_id() + 1;
            for (int id = 0; id < count; ++id) {
                const char *code = whisper_lang_str(id);
                if (code)
                    m_languages.append(QString::fromLatin1(code));
            }
        } else {
            m_languages.append(QStringLiteral("en"));
        }
        return true;
    }

    void unload() override
    {
        if (m_context) {
            whisper_free(m_context);
            m_context = nullptr;
        }
        m_languages.clear();
    }

    bool multilingual() const override
    {
        return m_context && whisper_is_multilingual(m_context) != 0;
    }

    QString version() const override
    {
        silenceWhisperLogging();
        return whisperReleaseVersion(QString::fromLatin1(whisper_version()));
    }

    int languageCount() const override { return m_languages.size(); }

    int languageId(const QString &code) const override
    {
        return whisper_lang_id(code.toUtf8().constData());
    }

    QString languageCode(int id) const override
    {
        const char *code = whisper_lang_str(id);
        return code ? QString::fromLatin1(code) : QString();
    }

    TranscriptionResult transcribe(
        const QByteArray &pcm16, const QString &language,
        const std::atomic_bool &cancelled,
        const std::function<void(double)> &progress, QString *errorId) override
    {
        TranscriptionResult result;
        if (!m_context) {
            if (errorId)
                *errorId = QStringLiteral("model_missing");
            return result;
        }

        const qsizetype sampleCount = pcm16.size() / qsizetype(sizeof(qint16));
        std::vector<float> samples(static_cast<size_t>(sampleCount));
        const qint16 *input = reinterpret_cast<const qint16 *>(pcm16.constData());
        for (qsizetype i = 0; i < sampleCount; ++i)
            samples[size_t(i)] = float(input[i]) / 32768.0f;

        silenceWhisperLogging();
        whisper_full_params params =
            whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
        params.n_threads = m_threads;
        params.print_progress = false;
        params.print_realtime = false;
        params.print_timestamps = false;
        params.print_special = false;

        const WhisperDecodeLanguage decode = whisperDecodeLanguage(language);
        params.language = decode.language.constData();
        params.detect_language = decode.detectOnly;
        params.abort_callback = abortThunk;
        params.abort_callback_user_data =
            const_cast<std::atomic_bool *>(&cancelled);
        ProgressState progressState{&progress};
        params.progress_callback = progressThunk;
        params.progress_callback_user_data = &progressState;

        const int rc = whisper_full(m_context, params, samples.data(),
                                    int(samples.size()));
        samples.clear();
        samples.shrink_to_fit();

        if (cancelled.load()) {
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return result;
        }
        if (rc != 0) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return result;
        }

        const int segmentCount = whisper_full_n_segments(m_context);
        double confidenceSum = 0;
        int confidenceCount = 0;
        QStringList parts;
        for (int i = 0; i < segmentCount; ++i) {
            Segment segment;
            segment.startMs = whisper_full_get_segment_t0(m_context, i) * 10;
            segment.endMs = whisper_full_get_segment_t1(m_context, i) * 10;

            const char *text = whisper_full_get_segment_text(m_context, i);
            segment.text = text ? QString::fromUtf8(text).trimmed() : QString();

            const int tokenCount = whisper_full_n_tokens(m_context, i);
            double tokenSum = 0;
            int tokenCounted = 0;
            for (int token = 0; token < tokenCount; ++token) {
                const float probability =
                    whisper_full_get_token_p(m_context, i, token);
                if (probability >= 0) {
                    tokenSum += probability;
                    ++tokenCounted;
                }
            }
            if (tokenCounted > 0) {
                segment.confidence = tokenSum / tokenCounted;
                confidenceSum += segment.confidence;
                ++confidenceCount;
            }
            result.segments.append(segment);
            parts.append(segment.text);
        }
        result.text = parts.join(QLatin1Char(' ')).trimmed();
        result.language = languageCode(whisper_full_lang_id(m_context));
        if (result.language.isEmpty())
            result.language = language == QLatin1String("auto") ? QString()
                                                               : language;
        if (confidenceCount > 0)
            result.confidence = confidenceSum / confidenceCount;
        return result;
    }

private:
    whisper_context *m_context = nullptr;
    int m_threads = 1;
    QStringList m_languages;
};

} // namespace

std::unique_ptr<WhisperEngine> createWhisperCppEngine()
{
    return std::make_unique<WhisperCppEngine>();
}

} // namespace lightning::ai::whisper
