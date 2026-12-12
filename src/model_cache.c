/* SPDX-License-Identifier: GPL-2.0-only */
#include "model_cache.h"
#include "fs.h"

#include "base.h"
#include "json.h"
#include "store_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SNAG_MODEL_CACHE_FILE_MAX (8u * 1024u * 1024u)
#define SNAG_MODEL_CACHE_MODELS_MAX 4096u
#define SNAG_MODEL_CACHE_ENTRIES_MAX 32768u
#define SNAG_MODEL_CACHE_INPUT_MAX (32u * 1024u * 1024u)
#define SNAG_MODEL_CACHE_SCHEMA 1u

void
snag_model_cache_free(struct snag_model_cache *cache)
{
    json_decref(cache->providers);
    *cache = (struct snag_model_cache){0};
}

static bool
capacity_limits_valid(const struct snag_model_capacity *c)
{
    uint64_t maximum = c->max_context_window_tokens ? c->max_context_window_tokens
                                                   : c->context_window_tokens;

    return (!maximum || (c->context_window_tokens <= maximum &&
                            c->input_context_window_tokens <= maximum &&
                            c->max_input_tokens <= maximum)) &&
           (!c->context_window_tokens ||
               (c->max_output_tokens <= c->context_window_tokens &&
                   c->auto_compact_input_tokens <= c->context_window_tokens));
}

