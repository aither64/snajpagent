/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"
#include "base.h"
#include "config.h"
#include "fixture_store_legacy.h"
#include "json.h"
#include "tools.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#endif

#ifndef _WIN32
struct finish_probe {
    const char *call_id;
    bool seen;
};

static int
finished_result(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct finish_probe *probe = opaque;
    const char *call_id;
    (void)state;
    (void)seq;
    (void)error;
    (void)error_size;
    if (strcmp(type, "tool_finished") ||
        !(call_id = snag_json_string(data, "call_id")) || strcmp(call_id, probe->call_id))
        return 0;
    json_t *result = json_object_get(data, "result");
    json_t *ref = json_object_get(result, "output_ref");
    const char *text = snag_json_string(result, "model_text");
    uint64_t exit_code, start, end;
    assert(!probe->seen && !strcmp(snag_json_string(result, "status"), "succeeded"));
    assert(!snag_json_integer_u64(result, "exit_code", &exit_code) && exit_code == 0u);
    assert(text && strstr(text, "poll-ok"));
    assert(ref && !snag_json_integer_u64(ref, "stdout_start", &start) && start == 0u);
    assert(!snag_json_integer_u64(ref, "stdout_end", &end) && end == 7u);
    probe->seen = true;
    return 0;
}

static bool projection_closes_input;
static unsigned int projection_calls;
static bool submit_probe_active, submit_probe_tail_access;
static unsigned int submit_probe_calls;

static pthread_mutex_t lease_probe_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool lease_probe_active, lease_probe_held, lease_probe_closed;
static bool lease_probe_closed_at_release, lease_probe_revoke_held;
static unsigned int lease_probe_releases;

static int probe_view_admission_acquire(struct snag_ui *, uint64_t);
static void probe_view_admission_release(struct snag_ui *);
static void probe_direct_tail_close(struct snag_ui *);
static void probe_direct_tail_revoke(struct snag_ui *);
static int probe_ui_submitted(struct snag_ui *, const char *, const char *, bool);

#if SNAJPAGENT_VM
static struct snag_ui *tail_ui;
static json_t *published_tail;
static unsigned int tail_publications;
static const json_t *proof_events;
static size_t proof_reads, proof_expire;

static int
capture_proof_events(
    const struct snag_session *session, const json_t **recent, const json_t **history)
{
    if (!proof_events) return snag_context_capture_seam(session, recent, history);
    *recent = proof_events;
    *history = NULL;
    return 0;
}

static json_t *
read_proof_event(const json_t *array, size_t index)
{
    if (proof_events && proof_events == array) ++proof_reads;
    return json_array_get(array, index);
}

static uint64_t
proof_clock(void)
{
    if (!proof_events) return snag_monotonic_ms();
    return proof_reads >= proof_expire ? 5000u : 0u;
}

static int
capture_tail_state(struct snag_ui *ui, const struct snag_session *session, const json_t *tail)
{
    if (ui != tail_ui) return snag_ui_view_state_tail(ui, session, tail);
    json_decref(published_tail);
    published_tail = json_incref((json_t *)tail);
    ui->view_state_seq = session->next_seq;
    ++tail_publications;
    return 0;
}
#define snag_ui_view_state_tail capture_tail_state
#define snag_context_capture_seam capture_proof_events
#define json_array_get read_proof_event
#define snag_monotonic_ms proof_clock
#endif

static int
cancelled_request_build(struct app_state *app, const json_t *steering, unsigned int cycle,
    bool fallback_history_only, const struct snag_credential *credential,
    struct snag_context_projection *projection, const char **count_method, char *error,
    size_t error_size)
{
    (void)steering;
    (void)cycle;
    (void)fallback_history_only;
    (void)credential;
    (void)projection;
    (void)count_method;
    ++projection_calls;
    app->input_closed = projection_closes_input;
    return snag_fail(error, error_size, ECANCELED, "request projection cancelled");
}

/* Force the projection boundary while keeping turn execution and its journal real. */
#define snag_app_request_build cancelled_request_build
#define snag_ui_view_admission_acquire probe_view_admission_acquire
#define snag_ui_view_admission_release probe_view_admission_release
#define snag_ui_direct_tail_close probe_direct_tail_close
#define snag_ui_direct_tail_revoke probe_direct_tail_revoke
#define snag_ui_submitted probe_ui_submitted
#include "../src/app.c"
#undef snag_app_request_build
#undef snag_ui_view_admission_acquire
#undef snag_ui_view_admission_release
#undef snag_ui_direct_tail_close
#undef snag_ui_direct_tail_revoke
#undef snag_ui_submitted
#undef snag_ui_view_state_tail
#undef snag_context_capture_seam
#undef json_array_get
#undef snag_monotonic_ms

static int
probe_view_admission_acquire(struct snag_ui *ui, uint64_t generation)
{
    if (!lease_probe_active) return snag_ui_view_admission_acquire(ui, generation);
    assert(generation && !lease_probe_held);
    assert(pthread_mutex_lock(&lease_probe_mutex) == 0);
    lease_probe_held = true;
    return 0;
}

