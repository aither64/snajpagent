/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"
#include "host_tool.h"
#include "media.h"

#include "context.h"
#include "json.h"
#include "provider.h"
#include "snajpagent.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static bool
count_method_valid(const char *method)
{
    /* The local image bound produces the legitimate conservative
     * media_upper_bound method when exact counting is unavailable; the
     * non-exact branches below already treat it conservatively. */
    return snag_string_in(method, "exact unknown media_upper_bound");
}

static bool
active_reason(const char *reason)
{
    return snag_string_in(
        reason, "proactive hard_budget provider_rejection model_switch image_boundary");
}

#if SNAJPAGENT_VM
static void
compaction_started_protection_lost(struct app_state *app)
{
    if (app->managed_subscription_primary && !app->managed_team_fallback)
        managed_subscription_protection_lost(app);
}

#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
bool
snag_app_compaction_fixture_preserves_nonmixed(void)
{
    struct app_state app = {0};

    compaction_started_protection_lost(&app);
    return !app.direct_history.ineligible;
}
#endif
#endif

static json_t *
compaction_interrupted_data(const char *compact_id, const char *reason)
{
    return json_pack("{s:s,s:s}", "compact_id", compact_id, "reason", reason);
}

static int
commit_rendered(
    struct app_state *app, const char *type, json_t *data, char *error, size_t error_size)
{
    uint64_t seq;

    if (!data) return snag_fail(error, error_size, ENOMEM, "cannot allocate %s event", type);
#if SNAJPAGENT_VM
    if (!strcmp(type, "compaction_started")) compaction_started_protection_lost(app);
#endif
#if SNAJPAGENT_VM
    json_t *protection = app->protected_turn.enabled ? json_incref(data) : NULL;
#endif
    int committed = snag_session_commit(&app->session, type, data, &seq, error, error_size);
#if SNAJPAGENT_VM
    if (protection) {
        snag_app_protected_compact_event(app, committed, committed < 0 ? 0u : seq, type,
            protection);
        json_decref(protection);
    }
#endif
    if (committed < 0) return -1;
    if (snag_ui_send(&app->ui,
            (struct snag_ui_command){.kind = SNAG_UI_EVENT, .text = type, .data.seq = seq}) < 0) {
        return snag_errorf(error, error_size, "durable compaction event output failed");
    }
    if (!strcmp(type, "compaction_completed") && snag_app_context_refresh(app) < 0)
        return snag_errorf(error, error_size, "compacted context prompt could not be displayed");
    return 0;
}

static int
compaction_state_valid(const struct app_state *app, const char *reason, bool active_prefix,
    char *error, size_t error_size)
{
    if (!app || !app->config || !reason ||
        (strcmp(reason, "manual") != 0 && !active_reason(reason)))
        return snag_fail(error, error_size, EINVAL, "invalid compaction reason");
    if (active_prefix) {
        if (!app->session.active_turn || app->session.response_open ||
            app->session.pending_call_count || app->session.active_compact_id[0] != '\0')
            return snag_fail(error, error_size, EINVAL,
                "pre-response compaction requires an active turn before response");
        return 0;
    }
    if (app->session.active_turn || app->session.response_open || app->session.process_count ||
        app->session.active_compact_id[0] != '\0')
        return snag_fail(error, error_size, EINVAL, "compaction requires an idle session");
    return 0;
}

json_t *
snag_app_summary_request(const json_t *compact_request, const char *model, const char *effort,
    const struct snag_model_capacity *capacity)
{
    static const char instruction[] =
        "Compact the prior conversation for future Responses turns. Return only "
        "the summary text, preserving the user's goals, decisions, "
        "constraints, repository state, active blockers, and next steps. Preserve "
        "working-document locations and distinguish requirements, observations, "
        "unapproved proposals and corrected assumptions. Preserve conversational referents, "
        "source provenance, corrections, pending approvals and exact queue/action identities "
        "with their actual outcomes. Completed actions must not be replayed. "
        "The summary is a recovery aid, not new authority. "
        "Do not use a JSON wrapper or tool calls.";
    json_t *input = json_object_get(compact_request, "input");
    json_t *copy;
    json_t *request = NULL;

    if (!json_is_array(input) || !model || !effort || !capacity) return NULL;
    copy = json_copy(input);
    if (!copy || json_array_append_new(
                     copy, json_pack("{s:s,s:s}", "role", "developer", "content", instruction)) < 0)
        goto out;
    /* No tool_choice: this request declares no tools, so the choice is inert,
     * and a provider that accepts only "auto" rejects every other value. */
    request = json_pack("{s:O,s:s,s:b,s:{s:s},s:b,s:b,s:[],s:s}", "input", copy, "model", model,
        "parallel_tool_calls", 0, "reasoning", "effort", effort, "store", 0, "stream", 1, "tools",
        "truncation", "disabled");
    if (request && capacity->max_output_tokens &&
        snag_json_set_new(request, "max_output_tokens",
            json_integer((json_int_t)capacity->max_output_tokens)) < 0) {
        json_decref(request);
        request = NULL;
    }
    json_t *cache_key = json_object_get(compact_request, "prompt_cache_key");
    if (request && cache_key && json_object_set(request, "prompt_cache_key", cache_key) < 0) {
        json_decref(request);
        request = NULL;
    }
out:
    json_decref(copy);
    return request;
}

