/* SPDX-License-Identifier: GPL-2.0-only */
#include "irc.h"
#include "json.h"

#include <errno.h>
#include <string.h>

json_t *
snag_irc_conversation_route(const struct snag_irc_conversation_target *target)
{
    if (target->kind == SNAG_IRC_QUERY || target->kind == SNAG_IRC_CONNECTION_EVENTS) {
        return json_pack("{s:s,s:s,s:I,s:s,s:s}", "connection", target->connection,
            "conversation", target->conversation, "generation", (json_int_t)target->generation,
            "identity", target->identity == SNAG_IRC_OPERATOR ? "operator" : "agent",
            target->kind == SNAG_IRC_QUERY ? "peer" : "endpoint",
            target->kind == SNAG_IRC_QUERY ? target->peer : target->endpoint);
    }
    if (target->kind != SNAG_IRC_CHANNEL) { errno = EINVAL; return NULL; }
    return json_pack("{s:s,s:s,s:I,s:s,s:s,s:s,s:s,s:i}", "connection", target->connection,
        "conversation", target->conversation, "generation", (json_int_t)target->generation,
        "identity", target->identity == SNAG_IRC_OPERATOR ? "operator" : "agent",
        "room", target->room, "membership", target->membership, "endpoint", target->endpoint,
        "casemapping", (int)target->casemapping);
}

static int
query_route_read(const json_t *route, struct snag_irc_query_target *target)
{
    const char *connection = snag_json_bounded_string(
        json_object_get(route, "connection"), SNAG_ID_HEX_LEN);
    const char *conversation = snag_json_bounded_string(
        json_object_get(route, "conversation"), SNAG_ID_HEX_LEN);
    const char *identity = snag_json_bounded_string(json_object_get(route, "identity"), 8u);
    const char *peer = snag_json_bounded_string(json_object_get(route, "peer"),
        SNAG_CONFIG_IRC_NICK_MAX);
    uint64_t generation;
    if (!snag_json_exact_keys(route, "connection conversation generation identity peer") ||
        !connection || !snag_hex_is_lower(connection, SNAG_ID_HEX_LEN) ||
        !conversation || !snag_hex_is_lower(conversation, SNAG_ID_HEX_LEN) ||
        !identity || (strcmp(identity, "operator") && strcmp(identity, "agent")) ||
        !peer || !snag_text_valid(peer, 1u, SNAG_CONFIG_IRC_NICK_MAX) ||
        snag_json_integer_u64(route, "generation", &generation) < 0 || !generation)
        return snag_errno(EINVAL);
    *target = (struct snag_irc_query_target){.generation = generation,
        .identity = !strcmp(identity, "operator") ? SNAG_IRC_OPERATOR : SNAG_IRC_AGENT};
    (void)snag_strcpy(target->connection, sizeof(target->connection), connection);
    (void)snag_strcpy(target->conversation, sizeof(target->conversation), conversation);
    (void)snag_strcpy(target->peer, sizeof(target->peer), peer);
    return 0;
}

const char *
snag_irc_conversation_name(const json_t *route)
{
    const char *room = snag_json_string(route, "room");
    const char *peer = snag_json_string(route, "peer");
    return room ? room : peer ? peer : snag_json_string(route, "endpoint");
}

int
snag_irc_conversation_read(const json_t *route, struct snag_irc_conversation_target *target)
{
    struct snag_irc_query_target query;
    if (query_route_read(route, &query) == 0) {
        *target = (struct snag_irc_conversation_target){.kind = SNAG_IRC_QUERY,
            .generation = query.generation, .identity = query.identity};
        memcpy(target->connection, query.connection, sizeof(target->connection));
        memcpy(target->conversation, query.conversation, sizeof(target->conversation));
        memcpy(target->peer, query.peer, sizeof(target->peer));
        return 0;
    }
    const char *connection = snag_json_bounded_string(
        json_object_get(route, "connection"), SNAG_ID_HEX_LEN);
    const char *conversation = snag_json_bounded_string(
        json_object_get(route, "conversation"), SNAG_ID_HEX_LEN);
    const char *membership = snag_json_bounded_string(
        json_object_get(route, "membership"), SNAG_ID_HEX_LEN);
    const char *identity = snag_json_bounded_string(json_object_get(route, "identity"), 8u);
    const char *room = snag_json_bounded_string(json_object_get(route, "room"),
        SNAG_CONFIG_IRC_ROOM_MAX + 1u);
    const char *endpoint = snag_json_bounded_string(json_object_get(route, "endpoint"),
        SNAG_CONFIG_IRC_ENDPOINT_MAX);
    bool channel = json_object_get(route, "room") != NULL;
    uint64_t generation, casemapping = SNAG_IRC_CASE_UNKNOWN;
    if (!snag_json_exact_keys(route, channel ?
        "connection conversation generation identity room membership endpoint casemapping" :
        "connection conversation generation identity endpoint") ||
        !connection || !snag_hex_is_lower(connection, SNAG_ID_HEX_LEN) ||
        !conversation || !snag_hex_is_lower(conversation, SNAG_ID_HEX_LEN) ||
        (channel && (!membership || !snag_hex_is_lower(membership, SNAG_ID_HEX_LEN))) ||
        !identity || (strcmp(identity, "operator") && strcmp(identity, "agent")) ||
        (channel && (!room || !snag_text_valid(room, 1u, SNAG_CONFIG_IRC_ROOM_MAX + 1u) ||
        strcspn(room, " \t\r\n") != strlen(room))) ||
        !endpoint || !snag_text_valid(endpoint, 1u, SNAG_CONFIG_IRC_ENDPOINT_MAX) ||
        strcspn(endpoint, " \t\r\n") != strlen(endpoint) ||
        (channel && (snag_json_integer_u64(route, "casemapping", &casemapping) < 0 ||
        casemapping > SNAG_IRC_CASE_UNKNOWN)) ||
        snag_json_integer_u64(route, "generation", &generation) < 0 || !generation)
        return snag_errno(EINVAL);
    *target = (struct snag_irc_conversation_target){
        .kind = channel ? SNAG_IRC_CHANNEL : SNAG_IRC_CONNECTION_EVENTS,
        .generation = generation, .casemapping = (enum snag_irc_casemapping)casemapping,
        .identity = !strcmp(identity, "operator") ? SNAG_IRC_OPERATOR : SNAG_IRC_AGENT};
    (void)snag_strcpy(target->connection, sizeof(target->connection), connection);
    (void)snag_strcpy(target->conversation, sizeof(target->conversation), conversation);
    (void)snag_strcpy(target->membership, sizeof(target->membership), membership);
    (void)snag_strcpy(target->room, sizeof(target->room), room);
    (void)snag_strcpy(target->endpoint, sizeof(target->endpoint), endpoint);
    return 0;
}

