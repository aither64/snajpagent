/* SPDX-License-Identifier: GPL-2.0-only */
#include "protected_turn.h"
#include "base.h"
#include "config.h"
#include "context.h"
#include "irc.h"
#include "json.h"
#include "secret_source.h"
#include "turn.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static const char *
event_id(const json_t *data, const char *key)
{
    const char *value = snag_json_bounded_string(json_object_get(data, key), SNAG_ID_HEX_LEN);
    return value && snag_hex_is_lower(value, SNAG_ID_HEX_LEN) ? value : NULL;
}

static bool
same(const json_t *data, const char *key, const char *value)
{
    const char *text = snag_json_string(data, key);
    return text && strlen(text) == json_string_length(json_object_get(data, key)) &&
        !strcmp(text, value);
}

static bool
cycle_matches(const struct snag_protected_turn *turn, const json_t *data)
{
    uint64_t cycle;
    return turn->response_open && same(data, "turn_id", turn->turn) &&
        same(data, "response_id", turn->response) &&
        snag_json_integer_u64(data, "cycle", &cycle) == 0 && cycle == turn->cycle;
}

static bool
selection_valid(const json_t *data)
{
    return snag_json_bounded_string(json_object_get(data, "provider"),
               SNAG_CONFIG_PROVIDER_NAME_MAX) &&
        snag_json_bounded_string(json_object_get(data, "model"), SNAG_CONFIG_MODEL_MAX - 1u) &&
        snag_json_bounded_string(json_object_get(data, "effort"), SNAG_CONFIG_EFFORT_MAX - 1u);
}

static bool
selection_matches(const json_t *data, const json_t *selected)
{
    return selection_valid(data) &&
        same(data, "provider", snag_json_string(selected, "provider")) &&
        same(data, "model", snag_json_string(selected, "model")) &&
        same(data, "effort", snag_json_string(selected, "effort"));
}

static int
remember_source(json_t **sources, const char *id, uint64_t seq, uint64_t origin, const char *kind,
    const json_t *data)
{
    if (!id) return snag_errno(EBADMSG);
    if (!*sources) *sources = json_object();
    json_t *source = json_pack("{s:I,s:I,s:s,s:O}", "seq", (json_int_t)seq,
        "origin", (json_int_t)origin, "kind", kind, "data", data);
    if (!source) return -1;
    int rc = *sources ? json_object_set(*sources, id, source) : -1;
    json_decref(source);
    return rc;
}

static bool
plain_source(const json_t *data)
{
    const char *text = snag_json_string(data, "text");
    return text && json_string_length(json_object_get(data, "text")) == strlen(text) &&
        !json_object_get(data, "content") && !json_object_get(data, "voice") &&
        !json_is_true(json_object_get(data, "read_only"));
}

static int
track_queue(struct snag_protected_turn *turn, uint64_t seq, const char *type, const json_t *data)
{
    if (!strcmp(type, "future_turn_cancelled")) {
        const json_t *ids = json_object_get(data, "queue_ids");
        size_t i;
        json_t *item;
        json_array_foreach((json_t *)ids, i, item) {
            const char *id = json_string_value(item);
            if (!id || json_object_del(turn->queue, id) < 0) return snag_errno(EBADMSG);
        }
        return i > 0u ? 0 : snag_errno(EBADMSG);
    }
    const char *id = event_id(data, "queue_id");
    const json_t *original = id ? json_object_get(turn->queue, id) : NULL;
    bool edit = !strcmp(type, "future_turn_edited");
    uint64_t origin = seq;
    if (!id || edit != (original != NULL) ||
        (edit && snag_json_integer_u64(original, "origin", &origin) < 0))
        return snag_errno(EBADMSG);
    return remember_source(&turn->queue, id, seq, origin, type, data);
}

static int
add_row(struct snag_protected_turn *turn, uint64_t seq, uint64_t source, const char *id,
    const char *role, const json_t *text)
{
    size_t bytes = json_string_length(text);
    if (!json_is_string(text) || bytes != strlen(json_string_value(text)))
        return snag_errno(ENOTSUP);

    /* Tool effects are checked separately. Keep the earliest fixed markers
     * that fit alongside the user and assistant rows in the v4 receipt. */
    size_t count = json_array_size(turn->items);
    if (count == SNAG_VM_TERMINAL_ROWS) {
        if (!strcmp(role, "tool")) return 0;
        size_t marker = count;
        while (marker && !same(json_array_get(turn->items, marker - 1u), "role", "tool")) {
            --marker;
        }
        if (!marker) return snag_errno(ENOTSUP);
        if (json_array_remove(turn->items, marker - 1u) < 0) return -1;
        if (turn->final_row > marker) --turn->final_row;
    }

    json_t *row = json_pack("{s:I,s:I,s:s,s:s,s:I,s:O}", "seq", (json_int_t)seq, "source",
        (json_int_t)source, "id", id, "role", role, "end", (json_int_t)bytes, "text", text);
    if (!turn->items) turn->items = json_array();
    if (!row) return -1;
    int rc = turn->items ? json_array_append(turn->items, row) : -1;
    json_decref(row);
    return rc;
}

