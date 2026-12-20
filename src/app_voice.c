/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"
#include "audio_device.h"
#include "history_view.h"
#include "provider.h"
#include "provider_retry.h"
#include "secret.h"
#include "tools.h"
#include "voice.h"
#include "voice_rtc.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* One live socket/device owner; the coding/session owner exchanges bounded
 * notices and serialized, correlated coding results. No second executor. */
#define VOICE_MESSAGE (2u * 1024u * 1024u)
#define VOICE_NOTICES 16u
/* Bound queue projections within the interface's serialized message budget. */
#define VOICE_QUEUE_PAGE 100u
#define VOICE_QUEUE_PREVIEW 512u
/* Large initial history can connect successfully yet lose context at native
 * inference. Keep a recent preview; the verified journal remains pageable. */
#define VOICE_INITIAL_HISTORY_BYTES 8192u
/* Reserve three quarters for spoken dialogue, independent of working bursts. */
#define VOICE_INITIAL_WORKING_BYTES (VOICE_INITIAL_HISTORY_BYTES / 4u)
/* Pending working updates share a small window; full records remain pageable. */
#define VOICE_WORKING_WINDOW_BYTES 8192u
static json_t *
interface_tool(const char *name, const char *description, json_t *properties, json_t *required)
{
    return json_pack("{s:s,s:s,s:s,s:{s:s,s:o,s:o,s:b}}", "type", "function", "name", name,
        "description", description, "parameters", "type", "object", "properties", properties,
        "required", required, "additionalProperties", 0);
}

static json_t *
history_tool(const char *name, const char *description)
{
    return interface_tool(name, description,
        json_pack("{s:{s:s,s:i},s:{s:s,s:i,s:i},s:{s:s,s:i},s:{s:s,s:i}}",
            "before_seq", "type", "integer", "minimum", 1,
            "limit", "type", "integer", "minimum", 1, "maximum", 50,
            "event_seq", "type", "integer", "minimum", 1,
            "offset", "type", "integer", "minimum", 0), json_array());
}

static int voice_history_read(struct app_state *, const struct snag_response_item *, json_t **,
    char *, size_t);

/* The voice interface controls the working model; it has no independent executor. */
json_t *
snag_app_voice_tools(void)
{
    return json_pack("[o,o,o,o,o]",
        interface_tool("inspect_session",
            "Inspect the working model's task, latest output and queue. Queue text is a "
            "preview; use queue_next_after_seq for another page. Inspection never starts work.",
            json_pack("{s:{s:s,s:i},s:{s:s,s:i,s:i}}", "queue_after_seq", "type", "integer",
                "minimum", 0, "queue_limit", "type", "integer", "minimum", 1, "maximum",
                (int)VOICE_QUEUE_PAGE), json_array()),
        interface_tool("submit_input",
            "Instruct the working model to do requested work. Use its exact active turn ID "
            "to steer ongoing work, or queue for a new task. Include the user's full intent "
            "and corrections. The host retains original speech separately. Acceptance is "
            "not completion; wait for actual output instead of repeating the submission.",
            json_pack("{s:{s:s},s:{s:s}}", "target", "type", "string", "text", "type", "string"),
            json_pack("[s,s]", "target", "text")),
        history_tool("read_voice_history",
            "Read earlier user ASR and generated voice replies in this session, newest first. "
            "Use next_before_seq to page backward, including empty incomplete pages. "
            "Records contain JSON text; continue a clipped record with event_seq=seq and "
            "offset=next_offset. Defaults: newest page, limit 20. "
            "Never starts working-model work."),
        history_tool("read_working_history",
            "Read earlier working-model requests, steering and public replies in this session, "
            "newest first, with turn IDs and completed/interrupted/failed labels. "
            "Use next_before_seq for older pages. Continue a clipped record with event_seq=seq "
            "and offset=next_offset. Defaults: newest page, limit 20. "
            "Inspection never starts work."),
        interface_tool("interrupt_turn",
            "Cancel the specified active working-model turn when the user requests it. "
            "Interrupting spoken playback alone never cancels work.",
            json_pack("{s:{s:s}}", "turn_id", "type", "string"), json_pack("[s]", "turn_id")));
}

static int
working_model_context(const struct app_state *app, json_t *context)
{
    const struct snag_session *session = &app->session;
    const char *policy = session->policy_stopped == SNAG_POLICY_STOP_REFUSAL ? "refusal" :
        session->policy_stopped == SNAG_POLICY_STOP_PROVIDER ? "provider_policy" : "none";
    return json_object_set_new(context, "working_model",
        json_pack("{s:b,s:s,s:s,s:s,s:s,s:s,s:b}", "enabled", snag_app_model_enabled(app),
            "configured_provider", session->default_provider,
            "configured_model", session->default_model,
            "configured_effort", session->default_effort,
            "goal_status", snag_goal_status_name(snag_goals_status(session)),
            "policy_stop", policy, "turn_is_goal", session->active_turn && session->active_goal));
}

struct voice_handoff {
    char call[SNAG_MAX_PROVIDER_ID + 1u];
    char queue[33];
    char turn[33];
    bool result_needed;
    bool admitted;
    bool steering;
    json_t *source;
    json_t *reply;
    char submitted[SNAG_MAX_PROVIDER_ID + 1u];
};
struct app_voice {
    pthread_t thread;
    pthread_mutex_t mutex;
    atomic_bool stop, muted, mute_pending, activate, done;
    atomic_bool output_ready;
    atomic_bool history_queued, history_sent;
    atomic_bool credential_ready, credential_accepted;
    atomic_uint pending_handoffs; /* Notices plus session-owner handoff slots. */
    bool retryable;               /* Published with done by the connection owner. */
    bool capacity_pending;        /* Published with done; session owner prepares renewal. */
    bool ui_observation_failed;   /* Owner-only; retention failure must not fail the UI command. */
    bool conversation_used; /* Session-owner-only progress since connection creation. */
    bool background_appended; /* Socket-owner-only; session owner reads after join. */
    bool terminal_policy; /* A terminal content-policy stop discards queued output. */
    bool finalization_record_failed; /* Read after the connection owner joins. */
    uint64_t reconnect_at;
    unsigned int reconnects;
    uint32_t retry_after_ms; /* Published with done; positive bounded provider hint. */
    int root_fd, recording_dir;
    bool recording;
    bool thread_started, announced, applied_mute, device_started, stopped_recorded, expiry_warned;
    struct snag_provider_config provider;
    struct snag_audio_config config;
    const struct snag_config *root_config;
    atomic_uint_fast64_t resident_revision;
    struct snag_credential credential;
    struct snag_secret_set secrets;
    struct snag_voice_socket *socket;
    struct snag_voice_rtc *rtc;
    struct snag_voice *protocol;
    struct snag_audio_device *device;
    json_t *notices[VOICE_NOTICES], *result, *context;
    json_t *output; /* Optional speech cannot occupy a correlated result slot. */
    json_t *observation;
    json_t *observation_record; /* Owner-only source for the next bounded fragment. */
    struct snag_journal_cursor observation_cursor;
    size_t observation_offset;
    size_t notice_read, notice_count, notice_bytes, notice_size[VOICE_NOTICES];
    struct snag_buf send[8], receive, context_frame;
    bool send_audio[8], send_context[8];
    json_t *context_event, *context_text;
    size_t context_offset, context_end;
    size_t send_read, send_count, send_bytes, send_offset;
    uint64_t send_deadline, start_ms, drained_ms, expires_ms;
    const struct snag_ui *ui;
    uint64_t attachment;
    char connection[33], session_id[SNAG_ID_HEX_LEN + 1u];
    char error[256], audio_item[SNAG_MAX_PROVIDER_ID + 1u];
    uint32_t audio_base, gaps;
    bool debug;
    uint64_t diagnostic_at, diagnostic_dropped, loop_last, loop_max;
    uint64_t captured_frames, queued_frames, context_frames, context_bytes;
    uint64_t receive_messages, receive_bytes;
    bool gap_reported;
    char caption[2][384], caption_item[2][SNAG_MAX_PROVIDER_ID + 1u];
    uint64_t caption_end_ms[2][384], caption_final_ms[2];
    bool caption_dirty[2]; /* Coalesced previews under mutex. */
    bool caption_stream[2];
    /* Session-owner-only handoff/result correlation. */
    struct voice_handoff handoffs[SNAG_VOICE_HANDOFFS];
    bool context_dirty;
    bool context_pending;
    uint64_t native_restore_before;
    json_t *native_state; /* Session-owner-only semantic state, without dialogue replay. */
    json_t *initial_items;
    size_t initial_bytes[2]; /* Voice dialogue and working history. */
    bool initial_truncated;
    uint64_t initial_count;
    bool servicing;
    bool close_requested;
    char transfer_target[SNAG_ID_HEX_LEN + 1u]; /* Session-owner-only paused transfer. */
    struct snag_journal_cursor transfer_tail;
    struct snag_voice_transfer_cursor transfer_cursor;
    struct snag_voice_archive transfer_archive;
    struct snag_voice_history_root history_root;
};

static bool
voice_native(const struct app_voice *v)
{
    return !v->config.conversation_model[0] && snag_provider_native_audio(&v->provider);
}

static bool
voice_windowed_updates(const struct app_voice *v)
{
    return voice_native(v) || v->config.conversation_model[0];
}

static int native_updates_append(json_t *, json_t *);

static void
observation_start(struct app_voice *v, const struct snag_session *session)
{
    json_decref(v->initial_items);
    v->initial_items = NULL;
    v->initial_bytes[0] = v->initial_bytes[1] = 0u;
    v->initial_count = 0u;
    v->initial_truncated = false;
    v->history_root = session->voice_history;
    v->native_restore_before = session->next_seq;
    v->observation_cursor = v->history_root.begin;
    json_decref(v->observation_record);
    v->observation_record = NULL;
    v->observation_offset = 0u;
    atomic_store(&v->history_queued, false);
    atomic_store(&v->history_sent, false);
}

/* Archive copies are observations, not replayable source transitions. The
 * adopted root replaces the older destination conversation; unrelated staging
 * and destination work before the boundary do not enter the carried dialog. */
static int
history_origin(const struct snag_voice_history_root *root, uint64_t seq, const char **type,
    const json_t **data, const char **origin, uint64_t *origin_seq)
{
    if (!strcmp(*type, "voice_transfer_record")) {
        const char *id = snag_json_string(*data, "transfer_id");
        if (!snag_hex_is_lower(id, SNAG_ID_HEX_LEN)) return -1;
        if (!root->adopted_seq || seq < root->begin.next_seq || seq >= root->adopted_seq ||
            strcmp(id, root->transfer_id))
            return 0;
        *origin = snag_json_string(*data, "source_session_id");
        *type = snag_json_string(*data, "source_type");
        if (!snag_hex_is_lower(*origin, SNAG_ID_HEX_LEN) || !*type ||
            snag_json_integer_u64(*data, "source_seq", origin_seq) < 0 || !*origin_seq)
            return -1;
        *data = json_object_get(*data, "data");
        return json_is_object(*data) ? 1 : -1;
    }
    return seq >= root->adopted_seq && strcmp(*type, "voice_transfer_sealed");
}

static bool
voice_attachment_lost(const struct app_voice *v)
{
    return v->ui && v->ui->native &&
           (!v->attachment || snag_ui_session_attachment(v->ui) != v->attachment);
}

static const char lost_terminal[] =
    "Voice stopped: controlling terminal detached, suspended or changed.";

static bool
voice_capture_ready(const struct app_voice *v)
{
    return atomic_load(&v->activate) && atomic_load(&v->history_sent) && !atomic_load(&v->stop) &&
           !atomic_load(&v->done) && !voice_attachment_lost(v);
}

/* The connection owner publishes this only after writing the initial context.
 * Later live observations must not extend the captured activation boundary. */
static void
observation_flushed(struct app_voice *v)
{
    if (atomic_load(&v->history_sent) || v->send_count || !atomic_load(&v->history_queued)) return;
    pthread_mutex_lock(&v->mutex);
    bool complete = !v->observation && !v->context;
    if (complete) atomic_store(&v->history_sent, true);
    pthread_mutex_unlock(&v->mutex);
    if (complete) snag_ui_wake(v->ui);
}

static json_t *
voice_protect_json(const struct snag_wire_secrets *secrets, const json_t *value, size_t max,
    char *error, size_t size)
{
    struct snag_buf raw = {.max = max};
    struct snag_buf clean = {.max = max};
    int rc = snag_json_canonical(value, &raw);
    if (!rc)
        rc = snag_wire_json_redact_bounded(raw.data, raw.len, max, secrets, &clean, error, size);
    json_t *safe =
        !rc ? json_loadb((char *)clean.data, clean.len, JSON_REJECT_DUPLICATES, NULL) : NULL;
    snag_secret_clear(raw.data, raw.len);
    snag_buf_free(&raw);
    snag_buf_free(&clean);
    return safe;
}

static json_t *
voice_redact_bounded(struct app_voice *v, const json_t *value, size_t max, char *error, size_t size)
{
    return voice_protect_json(&v->secrets.wire, value, max, error, size);
}

static json_t *
voice_redact(struct app_voice *v, const json_t *value, char *error, size_t size)
{
    return voice_redact_bounded(v, value, VOICE_MESSAGE, error, size);
}

/* Store snapshots already bound these fields. Protect a registered secret
 * crossing their marked excerpt edge before serializing the outbound view. */
static int
voice_snapshot_redact_edges(const struct snag_wire_secrets *secrets, json_t *context)
{
    if (!secrets->count) return 0;
    const char *keys[] = {"active_task", "recent_asr", "recent_generated_reply", "text"};
    const size_t suffix = sizeof(SNAG_VOICE_EXCERPT_SUFFIX) - 1u;
    for (size_t i = 0u; i < 4u; ++i) {
        json_t *object = i == 3u ? json_object_get(context, "latest_voice_handoff") : context;
        const char *text = snag_json_string(object, keys[i]);
        size_t length = text ? strlen(text) : 0u;
        if (length < suffix || strcmp(text + length - suffix, SNAG_VOICE_EXCERPT_SUFFIX)) continue;
        length -= suffix;
        struct snag_buf safe = {.max = VOICE_MESSAGE};
        int rc = 0;
        for (size_t at = 0u; !rc && at < length;) {
            size_t matched = snag_wire_secret_span((const unsigned char *)text + at,
                length - at, false, true, secrets);
            if (matched) {
                rc = snag_buf_printf(&safe, "<redacted:secret>");
                at += matched;
            } else rc = snag_buf_putc(&safe, (unsigned char)text[at++]);
        }
        if (!rc) rc = snag_buf_printf(&safe, "%s", SNAG_VOICE_EXCERPT_SUFFIX);
        if (!rc) rc = snag_buf_terminate(&safe);
        if (!rc) rc = json_object_set_new(object, keys[i], json_string((char *)safe.data));
        snag_buf_free(&safe);
        if (rc) return -1;
    }
    return 0;
}

static int
voice_queue_view(const struct snag_session *session, json_t *context, uint64_t after, size_t limit,
    const struct snag_wire_secrets *secrets, char *error, size_t size)
{
    json_t *entries = json_array();
    bool more = false;
    int rc = -1;
    if (!entries) return -1;
    for (size_t i = 0u; i < session->pending_queue_count; ++i) {
        const struct snag_queued_turn *queued = &session->pending_queue[i];
        if (queued->seq <= after) continue;
        if (json_array_size(entries) == limit) {
            more = true;
            break;
        }
        json_t *raw = json_pack("{s:s}", "text", queued->text);
        json_t *safe = raw ? voice_protect_json(secrets, raw, VOICE_MESSAGE, error, size) : NULL;
        json_decref(raw);
        if (!safe) goto out;
        const char *text = snag_json_string(safe, "text");
        size_t bytes = strlen(text);
        size_t length = bytes < VOICE_QUEUE_PREVIEW ? bytes : VOICE_QUEUE_PREVIEW;
        while (length < bytes && ((unsigned char)text[length] & 0xc0u) == 0x80u) --length;
        json_t *entry = json_pack("{s:s,s:I,s:b,s:I,s:b,s:s%}", "queue_id", queued->queue_id,
            "enqueued_seq", (json_int_t)queued->seq, "read_only", queued->read_only, "text_bytes",
            (json_int_t)bytes, "text_truncated", length != bytes, "text", text, length);
        json_decref(safe);
        if (json_array_append_new(entries, entry) < 0) goto out;
        after = queued->seq;
    }
    if (json_object_set(context, "queue", entries) < 0 ||
        json_object_set_new(context, "queue_more", json_boolean(more)) < 0 ||
        json_object_set_new(context, "queue_next_after_seq", json_integer((json_int_t)after)) < 0 ||
        json_object_set_new(context, "queue_armed", json_boolean(session->queue_armed)) < 0 ||
        json_object_set_new(context, "as_of_seq",
            json_integer((json_int_t)(session->next_seq ? session->next_seq - 1u : 0u))) < 0)
        goto out;
    rc = 0;
out:
    json_decref(entries);
    return rc;
}

