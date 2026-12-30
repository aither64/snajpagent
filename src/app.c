/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"
#include "host_tool.h"
#include "commands.h"
#include "store_internal.h"
#include "http.h"
#include "media.h"
#include "fs.h"
#include "base.h"
#include "config.h"
#include "context.h"
#include "credential.h"
#include "json.h"
#include "managed_cold.h"
#include "provider.h"
#include "provider_retry.h"
#include "render.h"
#include "rules.h"
#include "secret.h"
#include "session_client.h"
#include "snajpagent.h"
#include "store.h"
#include "term_host.h"
#include "turn.h"
#include "tools.h"
#if SNAJPAGENT_VM
#include "history_helper.h"
#include "session_view.h"
#include "store_binary.h"
#include "store_binary_legacy.h"
#include "store_binary_replay.h"
#include "vm_public.h"
#include "vm_report.h"
#endif
#include "wire.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/socket.h>
#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#define F_SEAL_SEAL 0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW 0x0004
#define F_SEAL_WRITE 0x0008
#endif
#endif
#include <time.h>
#include <unistd.h>

#define RESUME_COMMAND_MAX (4u * 1024u * 1024u)
#define MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS 5000u

static const char managed_provider_settings[] =
    "You can't change provider settings in this managed session.";

#if defined(__linux__) && SNAJPAGENT_VM
static int service_managed_irc(void *, bool);
static void retire_managed_irc(struct app_state *);
static int retire_context_recovery_membership(void *);
static bool reopened_context_ready(struct app_state *);
static int managed_fork_direct_start(struct app_state *);
#if defined(__linux__) && SNAJPAGENT_VM
static bool managed_cold_files(const struct snag_session *, snag_file_info files[3]);
#endif
static bool managed_cold_files(const struct snag_session *, snag_file_info [3]);
#endif

#if SNAJPAGENT_VM
struct snag_app_direct {
    pthread_mutex_t lock;
    pthread_t thread;
    struct snag_ui *ui;
    struct snag_view_channel channel;
    char *program, *dotdir, *resume, *name;
    char session[SNAG_ID_HEX_LEN + 1u], error[256];
    bool ready, finished, stop;
    int status;
};

static atomic_bool direct_busy;

static bool managed_subscription_capture(struct app_state *, const struct snag_credential *,
    const struct snag_secret_set *);
static bool protected_literal_unchanged(const struct snag_secret_set *, const char *, uint64_t);
static bool managed_subscription_charge(struct app_state *, uint64_t);
static uint64_t managed_subscription_deadline(const struct app_state *);
static bool managed_subscription_account_valid(struct app_state *,
    const struct snag_provider_config *, char *, size_t);
static bool managed_subscription_auth_current(
    struct app_state *, char[SNAG_AUTH_REVISION_MAX + 1u]);
static bool managed_subscription_sources_current(const struct app_state *, char *);
static bool managed_typed_subscription_current(struct app_state *);
static bool managed_gateway_key_current(const struct snag_provider_config *);
#if SNAJPAGENT_VM
static bool snapshot_ready_room(const struct app_state *);
static bool update_room_delivery_pending(const struct app_state *);
#endif
static bool managed_direct_credential_current(const struct app_state *,
    const struct snag_credential *, char *);
static bool managed_direct_selection_available(struct app_state *, const char *, const char *,
    char *, char *, size_t);
static bool managed_direct_unsent_masks(struct app_state *, const struct snag_credential *);
static int managed_subscription_protection_open(struct app_state *, char *, size_t);

struct app_view_command {
    const char *line;
    json_t *snapshot, *selection;
    int verbosity;
    bool chained;
};
struct app_view_terminal {
    char id[SNAG_ID_HEX_LEN + 1u];
    char *command;
    struct snag_buf report;
    struct snag_pager *pager;
    unsigned int controls;
    bool dispatching, failed;
};
static int view_terminal_finish(struct app_state *);
static void view_terminal_free(struct app_state *);
static int view_control_publish(struct app_state *, unsigned int, bool);
static const char *const view_control_names[] = {"/config (completion)",
    "/model cache (completion)", "/compact (completion)", "/archive (completion)",
    "/delete (completion)", "/retry (completion)", "/configure (completion)"};
#endif /* SNAJPAGENT_VM */

static atomic_int pending_shutdown_signal;
static _Atomic(struct snag_ui *) shutdown_ui;
static void write_resume_command(struct app_state *, const char *, const char *);
static int submit_idle(struct app_state *, const char *, enum snag_render_view, bool, bool *);
static int managed_primary_command(
    struct app_state *, const char *, const char *, bool *, bool *);
static bool managed_fixed_fallback(const struct snag_config *,
    struct snag_model_selection *);
static bool managed_fixed_primary_pair(const struct app_state *,
    const struct snag_provider_config *, const char *, const char *);
static const char *direct_input_refusal(struct app_state *, bool);
#if SNAJPAGENT_VM
static void refresh_protected_direct(struct app_state *);
static int view_goal_field(struct app_state *);
static int view_queue_read(struct app_state *);
static int view_queue_mutate(struct app_state *);
static int update_interrupt_action(struct app_state *, bool active_pump);
#endif
static int refresh_metrics(struct app_state *, bool);

static int
refresh_metrics(struct app_state *app, bool force)
{
    uint64_t now;
    uint64_t interval;
    const char *provider;
    const char *model;
    const char *state;
    struct snag_metrics_sample sample;
    char error[256] = {0};

    if (!app || app->store.root_fd < 0 || !app->session.id[0] || !app->config) return 0;
    now = snag_monotonic_ms();
    bool attached = app->ui.opened && (!app->ui.native || app->ui.direct ||
        snag_ui_session_attachment(&app->ui));
    interval = (uint64_t)app->config->metrics_refresh_seconds * 1000u;
    if (!force && app->metrics_last_write_ms && attached == app->metrics_attached &&
        now - app->metrics_last_write_ms < interval) return 0;
    provider = app->turn_provider ? app->turn_provider->name : app->session.default_provider;
    model = app->turn_model && *app->turn_model
                ? app->turn_model
                : app->session.active_turn_model[0] ? app->session.active_turn_model
                                                     : app->session.default_model;
    state = attached ? "attached" : "detached";
    sample = (struct snag_metrics_sample){
        .session = &app->session,
        .program_usage = &app->program_usage,
        .provider = provider,
        .model = model,
        .active_turn_id = app->session.active_turn ? app->session.active_turn_id : "",
        .state = state,
        .process_started_ms = app->metrics_started_ms,
        .process_pid = (uint64_t)getpid(),
        .observed_ms = now,
        .turn_output_tokens = app->turn_output_tokens,
        .response_started_ms = app->response_started_ms,
        .last_response_ms = app->last_response_ms,
        .last_response_output_tokens = app->last_response_output_tokens,
        .turn_active = app->session.active_turn,
        .response_open = app->session.response_open};
    if (snag_metrics_write(app->store.root_fd, &sample, error, sizeof(error)) < 0) return 0;
    app->metrics_last_write_ms = now;
    app->metrics_attached = attached;
    return 0;
}

static void
mark_shutdown_signal(int signal_number)
{
    int expected = 0;
    int saved = errno;
    (void)atomic_compare_exchange_strong(&pending_shutdown_signal, &expected, signal_number);
    snag_ui_signal(atomic_load(&shutdown_ui));
    errno = saved;
}

#if SNAJPAGENT_VM
static void
clear_direct_tail(struct app_state *app)
{
    json_decref(app->direct_tail.user);
    memset(&app->direct_tail, 0, sizeof(app->direct_tail));
}

static void
revoke_direct_tail(struct app_state *app)
{
    int saved = errno;
    if (app->direct_tail_view_dirty) app->ui.view_state_seq = UINT64_MAX;
    snag_ui_direct_tail_revoke(&app->ui);
    app->direct_tail_frame_open = false;
    app->direct_tail_publish_pending = false;
    app->direct_tail_view_dirty = false;
    clear_direct_tail(app);
    snag_app_preview_clear(app);
    errno = saved;
}
#endif

bool
snag_app_shutdown(struct app_state *app)
{
    int signal_number = atomic_load(&pending_shutdown_signal);

    if (!signal_number) return false;
    snag_app_irc_private_fence(app);
    if (!app->shutdown_signal) app->shutdown_signal = (int)signal_number;
#if SNAJPAGENT_VM
    revoke_direct_tail(app);
#endif
    app->input_closed = true;
    return true;
}

static int
app_error(struct app_state *app, const char *message)
{
    return snag_app_failure_notice(app, message, false);
}
static int list_row(void *opaque, const char *text, size_t len);
static unsigned int list_columns(const struct app_state *app);
static int
app_warning(struct app_state *app, const char *message)
{
    return snag_ui_text(&app->ui, SNAG_UI_WARNING, message);
}
static void
history_warning(struct app_state *app)
{
    if (snag_ui_history_warning(&app->ui))
        (void)app_warning(app, "prompt history is unavailable or contained damaged records");
}
static void
remember_input(struct app_state *app, const char *text)
{
    if (snag_irc_private_input(text, app->ui.input_view == SNAG_RENDER_CHAT ?
            &app->ui.input_conversation : NULL, app->irc_supervised))
        return;
    (void)snag_ui_history_add(&app->ui, text);
    history_warning(app);
}
static int
persist_session(struct app_state *app, char *error, size_t error_size)
{
    if (snag_app_save_resume_options(app, error, error_size) < 0) return -1;
    int rc = snag_session_persist(&app->store, &app->session, error, error_size);
    if (rc == 0 && app->ui.opened) {
        (void)snag_history_bind(&app->ui.history, app->session.dir_path);
        history_warning(app);
    }
    if (rc == 0) (void)refresh_metrics(app, false);
    return rc;
}
#define app_textf snag_app_textf
int
snag_app_textf(struct app_state *app, enum snag_ui_operation operation, const char *fmt, ...)
{
    va_list ap;
    int rc;

    if (operation == SNAG_UI_RUNTIME && !snag_ui_enabled(&app->ui, SNAG_PRESENT_DEBUG)) return 0;
    struct snag_buf text = {.max = 4u * 1024u * 1024u};
    va_start(ap, fmt);
    rc = snag_buf_vprintf(&text, fmt, ap);
    va_end(ap);
    if (rc == 0) rc = snag_ui_text(&app->ui, operation, (const char *)text.data);
    snag_buf_free(&text);
    return rc;
}

int
snag_app_report(struct app_state *app, enum snag_ui_operation operation, const char *text)
{
    if (!app->command_report) return snag_ui_text(&app->ui, operation, text);
    size_t len = strlen(text);
    if (snag_term_append_safe(app->command_report, text, len) < 0) return -1;
    if ((!len || text[len - 1u] != '\n') && snag_buf_putc(app->command_report, '\n') < 0) return -1;
    return snag_ui_send(&app->ui,
        (struct snag_ui_command){.kind = operation, .text = text, .len = len, .retain_only = true});
}

static int
app_reportf(struct app_state *app, const char *format, ...)
{
    struct snag_buf text = {.max = SIZE_MAX};
    va_list args;

    va_start(args, format);
    int rc = snag_buf_vprintf(&text, format, args);
    va_end(args);
    if (!rc) rc = snag_app_report(app, SNAG_UI_HOST, (const char *)text.data);
    snag_buf_free(&text);
    return rc;
}
#if SNAJPAGENT_VM
static struct snag_journal_cursor
direct_tail_bound(const struct snag_session *session)
{
    struct snag_journal_cursor bound = {
        .offset = session->log_end, .next_seq = session->next_seq,
    };
    memcpy(bound.prev_sha256, session->prev_sha256, sizeof(bound.prev_sha256));
    return bound;
}

static bool
direct_tail_current(const struct snag_app_direct_tail *tail, const struct snag_session *session)
{
    return tail->bound.next_seq == session->next_seq && tail->bound.offset == session->log_end &&
        !strcmp(tail->bound.prev_sha256, session->prev_sha256);
}

static json_t *
direct_tail_snapshot(const struct app_state *app, bool *failed)
{
    const struct snag_app_direct_tail *tail = &app->direct_tail;
    const struct snag_session *session = &app->session;
    *failed = false;
    if (!tail->input_seq || !direct_tail_current(tail, session) ||
        (app->peer_direct_tail && !tail->user) ||
        (session->response_open && !tail->response[0]))
        return NULL;
    const struct snag_journal_cursor *previous = &tail->preceding;
    json_t *cut = previous->next_seq
        ? json_pack("{s:I,s:I,s:s}", "seq", (json_int_t)(previous->next_seq - 1u),
              "end", (json_int_t)previous->offset, "sha256", previous->prev_sha256)
        : json_null();
    if (!cut) {
        *failed = true;
        return NULL;
    }
    const struct snag_vm_preview *projection = &app->assistant_preview.projection;
    json_t *preview = json_null();
    if (!app->peer_direct_tail && tail->user && session->response_open &&
        !session->cancel_requested &&
        app->assistant_preview.input_seq == tail->input_seq && projection->text.len) {
        preview = json_pack("{s:s,s:s%,s:b}", "id", app->assistant_preview.id, "text",
            (const char *)projection->text.data, projection->text.len, "clipped",
            projection->clipped);
        if (!preview) {
            json_decref(cut);
            *failed = true;
            return NULL;
        }
    }
    json_t *snapshot = json_pack("{s:o,s:I,s:s,s:s?,s:s?,s:i,s:O,s:s,s:o,s:o}",
        "preceding", cut, "input_seq", (json_int_t)tail->input_seq, "origin",
        tail->request[0] ? "submit" : "terminal", "turn_id", tail->turn[0] ? tail->turn : NULL,
        "response_id", tail->response[0] ? tail->response : NULL, "policy", 1,
        "user", tail->user ? tail->user : json_null(), "phase", tail->phase,
        "end_seq", tail->end_seq ? json_integer((json_int_t)tail->end_seq) : json_null(),
        "preview", preview);
    if (!snapshot) {
        *failed = true;
        return NULL;
    }
    if (snapshot && tail->request[0] &&
        json_object_set_new(snapshot, "request", json_string(tail->request)) < 0) {
        json_decref(snapshot);
        *failed = true;
        return NULL;
    }
    return snapshot;
}
#endif

int
snag_app_publish_view_state(struct app_state *app)
{
#if defined(__linux__) && SNAJPAGENT_VM
    if (snag_app_owner_activation_held(app) &&
        app->update_resume_head.next_seq != app->session.next_seq) return 0;
#endif
#if SNAJPAGENT_VM
    refresh_protected_direct(app);
    if (app->ui.direct_tail_access) {
        bool refresh = app->direct_tail_view_dirty;
        if ((app->peer_direct_tail && !app->protected_turn.enabled) ||
            app->input_closed || snag_ui_leaving(&app->ui) ||
            atomic_load(&pending_shutdown_signal) || app->session.append_rollback_pending ||
            (app->direct_tail.input_seq &&
                !direct_tail_current(&app->direct_tail, &app->session))) {
            if (refresh) app->ui.view_state_seq = UINT64_MAX;
            revoke_direct_tail(app);
            int rc = snag_ui_view_state(&app->ui, &app->session);
            if (!rc) app->direct_tail_view_dirty = false;
            return rc;
        } else if (app->ui.view_state_seq != app->session.next_seq || refresh) {
            if (app->direct_tail_frame_open) {
                app->direct_tail_publish_pending = true;
                return 0;
            }
            int saved = errno;
            bool failed;
            json_t *snapshot = direct_tail_snapshot(app, &failed);
            errno = saved;
            if (failed) {
                if (refresh) app->ui.view_state_seq = UINT64_MAX;
                revoke_direct_tail(app);
                int rc = snag_ui_view_state(&app->ui, &app->session);
                if (!rc) app->direct_tail_view_dirty = false;
                return rc;
            }
            if (refresh) app->ui.view_state_seq = UINT64_MAX;
            int rc = snag_ui_view_state_tail(&app->ui, &app->session, snapshot);
            json_decref(snapshot);
            if (rc < 0) revoke_direct_tail(app);
            else app->direct_tail_view_dirty = false;
            return rc;
        }
        return 0;
    }
#endif
    return snag_ui_view_state(&app->ui, &app->session);
}

static int
settings_adopted(struct app_state *app)
{
#if SNAJPAGENT_VM
    if (app->ui.direct_tail_access) app->direct_tail_view_dirty = true;
#endif
    int rc = snag_ui_settings_adopted(&app->ui, &app->session);
#if SNAJPAGENT_VM
    if (rc < 0 || !app->ui.direct_tail_access) return rc;
    return snag_app_publish_view_state(app);
#else
    return rc;
#endif
}

#if SNAJPAGENT_VM
void
snag_app_direct_tail_frame_done(struct app_state *app)
{
    if (!app->direct_tail_publish_pending) return;
    app->direct_tail_publish_pending = false;
    if (snag_app_publish_view_state(app) < 0) revoke_direct_tail(app);
}
#endif

static int
service_attachment(struct app_state *app, bool external)
{
#if SNAJPAGENT_VM
    struct app_view_terminal *terminal = app->transfer && !app->transfer_waiting
        ? app->view_terminal : NULL;
    struct snag_buf *report = app->ui.command_report;
    bool passthrough = app->ui.command_report_passthrough;
    bool failed = app->ui.command_error;
    if (terminal) {
        app->ui.command_report = &terminal->report;
        app->ui.command_report_passthrough = true;
        app->ui.command_error = false;
    }
#endif
    int transfer_rc = snag_app_transfer_service(app);
#if SNAJPAGENT_VM
    if (terminal) {
        terminal->failed |= app->ui.command_error;
        app->ui.command_report = report;
        app->ui.command_report_passthrough = passthrough;
        app->ui.command_error = failed;
        if (!transfer_rc) transfer_rc = view_terminal_finish(app);
    }
#endif
    if (transfer_rc < 0) return -1;
    snag_mcp_poll(app->mcp);
    if (snag_app_publish_view_state(app) < 0) return -1;
    if (snag_app_voice_attachment_service(app) < 0) return -1;
    uint64_t generation = snag_ui_session_pending(&app->ui);
    if (generation) {
        int prepared = snag_app_voice_attachment_prepare(app, generation);
        if (prepared <= 0) return prepared;
        if (snag_ui_session_rebind(&app->ui, generation) < 0) return errno == ESTALE ? 0 : -1;
        if (!app->ui.native_continuing) {
            app->attachment_history_pending = true;
            app->remote_verified = app->remote_available = false;
            app->remote_nonce[0] = '\0';
            app->remote_probe_at = app->remote_reply_at = 0u;
            app->remote_attachment = 0u;
        }
    }
    int rc = 0;
    if (!external && app->attachment_history_pending) {
        app->attachment_history_pending = false;
#if SNAJPAGENT_VM
        if (app->protected_turn.annotated) {
            rc = snag_ui_text(&app->ui, SNAG_UI_HOST, "Use protected History for this session.");
        } else
#endif
        {
            rc = snag_ui_attachment_history(&app->ui, &app->session,
                app->config->resume_history_turns);
        }
        if (!rc && app->stream_item_active)
            rc = snag_ui_public_continue(&app->ui, app->execute ? STDERR_FILENO : STDOUT_FILENO);
    }
    if (generation && snag_ui_session_ready(&app->ui, generation) < 0 && errno != ESTALE) return -1;
    (void)refresh_metrics(app, false);
    return rc;
}

static void
usage_number(char out[32], bool known, uint64_t value)
{
    if (known)
        (void)snprintf(out, 32u, "%llu", (unsigned long long)value);
    else
        (void)snprintf(out, 32u, "?");
}
static const char *
graph_outcome_name(enum snag_graph_outcome outcome)
{
    switch (outcome) {
    case SNAG_GRAPH_CALLS:
        return "calls";
    case SNAG_GRAPH_FINAL:
        return "final";
    case SNAG_GRAPH_REFUSAL:
        return "refusal";
    case SNAG_GRAPH_NONPRODUCTIVE:
        return "nonproductive";
    case SNAG_GRAPH_CONFLICT:
        return "conflict";
    }
    return "unknown";
}
static const char *
effective_model(const char *model)
{
    return strcmp(model, "default") == 0 ? SNAJPAGENT_MODEL : model;
}
const char *
snag_app_resolve_effort(const char *preference)
{
    if (!preference || strcmp(preference, "default") == 0) return "medium";
    if (!snag_text_valid(preference, 1u, SNAG_CONFIG_EFFORT_MAX - 1u)) return NULL;
    return preference;
}
bool
snag_app_model_enabled(const struct app_state *app)
{
    return strcmp(app->session.default_model, "none") != 0;
}

bool
snag_app_room_work_held(const struct app_state *app)
{
#if defined(__linux__) && SNAJPAGENT_VM
    return snag_irc_custody_room_held(app->irc_custody);
#else
    (void)app;
    return false;
#endif
}

static const struct snag_provider_config *
next_provider(const struct app_state *app)
{
    return snag_config_provider(
        app->config, app->session.default_provider[0] ? app->session.default_provider : NULL);
}

const char *
snag_app_service_tier(const struct app_state *app, const struct snag_provider_config *provider,
    const char *model)
{
    const char *tier = app->session.service_tier;
    if (snag_string_in(tier, "ultrafast") && json_is_false(json_object_get(
            snag_model_metadata(&app->model_cache, provider, model), "ultrafast")))
        return NULL;
    return tier;
}

static void
provider_capacity_source_sha256(const struct snag_provider_config *provider, const char *model,
    char digest[SNAG_SHA256_HEX_LEN + 1u])
{
    char source[SNAG_CONFIG_URL_MAX + SNAG_CONFIG_MODEL_MAX + 32u];
    const char *protocol = snag_provider_catalog_protocol(provider);
    size_t protocol_len = strlen(protocol);
    size_t base_url_len = strlen(provider->base_url);
    const char *upstream = snag_config_model_upstream(provider, model);
    size_t len = protocol_len + 1u + base_url_len;

    memcpy(source, protocol, protocol_len);
    source[protocol_len] = '\n';
    memcpy(source + protocol_len + 1u, provider->base_url, base_url_len);
    if (strcmp(upstream, model) != 0) {
        source[len++] = '\n';
        memcpy(source + len, upstream, strlen(upstream));
        len += strlen(upstream);
    }
    snag_sha256_hex(source, len, digest);
}

static bool
capacity_ceiling_matches(
    const struct app_state *app, const struct snag_provider_config *provider, const char *model)
{
    char source_hash[SNAG_SHA256_HEX_LEN + 1u];

    if (!app->session.capacity_ceiling_valid ||
        strcmp(app->session.capacity_ceiling_provider, provider->name) != 0 ||
        strcmp(app->session.capacity_ceiling_model, model) != 0)
        return false;
    provider_capacity_source_sha256(provider, model, source_hash);
    return strcmp(app->session.capacity_ceiling_source_sha256, source_hash) == 0;
}

static void
apply_capacity_ceiling(const struct app_state *app, const struct snag_provider_config *provider,
    const char *model, struct snag_model_capacity *capacity)
{
    if (capacity_ceiling_matches(app, provider, model) &&
        (!capacity->hard_input_known ||
            app->session.capacity_ceiling_input_tokens < capacity->hard_input_tokens)) {
        capacity->hard_input_tokens = app->session.capacity_ceiling_input_tokens;
        capacity->hard_input_known = true;
        capacity->source = SNAG_CAPACITY_OBSERVED;
    }
}

void
snag_app_record_model_accounting(
    struct app_state *app, enum snag_count_capability capability, uint64_t hard_input_tokens)
{
    char error[256] = {0};

    if (capability != SNAG_COUNT_UNKNOWN) app->turn_capacity.count_capability = capability;
    if (snag_model_cache_record(&app->store, &app->model_cache, app->turn_provider,
            snag_provider_catalog_protocol(app->turn_provider), app->turn_model, capability,
            hard_input_tokens, error, sizeof(error)) < 0)
        (void)app_warning(
            app, error[0] ? error : "model accounting observation could not be cached");
}

int
snag_app_context_preview(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const struct snag_context_choice *choice,
    struct snag_model_capacity *capacity, char *error, size_t error_size)
{
    int cache_rc;

    if (!app || !provider || !model || !choice || !capacity)
        return snag_fail(error, error_size, EINVAL, "invalid model capacity selection");
    cache_rc = snag_model_capacity_resolve(&app->model_cache, app->config, provider, model,
        snag_provider_catalog_protocol(provider), choice, capacity, error, error_size);
    if (cache_rc == 0) apply_capacity_ceiling(app, provider, model, capacity);
    return cache_rc;
}

int
snag_app_capacity_resolve(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, struct snag_model_capacity *capacity, char *error, size_t error_size)
{
    struct snag_context_choice choice = {SNAG_CONTEXT_MODE_DEFAULT, 0u};

    if (!app) return snag_fail(error, error_size, EINVAL, "invalid model capacity selection");
    choice.mode = app->session.context_mode;
    choice.tokens = app->session.context_tokens;
    if (app->session.turn_fallback_active &&
        !strcmp(provider->name, app->session.active_turn_provider) &&
        !strcmp(model, app->session.active_turn_model))
        choice = app->session.turn_fallback_context;
    return snag_app_context_preview(app, provider, model, &choice, capacity, error, error_size);
}

static int
prepare_turn_settings(struct app_state *app, char *error, size_t error_size)
{
    /* Validate a requested replacement before the obsolete model's context. */
    bool use_active = app->session.active_turn && app->session.turn_fallback_active &&
                      !app->model_switch_requested;
    bool use_pending = !app->session.active_turn && app->session.pending_input;
    const char *model = use_active ? app->session.active_turn_model
                        : use_pending
                            ? snag_json_string(app->session.pending_input, "model")
                            : app->session.default_model;
    const char *effort_preference = use_active ? app->session.active_turn_effort
                                    : use_pending
                                        ? snag_json_string(app->session.pending_input, "effort")
                                        : app->session.default_effort;
    const char *effort = snag_app_resolve_effort(effort_preference);
    const struct snag_provider_config *provider =
        use_active ? snag_config_provider(app->config, app->session.active_turn_provider)
        : use_pending ? snag_config_provider(app->config,
                                           snag_json_string(app->session.pending_input, "provider"))
                                     : next_provider(app);
    if (!provider) {
        return snag_fail(error, error_size, ENOENT,
            "selected provider is not present in the current configuration");
    }
    if (!effort) {
        return snag_fail(
            error, error_size, ENOTSUP, "reasoning effort is empty, oversized, or invalid UTF-8");
    }
    /* Keep this identity through turn_completed and its post-turn measurement.
     * Both defaults and the reducer's active-turn storage can change earlier. */
    if (!snag_strcpy(app->turn_model_value, sizeof(app->turn_model_value), model) ||
        !snag_strcpy(app->turn_effort_value, sizeof(app->turn_effort_value), effort))
        return snag_fail(error, error_size, EINVAL, "turn model or effort is oversized");
    app->turn_model = app->turn_model_value;
    app->turn_effort = app->turn_effort_value;
    app->turn_provider = provider;
    struct snag_context_choice choice = use_active
                                           ? app->session.turn_fallback_context
                                           : (struct snag_context_choice){
                                                 app->session.context_mode,
                                                 app->session.context_tokens};
    return snag_app_context_preview(
        app, provider, model, &choice, &app->turn_capacity, error, error_size);
}
static unsigned int prompt_spinner_states(const struct app_state *app);
static int set_input_prompt(struct app_state *app, bool active);
static void context_observe(struct app_state *app, const char *type, const json_t *data);

static int
present_committed_event(struct app_state *app, const char *type, uint64_t seq, char *error,
    size_t error_size)
{
    struct snag_render_source source = {.offset = app->session.committed_start,
        .len = (size_t)(app->session.committed_end - app->session.committed_start)};
    if (app->session.binary) {
        source.native_sequence = seq;
        if (snag_session_binary_checkpoint_capture(
                &app->session, &source.native_boundary, NULL, NULL, error, error_size) < 0)
            return -1;
    }
    if ((!app->session.pending_log &&
            snag_ui_send(&app->ui,
                (struct snag_ui_command){.kind = SNAG_UI_DURABLE,
                    .text = type,
                    .data.durable = {app->session.log_fd, source, app->config->default_timeout_ms,
                        app->config->display_output_bytes}}) < 0) ||
        snag_ui_send(&app->ui,
            (struct snag_ui_command){.kind = SNAG_UI_EVENT, .text = type, .data.seq = seq}) < 0) {
        return snag_errorf(error, error_size, "durable event output failed");
    }
    return 0;
}

bool
snag_app_goal_policy_pending(const struct app_state *app)
{
    enum snag_goal_policy_phase phase = app->ui.goal_policy.phase;
    return phase == SNAG_GOAL_POLICY_HELD || phase == SNAG_GOAL_POLICY_INSTALLED;
}

bool
snag_app_managed_goal_room_ready(const struct app_state *app)
{
#if defined(__linux__) && SNAJPAGENT_VM
    if (app->managed_irc_v2 && app->ui.goal_policy.phase != SNAG_GOAL_POLICY_ABSENT) {
        return !app->managed_startup_held && !app->managed_startup_dispatch &&
            snag_irc_custody_run_current(app->irc_custody, app->irc);
    }
#else
    (void)app;
#endif
    return true;
}

bool
snag_app_managed_model_goal(const struct app_state *app)
{
#if defined(__linux__) && SNAJPAGENT_VM
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    const json_t *input = app->protected_turn.input;
    const struct snag_session *session = &app->session;
    uint64_t input_seq;
    return app->managed_owner && app->managed_config_sha256 && !app->ui.managed_peer_startup &&
        session->goal_work_enabled && app->ui.goal_policy.phase == SNAG_GOAL_POLICY_ACTIVE &&
        app->ui.goal_policy.enabled && snag_app_managed_goal_room_ready(app) &&
        session->active_turn && !session->active_read_only && !session->active_queued &&
        !session->cancel_requested && !session->policy_stopped &&
        !app->automatic_work_held && !app->input_closed && !app->interrupt_requested &&
        !app->shutdown_prepared && !snag_ui_interrupt_pending(&app->ui) &&
        !atomic_load(&pending_shutdown_signal) && app->protected_turn.enabled &&
        snag_string_in(turn->kind, "direct") && !strcmp(turn->turn, session->active_turn_id) &&
        turn->input_seq && !turn->input_irc && !turn->cancelled &&
        snag_json_integer_u64(input, "seq", &input_seq) == 0 && input_seq == turn->input_seq &&
        app->managed_goal_intent_used != turn->input_seq &&
        !session->pending_steering_count && !json_object_size(turn->steers) &&
        turn->last_irc_input < turn->input_seq && !app->irc_urgent.len &&
        !json_object_get(input, "private_input_sha256") &&
        snag_string_in(snag_json_string(input, "source"), "submit terminal");
#else
    (void)app;
    return false;
#endif
}

const char *
snag_app_managed_goal_request(const struct app_state *app, const struct snag_response_item *call,
    const char *goal_id)
{
#if defined(__linux__) && SNAJPAGENT_VM
    const json_t *original = json_object_get(app->protected_turn.turn.input, "text");
    const char *operator_text = json_string_value(original);
    if (!call || !operator_text || strlen(operator_text) != json_string_length(original) ||
        !snag_app_goal_wording_valid(app, operator_text))
        return NULL;
    const json_t *args = call->arguments;
    if (goal_id) {
        const char *id, *action;
        if (strcmp(call->name, "update_goal") ||
            !snag_json_arg_text(args, "id", SNAG_ID_HEX_LEN, SNAG_ID_HEX_LEN, false,
                &id, NULL, 0u) ||
            strcmp(id, goal_id) ||
            !snag_json_arg_text(args, "action", 7u, 7u, false, &action, NULL, 0u) ||
            strcmp(action, "rewrite"))
            return NULL;
    } else if (strcmp(call->name, "create_goal")) {
        return NULL;
    }

    if (json_object_get(args, "source")) {
        const char *source;
        return snag_json_exact_keys(args, goal_id ? "action id source" : "source") &&
            snag_json_arg_text(args, "source", 15u, 15u, false, &source, NULL, 0u) &&
            !strcmp(source, "current_request") ? operator_text : NULL;
    }
    const char *keys = goal_id ? "action id text" : "objective";
    const json_t *wait = json_object_get(args, "wait_for");
    return snag_json_arg_keys(args, keys, goal_id ? "wait_for" : "", NULL, 0u) &&
        (!wait || json_is_null(wait)) &&
        json_equal(json_object_get(args, goal_id ? "text" : "objective"), original) ?
        operator_text : NULL;
#else
    (void)app;
    (void)call;
    (void)goal_id;
    return NULL;
#endif
}

bool
snag_app_managed_goal_intent(const struct app_state *app, const struct snag_response_item *call,
    const char *goal_id, const char *text)
{
#if defined(__linux__) && SNAJPAGENT_VM
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    const struct snag_session *session = &app->session;
    if (!snag_app_managed_model_goal(app) || !call || !turn->cycle || turn->response_open ||
        turn->cycle != session->active_cycle ||
        app->protected_turn.checked_dispatches != turn->cycle ||
        !session->response_complete || session->response_outcome != SNAG_GRAPH_CALLS ||
        strcmp(turn->response, session->active_response_id) ||
        !json_is_true(json_object_get(turn->calls, call->call_id)))
        return false;

    const struct snag_pending_call *goal_call = NULL;
    for (size_t i = 0u; i < session->pending_call_count; ++i) {
        const struct snag_pending_call *pending = &session->pending_calls[i];
        if (!snag_string_in(pending->tool_name, "create_goal update_goal")) continue;
        if (goal_call || strcmp(pending->call_id, call->call_id) ||
            strcmp(pending->tool_name, call->name) || !pending->started || pending->finished)
            return false;
        goal_call = pending;
    }

    const char *operator_text = snag_app_managed_goal_request(app, call, goal_id);
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    if (!goal_call || !operator_text || !snag_app_goal_wording_valid(app, text) ||
        !protected_literal_unchanged(&app->protected_turn.secrets, text, deadline))
        return false;
    if (!goal_id) {
        if (strcmp(text, operator_text)) return false;
        const json_t *objective = json_object_get(turn->input, "text");
        const char *id;
        const json_t *existing;
        json_object_foreach(session->goals, id, existing) {
            enum snag_goal_status status = (enum snag_goal_status)json_integer_value(
                json_object_get(existing, "status"));
            if (snag_goal_unfinished(status) &&
                json_equal(json_object_get(existing, "prompt"), objective)) {
                return false;
            }
        }
        return true;
    }
    const json_t *goal = snag_goal_find(session, goal_id);
    const char *prior_text = snag_json_string(goal, "prompt");
    if (!prior_text) return false;
    size_t prior_length = strlen(prior_text);
    uint64_t prompt_seq;
    return app->ui.goal_set_revision < turn->input_seq &&
        snag_json_integer_u64(goal, "prompt_seq", &prompt_seq) == 0 &&
        prompt_seq && prompt_seq < turn->input_seq &&
        json_integer_value(json_object_get(goal, "status")) == SNAG_GOAL_ACTIVE &&
        json_is_false(json_object_get(goal, "locked")) &&
        !strncmp(text, prior_text, prior_length) && !strncmp(text + prior_length, "\n\n", 2u) &&
        !strcmp(text + prior_length + 2u, operator_text);
#else
    (void)app;
    (void)call;
    (void)goal_id;
    (void)text;
    return false;
#endif
}

static bool
managed_goal_lease_current(const struct app_state *app, uint64_t generation)
{
    return generation && !snag_app_goal_policy_pending(app) &&
        !app->managed_initial_sha256 && !app->interrupt_requested &&
        !app->input_closed && !app->automatic_work_held && snag_app_managed_goal_room_ready(app) &&
        generation == snag_ui_session_attachment(&app->ui);
}

static uint64_t
managed_goal_admission_generation(const struct app_state *app)
{
    return app->session.active_turn && app->session.active_goal
        ? app->managed_goal_turn_generation : app->managed_goal_generation;
}

bool
snag_app_scoped_goal_armed(const struct app_state *app)
{
    return app->managed_scoped_goal_arm &&
        app->ui.goal_policy.phase == SNAG_GOAL_POLICY_ACTIVE && !app->interrupt_requested &&
        !app->input_closed && !app->automatic_work_held && !app->shutdown_prepared &&
        snag_app_managed_goal_room_ready(app);
}

static bool
managed_goal_authorized(const struct app_state *app)
{
    return !app->managed_config_sha256 || snag_app_scoped_goal_armed(app) ||
        managed_goal_lease_current(app, managed_goal_admission_generation(app));
}

static bool
managed_goal_turn_authorized(const struct app_state *app)
{
    if (app->managed_scoped_goal_work) return snag_app_scoped_goal_armed(app);
    return !app->managed_goal_work_generation ||
        managed_goal_lease_current(app, app->managed_goal_work_generation);
}

bool
snag_app_hold_lost_goal_lease(struct app_state *app)
{
    if (managed_goal_turn_authorized(app)) return false;
#if SNAJPAGENT_VM
    if (app->update_interrupt_generation &&
        (app->interrupt_requested == SNAG_INTERRUPT_CANCEL_PENDING ||
            app->interrupt_requested == SNAG_INTERRUPT_CANCEL_CLOSED))
        return true;
#endif
    app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    return true;
}

bool
snag_app_provider_retry_allowed(const void *opaque)
{
    const struct app_state *app = opaque;
    if (snag_goal_turn_budgeted(&app->session)) return false;
#if SNAJPAGENT_VM
    if (app->managed_subscription_primary && app->config->fallback_model[0] &&
        app->session.active_turn &&
        (app->session.turn_fallback_active ||
            (app->turn_provider && app->turn_provider->auth == SNAG_AUTH_API_KEY)))
        return false;
#endif
    return managed_goal_turn_authorized(app) && snag_app_retry_allowed(app);
}

bool
snag_app_managed_gateway_primary(const struct app_state *app)
{
#if defined(__linux__) && SNAJPAGENT_VM
    return app->managed_subscription_primary && app->managed_team_fallback &&
        !app->session.turn_fallback_active && app->turn_provider == &app->config->providers[0] &&
        app->turn_provider->auth == SNAG_AUTH_API_KEY;
#else
    (void)app;
    return false;
#endif
}

bool
snag_app_managed_gateway_retry_allowed(const void *opaque)
{
#if defined(__linux__) && SNAJPAGENT_VM
    const struct app_state *app = opaque;
    const struct snag_session *session = &app->session;
    return snag_app_managed_gateway_primary(app) && snag_app_retry_allowed(app) &&
        session->active_turn && !session->cancel_requested && !session->policy_stopped &&
        !session->pending_input && !session->pending_controls && !session->pending_call_count &&
        !session->process_count && !session->output_correction_used &&
        !app->interrupt_requested && !app->input_closed && !app->stream_failed &&
        !app->steering_requested && !app->model_switch_requested && !app->control_requested &&
        !app->shutdown_prepared && !atomic_load(&pending_shutdown_signal) &&
        !app->turn_policy_stopped && !app->goal_budget_wrapup &&
        !snag_goal_turn_budgeted(session) && !snag_goal_turn_limit(session) &&
        managed_goal_turn_authorized(app) &&
        snag_irc_custody_run_current(app->irc_custody, app->irc);
#else
    (void)opaque;
    return false;
#endif
}

bool
snag_app_managed_gateway_retry_current(const void *opaque)
{
#if defined(__linux__) && SNAJPAGENT_VM
    return snag_app_managed_gateway_retry_allowed(opaque) &&
        managed_subscription_sources_current(opaque, NULL);
#else
    (void)opaque;
    return false;
#endif
}

static bool
managed_initial_matches(const struct app_state *app, const char *text)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    if (!text || snag_text_blank(text) || !ui->input_interface || !ui->input_attachment ||
        !snag_hex_is_lower(ui->view_request, SNAG_ID_HEX_LEN) ||
        ui->input_captured || ui->input_local || ui->input_echoed ||
        ui->input_view != SNAG_RENDER_ROLLOUT || snag_prompt_command(text) ||
        session->turn_count || session->active_turn || session->pending_input ||
        session->pending_queue_count || session->pending_steering_count ||
        session->pending_controls || session->process_count || session->timer_id[0] ||
        session->append_rollback_pending || app->automatic_work_held ||
        snag_ui_active_goal_count(session) || app->draft_content)
        return false;
    char key[SNAG_ID_HEX_LEN + 2u * SNAG_SHA256_HEX_LEN + 1u];
    char commitment[SNAG_SHA256_HEX_LEN + 1u];
    size_t length = SNAG_ID_HEX_LEN + SNAG_SHA256_HEX_LEN;
    memcpy(key, ui->view_request, SNAG_ID_HEX_LEN);
    snag_sha256_hex(text, strlen(text), key + SNAG_ID_HEX_LEN);
#if SNAJPAGENT_VM
    const json_t *private_input = json_object_get(ui->frontend_message, "private_input");
    if (private_input) {
        if (snag_view_private_input_digest(private_input, text, key + length) < 0) return false;
        length += SNAG_SHA256_HEX_LEN;
    }
#endif
    snag_sha256_hex(key, length, commitment);
    return !strcmp(commitment, app->managed_initial_sha256);
}

#if SNAJPAGENT_VM
enum direct_tail_event {
    DIRECT_TAIL_DISPLACE,
    DIRECT_TAIL_KEEP,
    DIRECT_TAIL_START,
    DIRECT_TAIL_INTERRUPTED,
    DIRECT_TAIL_FAILED,
};

static enum direct_tail_event
direct_tail_transition(const struct app_state *app, const char *type, const json_t *data,
    bool starts_input)
{
    const struct snag_app_direct_tail *tail = &app->direct_tail;
    if (!tail->input_seq || tail->end_seq) return DIRECT_TAIL_DISPLACE;
    if (starts_input) return DIRECT_TAIL_START;
    if (app->peer_direct_tail) {
        const struct snag_session *session = &app->session;
        /* The v4 reducer certifies each append before this row is served. */
        if (snag_string_in(type, "turn_completed turn_completed_silent turn_interrupted "
                                 "turn_failed turn_cancel_requested input_cancelled "
                                 "turn_started") ||
            (tail->turn[0] && (!session->active_turn ||
                strcmp(tail->turn, session->active_turn_id)))) {
            return DIRECT_TAIL_DISPLACE;
        }
        return DIRECT_TAIL_KEEP;
    }

    const char *turn = snag_json_string(data, "turn_id");
    if (!turn || !tail->turn[0] || strcmp(turn, tail->turn))
        return DIRECT_TAIL_DISPLACE;
    if (!strcmp(type, "turn_interrupted") && !app->session.response_open)
        return DIRECT_TAIL_INTERRUPTED;
    if (!strcmp(type, "turn_failed") && !app->session.response_open)
        return DIRECT_TAIL_FAILED;
    if ((!tail->response[0] && snag_string_in(type, "input_admitted response_started")) ||
        !strcmp(type, "turn_cancel_requested"))
        return DIRECT_TAIL_KEEP;

    const char *response = snag_json_string(data, "response_id");
    if (response && tail->response[0] && !strcmp(response, tail->response) &&
        snag_string_in(type, "response_output response_failed response_interrupted"))
        return DIRECT_TAIL_KEEP;
    return DIRECT_TAIL_DISPLACE;
}

static void
advance_direct_tail(struct app_state *app, enum direct_tail_event transition, uint64_t seq)
{
    struct snag_app_direct_tail *tail = &app->direct_tail;
    if (transition == DIRECT_TAIL_DISPLACE) {
        clear_direct_tail(app);
        return;
    }
    if (transition == DIRECT_TAIL_START) {
        memcpy(tail->turn, app->session.active_turn_id, sizeof(tail->turn));
    } else if (transition == DIRECT_TAIL_INTERRUPTED || transition == DIRECT_TAIL_FAILED) {
        tail->phase = transition == DIRECT_TAIL_INTERRUPTED ? "interrupted" : "failed";
        tail->end_seq = seq;
    }
    tail->bound = direct_tail_bound(&app->session);
}

static void
begin_direct_tail(struct app_state *app, const struct snag_journal_cursor *preceding,
    uint64_t seq, const char *request)
{
    struct snag_app_direct_tail *tail = &app->direct_tail;
    tail->phase = "pending";
    tail->input_seq = seq;
    if (preceding) tail->preceding = *preceding;
    if (request) memcpy(tail->request, request, sizeof(tail->request));
    tail->bound = direct_tail_bound(&app->session);
}
#endif

#if SNAJPAGENT_VM
static void
protected_turn_hold(struct app_state *app)
{
    if (app->peer_direct_tail && app->ui.direct_tail_access) {
        /* The UI may already be writing a caption from the superseded proof. */
        snag_ui_direct_tail_close(&app->ui);
        clear_direct_tail(app);
    }
    app->protected_turn.enabled = false;
    snag_protected_turn_close(&app->protected_turn.turn);
    snag_secret_set_free(&app->protected_turn.secrets);
    json_decref(app->protected_turn.input);
    app->protected_turn.input = NULL;
}

/* Called while the exact submitting controller is still leased. */
static bool
stage_private_input(const struct app_state *app, const json_t *annotation, const char *text,
    struct snag_secret_set *staged, size_t *visible, char *digest)
{
    if (!app->protected_turn.enabled ||
        snag_view_private_input_digest(annotation, text, digest) < 0)
        return false;
    const struct snag_secret_set *current = &app->protected_turn.secrets;
    staged->checked_config = current->checked_config;
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    *visible = (size_t)json_integer_value(json_object_get(annotation, "visible_bytes"));
    struct snag_buf caption = {.max = SNAG_VM_PREVIEW_BYTES};
    bool valid = snag_secret_set_limit(staged, SNAG_WIRE_BODY_MAX) == 0 &&
        snag_secret_set_merge_until(staged, current, deadline, NULL, 0u) == 0 &&
        snag_secret_set_retain_literals(staged, json_object_get(annotation, "literals"),
            deadline) == 0 &&
        snag_vm_private_caption(&caption, text, strlen(text), *visible, &staged->wire,
            deadline) == 0;
    snag_buf_free(&caption);
    return valid;
}

static json_t *
protected_turn_stage(struct app_state *app, const char *type, const json_t *data)
{
    struct snag_protected_turn *turn = &app->protected_turn.turn;
    bool unsent = app->managed_direct && !turn->sampled;
    uint64_t seq = app->session.next_seq;
    int reduced = !strcmp(type, "turn_failed") ? snag_protected_turn_fail(turn, seq, data) :
        snag_protected_turn_event(turn, seq, type, data);
    if (reduced < 0 ||
        (!app->protected_turn.checked_dispatches && !unsent) ||
        (!strcmp(turn->kind, "direct") && !app->protected_turn.input)) {
        protected_turn_hold(app);
        return NULL;
    }
    if (app->protected_turn.clean_projection) return NULL;
    uint64_t started = snag_monotonic_ms();
    uint64_t deadline = snag_app_typed_subscription(app) ? managed_subscription_deadline(app) :
        started + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    const size_t *caption = json_object_get(app->protected_turn.input, "private_input_sha256") ?
        &app->protected_turn.caption_bytes : NULL;
    json_t *rows = snag_protected_turn_rows(
        turn, &app->protected_turn.secrets.wire, caption, deadline);
    json_t *receipt = rows ? json_pack("{s:s,s:I,s:s,s:s,s:O}", "turn", turn->turn, "start",
        (json_int_t)turn->start, "kind", turn->kind, "outcome", turn->outcome, "rows", rows) : NULL;
    json_decref(rows);
    if (receipt && app->protected_turn.input &&
        json_object_set(receipt, "input", app->protected_turn.input) < 0) {
        json_decref(receipt);
        receipt = NULL;
    }
    if (snag_app_typed_subscription(app) && !managed_subscription_charge(app, started)) {
        json_decref(receipt);
        receipt = NULL;
    }
    if (!receipt) protected_turn_hold(app);
    return receipt;
}

static uint64_t
protected_interval_turns(const struct app_state *app)
{
    return app->session.turn_count - app->recovery_turn_base;
}

static void
protected_turn_next(struct app_state *app)
{
    struct snag_protected_turn *turn = &app->protected_turn.turn;
    /* A later receipt cannot close a gap in the sealed prefix. */
    uint64_t turns = protected_interval_turns(app);
    if (turn->outcome && app->protected_turn.covered_turns + 1u == turns)
        app->protected_turn.covered_turns = turns;
    app->update_goal_natural_close =
        snag_string_in(turn->outcome, "turn_completed turn_completed_silent") &&
        !turn->unknown_process_outcome && strcmp(app->irc_tool_queued_turn, turn->turn);
    snag_protected_turn_advance(turn);
    json_decref(app->protected_turn.input);
    app->protected_turn.input = NULL;
    app->protected_turn.checked_dispatches = 0u;
    app->protected_turn.clean_projection = false;
    if (snag_app_typed_subscription(app)) app->managed_subscription_local_ms = 0u;
}

static bool
protected_provider_failure(struct app_state *app, const json_t *data, bool durable)
{
    const struct snag_session *session = &app->session;
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    const json_t *input = app->protected_turn.input;
    const char *id = snag_json_string(data, "turn_id");
    bool fixed_full = app->managed_team_fallback && !app->managed_direct &&
        !app->managed_primary_selection;
    if (!app->protected_turn.enabled || app->managed_subscription_protection_failed ||
        !app->managed_owner || !app->managed_config_sha256 ||
        !snag_string_in(snag_json_string(data, "class"), "provider"))
        return false;

    if (durable) {
        /* Only the negotiated Full owner tracks raw sends and receipt delivery. */
        if (!app->managed_irc_v2 || !fixed_full || !app->ui.update_drain_access || session->fork ||
            app->managed_startup_held || app->managed_startup_dispatch || app->irc_summary ||
            !snapshot_ready_room(app) || update_room_delivery_pending(app) ||
            !strcmp(app->irc_tool_queued_turn, turn->turn) ||
            !turn->provider_failed || turn->failure_unsafe ||
            app->protected_turn.covered_turns + 1u != session->turn_count ||
            (!app->ui.managed_peer_startup &&
                (!app->managed_original_input_sequence ||
                 turn->input_seq <= app->managed_original_input_sequence)))
            return false;
    } else if (app->ui.managed_peer_startup || (app->managed_irc_v2 && !fixed_full) ||
        app->ui.goal_policy.phase != SNAG_GOAL_POLICY_ACTIVE || !app->ui.goal_policy.enabled ||
        !session->goal_work_enabled || !snag_app_managed_goal_room_ready(app)) {
        return false;
    }

    const char *request = snag_json_string(input, "request");
    const char *source = snag_json_string(input, "source");
    bool plain_submit = !turn->input_irc && snag_string_in(source, "submit") && request &&
        snag_hex_is_lower(request, SNAG_ID_HEX_LEN) && turn->last_irc_input < turn->input_seq &&
        (!durable || !app->ui.managed_peer_startup);
    bool room_input = durable && turn->input_irc && snag_string_in(source, "irc") && !request;
    bool plain_input = session->active_turn && !session->active_read_only &&
        !session->active_queued && !session->active_goal && id &&
        !strcmp(id, session->active_turn_id) && !strcmp(id, turn->turn) && turn->input_seq &&
        snag_string_in(turn->kind, "direct") && (plain_submit || room_input) &&
        json_integer_value(json_object_get(input, "seq")) == (json_int_t)turn->input_seq &&
        !json_object_get(input, "private_input_sha256") && !json_object_size(turn->steers);
    bool settled_failure = session->response_terminal == SNAG_RESPONSE_TERMINAL_FAILED &&
        turn->response[0] && !strcmp(turn->response, session->active_response_id) &&
        turn->cycle && turn->cycle == session->active_cycle &&
        app->protected_turn.checked_dispatches == turn->cycle &&
        !turn->response_open && !session->response_open && !session->response_handoff &&
        !turn->outcome && (!turn->fallback || turn->fallback_dispatched) &&
        !turn->compact[0] && !session->active_compact_id[0] &&
        !turn->unsettled_process && !session->process_count &&
        !json_object_size(turn->calls) && !session->pending_call_count &&
        !turn->cancelled && !session->cancel_requested && !session->policy_stopped;
    bool no_waiting_work = !session->pending_input && !session->pending_steering_count &&
        !session->pending_queue_count && !session->pending_controls && !session->timer_id[0] &&
        !json_object_size(session->timers) && !app->recovery_wait && !app->applying_controls &&
        !app->provider_active && !app->provider_request_ready && !app->tool_active &&
        !app->irc_urgent.len && !app->irc_background.len && !snag_app_irc_private_busy(app) &&
        !app->automatic_work_held && !app->control_requested && !app->model_switch_requested &&
        !app->steering_requested && !app->interrupt_requested && !app->input_closed &&
        !app->shutdown_prepared && !snag_ui_interrupt_pending(&app->ui) &&
        !atomic_load(&pending_shutdown_signal);
    if (!plain_input || !settled_failure || !no_waiting_work) return false;
    return snag_app_typed_subscription(app) ? managed_typed_subscription_current(app) :
        managed_gateway_key_current(app->turn_provider);
}
#endif

static int
commit_event_with_request(struct app_state *app, const char *type, json_t *data,
    const char *request, uint64_t generation, struct snag_app_admission *admission,
    char *error, size_t error_size)
{
#if defined(__linux__) && SNAJPAGENT_VM
    if (snag_app_owner_activation_held(app) &&
        (!app->update_membership_commit || strcmp(type, "irc_event_v2"))) {
        json_decref(data);
        return snag_fail(error, error_size, EPERM, "managed owner is held");
    }
#endif
    /* Reject new steering at admission. Historical steering records still
     * replay through the store so older journals remain readable. */
    if (app->session.policy_stopped && !strcmp(type, "steering_added")) {
        json_decref(data);
        return snag_fail(error, error_size, EPERM, "The policy-stopped turn cannot be steered.");
    }
    uint64_t seq;
    bool direct = admission && generation && request && !strcmp(type, "input_received") &&
        snag_string_in(snag_json_string(app->ui.frontend_message, "type"), "submit_direct");
    bool managed_first = app->managed_initial_sha256 && !strcmp(type, "input_received");
    bool submit_origin = direct;
    bool arms_goal = app->managed_config_sha256 &&
        snag_string_in(type, "goal_started goal_resumed");
    bool model_rewrite = !strcmp(type, "goal_replaced") &&
        snag_string_in(snag_json_string(data, "actor"), "model");
    const char *rewrite_id = model_rewrite ? snag_json_string(data, "goal_id") : NULL;
    bool model_goal = app->managed_config_sha256 && !app->managed_goal_command &&
        (!strcmp(type, "goal_started") || rewrite_id) &&
        snag_app_managed_goal_intent(app, app->managed_goal_call, rewrite_id,
            snag_json_string(data, "prompt"));
    bool starts_managed_goal = app->managed_config_sha256 && !strcmp(type, "turn_started") &&
        snag_string_in(snag_json_string(data, "input_kind"), "goal");
    if (app->managed_initial_sha256 && !snag_string_in(type, "session_named session_options") &&
        (!managed_first || generation != app->ui.input_attachment || !request ||
            !managed_initial_matches(app, snag_json_string(data, "text")) ||
            json_is_true(json_object_get(data, "read_only")) ||
            json_object_get(data, "origin") || json_object_get(data, "content"))) {
        json_decref(data);
        return snag_fail(error, error_size, EPERM, "initial input is held");
    }
    if (app->session.context_recovery_seq &&
        snag_string_in(type, "goal_resumed goal_replaced goal_reworded") &&
        !snag_goal_in_context_interval(&app->session,
            snag_goal_find(&app->session, snag_json_string(data, "goal_id")))) {
        json_decref(data);
        return snag_fail(error, error_size, EPERM, "previous interval goal is held");
    }
    if (app->managed_config_sha256 && (arms_goal || !strcmp(type, "goal_replaced")) &&
        !app->managed_goal_command && !model_goal) {
        json_decref(data);
        return snag_fail(error, error_size, EPERM, "goal control requires the attached terminal");
    }
    if (arms_goal && !snag_app_managed_goal_room_ready(app)) {
        json_decref(data);
        return snag_fail(error, error_size, EPERM, "goal work requires the joined room");
    }
    if (app->managed_goal_command && !strncmp(type, "goal_", 5u))
        generation = app->managed_goal_command;
    if (starts_managed_goal) {
        generation = app->managed_goal_work_generation;
        if (((!app->managed_scoped_goal_work || !snag_app_scoped_goal_armed(app)) &&
                !managed_goal_lease_current(app, generation)) ||
            snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE) {
            json_decref(data);
            return snag_fail(error, error_size, EPERM, "goal continuation is held");
        }
    }
    enum snag_goal_status previous_goal_status = snag_goals_status(&app->session);
    if (app->ui.input_received_ms &&
        snag_string_in(type, "steering_added future_turn_queued future_turn_edited") &&
        snag_json_set_new(
            data, "received_at_ms", json_integer((json_int_t)app->ui.input_received_ms)) < 0) {
        json_decref(data);
        return -1;
    }
    const json_t *routing = json_object_get(data, "routing");
    const char *conversation = snag_json_string(routing, "conversation_kind");
    const char *kind = snag_json_string(data, "kind");
    bool private_chat = !strcmp(type, "irc_event_v2") && conversation &&
                        !strcmp(conversation, "query") && kind &&
                        snag_string_in(kind, "message notice");
    bool private_irc = snag_irc_private_record(type, data);
    if (!direct && (private_chat ||
            snag_string_in(type, "goal_started control_requested future_turn_queued input_received "
                                 "irc_admitted voice_event")) &&
        persist_session(app, error, error_size) < 0) {
        ++app->session.write_failures;
#if SNAJPAGENT_VM
        revoke_direct_tail(app);
#endif
        json_decref(data);
        return -1;
    }
    char view_request[SNAG_ID_HEX_LEN + 1u] = {0};
    if (request) (void)snag_strcpy(view_request, sizeof(view_request), request);
#if SNAJPAGENT_VM
    /* The reducer consumes exactly the pending direct input on turn admission. */
    bool starts_initial = !strcmp(type, "turn_started") && app->initial_input.sequence &&
        app->session.pending_input && !app->session.turn_count &&
        !strcmp(app->initial_input.session, app->session.id) &&
        snag_string_in(snag_json_string(data, "input_kind"), "direct") &&
        !json_object_get(data, "content");
    bool follows_covered = (app->direct_history.covered_turns || app->session.fork) &&
        app->session.turn_count == app->direct_history.covered_turns;
    bool starts_direct = !strcmp(type, "turn_started") && app->direct_history.sequence &&
        app->session.pending_input && follows_covered &&
        snag_string_in(snag_json_string(data, "input_kind"), "direct") &&
        !json_object_get(data, "content");
    /* A live-only failure advances the reducer without advancing its prefix. */
    bool rich_input = app->protected_turn.enabled && !app->managed_initial_sha256 &&
        (app->protected_turn.covered_turns == protected_interval_turns(app) ||
            (direct && !app->protected_turn.turn.start));
    bool clean_input = app->direct_history.armed && !app->direct_history.ineligible &&
        !app->protected_turn.annotated && follows_covered;
    bool next_direct = (clean_input || rich_input) &&
        !strcmp(type, "input_received") && !app->session.pending_input &&
        !json_is_true(json_object_get(data, "read_only")) &&
        !json_object_get(data, "origin") && !json_object_get(data, "content");
    uint64_t classic = app->direct_history.terminal_attachment;
    uint64_t controller = direct ? generation : app->direct_history.controller_attachment;
    bool terminal_proof = next_direct && classic && !controller && !view_request[0] &&
        classic == snag_ui_session_attachment(&app->ui);
    submit_origin = next_direct && controller && !classic &&
        snag_hex_is_lower(view_request, SNAG_ID_HEX_LEN) &&
        strcmp(view_request, app->initial_input.request);
    bool submit_lease = submit_origin && !generation &&
        snag_ui_view_admission_acquire(&app->ui, controller) == 0;
    bool submit_proof = submit_lease;
    uint64_t writes_failed = app->session.write_failures;
    bool tail_gap = app->direct_tail.input_seq &&
        !direct_tail_current(&app->direct_tail, &app->session);
    bool tail_lost = tail_gap;
    bool had_peer_caption = app->peer_direct_tail && app->direct_tail.user;
    bool starts_peer = app->peer_direct_tail && app->direct_tail.input_seq &&
        !app->direct_tail.turn[0] && app->session.pending_input &&
        !strcmp(type, "turn_started") &&
        snag_string_in(snag_json_string(data, "input_kind"), "direct") &&
        !json_object_get(data, "content");
    enum direct_tail_event tail_event = direct_tail_transition(app, type, data,
        starts_initial || starts_direct || starts_peer);
    struct snag_journal_cursor preceding = {0};
    if (app->ui.direct_tail_access && next_direct)
        preceding = direct_tail_bound(&app->session);
    bool upkeep_only = false;
    const json_t *private_input = managed_first || direct ?
        json_object_get(app->ui.frontend_message, "private_input") : NULL;
    char private_digest[SNAG_SHA256_HEX_LEN + 1u] = "";
    struct snag_secret_set private_masks = {0};
    size_t private_caption = 0u;
    bool private_bound = false;
    /* The store clears the active response when the failed turn closes. */
    bool failed_close = !strcmp(type, "turn_failed");
    bool proved_failure = failed_close && protected_provider_failure(app, data, true);
    bool live_failure = failed_close && !proved_failure &&
        protected_provider_failure(app, data, false);
    bool turn_close = app->protected_turn.enabled && (proved_failure ||
        snag_string_in(type, "turn_completed turn_completed_silent turn_interrupted"));
    bool checkpoint_after_close = app->managed_owner && app->ui.submit_direct &&
        !strcmp(type, "turn_completed");
    json_t *turn_receipt = turn_close ? protected_turn_stage(app, type, data) : NULL;
    if (private_chat && (!app->irc_supervised || json_is_true(json_object_get(data, "input"))) &&
        app->protected_turn.enabled)
        protected_turn_hold(app);
    json_t *turn_data = app->protected_turn.enabled && !turn_close ? json_incref(data) : NULL;
    bool fallback_transition = app->managed_subscription_transition &&
        snag_string_in(type, "response_failed turn_fallback_started");
    if (app->managed_config_sha256 && !snag_app_typed_subscription(app) &&
        !snag_string_in(type, "input_received turn_started input_admitted response_started "
                             "response_output response_completed turn_completed") &&
        !fallback_transition &&
        (app->session.turn_count || !snag_string_in(type, "session_named session_options"))) {
        managed_subscription_protection_lost(app);
    }
#endif
    struct snag_view_response_route completed_route = {0};
    const struct snag_input_observation *dispatch = &app->session.active_accounting;
    bool observes_route = app->managed_owner && !strcmp(type, "response_completed") &&
        app->session.response_open && dispatch->valid;
    /* The reducer checks the matching turn, response and cycle before clearing
     * request state. Keep its exact dispatch tuple until the append settles. */
    if (observes_route) {
        memcpy(completed_route.turn, app->session.active_turn_id, sizeof(completed_route.turn));
        memcpy(completed_route.response, app->session.active_response_id,
            sizeof(completed_route.response));
        memcpy(completed_route.provider, dispatch->provider, sizeof(completed_route.provider));
        memcpy(completed_route.model, dispatch->model, sizeof(completed_route.model));
        memcpy(completed_route.effort, dispatch->effort, sizeof(completed_route.effort));
        completed_route.fallback = app->session.turn_fallback_active;
    }
    json_t *voice_event = app->voice && !private_irc ? json_incref(data) : NULL;
    json_t *accounting =
        snag_string_in(type, "response_started response_completed") ? json_incref(data) : NULL;
    bool goal_work_attributed = app->session.goal_work_enabled && app->session.active_goal;
    bool start_clock = app->session.goal_work_enabled && !strcmp(type, "turn_started");
    bool finish_clock = app->session.goal_work_enabled && snag_string_in(type,
        "turn_completed turn_completed_silent turn_interrupted turn_failed");
    bool record_clock = finish_clock ||
        (app->session.goal_work_enabled && !strcmp(type, "response_completed"));
    uint64_t clock = start_clock || record_clock ? snag_monotonic_ms() : 0u;
    bool measured = record_clock && app->goal_work_clock && clock >= app->goal_work_clock;
    const char *refusal = NULL;
    int committed;
    bool generation_lease = false;
    if (generation && snag_ui_view_admission_acquire(&app->ui, generation) < 0) {
        json_decref(data);
        committed = snag_errorf(error, error_size, "originating controller detached");
    } else {
        generation_lease = generation != 0u;
        /* The engine owns the cursor. Keep the controller lease from the
         * final comparison through the append that supplies v3 provenance. */
        if (direct) refusal = direct_input_refusal(app, submit_origin);
#if SNAJPAGENT_VM
        if (!refusal && private_input) {
            private_bound = generation_lease && app->managed_owner &&
                (managed_first || submit_origin) &&
                stage_private_input(app, private_input, snag_json_string(data, "text"),
                    &private_masks, &private_caption, private_digest);
            if (!private_bound) refusal = "private input protection unavailable";
        }
#endif
        if (refusal) {
            json_decref(data);
            committed = snag_errorf(error, error_size, "%s", refusal);
        } else if (direct) {
            const struct snag_session *session = &app->session;
            struct snag_journal_cursor expected = {
                .offset = session->log_end, .next_seq = session->next_seq,
            };
            memcpy(expected.prev_sha256, session->prev_sha256, sizeof(expected.prev_sha256));
            committed = snag_session_commit_input_at(&app->session, data, &expected, &seq,
                error, error_size);
            if (committed > 0) {
#if SNAJPAGENT_VM
                /* The cursor guard can fail after checkpoint upkeep, before staging. */
                upkeep_only = true;
#endif
                committed = snag_errorf(error, error_size, "stale direct input frontier");
            } else {
                admission->attempted = true;
#if SNAJPAGENT_VM
                submit_proof = submit_origin;
#endif
            }
        } else {
            if (admission) admission->attempted = true;
            committed = measured ? snag_session_commit_timed(&app->session, type, data,
                clock - app->goal_work_clock, &seq, error, error_size) :
                snag_session_commit(&app->session, type, data, &seq, error, error_size);
        }
        if (!committed && managed_first) {
            app->managed_initial_sha256 = NULL;
            snag_ui_managed_initial_pending(&app->ui, false);
        }
        if (!committed && arms_goal) app->managed_goal_generation = generation;
        if (!committed && model_goal) {
            app->managed_scoped_goal_arm = true;
            app->managed_goal_generation = 0u;
#if SNAJPAGENT_VM
            app->managed_goal_intent_used = app->protected_turn.turn.input_seq;
#endif
        }
        if (!committed && starts_managed_goal) app->managed_goal_turn_generation = generation;
#if SNAJPAGENT_VM
        /* Only the committed input can supply masks that Resume can recover. */
        if (!committed && private_bound) {
            snag_secret_set_free(&app->protected_turn.secrets);
            app->protected_turn.secrets = private_masks;
            private_masks = (struct snag_secret_set){0};
            app->protected_turn.caption_bytes = private_caption;
            app->protected_turn.annotated = true;
        }
        tail_lost = tail_gap || app->session.write_failures != writes_failed ||
            app->session.append_rollback_pending || private_bound;
        /* Close the passive read while the append admission still excludes a
         * replacement controller. UI notification follows after both leases. */
        if (tail_lost && (generation_lease || submit_lease))
            snag_ui_direct_tail_close(&app->ui);
#endif
        if (generation_lease) snag_ui_view_admission_release(&app->ui);
    }
    if (snag_string_in(type, "input_received turn_started"))
        snag_ui_update_admitted(&app->ui);
    if (finish_clock || committed < 0) app->goal_work_clock = 0u;
    else if (start_clock || measured) app->goal_work_clock = clock;
#if SNAJPAGENT_VM
    snag_secret_set_free(&private_masks);
    if (submit_lease) snag_ui_view_admission_release(&app->ui);
    if (committed < 0 && (!direct || (admission && admission->attempted)))
        managed_subscription_protection_lost(app);
    if (tail_lost) revoke_direct_tail(app);
    if (app->direct_tail.input_seq) {
        if (!committed) advance_direct_tail(app, tail_event, seq);
        else if (upkeep_only) app->direct_tail.bound = direct_tail_bound(&app->session);
    }
    if (!committed) {
        const struct snag_session *session = &app->session;
        if (!strcmp(type, "input_received")) {
            app->direct_history.armed = false;
            app->direct_history.sequence = 0u;
            app->direct_history.turn[0] = '\0';
            app->direct_history.request[0] = '\0';
            app->direct_history.terminal_input = false;
            /* The terminal relay's generation is independent of the SV/1 lock. */
            bool terminal_current = terminal_proof &&
                classic == snag_ui_session_attachment(&app->ui);
            if (clean_input && !private_bound && (submit_proof || terminal_current)) {
                app->direct_history.sequence = seq;
                app->direct_history.terminal_input = terminal_proof;
                if (submit_proof)
                    memcpy(app->direct_history.request, view_request, sizeof(view_request));
                if (app->ui.direct_tail_access && !app->peer_direct_tail && preceding.next_seq)
                    begin_direct_tail(app, &preceding, seq, submit_proof ? view_request : NULL);
            }
            if (app->protected_turn.enabled &&
                (managed_first || submit_proof || terminal_current)) {
                const char *source = terminal_current ? "terminal" : "submit";
                json_decref(app->protected_turn.input);
                app->protected_turn.input = json_pack("{s:I,s:s}", "seq", (json_int_t)seq,
                    "source", source);
                if (!app->protected_turn.input ||
                    (!terminal_current && json_object_set_new(app->protected_turn.input,
                        "request", json_string(view_request)) < 0) ||
                    (private_bound && json_object_set_new(app->protected_turn.input,
                        "private_input_sha256", json_string(private_digest)) < 0))
                    protected_turn_hold(app);
                if (app->peer_direct_tail && app->ui.direct_tail_access &&
                    app->protected_turn.enabled && direct && submit_proof && !private_bound &&
                    !app->managed_startup_held && !app->managed_startup_dispatch &&
                    preceding.next_seq == seq)
                    begin_direct_tail(app, &preceding, seq, view_request);
            }
            app->initial_input.sequence = 0u;
            app->initial_input.turn[0] = '\0';
            if (app->managed_owner && !app->cli->resume && !session->turn_count && !session->fork &&
                snag_hex_is_lower(view_request, SNAG_ID_HEX_LEN) &&
                !json_object_get(session->pending_input, "origin") &&
                !json_object_get(session->pending_input, "content")) {
                app->initial_input.sequence = seq;
                memcpy(app->initial_input.request, view_request, sizeof(view_request));
                memcpy(app->initial_input.session, session->id, sizeof(session->id));
                app->managed_original_input_sequence = seq;
                memcpy(app->managed_original_input_request, view_request, sizeof(view_request));
                if (app->ui.direct_tail_access && !app->peer_direct_tail && managed_first &&
                    !private_bound && !app->direct_history.ineligible)
                    begin_direct_tail(app, NULL, seq, view_request);
            }
        } else if (starts_direct) {
            memcpy(app->direct_history.turn, session->active_turn_id,
                sizeof(app->direct_history.turn));
        } else if (starts_initial) {
            memcpy(app->initial_input.turn, session->active_turn_id,
                sizeof(app->initial_input.turn));
        } else if (snag_string_in(type, "input_cancelled turn_started turn_completed "
                       "turn_interrupted turn_failed turn_completed_silent")) {
            app->initial_input.sequence = 0u;
        }
    }
    if (app->protected_turn.enabled && committed < 0 &&
        (!direct || (admission && admission->attempted)))
        protected_turn_hold(app);
    if (!committed && turn_data && app->protected_turn.enabled) {
        if (live_failure) {
            protected_turn_next(app);
        } else if (snag_protected_turn_event(&app->protected_turn.turn, seq, type, turn_data) < 0) {
            protected_turn_hold(app);
        } else if (app->protected_turn.turn.input_irc &&
            app->protected_turn.turn.input_seq == seq) {
            json_decref(app->protected_turn.input);
            app->protected_turn.input = json_pack("{s:I,s:s}", "seq", (json_int_t)seq,
                "source", "irc");
            if (!app->protected_turn.input) protected_turn_hold(app);
        } else if (!strcmp(type, "input_cancelled")) {
            json_decref(app->protected_turn.input);
            app->protected_turn.input = NULL;
        }
    }
    json_decref(turn_data);
    if (!committed && turn_close && app->protected_turn.enabled) {
        /* The adjacent v4 receipt advances the cut for the same interrupted prompt. */
        bool interrupted_tail = turn_receipt && !app->peer_direct_tail &&
            tail_event == DIRECT_TAIL_INTERRUPTED && app->direct_tail.input_seq &&
            app->direct_tail.end_seq == seq &&
            direct_tail_current(&app->direct_tail, &app->session);
        int projection = turn_receipt ?
            snag_session_append_public_turn(
                &app->session, seq, app->ui.view_instance, turn_receipt) :
            app->protected_turn.clean_projection ? 0 : 1;
        if (projection) {
            checkpoint_after_close = false;
            protected_turn_hold(app);
            if (projection < 0) {
                managed_subscription_protection_lost(app);
                committed = snag_errorf(
                    error, error_size, "turn projection durability is uncertain");
            }
        } else {
            if (interrupted_tail) {
                app->direct_tail.bound = direct_tail_bound(&app->session);
            }
            app->protected_turn.rich |= turn_receipt != NULL;
            protected_turn_next(app);
        }
    }
    json_decref(turn_receipt);
    if (had_peer_caption && !app->direct_tail.user && app->ui.direct_tail_access &&
        snag_app_publish_view_state(app) < 0)
        revoke_direct_tail(app);
    snag_app_preview_boundary(app);
#endif
    if (app->interrupt_requested == SNAG_INTERRUPT_CANCEL_PENDING &&
        (committed < 0 || !strcmp(type, "turn_recovery")))
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    if (admission) {
        admission->committed = committed == 0;
        if (!committed) admission->sequence = seq;
    }
    /* Goal revisions follow durable engine commits, including a failed repaint. */
    bool updates_goal_work = goal_work_attributed &&
        snag_string_in(type, "response_started response_completed response_failed "
                            "response_interrupted turn_completed turn_completed_silent "
                            "turn_interrupted turn_failed");
    if (!committed && (!strncmp(type, "goal_", 5u) || updates_goal_work ||
            (!strcmp(type, "turn_started") && app->session.active_goal)))
        app->ui.goal_set_revision = seq;
    if (!committed && observes_route) {
        completed_route.seq = seq;
        app->ui.last_completed_response = completed_route;
    }
    if (!committed && voice_event) snag_app_voice_event(app, type, voice_event);
    json_decref(voice_event);
    if (!committed && accounting) context_observe(app, type, accounting);
    json_decref(accounting);
    if (committed < 0) return -1;
    if (!strcmp(type, "context_rebased")) app->prompt_context.valid = false;
    if (view_request[0]) {
        /* Receipt publication follows fsync/reducer admission. A disconnected
         * frontend never changes a successfully committed input into failure. */
        (void)snag_ui_view_result(&app->ui, view_request, "committed", seq, type);
        if (direct) app->ui.view_request[0] = '\0';
    }
    /* Present committed goal state before any notice can redraw the composer. */
    if (previous_goal_status != snag_goals_status(&app->session) && app->ui.opened &&
        snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SPINNERS,
                                   .data.value = prompt_spinner_states(app)}) < 0)
        return snag_errorf(error, error_size, "goal prompt state could not be displayed");
    if (snag_string_in(type, "steering_added future_turn_queued future_turn_edited"))
        ++app->input_generation;
    /* Chunk durability must not insert debug notices inside the public text. */
    if (private_irc || !strcmp(type, "response_output")) return 0;
    if (present_committed_event(app, type, seq, error, error_size) < 0) return -1;
#if SNAJPAGENT_VM
    /* Finish due upkeep after the close and its projection, before an owner
     * pump can advertise the next idle input boundary. */
    if (checkpoint_after_close) {
        bool tail_current = app->direct_tail.input_seq &&
            direct_tail_current(&app->direct_tail, &app->session);
        if (snag_session_checkpoint_after_turn(&app->session) && tail_current)
            app->direct_tail.bound = direct_tail_bound(&app->session);
    }
#endif
    /* Accounting and its display projection are adopted before repainting. */
    if (app->ui.opened &&
        snag_string_in(
            type, "response_started response_completed compaction_completed context_rebased") &&
        set_input_prompt(app, app->session.active_turn) < 0)
        return snag_errorf(error, error_size, "context prompt could not be updated");
    if (strcmp(type, "turn_failed") == 0 && snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE)
        return app_warning(app, app->session.goal_policy_handoff
            ? "Goal held after a provider policy stop; see /goal for status."
            : app->session.policy_stopped
                ? "Provider policy stopped this turn; it cannot be retried."
                : "turn failed; try /retry to continue");
    return 0;
}
int
snag_app_commit_event(
    struct app_state *app, const char *type, json_t *data, char *error, size_t error_size)
{
    return commit_event_with_request(app, type, data, NULL, 0u, NULL, error, error_size);
}

int
snag_app_commit_private_irc(struct app_state *app, const struct snag_irc_event *event,
    uint64_t *sequence)
{
    struct snag_app_admission admission = {0};
    int rc = commit_event_with_request(app, "irc_event_v2", snag_irc_event_data(event), NULL,
        0u, &admission, NULL, 0u);
    *sequence = admission.sequence;
    return rc;
}
#define commit_event snag_app_commit_event

int
snag_app_commit_goal_pause(struct app_state *app, json_t *data, uint64_t generation,
    struct snag_app_admission *admission, char *error, size_t error_size)
{
    return commit_event_with_request(app, "goal_paused", data, NULL, generation, admission,
        error, error_size);
}

int
snag_app_queue_arm(struct app_state *app, bool armed)
{
    char error[256] = {0};
    armed = armed && app->session.pending_queue_count != 0u;
    if (app->session.queue_armed != armed &&
        commit_event(app, "future_queue_state", json_pack("{s:b}", "armed", armed), error,
            sizeof(error)) < 0) {
        (void)app_error(app, error);
        return -1;
    }
    return 0;
}

static void
view_control_requested(struct app_state *app, unsigned int control)
{
#if SNAJPAGENT_VM
    if (app->view_terminal && app->view_terminal->dispatching)
        app->view_terminal->controls |= control;
    if (app->view_command) app->view_controls |= control;
#else
    (void)app;
    (void)control;
#endif
}

static int
request_control(struct app_state *app, unsigned int control, const char *name)
{
    char error[256] = {0};
    if (app->session.pending_controls & control) {
        view_control_requested(app, control);
        return app_textf(app, SNAG_UI_HOST, "%s already pending or applying", name);
    }
    if (commit_event(app, "control_requested", json_pack("{s:i}", "control", (int)control), error,
            sizeof(error)) < 0)
        return app_error(app, error), -1;
    view_control_requested(app, control);
    if (!app->applying_controls) app->control_requested = true;
    return app_textf(
        app, SNAG_UI_HOST, "%s accepted; applying at the next safe request boundary", name);
}

/* Consume exactly the parts admitted to this input, even if presentation fails
 * after durable append. Parts added while auth/I/O ran remain in the composer. */
static int
commit_input(struct app_state *app, const char *type, json_t *data, const json_t *content,
    char *error, size_t error_size)
{
    json_t *remaining = app->draft_content ? json_array() : NULL;
    if (app->draft_content && !remaining) {
        json_decref(data);
        return -1;
    }
    for (size_t i = 0; i < json_array_size(app->draft_content); ++i) {
        json_t *part = json_array_get(app->draft_content, i);
        bool accepted = false;
        for (size_t j = 0; j < json_array_size(content); ++j)
            if (json_equal(part, json_array_get(content, j))) {
                accepted = true;
                break;
            }
        if (!accepted && json_array_append(remaining, part) < 0) {
            json_decref(remaining);
            json_decref(data);
            return -1;
        }
    }
    if (content && snag_json_set_new(data, "content", json_incref((json_t *)content)) < 0) {
        json_decref(data);
        json_decref(remaining);
        return -1;
    }
    const char *request =
        snag_string_in(type, "input_received steering_added future_turn_queued future_turn_edited")
            ? app->ui.view_request
            : NULL;
    uint64_t before = app->session.next_seq;
    uint64_t generation = app->managed_initial_sha256 ? app->ui.input_attachment : 0u;
    int rc =
        commit_event_with_request(app, type, data, request, generation, NULL, error, error_size);
    if (app->session.next_seq != before) {
        json_decref(app->draft_content);
        app->draft_content = remaining;
        remaining = NULL;
        if (!json_array_size(app->draft_content)) {
            json_decref(app->draft_content);
            app->draft_content = NULL;
        }
    }
    json_decref(remaining);
    return rc;
}

static int
discard_model_input(struct app_state *app)
{
    json_decref(app->draft_content);
    app->draft_content = NULL;
    if (snag_ui_view_result(&app->ui, app->ui.view_request, "discarded",
            app->session.next_seq - 1u, "model none") < 0)
        return -1;
    return app_textf(app, SNAG_UI_HOST, "input discarded: model none");
}

static int
render_queue(struct app_state *app)
{
    if (app->session.pending_queue_count == 0u) {
        return snag_app_report(app, SNAG_UI_WARNING, "future-turn queue is empty");
    }
    for (size_t i = 0; i < app->session.pending_queue_count; ++i) {
        char label[64];
        (void)snprintf(label, sizeof(label), "%zu %.8s%s › ", i + 1u,
            app->session.pending_queue[i].queue_id,
            app->session.pending_queue[i].read_only ? " /ro" : "");
        const char *text = app->session.pending_queue[i].text;
        int rc = app->command_report ? app_reportf(app, "%s%s", label, text)
                                     : snag_ui_submitted(&app->ui, label, text, false);
        if (rc < 0) return -1;
    }
    return 0;
}

static bool
context_meter_matches(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const char *effort)
{
    char hash[SNAG_SHA256_HEX_LEN + 1u];
    if (!provider || !model || !effort) return false;
    provider_capacity_source_sha256(provider, model, hash);
    if (!snag_input_observation_matches(
            &app->session.context_meter, provider->name, model, effort, hash,
            app->session.compact_id))
        return false;
    struct snag_auth_tokens tokens = {0};
    char scope[SNAG_SHA256_HEX_LEN + 1u];
    char error[256] = {0};
    bool matches = false;

#ifndef SNAJPAGENT_TEST_FIXTURE
    if (snag_auth_load(app->store.root_fd, provider, &tokens, error, sizeof(error)) < 0) goto out;
#else
    (void)error;
#endif
    if (snag_context_continuation_scope(provider, model, &tokens.credential, scope) == 0)
        matches = snag_context_input_scope_matches(&app->session, scope);
#ifndef SNAJPAGENT_TEST_FIXTURE
out:
#endif
    snag_auth_clear(&tokens);
    return matches;
}

bool
snag_app_measured_input(struct app_state *app, uint64_t *tokens)
{
    if (!context_meter_matches(app, app->turn_provider, app->turn_model, app->turn_effort))
        return false;
    *tokens = app->session.context_meter.input_tokens;
    return true;
}

static bool
context_anchor_matches(const struct app_state *app,
    const struct snag_provider_config *provider, const char *model, const char *effort,
    const struct snag_context_projection *projection)
{
    char source[SNAG_SHA256_HEX_LEN + 1u];
    provider_capacity_source_sha256(provider, model, source);
    return snag_input_observation_matches(&projection->display_anchor,
        provider->name, model, effort, source, app->session.compact_id);
}

static struct snag_token_calibration
context_calibration(const struct app_state *app,
    const struct snag_provider_config *provider, const char *model, const char *effort)
{
    struct snag_token_calibration sample = snag_model_calibration(&app->model_cache,
        provider, snag_provider_catalog_protocol(provider), model);
    if (app->calibration_binding.valid) {
        char source[SNAG_SHA256_HEX_LEN + 1u];
        provider_capacity_source_sha256(provider, model, source);
        if (snag_input_observation_matches(&app->calibration_binding,
                provider->name, model, effort, source, "") &&
            app->context_calibration.samples > sample.samples)
            return app->context_calibration;
    }
    return sample;
}

struct snag_execution_config
snag_app_execution_config(const struct app_state *app)
{
    struct snag_execution_config execution = {
        .default_yield_ms = app->session.default_yield_ms,
        .max_wait_ms = app->session.max_wait_ms,
        .max_parallel_commands = app->session.max_parallel_commands,
        .default_timeout_ms = app->session.default_timeout_ms,
        .max_timeout_ms = app->session.max_timeout_ms,
        .tool_output_bytes = app->session.tool_output_bytes,
        .output_cache_bytes = app->session.output_cache_bytes};
    if (app->turn_provider)
        execution.token_calibration = context_calibration(app, app->turn_provider,
            app->turn_model, app->turn_effort);
    return execution;
}

uint64_t
snag_app_context_estimate(const struct app_state *app,
    const struct snag_provider_config *provider, const char *model, const char *effort,
    const struct snag_context_projection *projection)
{
    bool anchored = context_anchor_matches(app, provider, model, effort, projection);
    size_t bytes = anchored ? projection->display_bytes : projection->display_plain_bytes;
    uint64_t tokens = snag_token_estimate(bytes,
        context_calibration(app, provider, model, effort));
    if (!anchored) return tokens;
    return tokens > UINT64_MAX - projection->display_tokens
               ? UINT64_MAX
               : projection->display_tokens + tokens;
}

void
snag_app_context_sample_prepare(struct app_state *app,
    const struct snag_context_projection *projection)
{
    app->request_calibration_bytes = 0u;
    /* Opaque state and vision tokens have no text-byte interpretation. Even a
     * measured prefix includes output/hidden reasoning that may not be replayed. */
    if (snag_media_request_has_images(projection->create_request.value)) return;
    if (projection->display_plain_bytes == projection->model_input.bytes)
        app->request_calibration_bytes = projection->display_plain_bytes;
}

static void
context_learn(struct app_state *app, uint64_t tokens)
{
    if (!app->request_calibration_bytes || !tokens) return;
    struct snag_token_calibration sample = context_calibration(app, app->turn_provider,
        app->turn_model, app->turn_effort);
    snag_token_calibration_add(&sample, app->request_calibration_bytes, tokens);
    app->context_calibration = sample;
    app->calibration_binding = app->prompt_context;
    app->calibration_binding.compact_id[0] = '\0';
    char error[256] = {0};
    if (snag_model_cache_learn(&app->store, &app->model_cache, app->turn_provider,
            snag_provider_catalog_protocol(app->turn_provider), app->turn_model,
            app->request_calibration_bytes, tokens, error, sizeof(error)) < 0)
        (void)app_warning(app, error[0] ? error : "context calibration could not be cached");
}

static void
context_observe(struct app_state *app, const char *type, const json_t *data)
{
    if (!strcmp(type, "response_started")) {
        app->prompt_context = app->session.active_accounting;
        const char *method = snag_json_string(data, "count_method");
        app->prompt_context_estimated = strcmp(method, "exact") != 0;
        if (!strcmp(method, "unknown"))
            app->prompt_context.input_tokens = app->request_context_estimate;
        app->prompt_context_output_bytes = 0u;
        app->prompt_context_output_tokens = 0u;
        app->prompt_context_output_known = false;
    } else {
        struct snag_response_usage usage;
        if (snag_response_usage_from_json(json_object_get(data, "usage"), &usage) < 0) return;
        if (usage.input_known || !app->prompt_context_estimated)
            context_learn(app, usage.input_known ? usage.input_tokens :
                app->prompt_context.input_tokens);
        if (usage.input_known) {
            app->prompt_context.input_tokens = usage.input_tokens;
            app->prompt_context_estimated = false;
        }
        if (!usage.output_known) app->prompt_context_estimated = true;
        app->prompt_context_output_known = usage.output_known;
        app->prompt_context_output_tokens = snag_response_usage_output_floor(&usage);
    }
}

static int
context_preview(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const char *effort, const struct snag_model_capacity *capacity)
{
    struct snag_context_projection projection = {0};
    struct snag_context_control control = {.preview = true,
        .irc_supervised = app->irc_supervised,
        .irc_compaction_disabled = snag_app_irc_compaction_disabled(app),
        .history_orientation = app->history_orientation,
        .goal_recovery_rebase = app->history_recovery_rebase,
        .mcp_tools = snag_mcp_tools(app->mcp)};
#if defined(__linux__) && SNAJPAGENT_VM
    snag_host_tool_context(app, &control, false);
#endif
    struct snag_input_observation input = {0};
    struct snag_auth_tokens tokens = {0};
    json_t *steering = snag_app_steering_snapshot(&app->session);
    char continuation_scope[SNAG_SHA256_HEX_LEN + 1u];
    char error[256] = {0};
    int rc = -1;

    if (snag_app_recover_cwd(app, error, sizeof(error)) < 0) goto out;
#ifndef SNAJPAGENT_TEST_FIXTURE
    if (snag_auth_load(app->store.root_fd, provider, &tokens, error, sizeof(error)) != 0)
        goto out;
#endif
    if (snag_context_continuation_scope(provider, model, &tokens.credential,
            continuation_scope) < 0)
        goto out;
    rc = snag_context_build(&app->session, model, effort, app->session.active_cycle + 1u,
        steering, capacity->max_output_tokens, capacity->max_output_tokens != 0u, app->config,
        continuation_scope, &app->turn_instructions, NULL, &projection, error,
        sizeof(error), &control);
    if (!rc && snag_strcpy(input.provider, sizeof(input.provider), provider->name) &&
        snag_strcpy(input.model, sizeof(input.model), model) &&
        snag_strcpy(input.effort, sizeof(input.effort), effort)) {
        provider_capacity_source_sha256(provider, model, input.provider_source_sha256);
        memcpy(input.compact_id, app->session.compact_id, sizeof(input.compact_id));
        input.model_input_bytes = projection.model_input.bytes;
        input.input_tokens =
            snag_app_context_estimate(app, provider, model, effort, &projection);
        input.valid = true;
        app->prompt_context = input;
        app->prompt_context_estimated = true;
        app->prompt_context_output_bytes = 0u;
        app->prompt_context_output_tokens = 0u;
        app->prompt_context_output_known = true;
    } else rc = -1;
out:
    snag_auth_clear(&tokens);
    snag_context_projection_free(&projection);
    json_decref(steering);
    return rc;
}

static int
format_context_meter(struct app_state *app, bool active, char meter[32u])
{
    const struct snag_provider_config *provider = active ? app->turn_provider : next_provider(app);
    const char *model = active ? app->turn_model : app->session.default_model;
    const char *effort =
        active ? app->turn_effort : snag_app_resolve_effort(app->session.default_effort);
    struct snag_model_capacity resolved;
    const struct snag_model_capacity *capacity = &app->turn_capacity;
    uint64_t used;
    uint64_t hard;
    unsigned int percent;
    int n;

    if (!snag_app_model_enabled(app)) {
        memcpy(meter, "-", sizeof("-"));
        return 0;
    }
    if (!active && app->session.turn_count == 0u && !app->session.last_user) {
        memcpy(meter, "0", sizeof("0"));
        return 0;
    }
    if (!provider || !model || !effort) return snag_errno(EINVAL);
    if (!active) {
        char error[256] = {0};

        if (snag_app_capacity_resolve(app, provider, model, &resolved, error, sizeof(error)) < 0) {
            /* Keep recovery commands available when a saved selection needs
             * catalog facts that are absent. Requests still resolve strictly. */
            memcpy(meter, "?", sizeof("?"));
            return 0;
        }
        capacity = &resolved;
    }
    if (!capacity->hard_input_known) {
        memcpy(meter, "?", sizeof("?"));
        return 0;
    }
    char hash[SNAG_SHA256_HEX_LEN + 1u];
    provider_capacity_source_sha256(provider, model, hash);
    if (!snag_input_observation_matches(
            &app->prompt_context, provider->name, model, effort, hash, app->session.compact_id) &&
        context_preview(app, provider, model, effort, capacity) < 0) {
        memcpy(meter, "?", sizeof("?"));
        return 0;
    }
    used = app->prompt_context.input_tokens;
    uint64_t output = app->prompt_context_output_tokens;
    if (!app->prompt_context_output_known) {
        uint64_t visible = snag_token_estimate(app->prompt_context_output_bytes,
            context_calibration(app, provider, model, effort));
        output = visible > UINT64_MAX - output ? UINT64_MAX : output + visible;
    }
    used = output > UINT64_MAX - used ? UINT64_MAX : used + output;
    hard = capacity->hard_input_tokens;
    if (used >= hard) {
        percent = 100u;
    } else {
        percent = (unsigned int)((used * 100u + hard - 1u) / hard);
    }
    bool estimated = app->prompt_context_estimated ||
                     (!app->prompt_context_output_known && app->prompt_context_output_bytes);
    n = snprintf(meter, 32u, "%s%u", estimated ? "~" : "", percent);
    if (n < 0 || n >= 32) return snag_errno(EOVERFLOW);
    return 0;
}

static void
prompt_hostname(char *hostname, size_t size)
{
    if (snag_hostname(hostname, size) < 0) (void)snag_strcpy(hostname, size, "localhost");
    hostname[size - 1u] = '\0';
    if (!snag_utf8_valid((const unsigned char *)hostname, strlen(hostname), true))
        (void)snag_strcpy(hostname, size, "localhost");
    for (size_t i = 0u; hostname[i]; ++i)
        if ((unsigned char)hostname[i] <= 0x20u || hostname[i] == 0x7f) hostname[i] = '_';
}

static int
render_prompt(struct app_state *app, bool active, const char *submitted)
{
    const struct snag_provider_config *provider =
        active || submitted ? app->turn_provider : next_provider(app);
    const char *model = active || submitted ? app->turn_model : app->session.default_model;
    const char *effort =
        active || submitted ? app->turn_effort
                            : snag_app_resolve_effort(app->session.default_effort);
    char hostname[256u], meter[32u], label[SNAG_TERM_LABEL_BYTES];
    char queue[64u] = "";
    const char *values[SNAG_PROMPT_HOUR];
    const char *spinners[SNAG_TERM_SPINNER_COUNT] = {app->config->prompt_spinner_goal,
        app->config->prompt_spinner_provider, app->config->prompt_spinner_tool};
    unsigned int states = prompt_spinner_states(app);
    unsigned int selected = submitted                                    ? 1u
                            : snag_ui_view(&app->ui) == SNAG_RENDER_CHAT ? 0u
                            : active                                     ? 2u
                                                                         : 1u;

    if (!snag_app_model_enabled(app)) model = "none";
    if (!model || (!provider && strcmp(model, "none")) || !effort ||
        format_context_meter(app, active || submitted, meter) < 0)
        return -1;
    if (!submitted)
        memcpy(app->prompt_context_value, meter, strlen(meter) + 1u);
    prompt_hostname(hostname, sizeof(hostname));
    values[0] = provider ? provider->name : "none";
    values[1] = model;
    values[2] = effort;
    values[3] = app->irc ? snag_irc_operator_nick(app->irc) : app->config->irc.operator_nick;
    values[4] = hostname;
    values[5] = meter;
    values[6] = selected == 0u ? "chat" : selected == 1u ? "rollout-idle" : "rollout-active";
    (void)snprintf(queue, sizeof(queue), "%zu", app->session.pending_queue_count);
    if (json_array_size(app->draft_content))
        snprintf(queue + strlen(queue), sizeof(queue) - strlen(queue), " [%zu attached]",
            json_array_size(app->draft_content));
    values[SNAG_PROMPT_QUEUE] = queue;
    values[SNAG_PROMPT_MODEL_NICK] =
        app->irc ? snag_irc_model_nick(app->irc) : app->config->irc.model_nick;
    values[SNAG_PROMPT_SESSION_NAME] = app->session.name ? app->session.name : "";
    if (!submitted && app->queue_edit_id[0]) {
        struct snag_buf out = {.max = SNAG_TERM_LABEL_BYTES};
        for (unsigned int i = 0u; i < SNAG_TERM_SPINNER_SLOTS; ++i)
            if (snag_buf_putc(&out, SNAG_TERM_SPINNER_MARKER_BASE + i) < 0) goto fail;
        if (snag_buf_printf(&out, "%3s%% edit %zu ›", meter, app->queue_edit_number) < 0) goto fail;
        if (!out.len || snag_buf_putc(&out, ' ') < 0 || snag_buf_terminate(&out) < 0) goto fail;
        memcpy(label, out.data, out.len + 1u);
        snag_buf_free(&out);
        return snag_ui_prompt(
            &app->ui, active, label, spinners, app->config->prompt_spinner_per_second, states);
    fail:
        snag_buf_free(&out);
        return -1;
    }
    return snag_ui_composer(&app->ui, active, app->config->prompt, values, selected, spinners,
        app->config->prompt_spinner_per_second, states, submitted);
}

static int
set_input_prompt(struct app_state *app, bool active)
{
    return render_prompt(app, active, NULL);
}

int
snag_app_context_progress(void *opaque, size_t output_bytes)
{
    struct app_state *app = opaque;
    app->prompt_context_output_bytes = output_bytes;
    if (!app->ui.opened) return 0;
    char value[32u];
    if (format_context_meter(app, app->session.active_turn, value) < 0) return -1;
    return strcmp(value, app->prompt_context_value)
               ? set_input_prompt(app, app->session.active_turn)
               : 0;
}

int
snag_app_context_refresh(struct app_state *app)
{
    app->prompt_context.valid = false;
    return app->ui.opened ? set_input_prompt(app, app->session.active_turn) : 0;
}

static int
ensure_turn_prompt(struct app_state *app)
{
    /* A pending provider request is already a future steering target. Show
     * the composer once per turn; automatic response boundaries never hide it. */
    if (!app->session.active_turn || app->turn_prompt_seen) return 0;
    if (set_input_prompt(app, true) < 0) return -1;
    app->turn_prompt_seen = true;
    return 0;
}

static int
validate_prompt_values(struct snag_ui *ui, const struct snag_config *config,
    const struct snag_provider_config *provider, const char *model, const char *effort,
    const char *session_name)
{
    char hostname[256u];
    const char *values[SNAG_PROMPT_FIELD_COUNT];
    const char *spinners[SNAG_TERM_SPINNER_COUNT] = {
        config->prompt_spinner_goal, config->prompt_spinner_provider, config->prompt_spinner_tool};
    char label[SNAG_TERM_LABEL_BYTES];
    int rc = -1;

    if (!model || (!provider && strcmp(model, "none")) || !effort) return -1;
    prompt_hostname(hostname, sizeof(hostname));
    values[0] = provider ? provider->name : "none";
    values[1] = model;
    values[2] = effort;
    values[3] = config->irc.operator_nick;
    values[4] = hostname;
    values[5] = "100";
    values[SNAG_PROMPT_MODEL_NICK] = config->irc.model_nick;
    values[SNAG_PROMPT_SESSION_NAME] = session_name ? session_name : "";
    values[SNAG_PROMPT_HOUR] = "23";
    values[SNAG_PROMPT_MINUTE] = "59";
    values[SNAG_PROMPT_SECOND] = "60";
    for (unsigned int full = 0u; full < 2u; ++full) {
        values[SNAG_PROMPT_QUEUE] = full ? "999" : "0";
        for (unsigned int mode = 0u; mode < 3u; ++mode) {
            values[6] = mode == 0u ? "chat" : mode == 1u ? "rollout-idle" : "rollout-active";
            if (snag_config_prompt_expand(config->prompt, mode, values,
                    SNAG_TERM_SPINNER_MARKER_BASE, label, sizeof(label)) < 0 ||
                snag_ui_validate_prompt(ui, label, spinners, config->prompt_spinner_per_second) < 0)
                goto out;
        }
    }
    rc = 0;
out:
    return rc;
}

static int
validate_prompt_candidate(
    struct app_state *app, const struct snag_config *config, const char *session_name)
{
    const struct snag_provider_config *provider = snag_config_provider(
        config, app->session.default_provider[0] ? app->session.default_provider : NULL);

    return validate_prompt_values(&app->ui, config, provider, app->session.default_model,
        snag_app_resolve_effort(app->session.default_effort), session_name);
}

static unsigned int
prompt_spinner_states(const struct app_state *app)
{
    bool tool = app->tool_active || snag_tools_busy();
    return (snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE ?
               1u << SNAG_TERM_SPINNER_GOAL : 0u) |
           (app->provider_active && !tool ? 1u << SNAG_TERM_SPINNER_PROVIDER : 0u) |
           (tool ? 1u << SNAG_TERM_SPINNER_TOOL : 0u);
}

int
snag_app_request_ready(void *opaque)
{
    struct app_state *app = opaque;

    if (!app->session.active_turn || !app->session.response_open) return 0;
    app->provider_request_ready = true;
    return 0;
}

int
snag_app_provider_activity(struct app_state *app, bool active)
{
    int saved_errno = errno;
    app->provider_active = active;
    int rc = app->ui.opened
                 ? snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SPINNERS,
                                              .data.value = prompt_spinner_states(app)})
                 : 0;
    if (rc == 0) errno = saved_errno;
    return rc;
}

static int
tick_irc(struct app_state *app, char *error, size_t error_size)
{
    uint64_t revision = snag_irc_routing_revision(app->irc);

    if (snag_irc_tick(app->irc, 0, error, error_size) < 0 || snag_app_sync_destinations(app) < 0) {
#if defined(__linux__) && SNAJPAGENT_VM
        if (snag_app_owner_activation_held(app)) {
            retire_managed_irc(app);
            app->networked = false;
            snag_app_irc_fence(app);
        }
#endif
        return -1;
    }
    if (snag_app_owner_activation_held(app)) return 0;
    if (revision != snag_irc_routing_revision(app->irc)) {
        if (snag_app_irc_snapshot(app, "topology", error, error_size) < 0) return -1;
    }
    if (snag_app_irc_sleeping(app, error, error_size) < 0) return -1;
    if (!snag_irc_identity_changed(app->irc)) return 0;
    const char *operator_nick = snag_irc_operator_nick(app->irc);
    if (operator_nick && strcmp(app->config->irc.operator_nick, operator_nick)) {
        if (!snag_strcpy(app->config->irc.operator_nick, sizeof(app->config->irc.operator_nick),
                operator_nick))
            return -1;
        app->config->irc.operator_nick_implicit = false;
    }
    if (snag_app_irc_snapshot(app, "nick", error, error_size) < 0) return -1;
    if (snag_app_save_resume_options(app, error, error_size) < 0) return -1;
    if (!app->ui.opened || !app->ui.prompt_wanted) return 0;
    return set_input_prompt(app, app->ui.active);
}

static struct snag_queued_turn *
queued_by_id(struct app_state *app, const char *queue_id)
{
    for (size_t i = 0; i < app->session.pending_queue_count; ++i)
        if (strcmp(app->session.pending_queue[i].queue_id, queue_id) == 0)
            return &app->session.pending_queue[i];
    return NULL;
}

static int
begin_queue_edit(struct app_state *app, size_t number, bool active, char *error, size_t error_size)
{
    struct snag_queued_turn *queued;
    int draft_rc;

    if (number == 0u || number > app->session.pending_queue_count) {
        snag_errorf(error, error_size, "queue item %zu does not exist", number);
        return 1;
    }
    queued = &app->session.pending_queue[number - 1u];
    /* Arming appends an event and swaps the staged session into place. Read the
     * old queue entry before that commit invalidates its text pointer. */
    struct snag_buf draft = {.max = SNAG_MAX_QUEUED_TEXT + 8u};
    draft_rc = snag_buf_printf(&draft, "%s%s",
        queued->read_only        ? "/ro "
        : queued->text[0] == '/' ? "/"
                                 : "",
        queued->text);
    if (draft_rc == 0) draft_rc = snag_buf_terminate(&draft);
    if (draft_rc < 0) {
        snag_buf_free(&draft);
        return snag_errorf(error, error_size, "queue editor could not be displayed");
    }
    memcpy(app->queue_edit_id, queued->queue_id, sizeof(app->queue_edit_id));
    app->queue_edit_number = number;
    app->queue_edit_was_armed = app->session.queue_armed;
    if (snag_app_queue_arm(app, false) < 0) {
        app->queue_edit_id[0] = '\0';
        app->queue_edit_number = 0u;
        app->queue_edit_was_armed = false;
        snag_buf_free(&draft);
        return -1;
    }
    if (draft_rc == 0 && set_input_prompt(app, active) == 0)
        draft_rc = snag_ui_send(
            &app->ui, (struct snag_ui_command){.kind = SNAG_UI_DRAFT, .text = (char *)draft.data});
    else
        draft_rc = -1;
    snag_buf_free(&draft);
    if (draft_rc < 0) {
        if (snag_app_queue_arm(app, app->queue_edit_was_armed) < 0) return -1;
        app->queue_edit_id[0] = '\0';
        app->queue_edit_number = 0u;
        app->queue_edit_was_armed = false;
        return snag_errorf(error, error_size, "queue editor could not be displayed");
    }
    return 0;
}

static const char *
read_only_refusal(const struct app_state *app, bool read_only)
{
#if SNAJPAGENT_VM
    if (app->managed_direct && read_only)
        return "Read-only prompts are unavailable when you start on Codex subscription.";
#else
    (void)app;
    (void)read_only;
#endif
    return NULL;
}

static int
finish_queue_edit(
    struct app_state *app, const char *text, bool active, char *error, size_t error_size)
{
    struct snag_queued_turn *queued;
    const char *original = text;
    bool read_only;
    size_t len;
    bool restore_armed = app->queue_edit_was_armed;
    int rc = 0;

    text = snag_prompt_parse(text, &read_only);
    len = strlen(text);

    queued = queued_by_id(app, app->queue_edit_id);
    if (!queued) {
        snag_errorf(error, error_size, "the queued turn being edited no longer exists");
        (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
        error[0] = '\0';
        rc = 1;
        goto clear;
    }
    const char *refusal = read_only_refusal(app, read_only);
    if (!refusal && (!len || len > SNAG_MAX_QUEUED_TEXT ||
            !snag_utf8_valid((const unsigned char *)text, len, true)))
        refusal = "queued text must be nonempty valid UTF-8 within 256 KiB";
    if (refusal) {
        snag_errorf(error, error_size, "%s", refusal);
        (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
        error[0] = '\0';
        if (set_input_prompt(app, active) < 0 || snag_ui_restore_input(&app->ui, original) < 0)
            return -1;
        return 1;
    }
    if (commit_event(app, "future_turn_edited",
            json_pack("{s:b,s:b,s:s,s:s}", "armed", restore_armed && app->session.active_turn,
                "read_only", read_only, "queue_id", queued->queue_id, "text", text),
            error, error_size) < 0) {
        if (set_input_prompt(app, active) == 0) (void)snag_ui_restore_input(&app->ui, original);
        return -1;
    }
    if (snag_ui_submitted(&app->ui, app->ui.label, original, false) < 0)
        return snag_errorf(error, error_size, "edited turn acknowledgement could not be rendered");
clear:
    app->queue_edit_id[0] = '\0';
    app->queue_edit_number = 0u;
    app->queue_edit_was_armed = false;
    if (set_input_prompt(app, active) < 0) return -1;
    return rc;
}
struct voice_steering_lookup {
    const char *id;
    const char *text;
    bool found;
    bool conflict;
};

static int
voice_steering_find(void *opaque, const struct snag_session *session, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t size)
{
    (void)session;
    (void)seq;
    (void)error;
    (void)size;
    struct voice_steering_lookup *lookup = opaque;
    const char *id = snag_json_string(data, "steering_id");
    if (!strcmp(type, "steering_added") && id && !strcmp(id, lookup->id)) {
        lookup->found = true;
        const char *text = snag_json_string(data, "text");
        lookup->conflict = !text || strcmp(text, lookup->text);
    }
    return 0;
}

int
snag_app_voice_submit(struct app_state *app, const json_t *source, const char *target,
    char id[SNAG_ID_HEX_LEN + 1u], json_t **result, char *error, size_t size)
{
    struct snag_buf prompt = {.max = SNAG_MAX_STEERING_TEXT};
    *result = NULL;
    id[0] = '\0';
    if (!snag_app_model_enabled(app)) {
        *result = snag_tool_result_terminal(true, "Input discarded: model none.");
        return *result ? 0 : -1;
    }
    if (!target || (strcmp(target, "queue") && (!app->session.active_turn ||
                                                   strcmp(target, app->session.active_turn_id)))) {
        *result = snag_tool_result_terminal(
            false, "Target turn is no longer active; input not submitted.");
        return *result ? 0 : -1;
    }
    if (snag_session_voice_prompt(source, &prompt, error, size) < 0) {
        snag_buf_free(&prompt);
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    if (!strcmp(target, "queue")) {
        bool duplicate = false;
        int rc = snag_session_voice_queue(&app->session, source, id, &duplicate, error, size);
        snag_buf_free(&prompt);
        if (rc < 0) return -1;
        json_t *state = NULL;
        if (snag_session_voice_status(&app->session, id, &state, error, size) < 0) return -1;
        if (!strcmp(snag_json_string(state, "status"), "queued") &&
            snag_app_queue_arm(app, true) < 0) {
            json_decref(state);
            return -1;
        }
        *result = snag_tool_result_terminal(true, snag_json_string(state, "text"));
        json_decref(state);
        return *result ? 0 : -1;
    }
    json_t *identity = json_pack("{s:s,s:s,s:s,s:s}", "kind", "voice_steering", "connection_id",
        snag_json_string(source, "connection_id"), "input_id", snag_json_string(source, "input_id"),
        "turn_id", target);
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    int rc =
        identity ? snag_json_digest_bounded(identity, SNAG_MAX_STEERING_TEXT, digest, NULL) : -1;
    json_decref(identity);
    if (rc < 0) {
        snag_buf_free(&prompt);
        return -1;
    }
    memcpy(id, digest, SNAG_ID_HEX_LEN);
    id[SNAG_ID_HEX_LEN] = '\0';
    struct voice_steering_lookup lookup = {.id = id, .text = (const char *)prompt.data};
    rc = snag_session_each_event(&app->session, voice_steering_find, &lookup, error, size);
    if (!rc && !lookup.found) {
        /* An unrelated keyboard draft's receipt time is not voice provenance. */
        uint64_t received = app->ui.input_received_ms;
        app->ui.input_received_ms = 0u;
        rc = commit_event(app, "steering_added",
            snag_app_steering_added_data(target, id, (const char *)prompt.data), error, size);
        app->ui.input_received_ms = received;
    }
    if (rc < 0) {
        snag_buf_free(&prompt);
        return -1;
    }
    if (lookup.conflict) {
        snag_buf_free(&prompt);
        *result = snag_tool_result_terminal(false,
            "Voice input identity already has different accepted steering; nothing changed.");
        return *result ? 0 : -1;
    }
    if (!lookup.found && !app->session.steering_deferred && !app->session.active_compact_id[0]) {
        app->steering_requested = true;
    }
    /* Echo the committed input once, independently of hidden tool rows. The
     * existing draft and its receipt time do not belong to this voice input. */
    bool display_failed = !lookup.found &&
        snag_ui_submitted(&app->ui, "Voice steer saved › ", (const char *)prompt.data, false) < 0;
    snag_buf_free(&prompt);
    const char *text = display_failed
                           ? "Steering was saved, but its rollout echo could not be displayed."
                       : lookup.found ? "Steering was already accepted."
                       : app->steering_requested
                           ? "Steering accepted for the active turn."
                           : "Steering saved for the next permitted boundary.";
    *result = snag_tool_result_terminal(true, text);
    return *result ? 0 : -1;
}

int
snag_app_voice_interrupt(
    struct app_state *app, const char *turn, json_t **result, char *error, size_t size)
{
    *result = NULL;
    if (!turn || !app->session.active_turn || strcmp(turn, app->session.active_turn_id)) {
        *result = snag_tool_result_terminal(
            false, "Target turn is no longer active; nothing interrupted.");
        return *result ? 0 : -1;
    }
    if (!app->session.cancel_requested && commit_event(app, "turn_cancel_requested",
                                              json_pack("{s:s}", "turn_id", turn), error, size) < 0)
        return -1;
    app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    *result = snag_tool_result_terminal(true, "Turn cancellation requested.");
    return *result ? 0 : -1;
}

static bool
terminal_composer_input(const struct snag_ui *ui)
{
    /* The VM can forward a native editor action over SV/1. Plain semantic
     * submissions have their own drafts and cannot finish a terminal edit. */
    return !ui->input_interface || ui->input_captured;
}

static int
queue_future_turn(struct app_state *app, const char *text, bool arm, uint64_t generation,
    char *error, size_t error_size)
{
    if (!snag_app_model_enabled(app)) return discard_model_input(app);
    char queue_id[SNAG_ID_HEX_LEN + 1u];
    bool read_only;
    const char *queued_text = snag_prompt_parse(text, &read_only);
    const char *refusal = read_only_refusal(app, read_only);
    size_t len;
    if (refusal) {
        (void)snag_fail(error, error_size, EINVAL, "%s", refusal);
        return 1;
    }
    if (text[0] == '/' && !read_only) {
        if (text[1] != '/') {
            (void)snag_fail(error, error_size, EINVAL,
                "queued text starting with / must use // for a literal slash");
            return 1;
        }
    }
    len = strlen(queued_text);
    if (!len || len > SNAG_MAX_QUEUED_TEXT ||
        !snag_utf8_valid((const unsigned char *)queued_text, len, true)) {
        (void)snag_fail(
            error, error_size, EINVAL, "queued text must be nonempty valid UTF-8 within 256 KiB");
        return 1;
    }
    if (snag_random_id(queue_id) < 0)
        return snag_errorf(error, error_size, "cryptographic queue id generation failed");
    /* A semantic Queue may follow a paused entry even while another turn runs. */
    if (generation && (app->session.pending_queue_count || app->automatic_work_held ||
            app->interrupt_requested || app->queue_edit_id[0])) {
        arm = false;
    }
    json_t *data = json_pack("{s:b,s:b,s:s,s:s,s:s}", "armed", arm || app->session.queue_armed,
        "read_only", read_only, "queue_id", queue_id, "text", queued_text, "while_turn_id",
        app->session.active_turn_id);
    int rc = generation ? commit_event_with_request(app, "future_turn_queued", data,
        app->ui.view_request, generation, NULL, error, error_size) :
        commit_input(app, "future_turn_queued", data, app->draft_content, error, error_size);
    if (rc < 0) return -1;
    if (snag_ui_submitted(&app->ui, "queued (/next or /q c) › ", text, false) < 0)
        return snag_errorf(error, error_size, "queued turn acknowledgement could not be rendered");
    return 0;
}

static int
queue_input(struct app_state *app, const char *line, bool active)
{
    char error[256] = {0};
    uint64_t generation = app->managed_owner && !terminal_composer_input(&app->ui) ?
        app->ui.input_attachment : 0u;
    int rc = queue_future_turn(app, line, active, generation, error, sizeof(error));
    if (rc) {
        const char *message = error[0] ? error : "queue input was not admitted";
        (void)app_error(app, message);
        if (snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u, message) < 0)
            return -1;
    }
    if (set_input_prompt(app, active) < 0) return -1;
    if (rc && terminal_composer_input(&app->ui) && snag_ui_restore_input(&app->ui, line) < 0)
        return -1;
    return rc;
}

int
snag_app_goal_resume_input(struct app_state *app, bool active, char *error, size_t size)
{
    const char *text = "Resume work on the goals made active by this /goal resume command. "
        "This is explicit operator direction; use the complete goal/state list in the host "
        "snapshot and choose useful work. Other paused or blocked goals retain their stops.";
    if (active && app->session.active_turn) {
        char id[SNAG_ID_HEX_LEN + 1u];
        if (snag_random_id(id) < 0) return -1;
        return commit_input(app, "steering_added",
            snag_app_steering_added_data(app->session.active_turn_id, id, text), NULL, error, size);
    }
    if (app->session.pending_input)
        return queue_future_turn(app, text, true, 0u, error, size);
    return commit_input(app, "input_received", snag_app_input_received_data(app, text, false,
        false), NULL, error, size);
}

static int
remove_queued_turns(struct app_state *app, size_t index, bool all, char *error, size_t error_size)
{
    json_t *ids;
    size_t matches;

    if (app->session.pending_queue_count == 0u ||
        (!all && index >= app->session.pending_queue_count)) {
        snag_errorf(error, error_size, "future-turn queue is empty");
        return 1;
    }
    matches = all ? app->session.pending_queue_count : 1u;
    ids = json_array();
    if (ids)
        for (size_t i = 0u; i < matches; ++i)
            if (json_array_append_new(
                    ids, json_string(app->session.pending_queue[all ? i : index].queue_id)) < 0) {
                json_decref(ids);
                ids = NULL;
                break;
            }
    if (commit_event(app, "future_turn_cancelled",
            ids ? json_pack("{s:o,s:s}", "queue_ids", ids, "reason", "user") : NULL, error,
            error_size) < 0)
        return -1;
    {
        char message[96];
        (void)snprintf(message, sizeof(message), "%zu future turn%s cancelled", matches,
            matches == 1u ? "" : "s");
        return app_warning(app, message);
    }
}

static int
handle_queue_command(struct app_state *app, const char *line, bool active, bool *handled,
    char *error, size_t error_size)
{
    enum queue_command_kind kind;
    const char *argument;
    size_t number = 0u;

    *handled = true;
    if (snag_string_in(line, "/queue /q")) {
        argument = "";
    } else if (strncmp(line, "/queue ", 7u) == 0) {
        argument = line + 7u;
    } else if (strncmp(line, "/q ", 3u) == 0) {
        argument = line + 3u;
    } else {
        *handled = false;
        return 0;
    }
    if (snag_app_parse_queue_argument(argument, &kind, &number) < 0) {
        snag_errorf(
            error, error_size, "queue action expects clear, pop, N delete, Nd, N edit, or Ne");
        return 1;
    }
    switch (kind) {
    case QUEUE_COMMAND_LIST:
        return render_queue(app);
    case QUEUE_COMMAND_ADD:
        return queue_future_turn(app, argument, active, 0u, error, error_size);
    case QUEUE_COMMAND_DELETE:
        if (number == 0u || number > app->session.pending_queue_count) {
            snag_errorf(error, error_size, "queue item %zu does not exist", number);
            return 1;
        }
        return remove_queued_turns(app, number - 1u, false, error, error_size);
    case QUEUE_COMMAND_EDIT:
        return begin_queue_edit(app, number, active, error, error_size);
    case QUEUE_COMMAND_CLEAR:
        return remove_queued_turns(app, 0u, true, error, error_size);
    case QUEUE_COMMAND_POP:
        if (app->session.pending_queue_count == 0u) {
            snag_errorf(error, error_size, "future-turn queue is empty");
            return 1;
        }
        return remove_queued_turns(
            app, app->session.pending_queue_count - 1u, false, error, error_size);
    }
    return snag_errno(EINVAL);
}

static int
append_capacity_value(struct snag_buf *text, const char *name, bool known, uint64_t value)
{
    return known ? snag_buf_printf(text, " · %s=%llu", name, (unsigned long long)value)
                 : snag_buf_printf(text, " · %s=unknown", name);
}

static int
append_advertised_capacity(struct snag_buf *text, const json_t *model)
{
    static const struct {
        const char *key;
        const char *name;
    } fields[] = {{"context_window_tokens", "context"},
        {"max_context_window_tokens", "max-context"},
        {"input_context_window_tokens", "input-context"}, {"max_input_tokens", "max-input"},
        {"max_output_tokens", "max-output"}, {"auto_compact_input_tokens", "auto-compact"},
        {"effective_context_window_percent", "effective-percent"}};
    const json_t *limits = model ? json_object_get(model, "limits") : NULL;

    if (!json_is_object(limits)) return 0;
    if (snag_buf_append(text, "\nadvertised", 11u) < 0) return -1;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        uint64_t value = 0u;
        bool known = snag_json_integer_u64((json_t *)limits, fields[i].key, &value) == 0;
        if (append_capacity_value(text, fields[i].name, known, value) < 0) return -1;
    }
    return 0;
}

static int
append_compact_threshold(struct snag_buf *text, const struct snag_provider_config *provider,
    const struct snag_model_capacity *capacity)
{
    const char *mode = provider->auto_compact_input_tokens == SNAG_CONFIG_COMPACT_AUTO
                           ? (capacity->hard_input_known ? "auto" : "auto fallback")
                           : (provider->auto_compact_input_tokens ? "fixed" : "off");

    return snag_buf_printf(text, " · compact=%llu (%s)",
        (unsigned long long)snag_model_compact_threshold(provider, capacity), mode);
}

static int
render_status(struct app_state *app)
{
    if (!snag_app_model_enabled(app))
        return app_reportf(app, "session: %s\nmodel: none\n"
            "Model-bound input is discarded; local controls and IRC remain available.\n",
            app->session.id);
    const char *id = app->session.id;
    const struct snag_provider_config *provider =
        app->session.active_turn ? app->turn_provider : next_provider(app);
    const char *model = app->session.active_turn ? app->turn_model : app->session.default_model;
    const char *effort = app->session.active_turn ? app->turn_effort : app->session.default_effort;
    struct snag_context_choice choice = app->session.turn_fallback_active
        ? app->session.turn_fallback_context
        : (struct snag_context_choice){app->session.context_mode, app->session.context_tokens};
    const struct snag_model_limit_config *configured = NULL;
    struct snag_model_limit_config configured_values;
    const struct snag_model_limit_config *rule_sources[3];
    const json_t *advertised = NULL;
    struct snag_model_capacity capacity;
    bool ceiling_selection_matches;
    bool ceiling_source_matches;
    char error[256] = {0};
    int rc = -1;

    if (!provider)
        return app_error(app, "selected provider is not present in the current configuration");
    if (snag_app_capacity_resolve(
            app, provider, model, &capacity, error, sizeof(error)) < 0)
        return app_error(app, error[0] ? error : "model capacity could not be resolved");
    if (snag_config_resolve_limits(app->config, provider->name, model,
            &configured_values, rule_sources))
        configured = &configured_values;
    ceiling_selection_matches =
        app->session.capacity_ceiling_valid &&
        strcmp(app->session.capacity_ceiling_provider, provider->name) == 0 &&
        strcmp(app->session.capacity_ceiling_model, model) == 0;
    ceiling_source_matches = ceiling_selection_matches &&
                             capacity_ceiling_matches(app, provider, model);
    if (capacity.source_bound)
        advertised = snag_model_metadata(&app->model_cache, provider, model);
    struct snag_buf text = {.max = 64u * 1024u};
    if (snag_buf_printf(&text,
            "session: %s\n"
            "name: %s\n"
            "state: %s\n"
            "tools: %s\n"
            "provider: %s\n"
            "model: %s\n"
            "effort: %s\n"
            "fast: %s\n"
            "automatic retry: %s (%s)\n"
            "fallback: %s%s\n"
            "cwd: %s\n"
            "turns: %llu\n"
            "queue: %zu%s\n"
            "goals: %zu (%s)\n"
            "timers: %zu\n"
            "verbosity: %u\n"
            "context: source=%s",
            id, app->session.name ? app->session.name : "-",
            app->session.active_turn ? "active" : "idle",
            app->session.active_read_only ? "read-only query" : "normal",
            provider->name, model, effort,
            snag_string_in(app->session.service_tier, "ultrafast")
                ? (snag_app_service_tier(app, provider, model) ? "ULTRA (ultrafast requested)"
                                                            : "ULTRA requested, not available")
            : snag_string_in(app->session.service_tier, "priority") ? "ON (priority requested)"
            : app->session.service_tier                             ? "OFF (standard requested)"
                                                                    : "OFF (provider default)",
            snag_app_retry_allowed(app) ? "ON" : "OFF",
            app->session.retry_auto ? "session override" : "configuration",
            snag_app_fallback_model(app),
            app->session.turn_fallback_active ? " (serving this API call)" : "", app->session.cwd,
            (unsigned long long)app->session.turn_count, app->session.pending_queue_count,
            app->session.pending_queue_count && !app->session.queue_armed ? " paused" : "",
            json_object_size(app->session.goals),
            snag_goal_status_name(snag_goals_status(&app->session)),
            json_object_size(app->session.timers),
            snag_ui_verbosity(&app->ui), snag_capacity_source_name(capacity.source)) < 0 ||
        append_capacity_value(
            &text, "hard-input", capacity.hard_input_known, capacity.hard_input_tokens) < 0 ||
        append_capacity_value(&text, "requested-output", capacity.max_output_tokens,
            capacity.max_output_tokens) < 0 ||
        append_compact_threshold(&text, provider, &capacity) < 0)
        goto out;
    if (choice.mode == SNAG_CONTEXT_MODE_TOKENS) {
        if (snag_buf_printf(&text, " · selection=tokens:%llu",
                (unsigned long long)choice.tokens) < 0)
            goto out;
    } else if (choice.mode == SNAG_CONTEXT_MODE_MAX &&
               snag_buf_printf(&text, " · selection=max") < 0)
        goto out;
    if (capacity.effective_context_window_percent &&
        snag_buf_printf(&text, " · effective=%u%%%s", capacity.effective_context_window_percent,
            capacity.effective_context_window_derived ? " (derived client policy)"
                                                      : " (advertised)") < 0)
        goto out;
    if (configured) {
        if (snag_buf_append(&text, "\nconfigured", 11u) < 0 ||
            append_capacity_value(&text, "context", configured->context_window_tokens,
                configured->context_window_tokens) < 0 ||
            append_capacity_value(&text, "max-input", configured->max_input_tokens,
                configured->max_input_tokens) < 0 ||
            append_capacity_value(&text, "max-output", configured->max_output_tokens,
                configured->max_output_tokens) < 0)
            goto out;
    }
    if (app->last_response_tier.seen &&
        snag_buf_printf(&text, "\nlast response tier: requested=%s · reported=%s",
            app->last_response_tier.requested[0] ? app->last_response_tier.requested
                                                 : "provider default",
            app->last_response_tier.reported[0] ? app->last_response_tier.reported
                                              : "not reported") < 0)
        goto out;
    if (append_advertised_capacity(&text, advertised) < 0) goto out;
    if (snag_buf_printf(&text, "\nprovider model: %s",
            snag_config_model_upstream(provider, model)) < 0)
        goto out;
    for (size_t i = 0; i < 3u; ++i) {
        static const char *const fields[] = {"context", "max-input", "max-output"};
        const struct snag_model_limit_config *rule = rule_sources[i];
        if (rule && snag_buf_printf(&text, "\n%s rule: [model-limit %s%s%s]", fields[i],
                        rule->provider, rule->model[0] ? "/" : "", rule->model) < 0)
            goto out;
    }
    if (capacity.cache_source_mismatch &&
        snag_buf_append(&text, "\ncatalog source: mismatch; advertised limits ignored",
            strlen("\ncatalog source: mismatch; advertised limits ignored")) < 0)
        goto out;
    if (app->capacity_cache_error[0] &&
        snag_buf_printf(&text, "\ncatalog: %s", app->capacity_cache_error) < 0)
        goto out;
    if (app->session.capacity_ceiling_valid) {
        if (snag_buf_printf(&text,
                "\nobserved ceiling: hard-input=%llu · provider=%s · model=%s · binding=%s%s",
                (unsigned long long)app->session.capacity_ceiling_input_tokens,
                app->session.capacity_ceiling_provider, app->session.capacity_ceiling_model,
                ceiling_source_matches      ? "current"
                : ceiling_selection_matches ? "source mismatch"
                                            : "different selection",
                ceiling_source_matches ? "" : "; ignored") < 0)
            goto out;
    } else if (snag_buf_append(&text, "\nobserved ceiling: unknown",
                   strlen("\nobserved ceiling: unknown")) < 0) {
        goto out;
    }
    if (snag_buf_printf(&text, "\naccounting: policy=%s · exact-count=%s",
            provider->exact_token_count == SNAG_TOKEN_COUNT_AUTO     ? "auto"
            : provider->exact_token_count == SNAG_TOKEN_COUNT_STRICT ? "exact"
                                                                     : "off",
            capacity.count_capability == SNAG_COUNT_SUPPORTED     ? "supported"
            : capacity.count_capability == SNAG_COUNT_UNSUPPORTED ? "unsupported"
                                                                  : "unknown") < 0)
        goto out;
    struct snag_token_calibration calibration = context_calibration(app, provider, model,
        snag_app_resolve_effort(app->session.default_effort));
    if (calibration.bytes && calibration.tokens) {
        if (snag_buf_printf(&text,
                "\ncontext estimate: %.3Lf bytes/token · %llu measured samples",
                (long double)calibration.bytes / calibration.tokens,
                (unsigned long long)calibration.samples) < 0)
            goto out;
    } else if (snag_buf_printf(&text,
                   "\ncontext estimate: 4 bytes/token · uncalibrated") < 0) {
        goto out;
    }
    if (app->session.context_meter.valid) {
        bool matches = context_meter_matches(
            app, provider, model, snag_app_resolve_effort(effort));
        if (snag_buf_printf(&text,
                "\nobserved usage: input=%llu tokens · provider=%s · model=%s · effort=%s · %s",
                (unsigned long long)app->session.context_meter.input_tokens,
                app->session.context_meter.provider, app->session.context_meter.model,
                app->session.context_meter.effort,
                matches ? "last measurement; matching selection and compaction"
                        : "historical; different selection or compaction, or unverified "
                          "continuation binding") < 0)
            goto out;
    } else if (snag_buf_append(
                   &text, "\nobserved usage: unknown", strlen("\nobserved usage: unknown")) < 0) {
        goto out;
    }
    if (app->session.usage_totals.responses) {
        const struct snag_usage_totals *totals = &app->session.usage_totals;
        char counted[5][24];
        snag_format_count(counted[0], sizeof(counted[0]), totals->responses);
        snag_format_count(counted[1], sizeof(counted[1]), totals->input_tokens);
        snag_format_count(counted[2], sizeof(counted[2]), totals->cached_input_tokens);
        snag_format_count(counted[3], sizeof(counted[3]), totals->uncached_input_tokens);
        snag_format_count(counted[4], sizeof(counted[4]), totals->output_tokens);
        if (snag_buf_printf(&text,
                "\nsession usage: %s responses · input %s tokens (cached %s, uncached %s) · output "
                "%s",
                counted[0], counted[1], counted[2], counted[3], counted[4]) < 0)
            goto out;
        if (!totals->cached_seen &&
            snag_buf_append(&text,
                "\ncache: the provider reported no cached input tokens in this session",
                strlen("\ncache: the provider reported no cached input tokens in this session")) <
                0)
            goto out;
    }
    if (app->program_usage.responses) {
        const struct snag_usage_totals *program = &app->program_usage;
        char counted[6][24];
        snag_format_count(counted[0], sizeof(counted[0]), program->responses);
        snag_format_count(counted[1], sizeof(counted[1]), program->input_tokens);
        snag_format_count(counted[2], sizeof(counted[2]), program->cached_input_tokens);
        snag_format_count(counted[3], sizeof(counted[3]), program->uncached_input_tokens);
        snag_format_count(counted[4], sizeof(counted[4]), program->output_tokens);
        snag_format_count(counted[5], sizeof(counted[5]), program->total_tokens);
        if (snag_buf_printf(&text,
                "\nprogram usage: %s responses · input %s tokens (cached %s, uncached %s) · output "
                "%s · total %s",
                counted[0], counted[1], counted[2], counted[3], counted[4], counted[5]) < 0)
            goto out;
    }
    if (app->turn_started_ms) {
        uint64_t now = snag_monotonic_ms();
        uint64_t turn_ms = now > app->turn_started_ms ? now - app->turn_started_ms : 0u;
        uint64_t turn_milli =
            snag_rate_microtokens_per_second(app->turn_output_tokens, turn_ms) / 1000u;
        uint64_t last_milli = snag_rate_microtokens_per_second(
                                  app->last_response_output_tokens, app->last_response_ms) /
                              1000u;
        char turn[96], last[64];
        if (turn_ms < 1000u)
            (void)snprintf(turn, sizeof(turn), "too early to rate");
        else
            (void)snprintf(turn, sizeof(turn), "%llu.%01llu tok/s over %llu.%01llu s",
                (unsigned long long)(turn_milli / 1000u),
                (unsigned long long)((turn_milli % 1000u) / 100u),
                (unsigned long long)(turn_ms / 1000u),
                (unsigned long long)((turn_ms % 1000u) / 100u));
        (void)snprintf(last, sizeof(last), "%llu.%01llu tok/s",
            (unsigned long long)(last_milli / 1000u),
            (unsigned long long)((last_milli % 1000u) / 100u));
        if (snag_buf_printf(&text, "\nspeed: this turn %s · last response %s", turn, last) < 0)
            goto out;
    }
    if (snag_buf_printf(&text, "\nmax_parallel_commands: %u\nparallel_tool_calls: %s",
            app->session.active_turn ? app->session.max_parallel_commands
                                     : app->config->max_parallel_commands,
            (app->session.active_turn ? app->session.parallel_tool_calls
                                      : provider->parallel_tool_calls)
                ? "true"
                : "false") < 0)
        goto out;
    if (app->irc &&
        (snag_buf_putc(&text, '\n') < 0 || snag_irc_state(app->irc, &text, NULL, 0u) < 0))
        goto out;
    if (snag_buf_terminate(&text) < 0) goto out;
    rc = snag_app_report(app, SNAG_UI_HOST, (const char *)text.data);
out:
    snag_buf_free(&text);
    return rc;
}
static bool page_reference(struct app_state *app, const char *text, size_t length);

int
snag_app_help_text(struct snag_buf *text, const char *command)
{
    static const char legend[] = "Syntax: [optional], A|B alternatives, UPPERCASE values.\n";
    static const char settings[] =
        "\nNotes\n"
        "Model/effort: next response onward, until changed; save (s) also writes config.\n"
        "Omitted model effort: highest cached effort/default, then current effort.\n"
        "ENDPOINT: host[:port] or [IPv6][:port]; IPv6 brackets literal; port 6667.\n"
        "Queue: idle adds paused; active adds armed; N is the displayed position.\n"
        "Queue TEXT may begin /ro for read-only work; //TEXT escapes a leading slash.\n";
    static const char keys[] =
        "\nKeyboard\n"
        "Keys: blank Enter new prompt; Enter submit/steer (chat: send).\n"
        "Empty Tab switch view/channel/query; Shift-Tab reverse.\n"
        "Tab complete/indent/queue (chat: @nick); query tabs: chat Tab switches.\n"
        "Ctrl-C cancel draft or interrupt; empty Ctrl-D exit, otherwise delete.\n"
        "Ctrl-J newline; Up/Down history; Ctrl-R search; Ctrl-L redraw.\n"
        "Verbosity: 0 conversation; 1 tool rows; 2 previews; 3 retained tools;\n"
        "4 debug; 5 redacted protocol; 6 wire. Traces appear in rollout.\n"
        "Full reference: man snajpagent (snajpagent --help).\n";
    static const struct {
        const char *first;
        const char *title;
    } sections[] = {
        {"/help", "Help and settings"},
        {"/model [list|cache]", "Models and context"},
        {"/state", "Goals and queued work"},
        {"/session", "Session history"},
        {"/cat PATH", "Files and media"},
        {"/chat [ADDRESS]", "Network chat"},
    };
    size_t prefix = command ? strlen(command) : 0u;

    if (snag_buf_append(text, legend, sizeof(legend) - 1u) < 0) return -1;
    for (size_t i = 0u; i < snag_command_count(); ++i) {
        if (command &&
            (strncmp(snag_commands[i].syntax, command, prefix) ||
                (snag_commands[i].syntax[prefix] && snag_commands[i].syntax[prefix] != ' ')))
            continue;
        if (!command) {
            for (size_t j = 0u; j < sizeof(sections) / sizeof(sections[0]); ++j) {
                if (!strcmp(snag_commands[i].syntax, sections[j].first) &&
                    snag_buf_printf(text, "\n%s\n", sections[j].title) < 0) {
                    return -1;
                }
            }
        }
        if (snag_buf_printf(
                text, "%s — %s\n", snag_commands[i].syntax, snag_commands[i].description) < 0) {
            return -1;
        }
    }
    if (!command && (snag_buf_append(text, settings, sizeof(settings) - 1u) < 0 ||
                        snag_buf_append(text, keys, sizeof(keys) - 1u) < 0)) {
        return -1;
    }
    return snag_buf_terminate(text);
}

int
snag_app_help(struct app_state *app, const char *command)
{
    struct snag_buf text = {.max = 64u * 1024u};
    int rc = snag_app_help_text(&text, command);
    if (!rc && (app->command_report || !page_reference(app, (const char *)text.data, text.len))) {
        rc = snag_app_report(app, SNAG_UI_HELP, (const char *)text.data);
    }
    snag_buf_free(&text);
    return rc;
}
static int
show_setting(struct app_state *app, const char *name, const char *value)
{
    return app_reportf(app, "%s for next turn: %s (until changed)", name, value);
}
static int
refresh_model_cache(struct app_state *app, const struct snag_provider_config *only,
    char *error, size_t error_size)
{
    json_t *providers = json_array();
    bool applying = app->applying_controls;
    int rc = -1;

    if (!providers) return snag_errno(ENOMEM);
    app->applying_controls = true;
    if (!app->session.active_turn && !app->input_closed) {
        app->interrupt_requested = SNAG_INTERRUPT_NONE;
        app->steering_requested = false;
    }
    if (app->ui.opened && set_input_prompt(app, true) < 0) goto out;
    for (size_t i = 0; i < app->config->provider_count; ++i) {
        const struct snag_provider_config *provider = &app->config->providers[i];
        json_t *models = NULL;
        json_t *entry = NULL;
        char detail[256] = {0};

        if (only && provider != only) continue;
        if (snag_app_provider_activity(app, true) < 0) goto out;
        int model_rc = snag_app_provider_models(app, provider, &models, detail, sizeof(detail));
        if (snag_app_provider_activity(app, false) < 0) {
            json_decref(models);
            goto out;
        }
        if (model_rc != 0) {
            if (model_rc > 0) {
                snag_errorf(
                    error, error_size, "model discovery interrupted; previous cache retained");
                goto out;
            }
            snag_errorf(error, error_size, "cannot refresh provider %s: %s", provider->name,
                detail[0] ? detail : strerror(errno));
            goto out;
        }
        entry = json_pack("{s:o,s:s,s:s,s:s}", "models", models, "base_url", provider->base_url,
            "name", provider->name, "protocol", snag_provider_catalog_protocol(provider));
        if (!entry || json_array_append_new(providers, entry) < 0) {
            (void)snag_fail(error, error_size, ENOMEM, "cannot assemble model cache");
            goto out;
        }
    }
    if ((only ? snag_model_cache_update : snag_model_cache_replace)(
            &app->store, providers, snag_time_ms(), &app->model_cache, error, error_size) < 0)
        goto out;
    app->capacity_cache_error[0] = '\0';
    app->settings_catalog_current = true;
    rc = settings_adopted(app);
out:
    json_decref(providers);
    app->applying_controls = applying;
    if (app->ui.opened && set_input_prompt(app, app->session.active_turn) < 0) return -1;
    return rc;
}
static int
load_model_cache(struct app_state *app, bool refresh, char *error, size_t error_size)
{
    int rc;
    if (refresh) return refresh_model_cache(app, NULL, error, error_size);
    bool adopted;
    rc = snag_model_cache_reload(
        &app->store, &app->model_cache, &adopted, error, error_size);
    bool changed = adopted || app->settings_catalog_current != (rc == 0);
    app->settings_catalog_current = rc == 0;
    if (changed && settings_adopted(app) < 0) return -1;
    if (rc == 0) app->capacity_cache_error[0] = '\0';
    if (rc == 1) {
        if (app->model_cache.providers) return 0;
        for (size_t i = 0; i < app->config->provider_count; ++i)
            if (app->config->providers[i].model_count)
                return 0; /* Configured models do not require discovery. */
        return snag_fail(error, error_size, ENOENT, "model cache is empty; use /model cache");
    }
    return rc;
}
static int
append_catalog_limits(struct snag_buf *text, const json_t *model)
{
    const json_t *limits = model ? json_object_get(model, "limits") : NULL;
    const char *count = model ? snag_json_string(model, "count_capability") : NULL;
    static const struct {
        const char *key;
        const char *label;
    } fields[] = {{"context_window_tokens", "context"},
        {"max_context_window_tokens", "max-context"}, {"max_input_tokens", "input"},
        {"max_output_tokens", "output"}};
    bool any = false;

    if (!json_is_object(limits)) return 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        uint64_t value;
        if (snag_json_integer_u64((json_t *)limits, fields[i].key, &value) < 0) continue;
        if (snag_buf_printf(text, "%s%s=%llu", any ? "," : " · ", fields[i].label,
                (unsigned long long)value) < 0)
            return -1;
        any = true;
    }
    if (count && snag_buf_printf(text, " · count=%s", count) < 0) return -1;
    return 0;
}

struct model_catalog_view {
    const struct snag_config *config;
    struct snag_buf *text;
};

static int
append_model_row(void *opaque, size_t index, const char *provider, const char *model,
    const char *effort, const json_t *metadata)
{
    struct model_catalog_view *view = opaque;
    struct snag_model_limit_config limits;

    if (snag_buf_printf(view->text, "\n%zu. %s / %s / %s", index, provider, model, effort) < 0 ||
        append_catalog_limits(view->text, metadata) < 0)
        return -1;
    if (snag_config_resolve_limits(view->config, provider, model, &limits, NULL)) {
        if (limits.context_window_tokens && append_capacity_value(view->text, "configured-context",
                                                true, limits.context_window_tokens) < 0)
            return -1;
        if (limits.max_input_tokens && append_capacity_value(view->text, "configured-input", true,
                                           limits.max_input_tokens) < 0)
            return -1;
        if (limits.max_output_tokens && append_capacity_value(view->text, "configured-output", true,
                                            limits.max_output_tokens) < 0)
            return -1;
    }
    return 0;
}

static void service_external(void *opaque);
static int suspend_external(void *opaque);

static int
start_pager(
    struct app_state *app, const char *command, const char *path, const char *text, size_t length)
{
    char error[256] = {0};
    if (app->pager || app->transfer) return snag_errno(EBUSY);
    char *report = text ? snag_strdup_checked(text, length) : NULL;
    if (text && !report) return -1;
    if (snag_ui_external(&app->ui, true, error, sizeof(error)) < 0) {
        free(report);
        return -1;
    }
    app->pager =
        snag_pager_start(command, path, text, length, app->ui.native ? &app->ui.profile : NULL);
    if (!app->pager) {
        int failure = errno;
        (void)snag_ui_external(&app->ui, false, error, sizeof(error));
        free(report);
        return snag_errno(failure);
    }
    app->pager_report = report;
    return 0;
}

static int
service_pager(struct app_state *app)
{
    if (!app->pager) return 0;
    bool shown = false;
    char error[256] = {0};
    int rc = snag_pager_poll(app->pager, &shown, suspend_external, app), failure = errno;
    if (!rc) return 0;
#if SNAJPAGENT_VM
    bool terminal = app->view_terminal && app->view_terminal->pager == app->pager;
    struct snag_buf *previous_report = app->ui.command_report;
    bool previous_passthrough = app->ui.command_report_passthrough;
    bool previous_error = app->ui.command_error;
    if (terminal) {
        app->view_terminal->pager = NULL;
        app->ui.command_report = &app->view_terminal->report;
        app->ui.command_report_passthrough = true;
        app->ui.command_error = false;
    }
#endif /* SNAJPAGENT_VM */
    snag_pager_close(app->pager);
    app->pager = NULL;
    char *report = app->pager_report;
    app->pager_report = NULL;
    int restored = snag_ui_external(&app->ui, false, error, sizeof(error));
    if (restored == 0 && (!shown || rc < 0)) {
        if (report)
            restored = snag_ui_text(&app->ui, SNAG_UI_HELP, report);
        else
            restored = app_textf(app, SNAG_UI_ERROR, "cannot run pager: %s",
                rc < 0 ? strerror(failure) : "command could not start");
    }
    if (shown && report && app->ui.observe)
        app->ui.observe(app->ui.observe_opaque, "help", report, NULL);
    free(report);
#if SNAJPAGENT_VM
    if (terminal) {
        app->view_terminal->failed |= rc < 0 || !shown || restored < 0 || app->ui.command_error;
        app->ui.command_report = previous_report;
        app->ui.command_report_passthrough = previous_passthrough;
        app->ui.command_error = previous_error;
        if (view_terminal_finish(app) < 0) restored = -1;
    }
#endif
    return restored;
}

/* The configured pager command, or NULL for direct reference display. */
static const char *
pager_command(const struct app_state *app)
{
    const char *value = app->config->pager;
    const char *pager;

    if (!*value || strcmp(value, "off") == 0) return NULL;
    if (strcmp(value, "on") != 0) return value;
    pager = getenv("PAGER");
    if (!pager || !strcmp(pager, "less")) return snag_default_pager();
    return *pager ? pager : NULL;
}

#if SNAJPAGENT_VM
static bool
view_file_cancel(void *opaque)
{
    return snag_app_active_input_pump(opaque, 0u) != 0;
}
#endif

/* /cat is operator-only: classic display uses the pager; a semantic command
 * keeps an immutable snapshot. Neither path adds file bytes to model context. */
static int
page_local_file(struct app_state *app, const char *argument)
{
    const char *command;
    char *input = NULL;
    char *path = NULL;
    char *resolved = NULL;
    snag_file_info info;
    size_t length;
    int fd;
    int rc;
    int saved;
#if SNAJPAGENT_VM
    struct app_view_command *view = app->view_command;
#else
    const void *view = NULL;
#endif

    while (isspace((unsigned char)*argument)) ++argument;
    if (!*argument) return app_error(app, "usage: /cat PATH");
    command = pager_command(app);
    if (!view && !command) {
        return app_error(app, !strcmp(app->config->pager, "off") || !*app->config->pager
                                  ? "pager is off; set [ui] pager to on or a command"
                                  : "no pager is available; set $PAGER or configure [ui] pager");
    }
    if (!view && snag_isatty(STDERR_FILENO) != 1) {
        return app_error(app, "/cat needs an interactive terminal");
    }
    if (!(input = strdup(argument))) {
        return app_error(app, "cannot read path: out of memory");
    }
    length = strlen(input);
    while (length && isspace((unsigned char)input[length - 1u])) input[--length] = '\0';
    if (length >= 2u && (input[0] == '\'' || input[0] == '"') && input[length - 1u] == input[0]) {
        memmove(input, input + 1u, length - 2u);
        input[length - 2u] = '\0';
    }
    if (!*input) {
        rc = app_error(app, "usage: /cat PATH");
        goto out;
    }

    if (input[0] == '~' && (input[1] == '/' || input[1] == '\\')) {
        char *home = snag_home_directory();
        if (!home) {
            rc = app_error(app, "home directory is unavailable");
            goto out;
        }
        path = snag_path_join(home, input + 2u);
        free(home);
    } else if (snag_path_root_len(input)) {
        path = strdup(input);
    } else {
        path = snag_path_join(app->session.cwd, input);
    }
    if (!path) {
        rc = app_textf(app, SNAG_UI_ERROR, "cannot read path: %s", strerror(errno));
        goto out;
    }
    resolved = snag_realpath(path);
    if (!resolved) {
        rc = app_textf(app, SNAG_UI_ERROR, "cannot open file: %s", strerror(errno));
        goto out;
    }
    fd = snag_open_read(resolved, false);
    if (fd < 0) {
        saved = errno;
        rc = app_textf(app, SNAG_UI_ERROR, "cannot open file: %s", strerror(saved));
        goto out;
    }
    rc = snag_fstat(fd, &info);
    saved = errno;
    if (rc < 0 || !S_ISREG(info.st_mode)) {
        (void)close(fd);
        const char *reason = rc < 0 ? strerror(saved) : "not a regular file";
        rc = app_textf(app, SNAG_UI_ERROR, "cannot open file: %s", reason);
        goto out;
    }
#if SNAJPAGENT_VM
    if (view) {
        if (!app->session.active_turn) app->interrupt_requested = SNAG_INTERRUPT_NONE;
        view->snapshot = snag_vm_report_file(app->session.dir_fd, view->line,
            app->command_report->data, app->command_report->len, fd, view_file_cancel, app);
        saved = errno;
        (void)close(fd);
        rc = view->snapshot ? 0
                            : app_textf(app, SNAG_UI_ERROR, "cannot retain file snapshot: %s",
                                  strerror(saved));
        goto out;
    }
#endif /* SNAJPAGENT_VM */
    (void)close(fd);
    rc = start_pager(app, command, resolved, NULL, 0u);
    saved = errno;
    if (rc < 0) {
        rc = app_textf(app, SNAG_UI_ERROR, "cannot run pager: %s", strerror(saved));
    }
out:
    free(input);
    free(path);
    free(resolved);
    return rc;
}

/* Reference text shares terminal ownership and fallback with the model catalogue. */
static bool
page_reference(struct app_state *app, const char *text, size_t length)
{
    const char *command = pager_command(app);

    if (!command || app->execute || !app->ui.opened || app->ui.input_interface ||
        snag_isatty(STDIN_FILENO) != 1 || snag_isatty(STDERR_FILENO) != 1) {
        return false;
    }
    return start_pager(app, command, NULL, text, length) == 0;
}

/* Format the catalogue timestamp for the refresh report and the listing footer. */
static void
cache_timestamp(char *buffer, size_t size, uint64_t updated_at_ms)
{
    time_t seconds = (time_t)(updated_at_ms / 1000u);
    struct tm broken;

    if (snag_gmtime(&seconds, &broken) &&
        strftime(buffer, size, "%Y-%m-%dT%H:%M:%SZ", &broken) != 0u)
        return;
    (void)snprintf(buffer, size, "%llu ms since epoch", (unsigned long long)updated_at_ms);
}

static int
report_cache_updated(struct app_state *app)
{
    char timestamp[64];

    cache_timestamp(timestamp, sizeof(timestamp), app->model_cache.updated_at_ms);
    return app_textf(app, SNAG_UI_HOST, "cache updated: %s", timestamp);
}

static int
render_model_catalog(struct app_state *app)
{
    const struct snag_provider_config *selected = next_provider(app);
    struct snag_model_capacity capacity;
    struct snag_buf text;
    char error[256] = {0};
    char timestamp[64];
    struct model_catalog_view view = {app->config, &text};
    int rc = -1;

    if (!selected)
        return app_error(app, "selected provider is not present in the current configuration");
    if (snag_app_capacity_resolve(
            app, selected, app->session.default_model, &capacity, error, sizeof(error)) < 0)
        return app_error(app, error);
    snag_buf_init(&text, 16u * 1024u * 1024u);
    if (snag_buf_printf(&text, "selected: %s / %s / %s", selected->name, app->session.default_model,
            snag_app_resolve_effort(app->session.default_effort)
                ? snag_app_resolve_effort(app->session.default_effort)
                : app->session.default_effort) < 0 ||
        append_compact_threshold(&text, selected, &capacity) < 0)
        goto out;
    if (append_capacity_value(&text, "effective-context", capacity.selected_context_window_tokens,
            capacity.selected_context_window_tokens) < 0 ||
        append_capacity_value(
            &text, "hard-input", capacity.hard_input_known, capacity.hard_input_tokens) < 0 ||
        snag_model_each(&app->model_cache, app->config,
            snag_app_resolve_effort(app->config->reasoning_effort), append_model_row, &view) < 0)
        goto out;
    cache_timestamp(timestamp, sizeof(timestamp), app->model_cache.updated_at_ms);
    if (snag_buf_printf(&text, "\ncache updated: %s", timestamp) < 0) goto out;
    if (snag_buf_terminate(&text) < 0) goto out;
    if (!app->command_report && page_reference(app, (const char *)text.data, text.len))
        rc = 0;
    else
        rc = snag_app_report(app, SNAG_UI_HOST, (const char *)text.data);
out:
    snag_buf_free(&text);
    return rc;
}
static bool
parse_model_index(const char *value, size_t *index)
{
    size_t number = 0u;
    const unsigned char *p = (const unsigned char *)value;
    if (*p == '#') ++p;
    if (!*p) return false;
    for (; *p; ++p) {
        size_t digit;
        if (*p < '0' || *p > '9') return false;
        digit = (size_t)(*p - '0');
        if (number > (SIZE_MAX - digit) / 10u)
            number = SIZE_MAX;
        else
            number = number * 10u + digit;
    }
    *index = number;
    return true;
}
static char *
trim_selector_part(char *part)
{
    char *end;
    while (*part && isspace((unsigned char)*part)) ++part;
    end = part + strlen(part);
    while (end > part && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return part;
}
static int
change_retry_auto(struct app_state *app, const char *argument)
{
    bool enabled = snag_app_retry_allowed(app);

    if (*argument && strcmp(argument, "on") && strcmp(argument, "off"))
        return app_error(app, "usage: /retry auto [on|off]");
    if (*argument) {
        enabled = !strcmp(argument, "on");
        const char *value = enabled ? "on" : "off";
        if (!app->session.retry_auto || strcmp(app->session.retry_auto, value)) {
            char error[256] = {0};
            if (commit_event(app, "retry_auto_changed", json_pack("{s:s}", "value", value), error,
                    sizeof(error)) < 0)
                return app_error(app, error), -1;
        }
        snag_app_irc_summary_retry_policy(app);
    }
    return app_textf(app, SNAG_UI_HOST,
        app->session.retry_auto ? "Automatic retry: %s (session override)"
                                : "Automatic retry: %s (configuration)",
        enabled ? "ON" : "OFF");
}

static int
change_fast(struct app_state *app, const char *argument)
{
    const char *current = app->session.service_tier;
    const char *tier = current;
    if (argument && strcmp(argument, "status") != 0) {
        if (!strcmp(argument, "on")) tier = "priority";
        else if (!strcmp(argument, "ultra")) tier = "ultrafast";
        else if (!strcmp(argument, "off")) tier = "default";
        else return app_error(app, "usage: /fast [on|ultra|off|status]");
        if (app->managed_config_sha256) return app_error(app, managed_provider_settings);
    }
    const struct snag_provider_config *provider = next_provider(app);
    const char *model = app->session.default_model;
    const json_t *ultra = NULL;
    if (snag_string_in(tier, "ultrafast")) {
        char error[256] = {0};
        (void)load_model_cache(app, false, error, sizeof(error));
        ultra = json_object_get(
            snag_model_metadata(&app->model_cache, provider, model), "ultrafast");
        if (!ultra && provider && snag_string_in(argument, "ultra") && !app->session.active_turn &&
            refresh_model_cache(app, provider, error, sizeof(error)) == 0)
            ultra = json_object_get(
                snag_model_metadata(&app->model_cache, provider, model), "ultrafast");
        if (json_is_false(ultra)) {
            if (!snag_string_in(argument, "ultra"))
                return app_textf(app, SNAG_UI_HOST,
                    "Fast mode: ULTRA requested, not available for %s/%s", provider->name, model);
            char message[SNAG_CONFIG_PROVIDER_NAME_MAX + SNAG_CONFIG_MODEL_MAX + 160u];
            (void)snprintf(message, sizeof(message), "Ultrafast is not available for %s/%s; "
                "use /fast on for regular Fast or select an Ultrafast-capable model",
                provider->name, model);
            return app_error(app, message);
        }
    }
    if (tier && (!current || strcmp(current, tier))) {
        char error[256] = {0};
        if (commit_event(app, "service_tier_changed", json_pack("{s:s}", "value", tier), error,
                sizeof(error)) < 0)
            return app_error(app, error), -1;
    }
    if (snag_string_in(tier, "ultrafast"))
        return app_textf(app, SNAG_UI_HOST, ultra ? "Fast mode: ULTRA (requested)"
                                              : "Fast mode: ULTRA requested (catalog unverified)");
    return app_textf(app, SNAG_UI_HOST, "Fast mode: %s",
        snag_string_in(tier, "priority") ? "ON" : "OFF");
}

static bool
model_selection_matches(const struct snag_session *session, const char *provider,
    const char *model, const char *effort)
{
    return !strcmp(session->default_provider, provider) &&
        !strcmp(session->default_model, model) && !strcmp(session->default_effort, effort);
}

static json_t *
model_selection_event(const struct snag_session *session, const char *provider, const char *model,
    const char *effort)
{
    return json_pack("{s:s,s:s,s:s,s:s,s:s,s:s}", "new_effort", effort, "new_model", model,
        "new_provider", provider, "old_effort", session->default_effort, "old_model",
        session->default_model, "old_provider", session->default_provider);
}

static int
record_model_selection(struct app_state *app, const char *provider, const char *model,
    const char *effort, char *error, size_t error_size)
{
    if (model_selection_matches(&app->session, provider, model, effort)) return 0;
    if (app->managed_config_sha256)
        return snag_fail(error, error_size, EPERM, "managed provider settings are fixed");
    return commit_event(app, "model_selection_changed",
        model_selection_event(&app->session, provider, model, effort), error, error_size);
}

static int
record_context_selection(struct app_state *app, const struct snag_context_choice *choice,
    char *error, size_t error_size)
{
    if (!choice || (choice->mode == app->session.context_mode &&
                       choice->tokens == app->session.context_tokens))
        return 0;
    if (commit_event(app, "context_selection_changed",
            json_pack("{s:s,s:I,s:s,s:I}", "new_mode", snag_context_mode_name(choice->mode),
                "new_tokens", (json_int_t)choice->tokens, "old_mode",
                snag_context_mode_name(app->session.context_mode), "old_tokens",
                (json_int_t)app->session.context_tokens),
            error, error_size) < 0)
        return -1;
    if (app->session.active_turn) {
        /* Retain the serving model's capacity until its replacement starts. */
        if (app->turn_provider && app->turn_model &&
            !strcmp(app->turn_provider->name, app->session.default_provider) &&
            !strcmp(app->turn_model, app->session.default_model) &&
            snag_app_capacity_resolve(app, app->turn_provider, app->turn_model,
                &app->turn_capacity, error, error_size) < 0)
            return -1;
        app->model_switch_requested = true;
    }
    return 0;
}

static int report_context(struct app_state *app, const struct snag_provider_config *provider,
    const struct snag_context_choice *choice);

static int
commit_model_selection(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const char *effort, bool known_in_cache, bool save,
    const struct snag_context_choice *choice)
{
    char error[256] = {0};
    bool current_turn = app->session.active_turn;
    int rc;

    if (!strcmp(model, "none")) {
        const char *name = provider ? provider->name : "none";
        if (choice) return app_error(app, "model none has no context window");
        if (save && snag_config_save_model(app->config_path, app->config_allow_create,
                name, model, effort, error, sizeof(error)) < 0)
            return app_error(app, error);
        if (record_model_selection(app, name, model, effort, error, sizeof(error)) < 0 ||
            persist_session(app, error, sizeof(error)) < 0)
            return app_error(app, error), -1;
        snag_app_irc_summary_close(app);
        app->interrupt_requested = current_turn ? SNAG_INTERRUPT_REQUESTED : SNAG_INTERRUPT_NONE;
        app->model_switch_requested = false;
        app->goal_armed = false;
        if (save) {
            (void)snag_strcpy(app->config->provider, sizeof(app->config->provider), name);
            (void)snag_strcpy(app->config->model, sizeof(app->config->model), model);
            if (settings_adopted(app) < 0) return -1;
        }
        return app_textf(app, SNAG_UI_HOST,
            "model: none; model-bound input is discarded until a real model is selected");
    }
    struct snag_context_choice current = {app->session.context_mode, app->session.context_tokens};
    struct snag_model_capacity capacity;
    if (snag_app_context_preview(app, provider, model, choice ? choice : &current, &capacity,
            error, sizeof(error)) < 0)
        return app_error(app, error);
    if (save && choice) {
        if (snag_config_save_model_context(app->config, app->config_path,
                app->config_allow_create, provider->name, model, effort,
                capacity.selected_context_window_tokens, error, sizeof(error)) < 0)
            return app_error(app, error[0] ? error : "model settings could not be saved");
    } else if (save) {
        snag_file_info st;
        bool missing =
            app->config_allow_create && snag_lstat(app->config_path, &st) < 0 && errno == ENOENT;
        int save_rc = missing ? snag_config_save_provider(app->config_path, true, provider, model,
                                    effort, error, sizeof(error))
                              : snag_config_save_model(app->config_path, app->config_allow_create,
                                    provider->name, model, effort, error, sizeof(error));
        if (save_rc < 0)
            return app_error(
                app, error[0] ? error : "model settings could not be written to configuration");
    }
    if (record_model_selection(app, provider->name, model, effort, error, sizeof(error)) < 0) {
        (void)app_error(app, error[0] ? error : "model selection could not be saved");
        return -1;
    }
    if (record_context_selection(app, choice, error, sizeof(error)) < 0) {
        (void)app_error(app, error[0] ? error : "context selection could not be saved");
        return -1;
    }
    if (current_turn &&
        (app->session.turn_fallback_active ||
            strcmp(app->session.active_turn_provider, app->session.default_provider) != 0 ||
            strcmp(app->session.active_turn_model, app->session.default_model) != 0 ||
            strcmp(app->session.active_turn_effort,
                snag_app_resolve_effort(app->session.default_effort)) != 0))
        app->model_switch_requested = true;
    if (save) {
        (void)snprintf(app->config->provider, sizeof(app->config->provider), "%s", provider->name);
        (void)snprintf(app->config->model, sizeof(app->config->model), "%s", model);
        (void)snprintf(
            app->config->reasoning_effort, sizeof(app->config->reasoning_effort), "%s", effort);
        if (settings_adopted(app) < 0) return -1;
    }
    rc = app_textf(app, SNAG_UI_HOST, "model for %s: %s / %s / %s (until changed)",
        current_turn ? "next response in this turn" : "next turn", provider->name, model, effort);
    if (rc < 0) return rc;
    if (!known_in_cache &&
        app_warning(app,
            "model is not known in the model cache; the configured provider will still be used") <
            0)
        return -1;
    if (choice && report_context(app, provider, choice) < 0) return -1;
    return save ? app_textf(app, SNAG_UI_HOST, "configuration saved: %s", app->config_path) : 0;
}
static int
select_cached_model(struct app_state *app, const char *value, bool save,
    const struct snag_context_choice *choice)
{
    const struct snag_provider_config *provider_config;
    const char *provider;
    const char *model;
    const char *effort;
    char error[256] = {0};
    size_t index;
    int entry_rc;

    if (!parse_model_index(value, &index)) return 1;
    if (load_model_cache(app, false, error, sizeof(error)) < 0) return app_error(app, error);
    entry_rc = snag_model_entry(&app->model_cache, app->config, index,
        snag_app_resolve_effort(app->config->reasoning_effort), &provider, &model, &effort);
    if (entry_rc != 0) return app_error(app, "model index is not in the displayed cache");
    provider_config = snag_config_provider(app->config, provider);
    if (!provider_config)
        return app_error(app, "cached provider is not configured; use /model cache");
    return commit_model_selection(app, provider_config, model, effort, true, save, choice);
}
static int
select_typed_model(struct app_state *app, char *value, bool save,
    const struct snag_context_choice *choice)
{
    const struct snag_provider_config *provider;
    const char *model;
    const char *effort;
    char *parts[3];
    size_t count;
    int split;
    bool known_in_cache = false;

    split = snag_model_split_selector(value, parts);
    if (split < 0) {
        (void)app_error(
            app, split == -2 ? "model selector has mismatched quotes; wrap a whole component in "
                               "matching '...' or \"...\""
                             : "model selector has more than three slash-separated components; "
                               "quote a component or use a cached number for IDs containing slash");
        return -1;
    }
    count = (size_t)split;
    for (size_t i = 0; i < count; ++i) {
        parts[i] = trim_selector_part(parts[i]);
        if (!parts[i][0]) {
            (void)app_error(app, "model selector contains an empty component");
            return -1;
        }
    }
    provider = count == 3u ? snag_config_provider(app->config, parts[0]) : next_provider(app);
    model = parts[count == 3u ? 1u : 0u];
    if (count == 1u) {
        /* A quoted vendor/model designator keeps its slash; a configured
         * leading name still selects the provider. */
        char *slash = strchr(model, '/');
        if (slash) {
            *slash = '\0';
            const struct snag_provider_config *named = snag_config_provider(app->config, model);
            if (named) {
                provider = named;
                model = slash + 1u;
            } else {
                *slash = '/';
            }
        }
        if (!model[0]) {
            (void)app_error(app, "model selector contains an empty component");
            return -1;
        }
    }
    if (!provider) {
        (void)app_error(app, count == 3u ? "model selector names an unconfigured provider"
                                         : "no provider is configured");
        return -1;
    }
    effort = count >= 2u ? parts[count - 1u] : app->session.default_effort;
    if (strlen(model) >= SNAG_CONFIG_MODEL_MAX ||
        !snag_utf8_valid((const unsigned char *)model, strlen(model), true) ||
        !snag_app_resolve_effort(effort)) {
        (void)app_error(app, "model or effort exceeds the supported structural bounds");
        return -1;
    }
    {
        char ignored[256] = {0};
        const json_t *cached = NULL;
        (void)load_model_cache(app, false, ignored, sizeof(ignored));
        cached = snag_model_metadata(&app->model_cache, provider, model);
        known_in_cache = cached != NULL;
        if (count == 1u)
            effort = snag_model_best_effort(
                app->config, provider->name, model, cached, snag_app_resolve_effort(effort));
    }
    return commit_model_selection(
        app, provider, model, snag_app_resolve_effort(effort), known_in_cache, save, choice);
}

static bool
strip_model_save_suffix(char *selector)
{
    char *end = selector + strlen(selector);
    char *word;
    size_t len;

    while (end > selector && isspace((unsigned char)end[-1])) --end;
    word = end;
    while (word > selector && !isspace((unsigned char)word[-1])) --word;
    len = (size_t)(end - word);
    if (word == selector ||
        !((len == 1u && word[0] == 's') || (len == 4u && memcmp(word, "save", 4u) == 0)))
        return false;
    while (word > selector && isspace((unsigned char)word[-1])) --word;
    *word = '\0';
    return true;
}

int
snag_app_resolve_fallback(struct app_state *app, const char *value,
    struct snag_model_selection *selected, char *error, size_t error_size)
{
    struct snag_model_capacity capacity;
    char cache_error[256] = {0};
    (void)load_model_cache(app, false, cache_error, sizeof(cache_error));
    if (snag_model_select_selector(&app->model_cache, app->config, value, next_provider(app),
            snag_app_resolve_effort(app->session.default_effort), selected, error, error_size) < 0)
        return -1;
    if (!selected->context_set)
        selected->context = (struct snag_context_choice){SNAG_CONTEXT_MODE_DEFAULT, 0u};
    const char *effort = snag_app_resolve_effort(selected->effort);
    if (!effort) return snag_fail(error, error_size, EINVAL, "invalid fallback effort");
    if (effort != selected->effort)
        (void)snag_strcpy(selected->effort, sizeof(selected->effort), effort);
    return snag_app_context_preview(app, selected->provider, selected->model,
        &selected->context, &capacity, error, error_size);
}

static int
change_fallback(struct app_state *app, const char *argument)
{
    char copy[SNAG_CONFIG_SELECTOR_MAX + 8u];
    char value[SNAG_CONFIG_SELECTOR_MAX];
    char error[256] = {0};
    struct snag_model_selection selected = {0};

    if (!argument)
        return app_textf(app, SNAG_UI_HOST, "Fallback: %s%s", snag_app_fallback_model(app),
            app->session.turn_fallback_active ? " (serving this API call)" : "");
    if (app->managed_config_sha256) return app_error(app, managed_provider_settings);
    if (!snag_strcpy(copy, sizeof(copy), argument))
        return app_error(app, "fallback selector is too long");
    char *selector = trim_selector_part(copy);
    bool save = strip_model_save_suffix(selector);
    if (!strcmp(selector, "off")) {
        memcpy(value, "off", sizeof("off"));
    } else {
        if (snag_app_resolve_fallback(app, selector, &selected, error, sizeof(error)) < 0)
            return app_error(app, error);
        char context[32] = "";
        if (selected.context_set) {
            if (selected.context.mode == SNAG_CONTEXT_MODE_TOKENS)
                (void)snprintf(context, sizeof(context), ":%llu",
                    (unsigned long long)selected.context.tokens);
            else
                (void)snprintf(context, sizeof(context), ":%s",
                    snag_context_mode_name(selected.context.mode));
        }
        char model_quote = strchr(selected.model, '"') ? '\'' : '"';
        char effort_quote = strchr(selected.effort, '"') ? '\'' : '"';
        if (strchr(selected.model, model_quote) || strchr(selected.effort, effort_quote))
            return app_error(app, "fallback components cannot contain both quote characters");
        int n = snprintf(value, sizeof(value), "%s/%c%s%c/%c%s%c%s", selected.provider->name,
            model_quote, selected.model, model_quote, effort_quote, selected.effort, effort_quote,
            context);
        if (n < 0 || (size_t)n >= sizeof(value))
            return app_error(app, "fallback selector too long");
    }
    if (save && snag_config_save_fallback(app->config, app->config_path,
            app->config_allow_create, value, error, sizeof(error)) < 0)
        return app_error(app, error);
    if (strcmp(app->session.fallback_model, value) &&
        commit_event(app, "fallback_changed", json_pack("{s:s}", "value", value), error,
            sizeof(error)) < 0)
        return app_error(app, error), -1;
    if (app_textf(app, SNAG_UI_HOST, "Fallback: %s%s", value,
            !strcmp(value, "off") ? "" : " (automatic after provider failure)") < 0)
        return -1;
    return save ? app_textf(app, SNAG_UI_HOST, "configuration saved: %s", app->config_path) : 0;
}

static int
change_model(struct app_state *app, const char *value, bool active)
{
    char error[256] = {0};
    char *copy = NULL;
    char *selector = NULL;
    bool save = false;
    int rc;

    if (value) {
        if (app->managed_config_sha256 && strcmp(value, "list"))
            return app_error(app, managed_provider_settings);
        copy = snag_strdup_checked(value, SNAG_CONFIG_PATH_MAX);
        if (!copy) return app_error(app, "model selector is too long");
        selector = trim_selector_part(copy);
    }
    if (!selector || strcmp(selector, "list") == 0) {
        rc = load_model_cache(app, false, error, sizeof(error));
        if (rc < 0)
            rc = app_error(app, error);
        else
            rc = render_model_catalog(app);
        free(copy);
        return rc;
    }
    if (strcmp(selector, "cache") == 0) {
        if (active || (!app->applying_controls && !app->session.pending_log))
            rc = request_control(app, SNAG_CONTROL_CACHE, "/model cache");
        else if (load_model_cache(app, true, error, sizeof(error)) < 0)
            rc = app_error(app, error);
        else
            rc = report_cache_updated(app);
        free(copy);
        return rc;
    }
    save = strip_model_save_suffix(selector);
    struct snag_context_choice choice = {0};
    int context_set = snag_model_context_suffix(selector, &choice, error, sizeof(error));
    if (context_set < 0) {
        free(copy);
        return app_error(app, error);
    }
    selector = trim_selector_part(selector);
    if (!strcmp(selector, "none")) {
        rc = commit_model_selection(app, next_provider(app), "none",
            snag_app_resolve_effort(app->session.default_effort), true, save,
            context_set ? &choice : NULL);
        free(copy);
        return rc;
    }
    rc = select_cached_model(app, selector, save, context_set ? &choice : NULL);
    if (rc == 1)
        rc = select_typed_model(app, selector, save, context_set ? &choice : NULL);
    free(copy);
    return rc;
}

struct model_tool_rows {
    const struct snag_model_cache *cache;
    const struct snag_config *config;
    const struct snag_model_selection *selected;
    struct snag_buf *listing;
    bool found;
    bool truncated;
};

static int
model_tool_cached_row(void *opaque, size_t index, const char *provider, const char *model,
    const char *effort, const json_t *metadata)
{
    struct model_tool_rows *rows = opaque;
    const struct snag_provider_config *configured = snag_config_provider(rows->config, provider);
    char line[SNAG_CONFIG_PROVIDER_NAME_MAX + SNAG_CONFIG_MODEL_MAX + SNAG_CONFIG_EFFORT_MAX + 48u];
    int length;

    if (!configured || !metadata || snag_model_metadata(rows->cache, configured, model) != metadata)
        return 0;
    if (rows->selected) {
        rows->found = !strcmp(rows->selected->provider->name, provider) &&
                      !strcmp(rows->selected->model, model) &&
                      !strcmp(rows->selected->effort, effort);
        return rows->found ? 1 : 0;
    }
    length = snprintf(line, sizeof(line), "\n%zu. %s / %s / %s", index, provider, model, effort);
    if (length < 0 || (size_t)length >= sizeof(line)) return -1;
    if (rows->listing->len + (size_t)length + 96u > rows->listing->max) {
        rows->truncated = true;
        return 1;
    }
    return snag_buf_append(rows->listing, line, (size_t)length) < 0 ? -1 : 0;
}

int
snag_app_select_model_tool(struct app_state *app, const struct snag_response_item *call,
    json_t **result, char *error, size_t error_size)
{
    const char *selector = NULL;
    const struct snag_provider_config *fallback = next_provider(app);
    struct snag_model_selection selected = {0};
    struct model_tool_rows rows = {0};
    struct snag_buf message = {.max = SNAG_CONFIG_MODEL_MAX + SNAG_CONFIG_PROVIDER_NAME_MAX +
                                      SNAG_CONFIG_EFFORT_MAX + 128u};

    *result = NULL;
    if (!app->config->allow_model_change) {
        *result = snag_tool_result_terminal(false,
            "select_model is disabled; enable [agent] allow_model_change to permit model changes");
        return *result ? 0 : -1;
    }
    if (!snag_json_arg_keys(call->arguments, "selector", "", error, error_size) ||
        !snag_json_arg_text(call->arguments, "selector", 1u, SNAG_CONFIG_PATH_MAX, false, &selector,
            error, error_size)) {
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    if (!strcmp(selector, "cache")) {
        struct snag_buf listing = {.max = 64u * 1024u};

        if (refresh_model_cache(app, NULL, error, error_size) < 0) {
            *result =
                snag_tool_result_terminal(false, error[0] ? error : "model cache refresh failed");
            return *result ? 0 : -1;
        }
        rows = (struct model_tool_rows){
            .cache = &app->model_cache, .config = app->config, .listing = &listing};
        if (snag_buf_printf(&listing, "model cache updated; available cached rows:") < 0 ||
            snag_model_each(&app->model_cache, app->config, app->session.default_effort,
                model_tool_cached_row, &rows) < 0 ||
            (rows.truncated && snag_buf_printf(&listing, "\n... more rows omitted") < 0) ||
            snag_buf_terminate(&listing) < 0) {
            snag_buf_free(&listing);
            return snag_errorf(error, error_size, "cache updated, but model listing failed");
        }
        *result = snag_tool_result_terminal(true, (const char *)listing.data);
        snag_buf_free(&listing);
        return *result ? 0 : -1;
    }
    if (!app->model_cache.providers) {
        snag_errorf(
            error, error_size, "model cache is empty; use select_model selector cache to refresh");
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    if (snag_model_select_selector(&app->model_cache, app->config, selector, fallback,
            app->session.default_effort, &selected, error, error_size) < 0) {
        *result = snag_tool_result_terminal(false, error[0] ? error : "invalid model selector");
        return *result ? 0 : -1;
    }
    rows = (struct model_tool_rows){
        .cache = &app->model_cache, .config = app->config, .selected = &selected};
    if (snag_model_each(&app->model_cache, app->config, app->session.default_effort,
            model_tool_cached_row, &rows) < 0)
        return -1;
    if (!rows.found) {
        *result = snag_tool_result_terminal(false,
            "model selector is not a current cached provider/model/effort; "
            "use selector cache to refresh");
        return *result ? 0 : -1;
    }
    const struct snag_context_choice *choice = selected.context_set ? &selected.context : NULL;
    struct snag_model_capacity capacity;
    struct snag_context_choice current = {app->session.context_mode, app->session.context_tokens};
    if (snag_app_context_preview(app, selected.provider, selected.model,
            choice ? choice : &current, &capacity, error, error_size) < 0) {
        *result = snag_tool_result_terminal(false, error);
        return *result ? 0 : -1;
    }
    if (commit_model_selection(
            app, selected.provider, selected.model, selected.effort, true, false, choice) < 0)
        return snag_errorf(error, error_size, "cannot apply model selection");
    if (snag_buf_printf(&message, "model for %s: %s / %s / %s",
            app->session.active_turn ? "next response in this turn" : "next turn",
            selected.provider->name, selected.model, selected.effort) < 0) {
        snag_buf_free(&message);
        return -1;
    }
    if (choice) {
        int appended = choice->mode == SNAG_CONTEXT_MODE_TOKENS
                           ? snag_buf_printf(&message, "; context=%llu tokens",
                                 (unsigned long long)choice->tokens)
                           : snag_buf_printf(&message, "; context=%s",
                                 snag_context_mode_name(choice->mode));
        if (appended < 0) {
            snag_buf_free(&message);
            return -1;
        }
    }
    *result = snag_tool_result_terminal(true, (const char *)message.data);
    snag_buf_free(&message);
    return *result ? 0 : -1;
}

struct config_snapshot {
    bool exists;
    char sha256[SNAG_SHA256_HEX_LEN + 1u];
};

static int
snapshot_config(const char *path, struct config_snapshot *snapshot, char *error, size_t error_size)
{
    struct snag_buf text = {.max = SNAG_CONFIG_FILE_MAX};
    snag_file_info st;
    int fd, rc = -1;

    memset(snapshot, 0, sizeof(*snapshot));
    fd = snag_open_read(path, false);
    if (fd < 0) {
        if (errno == ENOENT) return 0;
        return snag_errorf(
            error, error_size, "cannot open configuration %s: %s", path, strerror(errno));
    }
    if (snag_fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > SNAG_CONFIG_FILE_MAX) {
        (void)snag_fail(error, error_size, EINVAL,
            "configuration must be a regular file no larger than 64 KiB");
        goto out;
    }
    if (snag_buf_read(&text, fd) < 0) {
        snag_errorf(error, error_size, "cannot read configuration: %s", strerror(errno));
        goto out;
    }
    snag_sha256_hex(text.data, text.len, snapshot->sha256);
    snapshot->exists = true;
    rc = 0;
out:
    snag_secret_clear(text.data, text.len);
    snag_buf_free(&text);
    if (close(fd) < 0 && rc == 0)
        rc = snag_errorf(error, error_size, "cannot close configuration: %s", strerror(errno));
    return rc;
}

static bool
same_config_snapshot(const struct config_snapshot *left, const struct config_snapshot *right)
{
    return left->exists == right->exists &&
           (!left->exists || strcmp(left->sha256, right->sha256) == 0);
}

static bool
irc_config_equal(const struct snag_config *left, const struct snag_config *right)
{
    if (left->irc.listen_explicit != right->irc.listen_explicit ||
        strcmp(left->irc.listen, right->irc.listen) != 0 ||
        left->irc.client_count != right->irc.client_count ||
        strcmp(left->irc.model_nick, right->irc.model_nick) != 0 ||
        strcmp(left->irc.operator_nick, right->irc.operator_nick) != 0 ||
        left->irc.model_nick_implicit != right->irc.model_nick_implicit ||
        left->irc.operator_nick_implicit != right->irc.operator_nick_implicit ||
        strcmp(left->irc.room_name, right->irc.room_name) != 0 ||
        left->irc.history_lines != right->irc.history_lines)
        return false;
    for (size_t i = 0u; i < left->irc.client_count; ++i)
        if (strcmp(left->irc.clients[i], right->irc.clients[i]) != 0) return false;
    return true;
}

static int
apply_network(struct app_state *app, struct snag_config *candidate, char *error, size_t error_size)
{
    int rc = 0;

    if (snag_irc_normalize(candidate, error, error_size) < 0) return 1;
    if (irc_config_equal(app->config, candidate)) return 0;
    if (app->irc_supervised) {
        return snag_fail(error, error_size, EPERM, "The supervisor controls IRC connections.");
    }
    if (snag_irc_configure(app->irc, candidate, app->session.cwd, error, error_size) < 0) {
        char original[256], rollback[256] = {0};

        (void)snag_strcpy(original, sizeof(original), error[0] ? error : "IRC change failed");
        if (snag_irc_configure(
                app->irc, app->config, app->session.cwd, rollback, sizeof(rollback)) < 0)
            snag_errorf(error, error_size,
                "%s; restoration failed: %s; /status shows remaining roles", original,
                rollback[0] ? rollback : strerror(errno));
        else
            snag_errorf(error, error_size, "%s; previous roles restored", original);
        rc = 1;
    } else {
        app->config->irc = candidate->irc;
    }
    snag_irc_roles(app->irc, app->config);
    candidate->irc = app->config->irc;
    app->networked = snag_irc_enabled(app->config);
    if (snag_app_irc_snapshot(app, "topology", NULL, 0u) < 0 || tick_irc(app, NULL, 0u) < 0)
        return -1;
    return rc;
}

static void
merge_file_network(struct app_state *app, struct snag_config *candidate)
{
    const struct snag_irc_config *old = &app->irc_file_config;
    struct snag_irc_config file = candidate->irc;

    candidate->irc = app->config->irc;
    if (file.listen_explicit != old->listen_explicit || strcmp(file.listen, old->listen) != 0) {
        candidate->irc.listen_explicit = file.listen_explicit;
        memcpy(candidate->irc.listen, file.listen, sizeof(file.listen));
    }
    if (file.client_count != old->client_count ||
        memcmp(file.clients, old->clients, sizeof(file.clients)) != 0) {
        candidate->irc.client_count = file.client_count;
        memcpy(candidate->irc.clients, file.clients, sizeof(file.clients));
    }
    if (strcmp(file.model_nick, old->model_nick) != 0) {
        memcpy(candidate->irc.model_nick, file.model_nick, sizeof(file.model_nick));
        candidate->irc.model_nick_implicit = file.model_nick_implicit;
    }
    if (strcmp(file.operator_nick, old->operator_nick) != 0) {
        memcpy(candidate->irc.operator_nick, file.operator_nick, sizeof(file.operator_nick));
        candidate->irc.operator_nick_implicit = file.operator_nick_implicit;
    }
    if (strcmp(file.room_name, old->room_name) != 0)
        memcpy(candidate->irc.room_name, file.room_name, sizeof(file.room_name));
    if (file.history_lines != old->history_lines) candidate->irc.history_lines = file.history_lines;
}

static int
reload_config(struct app_state *app, char *error, size_t error_size)
{
    if (app->irc_supervised) {
        app->irc_history_sources_changed = true;
        snag_app_irc_private_close(app);
    }
    struct snag_config candidate;
    struct snag_config previous;
    struct snag_mcp *mcp_candidate = NULL;
    struct snag_model_cache cache = {0};
    const char *selected_provider =
        app->session.default_provider[0] ? app->session.default_provider : NULL;
    struct snag_irc_config file_network;
    int rc = 1;

#if SNAJPAGENT_VM
    revoke_direct_tail(app);
    managed_subscription_protection_lost(app);
    protected_turn_hold(app);
#endif
    snag_config_init(&candidate);
    if (!candidate.shell) {
        snag_errorf(error, error_size, "cannot initialize configuration defaults");
        goto out;
    }
    if (app->managed_config_sha256) {
        if (snag_config_load_snapshot(&candidate, app->config_path, app->store.root_path,
                app->managed_config_sha256, error, error_size) < 0)
            goto out;
        candidate.auto_update = false;
        candidate.allow_model_change = false;
    } else if (snag_config_load(&candidate, app->config_allow_create ? NULL : app->config_path,
                   app->store.root_path, error, error_size) < 0) {
        goto out;
    }
    file_network = candidate.irc;
    merge_file_network(app, &candidate);
    if (snag_irc_normalize(&candidate, error, error_size) < 0) goto out;
    if (!snag_config_provider(&candidate, selected_provider) ||
        (app->session.active_turn &&
            !snag_config_provider(&candidate, app->session.active_turn_provider)) ||
        (app->session.pending_input &&
            !snag_config_provider(
                &candidate, snag_json_string(app->session.pending_input, "provider")))) {
        (void)snag_fail(error, error_size, EINVAL,
            "reloaded configuration does not define the selected provider");
        goto out;
    }
    if (validate_prompt_candidate(app, &candidate, app->session.name) < 0) {
        (void)snag_fail(error, error_size, EINVAL,
            "reloaded prompt cannot be rendered with the current selection");
        goto out;
    }
    if (snag_auth_config_open(app->store.root_fd, app->cli->auth_dir ? &app->auth_directory : NULL,
            &candidate, error, error_size) < 0) {
        goto out;
    }
#if SNAJPAGENT_VM
    if (app->managed_subscription_primary &&
        !managed_subscription_account_valid(
            app, snag_config_provider(&candidate, "codex"), error, error_size))
        goto out;
#endif
#ifndef SNAJPAGENT_TEST_FIXTURE
    if (snag_auth_config_check(
            snag_config_provider(&candidate, selected_provider), error, error_size) < 0 ||
        (app->session.active_turn && snag_auth_config_check(snag_config_provider(&candidate,
                                                                app->session.active_turn_provider),
                                         error, error_size) < 0) ||
        (app->session.pending_input &&
            snag_auth_config_check(snag_config_provider(&candidate,
                                       snag_json_string(app->session.pending_input, "provider")),
                error, error_size) < 0)) {
        goto out;
    }
#endif
    for (size_t i = 0; i < candidate.secret_count; ++i) {
        char *value = NULL;
        if (snag_secret_source_resolve(&candidate.secrets[i], &value, error, error_size) < 0)
            goto out;
        snag_secret_bytes_free(value);
    }
    if (snag_model_cache_load(&app->store, &cache, error, error_size) < 0) goto out;
    candidate.mcp_credentials = app->config->mcp_credentials
        ? json_deep_copy(app->config->mcp_credentials) : json_array();
    if (!candidate.mcp_credentials) goto out;
    mcp_candidate = snag_mcp_open(app->store.root_fd, &candidate);
    if (!mcp_candidate) goto out;
    rc = apply_network(app, &candidate, error, error_size);
    if (rc != 0) goto out;
    snag_mcp_configure(app->mcp, mcp_candidate);
    mcp_candidate = NULL;
    snag_app_irc_summary_close(app);
    snag_provider_transport_close(&app->provider_transport);
    app->irc_summary_attempt_count = 0;
    previous = *app->config;
    *app->config = candidate;
    memset(&candidate, 0, sizeof(candidate));
    app->prompt_context.valid = false;
    app->settings_catalog_current = cache.providers != NULL;
    if (cache.providers) {
        snag_model_cache_free(&app->model_cache);
        app->model_cache = cache;
        memset(&cache, 0, sizeof(cache));
    }
    app->capacity_cache_error[0] = '\0';
    app->irc_file_config = file_network;
    app->turn_provider = snag_config_provider(app->config,
        app->session.active_turn ? app->session.active_turn_provider : selected_provider);
    if (!app->session.active_turn) {
        app->turn_model = app->session.default_model;
        app->turn_effort = snag_app_resolve_effort(app->session.default_effort);
    }
    rc = settings_adopted(app);
    snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_COLOR,
                               .data.value = snag_cli_color(app->cli, app->config->color)});
    snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_MARKDOWN,
                               .data.value = snag_cli_markdown(app->cli, app->config->markdown)});
    snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_COMMANDS,
                               .data.commands = {snag_commands, snag_command_count()}});
    snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_PAUSE,
                               .data.timing = {app->config->typing_pause_ms,
                                   app->config->prompt_tool_spinner_off_delay_ms}});
    snag_auth_config_close(&previous);
    snag_config_free(&previous);
out:
    snag_mcp_close(mcp_candidate);
    snag_model_cache_free(&cache);
    snag_auth_config_close(&candidate);
    snag_config_free(&candidate);
    return rc;
}

static int
suspend_external(void *opaque)
{
    struct app_state *app = opaque;
    if (app->ui.native) return snag_ui_session_control(&app->ui, SNAG_SESSION_SUSPEND, NULL, 0u);
    return snag_term_suspend();
}

static void
service_external(void *opaque)
{
    struct app_state *app = opaque;
    char error[256] = {0};
    /* Do not apply ordinary audio prompts while an external program owns input.
     * A lost native controller must close audio before replacement activates. */
    if (app->ui.native && !snag_ui_session_attachment(&app->ui) && snag_app_audio_service(app) < 0)
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    if (service_attachment(app, true) < 0) app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    /* The editor owns terminal input; the engine still owns live jobs and IRC. */
    if (snag_tools_service(0, snag_ui_wake_fd(&app->ui), error, sizeof(error)) < 0)
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    if (app->networked && tick_irc(app, error, sizeof(error)) < 0)
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    (void)snag_app_shutdown(app);
}

static int
run_config_editor(struct app_state *app, bool *success, char *error, size_t error_size)
{
    if (app->managed_config_sha256) {
        (void)snag_errorf(error, error_size,
            "The configuration is fixed for this managed session.");
        return 1;
    }
    const char *editor = getenv("EDITOR");

    if (app->transfer) {
        (void)snag_errorf(error, error_size, "Wait for the active terminal transfer to finish.");
        return 1;
    }
    if (!editor || !*editor) {
        (void)snag_fail(error, error_size, ENOENT, "$EDITOR is not set");
        return 1;
    }
    if (snag_ui_external(&app->ui, true, error, error_size) < 0) return -1;
    int rc = snag_editor_run(app->config_path, success, service_external, suspend_external, app,
        app->ui.native ? &app->ui.profile : NULL);
    int saved = errno;
    if (snag_ui_external(&app->ui, false, error, error_size) < 0) return -1;
    if (rc < 0) {
        errno = saved;
        return snag_errorf(error, error_size, "cannot run $EDITOR: %s", strerror(errno));
    }
    return 0;
}

static int
change_config(struct app_state *app, bool active)
{
    struct config_snapshot before;
    struct config_snapshot after;
    char error[256] = {0};
    bool editor_success = false;
    int rc;

    if (active || (!app->applying_controls && !app->session.pending_log))
        return request_control(app, SNAG_CONTROL_CONFIG, "/config");
    if (snapshot_config(app->config_path, &before, error, sizeof(error)) < 0)
        return app_error(app, error);
    rc = run_config_editor(app, &editor_success, error, sizeof(error));
    if (rc != 0) return rc < 0 ? -1 : app_error(app, error);
    error[0] = '\0';
    if (snapshot_config(app->config_path, &after, error, sizeof(error)) < 0)
        return app_error(app, error);
    if (same_config_snapshot(&before, &after)) {
        if (!editor_success)
            return app_error(app, "$EDITOR exited unsuccessfully; configuration unchanged");
        return app_textf(app, SNAG_UI_HOST, "configuration unchanged: %s", app->config_path);
    }
    error[0] = '\0';
    rc = reload_config(app, error, sizeof(error));
    if (rc != 0) {
        int render_rc = app_error(app, error[0] ? error : "configuration reload failed");
        return rc < 0 || render_rc < 0 ? -1 : 0;
    }
    if (!editor_success) {
        if (app_warning(app, "$EDITOR exited unsuccessfully after changing the configuration") < 0)
            return -1;
    }
    return app_textf(app, SNAG_UI_HOST, "configuration reloaded: %s", app->config_path);
}

static int
change_effort(struct app_state *app, const char *value, bool active)
{
    if (app->managed_config_sha256 && value)
        return app_error(app, managed_provider_settings);
    char error[256] = {0};
    char *copy = NULL;
    char *effort = NULL;
    if (!value) return show_setting(app, "effort", app->session.default_effort);
    copy = snag_strdup_checked(value, SNAG_CONFIG_EFFORT_MAX - 1u);
    if (copy) effort = trim_selector_part(copy);
    if (!effort || !snag_app_resolve_effort(effort)) {
        free(copy);
        return app_error(app, "effort exceeds the supported structural bounds");
    }
    if (record_model_selection(app, app->session.default_provider, app->session.default_model,
            effort, error, sizeof(error)) < 0) {
        (void)app_error(app, error[0] ? error : "effort preference could not be saved");
        free(copy);
        return -1;
    }
    free(copy);
    if (active && app->session.turn_fallback_active) app->model_switch_requested = true;
    return app_textf(app, SNAG_UI_HOST, "effort for %s: %s (until changed)",
        active ? "next response in this turn" : "next turn", app->session.default_effort);
}

static int
report_context(struct app_state *app, const struct snag_provider_config *provider,
    const struct snag_context_choice *choice)
{
    struct snag_model_capacity capacity;
    struct snag_model_limit_config rule;
    const struct snag_model_limit_config *rule_sources[3];
    struct snag_buf text = {.max = 4096u};
    char error[256] = {0};
    uint64_t selected;
    uint64_t compact_threshold;
    bool over_budget;
    int rc = -1;

    if (snag_app_context_preview(
            app, provider, app->session.default_model, choice, &capacity, error, sizeof(error)) < 0)
        return app_error(app, error[0] ? error : "context capacity could not be resolved");
    selected = capacity.selected_context_window_tokens;
    if (snag_buf_printf(&text, "context for %s: %s (until changed)",
            app->session.active_turn ? "next response in this turn" : "next turn",
            choice->mode == SNAG_CONTEXT_MODE_MAX ? "max (advertised maximum)"
            : choice->mode == SNAG_CONTEXT_MODE_TOKENS
                ? "explicit token window"
                : "default (configured or advertised working window)") < 0)
        goto out;
    if (snag_buf_append(&text, "\nselected=", strlen("\nselected=")) < 0) goto out;
    if (selected) {
        if (snag_buf_printf(&text, "%llu", (unsigned long long)selected) < 0) goto out;
    } else if (snag_buf_append(&text, "unknown", strlen("unknown")) < 0) {
        goto out;
    }
    if (snag_buf_printf(&text, " tokens · reserve=%llu · effective=%u%%",
            (unsigned long long)capacity.max_output_tokens,
            capacity.effective_context_window_percent) < 0 ||
        append_capacity_value(
            &text, "input-budget", capacity.hard_input_known, capacity.hard_input_tokens) < 0 ||
        append_compact_threshold(&text, provider, &capacity) < 0)
        goto out;
    compact_threshold = snag_model_compact_threshold(provider, &capacity);
    if (capacity.input_context_window_tokens &&
        capacity.input_context_window_tokens == capacity.hard_input_tokens &&
        capacity.hard_input_tokens < selected &&
        snag_buf_printf(&text,
            "\ninput ceiling: input_context_window_tokens=%llu from the saved catalog; "
            "/model cache refreshes advertised limits",
            (unsigned long long)capacity.input_context_window_tokens) < 0)
        goto out;
    if (choice->mode != SNAG_CONTEXT_MODE_DEFAULT &&
        snag_config_resolve_limits(
            app->config, provider->name, app->session.default_model, &rule, rule_sources) &&
        rule.context_window_tokens &&
        snag_buf_append(&text, "\nconfigured context rule is ignored by the session selection",
            strlen("\nconfigured context rule is ignored by the session selection")) < 0)
        goto out;
    over_budget = context_meter_matches(app, provider, app->session.default_model,
                      snag_app_resolve_effort(app->session.default_effort)) &&
                  ((capacity.hard_input_known &&
                       app->session.context_meter.input_tokens > capacity.hard_input_tokens) ||
                      (compact_threshold &&
                          app->session.context_meter.input_tokens >= compact_threshold));
    if (over_budget &&
        snag_buf_append(&text,
            "\nlast measured input has reached an active limit; "
            "compaction depends on the next request's accounting",
            strlen(
                "\nlast measured input has reached an active limit; "
                "compaction depends on the next request's accounting")) <
            0)
        goto out;
    if (snag_buf_terminate(&text) < 0) goto out;
    rc = snag_app_report(app, SNAG_UI_HOST, (const char *)text.data);
out:
    snag_buf_free(&text);
    return rc;
}

static int
change_context(struct app_state *app, const char *value, bool active)
{
    const struct snag_provider_config *provider = next_provider(app);
    struct snag_context_choice choice = {SNAG_CONTEXT_MODE_DEFAULT, 0u};
    struct snag_model_capacity capacity;
    char error[256] = {0};
    char *copy = NULL;
    char *word = NULL;
    char *end = NULL;
    bool save = false;

    if (!provider)
        return app_error(app, "selected provider is not present in the current configuration");
    choice.mode = app->session.context_mode;
    choice.tokens = app->session.context_tokens;
    if (!value) return report_context(app, provider, &choice);
    if (app->managed_config_sha256) return app_error(app, managed_provider_settings);
    copy = snag_strdup_checked(value, SNAG_CONFIG_PATH_MAX);
    if (!copy) return app_error(app, "context selector is too long");
    word = copy;
    while (*word && isspace((unsigned char)*word)) ++word;
    end = word + strlen(word);
    while (end > word && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    if (!*word) {
        free(copy);
        return report_context(app, provider, &choice);
    }
    end = word;
    while (*end && !isspace((unsigned char)*end)) ++end;
    if (*end) {
        *end++ = '\0';
        char *suffix = trim_selector_part(end);
        if (strcmp(suffix, "s") && strcmp(suffix, "save")) {
            free(copy);
            return app_error(app, "context accepts default, max, or a token count with s/save");
        }
        save = true;
    }
    if (snag_model_parse_context(word, &choice, error, sizeof(error)) < 0) {
        free(copy);
        return app_error(app, error);
    }
    free(copy);
    /* Resolve the candidate before recording it: an impossible choice must not
     * reach the session log, and the operator sees the reconciled reserve and
     * compaction budget for the choice they made. */
    if (snag_app_context_preview(app, provider, app->session.default_model, &choice, &capacity,
            error, sizeof(error)) < 0)
        return app_error(app, error[0] ? error : "context capacity could not be resolved");
    if (save &&
        snag_config_save_context(app->config, app->config_path, app->config_allow_create,
            provider->name, app->session.default_model, capacity.selected_context_window_tokens,
            error, sizeof(error)) < 0)
        return app_error(app, error[0] ? error : "context default could not be saved");
    if (record_context_selection(app, &choice, error, sizeof(error)) < 0)
        return app_error(app, error[0] ? error : "context selection could not be saved");
    if (active && app->session.turn_fallback_active) app->model_switch_requested = true;
    int rc = report_context(app, provider, &choice);
    if (rc < 0) return rc;
    return save ? app_textf(app, SNAG_UI_HOST, "configuration saved: %s", app->config_path) : 0;
}

static int
select_view(struct app_state *app, enum snag_render_view view, bool active)
{
    char error[256] = {0};
    if (snag_ui_send(&app->ui,
            (struct snag_ui_command){.kind = SNAG_UI_VIEW, .data.value = view}) < 0)
        return -1;
    if (snag_app_save_resume_options(app, error, sizeof(error)) < 0) return app_error(app, error);
    return set_input_prompt(app, active);
}
/* Repeated requests cannot queue another switch while a repaint is in flight. */
static int
user_switch_view(struct app_state *app, enum snag_render_view view, bool active)
{
    if (snag_ui_view(&app->ui) == view) return select_view(app, view, active);
    if (app->switch_target != SNAG_RENDER_VIEW_COUNT &&
        snag_ui_view(&app->ui) != app->switch_target &&
        snag_monotonic_ms() < app->switch_deadline_ms)
        return 0;
    if (select_view(app, view, active) < 0) return -1;
    app->switch_target = view;
    app->switch_deadline_ms = snag_monotonic_ms() + 500u;
    return 0;
}

static int
toggle_view(struct app_state *app)
{
    enum snag_render_view view;

    view = snag_ui_view(&app->ui) == SNAG_RENDER_CHAT ? SNAG_RENDER_ROLLOUT : SNAG_RENDER_CHAT;
    return user_switch_view(app, view, app->session.active_turn);
}
static int
network_command(struct app_state *app, const char *line, bool *handled)
{
    struct snag_config candidate = *app->config;
    struct snag_irc_config *config = &candidate.irc;
    char copy[SNAG_CONFIG_IRC_ENDPOINT_MAX + 32u], error[512] = {0};
    char *words[4], *save = NULL, *word;
    size_t count = 0u;
    bool server, connect, disconnect;
    const char *endpoint;
    int rc;

    server = strncmp(line, "/server", 7u) == 0 && (!line[7] || isspace((unsigned char)line[7]));
    connect = strncmp(line, "/connect", 8u) == 0 && (!line[8] || isspace((unsigned char)line[8]));
    disconnect =
        strncmp(line, "/disconnect", 11u) == 0 && (!line[11] || isspace((unsigned char)line[11]));
    *handled = server || connect || disconnect;
    if (!*handled) return 0;
    if (app->managed_config_sha256) {
        return app_error(app, app->irc_supervised ? "The supervisor controls IRC connections." :
            "IRC is disabled for this managed session.");
    }
    /* Model tools mutate live owners directly. Start terminal commands from
     * those authoritative roles so /disconnect also sees tool-created clients. */
    if (app->irc) snag_irc_roles(app->irc, &candidate);
    if (!snag_strcpy(copy, sizeof(copy), line))
        return app_error(app, "network command is too long");
    for (word = strtok_r(copy, " \t", &save); word && count < 4u;
        word = strtok_r(NULL, " \t", &save))
        words[count++] = word;
    if (!count || count == 4u || (!server && count > 2u))
        return app_error(app,
            "usage: /server [start [ENDPOINT]|stop], /connect [ENDPOINT], /disconnect [ENDPOINT]");
    if (server) {
        if (count == 1u)
            return app_reportf(app,
                config->listen_explicit ? "hosting %s"
                                        : "hosting is off; use /server start [ENDPOINT]",
                config->listen);
        if (count == 2u && strcmp(words[1], "stop") == 0) {
            if (!config->listen_explicit)
                return app_textf(
                    app, SNAG_UI_HOST, "hosting is already off; outgoing connections unchanged");
            config->listen_explicit = false;
        } else if (count >= 2u && strcmp(words[1], "start") == 0) {
            endpoint = count == 3u ? words[2] : "localhost:6667";
            if (config->listen_explicit) {
                if (snag_irc_endpoint_equal(config->listen, endpoint))
                    return app_textf(app, SNAG_UI_HOST, "already hosting %s", config->listen);
                return app_error(app, "already hosting another endpoint; use /server stop first");
            }
            if (!snag_strcpy(config->listen, sizeof(config->listen), endpoint))
                return app_error(app, "IRC endpoint is too long");
            config->listen_explicit = true;
        } else {
            return app_error(app, "usage: /server [start [ENDPOINT]|stop]");
        }
    } else if (connect) {
        endpoint = count == 2u ? words[1] : "localhost:6667";
        if (config->listen_explicit && snag_irc_endpoint_equal(config->listen, endpoint))
            return app_textf(
                app, SNAG_UI_HOST, "already hosting %s; no self-connection needed", endpoint);
        for (size_t i = 0u; i < config->client_count; ++i)
            if (snag_irc_endpoint_equal(config->clients[i], endpoint))
                return app_textf(
                    app, SNAG_UI_HOST, "outgoing connection already configured: %s", endpoint);
        if (config->client_count == SNAG_CONFIG_IRC_CLIENT_MAX)
            return app_error(app, "at most 16 outgoing connections are supported");
        if (!snag_strcpy(
                config->clients[config->client_count], sizeof(config->clients[0]), endpoint))
            return app_error(app, "IRC endpoint is too long");
        ++config->client_count;
    } else {
        size_t index;

        if (!config->client_count)
            return app_textf(app, SNAG_UI_HOST, "no outgoing connections; hosting unchanged");
        if (count == 1u) {
            config->client_count = 0u;
            memset(config->clients, 0, sizeof(config->clients));
        } else {
            for (index = 0u; index < config->client_count; ++index)
                if (snag_irc_endpoint_equal(config->clients[index], words[1])) break;
            if (index == config->client_count)
                return app_textf(
                    app, SNAG_UI_HOST, "outgoing endpoint is not configured: %s", words[1]);
            memmove(config->clients + index, config->clients + index + 1u,
                (--config->client_count - index) * sizeof(config->clients[0]));
            memset(config->clients[config->client_count], 0, sizeof(config->clients[0]));
        }
    }
    rc = apply_network(app, &candidate, error, sizeof(error));
    if (rc != 0) return rc < 0 ? -1 : app_error(app, error);
    if (connect)
        return app_textf(app, SNAG_UI_HOST,
            "outgoing connection added; /status shows connection state; /chat opens public chat");
    if (disconnect)
        return app_textf(app, SNAG_UI_HOST, "outgoing connection%s removed; hosting unchanged",
            count == 1u ? "s" : "");
    return app_textf(app, SNAG_UI_HOST,
        config->listen_explicit ? "hosting started on %s; /chat opens public chat"
                                : "hosting stopped; outgoing connections unchanged",
        config->listen);
}

int
snag_app_irc_select_conversation(
    struct app_state *app, const struct snag_irc_conversation_target *target)
{
#if SNAJPAGENT_VM
    if (app->view_command) {
        json_t *route = snag_irc_conversation_route(target);
        if (!route) return -1;
        json_decref(app->view_command->selection);
        app->view_command->selection = route;
        if (app->view_command->chained) {
            app->ui.input_conversation = *target;
            app->ui.input_view = SNAG_RENDER_CHAT;
        }
        return 0;
    }
#endif
    return snag_ui_send(&app->ui,
        (struct snag_ui_command){.kind = SNAG_UI_CONVERSATION_SELECT, .data.conversation = target});
}

static int
send_operator_conversation(
    struct app_state *app, const char *line, const char *text, enum snag_irc_event_kind kind)
{
    struct snag_irc_conversation_target frozen = app->ui.input_conversation;
    const struct snag_irc_conversation_target *target = &frozen;
    char id[SNAG_ID_HEX_LEN + 1u] = {0};
    if (app->ui.input_interface && app->ui.view_request[0]) {
        memcpy(id, app->ui.view_request, sizeof(id));
        app->ui.view_request[0] = '\0';
    }
    char error[256] = {0};
    struct snag_buf report = {.max = SNAG_MAX_IRC_SNAPSHOT};
    int rc;
    if (target->identity != SNAG_IRC_OPERATOR) {
        rc = snag_fail(error, sizeof(error), EACCES,
            "Viewing the model's chat; use %s %s to reply as yourself",
            target->kind == SNAG_IRC_QUERY ? "/query" : "/chat",
            target->kind == SNAG_IRC_QUERY ? target->peer : target->room);
    } else if (kind != SNAG_IRC_MESSAGE && kind != SNAG_IRC_NOTICE) {
        rc = snag_fail(error, sizeof(error), EINVAL, "this command requires a channel");
    } else {
        rc = snag_app_irc_conversation_send(
            app, target, kind, text, false, &report, error, sizeof(error));
    }
    bool accepted = report.len != 0u;
    if (id[0]) {
        int result =
            snag_ui_view_result(&app->ui, id, rc == 0 || accepted ? "committed" : "rejected",
                app->session.next_seq - 1u, rc < 0 ? error : "irc_event_v2");
        snag_buf_free(&report);
        return result;
    }
    if (rc < 0) {
        if (target->kind == SNAG_IRC_QUERY && snag_irc_stream_endpoint_valid(target->endpoint)) {
            snag_buf_free(&report);
            return snag_ui_irc_private_text(&app->ui, SNAG_UI_ERROR, "IRC query send failed",
                target);
        }
        if (snag_buf_printf(&report, "%s", error[0] ? error : "conversation send failed") < 0 ||
            snag_buf_terminate(&report) < 0 || app_error(app, (const char *)report.data) < 0)
            goto fail;
        if (!accepted && snag_ui_restore_input(&app->ui, line) < 0) goto fail;
    }
    snag_buf_free(&report);
    return 0;
fail:
    snag_buf_free(&report);
    return -1;
}

static int
send_operator_routed(
    struct app_state *app, const char *line, const char *text, enum snag_irc_event_kind kind)
{
    char error[256] = {0};
    int rc;
    if (snag_app_room_work_held(app)) {
        if (app->ui.view_request[0])
            return snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u,
                "room is held");
        return terminal_composer_input(&app->ui) ? snag_ui_restore_input(&app->ui, line) : 0;
    }
    bool show = app->ui.input_route.count > 1u;
    uint32_t destination;
    size_t body;
    enum snag_irc_target_command command =
        snag_irc_target_parse(line, strlen(line), &destination, &body);
    if (app->ui.input_view == SNAG_RENDER_CHAT && app->ui.input_conversation.conversation[0] &&
        kind != SNAG_IRC_NICK && command == SNAG_IRC_TARGET_NONE)
        return send_operator_conversation(app, line, text, kind);

    struct snag_buf report = {.max = 8192u};
    rc = snag_irc_send_route(
        app->irc, &app->ui.input_route, false, kind, text, &report, error, sizeof(error));
    if ((rc == 0 || rc == 2) && persist_session(app, error, sizeof(error)) < 0) {
        snag_buf_reset(&report);
        rc = -1;
    }
    for (size_t i = 0u; i < app->irc_destinations.count; ++i)
        if (app->irc_destinations.items[i].target.id == app->ui.selection.id &&
            !app->irc_destinations.items[i].joined)
            show = true;
    if (rc != 0 || show) {
        if (snag_buf_terminate(&report) < 0 ||
            snag_ui_text(&app->ui, rc == 0 ? SNAG_UI_HOST : SNAG_UI_WARNING,
                report.len > 1u ? (const char *)report.data : error) < 0)
            rc = -1;
    }
    snag_buf_free(&report);
    if (rc == 1) return snag_ui_restore_input(&app->ui, line);
    return rc < 0 ? -1 : 0;
}

static int
change_nick(struct app_state *app, const char *line)
{
    const char *model_nick = app->irc ? snag_irc_model_nick(app->irc) : NULL;
    const char *operator_nick = app->irc ? snag_irc_operator_nick(app->irc) : NULL;
    const char *start = line + 5u;
    const char *end;
    struct snag_buf nick = {.max = 64u * 1024u};
    int rc;

    while (isspace((unsigned char)*start)) ++start;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1])) --end;
    if (end == start) {
        return app_reportf(app, "model nick: %s\noperator nick: %s",
            model_nick && *model_nick ? model_nick : "<none>",
            operator_nick && *operator_nick ? operator_nick : "<none>");
    }
    if (app->irc_supervised) return app_error(app, "Managed IRC nicknames are fixed.");
    if (snag_buf_printf(&nick, "%.*s", (int)(end - start), start) < 0 ||
        snag_buf_terminate(&nick) < 0) {
        snag_buf_free(&nick);
        return -1;
    }
    rc = send_operator_routed(app, line, (const char *)nick.data, SNAG_IRC_NICK);
    snag_buf_free(&nick);
    return rc;
}

static const char *
effective_steering(struct app_state *app, bool *overridden)
{
    const struct snag_model_limit_config *limit;
    const struct snag_provider_config *provider;

    if (app->session.steering_override && *app->session.steering_override) {
        if (overridden) *overridden = true;
        return app->session.steering_override;
    }
    provider = next_provider(app);
    if (provider) {
        limit =
            snag_config_model_limit_exact(app->config, provider->name, app->session.default_model);
        if (limit && limit->steering[0]) {
            if (overridden) *overridden = false;
            return limit->steering;
        }
    }
    if (overridden) *overridden = false;
    return "mentions";
}

static int
change_steering(struct app_state *app, const char *line)
{
    const char *start = line + 9u;
    const char *end;
    char error[256] = {0};
    char mode[16];
    size_t len;
    bool overridden;
    const char *effective;

    while (isspace((unsigned char)*start)) ++start;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1])) --end;
    if (end == start) {
        effective = effective_steering(app, &overridden);
        return app_reportf(app, "steering for next turn: %s (%s)", effective,
            overridden ? "session override" : "config");
    }
    len = (size_t)(end - start);
    if (len >= sizeof(mode)) return app_error(app, "usage: /steering [mentions|all|clear]");
    memcpy(mode, start, len);
    mode[len] = '\0';
    if (strcmp(mode, "clear") == 0) {
        mode[0] = '\0';
    } else if (strcmp(mode, "mentions") != 0 && strcmp(mode, "all") != 0) {
        return app_error(app, "usage: /steering [mentions|all|clear]");
    }
    if (snag_app_commit_event(
            app, "steering_updated", json_pack("{s:s}", "mode", mode), error, sizeof(error)) < 0)
        return app_error(app, error[0] ? error : "steering could not be updated");
    effective = effective_steering(app, &overridden);
    return app_textf(app, SNAG_UI_HOST, "steering for next turn: %s (%s)", effective,
        overridden ? "session override" : "config");
}

static int
change_banner(struct app_state *app, const char *line)
{
    const char *start = line + 7u;
    const char *end;
    struct snag_buf text = {.max = SNAG_BANNER_MAX + 1u};
    char error[256] = {0};
    int rc;

    while (isspace((unsigned char)*start)) ++start;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1])) --end;
    if (end == start) {
        if (!app->session.banner_text || !*app->session.banner_text)
            return app_reportf(app, "banner: none");
        return app_reportf(app, "banner:\n%s", app->session.banner_text);
    }
    if ((size_t)(end - start) == 5u && strncmp(start, "clear", 5u) == 0) {
        if (snag_app_commit_event(
                app, "banner_updated", json_pack("{s:s}", "text", ""), error, sizeof(error)) < 0)
            return app_error(app, error[0] ? error : "banner could not be cleared");
        return app_textf(app, SNAG_UI_HOST, "banner cleared");
    }
    if (snag_buf_printf(&text, "%.*s", (int)(end - start), start) < 0 ||
        snag_buf_terminate(&text) < 0) {
        snag_buf_free(&text);
        return -1;
    }
    if (!snag_text_valid((const char *)text.data, 1u, SNAG_BANNER_MAX)) {
        snag_buf_free(&text);
        return app_error(app, "banner must be nonblank valid UTF-8 within 4 KiB");
    }
    rc = snag_app_commit_event(app, "banner_updated",
        json_pack("{s:s}", "text", (const char *)text.data), error, sizeof(error));
    snag_buf_free(&text);
    if (rc < 0) return app_error(app, error[0] ? error : "banner could not be updated");
    return app_textf(
        app, SNAG_UI_HOST, "banner updated; echoed after compaction and at next-turn start");
}

static int
handle_destination_command(struct app_state *app, const char *line, bool *handled)
{
    uint32_t id;
    size_t body;
    enum snag_irc_target_command command = snag_irc_target_parse(line, strlen(line), &id, &body);

    *handled = command != SNAG_IRC_TARGET_NONE;
    if (command == SNAG_IRC_TARGET_NONE) return 0;
    if (command == SNAG_IRC_TARGET_INVALID) {
        if (app_error(app, "use /N to select, /N TEXT to send once, or /all TEXT") < 0) return -1;
        return snag_ui_restore_input(&app->ui, line);
    }
    if (command == SNAG_IRC_TARGET_SELECT)
        return snag_ui_send(
                   &app->ui, (struct snag_ui_command){.kind = SNAG_UI_SELECT, .data.value = id}) < 0
                   ? app_error(app, "destination unavailable; use /names")
                   : 0;
    if (command == SNAG_IRC_TARGET_SEND && !app->ui.input_route.count) {
        char error[96u];
        (void)snprintf(error, sizeof(error), "destination %u is unavailable; use /names", id);
        if (app_error(app, error) < 0) return -1;
        return snag_ui_restore_input(&app->ui, line);
    }
    return send_operator_routed(app, line, line + body, SNAG_IRC_MESSAGE);
}

/* The current transport/tool invocation has unwound before this function runs.
 * An editor is an external effect: journal its start and never relaunch an
 * ambiguous previous invocation automatically after a crash. */
static int
apply_controls(struct app_state *app)
{
    if (app->applying_controls || app->session.response_open || app->session.pending_call_count)
        return 0;
    unsigned int deferred = 0u;
    if (!app->session.pending_controls) {
        app->control_requested = false;
        return 0;
    }
    app->applying_controls = true;
    app->control_requested = false;
    if (!app->session.active_turn && !app->input_closed) {
        app->steering_requested = false;
    }
    int result = 0;
    while (app->session.pending_controls & ~deferred) {
        if (app->input_closed || snag_ui_leaving(&app->ui)) break;
        unsigned int pending = app->session.pending_controls & ~deferred;
        unsigned int bit = 0u;
        unsigned int index = 0u;
        uint64_t first = UINT64_MAX;
        for (unsigned int i = 0u; i < 7u; ++i)
            if ((pending & (1u << i)) && app->session.control_seq[i] < first) {
                first = app->session.control_seq[i];
                bit = 1u << i;
                index = i;
            }
        if (!bit) {
            result = -1;
            break;
        }
        uint64_t failures = app->session.write_failures;
        char error[256] = {0};
        bool started = (app->session.started_controls & bit) != 0u;
        if (!started && commit_event(app, "control_started",
                            json_pack("{s:i}", "control", (int)bit), error, sizeof(error)) < 0) {
            result = -1;
            break;
        }
        int rc = 0;
        bool exit_now = false, handled = false;
#if SNAJPAGENT_VM
        bool terminal = app->view_terminal && (app->view_terminal->controls & bit);
        bool notification = !terminal && (app->view_controls & bit);
        struct snag_buf *previous_app_report = app->command_report;
        struct snag_buf *previous_report = app->ui.command_report;
        bool previous_passthrough = app->ui.command_report_passthrough;
        bool previous_error = app->ui.command_error;
        if (notification) {
            struct snag_buf *report = &app->view_control_reports[index];
            report->max = SIZE_MAX;
            if (!report->len && snag_buf_printf(report, "%s\n", view_control_names[index]) < 0) {
                result = -1;
                break;
            }
            app->command_report = report;
        }
        if (terminal || notification) {
            app->ui.command_report = terminal ? &app->view_terminal->report : app->command_report;
            app->ui.command_report_passthrough = terminal;
            app->ui.command_error = false;
        }
#else
        (void)index;
#endif /* SNAJPAGENT_VM */
        if (bit == SNAG_CONTROL_RELOAD) {
            rc = reload_config(app, error, sizeof(error));
            if (!rc)
                rc = app_textf(app, SNAG_UI_HOST, "configuration reloaded: %s", app->config_path);
        } else if (bit == SNAG_CONTROL_CONFIG) {
            if (started) {
                (void)app_warning(app, "Previous configuration editor outcome is uncertain; "
                                       "reloading the saved file without reopening the editor.");
                rc = reload_config(app, error, sizeof(error));
            } else
                rc = change_config(app, false);
        } else if (bit == SNAG_CONTROL_CACHE) {
            rc = change_model(app, "cache", false);
        } else if (bit == SNAG_CONTROL_COMPACT) {
            if (!snag_app_model_enabled(app)) {
                rc = app_error(app, "model none: compaction is disabled");
            } else if (!app->execute && snag_ui_hold(&app->ui, app->session.active_turn) < 0) {
                result = rc = -1;
            } else {
                rc = app->session.compact_control_image_boundary
                         ? snag_app_compact_image_boundary(app, error, sizeof(error))
                         : snag_app_compact_requested(app, error, sizeof(error));
            }
        } else if (bit == SNAG_CONTROL_DELETE) {
            rc = snag_app_lifecycle_command(app, "/delete", &handled, &exit_now);
        }
        /* Retired archive controls finish without an effect when old sessions resume. */
        if (error[0] && app_error(app, error) < 0) result = -1;
#if SNAJPAGENT_VM
        if (terminal || notification) {
            bool failed = rc < 0 || app->ui.command_error || result < 0;
            if (terminal) app->view_terminal->failed |= failed;
            if (notification && failed) app->view_control_errors |= bit;
            app->command_report = previous_app_report;
            app->ui.command_report = previous_report;
            app->ui.command_report_passthrough = previous_passthrough;
            app->ui.command_error = previous_error;
        }
#endif
        if (result < 0) break;
        if (bit == SNAG_CONTROL_DELETE && exit_now && app->session.delete_requested) {
            app->input_closed = true;
            break; /* Deleted journal can no longer record a completion. */
        }
        if (app->session.write_failures != failures || app->session.append_rollback_pending) {
            result = -1;
            break; /* Preserve intent when its effects could not be recorded. */
        }
        if (rc == SNAG_APP_COMPACT_DEFERRED) {
            deferred |= bit;
            continue;
        }
        if (commit_event(app, "control_finished", json_pack("{s:i}", "control", (int)bit), error,
                sizeof(error)) < 0) {
            result = -1;
            break;
        }
#if SNAJPAGENT_VM
        if (terminal) {
            app->view_terminal->controls &= ~bit;
            if (view_terminal_finish(app) < 0) {
                result = -1;
                break;
            }
        }
        if (notification && view_control_publish(app, index, rc > 0) < 0) {
            result = -1;
            break;
        }
#endif
        if (exit_now) {
            app->input_closed = true;
            break;
        }
        if (bit == SNAG_CONTROL_COMPACT && rc == 2) {
            if (!app->session.active_turn && snag_app_queue_arm(app, false) < 0) result = -1;
            break;
        }
        if (rc < 0 && bit != SNAG_CONTROL_COMPACT) {
            result = -1;
            break;
        }
    }
    app->applying_controls = false;
    if (result == 0 && !app->session.pending_controls && app->turn_prompt_seen &&
        app->session.active_turn && app->ui.opened && !app->execute && !app->input_closed &&
        set_input_prompt(app, true) < 0)
        result = -1;
    return result;
}

static const char goal_actions_text[] =
    "goal actions: status, add TEXT, set [ID] TEXT, pause [ID], resume [ID], "
    "lock [ID], unlock [ID], complete [ID], cancel [ID], clear [ID], help";

static int
state_command(struct app_state *app, const char *line, bool active)
{
    const char *argument = line + 6u;

    while (isspace((unsigned char)*argument)) ++argument;
    if (!*argument) {
        if (render_status(app) < 0) return -1;
        if (snag_app_goal_command(app, "/goal", active) < 0) return -1;
        return snag_app_report(app, SNAG_UI_HOST, goal_actions_text);
    }
    if (strncmp(argument, "goal", 4u) == 0 &&
        (!argument[4] || isspace((unsigned char)argument[4]))) {
        if (!argument[4]) {
            if (snag_app_goal_command(app, "/goal", active) < 0) return -1;
            return snag_app_report(app, SNAG_UI_HOST, goal_actions_text);
        }
        size_t rest = strlen(argument + 4u);
        char *mapped = malloc(5u + rest + 1u);
        int rc;

        if (!mapped) return snag_errno(ENOMEM);
        memcpy(mapped, "/goal", 5u);
        memcpy(mapped + 5u, argument + 4u, rest + 1u);
        rc = snag_app_goal_command(app, mapped, active);
        free(mapped);
        return rc;
    }
    return app_error(app, "unknown /state section; use /state, /state goal, or /help");
}

static int
handle_common_command(
    struct app_state *app, const char *line, bool active, bool *handled, bool *prompt_ready)
{
    char error[256] = {0};

    *handled = true;
    *prompt_ready = false;
    {
        int rc = snag_app_running_command(app, line, handled);
        if (rc || *handled) return rc;
        rc = snag_app_skills_command(app, line, handled);
        if (*handled) return rc;
        if (!strncmp(line, "/skills use ", 12u)) return 0;
        rc = snag_app_voice_command(app, line, handled);
        if (*handled) return rc;
        rc = snag_app_audio_command(app, line, handled);
        if (*handled) return rc;
        if ((app->audio || app->voice) &&
            (!strncmp(line, "/attach", 7u) || !strcmp(line, "/receive") ||
                !strcmp(line, "/receive -d"))) {
            *handled = true;
            return app_error(app, "Stop local audio before preparing an attachment.");
        }
        rc = snag_app_media_command(app, line, handled);
        if (*handled) return rc;
        rc = network_command(app, line, handled);

        if (*handled) return rc;
        *handled = true;
    }
    if (strcmp(line, "/help") == 0 || strcmp(line, "/?") == 0) return snag_app_help(app, NULL);
    if (snag_verbosity_command(line, strlen(line))) {
        unsigned int level = snag_ui_verbosity(&app->ui);
        bool pane = app->ui.input_interface && app->ui.input_verbosity >= 0;
        if (pane) level = (unsigned int)app->ui.input_verbosity;
#if SNAJPAGENT_VM
        if (pane && app->view_command && app->view_command->verbosity >= 0)
            level = (unsigned int)app->view_command->verbosity;
#endif
        char feedback[192];
        enum snag_render_view view = app->ui.input_interface ? app->ui.input_view :
            snag_ui_view(&app->ui);
        if (!snag_verbosity_apply(line, &level, view, feedback, sizeof(feedback)))
            return app_error(app, feedback);
#if SNAJPAGENT_VM
        if (pane && app->view_command) app->view_command->verbosity = (int)level;
#endif
        if (!pane && level != snag_ui_verbosity(&app->ui) &&
            snag_ui_set_verbosity(&app->ui, level) < 0) return -1;
        if (!pane && snag_app_save_resume_options(app, error, sizeof(error)) < 0)
            return app_error(app, error);
        return app_reportf(app, "%s", feedback);
    }
    if (strncmp(line, "/compact", 8u) == 0 && (!line[8] || isspace((unsigned char)line[8]))) {
        const char *rest = line + 8u;
        while (isspace((unsigned char)*rest)) ++rest;
        if (*rest) return app_error(app, "usage: /compact");
        if (!snag_app_model_enabled(app))
            return app_error(app, "model none: compaction is disabled");
        if (!app->session.turn_count)
            return app_textf(app, SNAG_UI_HOST, "nothing to compact before the first prompt");
        return request_control(app, SNAG_CONTROL_COMPACT, "/compact");
    }
    if (active && !strcmp(line, "/delete")) return request_control(app, SNAG_CONTROL_DELETE, line);
    if (active && !strcmp(line, "/next")) {
        if (!app->session.pending_queue_count) return app_error(app, "future-turn queue is empty");
        if (snag_app_queue_arm(app, true) < 0) return -1;
        return app_textf(app, SNAG_UI_HOST, "queued work armed for the next full turn");
    }
    if (!strcmp(line, "/retry")) {
        if (!active) return app_error(app, "no failed turn to retry");
        app->yield_requested = app->tool_waiting;
        return request_control(app, SNAG_CONTROL_RETRY, "/retry");
    }
    if (!strncmp(line, "/retry", 6u) && isspace((unsigned char)line[6])) {
        const char *argument = line + 6u;
        while (isspace((unsigned char)*argument)) ++argument;
        if (strncmp(argument, "auto", 4u) || (argument[4] && !isspace((unsigned char)argument[4])))
            return app_error(app, "usage: /retry auto [on|off]");
        argument += 4u;
        while (isspace((unsigned char)*argument)) ++argument;
        return change_retry_auto(app, argument);
    }
    if (active && strcmp(line, "/exit") == 0) {
#if SNAJPAGENT_VM
        revoke_direct_tail(app);
#endif
        app->input_closed = true;
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
        return 0;
    }
    if (strcmp(line, "/yield") == 0) {
        if (!app->tool_waiting && !app->transfer_waiting)
            return app_textf(app, SNAG_UI_HOST, "No active tool wait to yield.");
        char error[256] = {0};
        if ((app->session.pending_call_count || app->session.process_count) &&
            commit_event(app, "turn_yield_requested",
                json_pack("{s:s}", "turn_id", app->session.active_turn_id), error,
                sizeof(error)) < 0)
            return -1;
        app->yield_requested = true;
        return app_textf(
            app, SNAG_UI_HOST, app->transfer_waiting ?
                "Operator requested transfer yield; transfer continues in the background." :
                "Operator requested tool yield; returning control to the model.");
    }
    if (strcmp(line, "/status") == 0) return render_status(app);
    if ((!strncmp(line, "/session", 8u) && (!line[8] || isspace((unsigned char)line[8]))) ||
        (!strncmp(line, "/s", 2u) && (!line[2] || isspace((unsigned char)line[2])))) {
        const char *argument = line + (line[2] == 'e' ? 8u : 2u);
        char error[256] = {0};
        while (isspace((unsigned char)*argument)) ++argument;
        size_t len = strlen(argument);
        while (len && isspace((unsigned char)argument[len - 1u])) --len;
        if ((len == 1u && argument[0] == 'd') || (len == 6u && !strncmp(argument, "detach", 6u))) {
            if (!app->ui.native) return app_error(app, "native attachment is unavailable here");
            write_resume_command(app, app->program, app->store.root_path);
            if (snag_ui_session_control(&app->ui, SNAG_SESSION_DETACH, NULL, 0u) < 0)
                return app_error(app, "cannot detach terminal client");
            return 0;
        }
        size_t verb = 0u;
        while (verb < len && !isspace((unsigned char)argument[verb])) ++verb;
        if (verb == 4u && !strncmp(argument, "name", 4u)) {
            while (verb < len && isspace((unsigned char)argument[verb])) ++verb;
            json_t *name = json_stringn(argument + verb, len - verb);
            if (!name || !snag_session_name_valid(json_string_value(name))) {
                json_decref(name);
                return app_error(app, "usage: /session name NAME (nonempty single-line UTF-8)");
            }
            if (!app->execute &&
                validate_prompt_candidate(app, app->config, json_string_value(name)) < 0) {
                json_decref(name);
                return app_error(app, "session name does not fit the configured prompt");
            }
            if (commit_event(app, "session_named", json_pack("{s:o}", "name", name), error,
                    sizeof(error)) < 0 ||
                persist_session(app, error, sizeof(error)) < 0)
                return app_error(app, error);
            return app_textf(app, SNAG_UI_HOST, "session name: %s", app->session.name);
        }
        if ((verb == 1u && argument[0] == 'a') ||
            (verb == 6u && !strncmp(argument, "attach", 6u))) {
            if (app->managed_config_sha256)
                return app_error(app, "You can't switch sessions from this managed terminal.");
            if (!app->ui.native) return app_error(app, "native attachment is unavailable here");
            while (verb < len && isspace((unsigned char)argument[verb])) ++verb;
            if (len == verb || len - verb > SNAG_ID_HEX_LEN)
                return app_error(
                    app, "usage: /session attach|a ID (unique 1..32 character prefix)");
            char prefix[SNAG_ID_HEX_LEN + 1u];
            memcpy(prefix, argument + verb, len - verb);
            prefix[len - verb] = '\0';
            struct snag_session target;
            snag_session_init(&target);
            int rc = snag_session_locate(
                &app->store, &target, prefix, list_row, app, error, sizeof(error));
            if (!rc && !strcmp(target.id, app->session.id))
                rc = snag_errorf(error, sizeof(error), "already attached to this session");
            if (!rc) {
                rc = snag_app_voice_switch_request(app, target.id, error, sizeof(error));
                if (rc > 0 && snag_ui_session_control(&app->ui, SNAG_SESSION_SWITCH, target.id,
                                  strlen(target.id)) < 0) {
                    rc = snag_errorf(
                        error, sizeof(error), "cannot switch terminal: %s", strerror(errno));
                }
            }
            snag_session_close(&target);
            return rc < 0 ? app_error(app, error) : 0;
        }
        if (len && !(len == 1u && argument[0] == 'l') &&
            (len != 4u || strncmp(argument, "list", 4u)))
            return app_error(
                app, "usage: /session [list|l|name NAME|attach|a ID|detach|d] (alias /s)");
        if (app_reportf(app, "current session: %s%s\n%s sessions:", app->session.id,
                app->session.pending_log ? " (not yet saved)" : "", len ? "saved" : "running") < 0)
            return -1;
        if (snag_store_list(&app->store, &app->session, len ? UINT64_MAX : 0u, list_columns(app),
                list_row, app, error, sizeof(error)) < 0) {
            return app_error(app, error);
        }
        return error[0] ? app_reportf(app, "%s", error) : 0;
    }
    if (strncmp(line, "/history", 8u) == 0 && (!line[8] || isspace((unsigned char)line[8]))) {
        const char *argument = line + 8u;
        enum snag_render_view view = app->ui.input_interface ? app->ui.input_view :
            snag_ui_view(&app->ui);
        bool chat = view == SNAG_RENDER_CHAT;
        uint64_t count = chat ? app->config->irc.history_lines : 1u;
        while (isspace((unsigned char)*argument)) ++argument;
        if (*argument && snag_parse_count(argument, &count) < 0)
            return app_error(app, "usage: /history [N]");
        if (chat) {
            const struct snag_irc_conversation_target *target = &app->ui.input_conversation;
            struct snag_irc_conversation_target room = {.kind = SNAG_IRC_CHANNEL};
            /* A default-room draft can precede the first routed event after resume. */
            if (target->kind == SNAG_IRC_CONNECTION_EVENTS && !target->conversation[0] &&
                !target->connection[0]) {
                for (size_t i = 0u; i < app->ui.input_scopes.count; ++i) {
                    const struct snag_irc_scope *scope = &app->ui.input_scopes.items[i];
                    if (scope->target.destination != app->ui.input_destination || !scope->room[0])
                        continue;
                    memcpy(room.endpoint, scope->endpoint, sizeof(room.endpoint));
                    memcpy(room.room, scope->room, sizeof(room.room));
                    room.casemapping = scope->casemapping[SNAG_IRC_OPERATOR];
                    target = &room;
                    break;
                }
            }
            if (target->kind == SNAG_IRC_CHANNEL ? !target->endpoint[0] :
                    !target->connection[0] || !target->conversation[0])
                return app_error(app, "select an IRC conversation first");
#if defined(__linux__) && SNAJPAGENT_VM
            if (target->kind == SNAG_IRC_QUERY && snag_irc_stream_endpoint_valid(target->endpoint))
                return snag_app_irc_saved_history(app, target, count);
#endif
            /* The classic pager collects before display. Private controllers
             * retain through UI publication so live frontends receive it too. */
            if (app->command_report && !app->ui.command_report)
                return snag_ui_history_report(
                    &app->ui, &app->session, count, app->command_report, target);
            struct snag_buf text = {.max = SIZE_MAX};
            int rc = snag_ui_history_report(&app->ui, &app->session, count, &text, target);
            if (!rc) rc = snag_buf_terminate(&text);
            if (!rc) rc = snag_ui_text(&app->ui, SNAG_UI_HELP, (const char *)text.data);
            snag_buf_free(&text);
            return rc;
        }
#if SNAJPAGENT_VM
        if (app->protected_turn.annotated)
            return app_error(app, "Use protected History for this session.");
#endif
        return app->command_report ?
            snag_ui_history_report(&app->ui, &app->session, count, app->command_report, NULL) :
            snag_ui_history(&app->ui, &app->session, count);
    }
    if (strncmp(line, "/cat", 4u) == 0 && (!line[4] || isspace((unsigned char)line[4])))
        return page_local_file(app, line + 4u);
    if (!strncmp(line, "/send", 5u) && (!line[5] || isspace((unsigned char)line[5]))) {
        const char *path = line + 5u;
        json_t *result = NULL;
        char error[256] = {0};
        while (isspace((unsigned char)*path)) ++path;
        if (!*path) return app_error(app, "usage: /send PATH");
        int rc = snag_app_download(app, path, &result, error, sizeof(error));
        if (rc == 0) {
            const char *message = snag_json_string(result, "model_text");
            rc = snag_ui_text(&app->ui,
                (!strcmp(snag_json_string(result, "status"), "succeeded")) ? SNAG_UI_HOST
                                                                           : SNAG_UI_ERROR,
                message ? message : "Send finished.");
        }
        json_decref(result);
        return rc;
    }
    int irc_rc = snag_app_irc_command(app, line, handled);
    if (*handled || irc_rc < 0) return irc_rc;
    *handled = true;
    if (!strcmp(line, "/chat") || !strcmp(line, "/rollout")) {
        enum snag_render_view view = !strcmp(line, "/chat") ? SNAG_RENDER_CHAT :
            SNAG_RENDER_ROLLOUT;
        if (app->ui.input_view_applied &&
            snag_app_save_resume_options(app, error, sizeof(error)) < 0)
            return app_error(app, error);
        int rc = app->ui.input_view_applied ? set_input_prompt(app, active) :
            user_switch_view(app, view, active);
        *prompt_ready = rc == 0;
        if (rc == 0 && view == SNAG_RENDER_CHAT && !app->networked)
            rc = app_textf(app, SNAG_UI_HOST, "chat is offline; use /connect or /server start");
        return rc;
    }
    if (!strcmp(line, "/fallback")) return change_fallback(app, NULL);
    if (!strncmp(line, "/fallback ", 10u)) return change_fallback(app, line + 10u);
    if (strcmp(line, "/model") == 0) return change_model(app, NULL, active);
    if (strncmp(line, "/model ", 7u) == 0) return change_model(app, line + 7u, active);
    if (!strncmp(line, "/fast", 5u) && (!line[5] || isspace((unsigned char)line[5]))) {
        const char *argument = line + 5u;
        while (isspace((unsigned char)*argument)) ++argument;
        return change_fast(app, *argument ? argument : NULL);
    }
    if (strcmp(line, "/config") == 0)
        return (app->audio || app->voice)
                   ? app_error(app, "Stop local audio before reloading configuration.")
                   : change_config(app, active);
    if (!strncmp(line, "/mcp", 4u) && (!line[4] || isspace((unsigned char)line[4]))) {
        struct snag_buf report = {.max = SNAG_MAX_EVENT_LINE};
        int rc = 0;
        const char *argument = line + 4u;
        while (isspace((unsigned char)*argument)) ++argument;
        if (!strncmp(argument, "login", 5u) && isspace((unsigned char)argument[5])) {
            struct snag_buf command = {.max = SNAG_PATH_MAX_BYTES * 3u};
            const char *server = argument + 5u;
            while (isspace((unsigned char)*server)) ++server;
            rc = snag_command_argument(&command, app->program);
            if (!rc) rc = snag_command_argument(&command, "--config");
            if (!rc) rc = snag_command_argument(&command, app->config_path);
            if (!rc) rc = snag_command_argument(&command, "--dotdir");
            if (!rc) rc = snag_command_argument(&command, app->store.root_path);
            if (!rc) rc = snag_command_argument(&command, "mcp");
            if (!rc) rc = snag_command_argument(&command, "login");
            if (!rc) rc = snag_command_argument(&command, server);
            if (!rc) rc = snag_command_finish(&command);
            if (!rc) rc = snag_buf_terminate(&command);
            if (!rc) rc = snag_buf_printf(&report,
                "Run this in a shell, then /configure here:\n%s\n", command.data);
            snag_buf_free(&command);
        } else {
            rc = snag_mcp_command(app->mcp, line + 4u, &report, snag_app_active_input_pump, app);
        }
        if (!rc) rc = snag_buf_terminate(&report);
        if (!rc) rc = app_reportf(app, "%s", report.data ? (char *)report.data : "");
        snag_buf_free(&report);
        return rc;
    }
    if (strcmp(line, "/configure") == 0) {
        if (app->audio || app->voice) {
            return app_error(app, "Stop local audio before reloading configuration.");
        }
        return request_control(app, SNAG_CONTROL_RELOAD, "/configure");
    }
    if (strcmp(line, "/effort") == 0) return change_effort(app, NULL, active);
    if (strncmp(line, "/effort ", 8u) == 0) return change_effort(app, line + 8u, active);
    if (strcmp(line, "/context") == 0) return change_context(app, NULL, active);
    if (strncmp(line, "/context ", 9u) == 0) return change_context(app, line + 9u, active);
    if (strcmp(line, "/state") == 0 || strncmp(line, "/state ", 7u) == 0)
        return state_command(app, line, active);
    if (strncmp(line, "/goal", 5u) == 0 && (!line[5] || isspace((unsigned char)line[5]))) {
        /* /goal is an alias for /state goal. */
        size_t rest = strlen(line + 5u);
        char *mapped = malloc(11u + rest + 1u);
        int rc;

        if (!mapped) return snag_errno(ENOMEM);
        memcpy(mapped, "/state goal", 11u);
        memcpy(mapped + 11u, line + 5u, rest + 1u);
        rc = state_command(app, mapped, active);
        free(mapped);
        return rc;
    }
    if (snag_string_in(line, "/names /topic")) {
        int rc;

        struct snag_buf state = {.max = SNAG_MAX_IRC_SNAPSHOT};
        rc = snag_buf_printf(&state, "selected destination: %u\n", app->ui.selection.id);
        if (rc == 0) rc = snag_irc_state(app->irc, &state, error, sizeof(error));
        if (rc == 0) rc = snag_buf_terminate(&state);
        if (rc == 0) rc = snag_app_report(app, SNAG_UI_HOST, (const char *)state.data);
        snag_buf_free(&state);
        return rc < 0 ? app_error(app, error[0] ? error : "IRC state could not be displayed") : 0;
    }
    if (strncmp(line, "/topic ", 7u) == 0)
        return send_operator_routed(app, line, line + 7u, SNAG_IRC_TOPIC);
    if (strcmp(line, "/nick") == 0 || strncmp(line, "/nick ", 6u) == 0)
        return change_nick(app, line);
    if (strcmp(line, "/steering") == 0 || strncmp(line, "/steering ", 10u) == 0)
        return change_steering(app, line);
    if (strcmp(line, "/banner") == 0 || strncmp(line, "/banner ", 8u) == 0)
        return change_banner(app, line);
    *handled = false;
    return 0;
}
static int
cancel_queue_edit(struct app_state *app, bool active)
{
    bool editing = app->queue_edit_id[0] != '\0';

    if (editing) {
        if (snag_app_queue_arm(app, app->queue_edit_was_armed) < 0) return -1;
        app->queue_edit_id[0] = '\0';
        app->queue_edit_number = 0u;
        app->queue_edit_was_armed = false;
        /* The editor label and its restored draft are separate synchronous UI
         * requests. Input can win the scheduling gap after the label appears,
         * so an immediate Ctrl-C may be consumed before that draft request.
         * Explicitly clear any late restoration before acknowledging the
         * normal prompt; otherwise the next Ctrl-C only clears stale text
         * instead of interrupting the still-active turn. */
        if (snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_DRAFT, .text = ""}) < 0)
            return -1;
    }
    return set_input_prompt(app, active);
}

static int
flush_download_queue(struct app_state *app)
{
    if (!app->session.download_queue || !json_array_size(app->session.download_queue)) return 0;
    if (app->pager || app->session.active_turn || app->attaching || app->execute || !app->ui.opened)
        return 0;
    json_t *snapshot = json_deep_copy(app->session.download_queue);
    if (!snapshot) return -1;
    int rc = 0;
    for (size_t i = 0; rc == 0 && i < json_array_size(snapshot); ++i) {
        json_t *item = json_array_get(snapshot, i);
        char error[256] = {0};
        json_t *result = NULL;
        rc = snag_app_download_pending(app, item, NULL, &result, error, sizeof(error));
        if (rc == 0) {
            const char *message = snag_json_string(result, "model_text");
            rc = snag_ui_text(&app->ui,
                !strcmp(snag_json_string(result, "status"), "succeeded") ? SNAG_UI_HOST
                                                                         : SNAG_UI_ERROR,
                message ? message : "Send finished.");
        }
        json_decref(result);
        if (app->transfer) break;
    }
    json_decref(snapshot);
    return rc;
}

static int
input_view_toggle(struct app_state *app)
{
    if (app->queue_edit_id[0]) {
        (void)app_error(app, "queue replacement must be nonempty");
        return 0;
    }
    return toggle_view(app);
}

static int
input_single_command(
    struct app_state *app, const char *line, bool active, bool *handled, bool *prompt_ready)
{
    bool single_line = strchr(line, '\n') == NULL;
    char error[256] = {0};
    bool read_only;
    (void)snag_prompt_parse(line, &read_only);
    const char *refusal = read_only_refusal(app, read_only);
    if (refusal) {
        *handled = true;
        return app_error(app, refusal);
    }
    if (active && read_only) {
        *handled = true;
        *prompt_ready = false;
        int rc = queue_future_turn(app, line, true, 0u, error, sizeof(error));
        if (rc && error[0]) (void)app_error(app, error);
        return rc;
    }
    if (snag_prompt_command(line) && !app->ui.input_echoed &&
        snag_ui_submitted(&app->ui, app->ui.label, line, true) < 0)
        return -1;
    int rc = handle_destination_command(app, line, handled);

    if (rc < 0 || *handled) return rc;
    if (single_line && line[0] == '/' && line[1] != '/') {
        rc = handle_common_command(app, line,
            active || app->applying_controls || snag_ui_leaving(&app->ui), handled, prompt_ready);
        if (rc < 0 || *handled) return rc;
    }
    if (active || single_line) {
        rc = handle_queue_command(app, line, active, handled, error, sizeof(error));
        if (rc != 0 && error[0]) (void)app_error(app, error);
    }
    return rc;
}

static bool
command_leaves_session(const char *line)
{
    if (!strcmp(line, "/exit") || !strcmp(line, "/delete")) return true;
    if (!strncmp(line, "/session ", 9u) || !strncmp(line, "/s ", 3u)) {
        const char *rest = line + (line[2] == 'e' ? 9u : 3u);
        size_t length = strcspn(rest, " \t");
        return (length == 1u && (rest[0] == 'd' || rest[0] == 'a')) ||
            (length == 6u && !memcmp(rest, "detach", length)) ||
            (length == 6u && !memcmp(rest, "attach", length));
    }
    return false;
}

static int
input_commands(struct app_state *app, const char *source,
    const struct snag_command_line *commands, bool active, bool *handled, bool *prompt_ready)
{
    if (!commands->count && !commands->error)
        return input_single_command(app, source, active, handled, prompt_ready);
    *handled = true;
    *prompt_ready = false;
#if SNAJPAGENT_VM
    if (active && !commands->error && !commands->chained && commands->count == 1u &&
        !strcmp((const char *)commands->parts.data, "/exit"))
        revoke_direct_tail(app);
#endif
    bool echoed = app->ui.input_echoed;
    if (!echoed && !snag_irc_private_input(source, app->ui.input_view == SNAG_RENDER_CHAT ?
            &app->ui.input_conversation : NULL, app->irc_supervised) &&
        snag_ui_submitted(&app->ui, app->ui.label, source, true) < 0)
        return -1;
    if (commands->error) return app_error(app, commands->error);
    app->ui.input_echoed = true;
    bool previous_error = app->ui.command_error;
    app->ui.command_error = false;
    int rc = 0;
    size_t offset = 0u;
    for (size_t i = 0u; i < commands->count; ++i) {
        const char *line = (const char *)commands->parts.data + offset;
        offset += strlen(line) + 1u;
        bool read_only;
        (void)snag_prompt_parse(line, &read_only);
        bool canonical = commands->chained || strcmp(line, source);
        bool starts_turn = canonical && !active &&
            (read_only || !strcmp(line, "/retry"));
#if SNAJPAGENT_VM
        if (app->view_command && commands->chained) app->view_command->line = line;
#endif
        if (commands->chained && !app->ui.input_interface &&
            snag_ui_capture_route(&app->ui, line) < 0) {
            rc = -1;
            break;
        }
#if SNAJPAGENT_VM
        if (active && app->ui.direct_tail_access && !strcmp(line, "/exit"))
            revoke_direct_tail(app);
#endif
        rc = starts_turn ? 0 : input_single_command(app, line, active, handled, prompt_ready);
#if SNAJPAGENT_VM
        if (!rc && commands->chained && app->view_command && app->view_command->snapshot) {
            rc = snag_ui_command_report(&app->ui, app->view_command->snapshot, "");
            json_decref(app->view_command->snapshot);
            app->view_command->snapshot = NULL;
        }
#endif
        if (canonical && !rc && (starts_turn || !*handled)) {
            *handled = true;
            if (!active) {
                int submitted = submit_idle(app, line, app->ui.input_view, false, prompt_ready);
                if (submitted == 1) app->input_closed = true;
                else if (submitted) rc = -1;
            } else rc = app_error(app, "unknown slash command");
        }
        while (!rc && commands->chained && app->pager &&
            !app->interrupt_requested && !snag_app_shutdown(app)) {
            service_external(app);
            rc = service_pager(app);
            if (!rc && app->pager) (void)snag_sleep_ms(25u);
        }
        if (rc || app->ui.command_error || app->input_closed || snag_app_shutdown(app) ||
            (commands->chained && app->interrupt_requested) ||
            (commands->chained && command_leaves_session(line))) break;
    }
    app->ui.command_error |= previous_error;
    app->ui.input_echoed = echoed;
    return rc;
}

#if SNAJPAGENT_VM
/* Commands requiring terminal-bound input or IRC scope hand off before any
 * effect. This list grows only when that command has a semantic adapter. */
static bool
view_single_command_native(const char *line, bool chained)
{
    size_t length = strcspn(line, " \t\r\n");
    char verb[32];
    if (length >= sizeof(verb)) return false;
    memcpy(verb, line, length);
    verb[length] = '\0';
    if (snag_string_in(verb,
            "/help /? /status /history /model /fallback /fast /effort /context /retry "
            "/state /goal /steering /banner /configure /compact /yield /verbose /cat "
            "/attachments /detach /skills "
            "/query /msg /notice /me /chat /join /part /names /topic /connections /whois /nick"))
        return true;
    if (strcmp(verb, "/session") && strcmp(verb, "/s")) {
        if (!chained) return false;
        uint32_t id;
        size_t body;
        if (snag_irc_target_parse(line, strlen(line), &id, &body) != SNAG_IRC_TARGET_NONE)
            return false;
        for (size_t i = 0u; i < snag_command_count(); ++i) {
            const char *syntax = snag_commands[i].syntax;
            if (!strncmp(syntax, verb, length) &&
                (!syntax[length] || isspace((unsigned char)syntax[length]))) return false;
        }
        return true;
    }
    const char *argument = line + length;
    while (isspace((unsigned char)*argument)) ++argument;
    return !*argument || !strcmp(argument, "l") || !strcmp(argument, "list") ||
           (!strncmp(argument, "name", 4u) &&
               (!argument[4] || isspace((unsigned char)argument[4])));
}

/* Published files are immutable presentation, never events or provider input.
 * A receipt exposes a random basename only after all bytes and the directory
 * entry are durable. Session deletion also removes its retained reports. */
static json_t *
view_command_report(struct app_state *app, const char *command, const struct snag_buf *text)
{
    return snag_vm_report_store(app->session.dir_fd, command, text->data, text->len);
}

static int
view_control_publish(struct app_state *app, unsigned int index, bool interrupted)
{
    struct snag_buf *text = &app->view_control_reports[index];
    int captured = snag_buf_printf(text, "Result: %s\n",
        app->view_control_errors & (1u << index) ? "error"
        : interrupted                            ? "interrupted"
                                                 : "completed");
    json_t *report =
        captured < 0 ? NULL : view_command_report(app, view_control_names[index], text);
    char error[256] = "";
    if (!report)
        (void)snprintf(
            error, sizeof(error), "cannot retain completion report: %s", strerror(errno));
    int rc = snag_ui_command_report(&app->ui, report, error);
    json_decref(report);
    snag_buf_free(text);
    app->view_controls &= ~(1u << index);
    app->view_control_errors &= ~(1u << index);
    return rc;
}

static int
view_command_complete(struct app_state *app, const char *id, const char *line,
    const struct snag_buf *report, bool failed, bool terminal, json_t *snapshot,
    json_t *selection, int verbosity)
{
    json_t *saved = snapshot ? json_incref(snapshot) :
        line ? view_command_report(app, line, report) : NULL;
    char error[256] = "";
    if (!saved && line)
        (void)snprintf(error, sizeof(error), "cannot retain command report: %s", strerror(errno));
    json_t *result = json_pack("{s:s,s:s,s:I,s:s,s:O,s:s,s:b}", "id", id, "status", "completed",
        "seq", (json_int_t)(app->session.next_seq - 1u), "outcome", failed ? "error" : "ok",
        "report", saved ? saved : json_null(), "report_error", error, "return_terminal", terminal);
    json_decref(saved);
    int rc = result ? 0 : -1;
    if (!rc && selection) rc = json_object_set(result, "selection", selection);
    if (!rc && verbosity >= 0 && (!failed || (line && snag_command_chained(line, strlen(line)))))
        rc = json_object_set_new(result, "verbosity", json_integer(verbosity));
    if (!rc) rc = snag_ui_command_result(&app->ui, result);
    json_decref(result);
    return rc;
}

static void
view_terminal_free(struct app_state *app)
{
    if (!app->view_terminal) return;
    free(app->view_terminal->command);
    snag_buf_free(&app->view_terminal->report);
    free(app->view_terminal);
    app->view_terminal = NULL;
}

static int
view_terminal_finish(struct app_state *app)
{
    struct app_view_terminal *command = app->view_terminal;
    if (!command || command->dispatching || command->controls || command->pager || app->transfer)
        return 0;
    int rc = view_command_complete(app, command->id, command->command, &command->report,
        command->failed, true, NULL, NULL, -1);
    view_terminal_free(app);
    return rc;
}

static bool
view_terminal_finite(const char *line)
{
    return !strcmp(line, "/config") || !strcmp(line, "/receive") || !strcmp(line, "/receive -d") ||
           (!strncmp(line, "/attach", 7u) && (!line[7] || isspace((unsigned char)line[7]))) ||
           (!strncmp(line, "/send", 5u) && (!line[5] || isspace((unsigned char)line[5]))) ||
           (!strncmp(line, "/cat", 4u) && (!line[4] || isspace((unsigned char)line[4])));
}

static int
view_input_command(
    struct app_state *app, const char *line, const struct snag_command_line *commands,
    bool active, bool *handled, bool *prompt_ready)
{
    char id[SNAG_ID_HEX_LEN + 1u];
    memcpy(id, app->ui.view_request, sizeof(id));
    /* A command may pump input while working. Its owner receipt stays pending,
     * but it must not be mistaken for a rejected prompt by the next poll. */
    app->ui.view_request[0] = '\0';
    *handled = true;
    *prompt_ready = false;
    bool terminal = app->ui.input_terminal_command;
    bool private = snag_irc_private_input(line, app->ui.input_view == SNAG_RENDER_CHAT ?
        &app->ui.input_conversation : NULL, app->irc_supervised);
    bool native = true, finite = false;
    size_t offset = 0u;
    for (size_t i = 0u; i < commands->count; ++i) {
        const char *part = (const char *)commands->parts.data + offset;
        native &= view_single_command_native(part, commands->chained);
        finite |= view_terminal_finite(part);
        offset += strlen(part) + 1u;
    }
    if (!terminal && !commands->error && !native) {
        if (app->ui.input_conversation.conversation[0])
            return snag_ui_view_result(&app->ui, id, "rejected", 0u,
                "open the rollout to use this command's whole-terminal interface");
        json_t *result = json_pack("{s:s,s:s,s:I,s:s}", "id", id, "status", "terminal", "seq",
            (json_int_t)(app->session.next_seq - 1u), "reason",
            "command requires the session's whole-terminal interface");
        int rc = result ? snag_ui_command_result(&app->ui, result) : -1;
        json_decref(result);
        return rc;
    }
    struct snag_buf report = {.max = SIZE_MAX};
    int rc = private ? 0 : snag_term_append_safe(&report, line, strlen(line));
    if (!rc && !private) rc = snag_buf_putc(&report, '\n');
    if (rc < 0) {
        snag_buf_free(&report);
        return snag_ui_view_result(&app->ui, id, "rejected", 0u, "cannot retain command");
    }
    finite &= terminal && !private;
    if (finite) {
        if (app->view_terminal) {
            snag_buf_free(&report);
            return snag_ui_view_result(
                &app->ui, id, "rejected", 0u, "another terminal operation is pending");
        }
        app->view_terminal = calloc(1u, sizeof(*app->view_terminal));
        if (!app->view_terminal || !(app->view_terminal->command = strdup(line))) {
            view_terminal_free(app);
            snag_buf_free(&report);
            return snag_ui_view_result(
                &app->ui, id, "rejected", 0u, "cannot retain terminal operation");
        }
        memcpy(app->view_terminal->id, id, sizeof(id));
        app->view_terminal->dispatching = true;
    }
    struct snag_buf *previous_app_report = app->command_report;
    struct snag_buf *previous_report = app->ui.command_report;
    bool previous_passthrough = app->ui.command_report_passthrough;
    bool previous_error = app->ui.command_error;
    app->command_report = terminal ? NULL : &report;
    app->ui.command_report = &report;
    app->ui.command_report_passthrough = terminal;
    app->ui.command_error = false;
    struct app_view_command capture = {
        .line = line, .verbosity = -1, .chained = commands->chained};
    struct app_view_command *previous_capture = app->view_command;
    app->view_command = terminal ? NULL : &capture;
    rc = input_commands(app, line, commands, active, handled, prompt_ready);
    app->view_command = previous_capture;
    if (!rc && !*handled) rc = app_error(app, "unknown slash command");
    bool failed = rc < 0 || app->ui.command_error;
    app->command_report = previous_app_report;
    app->ui.command_report = previous_report;
    app->ui.command_report_passthrough = previous_passthrough;
    app->ui.command_error = previous_error;
    *handled = true;
    if (finite) {
        app->view_terminal->report = report;
        app->view_terminal->failed = failed;
        app->view_terminal->pager = app->pager;
        app->view_terminal->dispatching = false;
        int completed = view_terminal_finish(app);
        return rc < 0 ? rc : completed;
    }
    int published = view_command_complete(app, id, private ? NULL : line, &report, failed, false,
        capture.snapshot, capture.selection, capture.verbosity);
    json_decref(capture.selection);
    json_decref(capture.snapshot);
    snag_buf_free(&report);
    return rc < 0 ? rc : published;
}
#endif

static int
input_line_command(struct app_state *app, const char *line,
    const struct snag_command_line *commands, bool active, bool *handled, bool *prompt_ready)
{
    /* Idle retry starts a turn through submit_idle. Keep its frontend request
     * until the same durable input admission used by ordinary prompts. */
    if (!active && !commands->error && !commands->chained && !strcmp(line, "/retry") &&
        (app->session.last_turn_failed || app->session.policy_stopped ||
            app->session.active_turn || app->session.pending_input)) {
        *handled = *prompt_ready = false;
        return app->ui.input_echoed ? 0 :
            snag_ui_submitted(&app->ui, app->ui.label, line, true);
    }
#if SNAJPAGENT_VM
    if (app->ui.input_interface && app->ui.view_request[0] &&
        app->ui.input_view == SNAG_RENDER_CHAT && app->ui.input_conversation.conversation[0] &&
        !snag_prompt_command(line)) {
        *handled = true;
        *prompt_ready = false;
        const char *text = line[0] == '/' && line[1] == '/' ? line + 1 : line;
        return send_operator_conversation(app, line, text, SNAG_IRC_MESSAGE);
    }
    if ((app->ui.input_interface || app->ui.input_terminal_command) && app->ui.view_request[0] &&
        snag_prompt_command(line))
        return view_input_command(app, line, commands, active, handled, prompt_ready);
#endif
    if (app->command_report || app->ui.command_report) {
        /* A deferred operation can pump a replacement classic terminal.
         * Its commands own their output while the outer report is suspended. */
        struct snag_buf *previous_app_report = app->command_report;
        struct snag_buf *previous_report = app->ui.command_report;
        bool previous_passthrough = app->ui.command_report_passthrough;
        bool previous_error = app->ui.command_error;
#if SNAJPAGENT_VM
        struct app_view_command *previous_capture = app->view_command;
        app->view_command = NULL;
#endif
        app->command_report = app->ui.command_report = NULL;
        app->ui.command_report_passthrough = app->ui.command_error = false;
        int rc = input_commands(app, line, commands, active, handled, prompt_ready);
        app->command_report = previous_app_report;
        app->ui.command_report = previous_report;
        app->ui.command_report_passthrough = previous_passthrough;
        app->ui.command_error = previous_error;
#if SNAJPAGENT_VM
        app->view_command = previous_capture;
#endif
        return rc;
    }
    if (!app->ui.opened || app->ui.input_interface || app->execute || !pager_command(app) ||
        snag_isatty(STDIN_FILENO) != 1 || snag_isatty(STDERR_FILENO) != 1) {
        return input_commands(app, line, commands, active, handled, prompt_ready);
    }

    struct snag_buf report = {.max = SIZE_MAX};
    app->command_report = &report;
    int rc = input_commands(app, line, commands, active, handled, prompt_ready);
    app->command_report = NULL;
    if (rc == 0 && report.len) {
        rc = snag_buf_terminate(&report);
        if (!rc && !page_reference(app, (const char *)report.data, report.len)) {
            rc = snag_ui_text(&app->ui, SNAG_UI_HELP, (const char *)report.data);
        }
    }
    snag_buf_free(&report);
    return rc;
}

int
snag_app_input_command(
    struct app_state *app, const char *line, bool active, bool *handled, bool *prompt_ready)
{
    struct snag_command_line commands = {0};
    if (snag_prompt_command(line) &&
        snag_command_line_parse(line, strlen(line), '/', &commands) < 0 && !commands.error) {
        snag_buf_free(&commands.parts);
        return -1;
    }
    uint64_t previous = app->managed_goal_command;
    app->managed_goal_command = app->managed_config_sha256 && !app->managed_initial_sha256
        ? app->ui.input_terminal_attachment : 0u;
    int rc = input_line_command(app, line, &commands, active, handled, prompt_ready);
    app->managed_goal_command = previous;
    snag_buf_free(&commands.parts);
    return rc;
}

static int
exact_turn_input(struct app_state *app, enum snag_term_action action, const char *text)
{
    const char *id = app->ui.view_request, *turn_id = app->ui.input_turn_id;
    uint64_t generation = app->ui.input_attachment;
    bool cancel = action == SNAG_TERM_CANCEL_TURN;
    const char *refusal = NULL;
    if (!generation || !app->session.active_turn || strcmp(turn_id, app->session.active_turn_id))
        refusal = "target turn is no longer active";
    else if (cancel && snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE)
        refusal = "cancellation would pause an active goal";
    else if (app->session.cancel_requested)
        refusal = "target turn is already being cancelled";
    else if (!cancel && (app->session.policy_stopped || !snag_app_model_enabled(app) ||
                 snag_app_room_work_held(app)))
        refusal = "target turn cannot accept steering";
    if (refusal) return snag_ui_view_result(&app->ui, id, "rejected", 0u, refusal);

    char error[256] = {0};
    struct snag_app_admission admission = {0};
    uint64_t writes_failed = app->session.write_failures;
    const char *event = cancel ? "turn_cancel_requested" : "steering_added";
    json_t *data = cancel ? json_pack("{s:s}", "turn_id", turn_id) :
        snag_app_steering_added_data(turn_id, id, text[0] == '/' ? text + 1 : text);
    (void)commit_event_with_request(app, event, data, id, generation, &admission,
        error, sizeof(error));
    if (!admission.committed) {
        bool uncertain = app->session.write_failures != writes_failed;
        return snag_ui_view_result(&app->ui, id, uncertain ? "unknown" : "rejected", 0u,
            error[0] ? error : "exact turn input could not be retained");
    }
    if (cancel) {
        app->interrupt_requested = !app->interrupt_requested && !app->input_closed
            ? SNAG_INTERRUPT_CANCEL_PENDING : SNAG_INTERRUPT_REQUESTED;
        return 2;
    }
    (void)snag_ui_submitted(&app->ui, "Steer › ", text, false);
    /* The existing steering boundaries still govern when the text can be used. */
    if (app->session.steering_deferred || app->session.active_compact_id[0]) return 0;
    app->steering_requested = true;
    app->provider_request_ready = false;
    return 1;
}

static bool
context_recovery_held(const struct app_state *app)
{
    return app->ui.context_recovery && !app->ui.context_recovery_released;
}

static bool
recovery_startup_held(const struct app_state *app)
{
    return app->released_recovery && app->managed_startup_held;
}

bool
snag_app_owner_activation_held(const struct app_state *app)
{
    return context_recovery_held(app) || recovery_startup_held(app) ||
        (app->ui.update_resume.operation && !app->ui.update_resume.released);
}

static bool
room_input_exempt(enum snag_term_action action)
{
    switch (action) {
    case SNAG_TERM_NONE:
    case SNAG_TERM_VIEW:
    case SNAG_TERM_EXIT:
    case SNAG_TERM_CANCEL:
    case SNAG_TERM_INTERRUPT:
    case SNAG_TERM_CANCEL_TURN:
    case SNAG_TERM_PAUSE_ACTIVE_GOALS:
    case SNAG_TERM_GOAL_FIELD:
    case SNAG_TERM_GOAL_POLICY:
    case SNAG_TERM_QUEUE_READ:
    case SNAG_TERM_DICTATE_CANCEL:
    case SNAG_TERM_UPDATE_INTERRUPT:
    case SNAG_TERM_SNAPSHOT_READY:
    case SNAG_TERM_PREPARE_SHUTDOWN:
        return true;
    default:
        return false;
    }
}

/* Local UI commands can finish in the worker without a submitted command line. */
static int
poll_input(struct app_state *app, int timeout_ms, enum snag_term_action *action, char **line,
    bool idle_loop)
{
    int rc = idle_loop ? snag_ui_poll_owner(&app->ui, timeout_ms, action, line) :
        snag_ui_poll(&app->ui, timeout_ms, action, line);
    if (rc >= 0 && !room_input_exempt(*action) && snag_app_room_work_held(app)) {
        int held = app->ui.view_request[0] ?
            snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u,
                "room is held") : 0;
        if (!held && *line && (*action == SNAG_TERM_SUBMIT || *action == SNAG_TERM_QUEUE) &&
            terminal_composer_input(&app->ui))
            held = snag_ui_restore_input(&app->ui, *line);
        free(*line);
        *line = NULL;
        *action = SNAG_TERM_NONE;
        return held < 0 ? -1 : 0;
    }
    char error[256] = {0};
    if (rc >= 0 && *action != SNAG_TERM_SUBMIT_DIRECT && *action != SNAG_TERM_GOAL_REPLACE &&
        *action != SNAG_TERM_GOAL_POLICY && *action != SNAG_TERM_GOAL_MUTATE &&
        *action != SNAG_TERM_GOAL_FIELD && *action != SNAG_TERM_SNAPSHOT_READY &&
        *action != SNAG_TERM_QUEUE_READ && *action != SNAG_TERM_QUEUE_MUTATE &&
        *action != SNAG_TERM_UPDATE_INTERRUPT &&
        !app->managed_initial_sha256 && !app->shutdown_prepared &&
        !snag_app_owner_activation_held(app) && *action != SNAG_TERM_RELEASE_UPDATE &&
        snag_app_save_resume_options(app, error, sizeof(error)) < 0) {
        (void)app_error(app, error);
    }
#if SNAJPAGENT_VM
    if (rc >= 0 && app->ui.input_local && app->ui.view_request[0]) {
        int retained = snag_ui_view_result(&app->ui, app->ui.view_request, "local",
            app->session.next_seq - 1u, "");
        app->ui.view_request[0] = '\0';
        if (retained < 0) return -1;
    }
#endif
    return rc;
}

int
snag_app_active_input_pump(void *opaque, unsigned int timeout_ms)
{
    struct app_state *app = opaque;
again:;
#if defined(__linux__) && SNAJPAGENT_VM
    if (service_managed_irc(app, false) < 0) return -1;
#endif
    (void)refresh_metrics(app, false);
    bool leaving = snag_ui_leaving(&app->ui);
    enum snag_term_action action = SNAG_TERM_NONE;
    char *line = NULL;
    char error[256];
    int rc;
    if (snag_app_flush_public(app, false) < 0) return -1;
    if (service_pager(app) < 0 || service_attachment(app, app->pager != NULL) < 0) return -1;
    if (app->pager && timeout_ms > 25u) timeout_ms = 25u;
    if (snag_mcp_watching(app->mcp) && timeout_ms > 100u) timeout_ms = 100u;
    bool shutdown = snag_app_shutdown(app);
    bool stopping = shutdown || snag_app_hold_lost_goal_lease(app);
    if (stopping || (app->interrupt_requested && !leaving)) {
        snag_app_audio_close(app);
        if (shutdown) app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
        return 2;
    }
    if (!leaving &&
        (app->steering_requested || (app->control_requested && !app->applying_controls) ||
            (app->model_switch_requested && app->session.response_open)))
        return 1;
    if ((!app->pager || (app->ui.native && !snag_ui_session_attachment(&app->ui))) &&
        snag_app_audio_service(app) < 0)
        return -1;
    if ((app->audio || app->voice) && timeout_ms > 25u) timeout_ms = 25u;
    bool busy = snag_tools_busy();
    if (snag_tools_service(0, snag_ui_wake_fd(&app->ui), error, sizeof(error)) < 0) {
        (void)app_error(app, error);
        if (!app->recovery_wait) return -1;
    }
    for (size_t i = 0u; i < app->session.process_count; ++i)
        snag_tools_process_state(&app->session.processes[i]);
    if (busy != snag_tools_busy() &&
        snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SPINNERS,
                                   .data.value = prompt_spinner_states(app)}) < 0)
        return -1;
    if (app->networked) {
        error[0] = '\0';
        if (tick_irc(app, error, sizeof(error)) < 0) {
            (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, error[0] ? error : "IRC event loop failed");
            if (!app->recovery_wait) return -1;
        }
        if (timeout_ms > 25u) timeout_ms = 25u;
    }
    if (app->execute || app->input_closed) return 0;
    /* Input remains actionable before response.created. An early steer rebuilds
     * the active request; a foreground slash command owns the composer until
     * it finishes. Neither needs a provider acknowledgement to be displayed. */
    rc = poll_input(app, (int)timeout_ms, &action, &line, false);
    history_warning(app);
    if (rc < 0) {
        int input_errno = errno;
        if (snag_app_shutdown(app)) {
            app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
            free(line);
            return 2;
        }
        const char *message = "terminal presentation or dispatch failed";
        if (app->ui.input_error) {
            message = input_errno == EOVERFLOW ? "active submission exceeds 1 MiB"
                      : input_errno == EILSEQ  ? "active submission contains invalid UTF-8"
                                               : "active input could not be read";
        }
        (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, message);
        if (input_errno == EOVERFLOW || input_errno == EILSEQ) return 0;
        return -1;
    }
    if (rc == 0) {
        if (app->networked) {
            error[0] = '\0';
            if (tick_irc(app, error, sizeof(error)) < 0) {
                (void)snag_ui_text(
                    &app->ui, SNAG_UI_ERROR, error[0] ? error : "IRC event loop failed");
                return -1;
            }
        }
        return 0;
    }
#if SNAJPAGENT_VM
    if (action == SNAG_TERM_UPDATE_INTERRUPT) {
        free(line);
        return update_interrupt_action(app, true);
    }
    if (action == SNAG_TERM_GOAL_FIELD || action == SNAG_TERM_QUEUE_READ ||
        action == SNAG_TERM_QUEUE_MUTATE) {
        free(line);
        return action == SNAG_TERM_GOAL_FIELD ? view_goal_field(app) :
            action == SNAG_TERM_QUEUE_READ ? view_queue_read(app) : view_queue_mutate(app);
    }
#endif
    if (action == SNAG_TERM_PAUSE_ACTIVE_GOALS) {
        rc = snag_app_view_goal_pause(app);
        app->ui.input_received_ms = 0u;
        free(line);
        return rc;
    }
    if (action == SNAG_TERM_STEER_TURN || action == SNAG_TERM_CANCEL_TURN) {
        rc = exact_turn_input(app, action, line);
        app->ui.input_received_ms = 0u;
        free(line);
        return rc;
    }
    if (action == SNAG_TERM_DICTATE_DONE || action == SNAG_TERM_DICTATE_CANCEL) {
        free(line);
        return snag_app_audio_action(app, action);
    }
    if (action == SNAG_TERM_EXIT) {
        snag_app_irc_private_fence(app);
        snag_app_audio_close(app);
        app->input_closed = true;
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
        free(line);
        return 2;
    }
    if (action == SNAG_TERM_CANCEL || (action == SNAG_TERM_INTERRUPT && app->queue_edit_id[0]))
        return cancel_queue_edit(app, true);
    if (action == SNAG_TERM_INTERRUPT) {
        snag_app_irc_private_fence(app);
        if (app->session.active_turn &&
            commit_event(app, "turn_cancel_requested",
                json_pack("{s:s}", "turn_id", app->session.active_turn_id), error,
                sizeof(error)) < 0) {
            free(line);
            return -1;
        }
        if (!app->session.active_turn && app->session.pending_input &&
            commit_event(app, "input_cancelled", json_object(), error, sizeof(error)) < 0) {
            free(line);
            return -1;
        }
        app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
        free(line);
        return 2;
    }
    if (action == SNAG_TERM_REMOTE_READY) {
        snag_app_remote_reply(app, line);
        free(line);
        return 0;
    }
    if (action == SNAG_TERM_UPLOAD) {
        bool directory = line && !strcmp(line, "trz -d");
        free(line);
        rc = snag_app_upload_command(app, directory);
        return rc < 0 ? rc : set_input_prompt(app, true);
    }
    if (action == SNAG_TERM_VIEW) return input_view_toggle(app);
    if (!line) return 0;
    if (!snag_app_model_enabled(app) && !snag_prompt_command(line) &&
        (action == SNAG_TERM_QUEUE || app->ui.input_view != SNAG_RENDER_CHAT)) {
        rc = discard_model_input(app);
        goto active_done;
    }
    remember_input(app, line);
    error[0] = '\0';
    if (app->queue_edit_id[0] && terminal_composer_input(&app->ui) && !snag_prompt_command(line)) {
        rc = finish_queue_edit(app, line, true, error, sizeof(error));
        if (rc != 0 && error[0]) (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
    } else if (action == SNAG_TERM_QUEUE) {
        rc = queue_input(app, line, true);
    } else {
        bool single_line = strchr(line, '\n') == NULL;
        bool handled = false;
        bool prompt_ready = false;
        rc = snag_app_input_command(app, line, true, &handled, &prompt_ready);
        if (rc < 0) goto active_done;
        if (handled) {
            if (!app->queue_edit_id[0] && !prompt_ready) {
                if (app->model_switch_requested) {
                    rc = snag_ui_hold(&app->ui, true);
                    if (rc == 0) app->turn_prompt_seen = false;
                } else
                    rc = set_input_prompt(app, true);
            }
        } else if (single_line && line[0] == '/' && line[1] != '/') {
            (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, "unknown slash command");
            rc = set_input_prompt(app, true);
        } else {
            const char *text = line[0] == '/' && line[1] == '/' ? line + 1 : line;
            char steering_id[SNAG_ID_HEX_LEN + 1u];
            size_t len = strlen(text);
            if (!len || len > SNAG_MAX_STEERING_TEXT) {
                (void)snag_ui_text(&app->ui, SNAG_UI_ERROR,
                    "active-turn input must be nonempty valid UTF-8 within 256 KiB");
                rc = 0;
            } else if (app->ui.input_view == SNAG_RENDER_CHAT) {
                error[0] = '\0';
                rc = send_operator_routed(app, line, text, SNAG_IRC_MESSAGE);
                if (rc < 0) {
                    (void)snag_ui_text(&app->ui, SNAG_UI_ERROR,
                        error[0] ? error : "IRC message could not be queued");
                    rc = set_input_prompt(app, true);
                    if (rc == 0) rc = snag_ui_restore_input(&app->ui, line);
                } else
                    rc = set_input_prompt(app, true);
            } else if (!app->session.active_turn) {
                rc = queue_future_turn(app, text, true, 0u, error, sizeof(error));
                if (rc == 0 && app->recovery_wait) app->steering_requested = true;
            } else if (snag_random_id(steering_id) < 0) {
                rc = -1;
            } else {
                rc = commit_input(app, "steering_added",
                    snag_app_steering_added_data(app->session.active_turn_id, steering_id, text),
                    app->draft_content, error, sizeof(error));
                if (rc == 0 && !app->ui.input_echoed &&
                    snag_ui_submitted(&app->ui, app->ui.label, text, true) < 0)
                    rc = -1;
                if (rc < 0) {
                    (void)snag_ui_text(&app->ui, SNAG_UI_ERROR,
                        error[0] ? error : "active-turn input could not be persisted");
                    if (set_input_prompt(app, true) == 0 && terminal_composer_input(&app->ui))
                        (void)snag_ui_restore_input(&app->ui, line);
                } else {
                    /* A steer during pre-response compaction belongs in the
                     * next projection, not in an interruption of compaction.
                     * Explicitly deferred steers likewise wait for turn end. */
                    if (!app->session.steering_deferred && !app->session.active_compact_id[0])
                        app->steering_requested = true;
                    if (app->steering_requested) app->provider_request_ready = false;
                    rc = set_input_prompt(app, true);
                }
            }
            if (!app->steering_requested && !app->model_switch_requested && rc >= 0 &&
                set_input_prompt(app, true) < 0)
                rc = -1;
        }
    }
active_done:
    app->ui.input_received_ms = 0u;
    free(line);
    if (rc < 0) return -1;
    if (snag_ui_leaving(&app->ui) && !app->input_closed) goto again;
    return app->interrupt_requested ? 2
           : app->steering_requested || (app->control_requested && !app->applying_controls) ||
                   (app->model_switch_requested && app->session.response_open)
               ? 1
               : 0;
}
static int
commit_pending_result(struct app_state *app, const char *turn_id, const char *call_id,
    json_t *result, char *error, size_t error_size)
{
    json_t *data =
        json_pack("{s:s,s:O,s:s}", "call_id", call_id, "result", result, "turn_id", turn_id);
    json_decref(result);
    if (!data) return snag_errorf(error, error_size, "cannot allocate tool completion event");
    return commit_event(app, "tool_finished", data, error, error_size);
}
static int
terminalize_pending(struct app_state *app, const char *turn_id, const char *unstarted_reason,
    char *error, size_t error_size)
{
    char id[SNAG_ID_HEX_LEN + 1u];
    memcpy(id, turn_id, sizeof(id));
    size_t count = app->session.pending_call_count;
    for (size_t i = 0; i < count; ++i) {
        struct snag_pending_call *call = &app->session.pending_calls[i];
        json_t *result;
        if (call->finished) continue;
        char handle[SNAG_ID_HEX_LEN + 1u];
        memcpy(handle, call->process_handle, sizeof(handle));
        if (call->started && handle[0] && app->recovery_wait) {
            if (snag_tools_collect(handle, "steering_handoff", &result, error, error_size) < 0)
                return -1;
        } else {
            result = call->started ? snag_tool_result_outcome_unknown("owner_lost")
                                   : snag_tool_result_not_run(unstarted_reason);
        }
        if (result && snag_app_recovered_output(app, handle, result) < 0) {
            json_decref(result);
            return -1;
        }
        if (!result || commit_pending_result(app, id, call->call_id, result, error, error_size) < 0)
            return -1;
        if (handle[0] && app->recovery_wait) snag_tools_collected(handle);
    }
    return 0;
}
int
snag_app_close_active_processes(struct app_state *app, const char *turn_id, const char *cause,
    bool user_interrupt, char *error, size_t error_size)
{
    snag_tools_close_all(user_interrupt);
    while (app->session.process_count) {
        char handle[SNAG_ID_HEX_LEN + 1u];
        json_t *result = NULL;
        memcpy(handle, app->session.processes[0].handle, sizeof(handle));
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
        result = snag_tool_result_outcome_unknown("owner_lost");
#else
        if (snag_tools_close_managed(handle, user_interrupt, snag_app_active_input_pump, app,
                snag_ui_wake_fd(&app->ui), &result, error, error_size) < 0)
            return -1;
#endif
        if (result && snag_app_recovered_output(app, handle, result) < 0) {
            json_decref(result);
            return -1;
        }
        json_t *data = json_pack("{s:s,s:s,s:O,s:s}", "cause", cause, "handle", handle, "result",
            result, "turn_id", turn_id);
        json_decref(result);
        if (commit_event(app, "process_closed", data, error, error_size) < 0) return -1;
        snag_tools_collected(handle);
    }
    return 0;
}
/* Write an attributed goal's hold before closing the refused turn so owner
 * recovery can finish either boundary without issuing another request. */
int
snag_app_finish_policy_stop(struct app_state *app, const char *turn_id,
    char *error, size_t error_size)
{
    const struct snag_session *s = &app->session;
    if (!s->policy_stopped) return 0;
    const char *message = s->policy_stopped == SNAG_POLICY_STOP_REFUSAL
        ? "The response refused this turn; the refused action is closed."
        : "Provider policy stopped this turn; the refused action is closed.";
    const json_t *goal = s->active_goal_id[0] ? snag_goal_find(s, s->active_goal_id) : NULL;
    if (json_integer_value(json_object_get(goal, "status")) == SNAG_GOAL_ACTIVE &&
        commit_event(app, "goal_blocked", json_pack("{s:s,s:s,s:s,s:s}",
            "goal_id", s->active_goal_id, "actor", "host", "reason", message,
            "wait_for", SNAG_GOAL_POLICY_WAIT), error, error_size) < 0)
        return -1;
    if (terminalize_pending(app, turn_id, "recovery_unstarted", error, error_size) < 0 ||
        snag_app_close_active_processes(app, turn_id, "provider_failure", false,
            error, error_size) < 0 ||
        commit_event(app, "turn_failed", snag_app_turn_failed_data(turn_id, "provider", message),
            error, error_size) < 0)
        return -1;
    return 1;
}

static int
interrupt_turn(struct app_state *app, const char *turn_id, const char *cause, bool user_interrupt,
    const char *origin, const char *reason, char *error, size_t error_size)
{
    char id[SNAG_ID_HEX_LEN + 1u];
    snag_app_irc_summary_close(app);
    memcpy(id, turn_id, sizeof(id));
    int rc = snag_app_close_active_processes(app, id, cause, user_interrupt, error, error_size);
    bool scoped = app->interrupt_requested == SNAG_INTERRUPT_CANCEL_PENDING;
    /* Capture the live intent before turn_interrupted clears it. Any failed
     * close leaves only ordinary interrupt deferral. */
    bool reentry = !rc && scoped && user_interrupt && !app->input_closed &&
        !atomic_load(&pending_shutdown_signal) && app->session.cancel_requested &&
        app->session.active_turn && !strcmp(id, app->session.active_turn_id) &&
        !strcmp(origin, "user") && !strcmp(reason, "cancelled");
#if SNAJPAGENT_VM
    if ((!reentry || app->protected_turn.turn.unknown_process_outcome) &&
        app->update_interrupt_generation)
        app->update_interrupt_generation = 0u;
#endif
    if (scoped) app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
    if (rc < 0) return -1;
    if (app->input_closed && !app->session.cancel_requested)
        return commit_event(app, "turn_recovery",
            snag_app_turn_failed_data(
                id, "internal", "Session closed; unfinished turn retained for resume."),
            error, error_size);
    rc = commit_event(app, "turn_interrupted",
        json_pack("{s:s,s:s,s:s}", "origin", origin, "reason", reason, "turn_id", id), error,
        error_size);
    if (!rc && reentry && !app->session.active_turn && !app->input_closed &&
        !atomic_load(&pending_shutdown_signal))
        app->interrupt_requested = SNAG_INTERRUPT_CANCEL_CLOSED;
    return rc;
}

static int
recover_session(struct app_state *app, char *error, size_t error_size)
{
    struct snag_session *session = &app->session;
    if (session->active_compact_id[0] &&
        commit_event(app, "compaction_interrupted",
            json_pack("{s:s,s:s}", "compact_id", session->active_compact_id, "reason", "error"),
            error, error_size) < 0)
        return -1;
    if (!session->active_turn) return 0;
    char turn_id[SNAG_ID_HEX_LEN + 1u];
    memcpy(turn_id, session->active_turn_id, sizeof(turn_id));
    if (session->response_open &&
        commit_event(app, "response_interrupted",
            snag_app_response_interrupted_data(turn_id, session->active_response_id,
                session->active_cycle, "recovery", "process_lost",
                session->response_public ? json_copy(session->response_public) : NULL),
            error, error_size) < 0)
        return -1;
    if (session->cancel_requested) {
        if (terminalize_pending(app, turn_id, "turn_cancelled", error, error_size) < 0 ||
            interrupt_turn(app, turn_id, "user_interrupt", false, "user", "cancelled", error,
                error_size) < 0 ||
            snag_app_goal_pause(app, "user", error, error_size) < 0)
            return -1;
        return app_warning(app, "recovered deliberate turn cancellation");
    }
    bool attributed = session->active_goal_id[0] != '\0';
    int stopped = snag_app_finish_policy_stop(app, turn_id, error, error_size);
    if (stopped < 0) return -1;
    if (stopped > 0) {
        if (!attributed && snag_app_goal_pause(app,
                session->policy_stopped == SNAG_POLICY_STOP_REFUSAL ? "refusal" : "provider_policy",
                error, error_size) < 0)
            return -1;
        return app_warning(app, "recovered provider policy stop; the refused turn is closed");
    }
    if (session->response_handoff ||
        (!session->policy_stopped && snag_goals_status(session) != SNAG_GOAL_ACTIVE &&
            session->turn_retry_attempts > session->turn_retry_limit)) {
        if (terminalize_pending(app, turn_id, "recovery_unstarted", error, error_size) < 0 ||
            snag_app_close_active_processes(
                app, turn_id, "internal_failure", false, error, error_size) < 0 ||
            commit_event(app, "turn_failed",
                snag_app_turn_failed_data(turn_id, "provider",
                    session->response_handoff ? "Failed request handed off to accepted new input."
                                              : "Automatic retry budget exhausted before shutdown; "
                                                "use /retry to continue."),
                error, error_size) < 0)
            return -1;
        return 0;
    }
    if (session->response_complete && snag_session_pending_steering_unadmitted(session) &&
        !session->process_count &&
        (session->response_outcome == SNAG_GRAPH_FINAL ||
            session->response_outcome == SNAG_GRAPH_REFUSAL)) {
        bool refusal = session->response_outcome == SNAG_GRAPH_REFUSAL;
        if (commit_event(app, "turn_completed",
                snag_app_turn_completed_data(
                    turn_id, session->final_response_id, session->final_item_id),
                error, error_size) < 0)
            return -1;
        if (refusal && snag_app_goal_pause(app, "refusal", error, error_size) < 0) return -1;
        return app_warning(app, "recovered a durably completed turn");
    }
    /* Reconstruct facts, never rerun a tool from its journal entry. Results
     * without a durable completion remain explicitly uncertain. */
    if (terminalize_pending(app, turn_id, "recovery_unstarted", error, error_size) < 0 ||
        snag_app_close_active_processes(
            app, turn_id, "internal_failure", false, error, error_size) < 0 ||
        commit_event(app, "turn_recovery",
            snag_app_turn_failed_data(turn_id, "internal",
                "Session resumed; retain completed results and inspect uncertain side effects "
                "before further actions."),
            error, error_size) < 0)
        return -1;
    return app_warning(
        app, "recovered unfinished turn; continuing from durable context and tool results");
}
static int
finish_call(struct app_state *app, const char *turn_id, const struct snag_response_item *call,
    const char *handle, json_t *result, const char *insert, char *error, size_t error_size)
{
    struct snag_execution_config execution = snag_app_execution_config(app);
    if (!result || snag_tools_attach_output_limit(call, execution.tool_output_bytes,
                       execution.token_calibration, result) < 0) {
        json_decref(result);
        return -1;
    }
    /* Policy insertions are trusted host projections delivered with the call's
     * own outcome, so they are journaled and replayed with it. */
    if (insert && *insert) {
        const char *old = snag_json_string(result, "model_text");
        struct snag_buf text;
        snag_buf_init(&text, SNAG_RULE_TEXT_MAX + 8192u);
        if (snag_buf_printf(&text, "%s\n[policy] %s", old ? old : "", insert) < 0 ||
            snag_buf_terminate(&text) < 0 ||
            snag_json_set_new(result, "model_text", json_string((const char *)text.data)) < 0) {
            snag_buf_free(&text);
            json_decref(result);
            return -1;
        }
        snag_buf_free(&text);
    }
    struct snag_process_state *process = snag_session_process(&app->session, handle);
    json_t *ref = json_object_get(result, "output_ref");
    if (ref && process &&
        (snag_json_set_new(ref, "log_start", json_integer((json_int_t)process->log_offset)) < 0 ||
            snag_json_set_new(ref, "log_end", json_integer((json_int_t)app->session.log_end)) <
                0)) {
        json_decref(result);
        return -1;
    }
    if (commit_pending_result(app, turn_id, call->call_id, result, error, error_size) < 0)
        return -1;
    if (handle && *handle) {
        snag_tools_collected(handle);
        struct snag_process_state *p = snag_session_process(&app->session, handle);
        if (p) {
            p->log_offset = (uint64_t)app->session.log_end;
            p->log_seq = app->session.next_seq;
            memcpy(p->log_hash, app->session.prev_sha256, sizeof(p->log_hash));
            snag_tools_process_state(p);
        }
    }
    return 0;
}

/* One model tool call is filtered before any native preparation or dispatch.
 * Matching is filtering, not containment: dispatch and the tool's own argument
 * validation still decide what may run. */
struct call_rule_host {
    struct app_state *app;
    char message[512];
};

static int
call_rule_effect(void *opaque, const struct snag_rule *rule, struct snag_rule_frame *frame,
    char *error, size_t error_size)
{
    struct call_rule_host *host = opaque;
    const char *tool = snag_json_string(frame->envelope, "tool");
    const char *message = snag_rule_message(rule);
    char line[256];
    json_t *data;
    int rc;

    /* Fixed audit line: every match is journaled the same way, so no rule can
     * smuggle formatting through the log. */
    (void)snprintf(line, sizeof(line), "rule=%s decision=%s tool=%.128s", snag_rule_name(rule),
        snag_rule_verb(rule) == SNAG_RULE_DENY ? "deny" : "allow", tool ? tool : "");
    data =
        json_pack("{s:s,s:s,s:s}", "rule", snag_rule_name(rule), "chain", "out", "message", line);
    if (!data) return -1;
    rc = snag_app_commit_event(host->app, "rule_log", data, error, error_size);
    if (rc < 0) return -1;
    if (snag_rule_verb(rule) == SNAG_RULE_DENY && message)
        (void)snprintf(host->message, sizeof(host->message), "%s", message);
    return 0;
}

static int
call_rule_check(struct app_state *app, const struct snag_response_item *call, bool *rejected,
    char *message, size_t message_size, char **insertion, char *error, size_t error_size)
{
    struct call_rule_host host;
    struct snag_rule_frame frame;
    struct snag_rule_verdict verdict;
    struct snag_buf text;
    json_t *envelope, *arguments;
    bool owned;
    char rule_error[256] = "";

    *rejected = false;
    message[0] = '\0';
    *insertion = NULL;
    if (snag_rules_empty(app->config->rules)) return 0;
    owned = true;
    arguments = snag_response_arguments(call);
    snag_buf_init(&text, SNAG_MAX_TOOL_ARGUMENTS);
    if (!arguments || snag_json_diagnostic(arguments, &text) < 0 || snag_buf_terminate(&text) < 0) {
        snag_buf_free(&text);
        if (owned) json_decref(arguments);
        return snag_errorf(error, error_size, "tool call could not be canonicalized for rules");
    }
    envelope = json_pack("{s:s,s:s,s:s,s:s,s:O,s:s}", "boundary", "out", "kind", "tool_call",
        "surface", "model", "tool", call->name ? call->name : "", "value", arguments, "text",
        (const char *)text.data);
    snag_buf_free(&text);
    if (owned) json_decref(arguments);
    if (!envelope) return -1;
    memset(&host, 0, sizeof(host));
    host.app = app;
    frame.envelope = envelope;
    if (snag_rules_eval(app->config->rules, &frame, call_rule_effect, &host, &verdict, rule_error,
            sizeof(rule_error)) < 0) {
        json_decref(envelope);
        return snag_errorf(error, error_size, "rule evaluation failed: %s",
            rule_error[0] ? rule_error : "invalid rules");
    }
    json_decref(envelope);
    if (verdict.rejected) {
        *rejected = true;
        (void)snprintf(message, message_size, "%s",
            host.message[0] ? host.message : "Tool call rejected by the configured rules.");
    }
    return 0;
}

struct call_slot {
    struct snag_response_item call;
    char handle[SNAG_ID_HEX_LEN + 1u];
    char action_sha256[SNAG_SHA256_HEX_LEN + 1u];
    bool started, finished, process;
    bool rule_rejected;
    char rule_message[512];
    char *insertion;
};

static int
run_call_batch(struct app_state *app, const char *turn_id, const struct snag_credential *credential,
    struct call_slot *calls, size_t count, char *error, size_t error_size)
{
    size_t finished = 0u;
    uint64_t began = snag_monotonic_ms(), deadline = UINT64_MAX;
    const char *handoff = NULL;
    int control = 0;
    bool first_wave = true;
    /* Steering is a handoff after this accepted response's valid calls cross
     * their durable admission boundary, not permission to discard the response.
     * Commands started below are returned alive after the admission wave; short
     * adapters retain their factual outcome. */
    bool steering_handoff =
        app->session.pending_steering_count != 0u && !app->session.steering_deferred;

    /* Bind each proposal before cd can change the execution directory for
     * later calls. Replay retains this response-time identity independently
     * of the current directory recorded at admission. */
    for (size_t i = 0u; i < count; ++i) {
        if (snag_tool_action_digest(&calls[i].call, app->session.cwd, calls[i].action_sha256) < 0 ||
            call_rule_check(app, &calls[i].call, &calls[i].rule_rejected, calls[i].rule_message,
                sizeof(calls[i].rule_message), &calls[i].insertion, error, error_size) < 0)
            return -1;
    }
    while (finished < count) {
        size_t before = finished;
        bool pending = false;
        for (size_t i = 0u; i < count; ++i) {
            const struct snag_response_item *call = &calls[i].call;
            struct snag_execution_config execution;
            const char *shell = NULL;
            json_t *result = NULL;
            bool refresh = false, cancelled = false;
            if (calls[i].finished) continue;
            if (calls[i].rule_rejected) {
                result =
                    snag_tool_result("not_run", "rule_rejected", calls[i].rule_message, -1, 0u);
                if (!result) return -1;
                goto complete;
            }
            /* Snapshot only for admission, before the pump can apply controls.
             * Polling an admitted command does not consume configuration. */
            if (calls[i].process && !calls[i].started) {
                execution = snag_app_execution_config(app);
                shell = app->session.command_shell[0] ? app->session.command_shell
                                                      : app->config->shell;
            }
            control = snag_app_active_input_pump(app, 0u);
            if (control < 0) {
                snag_errorf(error, error_size, "active input or command processing failed");
                return -1;
            }
            if (control == 2 || app->interrupt_requested) {
                handoff = "turn_cancelled";
                goto handoff;
            }
            if (control == 1 || (!snag_ui_update_draining(&app->ui) &&
                    (app->irc_urgent.len ||
                        (app->irc_sleep_released && app->irc_background.len)))) {
                if (snag_app_irc_flush_urgent(app, error, error_size) < 0) return -1;
                steering_handoff = true;
            }
            if (app->yield_requested) {
                handoff = "operator_yield";
                goto handoff;
            }
            if (calls[i].started) {
                if (snag_tools_ready(calls[i].handle)) {
                    if (snag_tools_collect(calls[i].handle, NULL, &result, error, error_size) < 0 ||
                        !result)
                        return -1;
                    goto complete;
                } else if (snag_tools_handoff(calls[i].handle)) {
                    handoff = "batch_yield";
                    goto handoff;
                } else {
                    pending = true;
                }
                continue;
            }
            if (!first_wave && snag_monotonic_ms() >= deadline) {
                handoff = "batch_yield";
                goto handoff;
            }
            if (app->session.active_read_only && !snag_read_only_tool(call->name)) {
                result = snag_tool_result(
                    "not_run", "read_only", "Tool unavailable: this turn is read-only.", -1, 0u);
                if (!result) return -1;
            } else if (calls[i].process) {
                uint32_t yield_ms = 0u;
                int rc = snag_tools_prepare_execution(call, &execution, app->session.cwd,
                    app->session.max_parallel_commands, calls[i].handle, &yield_ms, &result);
                if (rc < 0) return -1;
                /* An explicitly requested zero yields after this admission
                 * wave. An omitted/null yield with default_yield_ms=0 waits
                 * for the configured max_wait_ms instead. */
                const json_t *requested_yield = json_object_get(call->arguments, "yield_ms");
                if (!requested_yield)
                    requested_yield = json_object_get(call->arguments, "yield_time_ms");
                bool immediate =
                    json_is_integer(requested_yield) && json_integer_value(requested_yield) == 0;
                if ((yield_ms || immediate) && began <= UINT64_MAX - yield_ms &&
                    began + yield_ms < deadline)
                    deadline = began + yield_ms;
                if (rc > 0) {
                    const char *reason = snag_json_string(result, "reason");
                    if (reason && !strcmp(reason, "process_limit")) {
                        json_decref(result);
                        continue; /* A later poll may free a slot in this wave. */
                    }
                }
            } else if (!strcmp(call->name, "write_stdin")) {
                const char *handle = snag_json_string(call->arguments, "handle");
                if (!snag_session_process(&app->session, handle))
                    result = snag_tool_result_not_run("managed_process_handle_mismatch");
                else
                    memcpy(calls[i].handle, handle, sizeof(calls[i].handle));
            }
            if (!result && !strcmp(call->name, "write_stdin")) {
                for (size_t j = 0u; j < i; ++j)
                    if (calls[j].started && !strcmp(calls[j].handle, calls[i].handle)) {
                        result = snag_tool_result_not_run("process_busy");
                        break;
                    }
            }
            if (result) goto complete;
            if (commit_event(app, "tool_started",
                    json_pack("{s:s,s:s,s:s,s:s}", "action_sha256", calls[i].action_sha256,
                        "call_id", call->call_id, "resolved_workdir", app->session.cwd, "turn_id",
                        turn_id),
                    error, error_size) < 0)
                return -1;
            calls[i].started = true;
            if (!strcmp(call->name, "exec_command")) {
                memcpy(calls[i].handle, call->call_id, sizeof(calls[i].handle));
                struct snag_process_state *p = snag_session_process(&app->session, call->call_id);
                if (p) {
                    p->log_offset = (uint64_t)app->session.log_end;
                    p->log_seq = app->session.next_seq;
                    memcpy(p->log_hash, app->session.prev_sha256, sizeof(p->log_hash));
                }
            }
            app->tool_active = true;
            if (snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SPINNERS,
                                           .data.value = prompt_spinner_states(app)}) < 0)
                return -1;
            int rc = calls[i].process
                         ? snag_tools_start_execution(call, app->config, &execution, shell,
                               credential, app->session.cwd, &result, error, error_size)
                         : snag_app_tool_run(app, call, credential, &result, error, error_size);
            app->tool_active = false;
            if (rc < 0) {
                json_decref(result);
                result =
                    snag_tool_result_terminal(false, error[0] ? error : "Tool adapter failed.");
            }
            refresh = true;
            cancelled = rc == 2 || app->interrupt_requested;
        complete:
            if (result) {
                if (finish_call(app, turn_id, call, calls[i].started ? calls[i].handle : NULL,
                        result, calls[i].insertion, error, error_size) < 0)
                    return -1;
                free(calls[i].insertion);
                calls[i].insertion = NULL;
                calls[i].finished = true;
                ++finished;
            } else {
                pending = true;
            }
            if (cancelled) {
                handoff = "turn_cancelled";
                goto handoff;
            }
            if (refresh &&
                snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_SPINNERS,
                                           .data.value = prompt_spinner_states(app)}) < 0)
                return -1;
        }
        first_wave = false;
        if (finished == count) break;
        if (steering_handoff) {
            handoff = "steering_handoff";
            goto handoff;
        }
        if (!pending) {
            if (finished != before) continue;
            /* Only capacity-blocked calls remain; no invocation here can free it. */
            handoff = "process_limit";
            goto handoff;
        }
        if (snag_monotonic_ms() >= deadline) {
            handoff = "batch_yield";
            goto handoff;
        }
        if (snag_tools_service(10, snag_ui_wake_fd(&app->ui), error, error_size) < 0) return -1;
    }
    return 0;

handoff:
    if (!strcmp(handoff, "turn_cancelled")) snag_tools_close_all(true);
    for (size_t i = 0u; i < count; ++i) {
        json_t *result = NULL;
        if (calls[i].finished) continue;
        if (calls[i].started && calls[i].process) {
            if (!strcmp(handoff, "turn_cancelled"))
                while (!snag_tools_ready(calls[i].handle))
                    if (snag_tools_service(10, snag_ui_wake_fd(&app->ui), error, error_size) < 0)
                        return -1;
            if (snag_tools_collect(calls[i].handle, handoff, &result, error, error_size) < 0)
                return -1;
        } else if (calls[i].started) {
            result = snag_tool_result_outcome_unknown("owner_lost");
        } else {
            /* Steering attempted every call in the admission wave. Anything
             * still unstarted was capacity-blocked, not superseded by input. */
            result = snag_tool_result_not_run(
                !strcmp(handoff, "steering_handoff") ? "process_limit" : handoff);
        }
        if (finish_call(app, turn_id, &calls[i].call, calls[i].started ? calls[i].handle : NULL,
                result, calls[i].insertion, error, error_size) < 0)
            return -1;
        free(calls[i].insertion);
        calls[i].insertion = NULL;
    }
    if (!strcmp(handoff, "turn_cancelled")) {
        if (!app->interrupt_requested) app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
        if (interrupt_turn(
                app, turn_id, "user_interrupt", true, "user", "cancelled", error, error_size) < 0)
            return -1;
        return 2;
    }
    return 0;
}

static int
execute_calls(struct app_state *app, const char *turn_id, const struct snag_response_graph *graph,
    const struct snag_credential *credential, char *error, size_t error_size)
{
    struct call_slot *calls;
    size_t count = 0u, slot = 0u;
    int rc;

    for (size_t i = 0u; i < graph->count; ++i)
        if (snag_response_graph_item(graph, i).kind == SNAG_ITEM_TOOL_CALL) ++count;
    calls = count ? calloc(count, sizeof(*calls)) : NULL;
    if (count && !calls) {
        snag_errorf(error, error_size, "cannot allocate the call batch");
        return -1;
    }
    for (size_t i = 0u; i < graph->count; ++i) {
        struct snag_response_item view = snag_response_graph_item(graph, i);
        const struct snag_response_item *call = &view;
        if (call->kind != SNAG_ITEM_TOOL_CALL) continue;
        calls[slot].call = *call;
#ifndef SNAJPAGENT_TEST_FIXTURE
        calls[slot].process =
            !app->session.active_read_only &&
            (!strcmp(call->name, "exec_command") || !strcmp(call->name, "write_stdin"));
        app->tool_waiting |= calls[slot].process;
#endif
        ++slot;
    }
    rc = run_call_batch(app, turn_id, credential, calls, count, error, error_size);
    free(calls);
    return rc;
}

static int
fail_daybreak_setup(struct app_state *app, struct turn_retry *retry, const char *turn_id,
    const char *response_id, bool withdraw, char *error, size_t error_size)
{
    char message[256];
    (void)snprintf(message, sizeof(message), "Fallback Daybreak unavailable: %.212s",
        error[0] ? error : "catalog lookup interrupted");
    retry->stop_retries = true;
    if (snag_ui_fallback_daybreak(
            &app->ui, &app->session, turn_id, response_id, "unavailable", NULL) < 0 ||
        snag_app_goal_pause(app, "turn_stopped", error, error_size) < 0)
        return 3;
    if (withdraw) {
        int rc = interrupt_turn(app, turn_id, "provider_failure", false, "recovery", "cancelled",
            error, error_size);
        (void)app_error(app, rc < 0 ? error : message);
        return rc < 0 ? 3 : 4;
    }
    return snag_app_finish_turn_failure(
        app, retry, turn_id, NULL, "provider", message, error, error_size);
}

static int
finish_user_interrupt(struct app_state *app, const char *turn_id, char *error, size_t error_size)
{
    if (interrupt_turn(
            app, turn_id, "user_interrupt", true, "user", "cancelled", error, error_size) < 0) {
        (void)app_error(app, error[0] ? error : "interruption could not be persisted");
        return 3;
    }
    (void)app_warning(app, "turn interrupted");
    return app->execute ? 6 : 1;
}

/* The caller owns the ordinary-turn budget; active goals have no ceiling. */
static int
wait_for_turn_recovery(struct app_state *app, struct turn_retry *retry)
{
    enum snag_goal_status initial_goal_status = snag_goals_status(&app->session);
    bool goal = initial_goal_status == SNAG_GOAL_ACTIVE;
    bool settings = retry->settings_invalid;
    unsigned int delay = snag_app_recovery_delay(app, settings);
    uint64_t deadline = snag_monotonic_ms() + delay;
    app->recovery_wait = true;
    /* Retried requests remain steering targets during the backoff. */
    if (!app->execute &&
        (settings ? set_input_prompt(app, true) : ensure_turn_prompt(app)) < 0) {
        app->recovery_wait = false;
        return -1;
    }
    app->steering_requested = false;
    if (settings) {
        (void)app_warning(app,
            "Waiting for valid model/context settings; use /context max, /model, or /configure. "
            "Ctrl-C interrupts; unfinished work is retained.");
    }
    while (!app->input_closed && (settings || snag_app_retry_allowed(app)) &&
           (goal ? (snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE ||
                       (snag_goals_status(&app->session) == SNAG_GOAL_PAUSED &&
                           app->session.process_count))
                 : snag_goals_status(&app->session) == initial_goal_status) &&
           (settings || snag_monotonic_ms() < deadline ||
               (goal && snag_goals_status(&app->session) == SNAG_GOAL_PAUSED))) {
        int rc = snag_app_active_input_pump(app, 25u);
        if (rc == 2 || snag_app_hold_lost_goal_lease(app)) break;
        if (app->control_requested && !app->session.response_open &&
            !app->session.pending_call_count) {
            if (apply_controls(app) < 0) {
                app->recovery_wait = false;
                return -1;
            }
            if (app->input_closed || app->interrupt_requested) break;
            if (!settings && !app->steering_requested) continue;
        }
        if (settings) {
            char error[256] = {0};
            if (rc < 0) {
                app->recovery_wait = false;
                return -1;
            }
            if (prepare_turn_settings(app, error, sizeof(error)) == 0) break;
            app->steering_requested = false;
            continue;
        }
        /* A new selection can repair the failed request. No response is open
         * during backoff, so the provider input pump does not wake it for us. */
        if (app->model_switch_requested &&
            (!goal || snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE))
            break;
        if (rc == 1) {
            if (!goal || snag_goals_status(&app->session) != SNAG_GOAL_PAUSED) break;
            app->steering_requested = false;
        }
        /* One-shot has no terminal poll; a failed input owner must not spin. */
        if (app->execute || rc < 0) (void)snag_sleep_ms(25u);
    }
    app->recovery_wait = false;
    if (app->interrupt_requested || app->input_closed) return 2;
    if (!settings && !snag_app_retry_allowed(app)) return 3;
    if (snag_goals_status(&app->session) != initial_goal_status) return 1;
    app->steering_requested = false;
    return 0;
}

int
snag_app_turn_recovery_wait(struct app_state *app, struct turn_retry *retry)
{
    uint64_t before = app->goal_work_clock ? snag_monotonic_ms() : 0u;
    int rc = wait_for_turn_recovery(app, retry);
    if (app->goal_work_clock) {
        uint64_t after = snag_monotonic_ms();
        if (!before || after < before) app->goal_work_clock = 0u;
        else if (app->goal_work_clock <= before) app->goal_work_clock += after - before;
    }
    return rc;
}

static int
wait_for_command_or_input(struct app_state *app)
{
    /* Ready results need collection immediately. A live command may instead
     * need the answer to the question that the model has just displayed. */
    for (size_t i = 0u; i < app->session.process_count; ++i)
        if (snag_tools_ready(app->session.processes[i].handle)) return 3;
    if (ensure_turn_prompt(app) < 0)
        return -1;
    app->tool_waiting = true;
    int rc = 0;
    while (!app->input_closed && !app->interrupt_requested) {
        rc = snag_app_active_input_pump(app, 25u);
        if (rc < 0 || rc == 2) break;
        if (app->control_requested && apply_controls(app) < 0) {
            rc = -1;
            break;
        }
        /* There is no open response for the input pump to interrupt here. */
        if (app->model_switch_requested || app->steering_requested || app->yield_requested ||
            (!snag_ui_update_draining(&app->ui) &&
                (app->irc_urgent.len || (app->irc_sleep_released && app->irc_background.len))))
            break;
        bool ready = false;
        for (size_t i = 0u; i < app->session.process_count; ++i)
            ready |= snag_tools_ready(app->session.processes[i].handle);
        if (ready) break;
    }
    app->tool_waiting = app->yield_requested = false;
    if (app->input_closed || app->interrupt_requested) return 2;
    return rc < 0 ? -1 : 0;
}

static int
admit_input(struct app_state *app, char *error, size_t error_size)
{
    json_t *ids = json_array();
    if (!ids) return -1;
    for (size_t i = 0; !app->session.steering_deferred && i < app->session.pending_steering_count;
        ++i) {
        const struct snag_pending_steering *p = &app->session.pending_steering[i];
        if (!p->first_context_ms && json_array_append_new(ids, json_string(p->steering_id)) < 0) {
            json_decref(ids);
            return -1;
        }
    }
    if (app->session.input_first_context_ms && !json_array_size(ids)) {
        json_decref(ids);
        return 0;
    }
    json_t *data = json_pack("{s:O,s:I,s:s}", "steering_ids", ids, "time_ms",
        (json_int_t)snag_time_ms(), "turn_id", app->session.active_turn_id);
    json_decref(ids);
    return commit_event(app, "input_admitted", data, error, error_size);
}

static bool
compaction_unavailable(int rc)
{
    return rc == SNAG_PROVIDER_COMPACT_BUSY || rc == SNAG_PROVIDER_UNSUPPORTED;
}

static bool
compaction_use_history(int rc)
{
    return rc == SNAG_APP_COMPACT_REBASE || compaction_unavailable(rc);
}

static const char *
next_ready_goal(const struct snag_session *session)
{
    const char *id, *selected = NULL;
    const json_t *goal;
    json_int_t least_turns = 0, earliest = 0;
    json_object_foreach(session->goals, id, goal) {
        if (json_integer_value(json_object_get(goal, "status")) != SNAG_GOAL_ACTIVE) continue;
        json_int_t turns = json_integer_value(json_object_get(goal, "turns"));
        json_int_t sequence = json_integer_value(json_object_get(goal, "prompt_seq"));
        if (!selected || turns < least_turns || (turns == least_turns &&
                (sequence < earliest || (sequence == earliest && strcmp(id, selected) < 0)))) {
            least_turns = turns;
            earliest = sequence;
            selected = id;
        }
    }
    return selected;
}

struct managed_resume {
    struct snag_managed_resume_cut cut;
    const char *released_instance;
    uint64_t initial_seq;
    char initial_request[SNAG_ID_HEX_LEN + 1u];
    char auth_revision[SNAG_AUTH_REVISION_MAX + 1u];
    uint64_t peer_end;
    char peer_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char peer_context_sha256[SNAG_SHA256_HEX_LEN + 1u];
};

#if SNAJPAGENT_VM
static bool
direct_public_response(const struct app_state *app,
    const struct snag_context_projection *projection, const json_t *steering,
    bool fallback_candidate)
{
    const struct snag_session *session = &app->session;
    return app->managed_owner && app->ui.view_listening && app->auth_directory.fd >= 0 &&
        (!app->cli->resume || app->managed_resume) && session->binary &&
        (fallback_candidate ? session->active_cycle == 1u : !session->active_cycle) &&
        !session->active_goal && !session->active_queued &&
        !session->context_rebase_seq && !session->compact_id[0] &&
        !session->voice_history.adopted_seq && !session->work_context &&
        !session->process_count && !json_array_size(session->active_skills) &&
        !app->turn_instructions.count &&
        (!session->turn_fallback_active || fallback_candidate) && !app->networked &&
        !app->host_tool && !projection->uncovered_auxiliary_input &&
        !projection->irc_seq && !projection->irc_count &&
        !json_array_size(steering) &&
        !json_object_get(projection->create_request.value, "previous_response_id") &&
        !json_object_size(app->config->mcp_servers) && !app->audio && !app->voice &&
        app->turn_provider->exact_token_count == SNAG_TOKEN_COUNT_OFF;
}

/* Use the serving provider record from the fixed configuration. Auth setup
 * owns the snapshots that transport reacquires and enumerates on each request. */
static bool
direct_protection_sources(const struct app_state *app,
    const struct snag_provider_config *provider, uint64_t deadline, bool fallback_candidate)
{
    const struct snag_config *config = app->config;
    const struct snag_provider_config *primary =
        snag_config_provider(config, app->session.default_provider);
    struct snag_model_selection fallback = {0};
    bool serving_fallback = fallback_candidate && app->managed_subscription_primary &&
        app->session.turn_fallback_active && managed_fixed_fallback(config, &fallback) &&
        provider == fallback.provider && !strcmp(app->turn_model, fallback.model) &&
        !strcmp(app->turn_effort, fallback.effort);
    if (!app->managed_config_sha256 || app->direct_history.ineligible ||
        !provider || (provider != primary && !serving_fallback) ||
        !provider->auth_state ||
        json_array_size(config->mcp_credentials))
        return false;
    if (app->managed_subscription_primary) {
        if (app->managed_subscription_protection_failed ||
            !app->managed_subscription_secrets.checked_config ||
            app->managed_subscription_secrets.unresolved_sources ||
            (provider->auth != SNAG_AUTH_API_KEY && provider->auth != SNAG_AUTH_CHATGPT))
            return false;
    } else if (provider->auth != SNAG_AUTH_API_KEY || !provider->api_key.retained ||
               !provider->api_key.snapshot) {
        return false;
    }
    for (size_t i = 0u; i < config->provider_count; ++i) {
        if (deadline != UINT64_MAX && snag_monotonic_ms() >= deadline) return false;
        const struct snag_secret_source *source = &config->providers[i].api_key;
        if (source->kind != SNAG_SECRET_NONE && (!source->retained || !source->snapshot))
            return false;
    }
    for (size_t i = 0u; i < config->secret_count; ++i) {
        if (deadline != UINT64_MAX && snag_monotonic_ms() >= deadline) return false;
        const struct snag_secret_source *source = &config->secrets[i];
        if (!source->retained || !source->snapshot) return false;
    }
    return deadline == UINT64_MAX || snag_monotonic_ms() < deadline;
}

/* Retain only a chained digest of the exact prior user and final text pairs.
 * The strings are NUL-free, so the terminators delimit their bytes. */
static void
direct_protection_pair(unsigned char pairs[32], const char *prompt, const char *final)
{
    struct snag_sha256 hash;
    snag_sha256_init(&hash);
    snag_sha256_update(&hash, pairs, 32u);
    snag_sha256_update(&hash, prompt, strlen(prompt) + 1u);
    snag_sha256_update(&hash, final, strlen(final) + 1u);
    snag_sha256_final(&hash, pairs);
}

struct direct_proof_walk {
    const json_t *recent;
    const char *scope;
    size_t cursor;
    uint64_t deadline;
};

static bool
direct_proof_expired(const struct direct_proof_walk *walk)
{
    return walk->deadline != UINT64_MAX && snag_monotonic_ms() >= walk->deadline;
}

static const json_t *
direct_structured_completion(struct direct_proof_walk *walk, uint64_t turn_number)
{
    const json_t *config = NULL, *completed = NULL;
    const json_t *turn = NULL, *response = NULL, *item = NULL;
    bool closed = false;
    /* Reducer turn ordinals increase at each start. The next group can
     * continue here, including when plain pairs leave gaps in the walk. */
    for (; walk->cursor < json_array_size(walk->recent); ++walk->cursor) {
        if (direct_proof_expired(walk)) return NULL;
        const json_t *entry = json_array_get(walk->recent, walk->cursor);
        const char *type = snag_json_string(entry, "type");
        const json_t *data = json_object_get(entry, "data");
        if (!type || !json_is_object(data)) return NULL;
        if (!strcmp(type, "turn_started")) {
            uint64_t observed;
            if (snag_json_integer_u64(data, "turn_number", &observed) < 0) return NULL;
            if (observed > turn_number) break;
            if (turn) return NULL;
            if (observed == turn_number) {
                turn = json_object_get(data, "turn_id");
                if (!json_is_string(turn)) return NULL;
                config = json_object_get(data, "config");
            }
        } else if (turn && !strcmp(type, "response_started") &&
            json_equal(json_object_get(data, "turn_id"), turn)) {
            if (response || json_integer_value(json_object_get(data, "cycle")) != 1)
                return NULL;
            if (!json_is_object(config) ||
                !json_equal(json_object_get(data, "provider"),
                    json_object_get(config, "provider")) ||
                !json_equal(json_object_get(data, "model"), json_object_get(config, "model")) ||
                !json_equal(json_object_get(data, "effort"), json_object_get(config, "effort")))
                return NULL;
            response = json_object_get(data, "response_id");
            if (!json_is_string(response)) return NULL;
        } else if (response && !strcmp(type, "response_completed") &&
            json_equal(json_object_get(data, "response_id"), response)) {
            const char *scope = snag_json_string(data, "continuation_scope");
            if (completed || !json_equal(json_object_get(data, "turn_id"), turn) ||
                !scope || strcmp(scope, walk->scope))
                return NULL;
            completed = data;
            struct snag_response_graph graph = {
                .items = json_object_get(data, "items"),
                .count = json_array_size(json_object_get(data, "items")),
            };
            if (graph.count != 1u) return NULL;
            struct snag_response_item final = snag_response_graph_item(&graph, 0u);
            if (final.kind != SNAG_ITEM_ASSISTANT || final.phase != SNAG_PHASE_FINAL_ANSWER ||
                !final.provider_item_id || !final.local_item_id[0])
                return NULL;
            item = json_object_get(json_array_get(graph.items, 0u), "local_item_id");
        } else if (completed && !strcmp(type, "turn_completed") &&
            json_equal(json_object_get(data, "turn_id"), turn)) {
            if (closed || !json_equal(json_object_get(data, "final_response_id"), response) ||
                !json_equal(json_object_get(data, "final_item_id"), item))
                return NULL;
            closed = true;
        }
    }
    return closed && !direct_proof_expired(walk) ? completed : NULL;
}

static bool
direct_structured_assistant(struct direct_proof_walk *walk, const json_t *input, size_t *cursor,
    uint64_t turn_number, const char **text)
{
    const json_t *completed = direct_structured_completion(walk, turn_number);
    if (!completed) return false;
    const json_t *continuation = json_object_get(completed, "continuation");
    const json_t *items = json_object_get(completed, "items");
    if (!snag_response_continuation_valid(continuation, 1u) || direct_proof_expired(walk) ||
        !json_array_size(continuation) || json_array_size(items) != 1u)
        return false;
    struct snag_response_graph graph = {.items = (json_t *)items, .count = 1u};
    struct snag_response_item final = snag_response_graph_item(&graph, 0u);
    if (final.kind != SNAG_ITEM_ASSISTANT || final.phase != SNAG_PHASE_FINAL_ANSWER ||
        !final.provider_item_id || !final.text)
        return false;
    size_t continuation_cursor = 0u;
    for (size_t before = 0u; before <= 1u; ++before) {
        while (continuation_cursor < json_array_size(continuation)) {
            if (direct_proof_expired(walk)) return false;
            const json_t *record = json_array_get(continuation, continuation_cursor);
            if ((size_t)json_integer_value(json_object_get(record, "before")) != before) break;
            if (*cursor >= json_array_size(input) ||
                !json_equal(json_array_get(input, (*cursor)++),
                    json_object_get(record, "item")))
                return false;
            ++continuation_cursor;
        }
        if (before == 1u) break;
        json_t *part = json_pack("{s:s,s:s}", "type", "output_text", "text", final.text);
        json_t *expected = part ? json_pack("{s:s,s:s,s:s,s:s,s:[o],s:s}", "type",
            "message", "id", final.provider_item_id, "role", "assistant", "status",
            "completed", "content", part, "phase", "final_answer") : NULL;
        bool matches = expected && *cursor < json_array_size(input) &&
            json_equal(json_array_get(input, (*cursor)++), expected);
        json_decref(expected);
        if (!matches) return false;
    }
    if (continuation_cursor != json_array_size(continuation) || direct_proof_expired(walk))
        return false;
    *text = final.text;
    return true;
}

static bool
direct_protection_request(const struct app_state *app, const json_t *request, const char *scope,
    uint64_t deadline)
{
    static const char metadata[] = SNAG_INPUT_METADATA_PREFIX;
    static const char host[] = SNAG_HOST_CONTINUATION_PREFIX;
    const json_t *input = json_object_get(request, "input");
    const char *prompt = app->session.active_prompt, *user = NULL;
    uint64_t turns = app->session.turn_count + (app->session.fork ? 1u : 0u);
    uint64_t users = 0u, assistants = 0u;
    uint64_t inherited = app->session.fork ? 1u : 0u;
    unsigned char pairs[32] = {0};
    bool pending = false;
    struct direct_proof_walk walk = {.scope = scope, .deadline = deadline};
    if (!prompt || json_object_get(request, "conversation") || direct_proof_expired(&walk))
        return false;
    /* Check the actual wire projection, including the reducer's prior pair and
     * known host framing. Input provenance comes from action admission. */
    for (size_t i = 0u; i < json_array_size(input);) {
        if (direct_proof_expired(&walk)) return false;
        json_t *item = json_array_get(input, i++);
        const char *role = snag_json_string(item, "role");
        const char *text = snag_json_string(item, "content");
        if (!text) {
            const char *final = NULL;
            const json_t *history;
            --i;
            if (!scope || pending || users <= inherited ||
                users != assistants + 1u || users >= turns ||
                (!walk.recent &&
                    snag_context_capture_seam(&app->session, &walk.recent, &history) < 0) ||
                !direct_structured_assistant(&walk, input, &i, users - inherited, &final))
                return false;
            direct_protection_pair(pairs, user, final);
            ++assistants;
            continue;
        }
        if (strlen(text) != json_string_length(json_object_get(item, "content"))) return false;
        if (snag_string_in(role, "assistant")) {
            bool seed = app->session.fork && users == 1u;
            bool typed = seed ? snag_json_exact_keys(item, "role content") :
                snag_json_exact_keys(item, "role content phase") &&
                snag_string_in(snag_json_string(item, "phase"), "final_answer");
            if (!typed || pending || users != assistants + 1u || users >= turns)
                return false;
            direct_protection_pair(pairs, user, text);
            ++assistants;
        } else {
            if (!snag_json_exact_keys(item, "role content")) return false;
            if (snag_string_in(role, "user")) {
                if (app->session.fork && !users) {
                    if (strcmp(snag_json_string(app->session.fork, "user"), text)) return false;
                    user = text;
                    ++users;
                } else if (pending) {
                    pending = false;
                    user = text;
                    if (++users == turns && strcmp(prompt, text)) return false;
                } else if (users == assistants && users < turns &&
                    !strncmp(text, metadata, sizeof(metadata) - 1u)) {
                    pending = true;
                } else if (!users || strncmp(text, host, sizeof(host) - 1u)) {
                    return false;
                }
            } else if (!snag_string_in(role, "developer system") || pending) {
                return false;
            }
        }
    }
    return !direct_proof_expired(&walk) && !pending &&
        users == turns && assistants + 1u == turns &&
        (!assistants || !memcmp(pairs, app->direct_history.covered_pairs, sizeof(pairs)));
}

struct managed_resume_scan {
    struct app_state *app;
    const struct managed_resume *resume;
    const struct snag_secret_set *masks;
    uint64_t expected, input_seq, completed_seq, turns, created_ms, last_close;
    char turn[SNAG_ID_HEX_LEN + 1u], response[SNAG_ID_HEX_LEN + 1u];
    char provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
    char model[SNAG_MODEL_MAX_BYTES];
    char *prompt, *final;
    unsigned char pairs[32];
    bool admitted, failed, completed, projected, gateway_covered, fork_seen, named, options;
};

static bool managed_fork_fields_safe(const struct snag_config *, const json_t *);
static bool managed_fork_rows_safe(const json_t *, const struct snag_secret_set *, uint64_t);
static bool managed_protected_masks(const struct app_state *, struct snag_secret_set *);

static bool
managed_resume_string(const json_t *value, const char *key, const char *expected)
{
    const char *actual = snag_json_string(value, key);
    return actual && expected && !strcmp(actual, expected);
}

static void
managed_resume_scan_reset(struct managed_resume_scan *scan)
{
    snag_secret_bytes_free(scan->prompt);
    snag_secret_bytes_free(scan->final);
    scan->prompt = scan->final = NULL;
    scan->input_seq = scan->completed_seq = 0u;
    scan->turn[0] = scan->response[0] = scan->provider[0] = scan->model[0] = '\0';
    scan->admitted = scan->failed = scan->completed = scan->projected = false;
}

static bool
managed_resume_masked(const struct snag_secret_set *masks, const char *text, const char *expected)
{
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    bool valid = expected && snag_vm_terminal_preview(&preview, text, strlen(text),
        &masks->wire, UINT64_MAX) == 0 && preview.len == strlen(expected) &&
        (!preview.len || !memcmp(preview.data, expected, preview.len));
    snag_buf_free(&preview);
    return valid;
}

static bool
managed_resume_scope(struct app_state *app, const char *provider_name, const char *model,
    const char *expected)
{
    const struct snag_provider_config *provider = snag_config_provider(app->config, provider_name);
    struct snag_credential credential;
    snag_credential_clear(&credential);
    bool valid = false;
    if (provider && provider->auth == SNAG_AUTH_API_KEY) {
        valid = snag_credential_resolve(&credential, &provider->api_key, NULL, 0u) == 0;
    } else if (provider && provider->auth == SNAG_AUTH_CHATGPT) {
        struct snag_auth_tokens tokens;
        snag_auth_clear(&tokens);
        if (snag_auth_load(app->store.root_fd, provider, &tokens, NULL, 0u) == 0) {
            credential = tokens.credential;
            tokens.credential = (struct snag_credential){.root_fd = -1};
            valid = true;
        }
        snag_auth_clear(&tokens);
    }
    char actual[SNAG_SHA256_HEX_LEN + 1u];
    valid = valid && expected && snag_context_continuation_scope(
        provider, model, &credential, actual) == 0 && !strcmp(actual, expected);
    snag_credential_clear(&credential);
    return valid;
}

static bool
managed_resume_projection_anchor(const json_t *projection, const struct snag_binary_anchor *before)
{
    const json_t *terminal = json_object_get(projection, "terminal");
    const char *digest = snag_json_string(terminal, "sha256");
    uint64_t end;
    if (!snag_json_exact_keys(terminal, "seq end sha256") ||
        snag_json_integer_u64(terminal, "end", &end) < 0 || end != before->end ||
        json_string_length(json_object_get(terminal, "sha256")) != SNAG_SHA256_HEX_LEN)
        return false;

    const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < sizeof(before->digest); ++i) {
        if (digest[2u * i] != hex[before->digest[i] >> 4u] ||
            digest[2u * i + 1u] != hex[before->digest[i] & 15u])
            return false;
    }
    return true;
}

static int
managed_resume_projection(struct managed_resume_scan *scan,
    const struct snag_binary_record *record, const struct snag_binary_cursor *before,
    uint64_t sequence)
{
    bool later = scan->fork_seen || scan->turns;
    unsigned int version = later ? SNAG_BINARY_DIRECT_PROJECTION_VERSION :
        SNAG_BINARY_INITIAL_PROJECTION_VERSION;
    if (!scan->completed || scan->projected || sequence != scan->completed_seq + 1u ||
        record->kind != SNAG_BINARY_PUBLIC_PROJECTION || record->version != version ||
        record->flags != SNAG_BINARY_RECORD_OPTIONAL ||
        record->size > SNAG_BINARY_PUBLIC_PROJECTION_BYTES)
        return snag_errno(ENOTSUP);
    json_t *projection = json_loadb((const char *)record->payload, record->size,
        JSON_REJECT_DUPLICATES, NULL);
    if (!projection) return snag_errno(ENOTSUP);
    const json_t *input = json_object_get(projection, "input");
    const json_t *rows = json_object_get(projection, "rows");
    const json_t *row = json_array_get(rows, 0u);
    const char *request = snag_json_string(input, "request");
    const char *source = snag_json_string(input, "source");
    uint64_t input_seq = 0u, terminal_seq = 0u;
    bool request_ok = later ?
        ((source && !strcmp(source, "submit") && request &&
             strcmp(request, scan->resume->initial_request)) ||
            (source && !strcmp(source, "terminal") && !request)) :
        request && !strcmp(request, scan->resume->initial_request);
    if (scan->fork_seen) {
        char id[64];
        uint64_t begin, end;
        snprintf(id, sizeof(id), "event/%" PRIu64 "/input_received", scan->input_seq);
        request_ok = request_ok && (request ?
            snag_json_exact_keys(input, "seq source request id begin end text") &&
                snag_hex_is_lower(request, SNAG_ID_HEX_LEN) &&
                strcmp(request, snag_json_string(scan->app->session.fork, "request_id")) :
            snag_json_exact_keys(input, "seq source id begin end text")) &&
            managed_resume_string(input, "id", id) &&
            snag_json_integer_u64(input, "begin", &begin) == 0 && !begin &&
            snag_json_integer_u64(input, "end", &end) == 0 && end == strlen(scan->prompt);
    }
    const char *instance = snag_json_bounded_string(json_object_get(projection, "instance"),
        SNAG_ID_HEX_LEN);
    uint64_t created_ms;
    bool valid = (!scan->fork_seen ||
        (snag_json_exact_keys(projection,
             "session created_ms instance response policy terminal rows turn input") &&
            instance && snag_hex_is_lower(instance, SNAG_ID_HEX_LEN) &&
            json_integer_value(json_object_get(projection, "policy")) == 1 &&
            snag_json_integer_u64(projection, "created_ms", &created_ms) == 0 &&
            created_ms == scan->created_ms && before->before.next_seq == sequence &&
            managed_resume_projection_anchor(projection, &before->before))) &&
        managed_resume_string(projection, "session",
            scan->app->session.id) && managed_resume_string(projection, "turn", scan->turn) &&
        managed_resume_string(projection, "response", scan->response) && request_ok &&
        snag_json_integer_u64(input, "seq", &input_seq) == 0 && input_seq == scan->input_seq &&
        managed_resume_masked(scan->masks, scan->prompt, snag_json_string(input, "text")) &&
        json_array_size(rows) == 1u &&
        managed_resume_masked(scan->masks, scan->final, snag_json_string(row, "text")) &&
        snag_json_integer_u64(json_object_get(projection, "terminal"), "seq", &terminal_seq) == 0 &&
        terminal_seq == scan->completed_seq;
    json_decref(projection);
    if (!valid) return snag_errno(ENOTSUP);
    scan->projected = true;
    return 0;
}

static bool
managed_resume_fork(struct managed_resume_scan *scan, const struct snag_binary_record *record,
    const json_t *data)
{
    const struct snag_session *session = &scan->app->session;
    bool goals = json_object_get(data, "goals") != NULL;
    if (scan->fork_seen || !session->fork || scan->resume->initial_seq != 2u ||
        record->flags || record->kind !=
            (goals ? SNAG_BINARY_SESSION_FORKED_GOALS : SNAG_BINARY_SESSION_FORKED) ||
        !snag_session_fork_valid(data, session->id) || !json_equal(data, session->fork) ||
        !managed_resume_string(data, "operation", scan->resume->initial_request) ||
        !managed_fork_fields_safe(scan->app->config, data))
        return false;

    const char *user = snag_json_string(data, "user");
    const char *assistant = snag_json_string(data, "assistant");
    char snapshot[SNAG_SHA256_HEX_LEN + 1u];
    snag_session_fork_pair_hash(user, assistant, snapshot);
    if (!managed_resume_string(data, "snapshot_sha256", snapshot)) return false;

    direct_protection_pair(scan->pairs, user, assistant);
    scan->fork_seen = true;
    scan->last_close = 2u;
    return true;
}

static int
managed_resume_record(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    (void)after;
    struct managed_resume_scan *scan = opaque;
    if (sequence != scan->expected++) return snag_errno(ENOTSUP);
    bool fork = scan->app->session.fork != NULL;
    if (fork && sequence == 2u) {
        return snag_string_in(type, "session_forked") && managed_resume_fork(scan, record, data)
            ? 0 : snag_errno(ENOTSUP);
    }
    if (!type) return managed_resume_projection(scan, record, before, sequence);
    if (snag_string_in(type, "session_created session_named session_options")) {
        if (scan->prompt || scan->turns) return snag_errno(ENOTSUP);
        if (!fork) return 0;
        if (!strcmp(type, "session_created")) return sequence == 1u ? 0 : snag_errno(ENOTSUP);
        bool *seen = !strcmp(type, "session_named") ? &scan->named : &scan->options;
        if (*seen) return snag_errno(ENOTSUP);
        *seen = true;
        return 0;
    }
    if (!strcmp(type, "session_checkpoint") || (!fork && !strcmp(type, "model_selection_changed")))
        return scan->prompt ? snag_errno(ENOTSUP) : 0;
    if (!strcmp(type, "input_received")) {
        const char *text = snag_json_string(data, "text");
        if (scan->prompt || !text || !*text || json_object_get(data, "origin") ||
            json_object_get(data, "content") ||
            (!scan->fork_seen && !scan->turns && sequence != scan->resume->initial_seq))
            return snag_errno(ENOTSUP);
        scan->prompt = snag_strdup_checked(text, SNAG_MAX_DIRECT_PROMPT);
        scan->input_seq = sequence;
        return scan->prompt ? 0 : -1;
    }
    if (!strcmp(type, "turn_started")) {
        const char *turn = snag_json_string(data, "turn_id");
        const json_t *config = json_object_get(data, "config");
        if (!scan->prompt || scan->turn[0] || !turn ||
            json_integer_value(json_object_get(data, "turn_number")) !=
                (json_int_t)(scan->turns + 1u) ||
            !managed_resume_string(data, "input_kind", "direct") ||
            !snag_strcpy(scan->turn, sizeof(scan->turn), turn) ||
            !snag_strcpy(scan->provider, sizeof(scan->provider),
                snag_json_string(config, "provider")) ||
            !snag_strcpy(scan->model, sizeof(scan->model), snag_json_string(config, "model")))
            return snag_errno(ENOTSUP);
        return 0;
    }
    if (!strcmp(type, "input_admitted")) {
        if (!scan->turn[0] || scan->admitted ||
            !managed_resume_string(data, "turn_id", scan->turn) ||
            json_array_size(json_object_get(data, "steering_ids")))
            return snag_errno(ENOTSUP);
        scan->admitted = true;
        return 0;
    }
    if (!strcmp(type, "response_started")) {
        const char *response = snag_json_string(data, "response_id");
        if (!scan->admitted || scan->response[0] || !response ||
            !managed_resume_string(data, "turn_id", scan->turn) ||
            !snag_strcpy(scan->response, sizeof(scan->response), response) ||
            !snag_strcpy(scan->provider, sizeof(scan->provider),
                snag_json_string(data, "provider")) ||
            !snag_strcpy(scan->model, sizeof(scan->model), snag_json_string(data, "model")))
            return snag_errno(ENOTSUP);
        return 0;
    }
    if (!strcmp(type, "response_output"))
        return scan->response[0] ? 0 : snag_errno(ENOTSUP);
    if (!strcmp(type, "response_failed")) {
        if (fork || !scan->response[0] || scan->completed) return snag_errno(ENOTSUP);
        scan->response[0] = '\0';
        scan->failed = true;
        return 0;
    }
    if (!strcmp(type, "turn_fallback_started"))
        return scan->failed && !scan->response[0] ? 0 : snag_errno(ENOTSUP);
    if (!strcmp(type, "response_completed")) {
        struct snag_response_graph graph = {.items = json_object_get(data, "items"),
            .count = json_array_size(json_object_get(data, "items"))};
        struct snag_response_item final = snag_response_graph_item(&graph, 0u);
        const char *scope = snag_json_string(data, "continuation_scope");
        if (!scan->response[0] || scan->completed || graph.count != 1u ||
            !managed_resume_string(data, "response_id", scan->response) ||
            !managed_resume_string(data, "turn_id", scan->turn) ||
            final.kind != SNAG_ITEM_ASSISTANT || final.phase != SNAG_PHASE_FINAL_ANSWER ||
            !final.text || !final.provider_item_id ||
            (fork && strcmp(scan->provider, scan->app->config->provider)) ||
            !managed_resume_scope(scan->app, scan->provider, scan->model, scope))
            return snag_errno(ENOTSUP);
        scan->final = snag_strdup_checked(final.text, SNAG_MAX_PUBLIC_ITEM);
        if (!scan->final) return -1;
        scan->completed = true;
        scan->completed_seq = sequence;
        return 0;
    }
    if (!strcmp(type, "turn_completed")) {
        if (!scan->completed || !scan->projected ||
            !managed_resume_string(data, "turn_id", scan->turn) ||
            !managed_resume_string(data, "final_response_id", scan->response))
            return snag_errno(ENOTSUP);
        direct_protection_pair(scan->pairs, scan->prompt, scan->final);
        if (!strcmp(scan->provider, scan->app->config->provider))
            scan->gateway_covered = true;
        ++scan->turns;
        scan->last_close = sequence;
        managed_resume_scan_reset(scan);
        return 0;
    }
    return snag_errno(ENOTSUP);
}

static bool
managed_typed_resume_lane(const struct app_state *app)
{
    return !app->managed_primary_selection &&
        (app->host_tool || app->irc_supervised || json_object_get(app->session.fork, "rows"));
}

static bool
managed_gateway_key_current(const struct snag_provider_config *gateway)
{
    if (!gateway || gateway->auth != SNAG_AUTH_API_KEY || !gateway->api_key.retained ||
        !gateway->api_key.snapshot)
        return false;
    struct snag_secret_source source = gateway->api_key;
    const char *saved = source.snapshot;
    source.retained = false;
    source.snapshot = NULL;
    char *fresh = NULL;
    bool same = snag_secret_source_resolve(&source, &fresh, NULL, 0u) == 0 &&
        fresh && !strcmp(fresh, saved);
    snag_secret_bytes_free(fresh);
    return same;
}

static bool
managed_gateway_masks(const struct app_state *app, const struct snag_secret_set *masks)
{
    const struct snag_config *config = app->config;
    const struct snag_provider_config *gateway = config->provider[0]
        ? snag_config_provider(config, config->provider) : NULL;
    if (!gateway || config->provider_count > 2u || strcmp(snag_app_fallback_model(app), "off") ||
        strcmp(gateway->name, app->session.default_provider) ||
        config->secret_count || json_array_size(config->mcp_credentials) ||
        json_object_size(config->mcp_servers) ||
        !masks->checked_config || masks->unresolved_sources || masks->wire.count != 1u)
        return false;

    /* A fixed gateway profile also permits its unused subscription stanza. */
    for (size_t i = 0u; i < config->provider_count; ++i) {
        const struct snag_provider_config *provider = &config->providers[i];
        if (provider != gateway && (strcmp(provider->name, "codex") ||
                provider->auth != SNAG_AUTH_CHATGPT ||
                strcmp(provider->base_url, SNAG_CHATGPT_BASE) ||
                provider->api_key.kind != SNAG_SECRET_NONE || provider->fallback_daybreak))
            return false;
    }
    return managed_gateway_key_current(gateway) &&
        !strcmp(gateway->api_key.snapshot, masks->wire.values[0]);
}

static bool
member_resume_scope(void *opaque, const char *provider, const char *model, const char *effort,
    const char *scope)
{
    struct app_state *app = opaque;
    const char *gateway = app->config->provider;
    if (app->managed_fixed_primary_selection &&
        (!provider || !strcmp(provider, gateway))) {
        const struct snag_provider_config *primary = snag_config_provider(app->config, gateway);
        /* The chronological restore check binds model-only compaction to the current pair. */
        return model && (!provider || managed_fixed_primary_pair(app, primary, model, effort)) &&
            (scope ? managed_resume_scope(app, gateway, model, scope) : provider != NULL);
    }
    if (app->managed_direct) {
        const char *primary_effort = snag_app_resolve_effort(app->config->reasoning_effort);
        return model && !strcmp(model, app->config->model) &&
            (!provider || (!strcmp(provider, gateway) && effort && primary_effort &&
                !strcmp(effort, primary_effort))) &&
            (scope ? managed_resume_scope(app, gateway, model, scope) : provider != NULL);
    }
    if (app->managed_team_fallback) {
        if (!model) return false;
        if (!provider || !strcmp(provider, gateway)) {
            const char *primary_effort = snag_app_resolve_effort(app->config->reasoning_effort);
            return !strcmp(model, app->config->model) &&
                (!provider || (effort && primary_effort && !strcmp(effort, primary_effort))) &&
                (scope ? managed_resume_scope(app, gateway, model, scope) : provider != NULL);
        }
        struct snag_model_selection fallback = {0};
        return effort && managed_fixed_fallback(app->config, &fallback) &&
            !strcmp(provider, fallback.provider->name) && !strcmp(model, fallback.model) &&
            !strcmp(effort, fallback.effort) &&
            (!scope || managed_resume_scope(app, provider, model, scope));
    }
    return model && (!provider || !strcmp(provider, gateway)) &&
        managed_resume_scope(app, gateway, model, scope);
}

static bool
member_resume_sources(struct app_state *app, const struct snag_secret_set *masks)
{
    return snag_app_typed_subscription(app) ? managed_typed_subscription_current(app) :
        managed_gateway_masks(app, masks);
}

static bool
member_typed_prefix(struct app_state *app, const struct managed_resume *resume,
    const struct snag_wire_secrets *chat_masks, const struct snag_secret_set *base_masks,
    struct snag_secret_set *file_masks, struct snag_protected_turn *restored)
{
    const json_t *fork = app->session.fork;
    if (json_object_get(fork, "rows") &&
        ((app->ui.goal_policy.phase != SNAG_GOAL_POLICY_ABSENT) != app->session.goal_work_enabled ||
            !base_masks || !managed_fork_rows_safe(fork, base_masks,
            snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS)))
        return false;
    struct snag_journal_cursor cut = {
        .offset = (int64_t)resume->cut.end, .next_seq = resume->cut.seq + 1u,
    };
    memcpy(cut.prev_sha256, resume->cut.sha256, sizeof(cut.prev_sha256));
    struct snag_history_recovery recovery = {.proof = app->ui.context_recovery,
        .instance = resume->released_instance ? resume->released_instance : app->ui.view_instance,
        .startup = &app->recovery_startup};
    bool interval = app->session.context_recovery_seq != 0u;
    if (interval && (!recovery.proof || !chat_masks)) return false;
    if (snag_history_restore_protected_turns(&app->store, &app->session, &cut,
        resume->initial_seq, resume->initial_request, app->ui.managed_peer_startup,
        interval ? &recovery : NULL,
        app->managed_team_fallback, app->managed_direct, chat_masks, base_masks,
        app->ui.managed_peer_startup ? NULL : file_masks,
        app->managed_fixed_primary_selection ? app->config : NULL, member_resume_scope,
        app, restored) < 0) return false;
    if (resume->released_instance) app->recovery_turn_base = recovery.turn_base;
    return !interval || app->recovery_turn_base == recovery.turn_base;
}

static bool
member_resume_prefix(struct app_state *app, const struct managed_resume *resume,
    const struct snag_secret_set *masks, struct snag_secret_set *file_masks,
    struct snag_protected_turn *restored)
{
    const struct snag_wire_secrets *chat_masks = app->session.context_recovery_seq ?
        snag_app_managed_chat_secrets(app,
            snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS) : NULL;
    return member_resume_sources(app, masks) &&
        member_typed_prefix(app, resume, chat_masks, masks, file_masks, restored) &&
        member_resume_sources(app, masks);
}

static bool
member_resume_restore(struct app_state *app, const struct managed_resume *resume, bool install)
{
    struct snag_secret_set masks = {0}, file_masks = {0};
    struct snag_protected_turn restored = {0};
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    bool retained = snag_app_typed_subscription(app) ? managed_protected_masks(app, &masks) :
        snag_secret_set_limit(&masks, SNAG_WIRE_BODY_MAX) == 0 &&
        snag_secret_set_build_retained_until(&masks, app->config, NULL,
            deadline, NULL, 0u) == 0;
    bool verified = retained && member_resume_prefix(app, resume, &masks, &file_masks, &restored);
    if (!verified || !install) {
        snag_protected_turn_close(&restored);
        snag_secret_set_free(&masks);
        snag_secret_set_free(&file_masks);
        return verified;
    }
    app->protected_turn.turn = restored;
    app->protected_turn.annotated = file_masks.checked_config;
    if (file_masks.checked_config) {
        snag_secret_set_free(&masks);
        masks = file_masks;
    }
    app->protected_turn.secrets = masks;
    app->protected_turn.enabled = true;
    app->protected_turn.rich = true;
    app->protected_turn.covered_turns = protected_interval_turns(app);
    app->direct_history.ineligible = true;
    app->member_resume_held = true;
    if (snag_app_typed_subscription(app)) app->managed_private_after = resume->cut.seq;
    return true;
}

static bool
managed_fork_resume_features(const struct app_state *app, const struct snag_binary_identity *id)
{
    uint64_t features = SNAG_BINARY_FEATURE_FORK;
    if (json_object_get(app->session.fork, "goals")) features |= SNAG_BINARY_FEATURE_GOAL_WORK;
    bool goal_policy = app->ui.goal_policy.phase != SNAG_GOAL_POLICY_ABSENT;
    return !app->managed_primary_selection && !managed_typed_resume_lane(app) &&
        goal_policy == app->session.goal_work_enabled &&
        (id->required_read & features) == features && (id->required_write & features) == features;
}

static bool
managed_resume_direct_prefix(struct app_state *app, const struct managed_resume *resume,
    struct snag_secret_set *masks, struct managed_resume_scan *scan)
{
    struct snag_session view;
    struct snag_binary_identity identity;
    struct snag_binary_identity current_identity;
    struct snag_binary_anchor current_anchor;
    snag_file_info writer, reader;
    unsigned char header[SNAG_BINARY_HEADER_SIZE];
    snag_session_init(&view);
    struct snag_history_scan *history = snag_history_scan_open(
        &app->store, &view, app->session.id, &identity);
    bool valid = false;
    if (!history) goto done;
    if (snag_fstat(app->session.log_fd, &writer) < 0 ||
        snag_fstat(view.log_fd, &reader) < 0 ||
        writer.st_dev != reader.st_dev || writer.st_ino != reader.st_ino ||
        resume->cut.seq + 1u != app->session.next_seq ||
        resume->cut.end != (uint64_t)app->session.log_end ||
        strcmp(resume->cut.sha256, app->session.prev_sha256))
        goto done;
    if (snag_pread(app->session.log_fd, header, sizeof(header), 0) != (ssize_t)sizeof(header) ||
        snag_binary_header_decode(header, sizeof(header), &current_identity, &current_anchor) < 0 ||
        identity.created_ms != current_identity.created_ms ||
        identity.required_read != current_identity.required_read ||
        identity.required_write != current_identity.required_write ||
        memcmp(identity.id, current_identity.id, sizeof(identity.id)))
        goto done;
    bool fork = app->session.fork != NULL;
    if (fork && !managed_fork_resume_features(app, &identity)) goto done;
    if (!managed_protected_masks(app, masks)) goto done;
    struct snag_journal_cursor tail = {.offset = (int64_t)resume->cut.end,
        .next_seq = resume->cut.seq + 1u};
    memcpy(tail.prev_sha256, resume->cut.sha256, sizeof(tail.prev_sha256));
    uint64_t checked = 0u;
    int rc = 1;
    for (unsigned int pass = 0u; rc == 1 && pass < 4u; ++pass)
        rc = snag_history_scan_stage(history, &tail, 32u * 1024u * 1024u, &checked);
    if (rc) goto done;
    *scan = (struct managed_resume_scan){.app = app, .resume = resume, .expected = 1u,
        .masks = masks, .created_ms = identity.created_ms};
    for (unsigned int pass = 0u; rc >= 0 && pass < 4u; ++pass) {
        rc = snag_history_scan_records(
            history, 32u * 1024u * 1024u, managed_resume_record, scan, &checked);
        if (!rc) break;
    }
    valid = rc == 0 && checked == resume->cut.seq && scan->expected == resume->cut.seq + 1u &&
        !scan->prompt && (fork ? scan->fork_seen : scan->turns != 0u) &&
        scan->turns == app->session.turn_count &&
        (!app->managed_subscription_primary || scan->gateway_covered);
    if (valid && fork) {
        const struct snag_provider_config *provider =
            snag_config_provider(app->config, app->config->provider);
        valid = !strcmp(app->session.default_provider, app->config->provider) &&
            managed_gateway_key_current(provider);
    }
done:
    managed_resume_scan_reset(scan);
    snag_history_scan_close(history);
    snag_session_close(&view);
    return valid;
}

static int
managed_resume_restore_protection(struct app_state *app, const struct managed_resume *resume,
    char *error, size_t error_size)
{
    if (managed_typed_resume_lane(app)) {
        if ((!app->session.fork || json_object_get(app->session.fork, "rows")) &&
            member_resume_restore(app, resume, true))
            return 0;
    } else {
        struct managed_resume_scan scan = {0};
        struct snag_secret_set masks = {0};
        const struct snag_provider_config *gateway = app->managed_subscription_primary
            ? snag_config_provider(app->config, app->config->provider) : NULL;
        char current[SNAG_AUTH_REVISION_MAX + 1u];
        if ((!app->managed_subscription_primary || managed_gateway_key_current(gateway)) &&
            managed_resume_direct_prefix(app, resume, &masks, &scan) &&
            (!app->managed_subscription_primary ||
                (managed_subscription_auth_current(app, current) &&
                    !strcmp(current, resume->auth_revision)))) {
            app->direct_history.armed = true;
            app->direct_history.ineligible = false;
            app->direct_history.covered_turns = scan.turns;
            memcpy(app->direct_history.covered_pairs, scan.pairs, sizeof(scan.pairs));
            app->managed_subscription_gateway_covered = scan.gateway_covered;
            /* The verified prefix supplies only a close for future protected turns. */
            app->protected_turn.turn.last_close = scan.last_close;
            app->protected_turn.secrets = masks;
            app->protected_turn.covered_turns = scan.turns;
            app->protected_turn.enabled = true;
            return 0;
        }
        snag_secret_set_free(&masks);
    }
    return snag_fail(error, error_size, ENOTSUP,
        "managed resume protected history could not be verified");
}

static void
arm_assistant_preview(struct app_state *app, const char *turn, const char *response, bool later)
{
    uint64_t seq = later ? app->direct_history.sequence : app->initial_input.sequence;
    const char *input_turn = later ? app->direct_history.turn : app->initial_input.turn;
    if (!seq || strcmp(input_turn, turn) || app->direct_history.ineligible ||
        app->protected_turn.annotated ||
        (!later && strcmp(app->initial_input.session, app->session.id)))
        return;
    app->assistant_preview.input_seq = seq;
    app->assistant_preview.cycle = app->session.active_cycle;
    memcpy(app->assistant_preview.turn, turn, SNAG_ID_HEX_LEN + 1u);
    (void)snprintf(app->assistant_preview.id, sizeof(app->assistant_preview.id), "%s/0", response);
}

static bool
checked_direct_literals(const struct snag_secret_set *protection, uint64_t deadline)
{
    if (!protection->checked_config || protection->unresolved_sources ||
        (deadline != UINT64_MAX && snag_monotonic_ms() >= deadline))
        return false;
    for (size_t i = 0u; i < protection->wire.count; ++i) {
        if (deadline != UINT64_MAX && snag_monotonic_ms() >= deadline) return false;
        const char *secret = protection->wire.values[i];
        if (!snag_utf8_valid((const unsigned char *)secret, strlen(secret), true)) return false;
    }
    return deadline == UINT64_MAX || snag_monotonic_ms() < deadline;
}

static bool
managed_protected_masks(const struct app_state *app, struct snag_secret_set *masks)
{
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    return snag_secret_set_limit(masks, SNAG_WIRE_BODY_MAX) == 0 &&
        snag_secret_set_build_retained_until(masks, app->config, NULL, deadline, NULL, 0u) == 0 &&
        (!app->managed_subscription_primary ||
            snag_secret_set_merge_until(masks, &app->managed_subscription_secrets,
                deadline, NULL, 0u) == 0) &&
        checked_direct_literals(masks, deadline);
}

static bool
protected_render_matches(const struct app_state *app,
    const struct snag_context_projection *projection)
{
    const struct snag_session *session = &app->session;
    const struct snag_journal_cursor *source = &projection->source;
    return projection->journal_covered && !projection->uncovered_auxiliary_input &&
        source->next_seq == session->next_seq && source->offset == session->log_end &&
        !strcmp(source->prev_sha256, session->prev_sha256) &&
        /* Managed tool images are journal assets. media_read verifies their
         * size and digest, and protected_dispatch_matches checks the complete
         * rendered request. The transcript only contains the tool labels. */
        !json_object_get(projection->create_request.value, "previous_response_id") &&
        !app->voice && !app->audio && !json_object_size(app->config->mcp_servers);
}

static bool
protected_dispatch_matches(const struct app_state *app, const struct snag_context_projection *p,
    const struct snag_journal_cursor *expected)
{
    char hash[SNAG_SHA256_HEX_LEN + 1u];
    size_t size;
    return expected->next_seq == app->session.next_seq &&
        expected->offset == app->session.log_end &&
        !strcmp(expected->prev_sha256, app->session.prev_sha256) &&
        snag_json_digest_bounded(
            p->create_request.value, SNAG_CONTEXT_MAX_REQUEST, hash, &size) == 0 &&
        size == p->create_request.bytes && !strcmp(hash, p->create_request.sha256);
}

static bool
protected_capture(struct app_state *app, const struct snag_secret_set *transport)
{
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    if (!snag_app_typed_subscription(app)) {
        return checked_direct_literals(transport, deadline) &&
            snag_secret_set_merge_until(
                &app->protected_turn.secrets, transport, deadline, NULL, 0u) == 0 &&
            checked_direct_literals(&app->protected_turn.secrets, deadline);
    }

    deadline = managed_subscription_deadline(app);
    if (!checked_direct_literals(transport, deadline) ||
        !managed_subscription_capture(app, NULL, transport) ||
        app->managed_subscription_protection_failed) {
        managed_subscription_protection_lost(app);
        return false;
    }

    uint64_t started = snag_monotonic_ms();
    const struct snag_secret_set *live = &app->managed_subscription_secrets;
    bool retained = snag_secret_set_merge_until(
            &app->protected_turn.secrets, live, deadline, NULL, 0u) == 0 &&
        checked_direct_literals(&app->protected_turn.secrets, deadline) &&
        managed_subscription_charge(app, started);
    if (!retained) managed_subscription_protection_lost(app);
    return retained;
}

bool
snag_app_protected_compact_prepare(struct app_state *app,
    const struct snag_context_projection *projection, bool exact_count)
{
    if (!app->protected_turn.enabled) return false;
    char hash[SNAG_SHA256_HEX_LEN + 1u];
    size_t size;
    const struct snag_session *session = &app->session;
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    bool active_source = turn->turn_started && projection->source_seq >= turn->turn_started;
    if (exact_count || !protected_render_matches(app, projection) ||
        session->response_open || session->pending_call_count ||
        (!turn->last_close && !active_source) || !projection->source_seq ||
        projection->source_seq >= projection->source.next_seq ||
        (active_source && (!session->active_turn || strcmp(turn->turn, session->active_turn_id))) ||
        snag_json_digest_bounded(projection->create_request.value, SNAG_CONTEXT_MAX_COMPACT,
            hash, &size) < 0 || size != projection->create_request.bytes ||
        strcmp(hash, projection->create_request.sha256)) {
        protected_turn_hold(app);
        return false;
    }
    return true;
}

void
snag_app_protected_compact_event(struct app_state *app, int committed, uint64_t seq,
    const char *type, const json_t *data)
{
    if (!app->protected_turn.enabled) return;
    if (committed < 0 ||
        snag_protected_turn_event(&app->protected_turn.turn, seq, type, data) < 0) {
        protected_turn_hold(app);
    } else if (app->peer_direct_tail && app->direct_tail.input_seq) {
        /* Compaction appends outside commit_event_with_request. */
        if (app->direct_tail.bound.next_seq == seq &&
            app->direct_tail.bound.offset == app->session.committed_start &&
            app->session.next_seq == seq + 1u)
            advance_direct_tail(app, DIRECT_TAIL_KEEP, seq);
        else
            revoke_direct_tail(app);
    }
}

bool
snag_app_protected_compact_dispatch(struct app_state *app,
    const struct snag_context_projection *projection)
{
    if (!app->protected_turn.enabled) return false;
    const struct snag_session *session = &app->session;
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    char hash[SNAG_SHA256_HEX_LEN + 1u];
    size_t size;
    const struct snag_journal_cursor *source = &projection->source;
    bool started = source->next_seq < UINT64_MAX &&
        session->next_seq == source->next_seq + 1u;
    /* Upkeep can acknowledge a checkpoint immediately after compaction_started. */
    bool checkpoint = source->next_seq <= UINT64_MAX - 2u &&
        session->next_seq == source->next_seq + 2u &&
        session->committed_start == source->offset &&
        session->committed_end > session->committed_start &&
        session->checkpoint_seq == source->next_seq + 1u &&
        snag_session_has_adjacent_checkpoint(session);
    if ((!started && !checkpoint) || session->log_end <= source->offset ||
        session->active_compact_source_seq != projection->source_seq ||
        !turn->compact[0] || strcmp(session->active_compact_id, turn->compact) ||
        strcmp(session->active_compact_source_sha256, projection->model_input.sha256) ||
        strcmp(session->active_compact_scope, projection->continuation_scope) ||
        snag_json_digest_bounded(projection->create_request.value, SNAG_CONTEXT_MAX_COMPACT,
            hash, &size) < 0 || size != projection->create_request.bytes ||
        strcmp(hash, projection->create_request.sha256)) {
        protected_turn_hold(app);
        return false;
    }
    return true;
}

void
snag_app_protected_compact_capture(struct app_state *app,
    const struct snag_context_projection *projection, const struct snag_secret_set *transport)
{
    if (!app->protected_turn.enabled) return;
    const struct snag_session *session = &app->session;
    if (session->active_compact_source_seq != projection->source_seq ||
        strcmp(session->active_compact_id, app->protected_turn.turn.compact) ||
        !protected_capture(app, transport))
        protected_turn_hold(app);
}

static bool
protected_literal_unchanged(const struct snag_secret_set *protection, const char *value,
    uint64_t deadline)
{
    size_t bytes = strlen(value);
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    bool safe = snag_vm_terminal_preview(&preview, value, bytes, &protection->wire,
        deadline) == 0 &&
        preview.len == bytes && !memcmp(preview.data, value, bytes);
    snag_buf_free(&preview);
    return safe;
}

static bool
managed_fork_rows_safe(const json_t *fork, const struct snag_secret_set *protection,
    uint64_t deadline)
{
    size_t i;
    const json_t *row;
    json_array_foreach((json_t *)json_object_get(fork, "rows"), i, row) {
        if (!protected_literal_unchanged(protection, snag_json_string(row, "text"), deadline))
            return false;
    }
    json_array_foreach((json_t *)json_object_get(fork, "goals"), i, row) {
        if (!protected_literal_unchanged(protection, snag_json_string(row, "objective"), deadline))
            return false;
    }
    return true;
}

static bool
managed_fork_fields_safe(const struct snag_config *config, const json_t *fork)
{
    struct snag_secret_set protection = {0};
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    bool safe = snag_secret_set_build_retained_until(
        &protection, config, NULL, deadline, NULL, 0u) == 0 &&
        checked_direct_literals(&protection, deadline);
    const char *const fields[] = {"user", "assistant"};

    for (size_t i = 0u; safe && i < sizeof(fields) / sizeof(*fields); ++i)
        safe = protected_literal_unchanged(
            &protection, snag_json_string(fork, fields[i]), deadline);
    size_t i;
    const json_t *row;
    if (safe) json_array_foreach(json_object_get(fork, "goals"), i, row) {
        if (!protected_literal_unchanged(
                &protection, snag_json_string(row, "objective"), deadline)) {
            safe = false;
            break;
        }
    }
    snag_secret_set_free(&protection);
    return safe;
}

static json_t *
protected_response_rows(const json_t *response, const struct snag_secret_set *protection,
    uint64_t deadline)
{
    if (!checked_direct_literals(protection, deadline)) return NULL;
    return snag_vm_terminal_rows(response, &protection->wire, deadline);
}

static bool
direct_structured_final(const struct snag_response_graph *graph,
    const struct snag_graph_decision *decision)
{
    if (decision->outcome != SNAG_GRAPH_FINAL || graph->count != 1u ||
        !json_array_size(graph->continuation) ||
        !snag_response_continuation_valid(graph->continuation, graph->count))
        return false;
    struct snag_response_item final = snag_response_graph_item(graph, 0u);
    return final.kind == SNAG_ITEM_ASSISTANT && final.phase == SNAG_PHASE_FINAL_ANSWER &&
        final.provider_item_id && final.text;
}

static json_t *
protected_direct_input(const struct app_state *app, const char *turn,
    const struct snag_secret_set *protection, uint64_t deadline, bool later)
{
    uint64_t seq = later ? app->direct_history.sequence : app->initial_input.sequence;
    const char *input_turn = later ? app->direct_history.turn : app->initial_input.turn;
    const char *request = later ? app->direct_history.request : app->initial_input.request;
    if (!seq || strcmp(input_turn, turn) || !app->session.active_prompt) return NULL;
    const char *text = app->session.active_prompt;
    size_t bytes = strlen(text);
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    json_t *input = NULL;
    if (snag_vm_terminal_preview(&preview, text, bytes, &protection->wire, deadline) == 0) {
        char id[64];
        snprintf(id, sizeof(id), "event/%" PRIu64 "/input_received", seq);
        input = json_pack("{s:I,s:s,s:I,s:I,s:o}", "seq", (json_int_t)seq, "id", id,
            "begin", (json_int_t)0, "end", (json_int_t)bytes, "text",
            json_stringn(preview.data ? (const char *)preview.data : "", preview.len));
        if (input &&
            ((*request && json_object_set_new(input, "request", json_string(request)) < 0) ||
                (later && json_object_set_new(input, "source",
                    json_string(app->direct_history.terminal_input ? "terminal" : "submit"))
                    < 0))) {
            json_decref(input);
            input = NULL;
        }
    }
    snag_buf_free(&preview);
    return input;
}
static void
activate_direct_tail(struct app_state *app, const char *turn, const char *response,
    const struct snag_credential *credential, bool direct, bool later)
{
    struct snag_app_direct_tail *tail = &app->direct_tail;
    if (!tail->input_seq || app->peer_direct_tail) return;

    if (app->managed_subscription_primary) {
        clear_direct_tail(app);
        return;
    }

    uint64_t seq = later ? app->direct_history.sequence : app->initial_input.sequence;
    if (!direct || seq != tail->input_seq || strcmp(tail->turn, turn) ||
        !credential->len || strcmp(credential->value, app->turn_provider->api_key.snapshot)) {
        clear_direct_tail(app);
        return;
    }
    memcpy(tail->response, response, sizeof(tail->response));
    tail->phase = "active";

    struct snag_secret_set protection = {0};
    uint64_t now = snag_monotonic_ms();
    uint64_t deadline = now + 5000u;
    int saved = errno;
    if (now && snag_secret_set_build_until(
                   &protection, app->config, credential, deadline, NULL, 0u) == 0 &&
        checked_direct_literals(&protection, deadline) && snag_monotonic_ms() < deadline) {
        json_t *prompt = protected_direct_input(app, turn, &protection, deadline, later);
        if (prompt) {
            tail->user = json_pack("{s:O,s:s,s:O}", "id", json_object_get(prompt, "id"),
                "role", "user", "text", json_object_get(prompt, "text"));
            json_decref(prompt);
        }
    }
    snag_secret_set_free(&protection);
    errno = saved;
}

static void
activate_peer_direct_tail(struct app_state *app, const struct snag_credential *credential)
{
    struct snag_app_direct_tail *tail = &app->direct_tail;
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    const struct snag_secret_set *masks = &app->protected_turn.secrets;
    if (!app->peer_direct_tail || !tail->input_seq) return;

    const struct snag_provider_config *gateway = &app->config->providers[0];
    uint64_t deadline = managed_subscription_deadline(app);
    if (!direct_tail_current(tail, &app->session) || !turn->response_open ||
        turn->input_seq != tail->input_seq || strcmp(turn->turn, tail->turn) ||
        !managed_typed_subscription_current(app) || !checked_direct_literals(masks, deadline)) {
        revoke_direct_tail(app);
        return;
    }
    if (tail->user) return;
    if (turn->cycle != 1u || !turn->primary_response || app->turn_provider != gateway ||
        !credential->len || strcmp(credential->value, gateway->api_key.snapshot)) {
        clear_direct_tail(app);
        return;
    }

    json_t *row = snag_protected_turn_user_row(turn, &masks->wire, deadline);
    if (!row) {
        clear_direct_tail(app);
        return;
    }
    tail->user = row;
    memcpy(tail->response, turn->response, sizeof(tail->response));
    tail->phase = "active";
    if (snag_app_publish_view_state(app) < 0) revoke_direct_tail(app);
}

#endif /* SNAJPAGENT_VM */

static int
run_turn(struct app_state *app, struct turn_retry *retry, const char *prompt,
    const struct snag_queued_turn *queued, bool goal_turn, bool timer_turn, bool read_only,
    const json_t *content)
{
    char turn_id[SNAG_ID_HEX_LEN + 1u];
    char response_id[SNAG_ID_HEX_LEN + 1u];
    char error[256];
    const char *report_message = error;
    char provider_source_hash[SNAG_SHA256_HEX_LEN + 1u];
    char rejected_request_hash[SNAG_SHA256_HEX_LEN + 1u] = {0};
#if SNAJPAGENT_VM
    char repeated_gateway_request[SNAG_SHA256_HEX_LEN + 1u] = {0};
    uint64_t repeated_gateway_input_generation = 0u;
#endif
    bool compacted_before_response = false;
    bool skip_proactive_compaction = false;
    bool wrapup_requested = false;
    bool continuing = app->session.active_turn;
    enum { FALLBACK_NONE, FALLBACK_PREPARE, FALLBACK_READY } fallback = FALLBACK_NONE;
    bool fallback_daybreak = false;
    bool fallback_history_only = false;
    bool fallback_protected = false;
#if SNAJPAGENT_VM
    bool direct = false;
#endif
    unsigned int next_cycle = continuing ? app->session.active_cycle + 1u : 1u;
    struct snag_credential credential;
    struct snag_response_graph graph;
    struct snag_secret_set protection = {0};
    json_t *steering = NULL;
    struct snag_context_projection projection = {0};
    struct snag_execution_config execution = {0};
    struct snag_buf request_body = {0};
    size_t prompt_max = queued ? SNAG_MAX_QUEUED_TEXT : SNAG_MAX_DIRECT_PROMPT;
    int result = 4;
    snag_credential_clear(&credential);
    error[0] = '\0';
    if (app->ui.fallback_daybreak.status &&
        snag_ui_fallback_daybreak(&app->ui, &app->session, NULL, NULL, NULL, NULL) < 0)
        return 3;
    if (!snag_text_valid(prompt, 1u, prompt_max)) {
        (void)app_error(app, queued ? "queued prompt must be nonempty valid UTF-8 within 256 KiB"
                                    : "prompt must be nonempty valid UTF-8 within 1 MiB");
        return 2;
    }
    if (persist_session(app, error, sizeof(error)) < 0) {
        (void)app_error(app, error);
        return 3;
    }
    if (read_only && app->networked && !app->execute &&
        select_view(app, SNAG_RENDER_ROLLOUT, false) < 0)
        return 6;
    if (prepare_turn_settings(app, error, sizeof(error)) < 0) {
        retry->settings_invalid = true;
        (void)app_error(app, error);
        return 2;
    }
    if (continuing) {
        execution = snag_app_execution_config(app);
    } else if (snag_config_resolve_execution(app->config, app->turn_provider->name, app->turn_model,
                   &execution, error, sizeof(error)) < 0) {
        (void)app_error(app, error);
        return 2;
    }
    snag_execution_calibrate(&execution, context_calibration(app, app->turn_provider,
        app->turn_model, app->turn_effort));
    provider_capacity_source_sha256(app->turn_provider, app->turn_model, provider_source_hash);
    graph = (struct snag_response_graph){0};
    if (snag_app_recover_cwd(app, error, sizeof(error)) < 0) goto fail;
    if (continuing) {
        snag_instructions_free(&app->turn_instructions);
        if (app->session.active_instructions &&
            snag_instructions_metadata_valid(
                app->session.active_instructions, error, sizeof(error)) < 0)
            goto fail;
        for (size_t i = 0; i < json_array_size(app->session.active_instructions); ++i) {
            const json_t *entry = json_array_get(app->session.active_instructions, i);
            const char *label = json_is_object(entry) ? snag_json_string(entry, "label") : NULL;
            char *path = snag_strdup_checked(
                json_is_string(entry) ? json_string_value(entry) : snag_json_string(entry, "path"),
                SNAG_PATH_MAX_BYTES);
            if (!path) goto fail;
            if (snag_instructions_add_owned(&app->turn_instructions, path, error, sizeof(error)) <
                0)
                goto fail;
            if (label && snag_instructions_label_last(
                             &app->turn_instructions, label, error, sizeof(error)) < 0)
                goto fail;
        }
    } else {
        if (app->config->read_agents_md) {
            if (snag_instructions_discover_context(&app->turn_instructions, app->session.cwd,
                    snag_json_string(app->session.work_context, "root"), error, sizeof(error)) < 0)
                goto fail;
        } else
            snag_instructions_free(&app->turn_instructions);
        json_t *saved = app->session.pending_input
                            ? json_object_get(app->session.pending_input, "instructions")
                            : NULL;
        size_t count = saved ? json_array_size(saved) : app->cli->doc_instructions.count;
        for (size_t i = 0; i < count; ++i) {
            const json_t *entry = saved ? json_array_get(saved, i) : NULL;
            const char *path = saved
                                   ? (json_is_string(entry) ? json_string_value(entry)
                                                              : snag_json_string(entry, "path"))
                                   : app->cli->doc_instructions.paths[i];
            const char *label = saved && json_is_object(entry) ? snag_json_string(entry, "label")
                                                                : NULL;
            if (!path || snag_instructions_add_file(
                              &app->turn_instructions, path, error, sizeof(error)) < 0)
                goto fail;
            if (label && snag_instructions_label_last(
                             &app->turn_instructions, label, error, sizeof(error)) < 0)
                goto fail;
        }
    }
    if (continuing) {
        memcpy(turn_id, app->session.active_turn_id, sizeof(turn_id));
    } else if (snag_random_id(turn_id) < 0) {
        report_message = "cryptographic turn id generation failed";
        goto fail;
    }
    if (!continuing) {
        app->turn_started_ms = snag_monotonic_ms();
        app->turn_output_tokens = 0u;
        app->turn_prompt_seen = false;
        const char *goal_id = goal_turn ? next_ready_goal(&app->session) : NULL;
        if (goal_turn && !goal_id) {
            result = 0;
            goto out;
        }
        json_t *started = json_pack(
                "{s:{s:s,s:s,s:o,s:s,s:s,s:s,s:i,s:i,s:i,s:i,s:I,s:I,s:I,s:I,s:I,s:I,s:b,s:I},"
                "s:s,s:o,s:I,s:b,s:s?,s:o,s:s,s:s,s:I,s:s}",
                "config", "capability_version", SNAJPAGENT_CAPABILITY_VERSION, "effort",
                app->turn_effort, "max_output_tokens",
                app->turn_capacity.max_output_tokens
                    ? json_integer((json_int_t)app->turn_capacity.max_output_tokens)
                    : json_null(),
                "model", app->turn_model, "provider", app->turn_provider->name, "profile_id",
                SNAJPAGENT_PROFILE_ID, "prompt_schema", 1, "replay_schema", 1, "tool_schema", 1,
                "max_parallel_commands", (int)execution.max_parallel_commands, "default_yield_ms",
                (json_int_t)execution.default_yield_ms, "max_wait_ms",
                (json_int_t)execution.max_wait_ms, "default_timeout_ms",
                (json_int_t)execution.default_timeout_ms, "max_timeout_ms",
                (json_int_t)execution.max_timeout_ms, "tool_output_bytes",
                (json_int_t)execution.tool_output_bytes, "output_cache_bytes",
                (json_int_t)execution.output_cache_bytes, "parallel_tool_calls",
                app->turn_provider->parallel_tool_calls, "max_turn_retries",
                (json_int_t)retry->limit, "input_kind",
                goal_turn    ? "goal"
                : queued     ? "queued"
                : timer_turn ? "timer"
                             : "direct",
                "instructions", snag_instructions_metadata_json(&app->turn_instructions),
                "received_at_ms",
                (json_int_t)(queued ? queued->received_ms : app->input_received_ms), "read_only",
                read_only, "queue_id", queued ? queued->queue_id : NULL, "queue_seq",
                queued ? json_integer((json_int_t)queued->seq) : json_null(), "text", prompt,
                "turn_id", turn_id, "turn_number", (json_int_t)(app->session.turn_count + 1u),
                "cwd", app->session.cwd);
        if (!started || (goal_id &&
                snag_json_set_new(started, "goal_id", json_string(goal_id)) < 0)) {
            json_decref(started);
            goto fail;
        }
        if (commit_input(app, "turn_started", started, content, error, sizeof(error)) < 0)
            goto fail;
    }
    int skills_rc = snag_app_skills_begin(app, (goal_turn || timer_turn) ? NULL : prompt,
        continuing, app->retry_skill_binding, error, sizeof(error));
    if (skills_rc < 0) goto fail;
    if (skills_rc > 0) {
        if (commit_event(app, "turn_failed",
                snag_app_turn_failed_data(turn_id, "tool", error), error, sizeof(error)) < 0)
            goto fail;
        (void)app_error(app, error);
        result = app->execute ? 4 : 0;
        goto out;
    }
    if (!continuing && queued && !app->execute && render_prompt(app, false, prompt) < 0) {
        report_message = "queued prompt could not be rendered";
        goto output_fail;
    }
    if (!app->execute && ensure_turn_prompt(app) < 0) {
        report_message = "active prompt could not be displayed";
        goto output_fail;
    }
    if (app_textf(app, SNAG_UI_RUNTIME, "turn › %s started%s · model=%s · effort=%s · cwd=%s",
            turn_id, read_only ? " (read-only)" : "", app->turn_model, app->turn_effort,
            app->session.cwd) < 0) {
        report_message = "turn runtime facts could not be rendered";
        goto output_fail;
    }
    for (unsigned int cycle = next_cycle; cycle != 0u; ++cycle) {
        struct snag_graph_decision decision;
        const char *count_method = "unknown";
        uint64_t response_begin_ms;
        unsigned int provider_retry_count = 0u;
        struct snag_provider_failure provider_failure;
        int provider_rc;
        snag_app_response_cycle_release(app, &graph, &steering, &projection, &request_body);
        snag_secret_set_free(&protection);
        memset(&provider_failure, 0, sizeof(provider_failure));
        error[0] = '\0';
        if (snag_app_hold_lost_goal_lease(app)) goto user_interrupted;
        if (snag_goal_turn_limit(&app->session) &&
            (!app->goal_budget_wrapup || wrapup_requested)) {
            retry->stop_retries = true;
            result = snag_app_finish_turn_failure(app, retry, turn_id, "provider_failure",
                "provider", "The goal limit prevents another request.", error, sizeof(error));
            goto out;
        }
        bool reconfigured =
            (app->session.pending_controls & (SNAG_CONTROL_CONFIG | SNAG_CONTROL_RELOAD)) != 0u;
        if (apply_controls(app) < 0) goto fail;
        if (app->input_closed) {
            result = 0;
            goto out;
        }
        if (app->interrupt_requested) goto user_interrupted;
        app->provider_request_ready = false;
        bool selected_new_model =
            app->session.active_turn &&
            (!app->session.turn_fallback_active || app->model_switch_requested ||
                fallback == FALLBACK_NONE) &&
            (app->session.turn_fallback_active ||
                strcmp(app->session.active_turn_provider, app->session.default_provider) != 0 ||
                strcmp(app->session.active_turn_model, app->session.default_model) != 0 ||
                strcmp(app->session.active_turn_effort,
                    snag_app_resolve_effort(app->session.default_effort)) != 0);
        if (selected_new_model || reconfigured) skip_proactive_compaction = false;
        if (selected_new_model &&
            commit_event(app, "turn_model_changed",
                json_pack("{s:s,s:s,s:s,s:s,s:s}", "new_effort",
                    snag_app_resolve_effort(app->session.default_effort), "old_provider",
                    app->session.active_turn_provider, "old_model", app->session.active_turn_model,
                    "old_effort", app->session.active_turn_effort, "turn_id", turn_id),
                error, sizeof(error)) < 0)
            goto fail;
        bool settings_changed = fallback == FALLBACK_PREPARE || reconfigured ||
            selected_new_model ||
            strcmp(app->turn_provider->name, app->session.active_turn_provider) ||
            strcmp(app->turn_model, app->session.active_turn_model) ||
            strcmp(app->turn_effort, app->session.active_turn_effort);
        app->model_switch_requested = false;
        if (settings_changed) {
            if (prepare_turn_settings(app, error, sizeof(error)) < 0) {
                retry->settings_invalid = true;
                result = 2;
                goto report;
            }
            provider_capacity_source_sha256(
                app->turn_provider, app->turn_model, provider_source_hash);
            if (!app->execute && set_input_prompt(app, true) < 0) goto fail;
        }
        if (fallback == FALLBACK_PREPARE) fallback = FALLBACK_READY;
        bool daybreak_call = app->session.turn_fallback_active && fallback_daybreak;
        const char *primary_program = NULL;
        if (!app->execute && ensure_turn_prompt(app) < 0) goto fail;
#if SNAJPAGENT_VM
        char primary_revision[SNAG_AUTH_REVISION_MAX + 1u];
        if (app->managed_team_fallback && daybreak_call &&
            !managed_subscription_sources_current(app, NULL)) {
            (void)snag_errorf(
                error, sizeof(error), "subscription account is unavailable or changed");
            result = fail_daybreak_setup(app, retry, turn_id, "", false, error, sizeof(error));
            goto out;
        }
#endif
#ifndef SNAJPAGENT_TEST_FIXTURE
        /* Recovery must apply /model and /configure before checking credentials;
         * the old provider's failed snapshot must not prevent either remedy. */
        bool initial_auth = credential.len == 0u;
        bool read_snapshot = initial_auth || settings_changed;
#if SNAJPAGENT_VM
        /* Direct qualification samples the named credential itself. */
        read_snapshot = read_snapshot && !app->managed_direct;
#endif
        if (read_snapshot) {
            snag_credential_clear(&credential);
            if (snag_auth_read(app->store.root_fd, app->turn_provider, false, NULL, &credential,
                    snag_app_active_input_pump, app, error, sizeof(error)) < 0) {
                if (daybreak_call && !app->interrupt_requested && !app->control_requested &&
                    !app->model_switch_requested && !app->input_closed) {
                    result = fail_daybreak_setup(app, retry, turn_id, "", false, error,
                        sizeof(error));
                    goto out;
                }
                result = initial_auth ? 2 : 3;
                goto report;
            }
        }
#endif

#if SNAJPAGENT_VM
        if (app->managed_direct) {
            provider_rc = snag_app_managed_direct_qualify(app, app->turn_provider, app->turn_model,
                app->turn_effort, &credential, primary_revision, &primary_program,
                snag_app_active_input_pump, error, sizeof(error));
            if (app->input_closed) {
                result = 0;
                goto out;
            }
            if (app->interrupt_requested) goto user_interrupted;
            if (provider_rc == 1) goto steered_before_response;
            if (provider_rc != 0) {
                retry->stop_retries = true;
                const struct snag_protected_turn *turn = &app->protected_turn.turn;
                if (app->protected_turn.enabled &&
                    !app->session.process_count &&
                    app->protected_turn.checked_dispatches == turn->cycle &&
                    snag_protected_turn_can_withdraw_subscription(turn) &&
                    managed_direct_unsent_masks(app, &credential)) {
                    if (error[0]) (void)app_error(app, error);
                    result = interrupt_turn(app, turn_id, "provider_failure", false,
                        "recovery", "cancelled", error, sizeof(error)) < 0 ? 3 : 4;
                    if (result == 4) {
                        /* Keep the committed goal eligible for an explicit pause. */
                        app->goal_armed = false;
                        app->managed_scoped_goal_arm = false;
                        app->managed_goal_generation = 0u;
                        (void)app_error(app, "The subscription request was not sent. "
                            "Pause any active goal before sending a new message when access "
                            "returns.");
                    }
                } else {
                    result = snag_app_finish_turn_failure(app, retry, turn_id, NULL, "provider",
                        error[0] ? error : "Subscription selection is unavailable",
                        error, sizeof(error));
                }
                goto out;
            }
            memcpy(app->managed_direct_dispatch_revision, primary_revision,
                sizeof(primary_revision));
        }
        if (app->managed_subscription_primary &&
            (!managed_subscription_capture(app, &credential, NULL) ||
                (snag_app_typed_subscription(app) &&
                    app->managed_subscription_protection_failed))) {
            (void)snag_errorf(
                error, sizeof(error), "subscription account is unavailable or changed");
            result = 3;
            goto report;
        }
#endif

        if (snag_app_irc_flush_urgent(app, error, sizeof(error)) < 0) {
            report_message = error[0] ? error : "urgent IRC input could not be admitted";
            goto fail;
        }
        if (admit_input(app, error, sizeof(error)) < 0) {
            (void)app_error(app, error);
            result = 3;
            goto out;
        }
        /* steering_requested is only the wake/interrupt edge. Once the
         * durable pending steers have been admitted to this request, keeping
         * the edge set would spuriously interrupt or add an empty cycle. */
        if (!app->session.steering_deferred) app->steering_requested = false;
        const char *fit_reason = "provider_rejection";
        bool fallback_call = app->session.turn_fallback_active;
        bool scoped_goal = snag_goal_scope_active(&app->session);
        bool minimal_rebased_request = app->session.context_rebase_seq > app->session.compact_seq &&
                                       !app->session.context_rebase_has_new_results &&
                                       strcmp(app->session.context_rebase_turn_id, turn_id) == 0;
        /* A rejection survives fresh-input handoff, interruption and reopen. Only
         * the rejected binding and uncompacted lineage require preparation here. */
        if (!scoped_goal && snag_input_observation_matches(&app->session.capacity_rejection,
                app->turn_provider->name, app->turn_model, app->turn_effort, provider_source_hash,
                app->session.compact_id)) {
            apply_capacity_ceiling(app, app->turn_provider, app->turn_model, &app->turn_capacity);
            if (!minimal_rebased_request && !fallback_call && !app->history_recovery_rebase) {
                goto fit_rejected_context;
            }
            if (fallback_call) {
                fallback_history_only = true;
            } else {
                app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
                app->history_recovery_rebase = !minimal_rebased_request;
            }
        }
        steering = snag_app_steering_snapshot(&app->session);
        error[0] = '\0';
        if (!steering || snag_random_id(response_id) < 0) {
            if (app->interrupt_requested) goto user_interrupted;
            result = snag_app_finish_turn_failure(app, retry, turn_id, NULL, "context",
                error[0] ? error : "response context projection failed", error, sizeof(error));
            goto out;
        }
        bool pure_history_recovery = scoped_goal || minimal_rebased_request ||
            (fallback_call && fallback_history_only) ||
            (app->history_orientation == SNAG_HISTORY_ORIENTATION_RECOVERY &&
                app->history_recovery_rebase);
        int build_rc = snag_app_request_build(app, steering, cycle,
            fallback_call && fallback_history_only, &credential, &projection, &count_method,
            error, sizeof(error));
        if (app->input_closed) {
            result = 0;
            goto out;
        }
        if (build_rc < 0) {
            bool request_oversized = errno == E2BIG;
            bool image_boundary = errno == EFBIG &&
                strstr(error, "Image request exceeds 12 MiB") != NULL;
            if (app->interrupt_requested) goto user_interrupted;
            if (fallback_call && (image_boundary || request_oversized) && !pure_history_recovery) {
                fallback_history_only = true;
                goto rebuild_request;
            }
            if (image_boundary && !pure_history_recovery) {
                app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
                app->history_recovery_rebase = true;
                goto rebuild_request;
            }
            if (request_oversized && !pure_history_recovery) goto fit_hard_context;
            if (request_oversized) {
                /* Even the current-turn recovery envelope cannot fit. Repeating
                 * the identical local projection cannot make progress. */
                retry->stop_retries = true;
            }
            if (snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE)
                app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
            result = snag_app_finish_turn_failure(app, retry, turn_id, NULL, "context",
                error[0] ? error : "response context projection failed", error, sizeof(error));
            goto out;
        }
        if (snag_app_provider_activity(app, true) < 0) goto fail;
        provider_rc = app->goal_budget_wrapup ? SNAG_APP_COUNT_SKIPPED :
            snag_app_provider_count(app, projection.count_request.value, &credential,
                &projection.input_tokens_bound, &count_method, error, sizeof(error));
        if (snag_app_provider_activity(app, false) < 0) goto fail;
        if (provider_rc == 1 &&
            (app->steering_requested || app->control_requested || app->model_switch_requested))
            goto steered_before_response;
        if (provider_rc == 2 && app->interrupt_requested) goto user_interrupted;
        if (provider_rc == SNAG_PROVIDER_CONTEXT_OVERFLOW) {
            if (fallback_call && !pure_history_recovery) {
                fallback_history_only = true;
                goto rebuild_request;
            }
            if (!pure_history_recovery) goto fit_hard_context;
            result = snag_app_finish_turn_failure(app, retry, turn_id, NULL, "context",
                "input-token counter rejected the minimal recovery request", error, sizeof(error));
            goto out;
        }
        if (provider_rc != 0 && provider_rc != SNAG_APP_COUNT_SKIPPED) {
            goto preflight_failure;
        }
        if (!snag_ui_update_draining(&app->ui) &&
            (app->irc_urgent.len || (app->irc_sleep_released && app->irc_background.len)))
            goto rebuild_request;
        {
            bool compacted = false;
            bool repeated_rejection = rejected_request_hash[0] &&
                strcmp(rejected_request_hash, projection.create_request.sha256) == 0;
            uint64_t measured = projection.input_tokens_bound;
            /* Recovery drops the history that the previous response measured.
             * Only an exact count of this projection can prove it too large. */
            bool measured_known = !strcmp(count_method, "exact") ||
                (!pure_history_recovery && snag_app_measured_input(app, &measured));
            bool over_hard = measured_known && app->turn_capacity.hard_input_known &&
                             measured > app->turn_capacity.hard_input_tokens;
            int compact_rc;

            if (fallback_call && over_hard && !pure_history_recovery) {
                fallback_history_only = true;
                goto rebuild_request;
            }
            if (over_hard && pure_history_recovery) {
                char failure[256];
                (void)snprintf(failure, sizeof(failure),
                    "minimal recovery request input count %llu (%s) exceeds hard budget %llu",
                    (unsigned long long)projection.input_tokens_bound, count_method,
                    (unsigned long long)app->turn_capacity.hard_input_tokens);
                result = snag_app_finish_turn_failure(
                    app, retry, turn_id, NULL, "context", failure, error, sizeof(error));
                goto out;
            }
            compact_rc = 0;
            /* A decreasing estimate can still keep an ordinary request waiting
             * through the entire archive. One successful checkpoint is enough
             * for a soft threshold; confirmed overflow still requires fitting. */
            /* Retained overlap can leave the request unchanged despite an
             * advancing checkpoint. Keep fitting without resending it; the
             * compact builder requires strictly advancing source coverage. */
            /* A per-call fallback must never replace the primary checkpoint. */
            if (!fallback_call && !pure_history_recovery && repeated_rejection)
                compact_rc = snag_app_compact_for_capacity(app, "provider_rejection",
                    &credential, &compacted, error, sizeof(error));
            else if (!fallback_call && !pure_history_recovery &&
                     (over_hard || (!compacted_before_response && !skip_proactive_compaction)))
                compact_rc = snag_app_compact_before_response(app, &credential,
                    projection.input_tokens_bound, count_method, &compacted, error, sizeof(error));
            if (compact_rc == 1 &&
                (app->steering_requested || app->control_requested ||
                    app->model_switch_requested)) {
                goto steered_before_response;
            }
            if (compact_rc == 2 && app->interrupt_requested) goto user_interrupted;
            if (snag_provider_preflight_handled(compact_rc)) {
                provider_rc = compact_rc;
                goto preflight_failure;
            }
            /* A soft threshold need not discard restored history. Let the
             * selected model try it, and recover only on actual overflow. */
            if (compact_rc == SNAG_APP_COMPACT_REBASE && !over_hard && !repeated_rejection) {
                skip_proactive_compaction = true;
                compact_rc = 0;
            }
            if (compact_rc == SNAG_APP_COMPACT_REBASE ||
                (compaction_unavailable(compact_rc) && (over_hard || repeated_rejection))) {
                if (compaction_unavailable(compact_rc)) {
                    skip_proactive_compaction = true;
                    if (app_warning(app,
                            "native compaction unavailable; recovering from durable history") < 0)
                        goto output_fail;
                }
                app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
                app->history_recovery_rebase = true;
                goto rebuild_request;
            }
            if (compact_rc == SNAG_PROVIDER_UNSUPPORTED ||
                (compact_rc == SNAG_PROVIDER_REJECTED && !over_hard && !repeated_rejection &&
                    snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE)) {
                /* A soft threshold is not proof that the existing request
                 * cannot fit. Try it without reopening the failed operation. */
                skip_proactive_compaction = true;
                if (app_warning(app, compact_rc == SNAG_PROVIDER_REJECTED
                            ? "provider rejected proactive compaction. Keeping current context"
                            : "native compaction unavailable; keeping current context") < 0)
                    goto output_fail;
                compact_rc = 0;
            }
            if (compact_rc == SNAG_PROVIDER_COMPACT_BUSY) {
                provider_rc = SNAG_PROVIDER_OVERLOADED;
                goto preflight_failure;
            }
            if (compact_rc != 0) {
                /* The consecutive-failure bound is terminal for this turn:
                 * retrying would only fail again until new input clears it. */
                if (app->compaction_bounded) retry->stop_retries = true;
                result = snag_app_finish_turn_failure(app, retry, turn_id, NULL,
                    (over_hard || repeated_rejection) ? "context" : "provider",
                    error[0] ? error : "pre-response compaction failed", error, sizeof(error));
                goto out;
            }
            if (compacted) {
                compacted_before_response = true;
                goto rebuild_request;
            }
            if (repeated_rejection && !pure_history_recovery) {
                app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
                app->history_recovery_rebase = true;
                goto rebuild_request;
            }
        }
        if (rejected_request_hash[0] &&
            strcmp(rejected_request_hash, projection.create_request.sha256) == 0) {
            static const char failure[] =
                "capacity recovery produced an identical provider request";
            result = snag_app_finish_turn_failure(
                app, retry, turn_id, NULL, "context", failure, error, sizeof(error));
            goto out;
        }
        const char *request_tier =
            snag_json_string(projection.create_request.value, "service_tier");
        const char *effective_tier =
            snag_app_service_tier(app, app->turn_provider, app->turn_model);
        if (app->control_requested ||
            strcmp(request_tier ? request_tier : "", effective_tier ? effective_tier : ""))
            goto rebuild_request;
        const char *program = NULL;
        if (primary_program &&
            (snag_json_set_new(projection.create_request.value, "access_programs",
                 json_pack("{s:s}", "cyber", primary_program)) < 0 ||
                snag_json_document_measure(&projection.create_request,
                    SNAG_CONTEXT_MAX_REQUEST) < 0)) {
            report_message = "Daybreak request could not be prepared";
            goto output_fail;
        }
        if (daybreak_call) {
            struct snag_secret_set catalog_protection = {0};
            if (snag_ui_fallback_daybreak(
                    &app->ui, &app->session, turn_id, response_id, "checking", NULL) < 0)
                goto fail;
            provider_rc = snag_app_prepare_daybreak(
                app, &credential, &projection.create_request, &catalog_protection, &program,
                error, sizeof(error));
#if SNAJPAGENT_VM
            if (app->managed_subscription_primary &&
                (!managed_subscription_capture(app, NULL, &catalog_protection) ||
                    app->managed_subscription_protection_failed)) {
                provider_rc = -1;
                (void)snag_errorf(error, sizeof(error),
                    "subscription credential protection is unavailable");
            }
#endif
            snag_secret_set_free(&catalog_protection);
#if SNAJPAGENT_VM
            /* Catalog authentication can renew the subscription. Reacquire the
             * actual generation credential before measuring or sending the
             * request, and keep the original account fence on that snapshot. */
            if (provider_rc == 0 && app->managed_subscription_primary) {
                snag_credential_clear(&credential);
                if (snag_auth_read(app->store.root_fd, app->turn_provider, false, NULL,
                        &credential, snag_app_active_input_pump, app, error, sizeof(error)) < 0 ||
                    !managed_subscription_capture(app, &credential, NULL))
                    provider_rc = -1;
            }
#endif
            if (app->input_closed) {
                result = 0;
                goto out;
            }
            bool controlled =
                app->model_switch_requested || app->control_requested || app->steering_requested;
            if ((controlled || app->interrupt_requested) &&
                snag_ui_fallback_daybreak(
                    &app->ui, &app->session, turn_id, response_id, "interrupted", NULL) < 0)
                goto fail;
            if (app->interrupt_requested) goto user_interrupted;
            if (controlled)
                goto steered_before_response;
            if (provider_rc != 0) {
                bool withdraw = false;
#if SNAJPAGENT_VM
                /* An authenticated catalog refusal ends the pending attempt without a dispatch. */
                const struct snag_protected_turn *turn = &app->protected_turn.turn;
                withdraw = provider_rc == SNAG_PROVIDER_UNSUPPORTED && app->managed_team_fallback &&
                    app->protected_turn.enabled && turn->fallback && !turn->fallback_dispatched &&
                    managed_subscription_sources_current(app, NULL);
#endif
                result = fail_daybreak_setup(app, retry, turn_id, response_id, withdraw, error,
                    sizeof(error));
                goto out;
            }
        }
        if (
#if SNAJPAGENT_VM
            !app->managed_subscription_primary &&
#endif
            snag_app_request_diagnostics(app, &credential, &projection.create_request,
                &request_body, error, sizeof(error)) < 0) {
            report_message = "request diagnostics could not be prepared";
            goto output_fail;
        }
        if (app->history_recovery_rebase && !fallback_call &&
            commit_event(app, "context_rebased",
                json_pack("{s:s,s:s}", "reason",
                    app->session.active_goal ? "goal_recovery" : "turn_recovery", "turn_id",
                    turn_id),
                error, sizeof(error)) < 0) {
            report_message = error[0] ? error : "recovery context boundary could not be persisted";
            goto fail;
        }
        bool capture_protection = false;
#if SNAJPAGENT_VM
        /* A fork's inherited exchange is not a local turn, but its first local
         * response extends an existing protected pair and therefore uses the
         * same version-3 projection as every later direct response. */
        bool later = app->session.turn_count > 1u ||
            (app->session.fork && app->session.turn_count > 0u);
        uint64_t protection_started = snag_monotonic_ms();
        uint64_t protection_deadline = app->managed_subscription_primary
            ? managed_subscription_deadline(app) : UINT64_MAX;
        bool fallback_candidate = fallback_protected && fallback_call && cycle == 2u;
        if (app->protected_turn.enabled &&
            ((daybreak_call && !snag_app_typed_subscription(app)) ||
                pure_history_recovery || !protected_render_matches(app, &projection)))
            protected_turn_hold(app);
        if (app->managed_team_fallback && daybreak_call &&
            (!app->protected_turn.enabled || !managed_subscription_sources_current(app, NULL))) {
            (void)snag_errorf(error, sizeof(error), "protected fallback source is unavailable");
            result = fail_daybreak_setup(app, retry, turn_id, "", false, error, sizeof(error));
            goto out;
        }
        bool clean = !snag_app_typed_subscription(app) &&
            !continuing && !timer_turn && !content && !pure_history_recovery &&
            !app->protected_turn.annotated && !compacted_before_response &&
            ((cycle == 1u && !fallback_call) || fallback_candidate) &&
            direct_public_response(app, &projection, steering, fallback_candidate);
        bool direct_history = clean && !read_only && !retry->attempts &&
            (!later || (app->direct_history.sequence &&
                app->direct_history.covered_turns == app->session.turn_count - 1u &&
                !strcmp(app->direct_history.turn, turn_id)));
        bool direct_sources = direct_history && direct_protection_sources(
            app, app->turn_provider, protection_deadline, fallback_candidate);
        bool direct_request = direct_sources && direct_protection_request(app,
            projection.create_request.value, projection.continuation_scope, protection_deadline);
        direct = direct_request;
        if (app->managed_subscription_primary && !snag_app_typed_subscription(app) &&
            !managed_subscription_charge(app, protection_started))
            direct = false;
        capture_protection =
            (clean && app->session.turn_count == 1u &&
                (!app->managed_subscription_primary || direct)) ||
            (later && direct);
#endif
        /* Closing responses use the turn's attachment even after goal status changes. */
        if (snag_app_hold_lost_goal_lease(app)) goto user_interrupted;
#if SNAJPAGENT_VM
        struct snag_journal_cursor protected_dispatch = {0};
#endif
        if (app->goal_budget_wrapup) {
            const json_t *request = projection.create_request.value;
            const json_t *tools = json_object_get(request, "tools");
            uint64_t max_output;
            if (!json_is_array(tools) || json_array_size(tools) ||
                !snag_string_in(snag_json_string(request, "tool_choice"), "none") ||
                snag_json_integer_u64(request, "max_output_tokens", &max_output) < 0 ||
                !max_output || max_output > 512u) {
                result = snag_app_finish_turn_failure(app, retry, turn_id, "provider_failure",
                    "provider", "The goal limit prevents another request.", error, sizeof(error));
                goto out;
            }
            wrapup_requested = true;
        }
        app->response_started_ms = snag_monotonic_ms();
        if (commit_event(app, "response_started",
                snag_app_response_started_data(app, turn_id, response_id, cycle, &projection,
                    count_method, provider_source_hash, steering),
                error, sizeof(error)) < 0) {
            report_message = error[0] ? error : "response setup could not be persisted";
            goto fail;
        }
#if SNAJPAGENT_VM
        if (app->protected_turn.enabled) protected_dispatch = direct_tail_bound(&app->session);
        if (fallback_candidate) fallback_protected = false;
        if (app->managed_subscription_primary && !snag_app_typed_subscription(app) && !direct)
            managed_subscription_protection_lost(app);
        activate_direct_tail(app, turn_id, response_id, &credential, direct, later);
#endif
        /* A completed fallback is a one-call override. A temporary failure
         * can leave this same call pending without reopening the primary. */
        bool sent_with_fallback_history_only = fallback_history_only;
        fallback = FALLBACK_NONE;
        fallback_daybreak = false;
        fallback_history_only = false;
        compacted_before_response = false;
        app->history_orientation = SNAG_HISTORY_ORIENTATION_NONE;
        app->history_recovery_rebase = false;
        json_decref(projection.count_request.value);
        projection.count_request.value = NULL;
        if (app_textf(app, SNAG_UI_RUNTIME,
                "response › %s started · turn=%s · cycle=%u · model=%s · profile=%s", response_id,
                turn_id, cycle, app->turn_model, SNAJPAGENT_PROFILE_ID) < 0) {
            report_message = "response runtime facts could not be rendered";
            goto output_fail;
        }
        if (request_body.len &&
            snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_PROTOCOL,
                                       .label = "request.body",
                                       .text = (const char *)request_body.data,
                                       .len = request_body.len}) < 0) {
            json_t *partial = json_array();
            static const char failure[] = "request diagnostics could not be rendered";
            if (!partial ||
                snag_app_fail_response(app, retry, turn_id, response_id, cycle, "output",
                    failure, partial, 0u, "output_failure", NULL, error, sizeof(error)) < 0) {
                report_message =
                    error[0] ? error : "diagnostic output failure could not be persisted";
                goto fail;
            }
            report_message = failure;
            goto output_fail;
        }
        snag_buf_free(&request_body);
        snag_app_reset_stream(app);
        response_begin_ms = snag_time_ms();
        error[0] = '\0';
        if (snag_app_provider_activity(app, true) < 0) goto fail;
        if (daybreak_call) {
            if (snag_ui_fallback_daybreak(
                    &app->ui, &app->session, turn_id, response_id, "requested", program) < 0)
                goto fail;
        } else if (!app->goal_budget_wrapup) {
            snag_app_irc_summary_start(app, &projection, &credential);
        }
#if SNAJPAGENT_VM
        if (direct && !app->managed_subscription_primary)
            arm_assistant_preview(app, turn_id, response_id, later);
#endif
        bool protected_cycle = false;
        bool repeat_gateway_rejection = false;
#if SNAJPAGENT_VM
        repeat_gateway_rejection = repeated_gateway_request[0] != '\0';
        if (app->protected_turn.enabled) {
            protected_cycle = protected_dispatch_matches(app, &projection, &protected_dispatch);
            if (!protected_cycle) protected_turn_hold(app);
        }
        if (repeat_gateway_rejection &&
            (!protected_cycle || !snag_app_managed_gateway_retry_allowed(app) ||
                repeated_gateway_input_generation != app->input_generation ||
                strcmp(repeated_gateway_request, projection.create_request.sha256))) {
            if (snag_app_provider_activity(app, false) < 0) goto fail;
            retry->stop_retries = true;
            result = snag_app_fail_response(app, retry, turn_id, response_id, cycle, "provider",
                "Pending gateway request changed before dispatch", NULL, 0u,
                "provider_failure", NULL, error, sizeof(error)) < 0 ? 3 : 4;
            goto out;
        }
        repeated_gateway_request[0] = '\0';
        if (protected_cycle) activate_peer_direct_tail(app, &credential);
        if (app->managed_team_fallback && daybreak_call &&
            (!protected_cycle || !managed_subscription_sources_current(app, NULL))) {
            if (snag_app_provider_activity(app, false) < 0) goto fail;
            result = snag_app_fail_response(app, retry, turn_id, response_id, cycle, "provider",
                "Protected fallback request changed before dispatch", NULL, 0u,
                "provider_failure", NULL, error, sizeof(error)) < 0 ? 3 : 4;
            goto out;
        }
        if (app->managed_direct) {
            char revision[SNAG_AUTH_REVISION_MAX + 1u];
            if (!protected_cycle ||
                !managed_direct_credential_current(app, &credential, revision) ||
                strcmp(revision, primary_revision)) {
                if (snag_app_provider_activity(app, false) < 0) goto fail;
                result = snag_app_fail_response(app, retry, turn_id, response_id, cycle, "provider",
                    "Protected subscription selection changed before dispatch", NULL, 0u,
                    "provider_failure", NULL, error, sizeof(error)) < 0 ? 3 : 4;
                goto out;
            }
        }
#endif
        provider_rc = snag_app_provider_run(app, prompt, steering, cycle,
            projection.create_request.value, &credential, &graph, &provider_failure,
            capture_protection || protected_cycle ? &protection : NULL,
            repeat_gateway_rejection, error, sizeof(error),
            &provider_retry_count);
#if SNAJPAGENT_VM
        if (protected_cycle && app->protected_turn.enabled) {
            if (!protected_capture(app, &protection))
                protected_turn_hold(app);
            else
                ++app->protected_turn.checked_dispatches;
        }
#endif
#if SNAJPAGENT_VM
        if (app->managed_subscription_primary && capture_protection)
            (void)managed_subscription_capture(app, NULL, &protection);
#endif
        app->provider_request_ready = false;
        if (snag_app_provider_activity(app, false) < 0) goto fail;
        if (provider_rc != 0 && snag_app_hold_lost_goal_lease(app)) provider_rc = 2;
        if (provider_rc == 0) {
            int control_rc = snag_app_active_input_pump(app, 0u);
            if (control_rc != 0) provider_rc = control_rc;
        }
        char admitted_tier[SNAG_SERVICE_TIER_MAX + 1u] = {0};
        if (request_tier) (void)snag_strcpy(admitted_tier, sizeof(admitted_tier), request_tier);
        json_decref(projection.create_request.value);
        projection.create_request.value = NULL;
        json_decref(steering);
        steering = NULL;
        bool steered = provider_rc == 1 && app->steering_requested;
        bool controlled =
            provider_rc == 1 && (app->control_requested || app->model_switch_requested);
        bool interrupted = provider_rc == 2 && app->interrupt_requested;
        (void)snag_app_close_stream_item(
            app, steered || interrupted ||
                     provider_failure.output_correction != SNAG_OUTPUT_CORRECTION_NONE);
        if ((steered || controlled || interrupted) && !app->stream_failed) {
            json_t *partial = snag_app_partial_public_json(app);
            if (!partial || commit_event(app, "response_interrupted",
                                snag_app_response_interrupted_data(turn_id, response_id, cycle,
                                    steered ? "steering" : "user",
                                    steered      ? "steered"
                                    : controlled ? "control"
                                                 : "cancelled",
                                    partial),
                                error, sizeof(error)) < 0) {
                report_message = error[0]  ? error
                                 : steered ? "active-turn response could not be persisted"
                                           : "interruption could not be persisted";
                goto fail;
            }
            if (daybreak_call && snag_ui_fallback_daybreak(
                    &app->ui, &app->session, turn_id, response_id, "interrupted", program) < 0)
                goto fail;
            if (steered || controlled) continue;
            goto user_interrupted;
        }
        if (daybreak_call && provider_rc == 3) provider_rc = -1;
        if (!daybreak_call && provider_failure.output_correction != SNAG_OUTPUT_CORRECTION_NONE &&
            !app->stream_failed) {
            static const char repeated[] =
                "assistant output remained invalid after one model-facing correction";
            const char *correction =
                provider_failure.output_correction == SNAG_OUTPUT_CORRECTION_EMPTY
                    ? SNAG_EMPTY_OUTPUT_CORRECTION : SNAG_OVERSIZED_OUTPUT_CORRECTION;
            char correction_id[SNAG_ID_HEX_LEN + 1u];

            if (app->session.output_correction_used) {
                app->stream_failed = true;
                app->stream_errno = EPROTO;
                (void)snprintf(app->stream_error, sizeof(app->stream_error), "%s", repeated);
            } else {
                json_t *partial;

                if (snag_random_id(correction_id) < 0)
                    partial = NULL;
                else
                    partial = snag_app_partial_public_json(app);
                json_t *data = partial ? json_pack("{s:s,s:I,s:O,s:s,s:s,s:s}", "correction_id",
                                             correction_id, "cycle", (json_int_t)cycle,
                                             "partial_public", partial, "response_id", response_id,
                                             "text", correction, "turn_id", turn_id)
                                       : NULL;
                int correction_rc = partial ? commit_event(app, "response_output_correction", data,
                                                  error, sizeof(error))
                                            : -1;
                json_decref(partial);
                if (correction_rc < 0) {
                    report_message =
                        error[0] ? error : "assistant output correction could not be persisted";
                    goto fail;
                }
                continue;
            }
        }
        if (provider_rc < 0 || app->stream_failed) {
            bool can_refit = !pure_history_recovery &&
                strcmp(rejected_request_hash, projection.create_request.sha256);
            struct snag_model_selection managed_fallback = {0};
#if SNAJPAGENT_VM
            bool eligible_request = app->managed_team_fallback
                ? app->protected_turn.enabled && !app->managed_subscription_protection_failed &&
                    !app->session.cancel_requested && !retry->new_input &&
                    !snag_ui_interrupt_pending(&app->ui) && !app->shutdown_prepared &&
                    !atomic_load(&pending_shutdown_signal)
                : direct && cycle == 1u;
            if (app->managed_subscription_primary && eligible_request &&
                !retry->repeated_gateway_call && !retry->attempts && !provider_retry_count &&
                !app->partial_count &&
                !graph.count && !app->stream_item_seen &&
                provider_failure.output_correction == SNAG_OUTPUT_CORRECTION_NONE &&
                app->turn_provider == &app->config->providers[0] &&
                app->turn_provider->auth == SNAG_AUTH_API_KEY &&
                managed_fixed_fallback(app->config, &managed_fallback)) {
                struct snag_model_capacity capacity;
                char detail[256] = {0};
                managed_fallback.context =
                    (struct snag_context_choice){SNAG_CONTEXT_MODE_DEFAULT, 0u};
                if (snag_app_context_preview(app, managed_fallback.provider,
                        managed_fallback.model, &managed_fallback.context, &capacity,
                        detail, sizeof(detail)) < 0 ||
                    (app->managed_team_fallback &&
                        !managed_subscription_sources_current(app, NULL)))
                    managed_fallback.provider = NULL;
            }
#endif
            enum snag_call_action action = snag_app_recover_call(app, retry, turn_id,
                response_id, cycle, provider_retry_count, &provider_failure, &graph,
                can_refit, daybreak_call, &managed_fallback, &fallback_daybreak,
                &fallback_protected, &result, error, sizeof(error));
            if (daybreak_call && action != SNAG_CALL_REFIT &&
                snag_ui_fallback_daybreak(&app->ui, &app->session, turn_id, response_id,
                    "failed", program) < 0)
                goto fail;
            switch (action) {
            case SNAG_CALL_ERROR:
                goto fail;
            case SNAG_CALL_FINISHED:
                goto out;
            case SNAG_CALL_INTERRUPT:
                goto user_interrupted;
            case SNAG_CALL_FALLBACK:
                fallback = FALLBACK_PREPARE;
                continue;
            case SNAG_CALL_REPEAT:
#if SNAJPAGENT_VM
                if (retry->repeated_gateway_call && !fallback_call) {
                    memcpy(repeated_gateway_request, projection.create_request.sha256,
                        sizeof(repeated_gateway_request));
                    repeated_gateway_input_generation = app->input_generation;
                }
#endif
                if (fallback_call) {
                    fallback = FALLBACK_READY;
                    fallback_history_only = sent_with_fallback_history_only;
                }
                continue;
            case SNAG_CALL_REFIT: {
                const struct snag_input_observation *previous = &app->session.capacity_rejection;
                bool rejected_before = snag_input_observation_matches(previous,
                    app->turn_provider->name, app->turn_model, app->turn_effort,
                    provider_source_hash, previous->compact_id);
                uint64_t prior_limit = app->turn_capacity.hard_input_known
                                           ? app->turn_capacity.hard_input_tokens : 0u;
                if (commit_event(app, "response_capacity_rejected",
                        snag_app_response_capacity_rejected_data(turn_id, response_id, cycle,
                            projection.create_request.sha256, &provider_failure,
                            &app->turn_capacity, provider_source_hash),
                        error, sizeof(error)) < 0) {
                    report_message = error[0] ? error : "capacity rejection could not be persisted";
                    goto fail;
                }
                memcpy(rejected_request_hash, projection.create_request.sha256,
                    sizeof(rejected_request_hash));
                if (capacity_ceiling_matches(app, app->turn_provider, app->turn_model))
                    snag_app_record_model_accounting(
                        app, SNAG_COUNT_UNKNOWN, app->session.capacity_ceiling_input_tokens);
                apply_capacity_ceiling(app, app->turn_provider, app->turn_model,
                    &app->turn_capacity);
                if (fallback_call) {
                    fallback = FALLBACK_READY;
                    fallback_history_only = true;
                } else if (rejected_before && (!app->turn_capacity.hard_input_known ||
                        app->turn_capacity.hard_input_tokens == prior_limit)) {
                    /* Advancing a checkpoint can shave off a little history
                     * while leaving the request far outside the provider limit. */
                    app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
                    app->history_recovery_rebase = true;
                }
                continue;
            }
            }
        }
        if (!app->execute) {
            int input_rc = snag_app_active_input_pump(app, 0u);
            if (input_rc < 0) {
                report_message = "active input could not be processed";
                goto fail;
            }
            /* Input can arrive after the provider has returned but before its
             * complete graph is journaled. A durable Ctrl-C still wins this
             * turn boundary; do not silently turn its cancellation request
             * into a successful final answer. */
            if (input_rc == 2 || app->interrupt_requested) {
                json_t *partial = snag_app_partial_public_json(app);
                if (!partial || commit_event(app, "response_interrupted",
                                    snag_app_response_interrupted_data(
                                        turn_id, response_id, cycle, "user", "cancelled", partial),
                                    error, sizeof(error)) < 0) {
                    report_message = error[0] ? error : "late interruption could not be persisted";
                    goto fail;
                }
                if (daybreak_call && snag_ui_fallback_daybreak(
                        &app->ui, &app->session, turn_id, response_id, "interrupted", program) < 0)
                    goto fail;
                goto user_interrupted;
            }
            if (input_rc == 1 && app->control_requested) {
                json_t *partial = snag_app_partial_public_json(app);
                if (!partial || commit_event(app, "response_interrupted",
                                    snag_app_response_interrupted_data(
                                        turn_id, response_id, cycle, "user", "control", partial),
                                    error, sizeof(error)) < 0) {
                    report_message = error[0] ? error : "late control could not be persisted";
                    goto fail;
                }
                if (daybreak_call && snag_ui_fallback_daybreak(
                        &app->ui, &app->session, turn_id, response_id, "interrupted", program) < 0)
                    goto fail;
                continue;
            }
        }
        if (snag_response_graph_classify(&graph, &decision, error, sizeof(error)) < 0) {
            char failure[256];
            json_t *partial;
            if (daybreak_call) retry->stop_retries = true;
            (void)snprintf(failure, sizeof(failure), "%s",
                error[0] ? error : "invalid provider response graph");
            partial = snag_app_partial_public_json(app);
            if (!partial) {
                report_message = "invalid response prefix could not be retained";
                goto fail;
            }
            if (snag_app_fail_response(app, retry, turn_id, response_id, cycle, "protocol",
                failure, partial, provider_retry_count, "protocol_failure", NULL, error,
                    sizeof(error)) < 0) {
                goto fail;
            }
            if (daybreak_call && snag_ui_fallback_daybreak(
                    &app->ui, &app->session, turn_id, response_id, "failed", program) < 0)
                goto fail;
            (void)app_error(app, failure);
            result = 4;
            goto out;
        }
        json_t *completed = json_pack("{s:I,s:o,s:s,s:s,s:s,s:s,s:o,s:O,s:s}", "cycle",
            (json_int_t)cycle, "items", snag_response_graph_json(&graph), "provider_response_id",
            graph.provider_response_id, "response_id", response_id, "status", "completed",
            "turn_id", turn_id, "usage", snag_response_usage_json(&graph.usage),
            "continuation", graph.continuation ? graph.continuation : json_null(),
            "continuation_scope", projection.continuation_scope);
        json_t *rows = NULL, *input = NULL;
        bool later_projection = false;
#if SNAJPAGENT_VM
        bool structured_direct = app->managed_subscription_primary && direct &&
            direct_structured_final(&graph, &decision);
        direct = direct && !app->direct_history.ineligible && !provider_retry_count &&
            !provider_failure.output_correction &&
            (!json_array_size(graph.continuation) || structured_direct);
        const struct snag_secret_set *projection_protection =
            app->managed_subscription_primary ? &app->managed_subscription_secrets : &protection;
        bool protected_outcome = decision.outcome == SNAG_GRAPH_FINAL ||
            (!app->managed_subscription_primary && decision.outcome == SNAG_GRAPH_REFUSAL);
        bool mixed_proof = false;
        if (capture_protection &&
            (app->managed_subscription_primary ? direct : (!later || direct)) &&
            !graph.observed_auxiliary_output && protected_outcome) {
            uint64_t started = snag_monotonic_ms();
            uint64_t remaining = MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
            if (app->managed_subscription_primary)
                remaining = app->managed_subscription_local_ms <
                        MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS
                    ? MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS -
                        app->managed_subscription_local_ms
                    : 0u;
            uint64_t deadline = started > UINT64_MAX - remaining
                ? UINT64_MAX : started + remaining;
            rows = protected_response_rows(completed, projection_protection, deadline);
            if (json_array_size(rows) == 1u)
                input = protected_direct_input(
                    app, turn_id, projection_protection, deadline, later);
            later_projection = later && input;
            mixed_proof = app->managed_subscription_primary && input &&
                json_array_size(rows) == 1u &&
                managed_subscription_charge(app, started);
            if ((later && !later_projection) ||
                (app->managed_subscription_primary && !mixed_proof)) {
                json_decref(rows);
                rows = NULL;
                json_decref(input);
                input = NULL;
            }
        }
        if (app->managed_subscription_primary && !snag_app_typed_subscription(app) && !mixed_proof)
            managed_subscription_protection_lost(app);
#endif
        struct snag_app_admission terminal = {0};
        int completed_rc = commit_event_with_request(app, "response_completed", completed, NULL,
            0u, &terminal, error, sizeof(error));
        int projection_rc = 1;
#if SNAJPAGENT_VM
        bool rich_projection = app->protected_turn.rich || app->protected_turn.annotated ||
            (app->protected_turn.enabled && !input);
#else
        bool rich_projection = false;
#endif
        if (!completed_rc && json_array_size(rows) && !rich_projection)
            projection_rc = snag_session_append_public_projection(&app->session, terminal.sequence,
                app->ui.view_instance, response_id, rows, turn_id, input, later_projection);
#if SNAJPAGENT_VM
        bool arm_direct = direct && input && projection_rc == 0;
        app->protected_turn.clean_projection = arm_direct;
        if (app->managed_subscription_primary && mixed_proof && projection_rc == 0)
            app->managed_subscription_local_ms = 0u;
#endif
        if (projection_rc < 0) {
#if SNAJPAGENT_VM
            revoke_direct_tail(app);
            managed_subscription_protection_lost(app);
#endif
            /* The provider response is already durable. Stop at this journal
             * boundary and leave any disputed projection to native recovery. */
            completed_rc = snag_errorf(error, sizeof(error),
                "response projection durability is uncertain");
        }
        json_decref(rows);
        json_decref(input);
        snag_secret_set_free(&protection);
        if (completed_rc < 0) goto fail;
        bool tier_changed = !app->last_response_tier.seen ||
            strcmp(app->last_response_tier.requested, admitted_tier) ||
            strcmp(app->last_response_tier.reported, graph.service_tier);
        app->last_response_tier.seen = true;
        memcpy(app->last_response_tier.requested, admitted_tier, sizeof(admitted_tier));
        memcpy(app->last_response_tier.reported, graph.service_tier, sizeof(graph.service_tier));
        if (tier_changed && snag_string_in(admitted_tier, "priority ultrafast") &&
            graph.service_tier[0] && strcmp(admitted_tier, graph.service_tier) &&
            !(strcmp(admitted_tier, "priority") == 0 && strcmp(graph.service_tier, "fast") == 0))
            (void)app_textf(app, SNAG_UI_WARNING, "Provider reported tier %s; requested %s",
                graph.service_tier, admitted_tier);
        const char *limit = snag_goal_turn_limit(&app->session);
        bool limited = limit != NULL;
        if (limited) retry->stop_retries = true;
        if (limited && decision.outcome == SNAG_GRAPH_CALLS) {
            if (terminalize_pending(app, turn_id, "goal_budget", error, sizeof(error)) < 0 ||
                (app->session.process_count && snag_app_close_active_processes(app, turn_id,
                    "provider_failure", false, error, sizeof(error)) < 0)) goto fail;
            if (app->goal_budget_wrapup || !strcmp(limit, "usage_limited") ||
                snag_auth_uses_codex(app->turn_provider->auth)) {
                const char *message = app->goal_budget_wrapup ?
                    "The summary requested a tool. Tools are unavailable during goal wrap-up." :
                    "The goal limit prevents another request.";
                result = snag_app_finish_turn_failure(app, retry, turn_id, "provider_failure",
                    "provider", message, error, sizeof(error));
                goto out;
            }
            app->goal_budget_wrapup = true;
            continue;
        }
        if (daybreak_call && snag_ui_fallback_daybreak(
                &app->ui, &app->session, turn_id, response_id,
                decision.outcome == SNAG_GRAPH_CALLS || decision.outcome == SNAG_GRAPH_FINAL
                    ? "accepted" : "failed",
                program) < 0)
            goto fail;
        /* Bound repeated proactive and hard-budget compactions within one request,
         * not for the whole (possibly very long) active turn. A completed
         * provider response is genuine progress; its new tool/assistant group
         * may need another checkpoint later instead of a summary-less rebase. */
        {
            struct snag_usage_totals *totals = &app->program_usage;
            const struct snag_response_usage *u = &graph.usage;
            uint64_t now = snag_monotonic_ms();
            if (u->cached_known || u->input_known || u->output_known || u->reasoning_known ||
                u->total_known) {
                if (totals->responses != UINT64_MAX) ++totals->responses;
                if (u->input_known && totals->input_tokens <= UINT64_MAX - u->input_tokens)
                    totals->input_tokens += u->input_tokens;
                if (u->cached_known &&
                    (!u->input_known || u->cached_input_tokens <= u->input_tokens)) {
                    totals->cached_seen = true;
                    if (totals->cached_input_tokens <= UINT64_MAX - u->cached_input_tokens)
                        totals->cached_input_tokens += u->cached_input_tokens;
                    if (u->input_known &&
                        totals->uncached_input_tokens <=
                            UINT64_MAX - (u->input_tokens - u->cached_input_tokens))
                        totals->uncached_input_tokens += u->input_tokens - u->cached_input_tokens;
                } else if (u->input_known &&
                           totals->uncached_input_tokens <= UINT64_MAX - u->input_tokens) {
                    totals->uncached_input_tokens += u->input_tokens;
                }
                if (u->output_known && totals->output_tokens <= UINT64_MAX - u->output_tokens)
                    totals->output_tokens += u->output_tokens;
                if (u->reasoning_known &&
                    totals->reasoning_tokens <= UINT64_MAX - u->reasoning_tokens)
                    totals->reasoning_tokens += u->reasoning_tokens;
                if (u->total_known && totals->total_tokens <= UINT64_MAX - u->total_tokens)
                    totals->total_tokens += u->total_tokens;
                if (u->output_known) {
                    app->last_response_output_tokens = u->output_tokens;
                    if (app->turn_output_tokens <= UINT64_MAX - u->output_tokens)
                        app->turn_output_tokens += u->output_tokens;
                }
            }
            app->last_response_ms = (app->response_started_ms && now > app->response_started_ms)
                                        ? now - app->response_started_ms
                                        : 0u;
        }
        error[0] = '\0';
        if (snag_app_irc_flush_urgent(app, error, sizeof(error)) < 0) {
            report_message = error[0] ? error : "urgent IRC input could not be admitted";
            goto fail;
        }
        {
            char input_tokens[32];
            char output_tokens[32];
            char reasoning_tokens[32];
            char total_tokens[32];
            usage_number(input_tokens, graph.usage.input_known, graph.usage.input_tokens);
            usage_number(output_tokens, graph.usage.output_known, graph.usage.output_tokens);
            usage_number(
                reasoning_tokens, graph.usage.reasoning_known, graph.usage.reasoning_tokens);
            usage_number(total_tokens, graph.usage.total_known, graph.usage.total_tokens);
            if (app_textf(app, SNAG_UI_RUNTIME,
                    "response › %s completed · provider=%s · outcome=%s · items=%zu · "
                    "duration=%llums · tokens=%s/%s/%s/%s",
                    response_id, graph.provider_response_id, graph_outcome_name(decision.outcome),
                    graph.count, (unsigned long long)(snag_time_ms() - response_begin_ms),
                    input_tokens, output_tokens, reasoning_tokens, total_tokens) < 0) {
                report_message = "response runtime facts could not be rendered";
                goto output_fail;
            }
        }
        if (decision.outcome == SNAG_GRAPH_CONFLICT) {
            const char *message = decision.message
                                      ? decision.message
                                      : "provider response contained conflicting actions";
            if (daybreak_call) retry->stop_retries = true;
            if (terminalize_pending(app, turn_id, "protocol_conflict", error, sizeof(error)) < 0 ||
                snag_app_fail_turn(app, retry, turn_id, "protocol_failure", "protocol",
                    message, error, sizeof(error)) < 0) {
                goto fail;
            }
            (void)app_error(app, message);
            result = 4;
            goto out;
        }
        if (decision.outcome == SNAG_GRAPH_REFUSAL && app->session.active_goal_id[0]) {
            app->turn_policy_stopped = SNAG_POLICY_STOP_REFUSAL;
            if (snag_app_fail_turn(app, retry, turn_id, "provider_failure", "provider",
                    "The response refused this goal turn.", error, sizeof(error)) < 0)
                goto fail;
            result = 4;
            goto out;
        }
        /* Once a complete response is durable, ordinary late steering keeps
         * this turn alive and becomes the next cycle's exact context. Model-
         * requested deferral is different: it intentionally crosses the turn
         * boundary and waits for the next turn. Calls are admitted below before
         * either path can advance. */
        if (!limited && app->session.pending_steering_count && !app->session.steering_deferred &&
            decision.outcome != SNAG_GRAPH_CALLS && decision.outcome != SNAG_GRAPH_REFUSAL) {
            app->steering_requested = false;
            continue;
        }
        /* Steering admitted while the provider was generating does not erase
         * calls from the accepted response. execute_calls() admits the valid
         * wave and hands running commands back before the next cycle sees it. */
        if (decision.outcome == SNAG_GRAPH_REFUSAL)
            app->turn_policy_stopped = SNAG_POLICY_STOP_REFUSAL;
        if (app->session.process_count && decision.outcome != SNAG_GRAPH_CALLS) {
            if (!app->execute && decision.outcome == SNAG_GRAPH_FINAL) {
                int wait_rc = wait_for_command_or_input(app);
                if (wait_rc < 0) goto fail;
                if (wait_rc == 2) goto user_interrupted;
                if (wait_rc == 0) continue;
            }
            const char *message = SNAG_UNSETTLED_COMMANDS_MESSAGE;
            if (snag_app_fail_turn(app, retry, turn_id, "protocol_failure", "protocol",
                message, error, sizeof(error)) < 0)
                (void)app_error(app, error);
            else
                (void)app_error(app, message);
            result = 4;
            goto out;
        }
        if (decision.outcome == SNAG_GRAPH_CALLS || decision.outcome == SNAG_GRAPH_FINAL) {
            snag_app_retry_progress(app, retry);
        }
        if (!limited && app->networked && !app->session.active_read_only &&
            !app->session.steering_deferred && snag_app_irc_replies_pending(app) &&
            !app->session.irc_reply_reminded &&
            (decision.outcome == SNAG_GRAPH_NONPRODUCTIVE ||
                decision.outcome == SNAG_GRAPH_FINAL)) {
            char steering_id[SNAG_ID_HEX_LEN + 1u];

            if (snag_random_id(steering_id) < 0 ||
                commit_event(app, "irc_reply_reminder",
                    snag_app_steering_added_data(
                        turn_id, steering_id, SNAG_IRC_REPLY_REMINDER_TEXT),
                    error, sizeof(error)) < 0) {
                report_message = error[0] ? error : "IRC reply reminder could not be persisted";
                goto fail;
            }
            continue;
        }
        if (app->request_networked && decision.outcome == SNAG_GRAPH_NONPRODUCTIVE) {
            if (commit_event(app, "turn_completed_silent",
                    json_pack("{s:s,s:s,s:s}", "reason",
                        snag_app_irc_replies_pending(app) ? "reply_reminder_exhausted"
                                                          : "room_update_quiet",
                        "response_id", response_id, "turn_id", turn_id),
                    error, sizeof(error)) < 0) {
                report_message = error[0] ? error : "quiet IRC turn could not be completed";
                goto fail;
            }
            result = 0;
            goto out;
        }
        if (decision.outcome == SNAG_GRAPH_FINAL || decision.outcome == SNAG_GRAPH_REFUSAL) {
            struct snag_response_item view = snag_response_graph_item(&graph, decision.final_index);
            const struct snag_response_item *final = &view;
#if SNAJPAGENT_VM
            unsigned char covered_pairs[32];
            if (arm_direct) {
                memcpy(covered_pairs, app->direct_history.covered_pairs, sizeof(covered_pairs));
                direct_protection_pair(covered_pairs, app->session.active_prompt, final->text);
            }
#endif
            if (commit_event(app, "turn_completed",
                    snag_app_turn_completed_data(turn_id, response_id, final->local_item_id), error,
                    sizeof(error)) < 0) {
                goto fail;
            }
#if SNAJPAGENT_VM
            app->direct_history.armed = arm_direct && !app->direct_history.ineligible;
            if (app->direct_history.armed) {
                memcpy(app->direct_history.covered_pairs, covered_pairs, sizeof(covered_pairs));
                app->direct_history.covered_turns = app->session.turn_count;
                if (app->managed_subscription_primary &&
                    app->turn_provider == &app->config->providers[0])
                    app->managed_subscription_gateway_covered = true;
            }
#endif
            if (app_textf(app, SNAG_UI_RUNTIME, "turn › %s completed · response=%s · item=%s",
                    turn_id, response_id, final->local_item_id) < 0) {
                report_message = "turn runtime facts could not be rendered";
                goto output_fail;
            }
            if (app->ui.opened && !app->execute &&
                snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE &&
                !app->session.pending_queue_count && !app->session.pending_steering_count) {
                const char *id;
                const json_t *goal;
                json_object_foreach(app->session.goals, id, goal) {
                    enum snag_goal_status status = (enum snag_goal_status)json_integer_value(
                        json_object_get(goal, "status"));
                    if (status != SNAG_GOAL_PAUSED && status != SNAG_GOAL_BLOCKED) continue;
                    if (app_textf(app, SNAG_UI_WARNING, "idle: goal %s%s%s · %s",
                            status == SNAG_GOAL_PAUSED ? "paused" : "blocked, waiting for ",
                            status == SNAG_GOAL_BLOCKED ? snag_json_string(goal, "wait_for") : "",
                            app->session.timer_id[0] ? "; timer scheduled" : "", id) < 0) {
                        report_message = "idle-state notice could not be rendered";
                        goto output_fail;
                    }
                }
            }
            if (app->execute &&
                snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_RAW,
                                           .data.value = (unsigned int)(STDOUT_FILENO),
                                           .text = final->text,
                                           .len = strlen(final->text)}) < 0) {
                report_message = "final answer could not be written to stdout";
                goto output_fail;
            }
            if (!scoped_goal && !limited && !fallback_call && !skip_proactive_compaction &&
                snag_app_compact_after_turn(app, error, sizeof(error)) < 0)
                (void)app_warning(app, error);
            result = 0;
            goto out;
        }
        if (decision.outcome == SNAG_GRAPH_CALLS) {
            int tool_rc;
            tool_rc = execute_calls(app, turn_id, &graph, &credential, error, sizeof(error));
            app->tool_waiting = app->yield_requested = false;
            if (tool_rc < 0) {
                (void)app_error(app, error);
                /* Interactive recovery retains live jobs and uncertain effects.
                 * Execute mode still tears down its one-shot process owner. */
                if (app->execute) snag_tools_shutdown();
                result = 3;
                goto out;
            }
            if (tool_rc > 0) {
                if (tool_rc == 2) {
                    (void)app_warning(app, "turn interrupted");
                    result = app->execute ? 6 : 1;
                } else {
                    (void)app_error(app, error);
                    result = 4;
                }
                goto out;
            }
            continue;
        }
        {
            const char *message =
                decision.message ? decision.message : "provider response was not actionable";
            result = snag_app_finish_turn_failure(
                app, retry, turn_id, "protocol_failure", "protocol", message, error, sizeof(error));
            goto out;
        }
    fit_hard_context:
        fit_reason = "hard_budget";
    fit_rejected_context: {
        /* Every checkpoint advances durable coverage. Rebuild the tail before
         * sending the response, or rebase when no complete group fits. */
        bool compacted = false;
        provider_rc = snag_app_compact_for_capacity(app, fit_reason, &credential,
            &compacted, error, sizeof(error));
        if (provider_rc == 1 && (app->steering_requested || app->control_requested ||
                app->model_switch_requested)) {
            goto steered_before_response;
        }
        if (provider_rc == 2 && app->interrupt_requested) goto user_interrupted;
        if (snag_provider_preflight_handled(provider_rc)) goto preflight_failure;
        if (compaction_unavailable(provider_rc)) {
            skip_proactive_compaction = true;
            if (app_warning(app,
                    "native compaction unavailable; recovering from durable history") < 0) {
                goto output_fail;
            }
        }
        if (provider_rc != 0 && !compaction_use_history(provider_rc)) {
            if (app->compaction_bounded) retry->stop_retries = true;
            result = snag_app_finish_turn_failure(app, retry, turn_id, NULL, "context",
                error[0] ? error : "capacity recovery compaction failed", error, sizeof(error));
            goto out;
        }
        if (compacted) {
            compacted_before_response = true;
        } else {
            app->history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
            app->history_recovery_rebase = true;
        }
        goto rebuild_request;
    }
    preflight_failure:
        switch (snag_app_recover_preflight(app, retry, turn_id, provider_rc, error,
                    sizeof(error))) {
        case SNAG_CALL_REPEAT:
            goto rebuild_request;
        case SNAG_CALL_INTERRUPT:
            goto user_interrupted;
        case SNAG_CALL_ERROR:
            goto fail;
        default:
            result = 4;
            goto out;
        }
    steered_before_response:
#if SNAJPAGENT_VM
        if (fallback_protected) {
            managed_subscription_protection_lost(app);
            fallback_protected = false;
        }
#endif
        app->steering_requested = false;
    rebuild_request:
        --cycle;
    }
    {
        static const char message[] = "response-cycle counter exhausted";
        result = snag_app_finish_turn_failure(
            app, retry, turn_id, "internal_failure", "resource", message, error, sizeof(error));
    }
    goto out;
user_interrupted:
    result = finish_user_interrupt(app, turn_id, error, sizeof(error));
    goto out;
output_fail:
    result = 6;
    goto report;
fail:
    result = 3;
report:
    (void)app_error(app, report_message);
out:
#if SNAJPAGENT_VM
    if (fallback_protected) managed_subscription_protection_lost(app);
#endif
    snag_app_response_cycle_release(app, &graph, &steering, &projection, &request_body);
    snag_secret_set_free(&protection);
    snag_credential_clear(&credential);
    snag_instructions_free(&app->turn_instructions);
    app->goal_budget_wrapup = false;
    return result;
}

json_t *
snag_app_input_received_data(
    struct app_state *app, const char *text, bool read_only, bool timer_turn)
{
    const struct snag_provider_config *provider = next_provider(app);
    const char *effort = snag_app_resolve_effort(app->session.default_effort);
    if (!provider || !effort || !snag_text_valid(text, 1u, SNAG_MAX_DIRECT_PROMPT)) return NULL;
    json_t *data = json_pack("{s:s,s:o,s:s,s:s,s:b,s:I,s:s}", "effort", effort, "instructions",
        snag_instructions_metadata_json(&app->cli->doc_instructions), "model",
        app->session.default_model, "provider", provider->name, "read_only", read_only,
        "received_at_ms",
        (json_int_t)(!timer_turn && app->ui.input_received_ms
            ? app->ui.input_received_ms : snag_time_ms()),
        "text", text);
    if (timer_turn && data && json_object_set_new(data, "origin", json_string("timer")) < 0) {
        json_decref(data);
        return NULL;
    }
    return data;
}

static int
echo_tracked_input(struct app_state *app, const char *prompt, bool timer_turn)
{
    const char *label = timer_turn ? "timer › " : app->ui.label;
#if SNAJPAGENT_VM
    if (app->protected_turn.annotated) {
        if (!app->protected_turn.enabled) return 0;
        struct snag_buf echo = {.max = SNAG_VM_PREVIEW_BYTES + 1u};
        const struct snag_wire_secrets *literals = &app->protected_turn.secrets.wire;
        uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
        bool caption = json_object_get(app->protected_turn.input, "private_input_sha256") != NULL;
        int projected = caption ? snag_vm_private_caption(&echo, prompt, strlen(prompt),
                app->protected_turn.caption_bytes, literals, deadline) :
            snag_vm_terminal_preview(&echo, prompt, strlen(prompt), literals, deadline);
        int rc = 0;
        if (projected == 0 && echo.len && snag_buf_terminate(&echo) == 0)
            rc = snag_ui_submitted(&app->ui, label, (const char *)echo.data, !timer_turn);
        snag_buf_free(&echo);
        return rc;
    }
#endif
    return snag_ui_submitted(&app->ui, label, prompt, !timer_turn);
}

static int
run_tracked_turn(struct app_state *app, const char *prompt, const struct snag_queued_turn *queued,
    bool goal_turn, bool read_only, const json_t *content, bool timer_turn)
{
    if (app->managed_startup_held) return 0;
    if (!snag_app_model_enabled(app)) return discard_model_input(app) < 0 ? 3 : 0;
    if (app->session.active_turn) {
        read_only = app->session.active_read_only;
        goal_turn = app->session.active_goal;
        if (strcmp(prompt, app->session.active_prompt)) {
            char id[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
            if (snag_random_id(id) < 0 ||
                commit_input(app, "steering_added",
                    snag_app_steering_added_data(app->session.active_turn_id, id, prompt), content,
                    error, sizeof(error)) < 0) {
                (void)app_error(app, error);
                return 3;
            }
        }
        prompt = app->session.active_prompt;
        content = NULL;
    }
    uint64_t goal_generation = 0u;
    bool scoped_goal = goal_turn && snag_app_scoped_goal_armed(app);
    if (goal_turn && app->managed_config_sha256 && !scoped_goal) {
        goal_generation = managed_goal_admission_generation(app);
        if (!managed_goal_lease_current(app, goal_generation)) return 0;
    }
    if (!app->session.active_turn && !queued && !goal_turn) {
        char error[256] = {0};
        if (!snag_text_valid(prompt, 1u, SNAG_MAX_DIRECT_PROMPT)) {
            (void)app_error(app, "prompt must be nonempty valid UTF-8 within 1 MiB");
            return 2;
        }
        if (!app->session.pending_input) {
            if (commit_input(app, "input_received",
                    snag_app_input_received_data(app, prompt, read_only, timer_turn), content,
                    error, sizeof(error)) < 0) {
                (void)app_error(app, error);
                return 3;
            }
            /* New operator input clears the consecutive compaction-failure
             * bound, so a retry can attempt the summary request again. */
            app->compaction_failures = 0u;
            app->compaction_bounded = false;
        } else if (strcmp(prompt, snag_json_string(app->session.pending_input, "text"))) {
            struct snag_buf queued_text = {.max = SNAG_MAX_DIRECT_PROMPT + 8u};
            int rc = snag_buf_printf(&queued_text, "%s%s",
                read_only          ? "/ro "
                : prompt[0] == '/' ? "/"
                                   : "",
                prompt);
            if (!rc) rc = snag_buf_terminate(&queued_text);
            if (!rc)
                rc = queue_future_turn(app, (char *)queued_text.data, true, 0u, error,
                    sizeof(error));
            snag_buf_free(&queued_text);
            if (rc) {
                (void)app_error(app, error);
                return rc < 0 ? 3 : 2;
            }
        }
        prompt = snag_json_string(app->session.pending_input, "text");
        content = json_object_get(app->session.pending_input, "content");
        timer_turn = snag_json_string(app->session.pending_input, "origin") != NULL;
        read_only = json_is_true(json_object_get(app->session.pending_input, "read_only"));
        app->input_received_ms = (uint64_t)json_integer_value(
            json_object_get(app->session.pending_input, "received_at_ms"));
        /* Room traffic admitted as a turn prompt is not a submission: the
         * durable trail and the chat view already show it. */
        if (!app->execute && !snag_irc_prompt(prompt) &&
            echo_tracked_input(app, prompt, timer_turn) < 0)
            return 6;
        if (snag_ui_leaving(&app->ui)) return 0;
    }
    /* A queued entry can be consumed by turn_started: own the input across retries. */
    char *retained = snag_strdup_checked(prompt, SNAG_MAX_DIRECT_PROMPT);
    json_t *retained_content = json_incref((json_t *)content);
    uint64_t turns = app->session.turn_count;
    struct snag_queued_turn queued_copy;
    int rc;
    if (!retained) {
        json_decref(retained_content);
        return 3;
    }
    app->turn_policy_stopped =
        app->session.active_turn ? app->session.policy_stopped : SNAG_POLICY_STOP_NONE;
    if (app->turn_policy_stopped) {
        free(retained);
        json_decref(retained_content);
        (void)app_warning(app, "Provider policy stopped this turn; it cannot be retried.");
        return 4;
    }
    struct turn_retry retry = {
        .attempts = app->session.active_turn ? app->session.turn_retry_attempts : 0u,
        .limit = app->session.active_turn ? app->session.turn_retry_limit
                                          : app->config->max_turn_retries,
        .goal_status = snag_goals_status(&app->session)};
    app->recovery_error[0] = '\0';
    if (retry.goal_status != SNAG_GOAL_ACTIVE) app->recovery_delay_ms = 0u;
    if (queued) {
        queued_copy = *queued;
        queued_copy.text = retained;
        queued_copy.content = retained_content;
        queued = &queued_copy;
    }
    if (!app->input_closed) app->interrupt_requested = SNAG_INTERRUPT_NONE;
#if SNAJPAGENT_VM
    app->update_interrupt_generation = 0u;
#endif
    if (!app->input_received_ms) app->input_received_ms = snag_time_ms();
    app->ui.input_received_ms = 0u;
    /* A later command can grant a new turn, but cannot change this turn's lease. */
    uint64_t previous_goal_generation = app->managed_goal_work_generation;
    bool previous_scoped = app->managed_scoped_goal_work;
    app->managed_goal_work_generation = goal_generation;
    app->managed_scoped_goal_work = scoped_goal;
    for (;;) {
        if (snag_app_hold_lost_goal_lease(app)) {
            rc = 1;
            break;
        }
        if (queued && !app->session.active_turn) {
            const struct snag_queued_turn *current = NULL;
            for (size_t i = 0; i < app->session.pending_queue_count; ++i)
                if (!strcmp(app->session.pending_queue[i].queue_id, queued_copy.queue_id))
                    current = &app->session.pending_queue[i];
            if (!current) {
                rc = SNAG_APP_INPUT_READY;
                break;
            }
            if (strcmp(current->text, retained)) {
                char *updated = snag_strdup_checked(current->text, SNAG_MAX_QUEUED_TEXT);
                if (!updated) {
                    int wait_rc = snag_app_turn_recovery_wait(app, &retry);
                    if (wait_rc) {
                        rc = wait_rc < 0 ? 3 : 1;
                        break;
                    }
                    continue;
                }
                free(retained);
                retained = updated;
            }
            json_decref(retained_content);
            retained_content = json_incref(current->content);
            queued_copy = *current;
            queued_copy.text = retained;
            queued_copy.content = retained_content;
            read_only = queued_copy.read_only;
        }
        retry.pending = false;
        retry.settings_invalid = false;
        rc = run_turn(
            app, &retry, retained, queued, goal_turn, timer_turn, read_only, retained_content);
        if (snag_app_hold_lost_goal_lease(app)) break;
        if (app->session.turn_count != turns) queued = NULL;
        if (retry.attributed_policy_stop && app->session.goal_policy_handoff && !app->execute &&
            !app->input_closed && snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE) {
            rc = 0;
            break;
        }
        if (app->turn_policy_stopped && !retry.attributed_policy_stop) {
            retry.attempts = 0u;
            char error[256] = {0};
            const char *reason = app->turn_policy_stopped == SNAG_POLICY_STOP_REFUSAL
                                     ? "refusal"
                                     : "provider_policy";
            if (snag_app_goal_pause(app, reason, error, sizeof(error)) < 0) {
                (void)app_error(app, error);
                rc = 3;
                break;
            }
        }
        bool goal = snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE &&
            snag_app_retry_allowed(app);
        /* Pending calls were recovered in place, before ordinary turn recovery. */
        if (app->turn_policy_stopped || retry.stop_retries ||
            (retry.settings_invalid && app->execute) ||
            (!retry.settings_invalid && !goal && !retry.pending) || app->input_closed ||
            app->interrupt_requested || rc == 0 ||
            (rc == SNAG_APP_INPUT_READY && !app->session.active_turn))
            break;
        if (!goal && !retry.settings_invalid) ++retry.attempts;
        int wait_rc = snag_app_turn_recovery_wait(app, &retry);
        if (wait_rc < 0) {
            rc = 3;
            break;
        }
        if (wait_rc == 3) {
            char error[256] = {0};
            rc = snag_app_fail_turn(app, &retry, app->session.active_turn_id, "retry_disabled",
                "internal",
                     "Automatic retry disabled; use /retry to continue.", error, sizeof(error)) < 0
                     ? 3
                     : 4;
            if (rc == 3)
                (void)app_error(app, error);
            else if (app->recovery_error[0])
                (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, app->recovery_error);
            break;
        }
        if (wait_rc) {
            if (app->session.active_turn) {
                char error[256] = {0};
                if (interrupt_turn(app, app->session.active_turn_id, "user_interrupt", true, "user",
                        "cancelled", error, sizeof(error)) < 0)
                    (void)app_error(app, error);
            }
            if (wait_rc == 2) (void)app_warning(app, "turn interrupted");
            rc = wait_rc == 2 ? (app->execute ? 6 : 1) : 0;
            break;
        }
        if (app->session.active_turn) {
            /* Reconcile uncertain tool outcomes before a fresh model request.
             * Journal failure keeps this loop closed to new tool admissions. */
            char error[256] = {0};
            int repair = 0;
            for (;;) {
                repair = 0;
                if (app->session.pending_call_count) {
                    app->recovery_wait = true;
                    repair = terminalize_pending(app, app->session.active_turn_id,
                        "recovery_unstarted", error, sizeof(error));
                    app->recovery_wait = false;
                }
                if (!repair && app->session.response_open)
                    repair = commit_event(app, "response_interrupted",
                        snag_app_response_interrupted_data(app->session.active_turn_id,
                            app->session.active_response_id, app->session.active_cycle, "recovery",
                            "process_lost",
                            app->session.response_public ? json_copy(app->session.response_public)
                                                         : NULL),
                        error, sizeof(error));
                if (!repair && (app->session.append_rollback_pending || rc == 3 || rc == 6 ||
                                   app->session.response_complete ||
                                   app->session.response_terminal != SNAG_RESPONSE_TERMINAL_NONE))
                    repair = commit_event(app, "turn_recovery",
                        snag_app_turn_failed_data(app->session.active_turn_id, "resource",
                            "recovering failed turn state"),
                        error, sizeof(error));
                if (!repair) break;
                (void)app_error(app, error);
                if (!goal) break;
                int wait_rc = snag_app_turn_recovery_wait(app, &retry);
                if (wait_rc < 0) {
                    rc = 3;
                    break;
                }
                if (wait_rc) break;
            }
            if (repair && (!goal || rc == 3 || !snag_app_retry_allowed(app))) {
                rc = 3;
                break;
            }
            if (app->interrupt_requested || app->input_closed ||
                (goal && snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE)) {
                rc = 1;
                break;
            }
        }
    }
    app->managed_goal_work_generation = previous_goal_generation;
    app->managed_scoped_goal_work = previous_scoped;
    if (app->interrupt_requested && !app->input_closed &&
#if SNAJPAGENT_VM
        !(app->update_interrupt_generation &&
            (app->interrupt_requested == SNAG_INTERRUPT_CANCEL_PENDING ||
                app->interrupt_requested == SNAG_INTERRUPT_CANCEL_CLOSED)) &&
#endif
        snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE) {
        char error[256] = {0};
        if (snag_app_goal_pause(app, "user", error, sizeof(error)) < 0) (void)app_error(app, error);
    }
    if (app->session.active_turn && !app->session.delete_requested &&
        (app->input_closed || app->interrupt_requested) &&
        (app->session.response_open || app->session.response_complete ||
            app->session.process_count || app->session.pending_call_count || !app->input_closed)) {
        char error[256] = {0};
        if (interrupt_turn(app, app->session.active_turn_id, "user_interrupt", true, "user",
                "cancelled", error, sizeof(error)) < 0)
            (void)app_error(app, error);
    }
    app->recovery_delay_ms = 0u;
    app->goal_work_clock = 0u;
    app->input_received_ms = 0u;
    app->ui.input_received_ms = 0u;
    json_decref(retained_content);
    app->irc_turn_replies.count = 0u;
    json_decref(app->irc_turn_conversations);
    app->irc_turn_conversations = NULL;
    snag_secret_clear(retry.last_failure_key, sizeof(retry.last_failure_key));
    free(retained);
    /* Goal pause and retained-turn cleanup must precede the next idle prompt. */
    if (!app->execute && rc != 6 && set_input_prompt(app, false) < 0) rc = 6;
    return rc;
}

char *
snag_app_dotdir(const char *override, char *error, size_t error_size)
{
    char *home = override ? NULL : snag_home_directory();
    char *path;
    size_t len;

    if (override)
        path = snag_strdup_checked(override, SNAG_PATH_MAX_BYTES);
    else if (snag_path_root_len(home)) {
        size_t home_len = strlen(home);
        bool slash = home_len != 0u && home[home_len - 1u] == '/';
        const char *suffix = slash ? "." SNAJPAGENT_NAME : "/." SNAJPAGENT_NAME;
        size_t suffix_len = strlen(suffix);
        if (home_len > SNAG_PATH_MAX_BYTES - suffix_len) {
            errno = ENAMETOOLONG;
            path = NULL;
        } else {
            path = malloc(home_len + suffix_len + 1u);
            if (path) {
                memcpy(path, home, home_len);
                memcpy(path + home_len, suffix, suffix_len + 1u);
            }
        }
    } else {
        free(home);
        (void)snag_fail(error, error_size, EINVAL,
            "HOME is unavailable for the default dotdir; use --dotdir DIR");
        return NULL;
    }
    free(home);
    if (!path) return NULL;
    snag_path_slashes(path);
    len = strlen(path);
    size_t root_len = snag_path_root_len(path);
    while (len > (root_len ? root_len : 1u) && path[len - 1u] == '/') path[--len] = '\0';
    if (!root_len || !snag_utf8_valid((const unsigned char *)path, len, true)) {
        snag_errorf(
            error, error_size, "dotdir must be an absolute UTF-8 path within the supported limit");
        free(path);
        errno = EINVAL;
        return NULL;
    }
    return path;
}

static int
append_command_literal(struct snag_buf *command, const char *word)
{
    if (command->len && snag_buf_putc(command, ' ') < 0) return -1;
    return snag_buf_append(command, word, strlen(word));
}

static int
append_command_option(struct snag_buf *command, const char *option, const char *argument)
{
    return append_command_literal(command, option) < 0 ||
                   snag_command_argument(command, argument) < 0
               ? -1
               : 0;
}

char *
snag_app_resume_command(const char *program, const char *dotdir, const char *auth_dir,
    const char *id, bool workspace)
{
    struct snag_buf command = {.max = RESUME_COMMAND_MAX};
    char *resolved = snag_program_path(program && *program ? program : SNAJPAGENT_NAME);
    char *default_dir = snag_app_dotdir(NULL, NULL, 0u);
    snag_file_info actual, standard;
    bool is_default =
        default_dir &&
        (!strcmp(dotdir, default_dir) ||
            (snag_stat(dotdir, &actual) == 0 && snag_stat(default_dir, &standard) == 0 &&
                actual.st_dev == standard.st_dev && actual.st_ino == standard.st_ino));
    char *result = NULL;

    free(default_dir);
    if (!resolved) return NULL;
    if (snag_command_argument(&command, resolved) < 0 ||
        (workspace && append_command_literal(&command, "vm") < 0) ||
        (!is_default && append_command_option(&command, "--dotdir", dotdir) < 0) ||
        (auth_dir && append_command_option(&command, "--auth-dir", auth_dir) < 0) ||
        append_command_literal(&command, "--resume") < 0 ||
        snag_command_argument(&command, id) < 0 || snag_command_finish(&command) < 0 ||
        snag_buf_terminate(&command) < 0)
        goto out;
    result = (char *)command.data;
    command.data = NULL;
out:
    free(resolved);
    snag_buf_free(&command);
    return result;
}

static void
write_resume_command(struct app_state *app, const char *program, const char *dotdir)
{
    if (!dotdir || app->session.log_fd < 0 || app->session.delete_requested) return;
    char *command = snag_app_resume_command(program, dotdir, app->cli->auth_dir,
        app->session.id, false);
    if (command)
        (void)snag_ui_send(
            &app->ui, (struct snag_ui_command){
                          .kind = SNAG_UI_RESUME, .text = command, .len = strlen(command)});
    free(command);
}

static unsigned int
list_columns(const struct app_state *app)
{
    int fd = app->cli->list ? STDOUT_FILENO : STDERR_FILENO;
    if (snag_isatty(fd) != 1) return 0u;
    unsigned int columns = snag_term_host_columns();
    return columns ? columns : 80u;
}

static int
list_row(void *opaque, const char *text, size_t len)
{
    struct app_state *app = opaque;
    if (app->command_report) return snag_buf_append(app->command_report, text, len);
    return snag_ui_send(
        &app->ui, (struct snag_ui_command){.kind = SNAG_UI_RAW,
                      .data.value = (unsigned int)(app->cli->list ? STDOUT_FILENO : STDERR_FILENO),
                      .text = text,
                      .len = len});
}

static int
pick_session_id(
    struct app_state *app, uint64_t stored_limit, char **id, char *error, size_t error_size)
{
    const char *frames[SNAG_TERM_SPINNER_COUNT] = {" ", " ", " "};
    enum snag_term_action action;
    char *prefix = NULL;
    int rc = -1;

    *id = NULL;
    if (snag_store_list(&app->store, NULL, stored_limit, list_columns(app), list_row, app, error,
            error_size) < 0 ||
        snag_ui_open(&app->ui, error, error_size) < 0 ||
        snag_ui_prompt(&app->ui, false, "session › ", frames, 1u, 0u) < 0)
        return -1;
    do {
        rc = poll_input(app, -1, &action, &prefix, false);
    } while (rc == 0);
    if (rc < 0 || action != SNAG_TERM_SUBMIT || !prefix) {
        snag_errorf(error, error_size, "session selection cancelled");
        rc = -1;
    } else if (!prefix[0] || strlen(prefix) > SNAG_ID_HEX_LEN) {
        snag_errorf(error, error_size, "enter a unique 1..32 character session id prefix");
        rc = -1;
    } else {
        *id = prefix;
        return 0;
    }
    free(prefix);
    return rc;
}

static int
pick_session(struct app_state *app, char *error, size_t error_size)
{
    char *prefix = NULL;
    int rc = pick_session_id(app, UINT64_MAX, &prefix, error, error_size);
    if (!rc) rc = snag_session_open(&app->store, &app->session, prefix, error, error_size);
    free(prefix);
    return rc;
}
static int
run_queued_chain(struct app_state *app)
{
    while (
        !app->input_closed && app->session.queue_armed && app->session.pending_queue_count != 0u) {
        if (atomic_load(&pending_shutdown_signal) || snag_app_room_work_held(app) ||
            !snag_ui_update_admit(&app->ui)) return 0;
        const struct snag_queued_turn *queued = &app->session.pending_queue[0];
        int turn_rc = run_tracked_turn(
            app, queued->text, queued, false, queued->read_only, queued->content, false);
        snag_ui_update_admitted(&app->ui);
        if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) {
            if (!app->input_closed && !app->interrupt_requested &&
                snag_app_queue_arm(app, false) < 0) return 3;
            return turn_rc;
        }
    }
    return 0;
}

static bool
timer_due(const struct app_state *app)
{
    return app && !app->automatic_work_held && !app->interrupt_requested &&
           !snag_ui_update_draining(&app->ui) && !snag_app_room_work_held(app) &&
           !snag_app_goal_policy_pending(app) && snag_app_model_enabled(app) &&
           app->session.timer_id[0] &&
           app->session.timer_due_ms &&
           snag_time_ms() >= app->session.timer_due_ms;
}

static int
run_due_timer(struct app_state *app)
{
    if (!timer_due(app)) return 0;
    char error[256] = {0};
    json_t *input = snag_app_input_received_data(app, app->session.timer_text, false, true);
    const json_t *timer = json_object_get(app->session.timers, app->session.timer_id);
    if (!input || !timer) {
        json_decref(input);
        return 3;
    }
    uint64_t now = (uint64_t)json_integer_value(json_object_get(input, "received_at_ms"));
    uint64_t interval = (uint64_t)json_integer_value(json_object_get(timer, "interval_ms"));
    uint64_t next = interval ? now + interval - (now - app->session.timer_due_ms) % interval : 0u;
    if (next > INT64_MAX ||
        json_object_set_new(input, "timer_id", json_string(app->session.timer_id)) < 0 ||
        json_object_set_new(input, "next_due_ms", json_integer((json_int_t)next)) < 0) {
        json_decref(input);
        return 3;
    }
    if (snag_app_room_work_held(app)) {
        json_decref(input);
        return 0;
    }
    /* Admission and consume/rearm share one durable event. Recovery sees either
     * the armed timer or its accepted input, never an unrecorded wakeup gap. */
    if (commit_input(app, "input_received", input, NULL, error, sizeof(error)) < 0) {
        (void)app_error(app, error);
        return 3;
    }
    return run_tracked_turn(app, snag_json_string(app->session.pending_input, "text"),
        NULL, false, false, NULL, true);
}

static int
idle_poll_timeout(const struct app_state *app)
{
    int timeout =
        app->pager || app->audio || app->voice || app->networked || app->irc_background.len ||
            snag_app_irc_private_busy(app) ? 25
                                                                                            : -1;
    if (snag_tools_pinned_busy() && (timeout < 0 || timeout > 25)) timeout = 25;
    if (app->transfer && (timeout < 0 || timeout > 50)) timeout = 50;
    if (snag_mcp_watching(app->mcp) && (timeout < 0 || timeout > 100)) timeout = 100;
    if (json_array_size(app->session.download_queue) && (timeout < 0 || timeout > 250))
        timeout = 250;
    if (!app->automatic_work_held && !app->interrupt_requested &&
        !snag_ui_update_draining(&app->ui) && !snag_app_room_work_held(app) &&
        !snag_app_goal_policy_pending(app) &&
        snag_app_model_enabled(app) && app->session.timer_id[0] && app->session.timer_due_ms) {
        uint64_t now = snag_time_ms();
        uint64_t remaining = app->session.timer_due_ms > now ? app->session.timer_due_ms - now : 0u;
        if (remaining < (uint64_t)(timeout < 0 ? INT_MAX : timeout))
            timeout = remaining > (uint64_t)INT_MAX ? INT_MAX : (int)remaining;
    }
    return timeout;
}

static int
run_ready_chains(struct app_state *app)
{
    if (app->automatic_work_held || app->managed_initial_sha256 || app->managed_startup_held ||
        snag_app_goal_policy_pending(app)) return 0;
    for (;;) {
        int turn_rc;

        if (atomic_load(&pending_shutdown_signal) || snag_app_room_work_held(app)) return 0;
        if (app->input_closed || snag_ui_leaving(&app->ui)) {
            app->goal_armed = false;
            return 0;
        }
        if (apply_controls(app) < 0) return 3;
        if (app->input_closed || !snag_app_model_enabled(app)) return 0;
        if (!app->session.active_turn && app->session.pending_input) {
            turn_rc = run_tracked_turn(app, snag_json_string(app->session.pending_input, "text"),
                NULL, false, json_is_true(json_object_get(app->session.pending_input, "read_only")),
                json_object_get(app->session.pending_input, "content"), false);
            if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) return turn_rc;
            continue;
        }
        if (app->session.active_turn) {
            /* A cancelled retained turn waits for direct input. Armed user
             * queue entries run after that turn has actually closed. */
            if (app->interrupt_requested) return 0;
            if (app->session.policy_stopped) return 0;
            if (app->session.active_goal &&
                (!managed_goal_authorized(app) ||
                    snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE)) return 0;
            turn_rc = run_tracked_turn(app, app->session.active_prompt, NULL,
                app->session.active_goal, app->session.active_read_only, NULL, false);
            if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) return turn_rc;
            continue;
        }
        if (snag_ui_update_draining(&app->ui)) return 0;
        if (app->irc_urgent.len || (app->irc_sleep_released && app->irc_background.len) ||
            ((!app->session.queue_armed || app->session.pending_queue_count == 0u) &&
                app->goal_armed && app->irc_background.len)) {
            bool local_operator = false;
            char *prompt = snag_app_irc_take_pending(app, &local_operator, true);
            if (prompt) {
                turn_rc = run_tracked_turn(app, prompt, NULL, false, false, NULL, false);
                free(prompt);
                if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) return turn_rc;
                continue;
            }
        }
        if (app->session.queue_armed && !app->queue_edit_id[0] &&
            app->session.pending_queue_count != 0u) {
            turn_rc = run_queued_chain(app);
            if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) return turn_rc;
            continue;
        }
        /* Ctrl-C stops automatic work, but keeps explicitly queued user work. */
        if (app->interrupt_requested) return 0;
        if (timer_due(app)) {
            if (!snag_ui_update_admit(&app->ui)) return 0;
            turn_rc = run_due_timer(app);
            snag_ui_update_admitted(&app->ui);
            if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) return turn_rc;
            continue;
        }
        if (app->goal_armed && managed_goal_authorized(app) &&
            (!app->session.last_turn_failed || app->session.goal_policy_handoff) &&
            app->session.pending_queue_count == 0u &&
            snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE) {
            if (!snag_ui_update_admit(&app->ui)) return 0;
            turn_rc =
                run_tracked_turn(app, SNAG_GOAL_CONTINUATION_TEXT, NULL, true, false, NULL, false);
            snag_ui_update_admitted(&app->ui);
            if (turn_rc != 0 && turn_rc != SNAG_APP_INPUT_READY) return turn_rc;
            continue;
        }
        if (!app->execute && app->ui.opened && !app->ui.prompt_wanted &&
            set_input_prompt(app, false) < 0)
            return 6;
        return 0;
    }
}

/* A host command is not a user/model turn.  In particular, changing a
 * setting while a goal is armed must not accidentally resume that goal. */
static bool
command_starts_ready_chain(const char *line)
{
    const char *argument;
    const char *word;
    size_t length;

    if (!line) return false;
    if (snag_command_chained(line, strlen(line))) {
        struct snag_command_line commands = {0};
        bool ready = false;
        if (snag_command_line_parse(line, strlen(line), '/', &commands) == 0) {
            size_t offset = 0u;
            for (size_t i = 0u; i < commands.count; ++i) {
                const char *part = (const char *)commands.parts.data + offset;
                if (command_starts_ready_chain(part)) ready = true;
                offset += strlen(part) + 1u;
            }
        }
        snag_buf_free(&commands.parts);
        return ready;
    }
    while (isspace((unsigned char)*line)) ++line;
    if (!strcmp(line, "/next") || !strcmp(line, "/retry")) return true;
    if (!strncmp(line, "/state", 6u) && (!line[6] || isspace((unsigned char)line[6]))) {
        argument = line + 6u;
        while (isspace((unsigned char)*argument)) ++argument;
        if (strncmp(argument, "goal", 4u) ||
            (argument[4] && !isspace((unsigned char)argument[4])))
            return false;
        argument += 4u;
        while (isspace((unsigned char)*argument)) ++argument;
    } else if (!strncmp(line, "/goal", 5u) &&
               (!line[5] || isspace((unsigned char)line[5]))) {
        argument = line + 5u;
        while (isspace((unsigned char)*argument)) ++argument;
    } else {
        return false;
    }
    if (!*argument) return false;
    word = argument;
    while (*argument && !isspace((unsigned char)*argument)) ++argument;
    length = (size_t)(argument - word);
    if ((length == 6u && !strncmp(word, "resume", length)) ||
        (length == 3u && !strncmp(word, "add", length)) ||
        (length == 3u && !strncmp(word, "set", length)))
        return true;
    if ((length == 6u && (!strncmp(word, "status", length) ||
                          !strncmp(word, "unlock", length))) ||
        (length == 4u && !strncmp(word, "help", length)) ||
        (length == 5u && !strncmp(word, "pause", length)) ||
        (length == 4u && !strncmp(word, "lock", length)) ||
        (length == 8u && !strncmp(word, "complete", length)) ||
        (length == 6u && !strncmp(word, "cancel", length)) ||
        (length == 5u && !strncmp(word, "clear", length)))
        return false;
    return true;
}

static const char *
retry_error(const struct snag_session *session)
{
    if (session->goal_policy_handoff)
        return "The policy-stopped turn cannot be retried; see /goal for status.";
    if (session->policy_stopped) return "The policy-stopped turn cannot be retried.";
    if (!session->last_turn_failed && !session->active_turn && !session->pending_input)
        return "no failed turn to retry";
    return NULL;
}

static int
run_submission(struct app_state *app, const char *query, bool read_only, bool retry,
    const json_t *content)
{
    if (retry) {
        const struct snag_session *s = &app->session;
        const char *error = retry_error(s);
        if (error) {
            (void)app_error(app, error);
            return 2;
        }
        if (s->active_turn) {
            query = s->active_prompt;
            read_only = s->active_read_only;
        } else if (s->pending_input) {
            query = snag_json_string(s->pending_input, "text");
            read_only = json_is_true(json_object_get(s->pending_input, "read_only"));
        } else {
            query = "Retry the last failed turn. Continue from the retained "
                "conversation and tool results; do not repeat completed actions.";
            read_only = s->retry_read_only;
        }
    }
    if (read_only && !*query) {
        (void)app_error(app, "usage: /ro QUERY (query must not be empty)");
        return 2;
    }
    if (!app->execute && snag_app_queue_arm(app, false) < 0) return 3;
    app->retry_skill_binding = retry && !app->session.pending_input;
    int rc = run_tracked_turn(app, query, NULL, false, read_only, content, false);
    app->retry_skill_binding = false;
    return rc;
}

static int
submit_idle(
    struct app_state *app, const char *prompt, enum snag_render_view input_view,
    bool observed_submit, bool *prompt_ready)
{
    bool single_line = strchr(prompt, '\n') == NULL;
    bool read_only, handled = false, exit_now = false;
    bool starts_ready_chain = false;
    const char *query = snag_prompt_parse(prompt, &read_only);
    bool retry = single_line && strcmp(prompt, "/retry") == 0;
    int rc = 0;

    if (!snag_app_model_enabled(app) && input_view != SNAG_RENDER_CHAT &&
        !snag_prompt_command(prompt)) {
        *prompt_ready = false;
        return discard_model_input(app) < 0 ? 3 : 0;
    }
    if (app->queue_edit_id[0] && terminal_composer_input(&app->ui) &&
        !snag_prompt_command(prompt)) {
        char error[256] = {0};
        rc = finish_queue_edit(app, prompt, false, error, sizeof(error));
        if (rc != 0 && error[0]) (void)app_error(app, error);
        *prompt_ready = true;
        return rc < 0 ? 3 : 0;
    }
    if (snag_text_blank(prompt)) return 0;
    if (app->managed_primary_selection && observed_submit && single_line &&
        !app->ui.input_interface && !app->ui.input_terminal_command &&
        !app->ui.input_captured && !app->ui.input_local &&
        app->ui.input_terminal_attachment) {
        struct snag_command_line commands = {0};
        int parsed = snag_command_line_parse(prompt, strlen(prompt), '/', &commands);
        if (parsed < 0 && !commands.error) {
            snag_buf_free(&commands.parts);
            return 3;
        }
        const char *submitted = prompt;
        while (isspace((unsigned char)*submitted)) ++submitted;
        bool single_model_mutation = !commands.chained &&
            !strncmp(submitted, "/model", 6u) &&
            isspace((unsigned char)submitted[6]);
        if (commands.error && single_model_mutation) {
            if (!app->ui.input_echoed &&
                snag_ui_submitted(&app->ui, app->ui.label, prompt, true) < 0) {
                rc = 3;
            } else {
                rc = app_error(app, commands.error) < 0 ? 3 : 0;
            }
            *prompt_ready = false;
            handled = true;
        } else if (!commands.error && !commands.chained && commands.count == 1u) {
            const char *line = (const char *)commands.parts.data;
            if (!strncmp(line, "/model", 6u) && isspace((unsigned char)line[6])) {
                const char *value = line + 6u;
                while (isspace((unsigned char)*value)) ++value;
                if (*value && strcmp(value, "list"))
                    rc = managed_primary_command(app, prompt, line, prompt_ready, &handled);
            }
        }
        snag_buf_free(&commands.parts);
        if (handled) return rc;
    }
    /* A non-blank user submission ends post-cancel deferral: the user is
     * present, so subsequent ready chains (queue/timer/goal) may run. The
     * direct turn itself also clears interrupt_requested on entry. */
    app->interrupt_requested = SNAG_INTERRUPT_NONE;
    if (single_line && snag_prompt_command(prompt))
        starts_ready_chain = command_starts_ready_chain(prompt);
    if (starts_ready_chain || !snag_prompt_command(prompt))
        app->automatic_work_held = false;
    rc = snag_app_input_command(app, prompt, app->session.active_turn, &handled, prompt_ready);
    if (rc < 0) return 3;
    if (!handled && single_line && prompt[0] == '/' && prompt[1] != '/') {
        rc = snag_app_lifecycle_command(app, prompt, &handled, &exit_now);
        if (rc < 0 || exit_now) return rc < 0 ? 3 : 1;
    }
    if (handled) {
        rc = starts_ready_chain ? run_ready_chains(app) : apply_controls(app);
    } else if (single_line && strcmp(prompt, "/exit") == 0) {
        return 1;
    } else if (single_line && strcmp(prompt, "/next") == 0) {
        if (app->session.pending_queue_count == 0u) {
            (void)app_error(app, "future-turn queue is empty");
        } else {
            if (snag_app_queue_arm(app, true) < 0) return 3;
            rc = run_ready_chains(app);
        }
    } else if (!retry && !read_only && single_line && prompt[0] == '/' && prompt[1] != '/' &&
               strncmp(prompt, "/skills use ", 12u)) {
        (void)app_error(app, "unknown slash command");
    } else if (!retry && !read_only && input_view == SNAG_RENDER_CHAT) {
        if (send_operator_routed(app, prompt, query, SNAG_IRC_MESSAGE) < 0) return 3;
    } else {
#if SNAJPAGENT_VM
        const struct snag_ui *ui = &app->ui;
        if ((app->direct_history.armed || app->protected_turn.enabled) && observed_submit &&
            input_view == SNAG_RENDER_ROLLOUT &&
            query == prompt && !snag_prompt_command(prompt) && !read_only && !app->draft_content &&
            !ui->input_captured && !ui->input_local && !app->session.active_turn &&
            !app->session.pending_input && !app->session.pending_controls &&
            !app->session.pending_queue_count && !app->session.pending_steering_count) {
            if (ui->input_interface && !ui->input_echoed)
                app->direct_history.controller_attachment = ui->input_attachment;
            else if (!ui->input_interface)
                app->direct_history.terminal_attachment = ui->input_terminal_attachment;
        }
#else
        (void)observed_submit;
#endif
        rc = run_submission(app, query, read_only, retry, app->draft_content);
#if SNAJPAGENT_VM
        app->direct_history.controller_attachment = 0u;
        app->direct_history.terminal_attachment = 0u;
#endif
        app->retry_skill_binding = false;
        if (rc == 3 || rc == 6) return rc;
        if ((rc == 0 || rc == SNAG_APP_INPUT_READY) &&
            (app->session.queue_armed || app->goal_armed || app->session.pending_controls))
            rc = run_ready_chains(app);
        else if (rc != 0 && !app->input_closed && !app->interrupt_requested &&
            snag_app_queue_arm(app, false) < 0)
            return 3;
    }
    return rc == 3 || rc == 6 ? rc : 0;
}

void
snag_app_hold_work(struct app_state *app)
{
    if (app->execute) return;
    if (!app->automatic_work_held)
        (void)app_warning(app, "Operation failed; session remains open. Automatic work is "
            "held. Inspect the error, then use /retry or submit new work; /help and /exit "
            "remain available.");
    app->automatic_work_held = true;
    app->member_resume_held = false;
#if SNAJPAGENT_VM
    app->managed_resume_hold_seq = 0u;
    revoke_direct_tail(app);
    managed_subscription_protection_lost(app);
    protected_turn_hold(app);
#endif
    app->ui.input_received_ms = 0u;
}

static bool
owner_idle_except(const struct app_state *app, bool allow_automatic_hold,
    bool defer_armed_work, bool allow_initial_input)
{
    const struct snag_session *session = &app->session;
    enum snag_goal_status goal = snag_goals_status(session);
    return !session->active_turn && (!session->pending_input || allow_initial_input) &&
        !session->pending_log && !session->snapshot_read_only &&
        !session->append_rollback_pending &&
        (!app->automatic_work_held || allow_automatic_hold) &&
        !app->input_closed && !snag_ui_leaving(&app->ui) &&
        !session->pending_controls && !app->control_requested && !app->applying_controls &&
        !app->provider_active && !app->pager && !app->tool_waiting && !app->transfer &&
        (defer_armed_work ||
            (!(session->queue_armed && session->pending_queue_count) &&
                !(app->goal_armed && goal == SNAG_GOAL_ACTIVE && !session->last_turn_failed &&
                    !session->pending_queue_count && !app->interrupt_requested) &&
                !(session->timer_id[0] && session->timer_due_ms &&
                    snag_time_ms() >= session->timer_due_ms && !app->interrupt_requested))) &&
        !app->irc_urgent.len && !snag_app_irc_private_busy(app) &&
        !(app->irc_background.len && goal != SNAG_GOAL_PAUSED && goal != SNAG_GOAL_BLOCKED);
}

static bool
owner_idle(const struct app_state *app, bool allow_automatic_hold)
{
    return owner_idle_except(app, allow_automatic_hold, false, false);
}

#if defined(__linux__) && SNAJPAGENT_VM
static void
retire_managed_irc(struct app_state *app)
{
    /* Join before closing the borrowed control. */
    snag_irc_close(app->irc);
    app->irc = NULL;
    app->irc_destinations_ready = false;
    snag_irc_custody_retire(app->irc_custody);
    app->ui.irc_control_fd = -1;
}

static int
service_managed_irc(void *opaque, bool idle)
{
    struct app_state *app = opaque;
    struct snag_irc_custody *custody = app->irc_custody;
    if (snag_irc_custody_fd(custody) < 0) return 0;

    bool previously_attached = app->networked;
    bool previously_held = snag_app_room_work_held(app);
    bool reopening = recovery_startup_held(app);
    bool recovery_held = context_recovery_held(app) || reopening;
    bool recovery_room = recovery_held && app->ui.room_reconnect_access &&
        app->automatic_work_held && app->protected_turn.enabled &&
        app->session.context_recovery_seq &&
        app->managed_resume_hold_seq == app->recovery_startup.next_seq;
    if (previously_held && !app->room_hold_observed) {
        snag_app_irc_fence(app);
        app->room_hold_observed = true;
    }
    if (!app->managed_irc_v2 && previously_attached && !snag_irc_custody_live(custody, app->irc))
        snag_app_irc_fence(app);
    bool startup_ready = idle && app->managed_startup_held && !app->managed_initial_sha256 &&
        (app->ui.context_recovery || app->ui.managed_peer_startup ||
            app->managed_original_input_sequence) &&
        !app->shutdown_prepared && !app->input_closed && !app->interrupt_requested &&
        !atomic_load(&pending_shutdown_signal) && !snag_ui_leaving(&app->ui) &&
        !app->session.append_rollback_pending && !app->session.active_turn &&
        (!app->automatic_work_held || context_recovery_held(app) ||
            (app->managed_resume && app->member_resume_held));
    if (startup_ready && app->managed_direct) {
        char revision[SNAG_AUTH_REVISION_MAX + 1u];
        startup_ready = managed_direct_credential_current(app, NULL, revision) &&
            !strcmp(revision, app->managed_direct_start_revision);
    }
    bool settled = idle && !app->managed_initial_sha256 &&
        (app->ui.context_recovery || app->ui.managed_peer_startup ||
            app->managed_original_input_sequence) &&
        !app->shutdown_prepared && owner_idle(app, false);
    bool contact_ready = app->ui.irc_contact && !app->managed_startup_held &&
        !app->managed_startup_dispatch &&
        !app->automatic_work_held && !app->shutdown_prepared && !app->input_closed &&
        !atomic_load(&pending_shutdown_signal) && !snag_ui_leaving(&app->ui) &&
        !snag_app_goal_policy_pending(app) && snag_app_model_enabled(app);
    /* A paired hold freezes scheduler work without clearing its durable state.
     * The unissued, committed startup seed is the only permitted pending input. */
    bool startup_seed = (startup_ready || app->managed_startup_dispatch) &&
        app->initial_input.sequence &&
        app->initial_input.sequence == app->managed_original_input_sequence &&
        !app->initial_input.turn[0];
    bool room_idle = idle && (startup_ready || previously_held) &&
        !app->managed_initial_sha256 &&
        !app->shutdown_prepared && !app->session.cancel_requested && !app->interrupt_requested &&
        !snag_ui_interrupt_pending(&app->ui) && !atomic_load(&pending_shutdown_signal) &&
        !snag_app_goal_policy_pending(app) && !app->managed_subscription_protection_failed &&
        !snag_ui_update_draining(&app->ui) &&
        !app->irc_summary && !app->irc_background.len &&
        (recovery_room ? owner_idle_except(app, true, false, false) :
            !snag_app_owner_activation_held(app) &&
                owner_idle_except(app, false, previously_held, startup_seed));
    int rc = snag_irc_custody_service_contact(custody, app->irc, app->config, app->session.cwd,
        !recovery_held && (startup_ready || settled), !recovery_held && startup_ready,
        contact_ready, room_idle, recovery_held,
        recovery_room ? retire_context_recovery_membership : NULL);
    if (rc < 0 && snag_irc_custody_fd(custody) >= 0) retire_managed_irc(app);
    app->ui.irc_control_fd = snag_irc_custody_fd(custody);
    bool room_held = snag_app_room_work_held(app);
    bool room_opened = app->room_hold_observed && !room_held;
    if (room_held && !app->room_hold_observed) snag_app_irc_fence(app);
    app->room_hold_observed = room_held;
    if (room_opened && !recovery_held && !app->managed_startup_held &&
        !app->managed_startup_dispatch)
        app->room_scheduler_ready = true;
    app->networked = app->managed_irc_v2 ? snag_irc_custody_attached(custody, app->irc) :
        snag_irc_custody_live(custody, app->irc);
    if (previously_attached && !app->networked) {
        snag_app_irc_fence(app);
        if (app->managed_irc_v2 && !snag_irc_custody_room_selected(custody) &&
            app->ui.goal_policy.phase != SNAG_GOAL_POLICY_ABSENT) {
            app->goal_armed = false;
            app->managed_scoped_goal_arm = false;
            app->managed_goal_generation = 0u;
        }
    }
    bool first_submit = !app->managed_resume && !app->ui.context_recovery &&
        !app->ui.managed_peer_startup && app->session.pending_input;
    if (startup_ready && snag_irc_custody_running(custody) &&
        (first_submit || (rc >= 0 && app->networked))) {
        if (reopening) {
            if (!reopened_context_ready(app)) return 0;
            snag_irc_custody_finish_recovery(custody);
            app->ui.context_recovery_released = true;
            app->ui.view_state_seq = UINT64_MAX;
        }
        app->managed_startup_held = false;
        if (snag_app_owner_activation_held(app)) return 1;
        app->automatic_work_held = false;
        app->member_resume_held = false;
        app->managed_resume_hold_seq = 0u;
        app->managed_startup_dispatch = first_submit;
        if (reopening && snag_app_publish_view_state(app) < 0) return -1;
        return 1;
    }
    if (previously_attached == app->networked) return room_opened;
    if (snag_app_sync_destinations(app) < 0 || set_input_prompt(app, app->ui.active) < 0)
        return -1;
    return 1;
}
#endif

static bool
primary_selection_idle(const struct app_state *app)
{
    return owner_idle(app, false);
}

#if SNAJPAGENT_VM
static bool
prepare_shutdown_binary_settled(const struct snag_session *session)
{
    struct snag_binary_anchor boundary;
    if (session->log_end < 0 ||
        snag_session_binary_checkpoint_capture(session, &boundary, NULL, NULL, NULL, 0u) < 0 ||
        boundary.next_seq != session->next_seq || boundary.end != (uint64_t)session->log_end)
        return false;
    static const char hex[] = "0123456789abcdef";
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    for (size_t i = 0u; i < sizeof(boundary.digest); ++i) {
        digest[2u * i] = hex[boundary.digest[i] >> 4u];
        digest[2u * i + 1u] = hex[boundary.digest[i] & 15u];
    }
    digest[SNAG_SHA256_HEX_LEN] = '\0';
    return !strcmp(digest, session->prev_sha256);
}

static const char *
prepare_shutdown_refusal(struct app_state *app)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    const json_t *watermark = json_object_get(request, "watermark");
    const char *hash = snag_json_string(watermark, "sha256");
    if ((session->context_recovery_seq && (!ui->context_recovery_released ||
            app->automatic_work_held || app->managed_startup_held || app->member_resume_held)) ||
        !app->managed_owner || (!ui->managed_new_off && !ui->managed_new_select) ||
        app->managed_initial_sha256 || (!ui->managed_peer_startup &&
            (!app->managed_original_input_sequence ||
                !snag_hex_is_lower(app->managed_original_input_request, SNAG_ID_HEX_LEN))))
        return "shutdown preparation unavailable";
    /* A verified restore keeps work held at its incoming boundary. An error
     * hold clears that evidence even when the journal has not moved. */
    bool restore_hold = app->managed_resume && app->managed_resume_hold_seq == session->next_seq;
    if (!owner_idle(app, app->member_resume_held || restore_hold) ||
        (app->irc_supervised && app->networked) || atomic_load(&pending_shutdown_signal) ||
        (app->interrupt_requested && app->interrupt_requested != SNAG_INTERRUPT_CANCEL_CLOSED) ||
        session->cancel_requested || app->recovery_wait ||
        session->last_turn_failed || session->policy_stopped || session->response_open ||
        session->pending_queue_count || session->pending_steering_count ||
        session->pending_call_count || session->process_count || session->timer_id[0] ||
        json_object_size(session->timers) || app->queue_edit_id[0] ||
        json_array_size(app->draft_content) || snag_ui_active_goal_count(session) ||
        app->attaching || app->transfer || app->tool_active || app->provider_request_ready)
        return "owner is not fully idle";
    if (strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        (uint64_t)json_integer_value(json_object_get(request, "generation")) !=
            ui->input_attachment ||
        (uint64_t)json_integer_value(json_object_get(watermark, "seq")) !=
            session->next_seq - 1u ||
        json_integer_value(json_object_get(watermark, "end")) != session->log_end ||
        !hash || strcmp(hash, session->prev_sha256))
        return "shutdown frontier is stale";
    bool clean = false;
    char ignored[256] = {0};
    if (snag_app_resume_options_clean(app, &clean, ignored, sizeof(ignored)) < 0 || !clean)
        return "session options are not durably settled";
    if (!prepare_shutdown_binary_settled(session)) return "native journal is not settled";
    return NULL;
}

static bool
prepare_shutdown_prefix_covered(struct app_state *app, const struct snag_wire_secrets *chat_masks)
{
    const struct snag_session *session = &app->session;
    struct managed_resume resume = {
        .cut = {.seq = session->next_seq - 1u, .end = (uint64_t)session->log_end},
    };
    memcpy(resume.cut.sha256, session->prev_sha256, sizeof(resume.cut.sha256));
    /* A Startup peer's first later Submit is a regular v4 request. It is
     * never the initial lead request reserved by the restore validator. */
    if (!app->ui.managed_peer_startup) {
        resume.initial_seq = app->managed_original_input_sequence;
        memcpy(resume.initial_request, app->managed_original_input_request,
            sizeof(resume.initial_request));
    }

    if (managed_typed_resume_lane(app)) {
        bool rows = json_object_get(session->fork, "rows") != NULL;
        bool interval = session->context_recovery_seq != 0u;
        if ((session->fork && !rows) || !app->protected_turn.enabled ||
            (!rows && !interval && !app->protected_turn.covered_turns &&
                !app->ui.managed_peer_startup) ||
            app->protected_turn.covered_turns != protected_interval_turns(app) ||
            app->protected_turn.turn.compact[0])
            return false;
        struct snag_protected_turn restored = {0};
        struct snag_secret_set base_masks = {0}, file_masks = {0};
        bool annotated = app->protected_turn.annotated;
        bool covered = !annotated || managed_protected_masks(app, &base_masks);
        const struct snag_secret_set *masks = annotated ? &base_masks :
            &app->protected_turn.secrets;
        if (covered) {
            covered = snag_app_typed_subscription(app) ?
                member_typed_prefix(app, &resume, chat_masks, masks,
                    annotated ? &file_masks : NULL, &restored) :
                member_resume_prefix(app, &resume, masks,
                    annotated ? &file_masks : NULL, &restored);
        }
        snag_protected_turn_close(&restored);
        snag_secret_set_free(&base_masks);
        snag_secret_set_free(&file_masks);
        return covered;
    }
    if (app->protected_turn.annotated || !app->direct_history.armed ||
        app->direct_history.ineligible || app->direct_history.covered_turns != session->turn_count)
        return false;
    struct managed_resume_scan scan = {0};
    struct snag_secret_set masks = {0};
    bool covered = managed_resume_direct_prefix(app, &resume, &masks, &scan) &&
        !memcmp(scan.pairs, app->direct_history.covered_pairs, sizeof(scan.pairs));
    snag_secret_set_free(&masks);
    return covered;
}

static int
prepare_shutdown_action(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    if (snag_ui_view_admission_acquire(ui, ui->input_attachment) < 0)
        return snag_ui_view_result(
            ui, ui->view_request, "rejected", 0u, "originating controller detached") < 0 ? -1 : 0;
    const char *detail = prepare_shutdown_refusal(app);
    json_t *proof = NULL;
    char auth_revision[SNAG_AUTH_REVISION_MAX + 1u] = {0};
    char renewed_revision[SNAG_AUTH_REVISION_MAX + 1u];
    bool cold_prepare = false;
    const struct snag_wire_secrets *chat_masks = NULL;
    if (!detail && app->managed_subscription_primary) {
        bool exact =
            (snag_app_typed_subscription(app) || app->managed_subscription_gateway_covered) &&
            managed_subscription_auth_current(app, auth_revision);
        if (!snag_app_typed_subscription(app) && !exact) {
            /* A selectable Solo can retire a fully covered cut with its original masks. */
            cold_prepare = app->managed_primary_selection && !app->managed_irc_v2 &&
                !app->session.fork && app->managed_subscription_auth_revision[0] &&
                !app->managed_subscription_protection_failed &&
                app->managed_subscription_gateway_covered &&
                managed_subscription_sources_current(app, renewed_revision) &&
                strcmp(renewed_revision, app->managed_subscription_auth_revision);
            if (!cold_prepare) detail = "subscription credential protection is unavailable";
        }
        if (snag_app_typed_subscription(app) && exact) {
            uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
            chat_masks = snag_app_managed_chat_secrets(app, deadline);
            if (!chat_masks) detail = "protected Team chat is unavailable";
        }
    }
    bool direct_covered = false;
    if (!detail) {
        direct_covered = prepare_shutdown_prefix_covered(app, chat_masks);
        if (snag_app_typed_subscription(app) && !direct_covered)
            detail = "protected Team history is unavailable";
    }
    if (!detail && cold_prepare) {
        char current[SNAG_AUTH_REVISION_MAX + 1u];
        if (!direct_covered || !managed_subscription_sources_current(app, current) ||
            strcmp(current, renewed_revision)) {
            detail = "subscription credential protection is unavailable";
        }
        direct_covered = false;
    }
    if (!detail) {
        if (snag_app_typed_subscription(app) && !auth_revision[0]) direct_covered = false;
        if (direct_covered && auth_revision[0]) {
            char current[SNAG_AUTH_REVISION_MAX + 1u];
            direct_covered = managed_subscription_auth_current(app, current) &&
                !strcmp(auth_revision, current);
        }
        if (app->session.context_recovery_seq && !direct_covered)
            detail = "released recovery history is unavailable";
#ifdef __linux__
        if (!detail && app->session.context_recovery_seq &&
            !managed_cold_files(&app->session, (snag_file_info[3]){0}))
            detail = "released recovery files changed";
#endif
    }
    if (!detail) {
        proof = json_pack("{s:s,s:s,s:O,s:b}", "id", ui->view_request,
            "status", "prepared", "watermark",
            json_object_get(ui->frontend_message, "watermark"), "direct_covered", direct_covered);
        if (proof) {
            int anchor;
            if (ui->managed_peer_startup) {
                anchor = json_object_set(proof, "startup", ui->managed_peer_startup);
            } else {
                anchor = json_object_set_new(proof, "initial_seq",
                    json_integer((json_int_t)app->managed_original_input_sequence));
                if (!anchor) {
                    anchor = json_object_set_new(proof, "initial_request_id",
                        json_string(app->managed_original_input_request));
                }
            }
            if (anchor) {
                json_decref(proof);
                proof = NULL;
            }
        }
        if (!proof) detail = "shutdown proof could not be allocated";
        if (proof && direct_covered && auth_revision[0] &&
            json_object_set_new(proof, "auth_revision",
                json_string(auth_revision)) < 0) {
            json_decref(proof);
            proof = NULL;
            detail = "shutdown proof could not be allocated";
        }
    }
    int prepared = 0;
    /* The presenter must be free to process a detach before checking the
     * exact generation and receipt and sealing its relay. */
    snag_ui_view_admission_release(ui);
    if (!detail && atomic_load(&pending_shutdown_signal)) detail = "owner is not fully idle";
    if (!detail) {
        prepared = snag_ui_prepare_shutdown(ui, ui->input_attachment, proof);
        if (prepared == 0) detail = "presentation has pending input or drafts";
    }
    if (prepared == 1) {
        app->shutdown_prepared = true;
    }
    int rc = prepared == 1 ? 0 : snag_ui_view_result(ui, ui->view_request, "rejected", 0u,
        detail ? detail : "shutdown preparation unavailable");
    json_decref(proof);
    /* A sealed owner stays alive for passive receipt recovery until the host
     * performs the ordinary supervised drain. */
    return rc < 0 ? -1 : 0;
}

static bool
snapshot_ready_covered(const struct app_state *app)
{
    return app->protected_turn.enabled && !app->managed_subscription_protection_failed &&
        app->protected_turn.covered_turns == protected_interval_turns(app);
}

static bool
snapshot_ready_room(const struct app_state *app)
{
#if defined(__linux__)
    if (app->managed_irc_v2)
        return snag_irc_custody_run_current(app->irc_custody, app->irc) &&
            snag_irc_custody_live(app->irc_custody, app->irc);
#else
    (void)app;
#endif
    return true;
}

static bool
update_room_delivery_pending(const struct app_state *app)
{
    return app->managed_irc_v2 && (app->irc_tool_sends ||
        json_object_size(app->irc_tool_unsettled) || app->irc_tool_delivery_unknown);
}

static bool
update_interrupt_sources_current(struct app_state *app)
{
    return snag_app_typed_subscription(app) ? managed_typed_subscription_current(app) :
        managed_gateway_key_current(snag_config_provider(app->config, app->config->provider));
}

static const char *
update_goal_pause_target(const struct app_state *app, uint64_t *revision)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    if (!ui->update_goal_pause_access || !app->update_goal_natural_close || session->active_turn ||
        !ui->goal_policy.enabled || !app->goal_armed || !snag_app_scoped_goal_armed(app) ||
        snag_ui_session_attachment(ui) || snag_ui_session_pending(ui) ||
        snag_ui_session_releasing(ui) || snag_ui_active_goal_count(session) != 1u)
        return NULL;

    const char *id;
    const json_t *goal;
    json_object_foreach(session->goals, id, goal) {
        if (json_integer_value(json_object_get(goal, "status")) != SNAG_GOAL_ACTIVE) continue;
        const json_t *account = snag_goal_account(session, id);
        return json_is_object(account) && !snag_goal_limit(account) &&
            snag_json_integer_u64(goal, "revision", revision) == 0 && *revision ? id : NULL;
    }
    return NULL;
}

static int
update_interrupt_action(struct app_state *app, bool active_pump)
{
    struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    const struct snag_protected_turn *proof = &app->protected_turn.turn;
    json_t *request = ui->frontend_message;
    const char *turn = snag_json_string(request, "turn_id");
    const char *current = session->active_turn ? session->active_turn_id : "";
    bool goal_pause_proof = json_is_true(json_object_get(request, "goal_pause_proof"));
    uint64_t generation, revision;
    const char *refusal = NULL;
    bool cancel = false;
    json_t *result = NULL;
    if (!turn || strcmp(turn, current) ||
        strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        snag_json_integer_u64(request, "generation", &generation) < 0 || !generation ||
        snag_json_integer_u64(request, "goal_set_revision", &revision) < 0 ||
        revision != ui->goal_set_revision || (!*turn && !snag_ui_active_goal_count(session))) {
        refusal = "update interruption target changed";
    } else if (app->shutdown_prepared || app->input_closed || app->interrupt_requested ||
        app->automatic_work_held || app->managed_startup_held || app->managed_startup_dispatch ||
        app->managed_initial_sha256 ||
        app->recovery_wait || app->control_requested || app->applying_controls ||
        app->model_switch_requested || app->steering_requested || app->yield_requested ||
        app->pager || app->attaching || app->transfer || app->transfer_waiting ||
        app->queue_edit_id[0] || app->draft_content || session->pending_log ||
        session->snapshot_read_only || session->delete_requested ||
        session->append_rollback_pending || session->pending_input || session->pending_controls ||
        session->started_controls || session->pending_steering_count ||
        session->active_compact_id[0] || session->cancel_requested || session->policy_stopped ||
        session->last_turn_failed || session->pending_queue_count || session->timer_id[0] ||
        json_object_size(session->timers) || json_array_size(session->download_queue) ||
        app->irc_urgent.len || app->irc_background.len || app->irc_background_refs.len ||
        snag_app_irc_private_busy(app) || update_room_delivery_pending(app) ||
        snag_tools_pinned_busy() ||
        snag_app_goal_policy_pending(app) || !snapshot_ready_room(app) ||
        !app->protected_turn.enabled || app->managed_subscription_protection_failed ||
        proof->unknown_process_outcome ||
        (session->active_turn
            ? !active_pump || !proof->sampled || strcmp(proof->turn, current) ||
                (*current && !strcmp(app->irc_tool_queued_turn, current)) ||
                (!app->provider_active && !app->protected_turn.checked_dispatches) ||
                app->protected_turn.covered_turns + 1u != session->turn_count
            : app->provider_active || app->provider_request_ready || app->tool_waiting ||
                app->tool_active || session->pending_call_count || session->process_count ||
                !snapshot_ready_covered(app)) ||
        !update_interrupt_sources_current(app)) {
        refusal = "update interruption is not eligible";
    } else {
        result = json_copy(request);
        if (!result ||
            json_object_set_new(result, "type", json_string("update_interrupt_accepted")) < 0 ||
            (goal_pause_proof &&
                json_object_set_new(result, "goal_pause_proof", json_null()) < 0)) {
            refusal = "update interruption unavailable";
        } else if (atomic_load(&pending_shutdown_signal) || snag_ui_leaving(ui) ||
            snag_ui_interrupt_pending(ui) || snag_ui_yield_pending(ui) ||
            generation != snag_ui_update_drain_generation(ui)) {
            refusal = "update interruption reservation or owner changed";
        } else {
            /* The owner pump admits the exact scope at the lease check. A
             * disconnect or lost acknowledgement cannot undo durable intent. */
            char error[256] = {0};
            app->update_interrupt_generation = generation;
            app->update_interrupt_verified.next_seq = 0u;
            char goal_id[SNAG_ID_HEX_LEN + 1u] = {0};
            uint64_t goal_revision = 0u, policy = ui->goal_policy.generation;
            if (goal_pause_proof) {
                const char *id = update_goal_pause_target(app, &goal_revision);
                if (id) (void)snag_strcpy(goal_id, sizeof(goal_id), id);
            }
            if (snag_app_goal_pause(app, "turn_stopped", error, sizeof(error)) < 0 ||
                snag_ui_active_goal_count(session)) {
                refusal = "update goal pause did not complete";
            } else if (*turn) {
                struct snag_app_admission admission = {0};
                (void)commit_event_with_request(app, "turn_cancel_requested",
                    json_pack("{s:s}", "turn_id", turn), NULL, 0u, &admission,
                    error, sizeof(error));
                cancel = admission.committed;
                if (!cancel) refusal = "update cancellation did not commit";
            } else if (goal_id[0] && revision < ui->goal_set_revision &&
                ui->goal_set_revision < session->next_seq && !session->append_rollback_pending &&
                generation == snag_ui_update_drain_generation(ui) && snapshot_ready_covered(app)) {
                /* The goal directory revision tracks the pause event, while
                 * checkpoint upkeep may have advanced the journal watermark. */
                json_t *paused = json_pack("{s:s,s:I,s:I,s:I,s:{s:I,s:I,s:s}}",
                    "goal_id", goal_id, "revision", (json_int_t)goal_revision,
                    "policy_generation", (json_int_t)policy,
                    "seq", (json_int_t)ui->goal_set_revision,
                    "watermark", "seq", (json_int_t)(session->next_seq - 1u),
                    "end", (json_int_t)session->log_end, "sha256", session->prev_sha256);
                if (paused) (void)json_object_set_new(result, "goal_pause_proof", paused);
            }
            if (cancel) app->interrupt_requested = SNAG_INTERRUPT_CANCEL_PENDING;
        }
    }
    if (refusal) {
        json_decref(result);
        result = json_pack("{s:s,s:s}", "type", "error", "message", refusal);
    }
    int rc = result ? snag_ui_view_read_result(ui, result) : -1;
    json_decref(result);
    ui->input_received_ms = 0u;
    return cancel ? 2 : rc;
}

static bool
update_interrupt_prefix_covered(struct app_state *app)
{
    const struct snag_session *session = &app->session;
    struct snag_journal_cursor *verified = &app->update_interrupt_verified;
    snag_file_info before, named;
    if (snag_fstat(session->log_fd, &before) < 0 ||
        snag_lstat_at(session->dir_fd, "journal.bin", &named) < 0 ||
        !snag_file_unchanged(&before, &named) || before.st_size != session->log_end)
        return false;
    if (verified->next_seq == session->next_seq && verified->offset == session->log_end &&
        !strcmp(verified->prev_sha256, session->prev_sha256) &&
        snag_file_unchanged(&app->update_interrupt_journal, &before))
        return true;
    const struct snag_wire_secrets *chat_masks = NULL;
    if (snag_app_typed_subscription(app)) {
        uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
        chat_masks = snag_app_managed_chat_secrets(app, deadline);
        if (!chat_masks) return false;
    }
    if (!prepare_shutdown_prefix_covered(app, chat_masks) ||
        snag_lstat_at(session->dir_fd, "journal.bin", &named) < 0 ||
        !snag_file_unchanged(&before, &named))
        return false;
    app->update_interrupt_journal = before;
    verified->next_seq = session->next_seq;
    verified->offset = session->log_end;
    memcpy(verified->prev_sha256, session->prev_sha256, sizeof(verified->prev_sha256));
    return true;
}

static const char *
snapshot_ready_refusal(struct app_state *app)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    const json_t *bound = json_object_get(request, "watermark");
    const json_t *goals = json_object_get(request, "goal_set_revision");
    const char *hash = snag_json_string(bound, "sha256");
    uint64_t generation = snag_ui_update_drain_generation(ui);
    bool update_interrupted = generation && generation == app->update_interrupt_generation;
    if (!app->managed_owner || !ui->snapshot_ready_access || app->managed_initial_sha256 ||
        !ui->submit_direct || !snag_app_model_enabled(app) || app->shutdown_prepared ||
        (goals && (!session->goal_work_enabled ||
            ui->goal_policy.phase == SNAG_GOAL_POLICY_ABSENT)))
        return "unavailable";
    if (!owner_idle(app, false) || (app->interrupt_requested &&
            !(update_interrupted && app->interrupt_requested == SNAG_INTERRUPT_CANCEL_CLOSED)) ||
        app->recovery_wait ||
        app->managed_startup_held || app->managed_startup_dispatch ||
        snag_app_owner_activation_held(app) || snag_app_goal_policy_pending(app) ||
        atomic_load(&pending_shutdown_signal) || session->cancel_requested ||
        session->active_compact_id[0] ||
        session->last_turn_failed || session->policy_stopped || session->response_open ||
        session->pending_queue_count || session->pending_steering_count ||
        session->pending_call_count || session->process_count || session->timer_id[0] ||
        json_object_size(session->timers) || (!goals && json_object_size(session->goals)) ||
        app->queue_edit_id[0] || app->draft_content || app->attaching || app->transfer ||
        app->tool_active || app->provider_request_ready ||
        (snag_ui_update_draining(ui) &&
            (app->irc_background_refs.len || app->irc_summary ||
                update_room_delivery_pending(app) || json_array_size(session->download_queue) ||
                snag_tools_pinned_busy())))
        return "busy";
    if (!snapshot_ready_room(app)) return "unavailable";
    if ((app->managed_irc_v2 || app->managed_resume || snag_ui_update_draining(ui)) &&
        (!snapshot_ready_covered(app) || app->protected_turn.turn.compact[0] ||
            !prepare_shutdown_binary_settled(session)))
        return "unavailable";
#if defined(__linux__)
    snag_file_info config;
    if (ui->context_recovery &&
        (!managed_cold_files(session, (snag_file_info[3]){0}) ||
            snag_lstat(app->config->source_path, &config) < 0 ||
            !snag_file_unchanged(&app->update_resume_config, &config)))
        return "unavailable";
#endif
    if (strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        (uint64_t)json_integer_value(json_object_get(bound, "seq")) != session->next_seq - 1u ||
        json_integer_value(json_object_get(bound, "end")) != session->log_end ||
        !hash || strcmp(hash, session->prev_sha256) ||
        (goals && (!json_object_size(session->goals) ||
            (uint64_t)json_integer_value(goals) != ui->goal_set_revision)))
        return "conflict";
    if (update_interrupted && (!update_interrupt_sources_current(app) ||
            !update_interrupt_prefix_covered(app) || !update_interrupt_sources_current(app) ||
            !snapshot_ready_room(app) ||
            atomic_load(&pending_shutdown_signal) || snag_ui_leaving(ui) ||
            snag_ui_interrupt_pending(ui) || generation != snag_ui_update_drain_generation(ui) ||
            !prepare_shutdown_binary_settled(session)))
        return "unavailable";
    return NULL;
}

static size_t
queue_after(const struct snag_session *session, uint64_t after)
{
    size_t first = 0u, end = session->pending_queue_count;
    while (first < end) {
        size_t mid = first + (end - first) / 2u;
        if (session->pending_queue[mid].seq <= after)
            first = mid + 1u;
        else
            end = mid;
    }
    return first;
}

static bool
queue_view_scope(const struct app_state *app, const json_t *request)
{
    return app->ui.queue_access && !app->session.append_rollback_pending &&
        !strcmp(snag_json_string(request, "session"), app->session.id) &&
        !strcmp(snag_json_string(request, "instance"), app->ui.view_instance);
}

static bool
queue_view_protected(const struct app_state *app, uint64_t deadline)
{
    return app->protected_turn.enabled &&
        (!app->managed_subscription_primary ||
            (!app->provider_active && !app->session.response_open)) &&
        checked_direct_literals(&app->protected_turn.secrets, deadline);
}

static bool
queue_view_editable(const struct app_state *app, const struct snag_queued_turn *queued)
{
    return !queued->content && !queued->read_only && !snag_prompt_command(queued->text) &&
        strcmp(app->queue_edit_id, queued->queue_id);
}

static int
view_queue_read(struct app_state *app)
{
    const struct snag_session *session = &app->session;
    const json_t *request = app->ui.frontend_message;
    uint64_t after = (uint64_t)json_integer_value(json_object_get(request, "after"));
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    json_t *entries = NULL, *result = NULL;
    struct snag_binary_anchor boundary;
    if (!queue_view_scope(app, request) || after >= session->next_seq ||
        snag_session_binary_checkpoint_capture(session, &boundary, NULL, NULL, NULL, 0u) < 0 ||
        boundary.next_seq != session->next_seq || boundary.end != (uint64_t)session->log_end)
        goto done;
    entries = json_array();
    if (!entries) goto done;
    size_t i = queue_after(session, after), bytes = 0u;
    bool protection = queue_view_protected(app, deadline);
    for (; i < session->pending_queue_count && json_array_size(entries) < 64u; ++i) {
        const struct snag_queued_turn *queued = &session->pending_queue[i];
        struct snag_binary_checkpoint_queue_source source;
        if (snag_session_queue_source(session, i, &source) < 0) goto done;
        struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
        size_t length = strlen(queued->text);
        bool protected = protection && !queued->content &&
            snag_vm_terminal_preview(&preview, queued->text, length,
                &app->protected_turn.secrets.wire, deadline) == 0;
        bool editable = protected && queue_view_editable(app, queued) &&
            preview.len == length && !memcmp(preview.data, queued->text, length);
        if (protected && preview.len > SNAG_MAX_QUEUED_TEXT - bytes) {
            snag_buf_free(&preview);
            break;
        }
        json_t *text = protected ?
            json_stringn(preview.data ? (const char *)preview.data : "", preview.len) : json_null();
        if (protected) bytes += preview.len;
        snag_buf_free(&preview);
        if (!text) goto done;
        json_t *row = json_pack("{s:s,s:I,s:I,s:o,s:b}", "queue_id", queued->queue_id,
            "queue_seq", (json_int_t)source.creation, "text_seq", (json_int_t)source.text,
            "text", text, "editable", editable);
        if (!row || json_array_append_new(entries, row) < 0) goto done;
    }
    result = json_pack("{s:s,s:s,s:s,s:s,s:{s:I,s:I,s:s},s:b,s:O,s:b}",
        "type", "queue_page", "status", "ok", "session", session->id,
        "instance", app->ui.view_instance, "watermark", "seq", (json_int_t)(session->next_seq - 1u),
        "end", (json_int_t)session->log_end, "sha256", session->prev_sha256,
        "armed", session->queue_armed, "entries", entries,
        "more", i < session->pending_queue_count);
done:
    json_decref(entries);
    if (!result) result = json_pack("{s:s,s:s}", "type", "queue_page", "status", "unavailable");
    if (!result) return -1;
    int rc = snag_ui_view_read_result(&app->ui, result);
    json_decref(result);
    return rc;
}

static int
view_queue_mutate(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    const json_t *request = ui->frontend_message;
    struct snag_session *session = &app->session;
    if (snag_ui_view_admission_acquire(ui, ui->input_attachment) < 0)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, "conflict");
    const char *status = "rejected", *reason = "conflict";
    const char *id = snag_json_string(request, "queue_id");
    uint64_t creation = (uint64_t)json_integer_value(json_object_get(request, "queue_seq"));
    uint64_t revision = (uint64_t)json_integer_value(json_object_get(request, "text_seq"));
    size_t i = queue_after(session, creation - 1u);
    struct snag_binary_checkpoint_queue_source source;
    uint64_t seq = 0u;
    char error[128];
    if (!queue_view_scope(app, request) || app->managed_initial_sha256 || app->shutdown_prepared) {
        reason = "unavailable";
    } else if (i == session->pending_queue_count ||
        strcmp(session->pending_queue[i].queue_id, id)) {
        reason = "missing";
    } else if (snag_session_queue_source(session, i, &source) < 0) {
        reason = "unavailable";
    } else if (creation == source.creation && revision == source.text &&
        strcmp(app->queue_edit_id, id)) {
        const struct snag_queued_turn *queued = &session->pending_queue[i];
        bool edit = snag_string_in(snag_json_string(request, "action"), "edit");
        uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
        reason = "unavailable";
        if (!edit || (queue_view_editable(app, queued) && queue_view_protected(app, deadline) &&
                protected_literal_unchanged(
                    &app->protected_turn.secrets, queued->text, deadline))) {
            const char *event = edit ? "future_turn_edited" : "future_turn_cancelled";
            json_t *data = edit ? json_pack("{s:s,s:s,s:b,s:b}", "queue_id", id,
                "text", snag_json_string(request, "text"), "read_only", 0,
                "armed", session->queue_armed) :
                json_pack("{s:[s],s:s}", "queue_ids", id, "reason", "user");
            if (data) {
                uint64_t failures = session->write_failures;
                json_t *retained = json_incref(data);
                if (snag_session_commit(session, event, data, &seq, error, sizeof(error)) == 0) {
                    status = "committed";
                    reason = event;
                    if (app->protected_turn.enabled &&
                        snag_protected_turn_event(&app->protected_turn.turn, seq, event,
                            retained) < 0)
                        protected_turn_hold(app);
                } else if (session->write_failures != failures || errno == ESTALE) {
                    status = reason = "unknown";
                    seq = 0u;
                }
                json_decref(retained);
            }
        }
    }
    snag_ui_view_admission_release(ui);
    int rc = snag_ui_view_result(ui, ui->view_request, status, seq, reason);
    if (!strcmp(status, "unknown")) snag_app_hold_work(app);
    if (rc < 0 || !seq) return rc;
    return snag_app_publish_view_state(app) < 0 ||
        present_committed_event(app, reason, seq, error, sizeof(error)) < 0 ? -1 : 0;
}

static int
view_goal_field(struct app_state *app)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    const char *id = snag_json_string(request, "goal_id");
    const char *field = snag_json_string(request, "field");
    const json_t *goal = snag_goal_find(session, id);
    const char *value = snag_json_string(goal, !strcmp(field, "objective") ? "prompt" : field);
    if (value && (!*value || (!strcmp(field, "wait_for") &&
            !strcmp(value, "unspecified (older goal record)"))))
        value = NULL;
    const char *status = "ok";
    const struct snag_secret_set *protection = &app->protected_turn.secrets;
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    if (strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        (uint64_t)json_integer_value(json_object_get(request, "goal_set_revision")) !=
            ui->goal_set_revision)
        status = "conflict";
    else if (!app->managed_owner || ui->goal_policy.phase == SNAG_GOAL_POLICY_ABSENT ||
        app->provider_active || session->response_open || !app->protected_turn.enabled ||
        !checked_direct_literals(protection, deadline) ||
        (value && !protected_literal_unchanged(protection, value, deadline)))
        status = "unavailable";
    else if (!goal)
        status = "missing";
    else if (!snag_goal_in_context_interval(session, goal))
        status = "unavailable";

    json_t *result = json_pack("{s:s,s:s,s:s,s:s,s:I}", "type", "goal_field", "status", status,
        "session", session->id, "instance", ui->view_instance,
        "goal_set_revision", (json_int_t)ui->goal_set_revision);
    if (!result || (!strcmp(status, "ok") &&
            (snag_json_set_new(result, "goal_id", json_string(id)) < 0 ||
                snag_json_set_new(result, "field", json_string(field)) < 0 ||
                snag_json_set_new(result, "value",
                    value ? json_string(value) : json_null()) < 0))) {
        json_decref(result);
        return -1;
    }
    int rc = snag_ui_view_read_result(&app->ui, result);
    json_decref(result);
    return rc;
}

static int
snapshot_ready_action(struct app_state *app)
{
    const char *status = snapshot_ready_refusal(app);
    const json_t *request = app->ui.frontend_message;
    json_t *result = status
        ? json_pack("{s:s,s:s}", "type", "snapshot_ready", "status", status)
        : json_pack("{s:s,s:s,s:s,s:s,s:O}", "type", "snapshot_ready", "status", "ok",
              "session", app->session.id, "instance", app->ui.view_instance,
              "watermark", json_object_get(request, "watermark"));
    json_t *goals = json_object_get(request, "goal_set_revision");
    if (!result || (!status && goals && json_object_set(result, "goal_set_revision", goals) < 0)) {
        json_decref(result);
        return -1;
    }
    int rc = snag_ui_view_read_result(&app->ui, result);
    json_decref(result);
    return rc;
}
#else
static int
prepare_shutdown_action(struct app_state *app)
{
    return snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u,
        "shutdown preparation unavailable");
}

static int
snapshot_ready_action(struct app_state *app)
{
    (void)app;
    return snag_errno(ENOTSUP);
}
#endif

static bool
protected_direct_available(struct app_state *app)
{
#if SNAJPAGENT_VM
    const struct snag_session *session = &app->session;
    bool clean = app->direct_history.armed && !app->direct_history.ineligible &&
        app->direct_history.covered_turns == session->turn_count &&
        direct_protection_sources(app, next_provider(app), UINT64_MAX, false);
    bool rich = app->protected_turn.enabled && app->protected_turn.rich &&
        app->protected_turn.covered_turns == session->turn_count &&
        session->committed_end <= session->log_end && !session->append_rollback_pending;
    return app->managed_primary_selection && app->managed_config_sha256 &&
        !app->managed_initial_sha256 && !app->settings_write_uncertain && app->ui.submit_direct &&
        session->turn_count && (clean || rich) && owner_idle(app, app->managed_resume) &&
        (!app->managed_subscription_primary ||
            managed_subscription_account_valid(app, &app->config->providers[1], NULL, 0u));
#else
    (void)app;
    return false;
#endif
}

#if SNAJPAGENT_VM
static void
refresh_protected_direct(struct app_state *app)
{
    bool available = protected_direct_available(app);
    if (app->ui.protected_direct == available) return;
    app->ui.protected_direct = available;
    app->ui.view_state_seq = UINT64_MAX;
}
#endif

static bool
fork_resume_input(const struct app_state *app)
{
#if SNAJPAGENT_VM
    return app->managed_resume && app->session.fork && app->direct_history.armed &&
        !app->direct_history.ineligible && app->managed_resume_hold_seq == app->session.next_seq;
#else
    (void)app;
    return false;
#endif
}

static const char *
direct_input_refusal(struct app_state *app, bool submit_origin)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    const json_t *bound = json_object_get(request, "watermark");
    const char *hash = snag_json_string(bound, "sha256");
    const char *protected_revision =
        snag_json_string(request, "protected_direct_revision");
    if (!ui->submit_direct || app->managed_initial_sha256 || snag_app_room_work_held(app) ||
        snag_ui_update_draining(ui) || snag_app_goal_policy_pending(app) ||
        !snag_app_model_enabled(app))
        return "direct submission unavailable";
    bool resume_guard = app->managed_resume && protected_revision;
#if SNAJPAGENT_VM
    resume_guard |= app->managed_resume && app->member_resume_held &&
        app->protected_turn.enabled && submit_origin;
    if (session->fork && (managed_resume_string(session->fork, "operation", ui->view_request) ||
            managed_resume_string(session->fork, "request_id", ui->view_request)))
        return "direct submission reuses a fork identity";
#endif
    resume_guard |= submit_origin && fork_resume_input(app);
    bool timer_blocks_direct = false;
    if (session->timer_id[0]) {
        uint64_t now = snag_time_ms();
        timer_blocks_direct = !now || session->timer_due_ms <= now ||
            session->timer_due_ms > INT64_MAX;
    }
    if (!owner_idle(app, resume_guard) ||
        (app->interrupt_requested &&
            (app->interrupt_requested != SNAG_INTERRUPT_CANCEL_CLOSED ||
                atomic_load(&pending_shutdown_signal))) ||
        app->recovery_wait || session->policy_stopped ||
        session->response_open ||
        session->pending_queue_count || session->pending_steering_count ||
        session->pending_call_count || session->process_count || timer_blocks_direct ||
        app->queue_edit_id[0] || app->draft_content || snag_ui_active_goal_count(session))
        return "owner is busy";
    if (strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        (uint64_t)json_integer_value(json_object_get(request, "generation")) !=
            ui->input_attachment ||
        (uint64_t)json_integer_value(json_object_get(bound, "seq")) != session->next_seq - 1u ||
        json_integer_value(json_object_get(bound, "end")) != session->log_end ||
        !hash || strcmp(hash, session->prev_sha256))
        return "stale direct input frontier";
    if (protected_revision) {
        char revision[SNAG_SHA256_HEX_LEN + 1u];
        snag_ui_settings_revision(ui, session, revision);
        if (!submit_origin || !protected_direct_available(app) ||
            strcmp(protected_revision, revision))
            return "protected direct observation is stale";
    }
    return NULL;
}

static int
admit_direct_input(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    const char *text = snag_json_string(ui->frontend_message, "text");
    json_t *data = snag_app_input_received_data(app, text, false, false);
    if (!data) return snag_ui_view_result(ui, ui->view_request, "rejected", 0u,
        "direct input could not be staged") < 0 ? 6 : 0;
    char error[256] = {0};
    struct snag_app_admission admission = {0};
    bool fork_hold = fork_resume_input(app);
    int rc = commit_event_with_request(app, "input_received", data, ui->view_request,
        ui->input_attachment, &admission, error, sizeof(error));
    if (!admission.committed) {
        if (admission.attempted) snag_app_hold_work(app);
        return snag_ui_view_result(ui, ui->view_request,
            admission.attempted ? "unknown" : "rejected", 0u,
            admission.attempted ? "direct input admission uncertain" :
            error[0] ? error : "direct input could not be staged") < 0 ? 6 : 0;
    }
    if (rc < 0) return 3;
    bool member_hold = app->member_resume_held && app->automatic_work_held;
    if (member_hold || fork_hold || (app->managed_resume &&
            json_object_get(ui->frontend_message, "protected_direct_revision")))
        app->automatic_work_held = false;
    app->compaction_failures = 0u;
    app->compaction_bounded = false;
    rc = run_tracked_turn(app, snag_json_string(app->session.pending_input, "text"),
        NULL, false, false, NULL, false);
    if (member_hold) app->automatic_work_held = true;
    if ((rc == 0 || rc == SNAG_APP_INPUT_READY) && snag_app_scoped_goal_armed(app) &&
        app->goal_armed)
        rc = run_ready_chains(app);
    return rc;
}

static json_t *
primary_selection_proof(const struct snag_ui *ui, const struct snag_session *session,
    uint64_t seq)
{
    char revision[SNAG_SHA256_HEX_LEN + 1u];
    snag_ui_settings_revision(ui, session, revision);
    return json_pack("{s:s,s:s,s:b,s:I,s:s,s:s,s:{s:I,s:I,s:s},s:{s:s,s:s,s:s}}",
        "id", ui->view_request, "status", "committed", "changed", seq != 0u,
        "seq", (json_int_t)seq, "event", seq ? "model_selection_changed" : "",
        "settings_revision", revision, "boundary", "seq", (json_int_t)(session->next_seq - 1u),
        "end", (json_int_t)session->log_end, "sha256", session->prev_sha256,
        "applied", "provider", session->default_provider, "model", session->default_model,
        "effort", session->default_effort);
}

static bool
provider_model_is_alias(const struct snag_provider_config *provider, const char *model)
{
    if (!provider || !model) return false;
    for (size_t i = 0u; i < provider->model_count; ++i)
        if (!strcmp(provider->models[i].name, model)) return true;
    return false;
}

struct primary_selection_result {
    const char *status, *detail;
    char error[256];
    uint64_t seq;
    bool accepted;
    bool revoke_tail;
};

/* The caller holds the originating attachment through the final idle check and
 * append. A failed append can close the local passive-read flag under that
 * lease; notification waits until the caller releases it. */
static bool
primary_selection_admitted(struct app_state *app, const char *provider_name, const char *model,
    const char *effort, struct primary_selection_result *result)
{
    const struct snag_provider_config *provider = snag_config_provider(app->config, provider_name);
    const struct snag_model_cache *capacity_cache =
        app->settings_catalog_current ? &app->model_cache : NULL;
    const struct snag_model_cache *allowed_cache =
        app->managed_primary_selection || app->managed_fixed_primary_selection ?
        NULL : capacity_cache;
    struct snag_context_choice choice = {app->session.context_mode, app->session.context_tokens};
    struct snag_model_capacity capacity;

    *result = (struct primary_selection_result){.status = "rejected"};
    if (app->managed_config_sha256 && !app->managed_primary_selection &&
        !app->managed_fixed_primary_selection) {
        result->detail = "managed provider settings are fixed";
    } else if (app->managed_initial_sha256) {
        result->detail = "initial input is held";
    } else if (app->settings_write_uncertain) {
        result->detail = "previous primary selection requires fresh recovery";
    } else if (!primary_selection_idle(app) ||
        (app->managed_fixed_primary_selection && app->managed_startup_held)) {
        result->detail = "owner is busy";
    } else if (app->managed_fixed_primary_selection &&
        !managed_fixed_primary_pair(app, provider, model, effort)) {
        result->detail = "primary selection target unavailable";
    } else if (!provider ||
        (app->managed_primary_selection && provider_model_is_alias(provider, model)) ||
        !snag_model_primary_allowed(allowed_cache, app->config, provider,
            snag_provider_catalog_protocol(provider), model, effort)) {
        result->detail = "primary selection target unavailable";
    } else if (app->managed_primary_selection &&
        snag_auth_config_check(provider, result->error, sizeof(result->error)) < 0) {
        result->detail = result->error;
#if SNAJPAGENT_VM
    } else if (app->managed_subscription_primary &&
        !managed_subscription_account_valid(
            app, provider, result->error, sizeof(result->error))) {
        result->detail = result->error;
    } else if (app->managed_fixed_primary_selection && !managed_typed_subscription_current(app)) {
        result->detail = "subscription enrollment is unavailable or changed";
#endif
    } else if (snag_model_capacity_resolve(capacity_cache, app->config, provider, model,
            snag_provider_catalog_protocol(provider), &choice, &capacity, result->error,
            sizeof(result->error)) < 0) {
        result->detail = result->error;
    }
    return result->detail == NULL;
}

static void
primary_selection_commit(struct app_state *app, const char *provider_name, const char *model,
    const char *effort, struct primary_selection_result *result)
{
    struct snag_session *session = &app->session;
    if (model_selection_matches(session, provider_name, model, effort)) {
        result->accepted = true;
    } else {
        json_t *data = model_selection_event(session, provider_name, model, effort);
        uint64_t failures = session->write_failures;
        if (!data) {
            result->detail = "primary selection could not be staged";
        } else if (snag_session_commit(session, "model_selection_changed", data, &result->seq,
                result->error, sizeof(result->error)) < 0) {
            result->detail = result->error;
            if (session->write_failures != failures || errno == ESTALE) {
                /* This append may exist without an attributable live result. */
                app->settings_write_uncertain = true;
                result->status = "unknown";
#if SNAJPAGENT_VM
                managed_subscription_protection_lost(app);
                snag_ui_direct_tail_close(&app->ui);
                result->revoke_tail = true;
#endif
            }
        } else {
            result->accepted = true;
        }
    }
}

static int
primary_selection_present(struct app_state *app, uint64_t seq)
{
    if (!seq) return 0;
    char error[256] = {0};
    app->prompt_context.valid = false;
    snag_app_voice_event(app, "model_selection_changed", NULL);
    if (snag_app_publish_view_state(app) < 0 ||
        present_committed_event(app, "model_selection_changed", seq, error, sizeof(error)) < 0)
        return -1;
    return set_input_prompt(app, false);
}

static bool
primary_selection_request_current(const struct snag_ui *ui, const struct snag_session *session,
    const json_t *request)
{
    char revision[SNAG_SHA256_HEX_LEN + 1u];
    snag_ui_settings_revision(ui, session, revision);
    return !strcmp(snag_json_string(request, "session"), session->id) &&
        !strcmp(snag_json_string(request, "instance"), ui->view_instance) &&
        !strcmp(snag_json_string(request, "expected_settings_revision"), revision);
}

static int
select_primary(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    const json_t *request = ui->frontend_message;
    struct snag_session *session = &app->session;
    const char *provider_name = snag_json_string(request, "provider");
    const char *model = snag_json_string(request, "model");
    const char *effort = snag_json_string(request, "effort");
    uint64_t generation = ui->input_attachment;
    if (snag_ui_view_admission_acquire(ui, generation) < 0) {
        return snag_ui_view_result(
            ui, ui->view_request, "rejected", 0u, "originating controller detached");
    }

    struct primary_selection_result result = {.status = "rejected"};
    json_t *proof = NULL;
    if (!primary_selection_request_current(ui, session, request)) {
        result.detail = "stale primary settings observation";
    } else if (primary_selection_admitted(app, provider_name, model, effort, &result)) {
#if SNAJPAGENT_VM
        if (app->managed_fixed_primary_selection && app->managed_direct &&
            !model_selection_matches(session, provider_name, model, effort)) {
            char enrollment[SNAG_AUTH_REVISION_MAX + 1u];
            char current[SNAG_AUTH_REVISION_MAX + 1u];
            /* Catalog I/O must let the original controller detach or rebind. */
            snag_ui_view_admission_release(ui);
            bool offered = managed_direct_selection_available(app, model, effort, enrollment,
                result.error, sizeof(result.error));
            if (snag_ui_view_admission_acquire(ui, generation) < 0) {
                return snag_ui_view_result(
                    ui, ui->view_request, "rejected", 0u, "originating controller detached");
            }
            if (!offered) {
                result.detail = result.error;
            } else if (!primary_selection_request_current(ui, session, request)) {
                result.detail = "stale primary settings observation";
            } else if (primary_selection_admitted(app, provider_name, model, effort, &result) &&
                (!managed_direct_credential_current(app, NULL, current) ||
                    strcmp(enrollment, current))) {
                result.detail = "subscription enrollment is unavailable or changed";
            }
        }
#endif
        if (!result.detail) {
            primary_selection_commit(app, provider_name, model, effort, &result);
            if (result.accepted) proof = primary_selection_proof(ui, session, result.seq);
        }
    }
    snag_ui_view_admission_release(ui);
#if SNAJPAGENT_VM
    int publish_rc = 0;
    if (result.revoke_tail) {
        revoke_direct_tail(app);
        publish_rc = snag_app_publish_view_state(app);
    }
#else
    int publish_rc = 0;
#endif

    int rc = proof ? snag_ui_view_control_result(ui, proof) :
        snag_ui_view_result(ui, ui->view_request, result.detail ? result.status : "unknown", 0u,
            result.detail ? result.detail : "could not retain primary selection proof");
    json_decref(proof);
    return rc < 0 || publish_rc < 0 ? -1 : primary_selection_present(app, result.seq);
}

static int
managed_primary_command(
    struct app_state *app, const char *source, const char *command,
    bool *prompt_ready, bool *handled)
{
    *handled = true;
    *prompt_ready = false;
    const char *value = command + 6u;
    while (isspace((unsigned char)*value)) ++value;
    if (!app->ui.input_echoed &&
        snag_ui_submitted(&app->ui, app->ui.label, source, true) < 0)
        return -1;
    char *copy = snag_strdup_checked(value, SNAG_CONFIG_PATH_MAX);
    if (!copy) return app_error(app, "model selector is too long") < 0 ? 3 : 0;
    char *selector = trim_selector_part(copy);
    struct snag_context_choice choice;
    char ignored[256] = {0};
    bool save = strip_model_save_suffix(selector);
    int context = save ? 0 :
        snag_model_context_suffix(selector, &choice, ignored, sizeof(ignored));
    char *parts[3];
    int split = !save && context == 0 ? snag_model_split_selector(selector, parts) : 0;
    bool exact = split == 3;
    for (size_t i = 0u; exact && i < 3u; ++i) {
        parts[i] = trim_selector_part(parts[i]);
        exact = parts[i][0] != '\0';
    }
    if (!exact) {
        int rc = change_model(app, value, false);
        free(copy);
        return rc < 0 ? 3 : 0;
    }
    uint64_t generation = app->ui.input_terminal_attachment;
    if (snag_ui_view_admission_acquire(&app->ui, generation) < 0) {
        free(copy);
        return app_error(app, "originating controller detached");
    }
    struct primary_selection_result result;
    if (primary_selection_admitted(app, parts[0], parts[1], parts[2], &result)) {
        primary_selection_commit(app, parts[0], parts[1], parts[2], &result);
    }
    snag_ui_view_admission_release(&app->ui);
#if SNAJPAGENT_VM
    if (result.revoke_tail) {
        revoke_direct_tail(app);
        if (snag_app_publish_view_state(app) < 0) {
            free(copy);
            return 3;
        }
    }
#endif
    int rc;
    if (!result.accepted) {
        rc = app_error(app, result.detail ? result.detail :
            "could not confirm primary selection");
    } else {
        rc = primary_selection_present(app, result.seq);
        if (!rc)
            rc = app_textf(app, SNAG_UI_HOST, "model for next turn: %s / %s / %s (until changed)",
                app->session.default_provider, app->session.default_model,
                app->session.default_effort);
    }
    free(copy);
    *prompt_ready = result.accepted && result.seq && rc == 0;
    return rc < 0 ? 3 : 0;
}

static json_t *
goal_replace_proof(const struct snag_ui *ui, const struct snag_session *session,
    const char *goal, const char *replacement, uint64_t seq)
{
    return json_pack("{s:s,s:s,s:s,s:s,s:I,s:s,s:I,s:{s:I,s:I,s:s}}",
        "id", ui->view_request, "status", seq ? "committed" : "noop",
        "goal_id", goal, "new_goal_id", replacement, "seq", (json_int_t)seq,
        "event", seq ? "goal_replaced" : "", "goal_set_revision",
        (json_int_t)ui->goal_set_revision, "watermark",
        "seq", (json_int_t)(session->next_seq - 1u), "end", (json_int_t)session->log_end,
        "sha256", session->prev_sha256);
}

static int
view_goal_replace(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    if (snag_ui_view_admission_acquire(ui, ui->input_attachment) < 0) {
        return snag_ui_view_result(
            ui, ui->view_request, "rejected", 0u, "originating controller detached");
    }

    const char *id = snag_json_string(request, "goal_id");
    const char *objective = snag_json_string(request, "objective");
    const json_t *goal = snag_goal_find(session, id);
    const char *prompt = snag_json_string(goal, "prompt");
    const char *status = "rejected", *detail = NULL;
    char replacement[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
    json_t *proof = NULL, *voice_event = NULL;
    uint64_t seq = 0u;
    bool uncertain = false;
    if (!ui->goal_access || app->managed_config_sha256 || app->managed_initial_sha256) {
        detail = "goal replacement unavailable";
    } else if (strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        (uint64_t)json_integer_value(json_object_get(request, "generation")) !=
            ui->input_attachment) {
        detail = "goal observation is stale";
    } else if ((uint64_t)json_integer_value(json_object_get(request, "goal_set_revision")) !=
        ui->goal_set_revision) {
        detail = "goal set has changed";
    } else if (!primary_selection_idle(app) || app->interrupt_requested || app->recovery_wait ||
        session->last_turn_failed || session->policy_stopped || session->response_open ||
        session->pending_steering_count || session->pending_call_count || session->process_count) {
        detail = "owner is busy";
    } else if (!goal) {
        detail = "goal ID was not found";
    } else if (!snag_goal_unfinished((enum snag_goal_status)json_integer_value(
            json_object_get(goal, "status")))) {
        detail = "goal is already finished";
    } else if (json_is_true(json_object_get(goal, "locked"))) {
        detail = "goal wording is locked";
    } else if (!snag_text_valid(objective, 1u, app->config->max_goal_prompt_bytes)) {
        detail = "goal wording exceeds the current byte limit";
    } else if (prompt && !strcmp(objective, prompt)) {
        proof = goal_replace_proof(ui, session, id, id, 0u);
    } else {
        json_t *event = snag_app_goal_replacement_event(id, "user", objective, replacement,
            error, sizeof(error));
        if (!event) {
            detail = "goal replacement could not be staged";
        } else {
            uint64_t failures = session->write_failures;
            voice_event = app->voice ? json_incref(event) : NULL;
            if (snag_session_commit(session, "goal_replaced", event, &seq, error, sizeof(error)) <
                0) {
                uncertain = session->write_failures != failures || errno == ESTALE;
                status = uncertain ? "unknown" : "rejected";
                detail = uncertain ? "could not confirm goal replacement" :
                    "goal replacement could not be staged";
                seq = 0u;
            } else {
                ui->goal_set_revision = seq;
                proof = goal_replace_proof(ui, session, id, replacement, seq);
            }
        }
    }
    snag_ui_view_admission_release(ui);

    /* A wording edit leaves goal_armed and the queue alone. Save the outcome
     * before updating either the goal snapshot or the terminal presentation. */
    int rc = proof ? snag_ui_view_control_result(ui, proof) :
        snag_ui_view_result(ui, ui->view_request, detail ? status : "unknown", 0u,
            detail ? detail : "could not retain goal replacement receipt");
    json_decref(proof);
    if (uncertain) snag_app_hold_work(app);
    if (seq && voice_event) snag_app_voice_event(app, "goal_replaced", voice_event);
    json_decref(voice_event);
    if (rc < 0 || !seq) return rc;
    if (snag_ui_view_state(ui, session) < 0 ||
        present_committed_event(app, "goal_replaced", seq, error, sizeof(error)) < 0)
        return -1;
    return set_input_prompt(app, false);
}

static int
view_goal_policy(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    const json_t *request = ui->frontend_message;
    const struct snag_session *session = &app->session;
    struct snag_view_goal_policy policy = ui->goal_policy;
    const char *reason = "conflict";
    json_t *proof = NULL;

    if (snag_ui_view_admission_acquire(ui, ui->input_attachment) < 0)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);
    if (policy.phase == SNAG_GOAL_POLICY_ABSENT) {
        reason = "unavailable";
    } else if (strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        (uint64_t)json_integer_value(json_object_get(request, "goal_set_revision")) !=
            ui->goal_set_revision ||
        (uint64_t)json_integer_value(json_object_get(request, "policy_generation")) !=
            policy.generation ||
        (uint64_t)json_integer_value(json_object_get(request, "generation")) !=
            ui->input_attachment) {
        reason = "conflict";
    } else if (!owner_idle(app, true)) {
        reason = "busy";
    } else {
        const char *action = snag_json_string(request, "action");
        bool enabled = json_is_true(json_object_get(request, "enabled"));
        if (!strcmp(action, "hold") && policy.generation < INT64_MAX) {
            ++policy.generation;
            policy.enabled = enabled;
            policy.phase = SNAG_GOAL_POLICY_HELD;
        } else if (enabled == policy.enabled && !strcmp(action, "install") &&
            policy.phase == SNAG_GOAL_POLICY_HELD && !snag_ui_active_goal_count(session)) {
            policy.phase = SNAG_GOAL_POLICY_INSTALLED;
        } else if (enabled == policy.enabled && !strcmp(action, "activate") &&
            policy.phase == SNAG_GOAL_POLICY_INSTALLED && !snag_ui_active_goal_count(session)) {
            policy.phase = SNAG_GOAL_POLICY_ACTIVE;
        }
        if (policy.phase != ui->goal_policy.phase ||
            policy.generation != ui->goal_policy.generation) {
            proof = json_pack("{s:s,s:s,s:I,s:s,s:I,s:{s:I,s:I,s:s},s:o}", "id",
                ui->view_request, "status", "committed", "seq", (json_int_t)0, "event", "",
                "goal_set_revision", (json_int_t)ui->goal_set_revision, "watermark",
                "seq", (json_int_t)(session->next_seq - 1u), "end", (json_int_t)session->log_end,
                "sha256", session->prev_sha256,
                "managed_goal_policy_v1", snag_ui_goal_policy_state(&policy));
            reason = "unavailable";
            if (proof) {
                ui->goal_policy = policy;
                ui->view_state_seq = UINT64_MAX;
                app->goal_armed = false;
                app->managed_scoped_goal_arm = false;
                app->managed_goal_generation = 0u;
            }
        }
    }
    snag_ui_view_admission_release(ui);
    int rc = proof ? snag_ui_view_control_result(ui, proof) :
        snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);
    bool changed = proof != NULL;
    json_decref(proof);
    return rc || !changed ? rc : snag_app_publish_view_state(app);
}

static bool
goal_request_scope(struct app_state *app, const json_t *request)
{
    const struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    return !strcmp(snag_json_string(request, "session"), session->id) &&
        !strcmp(snag_json_string(request, "instance"), ui->view_instance) &&
        (uint64_t)json_integer_value(json_object_get(request, "generation")) ==
            ui->input_attachment &&
        (uint64_t)json_integer_value(json_object_get(request, "goal_set_revision")) ==
            ui->goal_set_revision &&
        (uint64_t)json_integer_value(json_object_get(request, "policy_generation")) ==
            ui->goal_policy.generation;
}

bool
snag_app_goal_wording_valid(const struct app_state *app, const char *text)
{
    if (!snag_text_valid(text, 1u, app->config->max_goal_prompt_bytes) || snag_text_blank(text))
        return false;
    size_t scalars = 0u;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if ((*p & 0xc0u) != 0x80u && ++scalars > 4000u) return false;
    }
    return true;
}

static int
view_goal_mutate(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    const char *action = snag_json_string(request, "action");
    const char *wording = snag_json_string(request, "objective");
    const json_t *budget = json_object_get(request, "token_budget");
    const json_t *update_watermark = json_object_get(request, "update_watermark");
    const char *requested_id = snag_json_string(request, "goal_id");
    char id[SNAG_ID_HEX_LEN + 1u];
    const char *event = "";
    const char *status = "rejected";
    const char *reason = "conflict";
    bool create = !strcmp(action, "create");
    bool edit = !strcmp(action, "edit");
    bool pause = !strcmp(action, "pause");
    bool resume = !strcmp(action, "resume");
    uint64_t seq = 0u;
    json_t *data = NULL;
    json_t *proof = NULL;

    if (snag_ui_view_admission_acquire(ui, ui->input_attachment) < 0)
        return snag_ui_view_result(ui, ui->view_request, status, 0u, reason);
    const json_t *goal = create ? NULL : snag_goal_find(session, requested_id);
    const json_t *account = create ? NULL : snag_goal_account(session, requested_id);
    enum snag_goal_status state = (enum snag_goal_status)json_integer_value(
        json_object_get(goal, "status"));
    if (!goal_request_scope(app, request) ||
        (update_watermark && (!resume || !ui->update_goal_pause_access ||
            !ui->update_resume.released || state != SNAG_GOAL_PAUSED))) {
        reason = "conflict";
    } else if (ui->goal_policy.phase == SNAG_GOAL_POLICY_ABSENT ||
        app->managed_initial_sha256 || (!pause &&
            (snag_app_goal_policy_pending(app) || !snag_app_managed_goal_room_ready(app)))) {
        reason = "unavailable";
    } else if (!owner_idle(app, pause) || (!pause && (app->interrupt_requested ||
            session->policy_stopped || session->last_turn_failed))) {
        reason = "busy";
    } else if (!create && !goal) {
        reason = "missing";
    } else if ((!create && !snag_goal_unfinished(state)) ||
        (wording && (!snag_app_goal_wording_valid(app, wording) ||
            json_is_true(json_object_get(goal, "locked"))))) {
        reason = "unavailable";
    } else if ((budget && !session->goal_work_enabled) || (resume && snag_goal_limit(account))) {
        reason = "unavailable";
    } else {
        reason = "unavailable";
        const char *old_wording = snag_json_string(goal, "prompt");
        bool same_budget = !budget || json_equal(budget, json_object_get(account, "token_budget"));
        bool same = (edit && (!wording || !strcmp(wording, old_wording)) && same_budget) ||
            (pause && state == SNAG_GOAL_PAUSED) || (resume && state == SNAG_GOAL_ACTIVE);
        if (create && snag_random_id(id) == 0) {
            event = "goal_started";
            data = json_pack("{s:s,s:s}", "goal_id", id, "prompt", wording);
        } else if (!create && snag_strcpy(id, sizeof(id), requested_id)) {
            if (same) {
                status = "noop";
            } else if (edit) {
                event = "goal_reworded";
                data = json_pack("{s:s,s:s,s:s}",
                    "goal_id", id, "actor", "user", "prompt", wording ? wording : old_wording);
            } else if (pause) {
                event = "goal_paused";
                data = json_pack("{s:s,s:s}", "goal_id", id, "reason", "user");
            } else {
                event = resume ? "goal_resumed" : "goal_cancelled";
                data = json_pack("{s:s}", "goal_id", id);
            }
        }
        if (data && budget && json_object_set(data, "token_budget", (json_t *)budget) < 0) {
            json_decref(data);
            data = NULL;
        }
        if (data) {
            char error[128];
            uint64_t failures = session->write_failures;
#if SNAJPAGENT_VM
            json_t *retained = json_incref(data);
#endif
            int committed;
            if (update_watermark) {
                struct snag_journal_cursor expected = {
                    .next_seq = (uint64_t)json_integer_value(
                        json_object_get(update_watermark, "seq")) + 1u,
                    .offset = json_integer_value(json_object_get(update_watermark, "end")),
                };
                memcpy(expected.prev_sha256, snag_json_string(update_watermark, "sha256"),
                    sizeof(expected.prev_sha256));
                committed = snag_session_commit_goal_resume_at(
                    session, data, &expected, &seq, error, sizeof(error));
            } else {
                committed = snag_session_commit(session, event, data, &seq, error, sizeof(error));
            }
            if (!committed) {
                status = "committed";
                ui->goal_set_revision = seq;
#if SNAJPAGENT_VM
                if (app->protected_turn.enabled &&
                    snag_protected_turn_event(&app->protected_turn.turn, seq, event, retained) < 0)
                    protected_turn_hold(app);
#endif
                if (create || resume) {
                    app->managed_scoped_goal_arm = true;
                    app->goal_armed = true;
                } else if (!snag_ui_active_goal_count(session)) {
                    app->managed_scoped_goal_arm = false;
                    app->goal_armed = false;
                }
            } else if (committed > 0) {
                reason = "conflict";
            } else if (session->write_failures != failures || errno == ESTALE) {
                status = reason = "unknown";
                seq = 0u;
            }
#if SNAJPAGENT_VM
            json_decref(retained);
#endif
        }
        if (seq || !strcmp(status, "noop"))
            proof = json_pack("{s:s,s:s,s:I,s:s,s:s,s:I,s:{s:I,s:I,s:s}}", "id",
                ui->view_request, "status", status, "seq", (json_int_t)seq,
                "event", seq ? event : "", "goal_id", id,
                "goal_set_revision", (json_int_t)ui->goal_set_revision, "watermark",
                "seq", (json_int_t)(session->next_seq - 1u), "end", (json_int_t)session->log_end,
                "sha256", session->prev_sha256);
    }
    snag_ui_view_admission_release(ui);
    int rc = proof ? snag_ui_view_control_result(ui, proof) :
        snag_ui_view_result(ui, ui->view_request, seq ? "unknown" : status, 0u,
            seq ? "unknown" : reason);
    json_decref(proof);
    if (!strcmp(status, "unknown")) snag_app_hold_work(app);
    if (rc < 0 || !seq) return rc;
    char error[128];
    if (snag_app_publish_view_state(app) < 0 ||
        present_committed_event(app, event, seq, error, sizeof(error)) < 0 ||
        set_input_prompt(app, false) < 0)
        return -1;
    return (create || resume) ? run_ready_chains(app) : 0;
}

#if defined(__linux__) && SNAJPAGENT_VM
static bool
update_resume_queue_matches(const struct app_state *app)
{
    const struct snag_session *session = &app->session;
    const json_t *tracked = app->protected_turn.turn.queue;
    if (json_object_size(tracked) != session->pending_queue_count) return false;

    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    uint64_t previous = 0u;
    for (size_t i = 0u; i < session->pending_queue_count; ++i) {
        const struct snag_queued_turn *entry = &session->pending_queue[i];
        const json_t *record = json_object_get(tracked, entry->queue_id);
        const json_t *data = json_object_get(record, "data");
        struct snag_binary_checkpoint_queue_source source;
        uint64_t creation, revision;
        const char *text = snag_json_string(data, "text");
        if (snag_session_queue_source(session, i, &source) < 0 ||
            snag_json_integer_u64(record, "origin", &creation) < 0 ||
            snag_json_integer_u64(record, "seq", &revision) < 0 ||
            creation != source.creation || revision != source.text || creation <= previous ||
            !text || strcmp(text, entry->text) ||
            !protected_literal_unchanged(&app->protected_turn.secrets, text, deadline))
            return false;
        previous = creation;
    }
    return true;
}

static bool
update_membership_route(const struct app_state *app, const struct snag_irc_event *event)
{
    const struct snag_irc_event_route *route = &event->route;
    return event->routed && route->direction == SNAG_IRC_INCOMING &&
        route->delivery == SNAG_IRC_DELIVERY_NONE && !route->action && !route->revised &&
        !route->source[0] && !route->send[0] && !route->peer[0] &&
        !event->input && !event->urgent && !event->reply && !event->reply_captured &&
        !event->echo_expected && !strcmp(event->endpoint, app->update_room_endpoint) &&
        !strcmp(route->connection, app->update_room_connection) &&
        route->generation == app->update_room_generation;
}

static bool
update_membership_event(const struct app_state *app, const struct snag_irc_event *event)
{
    const struct snag_irc_event_route *route = &event->route;
    if (!update_membership_route(app, event)) return false;
    if (route->kind == SNAG_IRC_CONNECTION_EVENTS)
        return !event->historical && !event->text[0] &&
            (event->kind == SNAG_IRC_CONNECTED || event->kind == SNAG_IRC_DISCONNECTED);
    if (route->kind != SNAG_IRC_CHANNEL || strcmp(event->room, "#team") ||
        strcmp(route->target, "#team"))
        return false;
    switch (event->kind) {
    case SNAG_IRC_CONNECTED:
        return event->local && !event->historical && route->joined &&
            (snag_string_in(event->text, "joined resumed") || !strcmp(event->text, "mode changed"));
    case SNAG_IRC_DISCONNECTED:
        return event->local && !event->historical && !route->joined && route->rejoin &&
            (!strcmp(event->text, "resumed") || !strcmp(event->text, "join requested"));
    case SNAG_IRC_JOIN:
        return route->joined && !event->text[0];
    case SNAG_IRC_MODE:
        /* Room registration grants only operator membership, never arbitrary modes. */
        return route->joined && !strncmp(event->text, "+o ", 3u) &&
            event->text[3] && !strchr(event->text + 3u, ' ');
    case SNAG_IRC_HISTORY_READY:
        return route->joined && (!event->text[0] || !strcmp(event->text, "replayed"));
    default:
        return false;
    }
}

static bool
update_membership_suffix(const struct app_state *app, struct snag_binary_anchor at,
    const struct snag_binary_anchor *end, const json_t *expected)
{
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    size_t events = 0u;
    bool valid = false;
    while (at.end < end->end) {
        struct snag_binary_anchor next;
        struct snag_binary_batch batch;
        if (snag_monotonic_ms() >= deadline ||
            snag_binary_batch_read(app->session.log_fd, end->end, &at, &scratch, &batch, &next))
            goto done;
        size_t position = SNAG_BINARY_BATCH_HEADER_SIZE;
        struct snag_binary_record record;
        uint64_t sequence;
        int step;
        while ((step = snag_binary_record_next(&batch, &position, &record, &sequence)) == 0) {
            if (record.kind == SNAG_BINARY_CHECKPOINT_RECEIPT) {
                struct snag_binary_checkpoint_receipt receipt;
                if (snag_binary_checkpoint_receipt_decode(&record, &receipt) != 0) goto done;
                continue;
            }
            const char *type = NULL;
            json_t *data = NULL;
            struct snag_irc_event event;
            bool matched = !record.flags && !record.active_time &&
                snag_binary_legacy_decode(&record, &type, &data) == 0 &&
                type && !strcmp(type, "irc_event_v2") &&
                snag_irc_event_record_read(type, data, &event) == 0 && event.classified &&
                update_membership_event(app, &event) && (!expected || json_equal(expected, data));
            json_decref(data);
            if (!matched) goto done;
            ++events;
        }
        if (step < 0) goto done;
        at = next;
    }
    valid = (expected ? events == 1u : events != 0u) && at.end == end->end &&
        at.next_seq == end->next_seq && !memcmp(at.digest, end->digest, sizeof(at.digest));
done:
    snag_buf_free(&scratch);
    return valid;
}

static int
retire_context_recovery_membership(void *opaque)
{
    struct app_state *app = opaque;
    const struct snag_binary_anchor *head = &app->update_resume_head;
    struct snag_binary_anchor current;
    snag_file_info files[3];
    app->context_recovery_current_join = false;
    if (!prepare_shutdown_binary_settled(&app->session) ||
        !managed_cold_files(&app->session, files) ||
        !snag_file_unchanged(&app->update_resume_journal, &files[2]) ||
        snag_session_binary_checkpoint_capture(&app->session, &current, NULL, NULL, NULL, 0u) < 0 ||
        current.end != head->end || current.next_seq != head->next_seq ||
        memcmp(current.digest, head->digest, sizeof(current.digest)) ||
        (app->update_resume_start.end != head->end &&
            !update_membership_suffix(app, app->update_resume_start, head, NULL))) {
        app->managed_resume_hold_seq = 0u;
        app->member_resume_held = false;
        return snag_errno(ESTALE);
    }

    /* A new segment follows the verified retired connection. The operation's
     * B remains in the immutable held object and native recovery floor. */
    app->update_resume_start = current;
    app->update_room_generation = 0u;
    app->ui.context_recovery_retired_through = current.next_seq - 1u;
    app->ui.view_state_seq = UINT64_MAX;
    return snag_app_publish_view_state(app);
}

int
snag_app_update_membership(struct app_state *app, const struct snag_irc_event *event)
{
    snag_file_info files[3];
    struct snag_binary_anchor head;
    bool recovery_held = context_recovery_held(app) || recovery_startup_held(app);
    if (recovery_held && app->ui.room_reconnect_access &&
        app->automatic_work_held && app->managed_resume_hold_seq && app->protected_turn.enabled &&
        app->update_room_generation &&
        event->route.generation == app->update_room_generation + 1u &&
        !strcmp(event->endpoint, app->update_room_endpoint) &&
        !strcmp(event->route.connection, app->update_room_connection) &&
        snag_irc_custody_matches_room_retirement(app->irc_custody, app->irc, event)) {
        app->context_recovery_current_join = false;
        return 0;
    }
    if (!app->managed_irc_v2 || !app->automatic_work_held || !app->managed_resume_hold_seq ||
        !app->protected_turn.enabled ||
        !snag_irc_custody_matches_room(app->irc_custody, app->irc,
            event->endpoint, event->route.connection, event->route.generation) ||
        !managed_cold_files(&app->session, files) ||
        !snag_file_unchanged(&app->update_resume_journal, &files[2]))
        goto refuse;
    if (!app->update_room_generation) {
        if (recovery_held && app->update_room_connection[0] &&
            (!strcmp(app->update_room_connection, event->route.connection) ||
                strcmp(app->update_room_endpoint, event->endpoint)))
            goto refuse;
        app->update_room_generation = event->route.generation;
        memcpy(app->update_room_connection, event->route.connection,
            sizeof(app->update_room_connection));
        memcpy(app->update_room_endpoint, event->endpoint, sizeof(app->update_room_endpoint));
    }
    /* RPL_TOPIC is part of the stock join greeting. It carries no stream
     * receipt or membership evidence. Live TOPIC has a nick or stream. */
    if (event->kind == SNAG_IRC_TOPIC && update_membership_route(app, event) &&
        !event->nick[0] && !event->stream[0] && !event->sequence && !event->historical &&
        event->route.kind == SNAG_IRC_CHANNEL && !strcmp(event->room, "#team") &&
        !strcmp(event->route.target, "#team"))
        return 0;
    uint64_t deadline = snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS;
    if (!update_membership_event(app, event) ||
        !protected_literal_unchanged(&app->protected_turn.secrets, event->nick, deadline) ||
        !protected_literal_unchanged(&app->protected_turn.secrets, event->text, deadline))
        goto refuse;
    struct snag_irc_event passive = *event;
    passive.classified = true;
    json_t *data = snag_irc_event_data(&passive);
    if (!data) goto refuse;
    char error[128] = {0};
    app->update_membership_commit = true;
    int committed = snag_app_commit_event(app, "irc_event_v2", json_incref(data), error,
        sizeof(error));
    app->update_membership_commit = false;
    bool verified = committed == 0 && app->protected_turn.enabled &&
        snag_session_binary_checkpoint_capture(&app->session, &head, NULL, NULL, NULL, 0u) == 0 &&
        update_membership_suffix(app, app->update_resume_head, &head, data) &&
        managed_cold_files(&app->session, files);
    json_decref(data);
    if (!verified) goto refuse;

    app->update_resume_head = head;
    app->update_resume_journal = files[2];
    if (recovery_held) {
        if (event->route.kind == SNAG_IRC_CHANNEL && event->route.joined) {
            /* Session View reports progress across epochs. Release needs this epoch's join. */
            app->context_recovery_current_join = true;
            app->ui.context_recovery_joining = true;
        }
    } else {
        app->ui.update_resume.joining = true;
    }
    return snag_app_publish_view_state(app);
refuse:
    app->managed_resume_hold_seq = 0u;
    app->member_resume_held = false;
    return snag_errno(ESTALE);
}

static bool
update_resume_join_current(struct app_state *app)
{
    const struct snag_session *session = &app->session;
    const struct snag_binary_anchor *head = &app->update_resume_head;
    bool joining = context_recovery_held(app) ? app->context_recovery_current_join :
        app->ui.update_resume.joining;
    if (!joining || (app->managed_startup_held && !recovery_startup_held(app)) ||
        !snag_irc_custody_run_current(app->irc_custody, app->irc) ||
        !snag_irc_custody_matches_room(app->irc_custody, app->irc, app->update_room_endpoint,
            app->update_room_connection, app->update_room_generation) ||
        session->next_seq != head->next_seq || (uint64_t)session->log_end != head->end ||
        !update_membership_suffix(app, app->update_resume_start, head, NULL))
        return false;

    if (context_recovery_held(app))
        return member_resume_sources(app, &app->protected_turn.secrets) &&
            snag_irc_custody_run_current(app->irc_custody, app->irc) &&
            snag_irc_custody_live(app->irc_custody, app->irc);

    struct managed_resume resume = {
        .cut = {.seq = session->next_seq - 1u, .end = (uint64_t)session->log_end},
        .initial_seq = app->managed_original_input_sequence,
    };
    memcpy(resume.cut.sha256, session->prev_sha256, sizeof(resume.cut.sha256));
    memcpy(resume.initial_request, app->managed_original_input_request,
        sizeof(resume.initial_request));
    return member_resume_restore(app, &resume, false) &&
        snag_irc_custody_run_current(app->irc_custody, app->irc) &&
        snag_irc_custody_live(app->irc_custody, app->irc);
}

static bool
reopened_context_ready(struct app_state *app)
{
    const struct snag_session *session = &app->session;
    snag_file_info files[3], config;

    /* RUN authenticates the transport. Recheck the journal and the launch
     * configuration while the new owner still holds all work. */
    return app->automatic_work_held && app->protected_turn.enabled &&
        app->managed_resume_hold_seq == app->recovery_startup.next_seq &&
        prepare_shutdown_binary_settled(session) && update_resume_join_current(app) &&
        managed_cold_files(session, files) &&
        snag_file_unchanged(&app->update_resume_journal, &files[2]) &&
        snag_lstat(app->config->source_path, &config) == 0 &&
        snag_file_unchanged(&app->update_resume_config, &config) &&
        !atomic_load(&pending_shutdown_signal) && !snag_ui_leaving(&app->ui);
}

static int
release_update_action(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    const struct snag_session *session = &app->session;
    const json_t *request = ui->frontend_message;
    const json_t *requested_cut = json_object_get(request, "cut");
    const struct snag_journal_cursor *cut = &ui->update_resume.cut;
    const char *reason = "conflict";
    uint64_t generation, seq, end;
    const char *digest = snag_json_string(requested_cut, "sha256");
    const char *operation = snag_json_string(request, "operation_id");
    if (!ui->update_resume.operation || !operation ||
        strcmp(operation, ui->update_resume.operation) ||
        strcmp(snag_json_string(request, "session"), session->id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        snag_json_integer_u64(request, "generation", &generation) < 0 ||
        generation != ui->input_attachment ||
        snag_json_integer_u64(requested_cut, "seq", &seq) < 0 || seq != cut->next_seq - 1u ||
        snag_json_integer_u64(requested_cut, "end", &end) < 0 || end != (uint64_t)cut->offset ||
        !digest || strcmp(digest, cut->prev_sha256) ||
        snag_ui_view_admission_acquire(ui, generation) < 0)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);

    bool released_already = ui->update_resume.released;
    if (!released_already) {
        snag_file_info files[3], config;
        if (!app->automatic_work_held || !app->managed_resume_hold_seq ||
            app->shutdown_prepared || app->input_closed || app->interrupt_requested ||
            atomic_load(&pending_shutdown_signal) || snag_ui_leaving(ui) ||
            snag_app_goal_policy_pending(app)) {
            reason = "update owner is not ready";
        } else if ((!app->managed_irc_v2 && (session->next_seq != cut->next_seq ||
                session->log_end != cut->offset ||
                strcmp(session->prev_sha256, cut->prev_sha256))) ||
            !app->protected_turn.enabled || !snag_session_update_cut_eligible(session) ||
            !prepare_shutdown_binary_settled(session) || !managed_cold_files(session, files) ||
            !snag_file_unchanged(&app->update_resume_journal, &files[2]) ||
            snag_lstat(app->config->source_path, &config) < 0 ||
            !snag_file_unchanged(&app->update_resume_config, &config) ||
            !(snag_app_typed_subscription(app) ? managed_typed_subscription_current(app) :
                managed_gateway_key_current(snag_config_provider(
                    app->config, app->config->provider))) ||
            !update_resume_queue_matches(app) || snag_cwd_probe(session->cwd) != 0 ||
            (app->managed_irc_v2 && !update_resume_join_current(app)) ||
            !managed_cold_files(session, files) ||
            !snag_file_unchanged(&app->update_resume_journal, &files[2]) ||
            snag_lstat(app->config->source_path, &config) < 0 ||
            !snag_file_unchanged(&app->update_resume_config, &config) ||
            atomic_load(&pending_shutdown_signal) || snag_ui_leaving(ui)) {
            reason = "update frontier changed";
        } else {
            /* The latch is owner-local and consumed while the controller is still leased. */
            ui->update_resume.released = true;
            ui->view_state_seq = UINT64_MAX;
            reason = NULL;
        }
    }
    snag_ui_view_admission_release(ui);
    if (!ui->update_resume.released)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);
    if (released_already)
        return snag_ui_view_result(ui, ui->view_request, "committed", 0u, "");

    /* The admitted operation is independent of receipt delivery. */
    (void)snag_app_publish_view_state(app);
    (void)snag_ui_view_result(ui, ui->view_request, "committed", 0u, "");
    app->input_received_ms = ui->input_received_ms = 0u;
    app->automatic_work_held = false;
    app->member_resume_held = false;
    app->managed_resume_hold_seq = 0u;
    return run_ready_chains(app);
}

static int
release_context_recovery_action(struct app_state *app)
{
    struct snag_ui *ui = &app->ui;
    const json_t *request = ui->frontend_message;
    uint64_t generation;
    const char *reason = "context recovery owner changed";
    if (app->released_recovery || !ui->context_recovery || ui->context_recovery_released ||
        strcmp(snag_json_string(request, "session"), app->session.id) ||
        strcmp(snag_json_string(request, "instance"), ui->view_instance) ||
        snag_json_integer_u64(request, "generation", &generation) < 0 ||
        generation != ui->input_attachment)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);
    const char *key;
    const json_t *value;
    json_object_foreach(ui->context_recovery, key, value) {
        if (!json_equal(value, json_object_get(request, key)))
            return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);
    }
    if (snag_ui_view_admission_acquire(ui, generation) < 0)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u, reason);
    snag_file_info files[3], config;
    if (app->automatic_work_held && app->protected_turn.enabled &&
        app->managed_resume_hold_seq && owner_idle(app, true) &&
        !app->shutdown_prepared && !app->interrupt_requested &&
        !atomic_load(&pending_shutdown_signal) && !snag_app_goal_policy_pending(app) &&
        !snag_ui_active_goal_count(&app->session) &&
        !app->session.pending_queue_count && !json_object_size(app->session.timers) &&
        prepare_shutdown_binary_settled(&app->session) &&
        managed_cold_files(&app->session, files) &&
        snag_file_unchanged(&app->update_resume_journal, &files[2]) &&
        snag_lstat(app->config->source_path, &config) == 0 &&
        snag_file_unchanged(&app->update_resume_config, &config) &&
        update_resume_join_current(app) && !atomic_load(&pending_shutdown_signal) &&
        !snag_ui_leaving(ui)) {
        snag_irc_custody_finish_recovery(app->irc_custody);
        ui->context_recovery_released = true;
        ui->view_state_seq = UINT64_MAX;
        app->automatic_work_held = false;
        app->member_resume_held = false;
        app->managed_resume_hold_seq = 0u;
    }
    snag_ui_view_admission_release(ui);
    if (!ui->context_recovery_released)
        return snag_ui_view_result(ui, ui->view_request, "rejected", 0u,
            "context recovery owner is held");
    (void)snag_app_publish_view_state(app);
    return snag_ui_view_result(ui, ui->view_request, "committed", 0u, "");
}
#endif

static int
interactive_loop(struct app_state *app, const char *initial)
{
    char *owned = NULL;
    int rc = 0;
    bool startup_prompt = initial != NULL;
    const char *restore_submission = NULL;

    if (set_input_prompt(app, false) < 0 ||
        (initial &&
            (snag_app_sync_destinations(app) < 0 || snag_ui_capture_route(&app->ui, initial) < 0)))
        goto operation_failed;
    if (!snag_app_owner_activation_held(app) && apply_controls(app) < 0) goto operation_failed;
    if (app->input_closed) return 0;
    if (!initial && (app->session.queue_armed || app->goal_armed || app->session.active_turn ||
                        app->session.pending_input || timer_due(app))) {
        rc = run_ready_chains(app);
        if (rc == 3 || rc == 6) goto operation_failed;
    }
    if (!initial && app->session.active_turn) {
        const char *held = app->session.policy_stopped
            ? "Provider policy stopped the retained turn; it cannot be retried."
            : app->session.active_goal && snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE
                ? "Retained turn is idle because its goal is paused or blocked. Fresh input "
                  "can be submitted without resuming automatic goal work."
                : NULL;
        if (held && app_warning(app, held) < 0) goto ui_failed;
    }
    if (!initial && !app->session.active_turn && !app->ui.prompt_wanted &&
        set_input_prompt(app, false) < 0)
        goto operation_failed;
    for (;;) {
        enum snag_term_action action = SNAG_TERM_NONE;
        bool prompt_ready = false;
        const char *prompt = initial;

        initial = NULL;
        restore_submission = NULL;
        free(owned);
        owned = NULL;
        (void)refresh_metrics(app, false);
#if defined(__linux__) && SNAJPAGENT_VM
        if (service_managed_irc(app, true) < 0) goto ui_failed;
#endif
        if (!app->automatic_work_held && service_pager(app) < 0) goto ui_failed;
        if (service_attachment(app, app->pager != NULL) < 0) {
            if (!app->automatic_work_held)
                (void)app_error(app, "attachment service failed");
            snag_app_hold_work(app);
        }
        if (snag_app_shutdown(app) || app->input_closed) {
            rc = 0;
            break;
        }
        if (app->shutdown_prepared) {
            /* Preparation seals both input paths in presentation. Keep the
             * engine and writer lock alive only to service passive SV/1 state
             * and receipt recovery until the supervisor performs the real
             * shutdown. Nothing below this boundary may produce new work. */
            int poll_rc = poll_input(app, -1, &action, &owned, true);
            free(owned);
            owned = NULL;
            if (snag_app_shutdown(app) || action == SNAG_TERM_EXIT) {
                rc = 0;
                break;
            }
            if (poll_rc < 0) goto ui_failed;
            if (action == SNAG_TERM_SNAPSHOT_READY && snapshot_ready_action(app) < 0)
                goto ui_failed;
            continue;
        }
        if (!prompt && snag_ui_update_drain_released(&app->ui) &&
            !app->session.active_turn && !app->interrupt_requested &&
            !snag_ui_update_draining(&app->ui)) {
            rc = run_ready_chains(app);
            if (rc == 3 || rc == 6) goto operation_failed;
        }
        if (app->managed_startup_dispatch && app->session.pending_input &&
            !snag_app_room_work_held(app) && !app->automatic_work_held &&
            !app->interrupt_requested && !app->session.cancel_requested &&
            !snag_ui_interrupt_pending(&app->ui) && !snag_ui_leaving(&app->ui) &&
            !snag_app_goal_policy_pending(app) && !app->session.policy_stopped) {
            /* A successful RUN has already authorized this committed user input. */
            app->managed_startup_dispatch = false;
            rc = run_tracked_turn(app, snag_json_string(app->session.pending_input, "text"),
                NULL, false, false, NULL, false);
            if (rc == 3 || rc == 6) goto operation_failed;
            if ((rc == 0 || rc == SNAG_APP_INPUT_READY) && app->goal_armed) {
                rc = run_ready_chains(app);
                if (rc == 3 || rc == 6) goto operation_failed;
            }
            continue;
        }
        if (app->room_scheduler_ready) {
            app->room_scheduler_ready = false;
            rc = run_ready_chains(app);
            if (rc == 3 || rc == 6) goto operation_failed;
        }
        if (!app->automatic_work_held && snag_app_irc_summary_take(app, NULL, 0) < 0)
            goto ui_failed;
        if (!app->automatic_work_held &&
            (!app->pager || (app->ui.native && !snag_ui_session_attachment(&app->ui))) &&
            snag_app_audio_service(app) < 0) {
            goto ui_failed;
        }
        /* Voice can commit fresh steering while a retained turn is idle.
         * Service that user input like a typed submission; the goal itself
         * stays paused and its automatic continuation remains unarmed. */
        if (!prompt && !app->automatic_work_held && !snag_app_goal_policy_pending(app) &&
            !snag_app_room_work_held(app) && snag_app_model_enabled(app) &&
            app->session.active_turn && !app->session.policy_stopped &&
            app->session.pending_steering_count &&
            !app->session.steering_deferred && !app->session.active_compact_id[0]) {
            bool fresh = app->steering_requested;
            /* The durable admission marker survives owner replacement; the
             * wake flag does not. Do not replay an already admitted request. */
            for (size_t i = 0u; !fresh && i < app->session.pending_steering_count; ++i)
                fresh = !app->session.pending_steering[i].first_context_ms;
            if (fresh) {
                rc = run_tracked_turn(app, app->session.active_prompt, NULL,
                    app->session.active_goal, app->session.active_read_only, NULL, false);
                if (rc == 3 || rc == 6) goto operation_failed;
                continue;
            }
        }
        if (!prompt && !app->automatic_work_held && !snag_app_goal_policy_pending(app) &&
            !snag_ui_update_draining(&app->ui) && !snag_app_room_work_held(app) &&
            snag_app_model_enabled(app) &&
            !snag_ui_leaving(&app->ui) &&
            !app->session.active_turn &&
            app->session.queue_armed &&
            !app->queue_edit_id[0] && app->session.pending_queue_count) {
            rc = run_ready_chains(app);
            if (rc == 3 || rc == 6) goto operation_failed;
            continue;
        }
        if (!prompt) {
            bool local_operator = false;
            if (!app->automatic_work_held)
                owned = snag_app_irc_take_pending(app, &local_operator, false);
            if (owned) {
                if (snag_app_queue_arm(app, false) < 0) goto operation_failed;
                rc = run_tracked_turn(app, owned, NULL, false, false, NULL, false);
                if (rc == 3 || rc == 6) goto operation_failed;
                if ((rc == 0 || rc == SNAG_APP_INPUT_READY) &&
                    (app->session.queue_armed || app->goal_armed || timer_due(app))) {
                    rc = run_ready_chains(app);
                    if (rc == 3 || rc == 6) goto operation_failed;
                }
                continue;
            }
            if (!snag_app_owner_activation_held(app))
                snag_app_irc_private_service(app, next_provider(app));
            /* A recovered policy/goal stop can retain a turn without a running
             * provider. Keep empty-draft Ctrl-C distinct from draft clearing. */
            if (app->ui.active != app->session.active_turn &&
                set_input_prompt(app, app->session.active_turn) < 0)
                goto ui_failed;
            if (snag_monotonic_ms() - app->remote_reply_at >= 2000u) app->remote_available = false;
            if (!app->automatic_work_held && !app->pager &&
                json_array_size(app->session.download_queue) &&
                !app->session.active_turn && snag_monotonic_ms() - app->remote_probe_at >= 1000u &&
                snag_app_remote_probe(app) < 0)
                goto ui_failed;
            if (!app->automatic_work_held && json_array_size(app->session.pinned_commands)) {
                char detail[256] = {0};
                if (snag_tools_service(0, snag_ui_wake_fd(&app->ui), detail, sizeof(detail)) < 0) {
                    (void)app_error(app, detail);
                    goto ui_failed;
                }
            }
            int poll_rc = poll_input(app, idle_poll_timeout(app), &action, &owned, true);
            if (owned) app->input_received_ms = app->ui.input_received_ms;
            history_warning(app);
            if (poll_rc < 0) {
                int input_errno = errno;
                if (snag_app_shutdown(app)) {
                    rc = 0;
                    break;
                }
                const char *message = "terminal presentation or dispatch failed";
                if (app->ui.input_error) {
                    message = input_errno == EOVERFLOW ? "prompt exceeds 1 MiB"
                              : input_errno == EILSEQ  ? "terminal input contains invalid UTF-8"
                                                       : "terminal input could not be read";
                }
                (void)app_error(app, message);
                if ((input_errno != EOVERFLOW && input_errno != EILSEQ) ||
                    set_input_prompt(app, false) < 0)
                    goto ui_failed;
                continue;
            }
            if (app->networked && (!app->automatic_work_held || app->irc_supervised)) {
                char error[256] = {0};
                if (tick_irc(app, error, sizeof(error)) < 0) {
                    (void)app_error(app, error[0] ? error : "IRC event loop failed");
                    goto operation_failed;
                }
            }
            if (poll_rc == 0) {
                if (timer_due(app)) {
                    rc = run_ready_chains(app);
                    if (rc == 3 || rc == 6) goto operation_failed;
                }
                continue;
            }
#if defined(__linux__) && SNAJPAGENT_VM
            if (action == SNAG_TERM_RELEASE_UPDATE ||
                action == SNAG_TERM_RELEASE_CONTEXT_RECOVERY) {
                rc = action == SNAG_TERM_RELEASE_UPDATE ? release_update_action(app) :
                    release_context_recovery_action(app);
                app->ui.input_received_ms = 0u;
                if (rc == 3 || rc == 6) goto operation_failed;
                if (rc < 0) goto ui_failed;
                continue;
            }
#endif
            if (action == SNAG_TERM_SNAPSHOT_READY) {
                rc = snapshot_ready_action(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
#if SNAJPAGENT_VM
            if (action == SNAG_TERM_UPDATE_INTERRUPT) {
                if (update_interrupt_action(app, false) < 0) goto ui_failed;
                continue;
            }
#endif
            if (snag_app_owner_activation_held(app) && action != SNAG_TERM_EXIT &&
                action != SNAG_TERM_GOAL_POLICY && action != SNAG_TERM_GOAL_FIELD &&
                action != SNAG_TERM_QUEUE_READ) {
                if (app->ui.view_request[0] &&
                    snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u,
                        "managed owner is held") < 0)
                    goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_GOAL_MUTATE) {
                rc = view_goal_mutate(app);
                app->ui.input_received_ms = 0u;
                if (rc == 3 || rc == 6) goto operation_failed;
                if (rc < 0) goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_GOAL_POLICY) {
                rc = view_goal_policy(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
            if (snag_app_goal_policy_pending(app) && owned && !snag_prompt_command(owned) &&
                (action == SNAG_TERM_SUBMIT || action == SNAG_TERM_QUEUE)) {
                if (app->ui.view_request[0] &&
                    snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u,
                        "goal policy is pending") < 0)
                    goto ui_failed;
                continue;
            }
            if (app->managed_initial_sha256) {
                if (action != SNAG_TERM_SUBMIT || !managed_initial_matches(app, owned)) {
                    if (app->ui.view_request[0] && snag_ui_view_result(&app->ui,
                            app->ui.view_request, "rejected", 0u, "initial input is held") < 0)
                        goto ui_failed;
                } else {
                    uint64_t failures = app->session.write_failures;
                    if (app->managed_startup_held) {
                        char error[256] = {0};
                        rc = commit_input(app, "input_received",
                            snag_app_input_received_data(app, owned, false, false), NULL,
                            error, sizeof(error)) < 0 ? 3 : 0;
                    } else {
                        rc = run_tracked_turn(app, owned, NULL, false, false, NULL, false);
                        if ((rc == 0 || rc == SNAG_APP_INPUT_READY) && app->goal_armed &&
                            snag_app_scoped_goal_armed(app))
                            rc = run_ready_chains(app);
                    }
                    if (app->managed_initial_sha256 && app->ui.view_request[0] &&
                        snag_ui_view_result(&app->ui, app->ui.view_request,
                            app->session.write_failures != failures ? "unknown" : "rejected", 0u,
                            "initial input could not be committed") < 0)
                        goto ui_failed;
                    if ((rc == 3 || rc == 6) &&
                        (!app->managed_initial_sha256 || app->session.write_failures != failures))
                        goto operation_failed;
                }
                app->input_received_ms = app->ui.input_received_ms = 0u;
                if (set_input_prompt(app, false) < 0) goto ui_failed;
                continue;
            }
            if ((app->managed_startup_held || app->managed_startup_dispatch) &&
                action != SNAG_TERM_PREPARE_SHUTDOWN && action != SNAG_TERM_QUEUE_READ &&
                action != SNAG_TERM_EXIT && !(app->managed_startup_dispatch &&
                    (action == SNAG_TERM_CANCEL || action == SNAG_TERM_INTERRUPT))) {
                if (app->ui.view_request[0] && snag_ui_view_result(&app->ui, app->ui.view_request,
                        "rejected", 0u, "startup dispatch is held") < 0)
                    goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_SELECT_PRIMARY) {
                rc = select_primary(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_GOAL_REPLACE) {
                rc = view_goal_replace(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_PREPARE_SHUTDOWN) {
                rc = prepare_shutdown_action(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
#if SNAJPAGENT_VM
            if (action == SNAG_TERM_GOAL_FIELD || action == SNAG_TERM_QUEUE_READ ||
                action == SNAG_TERM_QUEUE_MUTATE) {
                rc = action == SNAG_TERM_GOAL_FIELD ? view_goal_field(app) :
                    action == SNAG_TERM_QUEUE_READ ? view_queue_read(app) : view_queue_mutate(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
#endif
            if (action == SNAG_TERM_SUBMIT_DIRECT) {
                rc = admit_direct_input(app);
                app->input_received_ms = app->ui.input_received_ms = 0u;
                if (rc == 3 || rc == 6) goto operation_failed;
                continue;
            }
            if (action == SNAG_TERM_PAUSE_ACTIVE_GOALS) {
                rc = snag_app_view_goal_pause(app);
                app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_STEER_TURN || action == SNAG_TERM_CANCEL_TURN) {
                rc = exact_turn_input(app, action, owned);
                app->input_received_ms = app->ui.input_received_ms = 0u;
                if (rc < 0) goto ui_failed;
                if (rc == 2) {
                    char error[256] = {0}, turn_id[SNAG_ID_HEX_LEN + 1u];
                    memcpy(turn_id, app->session.active_turn_id, sizeof(turn_id));
                    if (terminalize_pending(app, turn_id, "turn_cancelled", error, sizeof(error)) <
                            0 || finish_user_interrupt(app, turn_id, error, sizeof(error)) == 3)
                        goto operation_failed;
                }
                continue;
            }
            if (action == SNAG_TERM_DICTATE_DONE || action == SNAG_TERM_DICTATE_CANCEL) {
                free(owned);
                owned = NULL;
                if (snag_app_audio_action(app, action) < 0) return 6;
                continue;
            }
            if (action == SNAG_TERM_EXIT) {
                rc = 0;
                break;
            }
            if (action == SNAG_TERM_CANCEL || action == SNAG_TERM_INTERRUPT) {
                if (action == SNAG_TERM_INTERRUPT) snag_app_irc_private_fence(app);
                char error[256] = {0};
                if (action == SNAG_TERM_INTERRUPT && app->interrupt_requested)
                    app->interrupt_requested = SNAG_INTERRUPT_REQUESTED;
                if (action == SNAG_TERM_INTERRUPT && app->session.active_turn &&
                    !app->queue_edit_id[0]) {
                    char turn_id[SNAG_ID_HEX_LEN + 1u];
                    memcpy(turn_id, app->session.active_turn_id, sizeof(turn_id));
                    if (commit_event(app, "turn_cancel_requested",
                            json_pack("{s:s}", "turn_id", turn_id), error, sizeof(error)) < 0 ||
                        terminalize_pending(app, turn_id, "turn_cancelled", error, sizeof(error)) <
                            0 ||
                        interrupt_turn(app, turn_id, "user_interrupt", true, "user", "cancelled",
                            error, sizeof(error)) < 0 ||
                        snag_app_goal_pause(app, "user", error, sizeof(error)) < 0)
                        goto ui_failed;
                }
                if (!app->session.active_turn && app->session.pending_input &&
                    commit_event(app, "input_cancelled", json_object(), error, sizeof(error)) < 0)
                    goto ui_failed;
                if (!app->session.pending_input) app->managed_startup_dispatch = false;
                if (cancel_queue_edit(app, false) < 0) goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_REMOTE_READY) {
                snag_app_remote_reply(app, owned);
                free(owned);
                owned = NULL;
                if (app->remote_verified) {
                    app->remote_verified = false;
                    bool newly_available = !app->remote_available;
                    app->remote_available = true;
                    if (newly_available && flush_download_queue(app) < 0) goto ui_failed;
                }
                continue;
            }
            if (action == SNAG_TERM_UPLOAD) {
                bool directory = owned && !strcmp(owned, "trz -d");
                free(owned);
                owned = NULL;
                if (snag_app_upload_command(app, directory) < 0 || set_input_prompt(app, false) < 0)
                    goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_VIEW) {
                if (input_view_toggle(app) < 0) goto ui_failed;
                continue;
            }
            if (action == SNAG_TERM_QUEUE && owned && !terminal_composer_input(&app->ui)) {
                if (snag_app_model_enabled(app)) remember_input(app, owned);
                rc = queue_input(app, owned, false);
                app->input_received_ms = app->ui.input_received_ms = 0u;
                if (rc < 0) goto operation_failed;
                continue;
            }
            if (action != SNAG_TERM_SUBMIT || !owned) {
                if (set_input_prompt(app, false) < 0) goto ui_failed;
                continue;
            }
            prompt = owned;
            if (snag_app_model_enabled(app) || snag_prompt_command(prompt) ||
                app->ui.input_view == SNAG_RENDER_CHAT)
                remember_input(app, prompt);
        }
        bool room_held = snag_app_room_work_held(app);
        if (room_held || !snag_ui_update_admit(&app->ui)) {
            if (app->ui.view_request[0] &&
                snag_ui_view_result(&app->ui, app->ui.view_request, "rejected", 0u,
                    room_held ? "room is held" : "update is draining") < 0)
                goto ui_failed;
            if (owned && terminal_composer_input(&app->ui))
                (void)snag_ui_restore_input(&app->ui, owned);
            continue;
        }
        uint64_t before = app->session.next_seq;
        rc = submit_idle(
            app, prompt, owned ? app->ui.input_view : snag_ui_view(&app->ui), owned != NULL,
            &prompt_ready);
        snag_ui_update_admitted(&app->ui);
        app->ui.input_received_ms = 0u;
        if (rc == 3 || rc == 6) {
            if (app->session.next_seq == before && terminal_composer_input(&app->ui) &&
                !snag_prompt_command(prompt))
                restore_submission = prompt;
            goto operation_failed;
        }
        if (rc != 0) break;
        if (startup_prompt) {
            startup_prompt = false;
            /* A startup chat message can leave restored work ready without
             * entering a model turn. Preserve its submission priority, then
             * service the same saved-work chain as a promptless resume. */
            rc = run_ready_chains(app);
            if (rc == 3 || rc == 6) goto operation_failed;
        }
        if (!prompt_ready && set_input_prompt(app, false) < 0) goto ui_failed;
        continue;
ui_failed:
        (void)app_error(app, "interactive operation failed");
operation_failed:
        /* A rejected operation leaves the owner and its durable state intact.
         * Hold automatic sources so a persistent failure cannot spin or retry
         * effects. Local inspection/exit remain available; explicit work retries. */
        snag_app_hold_work(app);
        initial = NULL;
        startup_prompt = false;
        if (set_input_prompt(app, app->session.active_turn) == 0 && restore_submission)
            (void)snag_ui_restore_input(&app->ui, restore_submission);
        (void)snag_sleep_ms(100u);
    }
    free(owned);
    return rc == 1 ? 0 : rc;
}
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
int
snag_app_fixture_interactive_loop(struct app_state *app)
{
    return interactive_loop(app, NULL);
}
#endif

static void
owner_report(int *fd, const char *session, const char *error)
{
    if (*fd < 0) return;
    struct snag_session_packet packet = {0};
    char message[512];
    if (error) {
        (void)snprintf(message, sizeof(message), "%s%s%s", *error ? error : "Owner startup failed",
            session && *session ? "; session " : "", session ? session : "");
    }
    const char *text = error ? message : session;
    if (snag_session_packet_set(
            &packet, error ? SNAG_SESSION_ERROR : SNAG_SESSION_READY, text, strlen(text)) == 0)
        (void)snag_session_packet_write(*fd, &packet);
    (void)close(*fd);
    *fd = -1;
}

#if SNAJPAGENT_VM
static void
direct_report(struct snag_app_direct *direct, const char *session, const char *error)
{
    if (!direct) return;
    (void)pthread_mutex_lock(&direct->lock);
    if (session && *session) (void)snag_strcpy(direct->session, sizeof(direct->session), session);
    if (error && *error)
        (void)snag_strcpy(direct->error, sizeof(direct->error), error);
    else if (session && *session)
        direct->ready = true;
    (void)pthread_mutex_unlock(&direct->lock);
}

static void
direct_ui(struct snag_app_direct *direct, struct snag_ui *ui)
{
    if (!direct) return;
    (void)pthread_mutex_lock(&direct->lock);
    direct->ui = ui;
    if (ui && direct->stop) snag_ui_request_exit(ui);
    (void)pthread_mutex_unlock(&direct->lock);
}
#endif /* SNAJPAGENT_VM */

struct managed_new {
    const char *config_sha256, *initial_sha256;
    const char *context_sha256, *update_operation;
    const char *recovery_operation, *recovery_predecessor;
    const struct managed_resume *resume;
    const json_t *fork;
    bool allow_primary_selection, allow_fixed_primary_selection, goal_policy, peer, irc_v2;
    int *irc_control;
#if defined(__linux__) && SNAJPAGENT_VM
    struct snag_host_tool *host_tool;
    struct snag_host_tools *host_tools;
#endif
};

#if SNAJPAGENT_VM
static bool
managed_decimal(const char *text, uint64_t *value)
{
    if (!text || !*text || (text[0] == '0' && text[1])) return false;
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(text, &end, 10);
    if (errno || !end || *end) return false;
    *value = (uint64_t)parsed;
    return (unsigned long long)*value == parsed;
}

static bool
managed_resume_parse(const char *text, struct managed_resume *resume)
{
    char copy[768];
    if (!text || !snag_strcpy(copy, sizeof(copy), text)) return false;
    char *fields[15];
    size_t count = 0u;
    char *next = copy;
    while (count < sizeof(fields) / sizeof(fields[0])) {
        fields[count++] = next;
        char *separator = strchr(next, ':');
        if (!separator) break;
        *separator = '\0';
        next = separator + 1u;
    }
    if (count < 11u || count > 14u) return false;
    uint64_t *numbers[] = {&resume->cut.directory_dev, &resume->cut.directory_ino,
        &resume->cut.lock_dev, &resume->cut.lock_ino, &resume->cut.journal_dev,
        &resume->cut.journal_ino, &resume->cut.seq, &resume->cut.end};
    for (size_t i = 0u; i < sizeof(numbers) / sizeof(numbers[0]); ++i)
        if (!managed_decimal(fields[i], numbers[i])) return false;
    if (!resume->cut.directory_dev || !resume->cut.directory_ino || !resume->cut.lock_dev ||
        !resume->cut.lock_ino || !resume->cut.journal_dev || !resume->cut.journal_ino ||
        !resume->cut.seq || !resume->cut.end || resume->cut.end > INT64_MAX ||
        !snag_strcpy(resume->cut.sha256, sizeof(resume->cut.sha256), fields[8]) ||
        !snag_hex_is_lower(resume->cut.sha256, SNAG_SHA256_HEX_LEN))
        return false;
    if (count >= 13u) {
        if (strcmp(fields[9], "peer") || !managed_decimal(fields[10], &resume->peer_end) ||
            resume->peer_end <= SNAG_BINARY_HEADER_SIZE || resume->peer_end > resume->cut.end ||
            !snag_strcpy(resume->peer_sha256, sizeof(resume->peer_sha256), fields[11]) ||
            !snag_hex_is_lower(resume->peer_sha256, SNAG_SHA256_HEX_LEN) ||
            !snag_strcpy(resume->peer_context_sha256, sizeof(resume->peer_context_sha256),
                fields[12]) ||
            !snag_hex_is_lower(resume->peer_context_sha256, SNAG_SHA256_HEX_LEN))
            return false;
    } else if (!managed_decimal(fields[9], &resume->initial_seq) || !resume->initial_seq ||
        !snag_strcpy(resume->initial_request, sizeof(resume->initial_request), fields[10]) ||
        !snag_hex_is_lower(resume->initial_request, SNAG_ID_HEX_LEN))
        return false;
    return count == 11u || count == 13u ||
        (snag_strcpy(resume->auth_revision, sizeof(resume->auth_revision), fields[count - 1u]) &&
            snag_auth_revision_valid(resume->auth_revision));
}
#endif

#if defined(__linux__) && SNAJPAGENT_VM
static int
managed_context_start(struct app_state *app, const struct managed_new *managed,
    char *error, size_t error_size)
{
    struct snag_session *session = &app->session;
    const struct managed_resume *resume = managed->resume;
    const struct snag_managed_resume_cut *cut = &resume->cut;
    if (!app->protected_turn.enabled ||
        !member_resume_sources(app, &app->protected_turn.secrets) ||
        (app->managed_direct && managed_fork_direct_start(app) < 0))
        return snag_fail(error, error_size, ESTALE, "fresh recovery protection unavailable");

    char *instance = app->ui.view_instance;
    if (snag_random_id(instance) < 0 || !strcmp(instance, managed->recovery_predecessor))
        return snag_fail(error, error_size, ESTALE, "fresh recovery instance unavailable");
    json_t *event = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:{s:I,s:I,s:s}}",
        "session", session->id, "operation", managed->recovery_operation,
        "predecessor", managed->recovery_predecessor, "successor", instance,
        "config_sha256", managed->config_sha256, "role", resume->peer_end ? "startup" : "lead",
        "cut", "seq", (json_int_t)cut->seq, "end", (json_int_t)cut->end, "sha256", cut->sha256);
    json_t *origin = resume->peer_end ?
        snag_history_startup(resume->peer_end, resume->peer_sha256, resume->peer_context_sha256) :
        json_pack("{s:I,s:s}", "seq", (json_int_t)resume->initial_seq,
            "id", resume->initial_request);
    snag_file_info config;
    struct snag_journal_cursor boundary;
    int rc = -1;
    if (!event || !origin || snag_lstat(app->config->source_path, &config) < 0 ||
        !snag_file_unchanged(&app->update_resume_config, &config))
        goto done;
    if (snag_store_activate_recovery_owner(&app->store, session, cut, event, origin, &boundary,
            error, error_size) < 0 || snag_context_start_recovered(session) < 0 ||
        !managed_cold_files(session, (snag_file_info[3]){0}) ||
        snag_session_binary_checkpoint_capture(session, &app->update_resume_start,
            NULL, NULL, NULL, 0u) < 0 ||
        snag_fstat(session->log_fd, &app->update_resume_journal) < 0)
        goto done;

    app->ui.context_recovery = json_pack("{s:s,s:s,s:s,s:s,s:O,s:{s:I,s:I,s:s}}",
        "operation", managed->recovery_operation, "predecessor", managed->recovery_predecessor,
        "config_sha256", managed->config_sha256, "role", resume->peer_end ? "startup" : "lead",
        "cut", json_object_get(event, "cut"), "boundary", "seq",
        (json_int_t)(boundary.next_seq - 1u), "end", (json_int_t)boundary.offset,
        "sha256", boundary.prev_sha256);
    if (!app->ui.context_recovery) goto done;
    if (resume->peer_end) app->ui.managed_peer_startup = json_incref(origin);
    /* Native response and compaction records still bind the last durable
     * compaction ID. Only its provenance crosses B, never its context. */
    memcpy(app->protected_turn.turn.summary, session->compact_id,
        sizeof(app->protected_turn.turn.summary));
    app->recovery_turn_base = session->turn_count;
    app->recovery_startup = boundary;
    app->update_resume_head = app->update_resume_start;
    app->managed_resume_hold_seq = session->next_seq;
    rc = 0;
done:
    json_decref(event);
    json_decref(origin);
    return rc;
}
#endif /* Linux VM */

static bool
managed_gateway_config(const struct snag_config *config, bool allow_fallback)
{
    const struct snag_provider_config *gateway =
        config->provider[0] ? snag_config_provider(config, config->provider) : NULL;
    return gateway &&
        gateway->auth == SNAG_AUTH_API_KEY && gateway->api_key.kind != SNAG_SECRET_NONE &&
        gateway->exact_token_count == SNAG_TOKEN_COUNT_OFF && !gateway->fallback_daybreak &&
        config->model[0] && !snag_string_in(config->model, "none default") &&
        (allow_fallback || !config->fallback_model[0]) && !snag_irc_enabled(config) &&
        !json_object_size(config->mcp_servers);
}

static bool
managed_fixed_fallback(const struct snag_config *config, struct snag_model_selection *selection)
{
    char error[1];
    const struct snag_provider_config *initial = &config->providers[0];

    if (!config->fallback_model[0] ||
        snag_model_select_selector(NULL, config, config->fallback_model, initial,
            config->reasoning_effort, selection, error, sizeof(error)) < 0 ||
        selection->context_set || selection->provider != &config->providers[1] ||
        provider_model_is_alias(selection->provider, selection->model) ||
        !snag_model_primary_allowed(NULL, config, selection->provider,
            snag_provider_catalog_protocol(selection->provider), selection->model,
            selection->effort))
        return false;
    return true;
}

static bool
managed_fixed_primary_pair(const struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const char *effort)
{
    const struct snag_config *config = app->config;
    if (!provider || !model || !effort || strcmp(provider->name, config->provider) ||
        provider_model_is_alias(provider, model) ||
        !snag_model_primary_allowed(NULL, config, provider,
            snag_provider_catalog_protocol(provider), model, effort))
        return false;
#if SNAJPAGENT_VM
    if (app->managed_direct) {
        const struct snag_provider_config *gateway = &config->providers[0];
        return !provider_model_is_alias(gateway, model) &&
            snag_model_primary_allowed(NULL, config, gateway,
                snag_provider_catalog_protocol(gateway), model, effort);
    }
#endif
    return true;
}

static bool
managed_selection_config(const struct snag_config *config, bool *subscription)
{
    if (!managed_gateway_config(config, true) || config->provider_count != 2u) return false;
    const struct snag_provider_config *initial =
        snag_config_provider(config, config->provider);
    if (provider_model_is_alias(initial, config->model)) return false;
    *subscription = false;
    if (initial == &config->providers[0] && initial->auth == SNAG_AUTH_API_KEY &&
        initial->api_key.kind != SNAG_SECRET_NONE &&
        initial->exact_token_count == SNAG_TOKEN_COUNT_OFF && !initial->fallback_daybreak) {
        const struct snag_provider_config *codex = &config->providers[1];
        struct snag_model_selection fallback = {0};
        bool configured_fallback = config->fallback_model[0] != '\0';
        if (!strcmp(codex->name, "codex") && codex->auth == SNAG_AUTH_CHATGPT &&
            !strcmp(codex->base_url, SNAG_CHATGPT_BASE) &&
            codex->api_key.kind == SNAG_SECRET_NONE &&
            codex->exact_token_count == SNAG_TOKEN_COUNT_OFF &&
            codex->fallback_daybreak == configured_fallback &&
            (!configured_fallback || managed_fixed_fallback(config, &fallback))) {
            *subscription = true;
            return true;
        }
    }
    if (config->fallback_model[0]) return false;
    for (size_t i = 0u; i < config->provider_count; ++i) {
        const struct snag_provider_config *provider = &config->providers[i];
        if (provider->auth != SNAG_AUTH_API_KEY ||
            provider->api_key.kind == SNAG_SECRET_NONE ||
            provider->exact_token_count != SNAG_TOKEN_COUNT_OFF ||
            provider->fallback_daybreak)
            return false;
    }
    return true;
}

#if defined(__linux__) && SNAJPAGENT_VM
static bool
managed_direct_config(const struct snag_config *config, bool team)
{
    if (config->provider_count != 2u || strcmp(config->provider, "codex") ||
        config->fallback_model[0] || snag_irc_enabled(config) ||
        json_object_size(config->mcp_servers))
        return false;
    const struct snag_provider_config *gateway = &config->providers[0];
    const struct snag_provider_config *codex = &config->providers[1];
    if (gateway->auth != SNAG_AUTH_API_KEY || gateway->api_key.kind == SNAG_SECRET_NONE ||
        gateway->exact_token_count != SNAG_TOKEN_COUNT_OFF || gateway->fallback_daybreak ||
        strcmp(codex->name, "codex") || codex->auth != SNAG_AUTH_CHATGPT ||
        strcmp(codex->base_url, SNAG_CHATGPT_BASE) || codex->api_key.kind != SNAG_SECRET_NONE ||
        codex->exact_token_count != SNAG_TOKEN_COUNT_OFF || codex->fallback_daybreak ||
        provider_model_is_alias(codex, config->model) ||
        !snag_model_primary_allowed(NULL, config, codex, "codex",
            config->model, config->reasoning_effort)) {
        return false;
    }
    return !team || (!provider_model_is_alias(gateway, config->model) &&
        snag_model_primary_allowed(NULL, config, gateway, snag_provider_catalog_protocol(gateway),
            config->model, config->reasoning_effort));
}
#endif

#if SNAJPAGENT_VM
bool
snag_app_managed_subscription_budget_charge(
    uint64_t *used_ms, uint64_t started_ms, uint64_t now_ms)
{
    if (!used_ms || now_ms < started_ms) return false;
    uint64_t elapsed = now_ms - started_ms;
    if (!elapsed) elapsed = 1u;
    if (*used_ms > MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS ||
        elapsed > MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS - *used_ms)
        return false;
    *used_ms += elapsed;
    return true;
}

static bool
managed_subscription_charge(struct app_state *app, uint64_t started)
{
    if (!app->managed_subscription_primary || app->managed_subscription_protection_failed)
        return !app->managed_subscription_protection_failed;
    if (!snag_app_managed_subscription_budget_charge(
            &app->managed_subscription_local_ms, started, snag_monotonic_ms())) {
        managed_subscription_protection_lost(app);
        return false;
    }
    return true;
}

static uint64_t
managed_subscription_deadline(const struct app_state *app)
{
    uint64_t now = snag_monotonic_ms();
    uint64_t remaining = app->managed_subscription_local_ms <
            MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS
        ? MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS - app->managed_subscription_local_ms : 0u;
    return now > UINT64_MAX - remaining ? UINT64_MAX : now + remaining;
}

static bool
managed_subscription_account_valid(struct app_state *app,
    const struct snag_provider_config *provider, char *error, size_t error_size)
{
    if (!app->managed_subscription_primary || (provider && provider->auth != SNAG_AUTH_CHATGPT))
        return true;
    struct snag_auth_tokens tokens;
    snag_auth_clear(&tokens);
    bool valid = provider && provider->auth_state &&
        snag_auth_load(app->store.root_fd, provider, &tokens, NULL, 0u) == 0 &&
        tokens.credential.len && tokens.credential.account_id[0] &&
        !strcmp(tokens.credential.account_id, app->managed_subscription_account);
    snag_auth_clear(&tokens);
    if (!valid)
        (void)snag_errorf(error, error_size, "subscription account is unavailable or changed");
    return valid;
}

#ifdef __linux__
static bool
managed_team_auth_directory_current(const struct app_state *app)
{
    snag_file_info pinned, named;
    if (app->auth_directory.fd < 0 || !app->cli->auth_dir ||
        snag_fstat(app->auth_directory.fd, &pinned) < 0)
        return false;
    int current = snag_auth_directory_open(app->cli->auth_dir, NULL, 0u);
    if (current < 0) return false;
    bool exact = snag_fstat(current, &named) == 0 &&
        pinned.st_dev == named.st_dev && pinned.st_ino == named.st_ino;
    (void)close(current);
    return exact;
}
#endif

static bool
managed_subscription_sample(const struct app_state *app, struct snag_auth_tokens *tokens,
    char *revision)
{
#ifdef __linux__
    return managed_team_auth_directory_current(app) &&
        snag_auth_sample_revision(app->auth_directory.fd, &app->config->providers[1],
            tokens, revision) == 0 &&
        !strcmp(tokens->credential.account_id, app->managed_subscription_account) &&
        managed_gateway_key_current(&app->config->providers[0]) &&
        managed_team_auth_directory_current(app);
#else
    (void)app;
    (void)tokens;
    (void)revision;
    return false;
#endif
}

static bool
managed_subscription_sources_current(const struct app_state *app, char *revision)
{
    struct snag_auth_tokens tokens;
    char current[SNAG_AUTH_REVISION_MAX + 1u];
    bool valid = managed_subscription_sample(app, &tokens, current);
    snag_auth_clear(&tokens);
    if (valid && revision) (void)snag_strcpy(revision, SNAG_AUTH_REVISION_MAX + 1u, current);
    return valid;
}

static bool
managed_direct_credential_current(const struct app_state *app,
    const struct snag_credential *credential, char *revision)
{
    struct snag_auth_tokens tokens;
    bool match = managed_subscription_sample(app, &tokens, revision) &&
        (!credential || !strcmp(tokens.credential.value, credential->value)) &&
        tokens.expires_at_ms > snag_time_ms();
    snag_auth_clear(&tokens);
    return match;
}

static bool
managed_settings_catalog_retry(const void *opaque)
{
    (void)opaque;
    return false;
}

static bool
managed_direct_selection_available(struct app_state *app, const char *model, const char *effort,
    char *revision, char *error, size_t error_size)
{
    struct snag_auth_tokens tokens = {0};
    bool current = managed_subscription_sample(app, &tokens, revision) &&
        !strcmp(revision, app->managed_subscription_auth_revision) &&
        tokens.expires_at_ms > snag_time_ms();
    if (!current) {
        snag_auth_clear(&tokens);
        (void)snag_errorf(error, error_size, "subscription enrollment is unavailable or changed");
        return false;
    }

    /* A settings read uses only this credential and cannot refresh it on a 401. */
    tokens.credential.root_fd = -1;
    const struct snag_provider_config *provider = &app->config->providers[1];
    const struct snag_provider_connection connection = {
        .config = app->config, .provider = provider, .credential = &tokens.credential,
        .retry_allowed = managed_settings_catalog_retry,
    };
    const char *program;
    int rc = snag_provider_subscription_selection(&connection, model, effort,
        provider->primary_daybreak, NULL, &program, error, error_size);
    snag_auth_clear(&tokens);
    return rc == 0;
}

static bool
managed_direct_dispatch_current(void *opaque, const struct snag_credential *credential)
{
    const struct app_state *app = opaque;
    char revision[SNAG_AUTH_REVISION_MAX + 1u];
    return credential->root_fd < 0 && app->managed_direct_dispatch_revision[0] &&
        managed_direct_credential_current(app, credential, revision) &&
        !strcmp(revision, app->managed_direct_dispatch_revision);
}

int
snag_app_managed_direct_qualify(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const char *effort, struct snag_credential *credential, char *revision,
    const char **program, snag_provider_pump_fn pump, char *error, size_t error_size)
{
    char current[SNAG_AUTH_REVISION_MAX + 1u];
    struct snag_secret_set protection = {0};
    struct snag_auth_tokens tokens;
    snag_credential_clear(credential);
    if (provider != &app->config->providers[1] || !model || !effort ||
        (app->managed_fixed_primary_selection ?
            !managed_fixed_primary_pair(app, provider, model, effort) :
            strcmp(model, app->config->model) || strcmp(effort, app->config->reasoning_effort))) {
        return snag_errorf(error, error_size, "subscription selection changed");
    }
    if (!managed_subscription_sample(app, &tokens, revision)) {
        snag_auth_clear(&tokens);
        return snag_errorf(error, error_size, "subscription enrollment is unavailable or changed");
    }
    *credential = tokens.credential;
    bool current_credential = tokens.expires_at_ms > snag_time_ms();
    snag_auth_clear(&tokens);
    if (!current_credential &&
        (snag_auth_read(app->store.root_fd, provider, false, NULL, credential,
             pump, app, error, error_size) < 0 ||
            !managed_direct_credential_current(app, credential, revision))) {
        return snag_errorf(error, error_size, "subscription enrollment is unavailable or changed");
    }
    /* A transport refresh would invalidate the catalog proof for this dispatch. */
    credential->root_fd = -1;
    const struct snag_provider_connection connection = {
        .config = app->config, .provider = provider, .credential = credential,
        .pump = pump, .pump_opaque = app, .transport = &app->provider_transport,
        .retry_allowed = snag_app_provider_retry_allowed,
    };
    int rc = snag_provider_subscription_selection(&connection, model, effort,
        provider->primary_daybreak, &protection, program, error, error_size);
    if (!rc && (!managed_direct_credential_current(app, credential, current) ||
            strcmp(current, revision) || !managed_subscription_capture(app, credential,
                &protection) || app->managed_subscription_protection_failed ||
            !managed_direct_credential_current(app, credential, current) ||
            strcmp(current, revision))) {
        rc = snag_errorf(error, error_size, "subscription enrollment is unavailable or changed");
    }
    snag_secret_set_free(&protection);
    return rc;
}

static int
managed_fork_direct_start(struct app_state *app)
{
    /* The first explicit input performs ordinary provider qualification. */
    if (!managed_direct_credential_current(app, NULL, app->managed_direct_start_revision))
        return -1;
    app->provider_transport.subscription_current = managed_direct_dispatch_current;
    app->provider_transport.subscription_owner = app;
    return 0;
}

static int
managed_direct_start(struct app_state *app, char *error, size_t error_size)
{
    char revision[SNAG_AUTH_REVISION_MAX + 1u];
    if (app->managed_resume && !managed_direct_credential_current(app, NULL, revision))
        return snag_errorf(error, error_size, "managed resume credential revision changed");
    const struct snag_config *config = app->config;
    struct snag_credential credential;
    const char *access;
    app->turn_provider = &config->providers[1];
    bool use_retained = app->managed_resume && app->managed_fixed_primary_selection;
    const char *model = use_retained ? app->session.default_model : config->model;
    const char *effort = use_retained ? app->session.default_effort : config->reasoning_effort;
    int rc = snag_app_managed_direct_qualify(app, app->turn_provider, model, effort, &credential,
        app->managed_direct_start_revision, &access, NULL, error, error_size);
    snag_credential_clear(&credential);
    if (rc != 0) return rc;
    if (strcmp(app->managed_direct_start_revision, app->managed_subscription_auth_revision)) {
        if (app->managed_resume)
            return snag_errorf(error, error_size, "managed resume credential revision changed");
        /* A fresh writer has no committed history. Bind it to the enrollment
         * that passed the catalog if the initial credential needed renewal. */
        snag_secret_set_free(&app->managed_subscription_secrets);
        snag_secret_set_free(&app->protected_turn.secrets);
        app->managed_subscription_local_ms = 0u;
        app->managed_subscription_auth_revision[0] = '\0';
        if (managed_subscription_protection_open(app, error, error_size) < 0 ||
            strcmp(app->managed_direct_start_revision, app->managed_subscription_auth_revision) ||
            !managed_protected_masks(app, &app->protected_turn.secrets)) {
            return snag_errorf(error, error_size, "subscription enrollment changed at startup");
        }
    }
    app->provider_transport.subscription_current = managed_direct_dispatch_current;
    app->provider_transport.subscription_owner = app;
    return 0;
}

static int
managed_subscription_protection_open(
    struct app_state *app, char *error, size_t error_size)
{
    const struct snag_provider_config *gateway = &app->config->providers[0];
    const struct snag_provider_config *codex = &app->config->providers[1];
    struct snag_auth_tokens tokens;
    uint64_t started = snag_monotonic_ms();
    uint64_t deadline = managed_subscription_deadline(app);
    int rc;

    snag_auth_clear(&tokens);
    if (snag_secret_set_limit(&app->managed_subscription_secrets, SNAG_WIRE_BODY_MAX) < 0 ||
        snag_auth_config_check(gateway, error, error_size) < 0 ||
        !codex->auth_state || snag_auth_load(app->store.root_fd, codex, &tokens, error,
                                  error_size) != 0 ||
        !tokens.credential.len || !tokens.credential.account_id[0] ||
        snag_secret_set_build_retained_until(&app->managed_subscription_secrets, app->config,
            &tokens.credential, deadline, error, error_size) < 0 ||
        !app->managed_subscription_secrets.checked_config ||
        app->managed_subscription_secrets.unresolved_sources ||
        !snag_strcpy(app->managed_subscription_account,
            sizeof(app->managed_subscription_account), tokens.credential.account_id)) {
        if (!error || !error_size || !error[0])
            (void)snag_errorf(
                error, error_size, "subscription credential snapshot is unavailable");
        rc = -1;
        snag_secret_set_free(&app->managed_subscription_secrets);
    } else {
        rc = managed_subscription_charge(app, started) ? 0 : -1;
    }
#ifdef __linux__
    if (rc == 0 && app->auth_directory.fd >= 0) {
        struct snag_auth_tokens fresh;
        char revision[SNAG_AUTH_REVISION_MAX + 1u];
        snag_auth_clear(&fresh);
        if (snag_auth_sample_revision(app->auth_directory.fd, codex, &fresh, revision) == 0 &&
            !strcmp(fresh.credential.value, tokens.credential.value) &&
            !strcmp(fresh.refresh_token, tokens.refresh_token) &&
            !strcmp(fresh.credential.account_id, tokens.credential.account_id) &&
            fresh.expires_at_ms == tokens.expires_at_ms)
            (void)snag_strcpy(app->managed_subscription_auth_revision,
                sizeof(app->managed_subscription_auth_revision), revision);
        snag_auth_clear(&fresh);
    }
#endif
    snag_auth_clear(&tokens);
    return rc;
}

static bool
managed_subscription_auth_current(
    struct app_state *app, char revision[SNAG_AUTH_REVISION_MAX + 1u])
{
#ifdef __linux__
    if (!app->managed_subscription_primary || app->managed_subscription_protection_failed ||
        !app->managed_subscription_auth_revision[0] || app->auth_directory.fd < 0 ||
        (snag_app_typed_subscription(app) && !managed_team_auth_directory_current(app)))
        return false;
    const struct snag_provider_config *gateway = &app->config->providers[0];
    const struct snag_provider_config *codex = &app->config->providers[1];
    struct snag_auth_tokens fresh, attached;
    snag_auth_clear(&fresh);
    snag_auth_clear(&attached);
    char sampled[SNAG_AUTH_REVISION_MAX + 1u];
    bool exact = snag_auth_sample_revision(
            app->auth_directory.fd, codex, &fresh, sampled) == 0 &&
        snag_auth_load(app->store.root_fd, codex, &attached, NULL, 0u) == 0 &&
        !strcmp(sampled, app->managed_subscription_auth_revision) &&
        !strcmp(fresh.credential.value, attached.credential.value) &&
        !strcmp(fresh.refresh_token, attached.refresh_token) &&
        !strcmp(fresh.credential.account_id, attached.credential.account_id) &&
        !strcmp(fresh.credential.account_id, app->managed_subscription_account) &&
        fresh.expires_at_ms == attached.expires_at_ms &&
        app->managed_subscription_secrets.checked_config &&
        !app->managed_subscription_secrets.unresolved_sources &&
        managed_gateway_key_current(gateway);
    size_t wanted = exact && strcmp(gateway->api_key.snapshot, fresh.credential.value) ? 2u : 1u;
    bool gateway_seen = false, access_seen = false;
    if (exact && app->managed_subscription_secrets.wire.count == wanted) {
        for (size_t i = 0u; i < wanted; ++i) {
            const char *value = app->managed_subscription_secrets.wire.values[i];
            gateway_seen |= !strcmp(value, gateway->api_key.snapshot);
            access_seen |= !strcmp(value, fresh.credential.value);
        }
        exact = gateway_seen && access_seen;
    } else {
        exact = false;
    }
    if (exact && snag_app_typed_subscription(app)) exact = managed_team_auth_directory_current(app);
    if (exact) (void)snag_strcpy(revision, SNAG_AUTH_REVISION_MAX + 1u, sampled);
    snag_auth_clear(&fresh);
    snag_auth_clear(&attached);
    return exact;
#else
    (void)app;
    (void)revision;
    return false;
#endif
}

static bool
managed_typed_subscription_current(struct app_state *app)
{
    char revision[SNAG_AUTH_REVISION_MAX + 1u];
    return managed_subscription_auth_current(app, revision);
}

#ifdef __linux__
static bool
managed_cold_identity(int fd, const snag_file_info *named, bool directory, snag_file_info *info)
{
    return snag_fstat(fd, info) == 0 && snag_file_unchanged(info, named) &&
        (directory ? S_ISDIR(info->st_mode) : S_ISREG(info->st_mode)) &&
        info->st_uid == getuid() && !(info->st_mode & 077u);
}

static bool
managed_cold_files(const struct snag_session *session, snag_file_info files[3])
{
    snag_file_info named;
    return session->dir_path && snag_lstat(session->dir_path, &named) == 0 &&
        managed_cold_identity(session->dir_fd, &named, true, &files[0]) &&
        snag_lstat_at(session->dir_fd, "lock", &named) == 0 &&
        managed_cold_identity(session->lock_fd, &named, false, &files[1]) &&
        (!session->context_recovery_seq ||
            (files[1].st_nlink == 2 && files[1].st_size == 0 &&
                snag_lstat_at(session->dir_fd, SNAG_RECOVERY_LOCK_NAME, &named) == 0 &&
                snag_file_unchanged(&files[1], &named))) &&
        snag_lstat_at(session->dir_fd, "journal.bin", &named) == 0 &&
        managed_cold_identity(session->log_fd, &named, false, &files[2]) &&
        files[2].st_size == session->log_end;
}

static json_t *
managed_cold_file_id(const snag_file_info *file)
{
    char device[32], inode[32];
    (void)snprintf(device, sizeof(device), "%" PRIuMAX, (uintmax_t)file->st_dev);
    (void)snprintf(inode, sizeof(inode), "%" PRIuMAX, (uintmax_t)file->st_ino);
    return json_pack("{s:s,s:s}", "dev", device, "ino", inode);
}

static int
managed_cold_witness(struct app_state *app)
{
    const struct snag_session *session = &app->session;
    const char *instance = app->ui.view_instance;
    char revision[SNAG_AUTH_REVISION_MAX + 1u] = "";
    snag_file_info before[3];
    if (!snag_hex_is_lower(session->id, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(instance, SNAG_ID_HEX_LEN) || session->next_seq < 2u ||
        session->next_seq - 1u > INT64_MAX || !prepare_shutdown_binary_settled(session) ||
        !managed_cold_files(session, before) ||
        (app->managed_subscription_primary &&
            !managed_subscription_auth_current(app, revision))) {
        return snag_errno(ESTALE);
    }

    uint64_t seq = session->next_seq - 1u;
    char frontier[SNAG_SHA256_HEX_LEN + 1u];
    memcpy(frontier, session->prev_sha256, sizeof(frontier));
    json_t *witness = json_pack("{s:i,s:s,s:s,s:o,s:o,s:o,s:{s:I,s:I,s:s}}",
        "schema", 1, "session", session->id, "instance", instance,
        "directory", managed_cold_file_id(&before[0]), "lock", managed_cold_file_id(&before[1]),
        "journal", managed_cold_file_id(&before[2]), "startup", "seq", (json_int_t)seq,
        "end", (json_int_t)session->log_end, "sha256", frontier);
    if (!witness) return -1;
    bool recovery = app->ui.context_recovery != NULL;
    if (recovery) {
        json_t *proof = json_copy(app->ui.context_recovery);
        if (!proof || json_object_set_new(proof, "status", json_string("held")) < 0 ||
            json_object_set(witness, "context_recovery_v1", proof) < 0) {
            json_decref(proof);
            json_decref(witness);
            return -1;
        }
        json_decref(proof);
    }
    if (revision[0] && json_object_set_new(witness, "auth_revision", json_string(revision)) < 0) {
        json_decref(witness);
        return -1;
    }
    char *bytes = json_dumps(witness, JSON_COMPACT);
    json_decref(witness);
    if (!bytes) return -1;

    char stage[sizeof(SNAG_MANAGED_COLD_STAGE_PREFIX SNAG_MANAGED_COLD_STAGE_SUFFIX) +
        SNAG_ID_HEX_LEN];
    (void)snprintf(stage, sizeof(stage),
        SNAG_MANAGED_COLD_STAGE_PREFIX "%s" SNAG_MANAGED_COLD_STAGE_SUFFIX, instance);
    char recovery_file[sizeof(SNAG_MANAGED_RECOVERY_WITNESS_PREFIX ".json") + SNAG_ID_HEX_LEN];
    const char *path = SNAG_MANAGED_COLD_FILE;
    if (recovery) {
        (void)snprintf(recovery_file, sizeof(recovery_file),
            SNAG_MANAGED_RECOVERY_WITNESS_PREFIX "%s.json", instance);
        path = recovery_file;
    }
    size_t length = strlen(bytes);
    snag_file_info named;
    bool replace = snag_lstat_at(session->dir_fd, path, &named) == 0;
    if (length >= SNAG_MANAGED_COLD_WITNESS_BYTES ||
        (!replace && errno != ENOENT) ||
        (replace && (recovery || !app->managed_resume || !S_ISREG(named.st_mode) ||
            named.st_uid != getuid() || (named.st_mode & 077u) || named.st_nlink != 1))) {
        free(bytes);
        return snag_errno(ESTALE);
    }
    int fd = snag_create_private_at(session->dir_fd, stage, true);
    bool staged = fd >= 0;
    bool saved = staged && snag_write_full(fd, bytes, length) == 0 &&
        snag_write_full(fd, "\n", 1u) == 0 &&
        (recovery ? fsync(fd) : snag_sync_file(fd)) == 0;
    free(bytes);
    if (saved && recovery) {
        saved = snag_link_at(session->dir_fd, stage, session->dir_fd, path) == 0 &&
            snag_unlink_at(session->dir_fd, stage, false) == 0;
        if (saved) {
            staged = false;
            saved = fsync(session->dir_fd) == 0;
        }
    } else if (saved && snag_rename_at(session->dir_fd, stage, session->dir_fd, path) == 0) {
        staged = false;
        saved = snag_sync_dir(session->dir_fd) == 0;
    } else {
        saved = false;
    }
    snag_file_info installed;
    saved = saved && snag_lstat_at(session->dir_fd, path, &named) == 0 &&
        managed_cold_identity(fd, &named, false, &installed) && installed.st_nlink == 1;
    if (fd >= 0 && close(fd) < 0) saved = false;
    if (staged) (void)snag_unlink_at(session->dir_fd, stage, false);
    if (!saved) return -1;

    snag_file_info after[3];
    char current[SNAG_AUTH_REVISION_MAX + 1u];
    if (snag_lstat_at(session->dir_fd, path, &named) < 0 ||
        !snag_file_unchanged(&installed, &named) || !managed_cold_files(session, after) ||
        seq != session->next_seq - 1u || strcmp(frontier, session->prev_sha256) ||
        !prepare_shutdown_binary_settled(session) ||
        (revision[0] && (!managed_subscription_auth_current(app, current) ||
            strcmp(current, revision)))) {
        return snag_errno(ESTALE);
    }
    for (size_t i = 0u; i < 3u; ++i) {
        if (before[i].st_dev != after[i].st_dev || before[i].st_ino != after[i].st_ino)
            return snag_errno(ESTALE);
    }
    return 0;
}

static bool
read_recovery_startup(const json_t *value, struct snag_journal_cursor *startup)
{
    uint64_t seq, end;
    const char *sha = snag_json_bounded_string(json_object_get(value, "sha256"),
        SNAG_SHA256_HEX_LEN);
    if (!snag_json_exact_keys(value, "seq end sha256") ||
        snag_json_integer_u64(value, "seq", &seq) < 0 || !seq ||
        snag_json_integer_u64(value, "end", &end) < 0 || end <= SNAG_BINARY_HEADER_SIZE ||
        end > INT64_MAX || !snag_hex_is_lower(sha, SNAG_SHA256_HEX_LEN)) return false;
    *startup = (struct snag_journal_cursor){.next_seq = seq + 1u, .offset = (int64_t)end};
    memcpy(startup->prev_sha256, sha, sizeof(startup->prev_sha256));
    return true;
}

static json_t *
read_released_witness(const struct snag_session *session, const char *path, snag_file_info *stamp)
{
    int fd = snag_open_read_security_at(session->dir_fd, path, false);
    if (fd < 0) return NULL;
    snag_file_info named;
    char bytes[SNAG_MANAGED_COLD_WITNESS_BYTES];
    bool valid = snag_lstat_at(session->dir_fd, path, &named) == 0 &&
        managed_cold_identity(fd, &named, false, stamp) && stamp->st_nlink == 1u &&
        (stamp->st_mode & 0777u) == 0600u && stamp->st_size > 1 &&
        stamp->st_size <= (int64_t)sizeof(bytes) &&
        snag_pread(fd, bytes, (size_t)stamp->st_size, 0) == stamp->st_size &&
        bytes[stamp->st_size - 1] == '\n' && !memchr(bytes, '\n', (size_t)stamp->st_size - 1u) &&
        !memchr(bytes, '\r', (size_t)stamp->st_size) &&
        snag_lstat_at(session->dir_fd, path, &named) == 0 && snag_file_unchanged(stamp, &named);
    (void)close(fd);
    return valid ? json_loadb(bytes, (size_t)stamp->st_size, JSON_REJECT_DUPLICATES, NULL) : NULL;
}

static bool
released_witness_matches(const struct app_state *app, const struct managed_new *managed,
    const json_t *witness, const snag_file_info files[3], struct snag_journal_cursor *startup)
{
    const struct managed_resume *resume = managed->resume;
    const json_t *proof = json_object_get(witness, "context_recovery_v1");
    const char *operation = snag_json_bounded_string(json_object_get(proof, "operation"),
        SNAG_ID_HEX_LEN);
    const char *predecessor = snag_json_bounded_string(json_object_get(proof, "predecessor"),
        SNAG_ID_HEX_LEN);
    struct snag_journal_cursor floor;
    if (!snag_json_exact_keys(witness,
            "schema session instance directory lock journal startup auth_revision "
            "context_recovery_v1") ||
        !json_is_integer(json_object_get(witness, "schema")) ||
        json_integer_value(json_object_get(witness, "schema")) != 1 ||
        !managed_resume_string(witness, "session", app->session.id) ||
        !managed_resume_string(witness, "instance", resume->released_instance) ||
        !managed_resume_string(witness, "auth_revision", resume->auth_revision) ||
        !snag_json_exact_keys(proof,
            "operation predecessor config_sha256 role cut boundary status") ||
        !snag_hex_is_lower(operation, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(predecessor, SNAG_ID_HEX_LEN) ||
        !strcmp(predecessor, resume->released_instance) ||
        !managed_resume_string(proof, "role", resume->peer_end ? "startup" : "lead") ||
        !managed_resume_string(proof, "status", "held") ||
        !managed_resume_string(proof, "config_sha256", managed->config_sha256) ||
        !read_recovery_startup(json_object_get(proof, "boundary"), &floor) ||
        !read_recovery_startup(json_object_get(witness, "startup"), startup) ||
        floor.next_seq - 1u != app->session.context_recovery_seq ||
        startup->next_seq < floor.next_seq || startup->next_seq > app->session.next_seq ||
        startup->offset < floor.offset || startup->offset > app->session.log_end)
        return false;
    const char *keys[] = {"directory", "lock", "journal"};
    for (size_t i = 0u; i < 3u; ++i) {
        json_t *expected = managed_cold_file_id(&files[i]);
        bool matches = expected && json_equal(expected, json_object_get(witness, keys[i]));
        json_decref(expected);
        if (!matches) return false;
    }
    return true;
}

static int
managed_released_start(struct app_state *app, const struct managed_new *managed,
    char *error, size_t error_size)
{
    struct snag_session *session = &app->session;
    const struct managed_resume *resume = managed->resume;
    char path[sizeof(SNAG_MANAGED_RECOVERY_WITNESS_PREFIX ".json") + SNAG_ID_HEX_LEN];
    (void)snprintf(path, sizeof(path),
        SNAG_MANAGED_RECOVERY_WITNESS_PREFIX "%s.json", resume->released_instance);
    snag_file_info files[3], after[3], witness_stamp, named, config;
    if (!app->managed_team_fallback || app->managed_direct ||
        !(app->managed_fixed_primary_selection || app->ui.managed_peer_startup) ||
        !managed_cold_files(session, files)) goto refuse;
    json_t *witness = read_released_witness(session, path, &witness_stamp);
    if (released_witness_matches(app, managed, witness, files, &app->recovery_startup))
        app->ui.context_recovery = json_copy(json_object_get(witness, "context_recovery_v1"));
    json_decref(witness);
    if (!app->ui.context_recovery || json_object_del(app->ui.context_recovery, "status") < 0 ||
        managed_resume_restore_protection(app, resume, error, error_size) < 0 ||
        !managed_cold_files(session, after) ||
        snag_store_recheck_recovery_files(&app->store, session, &resume->cut) < 0 ||
        !snag_file_unchanged(&files[2], &after[2]) ||
        snag_lstat_at(session->dir_fd, path, &named) < 0 ||
        !snag_file_unchanged(&witness_stamp, &named) ||
        snag_lstat(app->config->source_path, &config) < 0 ||
        !snag_file_unchanged(&app->update_resume_config, &config) ||
        snag_session_binary_checkpoint_capture(session, &app->update_resume_start,
            NULL, NULL, NULL, 0u) < 0 ||
        snag_random_id(app->ui.view_instance) < 0 ||
        !strcmp(app->ui.view_instance, resume->released_instance) ||
        managed_resume_string(app->ui.context_recovery, "predecessor", app->ui.view_instance))
        goto refuse;

    app->recovery_startup.next_seq = session->next_seq;
    app->recovery_startup.offset = session->log_end;
    memcpy(app->recovery_startup.prev_sha256, session->prev_sha256,
        sizeof(app->recovery_startup.prev_sha256));
    app->update_resume_head = app->update_resume_start;
    app->update_resume_journal = after[2];
    /* The old operation is history. The new worker stays held through its FD5
     * join and RUN and cannot release the old operation again. */
    return 0;

refuse:
    return snag_fail(error, error_size, ESTALE, "released recovery evidence changed");
}

static bool
managed_subscription_revision_admitted(void *opaque)
{
    const struct app_state *app = opaque;
    return !atomic_load(&pending_shutdown_signal) && !snag_ui_leaving(&app->ui) &&
        managed_team_auth_directory_current(app);
}

static bool
managed_subscription_initialize_revision(struct app_state *app)
{
    const struct snag_provider_config *codex = &app->config->providers[1];
    uint64_t started = snag_monotonic_ms();
    uint64_t deadline = managed_subscription_deadline(app);
    struct snag_auth_tokens attached = {0};
    bool initialized = snag_auth_load(app->store.root_fd, codex, &attached, NULL, 0u) == 0 &&
        snag_auth_initialize_revision(codex, &attached, deadline,
            managed_subscription_revision_admitted, app,
            app->managed_subscription_auth_revision) == 0;
    snag_auth_clear(&attached);
    return initialized && managed_subscription_charge(app, started);
}
#endif

const struct snag_wire_secrets *
snag_app_managed_chat_secrets(struct app_state *app, uint64_t deadline)
{
    if (!snag_app_typed_subscription(app) || app->managed_subscription_protection_failed)
        return NULL;
    struct snag_secret_set *live = &app->managed_subscription_secrets;
    if (app->managed_direct) {
        struct snag_auth_tokens tokens;
        char revision[SNAG_AUTH_REVISION_MAX + 1u];
        bool retained = managed_subscription_sample(app, &tokens, revision) &&
            snag_secret_set_build_until(live, NULL, &tokens.credential, deadline, NULL, 0u) == 0;
        snag_auth_clear(&tokens);
        if (!retained) return NULL;
    }
    return live->wire.count && checked_direct_literals(live, deadline) ? &live->wire : NULL;
}

static bool
managed_direct_unsent_masks(struct app_state *app, const struct snag_credential *credential)
{
    uint64_t started = snag_monotonic_ms();
    uint64_t deadline = managed_subscription_deadline(app);
    struct snag_secret_set *live = &app->managed_subscription_secrets;
    struct snag_secret_set *turn = &app->protected_turn.secrets;
    return snag_app_managed_chat_secrets(app, deadline) &&
        (!credential->len ||
            (!strcmp(credential->account_id, app->managed_subscription_account) &&
                snag_secret_set_build_until(live, NULL, credential, deadline, NULL, 0u) == 0)) &&
        snag_secret_set_merge_until(turn, live, deadline, NULL, 0u) == 0 &&
        checked_direct_literals(turn, deadline) && managed_subscription_charge(app, started);
}

bool
snag_app_managed_chat_masks(
    struct app_state *app, struct snag_secret_set *masks, uint64_t deadline, char *revision)
{
    const struct snag_secret_set *live = &app->managed_subscription_secrets;
    bool retained = snag_app_managed_chat_secrets(app, deadline) &&
        managed_subscription_sources_current(app, revision) &&
        snag_secret_set_limit(masks, SNAG_WIRE_BODY_MAX) == 0 &&
        snag_secret_set_merge_until(masks, live, deadline, NULL, 0u) == 0;
    if (retained) masks->checked_config = true;
    return retained;
}

bool
snag_app_managed_chat_snapshot(
    const struct app_state *app, struct snag_secret_set *masks, uint64_t deadline, char *revision)
{
    const struct snag_secret_set *live = &app->managed_subscription_secrets;
    if (!snag_app_typed_subscription(app) || app->managed_subscription_protection_failed ||
        !checked_direct_literals(live, deadline)) {
        return false;
    }

    struct snag_auth_tokens tokens;
    bool retained = false;
    if (managed_subscription_sample(app, &tokens, revision) &&
        (!app->managed_direct || !app->session.response_open ||
            !strcmp(revision, app->managed_direct_dispatch_revision))) {
        for (size_t i = 0u; i < live->wire.count; ++i)
            retained |= !strcmp(live->wire.values[i], tokens.credential.value);
    }
    snag_auth_clear(&tokens);
    if (!retained || snag_secret_set_limit(masks, SNAG_WIRE_BODY_MAX) < 0 ||
        snag_secret_set_merge_until(masks, live, deadline, NULL, 0u) < 0) {
        return false;
    }
    masks->checked_config = true;
    return true;
}

void
managed_subscription_protection_lost(struct app_state *app)
{
    app->direct_history.ineligible = true;
    if (!app->managed_subscription_primary || app->managed_subscription_protection_failed) return;
    app->managed_subscription_protection_failed = true;
    app->managed_subscription_local_ms = 0u;
    snag_secret_set_free(&app->managed_subscription_secrets);
    if (snag_app_typed_subscription(app)) protected_turn_hold(app);
}

static bool
managed_subscription_capture(struct app_state *app, const struct snag_credential *credential,
    const struct snag_secret_set *transport)
{
    struct snag_auth_tokens tokens;
    bool subscription;

    if (!app->managed_subscription_primary) return true;
    subscription = app->turn_provider->auth == SNAG_AUTH_CHATGPT;
    if (credential && credential->len && subscription &&
        (!credential->account_id[0] ||
            strcmp(credential->account_id, app->managed_subscription_account))) {
        managed_subscription_protection_lost(app);
        return false;
    }
    uint64_t started = snag_monotonic_ms();
    uint64_t deadline = managed_subscription_deadline(app);
    snag_auth_clear(&tokens);
    if (subscription &&
        (snag_auth_load(app->store.root_fd, app->turn_provider, &tokens, NULL, 0u) != 0 ||
            !tokens.credential.len ||
            strcmp(tokens.credential.account_id, app->managed_subscription_account))) {
        snag_auth_clear(&tokens);
        managed_subscription_protection_lost(app);
        return false;
    }
    if (app->managed_subscription_protection_failed) {
        snag_auth_clear(&tokens);
        return true;
    }
    if (credential && credential->len &&
        snag_secret_set_build_until(&app->managed_subscription_secrets, NULL, credential,
            deadline, NULL, 0u) < 0)
        goto retention_lost;
    if (transport && snag_secret_set_merge_until(&app->managed_subscription_secrets,
                         transport, deadline, NULL, 0u) < 0)
        goto retention_lost;
    if (subscription && snag_secret_set_build_until(&app->managed_subscription_secrets, NULL,
                            &tokens.credential, deadline, NULL, 0u) < 0)
        goto retention_lost;
    snag_auth_clear(&tokens);
    (void)managed_subscription_charge(app, started);
    return true;
retention_lost:
    snag_auth_clear(&tokens);
    managed_subscription_protection_lost(app);
    return true;
}
#endif

#ifdef __linux__
static void
capture_managed_auth_directory(struct app_state *app, const struct snag_config *config)
{
    const struct snag_provider_config *codex = snag_config_provider(config, "codex");
    snag_file_info info;
    if (!codex || codex->auth != SNAG_AUTH_CHATGPT ||
        strcmp(codex->base_url, SNAG_CHATGPT_BASE) || codex->api_key.kind != SNAG_SECRET_NONE ||
        codex->auth_directory != &app->auth_directory || app->auth_directory.fd < 0 ||
        snag_fstat(app->auth_directory.fd, &info) < 0 || !S_ISDIR(info.st_mode) || !info.st_ino)
        return;
    app->ui.managed_auth_dev = (uint64_t)info.st_dev;
    app->ui.managed_auth_ino = (uint64_t)info.st_ino;
}
#endif

static int
run_owner(const struct snag_cli *cli, const char *program, struct snag_session_process *process,
    int report_fd, struct snag_app_direct *direct, const struct managed_new *managed)
{
    struct snag_cli effective = *cli, saved;
    json_t *saved_options = NULL;
    snag_cli_init(&saved);
    cli = &effective;
    struct app_state app;
    struct snag_shutdown signal_handlers;
    struct snag_config config;
    char error[256] = "";
    const char *invalid_message = error;
    char *dotdir = NULL;
    char *config_path = NULL;
    char *cwd = NULL;
    const char *new_model = NULL;
    const char *new_effort;
    struct snag_model_selection selection = {0};
    bool signal_handlers_installed = false;
    bool managed_subscription = false;
    bool recovering = managed && managed->recovery_operation;
    bool reopening = managed && managed->resume && managed->resume->released_instance;
#if SNAJPAGENT_VM
    bool fork_rows = managed && json_object_get(managed->fork, "rows");
#endif
    int rc = 3;
    memset(&app, 0, sizeof(app));
    app.program = program;
    app.managed_owner = report_fd >= 0;
    app.released_recovery = reopening;
    if (managed) {
        app.managed_config_sha256 = managed->config_sha256;
        app.managed_initial_sha256 = managed->initial_sha256;
        app.irc_supervised = managed->irc_control != NULL;
        app.managed_irc_v2 = app.managed_startup_held = managed->irc_v2;
#if defined(__linux__) && SNAJPAGENT_VM
        app.host_tool = managed->host_tool;
        app.host_tools = managed->host_tools;
#endif
        app.managed_resume = managed->resume != NULL && !recovering;
        app.automatic_work_held = recovering;
        app.managed_primary_selection = managed->allow_primary_selection;
        app.managed_fixed_primary_selection = managed->allow_fixed_primary_selection;
    }
    app.auth_directory.fd = -1;
    app.metrics_started_ms = snag_monotonic_ms();
    app.switch_target = SNAG_RENDER_VIEW_COUNT;
    snag_buf_init(&app.irc_urgent, SNAG_MAX_IRC_SNAPSHOT);
    snag_buf_init(&app.irc_urgent_refs, SNAG_MAX_IRC_SNAPSHOT);
    snag_buf_init(&app.irc_background_refs, SNAG_MAX_IRC_SNAPSHOT);
    snag_buf_init(&app.irc_background, SNAG_MAX_IRC_SNAPSHOT);
    snag_config_init(&config);
    app.turn_instructions = (struct snag_instruction_set){0};
    app.model_cache = (struct snag_model_cache){0};
    snag_store_init(&app.store);
    snag_session_init(&app.session);
    (void)snag_http_init();
    if (snag_ui_init(&app.ui) < 0) {
        if (managed) (void)close(report_fd);
        else owner_report(&report_fd, NULL, "Cannot initialize owner UI");
#if SNAJPAGENT_VM
        direct_report(direct, NULL, "Cannot initialize owner UI");
#endif
        return 3;
    }
#if SNAJPAGENT_VM
    if (direct && snag_ui_session_direct(&app.ui, &direct->channel) < 0) {
        direct_report(direct, NULL, "Cannot start direct owner UI");
        snag_ui_free(&app.ui);
        return 3;
    }
    direct_ui(direct, &app.ui);
#endif /* SNAJPAGENT_VM */
    if (process && snag_ui_session_start(&app.ui, process) < 0) {
        if (managed) (void)close(report_fd);
        else owner_report(&report_fd, NULL, "Cannot start native owner UI");
        snag_ui_free(&app.ui);
        return 3;
    }
    atomic_store(&shutdown_ui, &app.ui);
    snag_ui_send(&app.ui, (struct snag_ui_command){.kind = SNAG_UI_COLOR,
                              .data.value = snag_cli_color(cli, SNAG_COLOR_AUTO)});
    app.cli = cli;
    app.config = &config;
    snag_tools_journal(snag_app_tool_output, snag_app_tool_read, &app);
    app.config_allow_create = cli->config_path == NULL;
    app.execute = cli->execute;
    pending_shutdown_signal = 0;
    if (!direct && snag_shutdown_install(&signal_handlers, mark_shutdown_signal, true) < 0) {
        invalid_message = "cannot install shutdown signal handlers";
        goto invalid;
    }
    signal_handlers_installed = direct == NULL;
    if (!snag_text_locale_init()) {
        invalid_message = "a UTF-8 locale is required";
        goto invalid;
    }
    error[0] = '\0';
    dotdir = snag_app_dotdir(cli->dotdir, error, sizeof(error));
    if (!dotdir) {
        invalid_message = error[0] ? error : "dotdir is unavailable";
        goto invalid;
    }
    if (cli->auth_dir) {
        app.auth_directory.fd = snag_auth_directory_open(cli->auth_dir, error, sizeof(error));
        if (app.auth_directory.fd < 0) goto invalid;
    }
    if (cli->resume) {
        int store_open = managed && managed->resume ?
            snag_store_open_existing(&app.store, dotdir, error, sizeof(error)) :
            snag_store_open(&app.store, dotdir, error, sizeof(error));
        if (store_open < 0) goto fail;
        if (managed && managed->resume) {
#if defined(__linux__) && SNAJPAGENT_VM
            if (recovering)
                rc = snag_store_prepare_recovery_owner(&app.store, &app.session, cli->resume_id,
                    &managed->resume->cut, error, sizeof(error));
            else if (reopening)
                rc = snag_store_reopen_released_recovery(&app.store, &app.session, cli->resume_id,
                    &managed->resume->cut, error, sizeof(error));
            else
#endif
                rc = snag_session_open_managed_resume(&app.store, &app.session, cli->resume_id,
                    &managed->resume->cut, error, sizeof(error));
        } else if (cli->session_name) {
            char id[SNAG_ID_HEX_LEN + 1u];
            rc = snag_store_find_name(
                &app.store, cli->session_name, id, list_row, &app, error, sizeof(error));
            if (!rc) rc = snag_session_open(&app.store, &app.session, id, error, sizeof(error));
        } else if (cli->resume_id)
            rc = snag_session_open(&app.store, &app.session, cli->resume_id, error, sizeof(error));
        else if (cli->last)
            rc = snag_session_open_last(&app.store, &app.session, error, sizeof(error));
        else
            rc = pick_session(&app, error, sizeof(error));
        if (rc == 1) {
            (void)snag_ui_text(&app.ui, SNAG_UI_WARNING, error);
            rc = 0;
            goto out;
        }
        if (rc < 0) {
            goto fail;
        }
#if SNAJPAGENT_VM
        if (managed && managed->resume)
            fork_rows = json_object_get(app.session.fork, "rows") != NULL;
#endif
        if (!(managed && managed->resume) && snag_app_restore_resume_options(
                &effective, &saved, &app.session, &saved_options, error, sizeof(error)) < 0)
            goto invalid;
    }
    app.config_allow_create = cli->config_path == NULL;
    if (managed) {
#if defined(__linux__) && SNAJPAGENT_VM
        if ((managed->update_operation || recovering || reopening) &&
            snag_lstat(cli->config_path, &app.update_resume_config) < 0)
            goto invalid;
#endif
        if (snag_config_load_snapshot(&config, cli->config_path, dotdir, managed->config_sha256,
                error, sizeof(error)) < 0)
            goto invalid;
        bool team_fallback = managed->irc_v2 && config.fallback_model[0];
        bool direct_primary = false;
#if defined(__linux__) && SNAJPAGENT_VM
        direct_primary = (app.irc_supervised || fork_rows) && !managed->allow_primary_selection &&
            (managed->irc_v2 || !managed->host_tool) && (!managed->fork || fork_rows) &&
            managed_direct_config(&config, managed->irc_v2);
        if (direct_primary && !snag_provider_dispatch_guard_available()) {
            (void)snag_errorf(error, sizeof(error),
                "Protected subscription Direct requires libcurl 7.80 or later");
            goto invalid;
        }
        if (fork_rows && !managed->resume && app.irc_supervised && !managed->irc_v2 &&
            !direct_primary) {
            goto invalid;
        }
#endif
        if (!direct_primary && (!(managed->allow_primary_selection || team_fallback ?
                managed_selection_config(&config, &managed_subscription) :
                managed_gateway_config(&config, false)) ||
            (team_fallback &&
                (!managed_subscription || config.providers[1].leading_instructions))))
            goto invalid;
        if (managed->irc_v2 &&
            snag_config_provider(&config, config.provider)->leading_instructions)
            goto invalid;
        if (app.managed_fixed_primary_selection && !team_fallback && !direct_primary)
            goto invalid;
        config.auto_update = false;
        config.allow_model_change = false;
        app.ui.managed_new_select = managed->allow_primary_selection;
        app.ui.managed_new_off = !managed->allow_primary_selection;
        if (managed->goal_policy) {
            app.ui.goal_policy.selectable = managed->allow_primary_selection;
            app.ui.goal_policy.phase = managed->resume || managed->fork ?
                SNAG_GOAL_POLICY_HELD : SNAG_GOAL_POLICY_ACTIVE;
        }
#if SNAJPAGENT_VM
        app.managed_subscription_primary = managed_subscription || direct_primary;
        app.managed_team_fallback = team_fallback;
        app.managed_direct = direct_primary;
#endif
        snag_ui_managed_initial_pending(&app.ui, managed->initial_sha256 != NULL);
    } else if (snag_config_load(&config, cli->config_path, dotdir, error, sizeof(error)) < 0) {
        goto invalid;
    }
    if (direct && snag_ui_leaving(&app.ui)) {
        rc = 0;
        goto out;
    }
    bool model_none = !strcmp(cli->model ? cli->model
        : cli->resume ? app.session.default_model : config.model, "none");
    if (!cli->list && !model_none && ((!config.provider_count) ||
                          (cli->provider && !snag_config_provider(&config, cli->provider)))) {
        invalid_message = cli->provider ? "--provider names an unconfigured provider"
                                        : "no provider is configured; run snajpagent login";
        goto invalid;
    }
    config_path = snag_config_path(cli->config_path, dotdir, error, sizeof(error));
    if (!config_path) goto invalid;
    if (!cli->resume && snag_store_open(&app.store, dotdir, error, sizeof(error)) < 0) goto fail;
    if (snag_auth_config_open(app.store.root_fd, cli->auth_dir ? &app.auth_directory : NULL,
            &config, error, sizeof(error)) < 0) {
        goto invalid;
    }
#if SNAJPAGENT_VM
    if (app.managed_subscription_primary &&
        managed_subscription_protection_open(&app, error, sizeof(error)) < 0)
        goto invalid;
#ifdef __linux__
    if (managed && managed->initial_sha256 && !managed->peer && !managed->resume &&
        !managed->fork && snag_app_typed_subscription(&app) &&
        !app.managed_subscription_auth_revision[0] &&
        !managed_subscription_initialize_revision(&app))
        goto invalid;
#endif
    if (snag_app_typed_subscription(&app) && !managed_typed_subscription_current(&app))
        goto invalid;
    if (managed && managed->fork && !fork_rows &&
        !managed_fork_fields_safe(&config, managed->fork)) {
        invalid_message = "managed fork snapshot cannot be inherited safely";
        goto invalid;
    }
    if (managed && (!managed->resume || recovering)) {
        app.protected_turn.enabled =
            managed_protected_masks(&app, &app.protected_turn.secrets);
        if (!app.protected_turn.enabled) protected_turn_hold(&app);
        if (managed->irc_v2 || fork_rows) app.protected_turn.rich = true;
        app.protected_turn.turn.mixed = app.managed_team_fallback;
        app.protected_turn.turn.direct_subscription = app.managed_direct;
    }
    if (fork_rows && !managed->resume && (!app.protected_turn.enabled ||
            !managed_fork_rows_safe(managed->fork, &app.protected_turn.secrets,
                snag_monotonic_ms() + MANAGED_SUBSCRIPTION_LOCAL_BUDGET_MS))) {
        invalid_message = "managed fork snapshot cannot be inherited safely";
        goto invalid;
    }
    if ((app.managed_resume || recovering) &&
        (app.managed_subscription_primary != (managed->resume->auth_revision[0] != '\0') ||
            (app.managed_subscription_primary &&
                strcmp(app.managed_subscription_auth_revision,
                    managed->resume->auth_revision)))) {
        invalid_message = "managed resume credential revision changed";
        goto invalid;
    }
    if (app.managed_subscription_primary) {
        app.provider_transport.expected_account = app.managed_subscription_account;
        app.provider_transport.private_mixed_diagnostics = true;
    }
    if (app.managed_direct && !app.managed_resume && !recovering) {
        if (fork_rows) {
            if (managed_fork_direct_start(&app) < 0) goto invalid;
        } else if (managed_direct_start(&app, error, sizeof(error)) != 0) {
            goto invalid;
        }
    }
#endif
#ifdef __linux__
    if (managed) capture_managed_auth_directory(&app, &config);
#endif
    app.mcp = snag_mcp_open(app.store.root_fd, &config);
    if (!app.mcp) goto fail;
    if (cli->update_model_cache) {
        if (refresh_model_cache(&app, NULL, error, sizeof(error)) < 0) goto fail;
    } else {
        app.settings_catalog_current = snag_model_cache_load(&app.store, &app.model_cache,
            app.capacity_cache_error, sizeof(app.capacity_cache_error)) == 0;
    }
    app.config_path = config_path;
    app.irc_file_config = config.irc;
    snag_ui_send(&app.ui, (struct snag_ui_command){.kind = SNAG_UI_COLOR,
                              .data.value = snag_cli_color(cli, config.color)});
    snag_ui_send(&app.ui, (struct snag_ui_command){.kind = SNAG_UI_MARKDOWN,
                              .data.value = snag_cli_markdown(cli, config.markdown)});
    if (!cli->list && snag_irc_apply_cli(&config, cli, error, sizeof(error)) < 0) goto invalid;
    if (app.irc_supervised && (!config.irc.room_name[0] || !config.irc.model_nick[0] ||
            !config.irc.operator_nick[0] || config.irc.model_nick_implicit ||
            config.irc.operator_nick_implicit || snag_irc_enabled(&config))) {
        goto invalid;
    }
    app.networked = !cli->execute && !cli->list && snag_irc_enabled(&config);
    snag_ui_send(&app.ui, (struct snag_ui_command){.kind = SNAG_UI_COMMANDS,
                              .data.commands = {snag_commands, snag_command_count()}});
    if (!cli->execute && (app.networked || cli->view) &&
        snag_ui_send(&app.ui, (struct snag_ui_command){.kind = SNAG_UI_VIEW,
            .data.value = cli->view == SNAG_CLI_VIEW_ROLLOUT ? SNAG_RENDER_ROLLOUT :
                SNAG_RENDER_CHAT}) < 0)
        goto out;
    snag_ui_send(&app.ui,
        (struct snag_ui_command){.kind = SNAG_UI_PAUSE,
            .data.timing = {config.typing_pause_ms, config.prompt_tool_spinner_off_delay_ms}});
    if (snag_ui_set_verbosity(&app.ui, cli->verbosity) < 0) goto out;
    if (!direct && !cli->execute && !cli->list &&
        (snag_isatty(STDIN_FILENO) != 1 || snag_isatty(STDERR_FILENO) != 1)) {
        invalid_message = "interactive mode requires terminal stdin and stderr; use -e for scripts";
        goto invalid;
    }
    new_model = effective_model(config.model);
    new_effort = cli->effort ? cli->effort : config.reasoning_effort;
    if (cli->model && model_none) {
        new_model = "none";
        selection.provider = snag_config_provider(&config, cli->provider);
    } else if (cli->model) {
        if (snag_model_select_selector(&app.model_cache, &config, cli->model,
                snag_config_provider(&config, cli->provider), new_effort, &selection, error,
                sizeof(error)) < 0) {
            goto invalid;
        }
        new_model = effective_model(selection.model);
        new_effort = cli->effort ? cli->effort : selection.effort;
        struct snag_model_capacity capacity;
        struct snag_context_choice current = {app.session.context_mode, app.session.context_tokens};
        if (snag_app_context_preview(&app, selection.provider, new_model,
                selection.context_set ? &selection.context : &current,
                &capacity, error, sizeof(error)) < 0)
            goto invalid;
    }
    if ((!cli->resume || cli->effort || cli->model) && !snag_app_resolve_effort(new_effort)) {
        invalid_message = "reasoning effort is empty, oversized, or invalid UTF-8";
        goto invalid;
    }
#ifdef SNAJPAGENT_UPDATE_URL
    if (!cli->list && config.auto_update) (void)snag_ui_update(&app.ui, program, config.update_url);
#endif
    /* The launch directory does not silently choose the agent's file root.
     * New sessions begin at HOME; recorded roots survive a resume. */
    char *home = snag_home_directory();
    cwd = home ? snag_cwd_resolve(home, "home", error, sizeof(error)) : NULL;
    free(home);
    if (!cwd)
        (void)snag_errorf(
            error, sizeof(error), "cannot use the home directory as the default working directory");
    if (!cwd) goto fail;
    if (cli->list) {
        rc = snag_store_list(&app.store, NULL, cli->list_stored, list_columns(&app), list_row, &app,
                 error, sizeof(error)) < 0
                 ? 3
                 : 0;
        if (rc) (void)snag_ui_text(&app.ui, SNAG_UI_ERROR, error);
        goto out;
    }
    if (cli->resume) {
        const struct snag_provider_config *resume_provider;
        const char *resume_model;
        resume_provider = cli->model
                              ? selection.provider
                              : snag_config_provider(&config,
                                    cli->provider ? cli->provider : app.session.default_provider);
        resume_model = cli->model ? new_model : app.session.default_model;
        if (!resume_provider && !model_none) {
            invalid_message = "selected provider is not configured; use --provider NAME";
            goto invalid;
        }
        if (!cli->execute &&
            validate_prompt_values(&app.ui, &config, resume_provider,
                cli->model ? new_model : app.session.default_model,
                snag_app_resolve_effort(
                    cli->model || cli->effort ? new_effort : app.session.default_effort),
                app.session.name) < 0) {
            invalid_message = "configured prompt cannot be rendered with the current selection";
            goto invalid;
        }
        if (app.managed_resume || recovering) {
            const char *resume_effort = snag_app_resolve_effort(app.session.default_effort);
            if (app.managed_irc_v2 && managed->goal_policy != app.session.goal_work_enabled) {
                invalid_message = "managed resume goal accounting mode changed";
                goto invalid;
            }
            bool idle = !app.session.active_turn && !app.session.pending_input &&
                !app.session.pending_controls && !app.session.pending_queue_count &&
                !app.session.pending_steering_count && !app.session.pending_call_count &&
                !app.session.process_count && !app.session.timer_id[0] &&
                !json_object_size(app.session.timers) && !snag_ui_active_goal_count(&app.session);
            bool eligible = managed->update_operation ?
                snag_session_update_cut_eligible(&app.session) : idle;
            if (!eligible || snag_cwd_probe(app.session.cwd) != 0) {
                invalid_message = managed->update_operation ?
                    "managed update target is not an eligible closed owner" :
                    "managed resume target is not a settled idle owner";
                goto invalid;
            }
            if (!resume_provider || !resume_effort ||
                provider_model_is_alias(resume_provider, resume_model) ||
                !snag_model_primary_allowed(NULL, &config, resume_provider,
                    snag_provider_catalog_protocol(resume_provider), resume_model,
                    resume_effort)) {
                invalid_message = "managed resume primary selection is unavailable";
                goto invalid;
            }
#if SNAJPAGENT_VM
            if (app.managed_fixed_primary_selection) {
                if (!managed_fixed_primary_pair(&app, resume_provider, resume_model,
                        resume_effort) || app.session.fallback_model[0])
                    goto invalid;
            } else if (snag_app_typed_subscription(&app) &&
                (resume_provider != snag_config_provider(&config, config.provider) ||
                    strcmp(resume_model, config.model) ||
                    strcmp(resume_effort, snag_app_resolve_effort(config.reasoning_effort)) ||
                    app.session.fallback_model[0]))
                goto invalid;
#endif
            app.automatic_work_held = true;
#if defined(__linux__) && SNAJPAGENT_VM
            if (recovering) {
                if (managed_context_start(&app, managed, error, sizeof(error)) < 0)
                    goto invalid;
                app.managed_original_input_sequence = managed->resume->initial_seq;
                memcpy(app.managed_original_input_request, managed->resume->initial_request,
                    sizeof(app.managed_original_input_request));
            }
#endif
#if SNAJPAGENT_VM
            if (!recovering) {
                app.managed_original_input_sequence = managed->resume->initial_seq;
                memcpy(app.managed_original_input_request, managed->resume->initial_request,
                    sizeof(app.managed_original_input_request));
                if (managed->resume->peer_end) {
                    app.ui.managed_peer_startup = snag_history_startup(managed->resume->peer_end,
                        managed->resume->peer_sha256, managed->context_sha256);
                    if (!app.ui.managed_peer_startup) goto invalid;
                }
                int restored;
#if defined(__linux__)
                if (reopening)
                    restored = managed_released_start(&app, managed, error, sizeof(error));
                else
#endif
                    restored = managed_resume_restore_protection(
                        &app, managed->resume, error, sizeof(error));
                if (restored < 0) {
                    invalid_message = error;
                    goto invalid;
                }
                if (app.managed_direct &&
                    ((fork_rows || managed->update_operation) ? managed_fork_direct_start(&app) :
                        managed_direct_start(&app, error, sizeof(error))) != 0)
                    goto invalid;
#if defined(__linux__)
                if (managed->update_operation) {
                    snag_file_info files[3], current_config;
                    if (!managed_typed_resume_lane(&app) || !update_resume_queue_matches(&app) ||
                        !managed_cold_files(&app.session, files) ||
                        snag_session_binary_checkpoint_capture(
                            &app.session, &app.update_resume_start, NULL, NULL, NULL, 0u) < 0 ||
                        snag_lstat(config.source_path, &current_config) < 0 ||
                        !snag_file_unchanged(&app.update_resume_config, &current_config))
                        goto invalid;
                    app.update_resume_journal = files[2];
                    app.update_resume_head = app.update_resume_start;
                    app.ui.update_resume.operation = managed->update_operation;
                    app.ui.update_resume.cut = (struct snag_journal_cursor){
                        .offset = app.session.log_end, .next_seq = app.session.next_seq,
                    };
                    memcpy(app.ui.update_resume.cut.prev_sha256, app.session.prev_sha256,
                        sizeof(app.ui.update_resume.cut.prev_sha256));
                }
#endif
                app.managed_resume_hold_seq = app.session.next_seq;
            }
#endif
        } else {
            if (recover_session(&app, error, sizeof(error)) < 0) goto fail;
            if (snag_app_recover_cwd(&app, error, sizeof(error)) < 0) goto fail;
            app.history_orientation = SNAG_HISTORY_ORIENTATION_RECOVERY;
            if (snag_app_running_resume(&app) < 0) goto fail;
            app.history_recovery_rebase = app.session.active_turn;
            app.goal_armed = snag_goals_status(&app.session) == SNAG_GOAL_ACTIVE;
            if ((cli->provider || cli->model || cli->effort) &&
                record_model_selection(&app, resume_provider ? resume_provider->name : "none",
                    resume_model,
                    cli->model || cli->effort ? new_effort : app.session.default_effort, error,
                    sizeof(error)) < 0)
                goto fail;
        }
        app.turn_model = app.session.default_model;
        app.turn_effort = snag_app_resolve_effort(app.session.default_effort);
        app.turn_provider = next_provider(&app);
    } else {
        const struct snag_provider_config *selected_provider =
            cli->model ? selection.provider
                       : snag_config_provider(&config, cli->provider        ? cli->provider
                                                       : config.provider[0] ? config.provider
                                                                            : NULL);
        if (!cli->execute && validate_prompt_values(&app.ui, &config, selected_provider, new_model,
                                 snag_app_resolve_effort(new_effort), cli->session_name) < 0) {
            invalid_message = "configured prompt cannot be rendered with the current selection";
            goto invalid;
        }
        app.session.goal_work_enabled = managed && managed->goal_policy;
        int prepared = managed && managed->fork
            ? snag_session_prepare_fork(&app.session,
                  snag_json_string(managed->fork, "child"), cwd,
                  selected_provider ? selected_provider->name : "none", new_model, new_effort,
                  managed->fork, error, sizeof(error))
            : snag_session_prepare(&app.session, cwd,
                  selected_provider ? selected_provider->name : "none", new_model, new_effort,
                  error, sizeof(error));
        if (prepared < 0) {
            goto fail;
        }
#if SNAJPAGENT_VM
        if (app.managed_irc_v2 && (!app.protected_turn.enabled ||
                !member_resume_sources(&app, &app.protected_turn.secrets)))
            goto invalid;
        if (managed && managed->peer) {
            /* Keep creation in its own durable batch so its digest anchors peer history. */
            struct snag_journal_cursor startup;
            if (snag_session_persist(&app.store, &app.session, error, sizeof(error)) < 0 ||
                snag_session_history_cursor_before(&app.session, 2u, &startup,
                    error, sizeof(error)) < 0)
                goto fail;
            app.ui.managed_peer_startup = snag_history_startup((uint64_t)startup.offset,
                startup.prev_sha256, managed->context_sha256);
            if (!app.ui.managed_peer_startup) goto fail;
        }
#endif
        if (managed && managed->fork) {
            snag_context_start_new(&app.session);
#if SNAJPAGENT_VM
            app.managed_original_input_sequence = 2u;
            memcpy(app.managed_original_input_request, snag_json_string(managed->fork, "operation"),
                sizeof(app.managed_original_input_request));
            app.protected_turn.turn.last_close = 2u;
            if (!fork_rows) {
                app.direct_history.armed = true;
                direct_protection_pair(app.direct_history.covered_pairs,
                    snag_json_string(managed->fork, "user"),
                    snag_json_string(managed->fork, "assistant"));
            }
#endif
        }
        if (cli->session_name &&
            (commit_event(&app, "session_named", json_pack("{s:s}", "name", cli->session_name),
                 error, sizeof(error)) < 0 ||
                persist_session(&app, error, sizeof(error)) < 0))
            goto fail;
        if (!managed || !managed->fork) snag_context_start_new(&app.session);
        app.turn_model = app.session.default_model;
        app.turn_effort = snag_app_resolve_effort(app.session.default_effort);
        app.turn_provider = selected_provider;
    }
    (void)refresh_metrics(&app, true);
    if (selection.context_set &&
        record_context_selection(&app, &selection.context, error, sizeof(error)) < 0)
        goto fail;
    app.resume_options_ready = !app.managed_resume && !recovering;
    if (app.resume_options_ready && snag_app_save_resume_options(&app, error, sizeof(error)) < 0)
        goto fail;
    if (direct && snag_ui_leaving(&app.ui)) {
        rc = 0;
        goto out;
    }
    if (!cli->execute && !managed) {
        if (snag_irc_open(&app.irc, &config, app.session.cwd, snag_app_irc_event,
                snag_app_irc_trace, &app, error, sizeof(error)) < 0 ||
            snag_irc_bind_conversations(app.irc, app.session.irc_conversations) < 0 ||
            snag_app_irc_restore(&app, error, sizeof(error)) < 0 ||
            ((cli->resume || config.irc.listen_explicit) &&
                snag_app_irc_snapshot(&app, "join", error, sizeof(error)) < 0)) {
            (void)snag_ui_text(&app.ui, SNAG_UI_ERROR, error[0] ? error : "IRC startup failed");
            rc = 3;
            goto out;
        }
    }
#if defined(__linux__) && SNAJPAGENT_VM
    /* Recovery retains the saved conversations as history and starts fresh routes. */
    if (app.irc_supervised &&
        (snag_irc_open_managed(&app.irc, &config, app.session.cwd, snag_app_irc_event,
                snag_app_irc_trace, &app, error, sizeof(error)) < 0 ||
            snag_irc_bind_conversations(app.irc,
                recovering ? NULL : app.session.irc_conversations) < 0)) {
        goto fail;
    }
    if (app.irc_supervised) {
        app.ui.irc_history_read = snag_app_irc_history_read;
        app.ui.irc_contact = app.managed_irc_v2 && !app.ui.managed_peer_startup;
        app.ui.irc_control_opaque = &app;
    }
#endif
    if (cli->execute) {
        rc = 0;
        if (cli->prompt) {
            bool read_only;
            const char *query = snag_prompt_parse(cli->prompt, &read_only);
            rc = run_submission(&app, query, read_only, !strcmp(cli->prompt, "/retry"), NULL);
        }
        if ((rc == 0 || rc == SNAG_APP_INPUT_READY) &&
            (!cli->prompt || app.session.queue_armed || app.goal_armed || timer_due(&app)))
            rc = run_ready_chains(&app);
        goto out;
    }
    if (snag_ui_open(&app.ui, error, sizeof(error)) < 0) goto fail;
    app.ui.submit_direct = managed != NULL;
    app.ui.goal_access = app.ui.native && !managed && !app.managed_config_sha256;
#if SNAJPAGENT_VM
    app.ui.snapshot_ready_access = !recovering && !reopening && app.ui.native && managed &&
        !managed->fork &&
        !app.session.fork &&
        ((managed->initial_sha256 && !cli->resume) ||
            ((app.managed_resume || (app.managed_irc_v2 && app.ui.managed_peer_startup)) &&
                snapshot_ready_covered(&app)));
#if defined(__linux__)
    app.ui.update_drain_access = app.ui.snapshot_ready_access &&
        managed_typed_resume_lane(&app) && snapshot_ready_covered(&app);
    app.ui.update_goal_pause_access = app.ui.update_drain_access && managed->goal_policy &&
        !app.ui.managed_peer_startup;
#endif
    app.ui.queue_access = app.ui.native && managed && app.session.binary;
#if defined(__linux__)
    bool recovery_room = (recovering || reopening) && app.irc_supervised &&
        app.ui.context_recovery &&
        (app.managed_fixed_primary_selection || app.ui.managed_peer_startup) &&
        !managed->update_operation;
    app.ui.room_reconnect_access = app.ui.native && app.managed_irc_v2 &&
        app.managed_team_fallback && !app.managed_direct && !managed->fork &&
        (recovery_room || (!cli->resume && (app.managed_fixed_primary_selection || managed->peer)));
    /* The released Full lead can prove a passive post-B cut for Send.
     * Held and joining owners still refuse it, and gain no Update access. */
    if (app.ui.room_reconnect_access && recovery_room && app.managed_fixed_primary_selection &&
        !app.ui.managed_peer_startup && !app.session.fork && snapshot_ready_covered(&app))
        app.ui.snapshot_ready_access = true;
#endif
    app.peer_direct_tail = app.managed_irc_v2 && app.ui.managed_peer_startup &&
        app.managed_team_fallback && !app.managed_direct && !app.managed_primary_selection &&
        !strcmp(config.provider, config.providers[0].name) && !app.session.fork;
    app.ui.direct_tail_access = app.ui.native && managed && app.managed_config_sha256 &&
        (!app.managed_subscription_primary || app.peer_direct_tail) && !cli->resume &&
        app.session.binary &&
        app.auth_directory.fd >= 0;
#endif
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
    /* Exercise the same admission on a standalone relay in the transport fixture. */
    if (process && report_fd < 0) app.ui.submit_direct = true;
#endif
#if defined(__linux__) && SNAJPAGENT_VM
    if ((recovering || reopening) && managed_cold_witness(&app) < 0) {
        invalid_message = "Cannot retain managed recovery owner evidence";
        goto report;
    }
#endif
    if ((app.ui.native || app.ui.direct) &&
        ((!snag_app_owner_activation_held(&app) &&
            persist_session(&app, error, sizeof(error)) < 0) ||
            snag_ui_session_listen(&app.ui, &app.session) < 0)) {
        if (!error[0])
            (void)snag_errorf(
                error, sizeof(error), "cannot publish session attachment: %s", strerror(errno));
        goto fail;
    }
    if (snag_app_skills_refresh(&app, error, sizeof(error)) < 0) goto fail;
    (void)snag_ui_history_open(&app.ui, dotdir, app.session.dir_path);
    history_warning(&app);
    bool replay_history = !recovering && !reopening && (cli->resume || app.session.fork);
#if SNAJPAGENT_VM
    /* Protected history already owns the caption and masked rows for this cut. */
    replay_history = replay_history && !app.protected_turn.annotated;
#endif
    if (snag_ui_orientation(&app.ui, &app.session, cli->resume && !recovering && !reopening) < 0 ||
        (replay_history &&
            snag_ui_history(&app.ui, &app.session, config.resume_history_turns) < 0) ||
        (cli->resume && !recovering && !reopening &&
            snag_goals_status(&app.session) != SNAG_GOAL_NONE &&
            snag_app_goal_command(&app, "/goal", false) < 0) ||
        (cli->resume && app.session.pending_queue_count != 0u && !app.session.queue_armed &&
            app_warning(&app, "queued future turns are paused; use /next to continue FIFO") < 0)) {
        rc = snag_ui_leaving(&app.ui) ? 0 : 6;
        goto out;
    }
#if defined(__linux__) && SNAJPAGENT_VM
    if (managed && report_fd >= 0 && !recovering && !reopening &&
        (managed->initial_sha256 || managed->peer || managed->resume || fork_rows) &&
        managed_cold_witness(&app) < 0) {
        invalid_message = "Cannot retain managed owner startup evidence";
        goto report;
    }
#endif
    if (!app.managed_irc_v2) owner_report(&report_fd, app.session.id, NULL);
#if defined(__linux__) && SNAJPAGENT_VM
    if (app.irc_supervised) {
        int fd = *managed->irc_control;
        if (snag_irc_custody_open_version(&app.irc_custody, fd, app.session.lock_fd,
                app.session.id, app.ui.view_instance, managed->irc_v2 ? 2u : 1u) == 0) {
            *managed->irc_control = -1;
            if (app.ui.room_reconnect_access) {
                snag_irc_custody_enable_room_reconnect(app.irc_custody);
            }
            app.ui.irc_control_fd = fd;
            app.ui.irc_control_service = service_managed_irc;
            app.ui.irc_control_opaque = &app;
        } else {
            (void)close(fd);
            *managed->irc_control = -1;
            if (managed->irc_v2) goto fail;
        }
    }
#endif
    if (app.managed_irc_v2) owner_report(&report_fd, app.session.id, NULL);
#if SNAJPAGENT_VM
    direct_report(direct, app.session.id, NULL);
#endif
    rc = interactive_loop(&app, cli->prompt);
    goto out;
invalid:
    rc = 2;
    goto report;
fail:
    rc = 3;
report:
    if (!managed || report_fd < 0) (void)snag_ui_text(&app.ui, SNAG_UI_ERROR, invalid_message);
out:
#if SNAJPAGENT_VM
    revoke_direct_tail(&app);
#endif
    (void)refresh_metrics(&app, true);
    if (managed && report_fd >= 0) {
        (void)close(report_fd);
        report_fd = -1;
    } else {
        owner_report(&report_fd, app.session.log_fd >= 0 ? app.session.id : NULL, invalid_message);
    }
#if SNAJPAGENT_VM
    if (direct && rc)
        direct_report(direct, NULL,
            invalid_message[0] ? invalid_message
                               : "Direct session stopped before startup completed");
#endif
    if (!recovering && !app.shutdown_prepared && !snag_app_owner_activation_held(&app) &&
        app.session.log_fd >= 0 &&
        snag_app_save_resume_options(&app, error, sizeof(error)) < 0) {
        (void)snag_ui_text(&app.ui, SNAG_UI_ERROR, error);
        if (!rc) rc = 3;
    }
    snag_app_transfer_close(&app);
    snag_app_voice_attachment_close(&app);
    if (app.pager) {
        snag_pager_close(app.pager);
        app.pager = NULL;
        free(app.pager_report);
        app.pager_report = NULL;
        (void)snag_ui_external(&app.ui, false, error, sizeof(error));
    }
    snag_app_irc_private_close(&app);
    snag_app_irc_summary_close(&app);
    snag_app_audio_close(&app);
    snag_provider_transport_close(&app.provider_transport);
    (void)snag_app_shutdown(&app);
    /* A POSIX process lock is released by closing any descriptor on its inode. */
    (void)snag_ui_text(&app.ui, SNAG_UI_CLOSE, NULL);
    (void)snag_history_merge(&app.ui.history);
    history_warning(&app);
    snag_irc_close(app.irc);
#if defined(__linux__) && SNAJPAGENT_VM
    snag_irc_custody_retire(app.irc_custody);
#endif
    write_resume_command(&app, program, dotdir);
    if (signal_handlers_installed) snag_shutdown_detach(&signal_handlers);
    atomic_store(&shutdown_ui, NULL);
    snag_tools_shutdown();
    snag_tools_journal(NULL, NULL, NULL);
    json_decref(app.pinned_errors);
    if (app.ui.native || app.ui.direct) {
        /* Stop accepting controllers before releasing the original writer
         * lock. EXIT acknowledges a stopped owner to the frontend. */
        (void)snag_ui_session_listen(&app.ui, NULL);
        snag_session_close(&app.session);
        unsigned char status =
            (unsigned char)(app.shutdown_signal > 0 ? 128 + app.shutdown_signal : rc);
        (void)snag_ui_session_control(&app.ui, SNAG_SESSION_EXIT, &status, 1u);
    }
#if SNAJPAGENT_VM
    direct_ui(direct, NULL);
#endif
    json_decref(app.ui.managed_peer_startup);
    json_decref(app.ui.context_recovery);
    snag_ui_free(&app.ui);
#if SNAJPAGENT_VM
    view_terminal_free(&app);
    clear_direct_tail(&app);
    for (size_t i = 0u; i < sizeof(view_control_names) / sizeof(view_control_names[0]); ++i)
        snag_buf_free(&app.view_control_reports[i]);
#endif
    (void)snag_app_shutdown(&app);
    snag_buf_free(&app.irc_urgent);
    snag_buf_free(&app.irc_urgent_refs);
    snag_buf_free(&app.irc_background_refs);
    snag_buf_free(&app.irc_background);
    json_decref(app.irc_urgent_conversations);
    json_decref(app.irc_turn_conversations);
    json_decref(app.irc_request_conversations);
    json_decref(app.irc_tool_unsettled);
    snag_buf_free(&app.output_cache.data);
    snag_app_clear_partial_public(&app);
    free(app.partial);
    snag_cli_free(&saved);
    json_decref(saved_options);
    free(config_path);
    free(dotdir);
    free(cwd);
    snag_instructions_free(&app.turn_instructions);
    snag_model_cache_free(&app.model_cache);
#if SNAJPAGENT_VM
    protected_turn_hold(&app);
    snag_secret_set_free(&app.managed_subscription_secrets);
#endif
    json_decref(app.draft_content);
    snag_mcp_close(app.mcp);
    snag_session_close(&app.session);
#if defined(__linux__) && SNAJPAGENT_VM
    snag_irc_custody_free_after_unlock(app.irc_custody);
#endif
    snag_store_close(&app.store);
    snag_auth_config_close(&config);
    if (app.auth_directory.fd >= 0) (void)close(app.auth_directory.fd);
    snag_config_free(&config);
    if (signal_handlers_installed) snag_shutdown_finish(&signal_handlers);
    if (app.shutdown_signal > 0 && app.shutdown_signal < 128) rc = 128 + app.shutdown_signal;
    return rc;
}

#if SNAJPAGENT_VM
static void *
direct_main(void *opaque)
{
    struct snag_app_direct *direct = opaque;
    struct snag_cli cli;
    snag_cli_init(&cli);
    cli.dotdir = direct->dotdir;
    cli.resume = direct->resume != NULL;
    cli.resume_id = direct->resume;
    cli.session_name = direct->name;
    int status = run_owner(&cli, direct->program, NULL, -1, direct, NULL);
    snag_cli_free(&cli);
    snag_view_channel_close(&direct->channel);
    (void)pthread_mutex_lock(&direct->lock);
    direct->status = status;
    direct->finished = true;
    (void)pthread_mutex_unlock(&direct->lock);
    return NULL;
}

static void
direct_free(struct snag_app_direct *direct)
{
    free(direct->program);
    free(direct->dotdir);
    free(direct->resume);
    free(direct->name);
    (void)pthread_mutex_destroy(&direct->lock);
    free(direct);
}

struct snag_app_direct *
snag_app_direct_start(const char *program, const char *dotdir, const char *session,
    const char *name, struct snag_view_channel *channel)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&direct_busy, &expected, true)) {
        errno = EBUSY;
        return NULL;
    }
    struct snag_app_direct *direct = calloc(1u, sizeof(*direct));
    if (!direct) goto failed;
    int error = pthread_mutex_init(&direct->lock, NULL);
    if (error) {
        free(direct);
        errno = error;
        goto failed;
    }
    direct->program = strdup(program);
    direct->dotdir = strdup(dotdir);
    direct->resume = session ? strdup(session) : NULL;
    direct->name = name ? strdup(name) : NULL;
    if (!direct->program || !direct->dotdir || (session && !direct->resume) ||
        (name && !direct->name))
        goto strings;
    struct snag_view_channel pair[2];
    if (snag_view_channel_pair(pair) < 0) goto strings;
    direct->channel = pair[1];
    pthread_attr_t attributes;
    error = pthread_attr_init(&attributes);
    if (!error) {
        size_t stack_size = 0u;
        error = pthread_attr_getstacksize(&attributes, &stack_size);
        /* The engine runs the same nested store/provider paths as the main
         * thread. Small libc defaults cannot hold their working frames. */
        if (!error && stack_size < 8u * 1024u * 1024u)
            error = pthread_attr_setstacksize(&attributes, 8u * 1024u * 1024u);
        if (!error) error = pthread_create(&direct->thread, &attributes, direct_main, direct);
        (void)pthread_attr_destroy(&attributes);
    }
    if (error) {
        snag_view_channel_close(&pair[0]);
        snag_view_channel_close(&direct->channel);
        errno = error;
        goto strings;
    }
    *channel = pair[0];
    return direct;
strings:
    direct_free(direct);
failed:
    atomic_store(&direct_busy, false);
    return NULL;
}

enum snag_app_direct_state
snag_app_direct_state(struct snag_app_direct *direct, char session[SNAG_ID_HEX_LEN + 1u],
    char *error, size_t error_size, int *status)
{
    (void)pthread_mutex_lock(&direct->lock);
    memcpy(session, direct->session, sizeof(direct->session));
    if (error && error_size) (void)snprintf(error, error_size, "%s", direct->error);
    *status = direct->status;
    enum snag_app_direct_state state = direct->finished ? SNAG_APP_DIRECT_FINISHED
                                       : direct->ready  ? SNAG_APP_DIRECT_READY
                                                        : SNAG_APP_DIRECT_STARTING;
    (void)pthread_mutex_unlock(&direct->lock);
    return state;
}

void
snag_app_direct_stop(struct snag_app_direct *direct)
{
    if (!direct) return;
    (void)pthread_mutex_lock(&direct->lock);
    direct->stop = true;
    if (direct->ui) snag_ui_request_exit(direct->ui);
    (void)pthread_mutex_unlock(&direct->lock);
}

void
snag_app_direct_free(struct snag_app_direct *direct)
{
    if (!direct) return;
    snag_app_direct_stop(direct);
    (void)pthread_join(direct->thread, NULL);
    direct_free(direct);
    atomic_store(&direct_busy, false);
}
#endif /* SNAJPAGENT_VM */

static int
attachment_candidate(void *opaque, const char *text, size_t length)
{
    (void)opaque;
    return snag_write_full(STDERR_FILENO, text, length);
}

static int
connect_session(void *opaque, const char *prefix, char *selected, char *error, size_t error_size)
{
    const struct snag_cli *cli = opaque;
    struct snag_store store;
    struct snag_session target;
    char *dotdir = snag_app_dotdir(cli->dotdir, error, error_size);
    int peer = -1;
    snag_store_init(&store);
    snag_session_init(&target);
    if (dotdir && snag_store_open(&store, dotdir, error, error_size) == 0 &&
        snag_session_locate(
            &store, &target, prefix, attachment_candidate, NULL, error, error_size) == 0) {
        peer = snag_session_endpoint_connect(target.dir_fd, target.dir_path);
        if (peer >= 0 && selected) memcpy(selected, target.id, sizeof(target.id));
        if (peer < 0)
            (void)snag_errorf(error, error_size,
                "session %s has no reachable native owner (%s); use --resume after it stops",
                target.id, strerror(errno));
    }
    snag_session_close(&target);
    snag_store_close(&store);
    free(dotdir);
    return peer;
}

static int
select_startup_session(
    const struct snag_cli *cli, char **selected, bool *live, char *error, size_t error_size)
{
    struct app_state app = {.cli = cli};
    struct snag_session target;
    char id[SNAG_ID_HEX_LEN + 1u];
    char *picked = NULL;
    const char *prefix = cli->resume ? cli->resume_id : cli->attach_id;
    char *dotdir = snag_app_dotdir(cli->dotdir, error, error_size);
    int rc = -1;

    *selected = NULL;
    snag_store_init(&app.store);
    snag_session_init(&target);
    if (!dotdir || snag_store_open(&app.store, dotdir, error, error_size) < 0) goto out;
    if (!prefix) {
        if (cli->session_name) {
            if (snag_store_find_name(&app.store, cli->session_name, id, attachment_candidate, NULL,
                    error, error_size) < 0)
                goto out;
            prefix = id;
        } else if (cli->last) {
            if (snag_store_find_last(&app.store, id, error, error_size) < 0) goto out;
            prefix = id;
        } else {
            if (snag_ui_init(&app.ui) < 0) goto out;
            rc = pick_session_id(&app, cli->resume ? UINT64_MAX : 0u, &picked, error, error_size);
            snag_ui_free(&app.ui);
            if (rc < 0) goto out;
            prefix = picked;
        }
    }
    rc = snag_session_locate(
        &app.store, &target, prefix, attachment_candidate, NULL, error, error_size);
    if (rc < 0) goto out;
    *selected = snag_strdup_checked(target.id, SNAG_ID_HEX_LEN);
    if (!*selected) {
        rc = -1;
        goto out;
    }
    if (live) *live = snag_session_is_live(&app.store, &target);
out:
    snag_session_close(&target);
    snag_store_close(&app.store);
    free(picked);
    free(dotdir);
    return rc;
}

static int
attach_session(const struct snag_cli *cli, char *error, size_t error_size)
{
    char *selected = NULL;
    int peer;
    if (!snag_session_host_supported())
        return snag_errorf(error, error_size, "native attachment is unavailable on this host");
    if (!snag_text_locale_init())
        return snag_errorf(error, error_size, "a UTF-8 locale is required");
    if (!snag_isatty(STDIN_FILENO) || !snag_isatty(STDOUT_FILENO) || !snag_isatty(STDERR_FILENO))
        return snag_errorf(
            error, error_size, "attachment requires terminal stdin, stdout and stderr");
    if (select_startup_session(cli, &selected, NULL, error, error_size) < 0) return -1;
    struct snag_session_typeahead typeahead = {.resume = cli->resume};
    memcpy(typeahead.session, selected, sizeof(typeahead.session));
    peer = connect_session((void *)cli, selected, NULL, error, error_size);
    free(selected);
    if (peer < 0) return -1;
    return snag_session_client_terminal(
        peer, false, 0u, connect_session, (void *)cli, &typeahead, error, error_size);
}

static int
run_session(const struct snag_cli *cli, const char *program)
{
    struct snag_session_process process = {.master = -1, .slave = -1, .peer = -1};
    char error[256] = {0};
    int rc;
    if (cli->attach) {
        rc = attach_session(cli, error, sizeof(error));
    } else if (cli->execute || cli->list || !snag_session_host_supported() ||
               !snag_term_host_capable()) {
        return run_owner(cli, program, NULL, -1, NULL, NULL);
    } else {
        rc = snag_session_process_start(&process);
        if (rc < 0) {
            if (errno == ENOTTY) return run_owner(cli, program, NULL, -1, NULL, NULL);
            (void)snag_errorf(
                error, sizeof(error), "cannot start native session: %s", strerror(errno));
        } else if (rc == 0) {
            rc = run_owner(cli, program, &process, -1, NULL, NULL);
            snag_session_process_close(&process);
            return rc;
        } else {
            rc = snag_session_client_terminal(process.peer, true, process.child, connect_session,
                (void *)cli, NULL, error, sizeof(error));
            process.peer = -1;
            snag_session_process_close(&process);
        }
    }
    if (rc < 0) {
        (void)fprintf(stderr, "%s: %s\n", program, error[0] ? error : strerror(errno));
        return 3;
    }
    return rc;
}

static int
write_session_list(void *opaque, const char *text, size_t length)
{
    (void)opaque;
    return snag_write_full(STDOUT_FILENO, text, length);
}

static int
list_saved_sessions(const struct snag_cli *cli, const char *program)
{
    struct snag_store store;
    char error[256] = {0};
    int rc = 3;
    snag_store_init(&store);
    char *dotdir = snag_app_dotdir(cli->dotdir, error, sizeof(error));
    if (!snag_text_locale_init()) {
        (void)snag_errorf(error, sizeof(error), "a UTF-8 locale is required");
    } else if (dotdir && snag_store_open(&store, dotdir, error, sizeof(error)) == 0) {
        unsigned int columns = snag_isatty(STDOUT_FILENO) == 1 ? snag_term_host_columns() : 0u;
        if (snag_store_list(&store, NULL, cli->list_stored, columns,
                write_session_list, NULL, error, sizeof(error)) == 0) rc = 0;
    }
    if (rc) (void)fprintf(stderr, "%s: %s\n", program, error[0] ? error : strerror(errno));
    snag_store_close(&store);
    free(dotdir);
    return rc;
}

int
snag_app_run(const struct snag_cli *cli, const char *program)
{
    if (cli->list && !cli->update_model_cache) return list_saved_sessions(cli, program);
    if (!cli->resume || cli->execute || !snag_session_host_supported() ||
        !snag_isatty(STDIN_FILENO) || !snag_isatty(STDOUT_FILENO) || !snag_isatty(STDERR_FILENO) ||
        !snag_text_locale_init()) {
        return run_session(cli, program);
    }
    char error[256] = {0};
    char *id = NULL;
    bool live = false;
    if (select_startup_session(cli, &id, &live, error, sizeof(error)) < 0) {
        (void)fprintf(stderr, "%s: %s\n", program, error[0] ? error : strerror(errno));
        return 3;
    }
    struct snag_cli selected = *cli;
    selected.session_name = NULL;
    selected.last = false;
    selected.resume_id = id;
    if (live) {
        selected.attach = true;
        selected.attach_id = id;
        (void)fprintf(stderr, "%s: session is running; attaching with its existing settings%s\n",
            program, cli->prompt ? "; follow-up was not submitted; enter it after attaching" : "");
    }
    int rc = run_session(&selected, program);
    free(id);
    return rc;
}

int
snag_app_owner_main(int argc, char **argv)
{
    int report_fd = 3;
    if ((argc != 5 && argc != 7) || snag_fd_cloexec(4) < 0 || snag_fd_cloexec(report_fd) < 0 ||
        snag_session_peer_verify(report_fd) < 0) {
        char error[256];
        (void)snprintf(
            error, sizeof(error), "Invalid owner bootstrap channel: %s", strerror(errno));
        owner_report(&report_fd, NULL, error);
        return 2;
    }
    struct snag_cli cli;
    snag_cli_init(&cli);
    cli.dotdir = argv[2];
    if (argc == 7) {
        if (strcmp(argv[5], "--auth-dir")) {
            owner_report(&report_fd, NULL, "Invalid owner launch arguments");
            return 2;
        }
        cli.auth_dir = argv[6];
    }
    if (!strcmp(argv[3], "--resume") && snag_hex_is_lower(argv[4], SNAG_ID_HEX_LEN)) {
        cli.resume = true;
        cli.resume_id = argv[4];
    } else if (!strcmp(argv[3], "--new") && (!*argv[4] || snag_session_name_valid(argv[4]))) {
        cli.session_name = *argv[4] ? argv[4] : NULL;
    } else {
        owner_report(&report_fd, NULL, "Invalid owner launch arguments");
        return 2;
    }
    /* This exec starts before any UI/HTTP/reader threads. The bootstrap closes
     * its initial controller immediately; the surviving owner keeps its PTY. */
    struct snag_session_process process;
    int rc = snag_session_process_start(&process);
    (void)close(4);
    if (rc < 0) {
        char error[256];
        (void)snprintf(error, sizeof(error), "Cannot start native owner: %s", strerror(errno));
        owner_report(&report_fd, cli.resume_id, error);
        return 3;
    }
    if (!rc)
        rc = run_owner(&cli, argv[0], &process, report_fd, NULL, NULL);
    else {
        (void)close(report_fd);
        rc = 0;
    }
    snag_session_process_close(&process);
    snag_cli_free(&cli);
    return rc;
}

#ifdef __linux__
#if SNAJPAGENT_VM
static bool
managed_canonical_path(const char *path)
{
    if (!path || path[0] != '/' || !snag_text_valid(path, 1u, SNAG_PATH_MAX_BYTES)) return false;
    char *resolved = realpath(path, NULL);
    bool exact = resolved && !strcmp(path, resolved);
    free(resolved);
    return exact;
}

static bool
managed_report_socket(int fd)
{
    struct sockaddr_storage peer;
    socklen_t address_size = sizeof(peer);
    int kind;
    socklen_t kind_size = sizeof(kind);
    return getpeername(fd, (struct sockaddr *)&peer, &address_size) == 0 &&
        address_size >= sizeof(peer.ss_family) && peer.ss_family == AF_UNIX &&
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &kind_size) == 0 &&
        kind_size == sizeof(kind) && kind == SOCK_STREAM &&
        snag_session_peer_verify(fd) >= 0 && snag_fd_cloexec(fd) == 0;
}

static bool
managed_fork_id(const char *id)
{
    return id && snag_hex_is_lower(id, SNAG_ID_HEX_LEN);
}

static json_t *
managed_fork_remap_goals(const json_t *seed)
{
    const json_t *source = json_object_get(seed, "goals");
    if (!snag_fork_goals_valid(source, false)) return NULL;
    json_t *goals = json_deep_copy(source);
    if (!goals) return NULL;
    size_t i;
    json_t *row;
    json_array_foreach(goals, i, row) {
        char child_id[SNAG_ID_HEX_LEN + 1u];
        if (snag_random_id(child_id) < 0 ||
            snag_json_set_new(row, "child_id", json_string(child_id)) < 0) {
            json_decref(goals);
            return NULL;
        }
    }
    return goals;
}

static json_t *
managed_fork_rows(const json_t *seed, const char *address, const char *digest)
{
    if (!snag_session_fork_seed_valid(seed, address)) return NULL;
    char snapshot[SNAG_SHA256_HEX_LEN + 1u];
    snag_session_fork_rows_hash(json_object_get(seed, "rows"), snapshot);
    json_t *fork = json_deep_copy(seed);
    if (!fork) return NULL;
    bool valid = snag_json_set_new(fork, "seed_sha256", json_string(digest)) == 0 &&
        snag_json_set_new(fork, "snapshot_sha256", json_string(snapshot)) == 0;
    if (valid && json_object_get(seed, "goals")) {
        json_t *goals = managed_fork_remap_goals(seed);
        valid = goals && json_object_set_new(fork, "goals", goals) == 0;
    }
    if (valid && snag_session_fork_valid(fork, NULL)) return fork;
    json_decref(fork);
    return NULL;
}

static json_t *
managed_fork_read(int fd, const char *expected_sha256, const char *address)
{
    struct stat st;
    struct snag_buf bytes = {.max = SNAG_FORK_SEED_BYTES};
    json_t *seed = NULL, *fork = NULL, *goals = NULL;
    char actual[SNAG_SHA256_HEX_LEN + 1u], snapshot[SNAG_SHA256_HEX_LEN + 1u];
    char request[SNAG_ID_HEX_LEN + 1u], turn[SNAG_ID_HEX_LEN + 1u];
    char response[SNAG_ID_HEX_LEN + 1u], item[SNAG_ID_HEX_LEN + 1u];

    if (fd < 0 || !snag_hex_is_lower(expected_sha256, SNAG_SHA256_HEX_LEN) ||
        snag_fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_nlink != 0 ||
        st.st_size <= 0 ||
        st.st_size > (off_t)bytes.max || lseek(fd, 0, SEEK_CUR) != 0 ||
        snag_fd_cloexec(fd) < 0)
        goto out;
    int seals = fcntl(fd, F_GET_SEALS);
    int required = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    if (seals < 0 || (seals & required) != required) goto out;
    if (snag_buf_reserve(&bytes, (size_t)st.st_size) < 0) goto out;
    while (bytes.len < (size_t)st.st_size) {
        ssize_t got = snag_pread(fd, bytes.data + bytes.len,
            (size_t)st.st_size - bytes.len, (int64_t)bytes.len);
        if (got <= 0) goto out;
        bytes.len += (size_t)got;
    }
    if (bytes.data[0] != '{' || bytes.data[bytes.len - 1u] != '}' ||
        memchr(bytes.data, '\0', bytes.len))
        goto out;
    snag_sha256_hex(bytes.data, bytes.len, actual);
    if (strcmp(actual, expected_sha256)) goto out;
    seed = json_loadb((const char *)bytes.data, bytes.len, JSON_REJECT_DUPLICATES, NULL);
    if (address) {
        fork = managed_fork_rows(seed, address, actual);
        goto out;
    }
    const char *child = snag_json_string(seed, "child");
    const char *source = snag_json_string(seed, "source");
    const char *operation = snag_json_string(seed, "operation");
    const char *user = snag_json_string(seed, "user");
    const char *assistant = snag_json_string(seed, "assistant");
    const json_t *watermark = json_object_get(seed, "watermark");
    const char *source_sha256 = snag_json_string(watermark, "sha256");
    uint64_t seq, end, version, revision;
    if (snag_json_integer_u64(seed, "version", &version) < 0 || (version != 1u && version != 2u) ||
        !snag_json_exact_keys(seed, version == 2u
            ? "version child source watermark operation user assistant goal_set_revision goals"
            : "version child source watermark operation user assistant") ||
        !managed_fork_id(child) || !managed_fork_id(source) || !managed_fork_id(operation) ||
        !strcmp(child, source) || !strcmp(child, operation) || !strcmp(source, operation) ||
        !snag_json_exact_keys(watermark, "seq end sha256") ||
        snag_json_integer_u64(watermark, "seq", &seq) < 0 || seq < 2u ||
        snag_json_integer_u64(watermark, "end", &end) < 0 ||
        end < SNAG_BINARY_HEADER_SIZE || end > INT64_MAX ||
        !source_sha256 || !snag_hex_is_lower(source_sha256, SNAG_SHA256_HEX_LEN) ||
        !snag_text_valid(user, 1u, 16u * 1024u) ||
        !snag_text_valid(assistant, 1u, 16u * 1024u) ||
        strlen(user) != json_string_length(json_object_get(seed, "user")) ||
        strlen(assistant) != json_string_length(json_object_get(seed, "assistant")))
        goto out;
    if (version == 2u) {
        if (snag_json_integer_u64(seed, "goal_set_revision", &revision) < 0 || !revision ||
            revision > seq)
            goto out;
        goals = managed_fork_remap_goals(seed);
        if (!goals) goto out;
    }
    do {
        if (snag_random_id(request) < 0 || snag_random_id(turn) < 0 ||
            snag_random_id(response) < 0 || snag_random_id(item) < 0)
            goto out;
    } while (!strcmp(request, child) || !strcmp(request, source) ||
        !strcmp(request, operation) || !strcmp(turn, child) || !strcmp(turn, source) ||
        !strcmp(turn, operation) || !strcmp(turn, request) || !strcmp(response, child) ||
        !strcmp(response, source) || !strcmp(response, operation) || !strcmp(response, request) ||
        !strcmp(response, turn) || !strcmp(item, child) || !strcmp(item, source) ||
        !strcmp(item, operation) || !strcmp(item, request) || !strcmp(item, turn) ||
        !strcmp(item, response));
    snag_session_fork_pair_hash(user, assistant, snapshot);
    fork = json_pack("{s:i,s:s,s:s,s:O,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}",
        "version", (int)version, "child", child, "source", source, "watermark", watermark,
        "operation", operation, "user", user, "assistant", assistant,
        "snapshot_sha256", snapshot, "request_id", request, "turn_id", turn,
        "response_id", response, "item_id", item);
    if ((goals && (json_object_set(fork, "goals", goals) < 0 ||
            snag_json_set_new(fork, "seed_sha256", json_string(actual)) < 0 ||
            snag_json_set_new(fork, "goal_set_revision",
                json_integer((json_int_t)revision)) < 0)) ||
        !snag_session_fork_valid(fork, child)) {
        json_decref(fork);
        fork = NULL;
    }
out:
    json_decref(goals);
    json_decref(seed);
    snag_buf_free(&bytes);
    return fork;
}
#endif

int
snag_app_managed_new_main(int argc, char **argv)
{
    const int report_fd = 3;
#if SNAJPAGENT_VM
    struct managed_resume resume = {0};
    json_t *fork = NULL;
    struct snag_host_tools host_tools = {0};
    size_t tool_count = 0u;
    while (argc >= 15 && !strcmp(argv[argc - 2], "--host-tool-v2")) {
        ++tool_count;
        argc -= 2;
    }
    char **registrations = &argv[argc];
    bool irc_v2 = argc >= 16 && !strcmp(argv[argc - 1], "--irc-control-v2");
    bool supervised_irc = irc_v2 || (argc >= 15 && !strcmp(argv[argc - 1], "--irc-control-v1"));
    int irc_control = supervised_irc ? 5 : -1;
    if (supervised_irc) --argc;
    bool goal_policy = !irc_v2 && argc >= 15 && !strcmp(argv[argc - 1], "--goal-policy-v1");
    if (goal_policy) --argc;
    const char *host_definition = NULL;
    const char *context_sha256 = NULL;
    struct snag_host_tool host_tool = {.fd = -1};
    if (argc >= 15 && !strcmp(argv[argc - 2], "--host-context-v1")) {
        context_sha256 = argv[argc - 1];
        argc -= 2;
    } else if (argc >= 16 && !strcmp(argv[argc - 2], "--host-tool-v1")) {
        host_definition = argv[argc - 1];
        argc -= 2;
    }
    if (irc_v2 && context_sha256 && argc >= 14 &&
        !strcmp(argv[argc - 1], "--goal-policy-v1")) {
        goal_policy = true;
        --argc;
    }
    int selection_index = 14;
    const char *update_operation = NULL;
    const char *recovery_operation = NULL, *recovery_predecessor = NULL;
#ifdef __linux__
    if (irc_v2 && argc >= 16 && !strcmp(argv[8], "--resume") &&
        !strcmp(argv[12], "--resume-cut") && !strcmp(argv[14], "--released-recovery-v1") &&
        snag_hex_is_lower(argv[15], SNAG_ID_HEX_LEN)) {
        resume.released_instance = argv[15];
        selection_index += 2;
    }
    if (argc >= 16 && !strcmp(argv[14], "--update-resume") &&
        strlen(argv[15]) == SNAG_ID_HEX_LEN && snag_hex_is_lower(argv[15], SNAG_ID_HEX_LEN)) {
        update_operation = argv[15];
        selection_index += 2;
    }
    if (!update_operation && irc_v2 && argc >= 18 &&
        !strcmp(argv[8], "--recover-context-v1") && !strcmp(argv[12], "--recovery-cut") &&
        !strcmp(argv[14], "--recovery-operation") &&
        !strcmp(argv[16], "--recovery-predecessor") &&
        strlen(argv[15]) == SNAG_ID_HEX_LEN && snag_hex_is_lower(argv[15], SNAG_ID_HEX_LEN) &&
        strlen(argv[17]) == SNAG_ID_HEX_LEN && snag_hex_is_lower(argv[17], SNAG_ID_HEX_LEN)) {
        recovery_operation = argv[15];
        recovery_predecessor = argv[17];
        selection_index = 18;
    }
#endif
    bool selection = argc == selection_index + 1 &&
        !strcmp(argv[selection_index], "--allow-primary-selection");
    bool addressed_fork = (argc == 16 || argc == 17) &&
        !strcmp(argv[12], "--fork-sha256") && !strcmp(argv[14], "--fork-address");
    bool fixed_selection = irc_v2 &&
        ((argc == selection_index + 1 &&
            !strcmp(argv[selection_index], "--allow-fixed-primary-selection")) ||
            (addressed_fork && argc == 17 && !strcmp(argv[16], "--allow-fixed-primary-selection")));
    bool resuming = (argc == selection_index || selection || fixed_selection) &&
        !strcmp(argv[8], "--resume") &&
        !strcmp(argv[12], "--resume-cut") && snag_hex_is_lower(argv[9], SNAG_ID_HEX_LEN) &&
        managed_resume_parse(argv[13], &resume);
    bool recovering = recovery_operation && (argc == selection_index || fixed_selection) &&
        snag_hex_is_lower(argv[9], SNAG_ID_HEX_LEN) && managed_resume_parse(argv[13], &resume);
    bool creating = (argc == 14 || selection || fixed_selection) && !strcmp(argv[8], "--name") &&
        !strcmp(argv[12], "--initial-sha256") && snag_session_name_valid(argv[9]) &&
        snag_hex_is_lower(argv[13], SNAG_SHA256_HEX_LEN);
    bool peer = argc == 13 && !strcmp(argv[8], "--name") &&
        !strcmp(argv[12], "--peer") && snag_session_name_valid(argv[9]);
    bool fork_input = argc == 14 && !strcmp(argv[12], "--fork-sha256");
    const char *fork_address = addressed_fork ? argv[15] : NULL;
    bool fork_rows_input = addressed_fork && (argc == 16 || fixed_selection) &&
        (irc_v2 || !strcmp(fork_address, "lead"));
    int fork_fd = fork_rows_input && supervised_irc ? 6 : 4;
    bool compatible_fork = fork_input && !context_sha256 && !supervised_irc;
    bool forking = (compatible_fork || fork_rows_input) && !host_definition &&
        !strcmp(argv[8], "--name") &&
        snag_session_name_valid(argv[9]) &&
        snag_hex_is_lower(argv[13], SNAG_SHA256_HEX_LEN) &&
        (fork = managed_fork_read(fork_fd, argv[13], fork_address)) != NULL &&
        (goal_policy || !json_object_get(fork, "goals"));
    if (fork_rows_input) {
        (void)close(fork_fd);
        peer = forking && strcmp(fork_address, "lead");
    }
    if ((creating || resuming || recovering || forking || (irc_v2 && peer)) &&
        (!update_operation || resuming) && (!resume.released_instance || resuming) &&
        !strcmp(argv[2], "--dotdir") &&
        !strcmp(argv[4], "--config") &&
        !strcmp(argv[6], "--auth-dir") &&
        (irc_v2 == (context_sha256 != NULL)) && (!irc_v2 || (!selection &&
            (!goal_policy || (!peer && !resume.peer_end)))) &&
        (!resume.peer_end || recovering ||
            (irc_v2 && !strcmp(context_sha256, resume.peer_context_sha256))) &&
        (!host_definition || !goal_policy) &&
        (!supervised_irc || ((creating || resuming || recovering || peer || forking) &&
            snag_irc_custody_prepare(irc_control) == 0)) &&
        !strcmp(argv[10], "--config-sha256") &&
        managed_report_socket(report_fd) && snag_session_host_supported() &&
        snag_term_host_capable() && snag_isatty(STDIN_FILENO) == 1 &&
        snag_isatty(STDOUT_FILENO) == 1 && snag_isatty(STDERR_FILENO) == 1 &&
        managed_canonical_path(argv[3]) && managed_canonical_path(argv[5]) &&
        managed_canonical_path(argv[7]) && snag_hex_is_lower(argv[11], SNAG_SHA256_HEX_LEN) &&
        snag_text_locale_init()) {
        char *cwd = getcwd(NULL, 0u);
        const char *home = getenv("HOME");
        bool work_root = cwd && home && !strcmp(cwd, home);
        free(cwd);
        if (work_root) {
            if (host_definition && ((!creating && !resuming) || selection ||
                    snag_host_tool_open(&host_tool, 4, host_definition, 1) < 0)) {
                if (host_tool.fd < 0) (void)close(4);
                goto refused;
            }
            if (snag_host_tools_open(&host_tools, &host_tool, registrations, tool_count) < 0)
                goto refused;
            if (context_sha256 && snag_host_context_open(&host_tool, 4, context_sha256) < 0) {
                if (host_tool.fd < 0) (void)close(4);
                goto refused;
            }
            struct snag_cli cli;
            snag_cli_init(&cli);
            cli.dotdir = argv[3];
            cli.config_path = argv[5];
            cli.auth_dir = argv[7];
            cli.session_name = resuming || recovering ? NULL : argv[9];
            cli.resume = resuming || recovering;
            cli.resume_id = cli.resume ? argv[9] : NULL;
            const struct managed_new managed = {
                .config_sha256 = argv[11], .initial_sha256 = creating ? argv[13] : NULL,
                .context_sha256 = context_sha256, .peer = peer, .irc_v2 = irc_v2,
                .resume = cli.resume ? &resume : NULL, .fork = fork,
                .update_operation = update_operation,
                .recovery_operation = recovering ? recovery_operation : NULL,
                .recovery_predecessor = recovering ? recovery_predecessor : NULL,
                .allow_primary_selection = selection, .goal_policy = goal_policy,
                .allow_fixed_primary_selection = fixed_selection,
                .irc_control = supervised_irc ? &irc_control : NULL,
                .host_tools = tool_count ? &host_tools : NULL,
                .host_tool = (host_definition || context_sha256) ? &host_tool : NULL};
            struct snag_session_process process;
            int rc = snag_session_process_start(&process);
            if (rc == 0) {
                rc = run_owner(&cli, argv[0], &process, report_fd, NULL, &managed);
            } else {
                (void)close(report_fd);
                snag_host_tools_close(&host_tools);
                snag_host_tool_close(&host_tool);
                if (irc_control >= 0) {
                    (void)close(irc_control);
                    irc_control = -1;
                }
                if (rc > 0) {
                    char error[128] = {0};
                    rc = snag_session_client_terminal(process.peer, true, process.child,
                        NULL, NULL, NULL, error, sizeof(error));
                    process.peer = -1;
                }
            }
            snag_session_process_close(&process);
            snag_cli_free(&cli);
            json_decref(fork);
            if (fork_input) (void)close(4);
            snag_host_tools_close(&host_tools);
            snag_host_tool_close(&host_tool);
            if (irc_control >= 0) (void)close(irc_control);
            return rc < 0 ? 3 : rc;
        }
    }
refused:
    json_decref(fork);
    snag_host_tools_close(&host_tools);
    snag_host_tool_close(&host_tool);
    if (irc_control >= 0) (void)close(irc_control);
#else
    (void)argc;
    (void)argv;
#endif
#if SNAJPAGENT_VM
    if (fork_input) (void)close(4);
#endif
    (void)close(report_fd);
    return 2;
}
#endif