static int
add_event_row(struct snag_protected_turn *turn, uint64_t seq, uint64_t source,
    const char *type, const char *role, const json_t *text)
{
    char id[64];
    int n = snprintf(id, sizeof(id), "event/%" PRIu64 "/%s", source, type);
    return n > 0 && (size_t)n < sizeof(id) ?
        add_row(turn, seq, source, id, role, text) : snag_errno(EOVERFLOW);
}

static int
begin_queued(struct snag_protected_turn *turn, uint64_t seq, const json_t *data)
{
    const char *id = event_id(data, "queue_id");
    const json_t *entry = id ? json_object_get(turn->queue, id) : NULL;
    const json_t *input = json_object_get(entry, "data");
    const char *type = snag_json_string(entry, "kind");
    uint64_t origin, original, source, seen;
    if (!type || !plain_source(input) ||
        snag_json_integer_u64(data, "queue_seq", &original) < 0 ||
        snag_json_integer_u64(entry, "origin", &origin) < 0 || origin != original ||
        snag_json_integer_u64(entry, "seq", &source) < 0 ||
        !json_equal(json_object_get(input, "text"), json_object_get(data, "text")))
        return snag_errno(ENOTSUP);
    const char *key;
    json_t *value;
    json_object_foreach(turn->queue, key, value) {
        (void)key;
        if (snag_json_integer_u64(value, "origin", &seen) < 0 || seen < origin)
            return snag_errno(EBADMSG);
    }
    if (add_event_row(turn, seq, source, type, "user", json_object_get(input, "text")) < 0)
        return -1;
    return json_object_del(turn->queue, id);
}

static int
begin_turn(struct snag_protected_turn *turn, uint64_t seq, const json_t *data)
{
    const char *id = event_id(data, "turn_id");
    const char *kind = snag_json_string(data, "input_kind");
    if (turn->start || !id || !plain_source(data)) return snag_errno(ENOTSUP);
    json_t *primary = json_object_get(data, "config");
    bool subscription = same(primary, "provider", "codex");
    if (selection_valid(primary) && (!turn->mixed || !subscription) &&
        (!turn->direct_subscription || subscription)) {
        turn->primary = json_incref(primary);
    } else if (turn->mixed || turn->direct_subscription) {
        return snag_errno(ENOTSUP);
    }
    if (snag_string_in(kind, "direct")) {
        if (!turn->input || !plain_source(turn->input) ||
            !json_equal(json_object_get(turn->input, "text"), json_object_get(data, "text")))
            return snag_errno(ENOTSUP);
        turn->kind = "direct";
        turn->start = turn->input_seq;
        if (!turn->input_irc && add_event_row(turn, turn->start, turn->start,
                "input_received", "user", json_object_get(turn->input, "text")) < 0)
            return -1;
    } else if (turn->input) {
        return snag_errno(EBADMSG);
    } else if (snag_string_in(kind, "queued")) {
        if (begin_queued(turn, seq, data) < 0) return -1;
        turn->kind = "queued";
        turn->start = seq;
    } else if (snag_string_in(kind, "goal")) {
        turn->kind = "goal";
        turn->start = seq;
    } else {
        return snag_errno(ENOTSUP);
    }
    turn->turn_started = seq;
    memcpy(turn->turn, id, sizeof(turn->turn));
    return 0;
}

static int
consume_steers(struct snag_protected_turn *turn, uint64_t seq, const json_t *data)
{
    const json_t *ids = json_object_get(data, "steering_ids");
    if (!json_is_array(ids)) return snag_errno(EBADMSG);
    size_t i;
    json_t *item;
    json_array_foreach((json_t *)ids, i, item) {
        const char *id = json_string_value(item);
        json_t *entry = id ? json_object_get(turn->steers, id) : NULL;
        const json_t *input = json_object_get(entry, "data");
        const char *type = snag_json_string(entry, "kind");
        uint64_t source;
        if (!type || !plain_source(input) ||
            snag_json_integer_u64(entry, "seq", &source) < 0 || source >= seq)
            return snag_errno(ENOTSUP);
        if (!json_object_get(entry, "consumed")) {
            if ((!strcmp(type, "steering_added") && add_event_row(turn, seq, source, type,
                    "user", json_object_get(input, "text")) < 0) ||
                json_object_set_new(entry, "consumed", json_true()) < 0)
                return -1;
        }
    }
    return 0;
}