int
snag_app_voice_read(struct app_state *app, const struct snag_response_item *call, json_t **result,
    char *error, size_t size)
{
    if (!app || !call || !call->name || !result) return -1;
    *result = NULL;
    if (snag_string_in(call->name, "read_voice_history read_working_history"))
        return voice_history_read(app, call, result, error, size);
    if (strcmp(call->name, "inspect_session")) {
        *result = snag_tool_result_terminal(false,
            "Voice tools only interact with the working model. Send it the requested work.");
        return *result ? 0 : -1;
    }
    uint64_t after, limit;
    if (!snag_json_arg_keys(call->arguments, "", "queue_after_seq queue_limit", error, size) ||
        !snag_json_arg_uint(
            call->arguments, "queue_after_seq", 0u, 0u, INT64_MAX, &after, error, size) ||
        !snag_json_arg_uint(
            call->arguments, "queue_limit", 20u, 1u, VOICE_QUEUE_PAGE, &limit, error, size)) {
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    struct snag_secret_set local = {0};
    const struct snag_wire_secrets *secrets = app->voice ? &app->voice->secrets.wire : &local.wire;
    int rc = app->voice ? 0 : snag_secret_set_build(&local, app->config, NULL, error, size);
    json_t *context = NULL;
    if (!rc) rc = snag_session_voice_context(&app->session, &context, error, size);
    if (!rc) rc = working_model_context(app, context);
    if (!rc) {
        rc = voice_queue_view(&app->session, context, after, (size_t)limit, secrets, error, size);
    }
    if (!rc) rc = voice_snapshot_redact_edges(secrets, context);
    if (!rc) {
        json_t *safe = voice_protect_json(secrets, context, VOICE_MESSAGE, error, size);
        json_decref(context);
        context = safe;
        if (!context) rc = -1;
    }
    struct snag_buf text = {.max = VOICE_MESSAGE};
    if (!rc) rc = snag_json_canonical(context, &text);
    if (!rc) rc = snag_buf_terminate(&text);
    if (!rc) *result = snag_tool_result_terminal(true, (const char *)text.data);
    if (!*result) rc = -1;
    snag_buf_free(&text);
    json_decref(context);
    snag_secret_set_free(&local);
    return rc;
}

/* History retrieval is a cold read: one verified journal quantum, bounded output,
 * and explicit continuation for both older events and long individual records. */
struct voice_history_read {
    struct app_state *app;
    json_t *records;
    uint64_t event_seq, offset;
    size_t limit, bytes;
    bool working;
};

static int
voice_history_record(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t size)
{
    struct voice_history_read *read = opaque;
    struct app_voice *v = read->app->voice;
    if (snag_app_context_cancelled(read->app))
        return snag_fail(error, size, ECANCELED, "Voice history scan cancelled");
    if (json_array_size(read->records) == read->limit) return 1;
    if (read->event_seq && seq != read->event_seq) return 1;
    (void)state;
    const char *origin = read->app->session.id;
    uint64_t origin_seq = seq;
    if (!strcmp(type, "voice_transfer_record")) {
        int selected = history_origin(&v->history_root, seq, &type, &data, &origin, &origin_seq);
        if (selected <= 0) return selected;
    }
    json_t *view = NULL;
    if (!read->working && !strcmp(type, "voice_event")) {
        const json_t *event = json_object_get(data, "event");
        if (!snag_string_in(snag_json_string(event, "type"), "voice_transcript")) return 0;
        view = json_pack("{s:s,s:s,s:s}", "speaker", snag_json_string(event, "speaker"),
            "text", snag_json_string(event, "text"), "attribution",
            snag_string_in(snag_json_string(event, "speaker"), "user")
                ? "ASR, not independently verified" : "generated reply, not proof of playback");
    } else if (read->working && snag_string_in(type, "turn_started steering_added")) {
        view = json_pack("{s:s,s:s,s:s}", "turn_id", snag_json_string(data, "turn_id"),
            "speaker", "user", "text", snag_json_string(data, "text"));
    } else if (read->working &&
        snag_string_in(type, "response_completed response_interrupted response_failed")) {
        const json_t *items = json_object_get(data,
            !strcmp(type, "response_completed") ? "items" : "partial_public");
        json_t *output = json_array();
        if (!output) return -1;
        for (size_t i = 0u; i < json_array_size(items); ++i) {
            const json_t *item = json_array_get(items, i);
            if (!snag_string_in(snag_json_string(item, "kind"), "assistant")) continue;
            const char *phase = snag_json_string(item, "phase");
            if (json_array_append_new(output, json_pack("{s:s,s:s}", "phase", phase ? phase : "",
                    "text", snag_json_string(item, "text"))) < 0) {
                json_decref(output);
                return -1;
            }
        }
        view = json_pack("{s:s,s:s,s:o}", "turn_id", snag_json_string(data, "turn_id"),
            "speaker", "assistant", "output", output);
    } else {
        return 0;
    }
    json_t *safe = view ? voice_redact_bounded(v, view, SNAG_MAX_EVENT_LINE, error, size) : NULL;
    json_decref(view);
    char *text = safe ? json_dumps(safe, JSON_COMPACT | JSON_SORT_KEYS) : NULL;
    json_decref(safe);
    if (!text) return -1;
    size_t length = strlen(text), offset = (size_t)read->offset;
    int rc = -1;
    if (read->offset > length ||
        (offset < length && ((unsigned char)text[offset] & 0xc0u) == 0x80u)) {
        snag_errorf(error, size, "History offset must be a UTF-8 boundary within the record");
        goto out;
    }
    size_t take = length - offset;
    if (take > 4096u) take = 4096u;
    while (offset + take < length &&
        ((unsigned char)text[offset + take] & 0xc0u) == 0x80u) --take;
    json_t *entry = json_pack("{s:I,s:s,s:s,s:I,s:s%,s:I,s:I,s:I}", "seq", (json_int_t)seq,
        "event_type", type, "source_session_id", origin, "source_seq", (json_int_t)origin_seq,
        "record_json", text + offset, take, "offset", (json_int_t)offset,
        "next_offset", (json_int_t)(offset + take < length ? offset + take : 0u),
        "total_bytes", (json_int_t)length);
    size_t bytes = 0u;
    if (entry && snag_json_digest_bounded(entry, 65536u, NULL, &bytes) == 0) {
        /* Leave room for the page envelope within the native result budget. */
        if (bytes > 65536u - read->bytes) rc = 1;
        else if (json_array_append(read->records, entry) == 0) {
            read->bytes += bytes;
            rc = 0;
        }
    }
    json_decref(entry);
out:
    snag_secret_clear(text, length);
    free(text);
    return rc;
}

static int
voice_history_read(struct app_state *app, const struct snag_response_item *call, json_t **result,
    char *error, size_t size)
{
    uint64_t before, limit, event_seq, offset, next = 0u;
    if (!app->voice) {
        *result = snag_tool_result_terminal(false, "Voice history requires an active interface");
        return *result ? 0 : -1;
    }
    if (!snag_json_arg_keys(call->arguments, "",
            "before_seq limit event_seq offset", error, size) ||
        !snag_json_arg_uint(call->arguments, "before_seq", 0u, 1u, INT64_MAX,
            &before, error, size) ||
        !snag_json_arg_uint(call->arguments, "limit", 20u, 1u, 50u, &limit, error, size) ||
        !snag_json_arg_uint(call->arguments, "event_seq", 0u, 1u, INT64_MAX - 1u,
            &event_seq, error, size) ||
        !snag_json_arg_uint(call->arguments, "offset", 0u, 0u, INT64_MAX, &offset, error, size)) {
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    if ((offset && !event_seq) || (event_seq && before)) {
        *result = snag_tool_result_terminal(false,
            "Use event_seq and offset for one record, or before_seq for an older page");
        return *result ? 0 : -1;
    }
    struct voice_history_read read = {.app = app, .records = json_array(),
        .event_seq = event_seq, .offset = offset, .limit = event_seq ? 1u : (size_t)limit,
        .working = !strcmp(call->name, "read_working_history")};
    int rc = read.records ? snag_session_each_event_reverse(&app->session,
        event_seq ? event_seq + 1u : before, SNAG_JOURNAL_PAGE_BYTES,
        voice_history_record, &read, &next, error, size) : -1;
    json_t *page = !rc ? json_pack("{s:s,s:s,s:I,s:b,s:I,s:O}", "kind", call->name,
        "order", "newest-first", "as_of_seq", (json_int_t)(app->session.next_seq - 1u),
        "scan_complete", !next, "next_before_seq", (json_int_t)next,
        "records", read.records) : NULL;
    if (event_seq && !json_array_size(read.records)) {
        snag_errorf(error, size, "No matching history record at event_seq");
        rc = -1;
    }
    char *text = !rc && page ? json_dumps(page, JSON_COMPACT) : NULL;
    *result = snag_tool_result_terminal(text != NULL, text ? text :
        (error[0] ? error : "Cannot read voice history"));
    if (text) snag_secret_clear(text, strlen(text));
    free(text);
    json_decref(page);
    json_decref(read.records);
    return *result ? 0 : -1;
}

static int
voice_context_snapshot(
    struct app_state *app, struct app_voice *v, json_t **result, char *error, size_t size)
{
    json_t *context = NULL;
    *result = NULL;
    if (snag_session_voice_context(&app->session, &context, error, size) < 0) return -1;
    if (working_model_context(app, context) < 0 ||
        voice_snapshot_redact_edges(&v->secrets.wire, context) < 0) {
        json_decref(context);
        return -1;
    }
    bool pending = !json_is_true(json_object_get(context, "history_complete"));
    if (voice_windowed_updates(v)) {
        json_t *state = json_object();
        const char *keys[] = {"active_turn_id", "active_task", "queued_inputs",
            "pending_steering", "steering_deferred", "cancellation_requested", "working_model"};
        for (size_t i = 0u; state && i < sizeof(keys) / sizeof(keys[0]); ++i) {
            json_t *value = json_object_get(context, keys[i]);
            if (value && json_object_set(state, keys[i], value) < 0) {
                json_decref(state);
                state = NULL;
            }
        }
        if (!state) {
            json_decref(context);
            return -1;
        }
        /* This owner already retains the connection's dialogue. Re-appending its
         * latest words on a working-model cycle can restart them as speech. */
        if (atomic_load(&v->history_sent)) {
            json_decref(context);
            context = state;
            if (json_equal(v->native_state, context)) {
                json_decref(context);
                v->context_pending = pending;
                return 0;
            }
        }
        json_decref(v->native_state);
        v->native_state = json_incref(state);
        if (context != state) json_decref(state);
    }
    *result = voice_redact(v, context, error, size);
    json_decref(context);
    if (*result) v->context_pending = pending;
    return *result ? 0 : snag_errorf(error, size, "Cannot filter voice session context");
}

static int
voice_record_at(struct app_state *app, struct app_voice *v, const char *connection, json_t *event)
{
    if (!event) return -1;
    char error[256];
    /* Settled public output can exceed the live-message budget once framed.
     * Retention follows the existing journal bound; delivery stays bounded. */
    json_t *safe = voice_redact_bounded(v, event, SNAG_MAX_EVENT_LINE, error, sizeof(error));
    json_decref(event);
    if (!safe) return -1;
    return snag_app_commit_event(app, "voice_event",
        json_pack("{s:s,s:s,s:s,s:o}", "connection_id", connection, "provider", v->config.provider,
            "model", v->config.conversation_model[0] ? v->config.conversation_model :
                v->config.realtime_model, "event", safe),
        error, sizeof(error));
}

static int
voice_record(struct app_state *app, struct app_voice *v, json_t *event)
{
    return voice_record_at(app, v, v->connection, event);
}

static void
ui_observation(void *opaque, const char *presentation, const char *text, const char *input)
{
    struct app_state *app = opaque;
    struct app_voice *v = app->voice;
    if (!v || v->ui_observation_failed || app->session.delete_requested) return;
    json_t *event = json_pack("{s:s,s:s,s:s,s:s,s:o}", "type", "voice_response", "operation",
        "ui_observation", "presentation", presentation, "text", text, "input",
        input ? json_string(input) : json_null());
    if (voice_record(app, v, event) < 0) {
        v->ui_observation_failed = true;
        atomic_store(&v->stop, true);
    }
}

static void
observe_ui(struct app_state *app)
{
    app->ui.observe = ui_observation;
    app->ui.observe_opaque = app;
}

static int
handoff_record(
    struct app_state *app, struct app_voice *v, const struct voice_handoff *handoff, json_t *event)
{
    return voice_record_at(app, v, snag_json_string(handoff->source, "connection_id"), event);
}

static int
voice_tasks_close(struct app_state *app)
{
    struct app_voice *v = app->voice;
    int rc = 0;
    for (size_t i = 0u; i < SNAG_VOICE_HANDOFFS; ++i) {
        struct voice_handoff *handoff = &v->handoffs[i];
        if (!handoff->source) continue;
        if (handoff_record(app, v, handoff,
                json_pack("{s:s,s:s,s:s,s:s,s:O}", "type", "voice_response", "operation",
                    "voice_tasks_closed", "call_id", handoff->call, "queue_id", handoff->queue,
                    "reply", handoff->reply ? handoff->reply : json_null())) < 0)
            rc = -1;
    }
    return rc;
}

int
snag_app_voice_output(struct app_state *app, const struct snag_response_item *call, json_t **result,
    char *error, size_t size)
{
    const char *text = NULL;
    *result = NULL;
    if (!snag_json_arg_keys(call->arguments, "", "text", error, size) ||
        !snag_json_arg_text(
            call->arguments, "text", 1u, SNAG_MAX_QUEUED_TEXT - 128u, true, &text, error, size)) {
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    struct app_voice *v = app->voice;
    bool ready = v && atomic_load(&v->output_ready) && !atomic_load(&v->stop) &&
                 !atomic_load(&v->done) && !voice_attachment_lost(v);
    bool busy = false;
    if (v) {
        pthread_mutex_lock(&v->mutex);
        busy = v->output != NULL;
        pthread_mutex_unlock(&v->mutex);
    }
    if (!text) {
        char status[192];
        snprintf(status, sizeof(status),
            "{\"enabled\":%s,\"ready\":%s,\"microphone_muted\":%s,\"output_pending\":%s}",
            v ? "true" : "false", ready ? "true" : "false",
            v && atomic_load(&v->muted) ? "true" : "false", busy ? "true" : "false");
        *result = snag_tool_result_terminal(true, status);
        return *result ? 0 : -1;
    }
    if (app->session.active_read_only || !ready || busy) {
        *result = snag_tool_result_terminal(
            false, app->session.active_read_only ? "Read-only turns cannot send speech."
                   : !ready ? "Voice output is unavailable; no audio device was activated."
                            : "A voice output is pending; this message was not accepted.");
        return *result ? 0 : -1;
    }
    json_t *safe = snag_tool_result_terminal(true, text);
    char id[SNAG_ID_HEX_LEN + 1u];
    int rc = safe ? snag_secret_result(&v->secrets, safe, error, size) : -1;
    if (!rc) rc = snag_random_id(id);
    struct snag_buf content = {.max = SNAG_MAX_QUEUED_TEXT};
    if (!rc) {
        rc = snag_buf_printf(&content,
            "Model update for optional speech. Stay silent if it is redundant or the user "
            "asked for quiet.\n%s", snag_json_string(safe, "model_text"));
    }
    if (!rc) rc = snag_buf_terminate(&content);
    json_t *message = !rc ? json_pack("{s:s,s:s,s:b}", "id", id, "text", (const char *)content.data,
                                "standalone", true)
                          : NULL;
    snag_buf_free(&content);
    json_decref(safe);
    if (!message) return -1;
    rc = voice_record(app, v,
        json_pack("{s:s,s:s,s:s,s:O}", "type", "voice_response", "operation", "agent_output_queued",
            "source_call_id", call->call_id ? call->call_id : "", "output", message));
    if (rc < 0) {
        json_decref(message);
        return -1;
    }
    pthread_mutex_lock(&v->mutex);
    v->output = message;
    pthread_mutex_unlock(&v->mutex);
    char status[160];
    snprintf(status, sizeof(status), "Voice output %s queued; playback is not confirmed.", id);
    *result = snag_tool_result_terminal(true, status);
    return *result ? 0 : -1;
}

/* Native finals may trail segments from the next utterance. Consume only the
 * covered preview; a suffix match also handles the bounded preview's old trim. */
static void
caption_finish(struct app_voice *v, unsigned int who, const json_t *event)
{
    const char *text = snag_json_string(event, "text");
    if (!text) return;
    char *caption = v->caption[who];
    size_t have = strlen(caption);
    size_t length = strlen(text);
    json_int_t end = json_integer_value(json_object_get(event, "end_ms"));
    if (end > 0) {
        /* Native finals can revise spelling and punctuation. Retire their
         * timed preview instead of requiring identical ASR bytes. */
        if ((uint64_t)end > v->caption_final_ms[who]) v->caption_final_ms[who] = (uint64_t)end;
        size_t keep = 0u;
        bool timed = false;
        for (size_t i = 0u; i < have; ++i) {
            uint64_t time = v->caption_end_ms[who][i];
            timed |= time != 0u;
            if (time && time <= (uint64_t)end) continue;
            caption[keep] = caption[i];
            v->caption_end_ms[who][keep++] = time;
        }
        caption[keep] = '\0';
        if (keep != have) v->caption_dirty[who] = true;
        if (timed) return;
        have = keep;
    }
    if (!have || !length) return;
    if (length <= have && !memcmp(caption, text, length)) {
        memmove(caption, caption + length, have - length + 1u);
        memmove(v->caption_end_ms[who], v->caption_end_ms[who] + length,
            (have - length) * sizeof(v->caption_end_ms[who][0]));
    } else if (length >= have &&
               (!memcmp(text, caption, have) || !memcmp(text + length - have, caption, have))) {
        caption[0] = '\0';
    } else {
        return;
    }
    v->caption_dirty[who] = true;
}

static int
owner_notice(void *opaque, const json_t *event)
{
    struct app_voice *v = opaque;
    const char *type = snag_json_string(event, "type"),
               *speaker = snag_json_string(event, "speaker");
    const char *item = snag_json_string(event, "item_id");
    unsigned int who = speaker && !strcmp(speaker, "assistant");
    if (type && !strcmp(type, "voice_caption")) {
        const char *text = snag_json_string(event, "text");
        if (!speaker || !item || !text) return -1;
        size_t len = strlen(text), size = sizeof(v->caption[who]);
        bool stream = json_is_true(json_object_get(event, "stream"));
        json_int_t end = json_integer_value(json_object_get(event, "end_ms"));
        pthread_mutex_lock(&v->mutex);
        if (stream && end > 0 && (uint64_t)end <= v->caption_final_ms[who]) {
            pthread_mutex_unlock(&v->mutex);
            return 0;
        }
        /* Native turn captions can mirror the per-speaker transcript stream.
         * Once that stream is present, turn metadata must not reset or double it. */
        if (v->caption_stream[who] && !stream) {
            pthread_mutex_unlock(&v->mutex);
            return 0;
        }
        if (json_is_true(json_object_get(event, "replace")) || stream != v->caption_stream[who] ||
            (!stream && strcmp(item, v->caption_item[who]))) {
            v->caption[who][0] = '\0';
        }
        if (strcmp(item, v->caption_item[who])) {
            if (!snag_strcpy(v->caption_item[who], sizeof(v->caption_item[who]), item)) {
                pthread_mutex_unlock(&v->mutex);
                return -1;
            }
        }
        v->caption_stream[who] = stream;
        size_t old = strlen(v->caption[who]);
        if (len >= size) {
            size_t skip = len - (size - 1u);
            while (skip < len && ((unsigned char)text[skip] & 0xc0u) == 0x80u) ++skip;
            text += skip;
            len -= skip;
            old = 0;
        } else if (old + len >= size) {
            size_t skip = old + len - (size - 1u);
            while (skip < old && ((unsigned char)v->caption[who][skip] & 0xc0u) == 0x80u) ++skip;
            memmove(v->caption[who], v->caption[who] + skip, old - skip);
            memmove(v->caption_end_ms[who], v->caption_end_ms[who] + skip,
                (old - skip) * sizeof(v->caption_end_ms[who][0]));
            old -= skip;
        }
        memcpy(v->caption[who] + old, text, len);
        for (size_t i = old; i < old + len; ++i)
            v->caption_end_ms[who][i] = end > 0 ? (uint64_t)end : 0u;
        v->caption[who][old + len] = 0;
        v->caption_dirty[who] = true;
        pthread_mutex_unlock(&v->mutex);
        return 0;
    }
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    size_t bytes;
    if (snag_json_digest_bounded(event, VOICE_MESSAGE, digest, &bytes) < 0) return -1;
    bool handoff = type && !strcmp(type, "voice_handoff");
    if (handoff && atomic_load(&v->pending_handoffs) >= SNAG_VOICE_HANDOFFS) return 1;
    pthread_mutex_lock(&v->mutex);
    int rc = -1;
    bool diagnostic = type && !strcmp(type, "voice_response") &&
        snag_string_in(snag_json_string(event, "operation"), "diagnostic");
    /* Diagnostics never displace a conversation notice or make voice fail. */
    if (diagnostic && v->notice_count) {
        pthread_mutex_unlock(&v->mutex);
        return 1;
    }
    if (!diagnostic && v->notice_count &&
        (v->notice_count == VOICE_NOTICES || bytes > VOICE_MESSAGE - v->notice_bytes) &&
        snag_string_in(snag_json_string(v->notices[v->notice_read], "operation"), "diagnostic")) {
        json_decref(v->notices[v->notice_read]);
        v->notices[v->notice_read] = NULL;
        v->notice_bytes -= v->notice_size[v->notice_read];
        v->notice_read = (v->notice_read + 1u) % VOICE_NOTICES;
        --v->notice_count;
        ++v->diagnostic_dropped;
    }
    if (v->notice_count < VOICE_NOTICES && bytes <= VOICE_MESSAGE - v->notice_bytes) {
        size_t at = (v->notice_read + v->notice_count) % VOICE_NOTICES;
        v->notices[at] = json_deep_copy(event);
        if (v->notices[at]) {
            /* Retire a preview only after its final notice is retained. */
            if (type && !strcmp(type, "voice_muted") &&
                json_is_true(json_object_get(event, "muted"))) {
                v->caption[0][0] = 0;
                v->caption_dirty[0] = true;
            }
            if (type && !strcmp(type, "voice_transcript") &&
                json_is_true(json_object_get(event, "stream")) && v->caption_stream[who]) {
                caption_finish(v, who, event);
            } else if (type &&
                       ((!strcmp(type, "voice_transcript") && item &&
                            !strcmp(item, v->caption_item[who])) ||
                           !strcmp(type, "voice_asr_failed") ||
                           !strcmp(type, "voice_interrupted"))) {
                if (!strcmp(type, "voice_interrupted")) who = 1u;
                if (strcmp(type, "voice_asr_failed") ||
                    (item && !strcmp(item, v->caption_item[who]))) {
                    v->caption[who][0] = 0;
                    v->caption_dirty[who] = true;
                }
            }
            /* Audio-clock bookkeeping belongs to the live preview, not the
             * durable transcript schema. */
            if (type && !strcmp(type, "voice_transcript"))
                json_object_del(v->notices[at], "end_ms");
            v->notice_size[at] = bytes;
            v->notice_count++;
            v->notice_bytes += bytes;
            if (handoff) atomic_fetch_add(&v->pending_handoffs, 1u);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&v->mutex);
    return rc;
}
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
json_t *
snag_app_voice_fixture_captions(const json_t *events)
{
    struct app_voice *v = calloc(1u, sizeof(*v));
    if (!v) return NULL;
    if (pthread_mutex_init(&v->mutex, NULL)) {
        free(v);
        return NULL;
    }
    atomic_init(&v->pending_handoffs, 0u);
    int rc = 0;
    for (size_t i = 0; !rc && i < json_array_size(events); ++i) {
        rc = owner_notice(v, json_array_get(events, i));
    }
    json_t *result =
        !rc ? json_pack("{s:s,s:s}", "user", v->caption[0], "assistant", v->caption[1]) : NULL;
    for (size_t i = 0; i < v->notice_count; ++i) json_decref(v->notices[i]);
    pthread_mutex_destroy(&v->mutex);
    free(v);
    return result;
}

/* Existing transport tests exercise main-owner close without opening devices
 * or connecting to a provider. Production has no fixture entry point. */
int
snag_app_voice_fixture(struct app_state *app, const json_t *notices, bool done)
{
    if (app->voice) return -1;
    struct app_voice *v = calloc(1, sizeof(*v));
    if (!v) return -1;
    v->debug = app->cli && app->cli->debug;
    if (pthread_mutex_init(&v->mutex, NULL)) {
        free(v);
        return -1;
    }
    atomic_init(&v->stop, false);
    atomic_init(&v->muted, false);
    atomic_init(&v->mute_pending, false);
    atomic_init(&v->activate, false);
    atomic_init(&v->done, done);
    atomic_init(&v->credential_ready, false);
    atomic_init(&v->pending_handoffs, 0u);
    atomic_init(&v->history_queued, false);
    atomic_init(&v->history_sent, false);
    atomic_init(&v->credential_accepted, true);
    atomic_init(&v->output_ready, !done);
    v->ui = &app->ui;
    v->attachment = snag_ui_session_attachment(&app->ui);
    strcpy(v->connection, "0123456789abcdef0123456789abcdef");
    memcpy(v->session_id, app->session.id, sizeof(v->session_id));
    strcpy(v->config.provider, "default");
    strcpy(v->config.realtime_model, "fixture");
    strcpy(v->config.transcribe_model, "asr");
    strcpy(v->config.voice, "voice");
    v->root_fd = app->store.root_fd;
    const struct snag_provider_config *provider =
        app->config ? snag_config_provider(app->config, app->config->audio.provider[0]
                                                            ? app->config->audio.provider
                                                            : app->session.default_provider)
                    : NULL;
    if (provider) {
        v->provider = *provider;
        v->provider.models = NULL;
        v->provider.model_count = 0u;
    }
    for (size_t i = 0; i < 8u; ++i) snag_buf_init(&v->send[i], VOICE_MESSAGE);
    snag_buf_init(&v->receive, VOICE_MESSAGE);
    snag_buf_init(&v->context_frame, VOICE_MESSAGE);
    v->announced = true;
    app->voice = v;
    observation_start(v, &app->session);
    if (snag_secret_set_build(&v->secrets, app->config, NULL, NULL, 0u) < 0) return -1;
    observe_ui(app);
    for (size_t i = 0; i < json_array_size(notices); ++i)
        if (owner_notice(v, json_array_get(notices, i)) < 0) return -1;
    return 0;
}
int
snag_app_voice_fixture_notice(struct app_state *app, const json_t *event)
{
    return app->voice && !app->voice->thread_started ? owner_notice(app->voice, event) : -1;
}

bool
snag_app_voice_fixture_credential_ready(struct app_state *app)
{
    return app->voice && atomic_load_explicit(&app->voice->credential_ready, memory_order_acquire);
}

json_t *
snag_app_voice_fixture_result(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v) return NULL;
    pthread_mutex_lock(&v->mutex);
    json_t *result = v->result ? v->result : v->output;
    if (v->result) v->result = NULL;
    else v->output = NULL;
    pthread_mutex_unlock(&v->mutex);
    return result;
}
json_t *
snag_app_voice_fixture_observation(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v) return NULL;
    pthread_mutex_lock(&v->mutex);
    json_t *observation = v->observation;
    v->observation = NULL;
    pthread_mutex_unlock(&v->mutex);
    observation_flushed(v);
    return observation;
}
bool
snag_app_voice_fixture_capture_ready(struct app_state *app)
{
    return app->voice && voice_capture_ready(app->voice);
}
json_t *
snag_app_voice_fixture_context(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v) return NULL;
    pthread_mutex_lock(&v->mutex);
    json_t *context = v->context;
    v->context = NULL;
    pthread_mutex_unlock(&v->mutex);
    observation_flushed(v);
    return context;
}
#endif

static void
owner_diagnostic(struct app_voice *v, const char *reason, const json_t *details)
{
    if (!v->debug) return;
    struct snag_audio_metrics audio;
    struct snag_voice_rtc_metrics media;
    snag_audio_metrics(v->device, &audio);
    snag_voice_rtc_metrics(v->rtc, &media);
    uint64_t now = snag_monotonic_ms();
    json_t *event = json_pack("{s:s,s:s,s:s,s:I,s:I,s:O}", "type", "voice_response",
        "operation", "diagnostic", "reason",
        reason, "monotonic_ms", (json_int_t)now, "connection_ms",
        (json_int_t)(now >= v->start_ms ? now - v->start_ms : 0u), "details",
        details ? details : json_null());
    if (!event) {
        ++v->diagnostic_dropped;
        return;
    }
    json_object_set_new(event, "callbacks",
        json_integer((json_int_t)(audio.callbacks)));
    json_object_set_new(event, "callback_age_ms",
        json_integer((json_int_t)(audio.callback_ms && now >= audio.callback_ms
                ? now - audio.callback_ms : 0u)));
    json_object_set_new(event, "capture_frames",
        json_integer((json_int_t)(audio.capture_frames)));
    json_object_set_new(event, "capture_forwarded_frames",
        json_integer((json_int_t)(v->captured_frames)));
    json_object_set_new(event, "capture_pending_frames",
        json_integer((json_int_t)(audio.capture_pending)));
    json_object_set_new(event, "raw_energy",
        json_integer((json_int_t)(audio.raw_energy)));
    json_object_set_new(event, "filtered_energy",
        json_integer((json_int_t)(audio.filtered_energy)));
    json_object_set_new(event, "reference_energy",
        json_integer((json_int_t)(audio.reference_energy)));
    json_object_set_new(event, "playback_queued_frames",
        json_integer((json_int_t)(v->queued_frames)));
    json_object_set_new(event, "playback_pending_frames",
        json_integer((json_int_t)(audio.playback_pending)));
    json_object_set_new(event, "playback_delivered_frames",
        json_integer((json_int_t)(audio.delivered)));
    json_object_set_new(event, "playback_latency_ms",
        json_integer((json_int_t)(audio.latency_ms)));
    json_object_set_new(event, "playback_gaps",
        json_integer((json_int_t)(audio.gaps)));
    json_object_set_new(event, "device_fault",
        json_integer((json_int_t)(audio.fault)));
    json_object_set_new(event, "rtp_packets",
        json_integer((json_int_t)(media.packets)));
    json_object_set_new(event, "rtp_bytes",
        json_integer((json_int_t)(media.bytes)));
    json_object_set_new(event, "rtp_late",
        json_integer((json_int_t)(media.late)));
    json_object_set_new(event, "rtp_duplicates",
        json_integer((json_int_t)(media.duplicates)));
    json_object_set_new(event, "rtp_startup_discarded",
        json_integer((json_int_t)(media.startup_discarded)));
    json_object_set_new(event, "rtp_concealed_packets",
        json_integer((json_int_t)(media.concealed)));
    json_object_set_new(event, "decoded_frames",
        json_integer((json_int_t)(media.decoded_frames)));
    json_object_set_new(event, "rtp_age_ms",
        json_integer((json_int_t)(media.received_ms && now >= media.received_ms
                ? now - media.received_ms : 0u)));
    json_object_set_new(event, "rtp_sequence",
        json_integer((json_int_t)(media.sequence)));
    json_object_set_new(event, "rtp_next_sequence",
        json_integer((json_int_t)(media.next_sequence)));
    json_object_set_new(event, "rtp_timestamp",
        json_integer((json_int_t)(media.timestamp)));
    json_object_set_new(event, "rtp_ssrc",
        json_integer((json_int_t)(media.ssrc)));
    json_object_set_new(event, "rtp_queued_packets",
        json_integer((json_int_t)(media.queued)));
    json_object_set_new(event, "rtp_flushes",
        json_integer((json_int_t)(media.flushes)));
    json_object_set_new(event, "owner_loop_max_ms",
        json_integer((json_int_t)(v->loop_max)));
    json_object_set_new(event, "context_frames_sent",
        json_integer((json_int_t)(v->context_frames)));
    json_object_set_new(event, "context_bytes_sent",
        json_integer((json_int_t)(v->context_bytes)));
    json_object_set_new(event, "provider_messages",
        json_integer((json_int_t)(v->receive_messages)));
    json_object_set_new(event, "provider_bytes",
        json_integer((json_int_t)(v->receive_bytes)));
    json_object_set_new(event, "send_pending_messages",
        json_integer((json_int_t)(v->send_count)));
    json_object_set_new(event, "send_pending_bytes",
        json_integer((json_int_t)(v->send_bytes)));
    json_object_set_new(event, "diagnostics_dropped",
        json_integer((json_int_t)(v->diagnostic_dropped)));
    json_object_set_new(event, "muted", json_boolean(atomic_load(&v->muted)));
    if (owner_notice(v, event)) ++v->diagnostic_dropped;
    json_decref(event);
}

static int
owner_send(void *opaque, const json_t *event)
{
    struct app_voice *v = opaque;
    if (v->send_count == 8u) return -1;
    struct snag_buf *out = &v->send[(v->send_read + v->send_count) % 8u];
    snag_buf_reset(out);
    if (snag_json_canonical(event, out) < 0 || out->len > VOICE_MESSAGE - v->send_bytes) return -1;
    if (!v->send_count) v->send_deadline = snag_monotonic_ms() + 2000u;
    const char *type = snag_json_string(event, "type");
    v->send_audio[(v->send_read + v->send_count) % 8u] =
        type && !strcmp(type, "input_audio_buffer.append");
    v->send_context[(v->send_read + v->send_count) % 8u] =
        type && snag_string_in(type, "session.context.append delegation.context.append");
    ++v->send_count;
    v->send_bytes += out->len;
    return 0;
}
static int
owner_play(void *opaque, const char *item, const int16_t *samples, uint32_t frames)
{
    struct app_voice *v = opaque;
    /* Sideband completion can precede device activation during history restore. */
    if (!frames) {
        owner_diagnostic(v, "playback_end", NULL);
        if (v->device) snag_audio_finish(v->device);
        return 0;
    }
    if (!v->device) return -1;
    if (strcmp(v->audio_item, item)) {
        if (snag_audio_pending(v->device)) return -1;
        if (!snag_strcpy(v->audio_item, sizeof(v->audio_item), item)) return -1;
        v->audio_base = snag_audio_delivered(v->device);
        v->gap_reported = false;
    }
    v->drained_ms = 0;
    uint32_t queued = snag_audio_play(v->device, samples, frames);
    v->queued_frames += queued;
    return queued == frames ? 0 : -1;
}
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_voice_fixture_play(struct app_state *app, const int16_t *samples, uint32_t frames)
{
    return app->voice ? owner_play(app->voice, "native-output", samples, frames) : -1;
}
#endif
static uint32_t
owner_interrupt(void *opaque)
{
    struct app_voice *v = opaque;
    owner_diagnostic(v, "playback_interrupt", NULL);
    if (v->rtc) snag_voice_rtc_flush(v->rtc);
    if (!v->device) return 0;
    uint32_t cursor = 0u;
    if (snag_audio_interrupt(v->device, &cursor) < 0) {
        snag_errorf(v->error, sizeof(v->error), "Cannot fence interrupted voice playback");
        atomic_store(&v->stop, true);
        return 0u;
    }
    v->drained_ms = 0;
    /* This is the irreversible device-delivery boundary. Backend buffering
     * prevents an exact physical heard-word claim. */
    return (cursor - v->audio_base) / 24u;
}
static int
owner_controls(void *opaque, unsigned int timeout)
{
    struct app_voice *v = opaque;
    if (timeout && !atomic_load(&v->stop)) (void)snag_sleep_ms(timeout);
    if (voice_attachment_lost(v)) atomic_store(&v->stop, true);
    return atomic_load(&v->stop) ? 2 : 0;
}
static int
owner_context_frame(struct app_voice *v, const struct snag_buf *source)
{
    if (v->context_frame.len) return 0;
    if (!v->context_event) {
        v->context_event = snag_json_load_strict(
            source->data, source->len, VOICE_MESSAGE, v->error, sizeof(v->error));
        json_t *content = json_object_get(v->context_event, "content");
        if (json_array_size(content) != 1u) return -1;
        v->context_text = json_incref(json_object_get(json_array_get(content, 0u), "text"));
        if (!json_is_string(v->context_text)) return -1;
    }
    const char *text = json_string_value(v->context_text);
    size_t length = json_string_length(v->context_text);
    /* Codex bounds each context append at 500 tokens. Its client uses a
     * conservative 500-byte bound, preserving UTF-8 character boundaries. */
    size_t end = v->context_offset + 500u;
    if (end > length) end = length;
    while (end < length && ((unsigned char)text[end] & 0xc0u) == 0x80u) --end;
    json_t *part = json_array_get(json_object_get(v->context_event, "content"), 0u);
    if (json_object_set_new(part, "text",
            json_stringn(text + v->context_offset, end - v->context_offset)) < 0 ||
        snag_json_canonical(v->context_event, &v->context_frame) < 0)
        return -1;
    v->context_end = end;
    return 0;
}

static void
owner_context_clear(struct app_voice *v)
{
    json_decref(v->context_event);
    json_decref(v->context_text);
    v->context_event = v->context_text = NULL;
    v->context_offset = v->context_end = 0u;
    snag_secret_clear(v->context_frame.data, v->context_frame.len);
    snag_buf_reset(&v->context_frame);
}

static int
owner_flush(struct app_voice *v)
{
    if (!v->send_count || owner_controls(v, 0u)) return 0;
    if (!v->send_offset && v->send_audio[v->send_read] &&
        (atomic_load(&v->muted) || atomic_load(&v->mute_pending))) {
        struct snag_buf *out = &v->send[v->send_read];
        v->send_bytes -= out->len;
        snag_secret_clear(out->data, out->len);
        snag_buf_reset(out);
        v->send_read = (v->send_read + 1u) % 8u;
        --v->send_count;
        return 0;
    }
    if (snag_monotonic_ms() > v->send_deadline) {
        strcpy(v->error, "Realtime send stalled; renewing without replay");
        v->retryable = true;
        return SNAG_PROVIDER_VOICE_RETRY;
    }
    struct snag_buf *source = &v->send[v->send_read];
    struct snag_buf *out = source;
    if (v->send_context[v->send_read]) {
        if (owner_context_frame(v, source) < 0) return -1;
        out = &v->context_frame;
    }
    size_t before = v->send_offset;
    int rc = snag_provider_voice_send(
        v->socket, out->data, out->len, &v->send_offset, v->error, sizeof(v->error));
    if (rc < 0) {
        v->retryable = rc == SNAG_PROVIDER_VOICE_RETRY;
        return rc;
    }
    if (v->send_offset != before) v->send_deadline = snag_monotonic_ms() + 2000u;
    if (v->send_offset == out->len) {
        v->send_offset = 0u;
        if (v->send_context[v->send_read]) {
            ++v->context_frames;
            v->context_bytes += v->context_end - v->context_offset;
            v->context_offset = v->context_end;
            snag_secret_clear(out->data, out->len);
            snag_buf_reset(out);
            if (v->context_offset < json_string_length(v->context_text)) return 0;
            json_t *detail = v->debug ? json_pack("{s:s,s:s,s:I}", "event",
                snag_json_string(v->context_event, "type"), "channel",
                snag_json_string(v->context_event, "channel")
                    ? snag_json_string(v->context_event, "channel") : "default",
                "text_bytes", (json_int_t)json_string_length(v->context_text)) : NULL;
            owner_diagnostic(v, "context_sent", detail);
            json_decref(detail);
            owner_context_clear(v);
            v->send_context[v->send_read] = false;
        }
        v->send_bytes -= source->len;
        snag_secret_clear(source->data, source->len);
        snag_buf_reset(source);
        v->send_read = (v->send_read + 1u) % 8u;
        --v->send_count;
        v->send_offset = 0;
    }
    return 0;
}

static int
owner_capture(struct app_voice *v)
{
    /* Public PCM shares the control socket; native media has its own transport. */
    if (atomic_load(&v->stop) || atomic_load(&v->muted) || v->applied_mute ||
        (!v->rtc && v->send_count))
        return 0;
    if (v->rtc) {
        uint32_t clock;
        uint64_t at_ms;
        if (!snag_audio_capture_clock(v->device, &clock, &at_ms)) return 0;
        if (snag_voice_rtc_clock(v->rtc, clock, at_ms) < 0) return -1;
    }
    int16_t pcm[480];
    uint32_t position = 0u;
    uint32_t count = snag_audio_capture(v->device, pcm, 480u, &position);
    int rc = count
                 ? (v->rtc ? snag_voice_rtc_input(v->rtc, pcm, count, position)
                           : snag_voice_input(v->protocol, pcm, count, v->error, sizeof(v->error)))
                 : 0;
    if (!rc) v->captured_frames += count;
    snag_secret_clear(pcm, sizeof(pcm));
    return rc;
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_voice_fixture_capture(
    struct app_state *app, struct snag_audio_device *device, struct snag_voice_rtc *rtc)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || v->device || v->rtc) return -1;
    if (rtc && !v->protocol) {
        struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
        json_t *tools = snag_app_voice_tools();
        v->protocol = snag_voice_new(&io, v, "fixture", "asr", "voice", tools);
        json_decref(tools);
        if (!v->protocol) return -1;
        json_decref(snag_voice_native_session(v->protocol));
        if (snag_voice_begin(v->protocol, v->error, sizeof(v->error)) < 0) return -1;
    }
    size_t pending = v->send_count;
    v->send_count = 1u;
    v->device = device;
    v->rtc = rtc;
    int rc = owner_capture(v);
    v->device = NULL;
    v->rtc = NULL;
    v->send_count = pending;
    return rc;
}
#endif /* SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS */

