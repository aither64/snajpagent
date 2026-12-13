/* SPDX-License-Identifier: GPL-2.0-only */
#include "store_internal.h"
#include "base.h"
#include "fs.h"
#include "irc.h"
#include "json.h"
#include "snajpagent.h"
#include "skills.h"
#include "work_context.h"
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* A private, replaceable recovery accelerator. The journal is still the record.
 * Checkpoints are trusted only up to their own offset; the suffix is replayed
 * and verified against the stored chain head. Never serialize C pointers. */
enum checkpoint_kind { CK_TEXT, CK_UNSIGNED, CK_BOOLEAN };
struct checkpoint_field { const char *name; size_t offset, width; enum checkpoint_kind kind; };
#define S(T, f) {#f, offsetof(T, f), sizeof(((T *)0)->f), CK_TEXT}
#define U(T, f) {#f, offsetof(T, f), sizeof(((T *)0)->f), CK_UNSIGNED}
#define B(T, f) {#f, offsetof(T, f), sizeof(((T *)0)->f), CK_BOOLEAN}
#define COUNT(x) (sizeof(x) / sizeof((x)[0]))
static const struct checkpoint_field session_fields[] = {
    S(struct snag_session, id),
    S(struct snag_session, prev_sha256),
    S(struct snag_session, active_turn_id),
    S(struct snag_session, active_response_id),
    S(struct snag_session, final_item_id),
    S(struct snag_session, final_response_id),
    S(struct snag_session, compact_id),
    S(struct snag_session, active_compact_id),
    S(struct snag_session, active_compact_source_sha256),
    S(struct snag_session, active_compact_scope),
    S(struct snag_session, default_provider),
    S(struct snag_session, goal_id),
    S(struct snag_session, goal_parent_id),
    S(struct snag_session, timer_id),
    S(struct snag_session, default_model),
    S(struct snag_session, active_turn_model),
    S(struct snag_session, active_turn_provider),
    S(struct snag_session, active_turn_effort),
    S(struct snag_session, capacity_ceiling_provider),
    S(struct snag_session, capacity_ceiling_model),
    S(struct snag_session, capacity_ceiling_source_sha256),
    S(struct snag_session, default_effort),
    S(struct snag_session, fallback_model),
    B(struct snag_session, turn_fallback_used),
    B(struct snag_session, turn_fallback_active),
    U(struct snag_session, turn_fallback_context.mode),
    U(struct snag_session, turn_fallback_context.tokens),
    S(struct snag_session, command_shell),
    S(struct snag_session, trash_name),
    S(struct snag_session, compact_scope),
    S(struct snag_session, context_rebase_turn_id),
    U(struct snag_session, irc_received_seq),
    U(struct snag_session, irc_consumed_seq),
    U(struct snag_session, response_irc_seq),
    U(struct snag_session, irc_message_count),
    U(struct snag_session, irc_sleep_until_ms),
    U(struct snag_session, irc_sleep_start_count),
    U(struct snag_session, irc_sleep_messages),
    U(struct snag_session, irc_compact_updates),
    U(struct snag_session, irc_admitted_count),
    U(struct snag_session, irc_compact_count),
    U(struct snag_session, irc_compact_seq),
    U(struct snag_session, irc_summary_seq),
    U(struct snag_session, max_parallel_commands),
    U(struct snag_session, default_yield_ms),
    U(struct snag_session, max_wait_ms),
    U(struct snag_session, default_timeout_ms),
    U(struct snag_session, max_timeout_ms),
    U(struct snag_session, tool_output_bytes),
    U(struct snag_session, output_cache_bytes),
    U(struct snag_session, context_mode),
    U(struct snag_session, context_tokens),
    U(struct snag_session, response_public_bytes),
    U(struct snag_session, log_end),
    U(struct snag_session, next_seq),
    U(struct snag_session, checkpoint_offset),
    U(struct snag_session, checkpoint_seq),
    U(struct snag_session, format_version),
    U(struct snag_session, turn_count),
    U(struct snag_session, last_time_ms),
    U(struct snag_session, compact_seq),
    U(struct snag_session, context_rebase_seq),
    U(struct snag_session, active_compact_source_seq),
    U(struct snag_session, capacity_ceiling_input_tokens),
    U(struct snag_session, input_received_ms),
    U(struct snag_session, input_first_context_ms),
    U(struct snag_session, recovery_count),
    U(struct snag_session, goal_revision),
    U(struct snag_session, goal_turn_count),
    U(struct snag_session, timer_due_ms),
    U(struct snag_session, pending_steering_bytes),
    U(struct snag_session, pending_queue_bytes),
    U(struct snag_session, active_cycle),
    U(struct snag_session, turn_retry_attempts),
    U(struct snag_session, turn_retry_limit),
    U(struct snag_session, response_outcome),
    U(struct snag_session, pending_controls),
    U(struct snag_session, started_controls),
    U(struct snag_session, compact_control_source_seq),
    U(struct snag_session, policy_stopped),
    U(struct snag_session, response_terminal),
    U(struct snag_session, goal_status),
    B(struct snag_session, parallel_tool_calls),
    B(struct snag_session, context_rebase_has_new_results),
    B(struct snag_session, legacy_journal),
    B(struct snag_session, compact_control_image_boundary),
    B(struct snag_session, queue_armed),
    B(struct snag_session, active_turn),
    B(struct snag_session, last_turn_failed),
    B(struct snag_session, retry_read_only),
    B(struct snag_session, active_read_only),
    B(struct snag_session, active_queued),
    B(struct snag_session, active_goal),
    B(struct snag_session, cancel_requested),
    B(struct snag_session, response_handoff),
    B(struct snag_session, delete_requested),
    B(struct snag_session, response_open),
    B(struct snag_session, response_complete),
    B(struct snag_session, irc_reply_reminded),
    B(struct snag_session, output_correction_used),
    B(struct snag_session, steering_deferred),
    B(struct snag_session, goal_locked),
    B(struct snag_session, capacity_ceiling_valid),
};
static const struct checkpoint_field voice_history_fields[] = {
    S(struct snag_voice_history_root, transfer_id),
    S(struct snag_voice_history_root, begin.prev_sha256),
    U(struct snag_voice_history_root, begin.offset),
    U(struct snag_voice_history_root, begin.next_seq),
    U(struct snag_voice_history_root, adopted_seq),
};
static const struct checkpoint_field observation_fields[] = {
    S(struct snag_input_observation, provider),
    S(struct snag_input_observation, model),
    S(struct snag_input_observation, effort),
    S(struct snag_input_observation, compact_id),
    S(struct snag_input_observation, provider_source_sha256),
    S(struct snag_input_observation, model_input_sha256),
    S(struct snag_input_observation, request_input_sha256),
    S(struct snag_input_observation, request_sha256),
    U(struct snag_input_observation, model_input_bytes),
    U(struct snag_input_observation, request_input_bytes),
    U(struct snag_input_observation, request_input_count),
    U(struct snag_input_observation, input_tokens),
    U(struct snag_input_observation, requested_output_tokens),
    B(struct snag_input_observation, valid),
};
static const struct checkpoint_field usage_fields[] = {
    U(struct snag_usage_totals, responses),
    U(struct snag_usage_totals, input_tokens),
    U(struct snag_usage_totals, cached_input_tokens),
    U(struct snag_usage_totals, uncached_input_tokens),
    U(struct snag_usage_totals, output_tokens),
    U(struct snag_usage_totals, reasoning_tokens),
    U(struct snag_usage_totals, total_tokens),
    B(struct snag_usage_totals, cached_seen),
};
static const struct checkpoint_field process_fields[] = {
    S(struct snag_process_state, handle),
    S(struct snag_process_state, command),
    S(struct snag_process_state, workdir),
    S(struct snag_process_state, log_hash),
    U(struct snag_process_state, input_accepted),
    U(struct snag_process_state, input_written),
    U(struct snag_process_state, input_pending),
    U(struct snag_process_state, log_offset),
    U(struct snag_process_state, log_seq),
    B(struct snag_process_state, ready),
    B(struct snag_process_state, draining),
};
static const struct checkpoint_field call_fields[] = {
    S(struct snag_pending_call, call_id),
    S(struct snag_pending_call, action_sha256),
    S(struct snag_pending_call, tool_name),
    S(struct snag_pending_call, process_handle),
    S(struct snag_pending_call, command),
    S(struct snag_pending_call, workdir),
    B(struct snag_pending_call, started),
    B(struct snag_pending_call, finished),
};
static const struct checkpoint_field steering_fields[] = {
    S(struct snag_pending_steering, steering_id),
    U(struct snag_pending_steering, seq),
    U(struct snag_pending_steering, received_ms),
    U(struct snag_pending_steering, first_context_ms),
};
static const struct checkpoint_field queue_fields[] = {
    S(struct snag_queued_turn, queue_id),
    U(struct snag_queued_turn, seq),
    U(struct snag_queued_turn, received_ms),
    U(struct snag_queued_turn, first_context_ms),
    B(struct snag_queued_turn, read_only),
};