static void
probe_view_admission_release(struct snag_ui *ui)
{
    if (!lease_probe_active) {
        snag_ui_view_admission_release(ui);
        return;
    }
    assert(lease_probe_held);
    lease_probe_closed_at_release = lease_probe_closed;
    lease_probe_held = false;
    ++lease_probe_releases;
    assert(pthread_mutex_unlock(&lease_probe_mutex) == 0);
}

static void
probe_direct_tail_close(struct snag_ui *ui)
{
    (void)ui;
    assert(lease_probe_active && lease_probe_held);
    lease_probe_closed = true;
}

static void
probe_direct_tail_revoke(struct snag_ui *ui)
{
    if (lease_probe_active && lease_probe_held) lease_probe_revoke_held = true;
    snag_ui_direct_tail_revoke(ui);
}

static int
probe_ui_submitted(struct snag_ui *ui, const char *label, const char *text, bool input)
{
    if (!submit_probe_active) return snag_ui_submitted(ui, label, text, input);
    ++submit_probe_calls;
    submit_probe_tail_access = ui->direct_tail_access;
    return 0;
}

#if SNAJPAGENT_VM
static void
test_pending_direct_tail(void)
{
    struct app_state app = {0};
    struct snag_session *session = &app.session;
    struct snag_journal_cursor preceding = {.next_seq = 7u, .offset = 1200};
    memset(preceding.prev_sha256, 'a', SNAG_SHA256_HEX_LEN);
    session->next_seq = 9u;
    session->log_end = 1500;
    memset(session->prev_sha256, 'b', SNAG_SHA256_HEX_LEN);

    /* A checkpoint can make the current cut newer than the actual input. */
    begin_direct_tail(&app, &preceding, 7u, NULL);
    bool failed;
    json_t *pending = direct_tail_snapshot(&app, &failed);
    assert(pending && !failed);
    assert(json_integer_value(json_object_get(pending, "input_seq")) == 7);
    assert(!strcmp(snag_json_string(pending, "phase"), "pending"));
    assert(!strcmp(snag_json_string(pending, "origin"), "terminal"));
    assert(!json_object_get(pending, "request"));
    assert(json_is_null(json_object_get(pending, "turn_id")));
    assert(json_is_null(json_object_get(pending, "response_id")));
    assert(json_is_null(json_object_get(pending, "user")));
    assert(json_is_null(json_object_get(pending, "preview")));
    assert(json_is_null(json_object_get(pending, "end_seq")));
    json_t *cut = json_object_get(pending, "preceding");
    assert(json_integer_value(json_object_get(cut, "seq")) == 6);
    assert(json_integer_value(json_object_get(cut, "end")) == preceding.offset);
    assert(!strcmp(snag_json_string(cut, "sha256"), preceding.prev_sha256));

    /* Exact bound includes hash and bytes even at the same sequence. */
    ++session->log_end;
    assert(!direct_tail_snapshot(&app, &failed) && !failed);
    --session->log_end;
    session->prev_sha256[0] = 'c';
    assert(!direct_tail_snapshot(&app, &failed) && !failed);
    clear_direct_tail(&app);
    json_decref(pending);
}

static void
test_direct_protection_sources(void)
{
    struct snag_config config;
    struct app_state app = {.config = &config, .managed_config_sha256 = "fixture"};
    char error[256] = "";
    snag_config_init(&config);
    assert(config.provider_count == 1u);
    struct snag_provider_config *provider = &config.providers[0];
    struct snag_provider_config *other = &config.providers[1];
    snag_secret_source_free(&provider->api_key);
    snag_config_provider_init(provider, "local-proxy");
    snag_config_provider_init(other, "codex-lb");
    config.provider_count = 2u;
    provider->exact_token_count = SNAG_TOKEN_COUNT_OFF;
    other->exact_token_count = SNAG_TOKEN_COUNT_OFF;
    assert(snag_strcpy(config.provider, sizeof(config.provider), provider->name));
    assert(!snag_secret_source_parse(&provider->api_key, "\"local-fixture-key\"", NULL,
        error, sizeof(error)));
    assert(!snag_secret_source_parse(&other->api_key, "\"other-fixture-key\"", NULL,
        error, sizeof(error)));
    assert(!snag_auth_config_open(-1, NULL, &config, error, sizeof(error)));
    assert(!snag_auth_config_check(provider, error, sizeof(error)));
    assert(!snag_auth_config_check(other, error, sizeof(error)));
    assert(snag_strcpy(app.session.default_provider, sizeof(app.session.default_provider),
        provider->name));
    assert(direct_protection_sources(&app, provider, UINT64_MAX, false));
    assert(!direct_protection_sources(&app, other, UINT64_MAX, false));

    assert(snag_strcpy(app.session.default_provider, sizeof(app.session.default_provider),
        other->name));
    assert(direct_protection_sources(&app, other, UINT64_MAX, false));
    char *snapshot = other->api_key.snapshot;
    other->api_key.snapshot = NULL;
    assert(!direct_protection_sources(&app, other, UINT64_MAX, false));
    other->api_key.snapshot = snapshot;
    provider->api_key.retained = false;
    assert(!direct_protection_sources(&app, other, UINT64_MAX, false));
    provider->api_key.retained = true;
    app.direct_history.ineligible = true;
    assert(!direct_protection_sources(&app, other, UINT64_MAX, false));

    snag_auth_config_close(&config);
    snag_config_free(&config);
}

