/* SPDX-License-Identifier: GPL-2.0-only */
#include "session_view.h"
#include "irc.h"
#include "store.h"
#include "turn.h"
#include "vm_text.h"
#include "wire.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Same stalled-I/O bound as the terminal relay. Idle, complete connections
 * have no deadline; partial messages and unconsumed writes do. */
#define VIEW_STALL_MS 5000u
#define VIEW_HANDSHAKE_MS 15000u
/* Only fixed-width metadata is paged. Long goal text uses one field reply. */
#define VIEW_GOAL_PAGE_ROWS 64u

struct snag_view_local {
    pthread_mutex_t lock;
    struct snag_session_packet incoming[2];
    bool closed[2];
};

int
snag_view_channel_pair(struct snag_view_channel pair[2])
{
    snag_view_channel_init(&pair[0], -1);
    snag_view_channel_init(&pair[1], -1);
    struct snag_view_local *local = calloc(1u, sizeof(*local));
    if (!local) return -1;
    int error = pthread_mutex_init(&local->lock, NULL);
    if (error) {
        free(local);
        return snag_errno(error);
    }
    for (unsigned int i = 0u; i < 2u; ++i) {
        pair[i].local = local;
        pair[i].local_side = i;
        pair[i].verified = true;
    }
    return 0;
}

bool
snag_view_channel_opened(const struct snag_view_channel *channel)
{
    return channel->local || channel->fd >= 0;
}

static void
local_close(struct snag_view_channel *channel)
{
    struct snag_view_local *local = channel->local;
    if (!local) return;
    (void)pthread_mutex_lock(&local->lock);
    local->closed[channel->local_side] = true;
    memset(&local->incoming[channel->local_side], 0, sizeof(local->incoming[0]));
    bool finished = local->closed[1u - channel->local_side];
    (void)pthread_mutex_unlock(&local->lock);
    if (finished) {
        (void)pthread_mutex_destroy(&local->lock);
        free(local);
    }
}

static int
local_read(struct snag_view_channel *channel)
{
    struct snag_view_local *local = channel->local;
    (void)pthread_mutex_lock(&local->lock);
    struct snag_session_packet *packet = &local->incoming[channel->local_side];
    int rc = packet->used ? 1 : local->closed[1u - channel->local_side] ? -1 : 0;
    if (rc > 0) {
        channel->incoming = *packet;
        memset(packet, 0, sizeof(*packet));
    }
    (void)pthread_mutex_unlock(&local->lock);
    return rc < 0 ? snag_errno(ECONNRESET) : rc;
}

static int
local_write(struct snag_view_channel *channel)
{
    struct snag_view_local *local = channel->local;
    unsigned int peer = 1u - channel->local_side;
    (void)pthread_mutex_lock(&local->lock);
    struct snag_session_packet *packet = &local->incoming[peer];
    int rc = local->closed[peer] ? -1 : packet->used ? 0 : 1;
    if (rc > 0) {
        *packet = channel->outgoing;
        channel->outgoing.offset = channel->outgoing.used;
    }
    (void)pthread_mutex_unlock(&local->lock);
    return rc < 0 ? snag_errno(EPIPE) : rc;
}

static uint64_t
read_u64(const unsigned char *bytes)
{
    uint64_t n = 0u;
    for (unsigned int i = 0u; i < 8u; ++i) n |= (uint64_t)bytes[i] << (8u * i);
    return n;
}

static void
write_u64(unsigned char *bytes, uint64_t n)
{
    for (unsigned int i = 0u; i < 8u; ++i) bytes[i] = (unsigned char)(n >> (8u * i));
}

void
snag_view_channel_init(struct snag_view_channel *channel, int fd)
{
    *channel = (struct snag_view_channel){.fd = fd};
    snag_buf_init(&channel->input, SNAG_VIEW_MESSAGE_MAX);
    snag_buf_init(&channel->encoded, SNAG_VIEW_MESSAGE_MAX);
}

void
snag_view_channel_close(struct snag_view_channel *channel)
{
    local_close(channel);
    if (channel->fd >= 0) (void)close(channel->fd);
    if (channel->input.data) memset(channel->input.data, 0, channel->input.len);
    snag_buf_free(&channel->input);
    if (channel->encoded.data) memset(channel->encoded.data, 0, channel->encoded.len);
    snag_buf_free(&channel->encoded);
    json_decref(channel->received);
    snag_view_channel_init(channel, -1);
}

int
snag_view_channel_send(struct snag_view_channel *channel, const json_t *value)
{
    if (channel->output) return snag_errno(EAGAIN);
    if (!json_is_object(value)) return snag_errno(EINVAL);
    struct snag_buf *text = &channel->encoded;
    if (snag_json_append(value, text) < 0) {
        if (text->data) memset(text->data, 0, text->len);
        snag_buf_reset(text);
        return -1;
    }
    channel->output = (char *)text->data;
    channel->output_len = text->len;
    channel->output_offset = 0u;
    channel->write_deadline = snag_monotonic_ms() + VIEW_STALL_MS;
    return 0;
}

int
snag_view_channel_write(struct snag_view_channel *channel)
{
    if (!channel->output) return 1;
    if (!channel->outgoing.used) {
        unsigned char slice[SNAG_SESSION_FRAME_MAX];
        size_t len = channel->output_len - channel->output_offset;
        if (len > sizeof(slice) - 16u) len = sizeof(slice) - 16u;
        write_u64(slice, channel->output_offset);
        write_u64(slice + 8u, channel->output_len);
        memcpy(slice + 16u, channel->output + channel->output_offset, len);
        if (snag_session_view_packet_set(&channel->outgoing, slice, len + 16u) < 0) return -1;
    }
    size_t before = channel->outgoing.offset;
    int rc = channel->local ? local_write(channel) :
        snag_session_packet_write(channel->fd, &channel->outgoing);
    if (channel->outgoing.offset != before)
        channel->write_deadline = snag_monotonic_ms() + VIEW_STALL_MS;
    /* Both semantic endpoints finish writing before dispatching input. Drain
     * one incoming message while backpressured to avoid a duplex deadlock. */
    if (!rc && channel->local && !channel->received &&
        snag_view_channel_read(channel, &channel->received) < 0) return -1;
    if (rc <= 0) return rc;
    channel->output_offset += snag_session_packet_length(&channel->outgoing) - 16u;
    channel->outgoing = (struct snag_session_packet){0};
    if (channel->output_offset < channel->output_len) return 0;
    memset(channel->output, 0, channel->output_len);
    snag_buf_reset(&channel->encoded);
    channel->output = NULL;
    channel->output_len = channel->output_offset = 0u;
    channel->write_deadline = 0u;
    return 1;
}

int
snag_view_channel_read(struct snag_view_channel *channel, json_t **value)
{
    if (channel->received) {
        *value = channel->received;
        channel->received = NULL;
        return 1;
    }
    *value = NULL;
    if (!channel->verified) {
        int verified = snag_session_peer_verify(channel->fd);
        if (verified <= 0) return verified;
        channel->verified = true;
    }
    size_t before = channel->incoming.used;
    int rc = channel->local ? local_read(channel) :
        snag_session_view_packet_read(channel->fd, &channel->incoming);
    if (channel->incoming.used != before)
        channel->read_deadline = snag_monotonic_ms() + VIEW_STALL_MS;
    if (rc <= 0) return rc;
    size_t len = snag_session_packet_length(&channel->incoming);
    const unsigned char *bytes = channel->incoming.bytes + SNAG_SESSION_HEADER;
    if (len <= 16u || read_u64(bytes) != channel->input.len) return snag_errno(EPROTO);
    uint64_t total = read_u64(bytes + 8u);
    if (!total || total > SNAG_VIEW_MESSAGE_MAX ||
        (channel->input.len && total != channel->total) ||
        channel->input.len > total || len - 16u > total - channel->input.len)
        return snag_errno(EPROTO);
    channel->total = total;
    if (snag_buf_append(&channel->input, bytes + 16u, len - 16u) < 0) return -1;
    channel->incoming = (struct snag_session_packet){0};
    if (channel->input.len < total) return 0;
    json_t *message = snag_json_load_strict(channel->input.data, channel->input.len,
        SNAG_VIEW_MESSAGE_MAX, NULL, 0u);
    memset(channel->input.data, 0, channel->input.len);
    snag_buf_reset(&channel->input);
    channel->total = 0u;
    channel->read_deadline = 0u;
    if (!json_is_object(message)) {
        json_decref(message);
        return snag_errno(EPROTO);
    }
    *value = message;
    return 1;
}

static bool
writable_route(const json_t *route)
{
    if (json_is_string(route)) return !strcmp(json_string_value(route), "rollout") &&
        json_string_length(route) == 7u;
    struct snag_irc_conversation_target target;
    return snag_irc_conversation_read(route, &target) == 0 &&
        target.identity == SNAG_IRC_OPERATOR;
}

struct view_draft {
    struct view_draft *next;
    json_t *route, *text;
    uint64_t revision;
    size_t cursor;
};

struct view_receipt {
    char id[SNAG_ID_HEX_LEN + 1u], sha256[SNAG_SHA256_HEX_LEN + 1u];
    bool independent, echoed, local, cancel_turn;
    json_t *result;
    struct view_draft *draft;
    char *command_text;
    bool pending, command, queued, terminal_dispatched;
    int verbosity;
    uint64_t draft_revision, terminal_generation;
    struct view_receipt *next;
};

struct view_peer {
    struct snag_view_channel channel;
    uint64_t generation, deadline, revision, draft_revision, tail_reply;
    bool hello, bound, closing, reports, reports_ready, read_waiting;
    struct view_draft *draft;
    size_t report_cursor;
    struct view_receipt *waiting;
    uint64_t irc_read, irc_reply_revision;
    bool irc_read_retained, update_interrupt_issued;
    char drain_operation[SNAG_ID_HEX_LEN + 1u];
    struct view_peer *next;
};

struct snag_view_server {
    bool context_recovery;
    struct snag_session_listener listener;
    struct snag_session_relay *relay;
    struct snag_view_callbacks callbacks;
    char session[SNAG_ID_HEX_LEN + 1u], instance[SNAG_ID_HEX_LEN + 1u];
    json_t *state, *reports, *goals, *goal_work, *direct_tail;
    json_t *empty_draft;
    struct view_draft *drafts;
    uint64_t revision, goal_revision, direct_tail_revision;
    bool stopping, exiting, direct_quit, goal_directory, goal_access, direct_tail_access;
    enum snag_term_action read_pending;
    bool read_goal_pause_proof;
    pthread_mutex_t *direct_tail_mutex;
    const bool *direct_tail_closed;
    unsigned int exit_status;
    struct view_peer *peers, *read_peer, *drain_peer;
    struct view_receipt *receipts, *pending;
    int (*irc_reader)(void *, uint64_t, const json_t *);
    uint64_t irc_read_serial;
    bool irc_contact;
};

static void
direct_tail_lock(struct snag_view_server *server)
{
    if (server->direct_tail_mutex) (void)pthread_mutex_lock(server->direct_tail_mutex);
}

static void
direct_tail_unlock(struct snag_view_server *server)
{
    if (server->direct_tail_mutex) (void)pthread_mutex_unlock(server->direct_tail_mutex);
}

static bool
direct_tail_available_locked(const struct snag_view_server *server)
{
    return server->direct_tail_access &&
        (!server->direct_tail_closed || !*server->direct_tail_closed);
}

static bool
direct_tail_available(struct snag_view_server *server)
{
    if (!server->direct_tail_access) return false;
    direct_tail_lock(server);
    bool available = direct_tail_available_locked(server);
    direct_tail_unlock(server);
    return available;
}

/* A changed nick or connection epoch is a different frozen route. Keeping its
 * draft preserves unsent text without silently rebinding it to the new peer. */
static struct view_draft *
route_draft(struct snag_view_server *server, const json_t *route)
{
    for (struct view_draft *draft = server->drafts; draft; draft = draft->next)
        if (json_equal(draft->route, route)) return draft;
    struct view_draft *draft = calloc(1u, sizeof(*draft));
    if (!draft) return NULL;
    draft->route = json_deep_copy(route);
    if (!draft->route) { free(draft); return NULL; }
    draft->text = json_incref(server->empty_draft);
    draft->revision = 1u;
    draft->next = server->drafts;
    server->drafts = draft;
    return draft;
}

static void
release_peer(struct snag_view_server *server, struct view_peer *peer)
{
    if (server->read_peer == peer) server->read_peer = NULL;
    if (!peer->generation) return;
    if (server->relay) snag_session_relay_view_release(server->relay, peer->generation);
    if (server->drain_peer == peer) {
        server->drain_peer = NULL;
        (void)server->callbacks.update_drain(server->callbacks.opaque, peer->generation, false);
    }
    if (peer->bound) (void)server->callbacks.bound(server->callbacks.opaque, 0u);
    peer->generation = 0u;
    peer->bound = false;
}