static json_t *
encode_fields(const void *source, const struct checkpoint_field *fields, size_t count)
{
    json_t *out = json_object();
    if (!out) return NULL;
    for (size_t i = 0; i < count; ++i) {
        const struct checkpoint_field *f = &fields[i];
        const unsigned char *p = (const unsigned char *)source + f->offset;
        uint64_t n = 0;
        json_t *item = NULL;
        if (f->kind == CK_TEXT) {
            const unsigned char *end = memchr(p, '\0', f->width);
            if (!end) goto fail;
            item = json_stringn((const char *)p, (size_t)(end - p));
        } else if (f->kind == CK_BOOLEAN) {
            bool value;
            memcpy(&value, p, sizeof(value));
            item = json_boolean(value);
        } else {
            if (f->width == sizeof(uint64_t)) memcpy(&n, p, f->width);
            else if (f->width == sizeof(uint32_t)) { uint32_t v; memcpy(&v, p, sizeof(v)); n = v; }
            else if (f->width == sizeof(unsigned int)) {
                unsigned int v;
                memcpy(&v, p, sizeof(v));
                n = v;
            }
            else goto fail;
            if (n > INT64_MAX) goto fail;
            item = json_integer((json_int_t)n);
        }
        if (!item || json_object_set_new(out, f->name, item) < 0) goto fail;
    }
    return out;
fail:
    json_decref(out);
    return NULL;
}
static int
decode_fields(const json_t *source, void *target,
              const struct checkpoint_field *fields, size_t count)
{
    if (!json_is_object(source)) return -1;
    for (size_t i = 0; i < count; ++i) {
        const struct checkpoint_field *f = &fields[i];
        unsigned char *p = (unsigned char *)target + f->offset;
        const json_t *value = json_object_get(source, f->name);
        /* These optional counters were added after checkpoint v1. */
        if (!value && snag_string_in(f->name,
                "irc_message_count irc_sleep_until_ms irc_sleep_start_count irc_sleep_messages "
                "irc_compact_updates irc_admitted_count irc_compact_count "
                "irc_compact_seq irc_summary_seq fallback_model turn_fallback_used "
                "turn_fallback_active turn_fallback_context.mode turn_fallback_context.tokens"))
            continue;
        if (f->kind == CK_TEXT) {
            const char *text = json_string_value(value);
            if (!text || json_string_length(value) >= f->width ||
                strlen(text) != json_string_length(value)) return -1;
            memcpy(p, text, json_string_length(value) + 1u);
        } else if (f->kind == CK_BOOLEAN) {
            bool b;
            if (!json_is_boolean(value)) return -1;
            b = json_is_true(value);
            memcpy(p, &b, sizeof(b));
        } else {
            uint64_t n;
            if (!json_is_integer(value) || json_integer_value(value) < 0) return -1;
            n = (uint64_t)json_integer_value(value);
            if (f->width == sizeof(uint64_t)) memcpy(p, &n, f->width);
            else if (f->width == sizeof(uint32_t) && n <= UINT32_MAX) {
                uint32_t v = (uint32_t)n; memcpy(p, &v, sizeof(v));
            } else if (f->width == sizeof(unsigned int) && n <= UINT_MAX) {
                unsigned int v = (unsigned int)n; memcpy(p, &v, sizeof(v));
            } else return -1;
        }
    }
    return 0;
}