static void
append_proof_event(json_t *recent, const char *type, json_t *data)
{
    assert(data);
    assert(json_array_append_new(recent, json_pack("{s:s,s:o}", "type", type, "data", data)) == 0);
}

static void
test_structured_direct_proof_walk(void)
{
    const unsigned int groups = 32u;
    const char scope[] = "fixture-scope";
    struct app_state app = {.session.turn_count = groups + 1u, .session.active_prompt = "user"};
    json_t *recent = json_array(), *input = json_array();
    json_t *request = json_pack("{s:o}", "input", input), *first_close = NULL;
    size_t first_close_index = 0u;
    assert(recent && input && request);
    for (unsigned int i = 1u; i <= groups + 1u; ++i) {
        char turn[33], response[33], item[33];
        assert(snprintf(turn, sizeof(turn), "%032x", i) == 32);
        assert(snprintf(response, sizeof(response), "%032x", groups + 1u + i) == 32);
        assert(snprintf(item, sizeof(item), "%032x", 2u * (groups + 1u) + i) == 32);
        const char *provider = i % 2u ? "codex" : "gateway";
        assert(json_array_append_new(input, json_pack("{s:s,s:s}",
            "role", "user", "content", SNAG_INPUT_METADATA_PREFIX)) == 0);
        assert(json_array_append_new(input, json_pack("{s:s,s:s}",
            "role", "user", "content", "user")) == 0);
        append_proof_event(recent, "turn_started", json_pack("{s:i,s:s,s:{s:s,s:s,s:s}}",
            "turn_number", (int)i, "turn_id", turn, "config",
            "provider", provider, "model", "model", "effort", "low"));
        if (i > groups) break;
        if (i == 1u)
            for (size_t j = 0u; j < 128u; ++j)
                append_proof_event(recent, "input_admitted", json_object());
        append_proof_event(recent, "response_started", json_pack("{s:i,s:s,s:s,s:s,s:s,s:s}",
            "cycle", 1, "turn_id", turn, "response_id", response,
            "provider", provider, "model", "model", "effort", "low"));
        json_t *items = json_pack("[{s:s,s:s,s:s,s:s,s:s}]", "kind", "assistant", "phase",
            "final_answer", "local_item_id", item, "provider_item_id", item, "text", "answer");
        json_t *continuation = json_array();
        assert(items && continuation);
        if (i % 2u) {
            for (int before = 0; before <= 1; ++before) {
                json_t *reasoning = json_pack("{s:s,s:s}", "type", "reasoning", "id",
                    before == 0 ? "fixture-before" : "fixture-after");
                assert(reasoning);
                assert(json_array_append_new(continuation,
                    json_pack("{s:i,s:O}", "before", before, "item", reasoning)) == 0);
                assert(json_array_append_new(input, reasoning) == 0);
                if (!before)
                    assert(json_array_append_new(input,
                        json_pack("{s:s,s:s,s:s,s:s,s:[{s:s,s:s}],s:s}",
                        "type", "message", "id", item, "role", "assistant", "status", "completed",
                        "content", "type", "output_text", "text", "answer", "phase",
                        "final_answer")) == 0);
            }
        } else {
            assert(json_array_append_new(input, json_pack("{s:s,s:s,s:s}",
                "role", "assistant", "content", "answer", "phase", "final_answer")) == 0);
        }
        append_proof_event(recent, "response_completed", json_pack("{s:s,s:s,s:s,s:o,s:o}",
            "turn_id", turn, "response_id", response, "continuation_scope", scope,
            "items", items, "continuation", continuation));
        json_t *close = json_pack("{s:s,s:s,s:s}",
            "turn_id", turn, "final_response_id", response, "final_item_id", item);
        if (i == 1u) {
            first_close = close;
            first_close_index = json_array_size(recent);
        }
        append_proof_event(recent, "turn_completed", close);
        direct_protection_pair(app.direct_history.covered_pairs, "user", "answer");
    }

    proof_events = recent;
    proof_reads = 0u;
    proof_expire = SIZE_MAX;
    assert(direct_protection_request(&app, request, scope, 5000u));
    size_t complete_reads = proof_reads;
    proof_reads = 0u;
    proof_expire = 48u;
    assert(!direct_protection_request(&app, request, scope, 5000u));
    size_t expired_reads = proof_reads;
    proof_expire = SIZE_MAX;
    assert(!direct_protection_request(&app, request, "different-scope", 5000u));
    json_t *item = json_incref(json_object_get(first_close, "final_item_id"));
    assert(item);
    assert(json_object_set_new(first_close, "final_item_id", json_string("wrong")) == 0);
    assert(!direct_protection_request(&app, request, scope, 5000u));
    assert(json_object_set_new(first_close, "final_item_id", item) == 0);
    /* A close after the next turn starts cannot complete the earlier proof. */
    assert(json_array_insert(recent, first_close_index + 2u,
        json_array_get(recent, first_close_index)) == 0);
    assert(json_array_remove(recent, first_close_index) == 0);
    assert(!direct_protection_request(&app, request, scope, 5000u));
    proof_events = NULL;
    printf("structured proof: %zu reads for %zu events, %zu reads at deadline\n",
        complete_reads, json_array_size(recent), expired_reads);
    fflush(stdout);
    assert(complete_reads <= json_array_size(recent) + groups / 2u && expired_reads == 48u);
    json_decref(request);
    json_decref(recent);
}
#endif

