/* SPDX-License-Identifier: GPL-2.0-only */
#include "stop_evidence.h"

#ifndef _WIN32
#include "base.h"
#include "fs.h"
#include "json.h"
#include "store.h"
#include "store_binary.h"
#include "store_binary_event.h"
#include "store_binary_legacy.h"
#include "store_internal.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#define SNAG_STOP_FRAME_BYTES 2048u
#define SNAG_STOP_PREFIX_BYTES (32u * 1024u * 1024u)
#define SNAG_STOP_INTERVAL_BYTES (4u * 1024u * 1024u)
#define SNAG_STOP_INTERVAL_RECORDS 100u
#define SNAG_STOP_TIMEOUT_MS 5000u

struct file_identity {
    uint64_t device;
    uint64_t inode;
};

struct stop_request {
    struct file_identity directory;
    struct file_identity journal;
    struct snag_journal_cursor from;
    struct snag_journal_cursor through;
    const char *turn;
    bool settled_chain;
};

struct stop_terminal {
    enum snag_binary_kind kind;
    uint64_t sequence;
    const char *origin;
    const char *reason;
};

struct stop_scan {
    const char *target;
    char active[SNAG_ID_HEX_LEN + 1u];
    struct stop_terminal terminal;
    uint64_t deadline;
};

static bool
stop_expired(void *opaque)
{
    const struct stop_scan *scan = opaque;
    return snag_monotonic_ms() >= scan->deadline;
}

static json_t *
read_request(const struct stop_scan *scan, const char **error)
{
    char bytes[SNAG_STOP_FRAME_BYTES + 1u];
    size_t used = 0u;
    *error = "unsupported";
    for (;;) {
        uint64_t now = snag_monotonic_ms();
        if (now >= scan->deadline) break;
        struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
        int ready = poll(&input, 1, (int)(scan->deadline - now));
        if (!ready) break;
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || !(input.revents & (POLLIN | POLLHUP))) return NULL;
        ssize_t got = read(STDIN_FILENO, bytes + used, sizeof(bytes) - used);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return NULL;
        if (!got) return json_loadb(bytes, used, JSON_REJECT_DUPLICATES, NULL);
        used += (size_t)got;
        if (used > SNAG_STOP_FRAME_BYTES) break;
    }
    *error = "limit";
    return NULL;
}

static bool
read_identity(const json_t *value, struct file_identity *id)
{
    return snag_json_exact_keys(value, "device inode") &&
        snag_json_integer_u64(value, "device", &id->device) == 0 &&
        snag_json_integer_u64(value, "inode", &id->inode) == 0 && id->inode;
}

static bool
read_bound(const json_t *value, struct snag_journal_cursor *bound)
{
    const char *sha = snag_json_bounded_string(json_object_get(value, "sha256"),
        SNAG_SHA256_HEX_LEN);
    uint64_t seq, end;
    if (!snag_json_exact_keys(value, "seq end sha256") ||
        !sha || !snag_hex_is_lower(sha, SNAG_SHA256_HEX_LEN) ||
        snag_json_integer_u64(value, "seq", &seq) < 0 || !seq || seq > INT64_MAX ||
        snag_json_integer_u64(value, "end", &end) < 0 || !end || end > INT64_MAX) {
        return false;
    }
    *bound = (struct snag_journal_cursor){.offset = (int64_t)end, .next_seq = seq + 1u};
    memcpy(bound->prev_sha256, sha, sizeof(bound->prev_sha256));
    return true;
}

static bool
same_bound(const struct snag_journal_cursor *a, const struct snag_journal_cursor *b)
{
    return a->offset == b->offset && a->next_seq == b->next_seq &&
        !strcmp(a->prev_sha256, b->prev_sha256);
}

