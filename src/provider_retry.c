/* SPDX-License-Identifier: GPL-2.0-only */
#include "provider_retry.h"
#include "app_internal.h"
#include "json.h"
#include "secret.h"
#include "store_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define SNAG_PROVIDER_BACKOFF_BASE_MS 250u
#define SNAG_PROVIDER_BACKOFF_MAX_MS 2000u

/* Read across for the current route. RETRY_IF_TRANSIENT requires exhausted
 * short retries (including disconnects). KEEP_ERROR leaves preflight to its caller. */
enum recovery {
    RECOVER_TURN, TRY_FALLBACK, RETRY_IF_TRANSIENT, RETRY_SAME, REFIT_CONTEXT, STOP_POLICY
};
enum { KEEP_ERROR = 0 };
static const struct provider_error {
    enum recovery primary, fallback;
    int preflight;
} provider_errors[] = {
    /* Failure class             Primary        Fallback            Count or compact */
    [SNAG_FAILURE_POLICY]     = {STOP_POLICY,   STOP_POLICY,        SNAG_PROVIDER_POLICY_STOP},
    [SNAG_FAILURE_CONTEXT]    = {REFIT_CONTEXT, REFIT_CONTEXT,      SNAG_PROVIDER_CONTEXT_OVERFLOW},
    [SNAG_FAILURE_OVERLIMIT]  = {RETRY_SAME,    RETRY_SAME,         SNAG_PROVIDER_USAGE_LIMIT},
    [SNAG_FAILURE_OVERLOADED] = {RETRY_SAME,    RETRY_SAME,         SNAG_PROVIDER_OVERLOADED},
    [SNAG_FAILURE_ACCESS]     = {TRY_FALLBACK,  RECOVER_TURN,       KEEP_ERROR},
    [SNAG_FAILURE_TRANSIENT]  = {TRY_FALLBACK,  RETRY_IF_TRANSIENT, KEEP_ERROR},
    [SNAG_FAILURE_OTHER]      = {TRY_FALLBACK,  RETRY_IF_TRANSIENT, KEEP_ERROR}
};

/* Match names only. Exact aliases outrank vendor-specific policy fragments. */
static const struct error_alias {
    const char *names;
    enum snag_failure_kind kind;
    bool short_retry;
    const char *refusal, *fragment, *alternate;
} error_aliases[] = {
    {"model_not_found access_denied permission_denied insufficient_permissions "
        "permission_error authentication_error invalid_api_key", .kind = SNAG_FAILURE_ACCESS},
    {"server_error internal_server_error", SNAG_FAILURE_TRANSIENT, .short_retry = true},
    {"service_unavailable_error server_is_overloaded rate_limit_exceeded rate_limit_error "
        "slow_down", SNAG_FAILURE_OVERLOADED, .short_retry = true},
    {"server_overloaded overloaded_error service_unavailable proxy_overloaded",
        .kind = SNAG_FAILURE_OVERLOADED},
    {"usage_limit_reached insufficient_quota credit_balance_exhausted "
        "organization_spend_limit_exceeded project_spend_limit_exceeded "
        "organization_usage_limit_exceeded", .kind = SNAG_FAILURE_OVERLIMIT},
    {"context_length_exceeded", .kind = SNAG_FAILURE_CONTEXT},
    {"cyber_policy", SNAG_FAILURE_POLICY,
        .refusal = "The provider's cyber-safety policy blocked this request."},
    {"misalignment_policy_violation", SNAG_FAILURE_POLICY,
        .refusal = "The provider's safety system flagged this request as potentially misaligned."},
    {"safety_violation safety_filter", SNAG_FAILURE_POLICY,
        .refusal = "The provider's safety policy blocked this request.", .fragment = "safety"},
    {"moderation_blocked", SNAG_FAILURE_POLICY,
        .refusal = "The provider's moderation system blocked this request.",
        .fragment = "moderation"},
    {"content_filter", SNAG_FAILURE_POLICY,
        .refusal = "The provider's content filter blocked this request.",
        .fragment = "content_filter"},
    {"content_policy_violation prohibited_content unsafe_content", SNAG_FAILURE_POLICY,
        .refusal = "The provider's content policy blocked this request.",
        .fragment = "prohibited_content", .alternate = "unsafe_content"},
    {"policy_violation responsible_ai_policy blocked_by_policy", SNAG_FAILURE_POLICY,
        .refusal = "The provider's policy blocked this request.",
        .fragment = "policy", .alternate = "refusal"}
};

