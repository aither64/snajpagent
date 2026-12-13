/* SPDX-License-Identifier: GPL-2.0-only */
#include "session_view.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static json_t *
receive(struct snag_view_channel *channel)
{
    uint64_t until = snag_monotonic_ms() + 5000u;
    while (snag_monotonic_ms() < until) {
        json_t *value = NULL;
        int rc = snag_view_channel_read(channel, &value);
        assert(rc >= 0);
        if (rc) return value;
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(!"private channel timed out");
    return NULL;
}

static void
send_value(struct snag_view_channel *channel, const json_t *value)
{
    assert(snag_view_channel_send(channel, value) == 0);
    uint64_t until = snag_monotonic_ms() + 5000u;
    while (channel->output && snag_monotonic_ms() < until) {
        assert(snag_view_channel_write(channel) >= 0);
        if (channel->output) assert(snag_sleep_ms(1u) == 0);
    }
    assert(!channel->output);
}

static void *
echo(void *opaque)
{
    struct snag_view_channel *channel = opaque;
    json_t *value = receive(channel);
    send_value(channel, value);
    json_decref(value);
    snag_view_channel_close(channel);
    return NULL;
}

static void
test_pair(void)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    assert(snag_view_channel_opened(&pair[0]) && snag_view_channel_opened(&pair[1]));
    json_t *value = NULL;
    assert(snag_view_channel_read(&pair[0], &value) == 0 && !value);

    size_t length = 3u * SNAG_SESSION_FRAME_MAX;
    char *text = malloc(length + 1u);
    assert(text);
    memset(text, 'a', length);
    memcpy(text + length - 8u, "\"\nžluť", 8u);
    text[length] = '\0';
    json_t *message = json_pack("{s:s}", "text", text);
    assert(message && snag_view_channel_send(&pair[0], message) == 0);
    assert(snag_view_channel_write(&pair[0]) == 0);
    size_t first = pair[0].output_offset;
    assert(first > 0u && first < length);
    assert(snag_view_channel_write(&pair[0]) == 0);
    assert(pair[0].output_offset == first);
    assert(snag_view_channel_send(&pair[0], message) < 0 && errno == EAGAIN);

    pthread_t thread;
    assert(pthread_create(&thread, NULL, echo, &pair[1]) == 0);
    uint64_t until = snag_monotonic_ms() + 5000u;
    while (pair[0].output && snag_monotonic_ms() < until) {
        assert(snag_view_channel_write(&pair[0]) >= 0);
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(!pair[0].output);
    value = receive(&pair[0]);
    assert(json_equal(value, message));
    assert(!strcmp(snag_json_string(value, "text"), text));
    assert(pthread_join(thread, NULL) == 0);
    json_decref(value);
    assert(snag_view_channel_read(&pair[0], &value) < 0 && errno == ECONNRESET);
    assert(snag_view_channel_send(&pair[0], message) == 0);
    assert(snag_view_channel_write(&pair[0]) < 0 && errno == EPIPE);
    snag_view_channel_close(&pair[0]);
    assert(!snag_view_channel_opened(&pair[0]) && !snag_view_channel_opened(&pair[1]));
    snag_view_channel_close(&pair[0]);
    json_decref(message);
    free(text);
}

static void
test_output_reuse(void)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    json_t *message = json_pack("{s:s}", "text", "reused private message");
    assert(message);
    unsigned char *storage = NULL;
    size_t capacity = 0u;
    size_t length = 0u;
    for (unsigned int i = 0u; i < 3u; ++i) {
        assert(snag_view_channel_send(&pair[0], message) == 0);
        if (i) {
            assert(pair[0].encoded.data == storage && pair[0].encoded.cap == capacity);
        } else {
            storage = pair[0].encoded.data;
            capacity = pair[0].encoded.cap;
            assert(storage && capacity);
        }
        length = pair[0].output_len;
        assert(snag_view_channel_write(&pair[0]) == 1);
        assert(!pair[0].output && !pair[0].encoded.len);
        assert(pair[0].encoded.data == storage && pair[0].encoded.cap == capacity);
        for (size_t j = 0u; j < length; ++j) assert(storage[j] == 0u);
        json_t *received = receive(&pair[1]);
        assert(json_equal(received, message));
        json_decref(received);
    }
    json_t *invalid = json_pack("{s:o}", "text", json_stringn_nocheck("\xff", 1u));
    assert(invalid && snag_view_channel_send(&pair[0], invalid) < 0 && errno == EILSEQ);
    assert(!pair[0].output && !pair[0].encoded.len);
    for (size_t i = 0u; i < length; ++i) assert(storage[i] == 0u);
    json_decref(invalid);
    send_value(&pair[0], message);
    json_t *received = receive(&pair[1]);
    assert(json_equal(received, message) && pair[0].encoded.data == storage);
    json_decref(received);
    json_decref(message);
    snag_view_channel_close(&pair[0]);
    snag_view_channel_close(&pair[1]);
}