static const char *
parse_request(const json_t *value, struct stop_request *request)
{
    const json_t *turn = json_object_get(value, "turn_id");
    const char *keys = "directory journal from through";
    if (json_object_get(value, "settled_chain")) {
        uint64_t version;
        if (turn || snag_json_integer_u64(value, "settled_chain", &version) < 0 || version != 1u)
            return "unsupported";
        request->settled_chain = true;
        keys = "directory journal from through settled_chain";
    } else if (turn) {
        keys = "directory journal from through turn_id";
    }
    if (!snag_json_exact_keys(value, keys) ||
        !read_identity(json_object_get(value, "directory"), &request->directory) ||
        !read_identity(json_object_get(value, "journal"), &request->journal) ||
        !read_bound(json_object_get(value, "from"), &request->from) ||
        !read_bound(json_object_get(value, "through"), &request->through)) {
        return "unsupported";
    }
    if (turn) {
        request->turn = snag_json_bounded_string(turn, SNAG_ID_HEX_LEN);
        if (!request->turn || !snag_hex_is_lower(request->turn, SNAG_ID_HEX_LEN))
            return "unsupported";
    }
    const struct snag_journal_cursor *from = &request->from, *through = &request->through;
    if (!same_bound(from, through) &&
        (through->offset <= from->offset || through->next_seq <= from->next_seq)) {
        return "invalid_chain";
    }
    if (!request->settled_chain &&
        (from->offset > SNAG_STOP_PREFIX_BYTES ||
         through->offset - from->offset > SNAG_STOP_INTERVAL_BYTES ||
         through->next_seq - from->next_seq > SNAG_STOP_INTERVAL_RECORDS)) return "limit";
    return NULL;
}

static bool
matches_identity(const snag_file_info *info, const struct file_identity *expected)
{
    return (uint64_t)info->st_dev == expected->device && (uint64_t)info->st_ino == expected->inode;
}

static bool
source_matches(const struct snag_session *session, const struct stop_request *request,
    bool *native)
{
    snag_file_info dir, path, journal;
    if (session->dir_fd < 0 || session->log_fd < 0 || !session->dir_path ||
        snag_fstat(session->dir_fd, &dir) < 0 || !S_ISDIR(dir.st_mode) ||
        !matches_identity(&dir, &request->directory) ||
        snag_lstat(session->dir_path, &path) < 0 || !S_ISDIR(path.st_mode) ||
        !matches_identity(&path, &request->directory) ||
        snag_fstat(session->log_fd, &journal) < 0 || !S_ISREG(journal.st_mode) ||
        !matches_identity(&journal, &request->journal) ||
        snag_store_verify_private_fd(session->dir_fd, true, "session", NULL, 0u) < 0 ||
        snag_store_verify_private_fd(session->log_fd, false, "journal", NULL, 0u) < 0) {
        return false;
    }
    *native = snag_lstat_at(session->dir_fd, "journal.bin", &path) == 0;
    if (!*native && (errno != ENOENT ||
                        snag_lstat_at(session->dir_fd, "events.jsonl", &path) < 0)) {
        return false;
    }
    return S_ISREG(path.st_mode) && matches_identity(&path, &request->journal) &&
        journal.st_size >= request->through.offset;
}

static int
scan_turn(struct stop_scan *scan, const struct snag_binary_record *record, uint64_t seq)
{
    bool start = record->kind == SNAG_BINARY_TURN_STARTED;
    if (!start &&
        (record->kind < SNAG_BINARY_TURN_COMPLETED || record->kind > SNAG_BINARY_TURN_FAILED)) {
        return 0;
    }
    struct snag_binary_event event;
    if (snag_binary_event_decode(record, &event) != 0) return snag_errno(EINVAL);

    const unsigned char *id;
    const char *origin = "", *reason = "";
    switch (event.kind) {
    case SNAG_BINARY_TURN_STARTED:
        id = event.data.started.id;
        break;
    case SNAG_BINARY_TURN_COMPLETED:
        id = event.data.completed.turn;
        break;
    case SNAG_BINARY_TURN_COMPLETED_SILENT:
        id = event.data.silent.turn;
        break;
    case SNAG_BINARY_TURN_INTERRUPTED: {
        static const char *const origins[] = {NULL, "user", "recovery", "output"};
        static const char *const reasons[] = {
            NULL, "cancelled", "process_lost", "output_lost", "session_recovered"};
        unsigned int o = event.data.interrupted.origin, r = event.data.interrupted.reason;
        if (!o || o >= sizeof(origins) / sizeof(*origins) ||
            !r || r >= sizeof(reasons) / sizeof(*reasons)) return snag_errno(ENOTSUP);
        id = event.data.interrupted.turn;
        origin = origins[o];
        reason = reasons[r];
        break;
    }
    case SNAG_BINARY_TURN_FAILED:
        id = event.data.failed.turn;
        break;
    default:
        return snag_errno(ENOTSUP);
    }

    static const char hex[] = "0123456789abcdef";
    char turn[SNAG_ID_HEX_LEN + 1u];
    for (size_t i = 0; i < SNAG_ID_HEX_LEN / 2u; ++i) {
        turn[2u * i] = hex[id[i] >> 4u];
        turn[2u * i + 1u] = hex[id[i] & 15u];
    }
    turn[SNAG_ID_HEX_LEN] = '\0';
    bool target = !strcmp(turn, scan->target);
    if (start) {
        if (scan->active[0] || target) return snag_errno(EINVAL);
        memcpy(scan->active, turn, sizeof(scan->active));
    } else {
        if (strcmp(turn, scan->active)) return snag_errno(EINVAL);
        if (target) scan->terminal = (struct stop_terminal){event.kind, seq, origin, reason};
        scan->active[0] = '\0';
    }
    return 0;
}