struct shutdown_probe {
    unsigned int failed, recovered, interrupted;
};

static int
shutdown_result(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct shutdown_probe *probe = opaque;
    (void)state;
    (void)seq;
    (void)error;
    (void)error_size;
    if (!strcmp(type, "turn_failed")) {
        assert(!strcmp(snag_json_string(data, "class"), "context"));
        ++probe->failed;
    } else if (!strcmp(type, "turn_recovery")) ++probe->recovered;
    else if (!strcmp(type, "turn_interrupted")) ++probe->interrupted;
    return 0;
}

static void
start_fixture_response(struct app_state *app, const char *turn, const char *response,
    unsigned int cycle)
{
    char error[512] = "";
    const char *hash = "0000000000000000000000000000000000000000000000000000000000000000";
    assert(!snag_session_commit(&app->session, "response_started",
        json_pack("{s:i,s:n,s:s,s:n,s:s,s:s,s:s,s:i,s:s,s:n,s:i,s:s,s:i,s:s,s:i,s:i,s:s,"
                  "s:s,s:s,s:s,s:s,s:n,s:s,s:b,s:[],s:s}",
            "irc_seq", 0, "baseline_sha256", "capability_version", SNAJPAGENT_CAPABILITY_VERSION,
            "compact_id", "count_method", "exact", "capacity_source", "unknown",
            "count_request_sha256", hash, "cycle", (int)cycle, "effort", "default",
            "hard_input_tokens",
            "input_tokens_bound", 1000, "model", "fixture", "model_input_bytes", 4000,
            "model_input_sha256", hash, "request_input_bytes", 3000, "request_input_count", 1,
            "request_input_sha256", hash, "profile_id", SNAJPAGENT_PROFILE_ID, "provider",
            "default", "provider_source_sha256", hash, "request_sha256", hash,
            "requested_output_tokens", "response_id", response, "source_bound", 0,
            "steering_ids", "turn_id", turn), NULL, error, sizeof(error)));
}

static void
start_process_response(struct app_state *app, const char *turn, const char *response,
    unsigned int cycle, const struct snag_response_graph *graph)
{
    char error[512] = "";
    start_fixture_response(app, turn, response, cycle);
    assert(!snag_session_commit(&app->session, "response_completed",
        json_pack("{s:s,s:s,s:i,s:s,s:s,s:O,s:{s:i,s:i,s:i,s:i}}", "turn_id", turn,
            "response_id", response, "cycle", (int)cycle, "status", "completed",
            "provider_response_id",
            "fixture", "items", graph->items, "usage", "input_tokens", 17, "output_tokens", 7,
            "reasoning_tokens", 3, "total_tokens", 24), NULL, error, sizeof(error)));
}

#if SNAJPAGENT_VM
struct tail_frame_probe {
    struct app_state *app;
    unsigned int deltas;
    uint64_t cut_in_pump;
    bool skills, skills_handled;
};

static int
tail_frame_emit(void *opaque, size_t index, enum snag_item_kind kind,
    enum snag_item_phase phase, const char *item, const char *text, size_t length)
{
    struct tail_frame_probe *probe = opaque;
    struct app_state *app = probe->app;
    assert(text);
    if (++probe->deltas == 3u) {
        uint64_t before = app->session.next_seq;
        app->public_flush_ms = 0u;
        assert(!snag_app_active_input_pump(app, 0u));
        assert(app->session.next_seq == before + 1u);
        assert(app->partial[0].committed == strlen("answer transport-secret then "));
        if (probe->skills) {
            bool handled = false, prompt_ready = false;
            assert(!snag_app_input_command(app, "/skills", true, &handled, &prompt_ready));
            assert(handled && !prompt_ready);
            probe->skills_handled = true;
        }
        probe->cut_in_pump = app->ui.view_state_seq;
    }
    /* Hold the second and third deltas for this explicit cadence cut. */
    app->public_flushing = probe->deltas != 1u;
    int rc = snag_app_stream_public(app, index, kind, phase, item, text, length);
    app->public_flushing = false;
    return rc;
}

static void
tail_frame(struct app_state *app, struct snag_responses_stream *stream, const char *data,
    bool clear)
{
    struct snag_sse_record record = {.kind = SNAG_SSE_EVENT,
        .data = (const unsigned char *)data, .data_len = strlen(data)};
    snag_app_preview_observe(app, SNAG_PROVIDER_PREVIEW_FRAME_BEGIN, stream, NULL);
    if (clear) snag_app_preview_clear(app);
    assert(!snag_responses_sse_record(stream, &record));
    snag_app_preview_observe(app, SNAG_PROVIDER_PREVIEW_FRAME_END, stream, NULL);
}

