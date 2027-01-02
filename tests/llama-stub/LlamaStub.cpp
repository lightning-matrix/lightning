#include "llama.h"

#include "LlamaStub.h"

#include <cstring>

namespace llama_stub {

State &state()
{
    static State value;
    return value;
}

void reset()
{
    state() = State{};
}

} // namespace llama_stub

struct llama_model {
};
struct llama_context {
};
struct llama_vocab {
};
struct llama_sampler {
};

void llama_backend_init(void)
{
}

void llama_backend_free(void)
{
}

void llama_log_set(ggml_log_callback, void *)
{
}

const char *llama_version(void)
{
    return "stub-1";
}

struct llama_model_params llama_model_default_params(void)
{
    return {};
}

struct llama_context_params llama_context_default_params(void)
{
    return {};
}

struct llama_sampler_chain_params llama_sampler_chain_default_params(void)
{
    return {};
}

struct llama_model *llama_model_load_from_file(const char *, struct llama_model_params)
{
    return new llama_model;
}

void llama_model_free(struct llama_model *model)
{
    delete model;
}

const struct llama_vocab *llama_model_get_vocab(const struct llama_model *model)
{
    return reinterpret_cast<const llama_vocab *>(model);
}

const char *llama_model_chat_template(const struct llama_model *, const char *)
{
    return nullptr;
}

struct llama_context *llama_init_from_model(struct llama_model *,
                                            struct llama_context_params)
{
    return new llama_context;
}

void llama_free(struct llama_context *ctx)
{
    delete ctx;
}

llama_memory_t llama_get_memory(const struct llama_context *ctx)
{
    return reinterpret_cast<llama_memory_t>(const_cast<llama_context *>(ctx));
}

bool llama_memory_seq_rm(llama_memory_t, llama_seq_id seq_id, llama_pos p0,
                         llama_pos p1)
{
    if (seq_id == 0 && p0 < 0 && p1 < 0) {
        llama_stub::state().position = 0;
        ++llama_stub::state().clears;
        return true;
    }
    return false;
}

int32_t llama_decode(struct llama_context *, struct llama_batch batch)
{
    llama_stub::state().decodeStarts.push_back(llama_stub::state().position);
    llama_stub::state().position += batch.n_tokens;
    return 0;
}

struct llama_batch llama_batch_get_one(llama_token *tokens, int32_t n_tokens)
{
    llama_batch batch;
    batch.n_tokens = n_tokens;
    batch.token = tokens;
    return batch;
}

int32_t llama_tokenize(const struct llama_vocab *, const char *, int32_t,
                       llama_token *tokens, int32_t n_tokens_max, bool, bool)
{
    constexpr int32_t count = 4;
    if (n_tokens_max < count)
        return -count;
    for (int32_t i = 0; i < count; ++i)
        tokens[i] = 10 + i;
    return count;
}

int32_t llama_token_to_piece(const struct llama_vocab *, llama_token, char *buf,
                             int32_t length, int32_t, bool)
{
    if (length < 1)
        return -1;
    buf[0] = 'x';
    return 1;
}

bool llama_vocab_is_eog(const struct llama_vocab *, llama_token token)
{
    return token == 2;
}

int32_t llama_chat_apply_template(const char *, const struct llama_chat_message *,
                                  size_t, bool, char *, int32_t)
{
    return -1;
}

struct llama_sampler *llama_sampler_chain_init(struct llama_sampler_chain_params)
{
    return new llama_sampler;
}

void llama_sampler_chain_add(struct llama_sampler *, struct llama_sampler *sampler)
{
    delete sampler;
}

struct llama_sampler *llama_sampler_init_greedy(void)
{
    return new llama_sampler;
}

struct llama_sampler *llama_sampler_init_top_p(float, size_t)
{
    return new llama_sampler;
}

struct llama_sampler *llama_sampler_init_temp(float)
{
    return new llama_sampler;
}

struct llama_sampler *llama_sampler_init_penalties(int32_t, int32_t, float, float, float)
{
    return new llama_sampler;
}

int32_t llama_vocab_n_tokens(const struct llama_vocab *)
{
    return 1;
}

struct llama_sampler *llama_sampler_init_dist(uint32_t)
{
    return new llama_sampler;
}

void llama_sampler_free(struct llama_sampler *sampler)
{
    delete sampler;
}

llama_token llama_sampler_sample(struct llama_sampler *, struct llama_context *,
                                 int32_t)
{
    return 10;
}

void llama_sampler_accept(struct llama_sampler *, llama_token)
{
}