static int
set_item(json_t *object, const char *key, json_t *value)
{
    if (!value) return -1;
    return json_object_set_new(object, key, value);
}

static json_t *
encode_array(const void *items, size_t count, size_t width,
             const struct checkpoint_field *fields, size_t nfields)
{
    json_t *array = json_array();
    if (!array) return NULL;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char *entry = (const unsigned char *)items + i * width;
        json_t *object = encode_fields(entry, fields, nfields);
        if (!object || json_array_append_new(array, object) < 0) goto fail;
    }
    return array;
fail:
    json_decref(array);
    return NULL;
}

static int
decode_array(const json_t *array, void **out, size_t *count, size_t width,
             const struct checkpoint_field *fields, size_t nfields)
{
    if (!json_is_array(array) || json_array_size(array) > SIZE_MAX / width) return -1;
    size_t n = json_array_size(array);
    void *result = calloc(n ? n : 1u, width);
    if (!result) return -1;
    for (size_t i = 0; i < n; ++i) {
        if (decode_fields(json_array_get(array, i), (unsigned char *)result + i * width,
                          fields, nfields) < 0) { free(result); return -1; }
    }
    *out = result;
    *count = n;
    return 0;
}

static json_t *
encode_state(const struct snag_session *s)
{
    json_t *out = encode_fields(s, session_fields, COUNT(session_fields));
    if (!out) return NULL;
#define PUT(k, v) do { if (set_item(out, k, v) < 0) goto fail; } while (0)
#define OBS(f) PUT(#f, encode_fields(&s->f, observation_fields, COUNT(observation_fields)))
    OBS(active_accounting); OBS(usage_anchor); OBS(context_meter); OBS(capacity_rejection);
#undef OBS
    PUT("usage_totals", encode_fields(&s->usage_totals, usage_fields, COUNT(usage_fields)));
    PUT("voice_history", encode_fields(&s->voice_history,
        voice_history_fields, COUNT(voice_history_fields)));
    json_t *controls = json_array();
    if (!controls) goto fail;
    for (size_t i = 0; i < COUNT(s->control_seq); ++i)
        if (s->control_seq[i] > INT64_MAX ||
            json_array_append_new(controls, json_integer((json_int_t)s->control_seq[i])) < 0) {
            json_decref(controls); goto fail;
        }
    PUT("control_seq", controls);
    json_t *processes = encode_array(s->processes, s->process_count,
        sizeof(*s->processes), process_fields, COUNT(process_fields));
    if (!processes) goto fail;
    for (size_t i = 0; i < s->process_count; ++i) {
        json_t *item = json_array_get(processes, i);
        json_t *output = json_pack("[I,I]", (json_int_t)s->processes[i].output_bytes[0],
            (json_int_t)s->processes[i].output_bytes[1]);
        json_t *collected = json_pack("[I,I]", (json_int_t)s->processes[i].collected_bytes[0],
            (json_int_t)s->processes[i].collected_bytes[1]);
        if (set_item(item, "output_bytes", output) < 0 ||
            set_item(item, "collected_bytes", collected) < 0) { json_decref(processes); goto fail; }
    }
    PUT("processes", processes);
    PUT("pending_calls", encode_array(s->pending_calls, s->pending_call_count,
        sizeof(*s->pending_calls), call_fields, COUNT(call_fields)));
    json_t *steering = encode_array(s->pending_steering, s->pending_steering_count,
        sizeof(*s->pending_steering), steering_fields, COUNT(steering_fields));
    if (!steering) goto fail;
    for (size_t i = 0; i < s->pending_steering_count; ++i) {
        if (set_item(json_array_get(steering, i), "content",
                     s->pending_steering[i].content ?
                     json_incref(s->pending_steering[i].content) : json_null()) < 0) {
            json_decref(steering); goto fail;
        }
    }
    PUT("pending_steering", steering);
    json_t *queue = encode_array(s->pending_queue, s->pending_queue_count,
        sizeof(*s->pending_queue), queue_fields, COUNT(queue_fields));
    if (!queue) goto fail;
    for (size_t i = 0; i < s->pending_queue_count; ++i) {
        if (set_item(json_array_get(queue, i), "content",
                     s->pending_queue[i].content ?
                     json_incref(s->pending_queue[i].content) : json_null()) < 0) {
            json_decref(queue); goto fail;
        }
    }
    PUT("pending_queue", queue);
#define JSON_FIELD(f) PUT(#f, s->f ? json_incref(s->f) : json_null())
    JSON_FIELD(strings); JSON_FIELD(compact_output); JSON_FIELD(pending_input);
    JSON_FIELD(active_instructions); JSON_FIELD(response_public); JSON_FIELD(download_queue);
    if (s->fork) JSON_FIELD(fork);
    if (s->irc_conversations) JSON_FIELD(irc_conversations);
    if (s->irc_activity) JSON_FIELD(irc_activity);
    if (s->active_goal_id[0]) PUT("active_goal_id", json_string(s->active_goal_id));
    if (s->goal_policy_fence_seq) {
        PUT("goal_policy_fence_seq", json_integer((json_int_t)s->goal_policy_fence_seq));
        PUT("goal_policy_handoff", json_boolean(s->goal_policy_handoff));
    }
    if (json_object_size(s->goals)) JSON_FIELD(goals);
    if (json_object_size(s->timers)) JSON_FIELD(timers);
    if (s->active_skills) JSON_FIELD(active_skills);
    if (s->pinned_commands) JSON_FIELD(pinned_commands);
    if (s->work_context) JSON_FIELD(work_context);
    if (s->cwd_recovery) JSON_FIELD(cwd_recovery);
#undef JSON_FIELD
#define TEXT_FIELD(f) PUT("has_" #f, json_boolean(s->f != NULL))
    TEXT_FIELD(cwd); TEXT_FIELD(first_user); TEXT_FIELD(last_user);
    TEXT_FIELD(active_prompt); TEXT_FIELD(goal_prompt); TEXT_FIELD(goal_blocker);
    TEXT_FIELD(timer_text); TEXT_FIELD(banner_text); TEXT_FIELD(steering_override);
#undef TEXT_FIELD
#undef PUT
    return out;
fail:
    json_decref(out);
    return NULL;
}

