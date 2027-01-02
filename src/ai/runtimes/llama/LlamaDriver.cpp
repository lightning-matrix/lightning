#include "ai/runtimes/llama/LlamaDriver.h"

#include <llama.h>

#include "ai/runtimes/GgmlBackends.h"

#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <climits>
#include <thread>
#include <vector>

namespace lightning::ai::llama {

namespace {

void discardLog(ggml_log_level, const char *, void *) {}

QByteArray firstBytes(const QString &path, int count)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.read(count);
}

} // namespace

class LlamaCppDriver final : public LlamaDriver
{
public:
    LlamaCppDriver()
    {
        llama_log_set(discardLog, nullptr);
        llama_backend_init();
        m_version = QString::fromUtf8(llama_version());
    }

    ~LlamaCppDriver() override
    {
        unloadModel();
        llama_backend_free();
    }

    QString version() const override { return m_version; }
    bool loaded() const override { return m_loaded; }

    bool probeModel(const QString &path, QString *errorId) override
    {
        if (!loadGgmlBackends(LIGHTNING_AI_GGML_BACKEND_DIR)) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        if (!looksLikeGguf(firstBytes(path, 4))) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        llama_model_params params = llama_model_default_params();
        params.vocab_only = true;
        params.n_gpu_layers = 0;
        llama_model *model =
            llama_model_load_from_file(path.toUtf8().constData(), params);
        if (!model) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        const bool ok = llama_model_get_vocab(model) != nullptr;
        llama_model_free(model);
        if (!ok && errorId)
            *errorId = QStringLiteral("model_incompatible");
        return ok;
    }

    bool loadModel(const QString &path, int threads, QString *errorId) override
    {
        unloadModel();
        if (!loadGgmlBackends(LIGHTNING_AI_GGML_BACKEND_DIR)) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        if (path.isEmpty() || !looksLikeGguf(firstBytes(path, 4))) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }

        llama_model_params modelParams = llama_model_default_params();
        modelParams.n_gpu_layers = 0;
        m_model = llama_model_load_from_file(path.toUtf8().constData(), modelParams);
        if (!m_model) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        m_vocab = llama_model_get_vocab(m_model);
        if (!m_vocab) {
            unloadModel();
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }

        int count = threads;
        if (count <= 0)
            count = int(std::thread::hardware_concurrency());
        count = std::clamp(count, 1, 64);

        llama_context_params contextParams = llama_context_default_params();
        contextParams.n_ctx = kContextTokens;
        contextParams.n_batch = kContextTokens;
        contextParams.n_threads = count;
        contextParams.n_threads_batch = count;
        contextParams.abort_callback = &LlamaCppDriver::abortCallback;
        contextParams.abort_callback_data = this;
        m_context = llama_init_from_model(m_model, contextParams);
        if (!m_context) {
            unloadModel();
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        m_loaded = true;
        return true;
    }

    void unloadModel() override
    {
        if (m_sampler) {
            llama_sampler_free(m_sampler);
            m_sampler = nullptr;
        }
        if (m_context) {
            llama_free(m_context);
            m_context = nullptr;
        }
        if (m_model) {
            llama_model_free(m_model);
            m_model = nullptr;
        }
        m_vocab = nullptr;
        m_promptTokens.clear();
        m_cancel = nullptr;
        m_loaded = false;
    }