static void
test_partial_close(void)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    char *text = malloc(2u * SNAG_SESSION_FRAME_MAX + 1u);
    assert(text);
    memset(text, 'b', 2u * SNAG_SESSION_FRAME_MAX);
    text[2u * SNAG_SESSION_FRAME_MAX] = '\0';
    json_t *message = json_pack("{s:s}", "text", text);
    assert(message && snag_view_channel_send(&pair[0], message) == 0);
    json_decref(message);
    free(text);
    assert(snag_view_channel_write(&pair[0]) == 0);
    snag_view_channel_close(&pair[0]);
    json_t *value = NULL;
    assert(snag_view_channel_read(&pair[1], &value) == 0 && !value);
    assert(snag_view_channel_read(&pair[1], &value) < 0 && errno == ECONNRESET);
    snag_view_channel_close(&pair[1]);
}

struct duplex {
    struct snag_view_channel *channel;
    json_t *send, *expected;
};

static void *
exchange_large(void *opaque)
{
    struct duplex *side = opaque;
    /* The server and VM client both finish a write before dispatching input. */
    send_value(side->channel, side->send);
    json_t *received = receive(side->channel);
    assert(json_equal(received, side->expected));
    json_decref(received);
    return NULL;
}

static void
test_duplex(void)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    size_t length = 3u * SNAG_SESSION_FRAME_MAX;
    char *text = malloc(length + 1u);
    assert(text);
    memset(text, 'd', length);
    text[length] = '\0';
    json_t *first = json_pack("{s:s,s:i}", "text", text, "side", 0);
    json_t *second = json_pack("{s:s,s:i}", "text", text, "side", 1);
    assert(first && second);
    free(text);
    struct duplex sides[] = {{&pair[0], first, second}, {&pair[1], second, first}};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, exchange_large, &sides[0]) == 0);
    exchange_large(&sides[1]);
    assert(pthread_join(thread, NULL) == 0);
    snag_view_channel_close(&pair[0]);
    snag_view_channel_close(&pair[1]);
    json_decref(first);
    json_decref(second);
}

struct engine {
    uint64_t generation;
    unsigned int submissions, cancels, quits, dictation_controls;
};

static int
bound(void *opaque, uint64_t generation)
{
    ((struct engine *)opaque)->generation = generation;
    return 0;
}

static int
submit(void *opaque, const char *id, const char *text, const json_t *route,
    uint64_t generation, bool terminal, bool queued, int verbosity, bool echoed, bool local,
    const json_t *capture, const json_t *private_input)
{
    assert(!queued && verbosity == -1 && !echoed && !local && !capture && !private_input);
    struct engine *engine = opaque;
    assert(generation == engine->generation && generation && !terminal);
    assert(strlen(id) == SNAG_ID_HEX_LEN && !strcmp(text, "direct prompt ž"));
    assert(!strcmp(json_string_value(route), "rollout"));
    ++engine->submissions;
    return 0;
}

static int
control(void *opaque, bool quit)
{
    struct engine *engine = opaque;
    if (quit) ++engine->quits;
    else ++engine->cancels;
    return 0;
}

static int
input_control(void *opaque, enum snag_term_action action, const json_t *capture)
{
    struct engine *engine = opaque;
    assert(action == SNAG_TERM_DICTATE_DONE || action == SNAG_TERM_DICTATE_CANCEL);
    assert(json_integer_value(json_object_get(capture, "received")) == 1234);
    ++engine->dictation_controls;
    return 0;
}

