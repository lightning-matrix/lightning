#pragma once

#include "ggml-backend.h"

#include <cstddef>
#include <cstdint>

#define LLAMA_TOKEN_NULL -1

typedef enum ggml_log_level {
    GGML_LOG_LEVEL_NONE = 0,
    GGML_LOG_LEVEL_DEBUG = 1,
    GGML_LOG_LEVEL_INFO = 2,
    GGML_LOG_LEVEL_WARN = 3,
    GGML_LOG_LEVEL_ERROR = 4,
    GGML_LOG_LEVEL_CONT = 5,
} ggml_log_level;

typedef int32_t llama_pos;
typedef int32_t llama_token;
typedef int32_t llama_seq_id;

struct llama_vocab;
struct llama_model;
struct llama_context;
struct llama_sampler;

typedef struct llama_memory_i * llama_memory_t;
typedef void (*ggml_log_callback)(enum ggml_log_level, const char *, void *);
typedef bool (*ggml_abort_callback)(void *);

struct llama_model_params {
    int32_t n_gpu_layers = 0;
    bool vocab_only = false;
};

struct llama_context_params {
    uint32_t n_ctx = 0;
    uint32_t n_batch = 0;
    int32_t n_threads = 0;
    int32_t n_threads_batch = 0;
    ggml_abort_callback abort_callback = nullptr;
    void *abort_callback_data = nullptr;
};

typedef struct llama_sampler_chain_params {
    bool no_perf = false;
} llama_sampler_chain_params;

typedef struct llama_chat_message {
    const char *role;
    const char *content;
} llama_chat_message;

typedef struct llama_batch {
    int32_t n_tokens = 0;
    llama_token *token = nullptr;
    float *embd = nullptr;
    llama_pos *pos = nullptr;
    int32_t *n_seq_id = nullptr;
    llama_seq_id **seq_id = nullptr;
    int8_t *logits = nullptr;
} llama_batch;

extern "C" {

void llama_backend_init(void);
void llama_backend_free(void);
void llama_log_set(ggml_log_callback log_callback, void *user_data);
const char *llama_version(void);

struct llama_model_params llama_model_default_params(void);
struct llama_context_params llama_context_default_params(void);
struct llama_sampler_chain_params llama_sampler_chain_default_params(void);

struct llama_model *llama_model_load_from_file(const char *path,
                                               struct llama_model_params params);
void llama_model_free(struct llama_model *model);
const struct llama_vocab *llama_model_get_vocab(const struct llama_model *model);
const char *llama_model_chat_template(const struct llama_model *model,
                                      const char *name);

struct llama_context *llama_init_from_model(struct llama_model *model,
                                            struct llama_context_params params);
void llama_free(struct llama_context *ctx);
llama_memory_t llama_get_memory(const struct llama_context *ctx);
bool llama_memory_seq_rm(llama_memory_t mem, llama_seq_id seq_id, llama_pos p0,
                         llama_pos p1);
int32_t llama_decode(struct llama_context *ctx, struct llama_batch batch);
struct llama_batch llama_batch_get_one(llama_token *tokens, int32_t n_tokens);

int32_t llama_tokenize(const struct llama_vocab *vocab, const char *text,
                       int32_t text_len, llama_token *tokens, int32_t n_tokens_max,
                       bool add_special, bool parse_special);
int32_t llama_token_to_piece(const struct llama_vocab *vocab, llama_token token,
                             char *buf, int32_t length, int32_t lstrip,
                             bool special);
bool llama_vocab_is_eog(const struct llama_vocab *vocab, llama_token token);
int32_t llama_chat_apply_template(const char *tmpl,
                                  const struct llama_chat_message *chat,
                                  size_t n_msg, bool add_ass, char *buf,
                                  int32_t length);

struct llama_sampler *llama_sampler_chain_init(
    struct llama_sampler_chain_params params);
void llama_sampler_chain_add(struct llama_sampler *chain,
                             struct llama_sampler *sampler);
struct llama_sampler *llama_sampler_init_greedy(void);
struct llama_sampler *llama_sampler_init_top_p(float p, size_t min_keep);
struct llama_sampler *llama_sampler_init_temp(float t);
struct llama_sampler *llama_sampler_init_penalties(int32_t n_vocab, int32_t penalty_last_n,
                                                   float penalty_repeat, float penalty_freq,
                                                   float penalty_present);
int32_t llama_vocab_n_tokens(const struct llama_vocab *vocab);
struct llama_sampler *llama_sampler_init_dist(uint32_t seed);
void llama_sampler_free(struct llama_sampler *sampler);
llama_token llama_sampler_sample(struct llama_sampler *sampler,
                                 struct llama_context *ctx, int32_t idx);
void llama_sampler_accept(struct llama_sampler *sampler, llama_token token);

} // extern "C"