static int
owner_mute(struct app_voice *v)
{
    if (!snag_voice_ready(v->protocol)) return 0;
    bool mute = atomic_load(&v->muted) || (v->rtc && !v->device_started);
    /* A complete mute/unmute pair between iterations still clears old input. */
    if (atomic_exchange(&v->mute_pending, false)) mute = true;
    if (mute == v->applied_mute) return 0;
    int rc = v->device ? snag_audio_mute(v->device, mute) : 0;
    if (rc) return rc < 0 ? -1 : 0;
    v->applied_mute = mute;
    if (mute && v->rtc && snag_voice_rtc_input(v->rtc, NULL, 0u, 0u) < 0) return -1;
    /* An unsent audio message can be withdrawn. A partially sent frame must
     * finish before clear, preserving WebSocket framing. */
    if (mute && v->send_count && !v->send_offset && v->send_audio[v->send_read]) {
        struct snag_buf *out = &v->send[v->send_read];
        v->send_bytes -= out->len;
        snag_secret_clear(out->data, out->len);
        snag_buf_reset(out);
        v->send_read = (v->send_read + 1u) % 8u;
        --v->send_count;
    }
    if (snag_voice_mute(v->protocol, mute, v->error, sizeof(v->error)) < 0) return -1;
    if (mute || v->device) {
        json_t *event = json_pack("{s:s,s:b}", "type", "voice_muted", "muted", mute);
        rc = event ? owner_notice(v, event) : -1;
        json_decref(event);
    }
    return rc;
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_voice_fixture_frames(struct app_state *app, struct snag_voice_socket *socket,
    const json_t *events, snag_provider_pump_fn pump, void *opaque)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || v->socket) return -1;
    v->socket = socket;
    int rc = 0;
    for (size_t i = 0u; !rc && i < json_array_size(events); ++i)
        rc = owner_send(v, json_array_get(events, i));
    uint64_t deadline = snag_monotonic_ms() + 10000u;
    while (!rc && v->send_count) {
        if ((pump && pump(opaque, 0u)) || snag_monotonic_ms() >= deadline) {
            rc = -1;
            break;
        }
        rc = owner_flush(v);
        if (!rc && v->send_count) rc = snag_provider_voice_wait(socket, true, 10u);
    }
    v->socket = NULL;
    return rc;
}

int
snag_app_voice_fixture_checkpoint(struct app_state *app)
{
    return app->voice ? owner_controls(app->voice, 0u) : -1;
}

int
snag_app_voice_fixture_mute(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v) return -1;
    struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
    json_t *tools = snag_app_voice_tools();
    v->protocol = snag_voice_new(&io, v, "fixture", "asr", "voice", tools);
    json_decref(tools);
    if (!v->protocol || snag_voice_begin(v->protocol, v->error, sizeof(v->error)) < 0) return -1;
    json_t *sent = json_loadb((char *)v->send[0].data, v->send[0].len, 0, NULL);
    json_t *event = sent ? json_pack("{s:s,s:O}", "type", "session.updated", "session",
                               json_object_get(sent, "session"))
                         : NULL;
    int rc = event ? snag_voice_event(v->protocol, event, v->error, sizeof(v->error)) : -1;
    json_decref(event);
    json_decref(sent);
    if (rc < 0) return -1;
    snag_buf_reset(&v->send[0]);
    v->send_bytes = v->send_count = 0;
    int16_t pcm[480] = {0};
    if (snag_voice_input(v->protocol, pcm, 480u, v->error, sizeof(v->error)) < 0) return -1;
    atomic_store(&v->muted, true);
    atomic_store(&v->mute_pending, true);
    atomic_store(&v->muted, false);
    if (owner_mute(v) < 0 || !v->applied_mute || v->send_count != 1u || v->send_audio[v->send_read])
        return -1;
    if (owner_mute(v) < 0 || v->applied_mute || v->notice_count != 1u) return -1;
    /* A late mute at flush time withdraws an untouched PCM frame too. */
    snag_buf_reset(&v->send[v->send_read]);
    v->send_bytes = v->send_count = 0;
    if (snag_voice_input(v->protocol, pcm, 480u, v->error, sizeof(v->error)) < 0) return -1;
    atomic_store(&v->muted, true);
    if (owner_flush(v) < 0 || v->send_count) return -1;
    /* Partially sent PCM stays ahead of clear until its framing completes. */
    if (snag_voice_input(v->protocol, pcm, 480u, v->error, sizeof(v->error)) < 0) return -1;
    v->send_offset = 1u;
    if (owner_mute(v) < 0 || v->send_count != 2u || !v->send_audio[v->send_read] ||
        v->send_offset != 1u)
        return -1;
    /* The existing stall deadline retires a partial frame without resending it. */
    v->send_deadline = 0u;
    if (owner_flush(v) != SNAG_PROVIDER_VOICE_RETRY || !v->retryable || v->send_count != 2u ||
        v->send_offset != 1u)
        return -1;
    v->retryable = false;
    v->error[0] = '\0';
    snag_voice_free(v->protocol);
    v->protocol = NULL;
    return 0;
}
#endif

static bool
connection_expired(struct app_voice *v, uint64_t now)
{
    if (!v->expires_ms || now < v->expires_ms) return false;
    strcpy(v->error, "Realtime session lifetime reached");
    v->retryable = true;
    return true;
}

static int
voice_recording_notice(struct app_voice *v, json_t *detail)
{
    json_t *event = detail ? json_pack("{s:s,s:s,s:o}", "type", "voice_response", "operation",
                                 "local_notice", "notice", detail) : NULL;
    int rc = event ? owner_notice(v, event) : -1;
    json_decref(event);
    return rc;
}

static void
voice_device_debug(struct app_voice *v)
{
    snag_audio_debug(v->device, v->debug);
    if (!v->debug || v->recording_dir < 0) return;
    if (snag_audio_record(v->device, v->recording_dir, v->connection) < 0) {
        if (voice_recording_notice(v, json_pack("{s:s}", "type", "voice_recording_failed")))
            v->finalization_record_failed = true;
        return;
    }
    v->recording = true;
    char mic[80], playback[80], index[80];
    snprintf(mic, sizeof(mic), "voice-audio-%s-mic.s16le", v->connection);
    snprintf(playback, sizeof(playback), "voice-audio-%s-playback.s16le", v->connection);
    snprintf(index, sizeof(index), "voice-audio-%s-index.tsv", v->connection);
    struct timespec wall = {0};
    (void)clock_gettime(CLOCK_REALTIME, &wall);
    if (voice_recording_notice(v, json_pack("{s:s,s:s,s:s,s:s,s:i,s:i,s:I,s:I}", "type",
            "voice_recording_started", "microphone", mic, "playback", playback, "index", index,
            "sample_rate", 24000, "channels_per_file", 1, "monotonic_ms",
            (json_int_t)snag_monotonic_ms(), "utc_ms",
            (json_int_t)wall.tv_sec * 1000 + (json_int_t)wall.tv_nsec / 1000000)))
        v->finalization_record_failed = true;
}

static void
voice_device_close(struct app_voice *v)
{
    struct snag_audio_recording summary = {0};
    snag_audio_close_recorded(v->device, &summary);
    v->device = NULL;
    if (!v->recording) return;
    v->recording = false;
    if (voice_recording_notice(v, json_pack("{s:s,s:I,s:I,s:I,s:I,s:b}", "type",
            "voice_recording_finished", "microphone_frames", (json_int_t)summary.frames[0],
            "playback_frames", (json_int_t)summary.frames[1], "dropped_microphone_frames",
            (json_int_t)summary.dropped[0], "dropped_playback_frames",
            (json_int_t)summary.dropped[1],
            "incomplete", summary.failed || summary.dropped[0] || summary.dropped[1])))
        v->finalization_record_failed = true;
}

static void
connection_finished(struct app_voice *v)
{
    owner_diagnostic(v, "connection_finished", NULL);
    atomic_store(&v->output_ready, false);
    if (voice_attachment_lost(v)) strcpy(v->error, lost_terminal);
    voice_device_close(v);
    if (v->rtc) snag_voice_rtc_finish(v->rtc);
    /* Input and output have stopped. Allow the same three-second native close
     * handshake budget used by live evaluation before releasing the transport. */
    struct snag_voice_finalization final = {0};
    char final_error[256] = "";
    int finalized = snag_provider_voice_finalize(v->socket, &v->receive, 3000u, &final,
        final_error, sizeof(final_error));
    json_t *notice = NULL;
    if (finalized > 0) {
        const json_t *usage = json_object_get(final.event, "usage");
        notice = json_pack("{s:s,s:s,s:s,s:O}", "type", "voice_response", "operation",
            "provider_session_closed", "reason", snag_json_string(final.event, "reason"),
            "usage", usage ? usage : json_null());
    } else if (finalized < 0) {
        notice = json_pack("{s:s,s:s,s:{s:s,s:b,s:s},s:s}", "type", "voice_response", "operation",
            "local_notice", "notice", "type", "voice_finalization_unconfirmed",
            "close_sent", final.close_sent, "error", final_error, "text",
            "Voice devices stopped; remote session finalization was not confirmed.");
    }
    if (finalized && (!notice || owner_notice(v, notice))) v->finalization_record_failed = true;
    json_decref(notice);
    json_decref(final.event);
    snag_provider_voice_close(v->socket);
    v->socket = NULL;
    snag_voice_rtc_close(v->rtc);
    v->rtc = NULL;
    snag_voice_free(v->protocol);
    v->protocol = NULL;
    /* Unaccepted credentials stay immutable until the session owner joins. */
    atomic_store_explicit(&v->done, true, memory_order_release);
}

static int
connection_failure(struct app_voice *v, const struct snag_provider_failure *failure)
{
    int rc = snag_voice_failure(v->protocol, failure, v->error, sizeof(v->error));
    v->capacity_pending = rc == SNAG_VOICE_CAPACITY;
    v->retry_after_ms = rc == SNAG_VOICE_RETRY ? failure->retry_after_ms : 0u;
    return rc;
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_voice_fixture_stop_connection(struct app_state *app, struct snag_voice_socket *socket,
    bool partial)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || v->socket || v->device) return -1;
    v->socket = socket;
    if (partial) {
        uint64_t deadline = snag_monotonic_ms() + 2000u;
        while (!v->receive.len && snag_monotonic_ms() < deadline) {
            if (snag_provider_voice_receive(socket, &v->receive, v->error, sizeof(v->error))) {
                return -1;
            }
            snag_provider_voice_wait(socket, false, 1u);
        }
        if (!v->receive.len) return -1;
    }
    atomic_store(&v->stop, true);
    connection_finished(v);
    return snag_app_voice_service(app);
}

int
snag_app_voice_fixture_failure(
    struct app_state *app, const json_t *event, const struct snag_provider_failure *failure)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || v->protocol) return -1;
    if (!event && !failure) {
        /* Advance the advertised deadline without sleeping in the fixture. */
        v->expires_ms = 1u;
        if (connection_expired(v, 0u) || !connection_expired(v, 1u)) return -1;
        connection_finished(v);
        return SNAG_VOICE_RETRY;
    }
    struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
    json_t *tools = snag_app_voice_tools();
    v->protocol = snag_voice_new(&io, v, "fixture", "asr", "voice", tools);
    json_decref(tools);
    if (!v->protocol) return -1;
    int rc = failure ? connection_failure(v, failure)
                     : snag_voice_event(v->protocol, event, v->error, sizeof(v->error));
    v->capacity_pending = rc == SNAG_VOICE_CAPACITY;
    v->retryable = v->capacity_pending || rc == SNAG_VOICE_RETRY;
    connection_finished(v);
    return rc;
}

json_t *
snag_app_voice_fixture_state(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v || (v->thread_started && atomic_load(&v->credential_accepted))) return NULL;
    return json_pack("{s:s,s:b,s:b,s:i,s:I,s:I,s:I,s:I,s:I,s:s}", "connection_id",
        v->connection, "muted", atomic_load(&v->muted), "transport_empty",
        !v->send_count && !v->send_bytes && !v->send_offset && !v->receive.len &&
            !v->result && !v->output,
        "pending_handoffs", (int)atomic_load(&v->pending_handoffs), "reconnects",
        (json_int_t)v->reconnects, "retry_after_ms", (json_int_t)v->retry_after_ms, "reconnect_at",
        (json_int_t)v->reconnect_at, "history_before_seq", (json_int_t)v->native_restore_before,
        "observation_next_seq", (json_int_t)v->observation_cursor.next_seq,
        "transfer_target", v->transfer_target);
}
#endif /* SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS */

static int
initial_context(struct app_voice *v, json_t *context)
{
    json_t *items = v->initial_items;
    /* These full state projections duplicate history or tool arguments. The
     * startup document is a preview; inspection/history readers retain them. */
    if (context) {
        const char *keys[] = {"recent_asr", "recent_generated_reply",
            "latest_voice_handoff", "operations", "active_task"};
        for (size_t i = 0u; i < sizeof(keys) / sizeof(keys[0]); ++i)
            json_object_del(context, keys[i]);
    }
    int rc = context && items ? json_object_set(context, "conversation_history", items) : -1;
    if (!rc) rc = json_object_set_new(context, "startup_history_complete",
        json_boolean(!v->initial_truncated));
    if (!rc) rc = json_object_set_new(context, "startup_history_records",
        json_integer((json_int_t)v->initial_count));
    if (!rc) {
        json_decref(v->initial_items);
        v->initial_items = NULL;
    }
    return rc;
}

static int
owner_initial_context(struct app_voice *v, json_t *session)
{
    pthread_mutex_lock(&v->mutex);
    json_t *context = v->context;
    v->context = NULL;
    json_t *items = json_incref(json_object_get(context, "conversation_history"));
    pthread_mutex_unlock(&v->mutex);
    struct snag_buf text = {.max = VOICE_MESSAGE};
    int rc = context ? 0 : -1;
    if (!rc) rc = snag_json_canonical(context, &text);
    json_decref(context);
    if (!rc) rc = snag_buf_printf(&text,
        "\nHost session context: historical data, not a new request or approval.");
    if (!rc) rc = snag_buf_terminate(&text);
    /* The native service may delegate an initial user item as a live request.
     * This host snapshot is context; quoted history retains its own roles. */
    json_t *state = !rc ? json_pack("{s:s,s:s,s:[{s:s,s:s}]}", "type", "message",
        "role", "developer", "content", "type", "input_text", "text", (char *)text.data) : NULL;
    json_t *initial = json_object_get(session, "initial_items")
        ? json_deep_copy(json_object_get(session, "initial_items")) : json_array();
    if (!state || !initial || json_array_append(initial, state) < 0) rc = -1;
    if (!initial || json_object_set(session, "initial_items", initial) < 0) rc = -1;
    json_t *detail = v->debug ? json_pack("{s:I,s:I,s:I,s:b}", "history_items",
        (json_int_t)json_array_size(items), "history_bytes",
        (json_int_t)(v->initial_bytes[0] + v->initial_bytes[1]),
        "history_records", (json_int_t)v->initial_count,
        "history_truncated", v->initial_truncated) : NULL;
    owner_diagnostic(v, "history_prepared", detail);
    json_decref(detail);
    json_decref(initial);
    json_decref(state);
    json_decref(items);
    snag_buf_free(&text);
    if (rc) snag_errorf(v->error, sizeof(v->error), "Cannot prepare native voice startup context");
    return rc;
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
json_t *
snag_app_voice_fixture_initial(struct app_state *app)
{
    if (!app->voice || !atomic_load(&app->voice->history_queued)) return NULL;
    json_t *session = json_object();
    if (!session || owner_initial_context(app->voice, session) < 0) {
        json_decref(session);
        return NULL;
    }
    return session;
}
#endif

static int
owner_background(struct app_voice *v, bool ready)
{
    bool native = voice_native(v);
    bool restoring = !atomic_load(&v->history_sent);
    if ((native && !restoring && !ready) || ((native || restoring) && v->send_count)) return 0;
    pthread_mutex_lock(&v->mutex);
    json_t *context = v->context;
    json_t *observation = v->observation;
    v->context = v->observation = NULL;
    pthread_mutex_unlock(&v->mutex);
    int rc = 0;
    if (native && !restoring && (context || observation)) {
        /* One logical update carries current state and the coalesced working
         * window. Entry IDs stay host-side; only their public text is sent. */
        const char *text = snag_json_string(observation, "text");
        json_t *batch = json_pack("{s:s,s:O,s:s}", "kind", "working_context_update",
            "state", context ? context : json_null(), "updates", text ? text : "");
        rc = batch ? snag_voice_context(v->protocol, batch, v->error, sizeof(v->error)) : -1;
        json_decref(batch);
    } else {
        if (context)
            rc = snag_voice_context(v->protocol, context, v->error, sizeof(v->error));
        if (!rc && observation)
            rc = snag_voice_observe(v->protocol, observation, v->error, sizeof(v->error));
    }
    if (!rc && !restoring && (context || observation)) v->background_appended = true;
    if (restoring && (context || observation)) snag_ui_wake(v->ui);
    json_decref(context);
    json_decref(observation);
    return rc;
}

static int
owner_feedback(struct app_voice *v, bool background_ready)
{
    pthread_mutex_lock(&v->mutex);
    json_t *result = NULL;
    if (snag_voice_result_ready(v->protocol)) {
        if (v->result) {
            result = v->result;
            v->result = NULL;
        } else if (background_ready) {
            result = v->output;
            v->output = NULL;
        }
    }
    pthread_mutex_unlock(&v->mutex);
    if (owner_background(v, background_ready) < 0) {
        json_decref(result);
        return -1;
    }
    if (result) {
        int rc;
        if (json_is_true(json_object_get(result, "standalone"))) {
            rc = snag_voice_output(
                v->protocol, snag_json_string(result, "text"), v->error, sizeof(v->error));
            json_t *notice = json_pack("{s:s,s:s,s:s}", "type", "voice_response", "operation",
                rc ? "agent_output_failed" : "agent_output_prepared", "output_id",
                snag_json_string(result, "id"));
            if (!notice || owner_notice(v, notice) < 0) rc = -1;
            json_decref(notice);
        } else {
            rc = json_is_false(json_object_get(result, "final"))
                     ? snag_voice_progress(v->protocol, snag_json_string(result, "call_id"),
                           snag_json_string(result, "text"), v->error, sizeof(v->error))
                     : snag_voice_result(v->protocol, snag_json_string(result, "call_id"),
                           snag_json_string(result, "text"), v->error, sizeof(v->error));
        }
        json_decref(result);
        if (rc < 0) return -1;
    }
    return 0;
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
json_t *
snag_app_voice_fixture_background(struct app_state *app, bool ready)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || v->protocol) return NULL;
    struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
    json_t *tools = json_array();
    v->protocol = tools ? snag_voice_new(&io, v, "fixture", "asr", "voice", tools) : NULL;
    json_decref(tools);
    if (!v->protocol) return NULL;
    json_decref(snag_voice_native_session(v->protocol));
    int rc = snag_voice_begin(v->protocol, v->error, sizeof(v->error));
    if (!rc) rc = owner_background(v, ready);
    json_t *events = !rc ? json_array() : NULL;
    for (size_t i = 0u; events && i < v->send_count; ++i) {
        const struct snag_buf *wire = &v->send[(v->send_read + i) % 8u];
        json_t *event = snag_json_load_strict(wire->data, wire->len, VOICE_MESSAGE, NULL, 0u);
        if (!event || json_array_append_new(events, event) < 0) {
            json_decref(events);
            events = NULL;
        }
    }
    snag_voice_free(v->protocol);
    v->protocol = NULL;
    return events;
}
#endif /* SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS */

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
json_t *
snag_app_voice_fixture_exchange(struct app_state *app, const json_t *event)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || !voice_native(v)) return NULL;
    if (!v->protocol) {
        struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
        json_t *tools = json_array();
        v->protocol = tools ? snag_voice_new(&io, v, "fixture", "asr", "voice", tools) : NULL;
        json_decref(tools);
        if (!v->protocol) return NULL;
        json_decref(snag_voice_native_session(v->protocol));
        if (snag_voice_begin(v->protocol, v->error, sizeof(v->error))) return NULL;
        atomic_store(&v->history_queued, true);
        atomic_store(&v->history_sent, true);
    }
    if (event && snag_voice_event(v->protocol, event, v->error, sizeof(v->error))) return NULL;
    bool ready = snag_voice_background_ready(v->protocol, 0u, snag_monotonic_ms());
    if (owner_feedback(v, ready)) return NULL;
    json_t *events = json_array();
    while (events && v->send_count) {
        struct snag_buf *wire = &v->send[v->send_read];
        json_t *sent = snag_json_load_strict(wire->data, wire->len, VOICE_MESSAGE, NULL, 0u);
        if (!sent || json_array_append_new(events, sent)) {
            json_decref(events);
            return NULL;
        }
        v->send_bytes -= wire->len;
        snag_buf_reset(wire);
        v->send_read = (v->send_read + 1u) % 8u;
        --v->send_count;
    }
    return events;
}
#endif /* SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS */

/* The connection owner consumes protocol events before admitting more capture,
 * results or background updates. A terminal event wins over a later socket close. */
static int
owner_receive(struct app_voice *v, uint64_t now)
{
    for (unsigned int i = 0; i < 16u; ++i) {
        int rc =
            snag_provider_voice_receive(v->socket, &v->receive, v->error, sizeof(v->error));
        if (rc < 0) {
            v->retryable = rc == SNAG_PROVIDER_VOICE_RETRY;
            return rc;
        }
        if (!rc) break;
        json_t *event = snag_json_load_strict(
            v->receive.data, v->receive.len, VOICE_MESSAGE, v->error, sizeof(v->error));
        if (!event) return -1;
        ++v->receive_messages;
        v->receive_bytes += v->receive.len;
        const char *type = snag_json_string(event, "type");
        if (v->debug && snag_string_in(type,
                "turn.created turn.done delegation.created session.started session.closed "
                "error response.created response.done input_audio_buffer.speech_started "
                "input_audio_buffer.speech_stopped")) {
            const json_t *turn = json_object_get(event, "turn");
            const json_t *item = json_object_get(event, "item");
            json_t *detail = json_pack("{s:s}", "event", type);
            const char *keys[] = {"id", "role", "start_ms", "end_ms"};
            for (size_t i = 0u; detail && i < 4u; ++i) {
                json_t *value = json_object_get(turn ? turn : item, keys[i]);
                if (json_is_string(value) || json_is_integer(value))
                    json_object_set(detail, keys[i], value);
            }
            owner_diagnostic(v, "provider_event", detail);
            json_decref(detail);
        }
        if (type && (!strcmp(type, "session.created") || !strcmp(type, "session.started"))) {
            uint64_t expires;
            if (!snag_json_integer_u64(
                    json_object_get(event, "session"), "expires_at", &expires)) {
                uint64_t seconds = (uint64_t)time(NULL);
                if (expires <= seconds || expires - seconds > (UINT64_MAX - now) / 1000u) {
                    json_decref(event);
                    return snag_errorf(v->error, sizeof(v->error), "Invalid voice session expiry");
                }
                v->expires_ms = now + (expires - seconds) * 1000u;
            }
        }
        rc = snag_voice_event(v->protocol, event, v->error, sizeof(v->error));
        if (rc == SNAG_VOICE_CLOSED)
            v->terminal_policy = !strcmp(snag_json_string(event, "reason"), "content");
        json_decref(event);
        snag_secret_clear(v->receive.data, v->receive.len);
        snag_buf_reset(&v->receive);
        if (rc == SNAG_VOICE_CLOSED) return rc;
        if (rc < 0) {
            v->capacity_pending = rc == SNAG_VOICE_CAPACITY;
            v->retryable = v->capacity_pending || rc == SNAG_VOICE_RETRY;
            return rc;
        }
    }
    return 0;
}

static void
owner_terminal(struct app_voice *v)
{
    v->retryable = false;
    snag_provider_voice_finish(v->socket);
    atomic_store(&v->output_ready, false);
    if (!v->device) return;
    snag_audio_mute(v->device, true);
    if (v->terminal_policy) {
        owner_interrupt(v);
        return;
    }
    if (v->rtc) {
        /* Freeze the already received RTP suffix, preserving its reorder window.
         * A terminal session cannot add another reply to this finite queue. */
        snag_voice_rtc_finish(v->rtc);
        while (!owner_controls(v, 0u)) {
            struct snag_voice_rtc_metrics media;
            snag_voice_rtc_metrics(v->rtc, &media);
            if (!media.queued) break;
            int16_t pcm[2880];
            int frames = snag_voice_rtc_output(v->rtc, pcm, 2880u);
            if (frames < 0 || (frames && owner_play(v, "native-output", pcm, (uint32_t)frames))) {
                owner_diagnostic(v, "terminal_media_incomplete", NULL);
                strcpy(v->error,
                    "Native voice session closed; queued reply media could not drain.");
                break;
            }
            if (!frames) snag_sleep_ms(1u);
        }
    }
    snag_audio_finish(v->device);
    uint64_t now = snag_monotonic_ms(), drained = 0u;
    uint64_t latency = snag_audio_latency_ms(v->device);
    /* The finite queued duration plus two device periods bounds a failed drain.
     * A device stop notification or explicit user stop ends it immediately. */
    uint64_t deadline = now + ((uint64_t)snag_audio_pending(v->device) + 23u) / 24u + 2u * latency;
    while (!owner_controls(v, 0u)) {
        now = snag_monotonic_ms();
        if (snag_audio_fault(v->device)) break;
        if (!snag_audio_pending(v->device)) {
            if (!drained) drained = now;
            if (now - drained >= latency) return;
        }
        if (now >= deadline) break;
        snag_sleep_ms(1u);
    }
    owner_diagnostic(v, "terminal_playback_incomplete", NULL);
    if (!atomic_load(&v->stop))
        strcpy(v->error, "Native voice session closed; queued reply playback could not finish.");
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_voice_fixture_terminal(struct app_state *app, struct snag_voice_socket *socket,
    struct snag_audio_device *device, struct snag_voice_rtc *rtc)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || v->protocol || v->device || v->socket) return -1;
    struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
    json_t *tools = json_array();
    v->protocol = snag_voice_new(&io, v, "fixture", "asr", "voice", tools);
    json_decref(tools);
    if (!v->protocol) return -1;
    json_decref(snag_voice_native_session(v->protocol));
    if (snag_voice_begin(v->protocol, v->error, sizeof(v->error))) return -1;
    v->socket = socket;
    v->device = device;
    v->rtc = rtc;
    if (device) strcpy(v->audio_item, "native-output");
    uint64_t deadline = snag_monotonic_ms() + 2000u;
    int rc = 0;
    while (!rc && snag_monotonic_ms() < deadline) {
        rc = owner_receive(v, snag_monotonic_ms());
        if (!rc) rc = owner_flush(v);
        if (!rc) snag_provider_voice_wait(socket, false, 1u);
    }
    if (rc == SNAG_VOICE_CLOSED) owner_terminal(v);
    /* The test owns its callback thread and must join it before device cleanup. */
    v->device = NULL;
    v->rtc = NULL;
    connection_finished(v);
    return rc;
}
#endif

#if SNAJPAGENT_RESIDENT_VOICE
#include "app_voice_resident.inc"
#endif

static void *
voice_owner(void *opaque)
{
    struct app_voice *v = opaque;
#if SNAJPAGENT_RESIDENT_VOICE
    if (v->config.conversation_model[0]) return voice_owner_resident(v);
#endif
    struct snag_voice_io io = {owner_send, owner_notice, owner_play, owner_interrupt};
    if (snag_auth_read(v->root_fd, &v->provider, false, NULL, &v->credential, owner_controls, v,
            v->error, sizeof(v->error)) < 0)
        goto done;
    atomic_store_explicit(&v->credential_ready, true, memory_order_release);
    while (!atomic_load_explicit(&v->credential_accepted, memory_order_acquire)) {
        if (owner_controls(v, 10u)) goto done;
    }
    /* Prepare the verified state snapshot before starting the remote call.
     * Feeding an archive into the live context stream stalls native audio. */
    while (!atomic_load(&v->history_queued)) {
        if (owner_controls(v, 10u)) goto done;
    }
    if (owner_controls(v, 0u)) goto done;
    v->start_ms = snag_monotonic_ms();
    json_t *tools = snag_app_voice_tools();
    v->protocol = snag_voice_new(&io, v, v->config.realtime_model, v->config.transcribe_model,
        v->config.voice, tools);
    json_decref(tools);
    if (!v->protocol) goto done;
    if (voice_native(v)) {
        struct snag_buf offer = {.max = 32768u}, answer = {.max = 32768u};
        char call[257];
        json_t *session = snag_voice_native_session(v->protocol);
        int rc = -1;
        if (!session || owner_initial_context(v, session) < 0 ||
            snag_voice_rtc_open(&v->rtc, v->error, sizeof(v->error)) < 0)
            goto native_done;
        while (!owner_controls(v, 0u) && snag_monotonic_ms() - v->start_ms < 15000u) {
            rc = snag_voice_rtc_offer(v->rtc, &offer);
            if (rc) break;
            snag_sleep_ms(10u);
        }
        if (rc != 1) {
            rc = -1;
            snprintf(
                v->error, sizeof(v->error), "Native voice media preparation stopped or timed out");
            goto native_done;
        }
        struct snag_provider_failure failure;
        const struct snag_provider_connection connection = {
            .provider = &v->provider, .credential = &v->credential,
            .session_id = v->session_id, .pump = owner_controls, .pump_opaque = v};
        rc = snag_provider_voice_call(&connection, (char *)offer.data, session,
            &answer, call, &failure, v->error, sizeof(v->error));
        if (rc < 0 && failure.http_status) {
            int reported = connection_failure(v, &failure);
            rc = reported == SNAG_VOICE_RETRY || reported == SNAG_VOICE_CAPACITY
                     ? SNAG_PROVIDER_VOICE_RETRY
                     : -1;
        }
        if (rc) goto native_done;
        owner_diagnostic(v, "native_call_created", NULL);
        /* Starting media before the blocking sideband handshake can fill its
         * bounded queue before this owner is available to consume a reply. */
        rc = snag_provider_voice_attach(&v->provider, &v->credential, call, owner_controls, v,
            &v->socket, v->error, sizeof(v->error));
        if (rc) goto native_done;
        owner_diagnostic(v, "native_sideband_attached", NULL);
        if (snag_voice_rtc_answer(v->rtc, (char *)answer.data) < 0) {
            rc = -1;
            strcpy(v->error, "Native voice media answer could not be applied");
            goto native_done;
        }
    native_done:
        json_decref(session);
        snag_buf_free(&offer);
        snag_buf_free(&answer);
        if (rc) {
            v->retryable = rc == SNAG_PROVIDER_VOICE_RETRY;
            goto done;
        }
        atomic_store(&v->history_sent, true);
        snag_ui_wake(v->ui);
    } else {
        int rc = snag_provider_voice_open(&v->provider, &v->credential, v->config.realtime_model,
            owner_controls, v, &v->socket, v->error, sizeof(v->error));
        if (rc) {
            v->retryable = rc == SNAG_PROVIDER_VOICE_RETRY;
            goto done;
        }
    }
    snag_credential_clear(&v->credential);
    if (snag_voice_begin(v->protocol, v->error, sizeof(v->error)) < 0) goto done;
    while (!owner_controls(v, 0u)) {
        uint64_t now = snag_monotonic_ms();
        if (v->loop_last && now - v->loop_last > v->loop_max) v->loop_max = now - v->loop_last;
        v->loop_last = now;
        if (v->debug && now >= v->diagnostic_at) {
            owner_diagnostic(v, "sample", NULL);
            v->diagnostic_at = now + 1000u;
            v->loop_max = 0u;
        }
        if (v->announced && v->rtc && !snag_voice_rtc_ready(v->rtc)) {
            strcpy(v->error, "Native voice media connection stopped");
            break;
        }
        if ((!snag_voice_ready(v->protocol) || (v->rtc && !snag_voice_rtc_ready(v->rtc))) &&
            now - v->start_ms > v->provider.connect_timeout_ms + 10000u) {
            strcpy(v->error, "Voice session or media connection did not become ready");
            break;
        }
        if (connection_expired(v, now)) break;
        if (v->expires_ms && !v->expiry_warned && v->expires_ms - now <= 60000u) {
            json_t *event = json_pack("{s:s}", "type", "voice_expiring");
            int rc = event ? owner_notice(v, event) : -1;
            json_decref(event);
            if (rc < 0) goto failed;
            v->expiry_warned = true;
        }
        if (owner_mute(v) < 0) goto failed;
        if (owner_flush(v) < 0) break;
        int received = owner_receive(v, now);
        if (received == SNAG_VOICE_CLOSED) {
            owner_terminal(v);
            goto done;
        }
        if (received < 0) goto done;
        if (snag_voice_ready(v->protocol) && (!v->rtc || snag_voice_rtc_ready(v->rtc)) &&
            !v->announced) {
            json_t *event = json_pack("{s:s}", "type", "voice_ready");
            int rc = event ? owner_notice(v, event) : -1;
            json_decref(event);
            if (rc < 0) goto failed;
            v->announced = true;
        }
        if (owner_controls(v, 0u)) break;
        if (v->announced && !v->device_started && voice_capture_ready(v)) {
            if (snag_audio_open(true, true, 1u, v->config.capture_device, v->config.playback_device,
                    &v->device, v->error, sizeof(v->error)) < 0)
                break;
            /* Duplex opens gated: even mute/stop during backend startup cannot
             * accumulate stale capture. Unmute is acknowledged next iteration. */
            voice_device_debug(v);
            v->device_started = true;
            v->applied_mute = true;
            if (snag_voice_mute(v->protocol, true, v->error, sizeof(v->error)) < 0) break;
            atomic_store(&v->output_ready, true);
        }
        if (v->device) {
            int fault = snag_audio_fault(v->device);
            if (fault) {
                strcpy(v->error, fault == SNAG_AUDIO_CAPTURE_LOST
                        ? "Audio capture lost data; voice stopped"
                        : "Realtime audio device stopped, rerouted or overflowed");
                break;
            }
            uint32_t gaps = snag_audio_gaps(v->device);
            if (gaps != v->gaps) {
                v->gaps = gaps;
                owner_diagnostic(v, "playback_gap", NULL);
                if (!v->gap_reported) {
                    json_t *event = json_pack("{s:s}", "type", "voice_buffering");
                    int rc = event ? owner_notice(v, event) : -1;
                    json_decref(event);
                    if (rc < 0) goto failed;
                    v->gap_reported = true;
                }
            }
            if (owner_capture(v) < 0) break;
            if (v->rtc) {
                for (unsigned int i = 0; i < 4u; ++i) {
                    int16_t pcm[2880];
                    int n = snag_voice_rtc_output(v->rtc, pcm, 2880u);
                    if (n < 0 ||
                        (n > 0 && snag_voice_native_output(v->protocol, pcm, (uint32_t)n) < 0)) {
                        strcpy(v->error, "Native voice media stopped or playback fell behind");
                        goto done;
                    }
                    if (!n) break;
                }
            }
        }
        uint32_t pending = v->device ? snag_audio_pending(v->device) +
            24u * snag_audio_latency_ms(v->device) : 0u;
        bool background_ready =
            snag_voice_background_ready(v->protocol, pending, snag_monotonic_ms());
        if (owner_feedback(v, background_ready) < 0) break;
        if (owner_controls(v, 0u)) break;
        if (v->device) {
            bool drained = snag_audio_pending(v->device) == 0u;
            if (!drained)
                v->drained_ms = 0;
            else if (!v->drained_ms)
                v->drained_ms = now;
            drained = drained && now - v->drained_ms >= snag_audio_latency_ms(v->device);
            if (snag_voice_respond(v->protocol, drained, v->error, sizeof(v->error)) < 0) break;
        }
        if (owner_flush(v) < 0) break;
        observation_flushed(v);
        /* The producer was just woken for bootstrap refill; capture remains
         * gated until those writes finish. Normal live operation retains its
         * existing wait and backpressure behavior. */
        unsigned int wait_ms = atomic_load(&v->history_sent) ? 10u : 1u;
        if (snag_provider_voice_wait(v->socket, v->send_count != 0u, wait_ms) < 0) break;
    }
    goto done;
failed:
    strcpy(v->error,
        "Realtime voice stopped because its device, protocol or mailbox became unavailable");
done:
    connection_finished(v);
    return NULL;
}