int
snag_view_server_draft(struct snag_view_server *server, const json_t *route,
    const struct snag_buf *text, size_t cursor)
{
    struct view_draft *draft = route_draft(server, route);
    if (!draft) return -1;
    if (draft->cursor == cursor && json_string_length(draft->text) == text->len &&
        (!text->len || !memcmp(json_string_value(draft->text), text->data, text->len))) return 0;
    if (draft->revision == INT64_MAX) return snag_errno(EOVERFLOW);
    json_t *value = json_stringn(text->len ? (char *)text->data : "", text->len);
    if (!value) return -1;
    json_decref(draft->text);
    draft->text = value;
    draft->cursor = cursor;
    ++draft->revision;
    return 0;
}

json_t *
snag_view_server_drafts(const struct snag_view_server *server)
{
    if (!server) return NULL;
    json_t *snapshot = json_pack("{s:s,s:s,s:[]}", "session", server->session,
        "instance", server->instance, "drafts");
    if (!snapshot) return NULL;
    for (const struct view_draft *draft = server->drafts; draft; draft = draft->next) {
        json_t *row = json_pack("{s:O,s:O,s:I,s:I}", "route", draft->route,
            "text", draft->text, "cursor", (json_int_t)draft->cursor,
            "revision", (json_int_t)draft->revision);
        if (!row || json_array_append_new(json_object_get(snapshot, "drafts"), row) < 0) {
            json_decref(snapshot);
            return NULL;
        }
    }
    return snapshot;
}

static struct snag_view_server *
server_new(const char *session, const char *instance, struct snag_view_callbacks callbacks)
{
    struct snag_view_server *server = calloc(1u, sizeof(*server));
    if (!server) return NULL;
    server->listener = (struct snag_session_listener){.fd = -1, .dir_fd = -1};
    server->callbacks = callbacks;
    server->empty_draft = json_string("");
    server->reports = json_array();
    if (!server->empty_draft || !server->reports ||
        !callbacks.bound || !callbacks.submit || !callbacks.control ||
        !snag_strcpy(server->session, sizeof(server->session), session) ||
        (instance ? (!snag_strcpy(server->instance, sizeof(server->instance), instance) ||
            !snag_hex_is_lower(server->instance, SNAG_ID_HEX_LEN)) :
            snag_random_id(server->instance) < 0)) {
        snag_view_server_close(server);
        return NULL;
    }
    server->context_recovery = instance != NULL;
    return server;
}

struct snag_view_server *
snag_view_server_open_recovery(int dir_fd, const char *path, int lock_fd, const char *session,
    const char *instance, struct snag_session_relay *relay, struct snag_view_callbacks callbacks)
{
    struct snag_view_server *server = server_new(session, instance, callbacks);
    if (!server) return NULL;
    server->relay = relay;
    if (snag_session_view_listen(&server->listener, dir_fd, path, lock_fd) < 0) {
        snag_view_server_close(server);
        return NULL;
    }
    return server;
}

struct snag_view_server *
snag_view_server_open(int dir_fd, const char *path, int lock_fd, const char *session,
    struct snag_session_relay *relay, struct snag_view_callbacks callbacks)
{
    return snag_view_server_open_recovery(dir_fd, path, lock_fd, session, NULL, relay, callbacks);
}

struct snag_view_server *
snag_view_server_direct(struct snag_view_channel *channel, const char *session,
    struct snag_view_callbacks callbacks)
{
    if (!channel->local) { errno = EINVAL; return NULL; }
    struct snag_view_server *server = server_new(session, NULL, callbacks);
    if (!server) return NULL;
    struct view_peer *peer = calloc(1u, sizeof(*peer));
    if (!peer) {
        snag_view_server_close(server);
        return NULL;
    }
    peer->channel = *channel;
    snag_view_channel_init(channel, -1);
    peer->deadline = snag_monotonic_ms() + VIEW_HANDSHAKE_MS;
    server->peers = peer;
    return server;
}

const char *
snag_view_server_instance(const struct snag_view_server *server)
{
    return server->instance;
}

void
snag_view_server_close(struct snag_view_server *server)
{
    if (!server) return;
    snag_session_listener_close(&server->listener);
    while (server->peers) {
        struct view_peer *peer = server->peers;
        server->peers = peer->next;
        release_peer(server, peer);
        snag_view_channel_close(&peer->channel);
        free(peer);
    }
    while (server->receipts) {
        struct view_receipt *receipt = server->receipts;
        server->receipts = receipt->next;
        json_decref(receipt->result);
        free(receipt->command_text);
        free(receipt);
    }
    json_decref(server->state);
    json_decref(server->reports);
    json_decref(server->goals);
    json_decref(server->goal_work);
    json_decref(server->direct_tail);
    while (server->drafts) {
        struct view_draft *draft = server->drafts;
        server->drafts = draft->next;
        json_decref(draft->route);
        json_decref(draft->text);
        free(draft);
    }
    json_decref(server->empty_draft);
    free(server);
}

void
snag_view_server_stop(struct snag_view_server *server)
{
    if (!server) return;
    snag_session_listener_close(&server->listener);
    server->stopping = true;
    snag_view_server_direct_tail_access(server, false);
}

void
snag_view_server_exit(struct snag_view_server *server, unsigned int status)
{
    if (!server) return;
    snag_view_server_stop(server);
    server->exiting = true;
    server->exit_status = status;
}

bool
snag_view_server_busy(const struct snag_view_server *server)
{
    return server && server->peers;
}

bool
snag_view_server_attached(const struct snag_view_server *server)
{
    return server && (server->relay ? server->relay->view_attached :
        server->peers && server->peers->bound);
}

static bool
same_watermark(const json_t *left, const json_t *right)
{
    return left && right &&
        json_equal(json_object_get(left, "seq"), json_object_get(right, "seq")) &&
        json_equal(json_object_get(left, "end"), json_object_get(right, "end")) &&
        json_equal(json_object_get(left, "sha256"), json_object_get(right, "sha256"));
}

void
snag_view_server_state(struct snag_view_server *server, const json_t *state, const json_t *tail)
{
    if (!server || !json_is_object(state) || json_equal(server->state, state)) return;
    direct_tail_lock(server);
    if (direct_tail_available_locked(server) && !same_watermark(server->state, state)) {
        json_decref(server->direct_tail);
        server->direct_tail = json_incref((json_t *)tail);
        ++server->direct_tail_revision;
    }
    json_t *copy = json_incref((json_t *)state);
    json_decref(server->state);
    server->state = copy;
    ++server->revision;
    direct_tail_unlock(server);
}

void
snag_view_server_direct_tail_guard(struct snag_view_server *server, pthread_mutex_t *mutex,
    const bool *closed)
{
    if (!server) return;
    server->direct_tail_mutex = mutex;
    server->direct_tail_closed = closed;
}

void
snag_view_server_direct_tail_access(struct snag_view_server *server, bool enabled)
{
    if (!server) return;
    direct_tail_lock(server);
    server->direct_tail_access = enabled && server->relay && !server->stopping;
    if (!direct_tail_available_locked(server)) {
        json_decref(server->direct_tail);
        server->direct_tail = NULL;
    }
    direct_tail_unlock(server);
}

void
snag_view_server_goals(struct snag_view_server *server, const json_t *goals,
    const json_t *work, uint64_t revision)
{
    if (!server || !server->goal_directory) return;
    json_t *snapshot = json_incref((json_t *)goals);
    json_decref(server->goals);
    server->goals = snapshot;
    snapshot = json_incref((json_t *)work);
    json_decref(server->goal_work);
    server->goal_work = snapshot;
    server->goal_revision = revision;
}

void
snag_view_server_goal_directory(struct snag_view_server *server, bool goal_access,
    const json_t *goals, const json_t *work, uint64_t revision)
{
    if (!server || !server->relay || server->goal_directory) return;
    server->goal_directory = true;
    server->goal_access = goal_access;
    snag_view_server_goals(server, goals, work, revision);
}

static struct view_receipt *
find_receipt(struct snag_view_server *server, const char *id)
{
    for (struct view_receipt *r = server->receipts; r; r = r->next)
        if (!strcmp(r->id, id)) return r;
    return NULL;
}

static int
finish_receipt(struct snag_view_server *server, struct view_receipt *receipt,
    json_t *result, bool accepted)
{
    struct view_draft *draft = receipt->draft;
    json_t *turn_id = json_object_get(receipt->result, "turn_id");
    json_t *expected = json_object_get(receipt->result, "expected");
    json_t *operation = json_object_get(receipt->result, "operation");
    bool clear = accepted && draft && receipt->draft_revision &&
        receipt->draft_revision == draft->revision && draft->revision < INT64_MAX;
    if (!result || json_object_set_new(result, "type", json_string("result")) < 0 ||
        (turn_id && json_object_set(result, "turn_id", turn_id) < 0) ||
        (expected && json_object_set(result, "expected", expected) < 0) ||
        (operation && json_object_set(result, "operation", operation) < 0) ||
        json_object_set_new(result, "draft_cleared", json_integer(
            (json_int_t)(clear ? draft->revision + 1u : 0u))) < 0) {
        json_decref(result);
        return -1;
    }
    if (clear) {
        if (server->callbacks.draft &&
            server->callbacks.draft(server->callbacks.opaque, draft->route, "", 0u) < 0) {
            json_decref(result);
            return -1;
        }
        json_decref(draft->text);
        draft->text = json_incref(server->empty_draft);
        draft->cursor = 0u;
        ++draft->revision;
    }
    json_decref(receipt->result);
    receipt->result = result;
    if (strcmp(snag_json_string(result, "status"), "terminal")) {
        free(receipt->command_text);
        receipt->command_text = NULL;
    }
    receipt->pending = false;
    if (server->pending == receipt) server->pending = NULL;
    return 0;
}

int
snag_view_server_result(struct snag_view_server *server, const char *id,
    const char *status, uint64_t seq, const char *event)
{
    if (!server) return 0;
    struct view_receipt *receipt = find_receipt(server, id);
    if (!receipt) return snag_errno(ENOENT);
    json_t *result = json_pack("{s:s,s:s,s:I,s:s}", "id", id,
        "status", status, "seq", (json_int_t)seq, "event", event ? event : "");
    return finish_receipt(server, receipt, result,
        !strcmp(status, "committed") || !strcmp(status, "discarded") || !strcmp(status, "local"));
}

int
snag_view_server_control_result(struct snag_view_server *server, const json_t *result)
{
    if (!server) return 0;
    const char *id = snag_json_string(result, "id");
    struct view_receipt *receipt = id ? find_receipt(server, id) : NULL;
    if (!receipt || !receipt->pending || !json_object_get(receipt->result, "expected"))
        return snag_errno(ENOENT);
    return finish_receipt(server, receipt, json_deep_copy(result), false);
}

int
snag_view_server_prepare_shutdown(
    struct snag_view_server *server, uint64_t generation, const json_t *result)
{
    const char *id = result ? snag_json_string(result, "id") : NULL;
    struct view_receipt *receipt = server && id ? find_receipt(server, id) : NULL;
    if (!receipt || !receipt->pending || !json_object_get(receipt->result, "expected") ||
        !server->relay || !server->relay->view_attached ||
        server->relay->generation != generation)
        return snag_errno(ESTALE);
    json_t *prepared = json_deep_copy(result);
    json_t *expected = json_object_get(receipt->result, "expected");
    json_t *operation = json_object_get(receipt->result, "operation");
    if (!prepared || json_object_set_new(prepared, "type", json_string("result")) < 0 ||
        json_object_set(prepared, "expected", expected) < 0 ||
        json_object_set(prepared, "operation", operation) < 0 ||
        json_object_set_new(prepared, "draft_cleared", json_integer(0)) < 0) {
        json_decref(prepared);
        return -1;
    }
    if (snag_session_relay_seal(server->relay, generation) < 0) {
        json_decref(prepared);
        return -1;
    }
    json_decref(receipt->result);
    receipt->result = prepared;
    receipt->pending = false;
    if (server->pending == receipt) server->pending = NULL;
    return 0;
}

int
snag_view_server_report(struct snag_view_server *server, const json_t *report, const char *error)
{
    if (!server) return 0;
    const char *id = snag_json_string(report, "id");
    for (size_t i = 0u; id && i < json_array_size(server->reports); ++i) {
        const json_t *existing = json_object_get(json_array_get(server->reports, i), "report");
        const char *previous = snag_json_string(existing, "id");
        if (previous && !strcmp(previous, id))
            return json_equal(existing, report) ? 0 : snag_errno(ESTALE);
    }
    json_t *entry = json_pack("{s:s,s:O,s:s}", "type", "report",
        "report", report ? report : json_null(), "error", error ? error : "");
    if (!entry) return -1;
    return json_array_append_new(server->reports, entry);
}

int
snag_view_server_command_result(struct snag_view_server *server, const json_t *result)
{
    if (!server) return 0;
    const char *id = snag_json_string(result, "id");
    struct view_receipt *receipt = id ? find_receipt(server, id) : NULL;
    if (!receipt || !receipt->command) return snag_errno(ENOENT);
    int rc = finish_receipt(server, receipt, json_deep_copy(result), true);
    const json_t *report = json_object_get(result, "report");
    const char *report_error = snag_json_string(result, "report_error");
    if (!rc && !strcmp(snag_json_string(result, "status"), "completed") &&
        (json_is_object(report) || (report_error && *report_error)))
        rc = snag_view_server_report(server, report, report_error);
    return rc;
}

