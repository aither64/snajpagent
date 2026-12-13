/* SPDX-License-Identifier: GPL-2.0-only */
#include "secret.h"
#include "base.h"
#include "json.h"

#include <stdlib.h>
#include <string.h>

void
snag_secret_set_free(struct snag_secret_set *set)
{
    for (size_t i = 0; i < set->wire.count; ++i) snag_secret_bytes_free((char *)set->values[i]);
    free(set->values);
    memset(set, 0, sizeof(*set));
}

int
snag_secret_set_limit(struct snag_secret_set *set, size_t limit)
{
    if (limit && set->retained_bytes > limit) return -1;
    set->retained_limit = limit;
    return 0;
}

static bool
deadline_reached(uint64_t deadline)
{
    return deadline != UINT64_MAX && snag_monotonic_ms() >= deadline;
}

static int
find_secret(const struct snag_secret_set *set, const char *value, uint64_t deadline, bool *found)
{
    *found = false;
    for (size_t i = 0; i < set->wire.count; ++i) {
        if (deadline_reached(deadline)) return -1;
        if (strcmp(value, set->values[i]) == 0) {
            *found = true;
            return 0;
        }
    }
    return deadline_reached(deadline) ? -1 : 0;
}

static int
prepare_append(struct snag_secret_set *set, size_t bytes)
{
    size_t retained = set->retained_bytes;
    size_t capacity = set->capacity;

    if (!bytes || bytes - 1u > SNAG_WIRE_SECRET_MAX) return -1;
    if (set->wire.count == set->capacity) {
        capacity = set->capacity ? set->capacity * 2u : 16u;
        size_t old_pointers = set->capacity * sizeof(*set->values);
        size_t new_pointers = capacity * sizeof(*set->values);
        if (capacity < set->capacity || new_pointers < old_pointers ||
            set->retained_bytes < old_pointers ||
            new_pointers > SIZE_MAX - (set->retained_bytes - old_pointers) ||
            (set->retained_limit &&
                (new_pointers > set->retained_limit ||
                    set->retained_bytes - old_pointers >
                        set->retained_limit - new_pointers)))
            return -1;
        retained = set->retained_bytes - old_pointers + new_pointers;
    }
    if (bytes > SIZE_MAX - retained ||
        (set->retained_limit &&
            (bytes > set->retained_limit || retained > set->retained_limit - bytes)))
        return -1;
    if (capacity != set->capacity) {
        const char **grown = realloc(set->values, capacity * sizeof(*grown));
        if (!grown) return -1;
        set->values = grown;
        set->capacity = capacity;
        set->retained_bytes = retained;
        set->wire.values = set->values;
    }
    return 0;
}

/* Takes ownership even on failure. */
static int
append_secret(struct snag_secret_set *set, char *value, uint64_t deadline)
{
    bool found;

    if (!value) return -1;
    size_t bytes = strlen(value) + 1u;
    if (find_secret(set, value, deadline, &found) < 0) {
        snag_secret_bytes_free(value);
        return -1;
    }
    if (found) {
        snag_secret_bytes_free(value);
        return 0;
    }
    if (deadline_reached(deadline)) {
        snag_secret_bytes_free(value);
        return -1;
    }
    if (prepare_append(set, bytes) < 0) {
        snag_secret_bytes_free(value);
        return -1;
    }
    set->values[set->wire.count++] = value;
    set->retained_bytes += bytes;
    return 0;
}

static int
copy_secret(struct snag_secret_set *set, const char *value, uint64_t deadline)
{
    bool found;

    if (!value || find_secret(set, value, deadline, &found) < 0) return -1;
    if (found) return 0;
    if (deadline_reached(deadline)) return -1;
    size_t bytes = strlen(value) + 1u;
    if (prepare_append(set, bytes) < 0) return -1;
    char *copy = snag_strdup_checked(value, SNAG_WIRE_SECRET_MAX);
    if (!copy) return -1;
    set->values[set->wire.count++] = copy;
    set->retained_bytes += bytes;
    return 0;
}

int
snag_secret_set_retain_literals(struct snag_secret_set *set, const json_t *literals,
    uint64_t deadline)
{
    size_t i;
    json_t *item;
    json_array_foreach((json_t *)literals, i, item)
        if (copy_secret(set, json_string_value(item), deadline) < 0) return -1;
    return 0;
}

int
snag_secret_set_build(struct snag_secret_set *set, const struct snag_config *config,
    const struct snag_credential *credential, char *error, size_t error_size)
{
    return snag_secret_set_build_until(
        set, config, credential, UINT64_MAX, error, error_size);
}

