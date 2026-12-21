/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"
#include "context.h"
#include "history_view.h"
#include "host_tool.h"
#include "json.h"
#include "media.h"
#include "secret.h"
#include "session_view.h"
#include "snajpagent.h"
#include "tools.h"
#include "wire.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int
append_pending(struct snag_buf *pending, const char *text, size_t len)
{
    /* NUL separates complete projections, including multiline messages. */
    if (snag_buf_reserve(pending, len + 1u) < 0 || snag_buf_append(pending, text, len) < 0)
        return -1;
    return snag_buf_putc(pending, 0u);
}

static char *
pending_batch(const struct snag_buf *pending, size_t *used)
{
    *used = 0u;
    struct snag_buf batch = {.max = SNAG_MAX_STEERING_TEXT + 1u};
    while (*used < pending->len) {
        const char *text = (const char *)pending->data + *used;
        size_t len = strlen(text);

        if (len > SNAG_MAX_STEERING_TEXT - batch.len) break;
        if (snag_buf_append(&batch, text, len) < 0) goto fail;
        *used += len + 1u;
    }
    if (*used && snag_buf_terminate(&batch) == 0) return (char *)batch.data;
fail:
    snag_buf_free(&batch);
    return NULL;
}

static void
consume_pending(struct snag_buf *pending, size_t used)
{
    pending->len -= used;
    memmove(pending->data, pending->data + used, pending->len);
}

struct irc_input_ref {
    uint64_t seq;
    size_t end;
    uint32_t contact;
};

static int
admit_irc_input(struct app_state *app, struct snag_buf *refs, size_t used, const char *kind,
    json_t *intent, char *error, size_t error_size)
{
    if (!intent) {
        snag_errorf(error, error_size, "cannot construct network input intent");
        snag_app_hold_work(app);
        return -1;
    }
    struct irc_input_ref *items = (struct irc_input_ref *)refs->data;
    size_t count = 0u, total = refs->len / sizeof(*items);
    json_t *sequences = json_array();
    if (!sequences) {
        json_decref(intent);
        return -1;
    }
    while (count < total && items[count].end <= used) {
        if (json_array_append_new(sequences, json_integer((json_int_t)items[count].seq)) < 0) {
            json_decref(sequences);
            json_decref(intent);
            return -1;
        }
        ++count;
    }
    json_t *data = count ? json_pack("{s:O}", "sequences", sequences) : NULL;
    if (count && snag_json_set_new(data, !strcmp(kind, "input_received") ? "input" : "steering",
                     json_incref(intent)) < 0) {
        json_decref(data);
        data = NULL;
    }
    int rc = count ? snag_app_commit_event(app, "irc_admitted", data, error, error_size)
                   : snag_app_commit_event(app, kind, json_incref(intent), error, error_size);
    json_decref(sequences);
    json_decref(intent);
    if (rc < 0) {
        snag_app_hold_work(app);
        return -1;
    }
    if (refs->len) {
        memmove(items, items + count, refs->len - count * sizeof(*items));
        refs->len -= count * sizeof(*items);
        for (size_t i = 0u; i < refs->len / sizeof(*items); ++i) items[i].end -= used;
    }
    return 0;
}

static int
append_irc_projection(struct snag_buf *pending, const struct snag_irc_event *event)
{
    if (!snag_irc_event_model_visible(event)) return 0;
    struct snag_buf line;
    char when[32u];
    time_t seconds = (time_t)(event->timestamp_ms / 1000u);
    struct tm tm;
    int rc = -1;

    if (!snag_gmtime(&seconds, &tm) || strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0)
        memcpy(when, "1970-01-01T00:00:00Z", 21u);
    snag_buf_init(&line, sizeof(*event) + 1024u);
    if (event->stream[0] || event->historical) {
        /* The admission carries its payload once; durable source IDs still
         * validate provenance without a second header/body expansion. */
        rc = snag_irc_event_projection(&line, event);
        if (rc == 0) rc = append_pending(pending, (const char *)line.data, line.len);
        snag_buf_free(&line);
        return rc;
    }
    if (event->routed) {
        rc = snag_irc_event_projection(&line, event);
        if (!rc) rc = append_pending(pending, (const char *)line.data, line.len);
        goto out;
    }
    if (snag_buf_printf(&line,
            "[IRC endpoint=%s room=%s time=%s event=%s sender=%s operator=%s]\n%s\n",
            event->endpoint, event->room, when, snag_irc_kind_name(event->kind),
            event->nick[0] ? event->nick : "server", event->op ? "true" : "false",
            event->text) < 0 ||
        append_pending(pending, (const char *)line.data, line.len) < 0)
        goto out;
    rc = 0;
out:
    snag_buf_free(&line);
    return rc;
}

static int
conversation_pending(json_t **pending, const struct snag_irc_event *event, size_t offset)
{
    if (!*pending) *pending = json_array();
    json_t *entry = json_pack("{s:o,s:I,s:b}", "event", snag_irc_event_data(event), "offset",
        (json_int_t)offset, "replied", false);
    return entry ? json_array_append_new(*pending, entry) : -1;
}

static int
conversation_replied(json_t *conversations, const struct snag_irc_event *event,
    const json_t *directory, bool own_agent)
{
    bool notice = event->kind == SNAG_IRC_NOTICE;
    if (event->kind != SNAG_IRC_MESSAGE && !notice) return 0;
    bool outgoing = event->routed && event->route.direction == SNAG_IRC_OUTGOING;
    if (outgoing ? event->route.identity != SNAG_IRC_AGENT ||
                       (event->route.delivery != SNAG_IRC_WRITTEN &&
                           event->route.delivery != SNAG_IRC_ACKNOWLEDGED)
                 : !own_agent)
        return 0;
    const char *key;
    json_t *entry;
    json_object_foreach(conversations, key, entry)
    {
        (void)key;
        struct snag_irc_event original;
        if (snag_irc_event_payload_read(json_object_get(entry, "event"), &original) < 0) return -1;
        bool channel = original.route.kind == SNAG_IRC_CHANNEL;
        /* Private closure replies must not force another acknowledgement. */
        if (notice && channel) continue;
        const char *id = channel ? original.reply_conversation : original.route.conversation;
        if (!*id) continue;
        struct snag_irc_event echo;
        const struct snag_irc_event_route *route = &event->route;
        if (!outgoing) {
            /* Legacy default-room sends have a local or canonical room echo.
             * Prove its recorded agent membership; never resolve a new target. */
            if (!channel || strcmp(original.room, event->room) ||
                !snag_irc_endpoint_equal(original.endpoint, event->endpoint))
                continue;
            const json_t *connection = json_object_get(directory, original.route.connection);
            const json_t *item = json_object_get(json_object_get(connection, "conversations"), id);
            if (!item) continue;
            if (snag_irc_event_payload_read(json_object_get(item, "data"), &echo) < 0) return -1;
            if (!echo.route.joined) continue;
            route = &echo.route;
        }
        if (route->kind != original.route.kind || route->identity != SNAG_IRC_AGENT ||
            route->generation != original.route.generation ||
            strcmp(route->connection, original.route.connection) ||
            strcmp(route->conversation, id) ||
            (channel && strcmp(route->membership, original.reply_membership)))
            continue;
        if (json_object_set_new(entry, "replied", json_true()) < 0) return -1;
    }
    return 0;
}

/* The directory and admitted events have already passed the event decoder.
 * Borrow their routing fields; pending checks need no full event copies. */
static bool
conversation_reply_available(const json_t *entry, const json_t *directory,
    const struct snag_irc_destinations *destinations)
{
    const json_t *event = json_object_get(entry, "event");
    const json_t *route = json_object_get(event, "routing");
    const char *connection_id = snag_json_string(route, "connection_id");
    const char *kind = snag_json_string(route, "conversation_kind");
    if (!connection_id || !kind) return false;
    bool channel = !strcmp(kind, "channel");
    const char *id = snag_json_string(channel ? json_object_get(event, "reply_to") : route,
        "conversation_id");
    if (!id) return false;
    const json_t *connection = json_object_get(directory, connection_id);
    const json_t *item = json_object_get(json_object_get(connection, "conversations"), id);
    const json_t *data = json_object_get(item, "data");
    const json_t *current = json_object_get(data, "routing");
    json_int_t generation = json_integer_value(json_object_get(route, "generation"));
    if (!generation ||
        generation != json_integer_value(json_object_get(connection, "generation")) ||
        generation != json_integer_value(json_object_get(current, "generation")) ||
        strcmp(snag_json_string(current, "identity"), "agent")) {
        return false;
    }
    if (!json_is_true(json_object_get(json_object_get(connection, "connected"), "agent")) ||
        strcmp(snag_json_string(current, "conversation_kind"), kind) ||
        (channel ? !json_is_true(json_object_get(current, "joined")) ||
                       !json_equal(json_object_get(current, "membership"),
                           json_object_get(json_object_get(event, "reply_to"), "membership"))
                 : !strcmp(snag_json_string(data, "kind"), "quit"))) {
        return false;
    }
    for (size_t i = 0u; i < destinations->count; ++i) {
        if (destinations->items[i].generation == (uint64_t)generation &&
            !strcmp(destinations->items[i].connection, connection_id)) {
            return true;
        }
    }
    return false;
}

bool
snag_app_irc_replies_pending(const struct app_state *app)
{
    if (app->irc_turn_replies.count) return true;
    const char *key;
    json_t *entry;
    json_object_foreach(app->irc_turn_conversations, key, entry)
    {
        (void)key;
        if (!json_is_true(json_object_get(entry, "replied")) &&
            conversation_reply_available(entry, app->session.irc_conversations,
                &app->irc_destinations)) {
            return true;
        }
    }
    return false;
}

static void
reply_target(struct snag_irc_route *route, struct snag_irc_target target, bool add)
{
    for (size_t i = 0u; i < route->count; ++i)
        if (route->targets[i].id == target.id && route->targets[i].revision == target.revision) {
            if (!add) {
                memmove(route->targets + i, route->targets + i + 1u,
                    (--route->count - i) * sizeof(route->targets[0]));
            }
            return;
        }
    if (add && route->count < SNAG_IRC_DESTINATIONS_MAX) route->targets[route->count++] = target;
}

static void
prune_replies(
    struct snag_irc_route *route, const struct snag_irc_destinations *destinations, size_t *offsets)
{
    size_t kept = 0u;
    for (size_t i = 0u; i < route->count; ++i)
        for (size_t j = 0u; j < destinations->count; ++j)
            if (route->targets[i].id == destinations->items[j].target.id &&
                route->targets[i].revision == destinations->items[j].target.revision) {
                if (offsets) offsets[kept] = offsets[i];
                route->targets[kept++] = route->targets[i];
            }
    route->count = kept;
}

int
snag_app_sync_destinations(struct app_state *app)
{
    struct snag_irc_destinations current;
    uint64_t generation = snag_irc_destinations_generation(app->irc);

    /* Rebuilding and comparing the whole destination set only means something
     * after the runtime mutated one; the pump runs inside read-tool walk
     * checkpoints, where the rebuild costs more than the walk it serves. */
    if (app->irc_destinations_ready && generation == app->irc_destinations_generation) return 0;
    snag_irc_destinations(app->irc, &current);
    if (app->irc_destinations_ready &&
        memcmp(&current, &app->irc_destinations, sizeof(current)) == 0) {
        app->irc_destinations_generation = generation;
        return 0;
    }
    if (snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_DESTINATIONS,
                                   .data.destinations = &current}) < 0)
        return -1;
    json_t *names = snag_irc_names(app->irc);
    if (!names) return -1;
    int rc = snag_ui_send(
        &app->ui, (struct snag_ui_command){.kind = SNAG_UI_IRC_NAMES, .data.voice = names});
    json_decref(names);
    if (rc < 0) return -1;
    prune_replies(&app->irc_urgent_replies, &current, app->irc_urgent_reply_offsets);
    prune_replies(&app->irc_turn_replies, &current, NULL);
    app->irc_destinations = current;
    app->irc_destinations_generation = generation;
    app->irc_destinations_ready = true;
    return 0;
}

int
snag_app_irc_snapshot(struct app_state *app, const char *reason, char *error, size_t error_size)
{
    int rc = -1;

    if (!app || !app->irc || !reason) return snag_errno(EINVAL);
    if (snag_app_sync_destinations(app) < 0) return -1;
    if (snag_app_save_resume_options(app, error, error_size) < 0) return -1;
    struct snag_buf snapshot = {.max = SNAG_MAX_IRC_SNAPSHOT};
    rc = snag_irc_state(app->irc, &snapshot, error, error_size);
    if (rc < 0) goto out;
    rc = -1;
    if (snag_buf_terminate(&snapshot) < 0) goto out;
    rc = snag_app_commit_event(app, "irc_snapshot",
        json_pack("{s:s,s:s,s:I}", "reason", reason, "text", (const char *)snapshot.data,
            "timestamp_ms", (json_int_t)snag_time_ms()),
        error, error_size);
out:
    snag_buf_free(&snapshot);
    if (rc < 0 && error_size && !error[0])
        (void)snprintf(error, error_size, "cannot retain IRC room snapshot");
    return rc;
}

static bool
irc_background_steering(const struct app_state *app)
{
    const struct snag_model_limit_config *limit = snag_config_model_limit_exact(
        app->config, app->session.active_turn_provider, app->config->model);
    return app->irc_sleep_released ||
        ((app->session.steering_override && *app->session.steering_override) ?
            !strcmp(app->session.steering_override, "all") :
            (limit && !strcmp(limit->steering, "all")));
}

