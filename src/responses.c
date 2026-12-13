/* SPDX-License-Identifier: GPL-2.0-only */
#include "responses.h"
#include "config.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum refusal_family {
    REFUSAL_FAMILY_CYBER,
    REFUSAL_FAMILY_MISALIGNMENT,
    REFUSAL_FAMILY_CONTENT_FILTER,
    REFUSAL_FAMILY_CONTENT_POLICY,
    REFUSAL_FAMILY_SAFETY,
    REFUSAL_FAMILY_MODERATION,
    REFUSAL_FAMILY_POLICY,
};

struct refusal_alias {
    const char *name;
    enum refusal_family family;
    bool fallback;
};

/* Deliberately file-scope even where used once. Keep these tables here;
 * inlining or removing them requires explicit operator authorization.
 * Named aliases permit configured single-call fallback. Other policy-family
 * names stay terminal; cyber_policy clarification runs before fallback. */
static const struct refusal_alias refusal_aliases[] = {
    {"cyber_policy", REFUSAL_FAMILY_CYBER, true},
    {"content_filter", REFUSAL_FAMILY_CONTENT_FILTER, true},
    {"content_policy_violation", REFUSAL_FAMILY_CONTENT_POLICY, true},
    {"misalignment_policy_violation", REFUSAL_FAMILY_MISALIGNMENT, true},
    {"policy_violation", REFUSAL_FAMILY_POLICY, true},
    {"safety_violation", REFUSAL_FAMILY_SAFETY, true},
    {"moderation_blocked", REFUSAL_FAMILY_MODERATION, true},
    {"prohibited_content", REFUSAL_FAMILY_CONTENT_POLICY, true},
    {"unsafe_content", REFUSAL_FAMILY_CONTENT_POLICY, true},
    {"responsible_ai_policy", REFUSAL_FAMILY_POLICY, true},
    {"safety_filter", REFUSAL_FAMILY_SAFETY, true},
    {"blocked_by_policy", REFUSAL_FAMILY_POLICY, true},
};

static const char *const refusal_descriptions[] = {
    [REFUSAL_FAMILY_CYBER] = "The provider's cyber-safety policy blocked this request.",
    [REFUSAL_FAMILY_MISALIGNMENT] =
        "The provider's safety system flagged this request as potentially misaligned.",
    [REFUSAL_FAMILY_CONTENT_FILTER] = "The provider's content filter blocked this request.",
    [REFUSAL_FAMILY_CONTENT_POLICY] = "The provider's content policy blocked this request.",
    [REFUSAL_FAMILY_SAFETY] = "The provider's safety policy blocked this request.",
    [REFUSAL_FAMILY_MODERATION] = "The provider's moderation system blocked this request.",
    [REFUSAL_FAMILY_POLICY] = "The provider's policy blocked this request.",
};

struct refusal_family_fragment {
    const char *fragment;
    enum refusal_family family;
};

/* Family fragments catch provider-specific names not in the alias table. */
static const struct refusal_family_fragment refusal_family_fragments[] = {
    {"safety", REFUSAL_FAMILY_SAFETY},
    {"moderation", REFUSAL_FAMILY_MODERATION},
    {"content_filter", REFUSAL_FAMILY_CONTENT_FILTER},
    {"prohibited_content", REFUSAL_FAMILY_CONTENT_POLICY},
    {"unsafe_content", REFUSAL_FAMILY_CONTENT_POLICY},
    {"policy", REFUSAL_FAMILY_POLICY},
    {"refusal", REFUSAL_FAMILY_POLICY},
};

/* Deliberately file-scope even where used once. Keep these tables here;
 * inlining or removing them requires explicit operator authorization. */
static const char *const failure_limit_keys[] = {
    "context_limit", "context_length", "max_context_length", "max_context_tokens", "n_ctx"};
static const char *const failure_requested_keys[] = {
    "input_tokens", "requested_tokens", "requested_input_tokens", "n_prompt_tokens"};
static const char *const failure_object_keys[] = {"code", "reason", "type"};

static bool
explicit_availability(const json_t *root, const json_t *response, const json_t *error)
{
    static const char availability[] = "server_error internal_server_error bad_gateway "
        "service_unavailable service_unavailable_error server_is_overloaded gateway_timeout";
    const json_t *fields[] = {
        json_object_get(error, "code"), json_object_get(error, "reason"),
        json_object_get(error, "type"), json_object_get(error, "error_type"),
        json_object_get(json_object_get(error, "metadata"), "error_type"),
        json_object_get(root, "error_type"), json_object_get(response, "error_type")
    };
    bool advertised = false;
    for (size_t i = 0u; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (!fields[i] || json_is_null(fields[i])) continue;
        const char *value = snag_json_bounded_string(fields[i], 63u);
        if (!value || !snag_string_in(value, availability)) return false;
        advertised = true;
    }
    return advertised;
}

static bool
is_refusal_alias(const char *value)
{
    if (!value || !*value) return false;
    for (size_t i = 0; i < sizeof(refusal_aliases) / sizeof(refusal_aliases[0]); ++i)
        if (!strcmp(value, refusal_aliases[i].name)) return true;
    return false;
}

static bool
is_refusal_name(const char *value)
{
    if (is_refusal_alias(value)) return true;
    if (!value || !*value) return false;
    /* Treat new provider-specific refusal families as terminal too. */
    for (size_t i = 0; i < sizeof(refusal_family_fragments) / sizeof(refusal_family_fragments[0]);
         ++i)
        if (strstr(value, refusal_family_fragments[i].fragment)) return true;
    return false;
}

static const char *
refusal_description(const char *code, const char *type)
{
    const char *values[] = {code, type};

    for (size_t v = 0; v < sizeof(values) / sizeof(values[0]); ++v) {
        if (!values[v] || !*values[v]) continue;
        if (is_refusal_alias(values[v])) {
            for (size_t i = 0; i < sizeof(refusal_aliases) / sizeof(refusal_aliases[0]); ++i)
                if (!strcmp(values[v], refusal_aliases[i].name))
                    return refusal_descriptions[refusal_aliases[i].family];
        }
        if (is_refusal_name(values[v])) {
            for (size_t i = 0;
                 i < sizeof(refusal_family_fragments) / sizeof(refusal_family_fragments[0]); ++i)
                if (strstr(values[v], refusal_family_fragments[i].fragment))
                    return refusal_descriptions[refusal_family_fragments[i].family];
        }
    }
    return "The provider refused this request under its policy.";
}

static int
stream_fail(struct snag_responses_stream *stream, int code, const char *fmt, ...)
{
    va_list ap;

    stream->failed = true;
    if (stream->preview_stage != SNAG_PREVIEW_OFF) stream->preview_stage = SNAG_PREVIEW_STOPPED;
    va_start(ap, fmt);
    int wrote = vsnprintf(stream->error, sizeof(stream->error), fmt, ap);
    va_end(ap);
    if (wrote < 0 || (size_t)wrote >= sizeof(stream->error))
        (void)snag_strcpy(stream->error, sizeof(stream->error), "provider diagnostic omitted");
    errno = code;
    return -1;
}

static void
record_diagnostic(struct snag_responses_stream *stream, const struct snag_sse_record *record,
    const json_t *root, const char *json_class)
{
    char digest[SNAG_SHA256_HEX_LEN + 1u];

    snag_sha256_hex(record->data, record->data_len, digest);
    /* Numeric shape and a digest stay useful without clipping provider-controlled names. */
    (void)snprintf(stream->diagnostic, sizeof(stream->diagnostic),
        "Responses record diagnostic: event_bytes=%zu bytes=%zu sha256=%.16s json=%s keys=%zu",
        record->event_len, record->data_len, digest, json_class,
        root && json_is_object(root) ? json_object_size(root) : 0u);
}

struct snag_provider_failure_classification
snag_provider_failure_classify(const struct snag_provider_failure *failure)
{
    struct snag_provider_failure_classification result = {0};

    if (!failure) return result;
    result.policy = is_refusal_name(failure->code) || is_refusal_name(failure->type);
    if (result.policy) {
        for (size_t i = 0; i < sizeof(refusal_aliases) / sizeof(refusal_aliases[0]); ++i) {
            if (strcmp(failure->code, refusal_aliases[i].name) &&
                strcmp(failure->type, refusal_aliases[i].name))
                continue;
            if (refusal_aliases[i].family == REFUSAL_FAMILY_CYBER)
                result.cyber_policy = true;
            result.fallback |= refusal_aliases[i].fallback;
        }
        result.refusal = refusal_description(failure->code, failure->type);
    } else {
        static const char limits[] = "usage_limit_reached insufficient_quota "
            "credit_balance_exhausted organization_spend_limit_exceeded "
            "project_spend_limit_exceeded organization_usage_limit_exceeded";
        result.capacity = !strcmp(failure->code, "context_length_exceeded");
        result.usage_limit = snag_string_in(failure->code, limits) ||
                             snag_string_in(failure->type, limits);
        result.fallback = !result.capacity && !result.usage_limit;
    }
    return result;
}