static int
remember_irc_source(struct snag_protected_turn *turn, uint64_t seq, const char *type,
    const json_t *data)
{
    struct snag_irc_event event;
    if (snag_irc_event_record_read(type, data, &event) < 0) return -1;
    if (!event.input) return 0;
    if (seq <= turn->last_irc_input || !snag_irc_event_model_visible(&event) ||
        (event.routed && event.route.kind != SNAG_IRC_CHANNEL))
        return snag_errno(ENOTSUP);
    turn->last_irc_input = seq;
    turn->irc_sources.max = SNAG_MAX_IRC_SNAPSHOT;
    return snag_buf_append(&turn->irc_sources, &seq, sizeof(seq));
}

static int
admit_irc_sources(struct snag_protected_turn *turn, const json_t *data)
{
    const json_t *sequences = json_object_get(data, "sequences");
    size_t count = json_array_size(sequences);
    if (!count) return snag_errno(ENOTSUP);
    uint64_t *sources = (uint64_t *)turn->irc_sources.data;
    size_t verified = 0u, kept = 0u;
    size_t length = turn->irc_sources.len / sizeof(*sources);
    for (size_t i = 0u; i < length; ++i) {
        uint64_t seq = sources[i];
        if (verified < count) {
            json_int_t next = json_integer_value(json_array_get(sequences, verified));
            if (next <= 0 || seq > (uint64_t)next) return snag_errno(ENOTSUP);
            if (seq == (uint64_t)next) {
                ++verified;
                continue;
            }
        }
        sources[kept++] = seq;
    }
    if (verified != count) return snag_errno(ENOTSUP);
    turn->irc_sources.len = kept * sizeof(*sources);
    return 0;
}

static int
start_response(struct snag_protected_turn *turn, uint64_t seq, const json_t *data)
{
    const char *id = event_id(data, "response_id");
    const char *hash = snag_json_string(data, "request_sha256");
    uint64_t cycle;
    const char *summary = snag_json_string(data, "compact_id");
    uint64_t irc = 0u;
    if (json_object_get(data, "irc_seq") &&
        (snag_json_integer_u64(data, "irc_seq", &irc) < 0 || irc > turn->last_irc_input))
        return snag_errno(ENOTSUP);
    if (!turn->start || turn->response_open || turn->cancelled || json_object_size(turn->calls) ||
        turn->compact[0] || strcmp(summary ? summary : "", turn->summary) ||
        !id || json_object_get(turn->responses, id) || !same(data, "turn_id", turn->turn) ||
        !hash || !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN) ||
        snag_json_integer_u64(data, "cycle", &cycle) < 0 || cycle != turn->cycle + 1u ||
        consume_steers(turn, seq, data) < 0)
        return snag_errno(ENOTSUP);
    bool primary = turn->primary && selection_matches(data, turn->primary);
    if (turn->direct_subscription && !primary) return snag_errno(ENOTSUP);
    if (turn->mixed && (turn->fallback_dispatched ||
            !(turn->fallback ? selection_matches(data, turn->fallback) : primary))) {
        return snag_errno(ENOTSUP);
    }
    turn->primary_response = primary && !turn->fallback;
    turn->fallback_dispatched = turn->fallback != NULL;
    turn->fallback_failure = 0u;
    if (!turn->responses) turn->responses = json_object();
    if (json_object_set(turn->responses, id, json_true()) < 0) return -1;
    memcpy(turn->response, id, sizeof(turn->response));
    turn->final[0] = '\0';
    turn->final_row = 0u;
    turn->cycle = cycle;
    turn->provider_failed = false;
    turn->sampled = turn->response_open = true;
    return 0;
}

static bool
same_item(const json_t *first, const json_t *second, bool partial)
{
    return json_equal(json_object_get(first, "kind"), json_object_get(second, "kind")) &&
        json_equal(json_object_get(first, "phase"), json_object_get(second, "phase")) &&
        json_equal(json_object_get(first, "provider_item_id"),
            json_object_get(second, "provider_item_id")) &&
        (!partial || json_equal(json_object_get(first, "local_item_id"),
            json_object_get(second, "local_item_id")));
}

