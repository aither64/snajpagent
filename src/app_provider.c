/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"
#include "host_tool.h"
#include "context.h"
#include "irc_address.h"
#include "json.h"
#include "media.h"
#include "provider.h"
#include "secret.h"
#include "tools.h"
#include "tools_write.h"
#include "wire.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
snag_app_provider_input_pump(void *opaque, unsigned int timeout_ms)
{
    struct app_state *app = opaque;
    uint64_t before = app->input_generation;
    int rc = snag_app_active_input_pump(app, timeout_ms);

    /* The transport calls this again immediately before each curl attempt. */
    if (snag_app_hold_lost_goal_lease(app)) return 2;
    return rc == 0 && before != app->input_generation ? SNAG_PROVIDER_NEW_INPUT : rc;
}

#ifdef SNAJPAGENT_TEST_FIXTURE
static bool fixture_capacity_rejected_once;
static unsigned int fixture_progress_compactions;
static unsigned int fixture_goal_compact_failures;

static json_t *
fixture_model_limits(size_t index)
{
    return json_pack("{s:n,s:o,s:n,s:n,s:o,s:n,s:n}", "auto_compact_input_tokens",
        "context_window_tokens", index < 2u ? json_integer(272000) : json_null(),
        "effective_context_window_percent", "input_context_window_tokens",
        "max_context_window_tokens", index < 2u ? json_integer(872000) : json_null(),
        "max_input_tokens", "max_output_tokens");
}

int snag_fixture_response(const char *prompt, const json_t *steering, const json_t *request,
    const char *cwd, unsigned int cycle, const char *goal_prompt, uint64_t goal_turn_count,
    snag_responses_emit_fn emit, snag_provider_pump_fn pump, void *opaque,
    snag_responses_hosted_fn hosted, void *hosted_opaque, struct snag_response_graph *graph,
    struct snag_provider_failure *failure, char *error, size_t error_size);
int snag_fixture_tool(const struct snag_response_item *call, snag_provider_pump_fn pump,
    void *pump_opaque, json_t **result, char *error, size_t error_size);
bool snag_fixture_real_tool(const struct snag_response_item *call);
#endif

int
snag_app_provider_models(struct app_state *app, const struct snag_provider_config *provider,
    json_t **models, char *error, size_t error_size)
{
#ifdef SNAJPAGENT_TEST_FIXTURE
    static const char *const ids[] = {"gpt-5.6-luna", "gpt-5.6-terra", "vendor/future-model"};
    const char *failure = getenv("SNAJPAGENT_FIXTURE_MODEL_FAILURE");
    json_t *out = NULL;

    (void)app;
    if (models) *models = NULL;
    if (failure && strcmp(failure, provider->name) == 0) {
        if (error_size) (void)snprintf(error, error_size, "fixture model discovery failed");
        return snag_errno(EIO);
    }
    out = json_array();
    if (!models || !out) goto fail;
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        json_t *variants =
            i == 0u   ? json_pack("[s]", "high")
            : i == 1u ? json_pack("[s,s,s,s,s,s]", "low", "medium", "high", "xhigh", "max", "ultra")
                      : json_array();
        json_t *entry = json_pack("{s:s?,s:o,s:s,s:o}", "default_effort",
            i == 0u   ? "high"
            : i == 1u ? "medium"
                      : NULL,
            "efforts", variants, "id", ids[i], "limits", fixture_model_limits(i));
        if (!entry || json_array_append_new(out, entry) < 0) goto fail;
    }
    *models = out;
    return 0;
fail:
    json_decref(out);
    return snag_errno(ENOMEM);
#else
    struct snag_credential credential;
    int rc;
    snag_credential_clear(&credential);
    if (snag_auth_read(app->store.root_fd, provider, false, NULL, &credential,
            snag_app_active_input_pump, app, error, error_size) < 0)
        return -1;
    rc = snag_provider_models_list(
        &(struct snag_provider_connection){app->config, provider, &credential, &app->ui,
            snag_app_provider_input_pump, app, app->session.id, 0,
            snag_app_provider_retry_allowed, NULL, NULL, &app->provider_transport},
        models, error, error_size);
    snag_credential_clear(&credential);
    return rc;
#endif
}

bool
snag_app_exact_count_enabled(enum snag_token_count_mode mode, enum snag_count_capability capability)
{
    return mode == SNAG_TOKEN_COUNT_STRICT ||
           (mode == SNAG_TOKEN_COUNT_AUTO && capability != SNAG_COUNT_UNSUPPORTED);
}

int
snag_app_prepare_daybreak(struct app_state *app, const struct snag_credential *credential,
    struct snag_json_document *request, struct snag_secret_set *protection,
    const char **program, char *error, size_t error_size)
{
    const struct snag_provider_config *provider = app->turn_provider;
    const struct snag_provider_connection connection = {
        .config = app->config, .provider = provider, .credential = credential, .render = &app->ui,
        .pump = snag_app_provider_input_pump, .pump_opaque = app, .session_id = app->session.id,
        .retry_allowed = snag_app_provider_retry_allowed,
#if SNAJPAGENT_VM
        .protection = app->managed_subscription_primary ? &app->managed_subscription_secrets
                                                        : NULL,
#endif
        .transport = &app->provider_transport
    };
    if (!provider->fallback_daybreak)
        return snag_fail(error, error_size, EACCES, "Fallback Daybreak was disabled during setup");

    int rc = snag_provider_daybreak_program(&connection,
        snag_config_model_upstream(provider, app->turn_model), app->turn_effort, protection,
        program, error, error_size);
    if (rc != 0) return rc;
    if (snag_json_set_new(
            request->value, "access_programs", json_pack("{s:s}", "cyber", *program)) < 0 ||
        snag_json_document_measure(request, SNAG_CONTEXT_MAX_REQUEST) < 0)
        return snag_errorf(error, error_size, "Could not prepare the Daybreak request");
    return 0;
}

/* Hosted search is executed by the provider; journal and render it as a tool
 * row without ever treating it as a local call the dispatcher could run. */
