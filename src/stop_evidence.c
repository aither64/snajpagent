/* SPDX-License-Identifier: GPL-2.0-only */
#include "stop_evidence.h"

#ifndef _WIN32
#include "auth.h"
#include "base.h"
#include "fs.h"
#include "irc.h"
#include "json.h"
#include "managed_cold.h"
#include "store.h"
#include "store_binary.h"
#include "store_binary_event.h"
#include "store_binary_legacy.h"
#include "store_binary_replay.h"
#include "store_internal.h"
#include "ui.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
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

struct room_close_scope {
    const char *endpoint, *connection;
    uint64_t generation;
    bool lead;
};

struct stop_request {
    struct file_identity directory;
    struct file_identity journal;
    struct snag_journal_cursor from;
    struct snag_journal_cursor through;
    const char *turn;
    struct room_close_scope room;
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

static bool
read_room_close(const json_t *value, struct room_close_scope *room)
{
    const char *role = snag_json_bounded_string(json_object_get(value, "role"), 6u);
    room->endpoint = snag_json_bounded_string(
        json_object_get(value, "endpoint"), sizeof("team/") - 1u + SNAG_ID_HEX_LEN);
    room->connection = snag_json_bounded_string(
        json_object_get(value, "connection"), SNAG_ID_HEX_LEN);
    if (!role || !snag_string_in(role, "lead member") || !room->endpoint ||
        strncmp(room->endpoint, "team/", sizeof("team/") - 1u) ||
        !snag_irc_stream_endpoint_valid(room->endpoint) || !room->connection ||
        !snag_hex_is_lower(room->connection, SNAG_ID_HEX_LEN) ||
        snag_json_integer_u64(value, "generation", &room->generation) < 0 ||
        !room->generation || room->generation > INT64_MAX) return false;
    room->lead = !strcmp(role, "lead");
    return true;
}

static const char *
parse_request(const json_t *value, struct stop_request *request, bool room_close)
{
    const json_t *turn = json_object_get(value, "turn_id");
    const char *keys = room_close ?
        "operation directory journal from through role endpoint connection generation" :
        turn ? "directory journal from through turn_id" : "directory journal from through";
    if (!snag_json_exact_keys(value, keys) ||
        !read_identity(json_object_get(value, "directory"), &request->directory) ||
        !read_identity(json_object_get(value, "journal"), &request->journal) ||
        !read_bound(json_object_get(value, "from"), &request->from) ||
        !read_bound(json_object_get(value, "through"), &request->through)) {
        return "unsupported";
    }
    if (room_close && !read_room_close(value, &request->room)) return "unsupported";
    if (turn) {
        request->turn = snag_json_bounded_string(turn, SNAG_ID_HEX_LEN);
        if (!request->turn || !snag_hex_is_lower(request->turn, SNAG_ID_HEX_LEN))
            return "unsupported";
    }
    const struct snag_journal_cursor *from = &request->from, *through = &request->through;
    if ((room_close || !same_bound(from, through)) &&
        (through->offset <= from->offset || through->next_seq <= from->next_seq)) {
        return "invalid_chain";
    }
    if ((!room_close && from->offset > SNAG_STOP_PREFIX_BYTES) ||
        through->offset - from->offset > SNAG_STOP_INTERVAL_BYTES ||
        through->next_seq - from->next_seq > SNAG_STOP_INTERVAL_RECORDS) return "limit";
    return NULL;
}

static bool
matches_identity(const snag_file_info *info, const struct file_identity *expected)
{
    return (uint64_t)info->st_dev == expected->device && (uint64_t)info->st_ino == expected->inode;
}

static bool
named_stamp(int dir, const char *name, const snag_file_info *stamp)
{
    snag_file_info named;
    return snag_lstat_at(dir, name, &named) == 0 && snag_file_unchanged(stamp, &named);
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

struct room_close_scan {
    unsigned int disconnected;
    bool ended;
};

static bool
room_close_event(const struct room_close_scope *room, struct room_close_scan *state,
    const struct snag_irc_event *event)
{
    const struct snag_irc_event_route *route = &event->route;
    if (state->ended || !event->classified || event->historical || event->input ||
        event->urgent || event->reply || event->reply_captured || event->echo_expected ||
        strcmp(event->endpoint, room->endpoint)) return false;
    if (!event->routed) {
        state->ended = state->disconnected == 0x0fu && !event->local &&
            event->kind == SNAG_IRC_DISCONNECTED && !strcmp(event->text, "endpoint removed");
        return state->ended;
    }
    if (route->direction != SNAG_IRC_INCOMING || route->delivery != SNAG_IRC_DELIVERY_NONE ||
        route->action || route->revised || route->send[0] || route->source[0] ||
        route->kind == SNAG_IRC_QUERY || strcmp(route->connection, room->connection) ||
        (route->kind == SNAG_IRC_CHANNEL && strcmp(event->room, "#team"))) return false;
    if (event->kind == SNAG_IRC_QUIT)
        return room->lead && !state->disconnected && !event->local &&
            route->kind == SNAG_IRC_CHANNEL && route->identity == SNAG_IRC_AGENT &&
            route->generation == room->generation;
    if (event->kind != SNAG_IRC_DISCONNECTED || !event->local || route->joined ||
        route->generation != room->generation + 1u || strcmp(event->text, "endpoint removed") ||
        (route->kind == SNAG_IRC_CONNECTION_EVENTS && route->target[0])) return false;
    if (route->kind == SNAG_IRC_CHANNEL && (!route->membership[0] || !route->rejoin))
        return false;
    /* Each local identity closes both its connection and its channel. */
    unsigned int bit = 1u << (2u * (unsigned int)route->identity + (unsigned int)route->kind);
    if (state->disconnected & bit) return false;
    state->disconnected |= bit;
    return true;
}

static bool
scan_room_close(const struct room_close_scope *room, struct room_close_scan *state,
    const struct snag_binary_record *record)
{
    if (record->active_time ||
        (record->kind != SNAG_BINARY_IRC_EVENT && record->kind != SNAG_BINARY_IRC_EVENT_V2))
        return false;
    struct snag_irc_event event;
    const char *type = NULL;
    json_t *data = NULL;
    bool matched = snag_binary_legacy_decode(record, &type, &data) == 0 &&
        snag_irc_event_record_read(type, data, &event) == 0 &&
        room_close_event(room, state, &event);
    json_decref(data);
    return matched;
}

static int
scan_binary(struct snag_session *session, struct stop_scan *scan, struct snag_binary_anchor at,
    const struct snag_binary_anchor *through, const struct room_close_scope *room)
{
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct room_close_scan closing = {0};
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
            if (room) {
                if (scan_room_close(room, &closing, &record)) continue;
                errno = ENOTSUP;
                goto done;
            }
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
    if (room && !closing.ended) {
        errno = ENOTSUP;
        goto done;
    }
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
    int opened = snag_session_history_open(&store, &session, id, &request->from, NULL, 0u);
    bool native;
    if (!source_matches(&session, request, &native)) goto done;
    failure = "invalid_chain";
    if (opened < 0 || native != (session.binary != NULL)) goto done;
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
            rc = scan_binary(&session, scan, lower, &upper, NULL);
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

static bool
private_stamp(int fd, bool directory, snag_file_info *stamp)
{
    return snag_fstat(fd, stamp) == 0 &&
        (directory ? S_ISDIR(stamp->st_mode) : S_ISREG(stamp->st_mode)) &&
        stamp->st_uid == getuid() && !(stamp->st_mode & 077u);
}

static bool
stopped_lock_names(int dir, const snag_file_info *lock, bool *recovery)
{
    if (!named_stamp(dir, "lock", lock)) return false;
    snag_file_info alternate;
    *recovery = snag_lstat_at(dir, SNAG_RECOVERY_LOCK_NAME, &alternate) == 0;
    if (!*recovery) return errno == ENOENT && lock->st_nlink == 1u;
    return lock->st_nlink == 2u && !lock->st_size && snag_file_unchanged(lock, &alternate);
}

static bool
witness_number(const json_t *value, const char *key, uint64_t expected)
{
    char number[32];
    (void)snprintf(number, sizeof(number), "%" PRIu64, expected);
    const char *saved = snag_json_bounded_string(json_object_get(value, key), sizeof(number) - 1u);
    return saved && !strcmp(saved, number);
}

static json_t *
read_witness(int fd, const snag_file_info *stamp)
{
    char data[SNAG_STOP_FRAME_BYTES];
    if ((stamp->st_mode & 0777u) != 0600u || stamp->st_nlink != 1 || stamp->st_size < 2 ||
        stamp->st_size > (int64_t)sizeof(data)) return NULL;
    size_t size = (size_t)stamp->st_size;
    if (snag_pread(fd, data, size, 0) != (ssize_t)size || data[size - 1u] != '\n' ||
        memchr(data, '\n', size - 1u) || memchr(data, '\r', size)) return NULL;
    return json_loadb(data, size, JSON_REJECT_DUPLICATES, NULL);
}

static bool
matches_witness(const json_t *witness, const char *id, const char *instance,
    const char *const names[3], const struct file_identity files[3], bool recovery,
    struct snag_journal_cursor *startup, const char **revision)
{
    const json_t *auth = json_object_get(witness, "auth_revision");
    const char *session_id = snag_json_bounded_string(
        json_object_get(witness, "session"), SNAG_ID_HEX_LEN);
    const char *instance_id = snag_json_bounded_string(
        json_object_get(witness, "instance"), SNAG_ID_HEX_LEN);
    const char *keys = recovery ?
        (auth ? "schema session instance directory lock journal startup auth_revision "
            "context_recovery_v1" :
            "schema session instance directory lock journal startup context_recovery_v1") :
        (auth ? "schema session instance directory lock journal startup auth_revision" :
            "schema session instance directory lock journal startup");
    if (!snag_json_exact_keys(witness, keys) ||
        json_integer_value(json_object_get(witness, "schema")) != 1 ||
        !session_id || strcmp(session_id, id) || !instance_id || strcmp(instance_id, instance) ||
        !read_bound(json_object_get(witness, "startup"), startup)) return false;
    if (auth) {
        *revision = snag_json_bounded_string(auth, SNAG_AUTH_REVISION_MAX);
        if (!snag_auth_revision_valid(*revision)) return false;
    }
    for (size_t i = 0u; i < 3u; ++i) {
        const json_t *value = json_object_get(witness, names[i]);
        if (!snag_json_exact_keys(value, "dev ino") ||
            !witness_number(value, "dev", files[i].device) ||
            !witness_number(value, "ino", files[i].inode)) return false;
    }
    return true;
}

static bool
matches_hex(const unsigned char *bytes, size_t count, const char *hex_value)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < count; ++i) {
        unsigned char byte = bytes[i];
        if (hex_value[2u * i] != hex[byte >> 4u] ||
            hex_value[2u * i + 1u] != hex[byte & 15u]) return false;
    }
    return true;
}

static bool
anchor_matches_bound(const struct snag_binary_anchor *anchor,
    const struct snag_journal_cursor *bound)
{
    return anchor->end == (uint64_t)bound->offset && anchor->next_seq == bound->next_seq &&
        matches_hex(anchor->digest, sizeof(anchor->digest), bound->prev_sha256);
}

static bool
read_recovery_boundary(int journal, const struct snag_session *state, const char *instance,
    const json_t *proof, const struct snag_journal_cursor *startup,
    const struct snag_binary_anchor *end, struct snag_buf *scratch, struct snag_binary_anchor *at)
{
    struct snag_journal_cursor boundary;
    const char *status = snag_json_bounded_string(json_object_get(proof, "status"), 4u);
    if (!snag_json_exact_keys(proof,
            "status operation predecessor config_sha256 role cut boundary") ||
        !status || strcmp(status, "held") ||
        !read_bound(json_object_get(proof, "boundary"), &boundary) ||
        boundary.next_seq != at->next_seq + 1u || boundary.next_seq > startup->next_seq ||
        boundary.offset > startup->offset || state->context_recovery_seq != at->next_seq)
        return false;

    struct snag_binary_batch batch;
    struct snag_binary_anchor next;
    struct snag_binary_record record;
    size_t position = SNAG_BINARY_BATCH_HEADER_SIZE;
    uint64_t seq;
    if (snag_binary_batch_read(journal, end->end, at, scratch, &batch, &next) ||
        batch.count != 1u || next.turns != at->turns || !anchor_matches_bound(&next, &boundary) ||
        snag_binary_record_next(&batch, &position, &record, &seq) || seq != at->next_seq ||
        record.kind != SNAG_BINARY_CONTEXT_RECOVERY_BOUNDARY || record.version != 1u ||
        record.flags || record.active_time) return false;

    const char *type;
    json_t *event = NULL;
    if (snag_binary_legacy_decode(&record, &type, &event) != 0) return false;
    const char *successor = snag_json_string(event, "successor");
    const char *predecessor = snag_json_string(event, "predecessor");
    const char *id = snag_json_string(event, "session");
    /* A later witness may start at the same idle cut. The caller verifies
     * the intervening owner cuts and release independently. */
    bool matched = id && !strcmp(id, state->id) && predecessor && strcmp(instance, predecessor) &&
        successor && (strcmp(instance, successor) || same_bound(startup, &boundary));
    static const char *const fields[] = {
        "operation", "predecessor", "config_sha256", "role", "cut"};
    for (size_t i = 0u; matched && i < sizeof(fields) / sizeof(*fields); ++i)
        matched = json_equal(json_object_get(event, fields[i]), json_object_get(proof, fields[i]));
    json_decref(event);
    if (matched) *at = next;
    return matched;
}

static bool
read_anchor(int fd, const struct snag_journal_cursor *bound, struct snag_buf *scratch,
    struct snag_binary_anchor *anchor, const char *id)
{
    struct snag_binary_identity identity;
    uint64_t incomplete;
    return snag_binary_journal_tail(fd, (uint64_t)bound->offset, scratch,
               &identity, anchor, &incomplete) == 0 && !incomplete &&
        anchor_matches_bound(anchor, bound) &&
        (!id || matches_hex(identity.id, sizeof(identity.id), id));
}

static const char *
verify_room_close(const char *dotdir, const char *id, const struct stop_request *request,
    struct stop_scan *scan)
{
    struct snag_store store;
    struct snag_session session;
    snag_store_init(&store);
    snag_session_init(&session);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    const char *failure = "custody";
    if (snag_store_open_history(&store, dotdir, NULL, 0u) < 0 ||
        snag_store_open_session_directory(&store, &session, id, NULL, 0u) < 0) goto done;
    session.log_fd = snag_open_read_security_at(session.dir_fd, "journal.bin", false);
    snag_file_info stamp;
    bool native;
    if (!source_matches(&session, request, &native) || !native ||
        snag_fstat(session.log_fd, &stamp) < 0) goto done;