bool
snag_app_irc_admitting(const struct app_state *app)
{
#if defined(__linux__) && SNAJPAGENT_VM
    if (app->irc_supervised) {
        return !app->automatic_work_held && !app->managed_startup_held &&
            !app->shutdown_prepared &&
            !snag_app_goal_policy_pending(app) && snag_irc_custody_live(app->irc_custody, app->irc);
    }
#else
    (void)app;
#endif
    return true;
}

bool
snag_app_irc_key_only(const struct app_state *app)
{
#if SNAJPAGENT_VM
    if (app->managed_subscription_primary) return false;
#endif
    if (app->irc_history_sources_changed) return false;
    for (size_t i = 0u; i < app->config->provider_count; ++i) {
        const struct snag_provider_config *provider = &app->config->providers[i];
        if (provider->auth != SNAG_AUTH_API_KEY || !provider->api_key.retained ||
            !provider->api_key.snapshot || provider->fallback_daybreak)
            return false;
    }
    return true;
}

#if defined(__linux__) && SNAJPAGENT_VM
static bool
irc_history_route(const struct app_state *app, struct snag_irc_conversation_target *target)
{
    struct snag_irc_destinations routes;
    snag_irc_destinations(app->irc, &routes);
    for (size_t i = 0u; i < routes.count; ++i) {
        const struct snag_irc_destination *route = &routes.items[i];
        if (!route->joined || route->generation != target->generation ||
            strcmp(route->connection, target->connection) ||
            !snag_irc_stream_endpoint_valid(route->endpoint)) {
            continue;
        }
        if (target->kind == SNAG_IRC_QUERY) return true;
        if (target->kind == SNAG_IRC_CHANNEL && !strcmp(route->endpoint, target->endpoint) &&
            target->casemapping == route->casemapping[target->identity] &&
            snag_irc_name_equal(target->casemapping, route->room, target->room)) {
            return true;
        }
    }
    return false;
}

static bool
irc_history_cut(const struct app_state *app, const struct snag_irc_conversation_target *target,
    bool retained, uint64_t *exclusive)
{
    if (!app->protected_turn.enabled || !app->protected_turn.rich ||
        app->irc_history_sources_changed) {
        return false;
    }
    *exclusive = 0u;
    const struct snag_session *session = &app->session;
    if (!app->provider_active && !session->response_open) return true;

    /* A provider call can still add literals. Only earlier, already masked
     * shared room records can be read while that capture is in progress. */
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    if (!app->managed_irc_v2 || retained || target->kind != SNAG_IRC_CHANNEL ||
        target->identity != SNAG_IRC_OPERATOR || snag_irc_contact_endpoint(target->endpoint) ||
        !session->active_turn || !turn->turn_started || turn->turn_started >= session->next_seq ||
        strcmp(turn->turn, session->active_turn_id) ||
        turn->response_open != session->response_open ||
        (session->response_open && strcmp(turn->response, session->active_response_id))) {
        return false;
    }
    *exclusive = turn->turn_started;
    return true;
}

static bool
irc_history_masks(struct app_state *app, struct snag_secret_set *secrets, uint64_t deadline,
    char *revision, uint64_t exclusive)
{
    return exclusive ? snag_app_managed_chat_snapshot(app, secrets, deadline, revision)
        : snag_app_managed_chat_masks(app, secrets, deadline, revision);
}

static bool
irc_history_masks_current(struct app_state *app, const struct snag_secret_set *before,
    uint64_t deadline, const char *revision, uint64_t exclusive)
{
    struct snag_secret_set after = {0};
    char current[SNAG_AUTH_REVISION_MAX + 1u];
    bool same = irc_history_masks(app, &after, deadline, current, exclusive) &&
        !strcmp(revision, current) && before->wire.count == after.wire.count;
    for (size_t i = 0u; same && i < after.wire.count; ++i) {
        same = !strcmp(before->wire.values[i], after.wire.values[i]);
    }
    snag_secret_set_free(&after);
    return same;
}