static const struct error_alias *
lookup_error(const char *name)
{
    static const struct error_alias unknown = {.kind = SNAG_FAILURE_OTHER};
    const struct error_alias *match = &unknown;
    if (!name || !*name) return match;
    for (size_t i = 0; i < sizeof(error_aliases) / sizeof(error_aliases[0]); ++i) {
        const struct error_alias *alias = &error_aliases[i];
        if (snag_string_in(name, alias->names)) return alias;
        if (match->refusal || !alias->fragment) continue;
        if (strstr(name, alias->fragment) || (alias->alternate && strstr(name, alias->alternate))) {
            match = alias;
        }
    }
    return match;
}

const char *
snag_provider_refusal(const char *name)
{
    return lookup_error(name)->refusal;
}

enum snag_failure_kind
snag_provider_temporary_failure_kind(const char *name)
{
    const struct error_alias *alias = lookup_error(name);
    return alias->short_retry ? alias->kind : SNAG_FAILURE_OTHER;
}

bool
snag_provider_http_status_retryable(long status)
{
    return status == 408 || status == 429 || (status >= 500 && status <= 599 && status != 501);
}

/* A refusal in either field wins. An unknown code prevents a generic wrapper
 * from turning a definitive rejection into an unlimited wait. */
static struct snag_provider_failure_classification
classify(long status, const char *code, const char *type)
{
    const struct error_alias *name = lookup_error(code), *family = lookup_error(type);
    struct snag_provider_failure_classification result = {0};
    result.refusal = name->refusal ? name->refusal : family->refusal;
    if (result.refusal) {
        result.kind = SNAG_FAILURE_POLICY;
    } else if (name->kind == SNAG_FAILURE_CONTEXT) {
        result.kind = SNAG_FAILURE_CONTEXT;
    } else if (name->kind == SNAG_FAILURE_OVERLIMIT || family->kind == SNAG_FAILURE_OVERLIMIT) {
        result.kind = SNAG_FAILURE_OVERLIMIT;
    } else if (status == 401 || status == 403 || name->kind == SNAG_FAILURE_ACCESS ||
        family->kind == SNAG_FAILURE_ACCESS) {
        result.kind = SNAG_FAILURE_ACCESS;
    } else {
        bool named = code && *code, typed = type && *type;
        bool allowed = status ? snag_provider_http_status_retryable(status) : named || typed;
        /* A gateway wrapper is transient even on 503, not evidence of overload. */
        bool gateway = status >= 500 && named && !strcmp(code, "upstream_error") &&
            typed && !strcmp(type, "server_error");
        bool allow_type = !named || name->short_retry;
        bool quick = allow_type && (!typed || family->short_retry);
        result.transport_retry = allowed && (gateway || quick);
        if (name->kind == SNAG_FAILURE_OVERLOADED ||
            (allow_type && family->kind == SNAG_FAILURE_OVERLOADED) ||
            (result.transport_retry && !gateway && (status == 429 || status == 503))) {
            result.kind = SNAG_FAILURE_OVERLOADED;
        } else if (result.transport_retry) {
            result.kind = SNAG_FAILURE_TRANSIENT;
        }
    }
    return result;
}

struct snag_provider_failure_classification
snag_provider_failure_classify(const struct snag_provider_failure *failure)
{
    if (!failure) return (struct snag_provider_failure_classification){0};
    return classify(failure->http_status, failure->code, failure->type);
}

bool
snag_provider_failure_retryable(long status, const char *code, const char *type)
{
    return classify(status, code, type).transport_retry;
}

int
snag_provider_prepare_failure(const struct snag_provider_failure *failure, long status,
    int rc, bool native_compact)
{
    if (rc >= 0) return rc;
    enum snag_failure_kind kind = classify(status, failure->code, failure->type).kind;
    int result = provider_errors[kind].preflight;
    /* Only the optional native compactor can fall back to history on 429. */
    if (native_compact && status == 429 && result == SNAG_PROVIDER_OVERLOADED) {
        return SNAG_PROVIDER_COMPACT_BUSY;
    }
    return result == KEEP_ERROR ? rc : result;
}