int
snag_provider_failure_from_json(const json_t *root, struct snag_provider_failure *failure)
{
    json_t *object;
    json_t *response;
    const char *code;
    const char *message;
    const char *typed;

    if (!failure) return -1;
    memset(failure, 0, sizeof(*failure));
    if (!json_is_object(root)) return 0;
    object = json_object_get(root, "error");
    response = json_object_get(root, "response");
    if (json_is_object(response)) {
        json_t *nested = json_object_get(response, "error");
        if (json_is_object(nested))
            object = nested;
        else if (!json_is_object(object)) {
            nested = json_object_get(response, "incomplete_details");
            if (json_is_object(nested)) object = nested;
        }
    }
    typed = snag_json_string(json_is_object(response) ? response : root, "error_type");
    if (!json_is_object(object) && typed)
        object = json_is_object(response) ? response : (json_t *)root;
    if (!json_is_object(object) &&
        (json_object_get(root, "code") || json_object_get(root, "reason") ||
            json_object_get(root, "type")))
        object = (json_t *)root;
    if (!json_is_object(object)) return object && !json_is_null(object) ? -1 : 0;
    failure->explicit_availability = explicit_availability(root, response, object);
    const char *metadata_type = snag_json_string(json_object_get(object, "metadata"), "error_type");
    if (!typed || (!is_refusal_name(typed) && metadata_type && is_refusal_name(metadata_type)))
        typed = metadata_type;
    {
        for (size_t i = 0; i < sizeof(failure_object_keys) / sizeof(failure_object_keys[0]); ++i) {
            json_t *value = json_object_get(object, failure_object_keys[i]);
            if (i == 0u && json_is_integer(value) && json_integer_value(value) >= 100 &&
                json_integer_value(value) <= 599)
                continue; /* HTTP-shaped code, not a semantic error name. */
            if (value && !json_is_null(value) &&
                (!json_is_string(value) || json_string_length(value) >= 64u ||
                    !snag_utf8_valid((const unsigned char *)json_string_value(value),
                        json_string_length(value), true)))
                return -1;
        }
    }
    code = snag_json_string(object, "code");
    if (!code) code = snag_json_string(object, "reason");
    message = snag_json_string(object, "message");
    if (code) memcpy(failure->code, code, strlen(code) + 1u);
    /* Recognized top-level error categories survive; SSE event names do not. */
    const char *category = snag_json_string(object, "type");
    if (category &&
        (object != root || is_refusal_name(category) ||
            snag_string_in(category, "exceed_context_size_error invalid_request_error"))) {
        snprintf(failure->type, sizeof(failure->type), "%s", category);
    }
    if (typed && is_refusal_name(typed)) {
        snprintf(failure->type, sizeof(failure->type), "%s", typed);
    }
    if (snag_text_valid(message, 0u, sizeof(failure->message) - 1u))
        memcpy(failure->message, message, strlen(message) + 1u);
    for (size_t i = 0; i < sizeof(failure_limit_keys) / sizeof(failure_limit_keys[0]); ++i)
        if (snag_json_merge_limit(object, failure_limit_keys[i], SNAG_CONFIG_TOKEN_LIMIT_MAX,
                &failure->context_limit_tokens) < 0)
            return -1;
    for (size_t i = 0; i < sizeof(failure_requested_keys) / sizeof(failure_requested_keys[0]); ++i)
        if (snag_json_merge_limit(object, failure_requested_keys[i], SNAG_CONFIG_TOKEN_LIMIT_MAX,
                &failure->requested_input_tokens) < 0)
            return -1;
    /* Capacity aliases must not erase an explicit policy rejection. */
    bool policy = snag_provider_failure_classify(failure).policy;
    if (!policy && ((typed && !strcmp(typed, "context_length_exceeded")) ||
                       !strcmp(failure->type, "exceed_context_size_error")))
        snprintf(failure->code, sizeof(failure->code), "context_length_exceeded");
    /* vLLM Responses has a specific validation error, not a context code.
     * Match the complete grammar and param; never classify arbitrary HTTP 400. */
    if (!policy && !strcmp(failure->type, "invalid_request_error") && message &&
        snag_json_string(object, "param") && !strcmp(snag_json_string(object, "param"), "input")) {
        unsigned long long prompt = 0u, limit = 0u;
        int end = 0;
        if (sscanf(message,
                "The engine prompt length %10llu exceeds the max_model_len %10llu. Please reduce "
                "prompt.%n",
                &prompt, &limit, &end) == 2 &&
            end > 0 && !message[end] && limit > 1u && prompt >= limit &&
            prompt <= SNAG_CONFIG_TOKEN_LIMIT_MAX) {
            snprintf(failure->code, sizeof(failure->code), "context_length_exceeded");
            failure->context_limit_tokens = limit - 1u;
            failure->requested_input_tokens = prompt;
        }
    }
    return 0;
}

static bool
text_equal(const struct snag_buf *buf, const char *text, size_t len)
{
    return buf->len == len && (!len || memcmp(buf->data, text, len) == 0);
}

static int
copy_once(struct snag_responses_stream *stream, char **target, const char *value, size_t max,
    const char *label)
{
    char *copy;

    if (!snag_text_valid(value, 1u, max)) return stream_fail(stream, EPROTO, "invalid %s", label);
    if (*target) {
        if (strcmp(*target, value) != 0)
            return stream_fail(stream, EPROTO, "conflicting %s", label);
        return 0;
    }
    copy = snag_strdup_checked(value, max);
    if (!copy) return stream_fail(stream, errno ? errno : ENOMEM, "cannot retain %s", label);
    *target = copy;
    return 0;
}

static int
json_index(struct snag_responses_stream *stream, const json_t *object, const char *key, size_t *out)
{
    json_t *value;
    json_int_t integer;

    if (!out) return stream_fail(stream, EINVAL, "missing index destination");
    *out = 0u;
    value = json_object_get(object, key);
    if (!json_is_integer(value) || (integer = json_integer_value(value)) < 0 ||
        (uintmax_t)integer > (uintmax_t)SIZE_MAX)
        return stream_fail(stream, EPROTO, "invalid %s", key);
    *out = (size_t)integer;
    return 0;
}

static bool
find_item_index(const struct snag_responses_stream *stream, const char *id, size_t *out)
{
    if (!id) return false;
    for (size_t i = 0; i < stream->item_count; ++i) {
        const struct snag_wire_item *item = &stream->items[i];
        if (item->id && strcmp(item->id, id) == 0) {
            *out = i;
            return true;
        }
    }
    return false;
}

/* Provider indexes are sparse identities, not allocation sizes or vector
 * positions. Providers omitting indexes use the same item-ID mapping. */
static int
event_output_index(
    struct snag_responses_stream *stream, const json_t *root, const char *item_id, size_t *out)
{
    size_t wire_index;
    size_t id_index;
    bool found_id = find_item_index(stream, item_id, &id_index);

    if (!json_object_get(root, "output_index")) {
        *out = found_id ? id_index : stream->item_count;
        return 0;
    }
    if (json_index(stream, root, "output_index", &wire_index) < 0) return -1;
    for (size_t i = 0u; i < stream->item_count; ++i) {
        struct snag_wire_item *item = &stream->items[i];
        if (!item->output_index_known || item->output_index != wire_index) continue;
        if ((found_id && id_index != i) || (item_id && item->id && strcmp(item_id, item->id))) {
            return stream_fail(stream, EPROTO, "response item identity or index conflict");
        }
        *out = i;
        return 0;
    }
    if (found_id) {
        struct snag_wire_item *item = &stream->items[id_index];
        if (item->output_index_known) {
            return stream_fail(stream, EPROTO, "response item changed output index");
        }
        item->output_index = wire_index;
        item->output_index_known = true;
        *out = id_index;
        return 0;
    }
    *out = stream->item_count;
    return 0;
}

static int
event_content_index(struct snag_responses_stream *stream, const json_t *root,
    const struct snag_wire_item *item, bool announced, size_t *out)
{
    if (json_object_get(root, "content_index"))
        return json_index(stream, root, "content_index", out);
    *out = announced ? item->part_count : 0u;
    return 0;
}

static int
account_bytes(struct snag_responses_stream *stream, size_t extra)
{
    if (extra > SNAG_MAX_RESPONSE_GRAPH - stream->aggregate_bytes)
        return stream_fail(stream, EOVERFLOW, "response observations exceed 8 MiB");
    stream->aggregate_bytes += extra;
    return 0;
}

static void
wire_item_free(struct snag_wire_item *item)
{
    json_decref(item->reasoning);
    json_decref(item->compaction);
    json_decref(item->hosted_action);
    json_decref(item->hosted_sources);
    free(item->id);
    free(item->phase);
    free(item->name);
    free(item->call_id);
    snag_buf_free(&item->arguments);
    while (item->parts) {
        struct snag_wire_part *part = item->parts;
        item->parts = part->next;
        snag_buf_free(&part->text);
        free(part);
    }
    memset(item, 0, sizeof(*item));
}

void
snag_responses_stream_init(
    struct snag_responses_stream *stream, snag_responses_emit_fn emit, void *opaque)
{
    memset(stream, 0, sizeof(*stream));
    stream->emit = emit;
    stream->opaque = opaque;
}

void
snag_responses_stream_set_hosted(
    struct snag_responses_stream *stream, snag_responses_hosted_fn hosted, void *opaque)
{
    stream->hosted = hosted;
    stream->hosted_opaque = opaque;
}