void
snag_irc_capture_scopes(
    const struct snag_irc_destinations *destinations, struct snag_irc_scopes *out)
{
    memset(out, 0, sizeof(*out));
    for (size_t i = 0u; destinations && i < destinations->count; ++i) {
        const struct snag_irc_destination *item = &destinations->items[i];
        struct snag_irc_scope *scope = &out->items[out->count++];
        scope->target.destination = item->target.id;
        scope->target.generation = item->generation;
        memcpy(scope->target.connection, item->connection, sizeof(scope->target.connection));
        memcpy(scope->endpoint, item->endpoint, sizeof(scope->endpoint));
        memcpy(scope->room, item->room, sizeof(scope->room));
        memcpy(scope->casemapping, item->casemapping, sizeof(scope->casemapping));
        memcpy(scope->chantypes, item->chantypes, sizeof(scope->chantypes));
    }
}

unsigned char
snag_irc_name_fold(enum snag_irc_casemapping mapping, unsigned char c)
{
    if (mapping == SNAG_IRC_CASE_UNKNOWN) return c;
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (mapping != SNAG_IRC_ASCII) {
        if (c >= '[' && c <= ']') c += '{' - '[';
        if (mapping == SNAG_IRC_RFC1459 && c == '^') c = '~';
    }
    return c;
}

bool
snag_irc_name_equal(enum snag_irc_casemapping mapping, const char *a, const char *b)
{
    for (;; ++a, ++b) {
        unsigned char ac = snag_irc_name_fold(mapping, (unsigned char)*a);
        unsigned char bc = snag_irc_name_fold(mapping, (unsigned char)*b);
        if (ac != bc) return false;
        if (!ac) return true;
    }
}

bool
snag_irc_name_mentioned(enum snag_irc_casemapping mapping, const char *text, const char *nick)
{
    size_t len = strlen(nick);
    if (!len) return false;
    for (size_t i = 0u; text[i]; ++i) {
        if (i && ((unsigned char)text[i - 1u] >= 0x80u ||
                     snag_irc_nick_char((unsigned char)text[i - 1u])))
            continue;
        size_t j = 0u;
        while (j < len && text[i + j] &&
               snag_irc_name_fold(mapping, (unsigned char)text[i + j]) ==
                   snag_irc_name_fold(mapping, (unsigned char)nick[j]))
            ++j;
        if (j == len && (unsigned char)text[i + len] < 0x80u &&
            !snag_irc_nick_char((unsigned char)text[i + len]))
            return true;
    }
    return false;
}

json_t *
snag_irc_completion_names(const json_t *catalog, const struct snag_irc_conversation_target *target,
    enum snag_irc_casemapping *mapping)
{
    *mapping = SNAG_IRC_CASE_UNKNOWN;
    const json_t *connection = json_object_get(catalog, target->connection);
    uint64_t generation;
    if ((unsigned int)target->identity > SNAG_IRC_AGENT ||
        snag_json_integer_u64(connection, "generation", &generation) < 0 ||
        generation != target->generation)
        return json_array();
    const json_t *value =
        json_array_get(json_object_get(connection, "casemapping"), target->identity);
    if (json_is_integer(value) && json_integer_value(value) >= SNAG_IRC_RFC1459 &&
        json_integer_value(value) <= SNAG_IRC_CASE_UNKNOWN)
        *mapping = (enum snag_irc_casemapping)json_integer_value(value);
    if (target->kind == SNAG_IRC_QUERY) {
        const char *nick = snag_json_bounded_string(
            json_object_get(connection, target->identity == SNAG_IRC_AGENT ? "agent" : "operator"),
            SNAG_CONFIG_IRC_NICK_MAX);
        if (!nick || !*nick) return json_array();
        return snag_irc_name_equal(*mapping, target->peer, nick)
                   ? json_pack("[s]", target->peer)
                   : json_pack("[s,s]", target->peer, nick);
    }
    const json_t *channel =
        json_object_get(json_object_get(connection, "channels"), target->conversation);
    const char *membership = snag_json_string(channel, "membership");
    json_t *names = json_object_get(channel, "names");
    return target->kind == SNAG_IRC_CHANNEL && membership &&
                   !strcmp(membership, target->membership) && json_is_array(names)
               ? json_incref(names)
               : json_array();
}

const char *
snag_irc_kind_name(enum snag_irc_event_kind kind)
{
    static const char *const names[] = {"connected", "disconnected", "join", "part", "quit", "nick",
        "message", "notice", "topic", "mode", "history_ready"};

    return (unsigned int)kind < sizeof(names) / sizeof(names[0]) ? names[kind] : "unknown";
}

static const char *const identities[] = {"operator", "agent"};
static const char *const conversations[] = {"connection", "channel", "query"};
static const char *const directions[] = {"incoming", "outgoing"};
static const char *const deliveries[] = {
    "none", "pending", "written", "acknowledged", "failed", "uncertain"};