int
snag_view_server_terminal_generation(struct snag_view_server *server, const char *id,
    uint64_t *generation)
{
    *generation = 0u;
    struct view_receipt *receipt = server && id ? find_receipt(server, id) : NULL;
    if (!receipt) return snag_errno(ENOENT);
    *generation = receipt->terminal_generation;
    return 0;
}

int
snag_view_server_terminal(struct snag_view_server *server, const unsigned char *reference)
{
    if (!server || !server->relay || server->stopping || !reference ||
        server->relay->phase != SNAG_SESSION_ATTACHED || server->relay->peer < 0 ||
        memcmp(reference, server->instance, SNAG_ID_HEX_LEN)) return snag_errno(ESTALE);
    char id[SNAG_ID_HEX_LEN + 1u];
    memcpy(id, reference + SNAG_ID_HEX_LEN, SNAG_ID_HEX_LEN);
    id[SNAG_ID_HEX_LEN] = 0;
    struct view_receipt *receipt = find_receipt(server, id);
    if (!receipt || !receipt->command) return snag_errno(ENOENT);
    if (receipt->terminal_dispatched) return 0;
    if (server->pending || !receipt->command_text ||
        strcmp(snag_json_string(receipt->result, "status"), "terminal"))
        return snag_errno(EBUSY);
    json_t *pending = json_pack("{s:s,s:s,s:s}", "type", "result", "id", id,
        "status", "pending");
    if (!pending) return -1;
    int rc = server->callbacks.submit(server->callbacks.opaque, id, receipt->command_text,
        receipt->draft->route, server->relay->generation, true, false, -1, false, false,
        NULL, NULL);
    if (rc < 0) { json_decref(pending); return -1; }
    receipt->terminal_dispatched = receipt->pending = true;
    receipt->terminal_generation = server->relay->generation;
    receipt->draft_revision = 0u;
    server->pending = receipt;
    json_decref(receipt->result);
    receipt->result = pending;
    return 0;
}

static int
reply(struct view_peer *peer, json_t *value)
{
    int rc = snag_view_channel_send(&peer->channel, value);
    json_decref(value);
    return rc;
}

static int
irc_unavailable(struct view_peer *peer)
{
    return reply(peer, json_pack("{s:s,s:s}", "type", "irc_read", "status", "unavailable"));
}

void
snag_view_server_irc_reader(struct snag_view_server *server,
    int (*reader)(void *, uint64_t, const json_t *))
{
    server->irc_reader = reader;
}

void
snag_view_server_irc_contact(struct snag_view_server *server)
{
    if (server) server->irc_contact = true;
}

static bool
irc_read_scope(const struct snag_view_server *server, const json_t *message)
{
    const json_t *bound = json_object_get(message, "watermark");
    const json_t *route = json_object_get(message, "route");
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    if (!session || strcmp(session, server->session) || !instance ||
        strcmp(instance, server->instance) ||
        !snag_json_exact_keys(bound, "seq end sha256") || !same_watermark(bound, server->state))
        return false;
    bool retained = json_integer_value(json_object_get(message, "retained")) == 1;
    struct snag_irc_conversation_target target;
    if (snag_irc_conversation_read(route, &target) < 0 ||
        target.kind == SNAG_IRC_CONNECTION_EVENTS ||
        (retained && (target.kind != SNAG_IRC_QUERY || target.identity != SNAG_IRC_OPERATOR)))
        return false;
    const json_t *catalog = json_object_get(server->state,
        target.kind == SNAG_IRC_CHANNEL ? "channels" : "queries");
    size_t i;
    json_t *row;
    json_array_foreach((json_t *)catalog, i, row) {
        const char *role = target.identity == SNAG_IRC_OPERATOR ? "operator" : "agent";
        if (!json_equal(route, json_object_get(row, "route"))) continue;
        if (retained) return snag_irc_stream_endpoint_valid(snag_json_string(row, "endpoint"));
        return json_is_true(json_object_get(json_object_get(row, "connected"), role)) &&
            (target.kind == SNAG_IRC_QUERY || json_is_true(json_object_get(row, "joined")));
    }
    return false;
}

static int
read_irc(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    uint64_t before;
    const json_t *saved = json_object_get(message, "retained");
    const char *keys = saved ? "type session instance watermark route before retained" :
        "type session instance watermark route before";
    if (!server->irc_reader || server->stopping || server->irc_read_serial == UINT64_MAX ||
        !snag_json_exact_keys(message, keys) ||
        (saved && json_integer_value(saved) != 1) ||
        snag_json_integer_u64(message, "before", &before) < 0 || !irc_read_scope(server, message)) {
        return irc_unavailable(peer);
    }
    for (struct view_peer *p = server->peers; p; p = p->next)
        if (p->irc_read) return irc_unavailable(peer);
    uint64_t serial = ++server->irc_read_serial;
    if (server->irc_reader(server->callbacks.opaque, serial, message) < 0)
        return irc_unavailable(peer);
    peer->irc_read = serial;
    peer->irc_read_retained = saved != NULL;
    return 0;
}

int
snag_view_server_irc_reply(struct snag_view_server *server, uint64_t serial, const json_t *result)
{
    if (!server) return 0;
    for (struct view_peer *peer = server->peers; peer; peer = peer->next) {
        if (peer->irc_read != serial) continue;
        peer->irc_read = 0u;
        if (server->stopping || server->exiting || peer->closing) return 0;
        const json_t *saved = json_object_get(result, "retained");
        if (!result || (peer->irc_read_retained ? json_integer_value(saved) != 1 : saved != NULL) ||
            !irc_read_scope(server, result))
            return irc_unavailable(peer);
        peer->irc_reply_revision = server->revision;
        return reply(peer, json_incref((json_t *)result));
    }
    return 0;
}

static int
refuse(struct view_peer *peer, const char *message)
{
    return reply(peer, json_pack("{s:s,s:s}", "type", "error", "message", message));
}

static bool
request_id(const char *id)
{
    return id && strlen(id) == SNAG_ID_HEX_LEN &&
        strspn(id, "0123456789abcdef") == SNAG_ID_HEX_LEN;
}

static int
refuse_request(struct view_peer *peer, const json_t *message, const char *error)
{
    const char *type = snag_json_string(message, "type");
    const char *id = snag_json_string(message, "id");
    if (type && snag_string_in(type, "submit command queue send steer cancel_turn "
            "pause_active_goals select_primary submit_direct goal_replace prepare_shutdown "
            "queue_mutate release_update release_context_recovery") &&
        request_id(id))
        return reply(peer, json_pack("{s:s,s:s,s:s}", "type", "error", "id", id, "message", error));
    uint64_t edit;
    if (type && !strcmp(type, "draft") &&
        snag_json_integer_u64(message, "edit", &edit) == 0 && edit)
        return reply(peer, json_pack("{s:s,s:I,s:s}", "type", "error",
            "edit", (json_int_t)edit, "message", error));
    return refuse(peer, error);
}

static int
draft_snapshot(struct view_peer *peer,
    uint64_t edit, const char *status)
{
    struct view_draft *draft = peer->draft;
    peer->draft_revision = draft->revision;
    return reply(peer, json_pack("{s:s,s:I,s:s,s:{s:O,s:I,s:O,s:I}}",
        "type", "draft", "edit", (json_int_t)edit, "status", status,
        "draft", "route", draft->route, "revision", (json_int_t)draft->revision,
        "text", draft->text, "cursor", (json_int_t)draft->cursor));
}

static int
replace_draft(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const json_t *route = json_object_get(message, "route");
    const json_t *text = json_object_get(message, "text");
    const char *bytes = json_string_value(text);
    size_t length = json_string_length(text);
    uint64_t revision;
    uint64_t edit;
    uint64_t cursor;
    if (!writable_route(route) || !bytes || strlen(bytes) != length ||
        length > SNAG_MAX_DIRECT_PROMPT ||
        snag_json_integer_u64(message, "revision", &revision) < 0 ||
        snag_json_integer_u64(message, "edit", &edit) < 0 || !edit ||
        snag_json_integer_u64(message, "cursor", &cursor) < 0 || cursor > length ||
        snag_vm_text_floor(bytes, length, (size_t)cursor) != cursor)
        return refuse_request(peer, message, "invalid draft or unsupported route");
    struct view_draft *draft = route_draft(server, route);
    if (!draft) return -1;
    peer->draft = draft;
    if (revision != draft->revision) return draft_snapshot(peer, edit, "conflict");
    if (draft->revision == INT64_MAX)
        return refuse_request(peer, message, "draft revision exhausted");
    if (server->callbacks.draft &&
        server->callbacks.draft(server->callbacks.opaque, route, bytes, (size_t)cursor) < 0)
        return refuse_request(peer, message, "terminal draft cannot be retained");
    json_decref(draft->text);
    draft->text = json_incref((json_t *)text);
    draft->cursor = (size_t)cursor;
    ++draft->revision;
    return draft_snapshot(peer, edit, "accepted");
}

static int
capture_digest(const char *bytes, size_t length, void *opaque)
{
    snag_sha256_update(opaque, bytes, length);
    return 0;
}

int
snag_view_private_input_digest(const json_t *private_input, const char *text, char *digest)
{
    const json_t *literals = json_object_get(private_input, "literals");
    size_t count = json_array_size(literals);
    uint64_t visible;
    if (!text || !count || count > 100u ||
        !snag_json_exact_keys(private_input, "visible_bytes literals") ||
        snag_json_integer_u64(private_input, "visible_bytes", &visible) < 0 ||
        visible >= strlen(text) ||
        !snag_utf8_valid((const unsigned char *)text, (size_t)visible, true))
        return snag_errno(EINVAL);
    char bytes[32u];
    int length = snprintf(bytes, sizeof(bytes), "%zu", (size_t)visible);
    struct snag_sha256 hash;
    snag_sha256_init(&hash);
    snag_sha256_update(&hash, bytes, (size_t)length + 1u);
    size_t total = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *item = json_array_get(literals, i);
        const char *literal = snag_json_bounded_string(item, SNAG_WIRE_SECRET_MAX);
        size_t size = json_string_length(item);
        if (!literal || !size || size > SNAG_MAX_DIRECT_PROMPT - total ||
            !snag_utf8_valid((const unsigned char *)literal, size, true))
            return snag_errno(EINVAL);
        for (size_t j = 0u; j < i; ++j)
            if (json_equal(item, json_array_get(literals, j))) return snag_errno(EINVAL);
        total += size;
        snag_sha256_update(&hash, literal, size + 1u);
    }
    snag_sha256_final_hex(&hash, digest);
    return 0;
}

/* Match the whitespace trimming used by the attachment wire producer. */
static size_t
file_caption_bytes(const char *text, size_t length)
{
    size_t visible = 0u;
    for (size_t offset = 0u; offset < length;) {
        uint32_t cp;
        size_t bytes = snag_utf8_decode((const unsigned char *)text + offset, length - offset, &cp);
        if (!bytes) return length;
        offset += bytes;
        if (!(cp == ' ' || (cp >= 9u && cp <= 13u) || cp == 0x85u || cp == 0xa0u ||
                cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200au) || cp == 0x2028u ||
                cp == 0x2029u || cp == 0x202fu || cp == 0x205fu || cp == 0x3000u))
            visible = offset;
    }
    return visible;
}

static int
append_file_literal(json_t *literals, json_t *spelling)
{
    size_t i;
    json_t *item;
    if (!spelling) return -1;
    json_array_foreach(literals, i, item)
        if (json_equal(item, spelling)) return 0;
    return json_array_size(literals) < 100u ? json_array_append(literals, spelling) : -1;
}

/* The digest binds the suffix to the original annotation. Use the original
 * spelling of each escaped path so the commitment can be reproduced. */