json_t *
snag_app_irc_history_read(void *opaque, const json_t *request)
{
    struct app_state *app = opaque;
    struct snag_irc_conversation_target target;
    const char *session = snag_json_bounded_string(json_object_get(request, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(request, "instance"),
        SNAG_ID_HEX_LEN);
    bool retained = json_integer_value(json_object_get(request, "retained")) == 1;
    bool mixed = snag_app_typed_subscription(app);
    if (!app->irc_supervised || app->irc_history_sources_changed ||
        (!mixed && !snag_app_irc_key_only(app)) || !session ||
        strcmp(session, app->session.id) || !instance || strcmp(instance, app->ui.view_instance) ||
        snag_irc_conversation_read(json_object_get(request, "route"), &target) < 0 ||
        (target.kind == SNAG_IRC_QUERY &&
            !snag_irc_saved_query(app->session.irc_conversations, &target)) ||
        (retained ? target.kind != SNAG_IRC_QUERY :
            (!snag_app_irc_admitting(app) || !irc_history_route(app, &target)))) {
        return NULL;
    }
    if (app->session.context_recovery_seq) {
        const json_t *connection =
            json_object_get(app->session.irc_conversations, target.connection);
        const json_t *route =
            json_object_get(json_object_get(connection, "conversations"), target.conversation);
        uint64_t sequence;
        if (snag_app_owner_activation_held(app) ||
            snag_json_integer_u64(route, "seq", &sequence) < 0 ||
            sequence <= app->session.context_recovery_seq)
            return NULL;
    }
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    struct snag_secret_set secrets = {0};
    json_t *result = NULL;
    char revision[SNAG_AUTH_REVISION_MAX + 1u];
    uint64_t exclusive = 0u, current_exclusive;
    /* Remasking is authorized by the original writer's continuous set. */
    bool covered = mixed ? irc_history_cut(app, &target, retained, &exclusive) &&
            irc_history_masks(app, &secrets, deadline, revision, exclusive)
        : snag_secret_set_build_retained_until(&secrets, app->config, NULL, deadline, NULL, 0u) ==
            0 && secrets.checked_config && !secrets.unresolved_sources && secrets.wire.count;
    if (covered) {
        result = snag_ui_irc_history_read(
            &app->session, &target, request, &secrets.wire, exclusive, deadline);
    }
    if (result && ((mixed && (!irc_history_cut(app, &target, retained, &current_exclusive) ||
            current_exclusive != exclusive ||
            !irc_history_masks_current(app, &secrets, deadline, revision, exclusive))) ||
        (target.kind == SNAG_IRC_QUERY &&
            !snag_irc_saved_query(app->session.irc_conversations, &target)) ||
        (!retained && (!snag_app_irc_admitting(app) || !irc_history_route(app, &target))))) {
        json_decref(result);
        result = NULL;
    }
    snag_secret_set_free(&secrets);
    return result;
}

int
snag_app_irc_saved_history(struct app_state *app, const struct snag_irc_conversation_target *target,
    uint64_t limit)
{
    struct snag_buf text = {.max = 512u * 1024u};
    json_t *route = snag_irc_conversation_route(target);
    json_t *request = route ? json_pack("{s:s,s:s,s:O,s:i,s:I,s:{s:I,s:I,s:s}}",
        "session", app->session.id, "instance", app->ui.view_instance, "route", route,
        "retained", 1, "before", (json_int_t)0, "watermark",
        "seq", (json_int_t)(app->session.next_seq - 1u), "end", (json_int_t)app->session.log_end,
        "sha256", app->session.prev_sha256) : NULL;
    json_decref(route);
    if (!request) return -1;
    json_t *rows = json_array();
    int rc = rows ? 0 : -1;
    /* A sparse page may contain only coding events. Use the same exclusive
     * frontier as SV/1 to find a bounded window without connecting. */
    for (unsigned int i = 0u; !rc && i < 4u && json_array_size(rows) < limit; ++i) {
        json_t *reply = snag_app_irc_history_read(app, request);
        if (!reply) {
            rc = snag_ui_irc_private_text(&app->ui, SNAG_UI_ERROR,
                "Saved IRC history is unavailable", target);
            goto out;
        }
        const json_t *page = json_object_get(reply, "rows");
        for (size_t j = json_array_size(page); j && json_array_size(rows) < limit; --j) {
            json_t *row = json_array_get(page, j - 1u);
            if (!snag_string_in(snag_json_string(row, "kind"), "message notice")) continue;
            if (json_array_insert(rows, 0u, row) < 0) {
                rc = -1;
                break;
            }
        }
        json_t *before = json_object_get(reply, "next_before");
        bool more = json_integer_value(before) > 0;
        if (more && json_object_set(request, "before", before) < 0) rc = -1;
        json_decref(reply);
        if (!more) break;
    }
    size_t i;
    json_t *row;
    json_array_foreach(rows, i, row) {
        if (rc < 0) break;
        const char *body = snag_json_string(row, "text");
        const char *nick = snag_json_string(row, "nick");
        const char *state = snag_json_string(row, "state");
        if (state[0])
            rc = snag_buf_printf(&text, "[send %.8s %s] ", snag_json_string(row, "send_id"),
                state);
        if (!rc) rc = snag_buf_putc(&text, '<');
        if (!rc) rc = snag_term_append_safe(&text, nick, strlen(nick));
        if (!rc) rc = snag_buf_append(&text, "> ", 2u);
        if (!rc) rc = snag_term_append_safe(&text, body, strlen(body));
        if (!rc) rc = snag_buf_putc(&text, '\n');
    }
    if (!rc) rc = snag_buf_printf(&text, "IRC history: %zu selected conversation records.\n",
        json_array_size(rows));
    if (!rc) rc = snag_buf_terminate(&text);
    if (!rc) rc = snag_ui_irc_private_text(&app->ui, SNAG_UI_HELP, (const char *)text.data, target);
out:
    snag_buf_free(&text);
    json_decref(rows);
    json_decref(request);
    return rc;
}
#endif

void
snag_app_irc_fence(struct app_state *app)
{
    snag_app_irc_private_fence(app);
    snag_buf_reset(&app->irc_urgent);
    snag_buf_reset(&app->irc_background);
    snag_buf_reset(&app->irc_urgent_refs);
    snag_buf_reset(&app->irc_background_refs);
    app->irc_urgent_replies.count = 0u;
    app->irc_turn_replies.count = 0u;
    json_decref(app->irc_urgent_conversations);
    json_decref(app->irc_turn_conversations);
    json_decref(app->irc_request_conversations);
    app->irc_urgent_conversations = app->irc_turn_conversations =
        app->irc_request_conversations = NULL;
    app->irc_sleep_released = false;
    app->irc_background_since_ms = 0u;
}

static int
protect_irc_message(struct app_state *app, struct snag_irc_event *event)
{
#if SNAJPAGENT_VM
    if (snag_app_typed_subscription(app) &&
        (event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE)) {
        uint64_t deadline = snag_monotonic_ms() + 1000u;
        const struct snag_wire_secrets *masks = snag_app_managed_chat_secrets(app, deadline);
        struct snag_buf body = {.max = SNAG_VM_PREVIEW_BYTES};
        struct snag_buf nick = {.data = (unsigned char *)event->nick, .len = strlen(event->nick)};
        bool safe = masks &&
            snag_vm_preview_rescan(&nick, masks, deadline) == 0 &&
            snag_vm_terminal_preview(&body, event->text, strlen(event->text), masks,
                deadline) == 0 && body.len < sizeof(event->text);
        if (safe) {
            if (body.len) memcpy(event->text, body.data, body.len);
            event->text[body.len] = '\0';
        }
        snag_buf_free(&body);
        if (!safe) {
            managed_subscription_protection_lost(app);
            return snag_errno(ENOTSUP);
        }
    }
#else
    (void)app;
    (void)event;
#endif
    return 0;
}

static void
track_update_room_delivery(struct app_state *app, const struct snag_irc_event *event)
{
    const struct snag_irc_event_route *route = &event->route;
    if (!app->ui.update_drain_access || !app->managed_irc_v2 ||
        route->kind != SNAG_IRC_CHANNEL)
        return;
    if (route->delivery == SNAG_IRC_PENDING && app->irc_tool_sends) {
        if (!app->irc_tool_unsettled) app->irc_tool_unsettled = json_object();
        if (!app->irc_tool_unsettled ||
            json_object_set_new(app->irc_tool_unsettled, route->send, json_true()) < 0)
            app->irc_tool_delivery_unknown = true;
    } else if (json_object_get(app->irc_tool_unsettled, route->send)) {
        bool unknown = route->delivery == SNAG_IRC_UNCERTAIN ||
            (route->delivery == SNAG_IRC_WRITTEN && !event->receipt_expected);
        if (unknown) app->irc_tool_delivery_unknown = true;
        if (unknown || route->delivery == SNAG_IRC_ACKNOWLEDGED ||
            route->delivery == SNAG_IRC_FAILED)
            (void)json_object_del(app->irc_tool_unsettled, route->send);
    }
}

int
snag_app_irc_event(void *opaque, const struct snag_irc_event *event)
{
    struct app_state *app = opaque;
    char error[256] = {0};
    bool chat;
    bool own_agent;
    bool local_operator;
    bool urgent;
    struct snag_irc_target target;
    size_t reply_offset;

    if (!app || !event) return -1;
#if defined(__linux__) && SNAJPAGENT_VM
    if (snag_app_owner_activation_held(app)) return snag_app_update_membership(app, event);
#endif
    if (snag_app_sync_destinations(app) < 0) return -1;
    if (snag_irc_event_private_query(event)) {
        struct snag_irc_event query = *event;
        uint64_t sequence = 0u;
        query.classified = true;
        query.input = query.urgent = query.reply = false;
        query.reply_captured = false;
        query.reply_conversation[0] = query.reply_membership[0] = '\0';
        if (protect_irc_message(app, &query) < 0) return -1;
        int rc = snag_app_commit_private_irc(app, &query, &sequence);
        if (rc < 0) return rc;
        if (query.route.identity == SNAG_IRC_OPERATOR)
            return snag_ui_send(&app->ui, (struct snag_ui_command){
                .kind = query.historical ? SNAG_UI_CONVERSATION : SNAG_UI_IRC,
                .data.irc = &query});
        if (query.kind == SNAG_IRC_MESSAGE && query.route.direction == SNAG_IRC_INCOMING &&
            !query.local && !query.historical && snag_app_model_enabled(app) &&
            snag_app_irc_admitting(app))
            snag_app_irc_private_enqueue(app, &query, sequence);
        return 0;
    }
    chat = event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE;
    struct snag_irc_event accepted = *event;
    bool outgoing = event->routed && event->route.direction == SNAG_IRC_OUTGOING;
    bool sent_input = outgoing && event->route.kind == SNAG_IRC_CHANNEL && event->input;
    bool contact = app->managed_irc_v2 && snag_irc_contact_endpoint(event->endpoint);
    uint32_t contact_id = contact ?
        snag_irc_contact_available(app->irc, event->endpoint, event->route.connection,
            event->route.generation) : 0u;
    accepted.input = !snag_irc_local_identity(app->irc, event, true) &&
                     event->kind != SNAG_IRC_HISTORY_READY &&
                     (event->stream[0] || event->historical || chat);
    if (outgoing) accepted.input = sent_input;
    accepted.classified = true;
    accepted.urgent = event->kind == SNAG_IRC_MESSAGE && !event->historical &&
                      snag_irc_mentions_agent(app->irc, event->endpoint, event->text);
    accepted.reply = accepted.urgent && snag_irc_local_identity(app->irc, event, false);
    if (contact) {
        /* Only the remote agent's live channel mention can carry work. */
        bool peer_input = contact_id && event->routed && !outgoing && !event->local &&
            event->route.kind == SNAG_IRC_CHANNEL && accepted.urgent &&
            snag_string_in(event->nick, SNAG_IRC_CONTACT_HOST " " SNAG_IRC_CONTACT_CLIENT);
        accepted.input = accepted.urgent = accepted.reply = peer_input;
    }
    bool private =
        event->routed && (event->route.kind != SNAG_IRC_CHANNEL || (outgoing && !sent_input) ||
                             !snag_irc_event_model_visible(event));
    if (private) {
        accepted.input = event->route.kind == SNAG_IRC_QUERY &&
                         event->route.identity == SNAG_IRC_AGENT &&
                         event->route.direction == SNAG_IRC_INCOMING && !event->local &&
                         (chat || event->kind == SNAG_IRC_NICK || event->kind == SNAG_IRC_QUIT);
        accepted.urgent = accepted.input && event->kind == SNAG_IRC_MESSAGE && !event->historical;
        accepted.reply = accepted.urgent;
    }
    bool passive = app->irc_supervised && (event->historical || !chat);
    bool passive_room = app->irc_supervised && chat && event->routed &&
                        event->route.kind == SNAG_IRC_CHANNEL && !accepted.urgent;
    if (!snag_app_model_enabled(app) || !snag_app_irc_admitting(app) || passive || passive_room)
        accepted.input = accepted.urgent = accepted.reply = false;
    enum snag_irc_casemapping mapping = SNAG_IRC_CASE_UNKNOWN;
    for (size_t i = 0u; i < app->irc_destinations.count; ++i) {
        const struct snag_irc_destination *item = &app->irc_destinations.items[i];
        if (!strcmp(item->connection, accepted.route.connection))
            mapping = item->casemapping[SNAG_IRC_AGENT];
    }
    if (snag_irc_event_capture_reply(&accepted, app->session.irc_conversations, mapping) < 0)
        return -1;
    if (protect_irc_message(app, &accepted) < 0) return -1;
    if (snag_app_commit_event(app, event->routed ? "irc_event_v2" : "irc_event",
            snag_irc_event_data(&accepted), error, sizeof(error)) < 0)
        return -1;
    /* Commit may insert a checkpoint before the IRC event. The reducer keeps
     * the actual durable sequence, including any checkpoint on either side. */
    uint64_t accepted_seq = app->session.irc_received_seq;
    if (outgoing && event->route.identity == SNAG_IRC_AGENT)
        track_update_room_delivery(app, event);
    if (app->irc_tool_sends && outgoing && event->route.identity == SNAG_IRC_AGENT) {
        json_t *send = json_object_get(app->irc_tool_sends, event->route.send);
        if (!send && event->route.delivery == SNAG_IRC_PENDING) {
            send = json_pack("{s:s,s:i}", "target", event->route.target, "state",
                (int)event->route.delivery);
            if (!send || json_object_set_new(app->irc_tool_sends, event->route.send, send) < 0)
                return -1;
        } else if (send && json_object_set_new(send, "state",
            json_integer(event->route.delivery)) < 0) return -1;
        if (send && event->route.revised &&
            json_object_set_new(send, "revised_text", json_string(accepted.text)) < 0) return -1;
    }
    /* Catch-up restores routing and context; chat bodies are read on /history. */
    bool gap = event->kind == SNAG_IRC_HISTORY_READY &&
        !strncmp(event->text, "history gap", 11u);
    bool history = !gap && (event->historical || event->kind == SNAG_IRC_HISTORY_READY);
    const struct snag_irc_event *display = strcmp(event->text, accepted.text) ? &accepted : event;
    if (snag_ui_send(&app->ui, (struct snag_ui_command){
            .kind = history ? SNAG_UI_CONVERSATION : SNAG_UI_IRC, .data.irc = display}) < 0)
        return -1;
    if (!history && event->kind == SNAG_IRC_DISCONNECTED && event->text[0] &&
        event->routed && event->route.kind == SNAG_IRC_CONNECTION_EVENTS &&
        event->route.identity == SNAG_IRC_OPERATOR &&
        snag_ui_text(&app->ui, SNAG_UI_WARNING, event->text) < 0)
        return -1;
    if (!snag_app_model_enabled(app) || !snag_app_irc_admitting(app) || passive)
        return 0;
    own_agent = snag_irc_local_identity(app->irc, event, true);
    if (conversation_replied(
            app->irc_turn_conversations, event, app->session.irc_conversations, own_agent) < 0)
        return -1;
    /* Passive room chat still settles local agent replies. */
    if ((private && !accepted.input) || (passive_room && !own_agent)) return 0;
    if (contact && !accepted.input) return 0;
    /* Query replay and NOTICE receipts add context at the next natural
     * request, without creating an input intent or reply obligation. */
    if ((private || sent_input) && (event->historical || event->kind != SNAG_IRC_MESSAGE) &&
        !app->session.irc_sleep_until_ms) {
        return snag_app_commit_event(app, "irc_admitted",
            json_pack("{s:[I]}", "sequences", (json_int_t)accepted_seq), error, sizeof(error));
    }
    if (event->kind == SNAG_IRC_DISCONNECTED &&
        strstr(event->text, "endpoint removed; discarded ") == event->text &&
        snag_ui_text(&app->ui, SNAG_UI_WARNING, event->text) < 0)
        return -1;
    own_agent = !private && own_agent;
    local_operator = snag_irc_local_identity(app->irc, event, false);
    if (own_agent) {
        if (app->session.active_turn && event->kind == SNAG_IRC_MESSAGE &&
            snag_irc_event_target(app->irc, event, &target))
            reply_target(&app->irc_turn_replies, target, false);
        return 0;
    }
    if (event->kind == SNAG_IRC_HISTORY_READY) {
        if (snag_app_irc_snapshot(app, "join", error, sizeof(error)) < 0) return -1;
    }

    /* Goal recovery retains its active turn. Background chat that still waits
     * for turn end cannot replace the failed request with fresher input. */
    bool background_ready = snag_goals_status(&app->session) != SNAG_GOAL_PAUSED &&
        snag_goals_status(&app->session) != SNAG_GOAL_BLOCKED &&
        (snag_goals_status(&app->session) != SNAG_GOAL_ACTIVE || !app->session.active_turn ||
            (!app->session.steering_deferred && irc_background_steering(app)));
    if (chat && !snag_ui_update_draining(&app->ui) &&
        (!app->session.irc_sleep_until_ms || accepted.urgent) &&
        (accepted.urgent || background_ready)) {
        ++app->input_generation;
    }
    if (accepted.input && event->historical && !app->session.irc_sleep_until_ms) {
        /* Catch-up enters context at the join-history response boundary.
         * Queueing it as well leaves a reference without a pending ordinal. */
        return snag_app_commit_event(app, "irc_admitted",
            json_pack("{s:[I]}", "sequences", (json_int_t)accepted_seq), error, sizeof(error));
    }
    urgent = accepted.urgent;
    reply_offset = app->irc_urgent.len;
    if (append_irc_projection(urgent ? &app->irc_urgent : &app->irc_background, &accepted) < 0)
        return -1;
    if (accepted.input) {
        struct irc_input_ref ref = {
            accepted_seq, urgent ? app->irc_urgent.len : app->irc_background.len, contact_id};
        if (snag_buf_append(
                urgent ? &app->irc_urgent_refs : &app->irc_background_refs, &ref, sizeof(ref)) < 0)
            return -1;
    }
    if (contact) return 0;
    if (accepted.reply && (private || accepted.reply_captured)) {
        if (conversation_pending(&app->irc_urgent_conversations, &accepted, reply_offset) < 0)
            return -1;
    } else if (urgent && local_operator && snag_irc_event_target(app->irc, event, &target)) {
        size_t before = app->irc_urgent_replies.count;
        reply_target(&app->irc_urgent_replies, target, true);
        if (app->irc_urgent_replies.count > before)
            app->irc_urgent_reply_offsets[before] = reply_offset;
    }
    if (!urgent && !private && (!sent_input || event->kind == SNAG_IRC_MESSAGE) &&
        !app->irc_background_since_ms)
        app->irc_background_since_ms = snag_time_ms();
    return 0;
}

int
snag_app_irc_trace(void *opaque, unsigned int level, char direction, const char *endpoint,
    const char *text, size_t len)
{
    struct app_state *app = opaque;
    char label[384u];
    int rc = -1;

    if (!app || !endpoint || !text || (level != 5u && level != 6u) ||
        (direction != '<' && direction != '>'))
        return snag_errno(EINVAL);
#if SNAJPAGENT_VM
    /* Transport diagnostics precede the managed journal's local masking. */
    if (snag_app_typed_subscription(app) || snag_app_owner_activation_held(app)) return 0;
#endif
    if (!snag_ui_enabled(&app->ui, level == 6u ? SNAG_PRESENT_WIRE : SNAG_PRESENT_PROTOCOL))
        return 0;
    struct snag_buf safe = {.max = 4u * SNAG_IRC_LINE_MAX};
    if (level == 6u) {
        safe.max += SNAG_CONFIG_IRC_ENDPOINT_MAX + 8u;
        if (snag_buf_printf(&safe, "IRC [%s] ", endpoint) < 0) goto out;
        if (safe.max > safe.len + 4u * SNAG_IRC_LINE_MAX)
            safe.max = safe.len + 4u * SNAG_IRC_LINE_MAX;
    }
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x20u || c == 0x7fu) {
            if (snag_buf_printf(&safe, "\\x%02X", (unsigned int)c) < 0) goto out;
        } else if (snag_buf_putc(&safe, c) < 0) {
            goto out;
        }
    }
    if (level == 6u) {
        rc = snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_TRANSPORT,
                                        .data.value = direction,
                                        .text = (const char *)safe.data,
                                        .len = safe.len});
    } else {
        int n = snprintf(label, sizeof(label), "irc.command %c %s", direction, endpoint);
        if (n < 0 || (size_t)n >= sizeof(label)) {
            errno = EOVERFLOW;
            goto out;
        }
        rc = snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_PROTOCOL,
                                        .label = label,
                                        .text = (const char *)safe.data,
                                        .len = safe.len});
    }
out:
    snag_buf_free(&safe);
    return rc;
}

static int
admit_replies(struct app_state *app, size_t used)
{
    size_t kept = 0u;
    for (size_t i = 0u; i < app->irc_urgent_replies.count; ++i) {
        if (app->irc_urgent_reply_offsets[i] < used) {
            reply_target(&app->irc_turn_replies, app->irc_urgent_replies.targets[i], true);
        } else {
            app->irc_urgent_replies.targets[kept] = app->irc_urgent_replies.targets[i];
            app->irc_urgent_reply_offsets[kept++] = app->irc_urgent_reply_offsets[i] - used;
        }
    }
    app->irc_urgent_replies.count = kept;
    for (size_t i = 0u; i < json_array_size(app->irc_urgent_conversations);) {
        json_t *entry = json_array_get(app->irc_urgent_conversations, i);
        size_t offset = (size_t)json_integer_value(json_object_get(entry, "offset"));
        if (offset < used) {
            const char *id = snag_json_string(
                json_object_get(json_object_get(entry, "event"), "routing"), "conversation_id");
            if (!app->irc_turn_conversations) app->irc_turn_conversations = json_object();
            if (json_object_set(app->irc_turn_conversations, id, entry) < 0 ||
                json_array_remove(app->irc_urgent_conversations, i) < 0)
                return -1;
        } else {
            if (json_object_set_new(entry, "offset", json_integer((json_int_t)(offset - used))) < 0)
                return -1;
            ++i;
        }
    }
    return 0;
}