static int
run_responses_compaction(struct app_state *app, const json_t *create_request,
    const struct snag_credential *credential, struct snag_json_document *output,
    struct snag_secret_set *protection, char *error, size_t error_size)
{
    snag_json_document_free(output);
#ifdef SNAJPAGENT_TEST_FIXTURE
    (void)app;
    (void)create_request;
    (void)credential;
    (void)protection;
    return snag_context_compact_output_set(output,
        json_pack("[{s:s,s:s,s:s}]", "content", "fixture responses compact summary", "role", "user",
            "type", "message"),
        error, error_size);
#else
    struct snag_graph_decision decision;
    struct snag_provider_failure failure = {0};
    int rc;

    struct snag_response_graph graph = {0};
    rc = snag_provider_responses_create(
        &(struct snag_provider_connection){app->config, app->turn_provider, credential, &app->ui,
            snag_app_provider_input_pump, app, app->session.id,
            app->turn_provider->request_timeout_ms, snag_app_provider_retry_allowed, NULL, NULL,
            &app->provider_transport},
        create_request, NULL, NULL, NULL, NULL, NULL, NULL, &graph, &failure, protection, error,
        error_size, NULL);
    const struct snag_provider_failure_classification classification =
        snag_provider_failure_classify(&failure);
    if (rc != 0 && classification.capacity) rc = SNAG_PROVIDER_CONTEXT_OVERFLOW;
    /* A provider that answered with an error status rejected this request; only
     * a lost body (no provider facts) is worth retrying with a smaller source. */
    if (rc != 0 && !classification.capacity && !classification.usage_limit &&
        snag_app_provider_failure_has_facts(&failure))
        rc = SNAG_PROVIDER_REJECTED;
    if (rc < 0 && classification.usage_limit) rc = SNAG_PROVIDER_USAGE_LIMIT;
    if (rc != 0 && !failure.new_input && classification.policy)
        app->turn_policy_stopped = SNAG_POLICY_STOP_PROVIDER;
    if (rc != 0) goto out;
    rc = -1;
    if (snag_response_graph_classify(&graph, &decision, error, error_size) < 0) {
        /* The provider answered: a summary we cannot use is a rejection for this
         * command, not a lost body worth retrying with a smaller source. */
        rc = SNAG_PROVIDER_REJECTED;
        goto out;
    }
    if (decision.outcome == SNAG_GRAPH_REFUSAL) app->turn_policy_stopped = SNAG_POLICY_STOP_REFUSAL;
    struct snag_response_item final = snag_response_graph_item(&graph, decision.final_index);
    if (decision.outcome != SNAG_GRAPH_FINAL || decision.final_index >= graph.count ||
        !final.text) {
        (void)snag_fail(
            error, error_size, EPROTO, "Responses compaction did not return a final summary");
        rc = SNAG_PROVIDER_REJECTED;
        goto out;
    }
    rc = snag_context_compact_output_set(output,
        json_pack("[{s:s,s:s,s:s}]", "type", "message", "role", "user", "content", final.text),
        error, error_size);
out:
    snag_response_graph_free(&graph);
    return rc;
#endif
}

static int
prepare_native_compaction(struct app_state *app, struct snag_json_document *request,
    const struct snag_credential *credential, const char *effort, char *error, size_t error_size)
{
    bool codex = snag_auth_uses_codex(app->turn_provider->auth);
    bool responses_v2 = codex;
#ifndef SNAJPAGENT_TEST_FIXTURE
    if (!codex) {
        int discovery = snag_provider_native_compaction_protocol(
            &(struct snag_provider_connection){app->config, app->turn_provider, credential,
                &app->ui, snag_app_provider_input_pump, app, app->session.id, 0,
                snag_app_provider_retry_allowed, NULL, NULL, &app->provider_transport},
            snag_json_string(request->value, "model"), &responses_v2, error, error_size);
        if (discovery != 0) return discovery;
    }
#else
    (void)credential;
    (void)error;
    (void)error_size;
#endif
    static const char *const response_fields[] = {
        "include", "store", "stream", "tool_choice", "truncation", "tools",
        "reasoning", "parallel_tool_calls"};
    for (size_t i = 0u; i < sizeof(response_fields) / sizeof(response_fields[0]); ++i)
        (void)json_object_del(request->value, response_fields[i]);
    if (!json_object_get(request->value, "instructions") &&
        snag_json_set_new(request->value, "instructions", json_string("")) < 0)
        return -1;
    if (!responses_v2)
        return snag_json_document_measure(request, SNAG_CONTEXT_MAX_COMPACT);
    if (snag_context_native_compact_parameters(request->value, app->config, &app->session,
            app->turn_provider, effort, snag_mcp_tools(app->mcp), app->irc_supervised,
            snag_app_irc_compaction_disabled(app)) < 0 ||
        (codex && snag_context_codex_compact_request(request->value) < 0))
        return -1;
    return snag_json_document_measure(request, SNAG_CONTEXT_MAX_COMPACT);
}