json_t *
snag_view_restore_file_input(const char *text, const char *digest, size_t *visible)
{
    static const char path_field[] = "\n    \"path\": \"";
    const char *suffix = NULL;
    if (!snag_text_valid(text, 1u, SNAG_MAX_DIRECT_PROMPT)) return NULL;
    for (const char *next = text; (next = strstr(next, "\n[\n")) != NULL; ++next)
        suffix = next + 1;
    if (!suffix) return NULL;
    const char *heading = suffix - 1;
    while (heading > text && heading[-1] != '\n') --heading;
    if (heading == suffix - 1 || (heading != text &&
            (heading - text < 2 || heading[-2] != '\n')))
        return NULL;
    *visible = heading == text ? 0u : file_caption_bytes(text, (size_t)(heading - text - 2));

    json_t *files = json_loads(suffix, JSON_REJECT_DUPLICATES, NULL);
    json_t *literals = json_array();
    json_t *annotation = NULL;
    size_t count = json_array_size(files);
    if (!literals || !count || count > 100u) goto done;
    const char *cursor = suffix;
    for (size_t i = 0u; i < count; ++i) {
        json_t *file = json_array_get(files, i);
        json_t *path = json_object_get(file, "path");
        const char *raw = snag_json_bounded_string(path, SNAG_WIRE_SECRET_MAX);
        const char *name = snag_json_bounded_string(json_object_get(file, "name"),
            SNAG_MAX_DIRECT_PROMPT);
        uint64_t size;
        const char *field = strstr(cursor, path_field);
        if (!snag_json_exact_keys(file, "name size path") || !raw || raw[0] != '/' ||
            !name || !*name || snag_json_integer_u64(file, "size", &size) < 0 || !field)
            goto done;
        const char *begin = field + sizeof(path_field) - 1u;
        const char *end = begin;
        while (*end && *end != '"') {
            if (*end++ == '\\' && *end) ++end;
        }
        if (!*end || end[1] != '\n' || (size_t)(end - begin) > SNAG_WIRE_SECRET_MAX)
            goto done;
        json_t *decoded = json_loadb(begin - 1, (size_t)(end - begin) + 2u,
            JSON_DECODE_ANY, NULL);
        bool exact = json_equal(decoded, path);
        json_decref(decoded);
        if (!exact || append_file_literal(literals, path) < 0) goto done;
        json_t *escaped = json_stringn(begin, (size_t)(end - begin));
        int appended = append_file_literal(literals, escaped);
        json_decref(escaped);
        if (appended < 0) goto done;
        cursor = end + 1;
    }
    if (strstr(cursor, path_field)) goto done;
    annotation = json_pack(
        "{s:I,s:O}", "visible_bytes", (json_int_t)*visible, "literals", literals);
    char actual[SNAG_SHA256_HEX_LEN + 1u];
    if (!annotation || snag_view_private_input_digest(annotation, text, actual) < 0 ||
        strcmp(actual, digest)) {
        json_decref(annotation);
        annotation = NULL;
    }
done:
    json_decref(literals);
    json_decref(files);
    return annotation;
}

static int
submit(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *id = snag_json_string(message, "id");
    const char *text = snag_json_bounded_string(json_object_get(message, "text"),
        SNAG_MAX_DIRECT_PROMPT);
    if (!request_id(id) || !text) return refuse_request(peer, message, "invalid submission");
    bool command = !strcmp(snag_json_string(message, "type"), "command");
    bool queued = !strcmp(snag_json_string(message, "type"), "queue");
    bool independent = !strcmp(snag_json_string(message, "type"), "send");
    if (!queued && command != snag_prompt_command(text))
        return refuse_request(peer, message, "use the command capability for slash commands");
    const json_t *route = json_object_get(message, "route");
    if ((route && !writable_route(route)) || (command && !route) ||
        (queued && route && !json_is_string(route)))
        return refuse_request(peer, message, "unsupported submission route");
    uint64_t level = 0u;
    bool has_level = json_object_get(message, "verbosity") != NULL;
    if (has_level && (!command || !snag_verbosity_input(text, strlen(text)) ||
        snag_json_integer_u64(message, "verbosity", &level) < 0 || level > SNAG_VERBOSITY_MAX))
        return refuse_request(peer, message, "invalid command verbosity");
    bool echoed = json_object_get(message, "echoed") != NULL;
    if (echoed && (independent || !json_is_true(json_object_get(message, "echoed"))))
        return refuse_request(peer, message, "invalid input echo");
    const json_t *capture = json_object_get(message, "capture");
    if (capture && (independent || !json_is_object(capture)))
        return refuse_request(peer, message, "invalid captured input");
    bool local = json_object_get(message, "local") != NULL;
    if (local && (!command || !echoed ||
        (!has_level && !capture) || !snag_frontend_local_input(text, strlen(text)) ||
        !json_is_true(json_object_get(message, "local"))))
        return refuse_request(peer, message, "invalid local input");
    const json_t *private_input = json_object_get(message, "private_input");
    char private_digest[SNAG_SHA256_HEX_LEN + 1u];
    if (private_input && (!server->relay || command || queued || independent || echoed ||
            capture || local || json_object_get(message, "draft_revision") ||
            snag_view_private_input_digest(private_input, text, private_digest) < 0))
        return refuse_request(peer, message, "invalid private submission");
    int verbosity = has_level ? (int)level : -1;
    json_t *default_route = route ? NULL : json_string("rollout");
    struct view_draft *draft = route_draft(server, route ? route : default_route);
    json_decref(default_route);
    if (!draft) return -1;
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    struct snag_sha256 hash;
    snag_sha256_init(&hash);
    snag_sha256_update(&hash, text, strlen(text));
    if (capture) {
        /* Bind retry identity to the captured intent without retaining another
         * context or materializing a second serialized frame. */
        snag_sha256_update(&hash, "", 1u);
        if (json_dump_callback(capture, capture_digest, &hash,
                JSON_COMPACT | JSON_SORT_KEYS) < 0) return -1;
    }
    if (private_input) {
        snag_sha256_update(&hash, "", 1u);
        snag_sha256_update(&hash, private_digest, SNAG_SHA256_HEX_LEN);
    }
    snag_sha256_final_hex(&hash, digest);
    struct view_receipt *receipt = find_receipt(server, id);
    if (receipt) {
        if (receipt->command != command || receipt->queued != queued ||
            receipt->independent != independent || receipt->draft != draft ||
            receipt->verbosity != verbosity || receipt->echoed != echoed ||
            receipt->local != local ||
            strcmp(receipt->sha256, digest))
            return refuse_request(peer, message, "request ID already used");
        return reply(peer, json_incref(receipt->result));
    }
    if (server->drain_peer) return refuse_request(peer, message, "update is draining");
    if (server->pending)
        return refuse_request(peer, message, "submission awaiting owner admission");
    uint64_t draft_revision = 0u;
    if (json_object_get(message, "draft_revision")) {
        if (!route ||
            snag_json_integer_u64(message, "draft_revision", &draft_revision) < 0 ||
            draft_revision != draft->revision ||
            strcmp(text, json_string_value(draft->text)))
            return refuse_request(peer, message, "draft changed before submission");
    }
    receipt = calloc(1u, sizeof(*receipt));
    if (!receipt) return -1;
    memcpy(receipt->id, id, sizeof(receipt->id));
    memcpy(receipt->sha256, digest, sizeof(receipt->sha256));
    receipt->result = json_pack("{s:s,s:s,s:s}", "type", "result", "id", id,
        "status", "pending");
    receipt->command_text = command ? strdup(text) : NULL;
    if (!receipt->result || (command && !receipt->command_text)) {
        json_decref(receipt->result);
        free(receipt->command_text);
        free(receipt);
        return -1;
    }
    receipt->pending = true;
    receipt->command = command;
    receipt->queued = queued;
    receipt->independent = independent;
    receipt->verbosity = verbosity;
    receipt->echoed = echoed;
    receipt->local = local;
    receipt->draft_revision = draft_revision;
    receipt->draft = draft;
    receipt->next = server->receipts;
    server->receipts = server->pending = receipt;
    peer->waiting = receipt;
    if (server->callbacks.submit(server->callbacks.opaque, id, text, draft->route,
        independent ? 0u : peer->generation, false, queued, verbosity, echoed, local,
        capture, private_input) < 0)
        return snag_view_server_result(server, id, "rejected", 0u, "admission unavailable");
    /* Pending is deliberately not an acceptance acknowledgement. The final
     * result is published by the engine only after its durable admission. */
    return reply(peer, json_incref(receipt->result));
}

static int
turn_input(struct snag_view_server *server, struct view_peer *peer, const json_t *message,
    bool cancel)
{
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *turn_id = snag_json_bounded_string(
        json_object_get(message, "turn_id"), SNAG_ID_HEX_LEN);
    const char *text = cancel ? "" : snag_json_bounded_string(json_object_get(message, "text"),
                                        SNAG_MAX_STEERING_TEXT);
    if (!server->callbacks.turn_input)
        return refuse_request(peer, message, "exact turn input unavailable");
    if (!request_id(id) || !request_id(turn_id) || !text || (!cancel &&
            (snag_text_blank(text) || (text[0] == '/' && text[1] != '/'))))
        return refuse_request(peer, message, "invalid exact turn input");
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    snag_sha256_hex(text, strlen(text), digest);
    struct view_receipt *receipt = find_receipt(server, id);
    if (receipt) {
        const char *expected = snag_json_string(receipt->result, "turn_id");
        if (!expected || strcmp(expected, turn_id) || receipt->cancel_turn != cancel ||
            strcmp(receipt->sha256, digest))
            return refuse_request(peer, message, "request ID already used");
        return reply(peer, json_incref(receipt->result));
    }
    if (server->pending)
        return refuse_request(peer, message, "submission awaiting owner admission");
    receipt = calloc(1u, sizeof(*receipt));
    if (!receipt) return -1;
    receipt->result = json_pack("{s:s,s:s,s:s,s:s}", "type", "result", "id", id,
        "status", "pending", "turn_id", turn_id);
    if (!receipt->result) {
        free(receipt);
        return -1;
    }
    memcpy(receipt->id, id, sizeof(receipt->id));
    memcpy(receipt->sha256, digest, sizeof(receipt->sha256));
    receipt->cancel_turn = cancel;
    receipt->pending = true;
    receipt->next = server->receipts;
    server->receipts = server->pending = receipt;
    peer->waiting = receipt;
    if (server->callbacks.turn_input(server->callbacks.opaque,
            cancel ? SNAG_TERM_CANCEL_TURN : SNAG_TERM_STEER_TURN, peer->generation, message) < 0)
        return snag_view_server_result(server, id, "rejected", 0u, "admission unavailable");
    return reply(peer, json_incref(receipt->result));
}

static bool
direct_supported(const struct snag_view_server *server)
{
    return server->relay && server->callbacks.turn_input &&
        server->callbacks.submit_direct;
}

static int
admit_scoped_action(struct snag_view_server *server, struct view_peer *peer,
    const json_t *message, uint64_t generation, const json_t *expected,
    enum snag_term_action action)
{
    const char *id = snag_json_string(message, "id");
    const char *operation = snag_json_string(message, "type");
    struct view_receipt *receipt = find_receipt(server, id);
    if (receipt) {
        const char *previous = snag_json_string(receipt->result, "operation");
        if (!previous || strcmp(previous, operation) ||
            !json_equal(json_object_get(receipt->result, "expected"), expected)) {
            return refuse_request(peer, message, "request ID already used");
        }
        return reply(peer, json_incref(receipt->result));
    }
    bool pause = action == SNAG_TERM_PAUSE_ACTIVE_GOALS;
    bool direct = action == SNAG_TERM_SUBMIT_DIRECT;
    bool goal = action == SNAG_TERM_GOAL_REPLACE;
    bool shutdown = action == SNAG_TERM_PREPARE_SHUTDOWN;
    bool policy = action == SNAG_TERM_GOAL_POLICY || action == SNAG_TERM_GOAL_MUTATE;
    bool queue = action == SNAG_TERM_QUEUE_MUTATE;
    bool release = action == SNAG_TERM_RELEASE_UPDATE;
    bool recovery = action == SNAG_TERM_RELEASE_CONTEXT_RECOVERY;
    if (!server->callbacks.turn_input || (direct && !direct_supported(server)) ||
        (goal && !server->goal_access) ||
        (policy && (!server->relay || !server->callbacks.goal_policy)) ||
        (queue && (!server->relay || !server->callbacks.queue_access)) ||
        (shutdown && (!server->relay || !server->callbacks.prepare_shutdown)) ||
        (release && (!server->relay || !server->callbacks.update_resume)) ||
        (recovery && (!server->relay || !server->context_recovery))) {
        return refuse_request(peer, message, direct ? "direct submission unavailable" :
            pause ? "goal pause unavailable" : goal ? "goal replacement unavailable" : shutdown ?
            "shutdown preparation unavailable" : policy ? "managed goal control unavailable" :
            queue ? "queue mutation unavailable" : release ? "update release unavailable" :
            recovery ? "context recovery release unavailable" : "primary selection unavailable");
    }
    if (strcmp(snag_json_string(expected, "session"), server->session) ||
        strcmp(snag_json_string(expected, "instance"), server->instance)) {
        return refuse_request(peer, message, direct ? "direct submission targets another owner" :
            pause ? "goal pause targets another owner" :
            goal ? "goal replacement targets another owner" : shutdown ?
            "shutdown preparation targets another owner" :
            policy ? "managed goal control targets another owner" :
            queue ? "queue mutation targets another owner" :
            release ? "update release targets another owner" :
            "primary selection targets another owner");
    }
    if (!peer->bound || generation != peer->generation)
        return refuse_request(peer, message, "stale controller generation");
    if (server->pending)
        return refuse_request(peer, message, "submission awaiting owner admission");

    receipt = calloc(1u, sizeof(*receipt));
    if (!receipt) return -1;
    receipt->result = json_pack("{s:s,s:s,s:s,s:s,s:O}", "type", "result",
        "id", id, "status", "pending", "operation", operation, "expected", expected);
    if (!receipt->result) {
        free(receipt);
        return -1;
    }
    memcpy(receipt->id, id, sizeof(receipt->id));
    receipt->pending = true;
    receipt->next = server->receipts;
    server->receipts = server->pending = receipt;
    peer->waiting = receipt;
    if (server->callbacks.turn_input(server->callbacks.opaque, action, generation, message) < 0)
        return snag_view_server_result(server, id, "rejected", 0u,
            policy || queue ? "unavailable" : "admission unavailable");
    return reply(peer, json_incref(receipt->result));
}