static int
prune_contact_input(struct app_state *app)
{
    struct snag_buf *pending = &app->irc_urgent;
    struct snag_buf *refs = &app->irc_urgent_refs;
    struct irc_input_ref *items = (struct irc_input_ref *)refs->data;
    size_t count = refs->len / sizeof(*items);

    for (size_t i = 0u; i < count;) {
        if (!items[i].contact || snag_irc_contact_target_live(app->irc, items[i].contact)) {
            ++i;
            continue;
        }
        size_t end = items[i].end;
        size_t begin = end - 1u;
        while (begin && pending->data[begin - 1u]) --begin;
        size_t removed = end - begin;
        memmove(pending->data + begin, pending->data + end, pending->len - end);
        pending->len -= removed;
        memmove(items + i, items + i + 1u, (--count - i) * sizeof(*items));
        refs->len -= sizeof(*items);
        for (size_t j = i; j < count; ++j) items[j].end -= removed;
        for (size_t j = 0u; j < app->irc_urgent_replies.count; ++j) {
            if (app->irc_urgent_reply_offsets[j] > begin)
                app->irc_urgent_reply_offsets[j] -= removed;
        }
        size_t j;
        json_t *entry;
        json_array_foreach(app->irc_urgent_conversations, j, entry) {
            json_int_t offset = json_integer_value(json_object_get(entry, "offset"));
            if (offset > (json_int_t)begin &&
                json_object_set_new(entry, "offset",
                    json_integer(offset - (json_int_t)removed)) < 0)
                return -1;
        }
    }
    return 0;
}

int
snag_app_irc_flush_urgent(struct app_state *app, char *error, size_t error_size)
{
    char steering_id[SNAG_ID_HEX_LEN + 1u];
    size_t used;
    char *text;
    int rc;
    bool admit_all;

    if (!app || !snag_app_model_enabled(app) || !app->session.active_turn ||
        !snag_app_irc_admitting(app) || snag_ui_update_draining(&app->ui))
        return 0;
    int sleeping = snag_app_irc_sleeping(app, error, error_size);
    if (sleeping) return sleeping < 0 ? -1 : 0;
    if (prune_contact_input(app) < 0) return -1;
    admit_all = irc_background_steering(app);
    if (!app->irc_urgent.len && !(admit_all && app->irc_background.len)) return 0;
    if (app->irc_urgent.len) {
        if (snag_random_id(steering_id) < 0 || !(text = pending_batch(&app->irc_urgent, &used)))
            return -1;
        rc = admit_irc_input(app, &app->irc_urgent_refs, used, "steering_added",
            snag_app_steering_added_data(app->session.active_turn_id, steering_id, text), error,
            error_size);
        free(text);
        if (rc < 0) return -1;
        consume_pending(&app->irc_urgent, used);
        if (admit_replies(app, used) < 0) return -1;
    }
    if (admit_all && app->irc_background.len) {
        if (snag_random_id(steering_id) < 0 || !(text = pending_batch(&app->irc_background, &used)))
            return -1;
        rc = admit_irc_input(app, &app->irc_background_refs, used, "steering_added",
            snag_app_steering_added_data(app->session.active_turn_id, steering_id, text), error,
            error_size);
        free(text);
        if (rc < 0) return -1;
        consume_pending(&app->irc_background, used);
        if (!app->irc_background.len) {
            app->irc_background_since_ms = 0u;
            app->irc_sleep_released = false;
        }
    }
    return 0;
}

char *
snag_app_irc_take_pending(struct app_state *app, bool *local_operator, bool force_background)
{
    struct snag_buf *source;
    char *copy;
    size_t used;

    if (local_operator) *local_operator = false;
    if (!app || !snag_app_model_enabled(app) || !snag_app_irc_admitting(app) ||
        snag_ui_update_draining(&app->ui))
        return NULL;
    if (app) {
        int sleeping = snag_app_irc_sleeping(app, NULL, 0);
        if (sleeping < 0) snag_app_hold_work(app);
        if (sleeping) return NULL;
    }
    if (local_operator) *local_operator = false;
    /* Background room traffic waits for the current turn. Admitting a second
       input_received while one is active is an invalid store transition, which
       used to take the whole session down as soon as a peer joined the room. */
    if (!app || app->session.active_turn || app->session.pending_input) return NULL;
    if (prune_contact_input(app) < 0) {
        snag_app_hold_work(app);
        return NULL;
    }
    if (app->irc_urgent.len) {
        source = &app->irc_urgent;
        if (local_operator)
            *local_operator = app->irc_urgent_replies.count != 0u ||
                              json_array_size(app->irc_urgent_conversations) != 0u;
        /* A paused or blocked persistent goal is an explicit idle boundary. Keep
     * ordinary room traffic pending until the operator resumes or submits new
     * work; direct mentions remain urgent and may still start a turn. */
    } else if (snag_goals_status(&app->session) == SNAG_GOAL_PAUSED ||
               snag_goals_status(&app->session) == SNAG_GOAL_BLOCKED) {
        return NULL;
        /* Startup/history alone must not turn an unused session into saved work. */
    } else if (app->session.log_fd >= 0 && app->irc_background.len &&
               (force_background || (app->irc_background_since_ms &&
                                        snag_time_ms() - app->irc_background_since_ms >= 100u))) {
        source = &app->irc_background;
    } else {
        return NULL;
    }
    copy = pending_batch(source, &used);
    if (!copy) return NULL;
    if (!snag_ui_update_admit(&app->ui)) {
        free(copy);
        return NULL;
    }
    char error[256] = {0};
    struct snag_buf *refs =
        source == &app->irc_urgent ? &app->irc_urgent_refs : &app->irc_background_refs;
    int rc = admit_irc_input(app, refs, used, "input_received",
        snag_app_input_received_data(app, copy, false, false), error, sizeof(error));
    snag_ui_update_admitted(&app->ui);
    if (rc < 0) {
        free(copy);
        (void)snag_ui_text(&app->ui, SNAG_UI_ERROR, error);
        return NULL;
    }
    consume_pending(source, used);
    app->irc_turn_replies.count = 0u;
    json_decref(app->irc_turn_conversations);
    app->irc_turn_conversations = NULL;
    if (source == &app->irc_urgent) {
        if (admit_replies(app, used) < 0) {
            free(copy);
            snag_app_hold_work(app);
            return NULL;
        }
        if (local_operator) *local_operator = snag_app_irc_replies_pending(app);
    } else if (!source->len) {
        app->irc_sleep_released = false;
        app->irc_background_since_ms = 0u;
    }
    return copy;
}

struct irc_restore {
    struct app_state *app;
    json_t *pending;
    struct snag_irc_route pending_replies, turn_replies;
    json_t *pending_queries, *turn_queries;
};

static int
restore_conversation_reply(json_t **queries, const struct snag_irc_event *event)
{
    if (!*queries) *queries = json_object();
    return json_object_set_new(*queries, event->route.conversation,
        json_pack("{s:o,s:I,s:b}", "event", snag_irc_event_data(event), "offset", (json_int_t)0,
            "replied", false));
}

static int
pending_event(const json_t *entry, struct snag_irc_event *event)
{
    return snag_irc_event_record_read(
        snag_json_string(entry, "type"), json_object_get(entry, "data"), event);
}

static int
restore_irc_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct irc_restore *restore = opaque;
    struct app_state *app = restore->app;
    struct snag_irc_event event;
    if (!strcmp(type, "turn_started")) {
        restore->turn_replies = restore->pending_replies;
        json_decref(restore->turn_queries);
        restore->turn_queries =
            restore->pending_queries ? json_deep_copy(restore->pending_queries) : NULL;
        if (restore->pending_queries && !restore->turn_queries) return -1;
    }
    if (!state->pending_input) {
        restore->pending_replies.count = 0u;
        json_decref(restore->pending_queries);
        restore->pending_queries = NULL;
    }
    if (!state->active_turn) {
        restore->turn_replies.count = 0u;
        json_decref(restore->turn_queries);
        restore->turn_queries = NULL;
    }
    if (!strcmp(type, "irc_admitted")) {
        const json_t *seqs = json_object_get(data, "sequences");
        struct snag_irc_route *replies =
            json_is_object(json_object_get(data, "input"))      ? &restore->pending_replies
            : json_is_object(json_object_get(data, "steering")) ? &restore->turn_replies
                                                                : NULL;
        json_t **queries =
            json_is_object(json_object_get(data, "input"))      ? &restore->pending_queries
            : json_is_object(json_object_get(data, "steering")) ? &restore->turn_queries
                                                                : NULL;
        for (size_t j = 0u; j < json_array_size(seqs); ++j) {
            for (size_t i = 0u; i < json_array_size(restore->pending); ++i) {
                const json_t *entry = json_array_get(restore->pending, i);
                if (json_integer_value(json_object_get(entry, "seq")) !=
                    json_integer_value(json_array_get(seqs, j)))
                    continue;
                if (pending_event(entry, &event) < 0) return -1;
                struct snag_irc_target target;
                if (queries && event.reply && event.routed &&
                    (event.route.kind == SNAG_IRC_QUERY || event.reply_captured)) {
                    if (restore_conversation_reply(queries, &event) < 0) return -1;
                } else if (replies && event.reply &&
                           snag_irc_event_target(app->irc, &event, &target)) {
                    reply_target(replies, target, true);
                }
                if (json_array_remove(restore->pending, i) < 0) return -1;
                break;
            }
        }
        return 0;
    }
    if (strcmp(type, "irc_event") && strcmp(type, "irc_event_v2")) return 0;
    if (snag_irc_event_record_read(type, data, &event) < 0) {
        return snag_fail(error, error_size, errno,
            "cannot decode IRC event at journal sequence %llu", (unsigned long long)seq);
    }
    /* A new contact starts with fresh custody and a fresh room stream. */
    if (app->managed_irc_v2 && snag_irc_contact_endpoint(event.endpoint)) return 0;
    if (snag_irc_restore_event(app->irc, &event) < 0) {
        return snag_fail(error, error_size, errno,
            "cannot restore IRC %s event at journal sequence %llu: %s",
            snag_irc_kind_name(event.kind), (unsigned long long)seq, strerror(errno));
    }
    if (snag_irc_stream_endpoint_valid(event.endpoint)) return 0;
    if (event.input &&
        json_array_append_new(restore->pending, json_pack("{s:I,s:O,s:s}", "seq", (json_int_t)seq,
                                                    "data", (json_t *)data, "type", type)) < 0)
        return -1;
    return conversation_replied(restore->turn_queries, &event, state->irc_conversations,
        snag_irc_local_identity(app->irc, &event, true));
}

int
snag_app_irc_restore(struct app_state *app, char *error, size_t error_size)
{
    if (!app || !app->irc) return snag_errno(EINVAL);
    struct irc_restore restore = {.app = app, .pending = json_array()};
    if (!restore.pending) return -1;
    int rc = snag_session_each_event(&app->session, restore_irc_event, &restore, error, error_size);
    for (size_t i = 0u; !rc && i < json_array_size(restore.pending); ++i) {
        const json_t *entry = json_array_get(restore.pending, i);
        struct snag_irc_event event;
        if (pending_event(entry, &event) < 0) {
            rc = -1;
            break;
        }
        bool quiet = event.routed &&
                     (event.route.kind == SNAG_IRC_QUERY ||
                         (event.route.kind == SNAG_IRC_CHANNEL &&
                             event.route.direction == SNAG_IRC_OUTGOING)) &&
                     (event.historical || event.kind != SNAG_IRC_MESSAGE);
        if (quiet && !app->session.irc_sleep_until_ms) {
            rc = snag_app_commit_event(app, "irc_admitted",
                json_pack("{s:[O]}", "sequences", json_object_get(entry, "seq")), error,
                error_size);
            continue;
        }
        bool urgent = event.classified ? event.urgent
                                       : !event.historical && snag_irc_mentions_agent(app->irc,
                                                                  event.endpoint, event.text);
        struct snag_buf *buffer = urgent ? &app->irc_urgent : &app->irc_background;
        if (!urgent && !quiet && (!event.routed || event.route.kind == SNAG_IRC_CHANNEL))
            app->irc_background_since_ms = snag_time_ms();
        size_t offset = buffer->len;
        rc = append_irc_projection(buffer, &event);
        struct irc_input_ref ref = {
            .seq = (uint64_t)json_integer_value(json_object_get(entry, "seq")), .end = buffer->len};
        if (!rc)
            rc = snag_buf_append(
                urgent ? &app->irc_urgent_refs : &app->irc_background_refs, &ref, sizeof(ref));
        struct snag_irc_target target;
        if (urgent && event.reply && event.routed &&
            (event.route.kind == SNAG_IRC_QUERY || event.reply_captured)) {
            if (conversation_pending(&app->irc_urgent_conversations, &event, offset) < 0) rc = -1;
        } else if (urgent && event.reply && snag_irc_event_target(app->irc, &event, &target)) {
            size_t before = app->irc_urgent_replies.count;
            reply_target(&app->irc_urgent_replies, target, true);
            if (before != app->irc_urgent_replies.count)
                app->irc_urgent_reply_offsets[before] = offset;
        }
    }
    if (!rc) {
        app->irc_turn_replies =
            app->session.pending_input ? restore.pending_replies : restore.turn_replies;
        json_decref(app->irc_turn_conversations);
        app->irc_turn_conversations = json_incref(
            app->session.pending_input ? restore.pending_queries : restore.turn_queries);
    }
    json_decref(restore.pending);
    json_decref(restore.pending_queries);
    json_decref(restore.turn_queries);
    if (!rc && snag_app_sync_destinations(app) < 0) rc = -1;
    const char *connection, *conversation;
    json_t *entry, *item;
    json_object_foreach(app->session.irc_conversations, connection, entry)
    {
        (void)connection;
        json_object_foreach(json_object_get(entry, "conversations"), conversation, item)
        {
            (void)conversation;
            if (rc) break;
            struct snag_irc_event event;
            if (snag_irc_event_record_read("irc_event_v2", json_object_get(item, "data"), &event) <
                0) {
                rc = -1;
                break;
            }
            if (event.route.kind != SNAG_IRC_CHANNEL ||
                (event.route.kind == SNAG_IRC_CHANNEL && event.route.membership[0])) {
                rc = snag_ui_send(&app->ui,
                    (struct snag_ui_command){.kind = SNAG_UI_CONVERSATION, .data.irc = &event});
            }
        }
    }
    return rc;
}