static int
hosted_search_activity(void *opaque, bool started, const char *item_id, const char *status,
    const json_t *action, const json_t *sources)
{
    struct app_state *app = opaque;
    char error[256] = {0};
    const char *turn_id = app->session.active_turn_id;
    json_t *data;
    int rc;

    if (!turn_id[0]) return snag_errno(EPROTO);
    if (!(data = json_object()) || json_object_set_new(data, "item_id", json_string(item_id)) < 0 ||
        json_object_set_new(data, "turn_id", json_string(turn_id)) < 0) {
        json_decref(data);
        return snag_errno(errno ? errno : ENOMEM);
    }
    if (started) {
        /* The callback lends its values; the event owns its own copies. */
        if (action && json_object_set_new(data, "action", json_deep_copy(action)) < 0) {
            json_decref(data);
            return snag_errno(errno ? errno : ENOMEM);
        }
    } else {
        if (json_object_set_new(
                data, "status", json_string(status && status[0] ? status : "unknown")) < 0 ||
            (sources && json_object_set_new(data, "sources", json_deep_copy(sources)) < 0)) {
            json_decref(data);
            return snag_errno(errno ? errno : ENOMEM);
        }
    }
    rc = snag_app_commit_event(app, started ? "hosted_search_started" : "hosted_search_finished",
        data, error, sizeof(error));
    return rc < 0 ? snag_errno(errno ? errno : EIO) : 0;
}

#ifndef SNAJPAGENT_TEST_FIXTURE
static int
media_count(struct app_state *app, const json_t *request, uint64_t *tokens, const char **method,
    char *error, size_t size)
{
    struct snag_model_limit_config limits;
    (void)snag_config_resolve_limits(
        app->config, app->turn_provider->name, app->turn_model, &limits, NULL);
    if (snag_media_token_bound(request, limits.image_tokens, tokens, error, size) < 0) return -1;
    *method = "media_upper_bound";
    if (size) *error = '\0';
    return SNAG_APP_COUNT_SKIPPED;
}
#endif

int
snag_app_provider_count(struct app_state *app, const json_t *count_request,
    const struct snag_credential *credential, uint64_t *input_tokens, const char **count_method,
    char *error, size_t error_size)
{
#ifdef SNAJPAGENT_TEST_FIXTURE
    (void)credential;
    if (strcmp(snag_json_string(count_request, "model"),
            snag_config_model_upstream(app->turn_provider, app->turn_model)) != 0)
        return snag_errorf(
            error, error_size, "fixture count request did not resolve the provider model");
    (void)input_tokens;
    if (app->turn_provider->exact_token_count == SNAG_TOKEN_COUNT_STRICT) {
        *count_method = "exact";
        *input_tokens = 1000u;
    }
    if (app->session.last_user && strcmp(app->session.last_user, "compact_budget") == 0) {
        *input_tokens = 90000u;
        *count_method = "exact";
    }
    if (app->session.last_user && strcmp(app->session.last_user, "compact_budget_once") == 0 &&
        json_object_get(count_request, "tools")) {
        *input_tokens = app->session.compact_id[0] ? 1000u : 90000u;
        *count_method = "exact";
    }
    if (app->session.last_user && !strcmp(app->session.last_user, "compact_media_bound_after") &&
        json_object_get(count_request, "tools")) {
        *input_tokens = 90000u;
        *count_method = app->session.compact_id[0] ? "media_upper_bound" : "exact";
    }
    if (app->session.last_user && strcmp(app->session.last_user, "compact_after_progress") == 0 &&
        json_object_get(count_request, "tools")) {
        *input_tokens = fixture_progress_compactions == 0u || (fixture_progress_compactions == 1u &&
                                                                  app->session.active_cycle > 0u)
                            ? 90000u
                            : 1000u;
        *count_method = "exact";
    }
    {
        bool wait_for_mention;

        struct snag_buf encoded = {.max = SNAG_WIRE_BODY_MAX};
        if (snag_json_canonical(count_request, &encoded) < 0 || snag_buf_terminate(&encoded) < 0) {
            if (error_size)
                (void)snprintf(error, error_size, "fixture count request could not be encoded");
            snag_buf_free(&encoded);
            return -1;
        }
        wait_for_mention = strstr((const char *)encoded.data, "network_count_wait") != NULL &&
                           strstr((const char *)encoded.data, "network count mention") == NULL;
        snag_buf_free(&encoded);
        if (wait_for_mention)
            for (unsigned int i = 0u; i < 100u; ++i) {
                int pump_rc = snag_app_active_input_pump(app, 20u);

                if (pump_rc != 0) return pump_rc;
            }
    }
    return 0;
#else
    bool endpoint_unsupported = false;
    uint64_t exact_tokens = 0u;
    int rc;

    bool images = snag_media_request_has_images(count_request);
    if (!snag_app_exact_count_enabled(
            app->turn_provider->exact_token_count, app->turn_capacity.count_capability)) {
        if (images)
            return media_count(app, count_request, input_tokens, count_method, error, error_size);
        return SNAG_APP_COUNT_SKIPPED;
    }
    rc = snag_provider_responses_count(
        &(struct snag_provider_connection){app->config, app->turn_provider, credential, &app->ui,
            snag_app_provider_input_pump, app, app->session.id, 0,
            snag_app_provider_retry_allowed, NULL, NULL, &app->provider_transport},
        count_request, &exact_tokens, &endpoint_unsupported, error, error_size, NULL);
    if (rc == 0) {
        *input_tokens = exact_tokens;
        *count_method = "exact";
        snag_app_record_model_accounting(app, SNAG_COUNT_SUPPORTED, 0u);
        return 0;
    }
    if (!endpoint_unsupported) return rc;
    snag_app_record_model_accounting(app, SNAG_COUNT_UNSUPPORTED, 0u);
    if (app->turn_provider->exact_token_count == SNAG_TOKEN_COUNT_STRICT) return rc;
    if (images)
        return media_count(app, count_request, input_tokens, count_method, error, error_size);
    if (error_size) error[0] = '\0';
    return SNAG_APP_COUNT_SKIPPED;
#endif
}

int
snag_app_provider_compact(struct app_state *app, const json_t *compact_request,
    const struct snag_credential *credential, struct snag_json_document *output,
    struct snag_secret_set *protection, char *error, size_t error_size)
{
#ifdef SNAJPAGENT_TEST_FIXTURE
    json_t *fixture_output = json_pack(
        "[{s:s,s:s}]", "encrypted_content", "fixture-native-compact", "type", "compaction");