static int
goal_policy(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    uint64_t generation, policy_revision, set_revision;
    const char *action = snag_json_string(message, "action");
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(
        json_object_get(message, "session"), SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(
        json_object_get(message, "instance"), SNAG_ID_HEX_LEN);
    const json_t *enabled = json_object_get(message, "enabled");
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        !snag_string_in(action, "hold install activate") || !json_is_boolean(enabled) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        snag_json_integer_u64(message, "goal_set_revision", &set_revision) < 0 ||
        snag_json_integer_u64(message, "policy_generation", &policy_revision) < 0)
        return refuse_request(peer, message, "invalid goal policy request");
    json_t *expected = json_pack("{s:s,s:s,s:I,s:I,s:s,s:O}", "session", session,
        "instance", instance, "goal_set_revision", (json_int_t)set_revision,
        "policy_generation", (json_int_t)policy_revision, "action", action, "enabled", enabled);
    if (!expected) return -1;
    int rc = admit_scoped_action(
        server, peer, message, generation, expected, SNAG_TERM_GOAL_POLICY);
    json_decref(expected);
    return rc;
}

static int
goal_mutate(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    uint64_t generation, revision;
    const char *action = snag_json_string(message, "action");
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(
        json_object_get(message, "session"), SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(
        json_object_get(message, "instance"), SNAG_ID_HEX_LEN);
    const json_t *goal = json_object_get(message, "goal_id");
    const json_t *text = json_object_get(message, "objective");
    const json_t *budget = json_object_get(message, "token_budget");
    const json_t *watermark = json_object_get(message, "update_watermark");
    const char *hash = snag_json_bounded_string(
        json_object_get(watermark, "sha256"), SNAG_SHA256_HEX_LEN);
    const char *objective = snag_json_bounded_string(text, SNAG_MAX_GOAL_PROMPT);
    bool create = snag_string_in(action, "create");
    bool edit = snag_string_in(action, "edit");
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        !snag_string_in(action, "create edit pause resume clear") ||
        (create ? goal != NULL : !request_id(snag_json_bounded_string(goal, SNAG_ID_HEX_LEN))) ||
        (create && !text) || (edit && !text && !budget) ||
        (!create && !edit && (text || budget)) ||
        (text && (!objective || snag_text_blank(objective))) ||
        (budget && !json_is_null(budget) &&
            (!json_is_integer(budget) || json_integer_value(budget) <= 0)) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        snag_json_integer_u64(message, "goal_set_revision", &revision) < 0 ||
        snag_json_integer_u64(message, "policy_generation", &revision) < 0)
        return refuse_request(peer, message, "invalid managed goal mutation");
    uint64_t seq, end;
    if (watermark && (!server->callbacks.update_goal_resume || strcmp(action, "resume") ||
            !snag_json_exact_keys(watermark, "seq end sha256") ||
            snag_json_integer_u64(watermark, "seq", &seq) < 0 || !seq ||
            snag_json_integer_u64(watermark, "end", &end) < 0 || !end || !hash ||
            strlen(hash) != SNAG_SHA256_HEX_LEN || !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN)))
        return refuse_request(peer, message, "invalid update goal watermark");
    json_t *expected = json_copy((json_t *)message);
    if (!expected) return -1;
    json_object_del(expected, "type");
    json_object_del(expected, "generation");
    json_object_del(expected, "id");
    if (text) {
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        snag_sha256_hex(objective, strlen(objective), digest);
        json_object_del(expected, "objective");
        if (json_object_set_new(expected, "objective_sha256", json_string(digest)) < 0) {
            json_decref(expected);
            return -1;
        }
    }
    int rc = admit_scoped_action(
        server, peer, message, generation, expected, SNAG_TERM_GOAL_MUTATE);
    json_decref(expected);
    return rc;
}

static int
prepare_shutdown(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(
        json_object_get(message, "session"), SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(
        json_object_get(message, "instance"), SNAG_ID_HEX_LEN);
    const json_t *watermark = json_object_get(message, "watermark");
    const char *hash = snag_json_bounded_string(
        json_object_get(watermark, "sha256"), SNAG_SHA256_HEX_LEN);
    uint64_t generation, seq, end;
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        !snag_json_exact_keys(watermark, "seq end sha256") ||
        snag_json_integer_u64(watermark, "seq", &seq) < 0 || !seq ||
        snag_json_integer_u64(watermark, "end", &end) < 0 || !end || !hash ||
        strlen(hash) != SNAG_SHA256_HEX_LEN || !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN))
        return refuse_request(peer, message, "invalid shutdown preparation");
    json_t *expected = json_pack("{s:s,s:s,s:I,s:O}", "session", session,
        "instance", instance, "generation", (json_int_t)generation, "watermark", watermark);
    if (!expected) return -1;
    int rc = admit_scoped_action(
        server, peer, message, generation, expected, SNAG_TERM_PREPARE_SHUTDOWN);
    json_decref(expected);
    return rc;
}

static int
release_update(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(
        json_object_get(message, "session"), SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(
        json_object_get(message, "instance"), SNAG_ID_HEX_LEN);
    const char *operation = snag_json_bounded_string(
        json_object_get(message, "operation_id"), SNAG_ID_HEX_LEN);
    const json_t *cut = json_object_get(message, "cut");
    const char *hash = snag_json_bounded_string(
        json_object_get(cut, "sha256"), SNAG_SHA256_HEX_LEN);
    uint64_t generation, seq, end;
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        !request_id(operation) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        !snag_json_exact_keys(cut, "seq end sha256") ||
        snag_json_integer_u64(cut, "seq", &seq) < 0 || !seq ||
        snag_json_integer_u64(cut, "end", &end) < 0 || !end ||
        !hash || strlen(hash) != SNAG_SHA256_HEX_LEN ||
        !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN))
        return refuse_request(peer, message, "invalid update release");
    json_t *expected = json_pack("{s:s,s:s,s:s,s:O}", "session", session,
        "instance", instance, "operation_id", operation, "cut", cut);
    if (!expected) return -1;
    int rc = admit_scoped_action(
        server, peer, message, generation, expected, SNAG_TERM_RELEASE_UPDATE);
    json_decref(expected);
    return rc;
}

static int
release_context_recovery(struct snag_view_server *server, struct view_peer *peer,
    const json_t *message)
{
    uint64_t generation;
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(
        json_object_get(message, "session"), SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(
        json_object_get(message, "instance"), SNAG_ID_HEX_LEN);
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation)
        return refuse_request(peer, message, "invalid context recovery release");
    json_t *expected = json_copy((json_t *)message);
    if (!expected) return -1;
    json_object_del(expected, "type");
    json_object_del(expected, "id");
    int rc = admit_scoped_action(server, peer, message, generation, expected,
        SNAG_TERM_RELEASE_CONTEXT_RECOVERY);
    json_decref(expected);
    return rc;
}

static int
scoped_control(struct snag_view_server *server, struct view_peer *peer, const json_t *message,
    enum snag_term_action action)
{
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    bool pause = action == SNAG_TERM_PAUSE_ACTIVE_GOALS;
    bool goal = action == SNAG_TERM_GOAL_REPLACE;
    const char *invalid = pause ? "invalid goal pause request" :
        goal ? "invalid goal replacement request" : "invalid primary selection request";
    uint64_t generation;
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation)
        return refuse_request(peer, message, invalid);

    json_t *expected;
    if (pause) {
        json_t *turn = json_object_get(message, "turn_id");
        const char *turn_id = snag_json_bounded_string(turn, SNAG_ID_HEX_LEN);
        uint64_t revision;
        if ((!json_is_null(turn) && !request_id(turn_id)) ||
            snag_json_integer_u64(message, "goal_set_revision", &revision) < 0)
            return refuse_request(peer, message, invalid);
        expected = json_pack("{s:s,s:s,s:O,s:I}", "session", session, "instance", instance,
            "turn_id", turn, "goal_set_revision", (json_int_t)revision);
    } else if (goal) {
        const char *goal_id = snag_json_bounded_string(json_object_get(message, "goal_id"),
            SNAG_ID_HEX_LEN);
        const char *objective = snag_json_bounded_string(json_object_get(message, "objective"),
            SNAG_MAX_GOAL_PROMPT);
        uint64_t revision;
        if (!request_id(goal_id) || !snag_text_valid(objective, 1u, SNAG_MAX_GOAL_PROMPT) ||
            snag_text_blank(objective) ||
            snag_json_integer_u64(message, "goal_set_revision", &revision) < 0)
            return refuse_request(peer, message, invalid);

        char digest[SNAG_SHA256_HEX_LEN + 1u];
        snag_sha256_hex(objective, strlen(objective), digest);
        expected = json_pack("{s:s,s:s,s:I,s:s,s:s}", "session", session, "instance", instance,
            "goal_set_revision", (json_int_t)revision, "goal_id", goal_id,
            "objective_sha256", digest);
    } else {
        const char *revision = snag_json_bounded_string(
            json_object_get(message, "expected_settings_revision"), SNAG_SHA256_HEX_LEN);
        const char *provider = snag_json_bounded_string(json_object_get(message, "provider"),
            SNAG_CONFIG_PROVIDER_NAME_MAX);
        const char *model = snag_json_bounded_string(json_object_get(message, "model"),
            SNAG_MODEL_MAX_BYTES - 1u);
        const char *effort = snag_json_bounded_string(json_object_get(message, "effort"),
            SNAG_EFFORT_MAX_BYTES - 1u);
        if (!revision || strlen(revision) != SNAG_SHA256_HEX_LEN ||
            !snag_hex_is_lower(revision, SNAG_SHA256_HEX_LEN) ||
            !provider || !model || !effort)
            return refuse_request(peer, message, invalid);
        expected = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s}", "session", session, "instance",
            instance, "settings_revision", revision, "provider", provider, "model", model,
            "effort", effort);
    }
    if (!expected) return -1;
    int rc = admit_scoped_action(server, peer, message, generation, expected, action);
    json_decref(expected);
    return rc;
}

static int
submit_direct(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *session = snag_json_bounded_string(
        json_object_get(message, "session"), SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(
        json_object_get(message, "instance"), SNAG_ID_HEX_LEN);
    const char *text = snag_json_bounded_string(json_object_get(message, "text"),
        SNAG_MAX_DIRECT_PROMPT);
    const json_t *protected_direct = json_object_get(message, "protected_direct_revision");
    const char *protected_revision = protected_direct
        ? snag_json_bounded_string(protected_direct, SNAG_SHA256_HEX_LEN)
        : NULL;
    json_t *watermark = json_object_get(message, "watermark");
    const char *hash = snag_json_bounded_string(json_object_get(watermark, "sha256"),
        SNAG_SHA256_HEX_LEN);
    uint64_t generation, seq, end;
    if (!request_id(id) || !request_id(session) || !request_id(instance) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        !snag_json_exact_keys(watermark, "seq end sha256") ||
        snag_json_integer_u64(watermark, "seq", &seq) < 0 || !seq ||
        snag_json_integer_u64(watermark, "end", &end) < 0 || !end ||
        !hash || strlen(hash) != SNAG_SHA256_HEX_LEN ||
        !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN) ||
        (protected_direct && (!protected_revision ||
            strlen(protected_revision) != SNAG_SHA256_HEX_LEN ||
            !snag_hex_is_lower(protected_revision, SNAG_SHA256_HEX_LEN))) ||
        !text || !snag_text_valid(text, 1u, SNAG_MAX_DIRECT_PROMPT) || snag_text_blank(text))
        return refuse_request(peer, message, "invalid direct submission");
    const char *first = text;
    while (isspace((unsigned char)*first)) ++first;
    if (first[0] == '/' && first[1] != '/')
        return refuse_request(peer, message, "invalid direct submission");
    const json_t *private_input = json_object_get(message, "private_input");
    char private_digest[SNAG_SHA256_HEX_LEN + 1u];
    if (private_input && (!server->relay ||
            snag_view_private_input_digest(private_input, text, private_digest) < 0))
        return refuse_request(peer, message, "invalid private submission");
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    snag_sha256_hex(text, strlen(text), digest);
    json_t *expected = json_pack("{s:s,s:s,s:I,s:O,s:s}", "session", session,
        "instance", instance, "generation", (json_int_t)generation,
        "watermark", watermark, "text_sha256", digest);
    if (!expected || (protected_direct && json_object_set_new(expected,
            "protected_direct_revision", json_string(protected_revision)) < 0) ||
        (private_input && json_object_set_new(expected,
            "private_input_sha256", json_string(private_digest)) < 0)) {
        if (expected) json_decref(expected);
        return -1;
    }
    int rc = admit_scoped_action(server, peer, message, generation, expected,
        SNAG_TERM_SUBMIT_DIRECT);
    json_decref(expected);
    return rc;
}

static int
goal_reply(struct snag_view_server *server, struct view_peer *peer, const char *type,
    const char *status)
{
    return reply(peer, json_pack("{s:s,s:s,s:s,s:s,s:I}", "type", type, "status", status,
        "session", server->session, "instance", server->instance,
        "goal_set_revision", (json_int_t)server->goal_revision));
}