void
snag_responses_stream_free(struct snag_responses_stream *stream)
{
    for (size_t i = 0; i < stream->item_count; ++i) wire_item_free(&stream->items[i]);
    free(stream->items);
    free(stream->response_id);
    memset(stream, 0, sizeof(*stream));
}

const char *
snag_responses_stream_error(const struct snag_responses_stream *stream)
{
    return stream->error[0] ? stream->error : "Responses stream failed";
}

static struct snag_wire_item *
new_item(struct snag_responses_stream *stream, size_t output_index, enum snag_wire_item_kind kind,
    const char *id)
{
    struct snag_wire_item *item;

    if (output_index != stream->item_count) {
        (void)stream_fail(stream, EPROTO, "invalid response item slot");
        return NULL;
    }
    if (stream->item_count == stream->item_capacity) {
        size_t capacity = stream->item_capacity ? stream->item_capacity * 2u : 16u;
        struct snag_wire_item *grown;
        if (capacity < stream->item_capacity || capacity > SIZE_MAX / sizeof(*grown)) {
            (void)stream_fail(stream, EOVERFLOW, "response item capacity overflow");
            return NULL;
        }
        grown = realloc(stream->items, capacity * sizeof(*grown));
        if (!grown) {
            (void)stream_fail(stream, ENOMEM, "cannot grow response item storage");
            return NULL;
        }
        stream->items = grown;
        stream->item_capacity = capacity;
    }
    item = &stream->items[stream->item_count];
    memset(item, 0, sizeof(*item));
    item->terminal_order = SIZE_MAX;
    snag_buf_init(&item->arguments, SNAG_MAX_TOOL_ARGUMENTS);
    item->kind = kind;
    if (id && copy_once(stream, &item->id, id, SNAG_MAX_PROVIDER_ID, "provider item id") < 0) {
        wire_item_free(item);
        return NULL;
    }
    ++stream->item_count;
    return item;
}

static struct snag_wire_item *
find_item(struct snag_responses_stream *stream, size_t output_index, const char *id,
    enum snag_wire_item_kind kind)
{
    struct snag_wire_item *item;

    if (output_index >= stream->item_count || (item = &stream->items[output_index])->kind != kind ||
        !id || !item->id || strcmp(item->id, id) != 0) {
        (void)stream_fail(stream, EPROTO, "response item identity or order conflict");
        return NULL;
    }
    return item;
}

static struct snag_wire_part *
part_at(struct snag_responses_stream *stream, struct snag_wire_item *item, size_t content_index,
    enum snag_wire_part_kind kind, bool create)
{
    struct snag_wire_part **part = &item->parts;

    if (content_index > item->part_count) {
        (void)stream_fail(stream, EPROTO, "message content indexes are not contiguous");
        return NULL;
    }
    for (size_t i = 0; i < content_index; ++i) part = &(*part)->next;
    if (content_index == item->part_count) {
        struct snag_wire_part *created;
        if (!create) {
            (void)stream_fail(stream, EPROTO, "message content part was not announced");
            return NULL;
        }
        created = calloc(1u, sizeof(*created));
        if (!created) {
            (void)stream_fail(stream, ENOMEM, "cannot allocate message content part");
            return NULL;
        }
        created->kind = kind;
        created->text.max = SNAG_MAX_PUBLIC_ITEM;
        *part = created;
        ++item->part_count;
    } else if ((*part)->kind != kind) {
        (void)stream_fail(stream, EPROTO, "message content kind changed");
        return NULL;
    }
    return *part;
}

static enum snag_item_phase
phase_value(const char *phase)
{
    if (phase && strcmp(phase, "commentary") == 0) return SNAG_PHASE_COMMENTARY;
    if (phase && strcmp(phase, "final_answer") == 0) return SNAG_PHASE_FINAL_ANSWER;
    return SNAG_PHASE_NONE;
}

static enum snag_item_kind
public_kind(enum snag_wire_part_kind kind)
{
    return kind == SNAG_WIRE_PART_REFUSAL ? SNAG_ITEM_REFUSAL : SNAG_ITEM_ASSISTANT;
}

static int
emit_text(struct snag_responses_stream *stream, size_t output_index, struct snag_wire_item *item,
    enum snag_wire_part_kind kind, const char *text, size_t len)
{
    enum snag_item_phase phase = item->phase ? phase_value(item->phase) : SNAG_PHASE_COMMENTARY;

    if ((!len && text) || !stream->emit) return 0;
    if (phase == SNAG_PHASE_NONE)
        return stream_fail(stream, EPROTO, "assistant message has no qualified phase");
    if (kind == SNAG_WIRE_PART_REFUSAL) {
        if (item->phase && phase != SNAG_PHASE_FINAL_ANSWER)
            return stream_fail(stream, EPROTO, "refusal has no final-answer phase");
        phase = SNAG_PHASE_FINAL_ANSWER;
    }
    if (stream->emit(stream->opaque, output_index, public_kind(kind), phase, item->id, text, len) !=
        0)
        return stream_fail(stream, errno ? errno : EIO, "public output consumer failed");
    return 0;
}

static int
reconcile_part(struct snag_responses_stream *stream, size_t output_index,
    struct snag_wire_item *item, size_t content_index, enum snag_wire_part_kind kind,
    const char *text, bool delta, bool complete)
{
    struct snag_wire_part *part;
    size_t len;

    if (!text && !delta) return stream_fail(stream, EPROTO, "public snapshot has no text");
    len = text ? strlen(text) : 0u;
    if (!text || !snag_utf8_valid((const unsigned char *)text, len, true))
        return stream_fail(
            stream, EPROTO, delta ? "invalid public output delta" : "invalid public snapshot text");
    part = part_at(stream, item, content_index, kind, !delta);
    if (!part) return -1;
    if (delta && part->complete)
        return stream_fail(stream, EPROTO, "public delta follows completion");
    if (len > SNAG_MAX_PUBLIC_ITEM - (delta ? part->text.len : 0u)) {
        stream->output_correction = SNAG_OUTPUT_CORRECTION_OVERSIZED;
        return stream_fail(stream, EOVERFLOW, SNAG_OVERSIZED_OUTPUT_CORRECTION);
    }
    size_t offset = !delta && part->value_seen ? part->text.len : 0u;
    if (!delta && part->value_seen &&
        (part->complete ? !text_equal(&part->text, text, len)
                        : len < offset || (offset && memcmp(part->text.data, text, offset))))
        return stream_fail(stream, EPROTO, "public delta and snapshot disagree");
    if (account_bytes(stream, len - offset) < 0 ||
        snag_buf_append(&part->text, text + offset, len - offset) < 0)
        return stream_fail(stream, EOVERFLOW, "public response item exceeds its limit");
    stream->text_bytes += len - offset;
    part->value_seen = true;
    if (emit_text(stream, output_index, item, kind, text + offset, len - offset) < 0) return -1;
    if (complete) part->complete = true;
    return 0;
}

static int
part_snapshot(struct snag_responses_stream *stream, size_t output_index,
    struct snag_wire_item *item, size_t content_index, const json_t *part, bool complete)
{
    const char *type = snag_json_string(part, "type");

    if (!json_is_object(part) || !type)
        return stream_fail(stream, EPROTO, "invalid message content part");
    bool refusal = !strcmp(type, "refusal");
    if (refusal || !strcmp(type, "output_text")) {
        const json_t *annotations = json_object_get(part, "annotations");
        const char *keys = refusal ? (annotations ? "annotations refusal type" : "refusal type")
                                   : (annotations ? "annotations text type" : "text type");
        /* Watch the raw parts before normalization discards their metadata. */
        if (!snag_json_exact_keys(part, keys) ||
            (annotations && (!json_is_array(annotations) || json_array_size(annotations)))) {
            stream->observed_auxiliary_output = true;
        }
        enum snag_wire_part_kind kind = refusal ? SNAG_WIRE_PART_REFUSAL : SNAG_WIRE_PART_TEXT;
        const char *text = snag_json_string(part, refusal ? "refusal" : "text");
        return reconcile_part(stream, output_index, item, content_index, kind, text, false,
            complete);
    }

    stream->observed_auxiliary_output = true;
    struct snag_wire_part *wire_part =
        part_at(stream, item, content_index, SNAG_WIRE_PART_INERT, true);
    if (!wire_part) return -1;
    if (complete) wire_part->complete = true;
    return 0;
}

static int
reconcile_arguments(struct snag_responses_stream *stream, struct snag_wire_item *item,
    const char *arguments, bool delta, bool complete)
{
    size_t len;

    if (!arguments)
        return stream_fail(stream, EPROTO,
            delta ? "function argument delta is not text"
                  : "function call snapshot has no arguments");
    len = strlen(arguments);
    if ((delta ? item->arguments_complete : len > SNAG_MAX_TOOL_ARGUMENTS) ||
        !snag_utf8_valid((const unsigned char *)arguments, len, true))
        return stream_fail(stream, EPROTO,
            delta ? "invalid function argument delta order"
                  : "invalid function call arguments snapshot");
    /* Empty in-progress snapshots and deltas carry no argument bytes. */
    if (!delta && (item->arguments.len || item->arguments_complete)) {
        if (!text_equal(&item->arguments, arguments, len))
            return stream_fail(stream, EPROTO, "function argument delta and snapshot disagree");
    } else {
        if (account_bytes(stream, len) < 0 || snag_buf_append(&item->arguments, arguments, len) < 0)
            return stream_fail(stream, EOVERFLOW, "function arguments exceed their limit");
        stream->text_bytes += len;
        item->arguments_seen = true;
    }
    if (complete) item->arguments_complete = true;
    return 0;
}