    (void)compact_request;
    (void)credential;
    (void)protection;
    if (snag_auth_uses_codex(app->turn_provider->auth) && app->session.last_user &&
        strcmp(app->session.last_user, "native_compact_unavailable") == 0) {
        json_decref(fixture_output);
        return SNAG_PROVIDER_UNSUPPORTED;
    }
    if (app->session.last_user && strcmp(app->session.last_user, "compact_fail") == 0) {
        json_decref(fixture_output);
        return snag_errorf(error, error_size, "fixture compaction failed");
    }
    if (app->session.goal_prompt && !strcmp(app->session.goal_prompt, "compaction recovery goal") &&
        fixture_goal_compact_failures < 9u) {
        ++fixture_goal_compact_failures;
        json_decref(fixture_output);
        return snag_errorf(error, error_size, "fixture transient compact rejection");
    }
    if (app && app->session.last_user &&
        (snag_string_in(app->session.last_user, "compaction_steer capacity_recovery_steer")))
        for (unsigned int i = 0u; i < 100u; ++i) {
            int pump_rc = snag_app_active_input_pump(app, 20u);

            if (pump_rc != 0) {
                json_decref(fixture_output);
                return pump_rc;
            }
        }
    int rc = snag_context_compact_output_set(output, fixture_output, error, error_size);
    if (rc == 0 && app->session.last_user &&
        strcmp(app->session.last_user, "compact_after_progress") == 0)
        ++fixture_progress_compactions;
    return rc;
#else
    return snag_provider_responses_compact_observed(
        &(struct snag_provider_connection){app->config, app->turn_provider, credential, &app->ui,
            snag_app_provider_input_pump, app, app->session.id, 0,
            snag_app_provider_retry_allowed, NULL, NULL, &app->provider_transport},
        compact_request, output, protection, error, error_size, NULL);
#endif
}

int
snag_app_provider_run(struct app_state *app, const char *prompt, const json_t *steering,
    unsigned int cycle, const json_t *create_request, const struct snag_credential *credential,
    struct snag_response_graph *graph, struct snag_provider_failure *failure,
    struct snag_secret_set *protection, bool repeat_gateway_rejection, char *error,
    size_t error_size, unsigned int *retry_count)
{
#ifdef SNAJPAGENT_TEST_FIXTURE
    (void)repeat_gateway_rejection;
    (void)credential;
    (void)protection;
    if (failure) memset(failure, 0, sizeof(*failure));
    if (retry_count) *retry_count = 0u;
    if (((snag_string_in(prompt, "capacity_recovery capacity_recovery_steer")) &&
            !fixture_capacity_rejected_once) ||
        strcmp(prompt, "capacity_recovery_twice") == 0) {
        fixture_capacity_rejected_once = true;
        if (failure) {
            memcpy(failure->code, "context_length_exceeded", 24u);
            memcpy(failure->message, "fixture context rejected", 25u);
            failure->context_limit_tokens = 100000u;
            failure->requested_input_tokens = 90000u;
        }
        if (error_size) (void)snprintf(error, error_size, "fixture context rejected");
        return snag_errno(EOVERFLOW);
    }
    {
        json_t *input = json_object_get(create_request, "input");
        bool read_only = app->session.active_read_only;

        if (app->session.compact_id[0] &&
            snag_string_in(prompt, "compact_budget_once compact_after_progress")) {
            bool summary = false;
            for (size_t i = 0u; i < json_array_size(input); ++i) {
                const char *type = snag_json_string(json_array_get(input, i), "type");
                if (type && !strcmp(type, "compaction")) summary = true;
            }
            if (!summary) {
                return snag_errorf(
                    error, error_size, "fixture lost the successful compaction summary");
            }
        }

        for (size_t i = 0; i < json_array_size(input); ++i) {
            json_t *message = json_array_get(input, i);
            const char *role = snag_json_string(message, "role");
            json_t *content = json_object_get(message, "content");

            if (!role || strcmp(role, "developer") != 0) continue;
            for (size_t j = 0; j < json_array_size(content); ++j) {
                const char *text = snag_json_string(json_array_get(content, j), "text");
                if ((read_only || app->session.active_queued || app->session.pending_queue_count) &&
                    text && strncmp(text, "Persistent goal ", 16u) == 0)
                    return snag_errorf(
                        error, error_size, "fixture: goal reminder bypassed queued work");
            }
        }
    }
    if (snag_app_request_ready(app) < 0) return -1;
    /* Keep the accepted rebased request in flight so typeahead can steer it. */
    if (strcmp(prompt, "capacity_recovery_steer") == 0 && cycle == 2u)
        for (unsigned int i = 0u; i < 100u; ++i) {
            int pump_rc = snag_app_active_input_pump(app, 20u);

            if (pump_rc != 0) return pump_rc;
        }
    return snag_fixture_response(prompt, steering, create_request, app->session.cwd, cycle,
        app->session.goal_prompt, app->session.goal_turn_count, snag_app_stream_public,
        snag_app_active_input_pump, app, hosted_search_activity, app, graph, failure, error,
        error_size);
#else
    (void)prompt;
    (void)steering;
    (void)cycle;
    if (retry_count) *retry_count = 0u;
    snag_provider_preview_fn preview = NULL;
#if SNAJPAGENT_VM
    if (app->assistant_preview.input_seq) preview = snag_app_preview_observe;
#endif
    bool managed_gateway = snag_app_managed_gateway_primary(app) &&
        snag_provider_dispatch_guard_available();
    const struct snag_provider_connection connection = {
        .config = app->config,
        .provider = app->turn_provider,
        .credential = credential,
        .render = &app->ui,
        .pump = snag_app_provider_input_pump,
        .pump_opaque = app,
        .session_id = app->session.id,
        .retry_allowed = managed_gateway ? snag_app_managed_gateway_retry_allowed
                                          : snag_app_provider_retry_allowed,
        .progress = snag_app_context_progress,
        .transport = &app->provider_transport,
    };
#if SNAJPAGENT_VM && defined(SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS)
    if (!strcmp(prompt, "synthetic retention seed")) {
        struct snag_secret_set *retained = &app->managed_subscription_secrets;
        /* Exhaust the budget only after the two original masks have passed admission. */
        if (!app->managed_subscription_primary || app->managed_subscription_protection_failed ||
            !retained->checked_config || retained->unresolved_sources ||
            retained->wire.count != 2u || !retained->retained_bytes ||
            snag_secret_set_limit(retained, retained->retained_bytes) < 0)
            return snag_errorf(error, error_size, "fixture: retention seed lacks two masks");
    } else if (!strcmp(prompt, "synthetic mixed instructions") ||
        !strcmp(prompt, "clean after retention failure")) {
        const struct snag_secret_set *retained = &app->managed_subscription_secrets;
        if (!app->managed_subscription_primary ||
            !app->managed_subscription_protection_failed || retained->values ||
            retained->capacity || retained->retained_bytes || retained->retained_limit ||
            retained->wire.values || retained->wire.count || retained->checked_config ||
            retained->unresolved_sources)
            return snag_errorf(
                error, error_size, "fixture: mixed protection remained before transport");
    }
#endif
    return snag_provider_responses_create_observed(&connection, create_request,
        snag_app_stream_public, app, hosted_search_activity, app, snag_app_request_ready, app,
        graph, failure, protection, preview,
        managed_gateway ? snag_app_managed_gateway_retry_current : NULL,
        repeat_gateway_rejection, error, error_size, retry_count);
#endif
}