static const char *
goal_row_status(const json_t *goal, const char *replacement)
{
    if (replacement) return "replaced";
    switch ((enum snag_goal_status)json_integer_value(json_object_get(goal, "status"))) {
    case SNAG_GOAL_ACTIVE:
        return "active";
    case SNAG_GOAL_PAUSED:
        return "paused";
    case SNAG_GOAL_BLOCKED:
        return "blocked";
    case SNAG_GOAL_COMPLETED:
        return "completed";
    case SNAG_GOAL_CANCELLED:
        return "cancelled";
    case SNAG_GOAL_NONE:
        break;
    }
    return "unknown";
}

static int
goal_page(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const json_t *after = json_object_get(message, "after");
    const json_t *accounting = json_object_get(message, "accounting");
    const json_t *accounts = accounting ? json_object_get(server->goal_work, "goals") : NULL;
    const char *cut = snag_json_bounded_string(after, SNAG_ID_HEX_LEN);
    if (accounting && !json_is_true(accounting))
        return goal_reply(server, peer, "goal_page", "invalid");
    if (!json_is_null(after) && !request_id(cut))
        return goal_reply(server, peer, "goal_page", "invalid");

    void *next = json_object_iter(server->goals);
    if (cut) {
        next = json_object_iter_at(server->goals, cut);
        if (!next) return goal_reply(server, peer, "goal_page", "conflict");
        next = json_object_iter_next(server->goals, next);
    }

    json_t *rows = json_array();
    if (!rows) return -1;
    const char *last = NULL;
    for (size_t count = 0u; next && count < VIEW_GOAL_PAGE_ROWS; ++count) {
        last = json_object_iter_key(next);
        const json_t *goal = json_object_iter_value(next);
        const char *parent = snag_json_string(goal, "parent");
        const char *replacement = snag_json_string(goal, "replaced_by");
        const json_t *account = json_object_get(accounts, last);
        const char *status = goal_row_status(goal, replacement);
        const char *limit = !strcmp(status, "paused") ? snag_goal_limit(account) : NULL;
        if (limit) status = limit;
        json_t *row = json_pack("{s:s,s:s,s:O,s:O,s:O,s:s?,s:s?}", "id", last,
            "status", status, "revision", json_object_get(goal, "revision"),
            "locked", json_object_get(goal, "locked"), "turns", json_object_get(goal, "turns"),
            "parent", parent && *parent ? parent : NULL, "replaced_by", replacement);
        if (row && account) {
            json_t *tokens = json_equal(json_object_get(account, "starts"),
                json_object_get(account, "known")) ? json_object_get(account, "tokens") :
                                                     json_null();
            json_t *elapsed = json_integer_value(json_object_get(account, "time_gaps")) ?
                json_null() : json_object_get(account, "active_ms");
            json_t *budget = json_object_get(account, "token_budget");
            if (json_object_set(row, "token_budget", budget) < 0 ||
                json_object_set(row, "tokens_used", tokens) < 0 ||
                json_object_set(row, "active_ms", elapsed) < 0) {
                json_decref(row);
                row = NULL;
            }
        }
        if (!row || json_array_append_new(rows, row) < 0) {
            json_decref(rows);
            return -1;
        }
        next = json_object_iter_next(server->goals, next);
    }
    return reply(peer, json_pack("{s:s,s:s,s:s,s:s,s:I,s:o,s:s?}", "type", "goal_page",
        "status", "ok", "session", server->session, "instance", server->instance,
        "goal_set_revision", (json_int_t)server->goal_revision, "goals", rows,
        "next", next ? last : NULL));
}

static bool
request_view_read(struct snag_view_server *server, struct view_peer *peer,
    enum snag_term_action action, const json_t *message)
{
    if (server->read_pending || !server->callbacks.turn_input ||
        server->callbacks.turn_input(server->callbacks.opaque, action, 0u, message) < 0)
        return false;
    peer->read_waiting = true;
    server->read_pending = action;
    server->read_peer = peer;
    return true;
}

static int
goal_field(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *id = snag_json_bounded_string(json_object_get(message, "goal_id"), SNAG_ID_HEX_LEN);
    const char *field = snag_json_bounded_string(json_object_get(message, "field"), 16u);
    if (!request_id(id) || !field || !snag_string_in(field, "objective blocker wait_for"))
        return goal_reply(server, peer, "goal_field", "invalid");

    if (server->relay && server->callbacks.goal_policy) {
        return request_view_read(server, peer, SNAG_TERM_GOAL_FIELD, message) ? 0 :
            goal_reply(server, peer, "goal_field", "unavailable");
    }
    const json_t *goal = json_object_get(server->goals, id);
    if (!goal) return goal_reply(server, peer, "goal_field", "missing");
    const char *key = !strcmp(field, "objective") ? "prompt" : field;
    const char *value = snag_json_string(goal, key);
    if (value && (!*value ||
            (!strcmp(field, "wait_for") && !strcmp(value, "unspecified (older goal record)"))))
        value = NULL;
    return reply(peer, json_pack("{s:s,s:s,s:s,s:s,s:I,s:s,s:s,s:s?}", "type", "goal_field",
        "status", "ok", "session", server->session, "instance", server->instance,
        "goal_set_revision", (json_int_t)server->goal_revision, "goal_id", id,
        "field", field, "value", value));
}

static int
read_goals(struct snag_view_server *server, struct view_peer *peer, const json_t *message,
    bool field)
{
    const char *type = field ? "goal_field" : "goal_page";
    bool field_access = server->goal_access || (server->relay && server->callbacks.goal_policy);
    if (field ? !field_access : !server->goal_directory) {
        return goal_reply(server, peer, type, "unavailable");
    }
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    uint64_t revision;
    if (!request_id(session) || !request_id(instance) ||
        snag_json_integer_u64(message, "goal_set_revision", &revision) < 0)
        return goal_reply(server, peer, type, "invalid");
    if (strcmp(session, server->session) || strcmp(instance, server->instance) ||
        revision != server->goal_revision)
        return goal_reply(server, peer, type, "conflict");
    return field ? goal_field(server, peer, message) : goal_page(server, peer, message);
}

static int
read_queue(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    uint64_t after;
    if (!server->relay || !server->callbacks.queue_access || !request_id(session) ||
        !request_id(instance) || strcmp(session, server->session) ||
        strcmp(instance, server->instance) ||
        snag_json_integer_u64(message, "after", &after) < 0 ||
        !request_view_read(server, peer, SNAG_TERM_QUEUE_READ, message))
        return reply(peer, json_pack("{s:s,s:s}", "type", "queue_page", "status", "unavailable"));
    return 0;
}

static int
queue_mutate(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    const char *id = snag_json_bounded_string(json_object_get(message, "id"), SNAG_ID_HEX_LEN);
    const char *queue = snag_json_bounded_string(json_object_get(message, "queue_id"),
        SNAG_ID_HEX_LEN);
    const char *action = snag_json_bounded_string(json_object_get(message, "action"), 8u);
    const json_t *body = json_object_get(message, "text");
    const char *text = snag_json_bounded_string(body, SNAG_MAX_QUEUED_TEXT);
    bool edit = snag_string_in(action, "edit");
    uint64_t generation, creation, revision;
    if (!request_id(id) || !request_id(session) || !request_id(instance) || !request_id(queue) ||
        !snag_string_in(action, "edit withdraw") || edit != (body != NULL) ||
        (edit && (!snag_text_valid(text, 1u, SNAG_MAX_QUEUED_TEXT) || snag_prompt_command(text))) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        snag_json_integer_u64(message, "queue_seq", &creation) < 0 || !creation ||
        snag_json_integer_u64(message, "text_seq", &revision) < 0 || revision < creation)
        return refuse_request(peer, message, "invalid queue mutation");
    json_t *expected = json_pack("{s:s,s:s,s:I,s:s,s:s,s:I,s:I}", "session", session,
        "instance", instance, "generation", (json_int_t)generation, "action", action,
        "queue_id", queue, "queue_seq", (json_int_t)creation, "text_seq", (json_int_t)revision);
    if (!expected) return -1;
    if (edit) {
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        snag_sha256_hex(text, strlen(text), digest);
        if (snag_json_set_new(expected, "text_sha256", json_string(digest)) < 0) {
            json_decref(expected);
            return -1;
        }
    }
    int rc = admit_scoped_action(
        server, peer, message, generation, expected, SNAG_TERM_QUEUE_MUTATE);
    json_decref(expected);
    return rc;
}

static int
read_direct_tail(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *status = "invalid";
    const json_t *bound = json_object_get(message, "watermark");
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    const char *hash = snag_json_bounded_string(json_object_get(bound, "sha256"),
        SNAG_SHA256_HEX_LEN);
    uint64_t seq, end;
    bool available = direct_tail_available(server);
    if (!available || !server->state) {
        status = "unavailable";
    } else if (request_id(session) && request_id(instance) &&
        snag_json_exact_keys(bound, "seq end sha256") &&
        snag_json_integer_u64(bound, "seq", &seq) == 0 && seq &&
        snag_json_integer_u64(bound, "end", &end) == 0 && end &&
        hash && snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN)) {
        if (strcmp(session, server->session) || strcmp(instance, server->instance) ||
            !same_watermark(bound, server->state)) {
            status = "conflict";
        } else if (!server->direct_tail) {
            status = "empty";
        } else {
            int rc = reply(peer, json_pack("{s:s,s:s,s:s,s:s,s:O,s:O}",
                "type", "direct_tail", "status", "ok", "session", server->session,
                "instance", server->instance, "watermark", bound, "tail", server->direct_tail));
            if (!rc) peer->tail_reply = server->direct_tail_revision;
            return rc;
        }
    }
    return reply(peer, json_pack("{s:s,s:s}", "type", "direct_tail", "status", status));
}

static int
snapshot_ready(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    const json_t *bound = json_object_get(message, "watermark");
    const char *hash = snag_json_bounded_string(json_object_get(bound, "sha256"),
        SNAG_SHA256_HEX_LEN);
    uint64_t seq, end, revision;
    const json_t *goals = json_object_get(message, "goal_set_revision");
    if (!server->callbacks.snapshot_ready)
        return reply(peer,
            json_pack("{s:s,s:s}", "type", "snapshot_ready", "status", "unavailable"));
    if (!request_id(session) || !request_id(instance) ||
        !snag_json_exact_keys(bound, "seq end sha256") ||
        snag_json_integer_u64(bound, "seq", &seq) < 0 || !seq ||
        snag_json_integer_u64(bound, "end", &end) < 0 || !end ||
        !hash || !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN) ||
        (goals && (snag_json_integer_u64(message, "goal_set_revision", &revision) < 0 ||
            revision > seq)))
        return reply(peer,
            json_pack("{s:s,s:s}", "type", "snapshot_ready", "status", "invalid"));
    if (strcmp(session, server->session) || strcmp(instance, server->instance))
        return reply(peer,
            json_pack("{s:s,s:s}", "type", "snapshot_ready", "status", "conflict"));
    if (server->read_pending)
        return reply(peer,
            json_pack("{s:s,s:s}", "type", "snapshot_ready", "status", "busy"));
    return request_view_read(server, peer, SNAG_TERM_SNAPSHOT_READY, message) ? 0 :
        reply(peer, json_pack("{s:s,s:s}", "type", "snapshot_ready", "status", "unavailable"));
}

static int
drain_update(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    const char *operation = snag_json_bounded_string(json_object_get(message, "operation_id"),
        SNAG_ID_HEX_LEN);
    uint64_t generation;
    if (!request_id(session) || !request_id(instance) || !request_id(operation) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 ||
        !generation || generation != peer->generation ||
        strcmp(session, server->session) || strcmp(instance, server->instance))
        return refuse(peer, "invalid update drain scope");
    if (!server->relay || !server->callbacks.update_drain || peer->bound ||
        !server->relay->view_reserved || server->relay->view_attached ||
        server->relay->generation != generation)
        return refuse(peer, "update drain requires an unbound reservation");
    if (server->drain_peer == peer) {
        if (strcmp(peer->drain_operation, operation))
            return refuse(peer, "update drain operation changed");
    } else {
        if (server->drain_peer || server->pending ||
            server->callbacks.update_drain(server->callbacks.opaque, generation, true) < 0)
            return refuse(peer, "update drain admission unavailable");
        server->drain_peer = peer;
        memcpy(peer->drain_operation, operation, sizeof(peer->drain_operation));
        peer->deadline = 0u;
    }
    return reply(peer, json_pack("{s:s,s:I,s:s,s:s,s:s}", "type", "update_draining",
        "generation", (json_int_t)generation, "session", session, "instance", instance,
        "operation_id", operation));
}