int
snag_provider_retry_after_parse(const unsigned char *value, size_t len, uint32_t *delay_ms)
{
    uint64_t seconds = 0u;
    size_t i = 0u;
    size_t first;

    if (delay_ms) *delay_ms = 0u;
    if (!value || !delay_ms) return -1;
    while (i < len && (value[i] == ' ' || value[i] == '\t')) ++i;
    first = i;
    while (i < len && value[i] >= '0' && value[i] <= '9') {
        uint64_t digit = (uint64_t)(value[i] - '0');
        if (seconds > (UINT64_MAX - digit) / 10u) return -1;
        seconds = seconds * 10u + digit;
        ++i;
    }
    if (i == first) return -1;
    while (i < len && (value[i] == ' ' || value[i] == '\t')) ++i;
    if (i != len || seconds > SNAG_PROVIDER_RETRY_AFTER_MAX_MS / 1000u) return -1;
    *delay_ms = (uint32_t)seconds * 1000u;
    return 0;
}

uint32_t
snag_provider_retry_delay_ms(
    unsigned int retries_done, bool retry_after_present, uint32_t retry_after_ms)
{
    uint32_t delay = SNAG_PROVIDER_BACKOFF_BASE_MS;

    if (retry_after_present && retry_after_ms <= SNAG_PROVIDER_RETRY_AFTER_MAX_MS)
        return retry_after_ms;
    while (retries_done > 0u && delay < SNAG_PROVIDER_BACKOFF_MAX_MS) {
        if (delay > SNAG_PROVIDER_BACKOFF_MAX_MS / 2u) {
            delay = SNAG_PROVIDER_BACKOFF_MAX_MS;
            break;
        }
        delay *= 2u;
        --retries_done;
    }
    return delay;
}

const char *
snag_app_fallback_model(const struct app_state *app)
{
    const char *value = app->session.fallback_model[0] ? app->session.fallback_model
                                                     : app->config->fallback_model;
    return value[0] ? value : "off";
}

bool
snag_app_retry_allowed(const void *opaque)
{
    const struct app_state *app = opaque;

    return app->session.retry_auto ? !strcmp(app->session.retry_auto, "on")
                                   : app->config->retry_auto;
}

static bool
turn_retry_available(const struct app_state *app, const struct turn_retry *retry)
{
    return snag_app_provider_retry_allowed(app) && !retry->stop_retries &&
           !app->turn_policy_stopped && !app->interrupt_requested && !app->input_closed &&
           (snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE ||
               (snag_goals_status(&app->session) == retry->goal_status &&
                   retry->attempts < retry->limit));
}

int
snag_app_failure_notice(struct app_state *app, const char *message, bool recovering)
{
    uint64_t now = snag_monotonic_ms();
    if ((snag_goals_status(&app->session) == SNAG_GOAL_ACTIVE || app->session.active_turn) &&
        app->recovery_delay_ms && !strcmp(app->recovery_error, message) &&
        now - app->recovery_notice_ms < 30000u)
        return 0;
    (void)snag_strcpy(app->recovery_error, sizeof(app->recovery_error), message);
    app->recovery_notice_ms = now;
    return snag_ui_text(&app->ui, recovering ? SNAG_UI_WARNING : SNAG_UI_ERROR, message);
}

int
snag_app_fail_turn(struct app_state *app, struct turn_retry *retry, const char *turn_id,
    const char *cause, const char *class_name, const char *message, char *error, size_t error_size)
{
    if (app->turn_policy_stopped) {
        bool attributed = app->session.active_goal_id[0] != '\0';
        int stopped = snag_app_finish_policy_stop(app, turn_id, error, error_size);
        if (stopped < 0) return -1;
        if (stopped > 0) {
            retry->attributed_policy_stop = attributed;
            return 0;
        }
    }
    if (turn_retry_available(app, retry)) {
        json_t *data = snag_app_turn_failed_data(turn_id, class_name, message);
        if (snag_json_set_new(
                data, "retry_attempts", json_integer((json_int_t)(retry->attempts + 1u))) < 0) {
            json_decref(data);
            return -1;
        }
        int rc = snag_app_commit_event(app, "turn_recovery", data, error, error_size);
        if (rc == 0) retry->pending = true;
        return rc;
    }
    return snag_app_close_active_processes(app, turn_id, cause, false, error, error_size) < 0 ||
                   snag_app_commit_event(app, "turn_failed",
                       snag_app_turn_failed_data(turn_id, class_name, message), error,
                       error_size) < 0
               ? -1
               : 0;
}