json_t *
snag_app_steering_snapshot(const struct snag_session *session)
{
    json_t *array = json_array();

    if (!array) return NULL;
    for (size_t i = 0; i < session->pending_steering_count; ++i) {
        if (!session->pending_steering[i].first_context_ms) continue;
        json_t *item = json_pack("{s:s,s:s}", "id", session->pending_steering[i].steering_id,
            "text", session->pending_steering[i].text);
        json_t *content = session->pending_steering[i].content;
        if (content && snag_json_set_new(item, "content", json_incref((json_t *)content)) < 0) {
            json_decref(item);
            json_decref(array);
            return NULL;
        }
        if (!item || json_array_append_new(array, item) < 0) {
            json_decref(array);
            return NULL;
        }
    }
    return array;
}

static void
visible_detail(
    char text[80], enum snag_presentation kind, unsigned int level, enum snag_render_view view)
{
    size_t limit = snag_presentation_limit(kind, level);
    if (!snag_presentation_enabled(kind, level, view))
        (void)snprintf(text, 80u, "hidden");
    else if (limit == SIZE_MAX)
        (void)snprintf(text, 80u, "full (subject to capture/display limits)");
    else
        (void)snprintf(text, 80u, "preview (up to %zu characters)", limit);
}

static int
operator_visibility(const struct app_state *app, char *text, size_t size)
{
    unsigned int level = snag_ui_verbosity(&app->ui);
    enum snag_render_view view = snag_ui_view(&app->ui);
    bool rows = snag_presentation_enabled(SNAG_PRESENT_TOOL, level, view);
    bool full = snag_presentation_limit(SNAG_PRESENT_ARGUMENTS, level) == SIZE_MAX &&
                snag_presentation_limit(SNAG_PRESENT_OUTPUT, level) == SIZE_MAX;
    char arguments[80], output[80];
    visible_detail(arguments, SNAG_PRESENT_ARGUMENTS, level, view);
    visible_detail(output, SNAG_PRESENT_OUTPUT, level, view);
    const char *guidance =
        view == SNAG_RENDER_CHAT ? "Chat view hides private rollout even at high verbosity. Keep "
                                   "useful private progress in rollout; "
                                   "a view setting never authorizes sending local details to IRC "
                                   "or changing destinations."
        : !rows ? "Tool details are hidden: give concise commentary before meaningful work and at "
                  "progress/outcome checkpoints, "
                  "so the conversation carries the work. Do not narrate every small call or fill "
                  "waits with generic status."
        : !full ? "Brief rows/previews can omit important details. Explain the purpose and "
                  "significance of work and results "
                  "without repeating visible tool rows."
                : "Detailed tool traces are available: reduce redundant per-call narration, while "
                  "retaining useful milestones and explanations.";
    int n = snprintf(text, size,
        "Local operator display snapshot: verbosity=%u (%s); view=%s; rollout text=%s; "
        "tool rows=%s; arguments=%s; output=%s; terminal tool-output cap=%u bytes (0=unlimited). "
        "%s This is current presentation state, superseding older display snapshots; it is not "
        "proof the operator read every detail. "
        "%s Always communicate important decisions, blockers, risks and final outcomes. "
        "This affects progress narration, not diligence, permissions, requested answer length or "
        "private reasoning disclosure.",
        level, snag_verbosity_name(level), view == SNAG_RENDER_CHAT ? "chat" : "rollout",
        snag_presentation_enabled(SNAG_PRESENT_CONVERSATION, level, view) ? "visible" : "hidden",
        rows ? "visible (brief start/outcome rows)" : "hidden", arguments, output,
        app->config->display_output_bytes,
        app->execute ? "In one-shot mode final answers go to stdout; commentary and diagnostics "
                       "use stderr, which may be redirected."
                     : "Interactive mode uses the selected local view; off-screen or truncated "
                       "details may not have been seen.",
        guidance);
    return n >= 0 && (size_t)n < size ? 0 : snag_errno(EOVERFLOW);
}

bool
snag_app_context_cancelled(void *opaque)
{
    struct app_state *app = opaque;
    return app->interrupt_requested || snag_app_shutdown(app) || snag_ui_leaving(&app->ui) ||
           (!app->queue_edit_id[0] && snag_ui_interrupt_pending(&app->ui));
}

static int
reply_context(const struct app_state *app, struct snag_buf *text)
{
    if (app->irc_turn_replies.count && snag_buf_printf(text,
                                           "Legacy default-room replies pending: %zu; use their "
                                           "originating endpoint destinations.\n",
                                           app->irc_turn_replies.count) < 0)
        return -1;
    bool first = true;
    const char *key;
    json_t *entry;
    json_object_foreach(app->irc_turn_conversations, key, entry)
    {
        (void)key;
        if (json_is_true(json_object_get(entry, "replied"))) continue;
        struct snag_irc_event original;
        if (snag_irc_event_payload_read(json_object_get(entry, "event"), &original) < 0) return -1;
        bool channel = original.route.kind == SNAG_IRC_CHANNEL;
        const char *id = channel ? original.reply_conversation : original.route.conversation;
        bool available = conversation_reply_available(entry, app->irc_request_conversations,
            &app->irc_request_destinations);
        if (first &&
            snag_buf_printf(text,
                "Outstanding IRC replies for this turn: %s"
                "Use irc_send for available targets only. Unavailable targets require no reply "
                "and are not delivered. Never redirect an old reply to another conversation or "
                "membership. NOTICE can close a private query; channels require PRIVMSG.\n",
                snag_app_irc_replies_pending(app) ? "" : "none. ") < 0)
            return -1;
        first = false;
        struct snag_buf line = {.max = SNAG_MAX_IRC_SNAPSHOT};
        int rc = snag_buf_printf(&line,
            "target=%s%s status=%s endpoint=%s %s=%s connection=%s generation=%llu%s%s\n",
            *id ? channel ? "channel:" : "query:" : "", *id ? id : "unavailable",
            available ? "available" : "unavailable", original.endpoint, channel ? "room" : "peer",
            channel ? original.room : original.route.peer, original.route.connection,
            (unsigned long long)original.route.generation, channel && *id ? " membership=" : "",
            channel ? original.reply_membership : "");
        const char *truncated = "Further outstanding replies omitted from this snapshot.\n";
        bool fits = line.len + strlen(truncated) + 1u <= text->max - text->len;
        if (!rc)
            rc = fits ? snag_buf_append(text, line.data, line.len)
                      : snag_buf_printf(text, "%s", truncated);
        snag_buf_free(&line);
        if (rc < 0) return -1;
        if (!fits) break;
    }
    /* Host context survives continuations, so clearing the live obligations
     * also needs an explicit snapshot to supersede the prior pending list. */
    if (!text->len && app->request_networked &&
        snag_buf_printf(text, "Outstanding IRC replies for this turn: none.\n") < 0)
        return -1;
    return text->len ? snag_buf_terminate(text) : 0;
}

static bool
managed_goal_work(const struct app_state *app)
{
    const struct snag_session *session = &app->session;
    if (!app->managed_owner || !app->managed_config_sha256 || app->ui.managed_peer_startup ||
        !session->goal_work_enabled || !app->ui.goal_policy.enabled ||
        !snag_app_scoped_goal_armed(app) || !session->active_turn || session->active_read_only ||
        session->active_queued || session->pending_queue_count || session->cancel_requested ||
        session->policy_stopped || app->goal_budget_wrapup)
        return false;
    if (session->active_goal_id[0]) {
        const json_t *goal = snag_goal_find(session, session->active_goal_id);
        return json_integer_value(json_object_get(goal, "status")) == SNAG_GOAL_ACTIVE;
    }

#if defined(__linux__) && SNAJPAGENT_VM
    const struct snag_protected_turn *turn = &app->protected_turn.turn;
    /* A committed goal call spends only the input of this protected Direct turn. */
    return app->protected_turn.enabled && snag_string_in(turn->kind, "direct") &&
        !turn->input_irc && !strcmp(turn->turn, session->active_turn_id) && turn->input_seq &&
        turn->input_seq == app->managed_goal_intent_used && snag_ui_active_goal_count(session);
#else
    return false;
#endif
}

int
snag_app_request_build(struct app_state *app, const json_t *steering, unsigned int cycle,
    bool fallback_history_only, const struct snag_credential *credential,
    struct snag_context_projection *projection, const char **count_method,
    char *error, size_t error_size)
{
    if (snag_app_recover_cwd(app, error, error_size) < 0 ||
        snag_app_running_snapshot(app) < 0) return -1;
    int rc;
    struct snag_context_control control = {.cancelled = snag_app_context_cancelled,
        .opaque = app,
        .irc_supervised = app->irc_supervised,
        .irc_compaction_disabled = snag_app_irc_compaction_disabled(app),
        .history_orientation = fallback_history_only ? SNAG_HISTORY_ORIENTATION_RECOVERY
                                                     : app->history_orientation,
        .goal_recovery_rebase = fallback_history_only || app->history_recovery_rebase,
        .goal_budget_wrapup = app->goal_budget_wrapup,
        .managed_goal_maintenance = snag_app_managed_model_goal(app),
        .managed_goal_work = managed_goal_work(app),
        .omit_service_tier = !snag_app_service_tier(app, app->turn_provider, app->turn_model)};

    if (!control.goal_budget_wrapup && snag_app_skills_refresh(app, error, error_size) < 0)
        return -1;
    if (!control.goal_budget_wrapup && snag_mcp_prepare(app->mcp, &app->session,
            snag_app_active_input_pump, app) < 0)
        return snag_errorf(error, error_size, "cannot freeze MCP catalog");
    control.mcp_tools = snag_mcp_tools(app->mcp);
#if defined(__linux__) && SNAJPAGENT_VM
    if (app->host_tool) snag_host_tool_context(app->host_tool, &control);
#endif
    app->request_networked = app->networked && !app->session.active_read_only;
    snag_irc_capture_route(app->irc, &app->irc_request_route);
    snag_irc_destinations(app->irc, &app->irc_request_destinations);
    json_decref(app->irc_request_conversations);
    app->irc_request_conversations = json_incref(app->session.irc_conversations);
    char visibility[2048];
    if (operator_visibility(app, visibility, sizeof(visibility)) < 0)
        return snag_errorf(error, error_size, "cannot describe operator visibility");
    char continuation_scope[SNAG_SHA256_HEX_LEN + 1u];
    if (snag_context_continuation_scope(
            app->turn_provider, app->turn_model, credential, continuation_scope) < 0)
        return snag_errorf(error, error_size, "cannot bind provider continuation");
    if (!control.goal_budget_wrapup && snag_app_irc_summary_take(app, error, error_size) < 0)
        return -1;
    struct snag_buf replies = {.max = SNAG_MAX_IRC_SNAPSHOT};
    if (reply_context(app, &replies) < 0 || snag_app_provider_activity(app, true) < 0) {
        snag_buf_free(&replies);
        return -1;
    }
    control.irc_replies = (const char *)replies.data;
    /* One final summary has a separate bound even with a large model output limit. */
    uint64_t max_output = app->turn_capacity.max_output_tokens;
    if (control.goal_budget_wrapup && (!max_output || max_output > 512u)) max_output = 512u;
    rc = snag_context_build(&app->session, app->turn_model, app->turn_effort, cycle, steering,
        max_output, max_output != 0u, app->config,
        continuation_scope, &app->turn_instructions, visibility, projection, error, error_size,
        &control);
    int context_errno = errno;
    bool cancelled = rc < 0 && errno == ECANCELED;
    snag_buf_free(&replies);
    if (snag_app_provider_activity(app, false) < 0) return -1;
    if (cancelled) (void)snag_app_active_input_pump(app, 0u);
    if (rc < 0) {
        errno = context_errno;
        return -1;
    }
    app->request_context_estimate = snag_app_context_estimate(app, app->turn_provider,
        app->turn_model, app->turn_effort, projection);
    snag_app_context_sample_prepare(app, projection);
    projection->irc_boundary = app->session.next_seq - 1;
    projection->irc_count = app->session.irc_admitted_count;
    memcpy(
        projection->continuation_scope, continuation_scope, sizeof(projection->continuation_scope));
    /* Only the request views and accounting facts survive into the cycle. */
    json_decref(projection->model_input.value);
    projection->model_input.value = NULL;
    *count_method = "unknown";
    return 0;
}

