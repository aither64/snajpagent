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

/* Takes ownership even on failure. */
static int
append_secret(struct snag_secret_set *set, char *value)
{
    if (!value) return -1;
    for (size_t i = 0; i < set->wire.count; ++i)
        if (strcmp(value, set->values[i]) == 0) {
            snag_secret_bytes_free(value);
            return 0;
        }
    if (set->wire.count == set->capacity) {
        size_t capacity = set->capacity ? set->capacity * 2u : 16u;
        const char **grown;
        if (capacity < set->capacity) {
            snag_secret_bytes_free(value);
            return -1;
        }
        grown = realloc(set->values, capacity * sizeof(*grown));
        if (!grown) {
            snag_secret_bytes_free(value);
            return -1;
        }
        set->values = grown;
        set->capacity = capacity;
        set->wire.values = set->values;
    }
    set->values[set->wire.count++] = value;
    return 0;
}

int
snag_secret_set_build(struct snag_secret_set *set, const struct snag_config *config,
    const struct snag_credential *credential, char *error, size_t error_size)
{
    set->wire.values = set->values;
    if (credential && credential->len &&
        append_secret(set, snag_strdup_checked(credential->value, SNAG_WIRE_SECRET_MAX)) < 0)
        goto failed;
    if (!config) return 0;
    for (size_t i = 0; i < config->provider_count; ++i) {
        const struct snag_secret_source *source = &config->providers[i].api_key;
        char *value = NULL;
        if (source->kind == SNAG_SECRET_NONE) continue;
        if (snag_secret_source_resolve(source, &value, NULL, 0u) < 0) {
            /* The request can proceed; a complete protection proof cannot. */
            set->unresolved_sources = true;
            continue;
        }
        if (append_secret(set, value) < 0) goto failed;
    }
    for (size_t i = 0u; i < json_array_size(config->mcp_credentials); ++i) {
        const char *value = json_string_value(json_array_get(config->mcp_credentials, i));
        if (append_secret(set, snag_strdup_checked(value, SNAG_WIRE_SECRET_MAX)) < 0) goto failed;
    }
    for (size_t i = 0; i < config->secret_count; ++i) {
        char *value = NULL;
        if (snag_secret_source_resolve(&config->secrets[i], &value, error, error_size) < 0)
            return -1;
        if (append_secret(set, value) < 0) goto failed;
    }
    set->checked_config = true;
    return 0;
failed:
    return snag_errorf(error, error_size, "cannot retain secret protection snapshot");
}

int
snag_secret_set_merge(struct snag_secret_set *set, const struct snag_secret_set *source,
    char *error, size_t error_size)
{
    set->unresolved_sources |= source->unresolved_sources;
    for (size_t i = 0; i < source->wire.count; ++i) {
        if (append_secret(set, snag_strdup_checked(source->values[i], SNAG_WIRE_SECRET_MAX)) < 0)
            return snag_errorf(error, error_size, "cannot retain transport secret protection");
    }
    return 0;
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