static bool
test_direct_tail_frame(bool disqualified, bool clear, bool skills)
{
    static const char turn[] = "11111111111111111111111111111111";
    static const char response[] = "22222222222222222222222222222222";
    char path[4096], error[512] = "";
    const char *tmp = getenv("TMPDIR");
    assert(snprintf(path, sizeof(path), "%s/snajpagent-tail-frame-XXXXXX",
        tmp ? tmp : "/tmp") > 0 && mkdtemp(path));
    struct snag_config config;
    snag_config_init(&config);
    struct snag_cli cli = {0};
    struct app_state app = {.config = &config, .cli = &cli, .execute = true};
    snag_store_init(&app.store);
    snag_session_init(&app.session);
    assert(!snag_store_open(&app.store, path, error, sizeof(error)));
    assert(!snag_session_create(&app.store, &app.session, path, "default", "fixture", "default",
        error, sizeof(error)));
    assert(!snag_ui_init(&app.ui));
    assert(!snag_session_commit(&app.session, "turn_started",
        json_pack("{s:s,s:i,s:s,s:n,s:n,s:s,s:s,s:b,s:[],s:{s:s,s:s,s:s,s:i,s:b}}", "turn_id",
            turn, "turn_number", 1, "input_kind", "direct", "queue_id", "queue_seq", "cwd",
            path, "text", "fixture prompt", "read_only", 0, "instructions", "config",
            "provider", "default", "model", "fixture", "effort", "default",
            "max_parallel_commands", 4, "parallel_tool_calls", 1), NULL, error, sizeof(error)));
    start_fixture_response(&app, turn, response, 1u);
    app.ui.direct_tail_access = true;
    tail_ui = &app.ui;
    tail_publications = 0u;
    app.initial_input.sequence = app.session.next_seq - 2u;
    memcpy(app.initial_input.session, app.session.id, sizeof(app.session.id));
    memcpy(app.initial_input.turn, turn, sizeof(app.initial_input.turn));
    begin_direct_tail(&app, NULL, app.initial_input.sequence, NULL);
    memcpy(app.direct_tail.turn, turn, sizeof(turn));
    memcpy(app.direct_tail.response, response, sizeof(response));
    app.direct_tail.phase = "active";
    app.direct_tail.user = json_pack("{s:s,s:s,s:s}", "id", "fixture-prompt", "role", "user",
        "text", "fixture prompt");
    arm_assistant_preview(&app, turn, response, false);
    assert(app.assistant_preview.input_seq);

    struct tail_frame_probe probe = {.app = &app, .skills = skills};
    const char *literal = "transport-secret";
    struct snag_secret_set secrets = {.wire = {.values = &literal, .count = 1u}};
    struct snag_responses_stream stream;
    snag_responses_stream_init(&stream, tail_frame_emit, &probe);
    stream.preview_stage = SNAG_PREVIEW_AWAIT_CREATED;
    snag_app_preview_observe(&app, SNAG_PROVIDER_PREVIEW_BIND, &stream, &secrets);
    tail_frame(&app, &stream, "{\"type\":\"response.created\","
        "\"response\":{\"id\":\"r\",\"status\":\"in_progress\",\"output\":[]}}", false);
    tail_frame(&app, &stream, "{\"type\":\"response.output_item.added\",\"output_index\":0,"
        "\"item\":{\"id\":\"m\",\"type\":\"message\",\"role\":\"assistant\","
        "\"status\":\"in_progress\",\"content\":[]}}", false);
    tail_frame(&app, &stream, "{\"type\":\"response.content_part.added\",\"item_id\":\"m\","
        "\"output_index\":0,\"content_index\":0,\"part\":{\"type\":\"output_text\",\"text\":\"\"}}",
        false);
    const char delta[] = "\"type\":\"response.output_text.delta\",\"item_id\":\"m\","
        "\"output_index\":0,\"content_index\":0";
    const char *const fragment[] = {"answer transport-", "secret then ", "third"};
    for (size_t i = 0u; i < 2u; ++i) {
        char data[256];
        assert(snprintf(data, sizeof(data), "{%s,\"delta\":\"%s\"}", delta, fragment[i]) > 0);
        tail_frame(&app, &stream, data, false);
        assert(!snag_app_publish_view_state(&app));
    }
    assert(!strcmp(snag_json_string(json_object_get(published_tail, "preview"), "text"),
        "answer "));
    assert(app.partial[0].committed == strlen(fragment[0]));
    uint64_t earlier = app.ui.view_state_seq;
    unsigned int publications = tail_publications;
    char data[256];
    assert(snprintf(data, sizeof(data), "{%s,\"delta\":\"%s\"%s}", delta, fragment[2],
        disqualified ? ",\"unknown\":\"canary\"" : "") > 0);
    tail_frame(&app, &stream, data, clear);
    assert(app.session.next_seq == earlier + 1u);
    assert(app.partial[0].committed == strlen("answer transport-secret then "));
    const json_t *preview = json_object_get(published_tail, "preview");
    const char *text = snag_json_string(preview, "text");
    bool matched = probe.cut_in_pump == earlier && app.ui.view_state_seq == earlier + 1u &&
        tail_publications == publications + 1u &&
        (!skills || probe.skills_handled) &&
        ((disqualified || clear) ? json_is_null(preview) :
         text && !strcmp(text, "answer <redacted:secret> then ")) &&
        json_equal(json_object_get(published_tail, "user"), app.direct_tail.user);
    if (matched && skills) {
        uint64_t settled = app.session.next_seq;
        json_t *frozen = json_incref(published_tail);
        publications = tail_publications;
        bool handled = false, prompt_ready = false;
        assert(!snag_app_input_command(&app, "/skills", true, &handled, &prompt_ready));
        matched = handled && !prompt_ready && app.session.next_seq == settled &&
            tail_publications == publications + 1u && json_equal(published_tail, frozen);

        struct snag_provider_config *provider = &config.providers[0];
        assert(snag_strcpy(provider->name, sizeof(provider->name), "default"));
        provider->models = calloc(1u, sizeof(*provider->models));
        assert(provider->models);
        provider->model_count = 1u;
        assert(snag_strcpy(provider->models[0].name, sizeof(provider->models[0].name), "fixture"));
        assert(snag_strcpy(
            provider->models[0].upstream, sizeof(provider->models[0].upstream), "fixture"));
        app.settings_catalog_current = true;
        uint64_t settings = app.ui.settings_generation;
        publications = tail_publications;
        handled = prompt_ready = false;
        assert(!snag_app_input_command(&app, "/model list", true, &handled, &prompt_ready));
        matched = matched && handled && !prompt_ready && app.session.next_seq == settled &&
            app.ui.settings_generation == settings + 1u &&
            tail_publications == publications + 1u && json_equal(published_tail, frozen);
        json_decref(frozen);
    }
    if (!matched) fprintf(stderr, "direct tail in-frame cut: %s\n",
        clear ? "early clear" : disqualified ? "disqualified" : "clean");

    snag_app_preview_observe(&app, SNAG_PROVIDER_PREVIEW_UNBIND, &stream, NULL);
    snag_responses_stream_free(&stream);
    snag_app_clear_partial_public(&app);
    free(app.partial);
    clear_direct_tail(&app);
    json_decref(published_tail);
    published_tail = NULL;
    tail_ui = NULL;
    snag_ui_free(&app.ui);
    snag_session_close(&app.session);
    snag_store_close(&app.store);
    snag_config_free(&config);
    return matched;
}