static int
decode_pairs(const json_t *value, uint64_t result[2])
{
    if (!json_is_array(value) || json_array_size(value) != 2u) return -1;
    for (size_t i = 0; i < 2u; ++i) {
        const json_t *n = json_array_get(value, i);
        if (!json_is_integer(n) || json_integer_value(n) < 0) return -1;
        result[i] = (uint64_t)json_integer_value(n);
    }
    return 0;
}

static bool
controller_directories_valid(const struct snag_session *s)
{
    if ((s->goals && !json_is_object(s->goals)) ||
        (s->timers && !json_is_object(s->timers))) return false;
    const char *id;
    const json_t *entry;
    json_object_foreach(s->goals, id, entry) {
        const char *own = snag_json_string(entry, "id");
        const char *parent = snag_json_string(entry, "parent");
        const char *replacement = snag_json_string(entry, "replaced_by");
        const char *prompt = snag_json_string(entry, "prompt");
        const char *blocker = snag_json_string(entry, "blocker");
        const char *wait = snag_json_string(entry, "wait_for");
        uint64_t status = 0u, revision = 0u, turns = 0u;
        if (strlen(id) != SNAG_ID_HEX_LEN || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
            !own || strcmp(own, id) || !parent || (*parent &&
                (strlen(parent) != SNAG_ID_HEX_LEN ||
                 !snag_hex_is_lower(parent, SNAG_ID_HEX_LEN))) ||
            (replacement && (strlen(replacement) != SNAG_ID_HEX_LEN ||
                 !snag_hex_is_lower(replacement, SNAG_ID_HEX_LEN))) ||
            !snag_text_valid(prompt, 1u, SNAG_MAX_GOAL_PROMPT) || snag_text_blank(prompt) ||
            !snag_text_valid(blocker, 0u, SNAG_MAX_GOAL_BLOCKER) || !wait ||
            !json_is_boolean(json_object_get(entry, "locked")) ||
            snag_json_integer_u64(entry, "status", &status) < 0 ||
            status < SNAG_GOAL_ACTIVE || status > SNAG_GOAL_CANCELLED ||
            snag_json_integer_u64(entry, "revision", &revision) < 0 || !revision ||
            snag_json_integer_u64(entry, "turns", &turns) < 0 ||
            (status == SNAG_GOAL_BLOCKED ? (!*blocker || (!snag_goal_wait_valid(wait) &&
                 strcmp(wait, "unspecified (older goal record)"))) : *wait)) return false;
        const char *sources[] = {"prompt_seq", "prompt_offset", "blocker_seq"};
        for (size_t i = 0u; i < sizeof(sources) / sizeof(*sources); ++i) {
            uint64_t value = 0u;
            if (snag_json_integer_u64(entry, sources[i], &value) < 0 ||
                (i != 1u && value >= s->next_seq)) return false;
        }
    }
    json_object_foreach(s->timers, id, entry) {
        const char *own = snag_json_string(entry, "id");
        const char *text = snag_json_string(entry, "text");
        uint64_t due = 0u, interval = 0u, source = 0u, offset = 0u;
        if (strlen(id) != SNAG_ID_HEX_LEN || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
            !own || strcmp(own, id) || !snag_text_valid(text, 1u, SNAG_MAX_TIMER_TEXT) ||
            snag_text_blank(text) || snag_json_integer_u64(entry, "due_ms", &due) < 0 || !due ||
            snag_json_integer_u64(entry, "interval_ms", &interval) < 0 || interval > UINT32_MAX ||
            snag_json_integer_u64(entry, "source_seq", &source) < 0 || source >= s->next_seq ||
            snag_json_integer_u64(entry, "text_offset", &offset) < 0) return false;
    }
    return true;
}