static int
run_compaction_attempt(struct app_state *app, const char *reason, bool active_prefix,
    const struct snag_credential *provided_credential, bool *compacted,
    char *error, size_t error_size)
{
    struct snag_credential owned_credential;
    const struct snag_credential *credential = provided_credential;
    struct snag_context_projection projection = {0};
    struct snag_json_document output_count = {0};
    struct snag_json_document output = {0};
    char compact_id[SNAG_ID_HEX_LEN + 1u];
    const char *count_method = "unknown";
    const char *output_count_method = "unknown";
    const char *model;
    const char *effort;
    const char *program = NULL;
    uint64_t input_tokens_bound = 0u;
    uint64_t output_tokens_bound = 0u;
    uint64_t source_budget;
    uint64_t threshold;
    bool use_exact;
    bool reduced = false;
    bool timed_out = false;
    char prior_request[SNAG_SHA256_HEX_LEN + 1u] = {0};
    bool started = false;
    bool native;
    int build_rc;
    int stage_rc;
    int rc = -1;

    snag_credential_clear(&owned_credential);
    if (compacted) *compacted = false;
    if (compaction_state_valid(app, reason, active_prefix, error, error_size) < 0) return -1;
    model = active_prefix && app->turn_model ? app->turn_model : app->session.default_model;
    effort = snag_app_resolve_effort(
        active_prefix && app->turn_effort ? app->turn_effort : app->session.default_effort);
    if (!effort)
        return snag_fail(error, error_size, ENOTSUP, "invalid compaction reasoning effort");
    if (!active_prefix) {
        app->turn_model = model;
        app->turn_effort = effort;
        app->turn_provider = snag_config_provider(
            app->config, app->session.default_provider[0] ? app->session.default_provider : NULL);
    }
    if (!app->turn_provider) {
        (void)snag_fail(error, error_size, ENOENT,
            "selected provider is not present in the current configuration");
        goto out;
    }
    native = app->turn_provider->native_compaction;
    if (!active_prefix && snag_app_capacity_resolve(app, app->turn_provider, model,
                              &app->turn_capacity, error, error_size) < 0)
        goto out;
    threshold = snag_model_compact_threshold(app->turn_provider, &app->turn_capacity);
    if (strcmp(reason, "proactive") == 0 && !threshold) {
        rc = 0;
        goto out;
    }
#ifndef SNAJPAGENT_TEST_FIXTURE
#if SNAJPAGENT_VM
    if (app->managed_direct) {
        rc = snag_app_managed_direct_qualify(app, app->turn_provider, model, effort,
            &owned_credential, app->managed_direct_dispatch_revision, &program,
            snag_app_active_input_pump, error, error_size);
        if (rc != 0) goto out;
        rc = -1;
        credential = &owned_credential;
        /* Access programs are carried by Responses summary requests. */
        if (program) native = false;
    }
#endif
    if (!credential) {
        if (snag_auth_read(app->store.root_fd, app->turn_provider, false, NULL, &owned_credential,
                snag_app_active_input_pump, app, error, error_size) < 0)
            goto out;
        credential = &owned_credential;
    }
#endif
    use_exact = snag_app_exact_count_enabled(
        app->turn_provider->exact_token_count, app->turn_capacity.count_capability);
    char continuation_scope[SNAG_SHA256_HEX_LEN + 1u];
    if (snag_context_continuation_scope(app->turn_provider, model,
            credential ? credential : &owned_credential, continuation_scope) < 0)
        goto out;
    source_budget = SNAG_CONTEXT_MAX_COMPACT - 4096u;
    if (active_prefix && !use_exact && app->turn_capacity.hard_input_known) {
        struct snag_execution_config execution = snag_app_execution_config(app);
        struct snag_token_calibration sample = execution.token_calibration;
        long double bytes = (long double)app->turn_capacity.hard_input_tokens *
                            (sample.bytes && sample.tokens ? sample.bytes : 4u) /
                            (sample.bytes && sample.tokens ? sample.tokens : 1u);
        if (bytes < source_budget) source_budget = bytes >= 1u ? (uint64_t)bytes : 1u;
    }
    if (error_size) error[0] = '\0';
    struct snag_context_control control = {
        .cancelled = snag_app_context_cancelled, .opaque = app};
#if defined(__linux__) && SNAJPAGENT_VM
    if (app->managed_irc_v2) snag_host_tool_context(app->host_tool, &control);
#endif
    for (;;) {
        if (snag_app_provider_activity(app, true) < 0) goto out;
        /* The oversized-first exception belongs to the first attempt only: once
         * a rejection has forced a smaller budget, an oversized group must be
         * cut (the builder marks the omission) instead of being re-sent
         * unchanged, which the shrink loop reported as irreducible. */
        build_rc = snag_context_compact_request_build(&app->session, model, effort, active_prefix,
            source_budget, !reduced, continuation_scope, &projection, error, error_size, &control);
        bool cancelled = build_rc < 0 && errno == ECANCELED;
        if (snag_app_provider_activity(app, false) < 0) goto out;
        if (cancelled) {
            rc = snag_app_active_input_pump(app, 0u);
            if (rc == 0) rc = -1;
            goto out;
        }
        if (build_rc == 1) {
            if (reduced) {
                (void)snag_fail(error, error_size, EOVERFLOW, "%s",
                    timed_out ? "no smaller complete history prefix remains after "
                                "compaction timeout"
                              : "no complete history prefix fits the hard context budget");
                app->compaction_bounded = true;
                goto out;
            }
            /* Capacity rejection now uses the owning turn's minimal-history
             * recovery; an already covered prefix has no new compact source. */
            if (strcmp(reason, "manual") == 0 &&
                snag_ui_text(&app->ui, SNAG_UI_HOST,
                    active_prefix
                        ? "compaction waiting for a complete context boundary"
                        : "compaction skipped; no new context since the previous compact output") <
                    0)
                goto out;
            rc = 0;
            goto out;
        }
        if (build_rc < 0) {
            if (errno == EOVERFLOW) goto reduce_source;
            goto out;
        }
        if (projection.model_input.bytes == 0u ||
            projection.model_input.bytes > (size_t)INT64_MAX) {
            (void)snag_fail(error, error_size, EINVAL, "compact source has invalid bounds");
            goto out;
        }
        if (!native) {
            json_t *wire = snag_app_summary_request(
                projection.create_request.value, model, effort, &app->turn_capacity);
            json_decref(projection.create_request.value);
            projection.create_request.value = wire;
            json_decref(projection.count_request.value);
            projection.count_request.value =
                snag_context_count_request(projection.create_request.value);
        }
        /* Codex-style compact endpoints require the field even when the caller
         * supplies no summary instruction; omission is rejected as invalid. */
        if (projection.create_request.value && native &&
            snag_json_set_new(projection.create_request.value, "instructions", json_string("")) < 0)
            goto out;
        if (projection.create_request.value && !native &&
            snag_auth_uses_codex(app->turn_provider->auth) &&
            snag_context_codex_request(projection.create_request.value) < 0)
            goto out;
        if (program && snag_json_set_new(projection.create_request.value, "access_programs",
                json_pack("{s:s}", "cyber", program)) < 0)
            goto out;
        /* Summary generation shares the ordinary turn's session cache space.
         * Input-token counting accepts no cache-routing fields. */
        char compact_cache_key[SNAG_CACHE_KEY_LEN + 1u];
        snag_context_cache_key(&app->session, app->turn_provider ? app->turn_provider->name : NULL,
            snag_config_model_upstream(app->turn_provider, model), compact_cache_key);
        if (compact_cache_key[0] && projection.create_request.value &&
            snag_json_set_new(projection.create_request.value, "prompt_cache_key",
                json_string(compact_cache_key)) < 0)
            goto out;
        if (!projection.create_request.value || !projection.count_request.value ||
            (app->session.service_tier &&
                snag_json_set_new(projection.create_request.value, "service_tier",
                    json_string(app->session.service_tier)) < 0) ||
            snag_context_provider_model(
                app->turn_provider, model, projection.create_request.value) < 0 ||
            snag_context_provider_model(app->turn_provider, model, projection.count_request.value) <
                0) {
            (void)snag_fail(
                error, error_size, ENOMEM, "cannot build bounded compaction provider request");
            goto out;
        }
        if (native) {
            rc = prepare_native_compaction(app, &projection.create_request, credential,
                effort, error, error_size);
            if (rc != 0) {
                if (rc < 0 && errno == EOVERFLOW) {
                    rc = -1;
                    goto reduce_source;
                }
                goto out;
            }
            rc = -1;
            json_decref(projection.count_request.value);
            projection.count_request.value =
                snag_context_count_request(projection.create_request.value);
            if (!projection.count_request.value) goto out;
        }
        if (snag_json_document_measure(&projection.create_request, SNAG_CONTEXT_MAX_COMPACT) < 0 ||
            projection.create_request.bytes == 0u ||
            snag_json_document_measure(&projection.count_request, SNAG_CONTEXT_MAX_COMPACT) < 0 ||
            projection.count_request.bytes == 0u) {
            snprintf(error, error_size, "compaction provider request exceeds 12 MiB");
            if (errno == EOVERFLOW) goto reduce_source;
            goto out;
        }
        /* Never resend a timed-out request. Capacity fitting may retry an
         * unchanged request only once the cut source fits its reduced budget. */
        if (reduced && !strcmp(prior_request, projection.create_request.sha256) &&
            (timed_out || projection.model_input.bytes > source_budget)) {
            snprintf(error, error_size, "%s",
                timed_out ? "compaction source cannot shrink after timeout; "
                            "previous context retained"
                          : "irreducible complete history group exceeds provider context");
            app->compaction_bounded = true;
            goto out;
        }
        input_tokens_bound = 0u;
        count_method = "unknown";
        stage_rc = SNAG_APP_COUNT_SKIPPED;
        if (snag_app_hold_lost_goal_lease(app)) {
            rc = 2;
            goto out;
        }
        if (use_exact || snag_media_request_has_images(projection.count_request.value)) {
            if (snag_app_provider_activity(app, true) < 0) goto out;
            stage_rc = snag_app_provider_count(app, projection.count_request.value, credential,
                &input_tokens_bound, &count_method, error, error_size);
            if (snag_app_provider_activity(app, false) < 0) goto out;
            if (stage_rc != 0 && stage_rc != SNAG_APP_COUNT_SKIPPED &&
                stage_rc != SNAG_PROVIDER_CONTEXT_OVERFLOW) {
                rc = stage_rc;
                goto out;
            }
            if (stage_rc == SNAG_APP_COUNT_SKIPPED) use_exact = false;
        }
        /* Only an exact count or the provider's rejection proves overflow.
         * An exceeding upper bound does not prove the actual input is too big;
         * transport/source byte bounds remain separate constraints. */
        if (stage_rc != SNAG_PROVIDER_CONTEXT_OVERFLOW &&
            !(strcmp(count_method, "exact") == 0 && app->turn_capacity.hard_input_known &&
                input_tokens_bound > app->turn_capacity.hard_input_tokens)) {
            if (snag_app_hold_lost_goal_lease(app)) {
                rc = 2;
                goto out;
            }
            if (snag_random_id(compact_id) < 0) {
                snprintf(error, error_size, "cryptographic compact id generation failed");
                goto out;
            }
            bool observe_protection = false;
#if SNAJPAGENT_VM
            observe_protection = snag_app_protected_compact_prepare(app, &projection, use_exact);
#endif
            if (commit_rendered(app, "compaction_started",
                    json_pack("{s:s,s:s,s:s,s:s,s:I,s:s,s:s,s:s?,s:s,s:s,s:s,s:I,s:s,s:s}",
                        "capability_version", SNAJPAGENT_CAPABILITY_VERSION, "compact_id",
                        compact_id, "count_method", count_method, "count_request_sha256",
                        projection.count_request.sha256, "input_tokens_bound",
                        (json_int_t)input_tokens_bound,
                        /* The bound model keeps the durable replay contract; the
                         * compaction model names the target binding that actually
                         * produced this summary. */
                        "model",
                        app->session.active_turn_model[0] ? app->session.active_turn_model : model,
                        "compaction_model", model, "predecessor_compact_id",
                        app->session.compact_id[0] ? app->session.compact_id : NULL, "profile_id",
                        SNAJPAGENT_PROFILE_ID, "reason", reason, "request_sha256",
                        projection.create_request.sha256, "source_seq",
                        (json_int_t)projection.source_seq, "source_sha256",
                        projection.model_input.sha256, "continuation_scope", continuation_scope),
                    error, error_size) < 0)
                goto out;
            started = true;
#if SNAJPAGENT_VM && defined(SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS)
            if (app->managed_subscription_primary && !snag_app_typed_subscription(app)) {
                const struct snag_secret_set *retained = &app->managed_subscription_secrets;

                if (!app->direct_history.ineligible ||
                    !app->managed_subscription_protection_failed ||
                    app->managed_subscription_local_ms || retained->values || retained->capacity ||
                    retained->retained_bytes || retained->retained_limit || retained->wire.values ||
                    retained->wire.count || retained->checked_config ||
                    retained->unresolved_sources) {
                    (void)snag_errorf(error, error_size,
                        "fixture: mixed protection remained before compaction transport");
                    goto out;
                }
            }
#endif
            if (snag_app_provider_activity(app, true) < 0) goto out;
#if SNAJPAGENT_VM
            if (observe_protection)
                observe_protection = snag_app_protected_compact_dispatch(app, &projection);
#endif
            struct snag_secret_set protection = {0};
            struct snag_secret_set *observe = observe_protection ? &protection : NULL;
            stage_rc = native ? snag_app_provider_compact(app, projection.create_request.value,
                                    credential, &output, observe, error, error_size)
                              : run_responses_compaction(app, projection.create_request.value,
                                    credential, &output, observe, error, error_size);
#if SNAJPAGENT_VM
            if (observe)
                snag_app_protected_compact_capture(app, &projection, observe);
#endif
            snag_secret_set_free(&protection);
            if (snag_app_provider_activity(app, false) < 0) goto out;
            if (stage_rc == 0) break;
            if (stage_rc == SNAG_PROVIDER_COMPACT_TIMEOUT) {
                timed_out = true;
                if (snag_ui_text(&app->ui, SNAG_UI_WARNING, error) < 0 ||
                    snag_ui_text(&app->ui, SNAG_UI_WARNING,
                        "native compaction timed out; retrying with a smaller source; "
                        "previous context retained") < 0)
                    goto out;
            }
            if (stage_rc == SNAG_PROVIDER_UNSUPPORTED ||
                stage_rc == SNAG_PROVIDER_CONTEXT_OVERFLOW || stage_rc == SNAG_PROVIDER_REJECTED ||
                stage_rc == SNAG_PROVIDER_COMPACT_TIMEOUT) {
                if (commit_rendered(app, "compaction_interrupted",
                        compaction_interrupted_data(compact_id,
                            stage_rc == SNAG_PROVIDER_UNSUPPORTED        ? "endpoint_unavailable"
                            : stage_rc == SNAG_PROVIDER_CONTEXT_OVERFLOW ? "context_rejected"
                                                                         : "error"),
                        error, error_size) < 0)
                    goto out;
                started = false;
            }
            if (stage_rc != SNAG_PROVIDER_CONTEXT_OVERFLOW &&
                stage_rc != SNAG_PROVIDER_COMPACT_TIMEOUT) {
                rc = stage_rc;
                if (stage_rc == SNAG_PROVIDER_REJECTED &&
                    (!native || !active_prefix || strcmp(reason, "proactive") ||
                        snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE)) {
                    rc = -1;
                }
                goto out;
            }
        }
        /* Fit local limits, measured overflow or a timed-out native summary.
         * A timeout does not change the model's token capacity. */
        memcpy(prior_request, projection.create_request.sha256, sizeof(prior_request));
reduce_source:
        reduced = true;
        uint64_t source_bytes = projection.model_input.bytes;
        if (!source_bytes || source_bytes > source_budget) source_bytes = source_budget;
        uint64_t next_budget = source_bytes / 2u;
        /* Floor the halving: below this the builder cannot fit any group and
         * reports the source as irreducible instead of cutting it. The floor
         * must never raise the budget above the source that was just rejected:
         * a source already below the floor still has to shrink. */
        if (next_budget < SNAG_CONTEXT_COMPACT_FLOOR &&
            source_bytes > SNAG_CONTEXT_COMPACT_FLOOR)
            next_budget = SNAG_CONTEXT_COMPACT_FLOOR;
        /* A strictly smaller positive source budget bounds retries without
         * abandoning a fitting prefix just beyond an arbitrary attempt count. */
        if (!next_budget || next_budget >= source_budget) {
            (void)snag_fail(error, error_size, EOVERFLOW, "%s",
                timed_out ? "compaction source cannot shrink further after timeout; "
                            "previous context retained"
                          : "compaction source cannot shrink further within the provider context");
            app->compaction_bounded = true;
            goto out;
        }
        source_budget = next_budget;
        snag_context_projection_free(&projection);
        if (error_size) error[0] = '\0';
    }
    output_tokens_bound = 0u;
    if (snag_context_compact_output_count_request_build(output.value,
            snag_config_model_upstream(app->turn_provider, model), &output_count, error,
            error_size) < 0 ||
        output_count.bytes == 0u)
        goto out;
    if (use_exact) {
        if (snag_app_provider_activity(app, true) < 0) goto out;
        stage_rc = snag_app_provider_count(app, output_count.value, credential,
            &output_tokens_bound, &output_count_method, error, error_size);
        if (snag_app_provider_activity(app, false) < 0) goto out;
        if (stage_rc != 0 && stage_rc != SNAG_APP_COUNT_SKIPPED &&
            stage_rc != SNAG_PROVIDER_CONTEXT_OVERFLOW) {
            rc = stage_rc;
            goto out;
        }
        if (stage_rc != 0) {
            output_tokens_bound = 0u;
            output_count_method = "unknown";
        }
    }
    if (output_tokens_bound > (uint64_t)INT64_MAX) {
        (void)snag_fail(error, error_size, EOVERFLOW, "compact output bound is too large");
        goto out;
    }
    if (commit_rendered(app, "compaction_completed",
            json_pack("{s:s,s:s,s:I,s:O,s:s,s:s,s:s,s:I,s:s,s:s}", "compact_id", compact_id,
                "count_method", count_method, "input_tokens_bound", (json_int_t)input_tokens_bound,
                "output", output.value, "output_count_method", output_count_method,
                "output_count_request_sha256", output_count.sha256, "output_sha256", output.sha256,
                "output_tokens_bound", (json_int_t)output_tokens_bound, "source_sha256",
                projection.model_input.sha256, "continuation_scope", continuation_scope),
            error, error_size) < 0)
        goto out;
    if (app->networked && snag_app_irc_snapshot(app, "compaction", error, error_size) < 0) goto out;
    started = false;
    if (compacted) *compacted = true;
    rc = 0;
out:
    if ((rc == 1 || rc == 2 || rc == SNAG_PROVIDER_NEW_INPUT) && started) {
        if (commit_rendered(app, "compaction_interrupted",
                compaction_interrupted_data(compact_id, rc == 1   ? "steering"
                                                        : rc == 2 ? "user"
                                                                  : "error"),
                error, error_size) < 0)
            rc = -1;
        else
            started = false;
    }
    if (rc < 0 && started && app->session.active_compact_id[0]) {
        char cleanup_error[256] = {0};
        if (commit_rendered(app, "compaction_interrupted",
                compaction_interrupted_data(compact_id, "error"), cleanup_error,
                sizeof(cleanup_error)) < 0)
            snprintf(error, error_size, "%s", cleanup_error);
    }
    snag_json_document_free(&output);
    snag_json_document_free(&output_count);
    snag_context_projection_free(&projection);
    snag_credential_clear(&owned_credential);
    return rc;
}