static int
response_output(struct snag_protected_turn *turn, const json_t *data)
{
    uint64_t index, offset;
    const json_t *item = json_object_get(data, "item");
    const json_t *text = json_object_get(item, "text");
    if (!cycle_matches(turn, data) || !json_string_length(text) ||
        !snag_string_in(snag_json_string(item, "kind"), "assistant refusal") ||
        snag_json_integer_u64(data, "index", &index) < 0 ||
        snag_json_integer_u64(data, "offset", &offset) < 0 ||
        index >= SNAG_VM_TERMINAL_ROWS || index > json_array_size(turn->fragments))
        return snag_errno(ENOTSUP);
    if (!turn->fragments) turn->fragments = json_array();
    if (!turn->fragments) return -1;
    if (index == json_array_size(turn->fragments))
        return !offset ? json_array_append(turn->fragments, (json_t *)item) : snag_errno(EBADMSG);

    json_t *prior = json_array_get(turn->fragments, (size_t)index);
    const json_t *prefix = json_object_get(prior, "text");
    size_t added = json_string_length(text);
    if (index + 1u != json_array_size(turn->fragments) || !same_item(prior, item, true) ||
        offset != json_string_length(prefix) || offset > SNAG_MAX_PUBLIC_ITEM ||
        added > SNAG_MAX_PUBLIC_ITEM - offset)
        return snag_errno(EBADMSG);
    struct snag_buf bytes = {.max = SNAG_MAX_PUBLIC_ITEM};
    int rc = -1;
    if (snag_buf_append(&bytes, json_string_value(prefix), (size_t)offset) == 0 &&
        snag_buf_append(&bytes, json_string_value(text), added) == 0) {
        json_t *replacement = json_copy(prior);
        if (replacement && json_object_set_new(replacement, "text",
                json_stringn((const char *)bytes.data, bytes.len)) == 0)
            rc = json_array_set(turn->fragments, (size_t)index, replacement);
        json_decref(replacement);
    }
    snag_secret_clear(bytes.data, bytes.len);
    snag_buf_free(&bytes);
    return rc;
}

static int
end_response(struct snag_protected_turn *turn, uint64_t seq, const char *type, const json_t *data)
{
    bool partial = strcmp(type, "response_completed") != 0;
    const json_t *items = json_object_get(data, partial ? "partial_public" : "items");
    if (!cycle_matches(turn, data) || !json_is_array(items)) return snag_errno(EBADMSG);
    if (turn->mixed && !partial) {
        const char *scope = snag_json_string(data, "continuation_scope");
        if (!scope || !same(data, "continuation_scope", scope) ||
            !snag_hex_is_lower(scope, SNAG_SHA256_HEX_LEN)) {
            return snag_errno(ENOTSUP);
        }
    }
    if (partial &&
        !(same(data, "origin", "user") && same(data, "reason", "cancelled") && turn->cancelled) &&
        !(same(data, "origin", "steering") && same(data, "reason", "steered")) &&
        !(same(data, "origin", "user") && same(data, "reason", "control")))
        return snag_errno(ENOTSUP);

    size_t ordinal = 0u, i;
    json_t *item;
    json_array_foreach((json_t *)items, i, item) {
        const char *kind = snag_json_string(item, "kind");
        if (!partial && snag_string_in(kind, "tool_call")) {
            const char *id = snag_json_string(item, "call_id");
            if (!turn->calls) turn->calls = json_object();
            if (!id || !*id || !turn->calls || json_object_get(turn->calls, id) ||
                json_object_set_new(turn->calls, id, json_false()) < 0)
                return snag_errno(EBADMSG);
            /* A topic command can queue without a delivery receipt. */
            if (same(item, "name", "irc_topic")) turn->failure_unsafe = true;
            continue;
        }
        if (!snag_string_in(kind, "assistant refusal")) return snag_errno(ENOTSUP);
        const json_t *fragment = json_array_get(turn->fragments, ordinal);
        const json_t *prefix = json_object_get(fragment, "text");
        const json_t *text = json_object_get(item, "text");
        size_t covered = json_string_length(prefix), bytes = json_string_length(text);
        if (!json_is_string(text) || bytes > SNAG_MAX_PUBLIC_ITEM ||
            (partial && (!fragment || covered != bytes)) ||
            (fragment && (!same_item(fragment, item, partial) || covered > bytes ||
                memcmp(json_string_value(prefix), json_string_value(text), covered))))
            return snag_errno(EBADMSG);
        char id[SNAG_ID_HEX_LEN + 24u];
        snprintf(id, sizeof(id), "%s/%zu", turn->response, ordinal++);
        if (add_row(turn, seq, seq, id, "assistant", text) < 0) return -1;
        if (!partial && same(item, "phase", "final_answer")) {
            const char *local = event_id(item, "local_item_id");
            if (!local || turn->final[0]) return snag_errno(EBADMSG);
            memcpy(turn->final, local, sizeof(turn->final));
            if (!strcmp(kind, "assistant")) turn->final_row = json_array_size(turn->items);
        }
    }
    if (ordinal < json_array_size(turn->fragments)) return snag_errno(EBADMSG);
    if (ordinal || partial) turn->failure_unsafe = true;
    json_decref(turn->fragments);
    turn->fragments = NULL;
    turn->response_open = false;
    if (!partial && turn->primary_response && !turn->final[0] &&
        json_object_size(turn->calls)) {
        ++turn->completed_tool_cycles;
    }
    return 0;
}