static int
build_until(struct snag_secret_set *set, const struct snag_config *config,
    const struct snag_credential *credential, uint64_t deadline, bool retained_only, char *error,
    size_t error_size)
{
    set->wire.values = set->values;
    if (deadline_reached(deadline)) goto failed;
    if (credential && credential->len && copy_secret(set, credential->value, deadline) < 0)
        goto failed;
    if (!config) {
        if (deadline_reached(deadline)) goto failed;
        return 0;
    }
    for (size_t i = 0; i < config->provider_count; ++i) {
        const struct snag_secret_source *source = &config->providers[i].api_key;
        char *value = NULL;
        if (deadline_reached(deadline)) goto failed;
        if (source->kind == SNAG_SECRET_NONE) continue;
        if (retained_only) {
            if (!source->retained || !source->snapshot) {
                set->unresolved_sources = true;
                continue;
            }
            if (copy_secret(set, source->snapshot, deadline) < 0) goto failed;
            continue;
        }
        if (snag_secret_source_resolve(source, &value, NULL, 0u) < 0) {
            /* The request can proceed; a complete protection proof cannot. */
            set->unresolved_sources = true;
            continue;
        }
        if (deadline_reached(deadline)) {
            snag_secret_bytes_free(value);
            goto failed;
        }
        if (append_secret(set, value, deadline) < 0) goto failed;
    }
    for (size_t i = 0u; i < json_array_size(config->mcp_credentials); ++i) {
        const char *value = json_string_value(json_array_get(config->mcp_credentials, i));
        if (deadline_reached(deadline) || copy_secret(set, value, deadline) < 0) goto failed;
    }
    for (size_t i = 0; i < config->secret_count; ++i) {
        const struct snag_secret_source *source = &config->secrets[i];
        char *value = NULL;
        if (deadline_reached(deadline)) goto failed;
        if (retained_only) {
            if (!source->retained || !source->snapshot) {
                set->unresolved_sources = true;
                continue;
            }
            if (copy_secret(set, source->snapshot, deadline) < 0) goto failed;
            continue;
        }
        if (snag_secret_source_resolve(source, &value, error, error_size) < 0)
            return -1;
        if (deadline_reached(deadline)) {
            snag_secret_bytes_free(value);
            goto failed;
        }
        if (append_secret(set, value, deadline) < 0) goto failed;
    }
    if (deadline_reached(deadline)) goto failed;
    set->checked_config = true;
    return 0;
failed:
    return snag_errorf(error, error_size, "cannot retain secret protection snapshot");
}

int
snag_secret_set_build_until(struct snag_secret_set *set, const struct snag_config *config,
    const struct snag_credential *credential, uint64_t deadline, char *error, size_t error_size)
{
    return build_until(set, config, credential, deadline, false, error, error_size);
}

int
snag_secret_set_build_retained_until(struct snag_secret_set *set,
    const struct snag_config *config, const struct snag_credential *credential, uint64_t deadline,
    char *error, size_t error_size)
{
    return build_until(set, config, credential, deadline, true, error, error_size);
}

int
snag_secret_set_merge(struct snag_secret_set *set, const struct snag_secret_set *source,
    char *error, size_t error_size)
{
    return snag_secret_set_merge_until(set, source, UINT64_MAX, error, error_size);
}

int
snag_secret_set_merge_until(struct snag_secret_set *set,
    const struct snag_secret_set *source, uint64_t deadline, char *error, size_t error_size)
{
    if (deadline_reached(deadline)) goto failed;
    set->unresolved_sources |= source->unresolved_sources;
    for (size_t i = 0; i < source->wire.count; ++i) {
        if (deadline_reached(deadline) ||
            copy_secret(set, source->values[i], deadline) < 0)
            goto failed;
    }
    if (deadline_reached(deadline)) goto failed;
    return 0;
failed:
    return snag_errorf(error, error_size, "cannot retain transport secret protection");
}

static int
redact_text(const struct snag_secret_set *set, json_t *result, const char *key, char *error,
    size_t error_size)
{
    json_t *text = json_object_get(result, key);
    json_t *wrapper = NULL, *redacted = NULL;
    int rc = -1;

    if (!json_is_string(text)) return 0;
    struct snag_buf encoded = {.max = SNAG_WIRE_BODY_MAX};
    struct snag_buf clean = {.max = SNAG_WIRE_BODY_MAX};
    wrapper = json_object();
    if (wrapper && json_object_set_new(wrapper, "text", json_incref(text)) == 0 &&
        snag_json_canonical(wrapper, &encoded) == 0 &&
        snag_wire_json_redact(encoded.data, encoded.len, &set->wire, &clean, error, error_size) ==
            0)
        redacted = json_loadb((const char *)clean.data, clean.len, JSON_REJECT_DUPLICATES, NULL);
    if (redacted && json_is_string(json_object_get(redacted, "text")))
        rc = json_object_set_new(result, key, json_incref(json_object_get(redacted, "text")));
    if (rc < 0) snag_errorf(error, error_size, "cannot redact native tool result safely");
    json_decref(wrapper);
    json_decref(redacted);
    snag_secret_clear(encoded.data, encoded.len);
    snag_buf_free(&encoded);
    snag_buf_free(&clean);
    return rc;
}

int
snag_secret_result(
    const struct snag_secret_set *set, json_t *result, char *error, size_t error_size)
{
    if (redact_text(set, result, "model_text", error, error_size) < 0) return -1;
    json_t *content = json_object_get(result, "content");
    for (size_t i = 0; i < json_array_size(content); ++i) {
        json_t *part = json_array_get(content, i);
        const char *type = snag_json_string(part, "type");
        if (type && !strcmp(type, "input_text") &&
            redact_text(set, part, "text", error, error_size) < 0)
            return -1;
    }
    return 0;
}