int
snag_app_request_diagnostics(struct app_state *app, const struct snag_credential *credential,
    const struct snag_json_document *request, struct snag_buf *request_body, char *error,
    size_t error_size)
{
    int rc = 0;
    if (snag_ui_enabled(&app->ui, SNAG_PRESENT_PROTOCOL)) {
        struct snag_secret_set secrets = {0};

        snag_buf_init(request_body, SNAG_WIRE_BODY_MAX);
        struct snag_buf encoded = {.max = SNAG_WIRE_BODY_MAX};
        if (snag_secret_set_build(&secrets, app->config, credential, error, error_size) < 0 ||
            snag_media_request_has_images(request->value) ||
            request->bytes > SNAG_WIRE_BODY_MAX ||
            snag_json_canonical(request->value, &encoded) < 0 ||
            snag_wire_json_redact(
                encoded.data, encoded.len, &secrets.wire, request_body, error, error_size) < 0) {
            snag_buf_reset(request_body);
            rc = snag_buf_printf(request_body, "<request body omitted; bytes=%zu; sha256=%s>\n",
                request->bytes, request->sha256);
        }
        snag_buf_free(&encoded);
        snag_secret_set_free(&secrets);
    }
    return rc;
}
json_t *
snag_app_response_started_data(const struct app_state *app, const char *turn_id,
    const char *response_id, unsigned int cycle, const struct snag_context_projection *projection,
    const char *count_method, const char *provider_source_sha256, const json_t *steering)
{
    const struct snag_model_capacity *capacity = &app->turn_capacity;
    const char *compact_id = app->session.compact_id;
    const char *baseline = NULL;
    json_t *ids = json_array();
    json_t *data = NULL;

    if (!ids || !json_is_array(steering) ||
        !snag_hex_is_lower(provider_source_sha256, SNAG_SHA256_HEX_LEN))
        goto out;
    for (size_t i = 0; i < json_array_size(steering); ++i) {
        const char *id = snag_json_string(json_array_get(steering, i), "id");
        if (!id || json_array_append_new(ids, json_string(id)) < 0) goto out;
    }
    data = json_pack("{s:I,s:s?,s:s,s:s?,s:s,s:s,s:s,s:I,s:s,s:o,s:I,s:s,s:I,s:s,"
                     "s:s,s:s,s:s,s:I,s:I,s:s,s:o,s:s,s:s,s:b,s:O,s:s}",
        "irc_seq", (json_int_t)projection->irc_seq, "baseline_sha256", baseline,
        "capability_version", SNAJPAGENT_CAPABILITY_VERSION, "compact_id",
        *compact_id ? compact_id : NULL, "count_method", count_method, "count_request_sha256",
        projection->count_request.sha256, "capacity_source",
        snag_capacity_source_name(capacity->source), "cycle", (json_int_t)cycle, "effort",
        app->turn_effort, "hard_input_tokens",
        capacity->hard_input_known ? json_integer((json_int_t)capacity->hard_input_tokens)
                                   : json_null(),
        "input_tokens_bound", (json_int_t)projection->input_tokens_bound, "model", app->turn_model,
        "model_input_bytes", (json_int_t)projection->model_input.bytes, "model_input_sha256",
        projection->model_input.sha256, "profile_id", SNAJPAGENT_PROFILE_ID, "provider",
        app->turn_provider->name, "provider_source_sha256", provider_source_sha256,
        "request_input_bytes", (json_int_t)projection->request_input_bytes, "request_input_count",
        (json_int_t)projection->request_input_count, "request_input_sha256",
        projection->request_input_sha256, "requested_output_tokens",
        capacity->max_output_tokens ? json_integer((json_int_t)capacity->max_output_tokens)
                                    : json_null(),
        "request_sha256", projection->create_request.sha256, "response_id", response_id,
        "source_bound", capacity->source_bound, "steering_ids", ids, "turn_id", turn_id);
    if (data && projection->host_context &&
        json_object_set(data, "host_context", projection->host_context) < 0) {
        json_decref(data);
        data = NULL;
    }
out:
    json_decref(ids);
    return data;
}

json_t *
snag_app_response_capacity_rejected_data(const char *turn_id, const char *response_id,
    unsigned int cycle, const char *request_hash, const struct snag_provider_failure *failure,
    const struct snag_model_capacity *capacity, const char *provider_source_sha256)
{
    if (!turn_id || !response_id || !request_hash || !failure || !capacity ||
        !provider_source_sha256 || !snag_hex_is_lower(provider_source_sha256, SNAG_SHA256_HEX_LEN))
        return NULL;
    uint64_t safety_ceiling = snag_capacity_safety_ceiling(failure->context_limit_tokens,
        failure->requested_input_tokens, capacity->max_output_tokens);
    return json_pack("{s:s,s:o,s:I,s:s,s:o,s:s,s:s,s:o,s:s,s:s}", "code", failure->code,
        "context_limit_tokens",
        failure->context_limit_tokens ? json_integer((json_int_t)failure->context_limit_tokens)
                                      : json_null(),
        "cycle", (json_int_t)cycle, "message", failure->message, "observed_hard_input_tokens",
        safety_ceiling ? json_integer((json_int_t)safety_ceiling) : json_null(),
        "provider_source_sha256", provider_source_sha256, "request_sha256", request_hash,
        "requested_input_tokens",
        failure->requested_input_tokens ? json_integer((json_int_t)failure->requested_input_tokens)
                                        : json_null(),
        "response_id", response_id, "turn_id", turn_id);
}

json_t *
snag_app_turn_completed_data(const char *turn_id, const char *response_id, const char *item_id)
{
    return json_pack("{s:s,s:s,s:s}", "final_item_id", item_id, "final_response_id", response_id,
        "turn_id", turn_id);
}

json_t *
snag_app_steering_added_data(const char *turn_id, const char *steering_id, const char *text)
{
    return json_pack("{s:s,s:s,s:s}", "steering_id", steering_id, "text", text, "turn_id", turn_id);
}

json_t *
snag_app_response_interrupted_data(const char *turn_id, const char *response_id, unsigned int cycle,
    const char *origin, const char *reason, json_t *partial_public)
{
    return json_pack("{s:I,s:s,s:o,s:s,s:s,s:s}", "cycle", (json_int_t)cycle, "origin", origin,
        "partial_public", partial_public ? partial_public : json_array(), "reason", reason,
        "response_id", response_id, "turn_id", turn_id);
}

json_t *
snag_app_turn_failed_data(const char *turn_id, const char *class_name, const char *message)
{
    return json_pack("{s:s,s:s,s:s}", "class", class_name, "message", message, "turn_id", turn_id);
}

int
snag_app_tool_output(void *opaque, const char *handle, unsigned int stream, uint64_t offset,
    const void *bytes, size_t len, char *error, size_t error_size)
{
    struct app_state *app = opaque;
    char detail[256] = {0};
    bool utf8 = snag_utf8_valid(bytes, len, true);
    json_t *event;
    int rc = -1;
    struct snag_buf encoded = {.max = 32768u};
    if (!utf8 && snag_base64_append(&encoded, bytes, len) < 0) goto out;
    if (app->output_cache.valid && !strcmp(app->output_cache.handle, handle) &&
        app->output_cache.stream == stream)
        app->output_cache.valid = false;
    event = json_pack("{s:s,s:s,s:i,s:I,s:s,s:s%}", "turn_id", app->session.active_turn_id,
        "handle", handle, "stream", (int)stream, "offset", (json_int_t)offset, "encoding",
        utf8 ? "utf8" : "base64", "data", (const char *)(utf8 ? bytes : (const void *)encoded.data),
        utf8 ? len : encoded.len);
    if (!event) {
        errno = ENOMEM;
        goto out;
    }
    struct snag_process_state *process = snag_session_process(&app->session, handle);
    bool at_offset = process && stream < 2u && process->output_bytes[stream] == offset;
    rc = snag_app_commit_event(app, "process_output", event, detail, sizeof(detail));
    process = snag_session_process(&app->session, handle);
    /* Presentation follows durable admission. A failed display must not cause
     * the tools owner to resend an acknowledged chunk at its previous offset. */
    if (rc < 0 && at_offset && process && len && len <= UINT64_MAX - offset &&
        process->output_bytes[stream] == offset + len)
        rc = 0;
out:;
    int saved = errno;
    snag_buf_free(&encoded);
    if (rc < 0)
        return snag_fail(error, error_size, saved, "command output journal failed: %s",
            detail[0] ? detail : strerror(saved));
    return rc;
}

struct process_read_range {
    const char *handle;
    unsigned int stream;
    uint64_t from, to, seen;
    struct snag_buf *out;
};

static int
read_process_chunk(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct process_read_range *read = opaque;
    uint64_t stream, offset;
    int rc = -1;
    (void)state;
    (void)seq;
    (void)error;
    (void)error_size;
    if (strcmp(type, "process_output") || !snag_json_string(data, "handle") ||
        strcmp(snag_json_string(data, "handle"), read->handle))
        return 0;
    if (snag_json_integer_u64(data, "stream", &stream) < 0 ||
        snag_json_integer_u64(data, "offset", &offset) < 0)
        return -1;
    if (stream != read->stream) return 0;
    struct snag_buf bytes = {.max = 16384u};
    if (snag_process_output_decode(data, &bytes) < 0 || offset > UINT64_MAX - bytes.len) goto out;
    uint64_t end = offset + bytes.len;
    uint64_t from = offset > read->from ? offset : read->from;
    uint64_t to = end < read->to ? end : read->to;
    if (from < to) {
        if (from != read->from + read->seen) goto out;
        read->seen += to - from;
        uint64_t ranges[4] = {read->from, read->to, read->to, read->to};
        if (read->to - read->from > read->out->max) {
            ranges[1] = read->from + read->out->max / 2u;
            ranges[2] = read->to - (read->out->max - read->out->max / 2u);
        }
        for (unsigned int i = 0u; i < 4u; i += 2u) {
            uint64_t a = from > ranges[i] ? from : ranges[i];
            uint64_t b = to < ranges[i + 1u] ? to : ranges[i + 1u];
            if (a < b &&
                snag_buf_append(read->out, bytes.data + (size_t)(a - offset), (size_t)(b - a)) < 0)
                goto out;
        }
    }
    rc = 0;
out:
    snag_buf_free(&bytes);
    return rc;
}

int
snag_app_tool_read(void *opaque, const char *handle, unsigned int stream, uint64_t from,
    uint64_t to, struct snag_buf *out)
{
    struct app_state *app = opaque;
    struct snag_process_state *process = snag_session_process(&app->session, handle);
    struct process_read_range read = {
        .handle = handle, .stream = stream, .from = from, .to = to, .out = out};
    char error[256] = {0};
    if (!process || from > to ||
        snag_session_each_event_since(
            &app->session, process, read_process_chunk, &read, error, sizeof(error)) < 0)
        return -1;
    return read.seen == to - from ? 0 : -1;
}

struct process_output_scan {
    struct app_state *app;
    const char *handle;
    unsigned int stream;
    uint64_t from, retain, total;
    bool known, reverse;
    struct snag_buf *out;
};

static int
scan_process_output(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct process_output_scan *scan = opaque;
    const json_t *result = NULL, *ref = NULL;
    const char *handle;
    uint64_t stream, offset;
    (void)state;
    (void)seq;

    if (snag_app_context_cancelled(scan->app))
        return snag_fail(error, error_size, ECANCELED, "retained output scan cancelled");

    if (!strcmp(type, "tool_finished") || !strcmp(type, "process_closed"))
        result = json_object_get(data, "result");
    if (result) ref = json_object_get(result, "output_ref");
    if (ref && (handle = snag_json_string(ref, "handle")) && !strcmp(handle, scan->handle)) {
        uint64_t end;
        scan->known = true;
        if (snag_json_integer_u64(ref, scan->stream ? "stderr_end" : "stdout_end", &end) < 0)
            return -1;
        if (end > scan->total) scan->total = end;
        if (scan->reverse && scan->from >= scan->total) return SNAG_JOURNAL_STOP_AFTER;
    }
    if (strcmp(type, "process_output") || !(handle = snag_json_string(data, "handle")) ||
        strcmp(handle, scan->handle))
        return 0;
    if (snag_json_integer_u64(data, "stream", &stream) < 0 ||
        snag_json_integer_u64(data, "offset", &offset) < 0)
        return -1;
    if (stream != scan->stream) return 0;
    struct snag_buf bytes = {.max = 16384u};
    int rc = -1;
    if (snag_process_output_decode(data, &bytes) < 0 || offset > UINT64_MAX - bytes.len) goto out;
    uint64_t end = offset + bytes.len;
    scan->known = true;
    if (end > scan->total) scan->total = end;
    if (scan->reverse && scan->from >= scan->total) {
        rc = SNAG_JOURNAL_STOP_AFTER;
        goto out;
    }
    uint64_t window_end =
        scan->retain > UINT64_MAX - scan->from ? UINT64_MAX : scan->from + scan->retain;
    if (window_end > scan->total) window_end = scan->total;
    if (scan->retain && scan->from < end && offset < window_end) {
        uint64_t from = offset > scan->from ? offset : scan->from;
        uint64_t to = end < window_end ? end : window_end;
        if (scan->reverse) {
            if (to != window_end - scan->out->len) {
                (void)snag_fail(
                    error, error_size, EINVAL, "retained output range is not contiguous");
                goto out;
            }
            size_t wanted = (size_t)(window_end - scan->from);
            if (snag_buf_reserve(scan->out, wanted - scan->out->len) < 0) goto out;
            memcpy(scan->out->data + (size_t)(from - scan->from),
                bytes.data + (size_t)(from - offset), (size_t)(to - from));
            scan->out->len += (size_t)(to - from);
            if (scan->out->len == wanted) {
                rc = SNAG_JOURNAL_STOP_AFTER;
                goto out;
            }
        } else {
            if (from != scan->from + scan->out->len) {
                (void)snag_fail(
                    error, error_size, EINVAL, "retained output range is not contiguous");
                goto out;
            }
            if (snag_buf_append(
                    scan->out, bytes.data + (size_t)(from - offset), (size_t)(to - from)) < 0)
                goto out;
        }
    }
    rc = 0;
out:
    snag_buf_free(&bytes);
    return rc;
}