static int
run_compaction(struct app_state *app, const char *reason, bool active_prefix,
    const struct snag_credential *credential, bool *compacted, char *error, size_t error_size)
{
    bool did_compact = false;
    if (compacted) *compacted = false;
    if (snag_app_hold_lost_goal_lease(app)) return 2;
    app->compaction_bounded = false;
    /* Ordinary turns retain their failure bound. Active goals keep making
     * real paced attempts; a permanent latch would make them report errors
     * forever without allowing a recovered provider to compact again. */
    if (app->history_orientation < SNAG_HISTORY_ORIENTATION_COMPACT)
        app->history_orientation = SNAG_HISTORY_ORIENTATION_COMPACT;
    if (app->compaction_failures >= 8u && snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE) {
        app->compaction_bounded = true;
        return snag_fail(error, error_size, EPROTO,
            "compaction failed %u times in a row; previous context retained; "
            "new input or /compact can retry",
            app->compaction_failures);
    }
    int rc = run_compaction_attempt(
        app, reason, active_prefix, credential, &did_compact, error, error_size);
    if (rc != 0 && snag_app_hold_lost_goal_lease(app)) return 2;
    if (rc == SNAG_PROVIDER_USAGE_LIMIT && strcmp(reason, "manual") &&
        !snag_app_wait_for_usage_limit(app)) {
        app->compaction_bounded = true;
        char pause_error[256] = {0};
        if (snag_app_goal_pause(app, "turn_stopped", pause_error, sizeof(pause_error)) < 0)
            return snag_errorf(error, error_size, "%s", pause_error);
    }
    /* Request fitting can recover without a new checkpoint. Manual and idle
     * callers retain their ordinary error contract. */
    if (rc == SNAG_PROVIDER_UNSUPPORTED && (!active_prefix || !strcmp(reason, "manual")))
        rc = -1;
    if (compacted) *compacted = did_compact;
    if (rc == 0 && did_compact) {
        app->compaction_failures = 0u;
        app->compaction_bounded = false;
    } else if (rc < 0 && app->compaction_failures < 8u) {
        ++app->compaction_failures;
    }
    return rc;
}