/* Preserve the caller's recovery count. A managed transient rejection can
 * spend that budget without closing the turn, while overload has its own counter. */
static int
record_response_failure(struct app_state *app, uint64_t attempts, bool new_input,
    const char *turn_id, const char *response_id, unsigned int cycle, const char *class_name,
    const char *message, json_t *partial, unsigned int retry_count,
    const struct snag_provider_failure *policy, char *error, size_t error_size)
{
    if (!partial) partial = json_array();
    json_t *data = json_pack("{s:s,s:I,s:s,s:O,s:s,s:I,s:s}", "class", class_name, "cycle",
        (json_int_t)cycle, "message", message, "partial_public", partial, "response_id",
        response_id, "retry_count", (json_int_t)retry_count, "turn_id", turn_id);
    json_decref(partial);
    if (data &&
        (snag_json_set_new(data, "policy_stopped", json_boolean(app->turn_policy_stopped)) < 0 ||
            snag_json_set_new(data, "turn_retry_attempts",
                json_integer((json_int_t)attempts)) < 0 ||
            snag_json_set_new(data, "new_input", json_boolean(new_input)) < 0)) {
        json_decref(data);
        data = NULL;
    }
    if (data && policy) {
        const char *code = policy->code;
        const char *type = policy->type;
#if SNAJPAGENT_VM
        if (app->managed_subscription_primary) {
            code = !strcmp(code, "cyber_policy") || !strcmp(type, "cyber_policy")
                ? "cyber_policy" : "provider_policy";
            type = "policy";
        }
#endif
        if (snag_json_set_new(data, "policy",
                json_pack("{s:s,s:s,s:s}", "code", code, "type", type,
                    "clarification_skipped", policy->clarification_skipped)) < 0) {
            json_decref(data);
            data = NULL;
        }
    }
    if (!data) return snag_errorf(error, error_size, "cannot allocate response failure event");
    return snag_app_commit_event(app, "response_failed", data, error, error_size);
}

int
snag_app_fail_response(struct app_state *app, struct turn_retry *retry, const char *turn_id,
    const char *response_id, unsigned int cycle, const char *class_name, const char *message,
    json_t *partial, unsigned int retry_count, const char *cause,
    const struct snag_provider_failure *policy, char *error, size_t error_size)
{
    return record_response_failure(app, retry->attempts + 1u, retry->new_input, turn_id,
               response_id, cycle, class_name, message, partial, retry_count, policy,
               error, error_size) < 0 ||
            snag_app_fail_turn(app, retry, turn_id, cause, class_name, message,
                error, error_size) < 0
        ? -1 : 0;
}

static int
start_call_fallback(struct app_state *app, const char *turn_id,
    const struct snag_model_selection *selected, const char *message, char *error,
    size_t error_size)
{
    if (snag_app_commit_event(app, "turn_fallback_started",
            json_pack("{s:s,s:s,s:s,s:s,s:s,s:I}", "turn_id", turn_id,
                "provider", selected->provider->name, "model", selected->model, "effort",
                selected->effort, "context_mode", snag_context_mode_name(selected->context.mode),
                "context_tokens", (json_int_t)selected->context.tokens), error, error_size) < 0) {
        return -1;
    }
    if (snag_app_textf(app, SNAG_UI_HOST, "Fallback for this API call: %s/%s/%s (automatic)",
            selected->provider->name, selected->model, selected->effort) < 0) {
        return -1;
    }
    return snag_app_textf(app, SNAG_UI_HOST, "Primary request failed: %s", message);
}