#define APP_HISTORY_LIMIT_MAX 50u
#define APP_HISTORY_DETAIL_MAX 2048u

struct app_history_scan {
    struct app_state *app;
    const struct snag_wire_secrets *secrets;
    struct snag_buf body;
    json_t *filter;
    uint64_t first_seq, last_seq;
    size_t limit, detail_bytes, count, matched, scanned;
    bool budget_failed;
};

static char *
history_excerpt(const char *text, size_t limit)
{
    size_t len = text ? strlen(text) : 0u;
    bool clipped = len > limit;
    size_t use = clipped ? limit : len;
    while (use && !snag_utf8_valid((const unsigned char *)text, use, true)) --use;
    char *copy = malloc(use + (clipped ? 4u : 1u));
    if (!copy) return NULL;
    if (use) memcpy(copy, text, use);
    if (clipped)
        memcpy(copy + use, "...", 4u);
    else
        copy[use] = '\0';
    return copy;
}

static int
history_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct app_history_scan *scan = opaque;
    (void)state;
    if (snag_app_context_cancelled(scan->app))
        return snag_fail(error, error_size, ECANCELED, "history scan cancelled");
    if (seq <= scan->app->session.context_recovery_seq) return SNAG_JOURNAL_STOP_AFTER;
    if (scan->count == scan->limit) return 1;
    if (!scan->scanned++) scan->first_seq = seq;
    scan->last_seq = seq;
    if (snag_string_in(type, "response_failed turn_failed turn_recovery compaction_interrupted"))
        return 0;
    if (snag_string_in(type, "irc_event irc_event_v2")) {
        struct snag_irc_event event;
        if (snag_irc_event_record_read(type, data, &event) < 0) return -1;
        if (!snag_irc_event_model_visible(&event) || snag_irc_event_private_query(&event)) return 0;
    }
    if (scan->filter && !json_object_get(scan->filter, type)) return 0;
    ++scan->matched;
    char *encoded = snag_history_event_data(seq, type, data, scan->secrets, error, error_size);
    if (!encoded) return -1;
    char *detail = history_excerpt(encoded, scan->detail_bytes);
    free(encoded);
    if (!detail) return -1;
    struct snag_buf line = {.max = strlen(detail) + strlen(type) + 64u};
    int rc = snag_buf_printf(&line, "%llu %s %s\n", (unsigned long long)seq, type, detail);
    free(detail);
    if (rc < 0) goto out;
    if (line.len > scan->body.max - scan->body.len) {
        scan->budget_failed = !scan->count;
        rc = 1;
        goto out;
    }
    if ((rc = snag_buf_append(&scan->body, line.data, line.len)) == 0) ++scan->count;
out:
    snag_buf_free(&line);
    return rc;
}

int
snag_app_history_page(struct app_state *app, const struct snag_response_item *call,
    const struct snag_wire_secrets *secrets, json_t **result, char *error, size_t error_size)
{
    uint64_t before = 0u, limit = 20u, detail = 512u;
    struct app_history_scan scan = {.app = app, .secrets = secrets};
    struct snag_buf text = {.max = app->session.tool_output_bytes + 1u};
    int rc = -1;

    *result = NULL;
    if (!snag_json_arg_keys(
            call->arguments, "", "before_seq limit detail_bytes event_types", error, error_size) ||
        !snag_json_arg_uint(
            call->arguments, "before_seq", 0u, 1u, UINT64_MAX, &before, error, error_size) ||
        !snag_json_arg_uint(
            call->arguments, "limit", 20u, 1u, APP_HISTORY_LIMIT_MAX, &limit, error, error_size) ||
        !snag_json_arg_uint(call->arguments, "detail_bytes", 512u, 128u, APP_HISTORY_DETAIL_MAX,
            &detail, error, error_size))
        goto invalid;
    json_t *types = json_object_get(call->arguments, "event_types");
    if (types && !json_is_null(types)) {
        if (!json_is_array(types) || !json_array_size(types)) {
            snag_errorf(error, error_size, "event_types must be a nonempty string array");
            goto invalid;
        }
        scan.filter = json_object();
        if (!scan.filter) goto out;
        for (size_t i = 0u; i < json_array_size(types); ++i) {
            json_t *value = json_array_get(types, i);
            const char *name = json_string_value(value);
            if (!name || !name[0] || json_string_length(value) != strlen(name)) {
                snag_errorf(error, error_size, "event_types entries must be nonempty event names");
                goto invalid;
            }
            if (json_object_set_new(scan.filter, name, json_true()) < 0) goto out;
        }
    }
    scan.limit = (size_t)limit;
    scan.detail_bytes = (size_t)detail;
    scan.body.max =
        app->session.tool_output_bytes > 512u ? app->session.tool_output_bytes - 512u : 0u;
    uint64_t next_before = 0u;
    uint64_t floor = app->session.context_recovery_seq;
    if ((!floor || !before || before > floor + 1u) &&
        snag_session_each_event_reverse(&app->session, before, SNAG_JOURNAL_PAGE_BYTES,
            history_event, &scan, &next_before, error, error_size) < 0)
        goto out;
    if (floor && next_before <= floor + 1u) next_before = 0u;
    if (scan.budget_failed) {
        snag_errorf(error, error_size,
            "History output budget cannot fit one record. "
            "Reduce detail_bytes or increase the configured tool output budget.");
        goto invalid;
    }
    uint64_t latest = app->session.next_seq ? app->session.next_seq - 1u : 0u;
    if (snag_buf_printf(&text,
            "[session history id=%s latest_seq=%llu before_seq=%llu "
            "scanned=%zu scanned_from=%llu scanned_through=%llu "
            "matched=%zu returned=%zu order=newest-first scan_complete=%s next_before_seq=%llu]\n",
            app->session.id, (unsigned long long)latest, (unsigned long long)before, scan.scanned,
            (unsigned long long)scan.first_seq, (unsigned long long)scan.last_seq, scan.matched,
            scan.count, next_before ? "false" : "true", (unsigned long long)next_before) < 0 ||
        snag_buf_append(&text, scan.body.data, scan.body.len) < 0)
        goto out;
    if (snag_buf_terminate(&text) < 0) goto out;
    *result = snag_tool_result_terminal(true, (const char *)text.data);
    rc = *result ? 0 : -1;
    goto out;
invalid:
    *result = snag_tool_result_terminal(
        false, error[0] ? error : "Invalid read_session_history arguments.");
    rc = *result ? 0 : -1;
out:
    json_decref(scan.filter);
    snag_buf_free(&scan.body);
    snag_buf_free(&text);
    return rc;
}

struct app_goal_record {
    uint64_t created_seq, last_seq;
    char id[SNAG_ID_HEX_LEN + 1u];
    char parent[SNAG_ID_HEX_LEN + 1u];
    char replaced_by[SNAG_ID_HEX_LEN + 1u];
    char status[16];
    char *prompt;
    char *wait_for;
    bool locked;
};

struct app_goal_scan {
    struct app_goal_record records[APP_HISTORY_LIMIT_MAX];
    uint64_t before_seq, floor;
    size_t limit, count, total;
};

static struct app_goal_record *
goal_record_find(struct app_goal_scan *scan, const char *id)
{
    if (!id) return NULL;
    for (size_t i = 0u; i < scan->count; ++i)
        if (!strcmp(scan->records[i].id, id)) return &scan->records[i];
    return NULL;
}

static int
goal_record_add(struct app_goal_scan *scan, uint64_t seq, const char *id, const char *parent,
    const char *prompt, const char *status, bool locked, const char *wait_for)
{
    char *copy = history_excerpt(prompt, 512u);
    if (!copy) return -1;
    ++scan->total;
    if (scan->count == scan->limit) {
        free(scan->records[0].prompt);
        free(scan->records[0].wait_for);
        memmove(scan->records, scan->records + 1u, (scan->limit - 1u) * sizeof(scan->records[0]));
        --scan->count;
    }
    struct app_goal_record *record = &scan->records[scan->count++];
    memset(record, 0, sizeof(*record));
    record->created_seq = record->last_seq = seq;
    record->locked = locked;
    if (!snag_strcpy(record->id, sizeof(record->id), id) ||
        (parent && !snag_strcpy(record->parent, sizeof(record->parent), parent)) ||
        !snag_strcpy(record->status, sizeof(record->status), status)) {
        free(copy);
        --scan->count;
        return -1;
    }
    record->prompt = copy;
    if (wait_for && !(record->wait_for = history_excerpt(wait_for, 512u))) {
        free(record->prompt);
        --scan->count;
        return -1;
    }
    return 0;
}

static int
goal_list_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct app_goal_scan *scan = opaque;
    if (seq <= scan->floor) return 0;
    const char *id = snag_json_string(data, "goal_id");
    struct app_goal_record *record;
    (void)error;
    (void)error_size;

    if (!strcmp(type, "goal_started")) {
        if (!scan->before_seq || seq < scan->before_seq)
            return goal_record_add(
                scan, seq, id, NULL, snag_json_string(data, "prompt"), "active", false, NULL);
        return 0;
    }
    if (!strcmp(type, "goal_replaced")) {
        const char *new_id = snag_json_string(data, "new_goal_id");
        record = goal_record_find(scan, id);
        if (record) {
            (void)snag_strcpy(record->status, sizeof(record->status), "replaced");
            (void)snag_strcpy(record->replaced_by, sizeof(record->replaced_by), new_id);
            record->last_seq = seq;
        }
        if (!scan->before_seq || seq < scan->before_seq)
            return goal_record_add(scan, seq, new_id, id, snag_json_string(data, "prompt"),
                snag_goal_status_name(state->goal_status), state->goal_locked,
                state->goal_status == SNAG_GOAL_BLOCKED ? snag_goal_wait_for(state) : NULL);
        return 0;
    }
    if (strncmp(type, "goal_", 5u) || !(record = goal_record_find(scan, id))) return 0;
    record->last_seq = seq;
    if (!strcmp(type, "goal_reworded")) {
        char *copy = history_excerpt(snag_json_string(data, "prompt"), 512u);
        if (!copy) return -1;
        free(record->prompt);
        record->prompt = copy;
    } else if (!strcmp(type, "goal_lock_changed")) {
        record->locked = json_is_true(json_object_get(data, "locked"));
    } else if (!strcmp(type, "goal_paused")) {
        (void)snag_strcpy(record->status, sizeof(record->status), "paused");
    } else if (!strcmp(type, "goal_blocked")) {
        (void)snag_strcpy(record->status, sizeof(record->status), "blocked");
        free(record->wait_for);
        record->wait_for = history_excerpt(snag_goal_wait_for(state), 512u);
        if (!record->wait_for) return -1;
    } else if (!strcmp(type, "goal_resumed")) {
        (void)snag_strcpy(record->status, sizeof(record->status), "active");
    } else if (!strcmp(type, "goal_completed")) {
        (void)snag_strcpy(record->status, sizeof(record->status), "completed");
    } else if (!strcmp(type, "goal_cancelled")) {
        (void)snag_strcpy(record->status, sizeof(record->status), "cancelled");
    }
    return 0;
}

int
snag_app_goal_list(struct app_state *app, const struct snag_response_item *call, json_t **result,
    char *error, size_t error_size)
{
    uint64_t before = 0u, limit = 20u;
    struct app_goal_scan scan = {.floor = app->session.context_recovery_seq};
    struct snag_buf text = {.max = app->session.tool_output_bytes + 1u};
    struct snag_buf body = {.max = app->session.tool_output_bytes};
    int rc = -1;

    *result = NULL;
    if (!snag_json_arg_keys(call->arguments, "", "before_seq limit", error, error_size) ||
        !snag_json_arg_uint(
            call->arguments, "before_seq", 0u, 1u, UINT64_MAX, &before, error, error_size) ||
        !snag_json_arg_uint(
            call->arguments, "limit", 20u, 1u, APP_HISTORY_LIMIT_MAX, &limit, error, error_size))
        goto invalid;
    scan.before_seq = before;
    scan.limit = (size_t)limit;
    if (snag_session_each_event(&app->session, goal_list_event, &scan, error, error_size) < 0)
        goto out;
    size_t returned = 0u;
    uint64_t oldest_returned = 0u;
    for (size_t i = scan.count; i > 0u; --i) {
        struct app_goal_record *record = &scan.records[i - 1u];
        struct snag_buf entry = {.max = (record->prompt ? strlen(record->prompt) : 0u) +
                                        (record->wait_for ? strlen(record->wait_for) : 0u) + 416u};
        int entry_rc = snag_buf_printf(&entry,
            "created=%llu last=%llu id=%s status=%s locked=%s%s%s%s%s\nprompt: %s\n",
            (unsigned long long)record->created_seq, (unsigned long long)record->last_seq,
            record->id, record->status, record->locked ? "true" : "false",
            record->parent[0] ? " parent=" : "", record->parent,
            record->replaced_by[0] ? " replaced_by=" : "", record->replaced_by,
            record->prompt ? record->prompt : "");
        if (entry_rc == 0 && !strcmp(record->status, "blocked"))
            entry_rc = snag_buf_printf(&entry, "wait channel: %s\n",
                record->wait_for ? record->wait_for : "unspecified (older goal record)");
        if (entry_rc < 0) {
            snag_buf_free(&entry);
            goto out;
        }
        if (body.len > app->session.tool_output_bytes ||
            entry.len > app->session.tool_output_bytes - body.len ||
            body.len + entry.len + 512u > app->session.tool_output_bytes) {
            snag_buf_free(&entry);
            break;
        }
        if (snag_buf_append(&body, entry.data, entry.len) < 0) {
            snag_buf_free(&entry);
            goto out;
        }
        snag_buf_free(&entry);
        ++returned;
        oldest_returned = record->created_seq;
    }
    if (scan.count && !returned) {
        snag_errorf(error, error_size,
            "Goal output budget cannot fit one entry. "
            "Increase the configured tool output budget.");
        goto invalid;
    }
    uint64_t next_before = scan.total > returned ? oldest_returned : 0u;
    const json_t *last = snag_goal_find(&app->session, app->session.goal_id);
    bool visible = snag_goal_in_context_interval(&app->session, last);
    if (snag_buf_printf(&text,
            "[goals session=%s last_changed=%s status=%s matched=%zu returned=%zu "
            "order=newest-first "
            "next_before_seq=%llu]\n",
            app->session.id,
            visible && app->session.goal_id[0] ? app->session.goal_id : "none",
            snag_goal_status_name(visible ? snag_goals_status(&app->session) : SNAG_GOAL_NONE),
            scan.total, returned, (unsigned long long)next_before) < 0 ||
        snag_buf_append(&text, body.data, body.len) < 0)
        goto out;
    if (snag_buf_terminate(&text) < 0) goto out;
    *result = snag_tool_result_terminal(true, (const char *)text.data);
    rc = *result ? 0 : -1;
    goto out;
invalid:
    *result = snag_tool_result_terminal(false, error[0] ? error : "Invalid list_goals arguments.");
    rc = *result ? 0 : -1;
out:
    for (size_t i = 0u; i < scan.count; ++i) {
        free(scan.records[i].prompt);
        free(scan.records[i].wait_for);
    }
    snag_buf_free(&body);
    snag_buf_free(&text);
    return rc;
}