static json_t *
exchange(struct snag_view_server *server, struct snag_view_channel *peer,
    json_t *request, const char *type)
{
    assert(request && snag_view_channel_send(peer, request) == 0);
    json_decref(request);
    uint64_t until = snag_monotonic_ms() + 5000u;
    while (snag_monotonic_ms() < until) {
        if (peer->output) assert(snag_view_channel_write(peer) >= 0);
        snag_view_server_step(server);
        json_t *reply = NULL;
        int rc = snag_view_channel_read(peer, &reply);
        assert(rc >= 0);
        if (rc && !strcmp(snag_json_string(reply, "type"), type)) return reply;
        json_decref(reply);
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(!"direct server reply timed out");
    return NULL;
}

static bool
feature(const json_t *reply, const char *name)
{
    const json_t *features = json_object_get(reply, "features");
    for (size_t i = 0u; i < json_array_size(features); ++i)
        if (!strcmp(json_string_value(json_array_get(features, i)), name)) return true;
    return false;
}

static void
test_server(void)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    struct engine engine = {0};
    struct snag_view_callbacks callbacks = {
        .bound = bound, .submit = submit, .control = control, .opaque = &engine,
        .input_control = input_control,
    };
    const char *session = "11111111111111111111111111111111";
    const char *request = "22222222222222222222222222222222";
    struct snag_view_server *server = snag_view_server_direct(&pair[1], session, callbacks);
    assert(server && !snag_view_channel_opened(&pair[1]));
    struct snag_view_channel *peer = &pair[0];
    json_t *reply = exchange(server, peer, json_pack("{s:s,s:i}",
        "type", "hello", "version", 1), "capabilities");
    assert(!strcmp(snag_json_string(reply, "session"), session));
    assert(feature(reply, "direct") && feature(reply, "drafts") && feature(reply, "receipts"));
    assert(!feature(reply, "detach") && !feature(reply, "terminal_commands") &&
        !feature(reply, "submit_direct"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s}", "type", "reserve"), "reserved");
    uint64_t generation = (uint64_t)json_integer_value(json_object_get(reply, "generation"));
    assert(generation && !engine.generation);
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I}", "type", "commit",
        "generation", (json_int_t)generation), "bound");
    json_decref(reply);
    assert(engine.generation == generation && snag_view_server_attached(server));

    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:i,s:i,s:s,s:i}",
        "type", "draft", "generation", (json_int_t)generation, "route", "rollout",
        "revision", 1, "edit", 1, "text", "direct prompt ž", "cursor", 0), "draft");
    assert(!strcmp(snag_json_string(reply, "status"), "accepted"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:s,s:s,s:i}",
        "type", "submit", "generation", (json_int_t)generation, "route", "rollout",
        "id", request, "text", "direct prompt ž", "draft_revision", 2), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "pending") && engine.submissions == 1u);
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:s}", "type", "receipt", "id", request),
        "result");
    assert(!strcmp(snag_json_string(reply, "status"), "pending"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:i,s:i,s:s,s:i}",
        "type", "draft", "generation", (json_int_t)generation, "route", "rollout",
        "revision", 2, "edit", 2, "text", "newer unsent draft", "cursor", 0), "draft");
    json_decref(reply);
    assert(snag_view_server_result(server, request, "committed", 17u, "input_received") == 0);
    reply = exchange(server, peer, json_pack("{s:s,s:s}", "type", "receipt", "id", request),
        "result");
    assert(!strcmp(snag_json_string(reply, "status"), "committed"));
    assert(json_integer_value(json_object_get(reply, "draft_cleared")) == 0);
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s}", "type", "draft_get",
        "generation", (json_int_t)generation, "route", "rollout"), "draft");
    assert(!strcmp(snag_json_string(json_object_get(reply, "draft"), "text"),
        "newer unsent draft"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:s,s:s}",
        "type", "submit", "generation", (json_int_t)generation, "route", "rollout",
        "id", request, "text", "direct prompt ž"), "result");
    assert(!strcmp(snag_json_string(reply, "status"), "committed") && engine.submissions == 1u);
    json_decref(reply);
    /* A receipt identifies the original frontend intent, not just its text. */
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:s,s:s,s:{s:i}}",
        "type", "submit", "generation", (json_int_t)generation, "route", "rollout",
        "id", request, "text", "direct prompt ž", "capture", "turn", 17), "error");
    assert(strstr(snag_json_string(reply, "message"), "already used"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:s,s:s,s:s}",
        "type", "submit", "generation", (json_int_t)generation, "route", "rollout",
        "id", request, "text", "changed request body"), "error");
    assert(strstr(snag_json_string(reply, "message"), "already used"));
    json_decref(reply);
    reply = exchange(server, peer, json_pack("{s:s,s:I}", "type", "cancel",
        "generation", (json_int_t)(generation + 1u)), "error");
    assert(strstr(snag_json_string(reply, "message"), "stale controller"));
    json_decref(reply);
    assert(!engine.cancels && engine.submissions == 1u);

    reply = exchange(server, peer, json_pack("{s:s,s:I}", "type", "detach",
        "generation", (json_int_t)generation), "error");
    assert(strstr(snag_json_string(reply, "message"), "direct session"));
    json_decref(reply);
    assert(snag_view_server_attached(server) && engine.generation == generation && !engine.quits);
    reply = exchange(server, peer, json_pack("{s:s,s:I}", "type", "cancel",
        "generation", (json_int_t)generation), "control");
    json_decref(reply);
    assert(engine.cancels == 1u && !engine.quits);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:{s:i}}", "type", "dictate_done",
        "generation", (json_int_t)generation, "capture", "received", 1234), "control");
    assert(!strcmp(snag_json_string(reply, "intent"), "dictate_done"));
    json_decref(reply);
    assert(engine.dictation_controls == 1u);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:{s:i}}", "type", "dictate_cancel",
        "generation", (json_int_t)(generation + 1u), "capture", "received", 1234), "error");
    json_decref(reply);
    assert(engine.dictation_controls == 1u);
    reply = exchange(server, peer, json_pack("{s:s,s:I,s:{s:i}}", "type", "dictate_cancel",
        "generation", (json_int_t)generation, "capture", "received", 1234), "control");
    json_decref(reply);
    assert(engine.dictation_controls == 2u);
    reply = exchange(server, peer, json_pack("{s:s,s:I}", "type", "quit",
        "generation", (json_int_t)generation), "control");
    json_decref(reply);
    assert(engine.quits == 1u);
    snag_view_server_exit(server, 7u);
    snag_view_server_step(server);
    snag_view_server_step(server);
    /* A client can still finish its draft write before reading EXIT. Keep the
     * local peer open until that final reply leaves its receive slot. */
    snag_view_server_step(server);
    assert(snag_view_server_busy(server));
    json_t *late = json_pack("{s:s,s:I,s:s}", "type", "draft_get",
        "generation", (json_int_t)generation, "route", "rollout");
    assert(late);
    send_value(peer, late);
    json_decref(late);
    reply = receive(peer);
    assert(!strcmp(snag_json_string(reply, "type"), "exit"));
    assert(json_integer_value(json_object_get(reply, "status")) == 7);
    json_decref(reply);
    snag_view_channel_close(peer);
    snag_view_server_step(server);
    assert(!snag_view_server_busy(server) && !engine.generation && engine.quits == 1u);
    snag_view_server_close(server);
}

static void
test_lost_workspace(void)
{
    struct snag_view_channel pair[2];
    assert(snag_view_channel_pair(pair) == 0);
    struct engine engine = {0};
    struct snag_view_callbacks callbacks = {
        .bound = bound, .submit = submit, .control = control, .opaque = &engine,
        .input_control = input_control,
    };
    struct snag_view_server *server = snag_view_server_direct(&pair[1],
        "11111111111111111111111111111111", callbacks);
    assert(server);
    snag_view_channel_close(&pair[0]);
    snag_view_server_step(server);
    assert(engine.quits == 1u && !snag_view_server_busy(server));
    snag_view_server_step(server);
    assert(engine.quits == 1u);
    snag_view_server_close(server);
}

int
main(void)
{
    test_pair();
    test_output_reuse();
    test_partial_close();
    test_duplex();
    test_server();
    test_lost_workspace();
    (void)puts("direct session transport and protocol: ok");
    return 0;
}