    /* The caller pins a previously authenticated lower prefix and holds the
     * stopped files. Verify its batch anchor without replaying that prefix. */
    struct snag_binary_anchor lower, upper;
    failure = "invalid_chain";
    if (stamp.st_size == request->through.offset &&
        read_anchor(session.log_fd, &request->from, &scratch, &lower, id) &&
        read_anchor(session.log_fd, &request->through, &scratch, &upper, id)) {
        snag_buf_free(&scratch);
        if (scan_binary(&session, scan, lower, &upper, &request->room) == 0) failure = NULL;
        else if (errno == ENOTSUP) failure = "unsupported";
    }
    if (!source_matches(&session, request, &native) || !native ||
        !named_stamp(session.dir_fd, "journal.bin", &stamp)) failure = "custody";
done:
    snag_buf_free(&scratch);
    snag_session_close(&session);
    snag_store_close(&store);
    return failure;
}

static int
check_replay_deadline(void *scan, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    (void)state;
    (void)seq;
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    return stop_expired(scan) ? snag_errno(ECANCELED) : 0;
}

static bool
recover_stopped_state(struct snag_session *source, struct snag_session *state, int64_t eof,
    const char *instance, const json_t *proof, const struct snag_journal_cursor *startup,
    struct stop_scan *scan)
{
    struct snag_journal_cursor cut;
    if (!read_bound(json_object_get(proof, "cut"), &cut) || cut.offset > startup->offset ||
        startup->offset > eof || stop_expired(scan)) return false;