static int
decode_state(const json_t *data, struct snag_session *s)
{
    if (!json_is_object(data) ||
        decode_fields(data, s, session_fields, COUNT(session_fields)) < 0) return -1;
    const json_t *history = json_object_get(data, "voice_history");
    struct snag_voice_history_root *root = &s->voice_history;
    if (history && decode_fields(history, root, voice_history_fields,
            COUNT(voice_history_fields)) < 0) return -1;
    if (root->adopted_seq) {
        if (root->adopted_seq >= s->next_seq || root->begin.next_seq < 2u ||
            root->begin.next_seq >= root->adopted_seq || root->begin.offset <= 0 ||
            root->begin.offset > s->log_end ||
            !snag_hex_is_lower(root->transfer_id, SNAG_ID_HEX_LEN) ||
            !snag_hex_is_lower(root->begin.prev_sha256, SNAG_SHA256_HEX_LEN)) return -1;
    } else if (root->transfer_id[0] || root->begin.offset || root->begin.next_seq ||
        root->begin.prev_sha256[0]) return -1;
#define OBS(f) if (decode_fields(json_object_get(data, #f), &s->f, observation_fields, \
                           COUNT(observation_fields)) < 0) return -1
    OBS(active_accounting); OBS(usage_anchor); OBS(context_meter); OBS(capacity_rejection);