static int
message_snapshot(struct snag_responses_stream *stream, size_t output_index, const json_t *snapshot,
    bool complete)
{
    const char *id = snag_json_string(snapshot, "id");
    const char *role = snag_json_string(snapshot, "role");
    const char *phase = snag_json_string(snapshot, "phase");
    const char *status = snag_json_string(snapshot, "status");
    json_t *content = json_object_get(snapshot, "content");
    struct snag_wire_item *item;

    const char *invalid = !id                                              ? "id"
                          : !role || strcmp(role, "assistant")             ? "role"
                          : phase && phase_value(phase) == SNAG_PHASE_NONE ? "phase"
                          : !json_is_array(content)                        ? "content"
                          : !status || (complete ? strcmp(status, "completed") != 0
                                                 : !snag_string_in(status, "in_progress completed"))
                              ? "status"
                              : NULL;
    if (invalid) {
        char diagnostic[96];
        (void)snprintf(
            diagnostic, sizeof(diagnostic), "invalid assistant message snapshot: %s", invalid);
        return stream_fail(stream, EPROTO, diagnostic);
    }
    complete = complete || !strcmp(status, "completed");
    item = output_index < stream->item_count
               ? find_item(stream, output_index, id, SNAG_WIRE_ITEM_MESSAGE)
               : new_item(stream, output_index, SNAG_WIRE_ITEM_MESSAGE, id);
    if (!item) return -1;
    /* The first completed snapshot finalizes the provisional streaming phase. */
    if (phase && (!item->phase || !complete || item->complete) &&
        copy_once(stream, &item->phase, phase, 32u, "assistant phase") < 0)
        return -1;
    for (size_t i = 0; i < json_array_size(content); ++i)
        if (part_snapshot(stream, output_index, item, i, json_array_get(content, i), complete) < 0)
            return -1;
    if (complete && item->part_count != json_array_size(content))
        return stream_fail(stream, EPROTO, "message completion snapshot omitted observed content");
    if (complete) {
        /* Message completion releases the final word even while the provider
         * continues reasoning or producing another item's tool arguments. */
        if (!item->complete && stream->emit) {
            struct snag_wire_part *last = NULL;
            for (struct snag_wire_part *part = item->parts; part; part = part->next)
                if (part->text.len) last = part;
            if (last && emit_text(stream, output_index, item, last->kind, NULL, 0u) < 0)
                return -1;
        }
        /* Reconcile any final text using the phase already emitted to the UI. */
        if (phase && item->phase && strcmp(item->phase, phase)) {
            free(item->phase);
            item->phase = NULL;
            if (copy_once(stream, &item->phase, phase, 32u, "assistant phase") < 0) return -1;
        }
        item->complete = true;
    }
    return 0;
}

static int
function_snapshot(struct snag_responses_stream *stream, size_t output_index, const json_t *snapshot,
    bool complete)
{
    const char *id = snag_json_string(snapshot, "id");
    const char *call_id = snag_json_string(snapshot, "call_id");
    const char *name = snag_json_string(snapshot, "name");
    const char *arguments = snag_json_string(snapshot, "arguments");
    const char *status = snag_json_string(snapshot, "status");
    struct snag_wire_item *item;

    if (!id || !call_id || !name || !arguments || !status ||
        (complete ? strcmp(status, "completed") != 0
                  : (!snag_string_in(status, "in_progress completed"))))
        return stream_fail(stream, EPROTO, "invalid function call snapshot");
    item = output_index < stream->item_count
               ? find_item(stream, output_index, id, SNAG_WIRE_ITEM_FUNCTION_CALL)
               : new_item(stream, output_index, SNAG_WIRE_ITEM_FUNCTION_CALL, id);
    if (!item ||
        copy_once(stream, &item->call_id, call_id, SNAG_MAX_PROVIDER_ID, "provider call id") < 0 ||
        copy_once(stream, &item->name, name, 64u, "function name") < 0 ||
        reconcile_arguments(
            stream, item, arguments, false, complete || strcmp(status, "completed") == 0) < 0)
        return -1;
    if (complete || strcmp(status, "completed") == 0) item->complete = true;
    return 0;
}

static int
inert_snapshot(struct snag_responses_stream *stream, size_t output_index, const char *id)
{
    struct snag_wire_item *item;

    if (output_index < stream->item_count) {
        item = &stream->items[output_index];
        if (item->kind != SNAG_WIRE_ITEM_INERT)
            return stream_fail(stream, EPROTO, "response item kind or order conflict");
        if (id && copy_once(stream, &item->id, id, SNAG_MAX_PROVIDER_ID, "provider item id") < 0)
            return -1;
        return 0;
    }
    return new_item(stream, output_index, SNAG_WIRE_ITEM_INERT, id) ? 0 : -1;
}

/* Provider-hosted search items are executed remotely: retain bounded evidence
 * for display, never a local call. Exact item types stay inert for the graph. */
static bool
hosted_search_type(const char *type)
{
    return type && (!strcmp(type, "web_search_call") || !strcmp(type, "openrouter:web_search"));
}

static json_t *
hosted_action_copy(const json_t *value)
{
    if (!json_is_object(value) ||
        snag_json_digest_bounded(value, SNAG_MAX_HOSTED_ACTION, NULL, NULL) < 0)
        return NULL;
    return json_deep_copy(value);
}

static json_t *
hosted_sources_copy(const json_t *value)
{
    json_t *sources;

    if (!json_is_array(value) || !(sources = json_array())) return NULL;
    for (size_t i = 0; i < json_array_size(value); ++i) {
        const json_t *entry = json_array_get(value, i);
        const char *url =
            json_is_string(entry) ? json_string_value(entry) : snag_json_string(entry, "url");
        json_t *copy;
        if (!url || !snag_text_valid(url, 1u, SNAG_MAX_HOSTED_SOURCE_URL)) continue;
        copy = json_string(url);
        if (!copy || json_array_append_new(sources, copy) < 0) {
            json_decref(sources);
            return NULL;
        }
    }
    return sources;
}

static int
hosted_notify(struct snag_responses_stream *stream, struct snag_wire_item *item, bool finished)
{
    int rc;

    if (!stream->hosted) return 0;
    rc = stream->hosted(stream->hosted_opaque, !finished, item->id,
        item->hosted_status[0] ? item->hosted_status : NULL, item->hosted_action,
        item->hosted_sources);
    if (rc < 0)
        return stream_fail(
            stream, errno ? errno : EIO, "hosted search activity could not be delivered");
    return 0;
}

static int
hosted_snapshot(struct snag_responses_stream *stream, size_t output_index, const json_t *snapshot,
    bool complete)
{
    const char *id = snag_json_string(snapshot, "id");
    const char *status = snag_json_string(snapshot, "status");
    struct snag_wire_item *item;
    json_t *action_value = json_object_get(snapshot, "action");
    json_t *sources_value = json_object_get(snapshot, "sources");
    json_t *action, *sources;

    if (!snag_provider_id_valid(id))
        return stream_fail(stream, EPROTO, "invalid hosted search item");
    if (output_index < stream->item_count) {
        item = &stream->items[output_index];
        if (item->kind != SNAG_WIRE_ITEM_INERT || !item->hosted_search || !item->id ||
            strcmp(item->id, id) != 0)
            return stream_fail(stream, EPROTO, "response item kind or order conflict");
    } else if (!(item = new_item(stream, output_index, SNAG_WIRE_ITEM_INERT, id))) {
        return -1;
    }
    item->hosted_search = true;
    if ((action = hosted_action_copy(action_value))) {
        json_decref(item->hosted_action);
        item->hosted_action = action;
    }
    /* OpenRouter nests its source list inside the search action. */
    if (!sources_value && json_is_object(action_value))
        sources_value = json_object_get(action_value, "sources");
    if ((sources = hosted_sources_copy(sources_value))) {
        json_decref(item->hosted_sources);
        item->hosted_sources = sources;
    }
    if (status && snag_text_valid(status, 1u, sizeof(item->hosted_status) - 1u))
        (void)snag_strcpy(item->hosted_status, sizeof(item->hosted_status), status);
    /* The start row waits for the action that names the search, or for the
     * terminal snapshot when the provider never supplies one. */
    if (!item->hosted_started && (item->hosted_action || complete)) {
        if (hosted_notify(stream, item, false) < 0) return -1;
        item->hosted_started = true;
    }
    if (complete && !item->hosted_finished) {
        if (hosted_notify(stream, item, true) < 0) return -1;
        item->hosted_finished = true;
    }
    return 0;
}