    int tokenizePrompt(const QByteArray &payload, bool *tooLarge,
                       QString *errorId) override
    {
        if (!m_loaded || !m_vocab) {
            if (errorId)
                *errorId = QStringLiteral("model_missing");
            return 0;
        }

        QByteArray prompt = payload;
        const char *tmpl = llama_model_chat_template(m_model, nullptr);
        if (tmpl && *tmpl) {
            const QByteArray systemText =
                QByteArrayLiteral("You summarize chat messages. Follow the instructions "
                                  "in the user message exactly.");
            llama_chat_message chat[2] = {
                {"system", systemText.constData()},
                {"user", prompt.constData()},
            };
            QByteArray buffer(std::max<qsizetype>(1024, 2 * (systemText.size() + prompt.size())),
                              '\0');
            int32_t needed = llama_chat_apply_template(
                tmpl, chat, 2, true, buffer.data(), int32_t(buffer.size()));
            if (needed < 0) {
                if (errorId)
                    *errorId = QStringLiteral("engine_failed");
                return 0;
            }
            if (needed > buffer.size()) {
                buffer.resize(needed);
                needed = llama_chat_apply_template(
                    tmpl, chat, 2, true, buffer.data(), int32_t(buffer.size()));
                if (needed < 0 || needed > buffer.size()) {
                    if (errorId)
                        *errorId = QStringLiteral("engine_failed");
                    return 0;
                }
            }
            prompt = buffer.left(needed);
        }

        m_promptTokens.resize(size_t(kContextTokens) + 1);
        int32_t count = llama_tokenize(
            m_vocab, prompt.constData(), int32_t(prompt.size()),
            m_promptTokens.data(), int32_t(m_promptTokens.size()), true, true);
        if (count < 0) {
            if (count == INT32_MIN) {
                if (errorId)
                    *errorId = QStringLiteral("engine_failed");
                return 0;
            }
            const int required = -count;
            if (required > kContextTokens) {
                *tooLarge = true;
                return 0;
            }
            m_promptTokens.resize(size_t(required));
            count = llama_tokenize(
                m_vocab, prompt.constData(), int32_t(prompt.size()),
                m_promptTokens.data(), int32_t(m_promptTokens.size()), true, true);
            if (count < 0) {
                if (errorId)
                    *errorId = QStringLiteral("engine_failed");
                return 0;
            }
        }
        if (count == 0) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return 0;
        }
        if (count > kContextTokens) {
            *tooLarge = true;
            return 0;
        }
        m_promptTokens.resize(size_t(count));
        return count;
    }

    bool beginGeneration(const GenParams &params,
                         const std::atomic_bool &cancelled,
                         QString *errorId) override
    {
        if (!m_loaded || !m_context) {
            if (errorId)
                *errorId = QStringLiteral("model_missing");
            return false;
        }
        // A cancelled job leaves its prompt and tokens in the KV cache.
        llama_memory_t memory = llama_get_memory(m_context);
        if (!memory || !llama_memory_seq_rm(memory, 0, -1, -1)) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        m_cancel = &cancelled;
        if (m_sampler) {
            llama_sampler_free(m_sampler);
            m_sampler = nullptr;
        }
        m_sampler = llama_sampler_chain_init(llama_sampler_chain_default_params());
        if (!m_sampler) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        // Without it a small model repeats one line until the limit.
        llama_sampler_chain_add(
            m_sampler, llama_sampler_init_penalties(
                           llama_vocab_n_tokens(llama_model_get_vocab(m_model)),
                           256, 1.1f, 0.0f, 0.0f));
        if (params.temperature <= 0.0) {
            llama_sampler_chain_add(m_sampler, llama_sampler_init_greedy());
        } else {
            llama_sampler_chain_add(m_sampler, llama_sampler_init_top_p(0.9f, 1));
            llama_sampler_chain_add(
                m_sampler, llama_sampler_init_temp(float(params.temperature)));
            llama_sampler_chain_add(m_sampler, llama_sampler_init_dist(0x9e3779b9u));
        }

        m_lastToken = LLAMA_TOKEN_NULL;
        m_generated = 0;
        llama_batch batch = llama_batch_get_one(
            m_promptTokens.data(), int32_t(m_promptTokens.size()));
        const int32_t rc = llama_decode(m_context, batch);
        if (cancelled.load()) {
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return false;
        }
        if (rc != 0) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        return true;
    }

    bool nextToken(const std::atomic_bool &cancelled, qint32 *token,
                   QString *errorId) override
    {
        if (!m_context || !m_sampler) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        if (cancelled.load()) {
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return false;
        }
        if (m_generated > 0) {
            llama_token previous = m_lastToken;
            llama_batch batch = llama_batch_get_one(&previous, 1);
            const int32_t rc = llama_decode(m_context, batch);
            if (cancelled.load()) {
                if (errorId)
                    *errorId = QStringLiteral("cancelled");
                return false;
            }
            if (rc != 0) {
                if (errorId)
                    *errorId = QStringLiteral("engine_failed");
                return false;
            }
        }

        const llama_token sampled = llama_sampler_sample(m_sampler, m_context, -1);
        if (sampled == LLAMA_TOKEN_NULL) {
            if (errorId)
                *errorId = QStringLiteral("engine_failed");
            return false;
        }
        llama_sampler_accept(m_sampler, sampled);
        m_lastToken = sampled;
        ++m_generated;
        *token = qint32(sampled);
        return true;
    }

    bool isEndOfGeneration(qint32 token) const override
    {
        return !m_vocab || token < 0 || llama_vocab_is_eog(m_vocab, token);
    }

    QString tokenText(qint32 token) const override
    {
        if (!m_vocab)
            return {};
        char buffer[256];
        int32_t size = llama_token_to_piece(m_vocab, token, buffer,
                                            int32_t(sizeof(buffer)), 0, false);
        if (size < 0) {
            const int needed = -size;
            if (needed > 4096)
                return {};
            QByteArray expanded(needed, '\0');
            size = llama_token_to_piece(m_vocab, token, expanded.data(),
                                        int32_t(expanded.size()), 0, false);
            if (size < 0)
                return {};
            return QString::fromUtf8(expanded.constData(), size);
        }
        return QString::fromUtf8(buffer, size);
    }

private:
    static bool abortCallback(void *data)
    {
        const auto *self = static_cast<const LlamaCppDriver *>(data);
        return self->m_cancel && self->m_cancel->load();
    }

    QString m_version;
    llama_model *m_model = nullptr;
    llama_context *m_context = nullptr;
    llama_sampler *m_sampler = nullptr;
    const llama_vocab *m_vocab = nullptr;
    const std::atomic_bool *m_cancel = nullptr;
    std::vector<llama_token> m_promptTokens;
    llama_token m_lastToken = LLAMA_TOKEN_NULL;
    int m_generated = 0;
    bool m_loaded = false;
};

std::unique_ptr<LlamaDriver> createLlamaDriver()
{
    return std::make_unique<LlamaCppDriver>();
}

} // namespace lightning::ai::llama