static int
tool_input_pump(void *opaque, unsigned int timeout_ms)
{
    struct app_state *app = opaque;
    int rc = snag_app_active_input_pump(opaque, timeout_ms);

    if (rc == 0 && (app->irc_urgent.len || (app->irc_sleep_released && app->irc_background.len)))
        return 1;
    return rc;
}

static bool
irc_tool_route(const struct app_state *app, const json_t *destination, struct snag_irc_route *route)
{
    const char *text = json_is_string(destination) ? json_string_value(destination) : NULL;
    uint32_t id;
    size_t body;
    char selector[16u];

    memset(route, 0, sizeof(*route));
    if (((!destination || json_is_null(destination)) && app->irc_request_route.count == 1u) ||
        (text && strcmp(text, "all") == 0)) {
        *route = app->irc_request_route;
        return route->count != 0u;
    }
    if (!text || strlen(text) > 10u) return false;
    (void)snprintf(selector, sizeof(selector), "/%s", text);
    if (snag_irc_target_parse(selector, strlen(selector), &id, &body) != SNAG_IRC_TARGET_SELECT)
        return false;
    for (size_t i = 0u; i < app->irc_request_route.count; ++i)
        if (app->irc_request_route.targets[i].id == id) {
            route->targets[route->count++] = app->irc_request_route.targets[i];
            return true;
        }
    return false;
}

static bool
agent_query(const json_t *data)
{
    const json_t *route = json_object_get(data, "routing");
    const char *identity = snag_json_string(route, "identity");
    const char *kind = snag_json_string(route, "conversation_kind");
    return identity && kind && !strcmp(identity, "agent") && !strcmp(kind, "query");
}

static int
query_listing(struct snag_buf *out, const struct snag_irc_destinations *destinations,
    const json_t *directory)
{
    struct snag_irc_scopes scopes;
    if (out) snag_irc_capture_scopes(destinations, &scopes);
    const char *connection, *conversation;
    json_t *entry, *item;
    int found = 0;
    json_object_foreach((json_t *)directory, connection, entry)
    {
        (void)connection;
        json_object_foreach(json_object_get(entry, "conversations"), conversation, item)
        {
            const json_t *data = json_object_get(item, "data");
            if (!agent_query(data)) continue;
            found = 1;
            if (out) {
                struct snag_irc_event event;
                if (snag_irc_event_record_read("irc_event_v2", data, &event) < 0) return -1;
                bool available = snag_app_irc_conversation_available(&scopes, directory, &event);
                if (snag_buf_printf(out,
                    "query:%s endpoint=%s peer=%s generation=%llu status=%s\n",
                    conversation, event.endpoint, event.route.peer,
                    (unsigned long long)event.route.generation,
                    available ? "available" : "unavailable") < 0)
                    return -1;
            }
        }
    }
    return found;
}

static int
irc_tool_query_target(struct app_state *app, const char *selector,
    struct snag_irc_query_target *target, char *error, size_t error_size)
{
    struct snag_irc_scopes scopes;
    snag_irc_capture_scopes(&app->irc_request_destinations, &scopes);
    return snag_app_irc_query_target(app, &scopes, app->irc_request_conversations, SNAG_IRC_AGENT,
        0u, selector, NULL, target, error, error_size);
}

static int
channel_listing(
    struct snag_buf *out, const struct snag_irc_destinations *destinations, const json_t *directory)
{
    struct snag_irc_scopes scopes;
    snag_irc_capture_scopes(destinations, &scopes);
    bool extra = false;
    for (size_t i = 0u; i < destinations->count; ++i) {
        const struct snag_irc_destination *scope = &destinations->items[i];
        const json_t *connection = json_object_get(directory, scope->connection);
        const char *id;
        json_t *item;
        json_object_foreach(json_object_get(connection, "conversations"), id, item)
        {
            const json_t *data = json_object_get(item, "data");
            const json_t *route = json_object_get(data, "routing");
            const char *kind = snag_json_string(route, "conversation_kind");
            const char *identity = snag_json_string(route, "identity");
            if (!kind || !identity || strcmp(kind, "channel") || strcmp(identity, "agent"))
                continue;
            struct snag_irc_event event;
            if (snag_irc_event_record_read("irc_event_v2", data, &event) < 0) return -1;
            if (!snag_irc_name_equal(scope->casemapping[SNAG_IRC_AGENT], event.room, scope->room))
                extra = true;
            bool joined = snag_app_irc_conversation_available(&scopes, directory, &event);
            if (!out) continue;
            struct snag_irc_contact_labels labels;
            const char *peer = "";
            size_t length = 0u;
            if (scope->contact && snag_irc_contact_labels(scope->endpoint, &labels)) {
                peer = scope->contact_host ? labels.client : labels.host;
                length = scope->contact_host ? labels.client_len : labels.host_len;
                joined = joined && scope->joined;
            }
            if (snag_buf_printf(out,
                    "channel:%s endpoint=%s room=%s generation=%llu joined=%s%s%.*s\n",
                    id, scope->endpoint, event.room, (unsigned long long)event.route.generation,
                    joined ? "true" : "false", length ? " peer_session=" : "", (int)length,
                    peer) < 0)
                return -1;
        }
    }
    return extra ? 1 : 0;
}

static bool
channel_selector(const char *selector)
{
    if (!strncmp(selector, "channel:", 8u)) return true;
    struct snag_irc_address address;
    return snag_irc_address_parse(&address, selector, SNAG_IRC_MESSAGE_ADDRESS, NULL, 0u) == 0 &&
           strchr("#&+!", address.target[0]) != NULL;
}

