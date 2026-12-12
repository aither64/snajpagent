/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_MODEL_CACHE_H
#define SNAJPAGENT_MODEL_CACHE_H

#include "config.h"
#include "fs.h"
#include "store.h"

#include "snag_jansson.h"
#include <stddef.h>
#include <stdint.h>

struct snag_model_cache {
    json_t *providers;
    uint64_t updated_at_ms;
    snag_file_info loaded_file;
    bool loaded_file_valid;
};

struct snag_token_calibration snag_model_calibration(const struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model);
int snag_model_cache_learn(struct snag_store *store, struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model,
    uint64_t bytes, uint64_t tokens, char *error, size_t error_size);

enum snag_count_capability { SNAG_COUNT_UNKNOWN, SNAG_COUNT_SUPPORTED, SNAG_COUNT_UNSUPPORTED };

enum snag_capacity_source {
    SNAG_CAPACITY_UNKNOWN,
    SNAG_CAPACITY_CATALOG,
    SNAG_CAPACITY_CONFIG,
    SNAG_CAPACITY_OBSERVED,
    SNAG_CAPACITY_STALE_CATALOG
};

/* Configured/advertised limits use zero for unknown; positive values are known. */
struct snag_model_capacity {
    uint64_t context_window_tokens;
    uint64_t max_context_window_tokens;
    uint64_t selected_context_window_tokens;
    uint64_t input_context_window_tokens;
    uint64_t max_input_tokens;
    uint64_t max_output_tokens;
    uint64_t auto_compact_input_tokens;
    uint64_t hard_input_tokens;
    unsigned int effective_context_window_percent;
    enum snag_capacity_source source;
    enum snag_count_capability count_capability;
    bool effective_context_window_derived;
    bool hard_input_known; /* Zero is a known exhausted budget, not absence. */
    bool source_bound;
    bool cache_source_mismatch;
};

void snag_model_cache_free(struct snag_model_cache *cache);
bool snag_model_limits_valid(const json_t *limits);

/* Returns 1 when models.json does not exist, 0 on success, and -1 on error. */
int snag_model_cache_load(
    struct snag_store *store, struct snag_model_cache *cache, char *error, size_t error_size);
/* Listing boundary: retain memory if unchanged, missing or invalid. Same return codes. */
int snag_model_cache_reload_if_changed(
    struct snag_store *store, struct snag_model_cache *cache, char *error, size_t error_size);
int snag_model_cache_reload(struct snag_store *, struct snag_model_cache *,
    bool *adopted, char *error, size_t error_size);
int snag_model_cache_replace(struct snag_store *store, const json_t *providers,
    uint64_t updated_at_ms, struct snag_model_cache *cache, char *error, size_t error_size);
/* Update discovered providers without discarding unrelated cached providers. */
int snag_model_cache_update(struct snag_store *store, const json_t *providers,
    uint64_t updated_at_ms, struct snag_model_cache *cache, char *error, size_t error_size);
int snag_model_cache_record(struct snag_store *store, struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model,
    enum snag_count_capability capability, uint64_t hard_input_tokens, char *error,
    size_t error_size);

const json_t *snag_model_cache_find(
    const struct snag_model_cache *cache, const char *provider, const char *model);
/* Ordinary provider-local model view over source-bound upstream facts. */
const json_t *snag_model_metadata(const struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *model);
bool snag_model_primary_allowed(const struct snag_model_cache *, const struct snag_config *,
    const struct snag_provider_config *, const char *protocol, const char *model,
    const char *effort);
int snag_model_entry(const struct snag_model_cache *cache, const struct snag_config *config,
    size_t index, const char *fallback_effort, const char **provider, const char **model,
    const char **effort);
typedef int (*snag_model_entry_fn)(
    void *, size_t, const char *, const char *, const char *, const json_t *);
int snag_model_each(const struct snag_model_cache *cache, const struct snag_config *config,
    const char *fallback_effort, snag_model_entry_fn visit, void *opaque);
struct snag_model_selection {
    const struct snag_provider_config *provider;
    char model[SNAG_CONFIG_MODEL_MAX];
    char effort[SNAG_CONFIG_EFFORT_MAX];
    bool context_set;
    struct snag_context_choice context;
};
/* Quote-aware split of a model selector into at most three slash-separated
 * components. A component wrapped in matching single or double quotes keeps
 * embedded slashes (upstream IDs such as OpenRouter's vendor/model form) and
 * loses the quotes; any other use of a quote character is malformed.
 * parts[] points into copy. Returns the component count, -1 when a fourth
 * component starts, or -2 for malformed quoting. */
int snag_model_split_selector(char *copy, char *parts[3]);
int snag_model_parse_context(const char *text, struct snag_context_choice *choice,
    char *error, size_t error_size);
/* Removes an unquoted :context suffix. Returns 1 when present, 0 when absent. */
int snag_model_context_suffix(char *selector, struct snag_context_choice *choice,
    char *error, size_t error_size);
/* A configured provider prefix disambiguates provider/model from model/effort. */
int snag_model_select(const struct snag_model_cache *cache, const struct snag_config *config,
    const char *selector, const struct snag_provider_config *fallback_provider,
    const char *fallback_effort, struct snag_model_selection *selection, char *error,
    size_t error_size);
/* Same, but also accepts the numbered entry the model listing prints ("12" or "#12"). */
int snag_model_select_selector(const struct snag_model_cache *cache,
    const struct snag_config *config, const char *selector,
    const struct snag_provider_config *fallback_provider, const char *fallback_effort,
    struct snag_model_selection *selection, char *error, size_t error_size);

const char *snag_model_best_effort(const struct snag_config *config, const char *provider,
    const char *model, const json_t *metadata, const char *fallback);

int snag_model_capacity_resolve(const struct snag_model_cache *cache,
    const struct snag_config *config, const struct snag_provider_config *provider,
    const char *model, const char *protocol, const struct snag_context_choice *choice,
    struct snag_model_capacity *capacity, char *error, size_t error_size);
const char *snag_capacity_source_name(enum snag_capacity_source source);
uint64_t snag_model_compact_threshold(
    const struct snag_provider_config *provider, const struct snag_model_capacity *capacity);

#endif