static bool
test_generation_fault_closes_tail_before_lease_release(void)
{
    (void)probe_direct_tail_close;
    char path[4096], error[512] = "";
    const char *tmp = getenv("TMPDIR");
    assert(snprintf(path, sizeof(path), "%s/snajpagent-tail-lease-XXXXXX",
        tmp ? tmp : "/tmp") > 0 && mkdtemp(path));
    struct snag_config config;
    snag_config_init(&config);
    struct snag_cli cli = {0};
    struct app_state app = {.config = &config, .cli = &cli, .execute = true};
    snag_store_init(&app.store);
    snag_session_init(&app.session);
    assert(!snag_store_open(&app.store, path, error, sizeof(error)));
    assert(!legacy_fixture_create(&app.store, &app.session, path, "default", "fixture",
        "default", error, sizeof(error)));
    assert(!snag_ui_init(&app.ui));
    app.ui.direct_tail_access = true;
    begin_direct_tail(&app, NULL, app.session.next_seq - 1u, NULL);

    int writer = app.session.log_fd;
    int read_only = openat(app.session.dir_fd, "events.jsonl", O_RDONLY | O_NOFOLLOW);
    assert(read_only >= 0);
    app.session.log_fd = read_only;
    uint64_t failures = app.session.write_failures;
    struct snag_app_admission admission = {0};
    lease_probe_active = true;
    lease_probe_held = lease_probe_closed = lease_probe_closed_at_release = false;
    lease_probe_revoke_held = false;
    lease_probe_releases = 0u;
    int rc = commit_event_with_request(&app, "session_named",
        json_pack("{s:s}", "name", "append fault"), NULL, 7u, &admission,
        error, sizeof(error));
    lease_probe_active = false;
    assert(rc < 0 && app.session.write_failures == failures + 1u);
    bool matched = lease_probe_releases == 1u && lease_probe_closed_at_release &&
        !lease_probe_held && !lease_probe_revoke_held && !app.ui.direct_tail_access;
    if (!matched) (void)fprintf(stderr, "direct tail append fault escaped its lease\n");

    app.session.log_fd = writer;
    assert(close(read_only) == 0);
    snag_ui_free(&app.ui);
    snag_session_close(&app.session);
    snag_store_close(&app.store);
    snag_config_free(&config);
    return matched;
}