#undef OBS
    if (decode_fields(json_object_get(data, "usage_totals"), &s->usage_totals,
                      usage_fields, COUNT(usage_fields)) < 0) return -1;
    const json_t *controls = json_object_get(data, "control_seq");
    size_t control_count = json_array_size(controls);
    if (!json_is_array(controls) ||
        (control_count != 6u && control_count != COUNT(s->control_seq))) return -1;
    memset(s->control_seq, 0, sizeof(s->control_seq));
    for (size_t i = 0; i < control_count; ++i) {
        const json_t *value = json_array_get(controls, i);
        if (!json_is_integer(value) || json_integer_value(value) < 0) return -1;
        s->control_seq[i] = (uint64_t)json_integer_value(value);
    }
    if (decode_array(json_object_get(data, "processes"), (void **)&s->processes,
                     &s->process_count, sizeof(*s->processes),
                     process_fields, COUNT(process_fields)) < 0)
        return -1;
    s->process_capacity = s->process_count;
    const json_t *processes = json_object_get(data, "processes");
    for (size_t i = 0; i < s->process_count; ++i) {
        const json_t *p = json_array_get(processes, i);
        if (decode_pairs(json_object_get(p, "output_bytes"), s->processes[i].output_bytes) < 0 ||
            decode_pairs(json_object_get(p, "collected_bytes"),
                         s->processes[i].collected_bytes) < 0) return -1;
    }
    if (decode_array(json_object_get(data, "pending_calls"), (void **)&s->pending_calls,
                     &s->pending_call_count, sizeof(*s->pending_calls),
                     call_fields, COUNT(call_fields)) < 0)
        return -1;
    s->pending_call_capacity = s->pending_call_count;
    if (decode_array(json_object_get(data, "pending_steering"), (void **)&s->pending_steering,
                     &s->pending_steering_count, sizeof(*s->pending_steering),
                     steering_fields, COUNT(steering_fields)) < 0) return -1;
    s->pending_steering_capacity = s->pending_steering_count;
    if (decode_array(json_object_get(data, "pending_queue"), (void **)&s->pending_queue,
                     &s->pending_queue_count, sizeof(*s->pending_queue),
                     queue_fields, COUNT(queue_fields)) < 0) return -1;
    s->pending_queue_capacity = s->pending_queue_count;