static int
item_snapshot(struct snag_responses_stream *stream, size_t output_index, const json_t *snapshot,
    bool complete)
{
    const char *type = snag_json_string(snapshot, "type");

    if (!json_is_object(snapshot) || !type)
        return stream_fail(stream, EPROTO, "invalid response output item");
    if (!snag_string_in(type, "message reasoning")) stream->observed_auxiliary_output = true;
    if (output_index < stream->item_count) {
        const struct snag_wire_item *item = &stream->items[output_index];
        /* Recognized continuation and hosted-search identities cannot change class. */
        if (item->kind == SNAG_WIRE_ITEM_INERT &&
            (item->reasoning_seen != !strcmp(type, "reasoning") ||
                item->compaction_seen != !strcmp(type, "compaction") ||
                item->hosted_search != hosted_search_type(type))) {
            return stream_fail(stream, EPROTO, "response item changed kind");
        }
    }
    if (strcmp(type, "message") == 0) {
        if (stream->compact_context)
            return inert_snapshot(stream, output_index, snag_json_string(snapshot, "id"));
        return message_snapshot(stream, output_index, snapshot, complete);
    }
    if (strcmp(type, "function_call") == 0)
        return function_snapshot(stream, output_index, snapshot, complete);
    if (hosted_search_type(type)) return hosted_snapshot(stream, output_index, snapshot, complete);
    if (inert_snapshot(stream, output_index, snag_json_string(snapshot, "id")) < 0) return -1;
    struct snag_wire_item *item = &stream->items[output_index];
    bool compact = !strcmp(type, "compaction");
    if (!compact && strcmp(type, "reasoning")) return 0;
    item->reasoning_seen = !compact;
    item->compaction_seen = compact;
    if (!complete) return 0;
    const char *encrypted = snag_json_string(snapshot, "encrypted_content");
    if (compact && (!encrypted || !*encrypted))
        return stream_fail(stream, EPROTO, "invalid encrypted compaction item");
    if (!compact && !snag_reasoning_item_valid(snapshot))
        return stream_fail(stream, EPROTO, "invalid reasoning continuation item");
    /* Private continuation has no delivered prefix. The terminal snapshot is
     * canonical, including metadata absent from output_item.done. */
    size_t bytes, previous = 0u;
    json_t **retained = compact ? &item->compaction : &item->reasoning;
    if (*retained &&
        snag_json_digest_bounded(*retained, SNAG_MAX_RESPONSE_GRAPH, NULL, &previous) < 0)
        return -1;
    stream->aggregate_bytes -= previous;
    if (snag_json_digest_bounded(snapshot, SNAG_MAX_RESPONSE_GRAPH, NULL, &bytes) < 0 ||
        account_bytes(stream, bytes) < 0)
        return -1;
    json_decref(*retained);
    *retained = json_deep_copy(snapshot);
    return *retained ? 0 : stream_fail(stream, ENOMEM, "cannot retain private continuation");
}

static int
response_identity(
    struct snag_responses_stream *stream, const json_t *response, const char *required_status)
{
    const char *id = snag_json_string(response, "id");
    const char *status = snag_json_string(response, "status");

    if (!json_is_object(response) || !id || !status || strcmp(status, required_status) != 0)
        return stream_fail(stream, EPROTO, "invalid response %s snapshot", required_status);
    if (copy_once(stream, &stream->response_id, id, SNAG_MAX_PROVIDER_ID, "provider response id") <
        0)
        return -1;
    return 0;
}

static int
handle_response_created(struct snag_responses_stream *stream, const json_t *root)
{
    json_t *response = json_object_get(root, "response");
    json_t *output;

    if (stream->created || response_identity(stream, response, "in_progress") < 0)
        return stream_fail(stream, EPROTO, "duplicate or invalid response.created event");
    output = json_object_get(response, "output");
    if (output && (!json_is_array(output) || json_array_size(output) != 0u))
        return stream_fail(stream, EPROTO, "response.created contains nonempty output");
    stream->created = true;
    return 0;
}

static int
handle_output_item(struct snag_responses_stream *stream, const json_t *root, bool complete)
{
    size_t output_index;
    json_t *item = json_object_get(root, "item");
    const char *item_id = json_is_object(item) ? snag_json_string(item, "id") : NULL;

    if (!stream->created || event_output_index(stream, root, item_id, &output_index) < 0) return -1;
    if (item_snapshot(stream, output_index, item, complete) < 0) return -1;
    if (json_object_get(root, "output_index")) {
        stream->items[output_index].output_index =
            (size_t)json_integer_value(json_object_get(root, "output_index"));
        stream->items[output_index].output_index_known = true;
    }
    return 0;
}

static int
handle_content_part(struct snag_responses_stream *stream, const json_t *root,
    enum snag_wire_part_kind kind, bool complete)
{
    const char *item_id = snag_json_string(root, "item_id");
    size_t output_index;
    size_t content_index = 0u;
    bool content_index_given = json_object_get(root, "content_index") != NULL;
    struct snag_wire_item *item;

    if (event_output_index(stream, root, item_id, &output_index) < 0) return -1;
    /* An explicit content index is validated before ignored parts are dropped,
     * so a malformed index cannot hide behind an inert item. */
    if (content_index_given && json_index(stream, root, "content_index", &content_index) < 0)
        return -1;
    /* Reasoning and other ignored items may also emit content-part events.
     * Discard only non-public parts of an already registered inert item;
     * text/refusal events still require the exact message identity below. */
    if (kind == SNAG_WIRE_PART_NONE && output_index < stream->item_count &&
        stream->items[output_index].kind == SNAG_WIRE_ITEM_INERT) {
        const char *type = snag_json_string(json_object_get(root, "part"), "type");
        if (type && !snag_string_in(type, "output_text refusal")) return 0;
    }
    item = find_item(stream, output_index, item_id, SNAG_WIRE_ITEM_MESSAGE);
    if (!item) return -1;
    if (!content_index_given && event_content_index(stream, root, item,
                                    kind == SNAG_WIRE_PART_NONE && !complete, &content_index) < 0)
        return -1;
    if (kind == SNAG_WIRE_PART_NONE)
        return part_snapshot(
            stream, output_index, item, content_index, json_object_get(root, "part"), complete);
    const char *text = snag_json_string(root, !complete                        ? "delta"
                                              : kind == SNAG_WIRE_PART_REFUSAL ? "refusal"
                                                                               : "text");
    return reconcile_part(
        stream, output_index, item, content_index, kind, text, !complete, complete);
}

static int
handle_arguments(struct snag_responses_stream *stream, const json_t *root, bool complete)
{
    const char *item_id = snag_json_string(root, "item_id");
    const char *arguments = snag_json_string(root, complete ? "arguments" : "delta");
    size_t output_index;
    struct snag_wire_item *item;

    if (event_output_index(stream, root, item_id, &output_index) < 0) return -1;
    item = find_item(stream, output_index, item_id, SNAG_WIRE_ITEM_FUNCTION_CALL);
    if (!item) return -1;
    return reconcile_arguments(stream, item, arguments, !complete, complete);
}

static int
parse_provider_usage(struct snag_responses_stream *stream, const json_t *response)
{
    json_t *value = json_object_get(response, "usage");
    json_t *details;
    struct snag_response_usage usage;

    memset(&usage, 0, sizeof(usage));
    if (!value || json_is_null(value)) {
        stream->usage = usage;
        return 0;
    }
    if (!json_is_object(value) ||
        snag_json_optional_u64(value, "input_tokens", &usage.input_tokens, &usage.input_known) <
            0 ||
        snag_json_optional_u64(value, "output_tokens", &usage.output_tokens, &usage.output_known) <
            0 ||
        snag_json_optional_u64(value, "total_tokens", &usage.total_tokens, &usage.total_known) < 0)
        return stream_fail(stream, EPROTO, "invalid response usage");
    json_t *input_details = json_object_get(value, "input_tokens_details");
    if (input_details && !json_is_null(input_details)) {
        if (!json_is_object(input_details) ||
            snag_json_optional_u64(input_details, "cached_tokens", &usage.cached_input_tokens,
                &usage.cached_known) < 0)
            return stream_fail(stream, EPROTO, "invalid response cached-input usage");
    }
    details = json_object_get(value, "output_tokens_details");
    if (details && !json_is_null(details)) {
        if (!json_is_object(details) || snag_json_optional_u64(details, "reasoning_tokens",
                                            &usage.reasoning_tokens, &usage.reasoning_known) < 0)
            return stream_fail(stream, EPROTO, "invalid response reasoning usage");
    }
    if (snag_response_usage_valid(&usage) < 0)
        return stream_fail(stream, EPROTO, "inconsistent response usage");
    /* Keep stricter ingress checks out of the historical journal decoder. */
    if (usage.total_known) {
        uint64_t input = usage.input_known ? usage.input_tokens : 0u;
        uint64_t output = snag_response_usage_output_floor(&usage);
        if (input > usage.total_tokens || output > usage.total_tokens - input)
            return stream_fail(stream, EPROTO, "inconsistent response usage");
    }
    stream->usage = usage;
    return 0;
}

static int
terminal_order_compare(const void *left, const void *right)
{
    const struct snag_wire_item *a = left;
    const struct snag_wire_item *b = right;
    return (a->terminal_order > b->terminal_order) - (a->terminal_order < b->terminal_order);
}