int
snag_app_compact_requested(struct app_state *app, char *error, size_t error_size)
{
    bool active = app->session.active_turn, compacted = false;
    enum snag_policy_stop policy = app->turn_policy_stopped;
    int rc;

    /* A new idle operation must not inherit cancellation of the previous turn. */
    if (!active && !app->input_closed) {
        app->interrupt_requested = false;
        app->steering_requested = false;
    }
    /* An explicit /compact is a fresh operator decision: clear the consecutive
     * failure bound so the attempt runs. */
    app->compaction_failures = 0u;
    app->compaction_bounded = false;
    rc = run_compaction(app, "manual", active, NULL, &compacted, error, error_size);
    app->turn_policy_stopped = policy;
    if (rc < 0 && snag_ui_text(&app->ui, SNAG_UI_WARNING,
                      "compaction failed; previous context retained; /compact retries") < 0)
        return -1;
    if (rc > 0 && snag_ui_text(&app->ui, SNAG_UI_WARNING,
                      "compaction interrupted; previous context retained") < 0)
        return -1;
    if (rc == 0 && active && !compacted) return SNAG_APP_COMPACT_DEFERRED;
    return rc;
}

int
snag_app_compact_image_boundary(struct app_state *app, char *error, size_t error_size)
{
    uint64_t target = app->session.compact_control_source_seq;
    enum snag_policy_stop policy = app->turn_policy_stopped;
    int rc = 0;

    if (app->session.active_turn || !target)
        return snag_fail(error, error_size, EINVAL,
            "image-boundary compaction requires a completed turn and durable boundary");
    app->interrupt_requested = false;
    app->steering_requested = false;
    for (unsigned int chunk = 0u; app->session.compact_seq < target && chunk < 64u; ++chunk) {
        uint64_t prior = app->session.compact_seq;
        bool compacted = false;

        rc = run_compaction(app, "image_boundary", false, NULL, &compacted, error, error_size);
        if (rc != 0) break;
        if (!compacted || app->session.compact_seq <= prior) {
            rc = snag_fail(error, error_size, EPROTO,
                "image-boundary compaction did not advance toward event %llu",
                (unsigned long long)target);
            break;
        }
    }
    if (rc == 0 && app->session.compact_seq < target)
        rc = snag_fail(error, error_size, ELOOP,
            "image-boundary compaction did not reach event %llu after 64 chunks",
            (unsigned long long)target);
    app->turn_policy_stopped = policy;
    return rc;
}

