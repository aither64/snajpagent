/* SPDX-License-Identifier: GPL-2.0-only */
#include "session_view.h"
#include "fs.h"
#include "irc.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef _WIN32
#include <fcntl.h>

/* Count owner allocations and payload copies without changing the production
 * entry points. JSON's allocator covers its parse/serialize work separately. */
static size_t cost_allocations, cost_bytes, cost_copies, cost_copied;
static json_malloc_t original_malloc;
static pthread_mutex_t *held_tail_mutex;
static unsigned int held_tail_locks;

static void *
count_malloc(size_t bytes)
{
    ++cost_allocations;
    cost_bytes += bytes;
    return original_malloc(bytes);
}

static void *
count_calloc(size_t count, size_t bytes)
{
    ++cost_allocations;
    cost_bytes += count * bytes;
    return calloc(count, bytes);
}

static char *
count_strdup(const char *text)
{
    ++cost_allocations;
    cost_bytes += strlen(text) + 1u;
    ++cost_copies;
    cost_copied += strlen(text) + 1u;
    return strdup(text);
}

static void *
count_memcpy(void *destination, const void *source, size_t bytes)
{
    ++cost_copies;
    cost_copied += bytes;
    return memcpy(destination, source, bytes);
}

static int
count_mutex_lock(pthread_mutex_t *mutex)
{
    if (mutex == held_tail_mutex) {
        ++held_tail_locks;
        return 0;
    }
    return pthread_mutex_lock(mutex);
}

static int
count_mutex_unlock(pthread_mutex_t *mutex)
{
    if (mutex == held_tail_mutex) return 0;
    return pthread_mutex_unlock(mutex);
}

#define calloc count_calloc
#define strdup count_strdup
#undef memcpy
#define memcpy count_memcpy
#define pthread_mutex_lock count_mutex_lock
#define pthread_mutex_unlock count_mutex_unlock
#include "../src/session_view.c"
#undef calloc
#undef strdup
#undef memcpy
#undef pthread_mutex_lock
#undef pthread_mutex_unlock

/* The independent marker must fit the original receipt's padding. */
struct receipt_before_send {
    char id[SNAG_ID_HEX_LEN + 1u], sha256[SNAG_SHA256_HEX_LEN + 1u];
    json_t *result;
    struct view_draft *draft;
    char *command_text;
    bool pending, command, queued, terminal_dispatched;
    int verbosity;
    uint64_t draft_revision, terminal_generation;
    struct view_receipt *next;
};
_Static_assert(sizeof(struct view_receipt) <= sizeof(struct receipt_before_send),
    "send must not grow each retained receipt");

/* The real transport and presentation owner run normally. This engine seam
 * deliberately withholds admission, making edit/commit ordering deterministic
 * without scheduler races or signal stops of production-like worker threads. */
struct engine {
    uint64_t generation, last_submission;
    unsigned int submissions, controls;
};

static int
bound(void *opaque, uint64_t generation)
{
    ((struct engine *)opaque)->generation = generation;
    return 0;
}

static int
engine_submit(void *opaque, const char *id, const char *text, const json_t *route,
    uint64_t generation, bool terminal, bool queued, int verbosity, bool echoed, bool local,
    const json_t *capture, const json_t *private_input)
{
    assert(!queued && verbosity == -1 && !echoed && !local && !capture && !private_input);
    assert(!terminal && route);
    struct engine *engine = opaque;
    assert(strlen(id) == SNAG_ID_HEX_LEN && *text &&
        (!generation || generation == engine->generation));
    engine->last_submission = generation;
    ++engine->submissions;
    return 0;
}

static int
control(void *opaque, bool quit)
{
    (void)quit;
    ++((struct engine *)opaque)->controls;
    return 0;
}

static struct view_peer *
tail_peer(struct snag_view_server *server, struct snag_view_channel *client)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    struct view_peer *peer = calloc(1u, sizeof(*peer));
    assert(peer);
    peer->channel = pair[0];
    snag_view_channel_init(&pair[0], -1);
    *client = pair[1];
    snag_view_channel_init(&pair[1], -1);
    peer->next = server->peers;
    server->peers = peer;
    return peer;
}

static void
drop_tail_peer(struct snag_view_server *server, struct view_peer *peer)
{
    struct view_peer **link = &server->peers;
    while (*link && *link != peer) link = &(*link)->next;
    assert(*link == peer);
    *link = peer->next;
    snag_view_channel_close(&peer->channel);
    free(peer);
}