static json_t *
route_data(const struct snag_irc_event_route *route)
{
    if ((unsigned int)route->identity > SNAG_IRC_AGENT ||
        (unsigned int)route->kind > SNAG_IRC_QUERY ||
        (unsigned int)route->direction > SNAG_IRC_OUTGOING ||
        (unsigned int)route->delivery > SNAG_IRC_UNCERTAIN || route->generation > INT64_MAX) {
        errno = EINVAL;
        return NULL;
    }
    json_t *data = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:I,s:b}", "connection_id",
        route->connection, "conversation_id", route->conversation, "identity",
        identities[route->identity], "conversation_kind", conversations[route->kind], "peer",
        route->peer, "target", route->target, "direction", directions[route->direction], "send_id",
        route->send, "state", deliveries[route->delivery], "source_message_id", route->source,
        "generation", (json_int_t)route->generation, "action", route->action);
    if (route->revised && snag_json_set_new(data, "revised", json_true()) < 0) {
        json_decref(data);
        return NULL;
    }
    if (route->membership[0] &&
        (snag_json_set_new(data, "membership", json_string(route->membership)) < 0 ||
            snag_json_set_new(data, "joined", json_boolean(route->joined)) < 0 ||
            snag_json_set_new(data, "rejoin", json_boolean(route->rejoin)) < 0)) {
        json_decref(data);
        return NULL;
    }
    return data;
}

json_t *
snag_irc_event_data(const struct snag_irc_event *event)
{
    json_t *data = json_pack("{s:s,s:b,s:s,s:b,s:s,s:b,s:s,s:s,s:I,s:s,s:I,s:b}", "endpoint",
        event->endpoint, "historical", event->historical, "kind", snag_irc_kind_name(event->kind),
        "local", event->local, "nick", event->nick, "op", event->op, "room", event->room, "text",
        event->text, "timestamp_ms", (json_int_t)event->timestamp_ms, "stream", event->stream,
        "sequence", (json_int_t)event->sequence, "input", event->input);
    if (event->echo_expected && snag_json_set_new(data, "echo_expected", json_true()) < 0) {
        json_decref(data);
        return NULL;
    }
    if (event->classified &&
        (snag_json_set_new(data, "urgent", json_boolean(event->urgent)) < 0 ||
            snag_json_set_new(data, "reply", json_boolean(event->reply)) < 0)) {
        json_decref(data);
        return NULL;
    }
    if (event->routed && snag_json_set_new(data, "routing", route_data(&event->route)) < 0) {
        json_decref(data);
        return NULL;
    }
    if (event->reply_captured &&
        snag_json_set_new(data, "reply_to",
            event->reply_conversation[0]
                ? json_pack("{s:s,s:s}", "conversation_id", event->reply_conversation, "membership",
                      event->reply_membership)
                : json_null()) < 0) {
        json_decref(data);
        return NULL;
    }
    return data;
}

static bool
event_field(const json_t *data, const char *key, char *out, size_t size)
{
    const char *value = snag_json_string(data, key);
    size_t length = json_string_length(json_object_get(data, key));

    if (!value || strlen(value) != length || length >= size ||
        !snag_utf8_valid((const unsigned char *)value, length, true))
        return false;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p)
        if (*p < 0x20u || *p == 0x7fu) return false;
    return snag_strcpy(out, size, value);
}

static int
named_value(const json_t *data, const char *key, const char *const *names, size_t count)
{
    const char *value = snag_json_string(data, key);
    if (!value || strlen(value) != json_string_length(json_object_get(data, key))) return -1;
    for (size_t i = 0u; i < count; ++i)
        if (!strcmp(value, names[i])) return (int)i;
    return -1;
}

bool
snag_irc_prompt(const char *text)
{
    /* The admission batch is the prompt of an IRC-triggered turn: runtime
     * plumbing rather than text the operator submitted. Callers must not echo
     * it as a submission, and it carries no conversation-level formatting. */
    return text &&
           (!strncmp(text, "[IRC update id=", 15u) || !strncmp(text, "[IRC endpoint=", 14u));
}

bool
snag_irc_event_model_visible(const struct snag_irc_event *event)
{
    if (event->routed && event->route.kind == SNAG_IRC_CHANNEL && event->route.membership[0] &&
        (event->kind == SNAG_IRC_CONNECTED || event->kind == SNAG_IRC_DISCONNECTED))
        return false;
    return !event->routed || event->route.kind == SNAG_IRC_CHANNEL ||
           (event->route.kind == SNAG_IRC_QUERY && event->route.identity == SNAG_IRC_AGENT);
}