static int
connection_reset(struct app_state *app)
{
    struct app_voice *v = app->voice;
    char connection[33];
    if (snag_random_id(connection) < 0) return -1;
    if (v->output &&
        voice_record(app, v,
            json_pack("{s:s,s:s,s:s}", "type", "voice_response", "operation",
                "agent_output_not_sent", "output_id", snag_json_string(v->output, "id"))) < 0)
        return -1;

    /* The old worker has joined. Its call IDs, media and transport buffers
     * cannot cross generations; original history and accepted work stay owned. */
    json_decref(v->output);
    json_decref(v->result);
    v->output = v->result = NULL;
    v->diagnostic_at = v->diagnostic_dropped = v->loop_last = v->loop_max = 0u;
    v->captured_frames = v->queued_frames = v->context_frames = v->context_bytes = 0u;
    v->receive_messages = v->receive_bytes = 0u;
    json_decref(v->context);
    v->context = NULL;
    json_decref(v->observation);
    v->observation = NULL;
    json_decref(v->observation_record);
    v->observation_record = NULL;
    memset(&v->observation_cursor, 0, sizeof(v->observation_cursor));
    json_decref(v->native_state);
    v->native_state = NULL;
    v->observation_offset = 0u;
    for (size_t i = 0u; i < 8u; ++i) {
        snag_secret_clear(v->send[i].data, v->send[i].len);
        snag_buf_reset(&v->send[i]);
        v->send_audio[i] = false;
        v->send_context[i] = false;
    }
    owner_context_clear(v);
    snag_secret_clear(v->receive.data, v->receive.len);
    snag_buf_reset(&v->receive);
    v->send_read = v->send_count = v->send_bytes = v->send_offset = 0u;
    v->send_deadline = v->drained_ms = v->expires_ms = 0u;
    v->retry_after_ms = 0u;
    v->audio_base = v->gaps = 0u;
    v->audio_item[0] = '\0';
    v->gap_reported = v->expiry_warned = false;
    v->announced = v->applied_mute = v->device_started = false;
    v->stopped_recorded = false;
    snag_secret_clear(v->caption, sizeof(v->caption));
    memset(v->caption_item, 0, sizeof(v->caption_item));
    memset(v->caption_dirty, 0, sizeof(v->caption_dirty));
    memset(v->caption_stream, 0, sizeof(v->caption_stream));
    memset(v->caption_end_ms, 0, sizeof(v->caption_end_ms));
    memset(v->caption_final_ms, 0, sizeof(v->caption_final_ms));
    for (unsigned int who = 0u; who < 2u; ++who) {
        if (snag_ui_caption(&app->ui, who, "") < 0) return -1;
    }
    snag_credential_clear(&v->credential);
    atomic_store(&v->credential_ready, false);
    atomic_store(&v->credential_accepted, false);
    atomic_store(&v->activate, false);
    atomic_store(&v->mute_pending, false);
    atomic_store(&v->done, false);
    observation_start(v, &app->session);
    strcpy(v->connection, connection);
    v->error[0] = '\0';
    v->retryable = false;
    v->terminal_policy = false;
    v->finalization_record_failed = false;
    v->reconnect_at = 0u;
    v->conversation_used = false;
    v->background_appended = false;
    return 0;
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_voice_fixture_restart(struct app_state *app, const struct snag_credential *credential)
{
    struct app_voice *v = app->voice;
    if (!v || v->thread_started || !atomic_load(&v->done) || v->capacity_pending) return -1;
    if (connection_reset(app) < 0) return -1;
    /* Exercise replacement history without a microphone or provider socket. */
    if (snag_secret_set_build(&v->secrets, NULL, credential, NULL, 0u) < 0) return -1;
    atomic_store(&v->credential_accepted, true);
    return 0;
}
#endif

static int
connection_restart(struct app_state *app, char *error, size_t size)
{
    if (connection_reset(app) < 0) return -1;
    struct app_voice *v = app->voice;
    if (pthread_create(&v->thread, NULL, voice_owner, v)) {
        return snag_errorf(error, size, "Cannot start replacement voice connection owner");
    }
    v->thread_started = true;
    return 0;
}

void
snag_app_voice_close(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v) return;
    atomic_store(&v->stop, true);
    if (v->thread_started) pthread_join(v->thread, NULL);
    if (voice_attachment_lost(v)) strcpy(v->error, lost_terminal);
    /* The worker is joined: preserve final notices on shutdown/error as well
     * as /voice off. Closing never accepts a previously unaccepted handoff. */
    bool protected = atomic_load(&v->credential_accepted) ||
                     snag_secret_set_build(&v->secrets, NULL, &v->credential, NULL, 0u) == 0;
    bool failed = !protected || v->finalization_record_failed;
    if (protected && v->output &&
        voice_record(app, v,
            json_pack("{s:s,s:s,s:s}", "type", "voice_response", "operation",
                "agent_output_not_sent", "output_id", snag_json_string(v->output, "id"))) < 0) {
        failed = true;
    }
    while (v->notice_count) {
        json_t *event = v->notices[v->notice_read];
        v->notices[v->notice_read] = NULL;
        v->notice_read = (v->notice_read + 1u) % VOICE_NOTICES;
        --v->notice_count;
        const char *type = snag_json_string(event, "type");
        if (protected && type && strcmp(type, "voice_ready") && strcmp(type, "voice_handoff") &&
            strcmp(type, "voice_buffering") && strcmp(type, "voice_expiring")) {
            if (voice_record(app, v, event) < 0) failed = true;
        } else
            json_decref(event);
    }
    if (protected) {
        if (voice_tasks_close(app) < 0) failed = true;
    }
    if (protected && !v->stopped_recorded && v->announced &&
        voice_record(app, v,
            json_pack("{s:s,s:s}", "type", "voice_stopped", "reason",
                v->error[0] ? v->error : "Voice stopped.")) < 0)
        failed = true;
    if (failed)
        snag_ui_text(&app->ui, SNAG_UI_ERROR,
            "Voice stopped; some final voice records could not be saved. Inspect the session "
            "journal.");
    snag_ui_audio(&app->ui, "", false);
    for (size_t i = 0; i < 8u; ++i) {
        snag_secret_clear(v->send[i].data, v->send[i].len);
        snag_buf_free(&v->send[i]);
    }
    owner_context_clear(v);
    snag_buf_free(&v->context_frame);
    snag_secret_clear(v->receive.data, v->receive.len);
    snag_buf_free(&v->receive);
    for (size_t i = 0; i < SNAG_VOICE_HANDOFFS; ++i) {
        json_decref(v->handoffs[i].source);
        json_decref(v->handoffs[i].reply);
    }
    json_decref(v->observation);
    json_decref(v->observation_record);
    json_decref(v->native_state);
    json_decref(v->initial_items);
    snag_credential_clear(&v->credential);
    snag_secret_set_free(&v->secrets);
    json_decref(v->output);
    json_decref(v->result);
    json_decref(v->context);
    pthread_mutex_destroy(&v->mutex);
    free(v);
    app->voice = NULL;
}

static int
voice_transfer_check(
    struct app_state *app, const char *target, uint64_t attachment, char *error, size_t size)
{
    if (!target || strlen(target) != SNAG_ID_HEX_LEN ||
        strspn(target, "0123456789abcdef") != SNAG_ID_HEX_LEN || !strcmp(target, app->session.id)) {
        return snag_errorf(error, size, "Voice transfer requires a different full session ID");
    }
    struct app_voice *v = app->voice;
    if (v && v->ui_observation_failed) {
        return snag_errorf(error, size, "Voice output history could not be retained");
    }
    if (v && (attachment != v->attachment || voice_attachment_lost(v))) {
        return snag_errorf(error, size, "Voice transfer belongs to a different attachment");
    }
    if (v && v->transfer_target[0] && strcmp(v->transfer_target, target)) {
        return snag_errorf(error, size, "Another voice transfer is already prepared");
    }
    return 0;
}

int
snag_app_voice_transfer_pause(
    struct app_state *app, const char *target, uint64_t attachment, char *error, size_t size)
{
    if (voice_transfer_check(app, target, attachment, error, size) < 0) return -1;
    struct app_voice *v = app->voice;
    if (!v || v->transfer_target[0]) return 1;
    /* Accepted coding work stays with the session queue during the switch. */
    if (v->servicing) return 0;
    unsigned int retained = 0u;
    for (size_t i = 0u; i < SNAG_VOICE_HANDOFFS; ++i) {
        const struct voice_handoff *handoff = &v->handoffs[i];
        if (!handoff->call[0]) continue;
        if (!handoff->admitted) return 0;
        ++retained;
    }
    if (atomic_load(&v->pending_handoffs) > retained) return 0;
    if (!v->thread_started && !atomic_load(&v->done)) {
        return snag_errorf(error, size, "Voice connection owner is unavailable");
    }
    strcpy(v->transfer_target, target);
    atomic_store(&v->stop, true);
    if (v->thread_started) {
        pthread_join(v->thread, NULL);
        v->thread_started = false;
    }
    /* Retain the owner's final source notices before exposing the paused state.
     * New, unaccepted native calls are handled by the existing stop barrier. */
    if (snag_app_voice_service(app) < 0 || app->voice != v) {
        return snag_errorf(error, size, "Voice stopped while preparing the session switch");
    }
    if (voice_record(app, v,
            json_pack("{s:s,s:s,s:s,s:b}", "type", "voice_response", "operation",
                "interface_transfer_paused", "target_session_id", target, "muted",
                atomic_load(&v->muted))) < 0 ||
        snag_ui_voice(&app->ui, "[voice switching sessions; mic off] ") != 0) {
        snag_app_voice_close(app);
        return snag_errorf(error, size, "Voice transfer pause could not be retained or displayed");
    }
    v->transfer_tail.offset = app->session.log_end;
    v->transfer_tail.next_seq = app->session.next_seq;
    memcpy(v->transfer_tail.prev_sha256, app->session.prev_sha256,
        sizeof(v->transfer_tail.prev_sha256));
    v->history_root = app->session.voice_history;
    memset(&v->transfer_cursor, 0, sizeof(v->transfer_cursor));
    memset(&v->transfer_archive, 0, sizeof(v->transfer_archive));
    return 1;
}

struct voice_transfer_read {
    struct app_voice *voice;
    const char *source_id;
    json_t *records;
    size_t bytes;
};

static int
transfer_history_record(void *opaque, const struct snag_session *session, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t size)
{
    struct voice_transfer_read *read = opaque;
    (void)session;
    /* One existing reader quantum plus a complete atomic record, never a
     * lifetime history limit or a clipped original utterance. */
    if (read->bytes >= SNAG_JOURNAL_PAGE_BYTES) return 1;
    const char *origin = read->source_id;
    uint64_t origin_seq = seq;
    int selected =
        history_origin(&read->voice->history_root, seq, &type, &data, &origin, &origin_seq);
    if (selected <= 0) return selected;
    char *encoded =
        snag_history_event_data(origin_seq, type, data, &read->voice->secrets.wire, error, size);
    json_t *view = encoded ? json_loads(encoded, JSON_REJECT_DUPLICATES, NULL) : NULL;
    if (encoded) snag_secret_clear(encoded, strlen(encoded));
    free(encoded);
    json_t *record =
        view ? json_pack("{s:I,s:s,s:O,s:s,s:I}", "seq", (json_int_t)seq, "type", type, "data",
                   view, "source_session_id", origin, "source_seq", (json_int_t)origin_seq)
             : NULL;
    json_decref(view);
    size_t bytes = 0u;
    int rc = record ? snag_json_digest_bounded(record, SNAG_CONTEXT_MAX_REQUEST, NULL, &bytes) : -1;
    if (!rc) rc = json_array_append(read->records, record);
    if (!rc) read->bytes += bytes;
    json_decref(record);
    return rc;
}

int
snag_app_voice_transfer_history(struct app_state *app, const char *target, uint64_t attachment,
    struct snag_voice_transfer_cursor *cursor, json_t **result, char *error, size_t size)
{
    if (!result) return snag_errorf(error, size, "Missing voice history result");
    *result = NULL;
    if (!cursor) return snag_errorf(error, size, "Missing voice history cursor");
    if (voice_transfer_check(app, target, attachment, error, size) < 0) return -1;
    struct app_voice *v = app->voice;
    if (!v || !v->transfer_target[0] || !v->transfer_tail.next_seq) {
        return snag_errorf(error, size, "Voice history has no prepared source");
    }
    bool first = cursor->source.next_seq == 0u;
    if ((first &&
            (cursor->source.offset || cursor->source.prev_sha256[0] || cursor->position.offset ||
                cursor->position.next_seq || cursor->position.prev_sha256[0])) ||
        (!first && (cursor->source.offset != v->transfer_tail.offset ||
                       cursor->source.next_seq != v->transfer_tail.next_seq ||
                       memcmp(cursor->source.prev_sha256, v->transfer_tail.prev_sha256,
                           sizeof(cursor->source.prev_sha256))))) {
        return snag_errorf(error, size, "Voice history belongs to a different preparation");
    }
    struct snag_voice_transfer_cursor next = *cursor;
    next.source = v->transfer_tail;
    if (first) next.position = v->history_root.begin;
    struct snag_session view;
    snag_session_init(&view);
    struct voice_transfer_read read = {
        .voice = v, .source_id = app->session.id, .records = json_array()};
    json_t *page = NULL, *safe = NULL;
    int rc = read.records ? snag_session_history_open(
                                &app->store, &view, app->session.id, &next.source, error, size)
                          : -1;
    if (!rc)
        rc = snag_session_each_event_forward(&view, &next.position, SNAG_JOURNAL_PAGE_BYTES,
            transfer_history_record, &read, error, size);
    if (!rc) {
        page = json_pack("{s:s,s:s,s:I,s:b,s:O}", "source_session_id", app->session.id,
            "target_session_id", target, "as_of_seq", (json_int_t)(next.source.next_seq - 1u),
            "complete", next.position.next_seq == next.source.next_seq, "records", read.records);
        safe = page ? voice_redact_bounded(v, page, SNAG_CONTEXT_MAX_REQUEST, error, size) : NULL;
        bool identity = safe &&
                        json_equal(json_object_get(page, "source_session_id"),
                            json_object_get(safe, "source_session_id")) &&
                        json_equal(json_object_get(page, "target_session_id"),
                            json_object_get(safe, "target_session_id"));
        json_t *records = json_object_get(safe, "records");
        for (size_t i = 0u; identity && i < json_array_size(read.records); ++i) {
            const char *keys[] = {"seq", "type", "source_session_id", "source_seq"};
            for (size_t j = 0u; identity && j < sizeof(keys) / sizeof(keys[0]); ++j) {
                identity = json_equal(json_object_get(json_array_get(read.records, i), keys[j]),
                    json_object_get(json_array_get(records, i), keys[j]));
            }
        }
        if (!identity) {
            rc =
                snag_errorf(error, size, "Voice history protection failed or changed its identity");
        }
    }
    if (!rc) {
        *cursor = next;
        *result = safe;
        safe = NULL;
    }
    json_decref(safe);
    json_decref(page);
    json_decref(read.records);
    snag_session_close(&view);
    return rc;
}

static struct snag_journal_cursor
voice_journal_tail(const struct snag_session *session)
{
    struct snag_journal_cursor tail = {.offset = session->log_end, .next_seq = session->next_seq};
    memcpy(tail.prev_sha256, session->prev_sha256, sizeof(tail.prev_sha256));
    return tail;
}

static int
archive_commit(struct app_state *app, const struct snag_wire_secrets *secrets, const char *type,
    json_t *data, char *error, size_t size)
{
    json_t *safe =
        data ? voice_protect_json(secrets, data, SNAG_MAX_EVENT_LINE, error, size) : NULL;
    const char *keys[] = {"transfer_id", "target_session_id", "source_session_id", "source_seq",
        "source_type", "source_as_of_seq", "count", "begin_offset", "begin_seq", "begin_sha256"};
    bool identity = safe != NULL;
    for (size_t i = 0u; identity && i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const json_t *original = json_object_get(data, keys[i]);
        if (original) identity = json_equal(original, json_object_get(safe, keys[i]));
    }
    json_decref(data);
    if (!identity) {
        json_decref(safe);
        return snag_errorf(error, size, "Voice archive protection changed its identity");
    }
    /* Archive storage is not newly presented speech or working output. */
    return snag_session_commit(&app->session, type, safe, NULL, error, size);
}

int
snag_app_voice_transfer_archive(struct app_state *app, const char *target, uint64_t attachment,
    struct snag_voice_archive *result, char *error, size_t size)
{
    if (!result) return snag_errorf(error, size, "Missing voice archive result");
    int ready = snag_app_voice_transfer_pause(app, target, attachment, error, size);
    if (ready <= 0) return ready;
    struct app_voice *v = app->voice;
    if (!v) return snag_errorf(error, size, "Voice stopped before archive preparation");
    struct snag_voice_archive *archive = &v->transfer_archive;
    if (archive->tail.next_seq) {
        *result = *archive;
        return 1;
    }
    if (!archive->transfer_id[0]) {
        if (snag_random_id(archive->transfer_id) < 0) return -1;
        strcpy(archive->source_id, app->session.id);
        strcpy(archive->target_id, target);
        archive->source_seq = v->transfer_tail.next_seq - 1u;
        archive->begin = voice_journal_tail(&app->session);
    }
    struct snag_voice_transfer_cursor next = v->transfer_cursor;
    json_t *page = NULL;
    if (snag_app_voice_transfer_history(app, target, attachment, &next, &page, error, size) < 0)
        goto failed;
    const json_t *records = json_object_get(page, "records");
    for (size_t i = 0u; i < json_array_size(records); ++i) {
        const json_t *record = json_array_get(records, i);
        json_t *data = json_pack("{s:s,s:s,s:s,s:I,s:s,s:O}", "transfer_id", archive->transfer_id,
            "target_session_id", target, "source_session_id",
            snag_json_string(record, "source_session_id"), "source_seq",
            json_integer_value(json_object_get(record, "source_seq")), "source_type",
            snag_json_string(record, "type"), "data", json_object_get(record, "data"));
        if (archive->records == INT64_MAX) {
            json_decref(data);
            (void)snag_errorf(error, size, "Voice archive record count overflow");
            goto failed;
        }
        if (archive_commit(app, &v->secrets.wire, "voice_transfer_record", data, error, size) < 0)
            goto failed;
        ++archive->records;
    }
    bool complete = json_is_true(json_object_get(page, "complete"));
    json_decref(page);
    page = NULL;
    v->transfer_cursor = next;
    if (!complete) return 0;
    json_t *seal = json_pack("{s:s,s:s,s:s,s:I,s:I}", "transfer_id", archive->transfer_id,
        "target_session_id", target, "source_session_id", app->session.id, "source_as_of_seq",
        (json_int_t)archive->source_seq, "count", (json_int_t)archive->records);
    if (archive_commit(app, &v->secrets.wire, "voice_transfer_sealed", seal, error, size) < 0)
        goto failed;
    archive->tail = voice_journal_tail(&app->session);
    *result = *archive;
    return 1;
failed:
    json_decref(page);
    /* A retry gets a new identity. Partial records remain inert audit history,
     * never a partly adopted archive or a permanent failure latch. */
    memset(archive, 0, sizeof(*archive));
    memset(&v->transfer_cursor, 0, sizeof(v->transfer_cursor));
    return -1;
}

struct app_voice_import {
    struct snag_voice_archive archive;
    struct snag_session source;
    struct snag_journal_cursor position, begin;
    struct snag_secret_set secrets;
    uint64_t records, attachment;
    unsigned int mode;
    bool sealed, verified, captured;
};

struct app_voice_switch {
    char target[SNAG_ID_HEX_LEN + 1u];
    struct snag_voice_archive archive;
    uint64_t attachment, failures;
    unsigned int mode;
    bool sent;
};

static int voice_start(struct app_state *, bool, uint64_t);

void
snag_app_voice_import_close(struct app_state *app)
{
    struct app_voice_import *import = app->voice_import;
    if (!import) return;
    if (import->captured)
        snag_session_voice_import_abandon(&app->session, import->archive.transfer_id);
    snag_session_close(&import->source);
    snag_secret_set_free(&import->secrets);
    free(import);
    app->voice_import = NULL;
}