static int
tool_event(struct snag_protected_turn *turn, uint64_t seq, const char *type, const json_t *data)
{
    const char *id = snag_json_string(data, "call_id");
    const json_t *call = id ? json_object_get(turn->calls, id) : NULL;
    bool start = !strcmp(type, "tool_started");
    if (!call || turn->response_open || !same(data, "turn_id", turn->turn))
        return snag_errno(ENOTSUP);
    if (start) {
        if (!json_is_false(call) || json_object_set_new(turn->calls, id, json_true()) < 0)
            return snag_errno(EBADMSG);
    } else {
        const json_t *result = json_object_get(data, "result");
        if ((!json_is_true(call) && !same(result, "status", "not_run")) ||
            same(result, "status", "outcome_unknown") || json_object_del(turn->calls, id) < 0)
            return snag_errno(EBADMSG);
        /* A yielded process outlives its call. This reducer does not track its handle. */
        if (same(result, "status", "running")) turn->unsettled_process = true;
    }
    json_t *label = json_string(start ? "Tool started" : "Tool finished");
    int rc = label ? add_event_row(turn, seq, seq, type, "tool", label) : -1;
    json_decref(label);
    return rc;
}

static int
empty_failed_response(struct snag_protected_turn *turn, uint64_t seq, const char *type,
    const json_t *data)
{
    if (!cycle_matches(turn, data) || json_array_size(turn->fragments) ||
        json_array_size(json_object_get(data, "partial_public")) || turn->cancelled ||
        (!strcmp(type, "response_failed") &&
            (!same(data, "class", "provider") ||
                !json_is_false(json_object_get(data, "policy_stopped")) ||
                !json_is_false(json_object_get(data, "new_input")) ||
                json_object_get(data, "policy"))))
        return snag_errno(ENOTSUP);
    if (turn->primary_response && !strcmp(type, "response_failed")) {
        uint64_t retries, attempts;
        if (json_is_array(json_object_get(data, "partial_public")) &&
            snag_json_integer_u64(data, "retry_count", &retries) == 0 && !retries &&
            snag_json_integer_u64(data, "turn_retry_attempts", &attempts) == 0 && attempts == 1u) {
            turn->fallback_failure = seq;
        }
    }
    turn->response_open = false;
    turn->provider_failed = !strcmp(type, "response_failed") &&
        json_is_array(json_object_get(data, "partial_public"));
    return 0;
}

static void
fallback_reset(struct snag_protected_turn *turn)
{
    json_decref(turn->fallback);
    turn->fallback = NULL;
    turn->fallback_dispatched = false;
    turn->provider_failed = false;
}

static int
fallback_started(struct snag_protected_turn *turn, uint64_t seq, const json_t *data)
{
    if (turn->direct_subscription) return snag_errno(ENOTSUP);
    /* The managed writer emits this event after checking structured availability. */
    if (!turn->fallback_failure || turn->fallback_failure != seq - 1u ||
        !turn->primary || turn->fallback || turn->response_open || turn->cancelled ||
        !same(data, "turn_id", turn->turn) || !selection_valid(data) ||
        !same(data, "provider", "codex")) {
        if (turn->mixed) return snag_errno(ENOTSUP);
        fallback_reset(turn);
        return 0;
    }
    turn->fallback = json_incref((json_t *)data);
    turn->fallback_failure = 0u;
    turn->provider_failed = false;
    return 0;
}

static int
fallback_return(struct snag_protected_turn *turn, const json_t *data)
{
    if (turn->direct_subscription) return snag_errno(ENOTSUP);
    if (turn->mixed && (!turn->primary || !turn->fallback_dispatched || !turn->fallback ||
            turn->response_open || !same(data, "turn_id", turn->turn) ||
            !same(data, "old_provider", snag_json_string(turn->fallback, "provider")) ||
            !same(data, "old_model", snag_json_string(turn->fallback, "model")) ||
            !same(data, "old_effort", snag_json_string(turn->fallback, "effort")) ||
            !same(data, "new_effort", snag_json_string(turn->primary, "effort")))) {
        return snag_errno(ENOTSUP);
    }
    fallback_reset(turn);
    return 0;
}