static json_t *
tail_request(const struct snag_view_server *server, const json_t *state)
{
    return json_pack("{s:s,s:s,s:s,s:O}", "type", "direct_tail", "session",
        server->session, "instance", server->instance, "watermark", state);
}

static json_t *
take_reply(struct snag_view_channel *client)
{
    json_t *reply = NULL;
    assert(snag_view_channel_read(client, &reply) == 1 && reply);
    return reply;
}

static void
test_direct_tail_revocation_fences_writes(void)
{
    static const char hash[] =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    struct engine engine = {0};
    struct snag_view_callbacks callbacks = {
        .bound = bound, .submit = engine_submit, .control = control, .opaque = &engine,
    };
    struct snag_view_server *server = server_new(
        "0123456789abcdef0123456789abcdef", NULL, callbacks);
    assert(server);
    struct snag_session_relay relay = {0};
    server->relay = &relay;
    pthread_mutex_t mutex;
    assert(pthread_mutex_init(&mutex, NULL) == 0);
    bool closed = false;
    snag_view_server_direct_tail_guard(server, &mutex, &closed);
    snag_view_server_direct_tail_access(server, true);

    json_t *state = json_pack("{s:i,s:i,s:s}", "seq", 7, "end", 99, "sha256", hash);
    json_t *tail = json_pack("{s:s}", "phase", "active");
    assert(state && tail);
    snag_view_server_state(server, state, tail);

    /* A presentation-only refresh retains the frozen tail at the same watermark. */
    uint64_t revision = server->revision, tail_revision = server->direct_tail_revision;
    json_t *refresh = json_deep_copy(state);
    assert(refresh && json_object_set_new(refresh, "settings_revision", json_string("new")) == 0);
    snag_view_server_state(server, refresh, NULL);
    assert(server->revision == revision + 1u && server->direct_tail_revision == tail_revision &&
        json_equal(server->direct_tail, tail));
    json_decref(refresh);

    /* A complete positive linearized before closure remains readable. */
    struct snag_view_channel complete;
    struct view_peer *completed = tail_peer(server, &complete);
    json_t *request = tail_request(server, state);
    assert(request && read_direct_tail(server, completed, request) == 0);
    json_decref(request);
    assert(step_peer(server, completed) == 0 && !completed->tail_reply);
    json_t *reply = take_reply(&complete);
    assert(!strcmp(snag_json_string(reply, "status"), "ok"));
    json_decref(reply);
    drop_tail_peer(server, completed);
    snag_view_channel_close(&complete);

    char *large = malloc(2u * SNAG_SESSION_FRAME_MAX + 1u);
    assert(large);
    memset(large, 'x', 2u * SNAG_SESSION_FRAME_MAX);
    large[2u * SNAG_SESSION_FRAME_MAX] = '\0';
    json_t *next = json_pack("{s:i,s:i,s:s}", "seq", 8, "end", 101, "sha256", hash);
    json_t *long_tail = json_pack("{s:s,s:{s:s}}", "phase", "active", "preview", "text", large);
    assert(next && long_tail);
    snag_view_server_state(server, next, long_tail);

    struct snag_view_channel partial, unsent;
    struct view_peer *partial_peer = tail_peer(server, &partial);
    request = tail_request(server, next);
    assert(request && read_direct_tail(server, partial_peer, request) == 0);
    json_decref(request);
    struct view_peer *unsent_peer = tail_peer(server, &unsent);
    request = tail_request(server, next);
    assert(request && read_direct_tail(server, unsent_peer, request) == 0);
    json_decref(request);
    assert(step_peer(server, partial_peer) == 0);
    assert(partial_peer->channel.output_offset > 0u &&
        partial_peer->channel.output_offset < partial_peer->channel.output_len);
    json_t *incomplete = NULL;
    assert(snag_view_channel_read(&partial, &incomplete) == 0 && !incomplete);
    size_t sent = partial_peer->channel.output_offset;

    (void)pthread_mutex_lock(&mutex);
    closed = true;
    (void)pthread_mutex_unlock(&mutex);
    assert(step_peer(server, partial_peer) < 0 && partial_peer->channel.output_offset == sent);
    assert(step_peer(server, unsent_peer) < 0 && unsent_peer->channel.output_offset == 0u);
    drop_tail_peer(server, partial_peer);
    drop_tail_peer(server, unsent_peer);
    assert(snag_view_channel_read(&partial, &incomplete) < 0 && !incomplete);
    assert(snag_view_channel_read(&unsent, &incomplete) < 0 && !incomplete);
    snag_view_channel_close(&partial);
    snag_view_channel_close(&unsent);

    /* Closure changes only this passive read: later requests are explicit and
     * controller traffic keeps using the ordinary server path. */
    struct snag_view_channel unavailable;
    struct view_peer *after = tail_peer(server, &unavailable);
    request = tail_request(server, next);
    assert(request && read_direct_tail(server, after, request) == 0 && !after->tail_reply);
    json_decref(request);
    assert(step_peer(server, after) == 0);
    reply = take_reply(&unavailable);
    assert(!strcmp(snag_json_string(reply, "status"), "unavailable"));
    json_decref(reply);
    drop_tail_peer(server, after);
    snag_view_channel_close(&unavailable);

    struct snag_view_channel controller;
    struct view_peer *controller_peer = tail_peer(server, &controller);
    controller_peer->hello = true;
    controller_peer->generation = 1u;
    controller_peer->bound = true;
    request = json_pack("{s:s,s:i}", "type", "cancel", "generation", 1);
    assert(request && dispatch(server, controller_peer, request) == 0);
    json_decref(request);
    int control_step = step_peer(server, controller_peer);
    if (control_step != 0 || engine.controls != 1u)
        (void)fprintf(stderr, "tail control progress: step=%d controls=%u errno=%d\n",
            control_step, engine.controls, errno);
    assert(control_step == 0 && engine.controls == 1u);
    reply = take_reply(&controller);
    assert(!strcmp(snag_json_string(reply, "type"), "control"));
    json_decref(reply);
    controller_peer->generation = 0u;
    controller_peer->bound = false;
    drop_tail_peer(server, controller_peer);
    snag_view_channel_close(&controller);

    free(large);
    json_decref(long_tail);
    json_decref(next);
    json_decref(tail);
    json_decref(state);
    server->relay = NULL;
    snag_view_server_close(server);
    assert(pthread_mutex_destroy(&mutex) == 0);
}