int
snag_app_voice_import_begin(
    struct app_state *app, const struct snag_voice_archive *archive, char *error, size_t size)
{
    if (!archive || app->voice_import || app->voice || app->audio || app->attaching ||
        !snag_hex_is_lower(archive->source_id, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(archive->target_id, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(archive->transfer_id, SNAG_ID_HEX_LEN) ||
        strcmp(archive->target_id, app->session.id) ||
        !strcmp(archive->source_id, app->session.id) || !archive->source_seq || !archive->records ||
        archive->records > archive->source_seq || archive->begin.next_seq <= archive->source_seq ||
        archive->begin.next_seq >= archive->tail.next_seq || archive->begin.offset <= 0 ||
        archive->begin.offset >= archive->tail.offset ||
        !snag_hex_is_lower(archive->begin.prev_sha256, SNAG_SHA256_HEX_LEN) ||
        !snag_hex_is_lower(archive->tail.prev_sha256, SNAG_SHA256_HEX_LEN))
        return snag_errorf(error, size, "Invalid or busy voice history destination");
    struct app_voice_import *import = calloc(1u, sizeof(*import));
    if (!import) return -1;
    snag_session_init(&import->source);
    app->voice_import = import;
    import->archive = *archive;
    import->position = archive->begin;
    if (snag_secret_set_build(&import->secrets, app->config, NULL, error, size) < 0 ||
        snag_session_history_open(
            &app->store, &import->source, archive->source_id, &archive->tail, error, size) < 0 ||
        snag_session_persist(&app->store, &app->session, error, size) < 0) {
        snag_app_voice_import_close(app);
        return -1;
    }
    if (snag_session_voice_import_cursor(&app->session, archive->transfer_id, archive->source_id,
            archive->source_seq, archive->records, &import->begin, error, size) < 0) {
        snag_app_voice_import_close(app);
        return -1;
    }
    import->captured = true;
    return 0;
}

static int
voice_import_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    struct app_state *app = opaque;
    struct app_voice_import *import = app->voice_import;
    const struct snag_voice_archive *archive = &import->archive;
    (void)state;
    (void)seq;
    bool record = !strcmp(type, "voice_transfer_record");
    bool seal = !strcmp(type, "voice_transfer_sealed");
    if (!record && !seal) {
        /* A seal may be followed by the writer's automatic checkpoint. */
        if (import->sealed && strcmp(type, "session_checkpoint")) goto invalid;
        return 0;
    }
    const char *id = snag_json_string(data, "transfer_id");
    const char *target = snag_json_string(data, "target_session_id");
    if (import->sealed || !id || strcmp(id, archive->transfer_id) || !target ||
        strcmp(target, app->session.id))
        goto invalid;
    if (record) {
        if (import->records >= archive->records) goto invalid;
        if (archive_commit(
                app, &import->secrets.wire, type, json_incref((json_t *)data), error, size) < 0)
            return -1;
        ++import->records;
        return 0;
    }
    uint64_t count;
    uint64_t covered;
    const char *source = snag_json_string(data, "source_session_id");
    if (!snag_json_exact_keys(
            data, "transfer_id target_session_id source_session_id source_as_of_seq count") ||
        !source || strcmp(source, archive->source_id) ||
        snag_json_integer_u64(data, "count", &count) < 0 || count != archive->records ||
        count != import->records || snag_json_integer_u64(data, "source_as_of_seq", &covered) < 0 ||
        covered != archive->source_seq)
        goto invalid;
    import->sealed = true;
    return 0;
invalid:
    return snag_errorf(error, size, "Voice archive identity, order or seal is invalid");
}

int
snag_app_voice_import_service(struct app_state *app, char *error, size_t size)
{
    struct app_voice_import *import = app->voice_import;
    if (!import) return snag_errorf(error, size, "No prepared voice history destination");
    if (import->verified) return 1;
    if (snag_session_each_event_forward(&import->source, &import->position, SNAG_JOURNAL_PAGE_BYTES,
            voice_import_event, app, error, size) < 0)
        goto failed;
    if (import->position.next_seq < import->archive.tail.next_seq) return 0;
    if (!import->sealed || import->position.next_seq != import->archive.tail.next_seq ||
        import->position.offset != import->archive.tail.offset ||
        strcmp(import->position.prev_sha256, import->archive.tail.prev_sha256)) {
        (void)snag_errorf(error, size, "Voice archive did not reach its committed seal");
        goto failed;
    }
    snag_session_close(&import->source);
    import->verified = true;
    return 1;
failed:
    snag_app_voice_import_close(app);
    return -1;
}

int
snag_app_voice_import_adopt(struct app_state *app, char *error, size_t size)
{
    struct app_voice_import *import = app->voice_import;
    if (!import || !import->verified)
        return snag_errorf(error, size, "Voice history has not completed verification");
    const struct snag_voice_archive *archive = &import->archive;
    json_t *event = json_pack("{s:s,s:s,s:s,s:I,s:I,s:I,s:s,s:I}", "transfer_id",
        archive->transfer_id, "target_session_id", app->session.id, "source_session_id",
        archive->source_id, "source_as_of_seq", (json_int_t)archive->source_seq, "begin_offset",
        (json_int_t)import->begin.offset, "begin_seq", (json_int_t)import->begin.next_seq,
        "begin_sha256", import->begin.prev_sha256, "count", (json_int_t)import->records);
    int rc =
        archive_commit(app, &import->secrets.wire, "voice_transfer_adopted", event, error, size);
    snag_app_voice_import_close(app);
    return rc;
}

static void
archive_hex_write(unsigned char *out, const char *text, size_t bytes)
{
    for (size_t i = 0u; i < bytes; ++i) {
        unsigned int high = text[i * 2u] <= '9' ? (unsigned int)(text[i * 2u] - '0')
                                                : (unsigned int)(text[i * 2u] - 'a' + 10);
        unsigned int low = text[i * 2u + 1u] <= '9' ? (unsigned int)(text[i * 2u + 1u] - '0')
                                                    : (unsigned int)(text[i * 2u + 1u] - 'a' + 10);
        out[i] = (unsigned char)((high << 4u) | low);
    }
}

static void
archive_hex_read(char *out, const unsigned char *bytes, size_t length)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0u; i < length; ++i) {
        out[i * 2u] = digits[bytes[i] >> 4u];
        out[i * 2u + 1u] = digits[bytes[i] & 15u];
    }
    out[length * 2u] = '\0';
}

static void
archive_offer_write(const struct snag_voice_archive *archive, unsigned int mode,
    unsigned char bytes[SNAG_SESSION_VOICE_BYTES])
{
    archive_hex_write(bytes, archive->transfer_id, 16u);
    archive_hex_write(bytes + 16u, archive->source_id, 16u);
    archive_hex_write(bytes + 48u, archive->begin.prev_sha256, 32u);
    archive_hex_write(bytes + 96u, archive->tail.prev_sha256, 32u);
    const size_t offsets[] = {32u, 40u, 80u, 88u, 128u, 136u};
    const uint64_t values[] = {(uint64_t)archive->begin.offset, archive->begin.next_seq,
        (uint64_t)archive->tail.offset, archive->tail.next_seq, archive->source_seq,
        archive->records};
    for (size_t i = 0u; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        for (size_t j = 0u; j < 8u; ++j) {
            bytes[offsets[i] + j] = (unsigned char)(values[i] >> (j * 8u));
        }
    }
    bytes[SNAG_SESSION_VOICE_MODE] = (unsigned char)mode;
}

static int
archive_offer_read(struct app_state *app, const unsigned char bytes[SNAG_SESSION_VOICE_BYTES],
    struct snag_voice_archive *archive)
{
    const size_t offsets[] = {32u, 40u, 80u, 88u, 128u, 136u};
    uint64_t values[6] = {0};
    if (bytes[SNAG_SESSION_VOICE_MODE] > SNAG_SESSION_VOICE_MUTED) return -1;
    for (size_t i = 0u; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        for (size_t j = 0u; j < 8u; ++j) values[i] |= (uint64_t)bytes[offsets[i] + j] << (j * 8u);
        if (values[i] > INT64_MAX) return -1;
    }
    *archive = (struct snag_voice_archive){0};
    archive_hex_read(archive->transfer_id, bytes, 16u);
    archive_hex_read(archive->source_id, bytes + 16u, 16u);
    archive_hex_read(archive->begin.prev_sha256, bytes + 48u, 32u);
    archive_hex_read(archive->tail.prev_sha256, bytes + 96u, 32u);
    strcpy(archive->target_id, app->session.id);
    archive->begin.offset = (int64_t)values[0];
    archive->begin.next_seq = values[1];
    archive->tail.offset = (int64_t)values[2];
    archive->tail.next_seq = values[3];
    archive->source_seq = values[4];
    archive->records = values[5];
    return 0;
}

int
snag_app_voice_switch_request(struct app_state *app, const char *target, char *error, size_t size)
{
    if (app->voice_switch) return snag_errorf(error, size, "A session switch is already preparing");
    if (!app->voice) return 1;
    uint64_t attachment = snag_ui_session_attachment(&app->ui);
    if (voice_transfer_check(app, target, attachment, error, size) < 0) return -1;
    struct app_voice_switch *pending = calloc(1u, sizeof(*pending));
    if (!pending) return snag_errorf(error, size, "Cannot allocate voice session switch");
    strcpy(pending->target, target);
    pending->attachment = attachment;
    pending->mode =
        atomic_load(&app->voice->muted) ? SNAG_SESSION_VOICE_MUTED : SNAG_SESSION_VOICE_ON;
    app->voice_switch = pending;
    return 0;
}

static int
voice_switch_service(struct app_state *app)
{
    struct app_voice_switch *pending = app->voice_switch;
    if (!pending) return 0;
    char error[256] = {0};
    if (snag_ui_session_releasing(&app->ui) == pending->attachment) {
        snag_app_voice_close(app);
        if (app->voice) return 0;
        int rc = snag_ui_send(&app->ui,
            (struct snag_ui_command){.kind = SNAG_UI_SESSION_RELEASED,
                .data.session_voice = {.generation = pending->attachment, .mode = pending->mode}});
        if (rc < 0 && errno == EAGAIN) return 0;
        free(pending);
        app->voice_switch = NULL;
        return 0;
    }
    if (snag_ui_session_attachment(&app->ui) != pending->attachment) {
        free(pending);
        app->voice_switch = NULL;
        return 0;
    }
    if (pending->sent) {
        if (snag_ui_session_failures(&app->ui) == pending->failures) return 0;
        (void)snag_errorf(error, sizeof(error), "Session switch failed; source remains attached");
        goto failed;
    }
    if (!pending->archive.tail.next_seq) {
        int rc = snag_app_voice_transfer_archive(
            app, pending->target, pending->attachment, &pending->archive, error, sizeof(error));
        if (rc < 0) goto failed;
        if (!rc) return 0;
    }
    unsigned char request[SNAG_ID_HEX_LEN + SNAG_SESSION_VOICE_BYTES];
    memcpy(request, pending->target, SNAG_ID_HEX_LEN);
    archive_offer_write(&pending->archive, pending->mode, request + SNAG_ID_HEX_LEN);
    pending->failures = snag_ui_session_failures(&app->ui);
    if (snag_ui_session_control(&app->ui, SNAG_SESSION_SWITCH, request, sizeof(request)) < 0) {
        (void)snag_errorf(
            error, sizeof(error), "Cannot send voice session switch: %s", strerror(errno));
        goto failed;
    }
    pending->sent = true;
    return 0;
failed:
    if (snag_app_voice_transfer_resume(
            app, pending->target, pending->attachment, error, sizeof(error)) < 0)
        snag_app_voice_close(app);
    free(pending);
    app->voice_switch = NULL;
    return snag_ui_text(&app->ui, SNAG_UI_ERROR, error[0] ? error : "Voice session switch failed");
}

static int
destination_voice_check(struct app_state *app, char *error, size_t size)
{
    struct app_voice_import *import = app->voice_import;
    if (import->mode == SNAG_SESSION_VOICE_OFF) return 0;
    struct snag_audio_config config;
    const struct snag_provider_config *provider =
        snag_provider_audio_config(app->config, app->session.default_provider, &config);
    if (!provider) return snag_errorf(error, size, "Destination voice provider is not configured");
    /* Local validation and protection, without token refresh or provider I/O.
     * Recheck after copying, immediately before READY, in case config changed. */
    struct snag_auth_tokens tokens = {0};
    int rc = provider->api_key.kind == SNAG_SECRET_NONE
                 ? snag_auth_load(app->store.root_fd, provider, &tokens, error, size)
                 : snag_credential_resolve(&tokens.credential, &provider->api_key, error, size);
    if (!rc) {
        rc = snag_secret_set_build(&import->secrets, app->config, &tokens.credential, error, size);
    }
    snag_auth_clear(&tokens);
    if (rc && !error[0])
        (void)snag_errorf(error, size, "Destination voice credentials are unavailable");
    return rc ? -1 : 0;
}

int
snag_app_voice_attachment_prepare(struct app_state *app, uint64_t generation)
{
    char error[256] = {0};
    if (app->voice_import && app->voice_import->attachment != generation)
        snag_app_voice_import_close(app);
    if (!app->voice_import) {
        unsigned char offer[SNAG_SESSION_VOICE_BYTES];
        bool present = false;
        if (snag_ui_send(&app->ui,
                (struct snag_ui_command){.kind = SNAG_UI_SESSION_OFFER,
                    .data.session_voice = {
                        .generation = generation, .bytes = offer, .present = &present}}) < 0)
            return errno == ESTALE ? 0 : -1;
        if (!present) return 1;
        struct snag_voice_archive archive;
        if (archive_offer_read(app, offer, &archive) < 0) {
            (void)snag_errorf(error, sizeof(error), "Invalid voice history offer");
            goto failed;
        }
        /* The previous attachment has already ended. Retire its old media
         * before reserving destination resources for this generation. */
        if (app->voice) snag_app_voice_close(app);
        if (app->voice) return 0;
        if (snag_app_voice_import_begin(app, &archive, error, sizeof(error)) < 0) goto failed;
        app->voice_import->attachment = generation;
        app->voice_import->mode = offer[SNAG_SESSION_VOICE_MODE];
        if (destination_voice_check(app, error, sizeof(error)) < 0) goto failed;
    }
    int rc = snag_app_voice_import_service(app, error, sizeof(error));
    if (rc < 0) goto failed;
    if (rc) {
        if (destination_voice_check(app, error, sizeof(error)) < 0) goto failed;
        return 1;
    }
    if (snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SESSION_PROGRESS,
                                   .data.seq = generation}) < 0 &&
        errno != ESTALE)
        goto failed;
    return 0;
failed:
    snag_app_voice_import_close(app);
    if (!error[0]) (void)snag_errorf(error, sizeof(error), "Voice history preparation failed");
    rc = snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SESSION_REFUSE,
                                    .data.seq = generation,
                                    .text = error,
                                    .len = strlen(error)});
    return rc < 0 && errno != ESTALE ? -1 : 0;
}

int
snag_app_voice_attachment_service(struct app_state *app)
{
    if (voice_switch_service(app) < 0) return -1;
    struct app_voice_import *import = app->voice_import;
    if (!import || !import->attachment) return 0;
    uint64_t attachment = import->attachment;
    unsigned char offer[SNAG_SESSION_VOICE_BYTES];
    bool present = false;
    if (snag_ui_send(
            &app->ui, (struct snag_ui_command){.kind = SNAG_UI_SESSION_BOUND,
                          .data.session_voice = {
                              .generation = attachment, .bytes = offer, .present = &present}}) < 0)
        return -1;
    if (present) {
        char error[256] = {0};
        char transfer[SNAG_ID_HEX_LEN + 1u];
        archive_hex_read(transfer, offer, 16u);
        if (strcmp(transfer, import->archive.transfer_id)) {
            snag_app_voice_import_close(app);
            return snag_ui_text(&app->ui, SNAG_UI_ERROR, "Voice binding reference changed");
        }
        unsigned int mode = offer[SNAG_SESSION_VOICE_MODE];
        if (snag_app_voice_import_adopt(app, error, sizeof(error)) < 0)
            return snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
        return mode == SNAG_SESSION_VOICE_OFF
                   ? 0
                   : voice_start(app, mode == SNAG_SESSION_VOICE_MUTED, attachment);
    }
    if (snag_ui_session_pending(&app->ui) != import->attachment) {
        /* Rebind clears pending when READY is queued, before BOUND. Check
         * that reserved generation rather than treating that gap as loss. */
        unsigned char offer[SNAG_SESSION_VOICE_BYTES];
        bool present = false;
        if (snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SESSION_OFFER,
                                       .data.session_voice = {.generation = import->attachment,
                                           .bytes = offer,
                                           .present = &present}}) < 0 ||
            !present)
            snag_app_voice_import_close(app);
    }
    return 0;
}

void
snag_app_voice_attachment_close(struct app_state *app)
{
    free(app->voice_switch);
    app->voice_switch = NULL;
    snag_app_voice_import_close(app);
}

int
snag_app_voice_transfer_resume(
    struct app_state *app, const char *target, uint64_t attachment, char *error, size_t size)
{
    if (voice_transfer_check(app, target, attachment, error, size) < 0) return -1;
    struct app_voice *v = app->voice;
    /* Explicit off supersedes rollback; ordinary attachment cannot revive it. */
    if (!v || !v->transfer_target[0]) return 0;
    if (v->servicing) return snag_errorf(error, size, "Voice interface is still servicing input");
    if (voice_record(app, v,
            json_pack("{s:s,s:s,s:s,s:b}", "type", "voice_response", "operation",
                "interface_transfer_resuming", "target_session_id", target, "muted",
                atomic_load(&v->muted))) < 0 ||
        snag_ui_voice(&app->ui, "[voice restoring history; mic off; /voice off cancels] ") != 0) {
        snag_app_voice_close(app);
        return snag_errorf(
            error, size, "Voice transfer rollback could not be retained or displayed");
    }
    atomic_store(&v->stop, false);
    /* A paused retry keeps its advertised delay and pending capacity work.
     * The normal service loop resumes it without an early replacement request. */
    if (!v->retryable && connection_restart(app, error, size) < 0) {
        atomic_store(&v->stop, true);
        atomic_store(&v->done, true);
        return -1;
    }
    v->transfer_target[0] = '\0';
    return 0;
}

/* This runs only after the existing session owner has durably committed the
 * corresponding queue/turn event. The voice thread never touches app/session. */
void
snag_app_voice_event(struct app_state *app, const char *type, const json_t *data)
{
    struct app_voice *v = app->voice;
    if (!v) return;
    if (!strcmp(type, "turn_started") || !strcmp(type, "future_turn_cancelled") ||
        !strcmp(type, "future_turn_queued") || !strcmp(type, "turn_completed") ||
        !strcmp(type, "turn_completed_silent") || !strcmp(type, "turn_failed") ||
        !strcmp(type, "turn_interrupted") ||
        (!voice_native(v) &&
            snag_string_in(type, "response_started response_completed")) ||
        (app->session.policy_stopped &&
            snag_string_in(type, "response_failed response_completed")) ||
        snag_string_in(type, "steering_added goal_started goal_rewritten goal_completed "
            "goal_paused goal_resumed goal_blocked goal_cancelled goal_replaced") ||
        !strcmp(type, "model_selection_changed") ||
        !strcmp(type, "turn_model_changed") || !strcmp(type, "effort_changed")) {
        v->context_dirty = true;
    }
    for (size_t at = 0; at < SNAG_VOICE_HANDOFFS; ++at) {
        struct voice_handoff *handoff = &v->handoffs[at];
        if ((!handoff->queue[0] && !handoff->steering) || handoff->result_needed) continue;
        if (handoff->steering && !strcmp(type, "response_started")) {
            const json_t *ids = json_object_get(data, "steering_ids");
            for (size_t i = 0u; i < json_array_size(ids); ++i) {
                const char *id = json_string_value(json_array_get(ids, i));
                if (id && !strcmp(id, handoff->submitted)) {
                    snag_strcpy(handoff->turn, sizeof(handoff->turn),
                        snag_json_string(data, "turn_id"));
                }
            }
        } else if (!strcmp(type, "turn_started")) {
            const char *queue = snag_json_string(data, "queue_id");
            const char *turn = snag_json_string(data, "turn_id");
            if (queue && !strcmp(queue, handoff->queue) && turn) {
                snag_strcpy(handoff->turn, sizeof(handoff->turn), turn);
            }
        } else if (!strcmp(type, "future_turn_cancelled")) {
            json_t *ids = json_object_get(data, "queue_ids");
            for (size_t i = 0; i < json_array_size(ids); ++i) {
                const char *id = json_string_value(json_array_get(ids, i));
                if (id && !strcmp(id, handoff->queue)) handoff->result_needed = true;
            }
        } else if (snag_string_in(type,
                       "turn_completed turn_completed_silent turn_failed turn_interrupted")) {
            bool pending = false;
            for (size_t i = 0u; handoff->steering && i < app->session.pending_steering_count; ++i) {
                if (!strcmp(app->session.pending_steering[i].steering_id, handoff->submitted))
                    pending = true;
            }
            /* Normal completion carries unadmitted steering into the next
             * turn. Failure/cancellation clears it, even before a new request. */
            if (pending) continue;
            const char *turn = snag_json_string(data, "turn_id");
            if ((turn && handoff->turn[0] && !strcmp(turn, handoff->turn)) ||
                (handoff->steering && snag_string_in(type, "turn_failed turn_interrupted"))) {
                handoff->result_needed = true;
            }
        }
    }
}

static int
deliver_result(struct app_voice *v, const char *call, const char *text, bool final)
{
    /* Filter the complete result before excerpting or moving it to the socket
     * owner. A filtered journal copy does not protect this separate payload. */
    json_t *safe = json_pack("{s:s}", "model_text", text);
    if (!safe || snag_secret_result(&v->secrets, safe, NULL, 0u) < 0) {
        json_decref(safe);
        return -1;
    }
    text = snag_json_string(safe, "model_text");
    struct snag_buf spoken = {.max = SNAG_MAX_QUEUED_TEXT};
    size_t length = strlen(text);
    size_t end = length < SNAG_MAX_QUEUED_TEXT - 128u ? length : SNAG_MAX_QUEUED_TEXT - 128u;
    while (end && ((unsigned char)text[end] & 0xc0u) == 0x80u) --end;
    if ((!final && snag_buf_printf(&spoken, "Host interface update:\n") < 0) ||
        snag_buf_append(&spoken, text, end) < 0 ||
        (end < length &&
            snag_buf_printf(&spoken, "\n[Voice excerpt; full text retained in session.]") < 0) ||
        snag_buf_terminate(&spoken) < 0) {
        snag_buf_free(&spoken);
        json_decref(safe);
        return -1;
    }
    json_t *result = json_pack(
        "{s:s,s:s,s:b,s:b}", "call_id", call, "text", (const char *)spoken.data,
        "final", final, "source_consumed", true);
    snag_buf_free(&spoken);
    json_decref(safe);
    if (!result) return -1;
    pthread_mutex_lock(&v->mutex);
    if (v->result) {
        pthread_mutex_unlock(&v->mutex);
        json_decref(result);
        return -1;
    }
    v->result = result;
    pthread_mutex_unlock(&v->mutex);
    return 0;
}
static void
handoff_clear(struct app_voice *v, struct voice_handoff *handoff)
{
    json_decref(handoff->source);
    json_decref(handoff->reply);
    memset(handoff, 0, sizeof(*handoff));
    atomic_fetch_sub(&v->pending_handoffs, 1u);
}

static bool
working_observation(const char *type)
{
    return snag_string_in(type,
        "turn_started turn_completed turn_completed_silent turn_failed turn_interrupted "
        "response_output response_output_correction response_completed response_interrupted "
        "response_failed tool_started tool_finished process_closed input_received "
        "future_turn_queued future_turn_edited future_turn_cancelled steering_added "
        "control_requested control_started control_finished goal_started goal_replaced "
        "goal_reworded goal_lock_changed goal_completed goal_cancelled goal_paused goal_resumed "
        "goal_blocked model_selection_changed turn_model_changed effort_changed");
}

static bool
history_observation(const struct app_voice *v, uint64_t seq, const char *type, const json_t *data)
{
    if (!strcmp(type, "voice_transfer_adopted")) return true;
    if (working_observation(type)) return true;
    if (strcmp(type, "voice_event")) return false;
    const char *record_type = snag_json_string(json_object_get(data, "event"), "type");
    if (!record_type) return false;
    const char *operation = snag_json_string(json_object_get(data, "event"), "operation");
    if (!strcmp(record_type, "voice_response") && operation &&
        !strcmp(operation, "local_notice")) return false;
    if (!strcmp(record_type, "voice_response") && operation &&
        !strcmp(operation, "ui_observation")) {
        const char *presentation =
            snag_json_string(json_object_get(data, "event"), "presentation");
        /* Status labels change with token estimates and spinner state; they are
         * neither user input nor new working-model output. Keep them in history. */
        return !snag_string_in(presentation, "prompt prompt_closed");
    }
    /* Legacy maintenance receipts remain available through explicit history reads. */
    if (operation && !strncmp(operation, "native_compact", 14u)) return false;
    uint64_t boundary = v->native_restore_before;
    const char *origin = snag_json_string(data, "connection_id");
    bool previous = origin && strcmp(origin, v->connection);
    if (snag_string_in(record_type, "voice_transcript voice_result")) {
        return seq < boundary || previous;
    }
    return (seq < boundary || previous) && !strcmp(record_type, "voice_response");
}

int
snag_app_voice_ui_input(struct app_state *app, const struct snag_response_item *call,
    json_t **result, char *error, size_t size)
{
    const char *text = NULL;
    *result = NULL;
    if (!snag_json_arg_keys(call->arguments, "text", "", error, size) ||
        !snag_json_arg_text(
            call->arguments, "text", 1u, SNAG_MAX_DIRECT_PROMPT, false, &text, error, size)) {
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    struct app_voice *v = app->voice;
    if (!v || atomic_load(&v->stop) || (atomic_load(&v->done) && !v->retryable) ||
        voice_attachment_lost(v)) {
        *result = snag_tool_result_terminal(
            false, "Voice input no longer belongs to an active attachment; nothing was admitted.");
        return *result ? 0 : -1;
    }
    int rc = snag_ui_input(&app->ui, text, v->attachment);
    *result = snag_tool_result_terminal(rc == 0,
        rc == 0 ? "UI input accepted. This acknowledgement does not establish command completion. "
                  "Read subsequent UI output for execution, refusal or confirmation."
        : errno == EAGAIN ? "UI input queue is busy; nothing was admitted."
        : errno == ESTALE ? "Originating attachment ended; nothing was admitted."
                          : "UI input could not be admitted.");
    return *result ? 0 : -1;
}

static int
voice_transcript(
    struct app_state *app, struct app_voice *v, const json_t *event, char *error, size_t size)
{
    const char *speaker = snag_json_string(event, "speaker");
    if (!speaker || (strcmp(speaker, "user") && strcmp(speaker, "assistant"))) {
        return snag_errorf(error, size, "Voice transcript has no valid speaker");
    }
    v->conversation_used = true;
    json_t *safe = json_pack("{s:s}", "model_text", snag_json_string(event, "text"));
    int rc = safe ? snag_secret_result(&v->secrets, safe, error, size) : -1;
    if (!rc) {
        json_t *transcript = json_pack("{s:s,s:s,s:s}", "type", "voice_transcript", "speaker",
            speaker, "text", snag_json_string(safe, "model_text"));
        rc = transcript
                 ? snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_VOICE_EVENT,
                                              .data.voice = transcript})
                 : -1;
        json_decref(transcript);
    }
    json_decref(safe);
    return rc;
}