int
snag_app_finish_turn_failure(struct app_state *app, struct turn_retry *retry, const char *turn_id,
    const char *cause, const char *class_name, const char *message, char *error, size_t error_size)
{
    int rc =
        (cause || turn_retry_available(app, retry) || retry->attempts || app->session.process_count)
            ? snag_app_fail_turn(app, retry, turn_id, cause ? cause : "internal_failure",
                  class_name, message, error, error_size)
            : snag_app_commit_event(app, "turn_failed",
                  snag_app_turn_failed_data(turn_id, class_name, message), error, error_size);

    (void)snag_app_failure_notice(app, rc < 0 ? error : message, false);
    return rc < 0 ? 3 : 4;
}

void
snag_app_retry_progress(struct app_state *app, struct turn_retry *retry)
{
    retry->attempts = 0u;
    retry->overloaded = 0u;
    retry->overlimit = 0u;
    retry->repeated_gateway_call = false;
    retry->last_failure_code[0] = '\0';
    retry->last_failure_type[0] = '\0';
    retry->last_failure_message[0] = '\0';
    snag_secret_clear(retry->last_failure_key, sizeof(retry->last_failure_key));
    retry->last_failure_key_present = false;
    app->recovery_delay_ms = 0u;
}

unsigned int
snag_app_recovery_delay(struct app_state *app, bool settings)
{
    unsigned int delay = app->recovery_delay_ms ? app->recovery_delay_ms : 250u;
    if (!settings) app->recovery_delay_ms = delay < 15000u ? delay * 2u : 30000u;
    return delay;
}

/* The two availability counters belong to the pending work, not the turn's
 * ordinary failure count. Zero is unlimited: never increment an unbounded counter. */
static bool
reserve_retry(struct app_state *app, struct turn_retry *retry, enum snag_failure_kind kind,
    bool gateway_rejection)
{
    bool allowed = gateway_rejection ? snag_app_managed_gateway_retry_current(app)
                                    : snag_app_provider_retry_allowed(app);
    if (!allowed || app->interrupt_requested || app->input_closed ||
        app->turn_policy_stopped || retry->stop_retries) {
        return false;
    }
    if (gateway_rejection && kind == SNAG_FAILURE_TRANSIENT) {
        if (retry->attempts >= retry->limit) return false;
        ++retry->attempts;
        return true;
    }
    uint32_t *used;
    uint32_t limit;
    if (kind == SNAG_FAILURE_OVERLIMIT) {
        used = &retry->overlimit;
        limit = app->config->max_turn_retries_overlimit;
        if (app->recovery_delay_ms < 5000u) app->recovery_delay_ms = 5000u;
    } else if (kind == SNAG_FAILURE_OVERLOADED) {
        used = &retry->overloaded;
        limit = app->config->max_turn_retries_overloaded;
    } else {
        /* A safe, transient fallback failure keeps its existing uncapped wait. */
        return true;
    }
    if (!limit) return true;
    if (*used >= limit) return false;
    ++*used;
    return true;
}

static enum snag_call_action
wait_pending(struct app_state *app, struct turn_retry *retry, const char *turn_id,
    const char *message, char *error, size_t size)
{
    bool fallback = app->session.turn_fallback_active;
    const char *reason = fallback ? "Retrying the pending fallback call."
                                  : "Retrying the pending provider call.";
    if (snag_app_commit_event(app, "turn_recovery",
            snag_app_turn_failed_data(turn_id, "provider", reason), error, size) < 0) {
        return SNAG_CALL_ERROR;
    }
    (void)snag_app_failure_notice(app,
        fallback ? "Fallback unavailable; retrying the pending call" : message, true);
    int rc = snag_app_turn_recovery_wait(app, retry);
    if (rc < 0) return SNAG_CALL_ERROR;
    if (rc == 0) return SNAG_CALL_REPEAT;
    if (rc == 2) return SNAG_CALL_INTERRUPT;

    retry->stop_retries = true;
    if (snag_app_fail_turn(app, retry, turn_id, "provider_failure", "provider", message,
            error, size) < 0) {
        return SNAG_CALL_ERROR;
    }
    (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, message);
    return SNAG_CALL_FINISHED;
}

/* Positive results (including context refit) stay with the preparation caller. */
static enum snag_failure_kind
preflight_kind(int rc)
{
    if (rc < 0) {
        for (size_t i = 0; i < sizeof(provider_errors) / sizeof(provider_errors[0]); ++i) {
            if (provider_errors[i].preflight == rc) return (enum snag_failure_kind)i;
        }
    }
    return SNAG_FAILURE_OTHER;
}

