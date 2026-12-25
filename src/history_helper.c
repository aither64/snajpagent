/* SPDX-License-Identifier: GPL-2.0-only */
#include "history_helper.h"
#include "auth.h"
#include "base.h"
#include "context.h"
#include "fs.h"
#include "irc.h"
#include "json.h"
#include "protected_turn.h"
#include "secret.h"
#include "secret_source.h"
#include "session_view.h"
#include "store.h"
#include "store_binary_legacy.h"
#include "store_internal.h"
#include "tools_patch.h"
#include "ui.h"
#include "vm_public.h"
#include "vm_reader.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SNAG_HISTORY_SETUP_BYTES (32u * 1024u)
#define SNAG_HISTORY_REDACTIONS 32u
#define SNAG_HISTORY_REQUEST_BYTES 512u
#define SNAG_HISTORY_TIMING_REQUEST_BYTES 11u /* ,"timing":1 */
#define SNAG_HISTORY_TIMING_REPLY_BYTES 160u
#define SNAG_HISTORY_ACTIVITY_REQUEST_BYTES 13u /* ,"activity":1 */
#define SNAG_HISTORY_TIMER_WAKES_REQUEST_BYTES 16u /* ,"timer_wakes":1 */
#define SNAG_HISTORY_OBJECTIVE_REQUEST_BYTES 320u
#define SNAG_HISTORY_GOAL_FIELDS 6u
#define SNAG_HISTORY_GOAL_FIELDS_REQUEST_BYTES (SNAG_HISTORY_REQUEST_BYTES + 32u + \
    SNAG_HISTORY_GOAL_FIELDS * (SNAG_HISTORY_OBJECTIVE_REQUEST_BYTES + 32u))
#define SNAG_HISTORY_FAILED_DIRECT_REQUEST_BYTES 1024u
#define SNAG_HISTORY_ACTIVITY_REPLY_BYTES 160u
#define SNAG_HISTORY_ACTIVITY_ROWS 16u
#define SNAG_HISTORY_ACTIVITY_ROW_BYTES 256u
/* Includes the mapped summary, status and JSON details with escaping. */
#define SNAG_HISTORY_TOOL_DISPLAY_BYTES 512u
#define SNAG_HISTORY_TOOL_OPERATION_BYTES 256u
#define SNAG_HISTORY_SAFE_INTEGER UINT64_C(9007199254740991)
#define SNAG_HISTORY_ACTIVITY_ITEMS 16384u
#define SNAG_HISTORY_SEALED_REQUEST_BYTES 640u
#define SNAG_HISTORY_FORK_REQUEST_BYTES 768u
#define SNAG_HISTORY_FORK_SEALED_REQUEST_BYTES 896u
/* The interval adds a second watermark, two IDs and a configuration digest. */
#define SNAG_HISTORY_INTERVAL_REQUEST_BYTES 1024u
#define SNAG_HISTORY_INTERVAL_CHAIN_BYTES 4096u
#define SNAG_HISTORY_INTERVAL_ISSUER_BYTES 256u
#define SNAG_HISTORY_PAGE_BYTES (512u * 1024u)
#define SNAG_HISTORY_ROWS 100u

struct history_helper {
    struct snag_vm_reader *reader;
    const char *id;
    bool live;
    struct snag_journal_cursor watermark, native_tail;
    uint64_t cached_before;
    struct snag_buf cached;
};

static int
read_line(char *line, size_t capacity, size_t *length)
{
    *length = 0u;
    for (size_t i = 0u; i < capacity; ++i) {
        int c = fgetc(stdin);
        if (c == '\n') {
            *length = i;
            return 1;
        }
        if (c == EOF) return i || ferror(stdin) ? -1 : 0;
        line[i] = (char)c;
    }
    return -1;
}

static int
append_json(const char *data, size_t size, void *opaque)
{
    return snag_buf_append(opaque, data, size);
}

static int
write_reply(const struct snag_buf *reply)
{
    return snag_write_full(STDOUT_FILENO, reply->data, reply->len);
}

static int
send_error(const char *code)
{
    char line[80];
    int n = snprintf(line, sizeof(line), "{\"type\":\"error\",\"code\":\"%s\"}\n", code);
    return n > 0 && (size_t)n < sizeof(line)
        ? snag_write_full(STDOUT_FILENO, line, (size_t)n) : -1;
}

static json_t *
read_setup(const char **values, struct snag_wire_secrets *secrets)
{
    char line[SNAG_HISTORY_SETUP_BYTES];
    size_t length;
    if (read_line(line, sizeof(line), &length) != 1) {
        snag_secret_clear(line, sizeof(line));
        errno = EINVAL;
        return NULL;
    }
    json_t *setup = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
    snag_secret_clear(line, length);
    const json_t *list = json_object_get(setup, "redactions");
    size_t count = json_array_size(list);
    if (json_object_size(setup) != 1u || !json_is_array(list) || count > SNAG_HISTORY_REDACTIONS)
        goto invalid;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *value = json_array_get(list, i);
        size_t bytes = json_string_length(value);
        values[i] = json_string_value(value);
        if (!values[i] || !bytes || bytes > SNAG_WIRE_SECRET_MAX ||
            strlen(values[i]) != bytes) {
            goto invalid;
        }
    }
    *secrets = (struct snag_wire_secrets){.values = values, .count = count};
    return setup;

invalid:
    json_decref(setup);
    errno = EINVAL;
    return NULL;
}

static void
close_setup(json_t *setup, const struct snag_wire_secrets *secrets)
{
    for (size_t i = 0u; i < secrets->count; ++i) {
        /* These strings belong exclusively to the decoded startup object. */
        snag_secret_clear((char *)secrets->values[i], strlen(secrets->values[i]));
    }
    json_decref(setup);
}

static bool
read_watermark(const json_t *value, struct snag_journal_cursor *tail)
{
    uint64_t sequence, end;
    const char *digest = snag_json_string(value, "sha256");
    if (json_object_size(value) != 3u || !digest ||
        !snag_hex_is_lower(digest, SNAG_SHA256_HEX_LEN) ||
        snag_json_integer_u64(value, "seq", &sequence) < 0 ||
        snag_json_integer_u64(value, "end", &end) < 0 ||
        (!end && (sequence || strspn(digest, "0") != SNAG_SHA256_HEX_LEN)))
        return false;
    *tail = (struct snag_journal_cursor){.offset = (int64_t)end, .next_seq = sequence + 1u};
    memcpy(tail->prev_sha256, digest, sizeof(tail->prev_sha256));
    return true;
}

static bool
same_tail(const struct snag_journal_cursor *a, const struct snag_journal_cursor *b)
{
    return a->next_seq == b->next_seq && a->offset == b->offset &&
        !strcmp(a->prev_sha256, b->prev_sha256);
}

static bool
anchor_matches_tail(
    const struct snag_binary_anchor *anchor, const struct snag_journal_cursor *tail)
{
    static const char hex[] = "0123456789abcdef";
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    for (size_t i = 0u; i < sizeof(anchor->digest); ++i) {
        digest[2u * i] = hex[anchor->digest[i] >> 4u];
        digest[2u * i + 1u] = hex[anchor->digest[i] & 15u];
    }
    digest[SNAG_SHA256_HEX_LEN] = '\0';
    return anchor->next_seq == tail->next_seq && anchor->end == (uint64_t)tail->offset &&
        !strcmp(digest, tail->prev_sha256);
}

static const char *
page_error(int code)
{
    if (code == E2BIG || code == EOVERFLOW || code == ETIMEDOUT) return "limit";
    if (code == ESTALE || code == EINVAL || code == EBADMSG || code == ENOENT)
        return "reset";
    return "unavailable";
}

static const char *
row_role(const char *kind)
{
    if (snag_string_in(kind, "input_received steering_added")) return "user";
    if (snag_string_in(kind, "assistant refusal")) return "assistant";
    if (snag_string_in(kind, "tool_started tool_finished")) return "tool";
    return NULL;
}

static int
row_json(const json_t *block, const char *role, struct snag_buf *encoded)
{
    const char *key = snag_json_string(block, "key");
    const char *text = snag_json_string(block, "text");
    if (!strcmp(role, "tool")) {
        const char *kind = snag_json_string(block, "kind");
        text = !strcmp(kind, "tool_started") ? "Tool started" : "Tool finished";
    }
    if (!key || !*key || strlen(key) > 256u || !text) return snag_errno(EINVAL);

    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    bool clipped = false;
    int rc = snag_vm_plain_preview(&preview, text, strlen(text), &clipped);
    if (!rc) {
        json_t *row = json_pack("{s:s,s:s,s:s#}", "id", key, "role", role,
            "text", preview.len ? (const char *)preview.data : "", preview.len);
        rc = row ? json_dump_callback(row, append_json, encoded, JSON_COMPACT) : -1;
        json_decref(row);
    }
    snag_buf_free(&preview);
    return rc;
}

static size_t
shared_row_bytes(const struct snag_buf *row)
{
    /* The shared JSON projection adds row metadata and escapes HTML scalars. */
    size_t bytes = row->len + 64u;
    for (size_t i = 0u; i < row->len; ++i) {
        const unsigned char *p = row->data + i;
        if (*p == '<' || *p == '>' || *p == '&') bytes += 5u;
        else if (row->len - i >= 3u && p[0] == 0xe2u && p[1] == 0x80u &&
            (p[2] == 0xa8u || p[2] == 0xa9u)) bytes += 3u;
    }
    return bytes;
}

static int
page_json(const char *session, const struct snag_journal_cursor *tail,
    const struct snag_vm_read_result *result, struct snag_buf *out)
{
    /* A whole sequence group is the smallest suffix an exclusive sequence
     * cut can represent. Collect newest groups, then emit chronologically. */
    struct snag_buf rows[SNAG_HISTORY_ROWS] = {0};
    size_t n = json_array_size(result->blocks), count = 0u, bytes = 0u;
    uint64_t next = result->more ? result->cursor.next_seq : 0u, last = 0u;
    int rc = -1;
    while (n) {
        size_t group_count = count;
        uint64_t seq = (uint64_t)json_integer_value(
            json_object_get(json_array_get(result->blocks, n - 1u), "seq"));
        do {
            const json_t *block = json_array_get(result->blocks, --n);
            const char *role = row_role(snag_json_string(block, "kind"));
            if (!role) continue;
            size_t row_bytes = 0u;
            if (count < SNAG_HISTORY_ROWS) {
                rows[count].max = SNAG_HISTORY_PAGE_BYTES;
                rc = row_json(block, role, &rows[count]);
                if (rc < 0) goto out;
                row_bytes = shared_row_bytes(&rows[count]);
            }
            if (count == SNAG_HISTORY_ROWS ||
                row_bytes > SNAG_HISTORY_PAGE_BYTES - 512u - bytes) {
                count = group_count;
                if (!count) {
                    rc = snag_errno(E2BIG);
                    goto out;
                }
                next = last;
                goto encode;
            }
            bytes += row_bytes;
            ++count;
        } while (n && seq == (uint64_t)json_integer_value(
            json_object_get(json_array_get(result->blocks, n - 1u), "seq")));
        if (count != group_count) last = seq;
    }

encode:
    rc = snag_buf_printf(out,
        "{\"type\":\"page\",\"session\":\"%s\",\"watermark\":{"
        "\"seq\":%llu,\"end\":%lld,\"sha256\":\"%s\"},\"next_before\":%llu,"
        "\"more\":%s,\"rows\":[",
        session, (unsigned long long)(tail->next_seq - 1u), (long long)tail->offset,
        tail->prev_sha256, (unsigned long long)next, next ? "true" : "false");
    for (size_t i = count; !rc && i; --i) {
        if (i != count) rc = snag_buf_putc(out, ',');
        if (!rc) rc = snag_buf_append(out, rows[i - 1u].data, rows[i - 1u].len);
    }
    if (!rc) rc = snag_buf_append(out, "]}\n", 3u);
out:
    for (size_t i = 0u; i < SNAG_HISTORY_ROWS; ++i) snag_buf_free(&rows[i]);
    return rc;
}

/* 1 continues the stream, 0 closes after a typed result, -1 is pipe failure. */
static int
read_page(struct history_helper *helper, const json_t *data)
{
    struct snag_vm_read_request req = {.kind = SNAG_VM_READ_HISTORY, .reverse = true,
        .project = true, .canonical = true, .blocks_only = true, .plain = true,
        .no_color = true, .columns = 80u, .verbosity = 1u, .bounded_history = true};
    struct snag_journal_cursor tail = {0};
    const json_t *value = json_object_get(data, "watermark");
    bool known = helper->watermark.next_seq != 0u;
    if (json_object_size(data) != 2u ||
        snag_json_integer_u64(data, "before", &req.before_seq) < 0 ||
        (json_is_null(value)
            ? known || helper->live || req.before_seq
            : !read_watermark(value, &tail) || req.before_seq > tail.next_seq))
        return send_error("invalid") < 0 ? -1 : 1;

    bool same = known && same_tail(&tail, &helper->watermark);
    if (known && !same) {
        if (tail.next_seq < helper->watermark.next_seq && tail.offset < helper->watermark.offset)
            return send_error("expired") < 0 ? -1 : 1;
        if (!helper->live || tail.next_seq <= helper->watermark.next_seq ||
            tail.offset <= helper->watermark.offset)
            return send_error("reset") < 0 ? -1 : 0;
    }
    req.trusted_tail = tail.next_seq != 0u;
    req.tail = snag_vm_cursor_journal(same ? helper->native_tail : tail);
    uint64_t before = req.before_seq ? req.before_seq : tail.next_seq;
    req.tail_only = same && before == helper->cached_before && helper->cached.len;
    memcpy(req.session_id, helper->id, sizeof(req.session_id));

    if (!snag_vm_reader_request(helper->reader, &req) ||
        snag_wakeup_wait(snag_vm_reader_fd(helper->reader), -1) != 1)
        return send_error("unavailable") < 0 ? -1 : 0;
    struct snag_vm_read_result *result = snag_vm_reader_take(helper->reader);
    if (!result) return send_error("unavailable") < 0 ? -1 : 0;
    int error = result->error_number;
    struct snag_journal_cursor native = snag_vm_cursor_canonical(result->tail);
    struct snag_journal_cursor expected = snag_vm_cursor_canonical(req.tail);
    /* The zero SV/1 bound can resolve to the authenticated binary header. */
    if (!error && req.trusted_tail && !same_tail(&native, &expected) &&
        (expected.offset || expected.next_seq != 1u || native.next_seq != 1u))
        error = ESTALE;
    if (!error && (!native.next_seq || native.next_seq - 1u > INT64_MAX)) error = ESTALE;
    if (!tail.next_seq) tail = native;
    if (!error && !req.tail_only) {
        snag_buf_reset(&helper->cached);
        if (page_json(helper->id, &tail, result, &helper->cached) < 0)
            error = errno ? errno : EIO;
    }
    snag_vm_read_result_free(result);
    if (error) return send_error(page_error(error)) < 0 ? -1 : 0;
    helper->watermark = tail;
    helper->native_tail = native;
    helper->cached_before = before ? before : tail.next_seq;
    return write_reply(&helper->cached) < 0 ? -1 : 1;
}

enum forward_status { FORWARD_OK, FORWARD_GAP, FORWARD_LIMIT };

struct forward_item {
    struct snag_vm_preview preview;
    char local_id[SNAG_ID_HEX_LEN + 1u];
    char provider_id[SNAG_MAX_PROVIDER_ID + 1u];
    const char *kind, *phase;
    uint64_t end;
};

struct forward_history {
    struct snag_session view;
    struct snag_journal_cursor watermark, native_tail;
    struct snag_buf cached;
    const struct snag_wire_secrets *secrets;
    struct forward_item rows[SNAG_HISTORY_ROWS];
    enum forward_status status;
    char response_id[SNAG_ID_HEX_LEN + 1u], turn_id[SNAG_ID_HEX_LEN + 1u];
    uint64_t cycle, durable_seq, deadline;
    size_t count, visited;
    bool private_response, rebaseline;
};

#define SNAG_FORWARD_EVENTS 100u
#define SNAG_FORWARD_TIMEOUT_MS 5000u
#define SNAG_HISTORY_SLICE_MS 2500u

static bool
forward_timed_out(void *opaque)
{
    const struct forward_history *forward = opaque;
    return snag_monotonic_ms() >= forward->deadline;
}

static void
forward_clear_preview(struct forward_history *forward, enum forward_status status)
{
    for (size_t i = 0u; i < forward->count; ++i) {
        snag_vm_preview_close(&forward->rows[i].preview);
        snag_secret_clear(forward->rows[i].provider_id, sizeof(forward->rows[i].provider_id));
    }
    forward->count = 0u;
    forward->status = status;
    if (status != FORWARD_OK) forward->rebaseline = true;
}

static void
forward_clear(struct forward_history *forward, enum forward_status status)
{
    forward_clear_preview(forward, status);
    forward->response_id[0] = '\0';
}

static bool
response_closed(const char *type)
{
    return snag_vm_public_state(type) || !strcmp(type, "response_capacity_rejected");
}

static bool
turn_boundary(const char *type)
{
    return snag_string_in(type, "turn_started turn_recovery turn_completed "
        "turn_completed_silent turn_failed turn_interrupted");
}

static bool
durable_event(const char *type, const json_t *data)
{
    if (!strcmp(type, "input_received")) {
        return !json_object_get(data, "origin") && !snag_irc_prompt(snag_json_string(data, "text"));
    }
    return snag_string_in(type, "steering_added tool_started tool_finished "
        "response_completed response_failed response_interrupted response_output_correction");
}

static int
forward_start(struct forward_history *forward, const json_t *data)
{
    const char *id = snag_json_string(data, "response_id");
    const char *turn = snag_json_string(data, "turn_id");
    uint64_t cycle, irc_seq;
    if (forward->response_id[0] || !id || !turn ||
        !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) || !snag_hex_is_lower(turn, SNAG_ID_HEX_LEN) ||
        snag_json_integer_u64(data, "cycle", &cycle) < 0 || !cycle) {
        return snag_errno(EINVAL);
    }
    forward_clear(forward, FORWARD_OK);
    memcpy(forward->response_id, id, sizeof(forward->response_id));
    memcpy(forward->turn_id, turn, sizeof(forward->turn_id));
    forward->cycle = cycle;

    /* Only the zero-IRC lane has an eligible streaming preview. */
    forward->private_response = snag_json_integer_u64(data, "irc_seq", &irc_seq) < 0 || irc_seq;
    return 0;
}

static bool
forward_same_turn(const struct forward_history *forward, const json_t *data)
{
    const char *id = snag_json_string(data, "turn_id");
    return id && !strcmp(id, forward->turn_id);
}

static bool
forward_same_response(const struct forward_history *forward, const json_t *data)
{
    const char *id = snag_json_string(data, "response_id");
    uint64_t cycle;
    return forward->response_id[0] && id && !strcmp(id, forward->response_id) &&
        forward_same_turn(forward, data) &&
        snag_json_integer_u64(data, "cycle", &cycle) == 0 && cycle == forward->cycle;
}

static int
forward_fragment(struct forward_history *forward, const json_t *data, bool preview)
{
    if (forward->status != FORWARD_OK) return 0;
    if (!forward_same_response(forward, data)) return snag_errno(EINVAL);
    if (forward->private_response) return 0;

    const json_t *item = json_object_get(data, "item");
    const char *kind = snag_json_string(item, "kind");
    const char *phase = snag_json_string(item, "phase");
    const char *local = snag_json_string(item, "local_item_id");
    const char *provider = snag_json_string(item, "provider_item_id");
    const char *text = snag_json_string(item, "text");
    size_t length = json_string_length(json_object_get(item, "text"));
    uint64_t ordinal, offset;
    if (!snag_json_exact_keys(item, "kind phase local_item_id provider_item_id text") ||
        !snag_string_in(kind, "assistant refusal") ||
        !snag_string_in(phase, "commentary final_answer") ||
        !local || !snag_hex_is_lower(local, SNAG_ID_HEX_LEN) ||
        !snag_provider_id_valid(provider) ||
        snag_json_integer_u64(data, "index", &ordinal) < 0 || ordinal > forward->count ||
        (ordinal < forward->count && ordinal + 1u != forward->count) ||
        snag_json_integer_u64(data, "offset", &offset) < 0 || offset > SNAG_MAX_PUBLIC_ITEM ||
        !text || !length || length > SNAG_MAX_PUBLIC_ITEM - offset ||
        !snag_utf8_valid((const unsigned char *)text, length, true)) {
        return snag_errno(EINVAL);
    }

    if (ordinal == forward->count) {
        if (offset) return snag_errno(EINVAL);
        if (forward->count == SNAG_HISTORY_ROWS) {
            forward_clear_preview(forward, FORWARD_LIMIT);
            return 0;
        }
        struct forward_item *row = &forward->rows[forward->count++];
        *row = (struct forward_item){
            .kind = !strcmp(kind, "assistant") ? "assistant" : "refusal",
            .phase = !strcmp(phase, "commentary") ? "commentary" : "final_answer"};
        memcpy(row->local_id, local, sizeof(row->local_id));
        memcpy(row->provider_id, provider, strlen(provider) + 1u);
    }
    struct forward_item *row = &forward->rows[ordinal];
    if (offset != row->end || strcmp(kind, row->kind) || strcmp(phase, row->phase) ||
        strcmp(local, row->local_id) || strcmp(provider, row->provider_id)) {
        return snag_errno(EINVAL);
    }
    row->end += length;
    if (!preview) return 0;
    return snag_vm_preview_append(&row->preview, text, length, forward->secrets, forward->deadline);
}

static int
forward_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    (void)state;
    (void)error;
    (void)size;
    struct forward_history *forward = opaque;
    if (forward_timed_out(forward)) return snag_errno(ETIMEDOUT);

    int rc = 0;
    if (!strcmp(type, "response_started")) {
        rc = forward_start(forward, data);
    } else if (!strcmp(type, "response_output")) {
        rc = forward_fragment(forward, data, true);
    } else if (response_closed(type)) {
        if (forward->status == FORWARD_OK && !forward_same_response(forward, data)) {
            return snag_errno(EINVAL);
        }
        forward_clear(forward, FORWARD_OK);
    } else if (turn_boundary(type)) {
        forward_clear(forward, FORWARD_OK);
    }
    if (rc < 0) return -1;
    if (durable_event(type, data)) forward->durable_seq = seq;
    return ++forward->visited == SNAG_FORWARD_EVENTS ? SNAG_JOURNAL_STOP_AFTER : 0;
}

struct forward_lookback {
    struct forward_history *forward;
    uint64_t start;
    size_t visited;
    bool closed, fragment;
};

static int
lookback_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    (void)state;
    (void)data;
    (void)error;
    (void)size;
    struct forward_lookback *lookback = opaque;
    if (forward_timed_out(lookback->forward)) return snag_errno(ETIMEDOUT);
    if (!strcmp(type, "response_started")) {
        lookback->start = seq;
        return SNAG_JOURNAL_STOP_AFTER;
    }
    if (response_closed(type) || turn_boundary(type)) {
        lookback->closed = true;
        return SNAG_JOURNAL_STOP_AFTER;
    }
    if (!strcmp(type, "response_output")) lookback->fragment = true;
    return ++lookback->visited == SNAG_FORWARD_EVENTS ? SNAG_JOURNAL_STOP_AFTER : 0;
}

static int
forward_project(struct forward_history *forward, struct snag_journal_cursor from, bool bootstrap)
{
    char error[128];
    struct snag_session *view = &forward->view;
    if (bootstrap) {
        struct forward_lookback lookback = {.forward = forward};
        uint64_t before;
        if (snag_session_each_event_reverse(view, 0u, SNAG_JOURNAL_PAGE_BYTES, lookback_event,
                &lookback, &before, error, sizeof(error)) < 0) {
            return -1;
        }
        if (!lookback.start) {
            if (lookback.fragment && (lookback.closed || !before)) return snag_errno(EINVAL);
            if (!lookback.closed && before) forward_clear(forward, FORWARD_GAP);
            return 0;
        }
        if (snag_session_history_cursor_before(view, lookback.start, &from, error, sizeof(error)) <
            0) {
            return -1;
        }
    }

    forward->visited = 0u;
    if (snag_session_each_event_forward(view, &from, SNAG_JOURNAL_PAGE_BYTES, forward_event,
            forward, error, sizeof(error)) < 0) {
        return -1;
    }
    if (from.next_seq < view->next_seq) {
        forward_clear(forward, FORWARD_LIMIT);
    } else if (view->next_seq > 1u &&
        (from.next_seq != view->next_seq || from.offset != view->log_end ||
            strcmp(from.prev_sha256, view->prev_sha256))) {
        return snag_errno(EINVAL);
    }
    return 0;
}

static int
forward_json(struct forward_history *forward, const char *id)
{
    struct snag_journal_cursor *tail = &forward->watermark;
    const char *status = forward->status == FORWARD_OK ? "ok"
        : forward->status == FORWARD_GAP ? "gap" : "limit";
    struct snag_buf *reply = &forward->cached;
    snag_buf_reset(reply);
    int rc = snag_buf_printf(reply,
        "{\"type\":\"preview\",\"session\":\"%s\",\"watermark\":{"
        "\"seq\":%llu,\"end\":%lld,\"sha256\":\"%s\"},\"status\":\"%s\","
        "\"durable_seq\":%llu,\"rows\":[",
        id, (unsigned long long)(tail->next_seq - 1u), (long long)tail->offset,
        tail->prev_sha256, status, (unsigned long long)forward->durable_seq);
    for (size_t i = 0u; !rc && i < forward->count; ++i) {
        if (forward_timed_out(forward)) return snag_errno(ETIMEDOUT);
        struct snag_buf text = {.max = SNAG_VM_PREVIEW_BYTES};
        bool clipped;
        rc = snag_vm_preview_snapshot(&forward->rows[i].preview, &text, &clipped);
        char key[SNAG_ID_HEX_LEN + 24u];
        (void)snprintf(key, sizeof(key), "%s/%zu", forward->response_id, i);
        json_t *row = rc < 0 ? NULL : json_pack("{s:s,s:s,s:s#,s:b}", "id", key, "role",
            "assistant", "text", text.len ? (const char *)text.data : "", text.len,
            "clipped", clipped);
        snag_buf_free(&text);
        if (!row) return -1;
        if (i) rc = snag_buf_putc(reply, ',');
        if (!rc) rc = json_dump_callback(row, append_json, reply, JSON_COMPACT);
        json_decref(row);
    }
    return rc < 0 ? -1 : snag_buf_append(reply, "]}\n", 3u);
}

static int
read_forward(struct forward_history *forward, struct snag_store *store,
    const char *id, const json_t *request)
{
    struct snag_journal_cursor tail;
    if (json_object_size(request) != 1u ||
        !read_watermark(json_object_get(request, "watermark"), &tail)) {
        return send_error("invalid") < 0 ? -1 : 1;
    }

    struct snag_session *view = &forward->view;
    bool first = view->log_fd < 0;
    bool same = !first && same_tail(&tail, &forward->watermark);
    if (!first && !same && (tail.next_seq <= forward->watermark.next_seq ||
                               tail.offset <= forward->watermark.offset)) {
        return send_error("reset") < 0 ? -1 : 0;
    }
    forward->deadline = snag_monotonic_ms() + SNAG_FORWARD_TIMEOUT_MS;
    char error[128];
    int rc = first
        ? snag_session_history_open(store, view, id, &tail, error, sizeof(error))
        : snag_session_history_refresh(view, same ? &forward->native_tail : &tail, error,
              sizeof(error));
    if (rc < 0 || forward_timed_out(forward)) goto failed;
    if (!view->binary) return send_error("reset") < 0 ? -1 : 0;
    if (same) return write_reply(&forward->cached) < 0 ? -1 : 1;

    forward->rebaseline = first;
    rc = forward_project(forward, forward->native_tail, first);
    if (rc < 0 && !forward_timed_out(forward) && errno != ETIMEDOUT) goto failed;
    if (rc < 0 || forward_timed_out(forward)) forward_clear(forward, FORWARD_LIMIT);
    forward->watermark = tail;
    forward->native_tail = (struct snag_journal_cursor){
        .offset = view->log_end, .next_seq = view->next_seq};
    memcpy(forward->native_tail.prev_sha256, view->prev_sha256,
        sizeof(forward->native_tail.prev_sha256));
    if (forward->rebaseline) forward->durable_seq = tail.next_seq - 1u;
    rc = forward_json(forward, id);
    if (rc < 0 && errno != EOVERFLOW && errno != ETIMEDOUT) goto failed;
    if (rc < 0 || (forward->status != FORWARD_LIMIT && forward_timed_out(forward))) {
        forward_clear(forward, FORWARD_LIMIT);
        forward->durable_seq = tail.next_seq - 1u;
        if (forward_json(forward, id) < 0) goto failed;
    }
    if (snag_session_history_refresh(view, &forward->native_tail, error, sizeof(error)) < 0) {
        return send_error(page_error(errno)) < 0 ? -1 : 0;
    }
    return write_reply(&forward->cached) < 0 ? -1 : 1;

failed:
    return send_error(forward_timed_out(forward) ? "limit" : page_error(errno)) < 0 ? -1 : 0;
}

static int
run_helper(struct snag_store *store, const char *id, const char *mode)
{
    const char *values[SNAG_HISTORY_REDACTIONS];
    struct snag_wire_secrets secrets = {0};
    json_t *setup = read_setup(values, &secrets);
    if (!setup) {
        (void)send_error("invalid");
        return -1;
    }
    bool forward_mode = !strcmp(mode, "forward");
    struct forward_history *forward = forward_mode ? calloc(1u, sizeof(*forward)) : NULL;
    struct history_helper helper = {.id = id, .live = !strcmp(mode, "live"),
        .cached = {.max = SNAG_HISTORY_PAGE_BYTES}};
    int rc = -1;
    if (forward_mode && forward) {
        snag_session_init(&forward->view);
        forward->view.history_cancel = forward_timed_out;
        forward->view.history_cancel_opaque = forward;
        forward->secrets = &secrets;
        forward->cached.max = SNAG_HISTORY_PAGE_BYTES;
    } else if (!forward_mode) {
        char error[128];
        helper.reader = snag_vm_reader_open(store, &secrets, error, sizeof(error));
        close_setup(setup, &secrets);
        setup = NULL;
    }
    if (!forward && !helper.reader) {
        (void)send_error("unavailable");
        goto out;
    }

    char ready[96];
    int n = snprintf(ready, sizeof(ready), "{\"type\":\"%s\",\"session\":\"%s\"}\n",
        forward ? "forward_ready" : "ready", id);
    if (n > 0 && (size_t)n < sizeof(ready)) {
        rc = snag_write_full(STDOUT_FILENO, ready, (size_t)n);
    }
    while (!rc) {
        char line[SNAG_HISTORY_REQUEST_BYTES];
        size_t length;
        int framed = read_line(line, sizeof(line), &length);
        if (framed <= 0) {
            if (framed < 0) rc = send_error("invalid");
            break;
        }
        json_t *request = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
        int page = forward ? read_forward(forward, store, id, request)
            : read_page(&helper, request);
        json_decref(request);
        if (page <= 0) {
            rc = page;
            break;
        }
    }

out:
    if (forward) {
        forward_clear(forward, FORWARD_OK);
        snag_session_close(&forward->view);
        snag_buf_free(&forward->cached);
        free(forward);
    }
    if (setup) close_setup(setup, &secrets);
    snag_vm_reader_close(helper.reader);
    snag_buf_free(&helper.cached);
    return rc;
}

struct protected_file {
    uint64_t dev, ino;
};

struct protected_initial {
    uint64_t seq, next;
    const char *request;
    struct protected_file directory, journal;
    json_t *input, *first_input, *fragment;
    struct snag_buf streamed;
    char turn[SNAG_ID_HEX_LEN + 1u], response[SNAG_ID_HEX_LEN + 1u];
    char failed_response[SNAG_ID_HEX_LEN + 1u];
    char fallback_provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
    char fallback_model[SNAG_CONFIG_MODEL_MAX];
    char fallback_effort[SNAG_CONFIG_EFFORT_MAX];
    char item[SNAG_ID_HEX_LEN + 1u];
    uint64_t turn_number;
    bool named, options, admitted, closed, fallback_failed, fallback_started, inherited;
};

struct protected_read {
    struct snag_session *view, *snapshot_goals;
    const char *instance;
    struct snag_binary_identity identity;
    struct snag_binary_anchor tail;
    snag_file_info snapshot_journal;
    struct snag_journal_cursor sealed;
    uint64_t last, deadline;
    json_t *proof, *proofs, *rows;
    struct protected_initial *initial;
    unsigned int snapshot;
    bool direct, repeated, has_sealed, sealed_verified, restoring;
};

static bool
protection_timed_out(void *opaque)
{
    const struct protected_read *read = opaque;
    return snag_monotonic_ms() >= read->deadline;
}

static json_t *
protection_bound(const struct snag_binary_anchor *anchor)
{
    static const char hex[] = "0123456789abcdef";
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    for (size_t i = 0u; i < sizeof(anchor->digest); ++i) {
        digest[2u * i] = hex[anchor->digest[i] >> 4u];
        digest[2u * i + 1u] = hex[anchor->digest[i] & 15u];
    }
    digest[SNAG_SHA256_HEX_LEN] = '\0';
    return json_pack("{s:I,s:I,s:s}", "seq", (json_int_t)(anchor->next_seq - 1u),
        "end", (json_int_t)anchor->end, "sha256", digest);
}

json_t *
snag_history_startup(uint64_t end, const char *sha256, const char *context_sha256)
{
    if (end <= SNAG_BINARY_HEADER_SIZE || end > INT64_MAX || !sha256 || !context_sha256 ||
        !snag_hex_is_lower(sha256, SNAG_SHA256_HEX_LEN) ||
        !snag_hex_is_lower(context_sha256, SNAG_SHA256_HEX_LEN))
        return NULL;
    return json_pack("{s:i,s:I,s:s,s:s}", "seq", 1, "end", (json_int_t)end,
        "sha256", sha256, "context_sha256", context_sha256);
}

static bool
startup_valid(const json_t *startup, const struct snag_journal_cursor *watermark)
{
    uint64_t seq, end;
    const char *sha256 = snag_json_bounded_string(json_object_get(startup, "sha256"),
        SNAG_SHA256_HEX_LEN);
    const char *context = snag_json_bounded_string(json_object_get(startup, "context_sha256"),
        SNAG_SHA256_HEX_LEN);
    return snag_json_exact_keys(startup, "seq end sha256 context_sha256") &&
        snag_json_integer_u64(startup, "seq", &seq) == 0 && seq == 1u &&
        snag_json_integer_u64(startup, "end", &end) == 0 && end > SNAG_BINARY_HEADER_SIZE &&
        end <= (uint64_t)watermark->offset &&
        sha256 && context && snag_hex_is_lower(sha256, SNAG_SHA256_HEX_LEN) &&
        snag_hex_is_lower(context, SNAG_SHA256_HEX_LEN);
}

static bool
startup_record_matches(const json_t *startup, const struct snag_binary_record *record,
    const struct snag_binary_anchor *after, const char *type)
{
    if (!type || strcmp(type, "session_created") || record->flags || after->next_seq != 2u)
        return false;
    json_t *bound = protection_bound(after);
    const char *context = snag_json_string(startup, "context_sha256");
    bool matches = bound &&
        json_object_set_new(bound, "context_sha256", json_string(context)) == 0 &&
        json_equal(bound, startup);
    json_decref(bound);
    return matches;
}

static bool
protected_text_valid(const json_t *value)
{
    const char *text = json_string_value(value);
    size_t length = json_string_length(value);
    if (!text || length > SNAG_VM_PREVIEW_BYTES || strlen(text) != length) return false;
    for (size_t at = 0u; at < length;) {
        uint32_t ch;
        size_t bytes = snag_utf8_decode((const unsigned char *)text + at, length - at, &ch);
        if (!bytes || (ch < 32u && ch != '\n' && ch != '\r' && ch != '\t') ||
            (ch >= 127u && ch <= 159u))
            return false;
        at += bytes;
    }
    return true;
}

static const char *
protected_id(const json_t *data, const char *key)
{
    const json_t *value = json_object_get(data, key);
    const char *id = json_string_value(value);
    return id && json_string_length(value) == SNAG_ID_HEX_LEN &&
        snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ? id : NULL;
}

static bool
string_is(const json_t *data, const char *key, const char *expected)
{
    const json_t *value = json_object_get(data, key);
    const char *text = json_string_value(value);
    return text && json_string_length(value) == strlen(expected) && !strcmp(text, expected);
}

static bool
number_is(const json_t *data, const char *key, uint64_t expected)
{
    uint64_t value;
    return snag_json_integer_u64(data, key, &value) == 0 && value == expected;
}

static json_t *
protected_user_row(const struct protected_initial *initial, const json_t *record)
{
    const json_t *input = json_object_get(record, "input");
    const char *request = protected_id(input, "request");
    const json_t *text = json_object_get(input, "text");
    bool valid_source;
    if (initial->turn_number == 1u) {
        valid_source = snag_json_exact_keys(input, "seq request id begin end text") &&
            request && !strcmp(request, initial->request);
    } else if (string_is(input, "source", "submit")) {
        valid_source = snag_json_exact_keys(input, "seq source request id begin end text") &&
            request && strcmp(request, initial->request);
    } else {
        valid_source = snag_json_exact_keys(input, "seq source id begin end text") &&
            string_is(input, "source", "terminal");
    }
    char id[64];
    snprintf(id, sizeof(id), "event/%" PRIu64 "/input_received", initial->seq);
    if (!valid_source || !string_is(record, "turn", initial->turn) ||
        !string_is(input, "id", id) || !number_is(input, "seq", initial->seq) ||
        !number_is(input, "begin", 0u) ||
        !number_is(input, "end", json_string_length(json_object_get(initial->input, "text"))) ||
        !protected_text_valid(text))
        return NULL;
    return json_pack("{s:s,s:s,s:O}", "id", id, "role", "user", "text", text);
}

static json_t *
projection_proof(const struct protected_read *read, const json_t *record_data,
    const struct snag_binary_anchor *terminal, const struct snag_binary_anchor *receipt)
{
    const char *instance = protected_id(record_data, "instance");
    json_t *terminal_bound = protection_bound(terminal);
    json_t *receipt_bound = protection_bound(receipt);
    json_t *proof = instance && terminal_bound && receipt_bound ?
        json_pack("{s:i,s:s,s:O,s:O}", "policy", 1, "instance", instance,
            "terminal", terminal_bound, "receipt", receipt_bound) : NULL;
    json_decref(terminal_bound);
    json_decref(receipt_bound);
    if (!proof) return NULL;
    if (read->initial &&
        (json_object_set(proof, "turn", json_object_get(record_data, "turn")) < 0 ||
            json_object_set(proof, "response", json_object_get(record_data, "response")) < 0))
        goto fail;
    if (read->direct) {
        const json_t *input = json_object_get(record_data, "input");
        const char *request = protected_id(input, "request");
        const char *source = snag_json_string(input, "source");
        json_t *witness = json_pack("{s:O,s:s}", "seq", json_object_get(input, "seq"),
            "source", source ? source : "submit");
        if (!witness) goto fail;
        if (request && json_object_set_new(witness, "request", json_string(request)) < 0) {
            json_decref(witness);
            goto fail;
        }
        if (json_object_set_new(proof, "input", witness) < 0) goto fail;
    }
    return proof;

fail:
    json_decref(proof);
    return NULL;
}

static bool
protected_instance_matches(const struct protected_read *read, const char *instance,
    uint64_t start, uint64_t last)
{
    bool current = !strcmp(instance, read->instance);
    if (!read->has_sealed) return read->restoring || current;
    if (start < read->sealed.next_seq) return last < read->sealed.next_seq && !current;
    return read->sealed_verified && current;
}

static int
verify_projection(struct protected_read *read, const struct snag_binary_record *record,
    const struct snag_binary_anchor *terminal, const struct snag_binary_anchor *receipt,
    const json_t *response)
{
    bool followup = read->direct && read->initial->turn_number > 1u;
    bool composite = record->version == SNAG_BINARY_INITIAL_PROJECTION_VERSION ||
        (followup && record->version == SNAG_BINARY_DIRECT_PROJECTION_VERSION);
    if ((followup && record->version != SNAG_BINARY_DIRECT_PROJECTION_VERSION) ||
        (!composite && (read->initial || record->version != SNAG_BINARY_PUBLIC_PROJECTION_VERSION)))
        return snag_errno(ENOTSUP);
    if (record->flags != SNAG_BINARY_RECORD_OPTIONAL ||
        record->size > SNAG_BINARY_PUBLIC_PROJECTION_BYTES)
        return snag_errno(EBADMSG);
    json_t *record_data = json_loadb((const char *)record->payload, record->size,
        JSON_REJECT_DUPLICATES, NULL);
    json_t *bound = protection_bound(terminal);
    json_t *ranges = snag_vm_terminal_rows(response, NULL, read->deadline);
    const json_t *rows = json_object_get(record_data, "rows");
    uint64_t created_ms;
    int rc = -1;
    int failure = EBADMSG;
    const char *session = snag_json_string(record_data, "session");
    const char *instance = protected_id(record_data, "instance");
    const char *id = snag_json_string(record_data, "response");
    const char *response_id = snag_json_string(response, "response_id");
    if (!snag_json_exact_keys(record_data, composite
            ? "session created_ms instance response policy terminal rows turn input"
            : "session created_ms instance response policy terminal rows") ||
        !session || strcmp(session, read->view->id) || !instance || !id || !response_id ||
        strcmp(id, response_id) ||
        json_string_length(json_object_get(record_data, "session")) != SNAG_ID_HEX_LEN ||
        json_string_length(json_object_get(record_data, "instance")) != SNAG_ID_HEX_LEN ||
        json_string_length(json_object_get(record_data, "response")) != SNAG_ID_HEX_LEN ||
        snag_json_integer_u64(record_data, "created_ms", &created_ms) < 0 ||
        created_ms != read->identity.created_ms ||
        json_integer_value(json_object_get(record_data, "policy")) != 1 ||
        !bound || !json_equal(bound, json_object_get(record_data, "terminal")) ||
        !json_is_array(rows) || !json_array_size(ranges) ||
        json_array_size(rows) != json_array_size(ranges))
        goto done;
    if (read->snapshot) {
        const json_t *input = json_object_get(record_data, "input");
        const json_t *item = json_array_get(json_object_get(response, "items"), 0u);
        const json_t *assistant = json_object_get(json_array_get(rows, 0u), "text");
        if (json_array_size(rows) != 1u || !json_string_length(assistant) ||
            !json_equal(assistant, json_object_get(item, "text")) ||
            !json_equal(json_object_get(input, "text"),
                json_object_get(read->initial->input, "text"))) {
            failure = ENOTSUP;
            goto done;
        }
    }
    if (!protected_instance_matches(read, instance, read->initial ? read->initial->seq : 0u,
            receipt->next_seq - 1u)) {
        goto done;
    }
    if (!read->rows) read->rows = json_array();
    if (!read->rows) goto done;
    if (read->initial) {
        json_t *user = protected_user_row(read->initial, record_data);
        if (!user || json_array_append_new(read->rows, user) < 0) goto done;
    }
    size_t i;
    json_t *row;
    json_array_foreach((json_t *)rows, i, row) {
        const json_t *range = json_array_get(ranges, i);
        const json_t *text = json_object_get(row, "text");
        if (!snag_json_exact_keys(row, "id ordinal begin end text") ||
            !protected_text_valid(text) ||
            !json_equal(json_object_get(row, "id"), json_object_get(range, "id")) ||
            !json_equal(json_object_get(row, "ordinal"), json_object_get(range, "ordinal")) ||
            !json_equal(json_object_get(row, "begin"), json_object_get(range, "begin")) ||
            !json_equal(json_object_get(row, "end"), json_object_get(range, "end")))
            goto done;
        json_t *safe = json_pack("{s:O,s:s,s:O}", "id", json_object_get(range, "id"),
            "role", "assistant", "text", text);
        if (!safe || json_array_append_new(read->rows, safe) < 0) goto done;
    }
    read->proof = projection_proof(read, record_data, terminal, receipt);
    if (read->proof) rc = 0;
done:
    json_decref(ranges);
    json_decref(bound);
    json_decref(record_data);
    if (rc < 0) errno = failure;
    return rc;
}

static int
read_projection(struct protected_read *read, uint64_t seq, const json_t *response)
{
    struct snag_binary_anchor after = read->tail;
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    int rc = snag_errno(ENOTSUP);
    while (after.next_seq > seq + 1u) {
        struct snag_binary_anchor before;
        struct snag_binary_batch batch;
        if (protection_timed_out(read)) {
            rc = snag_errno(ETIMEDOUT);
            break;
        }
        if (snag_binary_batch_previous(
                read->view->log_fd, &after, &scratch, &batch, &before) != 0) {
            rc = snag_errno(EBADMSG);
            break;
        }
        if (before.next_seq <= seq + 1u) {
            struct snag_binary_record record;
            size_t cursor = SNAG_BINARY_BATCH_HEADER_SIZE;
            uint64_t ordinal;
            if (before.next_seq == seq + 1u && batch.count == 1u &&
                snag_binary_record_next(&batch, &cursor, &record, &ordinal) == 0 &&
                ordinal == seq + 1u && record.kind == SNAG_BINARY_PUBLIC_PROJECTION) {
                rc = verify_projection(read, &record, &before, &after, response);
            } else {
                rc = snag_errno(ENOTSUP);
            }
            break;
        }
        after = before;
    }
    snag_buf_free(&scratch);
    return rc;
}

static int
protected_event(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    (void)state;
    (void)error;
    (void)error_size;
    struct protected_read *read = opaque;
    if (seq > read->last) return 1;
    if (protection_timed_out(read)) return snag_errno(ETIMEDOUT);
    if (!strcmp(type, "context_recovery_boundary")) return snag_errno(ENOTSUP);
    if (!strcmp(type, "response_completed")) {
        if (read->proof) return snag_errno(ENOTSUP);
        if (read_projection(read, seq, data) < 0) return -1;
    } else if (row_role(type) || snag_string_in(type,
            "input_timer_received irc_admitted response_output response_output_correction "
            "response_failed response_interrupted")) {
        return snag_errno(ENOTSUP);
    }
    return seq == read->last ? SNAG_JOURNAL_STOP_AFTER : 0;
}

static bool
initial_turn_matches(const struct protected_initial *initial, const json_t *data)
{
    const json_t *input = initial->input;
    const json_t *config = json_object_get(data, "config");
    uint64_t local_turn = initial->turn_number - (initial->inherited ? 1u : 0u);
    return input && number_is(data, "turn_number", local_turn) &&
        string_is(data, "input_kind", "direct") && !json_object_get(data, "content") &&
        json_equal(json_object_get(input, "text"), json_object_get(data, "text")) &&
        json_equal(json_object_get(input, "model"), json_object_get(config, "model")) &&
        json_equal(json_object_get(input, "provider"), json_object_get(config, "provider")) &&
        json_equal(json_object_get(input, "effort"), json_object_get(config, "effort")) &&
        json_equal(json_object_get(input, "read_only"), json_object_get(data, "read_only")) &&
        !json_array_size(json_object_get(data, "instructions"));
}

static bool
initial_response_matches(const struct protected_initial *initial, const json_t *data)
{
    return initial->response[0] &&
        number_is(data, "cycle", initial->fallback_started ? 2u : 1u) &&
        string_is(data, "turn_id", initial->turn) &&
        string_is(data, "response_id", initial->response);
}

static bool
protected_structured_response(const json_t *data)
{
    const json_t *items = json_object_get(data, "items");
    const json_t *continuation = json_object_get(data, "continuation");
    const char *scope = snag_json_string(data, "continuation_scope");
    if (!scope || !snag_hex_is_lower(scope, SNAG_SHA256_HEX_LEN) ||
        json_array_size(items) != 1u || !json_array_size(continuation) ||
        !snag_response_continuation_valid(continuation, 1u))
        return false;
    struct snag_response_graph graph = {.items = (json_t *)items, .count = 1u};
    struct snag_response_item final = snag_response_graph_item(&graph, 0u);
    return final.kind == SNAG_ITEM_ASSISTANT && final.phase == SNAG_PHASE_FINAL_ANSWER &&
        final.provider_item_id && final.text;
}

static bool
fragment_matches(const json_t *first, const json_t *item)
{
    return json_equal(json_object_get(first, "kind"), json_object_get(item, "kind")) &&
        json_equal(json_object_get(first, "phase"), json_object_get(item, "phase")) &&
        json_equal(json_object_get(first, "provider_item_id"),
            json_object_get(item, "provider_item_id"));
}

static int
read_initial_fragment(struct protected_initial *initial, const json_t *data)
{
    const json_t *item = json_object_get(data, "item");
    const char *text = snag_json_string(item, "text");
    size_t bytes = json_string_length(json_object_get(item, "text"));
    if (!number_is(data, "index", 0u) || !number_is(data, "offset", initial->streamed.len) ||
        !text || !bytes || strlen(text) != bytes ||
        !snag_string_in(snag_json_string(item, "kind"), "assistant refusal") ||
        (initial->fragment && (!fragment_matches(initial->fragment, item) ||
            !json_equal(json_object_get(initial->fragment, "local_item_id"),
                json_object_get(item, "local_item_id")))))
        return snag_errno(ENOTSUP);
    if (!initial->fragment) initial->fragment = json_incref((json_t *)item);
    return snag_buf_append(&initial->streamed, text, bytes);
}

static const char *
initial_final_item(const struct protected_read *read, const json_t *data)
{
    const struct protected_initial *initial = read->initial;
    const json_t *items = json_object_get(data, "items");
    if (!string_is(data, "status", "completed") || json_array_size(items) != 1u)
        return NULL;
    const json_t *item = json_array_get(items, 0u);
    const json_t *value = json_object_get(item, "text");
    const char *text = json_string_value(value);
    if (!snag_string_in(snag_json_string(item, "kind"),
            read->snapshot ? "assistant" : "assistant refusal") ||
        !string_is(item, "phase", "final_answer") || !text ||
        (initial->fragment &&
            (!fragment_matches(initial->fragment, item) ||
                initial->streamed.len > json_string_length(value) ||
                memcmp(initial->streamed.data, text, initial->streamed.len))))
        return NULL;
    return protected_id(item, "local_item_id");
}

static int
initial_selection_changed(struct protected_initial *initial, const json_t *data)
{
    static const char *const fields[] = {"provider", "model", "effort"};
    if (!initial->first_input ||
        !snag_json_exact_keys(data,
            "new_effort new_model new_provider old_effort old_model old_provider"))
        return snag_errno(ENOTSUP);
    for (size_t i = 0u; i < sizeof(fields) / sizeof(*fields); ++i) {
        char old_key[32], new_key[32];
        int old_n = snprintf(old_key, sizeof(old_key), "old_%s", fields[i]);
        int new_n = snprintf(new_key, sizeof(new_key), "new_%s", fields[i]);
        const json_t *old_value = old_n > 0 && (size_t)old_n < sizeof(old_key)
            ? json_object_get(data, old_key) : NULL;
        const json_t *new_value = new_n > 0 && (size_t)new_n < sizeof(new_key)
            ? json_object_get(data, new_key) : NULL;
        const char *text = json_string_value(new_value);
        if (!json_equal(old_value, json_object_get(initial->first_input, fields[i])) ||
            !text || !json_string_length(new_value) ||
            strlen(text) != json_string_length(new_value))
            return snag_errno(ENOTSUP);
    }
    for (size_t i = 0u; i < sizeof(fields) / sizeof(*fields); ++i) {
        char key[32];
        int n = snprintf(key, sizeof(key), "new_%s", fields[i]);
        if (n <= 0 || (size_t)n >= sizeof(key) ||
            json_object_set(initial->first_input, fields[i], json_object_get(data, key)) < 0)
            return -1;
    }
    return 0;
}

static int
protected_initial_event(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    (void)state;
    struct protected_read *read = opaque;
    struct protected_initial *initial = read->initial;
    if (protection_timed_out(read)) return snag_errno(ETIMEDOUT);
    if (!strcmp(type, "context_recovery_boundary")) return snag_errno(ENOTSUP);
    if (seq != initial->next || seq > read->last) return snag_errno(ENOTSUP);
    ++initial->next;
    if (seq == 1u) {
        if (strcmp(type, "session_created")) return snag_errno(ENOTSUP);
        if (!read->snapshot_goals) return 0;
        return snag_store_reduce_event(read->snapshot_goals, type, data, seq, error, error_size);
    }
    if (!strcmp(type, "session_checkpoint")) return 0;
    if (read->snapshot_goals && initial->closed &&
        snag_string_in(type, "goal_started goal_replaced goal_reworded goal_lock_changed "
                             "goal_paused goal_blocked goal_completed goal_resumed goal_cancelled"))
        return snag_store_reduce_event(read->snapshot_goals, type, data, seq, error, error_size);
    if (read->repeated && initial->closed && !strcmp(type, "model_selection_changed"))
        return initial_selection_changed(initial, data);
    if (read->repeated && initial->closed && strcmp(type, "input_received"))
        return snag_errno(ENOTSUP);
    if (initial->turn_number == 1u && !initial->closed && !initial->input &&
        !initial->named && !initial->options &&
        !strcmp(type, "session_named")) {
        initial->named = true;
        return 0;
    }
    if (initial->turn_number == 1u && !initial->closed && !initial->input && !initial->options &&
        !strcmp(type, "session_options")) {
        initial->options = true;
        return 0;
    }
    if (!strcmp(type, "input_received") && read->direct && initial->closed &&
        (read->repeated || initial->turn_number == 1u)) {
        ++initial->turn_number;
        initial->seq = seq;
        initial->closed = initial->admitted = false;
        initial->turn[0] = initial->response[0] = initial->item[0] = '\0';
        initial->failed_response[0] = initial->fallback_provider[0] = '\0';
        initial->fallback_model[0] = initial->fallback_effort[0] = '\0';
        initial->fallback_failed = initial->fallback_started = false;
        if (!read->repeated) initial->first_input = initial->input;
        json_decref(initial->fragment);
        initial->input = initial->fragment = NULL;
        snag_buf_free(&initial->streamed);
        initial->streamed.max = SNAG_MAX_PUBLIC_ITEM;
        json_decref(read->proof);
        read->proof = NULL;
    }
    if (!strcmp(type, "input_received") && !initial->input) {
        const json_t *text = json_object_get(data, "text");
        if (seq != initial->seq) return snag_errno(EBADMSG);
        if (!json_string_length(text) || !json_is_string(text) ||
            json_object_get(data, "origin") || json_object_get(data, "content") ||
            json_array_size(json_object_get(data, "instructions")) ||
            (initial->first_input &&
                (!json_is_false(json_object_get(data, "read_only")) ||
                    !json_equal(json_object_get(initial->first_input, "provider"),
                        json_object_get(data, "provider")) ||
                    !json_equal(json_object_get(initial->first_input, "model"),
                        json_object_get(data, "model")) ||
                    !json_equal(json_object_get(initial->first_input, "effort"),
                        json_object_get(data, "effort")))))
            return snag_errno(ENOTSUP);
        initial->input = json_incref((json_t *)data);
    } else if (!strcmp(type, "turn_started") && !initial->turn[0]) {
        const char *id = protected_id(data, "turn_id");
        if (!id || !initial_turn_matches(initial, data) ||
            (!read->repeated && initial->turn_number == 2u &&
                string_is(json_array_get(read->proofs, 0u), "turn", id)))
            return snag_errno(ENOTSUP);
        memcpy(initial->turn, id, sizeof(initial->turn));
    } else if (!strcmp(type, "input_admitted") && !initial->admitted &&
        initial->turn[0] && !initial->response[0] &&
        string_is(data, "turn_id", initial->turn) &&
        json_is_array(json_object_get(data, "steering_ids")) &&
        !json_array_size(json_object_get(data, "steering_ids"))) {
        initial->admitted = true;
    } else if (!strcmp(type, "response_started") && !initial->response[0] && initial->admitted) {
        const char *id = protected_id(data, "response_id");
        bool serving = initial->fallback_started
            ? number_is(data, "cycle", 2u) &&
                string_is(data, "provider", initial->fallback_provider) &&
                string_is(data, "model", initial->fallback_model) &&
                string_is(data, "effort", initial->fallback_effort) &&
                strcmp(id ? id : "", initial->failed_response)
            : number_is(data, "cycle", 1u) &&
                json_equal(json_object_get(data, "provider"),
                    json_object_get(initial->input, "provider")) &&
                json_equal(json_object_get(data, "model"),
                    json_object_get(initial->input, "model")) &&
                json_equal(json_object_get(data, "effort"),
                    json_object_get(initial->input, "effort"));
        if (!id || !serving || !string_is(data, "turn_id", initial->turn) ||
            !number_is(data, "irc_seq", 0u) ||
            json_array_size(json_object_get(data, "steering_ids")) ||
            (!read->repeated && initial->turn_number == 2u &&
                string_is(json_array_get(read->proofs, 0u), "response", id)))
            return snag_errno(ENOTSUP);
        memcpy(initial->response, id, sizeof(initial->response));
    } else if (!strcmp(type, "response_output") && !read->proof &&
        initial_response_matches(initial, data)) {
        return read_initial_fragment(initial, data);
    } else if (!strcmp(type, "response_failed") && !read->proof &&
        !initial->fallback_failed && !initial->fragment && !initial->streamed.len &&
        initial_response_matches(initial, data)) {
        const char *message = snag_json_string(data, "message");
        if (!snag_json_exact_keys(data,
                "class cycle message new_input partial_public policy_stopped response_id "
                "retry_count turn_id turn_retry_attempts") ||
            !string_is(data, "class", "provider") || !message ||
            json_array_size(json_object_get(data, "partial_public")) ||
            !json_is_false(json_object_get(data, "policy_stopped")) ||
            !json_is_false(json_object_get(data, "new_input")) ||
            !number_is(data, "retry_count", 0u) ||
            !number_is(data, "turn_retry_attempts", 1u))
            return snag_errno(ENOTSUP);
        memcpy(initial->failed_response, initial->response, sizeof(initial->failed_response));
        initial->response[0] = '\0';
        initial->fallback_failed = true;
    } else if (!strcmp(type, "turn_fallback_started") && initial->fallback_failed &&
        !initial->fallback_started && !initial->response[0]) {
        const char *provider = snag_json_string(data, "provider");
        const char *model = snag_json_string(data, "model");
        const char *effort = snag_json_string(data, "effort");
        enum snag_context_mode mode;
        uint64_t tokens;
        if (!snag_json_exact_keys(
                data, "context_mode context_tokens effort model provider turn_id") ||
            !string_is(data, "turn_id", initial->turn) ||
            !snag_text_valid(provider, 1u, SNAG_CONFIG_PROVIDER_NAME_MAX) ||
            !snag_text_valid(model, 1u, SNAG_CONFIG_MODEL_MAX - 1u) ||
            !snag_text_valid(effort, 1u, SNAG_CONFIG_EFFORT_MAX - 1u) ||
            snag_json_integer_u64(data, "context_tokens", &tokens) < 0 ||
            snag_context_mode_parse(snag_json_string(data, "context_mode"), &mode) < 0 ||
            !snag_context_choice_valid(mode, tokens) ||
            !snag_strcpy(initial->fallback_provider,
                sizeof(initial->fallback_provider), provider) ||
            !snag_strcpy(initial->fallback_model, sizeof(initial->fallback_model), model) ||
            !snag_strcpy(initial->fallback_effort, sizeof(initial->fallback_effort), effort))
            return snag_errno(ENOTSUP);
        initial->fallback_started = true;
    } else if (!strcmp(type, "response_completed") && !read->proof &&
        initial_response_matches(initial, data)) {
        const char *id = initial_final_item(read, data);
        if (!id || read->last <= seq + 1u ||
            (initial->turn_number > 1u &&
                json_array_size(json_object_get(data, "continuation")) &&
                (!read->direct || !protected_structured_response(data))))
            return snag_errno(ENOTSUP);
        if (!read->repeated) {
            if (read_projection(read, seq, data) < 0) return -1;
            /* Semantic replay omits the physically adjacent optional record. */
            ++initial->next;
        }
        memcpy(initial->item, id, sizeof(initial->item));
    } else if (!strcmp(type, "turn_completed") && read->proof && !initial->closed &&
        (read->snapshot != 1u || seq == read->last) &&
        string_is(data, "turn_id", initial->turn) &&
        string_is(data, "final_response_id", initial->response) &&
        string_is(data, "final_item_id", initial->item)) {
        initial->closed = true;
        if (read->direct && !read->repeated && json_array_append(read->proofs, read->proof) < 0)
            return -1;
    } else {
        return snag_errno(ENOTSUP);
    }
    return 0;
}

static bool
file_matches(const snag_file_info *info, const struct protected_file *identity)
{
    return (uint64_t)info->st_dev == identity->dev && (uint64_t)info->st_ino == identity->ino;
}

static bool
protected_source_matches(const struct snag_session *view, const struct protected_initial *initial,
    const snag_file_info *snapshot)
{
    snag_file_info info;
    return snag_fstat(view->dir_fd, &info) == 0 && S_ISDIR(info.st_mode) &&
        file_matches(&info, &initial->directory) &&
        snag_store_verify_private_fd(view->dir_fd, true, "history", NULL, 0u) == 0 &&
        snag_lstat(view->dir_path, &info) == 0 && S_ISDIR(info.st_mode) &&
        file_matches(&info, &initial->directory) &&
        snag_fstat(view->log_fd, &info) == 0 && S_ISREG(info.st_mode) &&
        file_matches(&info, &initial->journal) && info.st_size >= view->log_end &&
        snag_store_verify_private_fd(view->log_fd, false, "history", NULL, 0u) == 0 &&
        snag_lstat_at(view->dir_fd, "journal.bin", &info) == 0 && S_ISREG(info.st_mode) &&
        file_matches(&info, &initial->journal) &&
        (!snapshot || snag_file_unchanged(snapshot, &info));
}

static bool
snapshot_source_before(const struct snag_store *store, const char *id,
    const struct protected_initial *initial, int64_t end, snag_file_info *journal)
{
    int dir = snag_open_read_security_at(store->sessions_fd, id, true);
    if (dir < 0) return false;
    snag_file_info info;
    bool matches = snag_fstat(dir, &info) == 0 && file_matches(&info, &initial->directory) &&
        snag_lstat_at(dir, "journal.bin", journal) == 0 && S_ISREG(journal->st_mode) &&
        file_matches(journal, &initial->journal) && journal->st_size == end;
    (void)close(dir);
    return matches;
}

static int
verify_protected_range(struct snag_store *store, const char *id, struct protected_read *read,
    const struct snag_journal_cursor *watermark, uint64_t first)
{
    char error[128];
    struct snag_session *view = read->view;
    snag_file_info *snapshot = read->snapshot ? &read->snapshot_journal : NULL;
    if (snapshot && !snapshot_source_before(store, id, read->initial, watermark->offset,
            snapshot)) {
        return snag_errno(ESTALE);
    }
    view->history_cancel = protection_timed_out;
    view->history_cancel_opaque = read;
    if (snag_session_history_open(store, view, id, watermark, error, sizeof(error)) < 0)
        return -1;
    if (!view->binary) return snag_errno(ENOTSUP);
    if (read->initial && !protected_source_matches(view, read->initial, snapshot))
        return snag_errno(ESTALE);
    unsigned char header[SNAG_BINARY_HEADER_SIZE];
    struct snag_binary_anchor initial;
    if (snag_pread(view->log_fd, header, sizeof(header), 0) != (ssize_t)sizeof(header) ||
        snag_binary_header_decode(header, sizeof(header), &read->identity, &initial) < 0 ||
        snag_session_binary_checkpoint_capture(view, &read->tail, NULL, NULL,
            error, sizeof(error)) < 0)
        return snag_errno(EBADMSG);
    if (read->snapshot == 2u &&
        (!(read->identity.required_read & SNAG_BINARY_FEATURE_GOAL_WORK) ||
            !(read->identity.required_write & SNAG_BINARY_FEATURE_GOAL_WORK)))
        return snag_errno(ENOTSUP);

    struct snag_journal_cursor cursor = {0};
    if ((!read->initial &&
            snag_session_history_cursor_before(view, first, &cursor, error, sizeof(error)) < 0) ||
        snag_session_each_event_forward(view, &cursor, SNAG_JOURNAL_PAGE_BYTES,
            read->initial ? protected_initial_event : protected_event, read,
            error, sizeof(error)) < 0)
        return -1;
    if (cursor.next_seq <= read->last) return snag_errno(E2BIG);
    if (!read->proof || (read->snapshot_goals && !json_object_size(read->snapshot_goals->goals)) ||
        (read->initial &&
            (!read->initial->closed || read->initial->next != watermark->next_seq)) ||
        (read->direct && (json_array_size(read->proofs) != read->initial->turn_number ||
            json_array_size(read->rows) != 2u * read->initial->turn_number)))
        return snag_errno(ENOTSUP);
    if (protection_timed_out(read)) return snag_errno(ETIMEDOUT);
    if (snag_session_history_refresh(view, watermark, error, sizeof(error)) < 0) return -1;
    if (read->initial && !protected_source_matches(view, read->initial, snapshot))
        return snag_errno(ESTALE);
    return 0;
}

static bool
read_file_number(const json_t *data, const char *key, uint64_t *number)
{
    const json_t *value = json_object_get(data, key);
    const char *text = json_string_value(value);
    size_t size = json_string_length(value);
    if (!text || !size || (size > 1u && text[0] == '0')) return false;
    uint64_t result = 0u;
    for (size_t i = 0u; i < size; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        unsigned int digit = (unsigned int)(text[i] - '0');
        if (result > (UINT64_MAX - digit) / 10u) return false;
        result = result * 10u + digit;
    }
    *number = result;
    return true;
}

static bool
read_protected_file(const json_t *data, struct protected_file *identity)
{
    return snag_json_exact_keys(data, "dev ino") &&
        read_file_number(data, "dev", &identity->dev) &&
        read_file_number(data, "ino", &identity->ino) && identity->ino;
}

#define SNAG_HISTORY_STAGE_BYTES (32u * 1024u * 1024u)

struct protected_pair {
    uint64_t input, receipt, close, cwd_source;
    char instance[SNAG_ID_HEX_LEN + 1u];
    bool has_rows;
};

struct history_turn_timing {
    char turn[SNAG_ID_HEX_LEN + 1u];
    uint64_t started, completed;
};

static void
history_timing_record(struct history_turn_timing *timing, const struct snag_binary_record *record,
    const json_t *data)
{
    uint64_t time = record->timestamp_ms;
    switch (record->kind) {
    case SNAG_BINARY_TURN_STARTED: {
        const char *turn = protected_id(data, "turn_id");
        *timing = (struct history_turn_timing){0};
        if (turn && time <= INT64_MAX) {
            memcpy(timing->turn, turn, sizeof(timing->turn));
            timing->started = time;
        }
        break;
    }
    case SNAG_BINARY_TURN_COMPLETED:
    case SNAG_BINARY_TURN_COMPLETED_SILENT:
    case SNAG_BINARY_TURN_INTERRUPTED:
    case SNAG_BINARY_TURN_FAILED:
        if (!timing->started || timing->completed || time < timing->started || time > INT64_MAX ||
            !string_is(data, "turn_id", timing->turn)) {
            timing->started = 0u;
        } else {
            timing->completed = time;
        }
        break;
    }
}

static int
history_set_timing(json_t *reply, const struct history_turn_timing *timing)
{
    json_t *sample = timing->started ? json_pack("{s:s,s:I,s:o}",
        "turn_id", timing->turn, "started_at_ms", (json_int_t)timing->started,
        "completed_at_ms", timing->completed ? json_integer((json_int_t)timing->completed) :
            json_null()) : json_null();
    return json_object_set_new(reply, "timing", sample);
}

struct history_session_totals {
    struct history_turn_timing turn;
    uint64_t start, floor, idle_from, work, idle, unclassified;
    bool partial, recovered, invalid;
};

static void
history_totals_gap(struct history_session_totals *totals)
{
    totals->partial = true;
    totals->idle_from = 0u;
    totals->turn = (struct history_turn_timing){0};
    totals->recovered = false;
}

static void
history_totals_record(struct history_session_totals *totals,
    const struct snag_binary_record *record, uint64_t sequence, const json_t *data, bool fork)
{
    uint64_t time = record->timestamp_ms;
    if (totals->invalid || (fork && sequence == 1u)) return;
    if (sequence == 1u || (fork && sequence == 2u)) {
        if ((!fork && record->kind != SNAG_BINARY_SESSION_CREATED) ||
            (fork && record->kind != SNAG_BINARY_SESSION_FORKED &&
                record->kind != SNAG_BINARY_SESSION_FORKED_GOALS &&
                record->kind != SNAG_BINARY_SESSION_FORKED_ROWS)) {
            totals->invalid = true;
        } else if (time && time <= SNAG_HISTORY_SAFE_INTEGER) {
            totals->start = totals->floor = totals->idle_from = time;
        } else {
            totals->partial = true;
        }
        return;
    }
    switch (record->kind) {
    case SNAG_BINARY_TURN_STARTED:
    case SNAG_BINARY_TURN_RECOVERY:
    case SNAG_BINARY_TURN_COMPLETED:
    case SNAG_BINARY_TURN_COMPLETED_SILENT:
    case SNAG_BINARY_TURN_INTERRUPTED:
    case SNAG_BINARY_TURN_FAILED:
        break;
    default:
        return;
    }
    const char *turn = protected_id(data, "turn_id");
    if (time && (time < totals->floor || time > SNAG_HISTORY_SAFE_INTEGER)) {
        totals->invalid = true;
        return;
    }
    if (!time || !turn) {
        history_totals_gap(totals);
        return;
    }
    totals->floor = time;
    if (record->kind == SNAG_BINARY_TURN_STARTED) {
        if (totals->turn.started) history_totals_gap(totals);
        if (!totals->start) {
            totals->start = time;
            totals->partial = true;
        }
        if (totals->idle_from) totals->idle += time - totals->idle_from;
        totals->idle_from = 0u;
        memcpy(totals->turn.turn, turn, sizeof(totals->turn.turn));
        totals->turn.started = time;
    } else if (!totals->turn.started || strcmp(totals->turn.turn, turn)) {
        history_totals_gap(totals);
    } else if (record->kind == SNAG_BINARY_TURN_RECOVERY) {
        /* Recovery has no measured close or restart. Keep the whole turn bounded. */
        totals->recovered = totals->partial = true;
    } else {
        /* All accepted spans are ordered under the browser-safe time bound. */
        uint64_t span = time - totals->turn.started;
        if (totals->recovered)
            totals->unclassified += span;
        else
            totals->work += span;
        totals->turn = (struct history_turn_timing){0};
        totals->recovered = false;
        totals->idle_from = time;
    }
}

static void
history_set_totals(json_t *reply, const struct history_session_totals *totals)
{
    uint64_t tail_at = totals->turn.started ? totals->turn.started : totals->idle_from;
    if (totals->invalid || !totals->start ||
        (!tail_at && !totals->work && !totals->idle && !totals->unclassified))
        return;
    const char *tail = totals->turn.started ? (totals->recovered ? "unclassified" : "working") :
        totals->idle_from ? "idle" : "none";
    json_t *sample = json_pack("{s:I,s:b,s:I,s:I,s:I,s:s,s:I}",
        "coverage_start_ms", (json_int_t)totals->start, "complete", !totals->partial,
        "working_ms", (json_int_t)totals->work, "idle_ms", (json_int_t)totals->idle,
        "unclassified_ms", (json_int_t)totals->unclassified,
        "tail", tail, "tail_at_ms", (json_int_t)(tail_at ? tail_at : totals->floor));
    if (sample) (void)json_object_set_new(reply, "totals", sample);
}

static int
history_page_json(json_t *page, struct snag_buf *reply)
{
    if (json_dump_callback(page, append_json, reply, JSON_COMPACT) == 0 &&
        snag_buf_putc(reply, '\n') == 0)
        return 0;
    if (!json_object_get(page, "totals")) return -1;

    /* Lifetime timing must never displace already admitted rows. */
    json_object_del(page, "totals");
    snag_buf_reset(reply);
    if (json_dump_callback(page, append_json, reply, JSON_COMPACT) < 0 ||
        snag_buf_putc(reply, '\n') < 0)
        return -1;
    return 0;
}

static int
set_row_timestamp(json_t *row, uint64_t milliseconds)
{
    time_t seconds = (time_t)(milliseconds / 1000u);
    struct tm utc;
    char timestamp[25u];
    if (!milliseconds || (uint64_t)seconds != milliseconds / 1000u ||
        !snag_gmtime(&seconds, &utc) || utc.tm_year > 8099 ||
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S", &utc) != 19u) {
        return 0;
    }
    snprintf(timestamp + 19u, sizeof(timestamp) - 19u, ".%03uZ",
        (unsigned)(milliseconds % 1000u));
    return json_object_set_new(row, "timestamp", json_string(timestamp));
}

struct history_turn_activity {
    char turn[SNAG_ID_HEX_LEN + 1u];
    json_t *assistant, *calls, *tool_rows, *cwd;
    uint64_t tool_calls, cwd_source, turn_cwd_source;
    bool closed, unavailable;
};

static void
history_activity_clear(struct history_turn_activity *activity)
{
    json_decref(activity->assistant);
    json_decref(activity->calls);
    json_decref(activity->tool_rows);
    json_decref(activity->cwd);
    *activity = (struct history_turn_activity){0};
}

static void
history_tool_cwd(struct history_turn_activity *activity, uint64_t seq, const char *type,
    const json_t *data)
{
    const char *key;
    if (!strcmp(type, "session_created")) {
        key = "cwd";
    } else if (snag_string_in(type, "cwd_changed work_context_changed")) {
        key = "new_cwd";
    } else {
        return;
    }
    json_t *cwd = json_object_get(data, key);
    const char *path = snag_json_bounded_string(cwd, SNAG_PATH_MAX_BYTES);
    if (!path || !snag_path_root_len(path) ||
        (activity->cwd && key[0] == 'n' &&
            !string_is(data, "old_cwd", json_string_value(activity->cwd)))) {
        cwd = NULL;
    }
    json_decref(activity->cwd);
    activity->cwd = json_incref(cwd);
    activity->cwd_source = cwd ? seq : 0u;
}

static const char *
history_tool_public_text(const json_t *field, const struct snag_wire_secrets *masks,
    uint64_t deadline)
{
    const char *text = json_string_value(field);
    size_t length = json_string_length(field);
    if (!masks || !text || !length || length > SNAG_VM_PREVIEW_BYTES) return NULL;
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    bool safe = snag_vm_terminal_preview(&preview, text, length, masks, deadline) == 0 &&
        preview.len == length && !memcmp(preview.data, text, length);
    snag_buf_free(&preview);
    return safe ? text : NULL;
}

static const char *
history_tool_command_prefix(const char *command)
{
    static const char *const prefixes[] = {"git status", "git diff", "go test", "rg", "sed"};
    if (!command || strpbrk(command, "\r\n;|&$`<>\\()\"'{}*?[]#!~")) return NULL;
    command += strspn(command, " \t");
    for (size_t i = 0u; i < sizeof(prefixes) / sizeof(*prefixes); ++i) {
        size_t length = strlen(prefixes[i]);
        if (!strncmp(command, prefixes[i], length) &&
            (!command[length] || command[length] == ' ' || command[length] == '\t')) {
            return prefixes[i];
        }
    }
    return NULL;
}

static void
history_tool_number(json_t *operation, const json_t *args, const char *key,
    uint64_t minimum, uint64_t maximum)
{
    uint64_t value;
    if (snag_json_integer_u64(args, key, &value) == 0 && value >= minimum && value <= maximum)
        (void)json_object_set_new(operation, key, json_integer((json_int_t)value));
}

static bool
history_tool_literal(const json_t *field, const struct snag_wire_secrets *masks,
    uint64_t deadline, bool path)
{
    if (json_string_length(field) > SNAG_HISTORY_TOOL_OPERATION_BYTES) return false;
    const char *text = history_tool_public_text(field, masks, deadline);
    return text && !strpbrk(text, path ? "\r\n\t" : "\r");
}

static void
history_tool_file(json_t *operation, const json_t *args, const struct snag_wire_secrets *masks,
    uint64_t deadline)
{
    const json_t *field = json_object_get(args, "path");
    const char *path = history_tool_public_text(field, masks, deadline);
    if (path && json_string_length(field) <= SNAG_HISTORY_TOOL_OPERATION_BYTES &&
        !strpbrk(path, "\r\n\t")) {
        json_t *paths = json_pack("[O]", field);
        if (paths) (void)json_object_set_new(operation, "paths", paths);
    }
    if (!path || path[0] == '.' || strspn(path,
            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._-") != strlen(path))
        return;

    static const char *const names[] = {"README.md", "go.mod", "flake.nix"};
    for (size_t i = 0u; i < sizeof(names) / sizeof(*names); ++i) {
        if (!strcmp(path, names[i])) {
            (void)json_object_set_new(operation, "file_name", json_string(names[i]));
            return;
        }
    }

    static const struct { const char *suffix, *type; } types[] = {
        {".go", "go"}, {".md", "markdown"}, {".nix", "nix"}, {".py", "python"},
        {".js", "javascript"}, {".ts", "typescript"}, {".c", "c"}, {".h", "header"},
        {".json", "json"}, {".sh", "shell"}, {".yaml", "yaml"}, {".yml", "yaml"},
        {".toml", "toml"}, {".txt", "text"},
    };
    const char *ext = strrchr(path, '.');
    for (size_t i = 0u; ext && i < sizeof(types) / sizeof(*types); ++i) {
        if (!strcmp(ext, types[i].suffix)) {
            (void)json_object_set_new(operation, "file_type", json_string(types[i].type));
            return;
        }
    }
}

static void
history_tool_patch(json_t *operation, const json_t *args, const char *cwd,
    const struct snag_wire_secrets *masks, uint64_t deadline)
{
    const json_t *field = json_object_get(args, "patch");
    const char *patch = json_string_value(field);
    const json_t *workdir = json_object_get(args, "workdir");
    if (!masks || !patch || json_string_length(field) > SNAG_VM_PREVIEW_BYTES ||
        strlen(patch) != json_string_length(field) || (workdir && !json_is_null(workdir)))
        return;

    struct snag_patch_counts counts;
    json_t *paths = json_array();
    if (paths && snag_tools_patch_targets(patch, cwd, &counts, paths) == 0) {
        (void)json_object_set_new(operation, "added_files", json_integer(counts.added));
        (void)json_object_set_new(operation, "updated_files", json_integer(counts.updated));
        (void)json_object_set_new(operation, "deleted_files", json_integer(counts.deleted));
        /* Only the literal headers are candidates for presentation. */
        size_t i;
        json_t *path;
        json_array_foreach(paths, i, path) {
            if (!history_tool_literal(path, masks, deadline, true)) break;
        }
        if (i == json_array_size(paths)) (void)json_object_set(operation, "paths", paths);
    }
    json_decref(paths);
}

static const char *
history_tool_stdin_action(const json_t *args)
{
    const json_t *data = json_object_get(args, "data");
    const json_t *eof = json_object_get(args, "eof");
    const json_t *terminate = json_object_get(args, "terminate");
    if ((data && !json_is_string(data)) ||
        (eof && !json_is_null(eof) && !json_is_boolean(eof)) ||
        (terminate && !json_is_null(terminate) && !json_is_boolean(terminate)))
        return NULL;
    bool input = json_string_length(data) != 0u;
    bool close = json_is_true(eof);
    if (json_is_true(terminate)) return input || close ? NULL : "terminate";
    if (input) return close ? "inputAndClose" : "input";
    return close ? "close" : "poll";
}

static json_t *
history_tool_operation(const struct snag_response_item *call, const char *cwd,
    const struct snag_wire_secrets *masks, uint64_t deadline)
{
    const char *name = call->name;
    const json_t *args = call->arguments;
    json_t *operation = json_object();
    if (!operation) return NULL;

    if (!strcmp(name, "exec_command")) {
        const json_t *command = json_object_get(args, "command");
        const json_t *legacy = json_object_get(args, "cmd");
        const json_t *field = command ? command : legacy;
        const char *text = command && legacy ? NULL
            : history_tool_public_text(field, masks, deadline);
        if (text) {
            const char *prefix = history_tool_command_prefix(text);
            if (prefix) (void)json_object_set_new(operation, "command_prefix", json_string(prefix));
            if (json_string_length(field) <= SNAG_HISTORY_TOOL_OPERATION_BYTES &&
                !strchr(text, '\r'))
                (void)json_object_set(operation, "command", (json_t *)field);
        }
        history_tool_number(operation, args, "timeout_ms", 1u, UINT32_MAX);
    } else if (!strcmp(name, "write_stdin")) {
        const char *action = history_tool_stdin_action(args);
        if (action) (void)json_object_set_new(operation, "stdin_action", json_string(action));
    } else if (!strcmp(name, "apply_patch")) {
        history_tool_patch(operation, args, cwd, masks, deadline);
    } else {
        history_tool_file(operation, args, masks, deadline);
        if (!strcmp(name, "read_file")) {
            history_tool_number(operation, args, "start_line", 1u, INT32_MAX);
            history_tool_number(operation, args, "end_line", 1u, INT32_MAX);
            uint64_t first, last;
            if (snag_json_integer_u64(operation, "start_line", &first) == 0 &&
                snag_json_integer_u64(operation, "end_line", &last) == 0 && last < first) {
                (void)json_object_del(operation, "start_line");
                (void)json_object_del(operation, "end_line");
            }
        } else if (snag_string_in(name, "list_files grep")) {
            const json_t *recursive = json_object_get(args, "recursive");
            if (json_is_boolean(recursive))
                (void)json_object_set(operation, "recursive", (json_t *)recursive);
            history_tool_number(operation, args, "limit", 1u, 1000u);
        }
    }

    if (snag_string_in(name, "exec_command write_stdin")) {
        if (!json_object_get(args, "yield_time_ms")) {
            history_tool_number(operation, args, "yield_ms", 0u, UINT32_MAX);
        } else if (!json_object_get(args, "yield_ms")) {
            uint64_t yield;
            if (snag_json_integer_u64(args, "yield_time_ms", &yield) == 0 && yield <= UINT32_MAX)
                (void)json_object_set_new(operation, "yield_ms", json_integer((json_int_t)yield));
        }
    }
    if (json_object_get(operation, "command") || json_object_get(operation, "paths")) {
        struct snag_buf encoded = {.max = SNAG_HISTORY_TOOL_OPERATION_BYTES};
        if (json_dump_callback(operation, append_json, &encoded, JSON_COMPACT) < 0) {
            (void)json_object_del(operation, "command");
            (void)json_object_del(operation, "paths");
        }
        snag_buf_free(&encoded);
    }
    if (json_object_size(operation)) return operation;
    json_decref(operation);
    return NULL;
}

static json_t *
history_tool_proposal(const struct history_turn_activity *activity, const json_t *item,
    const char *id, const struct snag_wire_secrets *masks, uint64_t deadline)
{
    const char *name = snag_json_string(item, "name");
    if (!activity->cwd || !snag_string_in(name,
            "exec_command write_stdin apply_patch read_file edit_file list_files grep")) {
        return json_false();
    }
    struct snag_response_item call = {.kind = SNAG_ITEM_TOOL_CALL, .call_id = id,
        .name = (char *)name, .arguments = json_object_get(item, "arguments")};
    char action[SNAG_SHA256_HEX_LEN + 1u];
    if (!json_is_object(call.arguments) ||
        snag_tool_action_digest(&call, json_string_value(activity->cwd), action) < 0)
        return json_false();

    json_t *proposal = json_pack("{s:s,s:s}", "name", name, "action", action);
    if (proposal) {
        json_t *operation = history_tool_operation(&call, json_string_value(activity->cwd),
            masks, deadline);
        if (operation) (void)json_object_set_new(proposal, "operation", operation);
    }
    return proposal ? proposal : json_false();
}

static json_t *
history_tool_result_detail(const json_t *call, const json_t *result)
{
    const char *name = snag_json_string(call, "name");
    const char *status = snag_json_string(result, "status");
    uint64_t duration;
    if (!name || snag_json_integer_u64(result, "duration_ms", &duration) < 0 ||
        duration > SNAG_HISTORY_SAFE_INTEGER)
        return NULL;

    json_t *detail = json_pack("{s:s,s:O,s:s,s:I}", "name", name,
        "start_seq", json_object_get(call, "start_seq"), "status", status,
        "duration_ms", (json_int_t)duration);
    const char *key = snag_string_in(status, "succeeded failed") ? "exit_code" :
        !strcmp(status, "signaled") ? "signal" : NULL;
    if (detail && key) {
        json_t *value = json_object_get(result, key);
        json_int_t number = json_integer_value(value);
        if (!json_is_integer(value) || number < (!strcmp(key, "signal") ? 1 : 0) ||
            number > INT32_MAX || json_object_set(detail, key, value) < 0) {
            json_decref(detail);
            return NULL;
        }
    }
    json_t *operation = json_object_get(call, "operation");
    if (detail && operation) (void)json_object_set(detail, "operation", operation);
    return detail;
}

static bool
history_activity_response(struct history_turn_activity *activity, const json_t *data,
    const struct snag_wire_secrets *masks, uint64_t deadline)
{
    const json_t *items = json_object_get(data, "items");
    if (!json_is_array(items) || json_object_size(activity->calls)) return false;

    size_t index;
    json_t *item;
    json_array_foreach((json_t *)items, index, item) {
        const char *kind = snag_json_string(item, "kind");
        if (snag_string_in(kind, "assistant refusal")) {
            const char *id = protected_id(item, "local_item_id");
            if (!id || json_object_size(activity->assistant) >= SNAG_HISTORY_ACTIVITY_ITEMS ||
                json_object_set_new(activity->assistant, id, json_true()) < 0) {
                return false;
            }
        } else if (snag_string_in(kind, "tool_call")) {
            const char *id = protected_id(item, "call_id");
            if (!id || json_object_get(activity->calls, id) ||
                json_object_set_new(activity->calls, id,
                    history_tool_proposal(activity, item, id, masks, deadline)) < 0) {
                return false;
            }
        }
    }
    return true;
}

static bool
history_activity_tool(struct history_turn_activity *activity, uint64_t seq, const char *type,
    const json_t *data, bool *show, json_t **detail)
{
    const char *id = protected_id(data, "call_id");
    json_t *call = id ? json_object_get(activity->calls, id) : NULL;
    if (!call) return false;
    bool started = json_is_true(call) || json_object_get(call, "start_seq");
    if (!strcmp(type, "tool_started")) {
        const char *action = snag_json_string(data, "action_sha256");
        if (!snag_json_exact_keys(data, "action_sha256 call_id resolved_workdir turn_id") ||
            !action || !snag_hex_is_lower(action, SNAG_SHA256_HEX_LEN) || started ||
            activity->tool_calls == INT64_MAX) {
            return false;
        }
        /* The proposal digest uses response-time cwd. Admission independently
         * records the current cwd, which can change between calls in the batch. */
        const char *name = snag_json_string(call, "name");
        if (name && seq <= SNAG_HISTORY_SAFE_INTEGER && activity->cwd &&
            string_is(data, "resolved_workdir", json_string_value(activity->cwd)) &&
            string_is(call, "action", action) &&
            json_object_set_new(call, "start_seq", json_integer((json_int_t)seq)) == 0) {
            *detail = json_pack("{s:s,s:I}", "name", name, "start_seq", (json_int_t)seq);
            json_t *operation = json_object_get(call, "operation");
            if (*detail && operation) (void)json_object_set(*detail, "operation", operation);
        } else if (json_object_set_new(activity->calls, id, json_true()) < 0) {
            return false;
        }
        ++activity->tool_calls;
        *show = true;
        return true;
    }
    const json_t *result = json_object_get(data, "result");
    if (!snag_json_exact_keys(data, "call_id result turn_id") ||
        (!started && !snag_string_in(snag_json_string(result, "status"), "not_run denied")) ||
        snag_tool_result_valid(result) < 0)
        return false;
    *show = started;
    if (seq <= SNAG_HISTORY_SAFE_INTEGER && json_object_get(call, "start_seq"))
        *detail = history_tool_result_detail(call, result);
    return json_object_del(activity->calls, id) == 0;
}

static json_t *
history_activity_record(struct history_turn_activity *activity,
    const struct snag_binary_record *record, uint64_t seq, const char *type, const json_t *data,
    const struct snag_wire_secrets *masks, uint64_t deadline)
{
    history_tool_cwd(activity, seq, type, data);
    if (!strcmp(type, "turn_started")) {
        const char *turn = protected_id(data, "turn_id");
        json_t *cwd = activity->cwd;
        uint64_t source = activity->cwd_source;
        activity->cwd = NULL;
        history_activity_clear(activity);
        activity->cwd = cwd;
        activity->cwd_source = activity->turn_cwd_source = source;
        if (!turn) return NULL;
        memcpy(activity->turn, turn, sizeof(activity->turn));
        activity->assistant = json_object();
        activity->calls = json_object();
        activity->unavailable = !activity->assistant || !activity->calls;
        return NULL;
    }
    if (!activity->turn[0] || activity->closed || activity->unavailable) return NULL;
    if (snag_string_in(type, "turn_completed turn_completed_silent turn_failed turn_interrupted")) {
        activity->closed = true;
        activity->unavailable = !string_is(data, "turn_id", activity->turn);
    } else if (!strcmp(type, "response_completed")) {
        activity->unavailable = !string_is(data, "turn_id", activity->turn) ||
            !history_activity_response(activity, data, masks, deadline);
    } else if (snag_string_in(type, "tool_started tool_finished")) {
        bool show = false;
        json_t *detail = NULL;
        activity->unavailable = !string_is(data, "turn_id", activity->turn) ||
            !history_activity_tool(activity, seq, type, data, &show, &detail);
        if (!activity->unavailable && show) {
            char id[64];
            const char *label = !strcmp(type, "tool_started") ? "Tool started" : "Tool finished";
            (void)snprintf(id, sizeof(id), "event/%" PRIu64 "/%s", seq, type);
            json_t *row = json_pack("{s:s,s:s,s:s}", "id", id, "role", "tool", "text", label);
            if (row && set_row_timestamp(row, record->timestamp_ms) == 0) {
                if (detail) (void)json_object_set_new(row, "tool", detail);
                return row;
            }
            json_decref(row);
        }
        json_decref(detail);
    }
    return NULL;
}

static int
history_set_activity(json_t *reply, const struct history_turn_activity *activity)
{
    json_t *sample = activity->turn[0] && !activity->unavailable ?
        json_pack("{s:s,s:I,s:I,s:[]}", "turn_id", activity->turn,
            "assistant_messages", (json_int_t)json_object_size(activity->assistant),
            "tool_calls", (json_int_t)activity->tool_calls, "tool_rows") : json_null();
    return json_object_set_new(reply, "activity", sample);
}

/* A transfer is atomic. Bound the encoded rows as they are collected so a
 * large source cannot accumulate an unbounded snapshot before the final dump. */
struct role_snapshot {
    json_t *rows;
    size_t bytes;
};

static int
role_snapshot_row(struct role_snapshot *snapshot, const char *role, const json_t *text,
    uint64_t seq, const char *event, const char *turn, const char *id)
{
    if (!json_string_length(text) || !protected_text_valid(text))
        return snag_errno(ENOTSUP);
    json_t *row = json_pack("{s:s,s:O}", "role", role, "text", text);
    struct snag_buf wire = {.max = SNAG_HISTORY_PAGE_BYTES};
    int rc = -1;
    if (!row) goto done;
    if (event) {
        json_t *input = json_pack("{s:I,s:s,s:s}", "seq", (json_int_t)seq,
            "event", event, "turn_id", turn);
        if (!input) goto done;
        if (id && json_object_set_new(input, "id", json_string(id)) < 0) {
            json_decref(input);
            goto done;
        }
        if (json_object_set_new(row, "input", input) < 0) goto done;
    }
    if (json_dump_callback(row, append_json, &wire, JSON_COMPACT) < 0) goto done;
    if (wire.len + 1u > SNAG_HISTORY_PAGE_BYTES - snapshot->bytes) {
        errno = E2BIG;
        goto done;
    }
    rc = json_array_append(snapshot->rows, row);
    if (!rc) snapshot->bytes += wire.len + 1u;
done:
    json_decref(row);
    snag_buf_free(&wire);
    return rc;
}

static int
role_snapshot_reply(const struct role_snapshot *snapshot, const char *id, const json_t *request,
    struct snag_buf *reply)
{
    json_t *frame = json_pack("{s:s,s:s,s:O,s:O}", "type", "protected_role_snapshot",
        "session", id, "request", request, "rows", snapshot->rows);
    int rc = frame && json_dump_callback(frame, append_json, reply, JSON_COMPACT) == 0 ?
        snag_buf_putc(reply, '\n') : -1;
    json_decref(frame);
    return rc;
}

struct protected_pager {
    struct snag_session view;
    struct snag_history_scan *scan;
    struct protected_initial initial;
    struct protected_read read;
    char instance[SNAG_ID_HEX_LEN + 1u], request[SNAG_ID_HEX_LEN + 1u];
    uint64_t first, staged, checked, terminal_seq;
    struct snag_journal_cursor watermark;
    struct snag_journal_cursor interval_floor, interval_owner_end;
    json_t *terminal, *turns, *responses, *requests, *items, *fork, *final, *startup;
    struct protected_pair *pairs;
    struct role_snapshot *snapshot;
    size_t count, capacity;
    struct snag_protected_turn turn;
    struct history_turn_timing timing;
    struct history_session_totals totals;
    struct history_turn_activity activity;
    const struct snag_secret_set *base_masks;
    struct snag_secret_set *file_masks;
    uint64_t turn_close, interval_before;
    json_t *interval;
    const json_t *interval_prior;
    size_t interval_cut;
    uint16_t interval_previous_kind;
    bool interval_origin_seen, interval_origin_proved, interval_started, interval_pending;
    bool fork_seen, negotiated_turns, clean_possible, turn_possible;
    bool startup_verified, startup_passive, collect_activity, collect_totals;
};

static void
protected_pager_close(struct protected_pager *pager)
{
    if (!pager) return;
    snag_protected_turn_close(&pager->turn);
    history_activity_clear(&pager->activity);
    snag_history_scan_close(pager->scan);
    snag_session_close(&pager->view);
    json_decref(pager->terminal);
    json_decref(pager->turns);
    json_decref(pager->responses);
    json_decref(pager->requests);
    json_decref(pager->items);
    json_decref(pager->fork);
    json_decref(pager->final);
    json_decref(pager->startup);
    json_decref(pager->interval);
    json_decref(pager->read.rows);
    json_decref(pager->read.proof);
    json_decref(pager->initial.input);
    json_decref(pager->initial.first_input);
    json_decref(pager->initial.fragment);
    snag_buf_free(&pager->initial.streamed);
    free(pager->pairs);
    free(pager);
}

static struct protected_pager *
protected_pager_open(struct snag_store *store, const char *id, const char *instance,
    const struct protected_initial *initial, const struct snag_journal_cursor *sealed,
    const json_t *fork, const json_t *startup, bool negotiated_turns)
{
    struct protected_pager *pager = calloc(1u, sizeof(*pager));
    if (!pager) return NULL;
    snag_session_init(&pager->view);
    memcpy(pager->instance, instance, sizeof(pager->instance));
    if (initial->request) memcpy(pager->request, initial->request, sizeof(pager->request));
    pager->first = initial->seq;
    pager->initial = *initial;
    pager->negotiated_turns = negotiated_turns;
    pager->clean_possible = !startup || number_is(fork, "version", 3u);
    pager->turn_possible = pager->startup_passive = true;
    pager->startup = json_incref((json_t *)startup);
    pager->initial.request = pager->request;
    pager->read = (struct protected_read){.view = &pager->view, .instance = pager->instance,
        .initial = &pager->initial, .direct = true, .repeated = true};
    if (sealed) {
        pager->read.has_sealed = true;
        pager->read.sealed = *sealed;
    }
    pager->view.history_cancel = protection_timed_out;
    pager->view.history_cancel_opaque = &pager->read;
    pager->turns = json_object();
    pager->responses = json_object();
    pager->requests = json_object();
    pager->items = json_object();
    pager->fork = fork ? json_deep_copy((json_t *)fork) : NULL;
    pager->scan = snag_history_scan_open(store, &pager->view, id, &pager->read.identity);
    uint64_t features = number_is(fork, "version", 3u)
        ? SNAG_BINARY_FEATURE_FORK | SNAG_BINARY_FEATURE_FORK_ROWS : SNAG_BINARY_FEATURE_FORK;
    if (!pager->scan || !pager->turns || !pager->responses || !pager->requests || !pager->items ||
        (fork && !pager->fork) ||
        (fork && ((pager->read.identity.required_read & features) != features ||
                     (pager->read.identity.required_write & features) != features))) {
        int saved = pager->scan ? ENOMEM : errno;
        if (fork && pager->scan && pager->turns && pager->responses && pager->requests &&
            pager->items && pager->fork)
            saved = ENOTSUP;
        protected_pager_close(pager);
        errno = saved;
        return NULL;
    }
    return pager;
}

static bool
protected_fork_goals(const json_t *fork)
{
    return json_object_get(fork, "seed_sha256") != NULL;
}

static bool
protected_fork_kind(uint16_t kind, const json_t *fork)
{
    if (number_is(fork, "version", 3u)) return kind == SNAG_BINARY_SESSION_FORKED_ROWS;
    return kind == (protected_fork_goals(fork) ?
        SNAG_BINARY_SESSION_FORKED_GOALS : SNAG_BINARY_SESSION_FORKED);
}

static bool
protected_fork_matches(const char *child, const json_t *event, const json_t *fork)
{
    bool rows = number_is(fork, "version", 3u);
    const char *user = snag_json_string(event, "user");
    const char *assistant = snag_json_string(event, "assistant");
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    bool goals = protected_fork_goals(fork);
    const char *commitment = goals ? "seed_sha256" : "snapshot_sha256";
    if (!snag_session_fork_valid(event, child) ||
        (rows ? !number_is(event, "version", 3u) : !user || !assistant ||
            (json_object_get(event, "goals") != NULL) != goals) ||
        !json_equal(json_object_get(event, "source"), json_object_get(fork, "source")) ||
        !json_equal(json_object_get(event, "watermark"), json_object_get(fork, "watermark")) ||
        !json_equal(json_object_get(event, "operation"), json_object_get(fork, "operation")) ||
        !json_equal(json_object_get(event, commitment), json_object_get(fork, commitment)))
        return false;
    if (rows) return true;
    snag_session_fork_pair_hash(user, assistant, digest);
    return !strcmp(digest, snag_json_string(event, "snapshot_sha256"));
}

static int
protected_pair_append(struct protected_pager *pager, uint64_t input, uint64_t receipt,
    uint64_t close, const char *instance)
{
    if (pager->count == pager->capacity) {
        size_t capacity = pager->capacity ? pager->capacity * 2u : 16u;
        if (capacity < pager->capacity || capacity > SIZE_MAX / sizeof(*pager->pairs))
            return snag_errno(EOVERFLOW);
        struct protected_pair *pairs = realloc(pager->pairs, capacity * sizeof(*pairs));
        if (!pairs) return -1;
        pager->pairs = pairs;
        pager->capacity = capacity;
    }
    struct protected_pair *pair = &pager->pairs[pager->count++];
    *pair = (struct protected_pair){.input = input, .receipt = receipt, .close = close};
    if (instance) memcpy(pair->instance, instance, sizeof(pair->instance));
    return 0;
}

static int
remember_protected_id(json_t *seen, const char *id)
{
    if (!id) return 0;
    if (json_object_get(seen, id)) return snag_errno(EBADMSG);
    return json_object_set_new(seen, id, json_true());
}

static void
protected_final(struct protected_pager *pager, const json_t *row)
{
    const struct snag_protected_turn *turn = &pager->turn;
    json_decref(pager->final);
    pager->final = NULL;
    if (!pager->negotiated_turns || !pager->turn_possible || !turn->final_row ||
        strcmp(turn->outcome ? turn->outcome : "", "turn_completed")) return;

    const json_t *original = json_array_get(turn->items, turn->final_row - 1u);
    const json_t *text = json_object_get(original, "text");
    const char *id = snag_json_string(row, "id");
    if (id && json_string_length(text) && json_equal(text, json_object_get(row, "text"))) {
        pager->final = json_pack("{s:s,s:s,s:s,s:s}", "turn", turn->turn, "response",
            turn->response, "item", turn->final, "id", id);
    }
}

static int
protected_pair_close(struct protected_pager *pager, uint64_t sequence,
    const struct snag_binary_anchor *after)
{
    struct protected_initial *initial = &pager->initial;
    if (pager->read.has_sealed) {
        bool predecessor = initial->seq < pager->read.sealed.next_seq;
        if (predecessor) {
            if (sequence >= pager->read.sealed.next_seq) return snag_errno(EBADMSG);
            if (sequence + 1u == pager->read.sealed.next_seq) {
                if (!anchor_matches_tail(after, &pager->read.sealed))
                    return snag_errno(EBADMSG);
                pager->read.sealed_verified = true;
            }
        } else if (!pager->read.sealed_verified || sequence < pager->read.sealed.next_seq) {
            return snag_errno(EBADMSG);
        }
    }
    if (remember_protected_id(pager->turns, initial->turn) < 0 ||
        remember_protected_id(pager->responses, initial->response) < 0 ||
        remember_protected_id(pager->items, initial->item) < 0 ||
        remember_protected_id(pager->requests,
            protected_id(json_object_get(pager->read.proof, "input"), "request")) < 0)
        return -1;
    if (!pager->count || (pager->fork && pager->count == 1u)) {
        /* Later exchanges compare only the retained source selection. */
        static const char *const keys[] = {"provider", "model", "effort"};
        initial->first_input = json_object();
        if (!initial->first_input) return -1;
        for (size_t i = 0u; i < sizeof(keys) / sizeof(*keys); ++i) {
            json_t *value = json_object_get(initial->input, keys[i]);
            if (value && json_object_set(initial->first_input, keys[i], value) < 0) return -1;
        }
    }
    if (pager->snapshot) {
        const json_t *input = json_object_get(pager->read.proof, "input");
        const char *id = protected_id(input, "request");
        if (!id || role_snapshot_row(pager->snapshot, "user",
                json_object_get(json_array_get(pager->read.rows, 0u), "text"),
                initial->seq, "input_received", initial->turn, id) < 0 ||
            role_snapshot_row(pager->snapshot, "assistant",
                json_object_get(json_array_get(pager->read.rows, 1u), "text"),
                0u, NULL, NULL, NULL) < 0)
            return -1;
    }
    if (protected_pair_append(pager, initial->seq, pager->terminal_seq + 1u, sequence,
            protected_id(pager->read.proof, "instance")) < 0) {
        return -1;
    }
    json_decref(initial->input);
    json_decref(initial->fragment);
    initial->input = initial->fragment = NULL;
    snag_buf_free(&initial->streamed);
    protected_final(pager, json_array_get(pager->read.rows, 1u));
    json_decref(pager->read.rows);
    json_decref(pager->read.proof);
    pager->read.rows = pager->read.proof = NULL;
    return 0;
}

static int
protected_fork_record(struct protected_pager *pager, const struct snag_binary_record *record,
    uint64_t sequence, const char *type, const json_t *data)
{
    struct protected_initial *initial = &pager->initial;
    if (sequence != initial->next) return snag_errno(ENOTSUP);
    if (sequence == 1u) {
        if (strcmp(type ? type : "", "session_created")) return snag_errno(ENOTSUP);
        ++initial->next;
        return 0;
    }
    if (sequence == 2u) {
        if (pager->fork_seen || strcmp(type ? type : "", "session_forked") ||
            !protected_fork_kind(record->kind, pager->fork) || record->flags ||
            (json_object_get(data, "goals") &&
                (!(pager->read.identity.required_read & SNAG_BINARY_FEATURE_GOAL_WORK) ||
                    !(pager->read.identity.required_write & SNAG_BINARY_FEATURE_GOAL_WORK))) ||
            !protected_fork_matches(pager->view.id, data, pager->fork) ||
            remember_protected_id(pager->requests, protected_id(data, "request_id")) < 0 ||
            remember_protected_id(pager->requests, protected_id(data, "operation")) < 0 ||
            remember_protected_id(pager->turns, protected_id(data, "turn_id")) < 0 ||
            remember_protected_id(pager->responses, protected_id(data, "response_id")) < 0 ||
            remember_protected_id(pager->items, protected_id(data, "item_id")) < 0 ||
            protected_pair_append(pager, 2u, 2u, 2u, NULL) < 0)
            return snag_errno(ENOTSUP);
        pager->fork_seen = true;
        initial->closed = true;
        ++initial->next;
        return 0;
    }
    if (!initial->turn_number && initial->closed &&
        snag_string_in(type, "session_named session_options session_checkpoint")) {
        if ((!strcmp(type, "session_named") && initial->named) ||
            (!strcmp(type, "session_options") && initial->options))
            return snag_errno(ENOTSUP);
        initial->named |= !strcmp(type, "session_named");
        initial->options |= !strcmp(type, "session_options");
        ++initial->next;
        return 0;
    }
    /* The seed occupies the first protected-pair position without becoming a
     * local turn. Verify the child's first actual input as the next v3 pair. */
    if (!initial->turn_number && initial->closed && snag_string_in(type, "input_received"))
        initial->turn_number = 1u;
    return 1;
}

static int
protected_fork_seal(struct protected_pager *pager, const struct snag_binary_anchor *after)
{
    struct protected_read *read = &pager->read;
    if (read->has_sealed && after->next_seq == read->sealed.next_seq) {
        if (!anchor_matches_tail(after, &read->sealed)) return snag_errno(EBADMSG);
        read->sealed_verified = true;
    }
    return 0;
}

static int
protected_clean_record(struct protected_pager *pager, const struct snag_binary_record *record,
    uint64_t sequence, const struct snag_binary_cursor *before,
    const struct snag_binary_cursor *after, const char *type, json_t *data)
{
    struct protected_initial *initial = &pager->initial;
    if (pager->fork) {
        int fork = protected_fork_record(pager, record, sequence, type, data);
        if (fork < 0) return fork;
        if (!fork) return protected_fork_seal(pager, &after->before);
    }
    if (pager->terminal) {
        if (sequence != initial->next || sequence != pager->terminal_seq + 1u || type ||
            record->kind != SNAG_BINARY_PUBLIC_PROJECTION ||
            before->before.next_seq != sequence || after->before.next_seq != sequence + 1u)
            return snag_errno(ENOTSUP);
        if (verify_projection(&pager->read, record, &before->before, &after->before,
                pager->terminal) < 0)
            return -1;
        if (json_array_size(pager->read.rows) != 2u) return snag_errno(ENOTSUP);
        json_decref(pager->terminal);
        pager->terminal = NULL;
        ++initial->next;
        return 0;
    }
    if (!type) return snag_errno(ENOTSUP);
    if (protected_initial_event(&pager->read, NULL, sequence, type, data, NULL, 0u) < 0)
        return -1;
    if (!strcmp(type, "response_completed")) {
        if (after->before.next_seq != sequence + 1u) return snag_errno(ENOTSUP);
        pager->terminal_seq = sequence;
        pager->terminal = json_incref(data);
    } else if (!strcmp(type, "turn_completed")) {
        return protected_pair_close(pager, sequence, &after->before);
    }
    if (pager->fork && initial->closed)
        return protected_fork_seal(pager, &after->before);
    return 0;
}

static bool
turn_input_matches(struct protected_pager *pager, const json_t *input, const char *kind,
    uint64_t start)
{
    const struct snag_protected_turn *turn = &pager->turn;
    if (strcmp(kind, "direct")) return input == NULL;
    if (!number_is(input, "seq", start)) return false;
    const char *request = protected_id(input, "request");
    bool first = !pager->interval && !pager->fork && !pager->startup && !pager->count;

    if (string_is(input, "source", "submit")) {
        const json_t *private_digest = json_object_get(input, "private_input_sha256");
        const char *digest = snag_json_bounded_string(private_digest, SNAG_SHA256_HEX_LEN);
        return !turn->input_irc &&
            snag_json_exact_keys(input, private_digest ?
                "seq source request private_input_sha256" : "seq source request") &&
            (!private_digest || ((!pager->read.restoring || (pager->file_masks && !first)) &&
                digest &&
                strlen(digest) == SNAG_SHA256_HEX_LEN &&
                snag_hex_is_lower(digest, SNAG_SHA256_HEX_LEN))) &&
            request && (first ? !strcmp(pager->request, request) : strcmp(pager->request, request));
    }
    if (first || !snag_json_exact_keys(input, "seq source")) return false;
    return string_is(input, "source", turn->input_irc ? "irc" : "terminal");
}

static bool
turn_instance_matches(struct protected_pager *pager, const char *instance,
    uint64_t start, uint64_t sequence, const struct snag_binary_anchor *after)
{
    struct protected_read *read = &pager->read;
    if (!protected_instance_matches(read, instance, start, sequence))
        return false;
    if (read->has_sealed && sequence + 1u == read->sealed.next_seq) {
        if (!anchor_matches_tail(after, &read->sealed)) return false;
        read->sealed_verified = true;
    }
    return true;
}

static const char *
snapshot_steer_id(const struct snag_protected_turn *turn, uint64_t source, const json_t *text)
{
    const char *id;
    const json_t *entry;
    json_object_foreach(turn->steers, id, entry) {
        if (!number_is(entry, "seq", source)) continue;
        const json_t *data = json_object_get(entry, "data");
        return string_is(entry, "kind", "steering_added") &&
            json_is_true(json_object_get(entry, "consumed")) &&
            string_is(data, "turn_id", turn->turn) &&
            json_equal(text, json_object_get(data, "text")) ? id : NULL;
    }
    return NULL;
}

static int
snapshot_turn(struct protected_pager *pager, const json_t *input, const json_t *rows)
{
    const struct snag_protected_turn *turn = &pager->turn;
    if (snag_string_in(turn->outcome, "turn_interrupted turn_failed") ||
        (!pager->startup && !pager->count && !string_is(input, "source", "submit")) ||
        json_object_get(input, "private_input_sha256") || !strcmp(turn->kind, "queued") ||
        (input && !turn->input_irc && !string_is(input, "source", "submit")))
        return snag_errno(ENOTSUP);

    const char *id;
    const json_t *entry;
    json_object_foreach(turn->steers, id, entry) {
        (void)id;
        if (string_is(entry, "kind", "steering_added") &&
            !json_is_true(json_object_get(entry, "consumed")))
            return snag_errno(ENOTSUP);
    }

    size_t i;
    const json_t *row;
    json_array_foreach((json_t *)rows, i, row) {
        const char *role = snag_json_string(row, "role");
        if (!strcmp(role, "tool")) continue;
        const json_t *text = json_object_get(row, "text");
        const json_t *original = json_array_get(turn->items, i);
        const char *event = NULL, *request = NULL;
        uint64_t source = 0u;
        if (!json_equal(text, json_object_get(original, "text"))) return snag_errno(ENOTSUP);
        if (!strcmp(role, "user")) {
            if (snag_json_integer_u64(row, "source", &source) < 0) return -1;
            if (source == turn->start && string_is(input, "source", "submit")) {
                event = "input_received";
                request = protected_id(input, "request");
            } else {
                event = "steering_added";
                request = snapshot_steer_id(turn, source, text);
                if (request && remember_protected_id(pager->requests, request) < 0) return -1;
            }
            if (!request) return snag_errno(ENOTSUP);
        }
        if (role_snapshot_row(pager->snapshot, role, text, source, event, turn->turn,
                request) < 0)
            return -1;
    }
    return 0;
}

static bool
restore_file_rows(struct protected_pager *pager, const json_t *input, const json_t *rows)
{
    if (!pager->read.restoring) return true;
    const char *digest = snag_json_string(input, "private_input_sha256");
    struct snag_secret_set *masks = pager->file_masks;
    size_t visible;
    uint64_t deadline = pager->read.deadline;

    if (digest) {
        const char *text = snag_json_string(pager->turn.input, "text");
        json_t *annotation = snag_view_restore_file_input(text, digest, &visible);
        bool valid = annotation && masks;
        if (valid && !masks->checked_config) {
            masks->checked_config = pager->base_masks->checked_config;
            valid = snag_secret_set_limit(masks, SNAG_WIRE_BODY_MAX) == 0 &&
                snag_secret_set_merge_until(masks, pager->base_masks, deadline, NULL, 0u) == 0;
        }
        if (valid) {
            valid = snag_secret_set_retain_literals(masks,
                json_object_get(annotation, "literals"), deadline) == 0;
        }
        json_decref(annotation);
        if (!valid) return false;
    }
    if (!masks || !masks->checked_config) {
        if (strcmp(pager->turn.outcome, "turn_failed")) return true;
        masks = NULL;
    }

    const struct snag_secret_set *current = masks ? masks : pager->base_masks;
    if (!current || !current->checked_config) return false;
    json_t *projected = snag_protected_turn_rows(&pager->turn, &current->wire,
        digest ? &visible : NULL, deadline);
    bool exact = projected && json_equal(projected, rows);
    json_decref(projected);
    return exact;
}

static json_t *
turn_receipt_payload(const struct snag_binary_record *record,
    const struct snag_binary_anchor *before, const struct snag_protected_turn *turn,
    const char *session, uint64_t created_ms)
{
    if (record->kind != SNAG_BINARY_PUBLIC_PROJECTION ||
        record->version != SNAG_BINARY_TURN_PROJECTION_VERSION ||
        record->flags != SNAG_BINARY_RECORD_OPTIONAL ||
        record->size > SNAG_BINARY_PUBLIC_PROJECTION_BYTES)
        return NULL;

    json_t *payload = json_loadb((const char *)record->payload, record->size,
        JSON_REJECT_DUPLICATES, NULL);
    json_t *anchor = protection_bound(before);
    const json_t *input = json_object_get(payload, "input");
    bool matches = anchor && protected_id(payload, "instance") &&
        snag_json_exact_keys(payload, input ?
            "session created_ms instance policy turn start kind outcome close rows input" :
            "session created_ms instance policy turn start kind outcome close rows") &&
        string_is(payload, "session", session) && number_is(payload, "created_ms", created_ms) &&
        number_is(payload, "policy", 1u) && string_is(payload, "turn", turn->turn) &&
        number_is(payload, "start", turn->start) && string_is(payload, "kind", turn->kind) &&
        string_is(payload, "outcome", turn->outcome) &&
        json_equal(json_object_get(payload, "close"), anchor);
    json_decref(anchor);
    if (matches) return payload;
    json_decref(payload);
    return NULL;
}

static int
protected_turn_receipt(struct protected_pager *pager, const struct snag_binary_record *record,
    uint64_t sequence, const struct snag_binary_anchor *before,
    const struct snag_binary_anchor *after)
{
    struct snag_protected_turn *turn = &pager->turn;
    if (!turn->outcome || !pager->turn_possible ||
        (!pager->interval && !pager->fork && !pager->startup && !pager->count &&
            turn->start != pager->first) ||
        !pager->turn_close || sequence != pager->turn_close + 1u ||
        before->next_seq != sequence || after->next_seq != sequence + 1u ||
        before->end >= after->end)
        return snag_errno(ENOTSUP);
    json_t *payload = turn_receipt_payload(record, before, turn, pager->view.id,
        pager->read.identity.created_ms);
    const char *instance = protected_id(payload, "instance");
    const json_t *input = json_object_get(payload, "input");
    const json_t *rows = json_object_get(payload, "rows");
    bool failed = !strcmp(turn->outcome, "turn_failed");
    bool matches = payload &&
        (!failed || (!pager->fork && (!pager->read.restoring || turn->mixed) &&
            (turn->input_irc ||
            (!pager->startup && pager->count && string_is(input, "source", "submit"))) &&
            !json_object_get(input, "private_input_sha256"))) &&
        turn_input_matches(pager, input, turn->kind, turn->start) &&
        snag_protected_turn_rows_match(turn, rows,
            json_object_get(input, "private_input_sha256") != NULL) &&
        turn_instance_matches(pager, instance, turn->start, sequence, after) &&
        restore_file_rows(pager, input, rows);
    const char *response;
    json_t *seen;
    json_object_foreach(turn->responses, response, seen) {
        (void)seen;
        if (!matches || remember_protected_id(pager->responses, response) < 0) {
            matches = false;
            break;
        }
    }
    int rc = -1;
    if (matches && remember_protected_id(pager->turns, turn->turn) == 0 &&
        remember_protected_id(pager->requests, protected_id(input, "request")) == 0) {
        rc = pager->snapshot ? snapshot_turn(pager, input, rows) : 0;
        if (!rc) rc = protected_pair_append(pager, turn->start, sequence, sequence, instance);
        if (!rc) {
            pager->pairs[pager->count - 1u].cwd_source = pager->activity.turn_cwd_source;
            pager->pairs[pager->count - 1u].has_rows = json_array_size(rows) != 0u;
            const json_t *row = turn->final_row ? json_array_get(rows, turn->final_row - 1u) : NULL;
            protected_final(pager, row);
        }
    }
    json_decref(payload);
    return rc < 0 ? snag_errno(EBADMSG) : 0;
}

static bool
startup_passive_record(const char *type, const json_t *data)
{
    if (snag_string_in(type, "session_named session_options session_checkpoint irc_snapshot"))
        return true;
    struct snag_irc_event event;
    if (!snag_string_in(type, "irc_event irc_event_v2") ||
        snag_irc_event_record_read(type, data, &event) < 0 ||
        event.input || event.urgent || event.reply) {
        return false;
    }
    /* Local stream removal emits an unrouted status after its scoped disconnects. */
    return event.routed ||
        (event.kind == SNAG_IRC_DISCONNECTED && event.classified &&
            !event.local && !event.historical && !event.stream[0] && !event.sequence &&
            snag_irc_stream_endpoint_valid(event.endpoint) &&
            !strcmp(event.text, "endpoint removed"));
}

static int
protected_pair_record(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct protected_pager *pager = opaque;
    if (snag_string_in(type, "context_recovery_boundary")) return snag_errno(ENOTSUP);
    if (!pager->negotiated_turns)
        return protected_clean_record(pager, record, sequence, before, after, type, data);

    if (pager->startup && sequence == 1u) {
        pager->startup_verified = startup_record_matches(pager->startup, record,
            &after->before, type);
        if (!pager->startup_verified) return snag_errno(EBADMSG);
    } else if (pager->startup && pager->startup_passive) {
        pager->startup_passive = startup_passive_record(type, data);
    }

    if (pager->turn_close) {
        if (type || record->kind != SNAG_BINARY_PUBLIC_PROJECTION ||
            record->version != SNAG_BINARY_TURN_PROJECTION_VERSION ||
            protected_turn_receipt(pager, record, sequence, &before->before, &after->before) < 0)
            return snag_errno(ENOTSUP);
        snag_protected_turn_advance(&pager->turn);
        pager->turn_close = 0u;
        pager->clean_possible = false;
        return 0;
    }
    if (pager->turn_possible && type) {
        int rc = !strcmp(type, "turn_failed") ?
            snag_protected_turn_fail(&pager->turn, sequence, data) :
            snag_protected_turn_event(&pager->turn, sequence, type, data);
        if (rc < 0) pager->turn_possible = false;
    }
    if (type && pager->collect_activity) {
        if (pager->turn_possible) {
            struct history_turn_activity *activity = &pager->activity;
            json_t *row = history_activity_record(activity, record, sequence, type, data,
                NULL, pager->read.deadline);
            if (row && json_array_size(activity->tool_rows) < SNAG_HISTORY_ACTIVITY_ROWS) {
                if (!activity->tool_rows) activity->tool_rows = json_array();
                (void)json_array_append(activity->tool_rows, row);
            }
            json_decref(row);
        } else {
            pager->activity.unavailable = true;
        }
    }

    size_t groups = pager->count;
    if (pager->clean_possible &&
        protected_clean_record(pager, record, sequence, before, after, type, data) < 0) {
        if (pager->snapshot && type && !strcmp(type, "turn_completed") && pager->read.proof)
            return -1;
        pager->clean_possible = false;
    }
    if (type && (pager->clean_possible || pager->turn_possible) &&
        (!pager->read.has_sealed || sequence >= pager->read.sealed.next_seq))
        history_timing_record(&pager->timing, record, data);
    if (type && pager->collect_totals && (pager->clean_possible || pager->turn_possible))
        history_totals_record(&pager->totals, record, sequence, data, pager->fork != NULL);
    if (pager->count > groups) {
        if (sequence == 2u && number_is(pager->fork, "version", 3u)) {
            pager->clean_possible = false;
        } else if (!(pager->fork && sequence == 2u)) {
            if (pager->turn_possible && pager->turn.outcome)
                snag_protected_turn_advance(&pager->turn);
        }
        return 0;
    }

    if (!type && (record->kind != SNAG_BINARY_PUBLIC_PROJECTION || !pager->clean_possible))
        return snag_errno(ENOTSUP);
    if (type && snag_string_in(type,
            "turn_completed turn_completed_silent turn_interrupted turn_failed")) {
        if (!pager->turn_possible || before->before.next_seq != sequence ||
            after->before.next_seq != sequence + 1u)
            return snag_errno(ENOTSUP);
        pager->turn_close = sequence;
    }
    if (pager->read.has_sealed && !pager->read.sealed_verified &&
        (pager->count > (pager->fork ? 1u : 0u) ||
            (pager->fork_seen && number_is(pager->fork, "version", 3u)) ||
            (pager->startup_verified && pager->startup_passive)) &&
        pager->turn_possible && !pager->turn_close &&
        !pager->turn.start && !pager->turn.input && !pager->turn.compact[0] &&
        anchor_matches_tail(&after->before, &pager->read.sealed))
        pager->read.sealed_verified = true;
    return pager->clean_possible || pager->turn_possible ? 0 : snag_errno(ENOTSUP);
}

static int
protected_interval_lead_origin(struct protected_pager *pager,
    const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after)
{
    uint16_t previous = pager->interval_previous_kind;
    pager->interval_previous_kind = record->kind;
    if (!pager->interval_origin_seen &&
        (record->kind == SNAG_BINARY_INPUT_RECEIVED || record->kind == SNAG_BINARY_IRC_ADMITTED ||
            record->kind == SNAG_BINARY_INPUT_TIMER_RECEIVED ||
            record->kind == SNAG_BINARY_TURN_STARTED)) {
        if (record->kind != SNAG_BINARY_INPUT_RECEIVED || sequence != pager->first)
            return snag_errno(EBADMSG);
        pager->interval_origin_seen = true;
    }
    if (!pager->interval_origin_seen || record->kind != SNAG_BINARY_PUBLIC_PROJECTION ||
        record->flags != SNAG_BINARY_RECORD_OPTIONAL) return 0;
    if (record->size > SNAG_BINARY_PUBLIC_PROJECTION_BYTES) return snag_errno(EBADMSG);

    json_t *receipt = json_loadb((const char *)record->payload, record->size,
        JSON_REJECT_DUPLICATES, NULL);
    const json_t *input = json_object_get(receipt, "input");
    bool matches_sequence = number_is(input, "seq", pager->first);
    if (matches_sequence) {
        bool v4 = record->version == SNAG_BINARY_TURN_PROJECTION_VERSION;
        bool v2 = record->version == SNAG_BINARY_INITIAL_PROJECTION_VERSION;
        json_t *anchor = protection_bound(&before->before);
        const char *predecessor = protected_id(pager->interval, "predecessor");
        /* Match the writer's role proof using the receipt's whole batch and
         * the immediately preceding canonical close or terminal. */
        pager->interval_origin_proved = before->before.next_seq == sequence &&
            after->before.next_seq == sequence + 1u &&
            ((v4 && previous == SNAG_BINARY_TURN_COMPLETED) ||
                (v2 && previous == SNAG_BINARY_RESPONSE_COMPLETED)) &&
            anchor && json_equal(anchor, json_object_get(receipt, v4 ? "close" : "terminal")) &&
            string_is(receipt, "session", pager->view.id) &&
            number_is(receipt, "created_ms", pager->read.identity.created_ms) &&
            number_is(receipt, "policy", 1u) && predecessor &&
            string_is(receipt, "instance", predecessor) &&
            string_is(input, "request", pager->request) && string_is(input, "source", "submit");
        json_decref(anchor);
    }
    json_decref(receipt);
    return matches_sequence && !pager->interval_origin_proved ? snag_errno(EBADMSG) : 0;
}

static void
protected_interval_select_owner(struct protected_pager *pager)
{
    const json_t *issuer = json_array_get(pager->interval_prior, pager->interval_cut);
    pager->read.instance = issuer ? protected_id(issuer, "instance") : pager->instance;
    pager->interval_owner_end = (struct snag_journal_cursor){0};
    if (issuer)
        (void)read_watermark(json_object_get(issuer, "through"), &pager->interval_owner_end);
}

static int
protected_interval_advance_owner(struct protected_pager *pager,
    const struct snag_binary_cursor *after)
{
    const struct snag_journal_cursor *cut = &pager->interval_owner_end;
    while (cut->next_seq && after->next_seq >= cut->next_seq) {
        if (after->next_seq != cut->next_seq || !anchor_matches_tail(&after->before, cut) ||
            pager->turn_close || pager->turn.start || pager->turn.input ||
            pager->turn.compact[0] || pager->turn.unsettled_process ||
            pager->turn.irc_sources.len || json_object_size(pager->turn.queue) ||
            json_object_size(pager->turn.steers))
            return snag_errno(ENOTSUP);
        ++pager->interval_cut;
        protected_interval_select_owner(pager);
    }
    return 0;
}

static int
protected_interval_begin(struct protected_pager *pager, const struct snag_binary_record *record,
    uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data, const struct snag_journal_cursor *startup_cut)
{
    uint64_t marker = pager->interval_floor.next_seq - 1u;
    bool boundary = snag_string_in(type, "context_recovery_boundary");
    if (sequence < marker) {
        /* Verify the origin and retain only the completed compaction ID. */
        if (boundary) return snag_errno(ENOTSUP);
        if (snag_string_in(type, "compaction_completed")) {
            const char *summary = protected_id(data, "compact_id");
            if (!summary || (!startup_cut && record->kind != SNAG_BINARY_COMPACTION_COMPLETED))
                return snag_errno(EBADMSG);
            memcpy(pager->turn.summary, summary, sizeof(pager->turn.summary));
        }
        if (pager->startup) {
            if (sequence == 1u)
                pager->interval_origin_proved =
                    startup_record_matches(pager->startup, record, &after->before, type);
        } else if (!pager->interval_origin_proved) {
            return protected_interval_lead_origin(pager, record, sequence, before, after);
        }
        return 0;
    }

    enum snag_binary_kind kind;
    struct snag_journal_cursor predecessor;
    const json_t *interval = pager->interval;
    const char *successor = protected_id(data, "successor");
    bool first_owner = startup_cut && startup_cut->next_seq == pager->interval_floor.next_seq;
    /* Restore proves the startup cut; paging binds the first sealed issuer. */
    bool successor_matches = startup_cut ?
        successor && (!strcmp(successor, pager->instance) == first_owner) :
        string_is(data, "successor", pager->read.instance);
    if (sequence != marker || !boundary || !pager->interval_origin_proved ||
        snag_binary_event_kind("context_recovery_boundary", &kind) < 0 ||
        record->kind != (uint16_t)kind || record->flags || record->active_time ||
        record->version != 1u || before->before.turns != after->before.turns ||
        !snag_json_exact_keys(data,
            "operation session predecessor successor config_sha256 role cut") ||
        !string_is(data, "session", pager->view.id) ||
        !successor_matches ||
        !string_is(data, "role", pager->startup ? "startup" : "lead") ||
        !json_equal(json_object_get(data, "operation"), json_object_get(interval, "operation")) ||
        !json_equal(json_object_get(data, "predecessor"),
            json_object_get(interval, "predecessor")) ||
        !json_equal(json_object_get(data, "config_sha256"),
            json_object_get(interval, "config_sha256")) ||
        !read_watermark(json_object_get(data, "cut"), &predecessor) ||
        (startup_cut && !json_equal(
            json_object_get(data, "cut"), json_object_get(interval, "cut"))) ||
        predecessor.next_seq != marker || predecessor.offset < SNAG_BINARY_HEADER_SIZE ||
        !anchor_matches_tail(&before->before, &predecessor) ||
        !anchor_matches_tail(&after->before, &pager->interval_floor))
        return snag_errno(ENOTSUP);

    pager->interval_started = true;
    return startup_cut ? 0 : protected_interval_advance_owner(pager, after);
}

static int
protected_interval_record(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct protected_pager *pager = opaque;
    if (!pager->interval_started)
        return protected_interval_begin(pager, record, sequence, before, after, type, data, NULL);
    /* Idle recovery does not authorize an automatic turn on a saved Goal. */
    if (snag_string_in(type, "turn_started") && string_is(data, "input_kind", "goal"))
        return snag_errno(ENOTSUP);
    int rc = protected_pair_record(pager, record, sequence, before, after, type, data);
    /* The Turns reducer cannot carry an unresolved process across a receipt. */
    if (rc < 0) return rc;
    if (pager->turn.unsettled_process) return snag_errno(ENOTSUP);
    return protected_interval_advance_owner(pager, after);
}

static size_t
protected_pair_before(const struct protected_pager *pager, uint64_t sequence)
{
    size_t first = 0u, end = pager->count;
    while (first < end) {
        size_t mid = first + (end - first) / 2u;
        if (pager->pairs[mid].input < sequence) first = mid + 1u;
        else end = mid;
    }
    return first;
}

static size_t
omit_row_timestamps(json_t *rows, size_t excess)
{
    size_t saved = 0u;
    for (size_t i = json_array_size(rows); i && saved < excess; --i) {
        json_t *row = json_array_get(rows, i - 1u);
        const char *time = snag_json_string(row, "timestamp");
        if (!time) continue;
        /* The generated timestamp is plain ASCII in both JSON encodings. */
        saved += sizeof(",\"timestamp\":\"\"") - 1u + strlen(time);
        json_object_del(row, "timestamp");
    }
    return saved;
}

static int
protected_row_time(struct protected_pager *pager, uint64_t sequence, struct snag_buf *scratch,
    uint64_t *milliseconds)
{
    struct snag_binary_record event;
    struct snag_binary_anchor before, after;
    if (snag_history_scan_record(pager->scan, sequence, scratch, &event, &before, &after) < 0) {
        return -1;
    }
    *milliseconds = event.timestamp_ms;
    return 0;
}

static json_t *
protected_pair_row(const json_t *record, const char *role)
{
    return json_pack("{s:O,s:s,s:O}", "id", json_object_get(record, "id"), "role", role,
        "text", json_object_get(record, "text"));
}

static bool
protected_pair_instance_matches(const struct protected_pager *pager,
    const struct protected_pair *pair, const json_t *data)
{
    const char *instance = protected_id(data, "instance");
    return instance && (!pager->read.has_sealed || pager->read.sealed_verified) &&
        !strcmp(instance, pair->instance);
}

static int
protected_page_pair(struct protected_pager *pager, const struct protected_pair *pair,
    struct snag_buf *scratch, json_t **proof, json_t **user, json_t **assistant)
{
    struct snag_binary_record record;
    struct snag_binary_anchor before, after;
    if (pager->fork && pair->input == 2u) {
        if (pair->receipt != 2u || pair->close != 2u ||
            snag_history_scan_record(pager->scan, 2u, scratch, &record, &before, &after) < 0 ||
            before.next_seq > 2u || after.next_seq <= 2u ||
            !protected_fork_kind(record.kind, pager->fork) || record.flags)
            return snag_errno(EBADMSG);
        const char *type = NULL;
        json_t *data = NULL;
        if (snag_binary_legacy_decode(&record, &type, &data) < 0 ||
            strcmp(type ? type : "", "session_forked") ||
            !protected_fork_matches(pager->view.id, data, pager->fork)) {
            json_decref(data);
            return snag_errno(EBADMSG);
        }
        char user_id[SNAG_ID_HEX_LEN + 16u], assistant_id[SNAG_ID_HEX_LEN + 16u];
        int user_n = snprintf(user_id, sizeof(user_id), "fork/%s/user",
            snag_json_string(data, "request_id"));
        int assistant_n = snprintf(assistant_id, sizeof(assistant_id), "fork/%s/assistant",
            snag_json_string(data, "item_id"));
        *proof = json_pack("{s:i,s:i,s:O,s:O,s:O,s:O}", "fork", 1, "seq", 2,
            "request_id", json_object_get(data, "request_id"),
            "turn_id", json_object_get(data, "turn_id"),
            "response_id", json_object_get(data, "response_id"),
            "item_id", json_object_get(data, "item_id"));
        *user = user_n > 0 && (size_t)user_n < sizeof(user_id)
            ? json_pack("{s:s,s:s,s:O}", "id", user_id, "role", "user", "text",
                  json_object_get(data, "user"))
            : NULL;
        *assistant = assistant_n > 0 && (size_t)assistant_n < sizeof(assistant_id)
            ? json_pack("{s:s,s:s,s:O}", "id", assistant_id, "role", "assistant", "text",
                  json_object_get(data, "assistant"))
            : NULL;
        json_decref(data);
        return *proof && *user && *assistant ? 0 : snag_errno(ENOMEM);
    }
    if (snag_history_scan_record(pager->scan, pair->close, scratch, &record, &before, &after) < 0)
        return -1;
    if (record.kind != SNAG_BINARY_TURN_COMPLETED || record.flags) return snag_errno(EBADMSG);
    if (snag_history_scan_record(pager->scan, pair->receipt, scratch, &record, &before, &after) < 0)
        return -1;
    if (record.kind != SNAG_BINARY_PUBLIC_PROJECTION ||
        before.next_seq != pair->receipt || after.next_seq != pair->receipt + 1u)
        return snag_errno(EBADMSG);
    /* Membership in the same authenticated chain binds the exact receipt
     * previously checked with its input, terminal response and later close. */
    json_t *data = json_loadb((const char *)record.payload, record.size,
        JSON_REJECT_DUPLICATES, NULL);
    if (!data || !protected_pair_instance_matches(pager, pair, data)) {
        json_decref(data);
        return snag_errno(EBADMSG);
    }
    *proof = projection_proof(&pager->read, data, &before, &after);
    *user = protected_pair_row(json_object_get(data, "input"), "user");
    *assistant = protected_pair_row(json_array_get(json_object_get(data, "rows"), 0u), "assistant");
    json_decref(data);
    if (!*proof || !*user || !*assistant) return snag_errno(ENOMEM);
    uint64_t milliseconds;
    if (protected_row_time(pager, pair->input, scratch, &milliseconds) < 0 ||
        set_row_timestamp(*user, milliseconds) < 0 ||
        protected_row_time(pager, pair->receipt - 1u, scratch, &milliseconds) < 0) {
        return -1;
    }
    return set_row_timestamp(*assistant, milliseconds);
}

static int
protected_page_group(struct protected_pager *pager, const struct protected_pair *pair,
    struct snag_buf *scratch, json_t **proof, json_t **rows)
{
    if (pair->close == pair->receipt && pair->input != pair->close) {
        struct snag_binary_record record;
        struct snag_binary_anchor before, after;
        if (snag_history_scan_record(pager->scan, pair->receipt, scratch, &record, &before,
                &after) < 0 || record.kind != SNAG_BINARY_PUBLIC_PROJECTION ||
            record.version != SNAG_BINARY_TURN_PROJECTION_VERSION ||
            !pager->negotiated_turns)
            return snag_errno(EBADMSG);
        json_t *payload = json_loadb((const char *)record.payload, record.size,
            JSON_REJECT_DUPLICATES, NULL);
        if (!payload || !protected_pair_instance_matches(pager, pair, payload)) {
            json_decref(payload);
            return snag_errno(EBADMSG);
        }
        json_t *items = json_array();
        *rows = json_array();
        const json_t *source = json_object_get(payload, "rows");
        int rc = -1;
        if (!items || !*rows) goto done;
        size_t i;
        json_t *item;
        uint64_t prior_source = 0u, milliseconds = 0u;
        json_array_foreach((json_t *)source, i, item) {
            /* The verified receipt distinguishes the originating event from
             * the consumption position of queued input and steering. */
            uint64_t origin;
            if (snag_json_integer_u64(item, "source", &origin) < 0 || !origin) goto done;
            if (origin != prior_source &&
                protected_row_time(pager, origin, scratch, &milliseconds) < 0) goto done;
            prior_source = origin;
            json_t *identity = json_pack("{s:O,s:O,s:O}", "seq", json_object_get(item, "seq"),
                "id", json_object_get(item, "id"), "role", json_object_get(item, "role"));
            json_t *row = protected_pair_row(item, snag_json_string(item, "role"));
            if (!identity || !row || set_row_timestamp(row, milliseconds) < 0) {
                json_decref(identity);
                json_decref(row);
                goto done;
            }
            int added = json_array_append_new(items, identity);
            added |= json_array_append_new(*rows, row);
            if (added < 0) goto done;
        }
        *proof = json_pack("{s:i,s:O,s:i,s:O,s:O,s:O,s:O,s:O,s:o,s:O}", "v", 4,
            "instance", json_object_get(payload, "instance"), "policy", 1,
            "turn", json_object_get(payload, "turn"), "start", json_object_get(payload, "start"),
            "kind", json_object_get(payload, "kind"),
            "outcome", json_object_get(payload, "outcome"),
            "close", json_object_get(payload, "close"), "receipt", protection_bound(&after),
            "items", items);
        const json_t *input = json_object_get(payload, "input");
        if (*proof && (!input || json_object_set(*proof, "input", (json_t *)input) == 0)) rc = 0;
    done:
        json_decref(items);
        json_decref(payload);
        return rc;
    }

    json_t *user = NULL, *assistant = NULL;
    int rc = protected_page_pair(pager, pair, scratch, proof, &user, &assistant);
    if (!rc) {
        *rows = json_pack("[O,O]", user, assistant);
        if (!*rows) rc = -1;
    }
    json_decref(user);
    json_decref(assistant);
    return rc;
}

static int
protected_group_size(const json_t *proof, const json_t *rows, size_t *wire, size_t *shared)
{
    struct snag_buf bytes = {.max = SNAG_HISTORY_PAGE_BYTES};
    int rc = json_dump_callback(proof, append_json, &bytes, JSON_COMPACT);
    *wire = bytes.len + 1u;
    *shared = 0u;
    for (size_t i = 0u; !rc && i < json_array_size(rows); ++i) {
        snag_buf_reset(&bytes);
        rc = json_dump_callback(json_array_get(rows, i), append_json, &bytes, JSON_COMPACT);
        *wire += bytes.len + 1u;
        *shared += shared_row_bytes(&bytes);
    }
    snag_buf_free(&bytes);
    return rc;
}

static void
history_budget_tool(json_t *row, size_t *spare)
{
    if (!json_object_get(row, "tool")) return;
    if (*spare < SNAG_HISTORY_TOOL_DISPLAY_BYTES) {
        (void)json_object_del(row, "tool");
    } else {
        *spare -= SNAG_HISTORY_TOOL_DISPLAY_BYTES;
    }
}

struct sealed_tool_display {
    struct history_turn_activity activity;
    json_t *details;
    uint64_t deadline;
};

static int
sealed_tool_record(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct sealed_tool_display *display = opaque;
    (void)before;
    (void)after;
    if (!type) return 0;
    json_t *row = history_activity_record(&display->activity, record, sequence, type, data,
        NULL, display->deadline);
    const char *id = snag_json_string(row, "id");
    json_t *detail = json_object_get(row, "tool");
    int rc = detail && id ? json_object_set(display->details, id, detail) : 0;
    json_decref(row);
    return rc;
}

static void
protected_tool_group(struct protected_pager *pager, const struct protected_pair *pair,
    json_t *rows, size_t first, size_t end, size_t *spare, size_t *budget)
{
    if (!pair->cwd_source || pair->cwd_source >= pair->input ||
        *spare < SNAG_HISTORY_TOOL_DISPLAY_BYTES || !*budget)
        return;

    size_t i = first;
    while (i < end && !string_is(json_array_get(rows, i), "role", "tool")) ++i;
    if (i == end) return;

    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_record record;
    struct snag_binary_anchor before, after;
    struct sealed_tool_display display = {
        .details = json_object(), .deadline = pager->read.deadline};
    const char *type = NULL;
    json_t *data = NULL;
    if (display.details &&
        snag_history_scan_record(pager->scan, pair->cwd_source, &scratch,
            &record, &before, &after) == 0 &&
        snag_binary_legacy_decode(&record, &type, &data) == 0 && type) {
        history_tool_cwd(&display.activity, pair->cwd_source, type, data);
    }
    json_decref(data);
    snag_buf_free(&scratch);

    /* A failed optional join leaves the original verified rows intact. */
    if (display.activity.cwd &&
        snag_history_scan_range(pager->scan, pair->input, pair->receipt, budget,
            sealed_tool_record, &display) == 0) {
        for (; i < end && *spare >= SNAG_HISTORY_TOOL_DISPLAY_BYTES; ++i) {
            json_t *row = json_array_get(rows, i);
            const char *id = snag_json_string(row, "id");
            json_t *detail = id ? json_object_get(display.details, id) : NULL;
            if (detail && json_object_set(row, "tool", detail) == 0)
                *spare -= SNAG_HISTORY_TOOL_DISPLAY_BYTES;
        }
    }
    history_activity_clear(&display.activity);
    json_decref(display.details);
}

static void
protected_tool_rows(struct protected_pager *pager, size_t first, size_t end,
    const json_t *proofs, size_t proof_offset, json_t *rows, size_t offset, size_t spare)
{
    size_t budget = SNAG_JOURNAL_PAGE_BYTES;
    for (size_t group = first; group < end && spare >= SNAG_HISTORY_TOOL_DISPLAY_BYTES; ++group) {
        const json_t *proof = json_array_get(proofs, proof_offset + group - first);
        bool turn = number_is(proof, "v", 4u);
        size_t count = turn ? json_array_size(json_object_get(proof, "items")) : 2u;
        if (turn) protected_tool_group(pager, &pager->pairs[group], rows, offset, offset + count,
            &spare, &budget);
        offset += count;
    }
}

static int
protected_fork_rows_page(struct protected_pager *pager, struct snag_buf *scratch,
    json_t *proofs, json_t *rows, size_t *used_wire, size_t *used_shared, uint64_t before,
    size_t *next)
{
    size_t wire = *used_wire, shared = *used_shared;
    struct snag_binary_record record;
    struct snag_binary_anchor start, end;
    if (snag_history_scan_record(pager->scan, 2u, scratch, &record, &start, &end) < 0 ||
        start.next_seq != 2u || end.next_seq != 3u || record.flags ||
        record.kind != SNAG_BINARY_SESSION_FORKED_ROWS)
        return snag_errno(EBADMSG);
    const char *type = NULL;
    json_t *data = NULL;
    int rc = -1;
    if (snag_binary_legacy_decode(&record, &type, &data) < 0 ||
        !snag_string_in(type, "session_forked") ||
        !protected_fork_matches(pager->view.id, data, pager->fork))
        goto done;
    const json_t *seed = json_object_get(data, "rows");
    size_t total = json_array_size(seed);
    if (before && (before <= 1u || before > total)) {
        errno = EBADMSG;
        goto done;
    }

    size_t high = before ? (size_t)before - 1u : total, low = high;
    struct snag_buf encoded = {.max = SNAG_HISTORY_PAGE_BYTES};
    json_t *proof = json_pack("{s:i,s:i,s:I,s:I}", "fork", 3, "seq", 2,
        "first", (json_int_t)total, "total", (json_int_t)total);
    if (!proof || json_dump_callback(proof, append_json, &encoded, JSON_COMPACT) < 0)
        goto release;
    size_t proof_wire = encoded.len + 1u;
    if (proof_wire > SNAG_HISTORY_PAGE_BYTES - wire) {
        rc = 1;
        goto release;
    }
    wire += proof_wire;
    while (low && json_array_size(rows) < SNAG_HISTORY_ROWS) {
        const json_t *source = json_array_get(seed, low - 1u);
        char id[SNAG_ID_HEX_LEN + 32u];
        (void)snprintf(id, sizeof(id), "fork/%s/%zu", pager->view.id, low);
        json_t *row = json_pack("{s:s,s:O,s:O}", "id", id,
            "role", json_object_get(source, "role"), "text", json_object_get(source, "text"));
        snag_buf_reset(&encoded);
        if (!row || json_dump_callback(row, append_json, &encoded, JSON_COMPACT) < 0) {
            json_decref(row);
            goto release;
        }
        size_t row_shared = shared_row_bytes(&encoded);
        if (encoded.len + 1u > SNAG_HISTORY_PAGE_BYTES - wire ||
            row_shared > SNAG_HISTORY_PAGE_BYTES - shared) {
            json_decref(row);
            break;
        }
        if (json_array_insert_new(rows, 0u, row) < 0) goto release;
        wire += encoded.len + 1u;
        shared += row_shared;
        --low;
    }
    if (low == high && total) {
        rc = 1;
        goto release;
    }
    snag_buf_reset(&encoded);
    if (json_object_set_new(proof, "first", json_integer(total ? (json_int_t)low + 1 : 0)) < 0 ||
        json_dump_callback(proof, append_json, &encoded, JSON_COMPACT) < 0 ||
        json_array_insert(proofs, 0u, proof) < 0)
        goto release;
    *used_wire = wire - proof_wire + encoded.len + 1u;
    *used_shared = shared;
    *next = low ? low + 1u : 0u;
    rc = 0;
release:
    snag_buf_free(&encoded);
    json_decref(proof);
done:
    json_decref(data);
    return rc;
}

static int
protected_pairs_json(struct protected_pager *pager, const json_t *request,
    uint64_t through, uint64_t before, uint64_t seed_before, bool live, struct snag_buf *reply)
{
    size_t stop = protected_pair_before(pager, through + 1u);
    /* A group that closed after this frozen live cut still belongs to a later
     * page, even though its input already existed when the cut was published. */
    if (live && stop && (pager->pairs[stop - 1u].close > through ||
                           pager->pairs[stop - 1u].receipt > through))
        --stop;
    size_t end = seed_before ? 1u : before ? protected_pair_before(pager, before) : stop;
    bool fork_rows = number_is(pager->fork, "version", 3u);
    bool empty = !stop && !before && !pager->count &&
        (live || pager->interval_started || (pager->startup_verified && pager->startup_passive));
    if ((!stop && !empty) || (stop && pager->pairs[stop - 1u].close > through) ||
        (before && !seed_before && (end >= stop || pager->pairs[end].input != before || !end)))
        return snag_errno(EBADMSG);

    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_record record;
    struct snag_binary_anchor previous, page;
    json_t *result = NULL, *proofs = NULL, *rows = NULL;
    int rc = -1;
    if (snag_history_scan_record(pager->scan, through, &scratch, &record, &previous, &page) < 0)
        goto done;
    if (page.next_seq != through + 1u) {
        errno = EBADMSG;
        goto done;
    }
    proofs = json_array();
    rows = json_array();
    if (!proofs || !rows) goto done;
    /* Reserve the complete wire envelope with the longest possible cursor. */
    const char *type = pager->interval ? "protected_interval_page" :
        pager->negotiated_turns ? "protected_turns_page" : "protected_pairs_page";
    result = json_pack("{s:s,s:s,s:O,s:o,s:O,s:O,s:I,s:b}", "type", type,
        "session", pager->view.id, "request", request, "page_watermark", protection_bound(&page),
        "proofs", proofs, "rows", rows, "next_before", (json_int_t)INT64_MAX, "more", 0);
    if (!result) goto done;
    if (pager->interval && json_object_set_new(result, "gap", json_true()) < 0) goto done;
    if (fork_rows && json_object_set_new(result, "next_seed_before", json_integer(INT64_MAX)) < 0)
        goto done;
    if (json_object_get(request, "final") &&
        json_object_set(result, "final", pager->final ? pager->final : json_null()) < 0) goto done;
    if (json_object_get(request, "timing") && history_set_timing(result, &pager->timing) < 0)
        goto done;
    if (json_object_get(request, "activity") && history_set_activity(result, &pager->activity) < 0)
        goto done;
    if (json_dump_callback(result, append_json, reply, JSON_COMPACT) < 0) goto done;
    size_t wire = reply->len + 1u, shared = 512u, first = end;
    /* A group's times must agree across cursor and timing/final variants.
     * Reserve the largest request, fixed reply fields (including final)
     * and timing independently of this page's actual envelope. */
    size_t timestamp_wire = SNAG_HISTORY_PAGE_BYTES - SNAG_HISTORY_REQUEST_BYTES -
        SNAG_HISTORY_FORK_SEALED_REQUEST_BYTES - SNAG_HISTORY_TIMING_REQUEST_BYTES -
        SNAG_HISTORY_TIMING_REPLY_BYTES - SNAG_HISTORY_ACTIVITY_REQUEST_BYTES -
        SNAG_HISTORY_ACTIVITY_REPLY_BYTES;
    if (pager->interval)
        timestamp_wire -= (number_is(pager->interval, "version", 2u) ?
            SNAG_HISTORY_INTERVAL_CHAIN_BYTES : SNAG_HISTORY_INTERVAL_REQUEST_BYTES) -
            SNAG_HISTORY_REQUEST_BYTES;
    const size_t timestamp_shared = SNAG_HISTORY_PAGE_BYTES - shared;
    while (first && end - first < SNAG_HISTORY_ROWS) {
        if (fork_rows && first == 1u) break;
        json_t *proof = NULL, *group = NULL;
        size_t group_wire = 0u, group_shared = 0u;
        int selected = protected_page_group(pager, &pager->pairs[first - 1u], &scratch,
            &proof, &group);
        if (!selected) {
            selected = protected_group_size(proof, group, &group_wire, &group_shared);
            if (!selected) {
                size_t wire_excess = group_wire > timestamp_wire ? group_wire - timestamp_wire : 0u;
                size_t shared_excess = group_shared > timestamp_shared ?
                    group_shared - timestamp_shared : 0u;
                size_t saved = omit_row_timestamps(group,
                    wire_excess > shared_excess ? wire_excess : shared_excess);
                group_wire -= saved;
                group_shared -= saved;
            }
        }
        bool fits = !selected && group_wire <= SNAG_HISTORY_PAGE_BYTES - wire &&
            group_shared <= SNAG_HISTORY_PAGE_BYTES - shared &&
            json_array_size(group) <= SNAG_HISTORY_ROWS - json_array_size(rows);
        if (fits) {
            selected = json_array_insert(proofs, 0u, proof);
            for (size_t i = json_array_size(group); !selected && i > 0u; --i)
                selected = json_array_insert(rows, 0u, json_array_get(group, i - 1u));
        }
        json_decref(proof);
        json_decref(group);
        if (selected < 0) goto done;
        if (!fits) break;
        --first;
        wire += group_wire;
        shared += group_shared;
    }
    size_t local_first = first, proof_offset = 0u, row_offset = 0u, next_seed = 0u;
    if (fork_rows && first == 1u) {
        size_t local_rows = json_array_size(rows);
        int selected = protected_fork_rows_page(pager, &scratch, proofs, rows, &wire, &shared,
            seed_before, &next_seed);
        if (selected < 0) goto done;
        if (selected == 0) {
            first = 0u;
            proof_offset = 1u;
            row_offset = json_array_size(rows) - local_rows;
        }
    }
    if (first == end && !empty) {
        errno = E2BIG;
        goto done;
    }
    const char *final_id = snag_json_string(json_object_get(result, "final"), "id");
    if (final_id) {
        bool present = false;
        size_t i;
        json_t *row;
        json_array_foreach(rows, i, row) {
            if (string_is(row, "id", final_id)) present = true;
        }
        if (!present && json_object_set_new(result, "final", json_null()) < 0) goto done;
    }
    size_t used = wire > shared ? wire : shared;
    size_t spare = SNAG_HISTORY_PAGE_BYTES - used;
    json_t *tool_rows = json_object_get(json_object_get(result, "activity"), "tool_rows");
    if (tool_rows && live && !pager->activity.closed) {
        const json_t *open = pager->activity.tool_rows;
        size_t available = SNAG_HISTORY_ROWS - json_array_size(rows);
        size_t affordable = spare / SNAG_HISTORY_ACTIVITY_ROW_BYTES;
        if (available > affordable) available = affordable;
        for (size_t i = 0u; i < available && i < json_array_size(open); ++i) {
            /* The pager retains the adjunct for later reads at the same cut. */
            json_t *row = json_copy(json_array_get(open, i));
            if (!row || json_array_append_new(tool_rows, row) < 0) goto done;
            spare -= SNAG_HISTORY_ACTIVITY_ROW_BYTES;
        }
        size_t i;
        json_t *row;
        json_array_foreach(tool_rows, i, row) history_budget_tool(row, &spare);
    }
    if (!json_object_get(request, "final"))
        protected_tool_rows(pager, local_first, end, proofs, proof_offset, rows, row_offset,
            spare);
    snag_buf_reset(reply);
    if (fork_rows) {
        if (next_seed) {
            if (json_object_set_new(result, "next_seed_before",
                    json_integer((json_int_t)next_seed)) < 0)
                goto done;
        } else {
            json_object_del(result, "next_seed_before");
        }
    }
    if (json_object_set_new(result, "next_before",
            json_integer(next_seed ? 2 : first ? (json_int_t)pager->pairs[first].input : 0)) < 0 ||
        json_object_set_new(result, "more", json_boolean(next_seed || first)) < 0)
        goto done;
    if (pager->collect_totals && number_is(request, "timing", 2u))
        history_set_totals(result, &pager->totals);
    rc = history_page_json(result, reply);

done:
    json_decref(result);
    json_decref(proofs);
    json_decref(rows);
    snag_buf_free(&scratch);
    return rc;
}

static int
protected_hold(const char *reason)
{
    char line[128];
    int n = snprintf(line, sizeof(line),
        "{\"type\":\"coverage_hold\",\"reason\":\"%s\",\"rows\":[]}\n", reason);
    return n > 0 && (size_t)n < sizeof(line) ?
        snag_write_full(STDOUT_FILENO, line, (size_t)n) : -1;
}

static bool
protected_pager_source(struct protected_pager *pager, const struct protected_initial *initial,
    const struct snag_journal_cursor *watermark)
{
    return protected_source_matches(&pager->view, initial, NULL) &&
        (!pager->fork || (
            (pager->read.identity.required_read & SNAG_BINARY_FEATURE_FORK) &&
            (pager->read.identity.required_write & SNAG_BINARY_FEATURE_FORK))) &&
        snag_history_scan_check(pager->scan, watermark->offset) == 0;
}

struct earlier_history {
    struct protected_pager *pager;
    struct snag_binary_anchor bound;
    uint64_t failed_response;
    bool gap, has_rows;
};

static int
earlier_record(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct earlier_history *earlier = opaque;
    if (record->kind == SNAG_BINARY_CONTEXT_RECOVERY_BOUNDARY) return snag_errno(ENOTSUP);
    if (earlier->gap) return 0;
    struct protected_pager *pager = earlier->pager;
    const struct snag_protected_turn *turn = &pager->turn;
    bool occupied = pager->turn_close && sequence == pager->turn_close + 1u &&
        before->before.next_seq == sequence && type &&
        record->kind != SNAG_BINARY_PUBLIC_PROJECTION;
    bool failed = pager->turn_possible &&
        record->kind == SNAG_BINARY_TURN_FAILED && string_is(data, "turn_id", turn->turn) &&
        string_is(data, "class", "provider") && turn->start && turn->sampled &&
        !turn->response_open && !turn->cancelled && !turn->compact[0] &&
        !turn->unsettled_process && !json_object_size(turn->calls) &&
        earlier->failed_response && earlier->failed_response + 1u == sequence &&
        before->before.next_seq == sequence && after->before.next_seq == sequence + 1u;
    if (occupied || failed) {
        earlier->gap = true;
        return 0;
    }

    size_t groups = pager->count;
    int rc = protected_pair_record(pager, record, sequence, before, after, type, data);
    if (rc < 0) return rc;
    if (record->kind == SNAG_BINARY_RESPONSE_FAILED && pager->turn_possible)
        earlier->failed_response = sequence;
    if (pager->count != groups) {
        if (record->kind != SNAG_BINARY_PUBLIC_PROJECTION ||
            record->version != SNAG_BINARY_TURN_PROJECTION_VERSION ||
            after->before.next_seq != sequence + 1u) {
            return snag_errno(ENOTSUP);
        }
        earlier->bound = after->before;
        earlier->has_rows |= pager->pairs[groups].has_rows;
    }
    return 0;
}

static bool
earlier_frontier_matches(const struct earlier_history *earlier,
    const struct snag_journal_cursor *frontier, const struct snag_journal_cursor *watermark)
{
    if (frontier->next_seq == earlier->bound.next_seq)
        return anchor_matches_tail(&earlier->bound, frontier);
    if (frontier->next_seq < earlier->bound.next_seq || frontier->next_seq >= watermark->next_seq ||
        (uint64_t)frontier->offset <= earlier->bound.end || frontier->offset >= watermark->offset)
        return false;

    /* A leaf inside a batch shares its digest. Require the exact end of that batch. */
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_record record;
    struct snag_binary_anchor before, after;
    bool matches = snag_history_scan_record(earlier->pager->scan, frontier->next_seq - 1u,
        &scratch, &record, &before, &after) == 0 && anchor_matches_tail(&after, frontier);
    snag_buf_free(&scratch);
    return matches;
}

static int
read_protected_earlier(struct snag_store *store, const char *id, const json_t *request)
{
    const char *instance = protected_id(request, "instance");
    const json_t *input = json_object_get(request, "initial");
    const json_t *requested_frontier = json_object_get(request, "frontier");
    struct protected_initial initial = {
        .next = 1u, .request = protected_id(input, "id"),
        .streamed = {.max = SNAG_MAX_PUBLIC_ITEM}, .turn_number = 1u};
    struct snag_journal_cursor watermark, frontier;
    if (!snag_json_arg_keys(request, "watermark instance initial directory journal", "frontier",
            NULL, 0u) ||
        !instance || !snag_json_exact_keys(input, "seq id") || !initial.request ||
        snag_json_integer_u64(input, "seq", &initial.seq) < 0 || !initial.seq ||
        !read_watermark(json_object_get(request, "watermark"), &watermark) ||
        watermark.offset < SNAG_BINARY_HEADER_SIZE ||
        initial.seq >= watermark.next_seq ||
        (requested_frontier && (!read_watermark(requested_frontier, &frontier) ||
            frontier.next_seq <= 1u || frontier.offset < SNAG_BINARY_HEADER_SIZE)) ||
        !read_protected_file(json_object_get(request, "directory"), &initial.directory) ||
        !read_protected_file(json_object_get(request, "journal"), &initial.journal)) {
        return send_error("invalid");
    }

    struct protected_pager *pager = protected_pager_open(
        store, id, instance, &initial, NULL, NULL, NULL, true);
    if (!pager) return protected_hold("contradiction");
    pager->read.deadline = snag_monotonic_ms() + SNAG_FORWARD_TIMEOUT_MS;
    pager->read.last = watermark.next_seq - 1u;
    struct earlier_history earlier = {.pager = pager};
    struct snag_buf reply = {.max = SNAG_HISTORY_REQUEST_BYTES * 2u};
    const char *hold = "contradiction";
    snag_file_info journal, index, current_index;
    if (snag_fstat(pager->view.log_fd, &journal) < 0 ||
        snag_lstat_at(pager->view.dir_fd, "history.idx", &index) < 0 ||
        !protected_pager_source(pager, &initial, &watermark) ||
        snag_history_scan_recheck(pager->scan, &watermark) < 0)
        goto done;

    /* Verify every index entry through W before reducing the protected prefix. */
    snag_history_scan_compare_index(pager->scan);
    int rc;
    do {
        rc = snag_history_scan_stage(pager->scan, &watermark, SNAG_HISTORY_STAGE_BYTES,
            &pager->staged);
    } while (rc > 0 && !protection_timed_out(&pager->read));
    if (rc || !snag_history_scan_index_verified(pager->scan)) {
        if (rc < 0 && errno == E2BIG) hold = "limit";
        goto done;
    }
    do {
        rc = snag_history_scan_records(pager->scan, SNAG_JOURNAL_PAGE_BYTES, earlier_record,
            &earlier, &pager->checked);
    } while (rc > 0 && !protection_timed_out(&pager->read));

    if (rc || !earlier.gap || !earlier.has_rows ||
        earlier.bound.next_seq >= watermark.next_seq) {
        if (rc >= 0 || errno == ENOTSUP) hold = "unsupported";
        else if (errno == E2BIG) hold = "limit";
        goto done;
    }
    if (requested_frontier && !earlier_frontier_matches(&earlier, &frontier, &watermark))
        goto done;
    json_t *frame = json_pack("{s:s,s:s,s:O,s:o}", "type", "protected_earlier_bound",
        "session", id, "request", request, "page_watermark", protection_bound(&earlier.bound));
    if (frame && json_dump_callback(frame, append_json, &reply, JSON_COMPACT) == 0 &&
        snag_buf_putc(&reply, '\n') == 0 &&
        snag_history_scan_recheck(pager->scan, &watermark) == 0 &&
        protected_source_matches(&pager->view, &initial, &journal) &&
        snag_lstat_at(pager->view.dir_fd, "history.idx", &current_index) == 0 &&
        snag_file_unchanged(&index, &current_index)) {
        hold = NULL;
    }
    json_decref(frame);

done:
    if (protection_timed_out(&pager->read)) hold = "limit";
    protected_pager_close(pager);
    int written = hold ? protected_hold(hold) : write_reply(&reply);
    snag_buf_free(&reply);
    return written;
}

static int
run_protected_earlier(struct snag_store *store, const char *id)
{
    char ready[96];
    int n = snprintf(ready, sizeof(ready),
        "{\"type\":\"protected_earlier_ready\",\"session\":\"%s\"}\n", id);
    if (n <= 0 || (size_t)n >= sizeof(ready) ||
        snag_write_full(STDOUT_FILENO, ready, (size_t)n) < 0)
        return -1;
    char line[SNAG_HISTORY_REQUEST_BYTES];
    size_t length;
    int framed = read_line(line, sizeof(line), &length);
    if (framed <= 0) return framed < 0 ? send_error("invalid") : 0;
    json_t *request = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
    int rc = request ? read_protected_earlier(store, id, request) : send_error("invalid");
    json_decref(request);
    return rc;
}

struct protected_restore {
    struct protected_pager *pager;
    const json_t *fork;
    snag_protected_scope_fn scope;
    void *opaque;
    const struct snag_wire_secrets *chat_masks;
    struct snag_history_recovery *recovery;
    char provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u], model[SNAG_MODEL_MAX_BYTES];
    char effort[SNAG_EFFORT_MAX_BYTES];
    const char *fixed_provider;
    char fixed_model[SNAG_MODEL_MAX_BYTES], fixed_effort[SNAG_EFFORT_MAX_BYTES];
    bool completed, recovery_startup_verified;
};

static bool
protected_chat_text(const char *text, const struct snag_wire_secrets *masks, uint64_t deadline)
{
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    size_t size = strlen(text);
    bool safe = snag_vm_terminal_preview(&preview, text, size, masks, deadline) == 0 &&
        preview.len == size && (!size || !memcmp(preview.data, text, size));
    snag_buf_free(&preview);
    return safe;
}

static bool
protected_chat_record(struct protected_restore *restore, const char *type, const json_t *data)
{
    struct snag_irc_event event;
    if (snag_irc_event_record_read(type, data, &event) < 0) return false;
    if (event.kind != SNAG_IRC_MESSAGE && event.kind != SNAG_IRC_NOTICE) return true;

    uint64_t deadline = restore->pager->read.deadline;
    return protected_chat_text(event.text, restore->chat_masks, deadline) &&
        protected_chat_text(event.nick, restore->chat_masks, deadline);
}

static bool
protected_restore_selection(const struct protected_restore *restore, const json_t *data)
{
    const char *provider = snag_json_string(data, "provider");
    const char *model = snag_json_string(data, "model");
    const char *effort = snag_json_string(data, "effort");
    return provider && model && effort &&
        restore->scope(restore->opaque, provider, model, effort, NULL);
}

static bool
protected_restore_change_primary(struct protected_restore *restore, const json_t *data)
{
    const struct protected_pager *pager = restore->pager;
    const char *model = snag_json_string(data, "new_model");
    const char *effort = snag_json_string(data, "new_effort");
    return pager->count && !pager->turn_close && !pager->turn.start && !pager->turn.input &&
        !pager->turn.compact[0] &&
        string_is(data, "old_provider", restore->fixed_provider) &&
        string_is(data, "new_provider", restore->fixed_provider) &&
        string_is(data, "old_model", restore->fixed_model) &&
        string_is(data, "old_effort", restore->fixed_effort) && model && effort &&
        (strcmp(model, restore->fixed_model) || strcmp(effort, restore->fixed_effort)) &&
        restore->scope(restore->opaque, restore->fixed_provider, model, effort, NULL) &&
        snag_strcpy(restore->fixed_model, sizeof(restore->fixed_model), model) &&
        snag_strcpy(restore->fixed_effort, sizeof(restore->fixed_effort), effort);
}

static int
protected_restore_record(void *opaque, const struct snag_binary_record *record, uint64_t seq,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct protected_restore *restore = opaque;
    struct protected_pager *pager = restore->pager;
    if (restore->recovery) {
        const struct snag_journal_cursor *startup = restore->recovery->startup;
        if (seq + 1u == startup->next_seq) {
            if (!anchor_matches_tail(&after->before, startup)) return snag_errno(ESTALE);
            restore->recovery_startup_verified = true;
        }
        if (!pager->interval_started) {
            /* The stable model at B need not be the original configured model. */
            if (restore->fixed_provider && snag_string_in(type,
                    "session_created model_selection_changed")) {
                bool creation = !strcmp(type, "session_created");
                const char *provider = snag_json_string(data,
                    creation ? "default_provider" : "new_provider");
                const char *model = snag_json_string(data,
                    creation ? "default_model" : "new_model");
                const char *effort = snag_json_string(data,
                    creation ? "default_effort" : "new_effort");
                if (!provider || strcmp(provider, restore->fixed_provider) ||
                    !snag_strcpy(restore->fixed_model, sizeof(restore->fixed_model), model) ||
                    !snag_strcpy(restore->fixed_effort, sizeof(restore->fixed_effort), effort))
                    return snag_errno(ENOTSUP);
            }
            int rc = protected_interval_begin(pager, record, seq, before, after, type, data,
                startup);
            if (!rc && pager->interval_started) {
                restore->recovery->turn_base = before->before.turns;
                if (restore->fixed_provider && !restore->scope(restore->opaque,
                        restore->fixed_provider, restore->fixed_model, restore->fixed_effort, NULL))
                    return snag_errno(ENOTSUP);
            }
            return rc;
        }
        if (snag_string_in(type, "turn_started") && string_is(data, "input_kind", "goal"))
            return snag_errno(ENOTSUP);
    }
    if (restore->fork && seq == 2u && !json_equal(restore->fork, data))
        return snag_errno(ENOTSUP);
    bool bound = restore->pager->turn.mixed || restore->pager->turn.direct_subscription;
    if (restore->chat_masks && snag_string_in(type, "irc_event irc_event_v2") &&
        !protected_chat_record(restore, type, data)) {
        return snag_errno(ENOTSUP);
    }
    if (restore->fixed_provider && type && !strcmp(type, "model_selection_changed")) {
        if (!protected_restore_change_primary(restore, data)) return snag_errno(ENOTSUP);
    } else if (type && !strcmp(type, "response_started")) {
        if (!snag_strcpy(restore->provider, sizeof(restore->provider),
                snag_json_string(data, "provider")) ||
            !snag_strcpy(restore->model, sizeof(restore->model), snag_json_string(data, "model"))) {
            return snag_errno(ENOTSUP);
        }
        if (bound && (!protected_restore_selection(restore, data) ||
                !snag_strcpy(restore->effort, sizeof(restore->effort),
                    snag_json_string(data, "effort")))) {
            return snag_errno(ENOTSUP);
        }
    } else if (bound && type && !strcmp(type, "turn_started")) {
        const json_t *config = json_object_get(data, "config");
        if (!protected_restore_selection(restore, config) ||
            (restore->fixed_provider &&
                (!string_is(config, "provider", restore->fixed_provider) ||
                    !string_is(config, "model", restore->fixed_model) ||
                    !string_is(config, "effort", restore->fixed_effort)))) {
            return snag_errno(ENOTSUP);
        }
    } else if (bound && type && !strcmp(type, "turn_fallback_started")) {
        if (!protected_restore_selection(restore, data)) return snag_errno(ENOTSUP);
    } else if (type && !strcmp(type, "response_completed")) {
        const char *scope = snag_json_string(data, "continuation_scope");
        if ((bound && !scope) || !restore->scope(restore->opaque, restore->provider,
                restore->model, bound ? restore->effort : NULL, scope)) {
            return snag_errno(ENOTSUP);
        }
        restore->completed = true;
    } else if (type && !strcmp(type, "compaction_started")) {
        const char *model = snag_json_string(data, "compaction_model");
        const char *scope = snag_json_string(data, "continuation_scope");
        if ((bound && !scope) ||
            (restore->fixed_provider && (!model || strcmp(model, restore->fixed_model))) ||
            !restore->scope(restore->opaque, NULL, model, NULL, scope)) {
            return snag_errno(ENOTSUP);
        }
    }
    int rc = protected_pair_record(pager, record, seq, before, after, type, data);
    return !rc && restore->recovery && pager->turn.unsettled_process ? snag_errno(ENOTSUP) : rc;
}

static bool
writer_at_cut(const struct snag_session *writer, const struct snag_journal_cursor *cut)
{
    return writer->lock_fd >= 0 && !writer->snapshot_read_only &&
        !writer->append_rollback_pending &&
        !writer->active_turn && !writer->pending_input &&
        writer->next_seq == cut->next_seq && writer->log_end == cut->offset &&
        writer->committed_end <= writer->log_end &&
        !strcmp(writer->prev_sha256, cut->prev_sha256);
}

int
snag_history_restore_protected_turns(struct snag_store *store, struct snag_session *writer,
    const struct snag_journal_cursor *cut, uint64_t original, const char *request,
    const json_t *startup, struct snag_history_recovery *recovery, bool mixed,
    bool direct_subscription,
    const struct snag_wire_secrets *chat_masks, const struct snag_secret_set *base_masks,
    struct snag_secret_set *restored_masks, const struct snag_config *fixed_primary,
    snag_protected_scope_fn scope, void *opaque, struct snag_protected_turn *restored)
{
    snag_file_info directory, journal;
    const json_t *event = writer->fork;
    bool fork_rows = number_is(event, "version", 3u);
    if (!writer_at_cut(writer, cut) || !scope || (startup && !startup_valid(startup, cut)) ||
        (restored_masks && (!base_masks || !base_masks->checked_config || startup)) ||
        snag_fstat(writer->dir_fd, &directory) < 0 ||
        snag_fstat(writer->log_fd, &journal) < 0 || journal.st_size != cut->offset)
        return snag_errno(ESTALE);
    if (fork_rows && ((startup != NULL) == string_is(event, "address", "lead") ||
            (!startup && (original != 2u || !request || !string_is(event, "operation", request)))))
        return snag_errno(ESTALE);
    json_t *fork = fork_rows ? json_pack("{s:i,s:O,s:O,s:O,s:O}", "version", 3,
        "source", json_object_get(event, "source"),
        "watermark", json_object_get(event, "watermark"),
        "operation", json_object_get(event, "operation"),
        "seed_sha256", json_object_get(event, "seed_sha256")) : NULL;
    if (fork_rows && !fork) return -1;
    struct protected_initial input = {
        .seq = fork_rows ? 2u : original, .next = 1u,
        .request = fork_rows ? NULL : request, .turn_number = fork_rows ? 0u : 1u,
        .directory = {(uint64_t)directory.st_dev, (uint64_t)directory.st_ino},
        .journal = {(uint64_t)journal.st_dev, (uint64_t)journal.st_ino},
        .streamed = {.max = SNAG_MAX_PUBLIC_ITEM},
    };
    char instance[SNAG_ID_HEX_LEN + 1u] = "";
    if (recovery && (event || !writer->context_recovery_seq || !mixed || direct_subscription ||
            !chat_masks || !recovery->startup ||
            !snag_hex_is_lower(recovery->instance, SNAG_ID_HEX_LEN) ||
            !snag_strcpy(instance, sizeof(instance), recovery->instance))) {
        json_decref(fork);
        return snag_errno(ENOTSUP);
    }
    struct protected_pager *pager = protected_pager_open(store, writer->id, instance,
        &input, NULL, fork, startup, true);
    json_decref(fork);
    if (!pager) return -1;
    pager->turn.mixed = mixed;
    pager->turn.direct_subscription = direct_subscription;
    bool bound = mixed || direct_subscription;
    if (bound && !fork_rows) pager->clean_possible = false;
    pager->read.restoring = true;
    pager->base_masks = base_masks;
    pager->file_masks = restored_masks;
    pager->read.deadline = snag_monotonic_ms() + 5000u;
    pager->read.last = cut->next_seq - 1u;
    if (recovery) {
        pager->interval = json_incref((json_t *)recovery->proof);
        if (!read_watermark(json_object_get(pager->interval, "boundary"), &pager->interval_floor) ||
            pager->interval_floor.next_seq - 1u != writer->context_recovery_seq ||
            pager->interval_floor.next_seq > recovery->startup->next_seq ||
            recovery->startup->next_seq > cut->next_seq ||
            (pager->interval_floor.next_seq == recovery->startup->next_seq &&
                !same_tail(&pager->interval_floor, recovery->startup))) {
            protected_pager_close(pager);
            return snag_errno(ESTALE);
        }
        pager->clean_possible = false;
        snag_history_scan_compare_index(pager->scan);
        if (snag_history_scan_recheck(pager->scan, cut) < 0) {
            protected_pager_close(pager);
            return -1;
        }
    }
    struct protected_restore restore = {
        .pager = pager, .fork = fork_rows ? event : NULL,
        .scope = scope, .opaque = opaque, .chat_masks = chat_masks, .recovery = recovery,
    };
    if (fixed_primary) {
        restore.fixed_provider = fixed_primary->provider;
        if (!snag_strcpy(restore.fixed_model, sizeof(restore.fixed_model), fixed_primary->model) ||
            !snag_strcpy(restore.fixed_effort, sizeof(restore.fixed_effort),
                fixed_primary->reasoning_effort)) {
            protected_pager_close(pager);
            return snag_errno(ENOTSUP);
        }
    }
    uint64_t staged = 0u, checked = 0u;
    int rc = 1;
    for (unsigned int pass = 0u; rc == 1 && pass < 4u; ++pass)
        rc = snag_history_scan_stage(pager->scan, cut, SNAG_HISTORY_STAGE_BYTES, &staged);
    for (unsigned int pass = 0u; rc >= 0 && pass < 4u; ++pass) {
        rc = snag_history_scan_records(
            pager->scan, SNAG_HISTORY_STAGE_BYTES, protected_restore_record, &restore, &checked);
        if (!rc) break;
    }
    bool empty = startup && pager->startup_verified && pager->startup_passive && !pager->count;
    if (fork_rows) empty = pager->fork_seen && !writer->turn_count;
    uint64_t turn_base = 0u;
    if (recovery) {
        empty = pager->interval_started && !pager->count;
        turn_base = recovery->turn_base;
        if (!pager->interval_started || !restore.recovery_startup_verified ||
            !snag_history_scan_index_verified(pager->scan) ||
            snag_history_scan_recheck(pager->scan, cut) < 0 || pager->turn.irc_sources.len ||
            json_object_size(pager->turn.queue) || json_object_size(pager->turn.steers))
            rc = -1;
    }
    bool closed = rc == 0 && (empty || ((bound || restore.completed) && pager->count)) &&
        (!fork_rows || (pager->fork_seen && (!startup || pager->startup_verified))) &&
        pager->turn_possible && !pager->turn_close &&
        !pager->turn.start && !pager->turn.input && !pager->turn.compact[0] &&
        turn_base <= writer->turn_count &&
        pager->count == writer->turn_count - turn_base + fork_rows &&
        checked == cut->next_seq - 1u &&
        writer_at_cut(writer, cut) && protected_pager_source(pager, &input, cut) &&
        (!restore.fixed_provider || (!strcmp(restore.fixed_provider, writer->default_provider) &&
            !strcmp(restore.fixed_model, writer->default_model) &&
            !strcmp(restore.fixed_effort, writer->default_effort)));
    if (closed) {
        *restored = pager->turn;
        pager->turn = (struct snag_protected_turn){0};
    }
    protected_pager_close(pager);
    return closed ? 0 : snag_errno(ENOTSUP);
}

static bool
read_interval_issuer(const json_t *issuer, const char *instance, const char *predecessor,
    const struct snag_journal_cursor *previous, const struct snag_journal_cursor *head,
    struct snag_journal_cursor *cut)
{
    const char *owner = protected_id(issuer, "instance");
    return snag_json_exact_keys(issuer, "instance through") && owner &&
        strcmp(owner, instance) && strcmp(owner, predecessor) &&
        read_watermark(json_object_get(issuer, "through"), cut) &&
        (cut->next_seq == previous->next_seq ? same_tail(cut, previous) :
            cut->next_seq > previous->next_seq && cut->offset > previous->offset) &&
        (cut->next_seq == head->next_seq ? same_tail(cut, head) :
            cut->next_seq < head->next_seq && cut->offset < head->offset);
}

static bool
read_interval_issuers(const json_t *issuers, const char *instance,
    const char *predecessor, const struct snag_journal_cursor *floor,
    const struct snag_journal_cursor *head)
{
    if (!json_array_size(issuers)) return false;
    struct snag_journal_cursor previous = *floor;
    size_t i;
    const json_t *issuer;
    json_array_foreach(issuers, i, issuer) {
        struct snag_journal_cursor cut;
        if (!read_interval_issuer(issuer, instance, predecessor, &previous, head, &cut))
            return false;
        const char *owner = protected_id(issuer, "instance");
        for (size_t j = 0u; j < i; ++j) {
            if (string_is(json_array_get(issuers, j), "instance", owner)) return false;
        }
        previous = cut;
    }
    return true;
}

static bool
read_interval_scope(const json_t *request, const json_t *origin, const char *instance,
    const struct snag_journal_cursor *head, uint64_t through, uint64_t before,
    struct snag_journal_cursor *floor)
{
    const json_t *interval = json_object_get(request, "interval");
    const json_t *boundary = json_object_get(interval, "boundary");
    const char *predecessor = protected_id(interval, "predecessor");
    const char *config = snag_json_bounded_string(json_object_get(interval, "config_sha256"),
        SNAG_SHA256_HEX_LEN);
    bool chain = number_is(interval, "version", 2u);
    bool streamed = number_is(interval, "version", 3u);
    const char *prior_digest = snag_json_bounded_string(json_object_get(interval, "prior_sha256"),
        SNAG_SHA256_HEX_LEN);
    uint64_t count;
    const char *fields = streamed ?
        "version operation predecessor config_sha256 boundary prior_count prior_sha256" :
        chain ? "version operation predecessor config_sha256 boundary prior" :
        "version operation predecessor config_sha256 boundary";
    return snag_json_exact_keys(request, origin ?
            "turns directory journal instance startup watermark through before interval" :
            "turns directory journal instance initial watermark through before interval") &&
        (streamed || chain || number_is(interval, "version", 1u)) &&
        snag_json_exact_keys(interval, fields) &&
        (!streamed || (prior_digest && snag_hex_is_lower(prior_digest, SNAG_SHA256_HEX_LEN) &&
            snag_json_integer_u64(interval, "prior_count", &count) == 0 && count > 0u)) &&
        protected_id(interval, "operation") &&
        predecessor && strcmp(predecessor, instance) && config &&
        snag_hex_is_lower(config, SNAG_SHA256_HEX_LEN) &&
        read_watermark(boundary, floor) &&
        json_string_length(json_object_get(boundary, "sha256")) == SNAG_SHA256_HEX_LEN &&
        floor->next_seq > 2u && floor->next_seq <= head->next_seq &&
        floor->offset > SNAG_BINARY_HEADER_SIZE && floor->offset <= head->offset &&
        (floor->next_seq < head->next_seq ?
            floor->offset < head->offset : same_tail(floor, head)) &&
        through == head->next_seq - 1u && (!before || before >= floor->next_seq) &&
        (!chain || read_interval_issuers(json_object_get(interval, "prior"), instance,
            predecessor, floor, head));
}

static int
send_interval_prior_ready(const char *id, const json_t *request)
{
    struct snag_buf reply = {.max = SNAG_HISTORY_INTERVAL_REQUEST_BYTES + 160u};
    json_t *frame = json_pack("{s:s,s:s,s:O}", "type", "protected_interval_prior_ready",
        "session", id, "request", request);
    int rc = frame && json_dump_callback(frame, append_json, &reply, JSON_COMPACT) == 0 &&
        snag_buf_putc(&reply, '\n') == 0 ? write_reply(&reply) : -1;
    json_decref(frame);
    snag_buf_free(&reply);
    return rc;
}

static int
send_interval_prior_ack(const char *id, uint64_t index)
{
    char reply[160];
    int n = snprintf(reply, sizeof(reply),
        "{\"type\":\"protected_interval_prior_ack\",\"session\":\"%s\",\"index\":%" PRIu64 "}\n",
        id, index);
    return n > 0 && (size_t)n < sizeof(reply) ?
        snag_write_full(STDOUT_FILENO, reply, (size_t)n) : -1;
}

static bool
canonical_interval_issuer(const char *line, size_t length, const char *owner,
    const struct snag_journal_cursor *cut)
{
    char canonical[SNAG_HISTORY_INTERVAL_ISSUER_BYTES];
    int n = snprintf(canonical, sizeof(canonical),
        "{\"instance\":\"%s\",\"through\":{\"seq\":%" PRIu64 ",\"end\":%" PRId64
        ",\"sha256\":\"%s\"}}", owner, cut->next_seq - 1u, cut->offset, cut->prev_sha256);
    return n > 0 && (size_t)n < sizeof(canonical) && (size_t)n == length &&
        !memcmp(line, canonical, length);
}

static json_t *
receive_interval_prior(const char *id, const json_t *request)
{
    const json_t *interval = json_object_get(request, "interval");
    const char *instance = protected_id(request, "instance");
    const char *predecessor = protected_id(interval, "predecessor");
    struct snag_journal_cursor head, previous;
    uint64_t through, before, count;
    if (!instance || !number_is(request, "turns", 1u) ||
        !read_watermark(json_object_get(request, "watermark"), &head) ||
        snag_json_integer_u64(request, "through", &through) < 0 ||
        snag_json_integer_u64(request, "before", &before) < 0 || before ||
        !read_interval_scope(request, json_object_get(request, "startup"), instance,
            &head, through, before, &previous) ||
        snag_json_integer_u64(interval, "prior_count", &count) < 0)
        return NULL;

    json_t *issuers = json_array(), *seen = json_object();
    struct snag_sha256 hash;
    snag_sha256_init(&hash);
    if (!issuers || !seen || send_interval_prior_ready(id, request) < 0) goto invalid;
    for (uint64_t i = 0u; i < count; ++i) {
        char line[SNAG_HISTORY_INTERVAL_ISSUER_BYTES];
        size_t length;
        if (read_line(line, sizeof(line), &length) != 1) goto invalid;
        json_t *issuer = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
        const char *owner = protected_id(issuer, "instance");
        struct snag_journal_cursor cut;
        bool valid = read_interval_issuer(issuer, instance, predecessor, &previous, &head, &cut) &&
            canonical_interval_issuer(line, length, owner, &cut) &&
            !json_object_get(seen, owner) && json_object_set_new(seen, owner, json_true()) == 0 &&
            json_array_append(issuers, issuer) == 0;
        json_decref(issuer);
        if (!valid) goto invalid;
        previous = cut;
        snag_sha256_update(&hash, line, length);
        snag_sha256_update(&hash, "\n", 1u);
        if (i + 1u == count) {
            char digest[SNAG_SHA256_HEX_LEN + 1u];
            snag_sha256_final_hex(&hash, digest);
            if (!string_is(interval, "prior_sha256", digest)) goto invalid;
        }
        if (send_interval_prior_ack(id, i + 1u) < 0) goto invalid;
    }
    json_decref(seen);
    return issuers;

invalid:
    json_decref(seen);
    json_decref(issuers);
    return NULL;
}

static bool
same_interval_prior_request(json_t *first, const json_t *request)
{
    if (json_object_size(first) != json_object_size(request)) return false;
    const char *key;
    const json_t *value;
    json_object_foreach(first, key, value) {
        if (strcmp(key, "before") && !json_equal(value, json_object_get(request, key)))
            return false;
    }
    return true;
}

static bool
interval_source(const struct protected_pager *pager, const struct snag_journal_cursor *head,
    const snag_file_info *original_index, snag_file_info *index)
{
    int64_t end;
    return snag_binary_index_end(head->next_seq - 1u, &end) == 0 &&
        snag_lstat_at(pager->view.dir_fd, "history.idx", index) == 0 &&
        S_ISREG(index->st_mode) && index->st_size == end &&
        (!original_index || snag_file_unchanged(original_index, index));
}

static int
read_protected_pairs(struct snag_store *store, const char *id, const json_t *request,
    const json_t *streamed_prior, struct protected_pager **retained)
{
    const json_t *bound = json_object_get(request, "watermark");
    const json_t *sealed_bound = json_object_get(request, "sealed");
    const json_t *input = json_object_get(request, "initial");
    const json_t *fork = json_object_get(request, "fork");
    const json_t *startup = json_object_get(request, "startup");
    json_t *interval = json_object_get(request, "interval");
    const char *instance = protected_id(request, "instance");
    struct protected_initial initial = {
        .next = 1u, .streamed = {.max = SNAG_MAX_PUBLIC_ITEM}, .turn_number = 1u};
    struct snag_journal_cursor watermark, sealed = {0}, floor = {0};
    uint64_t through, before, seed_before = 0u, fork_seq = 0u, fork_end = 0u;
    bool has_sealed = sealed_bound != NULL, has_fork = fork != NULL;
    bool turns = json_object_get(request, "turns") != NULL;
    bool final = json_object_get(request, "final") != NULL;
    bool live = json_object_get(request, "live") != NULL;
    bool timing = json_object_get(request, "timing") != NULL;
    bool totals = number_is(request, "timing", 2u);
    bool activity = json_object_get(request, "activity") != NULL;
    bool fork_goals = protected_fork_goals(fork);
    bool fork_rows = number_is(fork, "version", 3u);
    const char *fork_digest = snag_json_bounded_string(
        json_object_get(fork, fork_goals ? "seed_sha256" : "snapshot_sha256"), SNAG_SHA256_HEX_LEN);
    const char *fields = has_fork ? "watermark instance fork directory journal through before" :
        startup ? "watermark instance startup directory journal through before" :
                  "watermark instance initial directory journal through before";
    const char *optional = fork_rows ? "sealed turns final seed_before timing" : has_sealed ?
        "sealed turns final live timing activity" : "turns final live timing activity";
    if (interval) optional = "turns interval";
    if (startup) initial.seq = 1u;
    if (!snag_json_arg_keys(request, fields, optional, NULL, 0u) ||
        ((fork_rows || turns) && !number_is(request, "turns", 1u)) ||
        (final && (!turns || !number_is(request, "final", 1u))) ||
        (live && (!turns || final || !number_is(request, "live", 1u))) ||
        (timing && (!turns || (!totals && (fork_rows || !number_is(request, "timing", 1u))))) ||
        (activity && (!turns || !number_is(request, "activity", 1u))) ||
        !instance || !read_watermark(bound, &watermark) ||
        (has_sealed && !read_watermark(sealed_bound, &sealed)) ||
        json_string_length(json_object_get(bound, "sha256")) != SNAG_SHA256_HEX_LEN ||
        (startup && (!turns || !startup_valid(startup, &watermark))) ||
        (!has_fork && !startup && (!snag_json_exact_keys(input, "seq id") ||
            snag_json_integer_u64(input, "seq", &initial.seq) < 0 || !initial.seq ||
            !(initial.request = protected_id(input, "id")))) ||
        (has_fork && (!snag_json_exact_keys(fork, fork_rows ?
            "version source watermark operation seed_sha256" : fork_goals ?
            "source watermark operation seed_sha256" :
            "source watermark operation snapshot_sha256") ||
            !protected_id(fork, "source") || !protected_id(fork, "operation") ||
            !snag_json_exact_keys(json_object_get(fork, "watermark"), "seq end sha256") ||
            snag_json_integer_u64(json_object_get(fork, "watermark"), "seq", &fork_seq) < 0 ||
            fork_seq < (fork_rows ? 1u : 2u) ||
            snag_json_integer_u64(json_object_get(fork, "watermark"), "end", &fork_end) < 0 ||
            fork_end < SNAG_BINARY_HEADER_SIZE || fork_end > INT64_MAX ||
            !snag_json_string(json_object_get(fork, "watermark"), "sha256") ||
            !snag_hex_is_lower(snag_json_string(json_object_get(fork, "watermark"), "sha256"),
                SNAG_SHA256_HEX_LEN) || !fork_digest ||
            !snag_hex_is_lower(fork_digest, SNAG_SHA256_HEX_LEN))) ||
        !read_protected_file(json_object_get(request, "directory"), &initial.directory) ||
        !read_protected_file(json_object_get(request, "journal"), &initial.journal) ||
        snag_json_integer_u64(request, "through", &through) < 0 ||
        snag_json_integer_u64(request, "before", &before) < 0 ||
        (streamed_prior && !*retained && before) ||
        (json_object_get(request, "seed_before") &&
            (snag_json_integer_u64(request, "seed_before", &seed_before) < 0 ||
                seed_before < 2u || before != 2u)) ||
        ((final || timing || activity) && before) ||
        (totals && through + 1u != watermark.next_seq) ||
        watermark.offset < SNAG_BINARY_HEADER_SIZE ||
        through < (has_fork ? 2u : initial.seq) ||
        through >= watermark.next_seq ||
        (has_sealed && (sealed.offset < (int64_t)SNAG_BINARY_HEADER_SIZE ||
            sealed.next_seq <= (has_fork ? 2u : initial.seq) ||
            sealed.next_seq > watermark.next_seq ||
            sealed.offset > watermark.offset ||
            (sealed.next_seq == watermark.next_seq && !same_tail(&sealed, &watermark)))) ||
        (before ? (!seed_before && before <= (has_fork ? 2u : initial.seq)) || before > through
                : through + 1u != watermark.next_seq) ||
        (interval && (!turns || !read_interval_scope(request, startup, instance, &watermark,
            through, before, &floor) || initial.seq >= floor.next_seq - 1u)))
        return send_error("invalid");
    if (has_fork) {
        initial.seq = 2u;
        initial.turn_number = 0u;
        initial.inherited = true;
    }

    uint64_t deadline = snag_monotonic_ms() + SNAG_FORWARD_TIMEOUT_MS;
    struct protected_pager *pager = *retained;
    const char *hold = "contradiction";
    struct snag_buf reply = {.max = SNAG_HISTORY_PAGE_BYTES};
    snag_file_info journal_stamp, index_stamp, index;
    if (!pager) {
        pager = protected_pager_open(
            store, id, instance, &initial, has_sealed ? &sealed : NULL, fork, startup, turns);
        *retained = pager;
        if (!pager) {
            if (errno == ENOTSUP) hold = "unsupported";
            goto done;
        }
        if (interval) {
            pager->interval = json_incref(interval);
            pager->interval_floor = floor;
            pager->interval_prior = streamed_prior ? streamed_prior :
                json_object_get(pager->interval, "prior");
            protected_interval_select_owner(pager);
            pager->clean_possible = false;
            snag_history_scan_compare_index(pager->scan);
        }
    }
    if (pager->negotiated_turns != turns || pager->first != initial.seq ||
        (has_fork != (pager->fork != NULL)) ||
        (!has_fork && !startup && (!initial.request || strcmp(pager->request, initial.request))) ||
        (has_fork && !json_equal(pager->fork, fork)) ||
        ((startup || pager->startup) && !json_equal(pager->startup, startup)) ||
        strcmp(pager->instance, instance) || pager->read.has_sealed != has_sealed ||
        (has_sealed && !same_tail(&pager->read.sealed, &sealed)) ||
        !protected_pager_source(pager, &initial, &watermark) ||
        (pager->watermark.next_seq && !same_tail(&watermark, &pager->watermark) &&
            (interval || watermark.offset <= pager->watermark.offset ||
                watermark.next_seq <= pager->watermark.next_seq)) ||
        (interval && (!json_equal(interval, pager->interval) ||
            (pager->interval_pending && before != pager->interval_before) ||
            !snapshot_source_before(store, id, &initial, watermark.offset, &journal_stamp) ||
            !interval_source(pager, &watermark, NULL, &index_stamp) ||
            snag_history_scan_recheck(pager->scan, &watermark) < 0)))
        goto done;
    pager->collect_activity = turns && !interval;
    if (!pager->checked && totals) pager->collect_totals = true;
    pager->watermark = watermark;
    pager->read.deadline = deadline;
    pager->read.last = watermark.next_seq - 1u;
    uint64_t old_staged = pager->staged, old_checked = pager->checked;
    int rc = snag_history_scan_stage(pager->scan, &watermark, SNAG_HISTORY_STAGE_BYTES,
        &pager->staged);
    if (!rc && interval && !snag_history_scan_index_verified(pager->scan)) goto done;
    if (!rc) rc = snag_history_scan_records(pager->scan, SNAG_JOURNAL_PAGE_BYTES,
        interval ? protected_interval_record : protected_pair_record, pager, &pager->checked);
    if (rc < 0) {
        hold = errno == ENOTSUP ? "unsupported" :
            protection_timed_out(&pager->read) || errno == E2BIG || errno == EOVERFLOW ||
            errno == ETIMEDOUT || errno == ECANCELED ? "limit" : "contradiction";
        goto done;
    }
    if (rc > 0 && protection_timed_out(&pager->read)) {
        hold = "limit";
        goto done;
    }
    if (pager->staged > pager->read.last || pager->checked > pager->staged ||
        pager->staged < old_staged || pager->checked < old_checked)
        goto done;
    bool advanced = pager->staged > old_staged || pager->checked > old_checked;
    if (!rc) {
        bool closed = pager->clean_possible && pager->initial.closed && !pager->terminal &&
            pager->initial.next == watermark.next_seq;
        if (!closed && pager->negotiated_turns)
            closed = pager->turn_possible && !pager->turn_close && !pager->turn.start &&
                !pager->turn.input && !pager->turn.compact[0];
        /* Prove the open prefix without turning its unreceipted work into
         * rows or treating a close awaiting its required receipt as proved. */
        bool live_prefix = live && pager->turn_possible && !pager->turn_close &&
            !pager->terminal && (pager->count || pager->startup_verified ||
                (!pager->turn.input_irc && pager->turn.input_seq == initial.seq));
        bool empty = (pager->startup_verified && pager->startup_passive) ||
            (live_prefix && !before) || (pager->interval_started && !before);
        if ((!pager->count && !empty) || (!closed && !live_prefix) ||
            (interval && (!pager->interval_started ||
                pager->interval_owner_end.next_seq ||
                pager->turn.irc_sources.len ||
                json_object_size(pager->turn.queue) || json_object_size(pager->turn.steers))) ||
            (has_fork && !pager->fork_seen) ||
            (has_sealed && !pager->read.sealed_verified)) {
            hold = "unsupported";
            goto done;
        }
        rc = protected_pairs_json(pager, request, through, before, seed_before, live, &reply);
        if (rc < 0 && errno != ECANCELED) {
            if (errno == E2BIG || errno == EOVERFLOW) hold = "limit";
            goto done;
        }
        if (rc < 0 || protection_timed_out(&pager->read)) {
            hold = "limit";
            if (!advanced) goto done;
            rc = 1; /* Closure is already proved. Defer assembly at most once. */
        }
    }
    if (rc > 0) {
        if (!advanced) goto done;
        snag_buf_reset(&reply);
        json_t *progress = json_pack("{s:s,s:s,s:O,s:I,s:I,s:[]}", "type", "protected_progress",
            "session", id, "request", request, "staged", (json_int_t)pager->staged,
            "checked", (json_int_t)pager->checked, "rows");
        int encoded = progress ?
            json_dump_callback(progress, append_json, &reply, JSON_COMPACT) : -1;
        json_decref(progress);
        if (encoded < 0 || snag_buf_putc(&reply, '\n') < 0) {
            hold = "limit";
            goto done;
        }
    }
    hold = protected_pager_source(pager, &initial, &watermark) ? NULL : "contradiction";
    if (!hold && interval &&
        (!protected_source_matches(&pager->view, &initial, &journal_stamp) ||
            !interval_source(pager, &watermark, &index_stamp, &index) ||
            snag_history_scan_recheck(pager->scan, &watermark) < 0 ||
            protection_timed_out(&pager->read)))
        hold = "contradiction";
    if (!hold && interval) {
        pager->interval_pending = rc > 0;
        pager->interval_before = before;
    }

done:
    if (hold) {
        protected_pager_close(pager);
        *retained = NULL;
    }
    int written = hold ? protected_hold(hold) : write_reply(&reply);
    snag_buf_free(&reply);
    return written;
}

static int
read_protected(struct snag_store *store, const char *id, const json_t *request)
{
    const json_t *bound = json_object_get(request, "watermark");
    const char *instance = protected_id(request, "instance");
    const json_t *input = json_object_get(request, "initial");
    const json_t *directory = json_object_get(request, "directory");
    const json_t *journal = json_object_get(request, "journal");
    bool direct = snag_json_exact_keys(request,
        "watermark instance first last initial directory journal direct") &&
        number_is(request, "direct", 2u);
    unsigned int snapshot = 0u;
    if (snag_json_exact_keys(request, "watermark instance first last initial directory journal "
        "snapshot")) {
        if (number_is(request, "snapshot", 1u)) snapshot = 1u;
        if (number_is(request, "snapshot", 2u)) snapshot = 2u;
    }
    bool composite = direct || snapshot || snag_json_exact_keys(request,
        "watermark instance first last initial directory journal");
    struct snag_journal_cursor watermark;
    uint64_t first, last;
    if ((!composite && !snag_json_exact_keys(request, "watermark instance first last")) ||
        !instance ||
        !read_watermark(bound, &watermark) ||
        json_string_length(json_object_get(bound, "sha256")) != SNAG_SHA256_HEX_LEN ||
        snag_json_integer_u64(request, "first", &first) < 0 ||
        snag_json_integer_u64(request, "last", &last) < 0 || !first || last < first)
        return send_error("invalid");

    struct protected_initial initial = {
        .next = 1u, .streamed = {.max = SNAG_MAX_PUBLIC_ITEM}, .turn_number = 1u};
    if (composite &&
        (first != 1u || last != watermark.next_seq - 1u || watermark.offset <= 0 ||
            !snag_json_exact_keys(input, "seq id") ||
            snag_json_integer_u64(input, "seq", &initial.seq) < 0 || !initial.seq ||
            !(initial.request = protected_id(input, "id")) ||
            !read_protected_file(directory, &initial.directory) ||
            !read_protected_file(journal, &initial.journal)))
        return send_error("invalid");

    struct snag_session view;
    snag_session_init(&view);
    struct protected_read read = {.view = &view, .instance = instance, .last = last,
        .deadline = snag_monotonic_ms() + SNAG_FORWARD_TIMEOUT_MS,
        .initial = composite ? &initial : NULL, .direct = direct, .snapshot = snapshot,
        .proofs = direct ? json_array() : NULL};
    const char *hold = NULL;
    if (snapshot == 2u) {
        read.snapshot_goals = malloc(sizeof(*read.snapshot_goals));
        if (read.snapshot_goals) {
            snag_session_init(read.snapshot_goals);
            memcpy(read.snapshot_goals->id, id, sizeof(read.snapshot_goals->id));
            read.snapshot_goals->goal_work_enabled = true;
            read.snapshot_goals->strings = json_object();
        }
    }
    if (watermark.offset < (int64_t)SNAG_BINARY_HEADER_SIZE || last >= watermark.next_seq) {
        hold = "contradiction";
    } else if (watermark.offset > SNAG_BINARY_SUFFIX_TARGET ||
        (composite && watermark.offset > SNAG_JOURNAL_PAGE_BYTES)) {
        hold = "limit";
    } else if ((direct && !read.proofs) ||
        (snapshot == 2u && (!read.snapshot_goals || !read.snapshot_goals->strings))) {
        hold = "limit";
    } else if (verify_protected_range(store, id, &read, &watermark, first) < 0) {
        hold = errno == ENOTSUP ? "unsupported" :
            protection_timed_out(&read) || errno == E2BIG || errno == EOVERFLOW ? "limit" :
            "contradiction";
    }
    struct snag_buf reply = {.max = SNAG_HISTORY_PAGE_BYTES};
    const char *type = snapshot ? "protected_snapshot" :
        direct ? "protected_direct_page" : composite ? "protected_initial_page" : "protected_page";
    json_t *result = hold ? NULL : json_pack("{s:s,s:s,s:O,s:I,s:I,s:O,s:O}", "type", type,
        "session", id, "watermark", bound, "first", (json_int_t)first, "last", (json_int_t)last,
        direct ? "proofs" : "proof", direct ? read.proofs : read.proof, "rows", read.rows);
    if (!hold && (!result ||
            (direct && json_object_set_new(result, "direct", json_integer(2)) < 0) ||
            (snapshot == 2u && json_object_set_new(result, "snapshot", json_integer(2)) < 0) ||
            (composite &&
            (json_object_set(result, "initial", (json_t *)input) < 0 ||
                json_object_set(result, "directory", (json_t *)directory) < 0 ||
                json_object_set(result, "journal", (json_t *)journal) < 0)) ||
            json_dump_callback(result, append_json, &reply, JSON_COMPACT) < 0 ||
            snag_buf_putc(&reply, '\n') < 0 || protection_timed_out(&read)))
        hold = "limit";
    if (!hold && composite && !protected_source_matches(&view, &initial,
            snapshot ? &read.snapshot_journal : NULL))
        hold = "contradiction";
    snag_session_close(&view);
    if (read.snapshot_goals) {
        snag_session_close(read.snapshot_goals);
        free(read.snapshot_goals);
    }
    json_decref(result);
    json_decref(read.rows);
    json_decref(read.proof);
    json_decref(read.proofs);
    json_decref(initial.input);
    json_decref(initial.first_input);
    json_decref(initial.fragment);
    snag_buf_free(&initial.streamed);
    int rc = hold ? protected_hold(hold) : write_reply(&reply);
    snag_buf_free(&reply);
    return rc;
}

static bool
snapshot_request(const json_t *request, bool display, struct protected_initial *initial,
    struct snag_journal_cursor *watermark)
{
    const json_t *input = json_object_get(request, "initial");
    const json_t *startup = json_object_get(request, "startup");
    const char *fields = startup ? "snapshot instance watermark directory journal startup" :
        "snapshot instance watermark directory journal initial";
    if (!snag_json_arg_keys(request, fields, display ? "input_sha256" : "", NULL, 0u) ||
        !protected_id(request, "instance") ||
        !read_watermark(json_object_get(request, "watermark"), watermark) ||
        watermark->offset < SNAG_BINARY_HEADER_SIZE ||
        !read_protected_file(json_object_get(request, "directory"), &initial->directory) ||
        !read_protected_file(json_object_get(request, "journal"), &initial->journal))
        return false;
    if (startup) {
        initial->seq = 1u;
        return startup_valid(startup, watermark);
    }
    initial->request = protected_id(input, "id");
    return snag_json_exact_keys(input, "seq id") && initial->request &&
        snag_json_integer_u64(input, "seq", &initial->seq) == 0 &&
        initial->seq > 1u && initial->seq < watermark->next_seq;
}

/* The range proof checks every pinned record. The snapshot opener also
 * reconstructs the native state at physical EOF, including pending work that
 * has no transferable row. The caller retains its role and delivery fences. */
static bool
snapshot_settled(struct snag_store *store, const char *id,
    const struct protected_initial *identity, const struct snag_journal_cursor *watermark,
    const snag_file_info *stamp, bool (*expired)(void *), void *opaque)
{
    struct snag_session *state = malloc(sizeof(*state));
    if (!state) return false;
    snag_session_init(state);
    state->snapshot_read_only = true;
    state->history_cancel = expired;
    state->history_cancel_opaque = opaque;
    bool settled = false;
    if (snag_store_open_session_directory(store, state, id, NULL, 0u) < 0) goto done;
    state->log_fd = snag_open_read_security_at(state->dir_fd, "journal.bin", false);
    if (!protected_source_matches(state, identity, stamp) || expired(opaque) ||
        snag_store_load_binary_session(state, SNAG_TAIL_IGNORE, NULL, 0u) < 0)
        goto done;
    settled = !strcmp(state->id, id) && state->log_end == watermark->offset &&
        state->next_seq == watermark->next_seq &&
        !strcmp(state->prev_sha256, watermark->prev_sha256) &&
        !state->delete_requested && !state->active_turn && !state->pending_input &&
        !state->response_open && !state->pending_controls && !state->started_controls &&
        !state->pending_queue_count && !state->pending_steering_count &&
        !state->pending_call_count && !state->process_count && !state->active_compact_id[0] &&
        !state->cancel_requested && !state->last_turn_failed && !state->policy_stopped &&
        !state->timer_id[0] && !json_object_size(state->timers) &&
        !json_array_size(state->download_queue) && !snag_ui_active_goal_count(state) &&
        protected_source_matches(state, identity, stamp) && !expired(opaque);
done:
    snag_session_close(state);
    free(state);
    return settled;
}

static bool
snapshot_event_allowed(const struct snag_binary_record *record, const char *type,
    const json_t *data, bool retained_peer)
{
    return record->kind != SNAG_BINARY_INPUT_TIMER_RECEIVED &&
        !snag_string_in(type, "session_forked input_cancelled future_turn_queued "
            "future_turn_edited future_turn_cancelled steering_updated "
            "turn_failed turn_interrupted turn_recovery") &&
        !json_array_size(json_object_get(data, "partial_public")) &&
        (strcmp(type, "process_closed") ||
            !string_is(json_object_get(data, "result"), "status", "outcome_unknown")) &&
        (!snag_string_in(type, "input_received turn_started") ||
            !json_array_size(json_object_get(data, "instructions")) ||
            (retained_peer && record->kind == SNAG_BINARY_TURN_STARTED));
}

static int
snapshot_protected_record(void *opaque, const struct snag_binary_record *record, uint64_t seq,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    if (type && !snapshot_event_allowed(record, type, data, false)) return snag_errno(ENOTSUP);
    return protected_pair_record(opaque, record, seq, before, after, type, data);
}

static int
read_role_snapshot(struct snag_store *store, const char *id, const json_t *request)
{
    struct protected_initial initial = {
        .next = 1u, .streamed = {.max = SNAG_MAX_PUBLIC_ITEM}, .turn_number = 1u};
    struct snag_journal_cursor watermark;
    const json_t *startup = json_object_get(request, "startup");
    if (!snapshot_request(request, false, &initial, &watermark)) return send_error("invalid");
    snag_file_info stamp;
    if (!snapshot_source_before(store, id, &initial, watermark.offset, &stamp))
        return protected_hold("contradiction");

    struct protected_pager *pager = protected_pager_open(store, id,
        protected_id(request, "instance"), &initial, NULL, NULL, startup, true);
    if (!pager) return protected_hold("contradiction");
    struct role_snapshot snapshot = {.rows = json_array()};
    struct snag_buf reply = {.max = SNAG_HISTORY_PAGE_BYTES};
    const char *hold = "unsupported";
    pager->snapshot = &snapshot;
    pager->read.snapshot = 3u;
    pager->read.deadline = snag_monotonic_ms() + SNAG_FORWARD_TIMEOUT_MS;
    pager->read.last = watermark.next_seq - 1u;
    if (!snapshot.rows || (pager->read.identity.required_read & SNAG_BINARY_FEATURE_FORK) ||
        !protected_source_matches(&pager->view, &initial, &stamp)) goto done;

    int rc;
    do {
        rc = snag_history_scan_stage(pager->scan, &watermark, SNAG_HISTORY_STAGE_BYTES,
            &pager->staged);
    } while (rc > 0 && !protection_timed_out(&pager->read));
    if (!rc) do {
        rc = snag_history_scan_records(pager->scan, SNAG_HISTORY_STAGE_BYTES,
            snapshot_protected_record, pager, &pager->checked);
    } while (rc > 0 && !protection_timed_out(&pager->read));

    bool closed = (pager->clean_possible && pager->initial.closed && !pager->terminal &&
            pager->initial.next == watermark.next_seq) ||
        (pager->turn_possible && !pager->turn_close && !pager->turn.start &&
            !pager->turn.input && !pager->turn.compact[0]);
    if (rc || !closed || pager->checked != pager->read.last ||
        (startup ? !pager->startup_verified || (!pager->count && !pager->startup_passive) :
            !pager->count) ||
        !snapshot_settled(store, id, &initial, &watermark, &stamp, protection_timed_out,
            &pager->read) ||
        role_snapshot_reply(&snapshot, id, request, &reply) < 0 ||
        !protected_source_matches(&pager->view, &initial, &stamp) ||
        !protected_pager_source(pager, &initial, &watermark))
        goto done;
    hold = NULL;
done:
    if (hold && (protection_timed_out(&pager->read) || errno == E2BIG)) hold = "limit";
    protected_pager_close(pager);
    json_decref(snapshot.rows);
    int written = hold ? protected_hold(hold) : write_reply(&reply);
    snag_buf_free(&reply);
    return written;
}

static int
run_protected(struct snag_store *store, const char *id)
{
    char ready[96];
    int n = snprintf(ready, sizeof(ready),
        "{\"type\":\"protected_ready\",\"session\":\"%s\"}\n", id);
    if (n <= 0 || (size_t)n >= sizeof(ready) ||
        snag_write_full(STDOUT_FILENO, ready, (size_t)n) < 0)
        return -1;
    struct protected_pager *pager = NULL, *turns = NULL, *interval = NULL;
    json_t *prior_request = NULL, *prior = NULL;
    int rc;
    for (;;) {
        char line[SNAG_HISTORY_INTERVAL_CHAIN_BYTES + 1u];
        size_t length;
        int framed = read_line(line, sizeof(line), &length);
        if (framed <= 0) {
            rc = framed < 0 ? send_error("invalid") : 0;
            break;
        }
        json_t *request = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
        bool extended = json_object_get(request, "fork") || json_object_get(request, "startup");
        bool sealed = json_object_get(request, "sealed") != NULL;
        size_t maximum = extended ? (sealed ? SNAG_HISTORY_FORK_SEALED_REQUEST_BYTES :
            SNAG_HISTORY_FORK_REQUEST_BYTES) :
            (sealed ? SNAG_HISTORY_SEALED_REQUEST_BYTES : SNAG_HISTORY_REQUEST_BYTES);
        bool transfer = number_is(request, "snapshot", 3u);
        bool recovered = json_object_get(request, "interval") != NULL;
        bool streamed = number_is(json_object_get(request, "interval"), "version", 3u);
        if (transfer) maximum = SNAG_HISTORY_FORK_REQUEST_BYTES;
        if (number_is(request, "timing", 1u) || number_is(request, "timing", 2u))
            maximum += SNAG_HISTORY_TIMING_REQUEST_BYTES;
        if (number_is(request, "activity", 1u)) maximum += SNAG_HISTORY_ACTIVITY_REQUEST_BYTES;
        if (recovered) maximum = number_is(json_object_get(request, "interval"), "version", 2u) ?
            SNAG_HISTORY_INTERVAL_CHAIN_BYTES : SNAG_HISTORY_INTERVAL_REQUEST_BYTES;
        if (prior_request && (!streamed || !same_interval_prior_request(prior_request, request))) {
            json_decref(request);
            rc = send_error("invalid");
            break;
        }
        if (!request || length >= maximum) {
            rc = send_error("invalid");
        } else if (streamed && !prior_request) {
            prior = interval ? NULL : receive_interval_prior(id, request);
            if (!prior) {
                json_decref(request);
                rc = send_error("invalid");
                break;
            }
            prior_request = json_incref(request);
            rc = 0;
        } else if (recovered) {
            rc = read_protected_pairs(store, id, request, prior, &interval);
        } else if (transfer) {
            rc = read_role_snapshot(store, id, request);
        } else {
            rc = json_object_get(request, "through") || json_object_get(request, "before") ?
                read_protected_pairs(store, id, request, NULL,
                    json_object_get(request, "turns") ? &turns : &pager) :
                read_protected(store, id, request);
        }
        json_decref(request);
        if (rc < 0) break;
    }
    protected_pager_close(pager);
    protected_pager_close(turns);
    protected_pager_close(interval);
    json_decref(prior_request);
    json_decref(prior);
    return rc;
}

#ifdef __linux__
struct display_window_scope {
    uint64_t count;
    const char *sha256;
};

struct display_source {
    struct snag_config config;
    struct snag_auth_tokens login;
    struct snag_credential gateway;
    struct snag_auth_directory auth;
    snag_file_info auth_directory, config_file;
    char revision[SNAG_AUTH_REVISION_MAX + 1u];
    const char *auth_path, *config_path;
    const json_t *room, *startup, *private_inputs, *managed_plain;
    struct display_window_scope private_window, managed_window;
    struct snag_journal_cursor witness;
    struct snag_irc_conversation_target room_target;
    uint64_t initial;
    bool timer_due, read_steps;
};

static bool
display_login_sample(const struct display_source *source, struct snag_auth_tokens *login,
    char revision[SNAG_AUTH_REVISION_MAX + 1u])
{
    int current = snag_auth_directory_open(source->auth_path, NULL, 0u);
    if (current < 0) return false;
    snag_file_info before, after;
    bool exact = snag_fstat(current, &before) == 0 &&
        snag_file_unchanged(&source->auth_directory, &before) &&
        snag_auth_sample_revision(current, &source->config.providers[1], login, revision) == 0 &&
        snag_fstat(current, &after) == 0 && snag_file_unchanged(&before, &after);
    (void)close(current);
    if (!exact) return false;
    current = snag_auth_directory_open(source->auth_path, NULL, 0u);
    if (current < 0) return false;
    exact = snag_fstat(current, &after) == 0 && snag_file_unchanged(&before, &after);
    (void)close(current);
    return exact;
}

static bool
display_sources_current(const struct display_source *source)
{
    struct snag_auth_tokens login = {0};
    struct snag_credential gateway = {0};
    char revision[SNAG_AUTH_REVISION_MAX + 1u];
    snag_file_info config;
    bool exact = snag_lstat_at(-1, source->config_path, &config) == 0 &&
        snag_file_unchanged(&config, &source->config_file) &&
        display_login_sample(source, &login, revision) &&
        !strcmp(revision, source->revision) &&
        !strcmp(login.credential.value, source->login.credential.value) &&
        !strcmp(login.credential.account_id, source->login.credential.account_id) &&
        snag_credential_resolve(&gateway, &source->config.providers[0].api_key, NULL, 0u) == 0 &&
        !strcmp(gateway.value, source->gateway.value);
    snag_auth_clear(&login);
    snag_credential_clear(&gateway);
    return exact;
}

static bool
display_room_setup(struct display_source *source)
{
    const json_t *room = source->room;
    const char *instance = protected_id(room, "instance");
    struct snag_irc_conversation_target *target = &source->room_target;
    return snag_json_exact_keys(room, "instance route") && instance &&
        snag_irc_conversation_read(json_object_get(room, "route"), target) == 0 &&
        target->kind == SNAG_IRC_CHANNEL && target->identity == SNAG_IRC_OPERATOR &&
        !strcmp(target->room, "#team") && !strncmp(target->endpoint, "team/", 5u) &&
        snag_hex_is_lower(target->endpoint + 5u, SNAG_ID_HEX_LEN);
}

static bool
display_position(const json_t *entry, bool private, uint64_t *seq)
{
    if (private) {
        return snag_json_exact_keys(entry, "seq private_input") &&
            snag_json_integer_u64(entry, "seq", seq) == 0 &&
            snag_json_exact_keys(json_object_get(entry, "private_input"), "visible_bytes literals");
    }
    json_int_t pos = json_integer_value(entry);
    if (pos <= 0) return false;
    *seq = (uint64_t)pos;
    return true;
}

static bool
display_positions_valid(const json_t *entries, bool private, uint64_t initial)
{
    if (!entries) return true;
    if (!json_is_array(entries) || (private && !json_array_size(entries))) return false;
    uint64_t previous = initial;
    size_t i;
    const json_t *entry;
    json_array_foreach((json_t *)entries, i, entry) {
        uint64_t seq;
        if (!display_position(entry, private, &seq) || seq <= previous) return false;
        previous = seq;
    }
    return true;
}

static bool
display_window_scope(struct display_window_scope *scope, const json_t *value,
    const json_t *inline_entries, bool stepped)
{
    if (!value) return true;
    scope->sha256 = snag_json_bounded_string(json_object_get(value, "sha256"), SNAG_SHA256_HEX_LEN);
    return stepped && !inline_entries && snag_json_exact_keys(value, "count sha256") &&
        snag_json_integer_u64(value, "count", &scope->count) == 0 &&
        scope->count && scope->count <= SNAG_HISTORY_SAFE_INTEGER &&
        scope->sha256 && snag_hex_is_lower(scope->sha256, SNAG_SHA256_HEX_LEN);
}

static bool
display_source_open(struct display_source *source, const json_t *setup, const char *dotdir)
{
    const char *path = snag_json_string(setup, "config");
    const char *digest = snag_json_string(setup, "config_sha256");
    const char *login_witness = snag_json_string(setup, "auth_revision_sha256");
    struct protected_file directory;
    source->config_path = path;
    source->auth_path = snag_json_string(setup, "auth_dir");
    source->room = json_object_get(setup, "room");
    source->startup = json_object_get(setup, "startup");
    source->private_inputs = json_object_get(setup, "private_inputs");
    source->managed_plain = json_object_get(setup, "managed_plain");
    source->timer_due = json_object_get(setup, "timer_due") != NULL;
    source->read_steps = json_object_get(setup, "read_steps") != NULL;
    const char *fields = source->startup ?
        "config config_sha256 auth_dir auth_directory auth_revision_sha256 startup witness" :
        "config config_sha256 auth_dir auth_directory auth_revision_sha256 initial_seq";
    if (!snag_json_arg_keys(setup, fields,
            source->startup ? "timer_due read_steps" :
                "room private_inputs managed_plain timer_due read_steps "
                "private_inputs_window managed_plain_window",
            NULL, 0u) ||
        (source->read_steps && !number_is(setup, "read_steps", 1u)) ||
        (source->timer_due && (source->room || !number_is(setup, "timer_due", 1u))) ||
        (source->room && !display_room_setup(source)) ||
        (source->startup ?
            !read_watermark(json_object_get(setup, "witness"), &source->witness) ||
            source->witness.next_seq < 2u || source->witness.offset <= SNAG_BINARY_HEADER_SIZE ||
            !startup_valid(source->startup, &source->witness) :
            snag_json_integer_u64(setup, "initial_seq", &source->initial) < 0 ||
            !source->initial) ||
        !display_window_scope(&source->private_window, json_object_get(setup,
            "private_inputs_window"), source->private_inputs, source->read_steps) ||
        !display_window_scope(&source->managed_window, json_object_get(setup,
            "managed_plain_window"), source->managed_plain, source->read_steps) ||
        (source->room && (source->private_inputs || source->private_window.count)) ||
        !display_positions_valid(source->private_inputs, true, source->initial) ||
        !display_positions_valid(source->managed_plain, false, source->initial) ||
        !path || path[0] != '/' || !digest || !snag_hex_is_lower(digest, SNAG_SHA256_HEX_LEN) ||
        !login_witness || !snag_hex_is_lower(login_witness, SNAG_SHA256_HEX_LEN) ||
        !source->auth_path || !read_protected_file(json_object_get(setup, "auth_directory"),
                                  &directory) ||
        snag_lstat_at(-1, path, &source->config_file) < 0 ||
        !S_ISREG(source->config_file.st_mode) ||
        snag_config_load_snapshot(&source->config, path, dotdir, digest, NULL, 0u) < 0)
        return false;
    const struct snag_config *config = &source->config;
    if (config->provider_count != 2u || config->secret_count || !config->fallback_model[0])
        return false;
    const struct snag_provider_config *gateway = &config->providers[0];
    const struct snag_provider_config *codex = &config->providers[1];
    if (strcmp(config->provider, gateway->name) || gateway->auth != SNAG_AUTH_API_KEY ||
        gateway->api_key.kind != SNAG_SECRET_FILE || strcmp(codex->name, "codex") ||
        codex->auth != SNAG_AUTH_CHATGPT || codex->api_key.kind != SNAG_SECRET_NONE)
        return false;
    source->auth.fd = snag_auth_directory_open(source->auth_path, NULL, 0u);
    if (source->auth.fd < 0 || snag_fstat(source->auth.fd, &source->auth_directory) < 0 ||
        !file_matches(&source->auth_directory, &directory) ||
        !display_login_sample(source, &source->login, source->revision))
        return false;
    char actual[SNAG_SHA256_HEX_LEN + 1u];
    snag_sha256_hex(source->revision, strlen(source->revision), actual);
    return !strcmp(login_witness, actual) &&
        snag_credential_resolve(&source->gateway, &gateway->api_key, NULL, 0u) == 0 &&
        display_sources_current(source);
}

struct display_group {
    json_t *rows;
    uint64_t seq;
    size_t bytes;
    bool tool;
};

struct display_rows {
    struct display_group groups[SNAG_HISTORY_ROWS];
    size_t count, rows, bytes;
    bool more;
};

struct display_room_candidate {
    struct snag_binary_cursor prefix;
    uint64_t position, sequence, high;
    char stream[SNAG_ID_HEX_LEN + 1u];
    bool duplicate, resolved;
};

struct display_room {
    struct display_rows pending;
    json_t *one_shot_seen;
    struct display_room_candidate candidate;
    char stream[SNAG_ID_HEX_LEN + 1u];
    uint64_t high;
    bool endpoint_seen, compact_started_inside, compacted_inside;
    bool timer_schedule_seen;
};

struct display_failed_direct {
    struct snag_journal_cursor predecessor;
    struct snag_protected_turn proof;
    const char *wire_sha, *session, *request_id, *instance;
    uint64_t input, failed, created_ms;
    char turn[SNAG_ID_HEX_LEN + 1u];
    bool admitted, proof_possible, receipt_matched;
};

struct display_window {
    struct snag_sha256 digest;
    json_t *entries;
    uint64_t supplied, last;
    size_t next;
    bool verified;
};

struct display_page {
    const struct display_source *source;
    struct forward_history response;
    struct snag_secret_set masks;
    struct display_window private_window, managed_window;
    const char *session;
    const json_t *window_request;
    uint64_t window_through;
    uint64_t next_private_input, next_managed_plain;
    size_t window_bytes;
    struct display_failed_direct failed_direct;
    struct history_turn_timing timing;
    struct history_session_totals totals;
    struct history_turn_activity activity;
    struct snag_protected_turn irc;
    struct snag_history_scan *scan, *peer_scan;
    json_t *corrections;
    uint64_t admitted_source;
    struct role_snapshot *snapshot;
    json_t *snapshot_input;
    const char *snapshot_initial_id;
    struct snag_session *goals;
    struct snag_session *timers;
    uint64_t goal_set_revision;
    struct display_rows visible;
    struct display_room room;
    struct snag_binary_anchor boundary;
    struct snag_sha256 inputs;
    uint64_t through, before, input, turn_started;
    char turn[SNAG_ID_HEX_LEN + 1u], final_item[SNAG_ID_HEX_LEN + 1u];
    char completed_response[SNAG_ID_HEX_LEN + 1u];
    char compact[SNAG_ID_HEX_LEN + 1u], summary[SNAG_ID_HEX_LEN + 1u];
    char compact_source[SNAG_SHA256_HEX_LEN + 1u], compact_scope[SNAG_SHA256_HEX_LEN + 1u];
    uint64_t compact_source_seq, summary_seq;
    char candidate_final[SNAG_ID_HEX_LEN + 24u], final_id[SNAG_ID_HEX_LEN + 24u];
    char peer_endpoint[sizeof("team/") + SNAG_ID_HEX_LEN];
    bool gateway_proved, input_seen, witness_verified, cancelled, timed, sampled, timer_scheduled;
    bool timer_due_valid, collect_totals;
};

static int
display_add(struct display_rows *window, uint64_t seq, json_t *rows, bool timed)
{
    size_t count = json_array_size(rows);
    if (!count) return 0;
    struct snag_buf bytes = {.max = SNAG_HISTORY_PAGE_BYTES};
    size_t size = 0u;
    for (size_t i = 0u; i < count; ++i) {
        snag_buf_reset(&bytes);
        if (json_dump_callback(json_array_get(rows, i), append_json, &bytes, JSON_COMPACT) < 0) {
            snag_buf_free(&bytes);
            return -1;
        }
        size += shared_row_bytes(&bytes) + 1u;
    }
    snag_buf_free(&bytes);
    size_t budget = SNAG_HISTORY_PAGE_BYTES - SNAG_HISTORY_REQUEST_BYTES * 2u;
    /* Use the timed allowance on every request to keep Older rows stable. */
    size_t timestamp_budget = budget - SNAG_HISTORY_TIMING_REPLY_BYTES -
        SNAG_HISTORY_ACTIVITY_REPLY_BYTES;
    if (size > timestamp_budget)
        size -= omit_row_timestamps(rows, size - timestamp_budget);
    if (timed) budget = timestamp_budget;
    if (size > budget || count > SNAG_HISTORY_ROWS) return snag_errno(E2BIG);
    bool tool = count == 1u && string_is(json_array_get(rows, 0u), "role", "tool");
    while (window->rows + count > SNAG_HISTORY_ROWS || window->bytes + size > budget) {
        /* Keep substantive rows visible during tool-heavy turns. */
        if (tool) return 0;
        size_t marker = window->count;
        while (marker && !window->groups[marker - 1u].tool) --marker;
        if (!marker) window->more = true;
        size_t index = marker ? marker - 1u : 0u;
        struct display_group *group = &window->groups[index];
        window->rows -= json_array_size(group->rows);
        window->bytes -= group->bytes;
        json_decref(group->rows);
        --window->count;
        memmove(group, group + 1u, (window->count - index) * sizeof(*group));
    }
    window->groups[window->count++] = (struct display_group){json_incref(rows), seq, size, tool};
    window->rows += count;
    window->bytes += size;
    return 0;
}

static void
display_clear(struct display_rows *window)
{
    for (size_t i = 0u; i < window->count; ++i) json_decref(window->groups[i].rows);
    window->count = window->rows = window->bytes = 0u;
    window->more = false;
}

static int
display_room_promote(struct display_page *page)
{
    struct display_rows *pending = &page->room.pending;
    if (pending->more) {
        display_clear(&page->visible);
        page->visible.more = true;
    }
    for (size_t i = 0u; i < pending->count; ++i) {
        const struct display_group *group = &pending->groups[i];
        if (display_add(&page->visible, group->seq, group->rows, false) < 0) return -1;
    }
    display_clear(pending);
    return 0;
}

static bool
display_room_matches(const struct display_page *page, const struct snag_irc_event *event)
{
    const struct snag_irc_conversation_target *target = &page->source->room_target;
    return event->routed && event->route.kind == SNAG_IRC_CHANNEL &&
        !strcmp(target->endpoint, event->endpoint) &&
        snag_irc_name_equal(target->casemapping, target->room, event->room);
}

static bool
display_room_chat(const struct snag_irc_event *event)
{
    return event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE;
}

static int
display_room_row(struct display_page *page, const struct snag_irc_event *event,
    const json_t *data, uint64_t seq)
{
    json_t *row = snag_ui_irc_history_row(event, data, seq, page->response.secrets,
        page->response.deadline);
    json_t *rows = json_array();
    int rc = row && rows && json_array_append(rows, row) == 0 ?
        display_add(&page->room.pending, seq, rows, false) : -1;
    json_decref(row);
    json_decref(rows);
    return rc;
}

static bool
display_room_has_row(const struct display_rows *window, const struct snag_irc_event *event)
{
    for (size_t group = 0u; group < window->count; ++group) {
        size_t i;
        const json_t *row;
        json_array_foreach(window->groups[group].rows, i, row) {
            if (snag_string_in(snag_json_string(row, "kind"), "message notice") &&
                string_is(row, "stream", event->stream) &&
                number_is(row, "sequence", event->sequence))
                return true;
        }
    }
    return false;
}

static int
display_room_event(struct display_page *page, const struct snag_irc_event *event,
    const json_t *data, uint64_t seq)
{
    struct display_room *room = &page->room;
    if (!display_room_matches(page, event)) return 0;
    room->endpoint_seen = true;
    if (event->route.direction != SNAG_IRC_INCOMING ||
        (page->before && seq >= page->before))
        return 0;
    if (!display_room_chat(event)) {
        return event->kind == SNAG_IRC_HISTORY_READY ? display_room_row(page, event, data, seq) : 0;
    }
    if (!event->sequence) return 0;
    if (room->one_shot_seen) {
        /* One-shot Room keeps its single pass and releases these keys on exit. */
        char key[SNAG_ID_HEX_LEN + 24u];
        (void)snprintf(key, sizeof(key), "%s/%" PRIu64, event->stream, event->sequence);
        if (json_object_get(room->one_shot_seen, key)) return 0;
        if (json_object_set_new(room->one_shot_seen, key, json_true()) < 0) return -1;
        return display_room_row(page, event, data, seq);
    }

    bool same_stream = !strcmp(room->stream, event->stream);
    if (room->stream[0] && (!same_stream || event->sequence <= room->high)) {
        if ((same_stream && event->sequence == room->high) ||
            display_room_has_row(&room->pending, event) ||
            display_room_has_row(&page->visible, event))
            return 0;
        /* Keep the candidate's position, not its event or its text. */
        room->candidate = (struct display_room_candidate){.position = seq,
            .sequence = event->sequence, .high = same_stream ? room->high : 0u};
        memcpy(room->candidate.stream, event->stream, sizeof(room->candidate.stream));
        return 0;
    }
    memcpy(room->stream, event->stream, sizeof(room->stream));
    room->high = event->sequence;
    return display_room_row(page, event, data, seq);
}

static int
display_decode_irc(const struct snag_binary_record *record, struct snag_irc_event *event,
    json_t **data)
{
    const char *type = NULL;
    if ((record->kind != SNAG_BINARY_IRC_EVENT && record->kind != SNAG_BINARY_IRC_EVENT_V2) ||
        snag_binary_legacy_decode(record, &type, data) != 0 ||
        !snag_string_in(type, "irc_event irc_event_v2") ||
        snag_irc_event_record_read(type, *data, event) < 0)
        return snag_errno(ENOTSUP);
    return 0;
}

static int
display_room_prefix(void *opaque, const struct snag_binary_record *record, uint64_t seq,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *unused)
{
    struct display_page *page = opaque;
    struct display_room *room = &page->room;
    struct display_room_candidate *candidate = &room->candidate;
    (void)seq;
    (void)before;
    (void)after;
    (void)type;
    (void)unused;
    if (record->kind != SNAG_BINARY_IRC_EVENT && record->kind != SNAG_BINARY_IRC_EVENT_V2)
        return 0;
    struct snag_irc_event event;
    json_t *data = NULL;
    int rc = display_decode_irc(record, &event, &data);
    if (!rc && display_room_matches(page, &event) && display_room_chat(&event) &&
        event.route.direction == SNAG_IRC_INCOMING && !strcmp(event.stream, candidate->stream)) {
        if (event.sequence > candidate->high) candidate->high = event.sequence;
        if (event.sequence == candidate->sequence) {
            candidate->duplicate = true;
            if (!strcmp(room->stream, candidate->stream)) rc = SNAG_JOURNAL_STOP_AFTER;
        }
    }
    json_decref(data);
    return rc;
}

static int
display_room_resolve(struct display_page *page, size_t *remaining)
{
    struct display_room *room = &page->room;
    struct display_room_candidate *candidate = &room->candidate;
    bool same_stream = !strcmp(room->stream, candidate->stream);
    if (!(candidate->duplicate && same_stream)) {
        int rc = snag_history_scan_prefix(page->scan, &candidate->prefix, candidate->position,
            SNAG_HISTORY_STAGE_BYTES, remaining, display_room_prefix, page);
        if (rc < 0 || (rc && !(candidate->duplicate && same_stream))) return rc;
    }

    if (!candidate->duplicate) {
        struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
        struct snag_binary_record record;
        struct snag_binary_anchor before, after;
        struct snag_irc_event event;
        json_t *data = NULL;
        int rc = snag_history_scan_record(page->scan, candidate->position, &scratch,
            &record, &before, &after);
        if (!rc) rc = display_decode_irc(&record, &event, &data);
        if (!rc && (!display_room_matches(page, &event) || !display_room_chat(&event) ||
            event.route.direction != SNAG_IRC_INCOMING ||
            strcmp(event.stream, candidate->stream) || event.sequence != candidate->sequence))
            rc = snag_errno(EBADMSG);
        if (!rc) rc = display_room_row(page, &event, data, candidate->position);
        json_decref(data);
        snag_buf_free(&scratch);
        if (rc < 0) return -1;
    }
    memcpy(room->stream, candidate->stream, sizeof(room->stream));
    room->high = candidate->high > candidate->sequence ? candidate->high : candidate->sequence;
    candidate->resolved = true;
    return 0;
}

static bool
display_gateway_scope(const struct display_page *page, const json_t *data, const char *model)
{
    char scope[SNAG_SHA256_HEX_LEN + 1u];
    return model && !strcmp(model, page->source->config.model) &&
        snag_context_continuation_scope(&page->source->config.providers[0], model,
            &page->source->gateway, scope) == 0 && string_is(data, "continuation_scope", scope);
}

static int
display_snapshot_row(struct display_page *page, const char *role, const json_t *text,
    uint64_t seq, const char *event, const char *id)
{
    if (!protected_text_valid(text) || !protected_chat_text(json_string_value(text),
            page->response.secrets, page->response.deadline))
        return snag_errno(ENOTSUP);
    return role_snapshot_row(page->snapshot, role, text, seq, event, page->turn, id);
}

static int
display_terminal(struct display_page *page, uint64_t seq, uint64_t milliseconds, const json_t *data)
{
    struct forward_history *response = &page->response;
    const struct snag_config *config = &page->source->config;
    if (!forward_same_response(response, data) ||
        !display_gateway_scope(page, data, config->model))
        return snag_errno(ENOTSUP);
    page->gateway_proved = true;
    page->final_item[0] = '\0';
    const json_t *items = json_object_get(data, "items");
    if (!json_is_array(items)) return snag_errno(EBADMSG);
    size_t i, ordinal = 0u;
    json_t *item;
    json_array_foreach((json_t *)items, i, item) {
        if (!snag_string_in(snag_json_string(item, "kind"), "assistant refusal")) continue;
        if (page->goals) {
            const json_t *value = json_object_get(item, "text");
            const char *text = json_string_value(value);
            size_t length = json_string_length(value);
            if (ordinal >= SNAG_VM_TERMINAL_ROWS || !text || length > SNAG_MAX_PUBLIC_ITEM ||
                strlen(text) != length || forward_timed_out(response))
                return snag_errno(EBADMSG);
        }
        if (ordinal < response->count) {
            const struct forward_item *seen = &response->rows[ordinal];
            if (!string_is(item, "kind", seen->kind) || !string_is(item, "phase", seen->phase) ||
                !string_is(item, "provider_item_id", seen->provider_id) ||
                json_string_length(json_object_get(item, "text")) < seen->end)
                return snag_errno(EBADMSG);
        }
        ++ordinal;
        if (page->snapshot && display_snapshot_row(page, "assistant",
                json_object_get(item, "text"), 0u, NULL, NULL) < 0)
            return -1;
        if (string_is(item, "phase", "final_answer")) {
            const char *id = protected_id(item, "local_item_id");
            if (!id || page->final_item[0]) return snag_errno(EBADMSG);
            memcpy(page->final_item, id, sizeof(page->final_item));
            (void)snprintf(page->candidate_final, sizeof(page->candidate_final), "%s/%zu",
                response->response_id, ordinal - 1u);
        }
    }
    if (ordinal < response->count) return snag_errno(EBADMSG);
    if (page->goals)
        return protected_id(data, "response_id") && !forward_timed_out(response) ?
            0 : snag_errno(EBADMSG);
    if (page->snapshot) return 0;
    if (page->source->room) return display_room_promote(page);
    if (seq > page->through || (page->before && seq >= page->before)) return 0;
    json_t *terminal = snag_vm_terminal_rows(data, response->secrets, response->deadline);
    json_t *rows = json_array();
    int rc = -1;
    if (!terminal || !rows) goto done;
    const json_t *raw;
    json_array_foreach(terminal, i, raw) {
        json_t *row = protected_pair_row(raw, "assistant");
        if (!row || set_row_timestamp(row, milliseconds) < 0) {
            json_decref(row);
            goto done;
        }
        if (json_array_append_new(rows, row) < 0) goto done;
    }
    rc = display_add(&page->visible, seq, rows, page->timed || page->sampled);
done:
    json_decref(terminal);
    json_decref(rows);
    return rc;
}

static int
display_user_row(struct display_page *page, uint64_t seq, uint64_t milliseconds, const char *type,
    const char *text, size_t length, const size_t *caption, bool native_plain)
{
    if (page->goals) return 0;
    bool visible = !page->source->room && seq <= page->through &&
        (!page->before || seq < page->before);
    if (!visible && !caption) return 0;
    struct snag_buf masked = {.max = SNAG_VM_PREVIEW_BYTES};
    int rc = caption ? snag_vm_private_caption(&masked, text, length, *caption,
        page->response.secrets, page->response.deadline) :
        snag_vm_terminal_preview(&masked, text, length,
            page->response.secrets, page->response.deadline);
    if (!visible || rc < 0) {
        snag_buf_free(&masked);
        return rc;
    }
    char id[64];
    (void)snprintf(id, sizeof(id), "event/%" PRIu64 "/%s", seq, type);
    json_t *rows = !masked.len && (!caption || *caption) ? NULL :
        json_pack("[{s:s,s:s,s:s#}]", "id", id, "role", "user",
            "text", masked.len ? (const char *)masked.data : "", masked.len);
    snag_buf_free(&masked);
    json_t *row = json_array_get(rows, 0u);
    rc = row && set_row_timestamp(row, milliseconds) == 0 &&
        (!native_plain || json_object_set_new(row, "source", json_string("native_plain")) == 0) ?
        display_add(&page->visible, seq, rows, page->timed || page->sampled) : -1;
    json_decref(rows);
    return rc;
}

static int
display_input_digest(struct display_page *page, uint64_t seq,
    const struct snag_binary_anchor *before, const char *text, size_t length,
    const char *private_sha)
{
    char text_sha[SNAG_SHA256_HEX_LEN + 1u], line[3u * SNAG_SHA256_HEX_LEN + 64u];
    snag_sha256_hex(text, length, text_sha);
    const struct display_failed_direct *failure = &page->failed_direct;
    if (failure->input &&
        (seq > failure->input ||
            (seq == failure->input && (private_sha || strcmp(text_sha, failure->wire_sha) ||
                !anchor_matches_tail(before, &failure->predecessor)))))
        return snag_errno(ENOTSUP);
    json_t *anchor = page->input_seen ? protection_bound(before) : NULL;
    const char *digest = snag_json_string(anchor, "sha256");
    int bytes = -1;
    if (!page->input_seen) {
        bytes = snprintf(line, sizeof(line), "%" PRIu64 ":%s\n", seq, text_sha);
    } else if (digest && private_sha) {
        bytes = snprintf(line, sizeof(line), "file:%" PRIu64 ":%" PRIu64 ":%s:%s:%s\n",
            seq, before->end, digest, text_sha, private_sha);
    } else if (digest) {
        bytes = snprintf(line, sizeof(line), "%" PRIu64 ":%" PRIu64 ":%s:%s\n",
            seq, before->end, digest, text_sha);
    }
    json_decref(anchor);
    if (bytes < 0 || (size_t)bytes >= sizeof(line)) return -1;
    snag_sha256_update(&page->inputs, line, (size_t)bytes);
    return 0;
}

/* A window request is part of this exchange. Only an accepted journal record
 * or complete batch can advance the outer progress counters. */
static int
display_window_read(struct display_page *page, struct display_window *window,
    const struct display_window_scope *scope, bool private)
{
    const char *kind = private ? "private_inputs" : "managed_plain";
    struct snag_buf demand = {.max = SNAG_HISTORY_SETUP_BYTES};
    json_t *request = json_pack("{s:s,s:s,s:O,s:s,s:I}", "type", "display_inputs_needed",
        "session", page->session, "request", page->window_request, "kind", kind,
        "offset", (json_int_t)window->supplied);
    int rc = request ? json_dump_callback(request, append_json, &demand, JSON_COMPACT) : -1;
    json_decref(request);
    if (!rc) rc = snag_buf_putc(&demand, '\n');
    if (!rc) rc = write_reply(&demand);
    page->window_bytes += demand.len;
    snag_buf_free(&demand);
    if (rc < 0) return -1;

    char line[SNAG_HISTORY_SETUP_BYTES];
    size_t length;
    int framed = read_line(line, sizeof(line), &length);
    json_t *reply = framed == 1 ? json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL) : NULL;
    snag_secret_clear(line, sizeof(line));
    if (framed == 1) page->window_bytes += length + 1u;
    json_t *entries = json_object_get(reply, "entries");
    uint64_t offset;
    size_t count = json_array_size(entries);
    uint64_t last = window->last ? window->last : page->source->initial;
    bool valid = snag_json_exact_keys(reply, "type kind offset entries") &&
        string_is(reply, "type", "display_inputs") && string_is(reply, "kind", kind) &&
        snag_json_integer_u64(reply, "offset", &offset) == 0 && offset == window->supplied &&
        count && count <= scope->count - window->supplied;
    for (size_t i = 0u; valid && i < count; ++i) {
        uint64_t seq;
        valid = display_position(json_array_get(entries, i), private, &seq) &&
            seq > last && seq <= page->window_through;
        if (valid) last = seq;
    }
    if (valid) {
        window->entries = json_incref(entries);
        window->supplied += count;
        window->last = last;
        window->next = 0u;
    }
    json_decref(reply);
    if (forward_timed_out(&page->response)) return snag_errno(ETIMEDOUT);
    return valid ? 0 : snag_errno(EBADMSG);
}

static int
display_input_entry(struct display_page *page, struct display_window *window,
    const struct display_window_scope *scope, const json_t *inline_entries, uint64_t next,
    bool private, const json_t **entry)
{
    if (!scope->count) {
        *entry = json_array_get(inline_entries, (size_t)next);
        return 0;
    }
    if (!window->entries && window->supplied < scope->count &&
        display_window_read(page, window, scope, private) < 0)
        return -1;
    *entry = json_array_get(window->entries, window->next);
    return 0;
}

static int
display_window_consume(struct display_window *window, const struct display_window_scope *scope,
    uint64_t seq, const char *private_sha)
{
    if (!window->entries) return 0;
    char line[32u + SNAG_SHA256_HEX_LEN];
    int length = private_sha ?
        snprintf(line, sizeof(line), "%" PRIu64 ":%s\n", seq, private_sha) :
        snprintf(line, sizeof(line), "%" PRIu64 "\n", seq);
    snag_sha256_update(&window->digest, line, (size_t)length);
    (void)json_array_set_new(window->entries, window->next++, json_null());
    if (window->next != json_array_size(window->entries)) return 0;
    json_decref(window->entries);
    window->entries = NULL;
    if (window->supplied == scope->count) {
        char sha[SNAG_SHA256_HEX_LEN + 1u];
        snag_sha256_final_hex(&window->digest, sha);
        window->verified = !strcmp(sha, scope->sha256);
        if (!window->verified) return snag_errno(EBADMSG);
    }
    return 0;
}

static bool
display_window_complete(const struct display_window *window,
    const struct display_window_scope *scope, const json_t *inline_entries, uint64_t consumed)
{
    return scope->count ? window->verified && consumed == scope->count :
        consumed == json_array_size(inline_entries);
}

static int
display_input(struct display_page *page, uint64_t seq, const struct snag_binary_record *record,
    const struct snag_binary_anchor *before, const json_t *data)
{
    const json_t *value = json_object_get(data, "text");
    const char *text = json_string_value(value);
    if (page->input || page->turn[0] || !text || strlen(text) != json_string_length(value) ||
        json_object_get(data, "origin") || json_object_get(data, "content") ||
        json_object_get(data, "voice") || json_is_true(json_object_get(data, "read_only")) ||
        (!page->input_seen && seq != page->source->initial) ||
        (page->input_seen && before->next_seq != seq))
        return snag_errno(ENOTSUP);
    const struct display_source *source = page->source;
    const json_t *entry = NULL;
    if (page->input_seen && display_input_entry(page, &page->private_window,
        &source->private_window, source->private_inputs, page->next_private_input, true,
        &entry) < 0)
        return -1;
    uint64_t private_seq = (uint64_t)json_integer_value(json_object_get(entry, "seq"));
    if (entry && private_seq < seq) return snag_errno(ENOTSUP);
    const json_t *annotation = entry && private_seq == seq ?
        json_object_get(entry, "private_input") : NULL;
    bool native_plain = false;
    if ((source->managed_plain || source->managed_window.count) && page->input_seen) {
        const json_t *position;
        if (display_input_entry(page, &page->managed_window, &source->managed_window,
            source->managed_plain, page->next_managed_plain, false, &position) < 0)
            return -1;
        uint64_t managed = (uint64_t)json_integer_value(position);
        if ((position && managed < seq) ||
            (annotation && (managed == seq || page->timer_scheduled)))
            return snag_errno(ENOTSUP);
        if (managed == seq) {
            ++page->next_managed_plain;
            if (display_window_consume(&page->managed_window, &source->managed_window,
                seq, NULL) < 0)
                return -1;
        } else if (!annotation) {
            /* The qualified original writer cannot stage private input after this event. */
            if (!page->timer_scheduled || record->kind != SNAG_BINARY_INPUT_RECEIVED)
                return snag_errno(ENOTSUP);
            native_plain = true;
        }
    }
    size_t length = json_string_length(value);
    size_t caption = 0u;
    char private_sha[SNAG_SHA256_HEX_LEN + 1u];
    if (annotation) {
        if (!page->input_seen ||
            snag_view_private_input_digest(annotation, text, private_sha) < 0 ||
            snag_secret_set_retain_literals(&page->masks, json_object_get(annotation, "literals"),
                page->response.deadline) < 0)
            return snag_errno(ENOTSUP);
        caption = (size_t)json_integer_value(json_object_get(annotation, "visible_bytes"));
        ++page->next_private_input;
        if (display_window_consume(&page->private_window, &source->private_window,
            seq, private_sha) < 0)
            return -1;
    }

    if (!native_plain &&
        display_input_digest(page, seq, before, text, length, annotation ? private_sha : NULL) < 0)
        return -1;
    page->input = seq;
    page->input_seen = true;
    if (page->snapshot) {
        page->snapshot_input = json_incref((json_t *)value);
        return 0;
    }
    return display_user_row(page, seq, record->timestamp_ms, "input_received", text, length,
        annotation ? &caption : NULL, native_plain);
}

static int
display_steering(struct display_page *page, uint64_t seq, uint64_t milliseconds, const json_t *data)
{
    const char *id = protected_id(data, "steering_id");
    const char *text = snag_json_string(data, "text");
    size_t length = json_string_length(json_object_get(data, "text"));
    if (!page->turn[0] || !string_is(data, "turn_id", page->turn) || !id || !text ||
        strlen(text) != length || !snag_text_valid(text, 1u, SNAG_MAX_STEERING_TEXT) ||
        !snag_json_arg_keys(data, "steering_id text turn_id", "received_at_ms", NULL, 0u) ||
        snag_protected_turn_event(&page->irc, seq, "steering_added", data) < 0)
        return snag_errno(ENOTSUP);

    /* A bare native steering record needs its own accepted issuer proof. */
    char digest[SNAG_SHA256_HEX_LEN + 1u], line[2u * SNAG_ID_HEX_LEN + SNAG_SHA256_HEX_LEN + 32u];
    snag_sha256_hex(text, length, digest);
    int bytes = snprintf(line, sizeof(line), "steer:%" PRIu64 ":%s:%s:%s\n",
        seq, page->turn, id, digest);
    if (bytes < 0 || (size_t)bytes >= sizeof(line)) return -1;
    snag_sha256_update(&page->inputs, line, (size_t)bytes);
    return page->snapshot ? 0 :
        display_user_row(page, seq, milliseconds, "steering_added", text, length, NULL, false);
}

static int
display_preview(struct display_page *page, uint64_t seq)
{
    struct forward_history *response = &page->response;
    if (page->goals || page->source->room || page->source->startup || !response->count ||
        page->before ||
        page->cancelled || response->status != FORWARD_OK)
        return 0;
    json_t *rows = json_array();
    if (!rows) return -1;
    int rc = 0;
    for (size_t i = 0u; !rc && i < response->count; ++i) {
        struct snag_buf text = {.max = SNAG_VM_PREVIEW_BYTES};
        bool clipped;
        rc = snag_vm_preview_snapshot(&response->rows[i].preview, &text, &clipped);
        if (!rc) rc = snag_vm_preview_rescan(&text, response->secrets, response->deadline);
        char id[SNAG_ID_HEX_LEN + 24u];
        (void)snprintf(id, sizeof(id), "%s/%zu", response->response_id, i);
        json_t *row = rc < 0 ? NULL : json_pack("{s:s,s:s,s:s#}", "id", id,
            "role", "assistant", "text", text.data ? (const char *)text.data : "", text.len);
        snag_buf_free(&text);
        rc = row ? json_array_append_new(rows, row) : -1;
    }
    if (!rc) rc = display_add(&page->visible, seq, rows, page->timed || page->sampled);
    json_decref(rows);
    return rc;
}

static bool
display_summary_is(const struct display_page *page, const json_t *data, const char *key)
{
    return page->summary[0] ? string_is(data, key, page->summary) :
                              json_is_null(json_object_get(data, key));
}

static int
display_compaction(struct display_page *page, uint64_t seq, const char *type, const json_t *data)
{
    const char *id = protected_id(data, "compact_id");
    if (!id || page->response.response_id[0]) return snag_errno(ENOTSUP);
    if (!strcmp(type, "compaction_started")) {
        uint64_t source_seq;
        const char *source = snag_json_string(data, "source_sha256");
        const char *scope = snag_json_string(data, "continuation_scope");
        if (page->compact[0] || !display_summary_is(page, data, "predecessor_compact_id") ||
            !display_gateway_scope(page, data, snag_json_string(data, "compaction_model")) ||
            !string_is(data, "model", page->source->config.model) ||
            !source || !snag_hex_is_lower(source, SNAG_SHA256_HEX_LEN) ||
            snag_json_integer_u64(data, "source_seq", &source_seq) < 0 ||
            !source_seq || source_seq >= seq ||
            (source_seq <= page->summary_seq && !string_is(data, "reason", "reduce")))
            return snag_errno(ENOTSUP);
        page->compact_source_seq = source_seq;
        page->room.compact_started_inside = page->turn[0] && source_seq >= page->turn_started;
        memcpy(page->compact, id, sizeof(page->compact));
        memcpy(page->compact_source, source, sizeof(page->compact_source));
        memcpy(page->compact_scope, scope, sizeof(page->compact_scope));
        return 0;
    }
    if (strcmp(id, page->compact)) return snag_errno(EBADMSG);
    if (!strcmp(type, "compaction_completed")) {
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        if (!string_is(data, "source_sha256", page->compact_source) ||
            !string_is(data, "continuation_scope", page->compact_scope) ||
            snag_json_digest_bounded(json_object_get(data, "output"),
                SNAG_CONTEXT_MAX_COMPACT, digest, NULL) < 0 ||
            !string_is(data, "output_sha256", digest))
            return snag_errno(EBADMSG);
        page->summary_seq = page->compact_source_seq;
        page->room.compacted_inside |= page->room.compact_started_inside;
        memcpy(page->summary, page->compact, sizeof(page->summary));
    }
    page->compact[0] = '\0';
    return 0;
}

static bool
display_peer_channel(const struct snag_irc_event *event)
{
    return event->routed && event->route.kind == SNAG_IRC_CHANNEL &&
        !strcmp(event->room, "#team") && !strncmp(event->endpoint, "team/", 5u) &&
        snag_hex_is_lower(event->endpoint + 5u, SNAG_ID_HEX_LEN);
}

static bool
display_peer_cut(const struct display_page *page, uint64_t seq)
{
    return page->peer_scan && page->witness_verified && seq <= page->through &&
        (!page->before || seq < page->before);
}

static int
display_peer_irc_row(struct display_page *page, json_t *rows, const struct snag_irc_event *event,
    const json_t *data, uint64_t source, uint64_t admission, uint64_t milliseconds)
{
    json_t *masked = snag_ui_irc_history_row(event, data, source, page->response.secrets,
        page->response.deadline);
    if (!masked) return -1;
    char id[80];
    if (admission) {
        (void)snprintf(id, sizeof(id), "event/%" PRIu64 "/irc_admitted/%" PRIu64, admission,
            source);
    } else {
        (void)snprintf(id, sizeof(id), "event/%" PRIu64 "/irc_authored", source);
    }
    json_t *row = json_pack("{s:s,s:s,s:O,s:{s:s,s:s,s:I,s:O}}", "id", id, "role", "team",
        "text", json_object_get(masked, "text"), "irc", "endpoint", event->endpoint,
        "stream", event->stream, "sequence", (json_int_t)event->sequence,
        "nick", json_object_get(masked, "nick"));
    json_decref(masked);
    int rc = row && set_row_timestamp(row, milliseconds) == 0 ? json_array_append(rows, row) : -1;
    json_decref(row);
    return rc;
}

static int
display_peer_authored(struct display_page *page, const struct snag_irc_event *event,
    const json_t *data, uint64_t seq, uint64_t milliseconds)
{
    /* The canonical local echo carries the room identity. The outgoing send
     * state's separate send ID cannot be joined to another owner's stream. */
    if (!display_peer_cut(page, seq) || !display_peer_channel(event) || !event->local ||
        event->historical || !event->sequence || event->route.direction != SNAG_IRC_INCOMING ||
        (event->kind != SNAG_IRC_MESSAGE && event->kind != SNAG_IRC_NOTICE)) return 0;
    json_t *rows = json_array();
    int rc = rows && display_peer_irc_row(page, rows, event, data, seq, 0u, milliseconds) == 0 ?
        display_add(&page->visible, seq, rows, page->timed || page->sampled) : -1;
    json_decref(rows);
    return rc;
}

static int
display_peer_admission(struct display_page *page, uint64_t seq, const json_t *sequences)
{
    if (!display_peer_cut(page, seq)) return 0;
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    json_t *rows = json_array();
    if (!rows) return -1;
    int rc = 0;
    size_t i;
    json_t *item;
    /* The main reducer already matched these references to admissible sources.
     * Resolve their original lines through the same staged index and file. */
    json_array_foreach((json_t *)sequences, i, item) {
        uint64_t source = (uint64_t)json_integer_value(item);
        struct snag_binary_record record;
        struct snag_binary_anchor before, after;
        const char *type = NULL;
        json_t *data = NULL;
        struct snag_irc_event event;
        if (snag_history_scan_record(page->peer_scan, source, &scratch, &record, &before,
                &after) < 0 || snag_binary_legacy_decode(&record, &type, &data) != 0 ||
            !snag_string_in(type, "irc_event irc_event_v2") ||
            snag_irc_event_record_read(type, data, &event) < 0 || !event.input ||
            !display_peer_channel(&event) || strcmp(page->peer_endpoint, event.endpoint)) {
            rc = snag_errno(ENOTSUP);
        } else if (event.route.direction == SNAG_IRC_INCOMING) {
            if (!event.sequence ||
                (event.kind != SNAG_IRC_MESSAGE && event.kind != SNAG_IRC_NOTICE)) {
                rc = snag_errno(ENOTSUP);
            } else if (!event.local || event.historical) {
                rc = display_peer_irc_row(page, rows, &event, data, source, seq,
                    record.timestamp_ms);
            }
        }
        json_decref(data);
        if (rc < 0) break;
    }
    if (!rc) rc = display_add(&page->visible, seq, rows, page->timed || page->sampled);
    snag_buf_free(&scratch);
    json_decref(rows);
    return rc;
}

static int
display_irc_record(struct display_page *page, uint64_t seq, uint64_t milliseconds,
    const char *type, const json_t *data)
{
    if (strcmp(type, "irc_admitted")) {
        struct snag_irc_event event;
        if (snag_irc_event_record_read(type, data, &event) < 0 ||
            (event.input && (!event.routed || event.route.kind != SNAG_IRC_CHANNEL)))
            return snag_errno(ENOTSUP);
        if (page->source->startup && event.input) {
            if (!display_peer_channel(&event) ||
                (page->peer_endpoint[0] && strcmp(page->peer_endpoint, event.endpoint)))
                return snag_errno(ENOTSUP);
            memcpy(page->peer_endpoint, event.endpoint, sizeof(page->peer_endpoint));
        }
        if (page->source->room && display_room_event(page, &event, data, seq) < 0) return -1;
        if (snag_protected_turn_event(&page->irc, seq, type, data) < 0) return -1;
        return display_peer_authored(page, &event, data, seq, milliseconds);
    }
    const json_t *steer = json_object_get(data, "steering");
    const json_t *input = json_object_get(data, "input");
    if ((steer && (!page->turn[0] || !string_is(steer, "turn_id", page->turn) ||
                       json_object_get(steer, "content") || json_object_get(steer, "voice") ||
                       json_object_get(steer, "origin") ||
                       json_is_true(json_object_get(steer, "read_only")))) ||
        (input && (!(page->source->startup ? page->witness_verified : page->input_seen) ||
            page->input || page->turn[0])) ||
        snag_protected_turn_event(&page->irc, seq, type, data) < 0)
        return snag_errno(ENOTSUP);
    if (input) page->input = seq;
    const json_t *sequences = json_object_get(data, "sequences");
    page->admitted_source = (uint64_t)json_integer_value(
        json_array_get(sequences, json_array_size(sequences) - 1u));
    return display_peer_admission(page, seq, sequences);
}

static int
display_correction(struct display_page *page, const json_t *data)
{
    const char *id = protected_id(data, "correction_id");
    const char *text = snag_json_string(data, "text");
    const json_t *partial = json_object_get(data, "partial_public");
    bool cyber = text && !strcmp(text, SNAG_CYBER_CLARIFICATION);
    if (!snag_json_exact_keys(data,
            "correction_id cycle partial_public response_id text turn_id") ||
        !id || !text || strlen(text) != json_string_length(json_object_get(data, "text")) ||
        (!cyber && strcmp(text, SNAG_EMPTY_OUTPUT_CORRECTION) &&
                   strcmp(text, SNAG_OVERSIZED_OUTPUT_CORRECTION)) ||
        json_object_get(page->irc.steers, id) || json_object_get(page->corrections, id) ||
        snag_partial_public_validate(partial, NULL, 0u) < 0) {
        return snag_errno(ENOTSUP);
    }
    if (cyber) {
        size_t index;
        json_t *item;
        json_array_foreach((json_t *)partial, index, item) {
            if (!string_is(item, "kind", "assistant")) return snag_errno(ENOTSUP);
        }
    }

    /* The next response can cite this internal input. It has no user row. */
    if (!page->corrections) page->corrections = json_object();
    return json_object_set_new(page->corrections, id, json_true());
}

static bool
display_admitted_source(struct display_page *page, uint64_t source, uint64_t response)
{
    if (source >= response) return false;
    if (source == page->admitted_source) return true;

    /* Only earlier eligible IRC records can enter the pending list. An
     * exact admission is the only way the reducer removes one. */
    const uint64_t *pending = (const uint64_t *)page->irc.irc_sources.data;
    const size_t count = page->irc.irc_sources.len / sizeof(*pending);
    size_t first = 0u, end = count;
    while (first < end) {
        size_t middle = first + (end - first) / 2u;
        if (pending[middle] < source) first = middle + 1u;
        else end = middle;
    }
    if (first < count && pending[first] == source) return false;

    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_record record;
    struct snag_binary_anchor before, after;
    struct snag_irc_event event;
    json_t *data = NULL;
    bool exact = snag_history_scan_record(page->scan, source, &scratch,
        &record, &before, &after) == 0 && display_decode_irc(&record, &event, &data) == 0 &&
        event.input && event.routed && event.route.kind == SNAG_IRC_CHANNEL &&
        snag_irc_event_model_visible(&event) &&
        (!page->source->startup ||
            (display_peer_channel(&event) && !strcmp(event.endpoint, page->peer_endpoint)));
    json_decref(data);
    snag_buf_free(&scratch);
    if (exact) page->admitted_source = source;
    return exact;
}

static bool
display_response_source(struct display_page *page, uint64_t seq, const json_t *data)
{
    uint64_t irc;
    if (snag_json_integer_u64(data, "irc_seq", &irc) < 0 || (page->source->startup && !irc) ||
        (irc && !display_admitted_source(page, irc, seq)))
        return false;
    const json_t *steers = json_object_get(data, "steering_ids");
    if (!json_is_array(steers)) return false;
    size_t i;
    json_t *item;
    json_array_foreach((json_t *)steers, i, item) {
        const char *id = json_string_value(item);
        if (!id || (!json_object_get(page->irc.steers, id) &&
                    !json_object_get(page->corrections, id))) {
            return false;
        }
    }
    return true;
}

static int
display_snapshot_steers(struct display_page *page, const json_t *data)
{
    const json_t *ids = json_object_get(data, "steering_ids");
    size_t i;
    const json_t *item;
    json_array_foreach((json_t *)ids, i, item) {
        const char *id = json_string_value(item);
        json_t *entry = json_object_get(page->irc.steers, id);
        if (!string_is(entry, "kind", "steering_added") ||
            json_object_get(entry, "consumed")) continue;
        const json_t *steer = json_object_get(entry, "data");
        uint64_t source;
        if (snag_json_integer_u64(entry, "seq", &source) < 0 ||
            !string_is(steer, "turn_id", page->turn) ||
            display_snapshot_row(page, "user", json_object_get(steer, "text"), source,
                "steering_added", id) < 0 ||
            json_object_set_new(entry, "consumed", json_true()) < 0)
            return -1;
    }
    return 0;
}

static bool
display_snapshot_consumed(const struct display_page *page)
{
    const char *id;
    const json_t *entry;
    json_object_foreach(page->irc.steers, id, entry) {
        (void)id;
        if (string_is(entry, "kind", "steering_added") &&
            !json_is_true(json_object_get(entry, "consumed")))
            return false;
    }
    return true;
}

static int
display_goal_record(struct display_page *page, const struct snag_binary_record *record,
    uint64_t seq, const char *type, const json_t *data)
{
    /* The native scan verifies these receipts. They do not mutate goal state. */
    if (record->kind == SNAG_BINARY_CHECKPOINT_RECEIPT ||
        record->kind == SNAG_BINARY_LEGACY_CHECKPOINT)
        return 0;
    struct snag_session *goals = page->goals;
    bool attributed = goals->active_goal &&
        snag_string_in(type, "response_started response_completed response_failed "
                            "response_interrupted turn_completed turn_completed_silent "
                            "turn_interrupted turn_failed");
    if (snag_store_reduce_timed_event(goals, type, data, seq,
            record->active_time ? &record->active_ms : NULL, NULL, 0u) < 0)
        return -1;
    /* Match the owner's revision when attributed work advances the set. */
    if (!strncmp(type, "goal_", 5u) || attributed ||
        (!strcmp(type, "turn_started") && goals->active_goal))
        page->goal_set_revision = seq;
    return 0;
}

static bool
display_peer_startup(struct display_page *page, const struct snag_binary_record *record,
    uint64_t seq, const struct snag_binary_anchor *after, const char *type)
{
    const struct snag_journal_cursor *witness = &page->source->witness;
    if (seq == 1u) {
        if (!startup_record_matches(page->source->startup, record, after, type)) return false;
    } else if (record->kind != SNAG_BINARY_CHECKPOINT_RECEIPT &&
        !snag_string_in(type, "session_named session_options")) {
        return false;
    }
    if (seq + 1u == witness->next_seq) {
        if (!anchor_matches_tail(after, witness)) return false;
        page->witness_verified = true;
    }
    return true;
}

static bool
display_peer_event(const char *type)
{
    return strncmp(type, "goal_", 5u) &&
        !snag_string_in(type, "input_received timer_input_received steering_added "
            "steering_updated future_turn_queued future_turn_edited future_turn_cancelled "
            "rule_transform fallback_changed effort_changed context_selection_changed");
}

static int
display_timer_event(struct display_page *page, const struct snag_binary_record *record,
    uint64_t seq, const char *type, const json_t *data)
{
    struct snag_session *timers = page->timers;
    /* This writer consumes or rearms a timer in the typed wake, atomically. */
    if (record->kind == SNAG_BINARY_TIMER_FIRED) return snag_errno(ENOTSUP);
    if (record->kind == SNAG_BINARY_INPUT_TIMER_RECEIVED &&
        (!page->input_seen || page->input || page->turn[0] || page->compact[0] ||
            page->irc.input || json_object_get(data, "content") ||
            !string_is(data, "origin", "timer") ||
            !string_is(data, "timer_id", timers->timer_id)))
        return snag_errno(ENOTSUP);
    if (snag_store_reduce_event(timers, type, data, seq, NULL, 0u) < 0) return -1;
    if (!strcmp(type, "timer_scheduled")) {
        json_t *literals = json_pack("[O,O]", json_object_get(data, "timer_id"),
            json_object_get(data, "text"));
        int rc = literals ? snag_secret_set_retain_literals(&page->masks, literals,
            page->response.deadline) : -1;
        json_decref(literals);
        if (rc < 0) return -1;
        if (record->kind == SNAG_BINARY_TIMER_SCHEDULED) page->timer_scheduled = true;
        if (page->source->room && (record->kind == SNAG_BINARY_TIMER_SCHEDULED ||
                record->kind == SNAG_BINARY_TIMER_RECURRING)) {
            page->room.timer_schedule_seen = true;
        }
    }
    return 0;
}

static bool
display_timer_turn(const struct snag_binary_record *record, const json_t *turn,
    const json_t *wake)
{
    const json_t *config = json_object_get(turn, "config");
    return record->kind == SNAG_BINARY_TURN_STARTED && string_is(turn, "input_kind", "timer") &&
        string_is(turn, "text", snag_json_string(wake, "text")) &&
        string_is(config, "model", snag_json_string(wake, "model")) &&
        string_is(config, "provider", snag_json_string(wake, "provider")) &&
        string_is(config, "effort", snag_json_string(wake, "effort")) &&
        json_equal(json_object_get(turn, "received_at_ms"),
            json_object_get(wake, "received_at_ms")) &&
        json_is_null(json_object_get(turn, "queue_id")) &&
        json_is_null(json_object_get(turn, "queue_seq")) &&
        json_is_false(json_object_get(turn, "read_only")) &&
        !json_object_get(turn, "content") && !json_object_get(turn, "voice") &&
        !json_object_get(turn, "origin");
}

static int
display_failed_receipt(struct display_page *page, const struct snag_binary_record *record,
    uint64_t seq, const struct snag_binary_cursor *before, const struct snag_binary_cursor *after)
{
    struct display_failed_direct *failure = &page->failed_direct;
    const struct snag_protected_turn *turn = &failure->proof;
    if (!failure->request_id || !failure->instance || !failure->proof_possible ||
        !snag_string_in(turn->outcome, "turn_failed") ||
        seq != failure->failed + 1u || before->before.next_seq != seq ||
        after->before.next_seq != seq + 1u || before->before.end >= after->before.end)
        return snag_errno(ENOTSUP);

    json_t *payload = turn_receipt_payload(record, &before->before, turn,
        failure->session, failure->created_ms);
    const json_t *input = json_object_get(payload, "input");
    json_t *rows = payload ? snag_protected_turn_rows(turn, page->response.secrets, NULL,
        page->response.deadline) : NULL;
    bool exact = rows && json_equal(rows, json_object_get(payload, "rows")) &&
        snag_json_exact_keys(input, "seq source request") &&
        number_is(input, "seq", failure->input) && string_is(input, "source", "submit") &&
        string_is(input, "request", failure->request_id) &&
        string_is(payload, "instance", failure->instance);
    json_decref(rows);
    json_decref(payload);
    failure->receipt_matched = exact;
    return exact ? 0 : snag_errno(EBADMSG);
}

static int
display_record(void *opaque, const struct snag_binary_record *record, uint64_t seq,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct display_page *page = opaque;
    if (page->room.candidate.resolved)
        page->room.candidate = (struct display_room_candidate){0};
    struct forward_history *response = &page->response;
    struct display_failed_direct *failure = &page->failed_direct;
    if (seq == page->through) page->boundary = after->before;
    if (forward_timed_out(response)) return snag_errno(ETIMEDOUT);
    if (snag_string_in(type, "context_recovery_boundary")) return snag_errno(ENOTSUP);
    if (failure->failed && record->kind != SNAG_BINARY_CHECKPOINT_RECEIPT &&
        record->kind != SNAG_BINARY_LEGACY_CHECKPOINT)
        return display_failed_receipt(page, record, seq, before, after);
    if (page->source->startup && !page->witness_verified &&
        !display_peer_startup(page, record, seq, &after->before, type))
        return snag_errno(ENOTSUP);
    if (!type) return 0;
    if (failure->input == seq) {
        failure->proof_possible = record->kind == SNAG_BINARY_INPUT_RECEIVED;
        memcpy(failure->proof.summary, page->summary, sizeof(page->summary));
    }
    if (failure->proof_possible) {
        int rc = !strcmp(type, "turn_failed") ?
            snag_protected_turn_fail(&failure->proof, seq, data) :
            snag_protected_turn_event(&failure->proof, seq, type, data);
        if (rc < 0) failure->proof_possible = false;
    }
    bool peer_transfer = page->snapshot && page->source->startup;
    if (page->snapshot && !snapshot_event_allowed(record, type, data, peer_transfer))
        return snag_errno(ENOTSUP);
    if (peer_transfer && snag_string_in(type, "context_rebased steering_deferred"))
        return snag_errno(ENOTSUP);
    if (page->source->startup && !display_peer_event(type)) return snag_errno(ENOTSUP);
    if (page->goals && display_goal_record(page, record, seq, type, data) < 0) return -1;
    bool timer_input = page->timers && record->kind == SNAG_BINARY_INPUT_TIMER_RECEIVED;
    if (page->timers && (timer_input ||
            snag_string_in(type, "timer_scheduled timer_cancelled timer_fired"))) {
        bool typed = timer_input || record->kind == SNAG_BINARY_TIMER_SCHEDULED ||
            record->kind == SNAG_BINARY_TIMER_RECURRING ||
            record->kind == SNAG_BINARY_TIMER_CANCELLED;
        if (!typed) page->timer_due_valid = false;
        if (page->source->startup) {
            /* A member sample uses only schedules and cancellations. Its input gate is above. */
            if (page->timer_due_valid &&
                snag_store_reduce_event(page->timers, type, data, seq, NULL, 0u) < 0)
                page->timer_due_valid = false;
        } else if (display_timer_event(page, record, seq, type, data) < 0) {
            return -1;
        }
    }
    const json_t *wake = page->timers ? page->timers->pending_input : NULL;
    if (wake && snag_string_in(type, "input_cancelled compaction_started"))
        return snag_errno(ENOTSUP);
    if (!strcmp(type, "input_received")) {
        if (!timer_input && (wake ||
            display_input(page, seq, record, &before->before, data) < 0))
            return -1;
    } else if (!strcmp(type, "steering_added")) {
        if (display_steering(page, seq, record->timestamp_ms, data) < 0) return -1;
    } else if (snag_string_in(type, "irc_event irc_event_v2 irc_admitted")) {
        if (display_irc_record(page, seq, record->timestamp_ms, type, data) < 0) return -1;
    } else if (!strcmp(type, "irc_reply_reminder")) {
        if (!page->turn[0] || !string_is(data, "turn_id", page->turn) ||
            !string_is(data, "text", SNAG_IRC_REPLY_REMINDER_TEXT) ||
            snag_protected_turn_event(&page->irc, seq, type, data) < 0)
            return snag_errno(ENOTSUP);
    } else if (!strcmp(type, "input_cancelled")) {
        if (!page->input || page->turn[0]) return snag_errno(ENOTSUP);
        page->input = 0u;
        if (snag_protected_turn_event(&page->irc, seq, type, data) < 0) return -1;
    } else if (!strcmp(type, "turn_started")) {
        const char *turn = protected_id(data, "turn_id");
        const struct snag_config *config = &page->source->config;
        const json_t *selection = json_object_get(data, "config");
        if (!turn || page->turn[0] || page->compact[0] || failure->turn[0] ||
            !(wake ? display_timer_turn(record, data, wake) :
                page->input ? string_is(data, "input_kind", "direct") :
                            (page->input_seen && string_is(data, "input_kind", "goal"))) ||
            (page->source->startup && (record->kind != SNAG_BINARY_TURN_STARTED ||
                !page->irc.input || json_object_get(data, "content") ||
                json_object_get(data, "voice") || json_object_get(data, "origin") ||
                json_is_true(json_object_get(data, "read_only")))) ||
            (peer_transfer && (!string_is(selection, "provider", config->provider) ||
                !string_is(selection, "model", config->model) ||
                !string_is(selection, "effort", config->reasoning_effort))) ||
            (page->irc.input &&
                !string_is(data, "text", snag_json_string(page->irc.input, "text"))))
            return snag_errno(ENOTSUP);
        memcpy(page->turn, turn, sizeof(page->turn));
        if (failure->input && page->input == failure->input) {
            if (record->kind != SNAG_BINARY_TURN_STARTED ||
                !string_is(data, "input_kind", "direct") || page->irc.input ||
                json_object_get(data, "content") || json_object_get(data, "voice") ||
                json_object_get(data, "origin") || json_is_true(json_object_get(data, "read_only")))
                return snag_errno(ENOTSUP);
            memcpy(failure->turn, turn, sizeof(failure->turn));
        }
        page->turn_started = seq;
        if (peer_transfer) response->cycle = 0u;
        if (page->snapshot_input) {
            if (!json_equal(page->snapshot_input, json_object_get(data, "text")) ||
                display_snapshot_row(page, "user", page->snapshot_input, page->input,
                    "input_received",
                    page->input == page->source->initial ? page->snapshot_initial_id : NULL) < 0)
                return snag_errno(ENOTSUP);
            json_decref(page->snapshot_input);
            page->snapshot_input = NULL;
        }
        if (page->corrections && json_object_clear(page->corrections) < 0) return -1;
        page->input = 0u;
        if (wake) {
            json_decref(page->timers->pending_input);
            page->timers->pending_input = NULL;
        }
        page->cancelled = false;
        json_decref(page->irc.input);
        page->irc.input = NULL;
    } else if (failure->turn[0] && record->kind == SNAG_BINARY_INPUT_ADMITTED &&
        string_is(data, "turn_id", failure->turn)) {
        failure->admitted = true;
    } else if (snag_string_in(type,
                   "compaction_started compaction_interrupted compaction_completed")) {
        if (display_compaction(page, seq, type, data) < 0) return -1;
    } else if (!strcmp(type, "response_started")) {
        const struct snag_config *config = &page->source->config;
        if (!page->turn[0] || page->compact[0] || !string_is(data, "turn_id", page->turn) ||
            !string_is(data, "provider", config->provider) ||
            !string_is(data, "model", config->model) ||
            (peer_transfer && (!string_is(data, "effort", config->reasoning_effort) ||
                !number_is(data, "cycle", response->cycle + 1u))) ||
            !display_summary_is(page, data, "compact_id") ||
            !display_response_source(page, seq, data) ||
            forward_start(response, data) < 0)
            return snag_errno(ENOTSUP);
        if (page->snapshot && !peer_transfer && display_snapshot_steers(page, data) < 0)
            return -1;
        page->final_item[0] = '\0';
    } else if (!strcmp(type, "response_output")) {
        if (forward_fragment(response, data, !page->goals) < 0) return -1;
    } else if (!strcmp(type, "response_completed")) {
        if (display_terminal(page, seq, record->timestamp_ms, data) < 0) return -1;
        memcpy(page->completed_response, response->response_id, sizeof(page->completed_response));
        forward_clear(response, FORWARD_OK);
    } else if (response_closed(type)) {
        if (!forward_same_response(response, data)) return snag_errno(ENOTSUP);
        if (!strcmp(type, "response_output_correction") && display_correction(page, data) < 0)
            return -1;
        forward_clear(response, FORWARD_OK);
        page->completed_response[0] = '\0';
        page->final_item[0] = '\0';
    } else if (!strcmp(type, "turn_cancel_requested")) {
        if (!page->turn[0] || !string_is(data, "turn_id", page->turn))
            return snag_errno(ENOTSUP);
        page->cancelled = true;
    } else if (snag_string_in(type, "turn_interrupted turn_failed turn_recovery")) {
        if (!page->turn[0] || response->response_id[0] || !string_is(data, "turn_id", page->turn))
            return snag_errno(ENOTSUP);
        if (record->kind == SNAG_BINARY_TURN_FAILED && failure->admitted &&
            !strcmp(page->turn, failure->turn) && !page->cancelled &&
            string_is(data, "class", "provider"))
            failure->failed = seq;
        page->completed_response[0] = '\0';
        page->final_item[0] = '\0';
        if (strcmp(type, "turn_recovery")) page->turn[0] = '\0';
    } else if (snag_string_in(type, "turn_completed turn_completed_silent")) {
        bool silent = !strcmp(type, "turn_completed_silent");
        if (!page->turn[0] || page->compact[0] || response->response_id[0] ||
            !string_is(data, "turn_id", page->turn) ||
            (silent ? page->final_item[0] ||
                    !string_is(data, "response_id", page->completed_response) :
                !page->final_item[0] ||
                    !string_is(data, "final_response_id", page->completed_response) ||
                    !string_is(data, "final_item_id", page->final_item)))
            return snag_errno(ENOTSUP);
        if (page->snapshot && (page->cancelled || !display_snapshot_consumed(page)))
            return snag_errno(ENOTSUP);
        if (seq <= page->through) {
            if (silent) page->final_id[0] = '\0';
            else memcpy(page->final_id, page->candidate_final, sizeof(page->final_id));
        }
        page->turn[0] = '\0';
        if (page->irc.steers && json_object_clear(page->irc.steers) < 0) return -1;
    } else if (snag_string_in(type, "control_requested control_started control_finished")) {
        uint64_t control;
        if (snag_json_integer_u64(data, "control", &control) < 0 ||
            (control & (SNAG_CONTROL_CONFIG | SNAG_CONTROL_RELOAD)))
            return snag_errno(ENOTSUP);
    } else if (snag_string_in(type, "turn_fallback_started turn_model_changed "
                                    "model_selection_changed session_forked")) {
        return snag_errno(ENOTSUP);
    }
    if (page->snapshot) return 0;
    bool conversations = !page->source->room && !failure->input && !page->goals;
    if (conversations && response->response_id[0] &&
        snag_string_in(type, "tool_started tool_finished")) {
        page->activity.unavailable = true;
    } else if (conversations) {
        json_t *tool = history_activity_record(&page->activity, record, seq, type, data,
            response->secrets, response->deadline);
        if (tool && seq <= page->through && (!page->before || seq < page->before)) {
            json_t *detail = json_incref(json_object_get(tool, "tool"));
            (void)json_object_del(tool, "tool");
            json_t *rows = json_pack("[o]", tool);
            int added = rows ?
                display_add(&page->visible, seq, rows, page->timed || page->sampled) : -1;
            if (detail && rows) (void)json_object_set(tool, "tool", detail);
            json_decref(detail);
            json_decref(rows);
            if (added < 0) return -1;
        } else {
            json_decref(tool);
        }
    }
    if (page->timed) history_timing_record(&page->timing, record, data);
    if (page->collect_totals) history_totals_record(&page->totals, record, seq, data, false);
    if (seq == page->through && display_preview(page, seq) < 0) return -1;
    return page->room.candidate.position ? SNAG_JOURNAL_STOP_AFTER : 0;
}

static int
display_mask_field(json_t *row, const char *key, const struct forward_history *response)
{
    const json_t *value = json_object_get(row, key);
    const char *text = json_string_value(value);
    if (!text) return snag_errno(EINVAL);
    struct snag_buf current = {.data = (unsigned char *)text, .len = json_string_length(value)};
    if (snag_vm_preview_rescan(&current, response->secrets, response->deadline) == 0) return 0;
    if (errno != EINVAL) return -1;

    struct snag_buf masked = {.max = SNAG_VM_PREVIEW_BYTES};
    int rc = snag_vm_terminal_preview(&masked, text, current.len, response->secrets,
        response->deadline);
    if (!rc) {
        rc = json_object_set_new(row, key,
            json_stringn(masked.len ? (const char *)masked.data : "", masked.len));
    }
    snag_buf_free(&masked);
    return rc;
}

static int
display_room_mask(json_t *rows, const struct forward_history *response)
{
    size_t i;
    json_t *row;
    json_array_foreach(rows, i, row) {
        if (display_mask_field(row, "nick", response) < 0 ||
            display_mask_field(row, "text", response) < 0)
            return -1;
    }
    return 0;
}

static int
display_timer_due(json_t *reply, uint64_t due)
{
    return due > snag_time_ms() && due <= SNAG_HISTORY_SAFE_INTEGER ?
        json_object_set_new(reply, "timer_due_ms", json_integer((json_int_t)due)) : 0;
}

static json_t *
display_reply(struct display_page *page, const char *id, const json_t *request)
{
    const json_t *room = page->source->room;
    if (room && ((page->room.candidate.position && !page->room.candidate.resolved) ||
        (!page->turn[0] && display_room_promote(page) < 0)))
        return NULL;
    const struct display_rows *window = &page->visible;
    json_t *rows = json_array();
    if (!rows) return NULL;
    for (size_t i = 0u; i < window->count; ++i) {
        if (json_array_extend(rows, window->groups[i].rows) < 0) {
            json_decref(rows);
            return NULL;
        }
    }
    json_int_t next = (json_int_t)(window->more ? window->groups[0].seq : 0u);
    if (room) {
        /* Schedules later in the cut can add masks after a row was buffered. */
        if (page->timers && display_room_mask(rows, &page->response) < 0) {
            json_decref(rows);
            return NULL;
        }
        return json_pack("{s:s,s:s,s:s,s:O,s:O,s:O,s:o,s:I,s:b}",
            "type", "irc_read", "status", "ok", "session", id,
            "instance", json_object_get(room, "instance"), "watermark",
            json_object_get(request, "watermark"), "route", json_object_get(room, "route"),
            "rows", rows, "next_before", next, "more", window->more);
    }
    size_t i;
    json_t *row;
    const char *final_id = NULL;
    const size_t budget = SNAG_HISTORY_PAGE_BYTES - SNAG_HISTORY_REQUEST_BYTES * 2u -
        SNAG_HISTORY_TIMING_REPLY_BYTES - SNAG_HISTORY_ACTIVITY_REPLY_BYTES;
    size_t spare = window->bytes < budget ? budget - window->bytes : 0u;
    json_array_foreach(rows, i, row) {
        /* A later schedule can add masks after a native plain row was buffered. */
        if (string_is(row, "source", "native_plain") &&
            display_mask_field(row, "text", &page->response) < 0) {
            json_decref(rows);
            return NULL;
        }
        history_budget_tool(row, &spare);
    }
    json_array_foreach(rows, i, row) {
        if (page->final_id[0] && string_is(row, "id", page->final_id)) {
            final_id = page->final_id;
            break;
        }
    }
    json_t *result = json_pack("{s:s,s:s,s:O,s:o,s:o,s:I,s:b,s:o}",
        "type", "protected_public_page", "session", id, "request", request, "page_watermark",
        protection_bound(&page->boundary), "rows", rows, "next_before", next, "more", window->more,
        "final_id", final_id ? json_string(final_id) : json_null());
    uint64_t due = page->timer_due_valid ? page->timers->timer_due_ms : 0u;
    if (result && ((page->timed && history_set_timing(result, &page->timing) < 0) ||
                   (page->sampled && history_set_activity(result, &page->activity) < 0) ||
                   display_timer_due(result, due) < 0)) {
        json_decref(result);
        return NULL;
    }
    return result;
}

struct display_newest {
    json_t *request, *projection;
    uint64_t due;
};

static void
display_newest_clear(struct display_newest *newest)
{
    json_decref(newest->request);
    json_decref(newest->projection);
    *newest = (struct display_newest){0};
}

static bool
display_newest_matches(const struct display_newest *newest, const json_t *request)
{
    if (!newest->request) return false;
    if (json_equal(newest->request, request)) return true;

    /* An exact v1 page already has the latest-turn timing. Keep that page
     * when optional session totals are the only new request. */
    if (!number_is(newest->request, "timing", 1u) || !number_is(request, "timing", 2u) ||
        json_object_size(newest->request) != json_object_size(request))
        return false;
    const char *key;
    const json_t *value;
    json_object_foreach((json_t *)request, key, value) {
        if (strcmp(key, "timing") && !json_equal(value, json_object_get(newest->request, key)))
            return false;
    }
    return true;
}

static json_t *
display_newest_reply(const struct display_newest *newest, const char *id, const json_t *request)
{
    json_t *result = json_pack("{s:s,s:s,s:O}", "type", "protected_public_page",
        "session", id, "request", request);
    if (result && (json_object_update(result, newest->projection) < 0 ||
        display_timer_due(result, newest->due) < 0)) {
        json_decref(result);
        return NULL;
    }
    return result;
}

static const char *
display_goal_field(const json_t *request)
{
    const char *field = snag_json_bounded_string(json_object_get(request, "goal_field"),
        sizeof("wait_for") - 1u);
    return snag_string_in(field, "blocker wait_for") ? field : NULL;
}

static bool
display_goal_selection(const json_t *selection)
{
    return snag_json_exact_keys(selection,
        "id goal_set_revision revision status parent replaced_by") && protected_id(selection, "id");
}

static bool
display_goal_fields_valid(const json_t *fields)
{
    size_t count = json_array_size(fields);
    if (!count || count > SNAG_HISTORY_GOAL_FIELDS) return false;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *entry = json_array_get(fields, i);
        const char *field = snag_json_bounded_string(json_object_get(entry, "goal_field"),
            sizeof("objective") - 1u);
        const json_t *selection = json_object_get(entry, "goal_objective");
        uint64_t set, revision;
        const char *status = snag_json_bounded_string(json_object_get(selection, "status"), 16u);
        if (!snag_json_exact_keys(entry, "goal_objective goal_field") ||
            !display_goal_selection(selection) ||
            snag_json_integer_u64(selection, "goal_set_revision", &set) < 0 || !set ||
            snag_json_integer_u64(selection, "revision", &revision) < 0 || !revision ||
            !snag_string_in(status, "active paused blocked completed cancelled replaced "
                "budget_limited usage_limited") ||
            (!json_is_null(json_object_get(selection, "parent")) &&
                !protected_id(selection, "parent")) ||
            (!json_is_null(json_object_get(selection, "replaced_by")) &&
                !protected_id(selection, "replaced_by")) ||
            !snag_string_in(field, "objective blocker wait_for"))
            return false;
        for (size_t j = 0u; j < i; ++j) {
            const json_t *earlier = json_array_get(fields, j);
            if (string_is(earlier, "goal_field", field) &&
                string_is(json_object_get(earlier, "goal_objective"), "id",
                    protected_id(selection, "id")))
                return false;
        }
    }
    return true;
}

static json_t *
display_goal_value(const struct display_page *page, const json_t *selection, const char *field)
{
    const char *selected_id = protected_id(selection, "id");
    const json_t *goal = snag_goal_find(page->goals, selected_id);
    if (!goal) return NULL;
    const char *parent = snag_json_string(goal, "parent");
    const char *replacement = snag_json_string(goal, "replaced_by");
    const char *status = replacement ? "replaced" :
        snag_goal_status_name(json_integer_value(json_object_get(goal, "status")));
    const char *limit = !strcmp(status, "paused") ?
        snag_goal_limit(snag_goal_account(page->goals, selected_id)) : NULL;
    json_t *observed = json_pack("{s:s,s:I,s:O,s:s,s:s?,s:s?}", "id", selected_id,
        "goal_set_revision", (json_int_t)page->goal_set_revision, "revision",
        json_object_get(goal, "revision"), "status", limit ? limit : status,
        "parent", parent && *parent ? parent : NULL, "replaced_by", replacement);
    bool matches = observed && json_equal(observed, selection);
    json_decref(observed);
    if (!matches) return NULL;
    if (field && strcmp(status, "blocked")) return NULL;

    uint64_t source_seq;
    if (snag_json_integer_u64(goal, field ? "blocker_seq" : "prompt_seq", &source_seq) < 0 ||
        !source_seq || source_seq > page->goal_set_revision)
        return NULL;
    const char *value;
    if (field && !strcmp(field, "wait_for")) {
        const json_t *waiting = json_object_get(goal, field);
        value = json_string_value(waiting);
        if (!value || strlen(value) != json_string_length(waiting)) return NULL;
        if (!*value || !strcmp(value, "unspecified (older goal record)"))
            value = NULL;
        else if (!snag_goal_wait_valid(value))
            return NULL;
    } else {
        value = snag_json_bounded_string(json_object_get(goal, field ? "blocker" : "prompt"),
            field ? SNAG_MAX_GOAL_BLOCKER : SNAG_MAX_GOAL_PROMPT);
        if (!value) return NULL;
    }
    if (value && !protected_chat_text(value, page->response.secrets, page->response.deadline))
        return NULL;
    return value ? json_string(value) : json_null();
}

static json_t *
display_goal_reply(const struct display_page *page, const char *id, const json_t *request,
    const char *field)
{
    const json_t *fields = json_object_get(request, "goal_fields");
    json_t *values;
    if (fields) {
        values = json_array();
        if (!values) return NULL;
        size_t i;
        const json_t *entry;
        json_array_foreach((json_t *)fields, i, entry) {
            const char *name = snag_json_string(entry, "goal_field");
            json_t *value = display_goal_value(page, json_object_get(entry, "goal_objective"),
                !strcmp(name, "objective") ? NULL : name);
            if (json_array_append_new(values, value) < 0) {
                json_decref(values);
                return NULL;
            }
        }
    } else {
        values = display_goal_value(page, json_object_get(request, "goal_objective"), field);
        if (!values) return NULL;
    }
    const char *type = fields ? "protected_goal_fields" :
        field ? "protected_goal_field" : "protected_goal_objective";
    return json_pack("{s:s,s:s,s:O,s:o,s:o}", "type", type, "session", id, "request", request,
        "page_watermark", protection_bound(&page->boundary),
        fields ? "values" : field ? "value" : "objective", values);
}

static int
display_failed_direct_request(struct display_page *page, const json_t *query)
{
    struct display_failed_direct *failure = &page->failed_direct;
    const struct display_source *source = page->source;
    const json_t *predecessor = json_object_get(query, "predecessor");
    failure->wire_sha = snag_json_string(query, "wire_sha256");
    failure->request_id = protected_id(query, "request_id");
    failure->instance = protected_id(query, "instance");
    bool bound = json_object_get(query, "request_id") || json_object_get(query, "instance");
    if (source->room || source->startup || page->before || page->timed || page->sampled ||
        !snag_json_exact_keys(query, bound ? "seq predecessor wire_sha256 request_id instance" :
            "seq predecessor wire_sha256") ||
        (bound && (!failure->request_id || !failure->instance)) ||
        !failure->wire_sha ||
        json_string_length(json_object_get(query, "wire_sha256")) != SNAG_SHA256_HEX_LEN ||
        !snag_hex_is_lower(failure->wire_sha, SNAG_SHA256_HEX_LEN) ||
        snag_json_integer_u64(query, "seq", &failure->input) < 0 ||
        failure->input <= source->initial || failure->input >= page->through ||
        json_string_length(json_object_get(predecessor, "sha256")) != SNAG_SHA256_HEX_LEN ||
        !read_watermark(predecessor, &failure->predecessor) ||
        failure->predecessor.next_seq != failure->input)
        return snag_errno(ENOTSUP);
    return 0;
}

static bool
display_input_settled(struct snag_store *store, const char *id,
    const struct protected_initial *identity, const struct snag_journal_cursor *watermark,
    const snag_file_info *stamp, struct forward_history *response, uint64_t *future_due)
{
    struct snag_session *state = malloc(sizeof(*state));
    if (!state) return false;
    snag_session_init(state);
    state->snapshot_read_only = true;
    state->history_cancel = forward_timed_out;
    state->history_cancel_opaque = response;
    bool settled = false;
    if (snag_store_open_session_directory(store, state, id, NULL, 0u) < 0) goto done;
    state->log_fd = snag_open_read_security_at(state->dir_fd, "journal.bin", false);
    if (!protected_source_matches(state, identity, stamp) || forward_timed_out(response) ||
        snag_store_load_binary_session(state, SNAG_TAIL_IGNORE, NULL, 0u) < 0)
        goto done;

    /* A retained writer checkpoints before an ordinary input at this limit. */
    settled = !strcmp(state->id, id) && state->log_end == watermark->offset &&
        state->next_seq == watermark->next_seq &&
        !strcmp(state->prev_sha256, watermark->prev_sha256) &&
        state->checkpoint_seq < state->next_seq &&
        state->next_seq - 1u - state->checkpoint_seq < 128u &&
        (future_due ? state->turn_count > 0u &&
                (state->timer_id[0] ? state->timer_due_ms <= INT64_MAX &&
                        state->timer_due_ms > snag_time_ms() :
                    !state->timer_due_ms && !json_object_size(state->timers)) :
            state->last_turn_failed && !state->timer_id[0] && !json_object_size(state->timers)) &&
        !state->retry_read_only && !state->policy_stopped &&
        !state->delete_requested && !state->active_turn && !state->pending_input &&
        !state->pending_log && !state->append_rollback_pending && !state->response_open &&
        !state->pending_controls && !state->started_controls && !state->pending_queue_count &&
        !state->pending_steering_count && !state->pending_call_count && !state->process_count &&
        !state->active_compact_id[0] && !state->cancel_requested &&
        !json_array_size(state->download_queue) &&
        !snag_ui_active_goal_count(state) && protected_source_matches(state, identity, stamp) &&
        !forward_timed_out(response);
    if (settled && future_due) *future_due = state->timer_due_ms;
done:
    snag_session_close(state);
    free(state);
    return settled;
}

static json_t *
display_failed_direct_reply(const struct display_page *page, const char *id, const json_t *request)
{
    const struct display_failed_direct *failure = &page->failed_direct;
    return json_pack("{s:s,s:s,s:O,s:o,s:s,s:I}", "type", "protected_failed_direct",
        "session", id, "request", request, "page_watermark", protection_bound(&page->boundary),
        "turn_id", failure->turn, "failed_seq", (json_int_t)failure->failed);
}

struct display_read {
    struct display_page page;
    struct snag_session view;
    struct snag_history_scan *scan;
    struct protected_initial identity;
    struct snag_journal_cursor watermark;
    json_t *request;
    uint64_t staged, checked, slice;
};

static void
display_read_close(struct display_read *read)
{
    if (!read) return;
    struct display_page *page = &read->page;
    json_decref(page->snapshot_input);
    json_decref(page->private_window.entries);
    json_decref(page->managed_window.entries);
    forward_clear(&page->response, FORWARD_OK);
    snag_secret_set_free(&page->masks);
    snag_protected_turn_close(&page->irc);
    snag_protected_turn_close(&page->failed_direct.proof);
    history_activity_clear(&page->activity);
    json_decref(page->corrections);
    json_decref(page->room.one_shot_seen);
    display_clear(&page->room.pending);
    display_clear(&page->visible);
    if (page->goals) {
        snag_session_close(page->goals);
        free(page->goals);
    }
    if (page->timers) {
        snag_session_close(page->timers);
        free(page->timers);
    }
    json_decref(read->request);
    snag_history_scan_close(read->scan);
    snag_session_close(&read->view);
    free(read);
}

static bool
display_slice_due(void *opaque)
{
    const struct display_read *read = opaque;
    return read->page.window_bytes >= SNAG_HISTORY_STAGE_BYTES ||
        snag_monotonic_ms() >= read->slice;
}

static uint64_t
display_room_checked(const struct display_read *read)
{
    const struct display_room_candidate *candidate = &read->page.room.candidate;
    return candidate->position && candidate->prefix.next_seq ? candidate->prefix.next_seq - 1u : 0u;
}

static int
display_room_scan(struct display_read *read)
{
    struct display_page *page = &read->page;
    const struct display_room_candidate *candidate = &page->room.candidate;
    size_t remaining = SNAG_HISTORY_STAGE_BYTES;
    for (;;) {
        if (candidate->position && !candidate->resolved) {
            int rc = display_room_resolve(page, &remaining);
            if (rc) return rc;
        }

        int rc = snag_history_scan_records_budgeted(read->scan, SNAG_HISTORY_STAGE_BYTES,
            &remaining, display_record, page, &read->checked);
        if (rc < 0) return rc;
        if (forward_timed_out(&page->response)) return snag_errno(ETIMEDOUT);
        if (!candidate->position || candidate->resolved) return rc;
        if (!remaining || display_slice_due(read)) return 1;
    }
}

static int
read_display(struct snag_store *store, const char *id, const struct display_source *source,
    json_t *request, struct display_newest *newest, struct display_read **retained)
{
    struct display_read *read = *retained;
    bool resuming = read != NULL;
    if (resuming && !json_equal(read->request, request)) {
        display_read_close(read);
        *retained = NULL;
        display_newest_clear(newest);
        int written = protected_hold("contradiction");
        return written ? written : source->private_window.count || source->managed_window.count;
    }
    if (!read) {
        read = calloc(1u, sizeof(*read));
        if (!read) {
            display_newest_clear(newest);
            return -1;
        }
        snag_session_init(&read->view);
    }
    *retained = NULL;

    const char *literals[2] = {source->gateway.value, source->login.credential.value};
    const struct snag_secret_set baseline = {.values = literals,
        .wire = {.values = literals, .count = strcmp(literals[0], literals[1]) ? 2u : 1u}};
    struct display_page *page = &read->page;
    uint64_t now = snag_monotonic_ms();
    page->response.deadline = now + SNAG_FORWARD_TIMEOUT_MS;
    page->window_bytes = 0u;
    read->slice = now + SNAG_HISTORY_SLICE_MS;
    page->response.secrets = page->masks.values ? &page->masks.wire : &baseline.wire;
    struct snag_binary_identity binary;
    struct snag_buf reply = {.max = SNAG_HISTORY_PAGE_BYTES};
    json_t *result = NULL;
    bool remember = false, progressed = false;
    const char *hold = "contradiction";
    bool transfer = number_is(request, "snapshot", 3u);
    struct role_snapshot snapshot = {0};
    snag_file_info stamp;
    const char *input_sha = snag_json_string(request, "input_sha256");
    const json_t *objective = json_object_get(request, "goal_objective");
    const json_t *goal_fields = json_object_get(request, "goal_fields");
    bool goal = objective || goal_fields;
    const char *goal_field = display_goal_field(request);
    const json_t *failure = json_object_get(request, "failed_direct");
    bool future_timer = json_object_get(request, "future_timer") != NULL;
    bool timer_wakes = json_object_get(request, "timer_wakes") != NULL;
    uint64_t future_due = 0u;
    const snag_file_info *source_stamp = transfer || failure || future_timer ? &stamp : NULL;
    bool stepped = source->read_steps && !transfer && !failure && !future_timer;
    bool windowed = source->private_window.count || source->managed_window.count;
    bool private = source->private_inputs || source->private_window.count;
    bool managed = source->managed_plain || source->managed_window.count;
    uint64_t old_staged = read->staged, old_checked = read->checked;
    uint64_t old_room_checked = display_room_checked(read);
    int rc;
    if (resuming) {
        if (!protected_source_matches(&read->view, &read->identity, NULL) ||
            snag_history_scan_recheck(read->scan, &read->watermark) < 0 ||
            !display_sources_current(source))
            goto done;
        goto advance;
    }
    page->source = source;
    page->timed = json_object_get(request, "timing") != NULL;
    page->collect_totals = number_is(request, "timing", 2u);
    page->sampled = json_object_get(request, "activity") != NULL;
    if (source->room && !stepped) {
        page->room.one_shot_seen = json_object();
        if (!page->room.one_shot_seen) goto done;
    }
    snag_sha256_init(&page->inputs);
    read->view.history_cancel = forward_timed_out;
    read->view.history_cancel_opaque = &page->response;
    if ((windowed && !stepped) ||
        (page->collect_totals && (transfer || failure || future_timer || goal)) ||
        (json_object_get(request, "goal_field") && (!goal_field || !objective || transfer)) ||
        (goal_fields && (!stepped || objective || !display_goal_fields_valid(goal_fields))))
        goto done;
    if (managed && (transfer || failure || (!timer_wakes && !future_timer)))
        goto done;
    if (transfer) {
        const json_t *startup = json_object_get(request, "startup");
        if (failure || source->room || private ||
            !snapshot_request(request, true, &read->identity, &read->watermark) ||
            (source->startup ?
                !json_equal(startup, source->startup) ||
                    source->witness.next_seq > read->watermark.next_seq ||
                    source->witness.offset > read->watermark.offset :
                startup || read->identity.seq != source->initial) ||
            !input_sha || json_string_length(json_object_get(request, "input_sha256")) !=
                SNAG_SHA256_HEX_LEN || !snag_hex_is_lower(input_sha, SNAG_SHA256_HEX_LEN) ||
            !snapshot_source_before(store, id, &read->identity, read->watermark.offset, &stamp))
            goto done;
        snapshot.rows = json_array();
        if (!snapshot.rows) goto done;
        page->snapshot = &snapshot;
        page->snapshot_initial_id = read->identity.request;
        page->through = read->watermark.next_seq - 1u;
    } else if (!snag_json_arg_keys(request,
            "watermark directory journal through before input_sha256",
            "timing activity goal_objective goal_field goal_fields failed_direct "
            "future_timer timer_wakes",
            NULL, 0u) ||
        (page->timed && !page->collect_totals && !number_is(request, "timing", 1u)) ||
        (page->sampled && !number_is(request, "activity", 1u)) ||
        (source->room && (page->timed || page->sampled)) ||
        !input_sha || !snag_hex_is_lower(input_sha, SNAG_SHA256_HEX_LEN) ||
        (stepped && json_string_length(json_object_get(request, "input_sha256")) !=
            SNAG_SHA256_HEX_LEN) ||
        !read_watermark(json_object_get(request, "watermark"), &read->watermark) ||
        !read_protected_file(json_object_get(request, "directory"), &read->identity.directory) ||
        !read_protected_file(json_object_get(request, "journal"), &read->identity.journal) ||
        snag_json_integer_u64(request, "through", &page->through) < 0 ||
        snag_json_integer_u64(request, "before", &page->before) < 0 ||
        (source->startup ? page->through < source->witness.next_seq - 1u ||
            source->witness.offset > read->watermark.offset : page->through < source->initial) ||
        page->through >= read->watermark.next_seq ||
        ((page->timed || page->sampled) && page->before) || page->before > page->through ||
        ((!page->before || source->room) && page->through + 1u != read->watermark.next_seq) ||
        (goal && (page->before || page->timed || page->sampled || source->room ||
            source->startup || private)) ||
        (objective && !display_goal_selection(objective)))
        goto done;
    if (failure && (goal ||
        json_string_length(json_object_get(request, "input_sha256")) != SNAG_SHA256_HEX_LEN ||
        json_string_length(json_object_get(json_object_get(request, "watermark"), "sha256")) !=
            SNAG_SHA256_HEX_LEN ||
        display_failed_direct_request(page, failure) < 0 ||
        !snapshot_source_before(store, id, &read->identity, read->watermark.offset, &stamp)))
        goto done;
    if ((timer_wakes || future_timer) && (transfer || source->startup ||
        failure || (timer_wakes && !number_is(request, "timer_wakes", 1u)) ||
        (future_timer && (goal || timer_wakes || source->room ||
            !number_is(request, "future_timer", 1u) ||
            page->before || page->timed || page->sampled ||
            json_string_length(json_object_get(request, "input_sha256")) != SNAG_SHA256_HEX_LEN ||
            json_string_length(json_object_get(json_object_get(request, "watermark"), "sha256")) !=
                SNAG_SHA256_HEX_LEN ||
            !snapshot_source_before(store, id, &read->identity, read->watermark.offset, &stamp)))))
        goto done;
    if (windowed) {
        read->request = json_incref(request);
        page->window_request = read->request;
        page->session = id;
        page->window_through = read->watermark.next_seq - 1u;
        uint64_t available = page->window_through - source->initial;
        if (source->private_window.count > available ||
            source->managed_window.count > available - source->private_window.count)
            goto done;
        snag_sha256_init(&page->private_window.digest);
        snag_sha256_init(&page->managed_window.digest);
    }
    page->timer_due_valid = source->timer_due && page->timed && (timer_wakes || source->startup);
    if (timer_wakes || future_timer || page->timer_due_valid) {
        page->timers = malloc(sizeof(*page->timers));
        if (!page->timers) goto done;
        snag_session_init(page->timers);
        page->timers->strings = json_object();
        if (!page->timers->strings) goto done;
    }
    if (private || timer_wakes || future_timer) {
        if (snag_secret_set_limit(&page->masks, SNAG_WIRE_BODY_MAX) < 0 ||
            snag_secret_set_merge_until(&page->masks, &baseline, page->response.deadline,
                NULL, 0u) < 0)
            goto done;
        page->response.secrets = &page->masks.wire;
    }
    read->scan = snag_history_scan_open(store, &read->view, id, &binary);
    page->scan = read->scan;
    if (!read->scan || !protected_source_matches(&read->view, &read->identity, source_stamp) ||
        (transfer && (binary.required_read & SNAG_BINARY_FEATURE_FORK))) goto done;
    if (failure) {
        page->failed_direct.session = id;
        page->failed_direct.created_ms = binary.created_ms;
    }
    if (goal) {
        if (!(binary.required_read & SNAG_BINARY_FEATURE_GOAL_WORK)) goto done;
        snag_history_scan_compare_index(read->scan);
        page->goals = malloc(sizeof(*page->goals));
        if (!page->goals) goto done;
        snag_session_init(page->goals);
        memcpy(page->goals->id, id, sizeof(page->goals->id));
        page->goals->goal_work_enabled = true;
        page->goals->strings = json_object();
        if (!page->goals->strings) goto done;
    } else if (!transfer && !failure && !future_timer &&
        (!page->sampled || page->timed)) {
        snag_history_scan_compare_index(read->scan);
    }
    if (source->startup && !source->room && !transfer && !goal && !failure) {
        page->peer_scan = read->scan;
    }
    if (stepped) {
        if (snag_history_scan_recheck(read->scan, &read->watermark) < 0) goto done;
        snag_history_scan_set_yield(read->scan, display_slice_due, read);
    }

advance:
    do {
        rc = snag_history_scan_stage(read->scan, &read->watermark, SNAG_HISTORY_STAGE_BYTES,
            &read->staged);
    } while (!stepped && rc > 0 && !forward_timed_out(&page->response));
    bool can_remember = !windowed && !source->startup && !source->room && !transfer &&
        !goal && !failure && !future_timer && !page->before;
    bool proved_newest = !rc && can_remember && snag_history_scan_index_verified(read->scan);
    bool matching = can_remember && display_newest_matches(newest, request);
    if (proved_newest && matching) {
        result = display_newest_reply(newest, id, request);
        goto publish;
    }
    /* A matching page can wait for staging to prove the whole cut. Once we
     * need to reduce records, only the new walk can supply the projection. */
    if (rc <= 0 || !matching) display_newest_clear(newest);
    if (!rc && stepped && read->staged > old_staged && display_slice_due(read)) {
        rc = 1;
    } else if (!rc && stepped && source->room) {
        rc = display_room_scan(read);
    } else if (!rc) do {
        rc = snag_history_scan_records(read->scan, SNAG_HISTORY_STAGE_BYTES, display_record, page,
            &read->checked);
    } while (!stepped && rc > 0 && !forward_timed_out(&page->response));
    if (stepped && rc > 0) {
        if (forward_timed_out(&page->response)) {
            hold = "limit";
            goto done;
        }
        uint64_t room_checked = display_room_checked(read);
        if (read->staged > read->watermark.next_seq - 1u || read->checked > read->staged ||
            read->staged < old_staged || read->checked < old_checked ||
            (room_checked && (read->staged != read->watermark.next_seq - 1u ||
                read->checked != page->room.candidate.position || room_checked >= read->checked)) ||
            (read->staged == old_staged && read->checked == old_checked &&
                room_checked <= old_room_checked))
            goto done;
        result = json_pack("{s:s,s:s,s:O,s:I,s:I,s:[]}", "type", "protected_progress",
            "session", id, "request", request, "staged", (json_int_t)read->staged,
            "checked", (json_int_t)read->checked, "rows");
        if (room_checked && json_object_set_new(result, "room_checked",
                json_integer((json_int_t)room_checked)) < 0)
            goto done;
        progressed = true;
        goto publish;
    }
    if (rc < 0 && windowed && errno == EBADMSG) goto done;
    char actual_inputs[SNAG_SHA256_HEX_LEN + 1u];
    snag_sha256_final_hex(&page->inputs, actual_inputs);
    if (rc || !page->gateway_proved ||
        !(source->startup ? page->witness_verified : page->input_seen) ||
        (source->room && (!page->room.endpoint_seen ||
            (!page->summary[0] && !(timer_wakes && page->room.timer_schedule_seen)))) ||
        !display_window_complete(&page->private_window, &source->private_window,
            source->private_inputs, page->next_private_input) ||
        !display_window_complete(&page->managed_window, &source->managed_window,
            source->managed_plain, page->next_managed_plain) ||
        strcmp(input_sha, actual_inputs) || page->boundary.next_seq != page->through + 1u ||
        (page->timers && page->timers->pending_input)) {
        hold = forward_timed_out(&page->response) ? "limit" : "unsupported";
        goto done;
    }
    if (transfer) {
        if (page->turn[0] || page->response.response_id[0] || page->input ||
            page->compact[0] || !page->room.compacted_inside ||
            (source->startup && page->irc.irc_sources.len) ||
            !snapshot_settled(store, id, &read->identity, &read->watermark, &stamp,
                forward_timed_out, &page->response))
            goto done;
        if (role_snapshot_reply(&snapshot, id, request, &reply) == 0 &&
            protected_source_matches(&read->view, &read->identity, &stamp) &&
            snag_history_scan_check(read->scan, read->watermark.offset) == 0 &&
            display_sources_current(source) && !forward_timed_out(&page->response))
            hold = NULL;
        goto done;
    }
    if ((failure && (!page->failed_direct.failed ||
            (page->failed_direct.request_id && !page->failed_direct.receipt_matched))) ||
        ((failure || future_timer) &&
            !display_input_settled(store, id, &read->identity, &read->watermark, &stamp,
                &page->response, future_timer ? &future_due : NULL))) {
        hold = forward_timed_out(&page->response) ? "limit" : "contradiction";
        goto done;
    }
    result = future_timer ?
        json_pack("{s:s,s:s,s:O,s:o,s:I}", "type", "protected_future_timer",
            "session", id, "request", request, "page_watermark", protection_bound(&page->boundary),
            "due_ms", (json_int_t)future_due) :
        failure ? display_failed_direct_reply(page, id, request) :
        goal ? display_goal_reply(page, id, request, goal_field) :
        display_reply(page, id, request);
    if (result && page->collect_totals) history_set_totals(result, &page->totals);
    remember = proved_newest && page->turn_started && !page->turn[0] &&
        !page->response.response_id[0] && !page->input && !page->compact[0] && !page->irc.input;
publish:
    if (result && history_page_json(result, &reply) == 0 &&
        protected_source_matches(&read->view, &read->identity, source_stamp) &&
        (stepped ? snag_history_scan_recheck(read->scan, &read->watermark) :
            snag_history_scan_check(read->scan, read->watermark.offset)) == 0 &&
        display_sources_current(source) &&
        !forward_timed_out(&page->response) && (!future_due || future_due > snag_time_ms())) {
        hold = NULL;
        if (remember) {
            /* Keep only bounded, already masked page fields. Rebuild the envelope
             * and decide whether the verified timer is still due on every reply. */
            (void)json_object_del(result, "type");
            (void)json_object_del(result, "session");
            (void)json_object_del(result, "request");
            (void)json_object_del(result, "timer_due_ms");
            newest->request = json_incref(request);
            newest->projection = json_incref(result);
            newest->due = page->timer_due_valid ? page->timers->timer_due_ms : 0u;
        }
    }
done:
    if (hold) display_newest_clear(newest);
    json_decref(result);
    if (hold && ((transfer && errno == E2BIG) ||
        ((transfer || stepped) && forward_timed_out(&page->response))))
        hold = "limit";
    json_decref(snapshot.rows);
    if (!hold && progressed) {
        if (!read->request) read->request = json_incref(request);
        page->response.secrets = NULL; /* The baseline is local to the exchange. */
        *retained = read;
    } else {
        display_read_close(read);
    }
    int written = hold ? protected_hold(hold) : write_reply(&reply);
    snag_buf_free(&reply);
    return written ? written : hold && windowed;
}

static int
run_display(struct snag_store *store, const char *dotdir, const char *id)
{
    char line[SNAG_HISTORY_SETUP_BYTES];
    size_t length;
    struct display_source source = {.auth.fd = -1};
    struct display_newest newest = {0};
    struct display_read *retained = NULL;
    snag_config_init(&source.config);
    json_t *setup = read_line(line, sizeof(line), &length) == 1 ?
        json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL) : NULL;
    snag_secret_clear(line, sizeof(line));
    int rc;
    if (!setup || !display_source_open(&source, setup, dotdir)) {
        rc = send_error("unavailable");
        goto done;
    }
    const char *features = source.startup ? "" : ",\"timer_wakes\":1";
    int n = snprintf(line, sizeof(line),
        "{\"type\":\"display_ready\",\"session\":\"%s\"%s%s%s}\n", id, features,
        source.timer_due ? ",\"timer_due\":1" : "", source.read_steps ? ",\"read_steps\":1" : "");
    rc = n < 0 ? -1 : snag_write_full(STDOUT_FILENO, line, (size_t)n);
    while (!rc) {
        int framed = read_line(line, source.read_steps ? SNAG_HISTORY_GOAL_FIELDS_REQUEST_BYTES :
            SNAG_HISTORY_FAILED_DIRECT_REQUEST_BYTES, &length);
        if (framed <= 0) {
            rc = framed ? send_error("invalid") : 0;
            break;
        }
        json_t *request = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
        size_t maximum = json_object_get(request, "failed_direct") ?
            SNAG_HISTORY_FAILED_DIRECT_REQUEST_BYTES :
            number_is(request, "snapshot", 3u) ?
            SNAG_HISTORY_FORK_REQUEST_BYTES : SNAG_HISTORY_REQUEST_BYTES;
        if (number_is(request, "timing", 1u) || number_is(request, "timing", 2u))
            maximum += SNAG_HISTORY_TIMING_REQUEST_BYTES;
        if (number_is(request, "activity", 1u)) maximum += SNAG_HISTORY_ACTIVITY_REQUEST_BYTES;
        if (number_is(request, "timer_wakes", 1u))
            maximum += SNAG_HISTORY_TIMER_WAKES_REQUEST_BYTES;
        if (json_object_get(request, "goal_objective")) {
            maximum += SNAG_HISTORY_OBJECTIVE_REQUEST_BYTES;
            const char *field = display_goal_field(request);
            if (field) maximum += sizeof(",\"goal_field\":\"\"") - 1u + strlen(field);
        }
        if (source.read_steps && json_object_get(request, "goal_fields")) {
            maximum = SNAG_HISTORY_GOAL_FIELDS_REQUEST_BYTES;
        } else if (maximum > SNAG_HISTORY_FAILED_DIRECT_REQUEST_BYTES) {
            maximum = SNAG_HISTORY_FAILED_DIRECT_REQUEST_BYTES;
        }
        if (request && length < maximum) {
            rc = read_display(store, id, &source, request, &newest, &retained);
        } else {
            display_read_close(retained);
            retained = NULL;
            display_newest_clear(&newest);
            rc = send_error("invalid");
        }
        json_decref(request);
    }
done:
    display_read_close(retained);
    display_newest_clear(&newest);
    json_decref(setup);
    snag_auth_clear(&source.login);
    snag_credential_clear(&source.gateway);
    snag_config_free(&source.config);
    if (source.auth.fd >= 0) (void)close(source.auth.fd);
    return rc;
}
#endif

int
snag_history_helper_main(int argc, char **argv)
{
    if (argc != 3 || !snag_hex_is_lower(argv[1], SNAG_ID_HEX_LEN) ||
        !snag_string_in(argv[2], "live stopped forward protected earlier"
#ifdef __linux__
                               " display"
#endif
            )) {
        (void)send_error("invalid");
        return 2;
    }
    struct snag_store store;
    char error[128];
    snag_store_init(&store);
    if (snag_store_open_history(&store, argv[0], error, sizeof(error)) < 0) {
        (void)send_error(page_error(errno));
        return 1;
    }
    int rc = !strcmp(argv[2], "protected") ? run_protected(&store, argv[1]) :
        !strcmp(argv[2], "earlier") ? run_protected_earlier(&store, argv[1]) :
#ifdef __linux__
        !strcmp(argv[2], "display") ? run_display(&store, argv[0], argv[1]) :
#endif
        run_helper(&store, argv[1], argv[2]);
    snag_store_close(&store);
    return rc < 0 ? 1 : 0;
}