static int
compact_event(struct snag_protected_turn *turn, uint64_t seq, const char *type, const json_t *data)
{
    const char *id = event_id(data, "compact_id");
    if (!id || turn->response_open || json_object_size(turn->calls)) return snag_errno(ENOTSUP);
    if (!strcmp(type, "compaction_started")) {
        const char *old = snag_json_string(data, "predecessor_compact_id");
        const char *source = snag_json_string(data, "source_sha256");
        const char *scope = snag_json_string(data, "continuation_scope");
        uint64_t through;
        if ((turn->mixed && turn->fallback) || turn->compact[0] ||
            strcmp(old ? old : "", turn->summary) ||
            !source || !snag_hex_is_lower(source, SNAG_SHA256_HEX_LEN) ||
            !scope || !snag_hex_is_lower(scope, SNAG_SHA256_HEX_LEN) ||
            snag_json_integer_u64(data, "source_seq", &through) < 0 ||
            !through || through >= seq ||
            (!turn->last_close && (!turn->turn_started || through < turn->turn_started)))
            return snag_errno(ENOTSUP);
        memcpy(turn->compact, id, sizeof(turn->compact));
        memcpy(turn->compact_source, source, sizeof(turn->compact_source));
        memcpy(turn->compact_scope, scope, sizeof(turn->compact_scope));
        if (turn->fallback) fallback_reset(turn);
        return 0;
    }
    if (strcmp(turn->compact, id)) return snag_errno(EBADMSG);
    if (!strcmp(type, "compaction_completed")) {
        const char *output = snag_json_string(data, "output_sha256");
        char hash[SNAG_SHA256_HEX_LEN + 1u];
        if (!same(data, "source_sha256", turn->compact_source) ||
            !same(data, "continuation_scope", turn->compact_scope) ||
            !output || !snag_hex_is_lower(output, SNAG_SHA256_HEX_LEN) ||
            snag_json_digest_bounded(json_object_get(data, "output"),
                SNAG_CONTEXT_MAX_COMPACT, hash, NULL) < 0 || strcmp(hash, output))
            return snag_errno(EBADMSG);
        memcpy(turn->summary, turn->compact, sizeof(turn->summary));
    }
    turn->compact[0] = turn->compact_source[0] = turn->compact_scope[0] = '\0';
    return 0;
}

bool
snag_protected_turn_can_withdraw_subscription(const struct snag_protected_turn *turn)
{
    /* A new response advances cycle before it can count as a settled tool cycle. */
    return turn->input && turn->start && !turn->cancelled && !turn->fallback &&
        !turn->response_open && !turn->compact[0] && !turn->final[0] &&
        !turn->unsettled_process &&
        !json_object_size(turn->calls) && turn->cycle == turn->completed_tool_cycles &&
        same(turn->primary, "provider", "codex");
}

static int
close_turn(struct snag_protected_turn *turn, uint64_t seq, const char *type, const json_t *data)
{
    if (!turn->start || turn->response_open || turn->compact[0] ||
        json_object_size(turn->calls) || !same(data, "turn_id", turn->turn))
        return snag_errno(ENOTSUP);
    bool pending_fallback = turn->fallback && !turn->fallback_dispatched;
    bool unsent = !strcmp(type, "turn_interrupted") &&
        snag_json_exact_keys(data, "origin reason turn_id") &&
        same(data, "origin", "recovery") && same(data, "reason", "cancelled") &&
        snag_protected_turn_can_withdraw_subscription(turn);
    if (!turn->sampled && !unsent) return snag_errno(ENOTSUP);
    if (!strcmp(type, "turn_interrupted")) {
        /* Missing entitlement can withdraw a qualified fallback before it sends a response. */
        bool user = turn->cancelled && same(data, "origin", "user");
        bool withdrawn = pending_fallback && !turn->cancelled && same(data, "origin", "recovery");
        if (!(user || withdrawn || unsent) || !same(data, "reason", "cancelled"))
            return snag_errno(ENOTSUP);
        turn->outcome = "turn_interrupted";
    } else if (turn->mixed && pending_fallback) {
        return snag_errno(ENOTSUP);
    } else if (!strcmp(type, "turn_completed_silent")) {
        if (turn->cancelled || turn->final[0] || !same(data, "response_id", turn->response))
            return snag_errno(ENOTSUP);
        turn->outcome = "turn_completed_silent";
    } else {
        if (turn->cancelled || !turn->final[0] || !same(data, "final_item_id", turn->final) ||
            !same(data, "final_response_id", turn->response))
            return snag_errno(ENOTSUP);
        turn->outcome = "turn_completed";
    }
    turn->last_close = seq;
    return 0;
}

int
snag_protected_turn_fail(struct snag_protected_turn *turn, uint64_t seq, const json_t *data)
{
    if (turn->outcome || !same(data, "class", "provider") || !turn->provider_failed ||
        turn->failure_unsafe || !snag_string_in(turn->kind, "direct") || turn->cancelled ||
        turn->direct_subscription || same(turn->primary, "provider", "codex") ||
        (!turn->primary_response && !turn->fallback_dispatched) ||
        (turn->fallback && !turn->fallback_dispatched) || turn->unsettled_process ||
        turn->final[0] || turn->response_open || turn->compact[0] ||
        json_object_size(turn->calls) || json_object_size(turn->steers) ||
        !same(data, "turn_id", turn->turn) ||
        turn->last_irc_input >= turn->input_seq)
        return snag_errno(ENOTSUP);
    turn->outcome = "turn_failed";
    turn->last_close = seq;
    return 0;
}