static int
terminal_output(struct snag_responses_stream *stream, const json_t *output)
{
    size_t count = json_array_size(output);

    /* Some relays omit the terminal array or send an empty placeholder.
     * A nonempty snapshot must account for each already observed identity. */
    if (!count) return 0;
    for (size_t i = 0u; i < stream->item_count; ++i) {
        const char *id = stream->items[i].id;
        bool found = !id;
        for (size_t j = 0u; id && !found && j < count; ++j) {
            const char *candidate = snag_json_string(json_array_get(output, j), "id");
            found = candidate && !strcmp(id, candidate);
        }
        if (!found) {
            return stream_fail(stream, EPROTO, "terminal snapshot omitted an observed item");
        }
    }
    for (size_t i = 0u; i < count; ++i) {
        const json_t *snapshot = json_array_get(output, i);
        const char *id = snag_json_string(snapshot, "id");
        size_t slot = stream->item_count;
        if (!find_item_index(stream, id, &slot) && i < stream->item_count && !stream->items[i].id) {
            slot = i;
        }
        if (slot < stream->item_count && stream->items[slot].terminal_order != SIZE_MAX) {
            return stream_fail(stream, EPROTO, "duplicate terminal item identity");
        }
        if (item_snapshot(stream, slot, snapshot, true) < 0) return -1;
        stream->items[slot].terminal_order = i;
    }
    if (stream->item_count != count) {
        return stream_fail(stream, EPROTO, "terminal snapshot omitted an observed item");
    }
    /* Emission used stable retained slots. Reorder only after reconciliation,
     * when no more deltas can arrive, for canonical graph/tool order. */
    qsort(stream->items, stream->item_count, sizeof(*stream->items), terminal_order_compare);
    return 0;
}

static int
handle_response_completed(struct snag_responses_stream *stream, const json_t *root)
{
    json_t *response = json_object_get(root, "response");
    json_t *output;

    if (!stream->created || stream->terminal ||
        response_identity(stream, response, "completed") < 0)
        return -1;
    if (snag_provider_failure_from_json(root, &stream->provider_failure) < 0)
        return stream_fail(stream, EPROTO, "invalid response error details");
    if (snag_provider_failure_classify(&stream->provider_failure).capacity)
        return stream_fail(stream, EOVERFLOW, "provider context length exceeded");
    if (parse_provider_usage(stream, response) < 0) return -1;
    output = json_object_get(response, "output");
    if (output) {
        if (!json_is_array(output))
            return stream_fail(stream, EPROTO, "invalid terminal response output");
        if (terminal_output(stream, output) < 0) return -1;
    }
    stream->terminal = true;
    return 0;
}

static int
handle_provider_failure(struct snag_responses_stream *stream, const json_t *root, const char *type)
{
    json_t *response = json_object_get(root, "response");
    json_t *error = json_object_get(root, "error");
    const char *message = NULL;
    const struct snag_provider_failure *failure = &stream->provider_failure;

    if (json_is_object(response)) {
        json_t *nested = json_object_get(response, "error");
        if (json_is_object(nested)) message = snag_json_string(nested, "message");
    }
    if (!message && json_is_object(error)) message = snag_json_string(error, "message");
    if (!message && strcmp(type, "error") == 0) message = snag_json_string(root, "message");
    const char *kind = failure->code[0] ? failure->code : failure->type;
    return stream_fail(stream, EIO, "%s%s%s%s%s%s", type, kind[0] ? " [" : "", kind,
        kind[0] ? "]" : "", message ? ": " : "", message ? message : "");
}

static bool
clarification_item_safe(const json_t *item)
{
    const char *kind = snag_json_string(item, "type");
    json_t *content = json_object_get(item, "content");

    /* Local functions are admitted only from a successful response. Failed
     * function proposals have no local effects and are never replayed. */
    if (snag_string_in(kind, "reasoning function_call")) return true;
    if (!kind || strcmp(kind, "message") ||
        !snag_string_in(snag_json_string(item, "role"), "assistant") || !json_is_array(content))
        return false;
    for (size_t i = 0; i < json_array_size(content); ++i)
        if (!snag_string_in(snag_json_string(json_array_get(content, i), "type"), "output_text"))
            return false;
    return true;
}

static int
dispatch_event(struct snag_responses_stream *stream, const char *type, const json_t *root)
{
    json_t *output = json_object_get(json_object_get(root, "response"), "output");
    /* Only the completion aggregate passes every raw part through reconciliation. */
    if (strcmp(type, "response.completed") && output &&
        (!json_is_array(output) || json_array_size(output))) {
        stream->observed_auxiliary_output = true;
    }
    if (strcmp(type, "keepalive") == 0) return 0;
    bool reasoning_activity = snag_string_in(type,
        "response.reasoning_summary_part.added response.reasoning_summary_part.done "
        "response.reasoning_summary_text.delta response.reasoning_summary_text.done "
        "response.reasoning_text.delta response.reasoning_text.done");
    if (snag_string_in(type, "response.failed response.incomplete error")) {
        struct snag_provider_failure failure;
        if (snag_provider_failure_from_json(root, &failure) < 0)
            return stream_fail(stream, EPROTO, "invalid structured provider failure");
        stream->provider_failure = failure;
    }
    if (output && (!json_is_array(output) || json_array_size(output))) {
        if (!json_is_array(output)) {
            stream->observed_auxiliary_output = true;
            stream->retry_unsafe = true;
            (void)snprintf(stream->clarification_skipped, sizeof(stream->clarification_skipped),
                "response_output_snapshot");
        }
        for (size_t i = 0; i < json_array_size(output); ++i) {
            const json_t *item = json_array_get(output, i);
            const char *kind = snag_json_string(item, "type");
            if (kind && !strcmp(kind, "reasoning")) continue;
            if (!snag_string_in(kind, "message")) stream->observed_auxiliary_output = true;
            stream->retry_unsafe = true;
            if (snag_string_in(type, "response.failed response.incomplete error") &&
                stream->created && clarification_item_safe(item)) {
                /* Validate snapshots through their existing identity reducer.
                 * Only public text survives a failed response. */
                bool complete = snag_string_in(snag_json_string(item, "status"), "completed");
                size_t slot = stream->item_count;
                if (!find_item_index(stream, snag_json_string(item, "id"), &slot) &&
                    i < stream->item_count) {
                    slot = i;
                }
                int rc = item_snapshot(stream, slot, item, complete);
                if (rc < 0) {
                    (void)snprintf(stream->clarification_skipped,
                        sizeof(stream->clarification_skipped), "invalid_response_output_snapshot");
                    return -1;
                }
            } else if (!stream->clarification_skipped[0]) {
                (void)snprintf(stream->clarification_skipped, sizeof(stream->clarification_skipped),
                    "response_output_snapshot");
            }
        }
    }
    if (strcmp(type, "response.created") == 0) return handle_response_created(stream, root);
    /* Public text is retained; unexecuted local calls are discarded. Neither
     * permits exact transport replay. Hosted/unknown tools stay unsafe. */
    if (!snag_string_in(type,
            "response.queued response.in_progress response.failed response.incomplete error")) {
        bool safe =
            (snag_string_in(type, "response.output_item.added response.output_item.done") &&
                clarification_item_safe(json_object_get(root, "item"))) ||
            (snag_string_in(type, "response.content_part.added response.content_part.done") &&
                snag_string_in(
                    snag_json_string(json_object_get(root, "part"), "type"), "output_text")) ||
            snag_string_in(type, "response.output_text.delta response.output_text.done") ||
            snag_string_in(type,
                "response.function_call_arguments.delta response.function_call_arguments.done") ||
            reasoning_activity;
        /* Private reasoning has no delivered output or tool side effects.
         * A new attempt discards its unfinished continuation with the stream. */
        bool reasoning =
            (snag_string_in(type, "response.output_item.added response.output_item.done") &&
                snag_string_in(
                    snag_json_string(json_object_get(root, "item"), "type"), "reasoning")) ||
            reasoning_activity;
        if (!reasoning) stream->retry_unsafe = true;
        if (!safe && !stream->clarification_skipped[0]) {
            const char *kind = snag_json_string(json_object_get(root, "item"), "type");
            (void)snprintf(stream->clarification_skipped, sizeof(stream->clarification_skipped),
                "stream:%s%s%.48s", type, kind ? ":" : "", kind ? kind : "");
        }
    }
    if (strcmp(type, "response.output_item.added") == 0)
        return handle_output_item(stream, root, false);
    if (strcmp(type, "response.output_item.done") == 0)
        return handle_output_item(stream, root, true);
    if (strcmp(type, "response.content_part.added") == 0)
        return handle_content_part(stream, root, SNAG_WIRE_PART_NONE, false);
    if (strcmp(type, "response.content_part.done") == 0)
        return handle_content_part(stream, root, SNAG_WIRE_PART_NONE, true);
    if (strcmp(type, "response.output_text.delta") == 0)
        return handle_content_part(stream, root, SNAG_WIRE_PART_TEXT, false);
    if (strcmp(type, "response.output_text.done") == 0)
        return handle_content_part(stream, root, SNAG_WIRE_PART_TEXT, true);
    if (strcmp(type, "response.refusal.delta") == 0)
        return handle_content_part(stream, root, SNAG_WIRE_PART_REFUSAL, false);
    if (strcmp(type, "response.refusal.done") == 0)
        return handle_content_part(stream, root, SNAG_WIRE_PART_REFUSAL, true);
    if (strcmp(type, "response.function_call_arguments.delta") == 0)
        return handle_arguments(stream, root, false);
    if (strcmp(type, "response.function_call_arguments.done") == 0)
        return handle_arguments(stream, root, true);
    if (strcmp(type, "response.completed") == 0) return handle_response_completed(stream, root);
    if (snag_string_in(type, "response.failed response.incomplete error"))
        return handle_provider_failure(stream, root, type);
    if (strncmp(type, "response.", sizeof("response.") - 1u) == 0) {
        /* Activity-only events can outlive their omission from the final graph. */
        if (!reasoning_activity && !snag_string_in(type, "response.queued response.in_progress"))
            stream->observed_auxiliary_output = true;
        return 0;
    }
    return stream_fail(stream, ENOTSUP, "unknown Responses stream event: %s", type);
}