static bool
test_active_exit_revokes_direct_tail(void)
{
    struct snag_config config;
    snag_config_init(&config);
    struct snag_cli cli = {0};
    struct app_state app = {.config = &config, .cli = &cli};
    snag_session_init(&app.session);
    assert(!snag_ui_init(&app.ui));
    app.ui.direct_tail_access = true;
    app.direct_tail.input_seq = 1u;
    app.ui.input_terminal_command = true;
    submit_probe_active = true;
    submit_probe_calls = 0u;
    submit_probe_tail_access = true;
    bool handled = false, prompt_ready = false;
    assert(!snag_app_input_command(&app, "/exit", true, &handled, &prompt_ready));
    submit_probe_active = false;
    assert(handled && !prompt_ready && app.input_closed);
    bool matched = submit_probe_calls == 1u && !submit_probe_tail_access &&
        !app.ui.direct_tail_access && !app.direct_tail.input_seq;
    if (!matched) (void)fprintf(stderr, "active /exit reached UI before revoking direct tail\n");

    app.input_closed = false;
    app.interrupt_requested = SNAG_INTERRUPT_NONE;
    app.ui.direct_tail_access = true;
    app.direct_tail.input_seq = 2u;
    submit_probe_active = true;
    submit_probe_calls = 0u;
    handled = prompt_ready = false;
    assert(!snag_app_input_command(&app, "/exit now", true, &handled, &prompt_ready));
    submit_probe_active = false;
    matched = matched && submit_probe_calls == 1u && submit_probe_tail_access &&
        app.ui.direct_tail_access && app.direct_tail.input_seq == 2u && !app.input_closed;

    app.ui.command_error = false;
    submit_probe_active = true;
    submit_probe_calls = 0u;
    handled = prompt_ready = false;
    assert(!snag_app_input_command(&app, "/next; /exit", true, &handled, &prompt_ready));
    submit_probe_active = false;
    matched = matched && submit_probe_calls == 1u && submit_probe_tail_access && handled &&
        !prompt_ready && app.ui.command_error && !app.input_closed && app.ui.direct_tail_access &&
        app.direct_tail.input_seq == 2u;

    app.ui.command_error = false;
    submit_probe_active = true;
    submit_probe_calls = 0u;
    handled = prompt_ready = false;
    assert(!snag_app_input_command(
        &app, "/retry auto; /banner \"unterminated", true, &handled, &prompt_ready));
    submit_probe_active = false;
    matched = matched && submit_probe_calls == 1u && submit_probe_tail_access && handled &&
        !prompt_ready && app.ui.command_error && !app.input_closed && app.ui.direct_tail_access &&
        app.direct_tail.input_seq == 2u;

    app.ui.command_error = false;
    submit_probe_active = true;
    submit_probe_calls = 0u;
    handled = prompt_ready = false;
    assert(!snag_app_input_command(&app, "/exit", false, &handled, &prompt_ready));
    submit_probe_active = false;
    matched = matched && submit_probe_calls == 1u && submit_probe_tail_access &&
        app.ui.direct_tail_access && app.direct_tail.input_seq == 2u && !app.input_closed;

    submit_probe_active = true;
    submit_probe_calls = 0u;
    handled = prompt_ready = false;
    assert(!snag_app_input_command(
        &app, "/retry auto; /exit", true, &handled, &prompt_ready));
    submit_probe_active = false;
    matched = matched && submit_probe_calls == 1u && submit_probe_tail_access && handled &&
        !prompt_ready && app.input_closed && !app.ui.direct_tail_access;

    app.input_closed = false;
    app.interrupt_requested = SNAG_INTERRUPT_NONE;
    app.ui.command_error = false;
    app.ui.direct_tail_access = true;
    app.direct_tail.input_seq = 3u;
    submit_probe_active = true;
    submit_probe_calls = 0u;
    handled = prompt_ready = false;
    assert(!snag_app_input_command(&app, "/exit; /retry auto", true, &handled, &prompt_ready));
    submit_probe_active = false;
    matched = matched && submit_probe_calls == 1u && submit_probe_tail_access && handled &&
        !prompt_ready && app.input_closed && !app.ui.direct_tail_access;
    snag_ui_free(&app.ui);
    snag_session_close(&app.session);
    snag_config_free(&config);
    return matched;
}

static bool
test_direct_tail_dirty_revoke_preserves_refresh(void)
{
    struct snag_config config;
    snag_config_init(&config);
    struct snag_cli cli = {0};
    struct app_state app = {.config = &config, .cli = &cli};
    snag_session_init(&app.session);
    assert(!snag_ui_init(&app.ui));
    app.session.next_seq = 7u;
    app.ui.view_state_seq = app.session.next_seq;
    app.ui.view_listening = true;
    app.ui.direct_tail_access = true;
    app.direct_tail_view_dirty = true;
    app.direct_tail.input_seq = 3u;

    revoke_direct_tail(&app);
    bool matched = !app.ui.direct_tail_access && !app.direct_tail_view_dirty &&
        !app.direct_tail.input_seq && app.ui.view_state_seq == UINT64_MAX;
    assert(!snag_app_publish_view_state(&app));
    matched = matched && !app.ui.direct_tail_access &&
        app.ui.view_state_seq == app.session.next_seq;

    snag_ui_free(&app.ui);
    snag_session_close(&app.session);
    snag_config_free(&config);
    return matched;
}
#endif /* SNAJPAGENT_VM */