int
snag_protected_turn_event(struct snag_protected_turn *turn, uint64_t seq, const char *type,
    const json_t *data)
{
    if (turn->outcome) return snag_errno(ENOTSUP);
    if (snag_string_in(type, "compaction_started compaction_interrupted compaction_completed")) {
        turn->provider_failed = false;
        if (turn->start) turn->failure_unsafe = true;
        return compact_event(turn, seq, type, data);
    }
    if (!strcmp(type, "session_forked")) {
        if (seq != 2u || turn->last_close) return snag_errno(EBADMSG);
        turn->last_close = seq;
        return 0;
    }
    if (snag_string_in(type, "future_turn_queued future_turn_edited future_turn_cancelled"))
        return track_queue(turn, seq, type, data);
    if (snag_string_in(type, "irc_event irc_event_v2"))
        return remember_irc_source(turn, seq, type, data);
    bool irc = !strcmp(type, "irc_admitted");
    if (irc && admit_irc_sources(turn, data) < 0) return -1;
    const json_t *input = irc ? json_object_get(data, "input") :
        !strcmp(type, "input_received") ? data : NULL;
    if (input) {
        if (turn->input || turn->start || !plain_source(input) ||
            json_object_get(input, "origin"))
            return snag_errno(ENOTSUP);
        turn->input_irc = input != data;
        turn->input = json_incref((json_t *)input);
        turn->input_seq = seq;
        return 0;
    }
    const json_t *steer = irc ? json_object_get(data, "steering") :
        !strcmp(type, "steering_added") ? data : NULL;
    if (steer || !strcmp(type, "irc_reply_reminder")) {
        if (!steer) steer = data;
        const char *id = event_id(steer, "steering_id");
        if (!id || json_object_get(turn->steers, id)) return snag_errno(EBADMSG);
        return remember_source(&turn->steers, id, seq, seq, irc ? type :
            !strcmp(type, "irc_reply_reminder") ? type : "steering_added", steer);
    }
    if (!strcmp(type, "input_cancelled") && !turn->start) {
        json_decref(turn->input);
        turn->input = NULL;
        turn->input_seq = 0u;
        return 0;
    }
    if (!strcmp(type, "turn_started")) return begin_turn(turn, seq, data);
    if (!strcmp(type, "turn_fallback_started")) return fallback_started(turn, seq, data);
    if (!strcmp(type, "turn_model_changed")) return fallback_return(turn, data);
    if (!strcmp(type, "response_started")) return start_response(turn, seq, data);
    if (!strcmp(type, "response_output")) return response_output(turn, data);
    if (snag_string_in(type, "hosted_search_started hosted_search_finished")) {
        /* The native store validates the payload. It belongs to the currently
         * open response and contributes no protected rows or local calls. */
        if (!turn->response_open || !same(data, "turn_id", turn->turn))
            return snag_errno(ENOTSUP);
        turn->failure_unsafe = true;
        return 0;
    }
    if (snag_string_in(type, "response_completed response_interrupted"))
        return end_response(turn, seq, type, data);
    if (snag_string_in(type, "response_failed response_capacity_rejected"))
        return empty_failed_response(turn, seq, type, data);
    if (snag_string_in(type, "tool_started tool_finished"))
        return tool_event(turn, seq, type, data);
    if (!strcmp(type, "process_closed")) {
        if (same(json_object_get(data, "result"), "status", "outcome_unknown"))
            turn->unsettled_process = turn->unknown_process_outcome = true;
        return 0;
    }
    if (!strcmp(type, "turn_cancel_requested") && turn->start && !turn->cancelled &&
        same(data, "turn_id", turn->turn)) {
        turn->cancelled = true;
        return 0;
    }
    if (!strcmp(type, "turn_recovery")) turn->provider_failed = false;
    if (snag_string_in(type, "turn_completed turn_completed_silent turn_interrupted"))
        return close_turn(turn, seq, type, data);
    if (snag_string_in(type,
            "session_created session_named session_options session_checkpoint "
            "cwd_changed banner_updated model_selection_changed effort_changed "
            "context_selection_changed command_shell_changed service_tier_changed "
            "fallback_changed control_requested control_started control_finished "
            "input_admitted steering_updated steering_deferred future_queue_state "
            "goal_started goal_replaced goal_reworded goal_lock_changed goal_paused goal_blocked "
            "goal_completed goal_resumed goal_cancelled goal_blocked_wait_for retry_auto_changed "
            "turn_yield_requested turn_recovery process_output "
            "irc_snapshot irc_admitted irc_sleep_set irc_sleep_woke rule_log "
            "rule_transform"))
        return 0;
    return snag_errno(ENOTSUP);
}

void
snag_protected_turn_close(struct snag_protected_turn *turn)
{
    json_decref(turn->queue);
    json_decref(turn->steers);
    json_decref(turn->items);
    json_decref(turn->calls);
    json_decref(turn->fragments);
    json_decref(turn->input);
    json_decref(turn->responses);
    json_decref(turn->primary);
    json_decref(turn->fallback);
    snag_buf_free(&turn->irc_sources);
    *turn = (struct snag_protected_turn){0};
}