static bool
preview_position(const struct snag_wire_item *item, const json_t *root)
{
    const char *id =
        snag_json_bounded_string(json_object_get(root, "item_id"), SNAG_MAX_PROVIDER_ID);
    const json_t *output = json_object_get(root, "output_index");
    const json_t *content = json_object_get(root, "content_index");
    return id && item->id && !strcmp(id, item->id) &&
        json_is_integer(output) && json_integer_value(output) == 0 &&
        json_is_integer(content) && json_integer_value(content) == 0;
}

/* Ordinary reconciliation can emit text from snapshots. Only a successful
 * whole delta frame can extend the preview's eligible source prefix. */
static void
observe_preview_frame(struct snag_responses_stream *stream, const char *type, const json_t *root)
{
    const char *optional = "sequence_number";
    if (stream->observed_auxiliary_output || stream->terminal || stream->output_correction)
        goto stop;
    if (!strcmp(type, "keepalive") && snag_json_exact_keys(root, "type")) return;
    const json_t *sequence = json_object_get(root, "sequence_number");
    json_int_t number = sequence ? json_integer_value(sequence) : -1;
    if (sequence && (!json_is_integer(sequence) || number < 0)) goto stop;
    if (stream->preview_stage == SNAG_PREVIEW_AWAIT_CREATED &&
        !strcmp(type, "response.created") && stream->created &&
        snag_json_arg_keys(root, "type response", optional, NULL, 0u)) {
        const json_t *response = json_object_get(root, "response");
        const json_t *previous = json_object_get(response, "previous_response_id");
        const json_t *conversation = json_object_get(response, "conversation");
        /* The direct request excludes both forms of retained provider context. */
        if (!snag_json_bounded_string(json_object_get(response, "id"), SNAG_MAX_PROVIDER_ID) ||
            (previous && !json_is_null(previous)) || (conversation && !json_is_null(conversation)))
            goto stop;
        stream->preview_stage = SNAG_PREVIEW_AWAIT_MESSAGE;
        stream->preview_sequence = number;
        return;
    }

    if ((sequence && (stream->preview_sequence < 0 || !number ||
                         stream->preview_sequence != number - 1)) ||
        (!sequence && stream->preview_sequence >= 0))
        goto stop;
    stream->preview_sequence = number;
    if (stream->item_count != 1u) goto stop;
    const struct snag_wire_item *item = &stream->items[0];
    if (item->kind != SNAG_WIRE_ITEM_MESSAGE || item->complete || !item->id) goto stop;
    if (stream->preview_stage == SNAG_PREVIEW_AWAIT_MESSAGE &&
        !strcmp(type, "response.output_item.added") && item->output_index_known &&
        item->output_index == 0u && !item->part_count &&
        snag_json_arg_keys(root, "type output_index item", optional, NULL, 0u)) {
        const json_t *message = json_object_get(root, "item");
        if (snag_json_arg_keys(message, "type id role status content", "phase", NULL, 0u) &&
            snag_json_bounded_string(json_object_get(message, "id"), SNAG_MAX_PROVIDER_ID) &&
            (!json_object_get(message, "phase") || item->phase)) {
            stream->preview_stage = SNAG_PREVIEW_AWAIT_PART;
            return;
        }
    }

    const struct snag_wire_part *part = item->parts;
    if (item->part_count != 1u || !part || part->complete ||
        (part->kind != SNAG_WIRE_PART_TEXT && part->kind != SNAG_WIRE_PART_REFUSAL) ||
        !preview_position(item, root))
        goto stop;
    if (stream->preview_stage == SNAG_PREVIEW_AWAIT_PART &&
        !strcmp(type, "response.content_part.added") && !part->text.len &&
        snag_json_arg_keys(root, "type item_id output_index content_index part", optional,
            NULL, 0u)) {
        const json_t *value = json_object_get(json_object_get(root, "part"),
            part->kind == SNAG_WIRE_PART_TEXT ? "text" : "refusal");
        if (json_is_string(value) && !json_string_length(value)) {
            stream->preview_stage = SNAG_PREVIEW_DELTAS;
            return;
        }
    }
    const char *delta_type = part->kind == SNAG_WIRE_PART_TEXT ? "response.output_text.delta"
                                                             : "response.refusal.delta";
    if (stream->preview_stage == SNAG_PREVIEW_DELTAS && !strcmp(type, delta_type) &&
        snag_json_arg_keys(root, "type item_id output_index content_index delta",
            "sequence_number logprobs", NULL, 0u)) {
        const json_t *delta = json_object_get(root, "delta");
        const json_t *logprobs = json_object_get(root, "logprobs");
        if (json_is_string(delta) && part->text.len >= stream->preview_end &&
            json_string_length(delta) == part->text.len - stream->preview_end &&
            (!logprobs || (json_is_array(logprobs) && !json_array_size(logprobs)))) {
            stream->preview_end = part->text.len;
            return;
        }
    }
stop:
    stream->preview_stage = SNAG_PREVIEW_STOPPED;
}

int
snag_responses_sse_record(void *opaque, const struct snag_sse_record *record)
{
    struct snag_responses_stream *stream = opaque;
    json_t *root;
    const char *type;
    char fallback[64u];
    int rc;

    if (stream->failed) return snag_errno(EPROTO);
    if (record->kind == SNAG_SSE_COMMENT) return 0;
    /* OpenRouter appends an SSE sentinel after the Responses terminal event. */
    if (stream->terminal && !record->event_len && record->data_len == 6u &&
        memcmp(record->data, "[DONE]", 6u) == 0)
        return 0;
    /* Subscription-billed responses append a usage report after completion;
     * it carries window percentages only, no token counts, so ignore it. */
    if (stream->terminal && record->event_len == sizeof("response.subscription_usage") - 1u &&
        memcmp(record->event, "response.subscription_usage", record->event_len) == 0)
        return 0;
    root = snag_json_load_strict(
        record->data, record->data_len, SNAG_MAX_SSE_EVENT, NULL, 0u);
    if (!root) {
        /* The decoder's syntax error can quote provider-controlled bytes. */
        record_diagnostic(stream, record, NULL, "invalid");
        return stream_fail(stream, EPROTO, "invalid Responses JSON record");
    }
    type = snag_json_string(root, "type");
    /* This gateway heartbeat carries no response or action data. */
    if (type && strcmp(type, "codex.keepalive") == 0) {
        bool named = !record->event_len ||
            (record->event_len == sizeof("codex.keepalive") - 1u &&
                memcmp(record->event, "codex.keepalive", record->event_len) == 0);
        bool valid = named && snag_json_exact_keys(root, "type");
        json_decref(root);
        return valid ? 0 : stream_fail(stream, EPROTO, "invalid gateway keepalive frame");
    }
    if (!type && json_is_object(root) && record->event_len > 0u &&
        record->event_len < sizeof(fallback)) {
        /* Some relays forward the SSE event name without the JSON type.
         * Trust the name only when it is a bare token; anything else keeps
         * the strict rejection below, as do records with no event name. */
        bool token = true;
        for (size_t i = 0u; i < record->event_len; ++i) {
            unsigned char c = record->event[i];
            if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') &&
                c != '.' && c != '_' && c != '-') {
                token = false;
                break;
            }
        }
        if (token) {
            memcpy(fallback, record->event, record->event_len);
            fallback[record->event_len] = '\0';
            type = fallback;
        }
    }
    if (!json_is_object(root) || !type) {
        record_diagnostic(stream, record, root, json_is_object(root) ? "object" : "non-object");
        json_decref(root);
        return stream_fail(stream, EPROTO, "Responses event has no type");
    }
    if (record->event_len && (strlen(type) != record->event_len ||
                                 memcmp(type, record->event, record->event_len) != 0)) {
        record_diagnostic(stream, record, root, "object");
        json_decref(root);
        return stream_fail(stream, EPROTO, "SSE event name and JSON type disagree");
    }
    /* Heartbeats can trail completion. Validate their JSON and event identity
     * before exempting them from the terminal response boundary. */
    if (stream->terminal && strcmp(type, "keepalive") != 0) {
        record_diagnostic(stream, record, root, "object");
        rc = stream_fail(stream, EPROTO, "Responses event follows terminal completion");
    } else {
        rc = dispatch_event(stream, type, root);
    }
    if (stream->preview_stage > SNAG_PREVIEW_OFF && stream->preview_stage < SNAG_PREVIEW_STOPPED) {
        /* Relay event-name fallback still serves ordinary decoding. */
        if (rc == 0 && type != fallback)
            observe_preview_frame(stream, type, root);
        else
            stream->preview_stage = SNAG_PREVIEW_STOPPED;
    }
    json_decref(root);
    return rc;
}