static int
interrupt_update(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *session = snag_json_bounded_string(json_object_get(message, "session"),
        SNAG_ID_HEX_LEN);
    const char *instance = snag_json_bounded_string(json_object_get(message, "instance"),
        SNAG_ID_HEX_LEN);
    const char *operation = snag_json_bounded_string(json_object_get(message, "operation_id"),
        SNAG_ID_HEX_LEN);
    const json_t *turn_value = json_object_get(message, "turn_id");
    const json_t *goal_pause = json_object_get(message, "goal_pause_proof");
    const char *turn = json_string_value(turn_value);
    uint64_t generation, revision;
    if (server->drain_peer != peer || !server->relay || peer->bound ||
        !server->relay->view_reserved || server->relay->view_attached ||
        !request_id(session) || !request_id(instance) || !request_id(operation) ||
        !turn || (json_string_length(turn_value) &&
            (!request_id(turn) || json_string_length(turn_value) != SNAG_ID_HEX_LEN)) ||
        snag_json_integer_u64(message, "generation", &generation) < 0 || !generation ||
        generation != peer->generation || generation != server->relay->generation ||
        snag_json_integer_u64(message, "goal_set_revision", &revision) < 0 ||
        (goal_pause && (!server->callbacks.update_goal_pause || !json_is_true(goal_pause) ||
            json_string_length(turn_value))) ||
        strcmp(session, server->session) || strcmp(instance, server->instance) ||
        strcmp(operation, peer->drain_operation))
        return refuse(peer, "invalid update interruption scope");
    if (peer->update_interrupt_issued)
        return refuse(peer, "update interruption already issued");
    peer->update_interrupt_issued = true;
    if (!request_view_read(server, peer, SNAG_TERM_UPDATE_INTERRUPT, message))
        return refuse(peer, "update interruption unavailable");
    server->read_goal_pause_proof = goal_pause != NULL;
    return 0;
}