bool
snag_provider_preflight_handled(int rc)
{
    return preflight_kind(rc) != SNAG_FAILURE_OTHER;
}

enum snag_call_action
snag_app_recover_preflight(struct app_state *app, struct turn_retry *retry,
    const char *turn_id, int rc, char *error, size_t size)
{
    char message[256];
    (void)snag_strcpy(message, sizeof(message), *error ? error : "input-token count failed");
    enum snag_failure_kind kind = preflight_kind(rc);
    if (kind != SNAG_FAILURE_OTHER) {
        if (kind == SNAG_FAILURE_POLICY) {
            app->turn_policy_stopped = SNAG_POLICY_STOP_PROVIDER;
        } else if (reserve_retry(app, retry, kind, false)) {
            return wait_pending(app, retry, turn_id, message, error, size);
        }
        retry->stop_retries = true;
    }
    int result = snag_app_finish_turn_failure(app, retry, turn_id, NULL, "provider", message,
        error, size);
    return result == 3 ? SNAG_CALL_ERROR : SNAG_CALL_FINISHED;
}

/* Do not spend the ordinary budget resending an identical structured rejection. */
static void
remember_rejection(struct turn_retry *retry, const struct snag_provider_failure *failure)
{
    if (!failure->code[0] && !failure->type[0]) return;
    bool same_detail = failure->private_decision_key_present
        ? retry->last_failure_key_present &&
            !memcmp(retry->last_failure_key, failure->private_decision_key,
                sizeof(retry->last_failure_key))
        : !retry->last_failure_key_present &&
            !strcmp(retry->last_failure_message, failure->message);
    if (!strcmp(retry->last_failure_code, failure->code) &&
        !strcmp(retry->last_failure_type, failure->type) && same_detail) {
        retry->limit = retry->attempts;
        return;
    }
    memcpy(retry->last_failure_code, failure->code, sizeof(failure->code));
    memcpy(retry->last_failure_type, failure->type, sizeof(failure->type));
    retry->last_failure_key_present = failure->private_decision_key_present;
    if (retry->last_failure_key_present) {
        memcpy(retry->last_failure_key, failure->private_decision_key,
            sizeof(retry->last_failure_key));
        retry->last_failure_message[0] = '\0';
    } else {
        memcpy(retry->last_failure_message, failure->message, sizeof(failure->message));
        snag_secret_clear(retry->last_failure_key, sizeof(retry->last_failure_key));
    }
}

/* Only a new route may rebuild around a partial prefix. Repeating the current
 * call requires a clean failure, including activity visible only to the parser. */
static enum snag_call_action
choose_action(struct app_state *app, struct turn_retry *retry,
    const struct snag_provider_failure *failure, enum snag_failure_kind kind,
    const struct snag_response_graph *graph, bool can_refit)
{
    const struct provider_error *rule = &provider_errors[kind];
    enum recovery action = app->session.turn_fallback_active ? rule->fallback : rule->primary;
    if (action == STOP_POLICY) {
        app->turn_policy_stopped = SNAG_POLICY_STOP_PROVIDER;
        return SNAG_CALL_FINISHED;
    }
    if (failure->new_input || app->stream_failed || action == RECOVER_TURN)
        return SNAG_CALL_FINISHED;
    if (action == TRY_FALLBACK) {
        if (snag_goal_turn_budgeted(&app->session) || app->interrupt_requested ||
            app->input_closed || app->model_switch_requested || app->control_requested ||
            !strcmp(snag_app_fallback_model(app), "off")) {
            return SNAG_CALL_FINISHED;
        }
        return SNAG_CALL_FALLBACK;
    }
    if (app->stream_item_seen || app->partial_count || graph->count || failure->retry_unsafe) {
        return SNAG_CALL_FINISHED;
    }
    if (action == REFIT_CONTEXT) return can_refit ? SNAG_CALL_REFIT : SNAG_CALL_FINISHED;
    if (action == RETRY_IF_TRANSIENT && !failure->transport_retries_exhausted) {
        return SNAG_CALL_FINISHED;
    }
    if (reserve_retry(app, retry, kind, false)) return SNAG_CALL_REPEAT;
    if (action == RETRY_SAME) retry->stop_retries = true;
    return SNAG_CALL_FINISHED;
}