#define JSON_FIELD(f) do { \
    const json_t *value = json_object_get(data, #f); \
    if (!value) return -1; \
    s->f = json_is_null(value) ? NULL : json_incref((json_t *)value); \
} while (0)
    JSON_FIELD(strings); JSON_FIELD(compact_output); JSON_FIELD(pending_input);
    JSON_FIELD(active_instructions); JSON_FIELD(response_public);
#undef JSON_FIELD
    json_t *fork = json_object_get(data, "fork");
    if (fork) {
        if (!snag_session_fork_valid(fork, s->id)) return -1;
        s->fork = json_incref(fork);
    }
    json_t *work_context = json_object_get(data, "work_context");
    if (work_context) {
        if (!snag_work_context_valid(work_context)) return -1;
        s->work_context = json_incref(work_context);
    }
    json_t *recovery = json_object_get(data, "cwd_recovery");
    if (recovery) {
        const char *before = snag_json_string(recovery, "old_cwd");
        const char *after = snag_json_string(recovery, "new_cwd");
        const char *reason = snag_json_string(recovery, "recovery_reason");
        if (!snag_text_valid(before, 1u, SNAG_PATH_MAX_BYTES) ||
            !snag_text_valid(reason, 1u, SNAG_MAX_EVENT_LINE) ||
            !after || !s->cwd || strcmp(after, s->cwd) ||
            !json_is_null(json_object_get(recovery, "work_context"))) return -1;
        s->cwd_recovery = json_incref(recovery);
    }
    json_t *pins = json_object_get(data, "pinned_commands");
    if (pins) {
        if (!snag_pinned_commands_valid(pins)) return -1;
        s->pinned_commands = json_incref(pins);
    }
    s->goals = json_incref(json_object_get(data, "goals"));
    s->timers = json_incref(json_object_get(data, "timers"));
    json_t *skills = json_object_get(data, "active_skills");
    if (skills) {
        if (!snag_skill_bindings_valid(skills)) return -1;
        s->active_skills = json_incref(skills);
    }
    if (s->strings && !json_is_object(s->strings)) return -1;
    json_t *conversations = json_object_get(data, "irc_conversations");
    if (conversations) {
        if (!snag_irc_conversations_valid(conversations, s->next_seq)) return -1;
        s->irc_conversations = json_incref(conversations);
    }
    json_t *activity = json_object_get(data, "irc_activity");
    if (activity) {
        if (!snag_irc_activity_valid(activity, conversations, s->next_seq)) return -1;
        s->irc_activity = json_incref(activity);
    }
    const json_t *options = json_object_get(s->strings, "resume_options");
    if (options && !snag_session_options_valid(options)) return -1;
    /* Snapshot v1 predates the download outbox. Copy its mutable container
     * so suffix replay cannot alter the saved checkpoint. */
    json_t *downloads = json_object_get(data, "download_queue");
    if (downloads && !json_is_null(downloads)) {
        if (!json_is_array(downloads) || !(s->download_queue = json_copy(downloads))) return -1;
    }
    /* Replayed suffix events replace entries in strings. The checkpoint's
     * serialized state is also needed later to restore provider context;
     * sharing its mutable object would silently change the saved snapshot. */
    if (s->strings) {
        json_t *copy = json_copy(s->strings);
        if (!copy) return -1;
        json_decref(s->strings);
        s->strings = copy;
    }
    s->name = snag_json_string(s->strings, "name");
    if (json_object_get(s->strings, "goal_wait_for") &&
        (s->goal_status != SNAG_GOAL_BLOCKED ||
         !snag_goal_wait_valid(snag_json_string(s->strings, "goal_wait_for")))) return -1;
    const char *irc_instruction = snag_json_string(s->strings, "irc_compact_instruction");
    if ((json_object_get(s->strings, "irc_compact_instruction") &&
            !snag_text_valid(irc_instruction, 0, SNAG_MAX_STEERING_TEXT)) ||
        s->irc_sleep_start_count > s->irc_message_count ||
        s->irc_compact_count > s->irc_admitted_count ||
        s->irc_sleep_messages > UINT32_MAX || s->irc_compact_updates > UINT32_MAX ||
        (s->irc_sleep_until_ms && !s->irc_sleep_messages) ||
        s->irc_compact_seq >= s->next_seq || s->irc_summary_seq >= s->next_seq) return -1;
    s->service_tier = snag_json_string(s->strings, "service_tier");
    if (json_object_get(s->strings, "service_tier") &&
        !snag_string_in(s->service_tier, "priority default ultrafast")) return -1;
    const char *active_goal_id = snag_json_string(data, "active_goal_id");
    if (json_object_get(data, "active_goal_id") &&
        (!s->active_turn || !s->active_goal || !active_goal_id ||
            !snag_hex_is_lower(active_goal_id, SNAG_ID_HEX_LEN) ||
            !snag_strcpy(s->active_goal_id, sizeof(s->active_goal_id), active_goal_id))) return -1;
    const json_t *handoff = json_object_get(data, "goal_policy_handoff");
    if (json_object_get(data, "goal_policy_fence_seq") || handoff) {
        if (snag_json_integer_u64(data, "goal_policy_fence_seq", &s->goal_policy_fence_seq) < 0 ||
            !s->goal_policy_fence_seq || s->goal_policy_fence_seq > s->context_rebase_seq ||
            !json_is_boolean(handoff)) return -1;
        s->goal_policy_handoff = json_is_true(handoff);
        if (s->goal_policy_handoff && (s->active_turn || !s->last_turn_failed)) return -1;
    }
    s->retry_auto = snag_json_string(s->strings, "retry_auto");
    if (json_object_get(s->strings, "retry_auto") &&
        !snag_string_in(s->retry_auto, "on off")) return -1;
    if (json_object_get(s->strings, "name") && !snag_session_name_valid(s->name)) return -1;