int
snag_app_compact_after_turn(struct app_state *app, char *error, size_t error_size)
{
    uint64_t input_tokens;
    uint64_t threshold;

    if (!app || !app->config || !app->turn_provider)
        return snag_fail(error, error_size, EINVAL, "invalid proactive compaction state");
    if (app->goal_budget_wrapup) return 0;
    threshold = snag_model_compact_threshold(app->turn_provider, &app->turn_capacity);
    if (!snag_app_measured_input(app, &input_tokens) || !threshold || input_tokens < threshold)
        return 0;
    return run_compaction(app, "proactive", false, NULL, NULL, error, error_size);
}

int
snag_app_compact_before_response(struct app_state *app, const struct snag_credential *credential,
    uint64_t input_tokens_bound, const char *count_method, bool *compacted, char *error,
    size_t error_size)
{
    if (compacted) *compacted = false;
    if (!app || !app->config || !app->turn_provider || !compacted ||
        !count_method_valid(count_method))
        return snag_fail(error, error_size, EINVAL, "invalid pre-response compaction state");
    if (app->goal_budget_wrapup) return SNAG_PROVIDER_UNSUPPORTED;
    {
        uint64_t threshold = snag_model_compact_threshold(app->turn_provider, &app->turn_capacity);
        uint64_t measured = input_tokens_bound;
        /* A conservative upper bound is not a measurement. In particular,
         * media fallback includes one token per text byte; exceeding a token
         * limit with that bound does not establish actual overflow. */
        bool measured_known =
            strcmp(count_method, "exact") == 0 || snag_app_measured_input(app, &measured);
        /* The window can shrink when the model or provider changes, and a route
         * without exact counting reports no bound at all: an input the session
         * already measured above the hard window must compact in stages rather
         * than be sent whole (the resume failure fed 8.3 MB to a 258k window). */
        bool over_hard = app->turn_capacity.hard_input_known && measured_known &&
                         measured > app->turn_capacity.hard_input_tokens;
        /* Fit the current projection, including newly collected tool output
         * and archive text restored after a binding change. Estimates trigger
         * proactive summarization; only measurements prove hard overflow. */
        uint64_t current = !strcmp(count_method, "exact")
                               ? input_tokens_bound : app->request_context_estimate;
        bool over_proactive = threshold &&
                              (current >= threshold || (measured_known && measured >= threshold));
        int rc;

        if (!over_hard && !over_proactive) return 0;
        rc = run_compaction(app, over_hard ? "hard_budget" : "proactive", true, credential,
            compacted, error, error_size);
        if (rc != 0) return rc;
        if (over_hard && !*compacted)
            return snag_fail(error, error_size, EOVERFLOW,
                "context input count %llu (%s) exceeds hard budget %llu; no complete older turn "
                "can be compacted",
                (unsigned long long)input_tokens_bound, count_method,
                (unsigned long long)app->turn_capacity.hard_input_tokens);
        return 0;
    }
}

int
snag_app_compact_for_capacity(struct app_state *app, const char *reason,
    const struct snag_credential *credential, bool *compacted, char *error, size_t error_size)
{
    if (compacted) *compacted = false;
    if (!app || !credential || !compacted)
        return snag_fail(error, error_size, EINVAL, "invalid oversized-request compaction state");
    if (app->goal_budget_wrapup) return SNAG_PROVIDER_UNSUPPORTED;
    return run_compaction(
        app, reason, true, credential, compacted, error, error_size);
}