static bool
gateway_rejection_can_repeat(const struct app_state *app,
    const struct snag_provider_failure *failure, const struct snag_response_graph *graph,
    struct snag_provider_failure_classification classified, unsigned int cycle,
    unsigned int retry_count)
{
#if SNAJPAGENT_VM
    return snag_provider_dispatch_guard_available() && app->protected_turn.enabled &&
        !app->managed_subscription_protection_failed &&
        app->protected_turn.checked_dispatches == cycle && !retry_count &&
        failure->complete_rejection && (failure->code[0] || failure->type[0]) &&
        classified.transport_retry &&
        (failure->rejection_kind == SNAG_FAILURE_OVERLOADED ||
            failure->rejection_kind == SNAG_FAILURE_TRANSIENT) &&
        !failure->new_input && !failure->retry_unsafe &&
        failure->output_correction == SNAG_OUTPUT_CORRECTION_NONE &&
        !app->stream_item_seen && !app->partial_count && !graph->count;
#else
    (void)app;
    (void)failure;
    (void)graph;
    (void)classified;
    (void)cycle;
    (void)retry_count;
    return false;
#endif
}

enum snag_call_action
snag_app_recover_call(struct app_state *app, struct turn_retry *retry, const char *turn_id,
    const char *response_id, unsigned int cycle, unsigned int retry_count,
    struct snag_provider_failure *failure, const struct snag_response_graph *graph,
    bool can_refit, bool daybreak_call, const struct snag_model_selection *managed_fallback,
    bool *fallback_daybreak, bool *fallback_protected, int *result,
    char *error, size_t size)
{
    *result = 4;
    struct snag_provider_failure_classification classified =
        snag_provider_failure_classify(failure);
    enum snag_failure_kind kind = classified.kind;
    if (failure->retry_after_ms > app->recovery_delay_ms) {
        app->recovery_delay_ms = failure->retry_after_ms;
    }
    const char *fallback = snag_app_fallback_model(app);
#if SNAJPAGENT_VM
    bool managed = app->managed_subscription_primary;
#else
    bool managed = false;
    *fallback_protected = false;
#endif
    bool gateway_primary = snag_app_managed_gateway_primary(app);
    bool available = kind != SNAG_FAILURE_POLICY && failure->explicit_availability &&
        (failure->http_status == 502 || failure->http_status == 503 ||
            failure->http_status == 504);
    struct snag_model_selection selected = {0};
    if (available && !retry->repeated_gateway_call && !snag_goal_turn_budgeted(&app->session) &&
        !app->session.turn_fallback_active && !failure->new_input &&
        !app->stream_failed && !app->interrupt_requested && !app->input_closed &&
        !app->model_switch_requested && !app->control_requested && strcmp(fallback, "off")) {
        if (managed) {
            selected = *managed_fallback;
        } else {
            char warning[256] = {0};
            if (snag_app_resolve_fallback(app, fallback, &selected, warning, sizeof(warning)) < 0 ||
                !selected.provider->fallback_daybreak)
                selected.provider = NULL;
        }
    }
    bool gateway_rejection = !selected.provider && gateway_primary &&
        gateway_rejection_can_repeat(app, failure, graph, classified, cycle, retry_count) &&
        reserve_retry(app, retry, failure->rejection_kind, true);
    enum snag_call_action action = selected.provider ? SNAG_CALL_FALLBACK :
        gateway_rejection ? SNAG_CALL_REPEAT :
        choose_action(app, retry, failure, kind, graph, can_refit);
    if (daybreak_call && kind != SNAG_FAILURE_POLICY) {
        retry->stop_retries = true;
        action = SNAG_CALL_FINISHED;
        if (snag_app_goal_pause(app, "turn_stopped", error, size) < 0)
            return SNAG_CALL_ERROR;
    }
    if (action == SNAG_CALL_REFIT) return action;
    if (action == SNAG_CALL_FALLBACK && !selected.provider) {
        char warning[256] = {0};
        if (managed) {
            action = SNAG_CALL_FINISHED;
        } else if (snag_app_resolve_fallback(app, fallback, &selected, warning,
                       sizeof(warning)) < 0) {
            if (snag_ui_text(&app->ui, SNAG_UI_WARNING, warning) < 0) return SNAG_CALL_ERROR;
            action = SNAG_CALL_FINISHED;
        } else if (selected.provider->fallback_daybreak) {
            action = SNAG_CALL_FINISHED;
        }
    }

    const char *class_name = kind == SNAG_FAILURE_CONTEXT ? "context" : "provider";
    const char *cause = "provider_failure";
    char message[512];
    if (app->stream_failed) {
        class_name = app->stream_errno == EPROTO ? "protocol"
            : app->stream_errno == EOVERFLOW ? "resource" : "output";
        cause = app->stream_errno == EPROTO ? "protocol_failure" : "output_failure";
        if (!strcmp(class_name, "output")) *result = 6;
        (void)snag_strcpy(message, sizeof(message), app->stream_error[0]
            ? app->stream_error : "assistant output could not be delivered");
    } else if (classified.refusal) {
        (void)snprintf(message, sizeof(message),
            "%s The request was not retried or sent to another model. "
            "The refused turn is closed.%s%s", classified.refusal,
            *error ? " Provider detail: " : "", error);
    } else {
        (void)snag_strcpy(message, sizeof(message), *error ? error : "provider response failed");
    }
    json_t *partial = snag_app_partial_public_json(app);
    if (!partial) return SNAG_CALL_ERROR;
    if (action == SNAG_CALL_FALLBACK || action == SNAG_CALL_REPEAT) {
#if SNAJPAGENT_VM
        app->managed_subscription_transition = managed && action == SNAG_CALL_FALLBACK;
#endif
        /* Protected fallback binds the first failed attempt to its next record. */
        uint64_t attempts = retry->attempts + (managed && action == SNAG_CALL_FALLBACK);
        int rc = record_response_failure(app, attempts, false, turn_id, response_id, cycle,
            class_name, message, partial, retry_count, NULL, error, size);
        if (!rc && action == SNAG_CALL_FALLBACK)
            rc = start_call_fallback(app, turn_id, &selected, message, error, size);
#if SNAJPAGENT_VM
        app->managed_subscription_transition = false;
        if (rc < 0 && managed) managed_subscription_protection_lost(app);
#endif
        if (rc < 0) return SNAG_CALL_ERROR;
        if (action == SNAG_CALL_REPEAT) {
            uint64_t input_generation = app->input_generation;
            enum snag_call_action next = wait_pending(app, retry, turn_id, message, error, size);
            if (!gateway_rejection || next != SNAG_CALL_REPEAT) return next;
            retry->repeated_gateway_call = true;
            if (input_generation == app->input_generation &&
                snag_app_managed_gateway_retry_current(app))
                return SNAG_CALL_REPEAT;
            retry->stop_retries = true;
            return snag_app_fail_turn(app, retry, turn_id, cause, "provider", message,
                       error, size) < 0 ? SNAG_CALL_ERROR : SNAG_CALL_FINISHED;
        }
        if (managed) {
            retry->stop_retries = true;
#if SNAJPAGENT_VM
            *fallback_protected = !app->managed_team_fallback;
#endif
        }
        *fallback_daybreak = selected.provider->fallback_daybreak;
        return action;
    }

    /* A closed managed response must not re-enter through the active-goal loop. */
    if (gateway_primary) retry->stop_retries = true;
    retry->new_input = !app->stream_failed && failure->new_input;
    if (snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE) {
        if (retry->new_input) retry->limit = retry->attempts;
        if (!app->stream_failed && !failure->new_input &&
            failure->output_correction == SNAG_OUTPUT_CORRECTION_NONE &&
            (kind == SNAG_FAILURE_ACCESS || kind == SNAG_FAILURE_OTHER)) {
            remember_rejection(retry, failure);
        }
    }
    if (snag_app_fail_response(app, retry, turn_id, response_id, cycle, class_name, message,
            partial, retry_count, cause, classified.refusal ? failure : NULL,
            error, size) < 0) {
        return SNAG_CALL_ERROR;
    }
    (void)snag_app_failure_notice(app, message, retry->pending && !retry->new_input);
    if (retry->new_input) *result = SNAG_APP_INPUT_READY;
    return SNAG_CALL_FINISHED;
}