static void
test_process_poll_and_projection_shutdown(bool close_input)
{
    char path[4096], error[512] = "";
    const char *tmp = getenv("TMPDIR");
    assert(snprintf(path, sizeof(path), "%s/snajpagent-batch-poll-XXXXXX", tmp ? tmp : "/tmp") > 0);
    assert(mkdtemp(path));
    long size = sysconf(_SC_PAGESIZE);
    assert(size > 0);
    size_t page_size = (size_t)size;
    size_t mapping_size = (sizeof(struct snag_config) + page_size - 1u) / page_size * page_size;
    struct snag_config *config = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(config != MAP_FAILED);
    snag_config_init(config);
    config->read_agents_md = false;
    config->retry_auto = false;
    assert(snag_strcpy(config->providers[0].name, sizeof(config->providers[0].name), "default"));
    snag_secret_source_free(&config->providers[0].api_key);
    assert(!snag_secret_source_parse(&config->providers[0].api_key, "\"fixture-only\"", NULL,
        error, sizeof(error)));
    size_t offset = (offsetof(struct snag_config, source_path) + page_size - 1u) /
        page_size * page_size;
    assert(offset < offsetof(struct snag_config, source_path) + sizeof(config->source_path));
    void *config_page = (unsigned char *)config + offset;
    struct snag_cli cli = {0};
    struct app_state app = {.config = config, .cli = &cli, .execute = true};
    snag_store_init(&app.store);
    snag_session_init(&app.session);
    assert(!snag_store_open(&app.store, path, error, sizeof(error)));
    assert(!snag_session_create(&app.store, &app.session, path, "default", "fixture", "default",
        error, sizeof(error)));
    assert(!snag_ui_init(&app.ui));
    snag_tools_journal(snag_app_tool_output, snag_app_tool_read, &app);
    const char *turn = "11111111111111111111111111111111";
    const char *response = "22222222222222222222222222222222";
    assert(!snag_session_commit(&app.session, "turn_started",
        json_pack("{s:s,s:i,s:s,s:n,s:n,s:s,s:s,s:b,s:[],s:{s:s,s:s,s:s,s:i,s:b}}", "turn_id",
            turn, "turn_number", 1, "input_kind", "direct", "queue_id", "queue_seq", "cwd",
            path, "text", "Run a command and collect its output.", "read_only", 0,
            "instructions", "config", "provider", "default", "model", "fixture", "effort",
            "default", "max_parallel_commands", 4, "parallel_tool_calls", 1),
        NULL, error, sizeof(error)));
    struct snag_response_graph graph = {0};
    assert(!snag_response_graph_add_call(&graph, "run", "run", "exec_command",
        json_pack("{s:s,s:i}", "command", "sleep 0.05; printf poll-ok", "yield_ms", 1000)));
    start_process_response(&app, turn, response, 1u, &graph);
    app.session.default_yield_ms = 1000u;
    app.session.max_wait_ms = 1000u;
    struct call_slot call = {.call = snag_response_graph_item(&graph, 0), .process = true};
    /* This unused page belongs to the large config object. Batch execution must
     * consume the narrow session snapshot without reading or copying that page. */
    assert(!mprotect(config_page, page_size, PROT_NONE));
    int rc = run_call_batch(&app, turn, NULL, &call, 1u, error, sizeof(error));
    assert(!mprotect(config_page, page_size, PROT_READ | PROT_WRITE));
    if (rc) (void)fprintf(stderr, "batch: %s\n", error);
    assert(rc == 0 && call.finished && !snag_tools_busy());
    assert(app.session.pending_call_count == 0u && app.session.process_count == 0u);
    struct finish_probe probe = {.call_id = call.call.call_id};
    assert(!snag_session_each_event(&app.session, finished_result, &probe, error, sizeof(error)) &&
           probe.seen);
    snag_response_graph_free(&graph);
    assert(!snag_response_graph_add_call(&graph, "live", "live", "exec_command",
        json_pack("{s:s,s:i}", "command", "sleep 30", "yield_ms", 0)));
    start_process_response(&app, turn, "33333333333333333333333333333333", 2u, &graph);
    call = (struct call_slot){.call = snag_response_graph_item(&graph, 0), .process = true};
    assert(!run_call_batch(&app, turn, NULL, &call, 1u, error, sizeof(error)));
    assert(call.started && app.session.process_count == 1u && snag_tools_busy());
    projection_closes_input = close_input;
    projection_calls = 0u;
    int turn_rc = run_tracked_turn(&app, app.session.active_prompt, NULL, false, false, NULL,
        false);
    assert(projection_calls == 1u);
    assert(turn_rc == (close_input ? 0 : 4));
    struct shutdown_probe shutdown = {0};
    assert(!snag_session_each_event(&app.session, shutdown_result, &shutdown, error,
        sizeof(error)));
    assert(shutdown.failed == (close_input ? 0u : 1u));
    assert(shutdown.recovered == (close_input ? 1u : 0u));
    assert(!shutdown.interrupted && !snag_tools_busy() && !app.session.process_count);
    snag_response_graph_free(&graph);
    snag_tools_shutdown();
    snag_tools_journal(NULL, NULL, NULL);
    snag_ui_free(&app.ui);
    snag_session_close(&app.session);
    snag_store_close(&app.store);
    snag_config_free(config);
    assert(!munmap(config, mapping_size));
}
#endif /* !_WIN32 */

int
main(void)
{
#ifndef _WIN32
    test_process_poll_and_projection_shutdown(false);
    test_process_poll_and_projection_shutdown(true);
#if SNAJPAGENT_VM
    test_direct_protection_sources();
    test_structured_direct_proof_walk();
    test_pending_direct_tail();
    bool clean = test_direct_tail_frame(false, false, true);
    bool disqualified = test_direct_tail_frame(true, false, false);
    bool cleared = test_direct_tail_frame(false, true, false);
    bool lease = test_generation_fault_closes_tail_before_lease_release();
    bool active_exit = test_active_exit_revokes_direct_tail();
    bool dirty_revoke = test_direct_tail_dirty_revoke_preserves_refresh();
    assert(clean && disqualified && cleared && lease && active_exit && dirty_revoke);
#endif
    puts("test_batch_poll: ok");
#else
    puts("test_batch_poll: page-read oracle unavailable; skipped");
#endif
    return 0;
}