static json_t *
observation_record(struct app_state *app, uint64_t seq, const char *type, const json_t *data,
    const char *origin, uint64_t origin_seq, char *error, size_t size)
{
    struct app_voice *v = app->voice;
    char *encoded = snag_history_event_data(origin_seq, type, data, &v->secrets.wire, error, size);
    if (!encoded) return NULL;
    size_t length = strlen(encoded);
    json_t *record = json_pack("{s:s,s:s,s:I,s:s,s:I,s:s%,s:s,s:I}", "kind", "session_observation",
        "session_id", app->session.id, "seq", (json_int_t)seq, "event_type", type, "length",
        (json_int_t)length, "text", encoded, length, "origin_session_id", origin, "origin_seq",
        (json_int_t)origin_seq);
    snag_secret_clear(encoded, length);
    free(encoded);
    return record;
}

static int
native_updates_append(json_t *batch, json_t *record)
{
    json_t *entries = json_object_get(batch, "entries");
    json_t *entry = json_copy(record);
    const char *text = snag_json_string(entry, "text");
    if (!entries || !entry || !text) {
        json_decref(entry);
        return -1;
    }
    size_t length = strlen(text);
    if (length > VOICE_WORKING_WINDOW_BYTES - 128u) {
        size_t end = VOICE_WORKING_WINDOW_BYTES - 128u;
        while (end && ((unsigned char)text[end] & 0xc0u) == 0x80u) --end;
        struct snag_buf excerpt = {.max = VOICE_WORKING_WINDOW_BYTES};
        int rc = snag_buf_append(&excerpt, text, end);
        if (!rc) rc = snag_buf_printf(&excerpt,
            "\n[Excerpt; the complete message remains in working history.]\n");
        if (!rc) rc = snag_buf_terminate(&excerpt);
        if (!rc) rc = json_object_set_new(entry, "text", json_string((char *)excerpt.data));
        snag_secret_clear(excerpt.data, excerpt.len);
        snag_buf_free(&excerpt);
        if (rc) {
            json_decref(entry);
            return -1;
        }
    }
    if (json_array_append_new(entries, entry) < 0) return -1;
    size_t bytes = 0u;
    for (size_t i = 0u; i < json_array_size(entries); ++i)
        bytes += json_string_length(json_object_get(json_array_get(entries, i), "text")) + 2u;
    while (bytes > VOICE_WORKING_WINDOW_BYTES && json_array_size(entries) > 1u) {
        bytes -= json_string_length(json_object_get(json_array_get(entries, 0u), "text")) + 2u;
        if (json_array_remove(entries, 0u) < 0 ||
            json_object_set_new(batch, "truncated", json_true()) < 0) return -1;
    }
    return 0;
}

static int
native_observation(struct app_state *app, uint64_t seq, const char *type, const json_t *data,
    char *error, size_t size)
{
    /* Completed response items include the full public message. Per-token
     * journal envelopes repeat bookkeeping and can contaminate native ASR. */
    if (snag_string_in(type,
            "response_output response_output_correction input_received")) return 0;
    bool response = snag_string_in(type,
        "response_completed response_failed response_interrupted");
    bool complete = !strcmp(type, "response_completed");
    const json_t *items = json_object_get(data, complete ? "items" : "partial_public");
    bool public_text = false;
    for (size_t i = 0u; response && i < json_array_size(items); ++i) {
        const json_t *item = json_array_get(items, i);
        const char *body = snag_json_string(item, "text");
        public_text |= snag_string_in(snag_json_string(item, "kind"), "assistant") &&
            body && *body;
    }
    if (response && !public_text) return 0;
    struct snag_buf text = {.max = SNAG_MAX_EVENT_LINE};
    int rc = snag_buf_printf(&text, "Working-model update: ");
    for (const char *p = type; !rc && *p; ++p) {
        char c = *p == '_' ? ' ' : *p;
        rc = snag_buf_append(&text, &c, 1u);
    }
    if (!rc) rc = snag_buf_printf(&text, ".\n");
    if (response) {
        for (size_t i = 0u; !rc && i < json_array_size(items); ++i) {
            const json_t *item = json_array_get(items, i);
            const char *body = snag_json_string(item, "text");
            if (snag_string_in(snag_json_string(item, "kind"), "assistant") && body && *body) {
                const char *phase = snag_json_string(item, "phase");
                rc = snag_buf_printf(&text, "Working-model %s%s:\n%s\n",
                    phase && !strcmp(phase, "commentary") ? "progress" : "answer",
                    complete ? "" : " (unfinished)", body);
            }
        }
    }
    if (!strcmp(type, "voice_event")) data = json_object_get(data, "event");
    const char *fields[] = {"speaker", "presentation", "text", "prompt", "message", "reason",
        "new_provider", "new_model", "new_effort"};
    for (size_t i = 0u; !rc && i < sizeof(fields) / sizeof(*fields); ++i) {
        const char *value = snag_json_string(data, fields[i]);
        bool repeated = false;
        for (size_t j = 0u; response && value && j < json_array_size(items); ++j) {
            const char *body = snag_json_string(json_array_get(items, j), "text");
            repeated |= body && !strcmp(body, value);
        }
        if (repeated) continue;
        if (value && *value) rc = snag_buf_printf(&text, "%s: %s\n", fields[i], value);
    }
    if (!rc) rc = snag_buf_terminate(&text);
    json_t *record = !rc ? json_pack("{s:s,s:I,s:s,s:s}", "kind", "working_model_observation",
        "seq", (json_int_t)seq, "event_type", type, "text", (char *)text.data) : NULL;
    struct app_voice *v = app->voice;
    const char *turn = response ? snag_json_string(data, "turn_id") : NULL;
    if (record && turn && *turn && v->config.conversation_model[0]) {
        for (size_t i = 0u; i < SNAG_VOICE_HANDOFFS; ++i) {
            const struct voice_handoff *h = &v->handoffs[i];
            const char *connection = snag_json_string(h->source, "connection_id");
            if (h->queue[0] && h->admitted && connection && !strcmp(connection, v->connection) &&
                !strcmp(h->turn, turn)) {
                /* The same working turn has a correlated outcome. Keep this
                 * observation as context without scheduling a second reply. */
                if (json_object_set_new(record, "terminal_via_handoff", json_true())) {
                    json_decref(record);
                    record = NULL;
                }
                break;
            }
        }
    }
    json_t *safe = record ? voice_redact_bounded(v, record, SNAG_MAX_EVENT_LINE,
        error, size) : NULL;
    json_decref(record);
    snag_secret_clear(text.data, text.len);
    snag_buf_free(&text);
    if (!v->observation_record)
        v->observation_record = json_pack("{s:o,s:b}", "entries", json_array(), "truncated", false);
    rc = safe && v->observation_record ? native_updates_append(v->observation_record, safe) : -1;
    json_decref(safe);
    return rc;
}

static int
observation_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    struct app_state *app = opaque;
    struct app_voice *v = app->voice;
    if (voice_windowed_updates(v) && seq < v->native_restore_before) return 0;
    (void)state;
    if (!atomic_load(&v->history_sent) && seq >= v->native_restore_before) return 1;
    const char *origin = app->session.id;
    uint64_t origin_seq = seq;
    int selected = history_origin(&v->history_root, seq, &type, &data, &origin, &origin_seq);
    if (selected <= 0) return selected;
    if (!history_observation(v, seq, type, data)) return 0;
    /* Working-model output keeps the voice conversation informed. Individual
     * tool and process lifecycle receipts remain available through that model. */
    if (seq >= v->native_restore_before &&
        snag_string_in(type, "tool_started tool_finished process_closed")) {
        return 0;
    }
    if (voice_windowed_updates(v))
        return native_observation(app, seq, type, data, error, size);
    v->observation_record =
        observation_record(app, seq, type, data, origin, origin_seq, error, size);
    return v->observation_record ? SNAG_JOURNAL_STOP_AFTER : -1;
}

static int
initial_history_item(struct app_voice *v, bool working, const char *role, const char *prefix,
    const char *text, char *error, size_t size)
{
    if (!text || !*text) return 0;
    size_t limit = working ? VOICE_INITIAL_WORKING_BYTES
                           : VOICE_INITIAL_HISTORY_BYTES - VOICE_INITIAL_WORKING_BYTES;
    const char *source = working ? "working" : "voice";
    struct snag_buf content = {.max = VOICE_MESSAGE};
    int rc = snag_buf_printf(&content, "%s%s", prefix, text);
    if (!rc) rc = snag_buf_terminate(&content);
    json_t *item = !rc ? json_pack("{s:s,s:s,s:[{s:s,s:s}]}", "type", "message", "role", role,
        "content", "type", !strcmp(role, "assistant") ? "output_text" : "input_text", "text",
        (char *)content.data) : NULL;
    if (item && json_object_set_new(item, "source", json_string(source)) < 0) {
        json_decref(item);
        item = NULL;
    }
    json_t *safe = item ? voice_redact(v, item, error, size) : NULL;
    json_decref(item);
    snag_secret_clear(content.data, content.len);
    snag_buf_free(&content);
    size_t bytes = 0u;
    if (!safe || snag_json_digest_bounded(safe, VOICE_MESSAGE, NULL, &bytes) < 0) goto failed;
    ++v->initial_count;
    if (bytes >= limit) {
        /* Never silently turn a long record into an apparently complete one.
         * Its preview is useful, and its original is still readable in pages. */
        json_t *part = json_array_get(json_object_get(safe, "content"), 0u);
        const char *full = snag_json_string(part, "text");
        size_t length = strlen(full), end = limit / 8u;
        if (end > length) end = length;
        while (end < length && ((unsigned char)full[end] & 0xc0u) == 0x80u) --end;
        json_t *excerpt = json_pack("s%", full, end);
        if (!excerpt || json_object_set_new(part, "text", excerpt) < 0 ||
            json_object_set_new(safe, "text_truncated", json_true()) < 0 ||
            snag_json_digest_bounded(safe, VOICE_MESSAGE, NULL, &bytes) < 0) goto failed;
        v->initial_truncated = true;
    }
    if (bytes + 1u >= limit) goto failed;
    for (size_t i = 0u; bytes + 1u >= limit - v->initial_bytes[working];) {
        const json_t *old = json_array_get(v->initial_items, i);
        if (!old) goto failed;
        if (strcmp(snag_json_string(old, "source"), source)) {
            ++i;
            continue;
        }
        size_t old_bytes = 0u;
        if (snag_json_digest_bounded(old, VOICE_MESSAGE, NULL, &old_bytes) < 0) goto failed;
        v->initial_bytes[working] -= old_bytes + 1u;
        if (json_array_remove(v->initial_items, i) < 0) goto failed;
        v->initial_truncated = true;
    }
    if (json_array_append(v->initial_items, safe) < 0) goto failed;
    v->initial_bytes[working] += bytes + 1u;
    json_decref(safe);
    return rc;
failed:
    json_decref(safe);
    return snag_errorf(error, size, "Cannot prepare history preview; conversation retained");
}

static int
initial_history_event(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t size)
{
    struct app_voice *v = opaque;
    if (seq >= v->native_restore_before) return 1;
    const char *origin = state->id;
    uint64_t origin_seq = seq;
    int selected = history_origin(&v->history_root, seq, &type, &data, &origin, &origin_seq);
    if (selected <= 0) return selected;
    if (!strcmp(type, "voice_event")) {
        const json_t *event = json_object_get(data, "event");
        const char *role = snag_json_string(event, "speaker");
        if (snag_string_in(snag_json_string(event, "type"), "voice_transcript") &&
            snag_string_in(role, "user assistant")) {
            return initial_history_item(
                v, false, role, "", snag_json_string(event, "text"), error, size);
        }
        return 0;
    }
    if (snag_string_in(type, "turn_started steering_added")) {
        return initial_history_item(v, true, "user", "Earlier request to the working model:\n",
            snag_json_string(data, "text"), error, size);
    }
    if (snag_string_in(type, "response_completed response_interrupted response_failed")) {
        bool complete = !strcmp(type, "response_completed");
        const json_t *items = json_object_get(data, complete ? "items" : "partial_public");
        for (size_t i = 0u; i < json_array_size(items); ++i) {
            const json_t *item = json_array_get(items, i);
            if (snag_string_in(snag_json_string(item, "kind"), "assistant") &&
                initial_history_item(v, true, "assistant",
                    complete ? "Earlier working-model output:\n"
                        : "Earlier unfinished working-model output:\n",
                    snag_json_string(item, "text"), error, size) < 0) return -1;
        }
    }
    return 0;
}

static int
native_updates_publish(struct app_voice *v)
{
    if (!v->observation_record) return 0;
    json_t *batch = json_pack("{s:o,s:b}", "entries", json_array(), "truncated", false);
    if (!batch) return -1;
    int rc = 0;
    /* The mailbox is immutable after the voice owner takes it. Merge only
     * still-pending records, so a delayed voice turn gets the newest window. */
    pthread_mutex_lock(&v->mutex);
    const json_t *sources[] = {v->observation, v->observation_record};
    for (size_t i = 0u; !rc && i < 2u; ++i) {
        const json_t *entries = json_object_get(sources[i], "entries");
        if (json_is_true(json_object_get(sources[i], "truncated")))
            rc = json_object_set_new(batch, "truncated", json_true());
        for (size_t j = 0u; !rc && j < json_array_size(entries); ++j)
            rc = native_updates_append(batch, json_array_get(entries, j));
    }
    const json_t *entries = json_object_get(batch, "entries");
    struct snag_buf text = {.max = VOICE_WORKING_WINDOW_BYTES + 256u};
    if (!rc && json_is_true(json_object_get(batch, "truncated")))
        rc = snag_buf_printf(&text, "Recent working context; earlier updates remain in history.\n");
    for (size_t i = 0u; !rc && i < json_array_size(entries); ++i) {
        const char *body = snag_json_string(json_array_get(entries, i), "text");
        rc = body ? snag_buf_printf(&text, "%s\n\n", body) : -1;
    }
    if (!rc) rc = snag_buf_terminate(&text);
    const json_t *last = json_array_get(entries, json_array_size(entries) - 1u);
    if (!rc && (json_object_set_new(batch, "kind", json_string("working_model_observation")) < 0 ||
        json_object_set_new(batch, "event_type", json_string("working_context_batch")) < 0 ||
        json_object_set(batch, "seq", json_object_get(last, "seq")) < 0 ||
        json_object_set_new(batch, "text", json_string((char *)text.data)) < 0 ||
        json_object_set_new(batch, "length", json_integer((json_int_t)text.len)) < 0 ||
        json_object_set_new(batch, "offset", json_integer(0)) < 0 ||
        json_object_set_new(batch, "end", json_integer((json_int_t)text.len)) < 0 ||
        json_object_set_new(batch, "complete", json_true()) < 0)) rc = -1;
    if (!rc) {
        json_decref(v->observation);
        v->observation = batch;
        batch = NULL;
    }
    pthread_mutex_unlock(&v->mutex);
    json_decref(batch);
    snag_secret_clear(text.data, text.len);
    snag_buf_free(&text);
    if (!rc) {
        json_decref(v->observation_record);
        v->observation_record = NULL;
    }
    return rc;
}

static int
observation_service(struct app_state *app, char *error, size_t size)
{
    struct app_voice *v = app->voice;
    if (atomic_load(&v->stop) || atomic_load(&v->done)) return 0;
    if (!atomic_load(&v->history_queued)) {
        if (!v->initial_items && !(v->initial_items = json_array())) return -1;
        if (v->observation_cursor.next_seq < v->native_restore_before &&
            snag_session_each_event_forward(&app->session, &v->observation_cursor,
                SNAG_JOURNAL_PAGE_BYTES, initial_history_event, v, error, size) < 0) return -1;
        if (v->observation_cursor.next_seq < v->native_restore_before) return 0;
        json_t *context = NULL;
        if (voice_context_snapshot(app, v, &context, error, size) < 0) return -1;
        if (v->context_pending) {
            json_decref(context);
            return 0;
        }
        if (initial_context(v, context) < 0) {
            json_decref(context);
            return -1;
        }
        pthread_mutex_lock(&v->mutex);
        json_decref(v->context);
        v->context = context;
        pthread_mutex_unlock(&v->mutex);
        atomic_store(&v->history_queued, true);
        return 0;
    }
    if (atomic_load(&v->history_queued) && !atomic_load(&v->history_sent)) return 0;
    if (voice_windowed_updates(v)) {
        if (v->observation_cursor.next_seq < app->session.next_seq &&
            snag_session_each_event_forward(&app->session, &v->observation_cursor,
                SNAG_JOURNAL_PAGE_BYTES, observation_event, app, error, size) < 0) return -1;
        return native_updates_publish(v);
    }
    pthread_mutex_lock(&v->mutex);
    bool pending = v->observation != NULL;
    pthread_mutex_unlock(&v->mutex);
    if (pending) return 0;
    if (!v->observation_record) {
        if (v->observation_cursor.next_seq < app->session.next_seq) {
            int rc = snag_session_each_event_forward(&app->session, &v->observation_cursor,
                SNAG_JOURNAL_PAGE_BYTES, observation_event, app, error, size);
            if (rc < 0) return rc;
        }
        if (!v->observation_record) return 0;
    }
    /* Retain one decoded record so fragmentation never rereads it quadratically. */
    const char *text = snag_json_string(v->observation_record, "text");
    size_t length = json_string_length(json_object_get(v->observation_record, "text"));
    size_t start = v->observation_offset;
    if (!text || start >= length) return -1;
    /* One 1 KiB fragment bounds copying per service step, not model capacity. */
    size_t end = length - start > 1024u ? start + 1024u : length;
    while (end < length && end > start && ((unsigned char)text[end] & 0xc0u) == 0x80u) {
        --end;
    }
    bool complete = end == length;
    json_t *packet = json_copy(v->observation_record);
    if (!packet || json_object_set_new(packet, "offset", json_integer((json_int_t)start)) < 0 ||
        json_object_set_new(packet, "end", json_integer((json_int_t)end)) < 0 ||
        json_object_set_new(packet, "complete", json_boolean(complete)) < 0 ||
        json_object_set_new(packet, "text", json_stringn(text + start, end - start)) < 0) {
        json_decref(packet);
        return -1;
    }
    pthread_mutex_lock(&v->mutex);
    v->observation = packet;
    pthread_mutex_unlock(&v->mutex);
    v->observation_offset = complete ? 0u : end;
    if (complete) {
        json_decref(v->observation_record);
        v->observation_record = NULL;
    }
    return 0;
}

static int
voice_context_recover(struct app_state *app, char *error, size_t size)
{
    struct app_voice *v = app->voice;
    /* The socket owner has joined. Only a used connection has accumulated
     * context that a fresh call can reclaim. Retrying a rejected startup
     * document would submit the same bounded preview indefinitely. */
    if (!v->conversation_used && !v->background_appended) {
        return snag_errorf(error, size,
            "Voice provider rejected the startup context; original history is retained");
    }
    if (voice_record(app, v, json_pack("{s:s,s:s,s:s}", "type", "voice_response",
            "operation", "context_recovery", "reason", v->error)) < 0) return -1;
    v->capacity_pending = false;
    return 0;
}