static bool
message_observations_complete(const struct snag_wire_item *item)
{
    if (!item->part_count) return false;
    for (const struct snag_wire_part *part = item->parts; part; part = part->next)
        if (!part->complete) return false;
    return true;
}

static int
build_message(struct snag_responses_stream *stream, struct snag_response_graph *graph,
    const struct snag_wire_item *item)
{
    enum snag_wire_part_kind kind = SNAG_WIRE_PART_NONE;
    enum snag_item_phase phase = item->phase ? phase_value(item->phase) : SNAG_PHASE_COMMENTARY;
    size_t public_parts = 0u;
    const char *failure = "cannot retain assistant message";
    int code = ENOMEM, rc = 0;
    struct snag_buf text = {.max = SNAG_MAX_PUBLIC_ITEM + 1u};

    if ((!item->complete && !message_observations_complete(item)) || phase == SNAG_PHASE_NONE)
        return stream_fail(stream, EPROTO, "assistant message did not complete coherently");
    for (const struct snag_wire_part *part = item->parts; part; part = part->next) {
        if (!part->complete || (part->kind != SNAG_WIRE_PART_INERT && kind != SNAG_WIRE_PART_NONE &&
                                   part->kind != kind)) {
            failure = "assistant message has mixed or invalid content";
            code = EPROTO;
            goto fail;
        }
        if (part->kind == SNAG_WIRE_PART_INERT) continue;
        kind = part->kind;
        if (part->text.len > SNAG_MAX_PUBLIC_ITEM - text.len) {
            stream->output_correction = SNAG_OUTPUT_CORRECTION_OVERSIZED;
            rc = 1;
            goto out;
        }
        if (snag_buf_append(&text, part->text.data, part->text.len) < 0) goto allocation;
        ++public_parts;
    }
    if (kind == SNAG_WIRE_PART_NONE && item->part_count) goto out;
    if (!text.len) {
        stream->output_correction = SNAG_OUTPUT_CORRECTION_EMPTY;
        rc = kind == SNAG_WIRE_PART_REFUSAL ? 1 : 2;
        goto out;
    }
    failure = "cannot terminate assistant message";
    if (snag_buf_terminate(&text) < 0) goto allocation;
    if (kind == SNAG_WIRE_PART_REFUSAL) {
        if (public_parts != 1u || (item->phase && phase != SNAG_PHASE_FINAL_ANSWER)) {
            failure = "refusal has an invalid phase or content shape";
            code = EPROTO;
            goto fail;
        }
        phase = SNAG_PHASE_FINAL_ANSWER;
    }
    if (snag_response_graph_add_public(
            graph, public_kind(kind), phase, item->id, (char *)text.data) < 0) {
        failure = "cannot build canonical assistant item";
        code = errno ? errno : EPROTO;
        goto fail;
    }
    goto out;
allocation:
    code = errno ? errno : ENOMEM;
fail:
    rc = stream_fail(stream, code, "%s", failure);
out:
    snag_buf_free(&text);
    return rc;
}

static int
build_call(struct snag_responses_stream *stream, struct snag_response_graph *graph,
    const struct snag_wire_item *item)
{
    json_t *arguments;
    char json_error[192] = {0};

    if (!item->arguments_complete || !item->arguments_seen || !item->name || !item->call_id)
        return stream_fail(stream, EPROTO, "function call did not complete coherently");
    arguments = snag_json_load_arguments(item->arguments.data, item->arguments.len,
        SNAG_MAX_TOOL_ARGUMENTS, json_error, sizeof(json_error));
    if (!arguments || !json_is_object(arguments)) {
        json_decref(arguments);
        return stream_fail(
            stream, EPROTO, "function arguments are not one strict object: %s", json_error);
    }
    arguments = snag_response_arguments_store(item->name, arguments);
    if (!arguments ||
        snag_response_graph_add_call(graph, item->id, item->call_id, item->name, arguments) < 0)
        return stream_fail(
            stream, errno ? errno : EPROTO, "function call is outside the registered schema");
    return 0;
}

static int
normalize_implicit_message_terminal(struct snag_response_graph *graph)
{
    size_t last_assistant = graph->count;
    bool has_call = false;
    bool has_terminal_public = false;

    for (size_t i = 0; i < graph->count; ++i) {
        struct snag_response_item view = snag_response_graph_item(graph, i);
        const struct snag_response_item *item = &view;
        if (item->kind == SNAG_ITEM_TOOL_CALL) has_call = true;
        if ((item->kind == SNAG_ITEM_ASSISTANT && item->phase == SNAG_PHASE_FINAL_ANSWER) ||
            item->kind == SNAG_ITEM_REFUSAL)
            has_terminal_public = true;
        if (item->kind == SNAG_ITEM_ASSISTANT) last_assistant = i;
    }
    if (!has_call && !has_terminal_public && last_assistant < graph->count) {
        if (json_object_set_new(json_array_get(graph->items, last_assistant), "phase",
                json_string("final_answer")) < 0)
            return -1;
        graph->encoded_bytes += strlen("final_answer") - strlen("commentary");
    }
    return 0;
}

int
snag_responses_stream_finish(struct snag_responses_stream *stream,
    struct snag_response_graph *graph, char *error, size_t error_size)
{
    int rc = -1;
    bool empty_message = false, empty_final = false;

    if (stream->failed || !stream->created || !stream->terminal || !stream->response_id) {
        if (!stream->failed)
            (void)stream_fail(stream, EPROTO, "Responses stream ended before completion");
        goto out;
    }
    struct snag_response_graph staged = {0};
    staged.usage = stream->usage;
    staged.observed_auxiliary_output = stream->observed_auxiliary_output;
    if (snag_response_graph_set_provider_id(&staged, stream->response_id) < 0) {
        (void)stream_fail(stream, errno ? errno : EPROTO, "invalid provider response id");
        goto staged_out;
    }
    for (size_t i = 0; i < stream->item_count; ++i) {
        struct snag_wire_item *item = &stream->items[i];
        if (item->reasoning_seen) {
            if (!item->reasoning) {
                rc = stream_fail(stream, EPROTO, "reasoning item has no completion snapshot");
                goto staged_out;
            }
            if (!staged.continuation) staged.continuation = json_array();
            if (!staged.continuation ||
                json_array_append_new(
                    staged.continuation, json_pack("{s:I,s:O}", "before", (json_int_t)staged.count,
                                             "item", item->reasoning)) < 0) {
                rc = stream_fail(stream, ENOMEM, "cannot retain reasoning continuation");
                goto staged_out;
            }
        }
        if (item->kind == SNAG_WIRE_ITEM_MESSAGE) {
            rc = build_message(stream, &staged, item);
            if (rc == 2) {
                empty_message = true;
                empty_final |= item->phase && phase_value(item->phase) == SNAG_PHASE_FINAL_ANSWER;
                continue;
            }
        } else if (item->kind == SNAG_WIRE_ITEM_FUNCTION_CALL) {
            rc = build_call(stream, &staged, item);
        } else if (item->kind != SNAG_WIRE_ITEM_INERT) {
            rc = stream_fail(stream, EPROTO, "response output item has no recognized kind");
        } else {
            continue;
        }
        if (rc != 0) goto staged_out;
    }
    if (empty_message) {
        bool usable = staged.count != 0u && !empty_final;
        for (size_t i = 0u; !usable && i < staged.count; ++i) {
            struct snag_response_item item = snag_response_graph_item(&staged, i);
            usable = item.kind == SNAG_ITEM_TOOL_CALL || item.kind == SNAG_ITEM_REFUSAL ||
                     item.phase == SNAG_PHASE_FINAL_ANSWER;
        }
        if (!usable) {
            rc = 1;
            goto staged_out;
        }
        stream->output_correction = SNAG_OUTPUT_CORRECTION_NONE;
    }
    if (normalize_implicit_message_terminal(&staged) < 0) {
        rc = stream_fail(stream, ENOMEM, "cannot retain implicit terminal phase");
        goto staged_out;
    }
    snag_response_graph_free(graph);
    *graph = staged;
    rc = 0;
    goto out;
staged_out:
    snag_response_graph_free(&staged);
out:
    if (rc > 0 && error_size)
        (void)snprintf(error, error_size, "%s",
            stream->output_correction == SNAG_OUTPUT_CORRECTION_EMPTY
                ? SNAG_EMPTY_OUTPUT_CORRECTION
                : SNAG_OVERSIZED_OUTPUT_CORRECTION);
    else if (rc < 0 && error_size)
        (void)snprintf(error, error_size, "%s", snag_responses_stream_error(stream));
    return rc;
}