    /* The ordinary loader refuses a recovery boundary. The read-only replay
     * verifies every record, including uniqueness of B, without adopting an owner. */
    struct snag_binary_recovery replay;
    if (snag_store_reconcile_binary(source, state, check_replay_deadline, scan, &replay,
            NULL, NULL, 0u) < 0 || replay.incomplete_tail_bytes || state->log_end != eof ||
        replay.verified.end != (uint64_t)eof || stop_expired(scan)) return false;

    struct snag_binary_anchor anchor;
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    bool matched = read_anchor(source->log_fd, &cut, &scratch, &anchor, NULL) &&
        read_recovery_boundary(source->log_fd, state, instance, proof, startup,
            &replay.verified, &scratch, &anchor) &&
        (anchor_matches_bound(&anchor, startup) ||
            read_anchor(source->log_fd, startup, &scratch, &anchor, NULL));
    snag_buf_free(&scratch);
    return matched;
}

static bool
startup_reaches_eof(const struct snag_session *session, const struct snag_journal_cursor *startup,
    struct stop_scan *scan)
{
    struct snag_binary_anchor end, cursor;
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    bool matched = false;
    if (snag_session_binary_checkpoint_capture(session, &end, NULL, NULL, NULL, 0u) < 0 ||
        (uint64_t)startup->offset > end.end || stop_expired(scan) ||
        !read_anchor(session->log_fd, startup, &scratch, &cursor, NULL))
        goto done;