static int
dispatch(struct snag_view_server *server, struct view_peer *peer, const json_t *message)
{
    const char *type = snag_json_string(message, "type");
    if (!type) return snag_errno(EPROTO);
    if (server->drain_peer == peer && !snag_string_in(type, "drain_update interrupt_update"))
        return refuse(peer, "update drain connection is reserved");
    if (peer->hello && !strcmp(type, "irc_read")) return read_irc(server, peer, message);
    const char *fields = !strcmp(type, "hello") ? "type version" :
        (!strcmp(type, "reserve") || !strcmp(type, "reports")) ? "type" :
        !strcmp(type, "receipt") ? "type id" :
        !strcmp(type, "presented") ? "type generation audio" :
        !strcmp(type, "send") ? "type id text" :
        !strcmp(type, "submit_direct") ?
            (json_object_get(message, "protected_direct_revision") ?
                    "type generation id session instance watermark text protected_direct_revision" :
                    "type generation id session instance watermark text") :
        !strcmp(type, "steer") ? "type generation id turn_id text" :
        !strcmp(type, "cancel_turn") ? "type generation id turn_id" :
        !strcmp(type, "pause_active_goals") ?
            "type generation id session instance turn_id goal_set_revision" :
        !strcmp(type, "select_primary") ?
            "type generation id session instance expected_settings_revision provider model effort" :
        !strcmp(type, "direct_tail") ? "type session instance watermark" :
        !strcmp(type, "snapshot_ready") ? "type session instance watermark" :
        !strcmp(type, "queue_read") ? "type session instance after" :
        !strcmp(type, "queue_mutate") ?
            "type generation id session instance action queue_id queue_seq text_seq" :
        !strcmp(type, "goal_read") ? "type session instance goal_set_revision after" :
        !strcmp(type, "goal_field") ? "type session instance goal_set_revision goal_id field" :
        !strcmp(type, "goal_replace") ?
            "type generation id session instance goal_set_revision goal_id objective" :
        !strcmp(type, "goal_mutate") ?
            "type generation id session instance goal_set_revision policy_generation action" :
        !strcmp(type, "goal_policy") ?
            "type generation id session instance goal_set_revision policy_generation "
            "action enabled" :
        !strcmp(type, "release_update") ? "type generation id session instance operation_id cut" :
        !strcmp(type, "release_context_recovery") ?
            "type generation id session instance operation predecessor config_sha256 role "
            "cut boundary" :
        !strcmp(type, "drain_update") ? "type generation session instance operation_id" :
        !strcmp(type, "interrupt_update") ?
            "type generation session instance operation_id turn_id goal_set_revision" :
        !strcmp(type, "prepare_shutdown") ?
            "type generation id session instance watermark" :
        (!strcmp(type, "dictate_done") || !strcmp(type, "dictate_cancel")) ?
            "type generation capture" :
        !strcmp(type, "draft_get") ? "type generation route" :
        !strcmp(type, "draft") ? "type generation route revision edit text cursor" :
        !strcmp(type, "editor_feedback") ? json_object_get(message, "origin") ?
            "type generation kind route label text origin" :
            "type generation kind route label text" :
        !strcmp(type, "command") ? json_object_get(message, "draft_revision") ?
            "type generation id text route draft_revision" : "type generation id text route" :
        (!strcmp(type, "submit") || !strcmp(type, "queue")) ?
            json_object_get(message, "draft_revision") ?
            "type generation id text route draft_revision" : json_object_get(message, "route") ?
            "type generation id text route" : "type generation id text" :
            "type generation";
    bool valid = !strcmp(type, "command") ?
        snag_json_arg_keys(message, fields, "verbosity echoed local capture", NULL, 0u) :
        !strcmp(type, "submit") ?
        snag_json_arg_keys(message, fields, "echoed capture private_input", NULL, 0u) :
        !strcmp(type, "submit_direct") ?
        snag_json_arg_keys(message, fields, "private_input", NULL, 0u) :
        !strcmp(type, "goal_mutate") ?
        snag_json_arg_keys(message, fields, "goal_id objective token_budget update_watermark",
            NULL, 0u) :
        !strcmp(type, "goal_read") ? snag_json_arg_keys(message, fields, "accounting", NULL, 0u) :
        !strcmp(type, "snapshot_ready") ?
        snag_json_arg_keys(message, fields, "goal_set_revision", NULL, 0u) :
        !strcmp(type, "interrupt_update") ?
        snag_json_arg_keys(message, fields, "goal_pause_proof", NULL, 0u) :
        !strcmp(type, "queue_mutate") ?
        snag_json_arg_keys(message, fields, "text", NULL, 0u) :
        !strcmp(type, "queue") ?
        snag_json_arg_keys(message, fields, "echoed capture", NULL, 0u) :
        snag_json_exact_keys(message, fields);
    if (!valid) {
        if (!peer->hello) return snag_errno(EPROTO);
        return refuse_request(peer, message, "unsupported message fields");
    }
    if (!peer->hello) {
        uint64_t version;
        if (strcmp(type, "hello") || snag_json_integer_u64(message, "version", &version) < 0 ||
            version != 1u) return snag_errno(EPROTO);
        peer->hello = true;
        peer->deadline = 0u;
        json_t *capabilities = json_pack("{s:s,s:i,s:s,s:s,s:[s,s,s,s,s,s,s,s,s,s,s,s]}",
            "type", "capabilities", "version", 1, "session", server->session,
            "instance", server->instance, "features",
            "observe", "control", "submit", "cancel", "quit", "receipts", "drafts",
            "commands", "reports", "irc_queries", "irc_channels", "irc_connections");
        json_t *features = json_object_get(capabilities, "features");
        if (features && server->irc_reader &&
            (json_array_append_new(features, json_string("irc_read")) < 0 ||
                json_array_append_new(features, json_string("irc_private_v1")) < 0)) {
            json_decref(capabilities);
            return -1;
        }
        if (features && server->irc_contact &&
            json_array_append_new(features, json_string("irc_contact_v1")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (features && server->callbacks.presented &&
            json_array_append_new(features, json_string("frontend_audio")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (features && server->callbacks.input_control &&
            json_array_append_new(features, json_string("dictation_control")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (features && server->callbacks.feedback &&
            (json_array_append_new(features, json_string("editor_feedback")) < 0 ||
             json_array_append_new(features, json_string("editor_feedback_origin")) < 0)) {
            json_decref(capabilities);
            return -1;
        }
        if (!features || json_array_append_new(features, json_string("terminal_checkpoints")) < 0 ||
            json_array_append_new(features, json_string("terminal_drafts")) < 0 ||
            json_array_append_new(features, json_string("command_verbosity")) < 0 ||
            json_array_append_new(features, json_string("input_echo")) < 0 ||
            json_array_append_new(features, json_string("input_local")) < 0 ||
            json_array_append_new(features, json_string("input_capture")) < 0 ||
            json_array_append_new(features, json_string("command_chains")) < 0 ||
            json_array_append_new(features, json_string("fallback_daybreak")) < 0 ||
            json_array_append_new(features, json_string("send")) < 0 ||
            json_array_append_new(features, json_string("queue")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->callbacks.turn_input &&
            (json_array_append_new(features, json_string("steer")) < 0 ||
                json_array_append_new(features, json_string("cancel_turn")) < 0 ||
                json_array_append_new(features, json_string("pause_active_goals")) < 0 ||
                json_array_append_new(features, json_string("select_primary")) < 0)) {
            json_decref(capabilities);
            return -1;
        }
        if (direct_supported(server) &&
            json_array_append_new(features, json_string("submit_direct")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (direct_tail_available(server) &&
            json_array_append_new(features, json_string("direct_tail")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->goal_directory &&
            json_array_append_new(features, json_string("goal_read")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.goal_policy &&
            (json_array_append_new(features, json_string("goal_policy")) < 0 ||
                json_array_append_new(features, json_string("goal_mutate")) < 0)) {
            json_decref(capabilities);
            return -1;
        }
        if (server->goal_access && server->callbacks.turn_input &&
            json_array_append_new(features, json_string("goal_replace")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.prepare_shutdown &&
            json_array_append_new(features, json_string("prepare_shutdown")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->context_recovery &&
            json_array_append_new(features, json_string("context_recovery_v1")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.update_resume &&
            json_array_append_new(features, json_string("update_resume_v1")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.update_drain &&
            (json_array_append_new(features, json_string("update_drain_v1")) < 0 ||
                json_array_append_new(features, json_string("update_interrupt_v1")) < 0 ||
                (server->callbacks.update_goal_pause &&
                    json_array_append_new(features, json_string("update_goal_pause_v1")) < 0))) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.update_goal_resume &&
            json_array_append_new(features, json_string("update_goal_resume_v1")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.queue_access &&
            (json_array_append_new(features, json_string("queue_read")) < 0 ||
                json_array_append_new(features, json_string("queue_mutate")) < 0)) {
            json_decref(capabilities);
            return -1;
        }
        if (server->relay && server->callbacks.room_reconnect &&
            json_array_append_new(features, json_string("irc_room_reconnect_v1")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (server->callbacks.snapshot_ready &&
            json_array_append_new(features, json_string("snapshot_ready")) < 0) {
            json_decref(capabilities);
            return -1;
        }
        if (!capabilities || json_array_append_new(features,
            json_string(server->relay ? "detach" : "direct")) < 0 ||
            (server->relay &&
            json_array_append_new(features, json_string("terminal_commands")) < 0)) {
            json_decref(capabilities);
            return -1;
        }
        return reply(peer, capabilities);
    }
    if (!strcmp(type, "reports")) {
        peer->reports = true;
        peer->reports_ready = false;
        peer->report_cursor = 0u;
        return 0;
    }
    if (!strcmp(type, "receipt")) {
        const char *id = snag_json_string(message, "id");
        if (!request_id(id)) return refuse(peer, "invalid request ID");
        struct view_receipt *receipt = find_receipt(server, id);
        return reply(peer, receipt ? json_incref(receipt->result) :
            json_pack("{s:s,s:s,s:s}", "type", "result", "id", id, "status", "unknown"));
    }
    if (!strcmp(type, "pause_active_goals"))
        return scoped_control(server, peer, message, SNAG_TERM_PAUSE_ACTIVE_GOALS);
    if (!strcmp(type, "select_primary"))
        return scoped_control(server, peer, message, SNAG_TERM_SELECT_PRIMARY);
    if (!strcmp(type, "direct_tail")) return read_direct_tail(server, peer, message);
    if (!strcmp(type, "snapshot_ready")) return snapshot_ready(server, peer, message);
    if (!strcmp(type, "queue_read")) return read_queue(server, peer, message);
    if (!strcmp(type, "queue_mutate")) return queue_mutate(server, peer, message);
    if (snag_string_in(type, "goal_read goal_field"))
        return read_goals(server, peer, message, !strcmp(type, "goal_field"));
    if (!strcmp(type, "goal_replace"))
        return scoped_control(server, peer, message, SNAG_TERM_GOAL_REPLACE);
    if (!strcmp(type, "goal_policy")) return goal_policy(server, peer, message);
    if (!strcmp(type, "goal_mutate")) return goal_mutate(server, peer, message);
    if (!strcmp(type, "prepare_shutdown")) return prepare_shutdown(server, peer, message);
    if (!strcmp(type, "release_update")) return release_update(server, peer, message);
    if (!strcmp(type, "release_context_recovery"))
        return release_context_recovery(server, peer, message);
    if (!strcmp(type, "drain_update")) return drain_update(server, peer, message);
    if (!strcmp(type, "interrupt_update")) return interrupt_update(server, peer, message);
    if (!strcmp(type, "submit_direct")) return submit_direct(server, peer, message);
    if (!strcmp(type, "send")) return submit(server, peer, message);
    if (!strcmp(type, "reserve")) {
        if (peer->generation || (server->relay &&
            snag_session_relay_view_reserve(server->relay, &peer->generation) < 0))
            return refuse(peer, "session already has a controller or reservation");
        if (!server->relay) peer->generation = 1u;
        peer->deadline = snag_monotonic_ms() + VIEW_HANDSHAKE_MS;
        return reply(peer, json_pack("{s:s,s:I}", "type", "reserved", "generation",
            (json_int_t)peer->generation));
    }
    uint64_t generation;
    if (snag_json_integer_u64(message, "generation", &generation) < 0 ||
        !generation || generation != peer->generation)
        return refuse_request(peer, message, "stale controller generation");
    if (!strcmp(type, "commit")) {
        if (peer->bound || (server->relay &&
            snag_session_relay_view_bind(server->relay, generation) < 0))
            return refuse(peer, "controller cannot bind");
        peer->bound = true;
        peer->deadline = 0u;
        int bound = server->callbacks.bound(server->callbacks.opaque, generation);
        if (bound < 0) return -1;
        return reply(peer, json_pack("{s:s,s:I,s:b}", "type", "bound", "generation",
            (json_int_t)generation, "unrouted_drafts", bound > 0));
    }
    if (!strcmp(type, "detach")) {
        if (!server->relay) {
            return refuse(peer,
                "direct session stays with its workspace; quit the session to exit");
        }
        release_peer(server, peer);
        peer->closing = true;
        return reply(peer, json_pack("{s:s}", "type", "detached"));
    }
    if (!peer->bound) return refuse_request(peer, message, "controller is not bound");
    if (!strcmp(type, "presented")) {
        uint64_t epoch;
        if (!server->callbacks.presented ||
            snag_json_integer_u64(message, "audio", &epoch) < 0 ||
            server->callbacks.presented(server->callbacks.opaque, epoch) < 0)
            return refuse(peer, "frontend presentation is stale");
        return reply(peer, json_pack("{s:s,s:s}", "type", "control", "intent", type));
    }
    if (!strcmp(type, "editor_feedback")) {
        const json_t *label_value = json_object_get(message, "label");
        const char *label = json_string_value(label_value);
        const char *text = snag_json_bounded_string(json_object_get(message, "text"),
            SNAG_MAX_DIRECT_PROMPT + 2u);
        const char *kind = snag_json_bounded_string(json_object_get(message, "kind"), 9u);
        const json_t *route = json_object_get(message, "route");
        const json_t *origin = json_object_get(message, "origin");
        const char *frontend = snag_json_bounded_string(json_object_get(origin, "frontend"),
            SNAG_ID_HEX_LEN);
        uint64_t event;
        if (origin && (!snag_json_exact_keys(origin, "frontend event") || !frontend ||
            !snag_hex_is_lower(frontend, SNAG_ID_HEX_LEN) || strlen(frontend) != SNAG_ID_HEX_LEN ||
            snag_json_integer_u64(origin, "event", &event) < 0 || !event || event > INT64_MAX))
            return refuse(peer, "invalid editor feedback origin");
        if (!label || json_string_length(label_value) >= SNAG_TERM_LABEL_BYTES ||
            strlen(label) != json_string_length(label_value) || !text ||
            !snag_string_in(kind, "choices cancelled echo local") ||
            !writable_route(route) || !server->callbacks.feedback ||
            server->callbacks.feedback(server->callbacks.opaque, route,
                !strcmp(kind, "choices") ? SNAG_TERM_CHOICES :
                    !strcmp(kind, "echo") ? SNAG_TERM_ECHO :
                    !strcmp(kind, "local") ? SNAG_TERM_LOCAL_FEEDBACK : SNAG_TERM_CANCELLED,
                label, text, origin) < 0)
            return refuse(peer, "editor feedback cannot be retained");
        return reply(peer, json_pack("{s:s,s:s}", "type", "control", "intent", type));
    }
    if (!strcmp(type, "draft_get")) {
        const json_t *route = json_object_get(message, "route");
        if (!writable_route(route)) return refuse(peer, "unsupported draft route");
        peer->draft = route_draft(server, route);
        if (!peer->draft) return -1;
        return draft_snapshot(peer, 0u, "snapshot");
    }
    if (!strcmp(type, "draft")) return replace_draft(server, peer, message);
    if (!strcmp(type, "dictate_done") || !strcmp(type, "dictate_cancel")) {
        const json_t *capture = json_object_get(message, "capture");
        if (!server->callbacks.input_control || !json_is_object(capture) ||
            server->callbacks.input_control(server->callbacks.opaque,
                !strcmp(type, "dictate_done") ? SNAG_TERM_DICTATE_DONE :
                    SNAG_TERM_DICTATE_CANCEL, capture) < 0)
            return refuse(peer, "dictation control unavailable");
        return reply(peer, json_pack("{s:s,s:s}", "type", "control", "intent", type));
    }
    if (!strcmp(type, "submit") || !strcmp(type, "command") || !strcmp(type, "queue"))
        return submit(server, peer, message);
    if (!strcmp(type, "steer") || !strcmp(type, "cancel_turn"))
        return turn_input(server, peer, message, !strcmp(type, "cancel_turn"));
    if (!strcmp(type, "cancel") || !strcmp(type, "quit")) {
        if (server->callbacks.control(server->callbacks.opaque, !strcmp(type, "quit")) < 0)
            return refuse(peer, "control unavailable");
        if (!server->relay && !strcmp(type, "quit")) server->direct_quit = true;
        return reply(peer, json_pack("{s:s,s:s}", "type", "control", "intent", type));
    }
    return refuse(peer, "unsupported message");
}

static int
step_peer(struct snag_view_server *server, struct view_peer *peer)
{
    uint64_t now = snag_monotonic_ms();
    if ((peer->deadline && now >= peer->deadline) ||
        (peer->channel.read_deadline && now >= peer->channel.read_deadline) ||
        (peer->channel.write_deadline && now >= peer->channel.write_deadline)) return -1;
    if (peer->channel.output) {
        if (peer->irc_reply_revision && peer->irc_reply_revision != server->revision)
            return -1;
        /* A partially written old tail cannot be completed at a different cut. */
        if (peer->tail_reply) direct_tail_lock(server);
        if (peer->tail_reply && (!direct_tail_available_locked(server) ||
                peer->tail_reply != server->direct_tail_revision)) {
            direct_tail_unlock(server);
            return -1;
        }
        int rc = snag_view_channel_write(&peer->channel);
        if (peer->tail_reply) direct_tail_unlock(server);
        if (rc > 0) peer->tail_reply = peer->irc_reply_revision = 0u;
        return rc < 0 ? -1 : 0;
    }
    if (peer->closing) {
        struct snag_view_local *local = peer->channel.local;
        if (!local) return -1;
        /* A local write puts the final reply in the peer's receive slot.
         * Closing before it is read can make its concurrent write fail first. */
        (void)pthread_mutex_lock(&local->lock);
        bool unread = local->incoming[1u - peer->channel.local_side].used != 0u;
        (void)pthread_mutex_unlock(&local->lock);
        return unread ? 0 : -1;
    }
    if (!peer->irc_read && peer->waiting && !peer->waiting->pending) {
        struct view_receipt *receipt = peer->waiting;
        peer->waiting = NULL;
        return reply(peer, json_incref(receipt->result));
    }
    if (peer->read_waiting) {
        json_t *unexpected = NULL;
        int rc = snag_view_channel_read(&peer->channel, &unexpected);
        json_decref(unexpected);
        return rc == 0 ? 0 : -1;
    }
    if (server->exiting) {
        if (!peer->hello || server->drain_peer == peer) return -1;
        peer->closing = true;
        return reply(peer, json_pack("{s:s,s:i}", "type", "exit",
            "status", (int)server->exit_status));
    }
    if (server->stopping || peer->irc_read) return 0;
    json_t *message = NULL;
    int rc = snag_view_channel_read(&peer->channel, &message);
    if (rc < 0) return -1;
    if (rc) {
        rc = dispatch(server, peer, message);
        json_decref(message);
        return rc;
    }
    if (server->drain_peer == peer) return 0;
    if (peer->hello && peer->revision != server->revision && server->state) {
        peer->revision = server->revision;
        return reply(peer, json_pack("{s:s,s:O}", "type", "state", "state", server->state));
    }
    if (peer->bound && peer->draft && peer->draft_revision != peer->draft->revision)
        return draft_snapshot(peer, 0u, "snapshot");
    if (peer->reports && peer->report_cursor < json_array_size(server->reports))
        return reply(peer, json_incref(json_array_get(server->reports, peer->report_cursor++)));
    if (peer->reports && !peer->reports_ready) {
        peer->reports_ready = true;
        return reply(peer, json_pack("{s:s}", "type", "reports_ready"));
    }
    return 0;
}

static bool
update_interrupt_result_valid(const struct snag_view_server *server, const json_t *result)
{
    const char *type = snag_json_string(result, "type");
    if (strcmp(type, "update_interrupt_accepted"))
        return !strcmp(type, "error") && snag_json_exact_keys(result, "type message");
    if (!server->read_goal_pause_proof)
        return snag_json_exact_keys(result,
            "type generation session instance operation_id turn_id goal_set_revision");

    const json_t *proof = json_object_get(result, "goal_pause_proof");
    const json_t *watermark = json_object_get(proof, "watermark");
    const char *id = snag_json_bounded_string(json_object_get(proof, "goal_id"), SNAG_ID_HEX_LEN);
    const char *hash = snag_json_bounded_string(
        json_object_get(watermark, "sha256"), SNAG_SHA256_HEX_LEN);
    uint64_t prior, revision, policy, pause, seq, end;
    return snag_json_exact_keys(result,
            "type generation session instance operation_id turn_id goal_set_revision "
            "goal_pause_proof") &&
        (json_is_null(proof) ||
            (snag_json_exact_keys(proof, "goal_id revision policy_generation seq watermark") &&
                request_id(id) && snag_json_integer_u64(proof, "revision", &revision) == 0 &&
                revision && snag_json_integer_u64(proof, "policy_generation", &policy) == 0 &&
                snag_json_integer_u64(proof, "seq", &pause) == 0 &&
                snag_json_integer_u64(result, "goal_set_revision", &prior) == 0 && prior < pause &&
                snag_json_exact_keys(watermark, "seq end sha256") &&
                snag_json_integer_u64(watermark, "seq", &seq) == 0 && pause <= seq &&
                snag_json_integer_u64(watermark, "end", &end) == 0 && end && hash &&
                strlen(hash) == SNAG_SHA256_HEX_LEN &&
                snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN)));
}

int
snag_view_server_read_result(struct snag_view_server *server, const json_t *result)
{
    if (!server) return snag_errno(EINVAL);
    if (!server->read_pending) return 0;
    const char *type = snag_json_string(result, "type");
    const char *status = snag_json_string(result, "status");
    bool goal = server->read_pending == SNAG_TERM_GOAL_FIELD;
    bool queue = server->read_pending == SNAG_TERM_QUEUE_READ;
    bool interrupt = server->read_pending == SNAG_TERM_UPDATE_INTERRUPT;
    if (!type || (!interrupt && (!status ||
            strcmp(type, goal ? "goal_field" : queue ? "queue_page" : "snapshot_ready"))))
        return snag_errno(EINVAL);
    bool ok = status && !strcmp(status, "ok");
    bool valid;
    if (interrupt)
        valid = update_interrupt_result_valid(server, result);
    else if (goal)
        valid = snag_json_exact_keys(result, ok
            ? "type status session instance goal_set_revision goal_id field value"
            : "type status session instance goal_set_revision");
    else if (!ok)
        valid = snag_json_exact_keys(result, "type status");
    else if (queue)
        valid = snag_json_exact_keys(
            result, "type status session instance watermark armed entries more");
    else
        valid = snag_json_arg_keys(result, "type status session instance watermark",
            "goal_set_revision", NULL, 0u);
    if (!valid) return snag_errno(EINVAL);
    struct view_peer *peer = server->read_peer;
    server->read_pending = SNAG_TERM_NONE;
    server->read_peer = NULL;
    if (!peer) return 0;
    peer->read_waiting = false;
    return reply(peer, json_incref((json_t *)result));
}

void
snag_view_server_step(struct snag_view_server *server)
{
    if (!server) return;
    int fd = server->stopping || !server->relay ? -1 :
        snag_session_listener_accept(&server->listener);
    if (fd >= 0) {
        struct view_peer *peer = calloc(1u, sizeof(*peer));
        if (!peer) (void)close(fd);
        else {
            snag_view_channel_init(&peer->channel, fd);
            peer->deadline = snag_monotonic_ms() + VIEW_HANDSHAKE_MS;
            peer->next = server->peers;
            server->peers = peer;
        }
    }
    struct view_peer **link = &server->peers;
    while (*link) {
        struct view_peer *peer = *link;
        if (step_peer(server, peer) >= 0) {
            link = &peer->next;
            continue;
        }
        *link = peer->next;
        release_peer(server, peer);
        snag_view_channel_close(&peer->channel);
        free(peer);
        if (!server->relay && !server->stopping && !server->direct_quit) {
            server->direct_quit = true;
            (void)server->callbacks.control(server->callbacks.opaque, true);
        }
    }
}