static int
scan_binary(struct snag_session *session, struct stop_scan *scan, struct snag_binary_anchor at,
    const struct snag_binary_anchor *through)
{
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    int rc = -1;
    while (at.end < through->end) {
        if (stop_expired(scan)) goto done;
        struct snag_binary_batch batch;
        struct snag_binary_anchor next;
        if (snag_binary_batch_read(session->log_fd, through->end, &at, &scratch, &batch, &next))
            goto invalid;
        size_t position = SNAG_BINARY_BATCH_HEADER_SIZE;
        struct snag_binary_record record;
        uint64_t sequence;
        int step;
        while ((step = snag_binary_record_next(&batch, &position, &record, &sequence)) == 0) {
            if (stop_expired(scan)) goto done;
            if (record.kind >= 0x8000u && record.flags == SNAG_BINARY_RECORD_OPTIONAL) continue;
            if (record.flags ||
                record.version > snag_binary_event_version((enum snag_binary_kind)record.kind)) {
                errno = ENOTSUP;
                goto done;
            }
            if (scan_turn(scan, &record, sequence) < 0) goto done;
        }
        if (step < 0) goto invalid;
        at = next;
    }
    if (at.end != through->end || at.next_seq != through->next_seq ||
        memcmp(at.digest, through->digest, sizeof(at.digest))) goto invalid;
    rc = 0;
    goto done;
invalid:
    errno = EINVAL;
done:;
    int saved = errno;
    snag_buf_free(&scratch);
    return rc < 0 ? snag_errno(saved) : 0;
}

static int
scan_legacy_event(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    (void)state;
    (void)error;
    (void)error_size;
    if (!strcmp(type, "session_checkpoint")) return 0;
    enum snag_binary_kind kind;
    if (snag_binary_event_kind(type, &kind) < 0) return snag_errno(ENOTSUP);
    if (kind != SNAG_BINARY_TURN_STARTED &&
        (kind < SNAG_BINARY_TURN_COMPLETED || kind > SNAG_BINARY_TURN_FAILED)) return 0;
    struct snag_buf payload = {.max = SNAG_STOP_INTERVAL_BYTES};
    int rc = snag_binary_legacy_encode(&payload, type, data, &kind);
    if (!rc) {
        struct snag_binary_record record = {
            .kind = kind, .version = snag_binary_event_version(kind),
            .payload = payload.data, .size = payload.len};
        rc = scan_turn(opaque, &record, seq);
    }
    int saved = errno;
    snag_buf_free(&payload);
    return rc < 0 ? snag_errno(saved) : 0;
}

static const char *
verify_source(const char *dotdir, const char *id, const struct stop_request *request,
    struct stop_scan *scan)
{
    struct snag_store store;
    struct snag_session session;
    snag_store_init(&store);
    snag_session_init(&session);
    session.history_cancel = stop_expired;
    session.history_cancel_opaque = scan;