static int
irc_send_result(struct app_state *app, int status, struct snag_buf *report, json_t **result)
{
    json_t *sends = app->irc_tool_sends;
    int rc = -1;
    uint64_t deadline = snag_monotonic_ms() + 250u;
    while (!status && json_object_size(sends) && snag_monotonic_ms() < deadline) {
        const char *id;
        json_t *send;
        bool waiting = false;
        json_object_foreach(sends, id, send) {
            (void)id;
            int state = (int)json_integer_value(json_object_get(send, "state"));
            waiting |= state == SNAG_IRC_PENDING || state == SNAG_IRC_WRITTEN;
        }
        if (!waiting) break;
        int pumped = snag_app_active_input_pump(app, 25u);
        if (pumped < 0) goto out;
        if (pumped) break;
        if (app->execute || app->input_closed) (void)snag_sleep_ms(25u);
    }
    if (!status && json_object_size(sends)) {
        unsigned int counts[SNAG_IRC_UNCERTAIN + 1u] = {0};
        const char *id;
        json_t *send;
        json_object_foreach(sends, id, send) {
            (void)id;
            int state = (int)json_integer_value(json_object_get(send, "state"));
            if (state < SNAG_IRC_PENDING || state > SNAG_IRC_UNCERTAIN) goto out;
            ++counts[state];
        }
        snag_buf_reset(report);
        if (snag_buf_printf(report,
            "IRC send batch: %u acknowledged by server; %u written (unconfirmed); "
            "%u pending; %u failed; %u uncertain.\n",
            counts[SNAG_IRC_ACKNOWLEDGED], counts[SNAG_IRC_WRITTEN], counts[SNAG_IRC_PENDING],
            counts[SNAG_IRC_FAILED], counts[SNAG_IRC_UNCERTAIN]) < 0) goto out;
        json_object_foreach(sends, id, send) {
            int state = (int)json_integer_value(json_object_get(send, "state"));
            const char *revised = snag_json_string(send, "revised_text");
            if (state >= SNAG_IRC_FAILED && snag_buf_printf(report, "%s target=%s: %s.\n",
                id, snag_json_string(send, "target"),
                state == SNAG_IRC_FAILED ? "failed" : "delivery uncertain") < 0) goto out;
            if (revised && snag_buf_printf(report,
                "%s: server revised the message body:\n%s\n", id, revised) < 0) goto out;
        }
        status = counts[SNAG_IRC_FAILED] || counts[SNAG_IRC_UNCERTAIN];
    }
    if (snag_buf_terminate(report) < 0) goto out;
    *result = snag_tool_result_terminal(status == 0, (const char *)report->data);
    rc = *result ? 0 : -1;
out:
    app->irc_tool_sends = NULL;
    json_decref(sends);
    return rc;
}

static int
irc_tool_channel_send(struct app_state *app, const char *selector, const char *text, bool topic,
    bool notice, bool action, json_t **result, char *error, size_t error_size)
{
    struct snag_irc_scopes scopes;
    snag_irc_capture_scopes(&app->irc_request_destinations, &scopes);
    struct snag_irc_channel_target target;
    struct snag_buf report = {.max = SNAG_MAX_IRC_SNAPSHOT};
    app->irc_tool_sends = topic ? NULL : json_object();
    if (!topic && !app->irc_tool_sends) goto fail;
    int rc = snag_app_irc_channel_target(app, &scopes, app->irc_request_conversations,
        selector, &target, error, error_size);
    if (!rc) {
        if (topic) {
            rc = snag_irc_channel_action(
                app->irc, &target, SNAG_IRC_CHANNEL_TOPIC, text, NULL, error, error_size);
            if (!rc) rc = snag_buf_printf(&report, "Topic command queued to %s.\n", target.room);
        } else {
            rc = snag_irc_channel_send(app->irc, &target,
                notice ? SNAG_IRC_NOTICE : SNAG_IRC_MESSAGE, text, action, &report, error,
                error_size);
        }
    }
    if (rc && snag_buf_printf(&report, "%s\n", error[0] ? error : "channel command failed") < 0)
        goto fail;
    rc = irc_send_result(app, rc, &report, result);
    snag_buf_free(&report);
    return rc;
fail:
    json_decref(app->irc_tool_sends);
    app->irc_tool_sends = NULL;
    snag_buf_free(&report);
    return -1;
}

static int
irc_tool_query_send(struct app_state *app, const char *selector, const char *text, bool notice,
    bool action, json_t **result, char *error, size_t error_size)
{
    struct snag_irc_query_target target;
    struct snag_buf report = {.max = SNAG_MAX_IRC_SNAPSHOT};
    app->irc_tool_sends = json_object();
    if (!app->irc_tool_sends) goto fail;
    int rc = irc_tool_query_target(app, selector, &target, error, error_size);
    if (!rc)
        rc = snag_irc_query_send(app->irc, &target, notice ? SNAG_IRC_NOTICE : SNAG_IRC_MESSAGE,
            text, action, &report, error, error_size);
    if (rc && snag_buf_printf(&report, "%s\n", error[0] ? error : "private send failed") < 0)
        goto fail;
    rc = irc_send_result(app, rc, &report, result);
    snag_buf_free(&report);
    return rc;
fail:
    json_decref(app->irc_tool_sends);
    app->irc_tool_sends = NULL;
    snag_buf_free(&report);
    return -1;
}

static int
video_transcribe(void *opaque, const json_t *source, uint64_t start, uint64_t end, json_t **result)
{
    struct app_state *app = opaque;
    return snag_tools_transcribe_asset(&app->session, source, start, end, app->store.root_fd,
        app->config, snag_app_active_input_pump, app, snag_ui_wake_fd(&app->ui), result);
}

static int
download_queue_tool(struct app_state *app, const struct snag_response_item *call, json_t **result,
    char *error, size_t error_size)
{
    const char *action = snag_json_string(call->arguments, "action");
    if (!action || !snag_json_arg_keys(call->arguments, "action", "id reason", error, error_size)) {
        *result = snag_tool_result_terminal(
            false, error[0] ? error
                            : "download_queue requires action=list, remove or clear; id is "
                              "required for remove.");
        return *result ? 0 : -1;
    }
    json_t *queue = app->session.download_queue;
    if (!strcmp(action, "list")) {
        struct snag_buf text;
        snag_buf_init(&text, SIZE_MAX);
        size_t count = queue ? json_array_size(queue) : 0u;
        if (snag_buf_printf(&text, "%zu pending workstation download(s).", count) < 0) goto oom;
        for (size_t i = 0; i < count; ++i) {
            json_t *item = json_array_get(queue, i);
            if (snag_buf_printf(&text, "\n%s  %s  %lld bytes  sha256=%s",
                    snag_json_string(item, "id"), snag_json_string(item, "path"),
                    (long long)json_integer_value(json_object_get(item, "bytes")),
                    snag_json_string(item, "sha256")) < 0)
                goto oom;
        }
        if (snag_buf_terminate(&text) < 0) goto oom;
        *result = snag_tool_result_terminal(true, (const char *)text.data);
        snag_buf_free(&text);
        return *result ? 0 : -1;
    oom:
        snag_buf_free(&text);
        return -1;
    }
    if (app->session.active_read_only) {
        *result = snag_tool_result_terminal(false,
            "download_queue can only list in a read-only turn; remove and clear mutate the queue.");
        return *result ? 0 : -1;
    }
    const char *reason = snag_json_string(call->arguments, "reason");
    if (!reason) reason = "";
    if (!strcmp(action, "remove")) {
        const char *id = snag_json_string(call->arguments, "id");
        if (!id || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN)) {
            *result =
                snag_tool_result_terminal(false, "download_queue remove needs a queued item id.");
            return *result ? 0 : -1;
        }
        if (snag_app_commit_event(app, "download_removed",
                json_pack("{s:s,s:s}", "id", id, "reason", reason), error, error_size) < 0) {
            *result =
                snag_tool_result_terminal(false, error[0] ? error : "No such queued download.");
            return *result ? 0 : -1;
        }
        *result = snag_tool_result_terminal(true,
            "Removed one pending download. Source files and completed downloads were not deleted.");
        return *result ? 0 : -1;
    }
    if (!strcmp(action, "clear")) {
        if (snag_app_commit_event(app, "downloads_cleared", json_pack("{s:s}", "reason", reason),
                error, error_size) < 0)
            return -1;
        *result = snag_tool_result_terminal(true,
            "Cleared the pending download queue. Source files and completed "
            "downloads were not deleted.");
        return *result ? 0 : -1;
    }
    *result =
        snag_tool_result_terminal(false, "download_queue action must be list, remove or clear.");
    return *result ? 0 : -1;
}