    while (cursor.end < end.end && !stop_expired(scan)) {
        struct snag_binary_anchor next;
        struct snag_binary_batch batch;
        if (snag_binary_batch_read(session->log_fd, end.end, &cursor, &scratch, &batch, &next))
            goto done;
        cursor = next;
    }
    matched = cursor.end == end.end && cursor.next_seq == end.next_seq &&
        !memcmp(cursor.digest, end.digest, sizeof(end.digest));
done:
    snag_buf_free(&scratch);
    return matched;
}

static bool
settled_state(const struct snag_session *session)
{
    return !session->delete_requested && !session->active_turn && !session->pending_input &&
        !session->response_open && !session->pending_controls && !session->started_controls &&
        !session->pending_queue_count && !session->pending_steering_count &&
        !session->pending_call_count && !session->process_count && !session->active_compact_id[0] &&
        !session->cancel_requested && !session->last_turn_failed && !session->policy_stopped &&
        !session->timer_id[0] && !json_object_size(session->timers) &&
        !json_array_size(session->download_queue) && !snag_ui_active_goal_count(session);
}

static const char *
settled_eof(const char *dotdir, const char *id, const json_t *request, struct stop_scan *scan,
    bool update, json_t **reply)
{
    static const char *const names[] = {"directory", "lock", "journal"};
    struct file_identity files[3];
    const char *instance = snag_json_bounded_string(
        json_object_get(request, "instance_id"), SNAG_ID_HEX_LEN);
    if (!snag_json_exact_keys(request, "operation instance_id directory lock journal") ||
        !instance || !snag_hex_is_lower(instance, SNAG_ID_HEX_LEN)) return "unsupported";
    for (size_t i = 0u; i < 3u; ++i)
        if (!read_identity(json_object_get(request, names[i]), &files[i])) return "unsupported";

    struct snag_store store;
    struct snag_session session, reduced;
    snag_store_init(&store);
    snag_session_init(&session);
    snag_session_init(&reduced);
    session.snapshot_read_only = true;
    session.history_cancel = stop_expired;
    session.history_cancel_opaque = scan;

    const char *failure = "custody";
    int witness_fd = -1;
    json_t *witness = NULL;
    snag_file_info stamps[3], witness_stamp;
    if (snag_store_open_history(&store, dotdir, NULL, 0u) < 0 ||
        snag_store_open_session_directory(&store, &session, id, NULL, 0u) < 0 ||
        !private_stamp(session.dir_fd, true, &stamps[0]) ||
        !matches_identity(&stamps[0], &files[0])) goto done;

    session.lock_fd = snag_open_read_security_at(session.dir_fd, "lock", false);
    struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
    bool recovery;
    if (!private_stamp(session.lock_fd, false, &stamps[1]) ||
        !matches_identity(&stamps[1], &files[1]) ||
        fcntl(session.lock_fd, F_SETLK, &lock) < 0 ||
        !stopped_lock_names(session.dir_fd, &stamps[1], &recovery)) goto done;
    if (update && recovery) {
        failure = "unsupported";
        goto done;
    }
    session.log_fd = snag_open_read_security_at(session.dir_fd, "journal.bin", false);
    if (!private_stamp(session.log_fd, false, &stamps[2]) ||
        !matches_identity(&stamps[2], &files[2]) || (recovery && stamps[2].st_nlink != 1u))
        goto done;

    char recovery_name[sizeof(SNAG_MANAGED_RECOVERY_WITNESS_PREFIX ".json") + SNAG_ID_HEX_LEN];
    const char *witness_name = SNAG_MANAGED_COLD_FILE;
    if (recovery) {
        (void)snprintf(recovery_name, sizeof(recovery_name),
            SNAG_MANAGED_RECOVERY_WITNESS_PREFIX "%s.json", instance);
        witness_name = recovery_name;
    }
    witness_fd = snag_open_read_security_at(session.dir_fd, witness_name, false);
    if (!private_stamp(witness_fd, false, &witness_stamp)) goto done;
    witness = read_witness(witness_fd, &witness_stamp);
    struct snag_journal_cursor startup;
    const char *revision = NULL;
    if (!matches_witness(witness, id, instance, names, files, recovery, &startup, &revision))
        goto done;

    failure = "invalid_chain";
    const struct snag_session *state = &session;
    if (recovery) {
        if (!recover_stopped_state(&session, &reduced, stamps[2].st_size, instance,
                json_object_get(witness, "context_recovery_v1"), &startup, scan)) goto done;
        state = &reduced;
    } else {
        /* Discovery cannot return an earlier verified snapshot prefix. */
        if (snag_store_load_binary_session(&session, SNAG_TAIL_IGNORE, NULL, 0u) < 0 ||
            session.log_end != stamps[2].st_size || session.context_recovery_seq ||
            !startup_reaches_eof(&session, &startup, scan)) goto done;
    }
    if (strcmp(state->id, id) || state->next_seq < 2u || state->next_seq - 1u > INT64_MAX)
        goto done;
    if (!(update ? snag_session_update_cut_eligible(state) : settled_state(state))) {
        failure = "unsupported";
        goto done;
    }

    snag_file_info dir;
    bool still_recovery;
    failure = "custody";
    if (snag_lstat(session.dir_path, &dir) < 0 || !snag_file_unchanged(&stamps[0], &dir) ||
        !stopped_lock_names(session.dir_fd, &stamps[1], &still_recovery) ||
        still_recovery != recovery ||
        !named_stamp(session.dir_fd, "journal.bin", &stamps[2]) ||
        !named_stamp(session.dir_fd, witness_name, &witness_stamp)) goto done;

    *reply = json_pack("{s:s,s:s,s:s,s:O,s:O,s:O,s:{s:I,s:I,s:s}}",
        "type", update ? "update_eof" : "settled_eof", "session_id", id, "instance_id", instance,
        "directory", json_object_get(request, "directory"),
        "lock", json_object_get(request, "lock"), "journal", json_object_get(request, "journal"),
        "through", "seq", (json_int_t)(state->next_seq - 1u),
        "end", (json_int_t)state->log_end, "sha256", state->prev_sha256);
    if (*reply && (!revision || json_object_set_new(*reply, "auth_revision",
            json_string(revision)) == 0)) failure = NULL;
    else failure = "limit";
done:
    json_decref(witness);
    if (witness_fd >= 0) (void)close(witness_fd);
    snag_session_close(&reduced);
    snag_session_close(&session);
    snag_store_close(&store);
    return failure;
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
        const char *operation = snag_json_bounded_string(
            json_object_get(value, "operation"), sizeof("settled_eof") - 1u);
        if (snag_string_in(operation, "settled_eof update_eof")) {
            failure = settled_eof(
                argv[0], argv[1], value, &scan, !strcmp(operation, "update_eof"), &reply);
        } else {
            struct stop_request request = {0};
            bool room_close = operation && !strcmp(operation, "room_close");
            if (value) failure = parse_request(value, &request, room_close);
            if (!failure) {
                scan.target = request.turn;
                if (scan.target) memcpy(scan.active, scan.target, sizeof(scan.active));
                failure = room_close ? verify_room_close(argv[0], argv[1], &request, &scan) :
                    verify_source(argv[0], argv[1], &request, &scan);
                if (!failure && room_close) {
                    if (json_object_del(value, "operation") == 0 &&
                        json_object_set_new(value, "type", json_string("room_close")) == 0 &&
                        json_object_set_new(value, "session_id", json_string(argv[1])) == 0)
                        reply = json_incref(value);
                } else if (!failure) {
                    reply = success_reply(value, argv[1], &scan);
                }
            }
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