    const char *failure = "custody";
    if (snag_store_open_history(&store, dotdir, NULL, 0u) < 0) goto done;
    /* Check binary custody on the open descriptors before walking the prefix. */
    const struct snag_journal_cursor empty = {
        .next_seq = 1u,
        .prev_sha256 = "0000000000000000000000000000000000000000000000000000000000000000",
    };
    const struct snag_journal_cursor *start = request->settled_chain ? &empty : &request->from;
    int opened = snag_session_history_open(&store, &session, id, start, NULL, 0u);
    bool native;
    if (!source_matches(&session, request, &native)) goto done;
    if (request->settled_chain && !native) {
        failure = "unsupported";
        goto done;
    }
    failure = "invalid_chain";
    if (opened < 0 || native != (session.binary != NULL)) goto done;
    if (request->settled_chain &&
        snag_session_history_refresh(&session, &request->from, NULL, 0u) < 0) goto recheck;
    struct snag_binary_anchor lower;
    if (native && request->turn &&
        snag_session_binary_checkpoint_capture(&session, &lower, NULL, NULL, NULL, 0u) < 0) {
        goto done;
    }
    if (snag_session_history_refresh(&session, &request->through, NULL, 0u) < 0) goto recheck;
    if (request->turn) {
        int rc;
        if (native) {
            struct snag_binary_anchor upper;
            if (snag_session_binary_checkpoint_capture(&session, &upper, NULL, NULL, NULL, 0u) < 0)
                goto recheck;
            rc = scan_binary(&session, scan, lower, &upper);
        } else {
            struct snag_journal_cursor cursor = request->from;
            rc = snag_session_each_event_forward(&session, &cursor, SNAG_STOP_INTERVAL_BYTES,
                scan_legacy_event, scan, NULL, 0u);
            if (!rc && !same_bound(&cursor, &request->through)) rc = snag_errno(EINVAL);
        }
        if (rc < 0) {
            if (errno == ENOTSUP) failure = "unsupported";
            goto recheck;
        }
    }
    failure = request->turn && !scan->terminal.sequence ? "absent" : NULL;
recheck:;
    bool still_native;
    if (!source_matches(&session, request, &still_native) || still_native != native)
        failure = "custody";
done:
    if (stop_expired(scan)) failure = "limit";
    snag_session_close(&session);
    snag_store_close(&store);
    return failure;
}

static json_t *
success_reply(const json_t *request, const char *id, const struct stop_scan *scan)
{
    json_t *reply = json_pack("{s:s,s:s,s:O,s:O,s:O,s:O}", "type", "verified", "session_id", id,
        "directory", json_object_get(request, "directory"),
        "journal", json_object_get(request, "journal"), "from", json_object_get(request, "from"),
        "through", json_object_get(request, "through"));
    json_t *settled_chain = json_object_get(request, "settled_chain");
    if (reply && settled_chain && json_object_set(reply, "settled_chain", settled_chain) < 0) {
        json_decref(reply);
        return NULL;
    }
    if (!reply || !scan->target) return reply;
    const struct stop_terminal *terminal = &scan->terminal;
    if (snag_json_set_new(reply, "terminal", json_pack("{s:s,s:s,s:I,s:s,s:s}",
            "turn_id", scan->target, "kind", snag_binary_event_name(terminal->kind),
            "sequence", (json_int_t)terminal->sequence,
            "origin", terminal->origin, "reason", terminal->reason)) < 0) {
        json_decref(reply);
        return NULL;
    }
    return reply;
}

int
snag_stop_evidence_main(int argc, char **argv)
{
    struct stop_scan scan = {.deadline = snag_monotonic_ms() + SNAG_STOP_TIMEOUT_MS};
    const char *failure = "unsupported";
    json_t *value = NULL, *reply = NULL;
    if (argc == 2 && snag_path_root_len(argv[0]) &&
        snag_text_valid(argv[0], 1u, SNAG_PATH_MAX_BYTES) &&
        snag_hex_is_lower(argv[1], SNAG_ID_HEX_LEN)) {
        value = read_request(&scan, &failure);
        struct stop_request request = {0};
        if (value) failure = parse_request(value, &request);
        if (!failure) {
            scan.target = request.turn;
            if (scan.target) memcpy(scan.active, scan.target, sizeof(scan.active));
            failure = verify_source(argv[0], argv[1], &request, &scan);
            if (!failure) reply = success_reply(value, argv[1], &scan);
        }
    }
    json_decref(value);
    if (stop_expired(&scan)) failure = "limit";
    if (failure || !reply) {
        json_decref(reply);
        if (!failure) failure = "limit";
        reply = json_pack("{s:s,s:s}", "type", "error", "code", failure);
    }
    char frame[SNAG_STOP_FRAME_BYTES];
    size_t length = reply ? json_dumpb(reply, frame, sizeof(frame) - 1u, JSON_COMPACT) : 0u;
    json_decref(reply);
    if (!length || length >= sizeof(frame)) return 2;
    frame[length++] = '\n';
    return snag_write_full(STDOUT_FILENO, frame, length) < 0 || failure ? 2 : 0;
}
#endif /* !_WIN32 */