int
snag_app_tool_run(struct app_state *app, const struct snag_response_item *call,
    const struct snag_credential *credential, json_t **result, char *error, size_t error_size)
{
    if (call && call->name && snag_goal_scope_active(&app->session) &&
        snag_string_in(call->name, "read_session_history list_goals")) {
        *result = snag_tool_result_terminal(false,
            "Shared session history is unavailable in this independent goal turn.");
        return *result ? 0 : -1;
    }
#if defined(__linux__) && SNAJPAGENT_VM
    struct snag_host_tool *host = call ? snag_host_tool_find(app, call->name) : NULL;
    if (host) return snag_host_tool_run(app, host, call, result);
#endif
    if (call && call->name && !strncmp(call->name, "mcp_", 4u))
        return snag_mcp_call(app->mcp, call, snag_app_active_input_pump, app, result);
    if (call && call->name && !strcmp(call->name, "read_tool_output"))
        return snag_app_output_page(app, call, result, error, error_size);
    if (call && call->name && !strcmp(call->name, "read_session_history")) {
        struct snag_secret_set secrets = {0};
        *result = NULL;
        int rc = snag_secret_set_build(&secrets, app->config, credential, error, error_size);
        if (!rc) {
            rc = snag_app_history_page(app, call, &secrets.wire, result, error, error_size);
        }
        if (!rc && *result) rc = snag_secret_result(&secrets, *result, error, error_size);
        snag_secret_set_free(&secrets);
        return rc;
    }
    if (call && call->name && !strcmp(call->name, "voice_output"))
        return snag_app_voice_output(app, call, result, error, error_size);
    if (call && call->name && !strcmp(call->name, "list_goals"))
        return snag_app_goal_list(app, call, result, error, error_size);
    if (call && call->name && !strcmp(call->name, "running_commands"))
        return snag_app_running_tool(app, call, credential, result, error, error_size);
    if (call && call->name && !strcmp(call->name, "skills"))
        return snag_app_skills_tool(app, call, result, error, error_size);
    if (call && call->name &&
        (!strcmp(call->name, "work_context") || !strcmp(call->name, "cd")))
        return snag_app_work_context_tool(app, call, result, error, error_size);
    if (call && call->name && !strcmp(call->name, "download_queue"))
        return download_queue_tool(app, call, result, error, error_size);
    if (call && call->name &&
        (!strcmp(call->name, "read_document") || !strcmp(call->name, "view_video") ||
            !strcmp(call->name, "view_image") || !strcmp(call->name, "listen_audio") ||
            !strcmp(call->name, "transcribe_audio") ||
            (!app->session.active_read_only && !strcmp(call->name, "speak_text")))) {
        struct snag_secret_set secrets = {0};
        int rc = snag_secret_set_build(&secrets, app->config, credential, error, error_size);
        if (!rc) {
            if (!strcmp(call->name, "read_document"))
                rc = snag_tools_document(call, &app->session, snag_app_active_input_pump, app,
                    snag_ui_wake_fd(&app->ui), result);
            else if (!strcmp(call->name, "view_video"))
                rc = snag_tools_video(call, &app->session, snag_app_active_input_pump, app,
                    video_transcribe, result);
            else if (!strcmp(call->name, "view_image"))
                rc = snag_tools_image(call, &app->session, snag_app_active_input_pump, app, result);
            else
                rc = snag_tools_audio(call, &app->session, app->store.root_fd, app->config,
                    snag_app_active_input_pump, app, snag_ui_wake_fd(&app->ui), result);
        }
        if (!rc && *result) rc = snag_secret_result(&secrets, *result, error, error_size);
        snag_secret_set_free(&secrets);
        return rc;
    }
    /* Exploration tools are available in every turn. */
    if (call && call->name && snag_read_only_tool(call->name)) {
        struct snag_secret_set secrets = {0};
        int rc = snag_secret_set_build(&secrets, app->config, credential, error, error_size);
        if (rc == 0)
            rc = snag_tools_read_only(
                call, app->session.cwd, snag_app_active_input_pump, app, result);
        if (rc == 0 && *result) rc = snag_secret_result(&secrets, *result, error, error_size);
        snag_secret_set_free(&secrets);
        return rc;
    }
    if (app->session.active_read_only) {
        *result = snag_tool_result_terminal(false,
            "Tool unavailable: this turn is read-only; use get_cwd, list_files, "
            "read_file, grep or view_image.");
        return *result ? 0 : -1;
    }
    if (call && call->name && strcmp(call->name, "write_file") == 0)
        return snag_tools_write_file(call, app->session.cwd, result, error, error_size);
    if (call && call->name && strcmp(call->name, "edit_file") == 0)
        return snag_tools_edit_file(call, app->session.cwd, result, error, error_size);

    if (call && call->name && !strcmp(call->name, "select_model"))
        return snag_app_select_model_tool(app, call, result, error, error_size);

    if (call && call->name && !strcmp(call->name, "send_file")) {
        const char *path = NULL;
        if (!snag_json_arg_keys(call->arguments, "path", "", error, error_size) ||
            !snag_json_arg_text(call->arguments, "path", 1u, SNAG_PATH_MAX_BYTES, false, &path,
                error, error_size)) {
            *result = snag_tool_result_terminal(false, error);
            return *result ? 0 : -1;
        }
        /* Journal the export before touching the terminal so uncertain sends
         * survive interruption and detached sessions never emit file frames. */
        if (snag_app_download_queue(app, path, result, error, error_size) < 0) return -1;
        if (strcmp(snag_json_string(*result, "status"), "succeeded") ||
            app->pager || app->attaching)
            return 0;
        json_t *item = json_incref(json_array_get(
            app->session.download_queue, json_array_size(app->session.download_queue) - 1u));
        int rc = snag_app_remote_probe(app);
        uint64_t deadline = snag_monotonic_ms() + 1000u;
        while (rc == 0 && !app->remote_verified && app->remote_nonce[0] &&
               snag_monotonic_ms() < deadline) {
            if (snag_app_active_input_pump(app, 25u) != 0) break;
        }
        bool live = rc == 0 && app->remote_verified;
        app->remote_available = live;
        app->remote_verified = false;
        app->remote_nonce[0] = '\0';
        /* A detached native session has no workstation to answer a title
         * challenge. Leave its queued result and editable draft untouched. */
        bool attached = !app->ui.native || snag_ui_session_attachment(&app->ui);
        if (live || (!app->execute && app->ui.opened && attached)) {
            json_t *queued = *result;
            *result = NULL;
            bool unavailable = false;
            rc = snag_app_download_pending(app, item, &unavailable, result, error, error_size);
            if (rc == 0 && unavailable) {
                json_decref(*result);
                *result = queued;
            } else {
                json_decref(queued);
                if (rc == 0)
                    rc = snag_ui_text(&app->ui,
                        !strcmp(snag_json_string(*result, "status"), "succeeded") ? SNAG_UI_HOST
                                                                                  : SNAG_UI_ERROR,
                        snag_json_string(*result, "model_text"));
            }
        }
        json_decref(item);
        return rc;
    }

    if (call && call->name && !strcmp(call->name, "set_command_shell")) {
        const char *path = NULL;
        char message[SNAG_CONFIG_PATH_MAX + 64u];
        *result = NULL;
        if (!snag_json_arg_keys(call->arguments, "path", "", error, error_size) ||
            !snag_json_arg_text(call->arguments, "path", 1u, SNAG_CONFIG_PATH_MAX, false, &path,
                error, error_size) ||
            snag_config_shell_validate(path, error, error_size) < 0)
            return (*result = snag_tool_result_terminal(false, error)) ? 0 : -1;
        const char *current =
            app->session.command_shell[0] ? app->session.command_shell : app->config->shell;
        bool changed = strcmp(current, path) != 0;
        if (changed && snag_app_commit_event(app, "command_shell_changed",
                           json_pack("{s:s}", "shell", path), error, error_size) < 0)
            return -1;
        (void)snprintf(message, sizeof(message), "command shell: %s%s", path,
            changed ? "" : " (already selected)");
        return (*result = snag_tool_result_terminal(true, message)) ? 0 : -1;
    }

    if (call && call->name && snag_string_in(call->name, "irc_sleep irc_compact"))
        return snag_app_irc_attention_tool(app, call, result, error, error_size);
    if (call && call->name && strcmp(call->name, "timer") == 0)
        return snag_app_timer_tool(app, call, result, error, error_size);
    if (call && call->name && strcmp(call->name, "defer_steering") == 0) {
        if (!call->arguments || !snag_json_exact_keys(call->arguments, ""))
            return (*result = snag_tool_result_terminal(
                        false, "defer_steering takes no arguments: {}."))
                       ? 0
                       : -1;
        if (!app->session.steering_deferred &&
            snag_app_commit_event(app, "steering_deferred",
                json_pack("{s:s}", "turn_id", app->session.active_turn_id), error, error_size) < 0)
            return -1;
        app->steering_requested = false;
        return (*result = snag_tool_result_terminal(
                    true, "steering deferred for the remainder of the turn"))
                   ? 0
                   : -1;
    }
    if (call && call->name && (snag_string_in(call->name, "create_goal update_goal")))
        return snag_app_goal_tool(app, call, result, error, error_size);
    if (call && call->name && snag_string_in(call->name, "irc_connect irc_host irc_disconnect")) {
        const char *endpoint = NULL;
        bool hosting = strcmp(call->name, "irc_host") == 0;
        char message[256];
        int rc;

        *result = NULL;
        if (app->irc_supervised) {
            *result = snag_tool_result_terminal(false, "The supervisor controls IRC connections.");
            return *result ? 0 : -1;
        }
        if (!app->irc)
            return (*result = snag_tool_result_terminal(
                        false, "IRC runtime is not available in this one-shot process."))
                       ? 0
                       : -1;
        if (!strcmp(call->name, "irc_disconnect")) {
            if (!snag_json_arg_keys(call->arguments, "endpoint", "hosting", error, error_size) ||
                !snag_json_arg_text(call->arguments, "endpoint", 1u, SNAG_CONFIG_IRC_ENDPOINT_MAX,
                    false, &endpoint, error, error_size) ||
                !snag_json_arg_bool(call->arguments, "hosting", false, &hosting, error, error_size))
                return (*result = snag_tool_result_terminal(false, error)) ? 0 : -1;
            rc = snag_irc_remove(app->irc, hosting, endpoint, error, error_size);
        } else {
            if (!snag_json_arg_keys(call->arguments, "endpoint", "", error, error_size) ||
                !snag_json_arg_text(call->arguments, "endpoint", 1u, SNAG_CONFIG_IRC_ENDPOINT_MAX,
                    false, &endpoint, error, error_size))
                return (*result = snag_tool_result_terminal(false, error)) ? 0 : -1;
            rc = snag_irc_add(
                app->irc, app->config, app->session.cwd, hosting, endpoint, error, error_size);
        }
        if (rc < 0)
            return (*result = snag_tool_result_terminal(
                        false, error[0] ? error : "IRC endpoint transition failed."))
                       ? 0
                       : -1;
        /* Keep slash commands and later tool calls synchronized with owners
         * that were created or removed directly by the model tool. */
        snag_irc_roles(app->irc, app->config);
        app->networked = snag_irc_enabled(app->config);
        if (snag_app_sync_destinations(app) < 0)
            return snag_errorf(error, error_size, "IRC destination state could not be refreshed");
        (void)snprintf(message, sizeof(message), "IRC %s succeeded for %s",
            !strcmp(call->name, "irc_connect") ? "connect"
            : !strcmp(call->name, "irc_host")  ? "host"
                                               : "disconnect",
            endpoint);
        return (*result = snag_tool_result_terminal(true, message)) ? 0 : -1;
    }
    if (call && call->name && strcmp(call->name, "irc_state") == 0) {
        int rc;

        *result = NULL;
        if (!snag_json_arg_keys(call->arguments, "", "", error, error_size)) {
            *result = snag_tool_result_terminal(false, "irc_state takes an empty JSON object: {}.");
            return *result ? 0 : -1;
        }
        struct snag_buf state = {.max = SNAG_MAX_IRC_SNAPSHOT};
        rc = app->irc ? snag_irc_state(app->irc, &state, error, error_size)
                      : snag_buf_printf(&state, "no active endpoints\n");
        struct snag_irc_destinations destinations;
        snag_irc_destinations(app->irc, &destinations);
        if (!rc && !app->irc_supervised && query_listing(&state, &destinations,
            app->session.irc_conversations) < 0) rc = -1;
        if (!rc && channel_listing(&state, &destinations, app->session.irc_conversations) < 0)
            rc = -1;
        if (!rc)
            rc = snag_buf_printf(&state,
                "IRC model delivery: %s; sleep_until_ms=%llu; wake_after_messages=%llu\n"
                "IRC context compaction: after_updates=%llu; background_request=%s; "
                "through_seq=%llu\n",
                app->session.irc_sleep_until_ms ? "sleeping" : "awake",
                (unsigned long long)app->session.irc_sleep_until_ms,
                (unsigned long long)app->session.irc_sleep_messages,
                (unsigned long long)app->session.irc_compact_updates,
                app->irc_summary ? "running" : "idle",
                (unsigned long long)app->session.irc_compact_seq);
        if (rc == 0) rc = snag_buf_terminate(&state);
        if (rc == 0) *result = snag_tool_result_terminal(true, (const char *)state.data);
        snag_buf_free(&state);
        return rc < 0 || !*result ? -1 : 0;
    }
    if (call && call->name && (snag_string_in(call->name, "irc_send irc_topic irc_nick"))) {
        bool topic = strcmp(call->name, "irc_topic") == 0;
        bool nick = strcmp(call->name, "irc_nick") == 0;
        const char *field = topic ? "topic" : nick ? "nick" : "text";
        const char *text = snag_json_string(call->arguments, field);
        struct snag_irc_route route;
        int rc;

        *result = NULL;
        if (app->irc_supervised && (nick || !snag_app_irc_admitting(app))) {
            *result = snag_tool_result_terminal(false, nick ? "Managed IRC nicknames are fixed." :
                "The managed IRC connection is unavailable.");
            return *result ? 0 : -1;
        }
        bool notice = false;
        bool action = false;
        if (!snag_json_arg_keys(call->arguments, field,
                topic || nick ? "destination" : "destination notice action", error, error_size) ||
            !snag_json_arg_text(call->arguments, field, topic ? 0u : 1u,
                nick ? SNAG_CONFIG_IRC_NICK_MAX : SNAG_MAX_PUBLIC_ITEM, false, &text, error,
                error_size) ||
            (!topic && !nick &&
                (!snag_json_arg_bool(
                     call->arguments, "notice", false, &notice, error, error_size) ||
                    !snag_json_arg_bool(
                        call->arguments, "action", false, &action, error, error_size)))) {
            *result = snag_tool_result_terminal(false, error);
            return *result ? 0 : -1;
        }
        if (!app->irc) {
            *result = snag_tool_result_terminal(false,
                "IRC runtime is not connected or hosted; use irc_connect or irc_host first.");
            return *result ? 0 : -1;
        }
        const json_t *destination = json_object_get(call->arguments, "destination");
        const char *selector = json_is_string(destination) ? json_string_value(destination) : NULL;
        if (!nick && selector && channel_selector(selector))
            return irc_tool_channel_send(
                app, selector, text, topic, notice, action, result, error, error_size);
        if (!topic && !nick && selector && strcmp(selector, "all") &&
            (!*selector || strspn(selector, "0123456789") != strlen(selector))) {
            if (app->irc_supervised) {
                *result = snag_tool_result_terminal(false,
                    "Choose a joined room. Shared work cannot send private IRC messages.");
                return *result ? 0 : -1;
            }
            return irc_tool_query_send(
                app, selector, text, notice, action, result, error, error_size);
        }
        if (!topic && !nick && !selector && !app->irc_supervised &&
            query_listing(NULL, NULL, app->irc_request_conversations)) {
            *result = snag_tool_result_terminal(false,
                "Select query:CONVERSATION_ID or endpoint/nick for a private message; "
                "select an explicit destination number for channel chat. No message was sent.");
            return *result ? 0 : -1;
        }
        if (!nick && !selector &&
            channel_listing(NULL, &app->irc_request_destinations, app->irc_request_conversations)) {
            *result = snag_tool_result_terminal(false,
                "Select channel:CONVERSATION_ID or endpoint/#room for channel chat, "
                "or an explicit destination number for its default room. No command was sent.");
            return *result ? 0 : -1;
        }
        if (action) {
            *result = snag_tool_result_terminal(
                false, "IRC actions require an explicit query or channel target.");
            return *result ? 0 : -1;
        }
        if (!irc_tool_route(app, json_object_get(call->arguments, "destination"), &route)) {
            *result = snag_tool_result_terminal(false,
                "Select a destination number string from irc_state, or all to broadcast. "
                "Null is valid only for a sole destination. No message was sent.");
            return *result ? 0 : -1;
        }
        struct snag_buf report = {.max = 8192u};
        app->irc_tool_sends = topic || nick ? NULL : json_object();
        if (!topic && !nick && !app->irc_tool_sends) return -1;
        /* Even a failed raw send may have queued an earlier chunk. */
        if (app->managed_irc_v2 && app->ui.update_drain_access && app->irc_tool_sends &&
            app->session.active_turn)
            memcpy(app->irc_tool_queued_turn, app->session.active_turn_id,
                sizeof(app->irc_tool_queued_turn));
        rc = snag_irc_send_route(app->irc, &route, true,
            topic    ? SNAG_IRC_TOPIC
            : nick   ? SNAG_IRC_NICK
            : notice ? SNAG_IRC_NOTICE
                     : SNAG_IRC_MESSAGE,
            text, &report, error, error_size);
        if (rc == 0 && nick) {
            if (!snag_strcpy(
                    app->config->irc.model_nick, sizeof(app->config->irc.model_nick), text))
                rc = -1;
            else
                app->config->irc.model_nick_implicit = false;
        }
        if (rc >= 0) rc = irc_send_result(app, rc, &report, result);
        else {
            json_decref(app->irc_tool_sends);
            app->irc_tool_sends = NULL;
        }
        snag_buf_free(&report);
        return rc < 0 || !*result ? -1 : 0;
    }
#ifdef SNAJPAGENT_TEST_FIXTURE
    /* This fixture covers actual process lifetime through terminal loss. */
    if (!snag_fixture_real_tool(call))
        return snag_fixture_tool(call, snag_app_active_input_pump, app, result, error, error_size);
#endif
    return snag_tools_run(call, app->config, credential, app->session.cwd, tool_input_pump, app,
        snag_ui_wake_fd(&app->ui), result, error, error_size);
}