static void
test_ungranted_hello_ignores_held_tail_mutex(void)
{
    struct engine engine = {0};
    struct snag_view_callbacks callbacks = {
        .bound = bound, .submit = engine_submit, .control = control, .opaque = &engine,
    };
    struct snag_view_server *server = server_new(
        "0123456789abcdef0123456789abcdef", NULL, callbacks);
    assert(server);
    struct snag_session_relay relay = {0};
    server->relay = &relay;
    pthread_mutex_t mutex;
    assert(pthread_mutex_init(&mutex, NULL) == 0);
    bool closed = false;
    snag_view_server_direct_tail_guard(server, &mutex, &closed);
    snag_view_server_direct_tail_access(server, false);

    struct snag_view_channel client;
    struct view_peer *peer = tail_peer(server, &client);
    assert(pthread_mutex_lock(&mutex) == 0);
    held_tail_mutex = &mutex;
    held_tail_locks = 0u;
    json_t *request = json_pack("{s:s,s:i}", "type", "hello", "version", 1);
    assert(request && dispatch(server, peer, request) == 0);
    json_decref(request);
    held_tail_mutex = NULL;
    assert(pthread_mutex_unlock(&mutex) == 0);
    assert(held_tail_locks == 0u);
    assert(step_peer(server, peer) == 0);
    json_t *reply = take_reply(&client);
    assert(!strcmp(snag_json_string(reply, "type"), "capabilities"));
    json_t *features = json_object_get(reply, "features");
    bool tail = false;
    for (size_t i = 0u; i < json_array_size(features); ++i) {
        const char *feature = json_string_value(json_array_get(features, i));
        if (feature && !strcmp(feature, "direct_tail")) tail = true;
    }
    assert(!tail);
    json_decref(reply);
    drop_tail_peer(server, peer);
    snag_view_channel_close(&client);

    server->relay = NULL;
    snag_view_server_close(server);
    assert(pthread_mutex_destroy(&mutex) == 0);
}

