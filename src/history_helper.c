/* SPDX-License-Identifier: GPL-2.0-only */
#include "history_helper.h"
#include "base.h"
#include "json.h"
#include "store.h"
#include "vm_reader.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SNAG_HISTORY_SETUP_BYTES (32u * 1024u)
#define SNAG_HISTORY_REDACTIONS 32u
#define SNAG_HISTORY_REQUEST_BYTES 512u
#define SNAG_HISTORY_PAGE_BYTES (512u * 1024u)
#define SNAG_HISTORY_ROWS 100u
/* Leave room for several large previews, even with JSON escaping. */
#define SNAG_HISTORY_TEXT_BYTES (16u * 1024u)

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

static struct snag_vm_reader *
open_reader(struct snag_store *store)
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
    const char *values[SNAG_HISTORY_REDACTIONS];
    size_t count = json_array_size(list);
    struct snag_vm_reader *reader = NULL;
    if (json_object_size(setup) != 1u || !json_is_array(list) || count > SNAG_HISTORY_REDACTIONS)
        goto invalid;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *value = json_array_get(list, i);
        size_t bytes = json_string_length(value);
        values[i] = json_string_value(value);
        if (!values[i] || !bytes || bytes > SNAG_WIRE_SECRET_MAX ||
            strlen(values[i]) != bytes) goto invalid;
    }
    struct snag_wire_secrets secrets = {.values = values, .count = count};
    char error[128];
    reader = snag_vm_reader_open(store, &secrets, error, sizeof(error));
    goto out;
invalid:
    errno = EINVAL;
out:
    json_decref(setup);
    return reader;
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

static const char *
page_error(int code)
{
    if (code == E2BIG || code == EOVERFLOW || code == ETIMEDOUT) return "limit";
    if (code == ESTALE || code == EINVAL || code == EBADMSG || code == ENOENT)
        return "reset";
    return "unavailable";
}

static int
plain_preview(struct snag_buf *text, const char *input)
{
    static const char omitted[] = "\n[preview truncated]";
    size_t n = strlen(input);
    for (size_t i = 0u; i < n;) {
        uint32_t ch;
        size_t bytes = snag_utf8_decode((const unsigned char *)input + i, n - i, &ch);
        if (!bytes) return snag_errno(EINVAL);
        if (text->len + bytes > SNAG_HISTORY_TEXT_BYTES - sizeof(omitted) + 1u)
            return snag_buf_append(text, omitted, sizeof(omitted) - 1u);
        /* Replace terminal controls before projecting them into plain text. */
        if ((ch < 32u && ch != '\n' && ch != '\r' && ch != '\t') ||
            (ch >= 127u && ch <= 159u)) {
            if (snag_buf_putc(text, '?') < 0) return -1;
        } else if (snag_buf_append(text, input + i, bytes) < 0) {
            return -1;
        }
        i += bytes;
    }
    return 0;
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

    struct snag_buf preview = {.max = SNAG_HISTORY_TEXT_BYTES};
    int rc = plain_preview(&preview, text);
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

int
snag_history_helper_main(int argc, char **argv)
{
    if (argc != 3 || !snag_hex_is_lower(argv[1], SNAG_ID_HEX_LEN) ||
        !snag_string_in(argv[2], "live stopped")) {
        (void)send_error("invalid");
        return 2;
    }
    struct history_helper helper = {.id = argv[1], .live = !strcmp(argv[2], "live"),
        .cached = {.max = SNAG_HISTORY_PAGE_BYTES}};
    struct snag_store store;
    char error[128];
    snag_store_init(&store);
    if (snag_store_open_history(&store, argv[0], error, sizeof(error)) < 0) {
        (void)send_error(page_error(errno));
        return 1;
    }
    helper.reader = open_reader(&store);
    int rc = -1;
    if (helper.reader) {
        char ready[80];
        int n = snprintf(ready, sizeof(ready),
            "{\"type\":\"ready\",\"session\":\"%s\"}\n", helper.id);
        if (n > 0 && (size_t)n < sizeof(ready))
            rc = snag_write_full(STDOUT_FILENO, ready, (size_t)n);
        while (!rc) {
            char line[SNAG_HISTORY_REQUEST_BYTES];
            size_t length;
            int framed = read_line(line, sizeof(line), &length);
            if (framed <= 0) {
                if (framed < 0) rc = send_error("invalid");
                break;
            }
            json_t *request = json_loadb(line, length, JSON_REJECT_DUPLICATES, NULL);
            int page = read_page(&helper, request);
            json_decref(request);
            if (page <= 0) {
                rc = page;
                break;
            }
        }
    } else {
        (void)send_error(errno == EINVAL ? "invalid" : "unavailable");
    }
    snag_vm_reader_close(helper.reader);
    snag_buf_free(&helper.cached);
    snag_store_close(&store);
    return rc < 0 ? 1 : 0;
}