void
snag_protected_turn_advance(struct snag_protected_turn *turn)
{
    json_t *steers = NULL;
    if (turn->outcome && strcmp(turn->outcome, "turn_interrupted")) {
        steers = turn->steers;
        const char *id;
        json_t *source;
        void *next;
        json_object_foreach_safe(steers, next, id, source) {
            if (json_object_get(source, "consumed")) json_object_del(steers, id);
        }
    } else {
        json_decref(turn->steers);
    }
    char summary[SNAG_ID_HEX_LEN + 1u];
    memcpy(summary, turn->summary, sizeof(summary));
    uint64_t last_close = turn->last_close;
    json_t *queue = turn->queue;
    struct snag_buf irc_sources = turn->irc_sources;
    uint64_t last_irc_input = turn->last_irc_input;
    bool mixed = turn->mixed;
    bool subscription = turn->direct_subscription;
    turn->queue = turn->steers = NULL;
    turn->irc_sources = (struct snag_buf){0};
    snag_protected_turn_close(turn);
    turn->queue = queue;
    turn->steers = steers;
    turn->irc_sources = irc_sources;
    turn->last_irc_input = last_irc_input;
    turn->last_close = last_close;
    turn->mixed = mixed;
    turn->direct_subscription = subscription;
    memcpy(turn->summary, summary, sizeof(turn->summary));
}

static json_t *
protected_row(json_t *item, const struct snag_wire_secrets *literals,
    const size_t *private_caption, uint64_t deadline)
{
    const json_t *text = json_object_get(item, "text");
    const char *value = json_string_value(text);
    size_t length = json_string_length(text);
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    int rc = private_caption ?
        snag_vm_private_caption(&preview, value, length, *private_caption, literals, deadline) :
        snag_vm_terminal_preview(&preview, value, length, literals, deadline);
    json_t *row = rc < 0 ? NULL : json_copy(item);
    if (row && ((same(item, "role", "tool") && (preview.len != length ||
            memcmp(preview.data, value, preview.len))) ||
            json_object_set_new(row, "text",
                json_stringn(preview.data ? (const char *)preview.data : "", preview.len)) < 0)) {
        json_decref(row);
        row = NULL;
    }
    snag_buf_free(&preview);
    return row;
}

json_t *
snag_protected_turn_user_row(const struct snag_protected_turn *turn,
    const struct snag_wire_secrets *literals, uint64_t deadline)
{
    json_t *item = json_array_get(turn->items, 0u);
    if (!turn->start || turn->outcome || !turn->input_seq || turn->input_irc ||
        !same(item, "role", "user")) return NULL;
    json_t *masked = protected_row(item, literals, NULL, deadline);
    if (!masked) return NULL;
    json_t *row = json_pack("{s:O,s:s,s:O}", "id", json_object_get(masked, "id"),
        "role", "user", "text", json_object_get(masked, "text"));
    json_decref(masked);
    return row;
}

json_t *
snag_protected_turn_rows(const struct snag_protected_turn *turn,
    const struct snag_wire_secrets *literals, const size_t *private_caption, uint64_t deadline)
{
    if (!turn->outcome || !literals ||
        (private_caption && (!turn->input_seq ||
            !same(json_array_get(turn->items, 0u), "role", "user"))))
        return NULL;
    json_t *rows = json_array();
    if (!rows) return NULL;
    size_t i;
    json_t *item;
    json_array_foreach(turn->items, i, item) {
        json_t *row = protected_row(item, literals, i ? NULL : private_caption, deadline);
        if (!row || json_array_append_new(rows, row) < 0) {
            json_decref(rows);
            return NULL;
        }
    }
    return rows;
}

bool
snag_protected_turn_rows_match(const struct snag_protected_turn *turn, const json_t *rows,
    bool private_input)
{
    if (!turn->outcome || !json_is_array(rows) ||
        json_array_size(rows) != json_array_size(turn->items))
        return false;
    size_t i;
    json_t *item;
    json_array_foreach((json_t *)rows, i, item) {
        const json_t *expected = json_array_get(turn->items, i);
        const json_t *text = json_object_get(item, "text");
        const char *value = json_string_value(text);
        if (!snag_json_exact_keys(item, "seq source id role end text") || !value ||
            json_string_length(text) > SNAG_VM_PREVIEW_BYTES ||
            (!*value && same(expected, "role", "user") && !(private_input && !i)) ||
            strlen(value) != json_string_length(text) ||
            !snag_utf8_valid((const unsigned char *)value, strlen(value), true) ||
            (same(expected, "role", "tool") &&
                !json_equal(text, json_object_get(expected, "text"))))
            return false;
        static const char *const keys[] = {"seq", "source", "id", "role", "end"};
        for (size_t k = 0u; k < sizeof(keys) / sizeof(*keys); ++k) {
            if (!json_equal(json_object_get(item, keys[k]), json_object_get(expected, keys[k])))
                return false;
        }
    }
    return true;
}