static json_t *
exchange(struct snag_view_server *server, struct snag_view_channel *peer,
    json_t *request, const char *type)
{
    assert(request && snag_view_channel_send(peer, request) == 0);
    json_decref(request);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (snag_monotonic_ms() < deadline) {
        if (peer->output) assert(snag_view_channel_write(peer) >= 0);
        snag_view_server_step(server);
        json_t *reply = NULL;
        int rc = snag_view_channel_read(peer, &reply);
        assert(rc >= 0);
        if (rc && !strcmp(snag_json_string(reply, "type"), type)) return reply;
        json_decref(reply);
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(!"owner reply timed out");
    return NULL;
}

static uint64_t
attach(struct snag_view_server *server, struct snag_view_channel *peer, int dir, const char *path)
{
    int fd = snag_session_view_connect(dir, path);
    assert(fd >= 0);
    snag_view_channel_init(peer, fd);
    json_t *reply = exchange(server, peer, json_pack("{s:s,s:i}",
        "type", "hello", "version", 1), "capabilities");
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s}", "type", "reserve"), "reserved");
    uint64_t generation = (uint64_t)json_integer_value(json_object_get(reply, "generation"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I}", "type", "commit",
        "generation", (json_int_t)generation), "bound");
    json_decref(reply);
    return generation;
}

static uint64_t
edit_route(struct snag_view_server *server, struct snag_view_channel *peer,
    uint64_t generation, uint64_t revision, const char *text, const json_t *route)
{
    json_t *reply = exchange(server, peer,
        json_pack("{s:s,s:I,s:O,s:I,s:i,s:s,s:I}", "type", "draft",
        "generation", (json_int_t)generation, "route", route,
        "revision", (json_int_t)revision, "edit", 1, "text", text,
        "cursor", (json_int_t)strlen(text)), "draft");
    assert(!strcmp(snag_json_string(reply, "status"), "accepted"));
    uint64_t next = (uint64_t)json_integer_value(
        json_object_get(json_object_get(reply, "draft"), "revision"));
    assert(next == revision + 1u);
    json_decref(reply);
    return next;
}

static uint64_t
edit(struct snag_view_server *server, struct snag_view_channel *peer,
    uint64_t generation, uint64_t revision, const char *text)
{
    json_t *route = json_string("rollout");
    uint64_t next = edit_route(server, peer, generation, revision, text, route);
    json_decref(route);
    return next;
}

static void
assert_route(struct snag_view_server *server, struct snag_view_channel *peer,
    uint64_t generation, uint64_t revision, const char *text, const json_t *route)
{
    json_t *reply = exchange(server, peer, json_pack("{s:s,s:I,s:O}", "type", "draft_get",
        "generation", (json_int_t)generation, "route", route), "draft");
    json_t *draft = json_object_get(reply, "draft");
    assert(json_equal(json_object_get(draft, "route"), route));
    assert(!strcmp(snag_json_string(draft, "text"), text));
    assert(json_integer_value(json_object_get(draft, "revision")) == (json_int_t)revision);
    assert(json_integer_value(json_object_get(draft, "cursor")) == (json_int_t)strlen(text));
    json_decref(reply);
}

static void
assert_draft(struct snag_view_server *server, struct snag_view_channel *peer,
    uint64_t generation, uint64_t revision, const char *text)
{
    json_t *route = json_string("rollout");
    assert_route(server, peer, generation, revision, text, route);
    json_decref(route);
}

static void
admit_later(struct snag_view_server *server, struct snag_view_channel *peer,
    uint64_t generation, uint64_t revision, const char *id, const char *text)
{
    json_t *reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:I,s:s,s:s}",
        "type", "submit", "generation", (json_int_t)generation, "route", "rollout",
        "draft_revision", (json_int_t)revision, "id", id, "text", text), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "pending"));
    json_decref(reply);
}

static void
assert_receipt(struct snag_view_server *server, struct snag_view_channel *peer,
    const char *id, uint64_t cleared)
{
    json_t *reply = exchange(server, peer, json_pack("{s:s,s:s}", "type", "receipt",
        "id", id), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "committed"));
    assert(json_integer_value(json_object_get(reply, "draft_cleared")) == (json_int_t)cleared);
    json_decref(reply);
}