#define TEXT_FIELD(f) do { \
    const json_t *value = json_object_get(data, "has_" #f); \
    if (!json_is_boolean(value)) return -1; \
    if (json_is_true(value) && !(s->f = snag_json_string(s->strings, #f))) return -1; \
} while (0)
    TEXT_FIELD(cwd); TEXT_FIELD(first_user); TEXT_FIELD(last_user);
    TEXT_FIELD(active_prompt); TEXT_FIELD(goal_prompt); TEXT_FIELD(goal_blocker);
    TEXT_FIELD(timer_text); TEXT_FIELD(banner_text); TEXT_FIELD(steering_override);
#undef TEXT_FIELD
    for (size_t i = 0; i < s->pending_steering_count; ++i) {
        struct snag_pending_steering *item = &s->pending_steering[i];
        const json_t *entry = json_array_get(json_object_get(data, "pending_steering"), i);
        const json_t *content = json_object_get(entry, "content");
        if (!content || !(item->text = snag_json_string(s->strings, item->steering_id))) return -1;
        item->content = json_is_null(content) ? NULL : json_incref((json_t *)content);
    }
    for (size_t i = 0; i < s->pending_queue_count; ++i) {
        struct snag_queued_turn *item = &s->pending_queue[i];
        const json_t *entry = json_array_get(json_object_get(data, "pending_queue"), i);
        const json_t *content = json_object_get(entry, "content");
        if (!content || !(item->text = snag_json_string(s->strings, item->queue_id))) return -1;
        item->content = json_is_null(content) ? NULL : json_incref((json_t *)content);
    }
    if ((s->turn_fallback_used && !s->active_turn) ||
        (s->turn_fallback_active && !s->turn_fallback_used) ||
        (!s->turn_fallback_used && (s->turn_fallback_context.mode ||
            s->turn_fallback_context.tokens)) ||
        !snag_context_choice_valid(s->turn_fallback_context.mode, s->turn_fallback_context.tokens))
        return -1;
    if (!s->id[0] || !snag_hex_is_lower(s->id, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(s->prev_sha256, SNAG_SHA256_HEX_LEN) ||
        s->log_end < 0 || s->next_seq < 2u ||
        (s->format_version != 2u && s->format_version != 3u && s->format_version != 4u)) return -1;
    if ((s->goal_prompt && snag_goals_restore(s, 0u, 0u, 0u) < 0) ||
        (s->timer_text && snag_timers_restore(s, 0u, 0u) < 0) ||
        !controller_directories_valid(s))
        return -1;
    return 0;
}

/* A checkpoint event contains the pre-append state; replay of that one event
 * advances its chain head without a self-referential event digest. */
json_t *
snag_checkpoint_state_encode(const struct snag_session *session)
{
    return encode_state(session);
}

int
snag_checkpoint_state_decode(const json_t *data, struct snag_session *state)
{
    snag_session_init(state);
    return decode_state(data, state);
}