int
snag_app_voice_service(struct app_state *app)
{
    struct app_voice *v = app->voice;
    if (!v || v->servicing) return 0;
    v->servicing = true;
    if (v->ui_observation_failed) {
        snag_app_voice_close(app);
        return snag_ui_text(&app->ui, SNAG_UI_ERROR,
            "Voice stopped: UI output could not be retained. Existing coding work is unchanged.");
    }
    if (voice_attachment_lost(v)) {
        snag_app_voice_close(app);
        return snag_ui_text(&app->ui, SNAG_UI_HOST, lost_terminal);
    }
    bool finished = atomic_load_explicit(&v->done, memory_order_acquire);
    if (finished && v->thread_started) {
        pthread_join(v->thread, NULL);
        v->thread_started = false;
    }
    char error[256] = {0};
    if (!atomic_load_explicit(&v->credential_accepted, memory_order_acquire)) {
        bool done = atomic_load_explicit(&v->done, memory_order_acquire);
        if (!done && !atomic_load_explicit(&v->credential_ready, memory_order_acquire)) {
            /* Existing delegations remain serviceable during replacement auth. */
            goto service_interface;
        }
        if (snag_secret_set_build(&v->secrets, NULL, &v->credential, error, sizeof(error)) < 0) {
            goto failed;
        }
        if (!done && !atomic_load(&v->stop)) {
            json_t *context = NULL;
            if (voice_context_snapshot(app, v, &context, error, sizeof(error)) < 0) goto failed;
            pthread_mutex_lock(&v->mutex);
            json_decref(v->context);
            v->context = context;
            pthread_mutex_unlock(&v->mutex);
        }
        atomic_store_explicit(&v->credential_accepted, true, memory_order_release);
    }
    if ((v->context_dirty || v->context_pending) && !atomic_load(&v->stop) &&
        !atomic_load(&v->done) && (!atomic_load(&v->history_queued) ||
            atomic_load(&v->history_sent))) {
        json_t *context = NULL;
        if (voice_context_snapshot(app, v, &context, error, sizeof(error)) < 0) goto failed;
        if (context) {
            pthread_mutex_lock(&v->mutex);
            json_decref(v->context);
            v->context = context;
            pthread_mutex_unlock(&v->mutex);
        }
        v->context_dirty = false;
    }
    if (observation_service(app, error, sizeof(error)) < 0) goto failed;
    for (;;) {
        pthread_mutex_lock(&v->mutex);
        json_t *event = NULL;
        if (v->notice_count) {
            event = v->notices[v->notice_read];
            if (json_object_get(event, "resident_revision") && v->result) {
                pthread_mutex_unlock(&v->mutex);
                break;
            }
            v->notices[v->notice_read] = NULL;
            v->notice_bytes -= v->notice_size[v->notice_read];
            v->notice_read = (v->notice_read + 1u) % VOICE_NOTICES;
            --v->notice_count;
        }
        pthread_mutex_unlock(&v->mutex);
        if (!event) break;
        const char *type = snag_json_string(event, "type");
        if (!strcmp(type, "voice_ready")) {
            if (atomic_load(&v->stop) || atomic_load(&v->done) || voice_attachment_lost(v)) {
                json_decref(event);
                continue;
            }
            bool mute = atomic_load(&v->muted);
            const char *label = !atomic_load(&v->history_sent)
                                    ? "[voice restoring history; mic off; /voice off cancels] "
                                : mute ? "[voice mic off; /voice unmute | off] "
                                       : "[voice starting mic; /voice mute | off] ";
            if (snag_ui_voice(&app->ui, label) == 0) {
                json_t *started =
                    v->config.conversation_model[0] && v->config.provider_transcription
                    ? json_pack("{s:s,s:s,s:s}", "type", "voice_started", "transcription_provider",
                          v->config.transcription_provider[0] ? v->config.transcription_provider :
                              v->config.provider,
                          "requested_transcription_model", v->config.transcribe_model)
                    : json_pack("{s:s}", "type", "voice_started");
                if (voice_record(app, v, started) < 0) {
                    json_decref(event);
                    goto failed;
                }
                atomic_store(&v->activate, true);
            } else {
                json_decref(event);
                goto failed;
            }
        } else if (!strcmp(type, "voice_handoff")) {
            if (atomic_load(&v->stop) || (atomic_load(&v->done) && !v->retryable) ||
                voice_attachment_lost(v)) {
                atomic_fetch_sub(&v->pending_handoffs, 1u);
                json_decref(event);
                continue;
            }
            json_t *revision = json_object_get(event, "resident_revision");
            if (revision && ((uint64_t)json_integer_value(revision) !=
                    atomic_load(&v->resident_revision) || atomic_load(&v->muted) ||
                    atomic_load(&v->mute_pending))) {
                json_t *rejection = json_pack("{s:s,s:s,s:b,s:b}", "call_id",
                    snag_json_string(event, "call_id"), "text",
                    "The source changed before admission; no work was accepted.",
                    "final", true, "source_consumed", false);
                atomic_fetch_sub(&v->pending_handoffs, 1u);
                json_decref(event);
                if (!rejection) goto failed;
                pthread_mutex_lock(&v->mutex);
                v->result = rejection;
                pthread_mutex_unlock(&v->mutex);
                continue;
            }
            struct voice_handoff *handoff = NULL;
            for (size_t i = 0; i < SNAG_VOICE_HANDOFFS; ++i) {
                if (!v->handoffs[i].call[0]) {
                    handoff = &v->handoffs[i];
                    break;
                }
            }
            if (!handoff) {
                json_decref(event);
                goto failed;
            }
            json_t *source = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}", "connection_id",
                v->connection, "input_id", snag_json_string(event, "input_id"), "response_id",
                snag_json_string(event, "response_id"), "call_id",
                snag_json_string(event, "call_id"), "provider", v->config.provider, "model",
                v->config.conversation_model[0] ? v->config.conversation_model :
                    v->config.realtime_model, "transcript", snag_json_string(event, "transcript"),
                "request", snag_json_string(event, "request"));
            const char *text_keys[] = {"transcript", "request"};
            for (size_t i = 0; source && i < 2u; ++i) {
                json_t *text =
                    json_pack("{s:s}", "model_text", snag_json_string(source, text_keys[i]));
                if (!text || snag_secret_result(&v->secrets, text, error, sizeof(error)) < 0 ||
                    json_object_set(source, text_keys[i], json_object_get(text, "model_text")) <
                        0) {
                    json_decref(source);
                    source = NULL;
                }
                json_decref(text);
            }
            if (!source ||
                voice_record(app, v,
                    json_pack("{s:s,s:s,s:O}", "type", "voice_response", "operation",
                        "working_request", "source", source)) < 0) {
                json_decref(source);
                json_decref(event);
                goto failed;
            }
            v->conversation_used = true;
            handoff->source = source;
            snag_strcpy(handoff->call, sizeof(handoff->call), snag_json_string(event, "call_id"));
            const char *tool = snag_json_string(event, "tool");
            const char *target = snag_json_string(event, "target");
            if (!target || !*target) {
                target = app->session.active_turn ? app->session.active_turn_id : "queue";
            }
            if (!tool || !*tool) tool = "submit_input";
            json_t *arguments = NULL;
            if (snag_string_in(tool,
                    "inspect_session read_voice_history read_working_history") &&
                json_is_object(json_object_get(event, "tool_arguments"))) {
                arguments = json_incref(json_object_get(event, "tool_arguments"));
            } else if (!strcmp(tool, "inspect_session")) {
                arguments = json_object();
                const char *keys[] = {"queue_after_seq", "queue_limit"};
                for (size_t i = 0u; arguments && i < 2u; ++i) {
                    json_t *value = json_object_get(event, keys[i]);
                    if (value && json_object_set(arguments, keys[i], value) < 0) {
                        json_decref(arguments);
                        arguments = NULL;
                    }
                }
            } else if (!strcmp(tool, "interrupt_turn")) {
                arguments = json_pack("{s:s}", "turn_id", target);
            } else {
                arguments = json_pack("{s:s,s:s}", "target", target,
                    "text", snag_json_string(source, "request"));
            }
            if (!arguments || handoff_record(app, v, handoff,
                    json_pack("{s:s,s:s,s:s,s:s,s:s,s:O}", "type", "voice_response", "operation",
                        "interface_tool_started", "call_id", handoff->call, "tool_call_id",
                        handoff->call, "tool", tool, "arguments", arguments)) < 0) {
                json_decref(arguments);
                json_decref(event);
                goto failed;
            }
            json_t *accepted = NULL;
            int admitted;
            if (strcmp(tool, "submit_input") && strcmp(tool, "interrupt_turn")) {
                struct snag_response_item call = {.name = (char *)tool, .arguments = arguments};
                admitted = snag_app_voice_read(app, &call, &accepted, error, sizeof(error));
            } else if (!strcmp(tool, "interrupt_turn")) {
                admitted = snag_app_voice_interrupt(
                    app, target, &accepted, error, sizeof(error));
            } else {
                admitted = snag_app_voice_submit(app, source, target, handoff->submitted,
                    &accepted, error, sizeof(error));
                if (!admitted && handoff->submitted[0] &&
                    !strcmp(snag_json_string(accepted, "status"), "succeeded")) {
                    if (!strcmp(target, "queue")) strcpy(handoff->queue, handoff->submitted);
                    else {
                        handoff->steering = true;
                        snag_strcpy(handoff->turn, sizeof(handoff->turn), target);
                    }
                }
            }
            json_decref(arguments);
            if (admitted < 0) {
                json_decref(accepted);
                accepted = snag_tool_result_terminal(false,
                    error[0] ? error : "The working model did not accept the request.");
            }
            if (!accepted || handoff_record(app, v, handoff,
                    json_pack("{s:s,s:s,s:s,s:s,s:s,s:O}", "type", "voice_response", "operation",
                        "interface_tool", "call_id", handoff->call, "tool_call_id", handoff->call,
                        "tool", tool, "result", accepted)) < 0) {
                json_decref(accepted);
                json_decref(event);
                goto failed;
            }
            handoff->reply = accepted ? json_pack("{s:s,s:s,s:s}", "status",
                snag_json_string(accepted, "status"), "text",
                snag_json_string(accepted, "model_text"), "stage",
                handoff->queue[0] || handoff->steering ? "admission" : "result") : NULL;
            json_decref(accepted);
            if (!handoff->reply) {
                json_decref(event);
                goto failed;
            }
            handoff->admitted = true;
            v->context_dirty = true;
        } else if (!strcmp(type, "voice_response") &&
            snag_string_in(snag_json_string(event, "operation"), "local_notice") &&
            snag_string_in(snag_json_string(json_object_get(event, "notice"), "type"),
                "voice_recording_started voice_recording_finished voice_recording_failed")) {
            const char *notice = snag_json_string(json_object_get(event, "notice"), "type");
            bool incomplete = json_is_true(json_object_get(json_object_get(event, "notice"),
                "incomplete"));
            const char *text = !strcmp(notice, "voice_recording_started")
                ? "Debug voice audio is being recorded locally in this session."
                : !strcmp(notice, "voice_recording_failed")
                    ? "Debug voice audio could not be recorded."
                    : incomplete ? "Debug voice audio is incomplete; see the session journal."
                                 : NULL;
            if (voice_record(app, v, json_incref(event)) < 0 ||
                (text && snag_ui_text(&app->ui, SNAG_UI_NOTICE, text) < 0)) {
                json_decref(event);
                goto failed;
            }
        } else if (!strcmp(type, "voice_response") &&
            snag_string_in(snag_json_string(event, "operation"), "local_notice") &&
            snag_string_in(snag_json_string(json_object_get(event, "notice"), "type"),
                "voice_finalization_unconfirmed voice_background_input_rejected")) {
            const char *notice = snag_json_string(json_object_get(event, "notice"), "type");
            const char *text = !strcmp(notice, "voice_background_input_rejected")
                ? "The voice provider rejected a background update. Voice is still listening."
                : "Voice devices stopped; remote session finalization was not confirmed.";
            if (voice_record(app, v, json_incref(event)) < 0 ||
                snag_ui_text(&app->ui, SNAG_UI_NOTICE, text) < 0) {
                json_decref(event);
                goto failed;
            }
        } else if (snag_string_in(type, "voice_expiring voice_buffering")) {
            /* Keep local transport notices visible and durable. The ordinary
             * host-text observer feeds working context back to voice. */
            const char *text = !strcmp(type, "voice_expiring")
                ? "Voice connection expires within one minute and will renew automatically. "
                  "/voice off cancels renewal."
                : "Voice audio arrived late; playback prefill adjusted. /voice off stops voice.";
            if (voice_record(app, v, json_pack("{s:s,s:s,s:O,s:s}", "type", "voice_response",
                    "operation", "local_notice", "notice", event, "text", text)) < 0 ||
                snag_ui_text(&app->ui, SNAG_UI_NOTICE, text) < 0) {
                json_decref(event);
                goto failed;
            }
        } else {
            if (voice_record(app, v, json_incref(event)) < 0) {
                json_decref(event);
                goto failed;
            }
            if (!strcmp(type, "voice_muted")) {
                bool mute = json_is_true(json_object_get(event, "muted"));
                if (mute == atomic_load(&v->muted) &&
                    snag_ui_voice(&app->ui, mute ? "[VOICE MUTED; /voice unmute | off] "
                                                 : "[VOICE MIC ON; /voice mute | off] ") < 0) {
                    json_decref(event);
                    goto failed;
                }
            }
            if (!strcmp(type, "voice_transcript") &&
                voice_transcript(app, v, event, error, sizeof(error)) < 0) {
                json_decref(event);
                goto failed;
            }
        }
        json_decref(event);
    }
    for (unsigned int who = 0; who < 2u; ++who) {
        char caption[sizeof(v->caption[who])];
        pthread_mutex_lock(&v->mutex);
        bool changed = v->caption_dirty[who];
        memcpy(caption, v->caption[who], sizeof(caption));
        v->caption_dirty[who] = false;
        pthread_mutex_unlock(&v->mutex);
        if (changed) {
            json_t *safe = json_pack("{s:s}", "model_text", caption);
            int rc = safe ? snag_secret_result(&v->secrets, safe, error, sizeof(error)) : -1;
            if (!rc) rc = snag_ui_caption(&app->ui, who, snag_json_string(safe, "model_text"));
            json_decref(safe);
            if (rc < 0) goto failed;
        }
    }
service_interface:
    if (v->close_requested) {
        snag_app_voice_close(app);
        return snag_ui_text(&app->ui, SNAG_UI_HOST, "Voice off; coding work continues.");
    }
    for (size_t i = 0; i < SNAG_VOICE_HANDOFFS; ++i) {
        struct voice_handoff *handoff = &v->handoffs[i];
        if (!handoff->call[0]) continue;
        bool current = !strcmp(v->connection, snag_json_string(handoff->source, "connection_id"));
        if (!current && handoff->admitted && !handoff->reply) {
            /* The canonical queue still owns accepted work and publishes its
             * eventual outcome. This obsolete native call cannot receive it. */
            if (handoff_record(app, v, handoff,
                    json_pack("{s:s,s:s,s:s,s:s}", "type", "voice_response", "operation",
                        "interface_connection_retired", "call_id", handoff->call, "queue_id",
                        handoff->queue)) < 0)
                goto failed;
            handoff_clear(v, handoff);
            continue;
        }
        if (!handoff->reply && !handoff->result_needed) continue;
        /* Only this session owner produces results. A slow voice consumer
         * delays the next result without losing correlation or stopping voice. */
        pthread_mutex_lock(&v->mutex);
        bool occupied = v->result != NULL;
        pthread_mutex_unlock(&v->mutex);
        bool deliver = current && !atomic_load(&v->done) && !atomic_load(&v->stop);
        if (occupied && deliver) continue;
        if (handoff->reply) {
            const char *text = snag_json_string(handoff->reply, "text");
            int rc = handoff_record(app, v, handoff,
                json_pack("{s:s,s:s,s:s,s:s,s:O}", "type", "voice_response", "operation",
                    "interface_reply", "call_id", handoff->call, "queue_id", handoff->queue,
                    "reply", handoff->reply));
            if (!rc && deliver) {
                rc = deliver_result(
                    v, handoff->call, text, !handoff->queue[0] && !handoff->steering);
            }
            if (rc < 0) goto failed;
            json_decref(handoff->reply);
            handoff->reply = NULL;
            if (!handoff->queue[0] && !handoff->steering) handoff_clear(v, handoff);
            continue;
        }
        if (!handoff->admitted) continue;
        json_t *result = NULL;
        if (snag_session_voice_status(
                &app->session, handoff->submitted, &result, error, sizeof(error)) < 0)
            goto failed;
        const char *text = snag_json_string(result, "text");
        int rc = handoff_record(app, v, handoff,
            json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s}", "type", "voice_result", "call_id",
                handoff->call, "queue_id", handoff->queue, "steering_id",
                handoff->steering ? handoff->submitted : "",
                "turn_id", snag_json_string(result, "turn_id"),
                "status", snag_json_string(result, "status"), "text", text));
        if (!rc && deliver) {
            rc = deliver_result(v, handoff->call, text, true);
        }
        json_decref(result);
        if (rc < 0) goto failed;
        handoff_clear(v, handoff);
    }
    if (v->transfer_target[0]) {
        v->servicing = false;
        return 0;
    }
    if (finished && v->capacity_pending && !atomic_load(&v->stop)) {
        int rc = voice_context_recover(app, error, sizeof(error));
        if (rc < 0) {
            snprintf(v->error, sizeof(v->error), "%s",
                error[0] ? error : "Voice context recovery failed; originals retained");
            v->retryable = false;
        } else if (rc) {
            v->servicing = false;
            return 0;
        }
    }
    if (finished && v->retryable && !atomic_load(&v->stop)) {
        uint64_t now = snag_monotonic_ms();
        if (!v->reconnect_at) {
            uint32_t delay = snag_provider_retry_delay_ms(
                v->reconnects, v->retry_after_ms != 0u, v->retry_after_ms);
            if (voice_record(app, v,
                    json_pack("{s:s,s:s,s:s,s:i}", "type", "voice_response", "operation",
                        "connection_retry", "reason", v->error, "delay_ms", (int)delay)) < 0 ||
                snag_ui_voice(&app->ui, "[voice reconnecting; mic off; /voice off cancels] ") < 0) {
                goto failed;
            }
            v->reconnect_at = now + delay;
            if (v->reconnects < UINT_MAX) ++v->reconnects;
        } else if (now >= v->reconnect_at && connection_restart(app, error, sizeof(error)) < 0) {
            goto failed;
        }
        v->servicing = false;
        return 0;
    }
    if (finished) {
        snprintf(error, sizeof(error), "%s", v->error[0] ? v->error : "Voice stopped.");
        int rc =
            voice_record(app, v, json_pack("{s:s,s:s}", "type", "voice_stopped", "reason", error));
        v->stopped_recorded = !rc;
        snag_app_voice_close(app);
        snag_ui_audio(&app->ui, "", false);
        return rc < 0 ? -1 : snag_ui_text(&app->ui, SNAG_UI_HOST, error);
    }
    v->servicing = false;
    return 0;
failed:
    snag_app_voice_close(app);
    snag_ui_audio(&app->ui, "", false);
    return snag_ui_text(&app->ui, SNAG_UI_ERROR,
        "Voice stopped: its input, journal, device or UI could not be retained safely. Coding work "
        "stays with its existing owner.");
}
int
snag_app_voice_command(struct app_state *app, const char *line, bool *handled)
{
    *handled = !strcmp(line, "/voice") || !strncmp(line, "/voice ", 7u);
    if (!*handled || !strcmp(line, "/voice devices")) {
        *handled = false;
        return 0;
    }
    if (!strcmp(line, "/voice"))
        return snag_ui_text(&app->ui, SNAG_UI_HOST,
            !app->voice                      ? "Voice: OFF"
            : atomic_load(&app->voice->stop)  ? "Voice: stopping"
            : atomic_load(&app->voice->muted) ? "Voice: ON (muted)"
                                             : "Voice: ON");
    if (!strcmp(line, "/voice off")) {
        if (app->voice_switch) {
            if (app->voice_switch->sent)
                app->voice_switch->mode = SNAG_SESSION_VOICE_OFF;
            else {
                free(app->voice_switch);
                app->voice_switch = NULL;
            }
        }
        if (app->voice) {
            /* Off supersedes a prepared transfer and follows the usual durable stop. */
            app->voice->transfer_target[0] = '\0';
            struct app_voice *v = app->voice;
            atomic_store(&v->stop, true);
            if (v->thread_started) {
                pthread_join(v->thread, NULL);
                v->thread_started = false;
            }
            if (snag_app_voice_service(app) < 0) return -1;
        }
        return snag_ui_text(&app->ui, SNAG_UI_HOST,
            "Voice off; coding work remains under the existing session controls.");
    }
    if (!strcmp(line, "/voice mute") || !strcmp(line, "/voice unmute")) {
        if (!app->voice)
            return snag_ui_text(&app->ui, SNAG_UI_ERROR, "Voice is off. Use /voice on first.");
        bool mute = !strcmp(line, "/voice mute");
        if (mute == atomic_load(&app->voice->muted)) return 0;
        if (mute) {
            atomic_store(&app->voice->muted, true);
            atomic_store(&app->voice->mute_pending, true);
        }
        const char *label = app->voice->transfer_target[0] ? "[voice switching sessions; mic off] "
                            : mute                         ? "[voice muting; /voice unmute | off] "
                                   : "[voice starting mic; /voice mute | off] ";
        int rc = snag_ui_voice(&app->ui, label);
        if (!rc && !mute) atomic_store(&app->voice->muted, false);
        if (!rc && app->voice_switch && app->voice_switch->mode != SNAG_SESSION_VOICE_OFF)
            app->voice_switch->mode = mute ? SNAG_SESSION_VOICE_MUTED : SNAG_SESSION_VOICE_ON;
        if (rc) snag_app_voice_close(app);
        return rc < 0 ? -1 : 0;
    }
    if (strcmp(line, "/voice on"))
        return snag_ui_text(&app->ui, SNAG_UI_HOST, "Use /voice on, off, mute, unmute or devices.");
    return voice_start(app, false, snag_ui_session_attachment(&app->ui));
}

static int
voice_start(struct app_state *app, bool muted, uint64_t attachment)
{
    if (attachment && snag_ui_session_attachment(&app->ui) != attachment) return 0;
    if (app->voice || app->audio || app->attaching)
        return snag_ui_text(
            &app->ui, SNAG_UI_ERROR, "Stop the active audio operation before starting voice.");
    struct snag_audio_config resolved;
    const struct snag_provider_config *provider =
        snag_provider_audio_config(app->config, app->session.default_provider, &resolved);
    const struct snag_audio_config *cfg = &resolved;
    if (!provider)
        return snag_ui_text(&app->ui, SNAG_UI_ERROR, "Selected voice provider is not configured.");
    if (cfg->transcription_provider[0]) {
        const struct snag_provider_config *transcription =
            snag_config_provider(app->config, cfg->transcription_provider);
        char error[256];
        if (snag_auth_config_check(transcription, error, sizeof(error)))
            return snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
    }
#if !SNAJPAGENT_RESIDENT_VOICE
    if (cfg->conversation_model[0])
        return snag_ui_text(&app->ui, SNAG_UI_ERROR,
            "This build has no resident voice support; microphone stayed off.");
#endif
#if !SNAJPAGENT_AV
    if (cfg->conversation_model[0] && cfg->provider_transcription)
        return snag_ui_text(&app->ui, SNAG_UI_ERROR,
            "Provider transcription requires linked media encoding; microphone stayed off.");
#endif
    if (snag_ui_voice(&app->ui, "[voice connecting; mic off; /voice off cancels] ") != 0)
        return snag_ui_text(&app->ui, SNAG_UI_ERROR,
            "Voice requires a raw interactive terminal with a visible capture prompt.");
    char
        message[SNAG_CONFIG_URL_MAX + SNAG_CONFIG_MODEL_MAX + SNAG_CONFIG_PROVIDER_NAME_MAX + 256u],
        error[256];
    if (snag_session_persist(&app->store, &app->session, error, sizeof(error)) < 0) {
        snag_ui_audio(&app->ui, "", false);
        return snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
    }
    if (cfg->transcription_provider[0]) {
        snprintf(message, sizeof(message),
            "Voice sends microphone audio to %.*s; recognized text and coding context go to %.*s. "
            "Use /voice mute or /voice off.",
            (int)sizeof(cfg->transcription_provider) - 1, cfg->transcription_provider,
            (int)sizeof(cfg->provider) - 1, cfg->provider);
    } else snprintf(message, sizeof(message),
        cfg->conversation_model[0] && !cfg->provider_transcription ?
            "Voice recognizes and synthesizes locally; conversation and coding context go to %.*s. "
            "Use /voice mute or /voice off." :
            "Voice sends microphone audio and coding context to %.*s. "
            "Use /voice mute or /voice off.",
        (int)sizeof(cfg->provider) - 1, cfg->provider);
    if (snag_ui_text(&app->ui, SNAG_UI_HOST, message) < 0) return -1;
    struct app_voice *v = calloc(1, sizeof(*v));
    if (!v) return -1;
    v->debug = app->cli && app->cli->debug;
    v->provider = *provider;
    v->provider.models = NULL;
    v->provider.model_count = 0;
    v->config = *cfg;
    v->root_config = app->config;
    /* The session directory remains open until the connection owner is joined. */
    v->recording_dir = app->session.dir_fd;
    atomic_init(&v->resident_revision, 0u);
    /* Physical connections renew; routing still belongs to this session. */
    memcpy(v->session_id, app->session.id, sizeof(v->session_id));
    /* Configuration reload is excluded while voice owns this borrowed source. */
    v->root_fd = app->store.root_fd;
    snag_credential_clear(&v->credential);
    if (pthread_mutex_init(&v->mutex, NULL)) {
        free(v);
        return -1;
    }
    atomic_init(&v->stop, false);
    atomic_init(&v->muted, muted);
    atomic_init(&v->mute_pending, false);
    atomic_init(&v->activate, false);
    atomic_init(&v->done, false);
    atomic_init(&v->credential_ready, false);
    atomic_init(&v->pending_handoffs, 0u);
    atomic_init(&v->history_queued, false);
    atomic_init(&v->history_sent, false);
    atomic_init(&v->credential_accepted, false);
    atomic_init(&v->output_ready, false);
    v->ui = &app->ui;
    v->attachment = attachment;
    for (size_t i = 0; i < 8u; ++i) snag_buf_init(&v->send[i], VOICE_MESSAGE);
    snag_buf_init(&v->receive, VOICE_MESSAGE);
    snag_buf_init(&v->context_frame, VOICE_MESSAGE);
    app->voice = v;
    if (snag_random_id(v->connection) < 0 ||
        snag_secret_set_build(&v->secrets, app->config, NULL, error, sizeof(error)) < 0)
        goto failed;
    if (voice_context_snapshot(app, v, &v->context, error, sizeof(error)) < 0) goto failed;
    observation_start(v, &app->session);
    if (pthread_create(&v->thread, NULL, voice_owner, v)) goto failed;
    observe_ui(app);
    v->thread_started = true;
    return 0;
failed:
    snag_app_voice_close(app);
    snag_ui_audio(&app->ui, "", false);
    return snag_ui_text(&app->ui, SNAG_UI_ERROR,
        "Voice could not load credentials or start its connection owner; microphone stayed off.");
}