static void
independent_admission(struct snag_view_server *server, struct snag_view_channel *peer,
    struct engine *engine, uint64_t generation, uint64_t revision)
{
    char *text = malloc(65537u);
    assert(text);
    memset(text, 'x', 65536u);
    text[65536u] = '\0';
    json_free_t original_free;
    json_get_alloc_funcs(&original_malloc, &original_free);
    size_t allocations[2], bytes[2], copies[2], copied[2];
    const char *ids[] = {"66666666666666666666666666666666",
        "77777777777777777777777777777777"};
    for (unsigned int independent = 0u; independent < 2u; ++independent) {
        cost_allocations = cost_bytes = cost_copies = cost_copied = 0u;
        json_set_alloc_funcs(count_malloc, original_free);
        json_t *request = independent ? json_pack("{s:s,s:s,s:s}",
            "type", "send", "id", ids[independent], "text", text) :
            json_pack("{s:s,s:I,s:s,s:s}", "type", "submit",
                "generation", (json_int_t)generation, "id", ids[independent], "text", text);
        assert(request);
        json_t *reply = exchange(server, peer, request, "result");
        assert(!strcmp(snag_json_string(reply, "status"), "pending"));
        json_decref(reply);
        assert(snag_view_server_result(server, ids[independent],
            "committed", 7u + independent, "input_received") == 0);
        assert_receipt(server, peer, ids[independent], 0u);
        json_set_alloc_funcs(original_malloc, original_free);
        allocations[independent] = cost_allocations;
        bytes[independent] = cost_bytes;
        copies[independent] = cost_copies;
        copied[independent] = cost_copied;
        assert(engine->generation == generation);
        assert(engine->last_submission == (independent ? 0u : generation));
        assert_draft(server, peer, generation, revision, "typed while command works");
    }
    (void)printf("semantic admission allocations/bytes/copies/copied "
        "submit=%zu/%zu/%zu/%zu send=%zu/%zu/%zu/%zu\n",
        allocations[0], bytes[0], copies[0], copied[0],
        allocations[1], bytes[1], copies[1], copied[1]);
    assert(allocations[1] <= allocations[0] && bytes[1] <= bytes[0]);
    assert(copies[1] <= copies[0] && copied[1] <= copied[0]);
    unsigned int before = engine->submissions;
    json_t *reply = exchange(server, peer, json_pack("{s:s,s:s,s:s}",
        "type", "send", "id", ids[1], "text", text), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "committed"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:s}",
        "type", "submit", "generation", (json_int_t)generation,
        "id", ids[1], "text", text), "error");
    assert(strstr(snag_json_string(reply, "message"), "already used"));
    json_decref(reply);
    assert(engine->submissions == before);
    free(text);
}