static bool
read_limits(const json_t *limits, struct snag_model_capacity *c)
{
    uint64_t percent = 0u;

    if (!snag_json_exact_keys(limits,
            "auto_compact_input_tokens context_window_tokens effective_context_window_percent "
            "input_context_window_tokens max_context_window_tokens max_input_tokens "
            "max_output_tokens") ||
        !snag_json_nullable_limit(limits, "context_window_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX,
            &c->context_window_tokens) ||
        !snag_json_nullable_limit(limits, "max_context_window_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX,
            &c->max_context_window_tokens) ||
        !snag_json_nullable_limit(limits, "input_context_window_tokens",
            SNAG_CONFIG_TOKEN_LIMIT_MAX, &c->input_context_window_tokens) ||
        !snag_json_nullable_limit(
            limits, "max_input_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX, &c->max_input_tokens) ||
        !snag_json_nullable_limit(
            limits, "max_output_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX, &c->max_output_tokens) ||
        !snag_json_nullable_limit(limits, "auto_compact_input_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX,
            &c->auto_compact_input_tokens) ||
        !snag_json_nullable_limit(limits, "effective_context_window_percent", 100u, &percent))
        return false;
    c->effective_context_window_percent = (unsigned int)percent;
    return capacity_limits_valid(c);
}

bool
snag_model_limits_valid(const json_t *limits)
{
    struct snag_model_capacity capacity = {0};
    return read_limits(limits, &capacity);
}

static struct snag_token_calibration
read_calibration(const json_t *value)
{
    struct snag_token_calibration sample = {0};
    if (value) {
        (void)snag_json_integer_u64(value, "bytes", &sample.bytes);
        (void)snag_json_integer_u64(value, "tokens", &sample.tokens);
        (void)snag_json_integer_u64(value, "samples", &sample.samples);
    }
    return sample;
}

static bool
calibration_valid(const json_t *value)
{
    if (!value) return true;
    struct snag_token_calibration sample = read_calibration(value);
    return json_is_object(value) &&
           snag_json_exact_keys((json_t *)value, "bytes tokens samples") &&
           sample.bytes && sample.tokens && sample.samples;
}

static bool
accounting_valid(const json_t *model)
{
    uint64_t hard;
    uint64_t tokens;
    uint64_t bytes;
    const char *state = snag_json_string(model, "count_capability");

    return state && (snag_string_in(state, "unknown supported unsupported")) &&
           snag_json_integer_u64(model, "observed_hard_input_tokens", &hard) == 0 &&
           snag_json_integer_u64(model, "observed_input_tokens", &tokens) == 0 &&
           snag_json_integer_u64(model, "observed_input_bytes", &bytes) == 0 &&
           hard <= SNAG_CONFIG_TOKEN_LIMIT_MAX && tokens <= SNAG_CONFIG_TOKEN_LIMIT_MAX &&
           bytes <= SNAG_MODEL_CACHE_INPUT_MAX && !!tokens == !!bytes &&
           calibration_valid(json_object_get(model, "token_calibration"));
}

static bool
model_valid(const json_t *model, bool cached)
{
    json_t *fallback;
    json_t *efforts;

    if (!json_is_object(model) ||
        !snag_json_arg_keys(model,
            cached ? "count_capability default_effort efforts id limits "
                     "observed_hard_input_tokens observed_input_tokens observed_input_bytes"
                   : "default_effort efforts id limits",
            cached ? "token_calibration ultrafast" : "ultrafast", NULL, 0u) ||
        !snag_json_bounded_string(json_object_get(model, "id"), SNAG_CONFIG_MODEL_MAX - 1u) ||
        !snag_model_limits_valid(json_object_get(model, "limits")))
        return false;
    json_t *ultra = json_object_get(model, "ultrafast");
    if ((ultra && !json_is_boolean(ultra)) || (cached && !accounting_valid(model))) return false;
    fallback = json_object_get(model, "default_effort");
    if (!json_is_null(fallback) && !snag_json_bounded_string(fallback, SNAG_CONFIG_EFFORT_MAX - 1u))
        return false;
    efforts = json_object_get(model, "efforts");
    return snag_config_efforts_valid(efforts);
}

static bool
providers_valid(const json_t *providers, bool cached)
{
    size_t total_models = 0u;
    size_t total_entries = 0u;
    /* Names as a set: a catalog is bounded by the cache file, not a count cap. */
    json_t *names = json_object();
    bool valid = false;

    if (!names) return false;
    if (!json_is_array(providers) || json_array_size(providers) == 0u) goto out;
    for (size_t i = 0; i < json_array_size(providers); ++i) {
        json_t *provider = json_array_get(providers, i);
        json_t *models;
        const char *name;
        const char *protocol;

        if (!json_is_object(provider) ||
            !snag_json_exact_keys(provider, "base_url models name protocol") ||
            !snag_json_bounded_string(
                json_object_get(provider, "name"), SNAG_CONFIG_PROVIDER_NAME_MAX) ||
            !snag_json_bounded_string(json_object_get(provider, "base_url"), SNAG_CONFIG_URL_MAX) ||
            !snag_json_bounded_string(json_object_get(provider, "protocol"), 6u) ||
            !(protocol = snag_json_string(provider, "protocol")) ||
            (!snag_string_in(protocol, "codex openai")) ||
            !(name = snag_json_string(provider, "name")) ||
            !json_is_array((models = json_object_get(provider, "models"))) ||
            json_array_size(models) > SNAG_MODEL_CACHE_MODELS_MAX - total_models)
            goto out;
        if (json_object_get(names, name) || json_object_set_new(names, name, json_integer(0)) < 0)
            goto out;
        total_models += json_array_size(models);
        for (size_t j = 0; j < json_array_size(models); ++j) {
            json_t *model = json_array_get(models, j);
            json_t *efforts;
            size_t variants;
            const char *id;
            if (!model_valid(model, cached) || !(id = snag_json_string(model, "id"))) goto out;
            efforts = json_object_get(model, "efforts");
            variants = json_array_size(efforts);
            if (variants == 0u) variants = 1u;
            if (variants > SNAG_MODEL_CACHE_ENTRIES_MAX - total_entries) goto out;
            total_entries += variants;
            for (size_t k = 0; k < j; ++k)
                if (strcmp(snag_json_string(json_array_get(models, k), "id"), id) == 0) goto out;
        }
    }
    valid = true;
out:
    json_decref(names);
    return valid;
}

static const json_t *
provider_entry(const json_t *providers, const char *name)
{
    for (size_t i = 0; providers && i < json_array_size(providers); ++i) {
        json_t *entry = json_array_get(providers, i);
        if (strcmp(snag_json_string(entry, "name"), name) == 0) return entry;
    }
    return NULL;
}

static int
decode_cache(const unsigned char *data, size_t len, struct snag_model_cache *cache, char *error,
    size_t error_size)
{
    json_t *root;
    json_t *providers;
    json_t *copy;
    uint64_t updated;
    uint64_t schema;

    root = snag_json_load_strict(data, len, SNAG_MODEL_CACHE_FILE_MAX, error, error_size);
    if (!root || !json_is_object(root) ||
        !snag_json_exact_keys(root, "providers schema_version updated_at_ms") ||
        snag_json_integer_u64(root, "schema_version", &schema) < 0 ||
        schema != SNAG_MODEL_CACHE_SCHEMA ||
        snag_json_integer_u64(root, "updated_at_ms", &updated) < 0 || updated == 0u ||
        !providers_valid((providers = json_object_get(root, "providers")), true)) {
        snag_errorf(error, error_size, "model cache is unusable; use /model cache while idle");
        json_decref(root);
        return snag_errno(EINVAL);
    }
    copy = json_incref(providers);
    json_decref(root);
    snag_model_cache_free(cache);
    cache->providers = copy;
    cache->updated_at_ms = updated;
    return 0;
}

static bool
same_cache_file(const snag_file_info *a, const snag_file_info *b)
{
    if (a->st_dev != b->st_dev || a->st_ino != b->st_ino || a->st_size != b->st_size ||
        a->st_mtime != b->st_mtime)
        return false;
#ifndef _WIN32
    if (a->st_ctime != b->st_ctime) return false;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    if (a->st_mtimespec.tv_nsec != b->st_mtimespec.tv_nsec ||
        a->st_ctimespec.tv_nsec != b->st_ctimespec.tv_nsec)
        return false;
#else
    if (a->st_mtim.tv_nsec != b->st_mtim.tv_nsec || a->st_ctim.tv_nsec != b->st_ctim.tv_nsec)
        return false;
#endif
#endif
    return true;
}

static int
load_cache(struct snag_store *store, struct snag_model_cache *cache, bool only_changed,
    bool *adopted, char *error, size_t error_size)
{
    snag_file_info st;
    int fd;
    int rc = -1;

    if (adopted) *adopted = false;
    if (!store || store->root_fd < 0 || !cache) return snag_errno(EINVAL);
    fd = snag_open_read_security_at(store->root_fd, "models.json", false);
    if (fd < 0) {
        if (errno == ENOENT) return 1;
        return snag_errorf(error, error_size, "cannot open model cache: %s", strerror(errno));
    }
    struct snag_buf data = {.max = SNAG_MODEL_CACHE_FILE_MAX};
    struct snag_file_privacy privacy;
    if (snag_fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || snag_fd_privacy(fd, &privacy) < 0 ||
        !privacy.real_owner || !privacy.private_access || st.st_size <= 0 ||
        (uintmax_t)st.st_size > SNAG_MODEL_CACHE_FILE_MAX) {
        (void)snag_fail(error, error_size, EACCES,
            "model cache must be a private user-owned regular file no larger than 8 MiB");
        goto out;
    }
    if (only_changed && cache->loaded_file_valid && same_cache_file(&cache->loaded_file, &st)) {
        rc = 0;
        goto out;
    }
    int read_rc = snag_buf_read(&data, fd);
    if (read_rc < 0) {
        snag_errorf(error, error_size,
            read_rc == -2 ? "model cache exceeds 8 MiB" : "cannot read model cache: %s",
            strerror(errno));
        goto out;
    }
    snag_file_info after;
    if (snag_fstat(fd, &after) < 0 || !same_cache_file(&st, &after)) {
        (void)snag_fail(
            error, error_size, ESTALE, "model cache changed while reading; retry /model");
        goto out;
    }
    rc = decode_cache(data.data, data.len, cache, error, error_size);
    if (rc == 0) {
        cache->loaded_file = st;
        cache->loaded_file_valid = true;
        if (adopted) *adopted = true;
    }
out: {
    int saved = errno;
    snag_buf_free(&data);
    (void)close(fd);
    errno = saved;
}
    return rc;
}

int
snag_model_cache_load(
    struct snag_store *store, struct snag_model_cache *cache, char *error, size_t error_size)
{
    return load_cache(store, cache, false, NULL, error, error_size);
}

int
snag_model_cache_reload(struct snag_store *store, struct snag_model_cache *cache,
    bool *adopted, char *error, size_t error_size)
{
    return load_cache(store, cache, true, adopted, error, error_size);
}

int
snag_model_cache_reload_if_changed(
    struct snag_store *store, struct snag_model_cache *cache, char *error, size_t error_size)
{
    return snag_model_cache_reload(store, cache, NULL, error, error_size);
}

static int
lock_cache(struct snag_store *store, char *error, size_t error_size)
{
    int fd;
    int saved;

    fd = snag_create_private_at(store->root_fd, "models.lock", false);
    if (fd < 0)
        return snag_errorf(error, error_size, "cannot open model cache lock: %s", strerror(errno));
    if (snag_store_verify_private_fd(fd, false, "model cache lock", error, error_size) < 0)
        goto fail;
    if (snag_lock_file(fd, true) < 0) {
        snag_errorf(error, error_size, "cannot lock model cache: %s", strerror(errno));
        goto fail;
    }
    return fd;
fail:
    saved = errno;
    (void)close(fd);
    errno = saved;
    return -1;
}

static int
write_cache(struct snag_store *store, const json_t *providers, uint64_t updated_at_ms,
    struct snag_model_cache *cache, char *error, size_t error_size)
{
    json_t *root = NULL;
    char id[SNAG_ID_HEX_LEN + 1u];
    char tmp_name[64] = {0};
    int fd = -1;
    int rc = -1;
    int saved;

    if (!store || store->root_fd < 0 || !cache || !updated_at_ms ||
        updated_at_ms > (uint64_t)INT64_MAX || !providers_valid(providers, true)) {
        return snag_fail(error, error_size, EINVAL, "refusing to write an invalid model cache");
    }
    root = json_pack("{s:O,s:i,s:I}", "providers", providers, "schema_version",
        SNAG_MODEL_CACHE_SCHEMA, "updated_at_ms", (json_int_t)updated_at_ms);
    struct snag_buf data = {.max = SNAG_MODEL_CACHE_FILE_MAX};
    if (!root || snag_json_canonical(root, &data) < 0 || snag_buf_putc(&data, '\n') < 0 ||
        snag_random_id(id) < 0) {
        snag_errorf(error, error_size, "cannot encode model cache");
        goto out;
    }
    (void)snprintf(tmp_name, sizeof(tmp_name), "models.json.tmp.%s", id);
    fd = snag_create_private_at(store->root_fd, tmp_name, true);
    if (fd < 0) {
        snag_errorf(error, error_size, "cannot create model cache: %s", strerror(errno));
        goto out;
    }
    snag_file_info written;
    if (snag_write_full(fd, data.data, data.len) < 0 ||
        snag_fstat(fd, &written) < 0) {
        snag_errorf(error, error_size, "cannot write model cache: %s", strerror(errno));
        goto out;
    }
    if (snag_rename_at(store->root_fd, tmp_name, store->root_fd, "models.json") < 0) {
        snag_errorf(error, error_size, "cannot install model cache: %s", strerror(errno));
        goto out;
    }
    tmp_name[0] = '\0';
    if (snag_fstat(fd, &written) < 0) {
        snag_errorf(error, error_size, "cannot stat model cache: %s", strerror(errno));
        goto out;
    }
    if (close(fd) < 0) {
        fd = -1;
        snag_errorf(error, error_size, "cannot close model cache: %s", strerror(errno));
        goto out;
    }
    fd = -1;
    /* Keep one reference after the root object releases its reference. */
    json_incref((json_t *)providers);
    snag_model_cache_free(cache);
    cache->providers = (json_t *)providers;
    cache->updated_at_ms = updated_at_ms;
    cache->loaded_file = written;
    cache->loaded_file_valid = true;
    rc = 0;
out:
    saved = errno;
    if (fd >= 0) (void)close(fd);
    if (rc < 0 && tmp_name[0]) (void)snag_unlink_at(store->root_fd, tmp_name, false);
    json_decref(root);
    snag_buf_free(&data);
    errno = saved;
    return rc;
}

static int
prepare_accounting(json_t *model, const json_t *old)
{
    if (json_object_set_new(model, "count_capability", json_string("unknown")) < 0) return -1;
    json_t *calibration = old ? json_object_get(old, "token_calibration") : NULL;
    if (calibration && json_object_set(model, "token_calibration", calibration) < 0) return -1;
    /* Schema-1 placeholders: old samples are readable but never learned or used. */
    if (json_object_set_new(model, "observed_input_tokens", json_integer(0)) < 0 ||
        json_object_set_new(model, "observed_input_bytes", json_integer(0)) < 0)
        return -1;
    return json_object_set_new(model, "observed_hard_input_tokens",
        old ? json_incref(json_object_get(old, "observed_hard_input_tokens")) : json_integer(0));
}

static int
replace_providers(struct snag_store *store, const json_t *providers, uint64_t updated_at_ms,
    struct snag_model_cache *cache, bool keep_other_providers, char *error, size_t error_size)
{
    struct snag_model_cache previous = {0};
    json_t *prepared = NULL;
    int lock_fd;
    int rc = -1;

    if (!store || store->root_fd < 0 || !cache || !updated_at_ms ||
        updated_at_ms > (uint64_t)INT64_MAX || !providers_valid(providers, false)) {
        return snag_fail(error, error_size, EINVAL, "invalid model cache replacement");
    }
    lock_fd = lock_cache(store, error, error_size);
    if (lock_fd < 0) return -1;
    if (snag_model_cache_load(store, &previous, error, error_size) < 0 && errno != EINVAL) goto out;
    prepared = json_deep_copy(providers);
    if (!prepared) {
        (void)snag_fail(error, error_size, ENOMEM, "cannot copy model catalog");
        goto out;
    }
    for (size_t i = 0; i < json_array_size(prepared); ++i) {
        json_t *after = json_array_get(prepared, i);
        const char *name = snag_json_string(after, "name");
        const json_t *before = provider_entry(previous.providers, name);
        bool bound =
            before &&
            strcmp(snag_json_string(before, "base_url"), snag_json_string(after, "base_url")) ==
                0 &&
            strcmp(snag_json_string(before, "protocol"), snag_json_string(after, "protocol")) == 0;
        json_t *models = json_object_get(after, "models");

        for (size_t j = 0; j < json_array_size(models); ++j) {
            json_t *model = json_array_get(models, j);
            const json_t *old_model =
                bound ? snag_model_cache_find(&previous, name, snag_json_string(model, "id"))
                      : NULL;

            if (prepare_accounting(model, old_model) < 0) {
                (void)snag_fail(error, error_size, ENOMEM, "cannot preserve model accounting");
                goto out;
            }
        }
    }
    if (keep_other_providers) {
        for (size_t i = 0; i < json_array_size(previous.providers); ++i) {
            json_t *entry = json_array_get(previous.providers, i);
            if (!provider_entry(prepared, snag_json_string(entry, "name")) &&
                json_array_append(prepared, entry) < 0) {
                (void)snag_fail(error, error_size, ENOMEM, "cannot preserve provider cache");
                goto out;
            }
        }
    }
    if (error_size) error[0] = '\0';
    rc = write_cache(store, prepared, updated_at_ms, cache, error, error_size);
out:
    json_decref(prepared);
    snag_model_cache_free(&previous);
    (void)close(lock_fd);
    return rc;
}

int
snag_model_cache_replace(struct snag_store *store, const json_t *providers, uint64_t updated_at_ms,
    struct snag_model_cache *cache, char *error, size_t error_size)
{
    return replace_providers(store, providers, updated_at_ms, cache, false, error, error_size);
}

int
snag_model_cache_update(struct snag_store *store, const json_t *providers, uint64_t updated_at_ms,
    struct snag_model_cache *cache, char *error, size_t error_size)
{
    return replace_providers(store, providers, updated_at_ms, cache, true, error, error_size);
}

static json_t *
bound_model(const struct snag_model_cache *cache, const struct snag_provider_config *provider,
    const char *protocol, const char *model)
{
    const json_t *source = provider_entry(cache ? cache->providers : NULL, provider->name);

    if (!source || strcmp(snag_json_string(source, "base_url"), provider->base_url) ||
        strcmp(snag_json_string(source, "protocol"), protocol))
        return NULL;
    return (json_t *)snag_model_cache_find(cache, provider->name, model);
}

struct snag_token_calibration
snag_model_calibration(const struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model)
{
    const json_t *source = provider_entry(cache->providers, provider->name);
    if (!source || strcmp(snag_json_string(source, "base_url"), provider->base_url) ||
        strcmp(snag_json_string(source, "protocol"), protocol))
        return (struct snag_token_calibration){0};
    const json_t *item = snag_model_cache_find(cache, provider->name,
        snag_config_model_upstream(provider, model));
    return read_calibration(json_object_get(item, "token_calibration"));
}

static int
record_observation(
    json_t *item, enum snag_count_capability capability, uint64_t hard_input_tokens,
    uint64_t bytes, uint64_t tokens, bool apply)
{
    const char *next = capability == SNAG_COUNT_SUPPORTED ? "supported" : "unsupported";
    bool count_changed = capability != SNAG_COUNT_UNKNOWN &&
                         strcmp(snag_json_string(item, "count_capability"), next) != 0;
    uint64_t value = 0u;

    (void)snag_json_integer_u64(item, "observed_hard_input_tokens", &value);
    bool limit_changed = hard_input_tokens && (!value || hard_input_tokens < value);
    if (!count_changed && !limit_changed && !bytes) return 0;
    if (!apply) return 1;
    if (bytes) {
        struct snag_token_calibration sample =
            read_calibration(json_object_get(item, "token_calibration"));
        snag_token_calibration_add(&sample, bytes, tokens);
        if (json_object_set_new(item, "token_calibration", json_pack("{s:I,s:I,s:I}",
                "bytes", (json_int_t)sample.bytes, "tokens", (json_int_t)sample.tokens,
                "samples", (json_int_t)sample.samples)) < 0)
            return -1;
    }
    if (count_changed && json_object_set_new(item, "count_capability", json_string(next)) < 0) {
        return -1;
    }
    if (limit_changed && json_object_set_new(item, "observed_hard_input_tokens",
                             json_integer((json_int_t)hard_input_tokens)) < 0)
        return -1;
    return 1;
}

static int
cache_record(struct snag_store *store, struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model,
    enum snag_count_capability capability, uint64_t hard_input_tokens,
    uint64_t bytes, uint64_t tokens, char *error, size_t error_size)
{
    if (!store || !cache || !provider || !protocol || !model || !*model ||
        capability > SNAG_COUNT_UNSUPPORTED || hard_input_tokens > SNAG_CONFIG_TOKEN_LIMIT_MAX ||
        (capability == SNAG_COUNT_UNKNOWN && !hard_input_tokens && !bytes) ||
        !!bytes != !!tokens || bytes > INT64_MAX / 2u || tokens > INT64_MAX / 2u)
        return snag_errno(EINVAL);
    model = snag_config_model_upstream(provider, model);
    json_t *item = bound_model(cache, provider, protocol, model);
    if (!item) return 1;
    if (!record_observation(item, capability, hard_input_tokens, bytes, tokens, false)) return 0;

    /* Accounting cannot import a catalog refreshed by another running session.
     * Copy only the changed path; retained snapshots and immutable model
     * metadata stay shared instead of cloning the whole discovered catalog. */
    const json_t *entry = provider_entry(cache->providers, provider->name);
    json_t *models = json_object_get(entry, "models");
    size_t provider_index = 0u, model_index = 0u;
    while (json_array_get(cache->providers, provider_index) != entry) ++provider_index;
    while (json_array_get(models, model_index) != item) ++model_index;
    struct snag_model_cache staged = *cache, disk = {0};
    json_t *next_entry = json_copy((json_t *)entry), *next_models = json_copy(models);
    json_t *next_item = json_copy(item);
    int lock_fd = -1;
    int rc = -1;

    staged.providers = json_copy(cache->providers);
    if (!staged.providers || !next_entry || !next_models || !next_item ||
        json_array_set(next_models, model_index, next_item) < 0 ||
        json_object_set(next_entry, "models", next_models) < 0 ||
        json_array_set(staged.providers, provider_index, next_entry) < 0 ||
        record_observation(next_item, capability, hard_input_tokens, bytes, tokens, true) < 0)
        goto memory_error;
    lock_fd = lock_cache(store, error, error_size);
    if (lock_fd < 0) goto out;
    int loaded = snag_model_cache_load(store, &disk, error, error_size);
    if (loaded < 0) goto out;
    item = loaded == 0 ? bound_model(&disk, provider, protocol, model) : NULL;
    if (item) {
        int changed = record_observation(item, capability, hard_input_tokens, bytes, tokens, true);
        if (changed < 0) goto memory_error;
        if (changed &&
            write_cache(store, disk.providers, disk.updated_at_ms, &disk, error, error_size) < 0)
            goto out;
    }
    /* Removed/rebound disk models stay removed. Preserve the last imported stamp
     * so the next listing can still notice any intervening catalog replacement. */
    snag_model_cache_free(cache);
    *cache = staged;
    staged = (struct snag_model_cache){0};
    rc = 0;
    goto out;
memory_error:
    (void)snag_fail(error, error_size, ENOMEM, "cannot update model cache observation");
out:
    json_decref(next_item);
    json_decref(next_models);
    json_decref(next_entry);
    snag_model_cache_free(&staged);
    snag_model_cache_free(&disk);
    if (lock_fd >= 0) (void)close(lock_fd);
    return rc;
}

int
snag_model_cache_record(struct snag_store *store, struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model,
    enum snag_count_capability capability, uint64_t hard_input_tokens, char *error,
    size_t error_size)
{
    return cache_record(store, cache, provider, protocol, model, capability,
        hard_input_tokens, 0u, 0u, error, error_size);
}

int
snag_model_cache_learn(struct snag_store *store, struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *protocol, const char *model,
    uint64_t bytes, uint64_t tokens, char *error, size_t error_size)
{
    return cache_record(store, cache, provider, protocol, model, SNAG_COUNT_UNKNOWN,
        0u, bytes, tokens, error, error_size);
}

const json_t *
snag_model_cache_find(const struct snag_model_cache *cache, const char *provider, const char *model)
{
    const json_t *entry;
    json_t *models;

    if (!cache || !cache->providers || !provider || !model) return NULL;
    entry = provider_entry(cache->providers, provider);
    if (!entry) return NULL;
    models = json_object_get(entry, "models");
    for (size_t i = 0; i < json_array_size(models); ++i)
        if (strcmp(snag_json_string(json_array_get(models, i), "id"), model) == 0)
            return json_array_get(models, i);
    return NULL;
}

static int
effort_rank(const char *effort)
{
    static const char *const ordered[] = {
        "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"};
    for (size_t i = 0; i < sizeof(ordered) / sizeof(ordered[0]); ++i)
        if (strcmp(effort, ordered[i]) == 0) return (int)i;
    return -1;
}

static const json_t *
model_efforts(const struct snag_config *config, const char *provider, const char *model,
    const json_t *metadata)
{
    struct snag_model_limit_config rule = {0};
    if (config) (void)snag_config_resolve_limits(config, provider, model, &rule, NULL);
    return rule.reasoning_efforts ? rule.reasoning_efforts : json_object_get(metadata, "efforts");
}

static bool
includes_effort(const json_t *efforts, const char *effort)
{
    size_t i;
    json_t *value;
    json_array_foreach((json_t *)efforts, i, value) {
        if (!strcmp(json_string_value(value), effort)) return true;
    }
    return false;
}

bool
snag_model_primary_allowed(const struct snag_model_cache *cache, const struct snag_config *config,
    const struct snag_provider_config *provider, const char *protocol, const char *model,
    const char *effort)
{
    const char *upstream = snag_config_model_upstream(provider, model);
    if (snag_string_in(model, "default none") || snag_string_in(upstream, "default none") ||
        !strcmp(effort, "default"))
        return false;

    const json_t *configured = model_efforts(config, provider->name, model, NULL);
    if (configured && !includes_effort(configured, effort)) return false;
    if (!strcmp(config->provider, provider->name) && !strcmp(config->model, model) &&
        !strcmp(config->reasoning_effort, effort))
        return true;
    for (size_t i = 0u; i < config->model_limit_count; ++i) {
        const struct snag_model_limit_config *rule = &config->model_limits[i];
        if (!strcmp(rule->provider, provider->name) && !strcmp(rule->model, model) &&
            !strchr(rule->model, '*') && includes_effort(rule->reasoning_efforts, effort))
            return true;
    }

    /* A provider-wide rule can constrain or fill in efforts on a known model.
     * It cannot supply the model's identity by itself. */
    const json_t *metadata = bound_model(cache, provider, protocol, upstream);
    const json_t *advertised = json_object_get(metadata, "efforts");
    return metadata && (json_array_size(advertised) ? includes_effort(advertised, effort) :
        configured != NULL);
}

const char *
snag_model_best_effort(const struct snag_config *config, const char *provider, const char *model,
    const json_t *metadata, const char *fallback)
{
    const json_t *efforts;
    json_t *fallback_value;
    const char *best = NULL;
    int best_rank = -1;

    efforts = model_efforts(config, provider, model, metadata);
    for (size_t i = 0; i < json_array_size(efforts); ++i) {
        const char *effort = json_string_value(json_array_get(efforts, i));
        int rank = effort_rank(effort);
        if (!best) best = effort;
        if (rank > best_rank) {
            best = effort;
            best_rank = rank;
        }
    }
    if (best) return best;
    fallback_value = json_object_get(metadata, "default_effort");
    if (json_is_string(fallback_value)) return json_string_value(fallback_value);
    return fallback;
}

const json_t *
snag_model_metadata(const struct snag_model_cache *cache,
    const struct snag_provider_config *provider, const char *model)
{
    const json_t *entry =
        provider ? provider_entry(cache ? cache->providers : NULL, provider->name) : NULL;
    if (!entry || strcmp(snag_json_string(entry, "base_url"), provider->base_url)) return NULL;
    return snag_model_cache_find(
        cache, provider->name, snag_config_model_upstream(provider, model));
}

int
snag_model_parse_context(const char *text, struct snag_context_choice *choice,
    char *error, size_t error_size)
{
    if (!strcmp(text, "default")) {
        *choice = (struct snag_context_choice){SNAG_CONTEXT_MODE_DEFAULT, 0u};
    } else if (!strcmp(text, "max")) {
        *choice = (struct snag_context_choice){SNAG_CONTEXT_MODE_MAX, 0u};
    } else {
        uint64_t tokens = 0u;
        for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
            if (*p < '0' || *p > '9' ||
                tokens > (SNAG_CONFIG_TOKEN_LIMIT_MAX - (*p - '0')) / 10u)
                return snag_errorf(error, error_size,
                    "context accepts default, max, or a token count between 1 and 4000000000");
            tokens = tokens * 10u + (*p - '0');
        }
        if (!tokens)
            return snag_errorf(error, error_size,
                "context token count must be between 1 and 4000000000");
        *choice = (struct snag_context_choice){SNAG_CONTEXT_MODE_TOKENS, tokens};
    }
    return 0;
}

int
snag_model_context_suffix(char *selector, struct snag_context_choice *choice,
    char *error, size_t error_size)
{
    char quote = '\0';
    char *suffix = NULL;
    for (char *p = selector; *p; ++p) {
        if (quote) {
            if (*p == quote) quote = '\0';
        } else if (*p == '\'' || *p == '"') {
            quote = *p;
        } else if (*p == ':' && !suffix) {
            suffix = p;
        } else if (*p == '/') {
            suffix = NULL;
        }
    }
    if (quote || !suffix) return 0;
    if (snag_model_parse_context(suffix + 1u, choice, error, error_size) < 0) return -1;
    *suffix = '\0';
    return 1;
}

static bool
selector_is_index(const char *selector, size_t *index)
{
    size_t number = 0u;
    const unsigned char *p = (const unsigned char *)selector;

    if (!selector) return false;
    if (*p == '#') ++p;
    if (!*p) return false;
    for (; *p; ++p) {
        size_t digit;
        if (*p < '0' || *p > '9') return false;
        digit = (size_t)(*p - '0');
        if (number > (SIZE_MAX - digit) / 10u) return false;
        number = number * 10u + digit;
    }
    *index = number;
    return true;
}

int
snag_model_select_selector(const struct snag_model_cache *cache, const struct snag_config *config,
    const char *selector, const struct snag_provider_config *fallback_provider,
    const char *fallback_effort, struct snag_model_selection *selection, char *error,
    size_t error_size)
{
    char composed[SNAG_CONFIG_PROVIDER_NAME_MAX + SNAG_CONFIG_MODEL_MAX + SNAG_CONFIG_EFFORT_MAX +
                  7u];
    const char *provider = NULL, *model = NULL, *effort = NULL;
    size_t index = 0u;
    int rc, written;
    char copy[SNAG_CONFIG_PATH_MAX + 1u];
    struct snag_context_choice context = {0};
    if (!selector || !snag_strcpy(copy, sizeof(copy), selector))
        return snag_errorf(error, error_size, "model selector is too long");
    int context_set = snag_model_context_suffix(copy, &context, error, error_size);
    if (context_set < 0) return -1;

    /* Without a catalogue an index cannot be resolved, so keep name semantics rather than
     * silently sending bare digits upstream as a model name. */
    if (!cache || !selector_is_index(copy, &index))
        return snag_model_select(cache, config, selector, fallback_provider, fallback_effort,
            selection, error, error_size);
    rc = snag_model_entry(cache, config, index, fallback_effort, &provider, &model, &effort);
    if (rc > 0) {
        snag_errorf(error, error_size,
            "model index %zu is not in the catalogue; refresh it with the model listing", index);
        return -1;
    }
    if (rc < 0) return -1;
    written = strchr(model, '/')
                  ? snprintf(composed, sizeof(composed), "%s/\"%s\"/\"%s\"",
                        provider, model, effort)
                  : snprintf(composed, sizeof(composed), "%s/%s/\"%s\"", provider, model, effort);
    if (written < 0 || (size_t)written >= sizeof(composed)) return -1;
    rc = snag_model_select(
        cache, config, composed, fallback_provider, fallback_effort, selection, error, error_size);
    if (rc == 0) {
        selection->context_set = context_set != 0;
        selection->context = context;
    }
    return rc;
}

/* Quote-aware split of a model selector into at most three slash-separated
 * components. A component wrapped in matching single or double quotes keeps
 * embedded slashes (upstream IDs such as OpenRouter's vendor/model form) and
 * loses the quotes; any other use of a quote character is malformed.
 * parts[] points into copy. Returns the component count, -1 when a fourth
 * component starts, or -2 for malformed quoting. */
int
snag_model_split_selector(char *copy, char *parts[3])
{
    size_t count = 0u;
    char quote = '\0';

    parts[count++] = copy;
    for (char *p = copy; *p; ++p) {
        if (quote) {
            if (*p == quote) quote = '\0';
        } else if (*p == '\'' || *p == '"') {
            quote = *p;
        } else if (*p == '/') {
            if (count == 3u) return -1;
            *p = '\0';
            parts[count++] = p + 1u;
        }
    }
    if (quote) return -2;
    for (size_t i = 0u; i < count; ++i) {
        size_t len = strlen(parts[i]);
        if (!len) continue;
        if (parts[i][0] == '\'' || parts[i][0] == '"') {
            char q = parts[i][0];
            if (len < 2u || parts[i][len - 1u] != q) return -2;
            for (size_t j = 1u; j < len - 1u; ++j)
                if (parts[i][j] == q) return -2;
            memmove(parts[i], parts[i] + 1u, len - 2u);
            parts[i][len - 2u] = '\0';
        } else if (strchr(parts[i], '\'') || strchr(parts[i], '"')) {
            return -2;
        }
    }
    return (int)count;
}

int
snag_model_select(const struct snag_model_cache *cache, const struct snag_config *config,
    const char *selector, const struct snag_provider_config *fallback_provider,
    const char *fallback_effort, struct snag_model_selection *selection, char *error,
    size_t error_size)
{
    char copy[SNAG_CONFIG_MODEL_MAX + SNAG_CONFIG_PROVIDER_NAME_MAX + SNAG_CONFIG_EFFORT_MAX + 32u];
    char *parts[3], *model;
    const char *effort = NULL;
    size_t count;
    int split;
    const struct snag_provider_config *provider = fallback_provider;

    if (!selector || !snag_strcpy(copy, sizeof(copy), selector)) goto invalid;
    selection->context = (struct snag_context_choice){0};
    int context_set = snag_model_context_suffix(copy, &selection->context, error, error_size);
    if (context_set < 0) return -1;
    selection->context_set = context_set != 0;
    split = snag_model_split_selector(copy, parts);
    if (split == -2) {
        snag_errorf(error, error_size,
            "invalid model selector; wrap a whole component in matching '...' or \"...\" to keep "
            "its slashes");
        return -1;
    }
    if (split < 0) goto invalid;
    count = (size_t)split;
    for (size_t i = 0u; i < count; ++i)
        if (!parts[i][0]) goto invalid;
    model = parts[0];
    if (count == 1u) {
        /* A quoted vendor/model designator keeps its slash; a configured
         * leading name still selects the provider, as with two components. */
        char *slash = strchr(model, '/');
        if (slash) {
            *slash = '\0';
            provider = snag_config_provider(config, model);
            if (provider) {
                model = slash + 1u;
                if (!*model) goto invalid;
            } else {
                *slash = '/';
                provider = fallback_provider;
            }
        }
    } else if (count == 3u ||
               (count == 2u &&
                   (snag_config_provider(config, parts[0]) ||
                       (fallback_provider && !strcmp(fallback_provider->name, parts[0]))))) {
        provider = fallback_provider && !strcmp(fallback_provider->name, parts[0])
                       ? fallback_provider
                       : snag_config_provider(config, parts[0]);
        model = parts[1];
        if (count == 3u) effort = parts[2];
    } else if (count == 2u) {
        effort = parts[1];
    }
    if (!provider) {
        snag_errorf(error, error_size, "model selector names an unconfigured provider");
        return -1;
    }
    if (!effort) {
        const json_t *metadata = snag_model_metadata(cache, provider, model);
        const char *first = json_string_value(
            json_array_get(model_efforts(config, provider->name, model, metadata), 0u));
        if (!first) first = json_string_value(json_object_get(metadata, "default_effort"));
        effort = first ? first : fallback_effort;
    }
    if (!effort || !*effort || !snag_strcpy(selection->model, sizeof(selection->model), model) ||
        !snag_strcpy(selection->effort, sizeof(selection->effort), effort) ||
        !snag_utf8_valid((const unsigned char *)model, strlen(model), true) ||
        !snag_utf8_valid((const unsigned char *)effort, strlen(effort), true))
        goto invalid;
    selection->provider = provider;
    return 0;
invalid:
    snag_errorf(error, error_size,
        "invalid model selector; use [provider/]model[/effort] with nonempty, bounded components");
    return -1;
}

static int
visit_model(const struct snag_config *config, const json_t *metadata, const char *provider,
    const char *model, const char *fallback, size_t *index, snag_model_entry_fn visit, void *opaque)
{
    const json_t *efforts = model_efforts(config, provider, model, metadata);
    size_t variants = json_array_size(efforts);
    for (size_t i = 0; i < (variants ? variants : 1u); ++i) {
        const char *effort =
            variants ? json_string_value(json_array_get(efforts, i))
                     : snag_model_best_effort(config, provider, model, metadata, fallback);
        int rc = visit(opaque, ++*index, provider, model, effort, metadata);
        if (rc) return rc;
    }
    return 0;
}

int
snag_model_each(const struct snag_model_cache *cache, const struct snag_config *config,
    const char *fallback_effort, snag_model_entry_fn visit, void *opaque)
{
    size_t index = 0u;
    for (size_t i = 0; i < json_array_size(cache->providers); ++i) {
        const json_t *entry = json_array_get(cache->providers, i);
        const char *name = snag_json_string(entry, "name");
        const struct snag_provider_config *provider = snag_config_provider(config, name);
        const json_t *models = json_object_get(entry, "models");
        if (!provider) continue;
        for (size_t j = 0; j < json_array_size(models); ++j) {
            const json_t *metadata = json_array_get(models, j);
            const char *model = snag_json_string(metadata, "id");
            bool defined = false;
            for (size_t k = 0; k < provider->model_count; ++k)
                if (!strcmp(provider->models[k].name, model)) defined = true;
            if (!defined) {
                int rc = visit_model(
                    config, metadata, name, model, fallback_effort, &index, visit, opaque);
                if (rc) return rc;
            }
        }
    }
    for (size_t i = 0; i < config->provider_count; ++i) {
        const struct snag_provider_config *provider = &config->providers[i];
        for (size_t j = 0; j < provider->model_count; ++j) {
            const char *model = provider->models[j].name;
            int rc = visit_model(config, snag_model_metadata(cache, provider, model),
                provider->name, model, fallback_effort, &index, visit, opaque);
            if (rc) return rc;
        }
    }
    return 0;
}

struct model_selection {
    size_t index;
    const char **provider;
    const char **model;
    const char **effort;
};

static int
select_model(void *opaque, size_t index, const char *provider, const char *model,
    const char *effort, const json_t *metadata)
{
    struct model_selection *selection = opaque;
    (void)metadata;
    if (index != selection->index) return 0;
    *selection->provider = provider;
    *selection->model = model;
    *selection->effort = effort;
    return 1;
}

int
snag_model_entry(const struct snag_model_cache *cache, const struct snag_config *config,
    size_t index, const char *fallback_effort, const char **provider, const char **model,
    const char **effort)
{
    struct model_selection selection = {index, provider, model, effort};
    int rc = snag_model_each(cache, config, fallback_effort, select_model, &selection);
    return rc > 0 ? 0 : rc < 0 ? -1 : 1;
}

static void
minimum_budget(uint64_t value, uint64_t *budget, bool *known)
{
    if (!*known || value < *budget) {
        *budget = value;
        *known = true;
    }
}

uint64_t
snag_model_compact_threshold(
    const struct snag_provider_config *provider, const struct snag_model_capacity *capacity)
{
    uint64_t threshold;

    if (provider->auto_compact_input_tokens != SNAG_CONFIG_COMPACT_AUTO)
        return provider->auto_compact_input_tokens;
    if (!capacity->hard_input_known) return 120000u;
    /* Floor 90% without overflowing; only explicit zero disables policy. */
    threshold =
        capacity->hard_input_tokens / 10u * 9u + capacity->hard_input_tokens % 10u * 9u / 10u;
    return threshold ? threshold : 1u;
}

const char *
snag_capacity_source_name(enum snag_capacity_source source)
{
    switch (source) {
    case SNAG_CAPACITY_UNKNOWN:
        return "unknown";
    case SNAG_CAPACITY_CATALOG:
        return "advertised";
    case SNAG_CAPACITY_CONFIG:
        return "configured";
    case SNAG_CAPACITY_OBSERVED:
        return "observed";
    case SNAG_CAPACITY_STALE_CATALOG:
        return "stale-catalog-ignored";
    }
    return "unknown";
}

int
snag_model_capacity_resolve(const struct snag_model_cache *cache, const struct snag_config *config,
    const struct snag_provider_config *provider, const char *model, const char *protocol,
    const struct snag_context_choice *choice, struct snag_model_capacity *capacity, char *error,
    size_t error_size)
{
    struct snag_model_limit_config configured;
    const struct snag_model_limit_config *sources[3];
    bool override;
    const json_t *cached_provider;
    const json_t *cached_model = NULL;
    const json_t *limits = NULL;
    bool catalog_used = false;
    uint64_t selected_context;

    if (!config || !provider || !model || !*model || !protocol || !capacity ||
        (!snag_string_in(protocol, "codex openai"))) {
        return snag_fail(error, error_size, EINVAL, "invalid model capacity selection");
    }
    memset(capacity, 0, sizeof(*capacity));
    cached_provider = provider_entry(cache ? cache->providers : NULL, provider->name);
    if (cached_provider) {
        capacity->source_bound =
            strcmp(snag_json_string(cached_provider, "base_url"), provider->base_url) == 0 &&
            strcmp(snag_json_string(cached_provider, "protocol"), protocol) == 0;
        if (capacity->source_bound) {
            cached_model = snag_model_cache_find(
                cache, provider->name, snag_config_model_upstream(provider, model));
            if (cached_model) limits = json_object_get(cached_model, "limits");
        } else {
            capacity->source = SNAG_CAPACITY_STALE_CATALOG;
            capacity->cache_source_mismatch = true;
        }
    }
    override = snag_config_resolve_limits(config, provider->name, model, &configured, sources);
    if (limits) {
        if (!read_limits(limits, capacity)) {
            return snag_fail(error, error_size, EINVAL, "invalid cached capacity limits");
        }
        catalog_used = capacity->context_window_tokens || capacity->max_context_window_tokens ||
                       capacity->input_context_window_tokens || capacity->max_input_tokens ||
                       capacity->max_output_tokens || capacity->auto_compact_input_tokens ||
                       capacity->effective_context_window_percent;
    }
    if (configured.context_window_tokens)
        capacity->context_window_tokens = configured.context_window_tokens;
    if (configured.max_input_tokens) capacity->max_input_tokens = configured.max_input_tokens;
    if (configured.max_output_tokens) capacity->max_output_tokens = configured.max_output_tokens;
    if (override) capacity->source = SNAG_CAPACITY_CONFIG;
    /* The provider's normal working window is the default budget. An advertised
     * maximum is permission to select more, not a default choice: relocating a
     * request above the normal window can move it into a provider's higher
     * price tier. A configured model-limit context still wins; the maximum
     * remains the fallback budget only when the source publishes no normal
     * window. */
    selected_context = capacity->context_window_tokens ? capacity->context_window_tokens
                                                       : capacity->max_context_window_tokens;
    if (choice && choice->mode == SNAG_CONTEXT_MODE_MAX) {
        if (!capacity->max_context_window_tokens)
            return snag_fail(error, error_size, ENOTSUP,
                "%s/%s publishes no maximum context; use /context default or a token count",
                provider->name, model);
        selected_context = capacity->max_context_window_tokens;
        capacity->source = SNAG_CAPACITY_CATALOG;
    } else if (choice && choice->mode == SNAG_CONTEXT_MODE_TOKENS) {
        if (!snag_context_choice_valid(choice->mode, choice->tokens))
            return snag_fail(error, error_size, EINVAL,
                "context %llu is outside the supported range", (unsigned long long)choice->tokens);
        if (capacity->max_context_window_tokens &&
            choice->tokens > capacity->max_context_window_tokens)
            return snag_fail(error, error_size, EINVAL,
                "context %llu exceeds the advertised maximum %llu; use /context max or a smaller "
                "count",
                (unsigned long long)choice->tokens,
                (unsigned long long)capacity->max_context_window_tokens);
        selected_context = choice->tokens;
        capacity->source = SNAG_CAPACITY_CONFIG;
    }
    capacity->selected_context_window_tokens = selected_context;
    if (selected_context && capacity->max_output_tokens >= selected_context) {
        return snag_fail(error, error_size, EINVAL,
            "output reservation %llu (rule %s) leaves no input in context %llu (rule %s) for %s/%s",
            (unsigned long long)capacity->max_output_tokens,
            sources[2] ? (sources[2]->model[0] ? sources[2]->model : "provider-wide") : "catalog",
            (unsigned long long)selected_context,
            sources[0] ? (sources[0]->model[0] ? sources[0]->model : "provider-wide") : "catalog",
            provider->name, model);
    }
    if (!override && catalog_used && !(choice && choice->mode == SNAG_CONTEXT_MODE_TOKENS))
        capacity->source = SNAG_CAPACITY_CATALOG;
    if (capacity->max_input_tokens)
        minimum_budget(
            capacity->max_input_tokens, &capacity->hard_input_tokens, &capacity->hard_input_known);
    if (capacity->input_context_window_tokens)
        minimum_budget(capacity->input_context_window_tokens, &capacity->hard_input_tokens,
            &capacity->hard_input_known);
    if (selected_context) {
        uint64_t context_budget = selected_context;

        if (capacity->max_output_tokens) context_budget -= capacity->max_output_tokens;
        minimum_budget(context_budget, &capacity->hard_input_tokens, &capacity->hard_input_known);
        if (!capacity->effective_context_window_percent) {
            if (strcmp(protocol, "codex") == 0) {
                capacity->effective_context_window_percent = 95u;
                capacity->effective_context_window_derived = true;
            } else if (!capacity->max_output_tokens) {
                capacity->effective_context_window_percent = 90u;
                capacity->effective_context_window_derived = true;
            }
        }
        if (capacity->effective_context_window_percent) {
            uint64_t effective_budget =
                selected_context * capacity->effective_context_window_percent / 100u;

            minimum_budget(
                effective_budget, &capacity->hard_input_tokens, &capacity->hard_input_known);
        }
    }
    if (cached_model) {
        const char *state = snag_json_string(cached_model, "count_capability");
        uint64_t observed_hard;
        if (strcmp(state, "supported") == 0)
            capacity->count_capability = SNAG_COUNT_SUPPORTED;
        else if (strcmp(state, "unsupported") == 0)
            capacity->count_capability = SNAG_COUNT_UNSUPPORTED;
        else
            capacity->count_capability = SNAG_COUNT_UNKNOWN;
        observed_hard = (uint64_t)json_integer_value(
            json_object_get(cached_model, "observed_hard_input_tokens"));
        if (observed_hard &&
            (!capacity->hard_input_known || observed_hard < capacity->hard_input_tokens)) {
            capacity->hard_input_tokens = observed_hard;
            capacity->hard_input_known = true;
            capacity->source = SNAG_CAPACITY_OBSERVED;
        }
    }
    return 0;
}