static int
load_output_window(struct app_state *app, const char *handle, unsigned int stream, uint64_t offset,
    size_t retain, struct snag_buf *out, uint64_t *total, char *error, size_t error_size)
{
    struct process_output_scan scan = {.app = app,
        .handle = handle,
        .stream = stream,
        .from = offset,
        .retain = retain,
        .out = out};
    struct snag_process_state *process = snag_session_process(&app->session, handle);
    if (error_size) error[0] = '\0';
    if (snag_app_context_cancelled(app))
        return snag_fail(error, error_size, ECANCELED, "retained output scan cancelled");
    /* Collection advances the process cursor; it cannot locate older bytes. */
    bool indexed = process && process->log_seq && offset >= process->collected_bytes[stream];
    if (process) {
        scan.total = process->output_bytes[stream];
        scan.known = true;
    }
    if (indexed) {
        if (snag_session_each_event_since(
                &app->session, process, scan_process_output, &scan, error, error_size) < 0)
            return -1;
    } else {
        scan.reverse = true;
        uint64_t before = 0u;
        do {
            if (snag_session_each_event_reverse(&app->session, before, SNAG_JOURNAL_PAGE_BYTES,
                    scan_process_output, &scan, &before, error, error_size) < 0)
                return -1;
        } while (before && (!scan.known || (offset < scan.total && out->len < scan.total - offset &&
                                               out->len < retain)));
    }
    if (!scan.known || offset > scan.total)
        return snag_fail(error, error_size, ENOENT,
            "No durable %s output exists for handle %s at offset %llu in this session.",
            stream ? "stderr" : "stdout", handle, (unsigned long long)offset);
    uint64_t wanted = scan.total - offset;
    if (wanted > retain) wanted = retain;
    if (out->len != wanted)
        return snag_fail(error, error_size, EINVAL, "retained output range has missing bytes");
    *total = scan.total;
    return 0;
}

int
snag_app_output_page(struct app_state *app, const struct snag_response_item *call, json_t **result,
    char *error, size_t error_size)
{
    const char *handle = NULL, *stream_name = NULL;
    uint64_t offset = 0u;
    struct snag_execution_config execution = snag_app_execution_config(app);
    struct snag_output_limit limit;
    uint32_t applied;
    unsigned int stream;
    size_t retain, raw_limit, available, use;
    const unsigned char *bytes;
    uint64_t total;
    bool cached = false;
    struct snag_buf direct = {0}, encoded = {.max = SNAG_CONFIG_TOKEN_LIMIT_MAX};
    char header[256];

    *result = NULL;
    if (snag_app_context_cancelled(app))
        return snag_fail(error, error_size, ECANCELED, "retained output read cancelled");
    if (!snag_json_arg_keys(
            call->arguments, "handle stream",
            "offset max_output_bytes max_output_tokens max_output_approx_tokens",
            error, error_size) ||
        !snag_json_arg_text(call->arguments, "handle", SNAG_ID_HEX_LEN, SNAG_ID_HEX_LEN, false,
            &handle, error, error_size) ||
        !snag_json_arg_text(
            call->arguments, "stream", 6u, 6u, false, &stream_name, error, error_size) ||
        !snag_json_arg_uint(
            call->arguments, "offset", 0u, 0u, UINT64_MAX, &offset, error, error_size) ||
        !snag_tools_output_limit(call->arguments, execution.tool_output_bytes,
            execution.token_calibration, &limit, error, error_size))
        goto invalid;
    if (!snag_hex_is_lower(handle, SNAG_ID_HEX_LEN) ||
        (strcmp(stream_name, "stdout") && strcmp(stream_name, "stderr"))) {
        (void)snag_errorf(error, error_size,
            "handle must be 32 lowercase hex characters and stream must be stdout or stderr");
        goto invalid;
    }
    stream = strcmp(stream_name, "stderr") == 0;
    if (!strcmp(limit.key, "max_output_bytes") &&
        json_is_integer(json_object_get(call->arguments, limit.key)) &&
        limit.requested_bytes < 512u) {
        (void)snag_errorf(error, error_size, "max_output_bytes must be at least 512");
        goto invalid;
    }
    applied = limit.bytes;
    raw_limit = applied > sizeof(header) ? (applied - sizeof(header)) * 3u / 4u : 1u;
    retain = app->session.output_cache_bytes ? app->session.output_cache_bytes : raw_limit;

    uint64_t cache_end = app->output_cache.data.len > UINT64_MAX - app->output_cache.offset
                             ? UINT64_MAX
                             : app->output_cache.offset + app->output_cache.data.len;
    bool cache_contains =
        app->output_cache.valid && app->output_cache.stream == stream &&
        !strcmp(app->output_cache.handle, handle) && offset >= app->output_cache.offset &&
        (offset < cache_end || (offset == cache_end && offset == app->output_cache.total));
    if (!snag_session_process(&app->session, handle) && cache_contains) {
        size_t at = (size_t)(offset - app->output_cache.offset);
        bytes = app->output_cache.data.data ? app->output_cache.data.data + at
                                            : (const unsigned char *)"";
        available = app->output_cache.data.len - at;
        total = app->output_cache.total;
        cached = true;
    } else if (app->session.output_cache_bytes) {
        snag_buf_init(&direct, retain);
        if (load_output_window(
                app, handle, stream, offset, retain, &direct, &total, error, error_size) < 0)
            goto unavailable;
        snag_buf_free(&app->output_cache.data);
        app->output_cache.data = direct;
        memset(&direct, 0, sizeof(direct));
        memcpy(app->output_cache.handle, handle, SNAG_ID_HEX_LEN + 1u);
        app->output_cache.stream = stream;
        app->output_cache.offset = offset;
        app->output_cache.total = total;
        app->output_cache.valid = true;
        bytes =
            app->output_cache.data.data ? app->output_cache.data.data : (const unsigned char *)"";
        available = app->output_cache.data.len;
    } else {
        snag_buf_init(&direct, retain);
        if (load_output_window(
                app, handle, stream, offset, retain, &direct, &total, error, error_size) < 0)
            goto unavailable;
        bytes = direct.data ? direct.data : (const unsigned char *)"";
        available = direct.len;
    }
    use = available < raw_limit ? available : raw_limit;
    while (use && use > raw_limit - 4u && !snag_utf8_valid(bytes, use, true)) --use;
    bool utf8 = snag_utf8_valid(bytes, use, true);
    if (!utf8 && snag_base64_append(&encoded, bytes, use) < 0) goto fail;
    const char *payload = utf8 ? (const char *)bytes : (const char *)encoded.data;
    size_t payload_len = utf8 ? use : encoded.len;
    uint64_t next = offset + use;
    int n = snprintf(header, sizeof(header),
        "[tool output handle=%s stream=%s offset=%llu next_offset=%llu total_bytes=%llu eof=%s "
        "encoding=%s cache=%s]\n",
        handle, stream_name, (unsigned long long)offset, (unsigned long long)next,
        (unsigned long long)total, next >= total ? "true" : "false", utf8 ? "utf8" : "base64",
        cached                            ? "hit"
        : app->session.output_cache_bytes ? "fill"
                                          : "disabled");
    if (n < 0 || (size_t)n >= sizeof(header)) goto fail;
    struct snag_buf text = {.max = SNAG_MAX_EVENT_LINE};
    int rc = snag_tools_output_limit_notice(&text, &limit) < 0 ||
                     snag_buf_append(&text, header, (size_t)n) < 0 ||
                     snag_buf_append(&text, payload, payload_len) < 0 ||
                     snag_buf_terminate(&text) < 0
                 ? -1
                 : 0;
    if (rc == 0) *result = snag_tool_result_terminal(true, (const char *)text.data);
    if (rc == 0 && *result)
        rc = snag_json_set_new(*result, "max_output_tokens", json_integer(applied));
    snag_buf_free(&text);
    snag_buf_free(&direct);
    snag_buf_free(&encoded);
    if (rc < 0 || !*result) return -1;
    return 0;

unavailable:
    if (errno == ECANCELED) goto fail;
    if (!error[0])
        (void)snag_errorf(error, error_size, "Cannot read retained output: %s", strerror(errno));
invalid:
    *result =
        snag_tool_result_terminal(false, error[0] ? error : "Invalid read_tool_output arguments.");
    snag_buf_free(&direct);
    snag_buf_free(&encoded);
    return *result ? 0 : -1;
fail:
    snag_buf_free(&direct);
    snag_buf_free(&encoded);
    return -1;
}

/* Owner loss invalidates the OS handle, not the bytes already in the journal. */
int
snag_app_recovered_output(struct app_state *app, const char *handle, json_t *result)
{
    struct snag_process_state *process = snag_session_process(&app->session, handle);
    if (!process || json_object_get(result, "output_ref") ||
        strcmp(snag_json_string(result, "status"), "outcome_unknown"))
        return 0;
    struct snag_buf message = {.max = 32768u};
    int rc = -1;
    if (snag_buf_printf(&message,
            "Tool outcome is unknown: owner_lost. The old handle is invalid. "
            "Do not repeat ambiguous effects without inspecting current state. "
            "Captured output remains in %s/events.jsonl.\n",
            app->session.dir_path) < 0)
        goto out;
    const char *names[] = {"stdout", "stderr"};
    for (unsigned int stream = 0u; stream < 2u; ++stream) {
        struct snag_buf bytes = {.max = 6000u}, encoded = {.max = 8000u};
        uint64_t from = process->collected_bytes[stream], to = process->output_bytes[stream];
        if (snag_app_tool_read(app, handle, stream, from, to, &bytes) < 0) {
            snag_buf_free(&bytes);
            goto out;
        }
        bool utf8 = snag_utf8_valid(bytes.data, bytes.len, true);
        int erc = utf8 ? snag_buf_append(&encoded, bytes.data, bytes.len)
                       : snag_base64_append(&encoded, bytes.data, bytes.len);
        if (erc == 0)
            erc = snag_json_set_new(result, names[stream],
                json_pack("{s:I,s:s,s:I,s:s%,s:I}", "discarded_bytes",
                    (json_int_t)(to - from - bytes.len), "encoding", utf8 ? "utf8" : "base64",
                    "original_bytes", (json_int_t)(to - from), "retained",
                    encoded.len ? (char *)encoded.data : "", encoded.len, "retained_bytes",
                    (json_int_t)bytes.len));
        if (erc == 0 && encoded.len)
            erc = snag_buf_printf(&message, "\n%s%s:\n%.*s\n", names[stream],
                utf8 ? "" : " (base64)", (int)encoded.len, (char *)encoded.data);
        if (erc == 0 && to - from > bytes.len)
            erc = snag_buf_printf(&message,
                "[%llu bytes omitted between the retained head and tail]\n",
                (unsigned long long)(to - from - bytes.len));
        snag_buf_free(&bytes);
        snag_buf_free(&encoded);
        if (erc < 0) goto out;
    }
    if (snag_json_set_new(result, "model_text", json_stringn((char *)message.data, message.len)) <
            0 ||
        snag_json_set_new(result, "max_output_tokens", json_integer(16000)) < 0 ||
        snag_json_set_new(result, "output_ref",
            json_pack("{s:s,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:b,s:I,s:I}", "handle", handle,
                "stdout_start", (json_int_t)process->collected_bytes[0], "stdout_end",
                (json_int_t)process->output_bytes[0], "stderr_start",
                (json_int_t)process->collected_bytes[1], "stderr_end",
                (json_int_t)process->output_bytes[1], "stdin_accepted",
                (json_int_t)process->input_accepted, "stdin_written",
                (json_int_t)process->input_written, "stdin_pending",
                (json_int_t)process->input_pending, "stdin_open", 0, "log_start",
                (json_int_t)process->log_offset, "log_end", (json_int_t)app->session.log_end)) < 0)
        goto out;
    rc = 0;
out:
    snag_buf_free(&message);
    return rc;
}