bool
snag_irc_stream_endpoint_valid(const char *endpoint)
{
    size_t len;
    size_t namespace_len;

    if (!endpoint) return false;
    len = strlen(endpoint);
    if (len <= SNAG_ID_HEX_LEN + 1u || len > SNAG_CONFIG_IRC_ENDPOINT_MAX)
        return false;
    namespace_len = len - SNAG_ID_HEX_LEN - 1u;
    if (endpoint[namespace_len] != '/' ||
        !snag_hex_is_lower(endpoint + namespace_len + 1u, SNAG_ID_HEX_LEN))
        return false;
    for (size_t i = 0u; i < namespace_len; ++i) {
        unsigned char c = (unsigned char)endpoint[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool
contact_label(const char *label, const char *end)
{
    if (label == end || *label == '-') return false;
    for (const char *p = label; p < end; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-'))
            return false;
    }
    return true;
}

bool
snag_irc_contact_labels(const char *endpoint, struct snag_irc_contact_labels *labels)
{
    static const char prefix[] = "contact.";
    if (!snag_irc_stream_endpoint_valid(endpoint) ||
        strncmp(endpoint, prefix, sizeof(prefix) - 1u))
        return false;
    const char *host = endpoint + sizeof(prefix) - 1u;
    const char *dot = strchr(host, '.');
    const char *slash = strchr(host, '/');
    if (!dot || dot >= slash || !contact_label(host, dot) || !contact_label(dot + 1u, slash))
        return false;
    size_t host_len = (size_t)(dot - host);
    size_t client_len = (size_t)(slash - dot - 1u);
    if (host_len == client_len && !memcmp(host, dot + 1u, host_len)) return false;
    if (labels) {
        *labels = (struct snag_irc_contact_labels){host, dot + 1u, slash + 1u,
            host_len, client_len};
    }
    return true;
}

bool
snag_irc_contact_endpoint(const char *endpoint)
{
    return (endpoint && !strncmp(endpoint, "contact/", 8u) &&
        snag_hex_is_lower(endpoint + 8u, SNAG_ID_HEX_LEN)) ||
        snag_irc_contact_labels(endpoint, NULL);
}

bool
snag_irc_event_private_query(const struct snag_irc_event *event)
{
    return event->routed && event->route.kind == SNAG_IRC_QUERY &&
        snag_irc_stream_endpoint_valid(event->endpoint);
}

bool
snag_irc_private_record(const char *type, const json_t *data)
{
    const json_t *route = json_object_get(data, "routing");
    return type && !strcmp(type, "irc_event_v2") &&
        snag_string_in(snag_json_string(route, "conversation_kind"), "query") &&
        snag_irc_stream_endpoint_valid(snag_json_string(data, "endpoint"));
}

static bool
private_command(const char *line)
{
    size_t verb = strcspn(line, " \t\r\n");
    return (verb == 6u && !strncmp(line, "/query", verb)) ||
        (verb == 4u && !strncmp(line, "/msg", verb)) ||
        (verb == 7u && !strncmp(line, "/notice", verb)) ||
        (verb == 3u && !strncmp(line, "/me", verb));
}

bool
snag_irc_private_input(const char *line, const struct snag_irc_conversation_target *target,
    bool supervised)
{
    if (target && target->kind == SNAG_IRC_QUERY &&
        (supervised || snag_irc_stream_endpoint_valid(target->endpoint)))
        return true;
    if (!supervised || !line) return false;
    line += strspn(line, " \t\r\n");
    if (private_command(line)) return true;
    size_t length = strlen(line);
    if (line[0] != '/' || !snag_command_chained(line, length)) return false;
    struct snag_command_line commands;
    bool found = snag_command_line_parse(line, length, '/', &commands) < 0;
    size_t offset = 0u;
    for (size_t i = 0u; !found && i < commands.count; ++i) {
        const char *part = (const char *)commands.parts.data + offset;
        found = private_command(part);
        offset += strlen(part) + 1u;
    }
    snag_buf_free(&commands.parts);
    return found;
}

bool
snag_irc_saved_query(const json_t *directory, struct snag_irc_conversation_target *target)
{
    if (target->kind != SNAG_IRC_QUERY || target->identity != SNAG_IRC_OPERATOR)
        return false;
    const json_t *connection = json_object_get(directory, target->connection);
    const json_t *entry = json_object_get(json_object_get(connection, "conversations"),
        target->conversation);
    struct snag_irc_event event;
    if (snag_irc_event_record_read("irc_event_v2", json_object_get(entry, "data"), &event) < 0 ||
        !snag_irc_event_private_query(&event) || event.route.identity != target->identity ||
        strcmp(event.route.connection, target->connection) ||
        strcmp(event.route.conversation, target->conversation) ||
        event.route.generation != target->generation || strcmp(event.route.peer, target->peer) ||
        (target->endpoint[0] && strcmp(event.endpoint, target->endpoint))) {
        return false;
    }
    return snag_strcpy(target->endpoint, sizeof(target->endpoint), event.endpoint);
}

static int
route_read(const json_t *data, struct snag_irc_event *event)
{
    struct snag_irc_event_route *route = &event->route;
    int identity = named_value(data, "identity", identities, 2u);
    int kind = named_value(data, "conversation_kind", conversations, 3u);
    int direction = named_value(data, "direction", directions, 2u);
    int delivery = named_value(data, "state", deliveries, 6u);
    bool membership = json_object_get(data, "membership") != NULL;
    const char *keys =
        membership
            ? "connection_id conversation_id generation identity conversation_kind peer target "
              "direction send_id state source_message_id action membership joined rejoin"
            : "connection_id conversation_id generation identity conversation_kind peer target "
              "direction send_id state source_message_id action";
    if (!snag_json_arg_keys(data, keys, "revised", NULL, 0u) || identity < 0 || kind < 0 ||
        direction < 0 || delivery < 0 ||
        !event_field(data, "connection_id", route->connection, sizeof(route->connection)) ||
        !snag_hex_is_lower(route->connection, SNAG_ID_HEX_LEN) ||
        !event_field(data, "conversation_id", route->conversation, sizeof(route->conversation)) ||
        !snag_hex_is_lower(route->conversation, SNAG_ID_HEX_LEN) ||
        snag_json_integer_u64(data, "generation", &route->generation) < 0 || !route->generation ||
        !event_field(data, "peer", route->peer, sizeof(route->peer)) ||
        !event_field(data, "target", route->target, sizeof(route->target)) ||
        !event_field(data, "source_message_id", route->source, sizeof(route->source)) ||
        !event_field(data, "send_id", route->send, sizeof(route->send)) ||
        !json_is_boolean(json_object_get(data, "action")))
        return -1;
    route->identity = (enum snag_irc_identity)identity;
    route->kind = (enum snag_irc_conversation_kind)kind;
    route->direction = (enum snag_irc_direction)direction;
    route->delivery = (enum snag_irc_delivery)delivery;
    route->action = json_is_true(json_object_get(data, "action"));
    route->revised = json_object_get(data, "revised") != NULL;
    if (route->revised && (!json_is_true(json_object_get(data, "revised")) ||
                              direction != SNAG_IRC_OUTGOING || delivery < SNAG_IRC_ACKNOWLEDGED))
        return -1;
    if (membership) {
        if (kind != SNAG_IRC_CHANNEL ||
            !event_field(data, "membership", route->membership, sizeof(route->membership)) ||
            !snag_hex_is_lower(route->membership, SNAG_ID_HEX_LEN) ||
            !json_is_boolean(json_object_get(data, "joined")) ||
            !json_is_boolean(json_object_get(data, "rejoin")))
            return -1;
        route->joined = json_is_true(json_object_get(data, "joined"));
        route->rejoin = json_is_true(json_object_get(data, "rejoin"));
        if ((event->kind == SNAG_IRC_CONNECTED || event->kind == SNAG_IRC_DISCONNECTED) &&
            (!event->local || event->historical ||
                (event->kind == SNAG_IRC_CONNECTED) != route->joined))
            return -1;
    }
    bool chat = event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE;
    bool sent_input =
        chat && event->local && !event->historical && event->input &&
        route->kind == SNAG_IRC_CHANNEL && route->identity == SNAG_IRC_OPERATOR &&
        route->direction == SNAG_IRC_OUTGOING &&
        (route->delivery == SNAG_IRC_WRITTEN || route->delivery == SNAG_IRC_ACKNOWLEDGED);
    if ((route->kind == SNAG_IRC_QUERY && (!route->peer[0] || event->room[0])) ||
        (route->kind != SNAG_IRC_QUERY && route->peer[0]) ||
        (route->kind == SNAG_IRC_CHANNEL &&
            (!event->room[0] || strcmp(route->target, event->room))) ||
        (route->kind == SNAG_IRC_CONNECTION_EVENTS &&
            (event->room[0] || event->kind == SNAG_IRC_MESSAGE)) ||
        (chat && !route->target[0]) || (route->action && event->kind != SNAG_IRC_MESSAGE) ||
        (route->direction == SNAG_IRC_INCOMING &&
            (route->delivery != SNAG_IRC_DELIVERY_NONE || route->send[0])) ||
        (route->direction == SNAG_IRC_OUTGOING &&
            (route->delivery == SNAG_IRC_DELIVERY_NONE ||
                !snag_hex_is_lower(route->send, SNAG_ID_HEX_LEN) ||
                (event->input && !sent_input))) ||
        (!snag_irc_event_model_visible(event) && (event->input || event->urgent || event->reply)) ||
        ((event->historical || event->kind != SNAG_IRC_MESSAGE ||
             (route->direction != SNAG_IRC_INCOMING && !sent_input)) &&
            (event->urgent || event->reply)) ||
        (event->reply && !event->urgent))
        return -1;
    return 0;
}

static int
event_read(const json_t *data, struct snag_irc_event *event, bool routed)
{
    const char *kind = snag_json_string(data, "kind");
    json_t *filled = NULL;

    memset(event, 0, sizeof(*event));
    event->routed = routed;
    /* Workspace-era journals recorded the room event without the stream
     * watermark, its sequence and the input flag; fill those defaults before
     * the current field validation runs. */
    if (!routed && !json_object_get(data, "stream") && !json_object_get(data, "sequence") &&
        !json_object_get(data, "input")) {
        filled = json_deep_copy(data);
        if (!filled || json_object_set_new(filled, "stream", json_string("")) < 0 ||
            json_object_set_new(filled, "sequence", json_integer(0)) < 0 ||
            json_object_set_new(filled, "input", json_false()) < 0) {
            json_decref(filled);
            return snag_errno(ENOMEM);
        }
        data = filled;
    }
    event->classified = json_object_get(data, "urgent") != NULL;
    event->urgent = json_is_true(json_object_get(data, "urgent"));
    event->reply = json_is_true(json_object_get(data, "reply"));
    const char *keys =
        routed
            ? event->classified
                  ? "endpoint historical kind local nick op room text timestamp_ms stream sequence "
                    "input urgent reply routing"
                  : "endpoint historical kind local nick op room text timestamp_ms stream sequence "
                    "input routing"
        : event->classified
            ? "endpoint historical kind local nick op room text timestamp_ms stream sequence "
              "input urgent reply"
            : "endpoint historical kind local nick op room text timestamp_ms stream sequence input";
    if (!snag_json_arg_keys(data, keys, routed ? "reply_to echo_expected" : "", NULL, 0u) ||
        !kind ||
        strlen(kind) != json_string_length(json_object_get(data, "kind")) ||
        (event->classified && (!json_is_boolean(json_object_get(data, "urgent")) ||
                                  !json_is_boolean(json_object_get(data, "reply")))) ||
        !event_field(data, "endpoint", event->endpoint, sizeof(event->endpoint)) ||
        !event->endpoint[0] || !event_field(data, "room", event->room, sizeof(event->room)) ||
        !event_field(data, "nick", event->nick, sizeof(event->nick)) ||
        !event_field(data, "text", event->text, sizeof(event->text)) ||
        !json_is_boolean(json_object_get(data, "historical")) ||
        !json_is_boolean(json_object_get(data, "local")) ||
        !json_is_boolean(json_object_get(data, "op")) ||
        snag_json_integer_u64(data, "timestamp_ms", &event->timestamp_ms) < 0 ||
        !event->timestamp_ms ||
        !event_field(data, "stream", event->stream, sizeof(event->stream)) ||
        (event->stream[0] && !snag_hex_is_lower(event->stream, SNAG_ID_HEX_LEN)) ||
        snag_json_integer_u64(data, "sequence", &event->sequence) < 0 ||
        (!!event->sequence != !!event->stream[0]) ||
        !json_is_boolean(json_object_get(data, "input")))
        goto invalid;
    for (unsigned int i = 0u; i <= (unsigned int)SNAG_IRC_HISTORY_READY; ++i) {
        if (strcmp(kind, snag_irc_kind_name((enum snag_irc_event_kind)i)) != 0) continue;
        event->kind = (enum snag_irc_event_kind)i;
        event->historical = json_is_true(json_object_get(data, "historical"));
        event->input = json_is_true(json_object_get(data, "input"));
        event->local = json_is_true(json_object_get(data, "local"));
        event->op = json_is_true(json_object_get(data, "op"));
        if (routed && route_read(json_object_get(data, "routing"), event) < 0) goto invalid;
        event->echo_expected = json_object_get(data, "echo_expected") != NULL;
        if (event->echo_expected &&
            (!json_is_true(json_object_get(data, "echo_expected")) || !event->local ||
                event->historical || !routed || event->route.kind != SNAG_IRC_CHANNEL ||
                event->route.direction != SNAG_IRC_OUTGOING ||
                (event->kind != SNAG_IRC_MESSAGE && event->kind != SNAG_IRC_NOTICE)))
            goto invalid;
        const json_t *reply = json_object_get(data, "reply_to");
        if (reply) {
            if (!event->classified || !event->reply || event->route.kind != SNAG_IRC_CHANNEL)
                goto invalid;
            event->reply_captured = true;
            if (!json_is_null(reply) &&
                (!snag_json_exact_keys(reply, "conversation_id membership") ||
                    !event_field(reply, "conversation_id", event->reply_conversation,
                        sizeof(event->reply_conversation)) ||
                    !snag_hex_is_lower(event->reply_conversation, SNAG_ID_HEX_LEN) ||
                    !event_field(reply, "membership", event->reply_membership,
                        sizeof(event->reply_membership)) ||
                    !snag_hex_is_lower(event->reply_membership, SNAG_ID_HEX_LEN)))
                goto invalid;
        }
        json_decref(filled);
        return 0;
    }
invalid:
    json_decref(filled);
    return snag_errno(EINVAL);
}

int
snag_irc_event_read(const json_t *data, struct snag_irc_event *event)
{
    return event_read(data, event, false);
}

const char *
snag_irc_event_record_type(const struct snag_irc_event *event)
{
    return event->routed ? "irc_event_v2" : "irc_event";
}

int
snag_irc_event_record_read(const char *type, const json_t *data, struct snag_irc_event *event)
{
    if (!type) return snag_errno(EINVAL);
    if (!strcmp(type, "irc_event")) return event_read(data, event, false);
    if (!strcmp(type, "irc_event_v2")) return event_read(data, event, true);
    return snag_errno(EINVAL);
}

int
snag_irc_event_payload_read(const json_t *data, struct snag_irc_event *event)
{
    return event_read(data, event, json_object_get(data, "routing") != NULL);
}

int
snag_irc_event_capture_reply(
    struct snag_irc_event *event, const json_t *directory, enum snag_irc_casemapping mapping)
{
    if (!event->routed || !event->reply || event->route.kind != SNAG_IRC_CHANNEL) return 0;
    event->reply_captured = true;
    event->reply_conversation[0] = event->reply_membership[0] = '\0';
    const json_t *connection = json_object_get(directory, event->route.connection);
    const char *id;
    json_t *item;
    json_object_foreach(json_object_get(connection, "conversations"), id, item)
    {
        (void)id;
        struct snag_irc_event candidate;
        if (snag_irc_event_record_read("irc_event_v2", json_object_get(item, "data"), &candidate) <
            0)
            return -1;
        if (candidate.route.kind != SNAG_IRC_CHANNEL ||
            candidate.route.identity != SNAG_IRC_AGENT || !candidate.route.joined ||
            !candidate.route.membership[0] ||
            candidate.route.generation != event->route.generation ||
            !snag_irc_name_equal(mapping, candidate.room, event->room))
            continue;
        memcpy(event->reply_conversation, candidate.route.conversation,
            sizeof(event->reply_conversation));
        memcpy(
            event->reply_membership, candidate.route.membership, sizeof(event->reply_membership));
        return 0;
    }
    return 0;
}

static bool
conversation_entry(const json_t *entry, uint64_t *seq, struct snag_irc_event *event)
{
    return snag_json_exact_keys(entry, "seq data") &&
           snag_json_integer_u64(entry, "seq", seq) == 0 && *seq &&
           snag_irc_event_record_read("irc_event_v2", json_object_get(entry, "data"), event) == 0;
}

bool
snag_irc_activity_item_valid(const json_t *item, uint64_t after, uint64_t next)
{
    uint64_t seq, time, received, incoming;
    return snag_json_exact_keys(item, "seq time received incoming") &&
           snag_json_integer_u64(item, "seq", &seq) == 0 && seq > after && seq < next &&
           snag_json_integer_u64(item, "time", &time) == 0 &&
           snag_json_integer_u64(item, "received", &received) == 0 &&
           snag_json_integer_u64(item, "incoming", &incoming) == 0 && incoming <= seq &&
           (received ? incoming > after && received <= incoming - after : !incoming);
}

bool
snag_irc_activity_valid(const json_t *activity, const json_t *directory, uint64_t next)
{
    uint64_t after;
    const json_t *items = json_object_get(activity, "items");
    if (!snag_json_exact_keys(activity, "after items") || !json_is_object(items) ||
        snag_json_integer_u64(activity, "after", &after) < 0 || after >= next ||
        !json_is_object(directory))
        return false;
    size_t found = 0u;
    uint64_t received = 0u;
    const char *connection, *conversation;
    const json_t *entry, *row;
    json_object_foreach((json_t *)directory, connection, entry)
    {
        (void)connection;
        json_object_foreach(json_object_get(entry, "conversations"), conversation, row)
        {
            const json_t *item = json_object_get(items, conversation);
            if (!item) continue;
            uint64_t seq;
            if (!snag_irc_activity_item_valid(item, after, next) ||
                snag_json_integer_u64(row, "seq", &seq) < 0 ||
                (uint64_t)json_integer_value(json_object_get(item, "seq")) > seq)
                return false;
            uint64_t count = (uint64_t)json_integer_value(json_object_get(item, "received"));
            if (count > next - 1u - after - received) return false;
            received += count;
            ++found;
        }
    }
    return found == json_object_size(items);
}

json_t *
snag_irc_activity_update(
    const json_t *activity, const struct snag_irc_event *event, uint64_t seq, uint64_t after)
{
    if (!seq || seq > INT64_MAX || after >= seq) {
        errno = EINVAL;
        return NULL;
    }
    if (activity && snag_json_integer_u64(activity, "after", &after) < 0) return NULL;
    bool message =
        !event->historical && (event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE);
    if (activity && !message) return json_incref((json_t *)activity);
    json_t *items = activity ? json_copy(json_object_get(activity, "items")) : json_object();
    json_t *result = NULL;
    if (!items) return NULL;
    if (message) {
        const json_t *previous = json_object_get(items, event->route.conversation);
        uint64_t received = 0u, incoming = 0u;
        if (previous) {
            if (!snag_irc_activity_item_valid(previous, after, seq)) {
                errno = EINVAL;
                goto out;
            }
            received = (uint64_t)json_integer_value(json_object_get(previous, "received"));
            incoming = (uint64_t)json_integer_value(json_object_get(previous, "incoming"));
        }
        if (!event->local && event->route.direction == SNAG_IRC_INCOMING) {
            ++received;
            incoming = seq;
        }
        json_t *item = json_pack("{s:I,s:I,s:I,s:I}", "seq", (json_int_t)seq, "time",
            (json_int_t)event->timestamp_ms, "received", (json_int_t)received, "incoming",
            (json_int_t)incoming);
        if (!item || json_object_set_new(items, event->route.conversation, item) < 0) goto out;
    }
    result = json_pack("{s:I,s:O}", "after", (json_int_t)after, "items", items);
out:
    json_decref(items);
    return result;
}

bool
snag_irc_conversations_valid(const json_t *state, uint64_t next_seq)
{
    if (!json_is_object(state) || !json_object_size(state)) return false;
    json_t *seen = json_object();
    const char *connection_id;
    const json_t *connection;
    bool valid = false;
    if (!seen) return false;
    json_object_foreach((json_t *)state, connection_id, connection)
    {
        uint64_t generation;
        char endpoint[SNAG_CONFIG_IRC_ENDPOINT_MAX + 1u];
        const json_t *status = json_object_get(connection, "connected");
        const json_t *items = json_object_get(connection, "conversations");
        if (!snag_hex_is_lower(connection_id, SNAG_ID_HEX_LEN) ||
            !snag_json_exact_keys(connection, "endpoint generation connected conversations") ||
            !event_field(connection, "endpoint", endpoint, sizeof(endpoint)) || !endpoint[0] ||
            snag_json_integer_u64(connection, "generation", &generation) < 0 || !generation ||
            !snag_json_exact_keys(status, "operator agent") || !json_is_object(items) ||
            !json_object_size(items))
            goto out;
        for (size_t i = 0u; i < 2u; ++i) {
            const json_t *value = json_object_get(status, identities[i]);
            if (!json_is_null(value) && !json_is_boolean(value)) goto out;
        }
        const char *id;
        const json_t *entry;
        json_object_foreach((json_t *)items, id, entry)
        {
            struct snag_irc_event event;
            uint64_t seq;
            if (!conversation_entry(entry, &seq, &event) || seq >= next_seq ||
                strcmp(id, event.route.conversation) ||
                strcmp(connection_id, event.route.connection) || strcmp(endpoint, event.endpoint) ||
                event.route.generation > generation || json_object_get(seen, id) ||
                json_object_set_new(seen, id, json_true()) < 0)
                goto out;
        }
    }
    valid = true;
out:
    json_decref(seen);
    return valid;
}

json_t *
snag_irc_conversations_update(const json_t *state, const json_t *data, uint64_t seq)
{
    struct snag_irc_event event;
    if (!seq || seq > INT64_MAX || (state && !json_is_object(state)) ||
        snag_irc_event_record_read("irc_event_v2", data, &event) < 0) {
        errno = EINVAL;
        return NULL;
    }
    const struct snag_irc_event_route *route = &event.route;
    const json_t *old = json_object_get(state, route->connection);
    const json_t *items = json_object_get(old, "conversations");
    const json_t *previous = json_object_get(items, route->conversation);
    uint64_t generation = 0u;
    const char *key;
    const json_t *value;
    /* A stable conversation belongs to exactly one connection and local role. */
    json_object_foreach((json_t *)state, key, value)
    {
        if (strcmp(key, route->connection) &&
            json_object_get(json_object_get(value, "conversations"), route->conversation))
            goto invalid;
    }
    if (old && (snag_json_integer_u64(old, "generation", &generation) < 0 ||
                   route->generation < generation || !snag_json_string(old, "endpoint") ||
                   strcmp(event.endpoint, snag_json_string(old, "endpoint"))))
        goto invalid;
    if (previous) {
        struct snag_irc_event prior;
        uint64_t prior_seq;
        if (!conversation_entry(previous, &prior_seq, &prior) || seq <= prior_seq ||
            route->identity != prior.route.identity || route->kind != prior.route.kind ||
            strcmp(event.room, prior.room))
            goto invalid;
        if (strcmp(route->peer, prior.route.peer) &&
            (event.kind != SNAG_IRC_NICK || route->generation != prior.route.generation ||
                route->direction != SNAG_IRC_INCOMING || strcmp(event.nick, prior.route.peer) ||
                strcmp(event.text, route->peer)))
            goto invalid;
    }

    json_t *result = state ? json_copy((json_t *)state) : json_object();
    json_t *connection = old ? json_copy((json_t *)old) : json_object();
    json_t *conversations = items ? json_copy((json_t *)items) : json_object();
    json_t *status = old && generation == route->generation
                         ? json_copy(json_object_get(old, "connected"))
                         : json_pack("{s:n,s:n}", "operator", "agent");
    json_t *entry = json_pack("{s:I,s:O}", "seq", (json_int_t)seq, "data", data);
    bool connected_event =
        route->kind == SNAG_IRC_CONNECTION_EVENTS &&
        (event.kind == SNAG_IRC_CONNECTED || event.kind == SNAG_IRC_DISCONNECTED);
    if (!result || !connection || !conversations || !status || !entry ||
        (connected_event && json_object_set_new(status, identities[route->identity],
                                json_boolean(event.kind == SNAG_IRC_CONNECTED)) < 0) ||
        json_object_set_new(connection, "endpoint", json_string(event.endpoint)) < 0 ||
        json_object_set_new(connection, "generation", json_integer(route->generation)) < 0 ||
        json_object_set(connection, "connected", status) < 0 ||
        json_object_set(conversations, route->conversation, entry) < 0 ||
        json_object_set(connection, "conversations", conversations) < 0 ||
        json_object_set(result, route->connection, connection) < 0) {
        json_decref(result);
        result = NULL;
        errno = ENOMEM;
    }
    json_decref(entry);
    json_decref(status);
    json_decref(conversations);
    json_decref(connection);
    return result;
invalid:
    errno = EINVAL;
    return NULL;
}

int
snag_irc_event_reference(struct snag_buf *out, const struct snag_irc_event *event)
{
    if (!snag_irc_event_model_visible(event)) return 0;
    if (!event->routed) {
        return snag_buf_printf(out,
            "[IRC update id=%s:%llu endpoint=%s room=%s event=%s sender=%s]\n", event->stream,
            (unsigned long long)event->sequence, event->endpoint, event->room,
            snag_irc_kind_name(event->kind), event->nick[0] ? event->nick : "server");
    }
    const struct snag_irc_event_route *route = &event->route;
    if ((unsigned int)route->identity > SNAG_IRC_AGENT ||
        (unsigned int)route->kind > SNAG_IRC_QUERY ||
        (unsigned int)route->direction > SNAG_IRC_OUTGOING ||
        (unsigned int)route->delivery > SNAG_IRC_UNCERTAIN)
        return snag_errno(EINVAL);
    return snag_buf_printf(out,
        "[IRC update id=%s:%llu endpoint=%s connection=%s "
        "generation=%llu identity=%s conversation=%s kind=%s peer=%s target=%s "
        "direction=%s event=%s sender=%s action=%s%s%s%s%s]\n",
        event->stream, (unsigned long long)event->sequence, event->endpoint, route->connection,
        (unsigned long long)route->generation, identities[route->identity], route->conversation,
        conversations[route->kind], route->peer, route->target, directions[route->direction],
        snag_irc_kind_name(event->kind), event->nick[0] ? event->nick : "server",
        route->action ? "true" : "false", route->direction == SNAG_IRC_OUTGOING ? " delivery=" : "",
        route->direction == SNAG_IRC_OUTGOING ? deliveries[route->delivery] : "",
        event->reply_captured
            ? event->reply_conversation[0] ? " reply_to=channel:" : " reply_to=unavailable"
            : "",
        event->reply_conversation);
}

int
snag_irc_event_projection(struct snag_buf *out, const struct snag_irc_event *event)
{
    if (!snag_irc_event_model_visible(event)) return 0;
    if (event->routed) {
        const struct snag_irc_event_route *route = &event->route;
        if ((unsigned int)route->identity > SNAG_IRC_AGENT ||
            (unsigned int)route->kind > SNAG_IRC_QUERY ||
            (unsigned int)route->direction > SNAG_IRC_OUTGOING ||
            (unsigned int)route->delivery > SNAG_IRC_UNCERTAIN)
            return snag_errno(EINVAL);
        return snag_buf_printf(out,
            "[IRC endpoint=%s connection=%s generation=%llu "
            "identity=%s conversation=%s kind=%s peer=%s target=%s direction=%s "
            "event=%s sender=%s action=%s historical=%s id=%s:%llu%s%s%s%s]\n%s\n",
            event->endpoint, route->connection, (unsigned long long)route->generation,
            identities[route->identity], route->conversation, conversations[route->kind],
            route->peer, route->target, directions[route->direction],
            snag_irc_kind_name(event->kind), event->nick[0] ? event->nick : "server",
            route->action ? "true" : "false", event->historical ? "true" : "false", event->stream,
            (unsigned long long)event->sequence,
            route->direction == SNAG_IRC_OUTGOING ? " delivery=" : "",
            route->direction == SNAG_IRC_OUTGOING ? deliveries[route->delivery] : "",
            event->reply_captured
                ? event->reply_conversation[0] ? " reply_to=channel:" : " reply_to=unavailable"
                : "",
            event->reply_conversation, event->text);
    }
    return snag_buf_printf(out,
        "[IRC endpoint=%s room=%s event=%s sender=%s operator=%s historical=%s id=%s:%llu]\n%s\n",
        event->endpoint, event->room, snag_irc_kind_name(event->kind),
        event->nick[0] ? event->nick : "server", event->op ? "true" : "false",
        event->historical ? "true" : "false", event->stream, (unsigned long long)event->sequence,
        event->text);
}