static void
test_admission_edit_order(void)
{
    char *root = snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp",
        "snag-view-draft-XXXXXX");
    assert(root && mkdtemp(root));
    int dir = open(root, O_RDONLY | O_DIRECTORY);
    assert(dir >= 0);
    int lock = snag_create_private_at(dir, "lock", true);
    assert(lock >= 0 && snag_lock_file(lock, false) == 0);
    int pipe_fd[2];
    assert(pipe(pipe_fd) == 0);
    struct snag_session_relay relay;
    assert(snag_session_relay_init(&relay, pipe_fd[0], -1) == 0);
    struct engine engine = {0};
    struct snag_view_callbacks callbacks = {
        .bound = bound, .submit = engine_submit, .control = control, .opaque = &engine,
    };
    struct snag_view_server *server = snag_view_server_open(dir, root, lock,
        "0123456789abcdef0123456789abcdef", &relay, callbacks);
    assert(server);
    struct snag_view_channel peer;
    uint64_t generation = attach(server, &peer, dir, root);
    uint64_t revision = edit(server, &peer, generation, 1u, "first prompt");
    const char *first = "11111111111111111111111111111111";
    admit_later(server, &peer, generation, revision, first, "first prompt");
    revision = edit(server, &peer, generation, revision, "newer draft");
    assert(snag_view_server_result(server, first, "committed", 2u, "input_received") == 0);
    assert_receipt(server, &peer, first, 0u);
    assert_draft(server, &peer, generation, revision, "newer draft");

    const char *second = "22222222222222222222222222222222";
    admit_later(server, &peer, generation, revision, second, "newer draft");
    snag_view_channel_close(&peer);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (engine.generation && snag_monotonic_ms() < deadline) {
        snag_view_server_step(server);
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(!engine.generation);
    generation = attach(server, &peer, dir, root);
    revision = edit(server, &peer, generation, revision, "reconnected edit");
    assert(snag_view_server_result(server, second, "committed", 3u, "steering_added") == 0);
    assert_receipt(server, &peer, second, 0u);
    assert_draft(server, &peer, generation, revision, "reconnected edit");

    const char *third = "33333333333333333333333333333333";
    admit_later(server, &peer, generation, revision, third, "reconnected edit");
    assert(snag_view_server_result(server, third, "committed", 4u, "input_received") == 0);
    assert_receipt(server, &peer, third, revision + 1u);
    assert_draft(server, &peer, generation, revision + 1u, "");
    assert(engine.submissions == 3u);

    const char *command = "44444444444444444444444444444444";
    revision = edit(server, &peer, generation, revision + 1u, "/fast");
    json_t *reply = exchange(server, &peer,
        json_pack("{s:s,s:I,s:s,s:I,s:s,s:s}", "type", "command",
            "generation", (json_int_t)generation, "route", "rollout",
            "draft_revision", (json_int_t)revision, "id", command, "text", "/fast"), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "pending"));
    json_decref(reply);
    revision = edit(server, &peer, generation, revision, "typed while command works");
    json_t *result = json_pack("{s:s,s:s,s:i,s:s}", "id", command,
        "status", "completed", "seq", 5, "outcome", "ok");
    assert(result && snag_view_server_command_result(server, result) == 0);
    json_decref(result);
    reply = exchange(server, &peer, json_pack("{s:s,s:s}", "type", "receipt",
        "id", command), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "completed"));
    assert(json_integer_value(json_object_get(reply, "draft_cleared")) == 0);
    json_decref(reply);
    assert_draft(server, &peer, generation, revision, "typed while command works");
    assert(engine.submissions == 4u);

    struct snag_irc_conversation_target query = {
        .kind = SNAG_IRC_QUERY, .generation = 7u, .identity = SNAG_IRC_OPERATOR};
    (void)snag_strcpy(query.connection, sizeof(query.connection), first);
    (void)snag_strcpy(query.conversation, sizeof(query.conversation), second);
    (void)snag_strcpy(query.peer, sizeof(query.peer), "first-peer");
    json_t *a = snag_irc_conversation_route(&query);
    (void)snag_strcpy(query.conversation, sizeof(query.conversation), third);
    (void)snag_strcpy(query.peer, sizeof(query.peer), "second-peer");
    json_t *b = snag_irc_conversation_route(&query);
    assert(a && b);
    uint64_t a_revision = edit_route(server, &peer, generation, 1u, "same text", a);
    uint64_t b_revision = edit_route(server, &peer, generation, 1u, "same text", b);
    const char *private_id = "55555555555555555555555555555555";
    reply = exchange(server, &peer, json_pack("{s:s,s:I,s:O,s:I,s:s,s:s}",
        "type", "submit", "generation", (json_int_t)generation, "route", a,
        "draft_revision", (json_int_t)a_revision, "id", private_id, "text", "same text"),
        "result");
    assert(!strcmp(snag_json_string(reply, "status"), "pending"));
    json_decref(reply);
    b_revision = edit_route(server, &peer, generation, b_revision, "new second draft", b);
    assert(snag_view_server_result(server, private_id, "committed", 6u, "irc_event_v2") == 0);
    assert_receipt(server, &peer, private_id, a_revision + 1u);
    assert_route(server, &peer, generation, a_revision + 1u, "", a);
    assert_route(server, &peer, generation, b_revision, "new second draft", b);
    assert_draft(server, &peer, generation, revision, "typed while command works");
    reply = exchange(server, &peer, json_pack("{s:s,s:I,s:O,s:I,s:s,s:s}",
        "type", "submit", "generation", (json_int_t)generation, "route", b,
        "draft_revision", (json_int_t)a_revision, "id", private_id, "text", "same text"),
        "error");
    assert(strstr(snag_json_string(reply, "message"), "already used"));
    json_decref(reply);
    assert(engine.submissions == 5u);
    a_revision = edit_route(server, &peer, generation, a_revision + 1u, "first retained", a);
    ++query.generation;
    json_t *renewed = snag_irc_conversation_route(&query);
    assert_route(server, &peer, generation, 1u, "", renewed);
    assert_route(server, &peer, generation, b_revision, "new second draft", b);
    assert_route(server, &peer, generation, a_revision, "first retained", a);
    json_decref(renewed);
    json_decref(a);
    json_decref(b);

    independent_admission(server, &peer, &engine, generation, revision);
    snag_view_channel_close(&peer);
    snag_view_server_close(server);
    snag_session_relay_close(&relay);
    assert(close(pipe_fd[1]) == 0);
    assert(close(lock) == 0);
    assert(snag_unlink_at(dir, "lock", false) == 0);
    assert(close(dir) == 0 && rmdir(root) == 0);
    free(root);
}
#endif /* !_WIN32 */

int
main(void)
{
#ifndef _WIN32
    test_direct_tail_revocation_fences_writes();
    test_ungranted_hello_ignores_held_tail_mutex();
    test_admission_edit_order();
#endif
    (void)puts("session draft ordering: ok");
    return 0;
}
