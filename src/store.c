/* SPDX-License-Identifier: GPL-2.0-only */
#include "store_internal.h"
#include "media.h"
#include "fs.h"
#include "instructions.h"
#include "irc.h"
#include "skills.h"
#include "work_context.h"
#include "snajpagent.h"
#include "store_binary_import.h"
#include "store_binary_legacy.h"
#include "store_binary_replay.h"
#include "store_optimize.h"
#include "store_record.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
/* Startup staging is an in-memory buffer, separate from durable log length. */
#define SNAG_PENDING_LOG_MAX (2016u * 1024u * 1024u)
/* The checkpoint is a materialized current view, not one ordinary 16 MiB
 * event. Its maximum covers the active provider request and pending state. */
#define SNAG_CHECKPOINT_EVENT_MAX (128u * 1024u * 1024u)
static void voice_projection_free(struct snag_voice_projection *);
static void close_binary_session(struct snag_session *);
static int
open_dir_path(const char *path)
{
    return snag_open_read_security_at(-1, path, true);
}
int
snag_store_verify_private_fd(
    int fd, bool directory, const char *name, char *error, size_t error_size)
{
    snag_file_info st;
    bool valid;
    if (snag_fstat(fd, &st) < 0)
        return snag_errorf(error, error_size, "cannot inspect %s: %s", name, strerror(errno));
#ifdef _WIN32
    struct snag_file_privacy privacy;
    if (snag_fd_privacy(fd, &privacy) < 0)
        return snag_errorf(error, error_size, "cannot inspect %s: %s", name, strerror(errno));
    bool private = privacy.real_owner && privacy.private_access;
#else
    /* The same observation supplies type, real ownership and private mode.
     * The POSIX privacy helper would repeat this exact metadata transfer. */
    bool private = st.st_uid == getuid() && !(st.st_mode & 077u);
#endif
    valid = (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) && private;
    if (!valid)
        return snag_fail(error, error_size, EACCES, "%s must be private and user-owned", name);
    return 0;
}
static int
ensure_directory(const char *path, bool require_private, char *error, size_t error_size)
{
    snag_file_info st;
    if (snag_lstat(path, &st) < 0) {
        if (errno != ENOENT)
            return snag_errorf(error, error_size, "cannot inspect %s: %s", path, strerror(errno));
        if (snag_mkdir_private(path) < 0)
            return snag_errorf(error, error_size, "cannot create %s: %s", path, strerror(errno));
        if (snag_lstat(path, &st) < 0)
            return snag_errorf(error, error_size, "cannot verify %s: %s", path, strerror(errno));
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode))
        return snag_fail(error, error_size, EINVAL, "%s is not a real directory", path);
    if (require_private) {
        int fd = open_dir_path(path), rc;
        if (fd < 0) return -1;
        rc = snag_store_verify_private_fd(fd, true, path, error, error_size);
        int saved = errno;
        if (close(fd) < 0 && rc == 0) return -1;
        errno = saved;
        if (rc < 0) return snag_errorf(error, error_size, "%s must be private (mode 0700)", path);
    }
    return 0;
}
static int
mkdir_parents(const char *path, char *error, size_t error_size)
{
    char *copy = snag_strdup_checked(path, SNAG_PATH_MAX_BYTES);
    char *p;
    if (!copy) return -1;
    for (p = copy + snag_path_root_len(path); *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (ensure_directory(copy, false, error, error_size) < 0) {
            free(copy);
            return -1;
        }
        *p = '/';
    }
    free(copy);
    return 0;
}
void
snag_store_init(struct snag_store *store)
{
    memset(store, 0, sizeof(*store));
    store->root_fd = -1;
    store->sessions_fd = -1;
    store->trash_fd = -1;
}
void
snag_store_close(struct snag_store *store)
{
    if (store->trash_fd >= 0) (void)close(store->trash_fd);
    if (store->sessions_fd >= 0) (void)close(store->sessions_fd);
    if (store->root_fd >= 0) (void)close(store->root_fd);
    free(store->root_path);
    snag_store_init(store);
}

int
snag_store_open_history(struct snag_store *store, const char *dotdir, char *error, size_t size)
{
    if (!snag_path_root_len(dotdir) || !snag_text_valid(dotdir, 0u, SNAG_PATH_MAX_BYTES))
        return snag_fail(error, size, EINVAL, "history requires an absolute UTF-8 state root");

    store->root_path = snag_strdup_checked(dotdir, SNAG_PATH_MAX_BYTES);
    if (!store->root_path) return -1;
    store->root_fd = open_dir_path(store->root_path);
    if (store->root_fd >= 0 &&
        !snag_store_verify_private_fd(store->root_fd, true, "state root", error, size)) {
        store->sessions_fd = snag_open_read_security_at(store->root_fd, "sessions", true);
        if (store->sessions_fd >= 0 &&
            !snag_store_verify_private_fd(store->sessions_fd, true, "sessions", error, size))
            return 0;
    }

    int saved = errno;
    snag_store_close(store);
    return snag_fail(error, size, saved, "cannot open private history root: %s", strerror(saved));
}

int
snag_store_open_existing(
    struct snag_store *store, const char *dotdir, char *error, size_t error_size)
{
    if (snag_store_open_history(store, dotdir, error, error_size) < 0) return -1;
    store->trash_fd = snag_open_read_security_at(store->root_fd, "trash", true);
    if (store->trash_fd >= 0 &&
        !snag_store_verify_private_fd(
            store->trash_fd, true, "trash directory", error, error_size))
        return 0;
    int saved = errno;
    snag_store_close(store);
    return snag_fail(error, error_size, saved,
        "cannot open private trash directory: %s", strerror(saved));
}

int
snag_store_open(struct snag_store *store, const char *dotdir, char *error, size_t error_size)
{
    char *sessions = NULL;
    char *trash = NULL;
    int rc = -1;
    if (!snag_path_root_len(dotdir) || !snag_text_valid(dotdir, 0u, SNAG_PATH_MAX_BYTES)) {
        return snag_fail(error, error_size, EINVAL,
            "dotdir must be an absolute UTF-8 path within the supported limit");
    }
    store->root_path = snag_strdup_checked(dotdir, SNAG_PATH_MAX_BYTES);
    if (!store->root_path || mkdir_parents(store->root_path, error, error_size) < 0 ||
        ensure_directory(store->root_path, true, error, error_size) < 0)
        goto out;
    store->root_fd = open_dir_path(store->root_path);
    if (store->root_fd < 0) goto io_error;
    if (snag_store_verify_private_fd(store->root_fd, true, "state root", error, error_size) < 0)
        goto out;
    sessions = snag_path_join(store->root_path, "sessions");
    trash = snag_path_join(store->root_path, "trash");
    if (!sessions || !trash || ensure_directory(sessions, true, error, error_size) < 0 ||
        ensure_directory(trash, true, error, error_size) < 0)
        goto out;
    store->sessions_fd = open_dir_path(sessions);
    store->trash_fd = open_dir_path(trash);
    if (store->sessions_fd < 0 || store->trash_fd < 0) goto io_error;
    if (snag_store_verify_private_fd(
            store->sessions_fd, true, "sessions directory", error, error_size) < 0 ||
        snag_store_verify_private_fd(store->trash_fd, true, "trash directory", error, error_size) <
            0)
        goto out;
    rc = 0;
    goto out;
io_error:
    snag_errorf(error, error_size, "cannot open state directory: %s", strerror(errno));
out:
    free(sessions);
    free(trash);
    if (rc < 0) snag_store_close(store);
    return rc;
}
static void
clear_pending_steering(struct snag_session *session)
{
    for (size_t i = 0; i < session->pending_steering_count; ++i) {
        json_object_del(session->strings, session->pending_steering[i].steering_id);
        session->pending_steering[i].text = NULL;
        json_decref(session->pending_steering[i].content);
        session->pending_steering[i].content = NULL;
    }
    session->pending_steering_count = 0;
    session->pending_steering_bytes = 0;
}

static size_t
admitted_steering_count(const struct snag_session *session)
{
    size_t count = 0u;

    for (size_t i = 0u; i < session->pending_steering_count; ++i)
        if (session->pending_steering[i].first_context_ms) ++count;
    return count;
}

static void
consume_admitted_steering(struct snag_session *session)
{
    size_t kept = 0u, bytes = 0u;

    for (size_t i = 0u; i < session->pending_steering_count; ++i) {
        struct snag_pending_steering *pending = &session->pending_steering[i];

        if (pending->first_context_ms) {
            json_object_del(session->strings, pending->steering_id);
            json_decref(pending->content);
            continue;
        }
        if (kept != i) session->pending_steering[kept] = *pending;
        bytes += strlen(pending->text);
        ++kept;
    }
    session->pending_steering_count = kept;
    session->pending_steering_bytes = bytes;
}

bool
snag_session_pending_steering_unadmitted(const struct snag_session *session)
{
    if (!session) return false;
    for (size_t i = 0u; i < session->pending_steering_count; ++i)
        if (session->pending_steering[i].first_context_ms) return false;
    return true;
}
int
snag_session_option_arity(const char *name)
{
    if (snag_string_in(name, "--no-listen --no-client --markdown --no-markdown -v")) return 0;
    if (snag_string_in(name,
            "--config -d -dl --color --view --listen --client --model-nick "
            "--operator-nick --room-name")) {
        return 1;
    }
    return -1;
}

bool
snag_session_options_valid(const json_t *args)
{
    if (!json_is_array(args)) return false;
    for (size_t i = 0u; i < json_array_size(args); ++i) {
        const char *name = json_string_value(json_array_get(args, i));
        int arity = snag_session_option_arity(name);
        if (arity == 0) continue;
        if (arity < 0 ||
            !snag_text_valid(json_string_value(json_array_get(args, ++i)), 1u, SNAG_PATH_MAX_BYTES))
            return false;
    }
    return true;
}

void
snag_session_init(struct snag_session *session)
{
    memset(session, 0, sizeof(*session));
    session->dir_fd = -1;
    session->log_fd = -1;
    session->lock_fd = -1;
    memset(session->prev_sha256, '0', SNAG_SHA256_HEX_LEN);
    session->prev_sha256[SNAG_SHA256_HEX_LEN] = '\0';
    session->next_seq = 1;
}
static void
free_session_state(struct snag_session *session)
{
    for (size_t i = 0; i < session->pending_steering_count; ++i)
        json_decref(session->pending_steering[i].content);
    for (size_t i = 0; i < session->pending_queue_count; ++i)
        json_decref(session->pending_queue[i].content);
    free(session->pending_calls);
    free(session->pending_steering);
    free(session->pending_queue);
    free(session->processes);
    json_decref(session->strings);
    json_decref(session->compact_output);
    json_decref(session->pending_input);
    json_decref(session->active_instructions);
    json_decref(session->response_public);
    json_decref(session->fork);
    json_decref(session->checkpoint_context);
    json_decref(session->checkpoint_state);
    json_decref(session->skills_catalog);
    json_decref(session->pinned_commands);
    json_decref(session->pinned_status);
    json_decref(session->work_context);
    json_decref(session->cwd_recovery);
    json_decref(session->goals);
    json_decref(session->goal_work);
    json_decref(session->timers);
    json_decref(session->active_skills);
    json_decref(session->download_queue);
    json_decref(session->irc_conversations);
    json_decref(session->irc_activity);
}

void
snag_session_close(struct snag_session *session)
{
    close_binary_session(session);
    if (session->on_commit_free) session->on_commit_free(session->on_commit_opaque);
    voice_projection_free(session->voice_projection);
    if (session->log_fd >= 0) (void)close(session->log_fd);
    if (session->lock_fd >= 0) (void)close(session->lock_fd);
    if (session->dir_fd >= 0) (void)close(session->dir_fd);
    free_session_state(session);
    free(session->dir_path);
    if (session->pending_log) {
        snag_buf_free(session->pending_log);
        free(session->pending_log);
    }
    snag_session_init(session);
}
int
snag_store_lock_session_names(const struct snag_store *store, struct snag_directory_lock *lock,
    char *error, size_t error_size)
{
    /* Bound contention so a stalled publisher cannot freeze another startup. */
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (snag_directory_lock_acquire(store->sessions_fd, lock) < 0) {
        if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
            snag_monotonic_ms() >= deadline || snag_sleep_ms(10u) < 0)
            return snag_errorf(error, error_size, "cannot lock session names: %s",
                strerror(errno));
    }
    return 0;
}

static int
lock_session(int dir_fd, int *fd_out, char *error, size_t error_size)
{
    int fd;
    fd = snag_create_private_at(dir_fd, "lock", false);
    if (fd < 0)
        return snag_errorf(error, error_size, "cannot open session lock: %s", strerror(errno));
    if (snag_fd_cloexec(fd) < 0 ||
        snag_store_verify_private_fd(fd, false, "session lock", error, error_size) < 0) {
        (void)close(fd);
        return -1;
    }
    if (snag_lock_file(fd, false) < 0) {
        snag_errorf(error, error_size,
            errno == EACCES || errno == EAGAIN ? "session is already open"
                                               : "cannot lock session: %s",
            strerror(errno));
        (void)close(fd);
        return -1;
    }
    *fd_out = fd;
    return 0;
}
int
snag_store_open_session_files(
    struct snag_session *session, bool create, char *error, size_t error_size)
{
    if (lock_session(session->dir_fd, &session->lock_fd, error, error_size) < 0) return -1;
    if (snag_store_recover_optimization(session, error, error_size) < 0) return -1;
    bool native = !create;
    session->log_fd = snag_open_private_append_at(
        session->dir_fd, native ? "journal.bin" : "events.jsonl", create);
    if (native && session->log_fd < 0 && errno == ENOENT) {
        native = false;
        session->log_fd = snag_open_private_append_at(session->dir_fd, "events.jsonl", false);
    }
    if (session->log_fd < 0)
        return snag_errorf(error, error_size, "cannot open event log: %s", strerror(errno));
    if (snag_fd_cloexec(session->log_fd) < 0 ||
        snag_store_verify_private_fd(session->log_fd, false, "event log", error, error_size) < 0)
        return -1;
    session->log_end = snag_seek(session->log_fd, 0, SEEK_END);
    if (session->log_end < 0)
        return snag_errorf(error, error_size, "cannot seek event log: %s", strerror(errno));
    return native ? 1 : 0;
}

int
snag_store_open_published_session_files(const struct snag_store *store,
    struct snag_session *session, char *error, size_t error_size)
{
#ifdef _WIN32
    struct snag_directory_lock names = {.fd = -1};
    if (snag_store_lock_session_names(store, &names, error, error_size) < 0) return -1;
    int format = snag_store_open_session_files(session, false, error, error_size);
    int saved = errno;
    if (snag_directory_lock_release(&names) < 0 && format >= 0)
        return snag_errorf(error, error_size, "cannot release session names: %s", strerror(errno));
    errno = saved;
    return format;
#else
    (void)store;
    return snag_store_open_session_files(session, false, error, error_size);
#endif
}

int
snag_store_open_session_files_strict(
    struct snag_session *session, char *error, size_t error_size)
{
    if (lock_session(session->dir_fd, &session->lock_fd, error, error_size) < 0) return -1;
    session->log_fd = snag_open_private_append_at(session->dir_fd, "journal.bin", false);
    if (session->log_fd < 0)
        return snag_errorf(error, error_size, "cannot open native journal: %s", strerror(errno));
    if (snag_fd_cloexec(session->log_fd) < 0 ||
        snag_store_verify_private_fd(session->log_fd, false, "native journal", error,
            error_size) < 0)
        return -1;
    session->log_end = snag_seek(session->log_fd, 0, SEEK_END);
    if (session->log_end < 0)
        return snag_errorf(error, error_size, "cannot seek native journal: %s", strerror(errno));
    return 0;
}
static bool
session_closure_event(const char *type)
{
    return snag_string_in(type,
        "response_interrupted response_failed response_completed response_output_correction "
        "tool_finished process_closed turn_completed turn_completed_silent turn_failed "
        "turn_interrupted turn_cancel_requested turn_recovery compaction_interrupted "
        "compaction_completed control_finished goal_paused goal_cancelled "
        "session_delete_requested input_cancelled");
}

static int
snag_session_append(struct snag_session *session, const char *type, json_t *data,
    uint64_t *written_seq, char *error, size_t error_size)
{
    json_t *event = NULL;
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    int64_t actual_end;
    uint64_t seq = session->next_seq;
    int rc = -1;
    bool checkpoint = strcmp(type, "session_checkpoint") == 0;
    bool new_format = checkpoint || session->checkpoint_offset || session->format_version == 4u;
    int64_t checkpoint_offset = checkpoint ? session->log_end : session->checkpoint_offset;
    struct snag_buf line = {.max = checkpoint ? SNAG_CHECKPOINT_EVENT_MAX : SNAG_MAX_EVENT_LINE};
    if (!data) {
        (void)snag_fail(error, error_size, EINVAL, "session event has no data");
        goto out;
    }
    /* Offsets and the next sequence are serialized as signed JSON integers.
     * Session lifetime has no quota beyond that representation and storage. */
    if (!seq || seq >= (uint64_t)INT64_MAX || session->log_end < 0) {
        (void)snag_fail(
            error, error_size, EOVERFLOW, "session journal position is not representable");
        goto out;
    }
    event = json_pack("{s:O,s:s,s:I,s:s,s:I,s:s,s:i}", "data", data, "prev_sha256",
        session->prev_sha256, "seq", (json_int_t)seq, "session_id", session->id, "time_ms",
        (json_int_t)session->last_time_ms, "type", type, "v", new_format ? 2 : 1);
    if (event && new_format &&
        snag_json_set_new(event, "checkpoint_offset", json_integer(checkpoint_offset)) < 0)
        goto memory_error;
    if (!event || snag_json_digest_bounded(event, line.max, digest, NULL) < 0) goto memory_error;
    if (snag_json_set_new(event, "event_sha256", json_string(digest)) < 0 ||
        snag_json_canonical(event, &line) < 0 || snag_buf_putc(&line, '\n') < 0)
        goto memory_error;
    if ((uint64_t)line.len > (uint64_t)(INT64_MAX - session->log_end)) {
        (void)snag_fail(
            error, error_size, EOVERFLOW, "session event exceeds representable file offsets");
        goto out;
    }
    if (session->pending_log) {
        if (snag_buf_append(session->pending_log, line.data, line.len) < 0) goto memory_error;
    } else {
        actual_end = snag_seek(session->log_fd, 0, SEEK_END);
        if (actual_end < 0 || actual_end != session->log_end) {
            (void)snag_fail(error, error_size, EIO, "event log end changed unexpectedly");
            goto out;
        }
        if (snag_write_full(session->log_fd, line.data, line.len) < 0 ||
            snag_sync_file(session->log_fd) < 0) {
            int saved = errno;
            session->append_rollback_end = snag_seek(session->log_fd, 0, SEEK_END);
            session->append_rollback_pending = session->append_rollback_end != session->log_end;
            if (session->append_rollback_pending &&
                session->append_rollback_end >= session->log_end &&
                snag_truncate(session->log_fd, session->log_end) == 0 &&
                snag_sync_file(session->log_fd) == 0)
                session->append_rollback_pending = false;
            else if (session->append_rollback_pending)
                session->append_rollback_end = snag_seek(session->log_fd, 0, SEEK_END);
            snag_errorf(error, error_size, "cannot durably append %s: %s", type, strerror(saved));
            errno = saved;
            goto out;
        }
    }
    session->log_end += (int64_t)line.len;
    session->next_seq++;
    memcpy(session->prev_sha256, digest, sizeof(digest));
    if (checkpoint) {
        session->checkpoint_offset = checkpoint_offset;
        session->checkpoint_seq = seq;
    }
    if (written_seq) *written_seq = seq;
    rc = 0;
    goto out;
memory_error:
    snag_errorf(error, error_size, "cannot encode %s event", type);
out:
    json_decref(event);
    snag_buf_free(&line);
    return rc;
}
static int
replace_text(
    struct snag_session *session, const char **slot, const char *key, const char *text, size_t max)
{
    if (strlen(text) > max) return snag_errno(EOVERFLOW);
    if (!session->strings && !(session->strings = json_object())) return -1;
    /* Never retain the caller's mutable JSON string. Stages share only our copies. */
    if (snag_json_set_new(session->strings, key, json_string(text)) < 0) return -1;
    *slot = snag_json_string(session->strings, key);
    return 0;
}
static bool
common_event_valid_digest(json_t *event, struct snag_session *session, uint64_t seq,
    const char **type_out, json_t **data_out, const char *digest, char *error, size_t error_size)
{
    const char *event_hash;
    const char *prev_hash;
    const char *session_id;
    const char *type;
    uint64_t n, checkpoint_pointer;
    char computed[SNAG_SHA256_HEX_LEN + 1u];
    if (snag_json_integer_u64(event, "v", &n) < 0 || (n != 1u && n != 2u) ||
        !snag_json_exact_keys(
            event, n == 1u ? "data event_sha256 prev_sha256 seq session_id time_ms type v"
                           : "checkpoint_offset data event_sha256 prev_sha256 seq session_id "
                             "time_ms type v") ||
        (n == 2u && (snag_json_integer_u64(event, "checkpoint_offset", &checkpoint_pointer) < 0 ||
                        checkpoint_pointer > (uint64_t)INT64_MAX)) ||
        snag_json_integer_u64(event, "seq", &n) < 0 || n != seq ||
        snag_json_integer_u64(event, "time_ms", &n) < 0 ||
        !(event_hash = snag_json_string(event, "event_sha256")) ||
        !(prev_hash = snag_json_string(event, "prev_sha256")) ||
        !(session_id = snag_json_string(event, "session_id")) ||
        !(type = snag_json_string(event, "type")) ||
        !snag_hex_is_lower(event_hash, SNAG_SHA256_HEX_LEN) ||
        !snag_hex_is_lower(prev_hash, SNAG_SHA256_HEX_LEN) ||
        strcmp(prev_hash, session->prev_sha256) != 0 || strcmp(session_id, session->id) != 0 ||
        !json_is_object(json_object_get(event, "data"))) {
        snag_errorf(
            error, error_size, "invalid event envelope at sequence %llu", (unsigned long long)seq);
        return false;
    }
    if (!digest) {
        json_t *copy = json_copy(event);
        if (!copy || json_object_del(copy, "event_sha256") < 0 ||
            snag_json_digest_bounded(copy,
                !strcmp(type, "session_checkpoint") ? SNAG_CHECKPOINT_EVENT_MAX
                                                    : SNAG_MAX_EVENT_LINE,
                computed, NULL) < 0) {
            json_decref(copy);
            snag_errorf(error, error_size, "cannot verify event digest");
            return false;
        }
        json_decref(copy);
        digest = computed;
    }
    if (strcmp(event_hash, digest) != 0) {
        snag_errorf(
            error, error_size, "event digest mismatch at sequence %llu", (unsigned long long)seq);
        return false;
    }
    memcpy(session->prev_sha256, event_hash, SNAG_SHA256_HEX_LEN + 1u);
    session->last_time_ms = n;
    *type_out = type;
    *data_out = json_object_get(event, "data");
    return true;
}

static bool
common_event_valid(json_t *event, struct snag_session *session, uint64_t seq, const char **type_out,
    json_t **data_out, char *error, size_t error_size)
{
    return common_event_valid_digest(
        event, session, seq, type_out, data_out, NULL, error, error_size);
}
bool
snag_input_observation_matches(const struct snag_input_observation *value, const char *provider,
    const char *model, const char *effort, const char *source_sha256, const char *compact_id)
{
    return value->valid && !strcmp(value->provider, provider) && !strcmp(value->model, model) &&
           !strcmp(value->effort, effort) &&
           !strcmp(value->provider_source_sha256, source_sha256) &&
           !strcmp(value->compact_id, compact_id);
}

static void
clear_response_state(struct snag_session *session)
{
    json_decref(session->response_public);
    session->response_public = NULL;
    session->response_public_bytes = 0u;
    session->response_open = false;
    session->response_complete = false;
    session->response_handoff = false;
    session->response_terminal = SNAG_RESPONSE_TERMINAL_NONE;
    session->active_response_id[0] = '\0';
    memset(&session->active_accounting, 0, sizeof(session->active_accounting));
    session->final_item_id[0] = '\0';
    session->final_response_id[0] = '\0';
    session->pending_call_count = 0;
}

static void
clear_compaction_state(struct snag_session *session)
{
    session->active_compact_id[0] = '\0';
    session->active_compact_source_sha256[0] = '\0';
    session->active_compact_scope[0] = '\0';
    session->active_compact_source_seq = 0u;
}

static void
clear_turn_state(struct snag_session *session)
{
    session->active_turn = false;
    session->turn_fallback_used = false;
    session->turn_fallback_active = false;
    session->turn_fallback_context = (struct snag_context_choice){0};
    session->active_read_only = false;
    session->active_queued = false;
    session->active_goal = false;
    session->active_goal_id[0] = '\0';
    session->cancel_requested = false;
    session->steering_deferred = false;
    session->policy_stopped = SNAG_POLICY_STOP_NONE;
    session->turn_retry_attempts = 0u;
    session->active_prompt = NULL;
    json_decref(session->active_instructions);
    session->active_instructions = NULL;
    if (session->strings) json_object_del(session->strings, "active_prompt");
    session->active_turn_id[0] = '\0';
    session->active_turn_model[0] = '\0';
    clear_response_state(session);
    clear_compaction_state(session);
}

static bool
current_response(const struct snag_session *session, const json_t *data)
{
    const char *response_id = snag_json_string(data, "response_id");
    const char *turn_id = snag_json_string(data, "turn_id");
    uint64_t cycle;

    return session->response_open && response_id && turn_id &&
           strcmp(response_id, session->active_response_id) == 0 &&
           strcmp(turn_id, session->active_turn_id) == 0 &&
           snag_json_integer_u64(data, "cycle", &cycle) == 0 && cycle == session->active_cycle;
}

static bool
all_pending_finished(const struct snag_session *session)
{
    for (size_t i = 0; i < session->pending_call_count; ++i)
        if (!session->pending_calls[i].finished) return false;
    return true;
}

struct snag_process_state *
snag_session_process(struct snag_session *session, const char *handle)
{
    for (size_t i = 0u; i < session->process_count; ++i)
        if (handle && !strcmp(session->processes[i].handle, handle)) return &session->processes[i];
    return NULL;
}

static void
remove_process(struct snag_session *session, struct snag_process_state *process)
{
    size_t i = (size_t)(process - session->processes);
    --session->process_count;
    memmove(process, process + 1, (session->process_count - i) * sizeof(*process));
    memset(&session->processes[session->process_count], 0, sizeof(*process));
}

static void
process_label(char out[257], const char *text)
{
    size_t n = text ? strlen(text) : 0u;
    if (n > 256u) n = 256u;
    while (n && !snag_utf8_valid((const unsigned char *)text, n, true)) --n;
    if (n) memcpy(out, text, n);
    out[n] = '\0';
}

int
snag_pending_call_from_item(
    const struct snag_response_item *item, const char *cwd, struct snag_pending_call *out)
{
    if (!item || !cwd || !out || item->kind != SNAG_ITEM_TOOL_CALL || !item->name ||
        !json_is_object(item->arguments) || !snag_hex_is_lower(item->call_id, SNAG_ID_HEX_LEN))
        return snag_errno(EINVAL);
    struct snag_pending_call value = {0};
    memcpy(value.call_id, item->call_id, sizeof(value.call_id));
    if (!snag_strcpy(value.tool_name, sizeof(value.tool_name), item->name))
        return snag_errno(EINVAL);
    if (!strcmp(item->name, "write_stdin")) {
        const char *handle = snag_json_string(item->arguments, "handle");
        if (handle && snag_hex_is_lower(handle, SNAG_ID_HEX_LEN))
            memcpy(value.process_handle, handle, sizeof(value.process_handle));
    }
    if (!strcmp(item->name, "exec_command")) {
        memcpy(value.process_handle, item->call_id, sizeof(value.process_handle));
        process_label(value.command, snag_json_string(item->arguments, "command"));
        process_label(value.workdir, snag_json_string(item->arguments, "workdir"));
    }
    if (snag_tool_action_digest(item, cwd, value.action_sha256) < 0) return -1;
    *out = value;
    return 0;
}

int
snag_process_output_decode(const json_t *data, struct snag_buf *bytes)
{
    const char *encoding = snag_json_string(data, "encoding");
    const char *text = snag_json_string(data, "data");
    if (!snag_json_exact_keys(data, "turn_id handle stream offset encoding data") || !encoding ||
        !text)
        return -1;
    if (!strcmp(encoding, "utf8")) return snag_buf_append(bytes, text, strlen(text));
    return !strcmp(encoding, "base64") ? snag_base64_decode(bytes, text) : -1;
}
static int
compact_output_digest(const json_t *output, char out[SNAG_SHA256_HEX_LEN + 1u], size_t *bytes)
{
    /* Native compaction can retain every user message alongside its summary.
     * The encoded byte bound below limits storage independently of item count. */
    if (!json_is_array(output) || json_array_size(output) == 0u) return snag_errno(EINVAL);
    for (size_t i = 0; i < json_array_size(output); ++i) {
        json_t *item = json_array_get(output, i);
        if (!json_is_object(item) || !snag_json_string(item, "type")) return snag_errno(EINVAL);
    }
    return snag_json_digest_bounded(output, 12u * 1024u * 1024u, out, bytes);
}
static bool
valid_trash_name(const struct snag_session *session, const char *name)
{
    if (!name || strlen(name) != SNAG_TRASH_NAME_LEN) return false;
    if (memcmp(name, session->id, SNAG_ID_HEX_LEN) != 0 || name[SNAG_ID_HEX_LEN] != '.')
        return false;
    return snag_hex_is_lower(name + SNAG_ID_HEX_LEN + 1u, SNAG_TRASH_SUFFIX_HEX_LEN);
}
static struct snag_pending_call *
find_pending_call(struct snag_session *session, const char *call_id)
{
    for (size_t i = 0; i < session->pending_call_count; ++i)
        if (strcmp(session->pending_calls[i].call_id, call_id) == 0)
            return &session->pending_calls[i];
    return NULL;
}
static bool
pending_user_id_exists(const struct snag_session *session, const char *id)
{
    for (size_t i = 0; i < session->pending_steering_count; ++i)
        if (strcmp(session->pending_steering[i].steering_id, id) == 0) return true;
    for (size_t i = 0; i < session->pending_queue_count; ++i)
        if (strcmp(session->pending_queue[i].queue_id, id) == 0) return true;
    return false;
}
static int
add_pending_steering(
    struct snag_session *session, const char *id, const char *text, size_t len, uint64_t seq)
{
    struct snag_pending_steering *pending;
    if (session->pending_steering_count == session->pending_steering_capacity) {
        size_t capacity =
            session->pending_steering_capacity ? session->pending_steering_capacity * 2u : 16u;
        struct snag_pending_steering *grown;
        if (capacity < session->pending_steering_capacity) return snag_errno(EOVERFLOW);
        grown = realloc(session->pending_steering, capacity * sizeof(*grown));
        if (!grown) return snag_errno(ENOMEM);
        session->pending_steering = grown;
        session->pending_steering_capacity = capacity;
    }
    pending = &session->pending_steering[session->pending_steering_count];
    memset(pending, 0, sizeof(*pending));
    if (replace_text(session, &pending->text, id, text, SNAG_MAX_STEERING_TEXT) < 0) return -1;
    ++session->pending_steering_count;
    memcpy(pending->steering_id, id, sizeof(pending->steering_id));
    pending->seq = seq;
    pending->received_ms = session->last_time_ms;
    session->pending_steering_bytes += len;
    return 0;
}

/* Workspace-era journals recorded a still-running process inline in the tool
 * result instead of a process state of its own. Replay gives the call back the
 * handle it referenced; the collected counters restart at zero. */
static int
replay_process_add(
    struct snag_session *session, const char *handle, const char *command, const char *workdir)
{
    struct snag_process_state *process;

    if (session->process_count == session->process_capacity) {
        size_t capacity = session->process_capacity ? session->process_capacity * 2u : 8u;
        struct snag_process_state *grown;

        if (capacity < session->process_capacity) return -1;
        grown = realloc(session->processes, capacity * sizeof(*grown));
        if (!grown) return -1;
        memset(grown + session->process_capacity, 0,
            (capacity - session->process_capacity) * sizeof(*grown));
        session->processes = grown;
        session->process_capacity = capacity;
    }
    process = &session->processes[session->process_count++];
    memset(process, 0, sizeof(*process));
    memcpy(process->handle, handle, sizeof(process->handle));
    memcpy(process->command, command, sizeof(process->command));
    memcpy(process->workdir, workdir, sizeof(process->workdir));
    return 0;
}
static int
consume_oldest_queue(struct snag_session *session)
{
    size_t len;
    if (session->pending_queue_count == 0u || !session->pending_queue[0].text)
        return snag_errno(EINVAL);
    len = strlen(session->pending_queue[0].text);
    json_object_del(session->strings, session->pending_queue[0].queue_id);
    json_decref(session->pending_queue[0].content);
    if (session->pending_queue_count > 1u)
        memmove(&session->pending_queue[0], &session->pending_queue[1],
            (session->pending_queue_count - 1u) * sizeof(session->pending_queue[0]));
    --session->pending_queue_count;
    memset(&session->pending_queue[session->pending_queue_count], 0,
        sizeof(session->pending_queue[0]));
    session->pending_queue_bytes -= len;
    return 0;
}

const char *
snag_goal_status_name(enum snag_goal_status status)
{
    switch (status) {
    case SNAG_GOAL_NONE:
        return "none";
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
    }
    return "unknown";
}

bool
snag_goal_unfinished(enum snag_goal_status status)
{
    return status == SNAG_GOAL_ACTIVE || status == SNAG_GOAL_PAUSED || status == SNAG_GOAL_BLOCKED;
}

const json_t *
snag_goal_find(const struct snag_session *session, const char *id)
{
    return id ? json_object_get(session->goals, id) : NULL;
}

const json_t *
snag_goal_select(const struct snag_session *session, const char *id)
{
    if (id && *id) return snag_goal_find(session, id);
    const char *key;
    const json_t *goal, *selected = NULL;
    json_object_foreach(session->goals, key, goal) {
        (void)key;
        if (!snag_goal_unfinished((enum snag_goal_status)json_integer_value(
                json_object_get(goal, "status")))) continue;
        if (selected) return NULL;
        selected = goal;
    }
    return selected;
}

bool
snag_goal_in_context_interval(const struct snag_session *session, const json_t *goal)
{
    uint64_t sequence;
    return !session->context_recovery_seq ||
        (snag_json_integer_u64(goal, "prompt_seq", &sequence) == 0 &&
            sequence > session->context_recovery_seq);
}

enum snag_goal_status
snag_goals_status(const struct snag_session *session)
{
    enum snag_goal_status status = session->goal_status;
    const char *key;
    const json_t *goal;
    bool paused = false, blocked = false;
    json_object_foreach(session->goals, key, goal) {
        (void)key;
        enum snag_goal_status value = (enum snag_goal_status)json_integer_value(
            json_object_get(goal, "status"));
        if (value == SNAG_GOAL_ACTIVE) return value;
        paused |= value == SNAG_GOAL_PAUSED;
        blocked |= value == SNAG_GOAL_BLOCKED;
    }
    return paused ? SNAG_GOAL_PAUSED : blocked ? SNAG_GOAL_BLOCKED : status;
}

/* The last-event scalar projection reads old journals/checkpoints unchanged.
 * Live controllers and consumers use the ID-keyed states, never a selected cursor. */
static json_t *
goal_snapshot(const struct snag_session *s, uint64_t prompt_seq, uint64_t prompt_offset,
    uint64_t blocker_seq)
{
    return json_pack("{s:s,s:s,s:s,s:i,s:b,s:I,s:I,s:s,s:s,s:I,s:I,s:I}",
        "id", s->goal_id, "parent", s->goal_parent_id, "prompt", s->goal_prompt,
        "status", (int)s->goal_status, "locked", s->goal_locked,
        "revision", (json_int_t)s->goal_revision, "turns", (json_int_t)s->goal_turn_count,
        "blocker", s->goal_blocker ? s->goal_blocker : "",
        "wait_for", s->goal_status == SNAG_GOAL_BLOCKED ? snag_goal_wait_for(s) : "",
        "prompt_seq", (json_int_t)prompt_seq, "prompt_offset", (json_int_t)prompt_offset,
        "blocker_seq", (json_int_t)(s->goal_blocker ? blocker_seq : 0u));
}

int
snag_goals_restore(struct snag_session *s, uint64_t prompt_seq, uint64_t prompt_offset,
    uint64_t blocker_seq)
{
    if (s->goals || !s->goal_id[0]) return 0;
    s->goals = json_object();
    json_t *goal = goal_snapshot(s, prompt_seq, prompt_offset, blocker_seq);
    if (!s->goals || !goal) { json_decref(goal); return -1; }
    return json_object_set_new(s->goals, s->goal_id, goal);
}

int
snag_timers_refresh(struct snag_session *s)
{
    const char *id, *earliest_id = NULL;
    const json_t *timer, *earliest = NULL;
    uint64_t due = 0u;
    json_object_foreach(s->timers, id, timer) {
        uint64_t when = (uint64_t)json_integer_value(json_object_get(timer, "due_ms"));
        if (!earliest || when < due) { earliest = timer; earliest_id = id; due = when; }
    }
    if (!earliest) {
        s->timer_id[0] = '\0';
        s->timer_due_ms = 0u;
        s->timer_text = NULL;
        json_object_del(s->strings, "timer_text");
        return 0;
    }
    if (!snag_strcpy(s->timer_id, sizeof(s->timer_id), earliest_id) ||
        json_object_set(s->strings, "timer_text", json_object_get(earliest, "text")) < 0) return -1;
    s->timer_due_ms = due;
    s->timer_text = snag_json_string(s->strings, "timer_text");
    return 0;
}

int
snag_timers_restore(struct snag_session *s, uint64_t source, uint64_t offset)
{
    if (s->timers || !s->timer_id[0]) return 0;
    s->timers = json_object();
    json_t *timer = json_pack("{s:s,s:s,s:I,s:I,s:I,s:I}", "id", s->timer_id,
        "text", s->timer_text, "due_ms", (json_int_t)s->timer_due_ms, "interval_ms", (json_int_t)0,
        "source_seq", (json_int_t)source, "text_offset", (json_int_t)offset);
    if (!s->timers || !timer) { json_decref(timer); return -1; }
    return json_object_set_new(s->timers, s->timer_id, timer);
}

static int
reduce_timer(struct snag_session *s, const char *type, const json_t *data, uint64_t seq)
{
    if (snag_timers_restore(s, 0u, 0u) < 0) return -1;
    const char *id = snag_json_string(data, "timer_id");
    if (!id || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN)) return snag_errno(EINVAL);
    json_t *timers = s->timers ? json_copy(s->timers) : json_object();
    if (!timers) return -1;
    const json_t *old = json_object_get(timers, id);
    if (!strcmp(type, "timer_scheduled")) {
        const char *text = snag_json_string(data, "text");
        uint64_t due = 0u, interval = 0u;
        bool recurring = json_object_get(data, "interval_ms") != NULL;
        if (!snag_json_exact_keys(data, recurring ? "due_ms interval_ms text timer_id" :
                "due_ms text timer_id") ||
            snag_json_integer_u64(data, "due_ms", &due) < 0 || !due || due > INT64_MAX ||
            (recurring && (snag_json_integer_u64(data, "interval_ms", &interval) < 0 ||
                !interval || interval > UINT32_MAX)) ||
            !snag_text_valid(text, 1u, SNAG_MAX_TIMER_TEXT) || snag_text_blank(text)) goto invalid;
        json_t *timer = json_pack("{s:s,s:s,s:I,s:I,s:I,s:I}", "id", id, "text", text,
            "due_ms", (json_int_t)due, "interval_ms", (json_int_t)interval,
            "source_seq", (json_int_t)seq, "text_offset", (json_int_t)(recurring ? 36u : 28u));
        if (!timer || json_object_set_new(timers, id, timer) < 0) goto invalid;
    } else if (!strcmp(type, "input_received")) {
        uint64_t now = 0u, next = 0u;
        if (!old || snag_json_integer_u64(data, "received_at_ms", &now) < 0 ||
            snag_json_integer_u64(data, "next_due_ms", &next) < 0 ||
            strcmp(snag_json_string(data, "origin"), "timer") ||
            json_is_true(json_object_get(data, "read_only")) ||
            strcmp(snag_json_string(data, "text"), snag_json_string(old, "text"))) goto invalid;
        uint64_t due = (uint64_t)json_integer_value(json_object_get(old, "due_ms"));
        uint64_t interval = (uint64_t)json_integer_value(json_object_get(old, "interval_ms"));
        if (now < due) goto invalid;
        if (interval) {
            uint64_t remaining = interval - (now - due) % interval;
            if (now > INT64_MAX - remaining || next != now + remaining) goto invalid;
            json_t *timer = json_copy((json_t *)old);
            if (!timer) goto invalid;
            if (json_object_set_new(timer, "due_ms", json_integer((json_int_t)next)) < 0) {
                json_decref(timer);
                goto invalid;
            }
            if (json_object_set_new(timers, id, timer) < 0) goto invalid;
        } else {
            if (next) goto invalid;
            json_object_del(timers, id);
        }
    } else {
        if (!old || !snag_json_exact_keys(data, "timer_id")) goto invalid;
        json_object_del(timers, id);
    }
    json_decref(s->timers);
    s->timers = timers;
    return snag_timers_refresh(s);
invalid:
    json_decref(timers);
    return snag_errno(EINVAL);
}

static int
load_goal(struct snag_session *s, const json_t *goal)
{
    if (!goal) {
        s->goal_id[0] = '\0';
        s->goal_status = SNAG_GOAL_NONE;
        return 0;
    }
    const char *id = snag_json_string(goal, "id");
    const char *parent = snag_json_string(goal, "parent");
    if (!snag_strcpy(s->goal_id, sizeof(s->goal_id), id) ||
        !snag_strcpy(s->goal_parent_id, sizeof(s->goal_parent_id), parent)) return -1;
    s->goal_status = (enum snag_goal_status)json_integer_value(json_object_get(goal, "status"));
    s->goal_locked = json_is_true(json_object_get(goal, "locked"));
    s->goal_revision = (uint64_t)json_integer_value(json_object_get(goal, "revision"));
    s->goal_turn_count = (uint64_t)json_integer_value(json_object_get(goal, "turns"));
    if (json_object_set(s->strings, "goal_prompt", json_object_get(goal, "prompt")) < 0)
        return -1;
    s->goal_prompt = snag_json_string(s->strings, "goal_prompt");
    const char *blocker = snag_json_string(goal, "blocker");
    if (blocker && *blocker) {
        if (json_object_set(s->strings, "goal_blocker", json_object_get(goal, "blocker")) < 0)
            return -1;
    } else json_object_del(s->strings, "goal_blocker");
    s->goal_blocker = snag_json_string(s->strings, "goal_blocker");
    const char *wait = snag_json_string(goal, "wait_for");
    if (snag_goal_wait_valid(wait) && s->goal_status == SNAG_GOAL_BLOCKED) {
        if (json_object_set(s->strings, "goal_wait_for", json_object_get(goal, "wait_for")) < 0)
            return -1;
    } else json_object_del(s->strings, "goal_wait_for");
    return 0;
}

/* Shared snapshots can contain task text in both arguments and instructions.
 * Isolated goal turns use only their own selections since the last stop. */
bool
snag_skill_in_scope(const struct snag_session *session, const json_t *entry)
{
    const json_t *fence = json_object_get(entry, "goal_fence");
    if (!snag_goal_scope_active(session)) return !fence;
    return fence && !strcmp(snag_json_string(entry, "goal_id"), session->active_goal_id);
}

bool
snag_skill_binding_active(const struct snag_session *session, const json_t *entry)
{
    const json_t *fence = json_object_get(entry, "goal_fence");
    if (fence && (uint64_t)json_integer_value(fence) != session->goal_policy_fence_seq) {
        return false;
    }
    const char *visit = snag_json_string(entry, "visit_id");
    const char *current = snag_json_string(session->work_context, "id");
    if (visit && *visit) return current && !strcmp(visit, current);
    const json_t *ids = json_object_get(entry, "goal_ids");
    if (ids) {
        for (size_t i = 0u; i < json_array_size(ids); ++i) {
            const json_t *saved = snag_goal_find(session,
                json_string_value(json_array_get(ids, i)));
            if (snag_goal_unfinished((enum snag_goal_status)json_integer_value(
                    json_object_get(saved, "status")))) return true;
        }
        return false;
    }
    const char *goal = snag_json_string(entry, "goal_id");
    if (goal && *goal) {
        const json_t *saved = snag_goal_find(session, goal);
        return saved ? snag_goal_unfinished((enum snag_goal_status)json_integer_value(
            json_object_get(saved, "status"))) : snag_goal_unfinished(session->goal_status) &&
            !strcmp(goal, session->goal_id);
    }
    const char *turn = snag_json_string(entry, "turn_id");
    if (json_object_get(entry, "query_only")) {
        return session->active_read_only && !strcmp(turn, session->active_turn_id);
    }
    const char *back = snag_json_string(session->work_context, "return_turn_id");
    return turn && (!strcmp(turn, session->active_turn_id) || session->active_read_only ||
        (back && !strcmp(turn, back)));
}

/* An idle task remains available for inspection or retry. A visit can
 * temporarily replace its guidance, and a query can shadow either one. */
bool
snag_skill_binding_visible(const struct snag_session *session, const json_t *entry)
{
    if (!snag_skill_in_scope(session, entry)) return false;
    bool query = json_object_get(entry, "query_only");
    if (!snag_skill_binding_active(session, entry)) {
        return !session->active_turn && snag_skill_turn_binding(entry) && !query &&
            !snag_json_string(session->work_context, "id");
    }
    if (query || snag_goal_scope_active(session)) return true;
    bool parent = snag_json_string(session->work_context, "id") &&
        !json_object_get(entry, "visit_id");
    if (!parent && !session->active_read_only) return true;
    for (size_t i = 0; i < json_array_size(session->active_skills); ++i) {
        const json_t *other = json_array_get(session->active_skills, i);
        bool nearer = json_object_get(other, "query_only") ||
            (parent && json_object_get(other, "visit_id"));
        if (nearer &&
            snag_skill_binding_active(session, other) && snag_skill_same_invocation(entry, other)) {
            return false;
        }
    }
    return true;
}

bool
snag_goal_scope_active(const struct snag_session *session)
{
    return session && session->active_goal_id[0] && session->goal_policy_fence_seq;
}

bool
snag_goal_policy_held(const json_t *goal)
{
    const char *wait = snag_json_string(goal, "wait_for");
    return json_integer_value(json_object_get(goal, "status")) == SNAG_GOAL_BLOCKED &&
        wait && !strcmp(wait, SNAG_GOAL_POLICY_WAIT);
}

bool
snag_goal_wait_valid(const char *wait_for)
{
    if (!snag_text_valid(wait_for, 1u, SNAG_MAX_GOAL_BLOCKER)) return false;
    for (const unsigned char *p = (const unsigned char *)wait_for; *p; ++p)
        if (*p < 32u || *p == 127u) return false;
    if (!strcmp(wait_for, "operator") || !strcmp(wait_for, "timer")) return true;
    const char *target;
    if (!strncmp(wait_for, "irc: ", 5u)) {
        target = wait_for + 5u;
        const char *slash = strrchr(target, '/');
        return slash && slash > target && slash[1] && !strchr(target, ' ');
    }
    if (!strncmp(wait_for, "process: ", 9u))
        target = wait_for + 9u;
    else if (!strncmp(wait_for, "external: ", 10u))
        target = wait_for + 10u;
    else
        return false;
    return *target && !snag_text_blank(target) && *target != ' ' &&
           target[strlen(target) - 1u] != ' ';
}

const char *
snag_goal_wait_for(const struct snag_session *session)
{
    const char *wait_for = snag_json_string(session->strings, "goal_wait_for");
    return wait_for ? wait_for : "unspecified (older goal record)";
}

/* Sent host snapshots contain data, never instruction or tool items. */
static bool
host_context_valid(const json_t *snapshot)
{
    size_t count = json_array_size(snapshot);
    if (!json_is_array(snapshot) || count < 2u) return false;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *item = json_array_get(snapshot, i);
        const char *role = snag_json_string(item, "role");
        const char *text = snag_json_string(item, "content");
        if (!snag_json_exact_keys(item, "role content") || !role || strcmp(role, "user") ||
            !snag_text_valid(text, 1u, SNAG_MAX_EVENT_LINE))
            return false;
        if ((!i && strcmp(text, SNAG_HOST_CONTEXT_BEGIN)) ||
            (i == count - 1u && strcmp(text, SNAG_HOST_CONTEXT_END)))
            return false;
    }
    return true;
}

/* Typed parts extend the original text/timing event fields. */
static bool
input_fields_valid(const json_t *data, const char *keys)
{
    const json_t *content = json_object_get(data, "content");
    char fields[256];
    if (content) {
        if (!snag_media_content_valid(content)) return false;
        int n = snprintf(fields, sizeof(fields), "%s content", keys);
        if (n < 0 || (size_t)n >= sizeof(fields)) return false;
        keys = fields;
    }
    return snag_json_exact_keys(data, keys);
}

/* Current journals record instruction paths as an array of strings.
 * Workspace-era turns recorded objects with bytes/path/sha256; both shapes are
 * accepted here, and the recorded paths stay duplicate-free. */
static int
legacy_instructions_metadata_valid(const json_t *array, char *error, size_t error_size)
{
    size_t count;

    if (!json_is_array(array)) goto invalid;
    count = json_array_size(array);
    for (size_t i = 0; i < count; ++i) {
        const json_t *value = json_array_get(array, i);
        const char *path;

        if (json_is_object(value)) {
            uint64_t bytes;
            const char *sha256;
            if (!snag_json_exact_keys(value, "bytes path sha256") ||
                snag_json_integer_u64(value, "bytes", &bytes) < 0 ||
                !(sha256 = snag_json_string(value, "sha256")) ||
                !snag_hex_is_lower(sha256, SNAG_SHA256_HEX_LEN))
                goto invalid;
            path = snag_json_string(value, "path");
        } else if (json_is_string(value)) {
            path = json_string_value(value);
        } else {
            goto invalid;
        }
        if (!path || !snag_path_root_len(path) || strlen(path) > SNAG_PATH_MAX_BYTES ||
            !snag_utf8_valid((const unsigned char *)path, strlen(path), true))
            goto invalid;
        for (size_t j = 0; j < i; ++j) {
            const json_t *other = json_array_get(array, j);
            const char *other_path =
                json_is_object(other) ? snag_json_string(other, "path")
                                      : (json_is_string(other) ? json_string_value(other) : NULL);
            if (other_path && strcmp(other_path, path) == 0) goto invalid;
        }
    }
    return 0;
invalid:
    return snag_fail(error, error_size, EINVAL, "invalid or duplicate instruction path metadata");
}

/* Host-supplied voice provenance accompanies the existing queued input. It
 * does not authenticate a speaker or expand the coding session's authority. */
static bool
voice_source_valid(const json_t *voice)
{
    static const char *const keys[] = {"connection_id", "input_id", "response_id", "call_id",
        "provider", "model", "transcript", "request"};
    if (!snag_json_exact_keys(voice,
            "connection_id input_id response_id call_id provider model transcript request") ||
        !snag_hex_is_lower(snag_json_string(voice, "connection_id"), SNAG_ID_HEX_LEN))
        return false;
    for (size_t i = 1u; i < 4u; ++i)
        if (!snag_text_valid(
                snag_json_string(voice, keys[i]), 1u, (SNAG_MAX_PROVIDER_ID + 1u) - 1u))
            return false;
    return snag_text_valid(snag_json_string(voice, "provider"), 1u,
               (SNAG_CONFIG_PROVIDER_NAME_MAX + 1u) - 1u) &&
           snag_text_valid(snag_json_string(voice, "model"), 1u, (SNAG_MODEL_MAX_BYTES)-1u) &&
           snag_text_valid(snag_json_string(voice, "transcript"), 1u, (SNAG_MAX_QUEUED_TEXT)-1u) &&
           snag_text_valid(snag_json_string(voice, "request"), 1u, (SNAG_MAX_QUEUED_TEXT)-1u);
}

static int
voice_queue_id(const json_t *voice, char id[SNAG_ID_HEX_LEN + 1u])
{
    json_t *key = json_pack("{s:s,s:s}", "connection_id", snag_json_string(voice, "connection_id"),
        "input_id", snag_json_string(voice, "input_id"));
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    int rc = key ? snag_json_digest(key, digest) : -1;
    json_decref(key);
    if (!rc) {
        memcpy(id, digest, SNAG_ID_HEX_LEN);
        id[SNAG_ID_HEX_LEN] = 0;
    }
    return rc;
}

/* Counts and lineage always describe the request actually measured. */
static void
context_meter_set(struct snag_session *session, uint64_t tokens)
{
    session->context_meter = session->active_accounting;
    session->context_meter.input_tokens = tokens;
}

/* A refused transition aborts the process, so its message is printed once and lost with the
 * terminal. Persisting it beside the session makes the next occurrence self-capturing instead of
 * needing somebody to keep a scrollback: this never changes the refusal path, so every error here
 * is ignored. */
static void
record_refusal(const struct snag_session *session, const char *detail)
{
    char *path;
    FILE *log;

    if (!session || !session->cwd || !detail) return;
    path = snag_path_join(session->cwd, "refusals.log");
    if (!path) return;
    log = fopen(path, "a");
    free(path);
    if (!log) return;
    (void)fprintf(log, "%s\n", detail);
    (void)fclose(log);
}

const char *
snag_context_mode_name(enum snag_context_mode mode)
{
    switch (mode) {
    case SNAG_CONTEXT_MODE_DEFAULT:
        return "default";
    case SNAG_CONTEXT_MODE_MAX:
        return "max";
    case SNAG_CONTEXT_MODE_TOKENS:
        return "tokens";
    }
    return "default";
}

int
snag_context_mode_parse(const char *name, enum snag_context_mode *mode)
{
    if (!name || !mode) return -1;
    if (strcmp(name, "default") == 0)
        *mode = SNAG_CONTEXT_MODE_DEFAULT;
    else if (strcmp(name, "max") == 0)
        *mode = SNAG_CONTEXT_MODE_MAX;
    else if (strcmp(name, "tokens") == 0)
        *mode = SNAG_CONTEXT_MODE_TOKENS;
    else
        return -1;
    return 0;
}

bool
snag_context_choice_valid(enum snag_context_mode mode, uint64_t tokens)
{
    switch (mode) {
    case SNAG_CONTEXT_MODE_DEFAULT:
    case SNAG_CONTEXT_MODE_MAX:
        return tokens == 0u;
    case SNAG_CONTEXT_MODE_TOKENS:
        return tokens > 0u && tokens <= SNAG_CONFIG_TOKEN_LIMIT_MAX;
    }
    return false;
}

static bool
download_queue_entry_valid(const json_t *entry)
{
    const char *id = snag_json_string(entry, "id");
    const char *path = snag_json_string(entry, "path");
    const char *name = snag_json_string(entry, "name");
    const char *sha = snag_json_string(entry, "sha256");
    json_int_t bytes = json_integer_value(json_object_get(entry, "bytes"));
    json_int_t mtime = json_integer_value(json_object_get(entry, "mtime"));
    json_int_t queued = json_integer_value(json_object_get(entry, "queued_ms"));

    return snag_json_exact_keys(entry, "id path name bytes mtime sha256 queued_ms") && id &&
           snag_hex_is_lower(id, SNAG_ID_HEX_LEN) &&
           snag_text_valid(path, 1u, SNAG_PATH_MAX_BYTES) && snag_path_root_len(path) &&
           snag_text_valid(name, 1u, SNAG_NAME_MAX_BYTES) && sha &&
           snag_hex_is_lower(sha, SNAG_SHA256_HEX_LEN) &&
           json_is_integer(json_object_get(entry, "bytes")) && bytes >= 0 &&
           json_is_integer(json_object_get(entry, "mtime")) && mtime >= 0 &&
           json_is_integer(json_object_get(entry, "queued_ms")) && queued >= 0;
}

static int
download_queue_add(struct snag_session *session, const json_t *data)
{
    if (!download_queue_entry_valid(data)) return snag_errno(EINVAL);
    if (!session->download_queue) {
        session->download_queue = json_array();
        if (!session->download_queue) return -1;
    }
    for (size_t i = 0; i < json_array_size(session->download_queue); ++i) {
        const char *id = snag_json_string(json_array_get(session->download_queue, i), "id");
        if (id && !strcmp(id, snag_json_string(data, "id"))) return snag_errno(EEXIST);
    }
    return json_array_append_new(session->download_queue, json_incref((json_t *)data)) < 0 ? -1 : 0;
}

static int
download_queue_remove(struct snag_session *session, const json_t *data)
{
    const char *id = snag_json_string(data, "id");
    if (!snag_json_exact_keys(data, "id reason") || !id ||
        !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
        !snag_text_valid(snag_json_string(data, "reason"), 0u, 1024u))
        return snag_errno(EINVAL);
    if (!session->download_queue) return snag_errno(ENOENT);
    for (size_t i = 0; i < json_array_size(session->download_queue); ++i) {
        const char *item = snag_json_string(json_array_get(session->download_queue, i), "id");
        if (item && !strcmp(item, id))
            return json_array_remove(session->download_queue, i) < 0 ? -1 : 0;
    }
    return snag_errno(ENOENT);
}

static int
download_queue_clear(struct snag_session *session, const json_t *data)
{
    if (!snag_json_exact_keys(data, "reason") ||
        !snag_text_valid(snag_json_string(data, "reason"), 0u, 1024u))
        return snag_errno(EINVAL);
    json_decref(session->download_queue);
    session->download_queue = json_array();
    return session->download_queue ? 0 : -1;
}

bool
snag_fork_goals_valid(const json_t *rows, bool mapped)
{
    if (!json_array_size(rows)) return false;
    json_t *originals = json_object();
    json_t *children = mapped ? json_object() : NULL;
    bool valid = originals && (!mapped || children);
    const char *fields = mapped
        ? "id status revision locked parent replaced_by objective token_budget child_id"
        : "id status revision locked parent replaced_by objective token_budget";
    size_t i;
    const json_t *row;
    json_array_foreach((json_t *)rows, i, row) {
        const char *id = snag_json_bounded_string(json_object_get(row, "id"), SNAG_ID_HEX_LEN);
        const char *status = snag_json_bounded_string(json_object_get(row, "status"), 16u);
        const char *text = snag_json_bounded_string(json_object_get(row, "objective"),
            SNAG_MAX_GOAL_PROMPT);
        const json_t *budget = json_object_get(row, "token_budget");
        const json_t *parent = json_object_get(row, "parent");
        const json_t *replaced = json_object_get(row, "replaced_by");
        const char *parent_id = snag_json_bounded_string(parent, SNAG_ID_HEX_LEN);
        const char *replacement = snag_json_bounded_string(replaced, SNAG_ID_HEX_LEN);
        const char *child = snag_json_bounded_string(json_object_get(row, "child_id"),
            SNAG_ID_HEX_LEN);
        uint64_t revision;
        const json_t *earlier = parent_id ? json_object_get(originals, parent_id) : NULL;
        const char *parent_replacement = snag_json_string(earlier, "replaced_by");
        if (!valid || !snag_json_exact_keys(row, fields) || !id ||
            !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) || json_object_get(originals, id) ||
            !snag_string_in(status, "active paused blocked completed cancelled replaced "
                "usage_limited budget_limited") ||
            !snag_text_valid(text, 1u, SNAG_MAX_GOAL_PROMPT) || snag_text_blank(text) ||
            !json_is_boolean(json_object_get(row, "locked")) ||
            snag_json_integer_u64(row, "revision", &revision) < 0 || !revision ||
            (!json_is_null(budget) && (!json_is_integer(budget) ||
                json_integer_value(budget) <= 0)) ||
            (!json_is_null(parent) && (!parent_replacement || strcmp(parent_replacement, id))) ||
            (!json_is_null(replaced) && (!replacement ||
                !snag_hex_is_lower(replacement, SNAG_ID_HEX_LEN))) ||
            (!strcmp(status, "replaced") != (replacement != NULL)) ||
            json_object_set(originals, id, (json_t *)row) < 0 ||
            (mapped && (!child || !snag_hex_is_lower(child, SNAG_ID_HEX_LEN) ||
                json_object_get(children, child) || json_object_set_new(children, child,
                    json_true()) < 0))) {
            valid = false;
            break;
        }
    }
    if (valid) json_array_foreach((json_t *)rows, i, row) {
        const char *id = snag_json_string(row, "id");
        const char *next = snag_json_string(row, "replaced_by");
        const char *previous = next ?
            snag_json_string(json_object_get(originals, next), "parent") : NULL;
        if ((next && (!previous || strcmp(previous, id))) ||
            (mapped && json_object_get(children, id))) {
            valid = false;
            break;
        }
    }
    json_decref(originals);
    json_decref(children);
    return valid;
}

static void
fork_hash_field(struct snag_sha256 *sha, const char *text)
{
    uint64_t length = strlen(text);
    unsigned char be[8];
    for (size_t i = 0u; i < sizeof(be); ++i)
        be[sizeof(be) - 1u - i] = (unsigned char)(length >> (8u * i));
    snag_sha256_update(sha, be, sizeof(be));
    snag_sha256_update(sha, text, (size_t)length);
}

void
snag_session_fork_pair_hash(const char *user, const char *assistant,
    char out[SNAG_SHA256_HEX_LEN + 1u])
{
    struct snag_sha256 sha;
    snag_sha256_init(&sha);
    fork_hash_field(&sha, "user");
    fork_hash_field(&sha, user);
    fork_hash_field(&sha, "assistant");
    fork_hash_field(&sha, assistant);
    snag_sha256_final_hex(&sha, out);
}

void
snag_session_fork_rows_hash(const json_t *rows, char out[SNAG_SHA256_HEX_LEN + 1u])
{
    struct snag_sha256 sha;
    snag_sha256_init(&sha);
    size_t i;
    const json_t *row;
    json_array_foreach((json_t *)rows, i, row) {
        fork_hash_field(&sha, snag_json_string(row, "role"));
        fork_hash_field(&sha, snag_json_string(row, "text"));
    }
    snag_sha256_final_hex(&sha, out);
}

static bool
fork_rows_valid(const json_t *data, const char *address, const char *child, bool persisted)
{
    const char *fields = persisted ?
        "version child source watermark operation address rows seed_sha256 snapshot_sha256" :
        "version child source watermark operation address rows";
    if (!snag_json_arg_keys(data, fields, "goal_set_revision goals", NULL, 0u) ||
        json_integer_value(json_object_get(data, "version")) != 3)
        return false;
    const char *seat = snag_json_bounded_string(json_object_get(data, "address"), 64u);
    if (!seat || seat[0] < 'a' || seat[0] > 'z' ||
        strspn(seat, "abcdefghijklmnopqrstuvwxyz0123456789") != strlen(seat) ||
        (address && strcmp(seat, address)))
        return false;
    bool lead = !strcmp(seat, "lead");
    const char *dst = snag_json_bounded_string(json_object_get(data, "child"), SNAG_ID_HEX_LEN);
    const char *src = snag_json_bounded_string(json_object_get(data, "source"), SNAG_ID_HEX_LEN);
    const char *op = snag_json_bounded_string(json_object_get(data, "operation"), SNAG_ID_HEX_LEN);
    if (!dst || !src || !op || !snag_hex_is_lower(dst, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(src, SNAG_ID_HEX_LEN) || !snag_hex_is_lower(op, SNAG_ID_HEX_LEN) ||
        !strcmp(dst, src) || !strcmp(dst, op) || !strcmp(src, op) || (child && strcmp(dst, child)))
        return false;

    const json_t *watermark = json_object_get(data, "watermark");
    const char *sha = snag_json_bounded_string(json_object_get(watermark, "sha256"),
        SNAG_SHA256_HEX_LEN);
    uint64_t seq, end;
    if (!snag_json_exact_keys(watermark, "seq end sha256") ||
        snag_json_integer_u64(watermark, "seq", &seq) < 0 || seq < (lead ? 2u : 1u) ||
        snag_json_integer_u64(watermark, "end", &end) < 0 ||
        end < SNAG_BINARY_HEADER_SIZE || end > INT64_MAX ||
        !sha || !snag_hex_is_lower(sha, SNAG_SHA256_HEX_LEN))
        return false;

    const json_t *rows = json_object_get(data, "rows");
    const json_t *goals = json_object_get(data, "goals");
    const json_t *goal_revision = json_object_get(data, "goal_set_revision");
    if (!json_is_array(rows) || (lead && !json_array_size(rows)) ||
        ((goals == NULL) != (goal_revision == NULL)))
        return false;
    uint64_t revision;
    if (goals && (!lead || snag_json_integer_u64(data, "goal_set_revision", &revision) < 0 ||
            !revision || revision > seq || !snag_fork_goals_valid(goals, persisted)))
        return false;
    size_t i, bytes = 0u;
    const json_t *row;
    json_array_foreach((json_t *)rows, i, row) {
        const char *role = snag_json_bounded_string(json_object_get(row, "role"), 9u);
        const char *text = snag_json_bounded_string(json_object_get(row, "text"), 16u * 1024u);
        size_t length = json_string_length(json_object_get(row, "text"));
        if (!snag_json_exact_keys(row, "role text") || !snag_string_in(role, "user assistant") ||
            !text ||
            length + 5u > SNAG_FORK_SEED_BYTES - bytes)
            return false;
        bytes += length + 5u;
    }
    if (!persisted) return true;

    const char *seed = snag_json_bounded_string(json_object_get(data, "seed_sha256"),
        SNAG_SHA256_HEX_LEN);
    const char *snapshot = snag_json_bounded_string(json_object_get(data, "snapshot_sha256"),
        SNAG_SHA256_HEX_LEN);
    if (!seed || !snag_hex_is_lower(seed, SNAG_SHA256_HEX_LEN) || !snapshot) return false;
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    snag_session_fork_rows_hash(rows, digest);
    if (strcmp(snapshot, digest)) return false;
    json_array_foreach((json_t *)goals, i, row) {
        const char *id = snag_json_string(row, "child_id");
        if (!strcmp(id, dst) || !strcmp(id, src) || !strcmp(id, op)) return false;
    }
    return true;
}

bool
snag_session_fork_seed_valid(const json_t *seed, const char *address)
{
    return fork_rows_valid(seed, address, NULL, false);
}

bool
snag_session_fork_valid(const json_t *data, const char *child)
{
    uint64_t version;
    if (json_integer_value(json_object_get(data, "version")) == 3)
        return fork_rows_valid(data, NULL, child, true);
    const char *fields = "version child source watermark operation user assistant snapshot_sha256 "
        "request_id turn_id response_id item_id";
    const char *goal_fields = "version child source watermark operation user assistant "
        "snapshot_sha256 request_id turn_id response_id item_id goal_set_revision goals "
        "seed_sha256";
    if (snag_json_integer_u64(data, "version", &version) < 0 || (version != 1u && version != 2u) ||
        !snag_json_exact_keys(data, version == 2u ? goal_fields : fields))
        return false;
    const char *names[] = {"child", "source", "operation", "request_id", "turn_id",
        "response_id", "item_id"};
    const char *ids[sizeof(names) / sizeof(*names)];
    for (size_t i = 0u; i < sizeof(names) / sizeof(*names); ++i) {
        ids[i] = snag_json_string(data, names[i]);
        if (!ids[i] || !snag_hex_is_lower(ids[i], SNAG_ID_HEX_LEN)) return false;
        for (size_t j = 0u; j < i; ++j)
            if (!strcmp(ids[i], ids[j])) return false;
    }
    if (child && strcmp(ids[0], child)) return false;
    const json_t *watermark = json_object_get(data, "watermark");
    const char *source_sha256 = snag_json_string(watermark, "sha256");
    const char *snapshot_sha256 = snag_json_string(data, "snapshot_sha256");
    uint64_t seq, end;
    if (!snag_json_exact_keys(watermark, "seq end sha256") ||
        snag_json_integer_u64(watermark, "seq", &seq) < 0 || seq < 2u ||
        snag_json_integer_u64(watermark, "end", &end) < 0 ||
        end < SNAG_BINARY_HEADER_SIZE || end > INT64_MAX ||
        !source_sha256 || !snag_hex_is_lower(source_sha256, SNAG_SHA256_HEX_LEN) ||
        !snapshot_sha256 || !snag_hex_is_lower(snapshot_sha256, SNAG_SHA256_HEX_LEN))
        return false;
    if (version == 2u) {
        uint64_t revision;
        const json_t *goals = json_object_get(data, "goals");
        const char *seed = snag_json_bounded_string(json_object_get(data, "seed_sha256"),
            SNAG_SHA256_HEX_LEN);
        if (!seed || !snag_hex_is_lower(seed, SNAG_SHA256_HEX_LEN) ||
            snag_json_integer_u64(data, "goal_set_revision", &revision) < 0 ||
            !revision || revision > seq || !snag_fork_goals_valid(goals, true))
            return false;
        size_t i;
        const json_t *row;
        json_array_foreach((json_t *)goals, i, row) {
            const char *child_id = snag_json_string(row, "child_id");
            for (size_t j = 0u; j < sizeof(names) / sizeof(*names); ++j)
                if (!strcmp(child_id, ids[j])) return false;
        }
    }
    const char *user = snag_json_string(data, "user");
    const char *assistant = snag_json_string(data, "assistant");
    return user && assistant && snag_text_valid(user, 1u, 16u * 1024u) &&
        snag_text_valid(assistant, 1u, 16u * 1024u) &&
        strlen(user) == json_string_length(json_object_get(data, "user")) &&
        strlen(assistant) == json_string_length(json_object_get(data, "assistant"));
}

size_t
snag_session_fork_goals_offset(const json_t *event)
{
    const json_t *rows = json_object_get(event, "rows");
    if (!rows) {
        return SNAG_BINARY_FORK_GOALS_OFFSET +
            json_string_length(json_object_get(event, "user")) +
            json_string_length(json_object_get(event, "assistant"));
    }
    size_t result = SNAG_BINARY_FORK_ROW_GOALS_OFFSET +
        json_string_length(json_object_get(event, "address"));
    size_t i;
    const json_t *row;
    json_array_foreach((json_t *)rows, i, row)
        result += 5u + json_string_length(json_object_get(row, "text"));
    return result;
}

static int
restore_fork_goals(struct snag_session *s, const json_t *event)
{
    const json_t *rows = json_object_get(event, "goals");
    json_t *ids = json_object();
    json_t *goals = json_object();
    int rc = -1;
    if (!ids || !goals) goto done;
    size_t i;
    const json_t *row;
    json_array_foreach((json_t *)rows, i, row) {
        if (json_object_set(ids, snag_json_string(row, "id"), json_object_get(row, "child_id")) < 0)
            goto done;
    }
    size_t offset = snag_session_fork_goals_offset(event);
    json_array_foreach((json_t *)rows, i, row) {
        const char *child_id = snag_json_string(row, "child_id");
        const char *status = snag_json_string(row, "status");
        const char *parent = json_string_value(
            json_object_get(ids, snag_json_string(row, "parent")));
        const char *replacement = json_string_value(
            json_object_get(ids, snag_json_string(row, "replaced_by")));
        enum snag_goal_status copied = !strcmp(status, "completed") ? SNAG_GOAL_COMPLETED :
            snag_string_in(status, "replaced cancelled") ? SNAG_GOAL_CANCELLED : SNAG_GOAL_PAUSED;
        json_t *objective = json_object_get(row, "objective");
        offset += SNAG_BINARY_FORK_GOAL_OBJECTIVE_OFFSET;
        json_t *goal = json_pack("{s:s,s:s,s:O,s:i,s:O,s:O,s:i,s:s,s:s,s:i,s:I,s:i}",
            "id", child_id, "parent", parent ? parent : "", "prompt", objective,
            "status", (int)copied, "locked", json_object_get(row, "locked"),
            "revision", json_object_get(row, "revision"), "turns", 0,
            "blocker", "", "wait_for", "", "prompt_seq", 2,
            "prompt_offset", (json_int_t)offset, "blocker_seq", 0);
        if (!goal || (replacement && snag_json_set_new(goal, "replaced_by",
                json_string(replacement)) < 0)) {
            json_decref(goal);
            goto done;
        }
        if (json_object_set_new(goals, child_id, goal) < 0) goto done;
        offset += json_string_length(objective);
    }
    s->goals = goals;
    goals = NULL;
    rc = 0;
done:
    json_decref(goals);
    json_decref(ids);
    return rc;
}

static int
apply_event(struct snag_session *, const char *, const json_t *, uint64_t, bool, bool,
    char *, size_t);

static int
apply_event_one(struct snag_session *session, const char *type, const json_t *data, uint64_t seq,
    bool live, bool importing, char *error, size_t error_size)
{
    uint64_t n;
    const char *event_turn_id = snag_json_string(data, "turn_id");
    bool current_turn =
        session->active_turn && event_turn_id && !strcmp(event_turn_id, session->active_turn_id);

    /* A refused transition names the clause that failed and the call it concerned,
     * so a crash report is diagnostic without a debug build: every rejection below
     * sets clause before jumping to invalid. */
    const char *clause = NULL;
    const char *diag_call = NULL;
    const char *diag_status = NULL;

    if (!strcmp(type, "pinned_commands_updated")) {
        json_t *jobs = json_object_get(data, "commands");
        if (!snag_json_exact_keys(data, "commands") ||
            !snag_pinned_commands_valid(jobs)) goto invalid;
        json_decref(session->pinned_commands);
        session->pinned_commands = json_incref(jobs);
    } else if (!strcmp(type, "skills_updated")) {
        json_t *active = json_object_get(data, "active");
        if (!snag_skill_bindings_valid(active)) goto invalid;
        const char *policy = snag_json_string(data, "policy_digest");
        uint64_t revoked = 0;
        if (json_object_get(data, "revoked_seq") &&
            (snag_json_integer_u64(data, "revoked_seq", &revoked) < 0 || revoked > seq)) {
            goto invalid;
        }
        if (policy && *policy && (strlen(policy) != SNAG_SHA256_HEX_LEN ||
            !snag_hex_is_lower(policy, SNAG_SHA256_HEX_LEN))) goto invalid;
        json_decref(session->active_skills);
        session->active_skills = json_incref(active);
    } else if (!strcmp(type, "download_queued")) {
        if (download_queue_add(session, data) < 0) goto invalid;
    } else if (!strcmp(type, "download_removed")) {
        if (download_queue_remove(session, data) < 0) goto invalid;
    } else if (!strcmp(type, "downloads_cleared")) {
        if (download_queue_clear(session, data) < 0) goto invalid;
    } else if (strcmp(type, "session_created") == 0) {
        const char *effort = snag_json_string(data, "default_effort");
        const char *model = snag_json_string(data, "default_model");
        const char *provider = snag_json_string(data, "default_provider");
        const char *protocol = snag_json_string(data, "protocol");
        const char *cwd = snag_json_string(data, "cwd");

        /* Format 2 stored the session's working directory as `workspace`. The
         * workspace feature is gone, so that value maps onto the current cwd
         * and has no other role; the record stays replayable. */
        if (seq != 1 || snag_json_integer_u64(data, "format", &n) < 0) goto invalid;
        session->format_version = (unsigned int)n;
        if (n == 2u) {
            if (!snag_json_exact_keys(data,
                    "default_effort default_model default_provider format protocol workspace"))
                goto invalid;
            cwd = snag_json_string(data, "workspace");
            session->legacy_journal = true;
        } else if ((n != 3u && n != 4u) ||
                   !snag_json_exact_keys(
                       data, "default_effort default_model default_provider format protocol cwd")) {
            goto invalid;
        }
        if (!protocol || strcmp(protocol, "responses") != 0 ||
            !snag_text_valid(effort, 1u, sizeof(session->default_effort) - 1u) ||
            !snag_text_valid(model, 1u, sizeof(session->default_model) - 1u) ||
            !snag_text_valid(provider, 1u, SNAG_CONFIG_PROVIDER_NAME_MAX) ||
            !snag_path_root_len(cwd) || !snag_text_valid(cwd, 0u, SNAG_PATH_MAX_BYTES))
            goto invalid;
        if (replace_text(session, &session->cwd, "cwd", cwd, SNAG_PATH_MAX_BYTES) < 0) return -1;
        if (snag_json_set_new(session->strings, "irc_snapshot", json_string("")) < 0) return -1;
        if (!snag_strcpy(session->default_effort, sizeof(session->default_effort), effort) ||
            !snag_strcpy(session->default_model, sizeof(session->default_model), model) ||
            !snag_strcpy(session->default_provider, sizeof(session->default_provider), provider))
            goto invalid;
    } else if (!strcmp(type, "session_forked")) {
        if (seq != 2u || session->fork || session->turn_count || session->active_turn ||
            session->pending_input || !snag_session_fork_valid(data, session->id)) goto invalid;
        if (json_object_get(data, "goals")) {
            if (!session->goal_work_enabled || session->goals) goto invalid;
            if (restore_fork_goals(session, data) < 0) return -1;
        }
        session->fork = json_deep_copy(data);
        if (!session->fork) return -1;
    } else if (session->delete_requested) {
        goto invalid;
    } else if (strcmp(type, "session_named") == 0) {
        const char *name = snag_json_string(data, "name");
        if (!snag_json_exact_keys(data, "name") || !snag_session_name_valid(name)) goto invalid;
        if (replace_text(session, &session->name, "name", name, SNAG_PATH_MAX_BYTES) < 0) return -1;
    } else if (strcmp(type, "session_options") == 0) {
        const json_t *args = json_object_get(data, "args");
        if (!snag_json_exact_keys(data, "args") || !snag_session_options_valid(args)) goto invalid;
        if (snag_json_set_new(session->strings, "resume_options", json_deep_copy(args)) < 0)
            return -1;
    } else if (strcmp(type, "audio_usage") == 0) {
        /* Auxiliary billing is retained for inspection only. It changes no
         * coding context, token counters, queue or executor state. */

        const char *operation = snag_json_string(data, "operation");
        if (!snag_json_exact_keys(data, "operation provider model report") || !operation ||
            strcmp(operation, "dictation") ||
            !snag_text_valid(snag_json_string(data, "provider"), 1u,
                (SNAG_CONFIG_PROVIDER_NAME_MAX + 1u) - 1u) ||
            !snag_text_valid(snag_json_string(data, "model"), 1u, (SNAG_MODEL_MAX_BYTES)-1u) ||
            !snag_text_valid(snag_json_string(data, "report"), 1u, (256u * 1024u) - 1u))
            goto invalid;
    } else if (!strcmp(type, "voice_transfer_record")) {
        if (!snag_json_exact_keys(data,
                "transfer_id target_session_id source_session_id source_seq source_type data") ||
            !snag_hex_is_lower(snag_json_string(data, "transfer_id"), SNAG_ID_HEX_LEN) ||
            !snag_hex_is_lower(snag_json_string(data, "target_session_id"), SNAG_ID_HEX_LEN) ||
            !snag_hex_is_lower(snag_json_string(data, "source_session_id"), SNAG_ID_HEX_LEN) ||
            snag_json_integer_u64(data, "source_seq", &n) < 0 || !n ||
            !snag_text_valid(snag_json_string(data, "source_type"), 1u, SNAG_MAX_EVENT_LINE) ||
            snag_string_in(snag_json_string(data, "source_type"),
                "voice_transfer_record voice_transfer_sealed") ||
            !json_is_object(json_object_get(data, "data")))
            goto invalid;
        /* Inert public source data. Neither staging nor copying applies the
         * enclosed event to this session's queue, provider graph or controls. */
    } else if (!strcmp(type, "voice_transfer_sealed")) {
        if (!snag_json_exact_keys(
                data, "transfer_id target_session_id source_session_id source_as_of_seq count") ||
            !snag_hex_is_lower(snag_json_string(data, "transfer_id"), SNAG_ID_HEX_LEN) ||
            !snag_hex_is_lower(snag_json_string(data, "target_session_id"), SNAG_ID_HEX_LEN) ||
            !snag_json_string(data, "source_session_id") ||
            strcmp(snag_json_string(data, "source_session_id"), session->id) ||
            snag_json_integer_u64(data, "source_as_of_seq", &n) < 0 || !n || n >= seq ||
            snag_json_integer_u64(data, "count", &n) < 0 || !n || n >= seq)
            goto invalid;
    } else if (!strcmp(type, "voice_transfer_adopted")) {
        struct snag_voice_history_root root = {0};
        uint64_t offset;
        uint64_t count;
        const char *id = snag_json_string(data, "transfer_id");
        const char *hash = snag_json_string(data, "begin_sha256");
        if (!snag_json_exact_keys(data,
                "transfer_id target_session_id source_session_id source_as_of_seq "
                "begin_offset begin_seq begin_sha256 count") ||
            !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
            !snag_hex_is_lower(snag_json_string(data, "source_session_id"), SNAG_ID_HEX_LEN) ||
            !snag_json_string(data, "target_session_id") ||
            strcmp(snag_json_string(data, "target_session_id"), session->id) ||
            snag_json_integer_u64(data, "source_as_of_seq", &n) < 0 || !n ||
            snag_json_integer_u64(data, "begin_offset", &offset) < 0 || !offset ||
            (live && offset > (uint64_t)session->log_end) ||
            snag_json_integer_u64(data, "begin_seq", &root.begin.next_seq) < 0 ||
            root.begin.next_seq < 2u || root.begin.next_seq >= seq ||
            !snag_hex_is_lower(hash, SNAG_SHA256_HEX_LEN) ||
            snag_json_integer_u64(data, "count", &count) < 0 || !count ||
            count > seq - root.begin.next_seq)
            goto invalid;
        strcpy(root.transfer_id, id);
        strcpy(root.begin.prev_sha256, hash);
        root.begin.offset = (int64_t)offset;
        root.adopted_seq = seq;
        session->voice_history = root;
    } else if (strcmp(type, "voice_event") == 0) {
        static const char types[] =
            "voice_started voice_stopped voice_transcript voice_usage voice_asr_failed "
            "voice_interrupted voice_response voice_result voice_muted";
        const json_t *event = json_object_get(data, "event");
        const char *kind = snag_json_string(event, "type");
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        size_t bytes;
        if (!snag_json_exact_keys(data, "connection_id provider model event") ||
            !snag_hex_is_lower(snag_json_string(data, "connection_id"), SNAG_ID_HEX_LEN) ||
            !snag_text_valid(snag_json_string(data, "provider"), 1u,
                (SNAG_CONFIG_PROVIDER_NAME_MAX + 1u) - 1u) ||
            !snag_text_valid(snag_json_string(data, "model"), 1u, (SNAG_MODEL_MAX_BYTES)-1u) ||
            !snag_string_in(kind, types) ||
            snag_json_digest_bounded(event, SNAG_MAX_EVENT_LINE, digest, &bytes) < 0)
            goto invalid;
        /* Transcript/status provenance only. Coding work enters through the
         * existing queued-input event, never through a voice notice. */
    } else if (snag_string_in(type, "irc_event irc_event_v2")) {
        struct snag_irc_event event;
        if (snag_irc_event_record_read(type, data, &event) < 0) goto invalid;
        if (event.routed) {
            json_t *directory =
                snag_irc_conversations_update(session->irc_conversations, data, seq);
            if (!directory) goto invalid;
            json_t *activity = snag_irc_activity_update(
                session->irc_activity, &event, seq, session->irc_conversations ? seq - 1u : 0u);
            if (!activity) {
                json_decref(directory);
                goto invalid;
            }
            json_decref(session->irc_conversations);
            session->irc_conversations = directory;
            json_decref(session->irc_activity);
            session->irc_activity = activity;
        }
        if (event.input) session->irc_received_seq = seq;
        if (event.input && !event.historical &&
            (event.kind == SNAG_IRC_MESSAGE || event.kind == SNAG_IRC_NOTICE))
            ++session->irc_message_count;
    } else if (strcmp(type, "irc_admitted") == 0) {
        const json_t *items = json_object_get(data, "sequences");
        uint64_t previous = 0u;
        const json_t *input = json_object_get(data, "input");
        const json_t *steering = json_object_get(data, "steering");
        if (!snag_json_exact_keys(data, input      ? "input sequences"
                                        : steering ? "sequences steering"
                                                   : "sequences") ||
            !json_is_array(items) || !json_array_size(items))
            goto invalid;
        for (size_t i = 0u; i < json_array_size(items); ++i) {
            json_t *item = json_array_get(items, i);
            if (!json_is_integer(item) || json_integer_value(item) <= 0 ||
                (uint64_t)json_integer_value(item) <= previous ||
                (uint64_t)json_integer_value(item) >= seq)
                goto invalid;
            previous = (uint64_t)json_integer_value(item);
        }
        if (input && apply_event(session, "input_received", input, seq, true, importing, error,
                         error_size) < 0)
            return -1;
        if (steering && apply_event(session, "steering_added", steering, seq, true, importing,
                            error, error_size) < 0)
            return -1;
        session->irc_admitted_count += json_array_size(items);
    } else if (!strcmp(type, "irc_sleep_set")) {
        uint64_t until, messages;
        if (!snag_json_exact_keys(data, "until_ms messages") ||
            snag_json_integer_u64(data, "until_ms", &until) < 0 ||
            snag_json_integer_u64(data, "messages", &messages) < 0 || messages > UINT32_MAX ||
            (until && !messages))
            goto invalid;
        session->irc_sleep_until_ms = until;
        session->irc_sleep_messages = messages;
        session->irc_sleep_start_count = session->irc_message_count;
    } else if (!strcmp(type, "irc_sleep_woke")) {
        if (!snag_json_exact_keys(data, "reason") ||
            !snag_string_in(snag_json_string(data, "reason"), "timeout mention messages"))
            goto invalid;
        session->irc_sleep_until_ms = 0;
    } else if (!strcmp(type, "irc_compact_configured")) {
        uint64_t updates;
        const char *instruction = snag_json_string(data, "instruction");
        if (!snag_json_exact_keys(data, "after_updates instruction") ||
            snag_json_integer_u64(data, "after_updates", &updates) < 0 || updates > UINT32_MAX ||
            !snag_text_valid(instruction, 0, SNAG_MAX_STEERING_TEXT))
            goto invalid;
        if (snag_json_set_new(
                session->strings, "irc_compact_instruction", json_string(instruction)) < 0)
            return -1;
        session->irc_compact_updates = updates;
    } else if (!strcmp(type, "irc_compacted")) {
        uint64_t through, count;
        const char *summary = snag_json_string(data, "summary");
        if (!snag_json_exact_keys(data, "through_seq count summary") ||
            snag_json_integer_u64(data, "through_seq", &through) < 0 ||
            snag_json_integer_u64(data, "count", &count) < 0 ||
            through <= session->irc_compact_seq || through >= seq ||
            count <= session->irc_compact_count || count > session->irc_admitted_count ||
            !snag_text_valid(summary, 1, SNAG_MAX_IRC_SNAPSHOT))
            goto invalid;
        session->irc_compact_seq = through;
        session->irc_summary_seq = seq;
        session->irc_compact_count = count;
    } else if (strcmp(type, "irc_snapshot") == 0) {
        const char *reason = snag_json_string(data, "reason");
        const char *text = snag_json_string(data, "text");
        uint64_t timestamp_ms;

        if (!snag_json_exact_keys(data, "reason text timestamp_ms") || !reason ||
            (!snag_string_in(reason, "join nick topology compaction")) ||
            !snag_text_valid(text, 1u, SNAG_MAX_IRC_SNAPSHOT) ||
            snag_json_integer_u64(data, "timestamp_ms", &timestamp_ms) < 0 || timestamp_ms == 0u)
            goto invalid;
        if (snag_json_set_new(session->strings, "irc_snapshot", json_string(text)) < 0) return -1;
    } else if (!strcmp(type, "work_context_changed")) {
        const char *before = snag_json_string(data, "old_cwd");
        const char *after = snag_json_string(data, "new_cwd");
        json_t *visit = json_object_get(data, "work_context");
        json_t *active = json_object_get(data, "active");
        json_t *instructions = json_object_get(data, "instructions");
        const char *reason = snag_json_string(data, "recovery_reason");
        if (!snag_json_arg_keys(data, "old_cwd new_cwd work_context active instructions",
                "recovery_reason", error, error_size) ||
            (json_object_get(data, "recovery_reason") &&
                (!snag_text_valid(reason, 1u, SNAG_MAX_EVENT_LINE) || !json_is_null(visit))) ||
            !before || !session->cwd || strcmp(before, session->cwd) ||
            !snag_text_valid(after, 1u, SNAG_PATH_MAX_BYTES) || !snag_path_root_len(after) ||
            !visit || !snag_work_context_valid(visit) || !snag_skill_bindings_valid(active) ||
            snag_instructions_metadata_valid(instructions, error, error_size) < 0) goto invalid;
        /* All validation precedes the sole allocating mutation. Snapshot adoption below
         * takes references only, so a failed preparation cannot leave half a switch. */
        if (replace_text(session, &session->cwd, "cwd", after, SNAG_PATH_MAX_BYTES) < 0)
            return -1;
        json_decref(session->work_context);
        session->work_context = json_incref(visit);
        json_decref(session->cwd_recovery);
        session->cwd_recovery = reason ? json_incref((json_t *)data) : NULL;
        json_decref(session->active_skills);
        session->active_skills = json_incref(active);
        if (session->active_turn) {
            json_decref(session->active_instructions);
            session->active_instructions = json_incref(instructions);
        }
    } else if (strcmp(type, "cwd_changed") == 0) {
        const char *old_cwd = snag_json_string(data, "old_cwd");
        const char *new_cwd = snag_json_string(data, "new_cwd");
        if (!snag_json_exact_keys(data, "new_cwd old_cwd") || !old_cwd || !new_cwd ||
            strcmp(old_cwd, session->cwd) != 0 || strcmp(old_cwd, new_cwd) == 0 ||
            !snag_path_root_len(new_cwd) || !snag_text_valid(new_cwd, 0u, SNAG_PATH_MAX_BYTES) ||
            replace_text(session, &session->cwd, "cwd", new_cwd, SNAG_PATH_MAX_BYTES) < 0)
            goto invalid;
        json_decref(session->cwd_recovery);
        session->cwd_recovery = NULL;
    } else if (snag_string_in(type, "session_archived session_unarchived")) {
        const char *origin = snag_json_string(data, "origin");
        /* Old journals retain these inert markers; new writers cannot create them. */
        if (live || !snag_json_exact_keys(data, "origin") || session->response_open ||
            session->pending_call_count || session->process_count != 0u || !origin ||
            strcmp(origin, "user") != 0)
            goto invalid;
    } else if (strcmp(type, "session_delete_requested") == 0) {
        const char *prefix = snag_json_string(data, "confirmed_id_prefix");
        const char *trash = snag_json_string(data, "trash_name");
        if (!snag_json_exact_keys(data, "confirmed_id_prefix trash_name") ||
            session->response_open || session->pending_call_count || session->process_count != 0u ||
            !prefix || strlen(prefix) != 8u || !snag_hex_is_lower(prefix, 8u) ||
            memcmp(prefix, session->id, 8u) != 0 || !valid_trash_name(session, trash))
            goto invalid;
        memcpy(session->trash_name, trash, SNAG_TRASH_NAME_LEN + 1u);
        session->delete_requested = true;
    } else if (strcmp(type, "goal_started") == 0) {
        const char *goal_id = snag_json_string(data, "goal_id");
        const char *prompt = snag_json_string(data, "prompt");
        const json_t *budget = json_object_get(data, "token_budget");
        const char *keys = budget ? "goal_id prompt token_budget" : "goal_id prompt";
        if (!snag_json_exact_keys(data, keys) ||
            snag_goal_unfinished(session->goal_status) || !goal_id ||
            !snag_hex_is_lower(goal_id, SNAG_ID_HEX_LEN) || strcmp(goal_id, session->id) == 0 ||
            (session->goal_id[0] && strcmp(goal_id, session->goal_id) == 0) ||
            !snag_text_valid(prompt, 1u, SNAG_MAX_GOAL_PROMPT) || snag_text_blank(prompt) ||
            replace_text(
                session, &session->goal_prompt, "goal_prompt", prompt, SNAG_MAX_GOAL_PROMPT) < 0)
            goto invalid;
        if ((!session->first_user && replace_text(session, &session->first_user, "first_user",
                                         prompt, SNAG_MAX_GOAL_PROMPT) < 0) ||
            replace_text(session, &session->last_user, "last_user", prompt, SNAG_MAX_GOAL_PROMPT) <
                0)
            return -1;
        json_object_del(session->strings, "goal_blocker");
        session->goal_blocker = NULL;
        json_object_del(session->strings, "goal_wait_for");
        memcpy(session->goal_id, goal_id, sizeof(session->goal_id));
        session->goal_parent_id[0] = '\0';
        session->goal_status = SNAG_GOAL_ACTIVE;
        session->goal_locked = false;
        if (session->pending_queue_count) session->queue_armed = true;
        session->goal_revision = 1u;
        session->goal_turn_count = 0u;
    } else if (strncmp(type, "goal_", 5u) == 0) {
        const char *action = type + 5u;
        const char *actor = snag_json_string(data, "actor");
        const char *goal_id = snag_json_string(data, "goal_id");
        const char *prompt = snag_json_string(data, "prompt");
        const char *reason = snag_json_string(data, "reason");
        bool model = actor && strcmp(actor, "model") == 0;
        /* An operator lock freezes the objective, not the goal's ending: the model may
         * not reword or block a locked goal, but it may still finish one. Operator events
         * carry no actor or actor "user", so they are unaffected. */
        /* The lock governs what this build accepts, not what an older build already wrote:
           * enforcing it while replaying would leave the affected journal unrestorable. */
        if (live && model && session->goal_locked &&
            snag_string_in(action, "reworded replaced blocked cancelled"))
            goto invalid;
        enum snag_goal_status status = session->goal_status;

        if (!snag_goal_unfinished(status) || !goal_id || strcmp(goal_id, session->goal_id) != 0)
            goto invalid;
        if (strcmp(action, "replaced") == 0) {
            const char *new_goal_id = snag_json_string(data, "new_goal_id");
            if (!snag_json_exact_keys(data, "actor goal_id new_goal_id prompt") ||
                (!model && (!actor || strcmp(actor, "user"))) ||
                (model && session->goal_locked) || !new_goal_id ||
                !snag_hex_is_lower(new_goal_id, SNAG_ID_HEX_LEN) ||
                strcmp(new_goal_id, session->id) == 0 || strcmp(new_goal_id, goal_id) == 0 ||
                !snag_text_valid(prompt, 1u, SNAG_MAX_GOAL_PROMPT) || snag_text_blank(prompt) ||
                strcmp(prompt, session->goal_prompt) == 0 ||
                replace_text(session, &session->goal_prompt, "goal_prompt", prompt,
                    SNAG_MAX_GOAL_PROMPT) < 0)
                goto invalid;
            memcpy(session->goal_parent_id, goal_id, sizeof(session->goal_parent_id));
            memcpy(session->goal_id, new_goal_id, sizeof(session->goal_id));
            session->goal_revision = 1u;
            session->goal_turn_count = 0u;
            session->goal_locked = false;
            if (!model && replace_text(session, &session->last_user, "last_user", prompt,
                              SNAG_MAX_GOAL_PROMPT) < 0)
                return -1;
        } else if (strcmp(action, "reworded") == 0) {
            const json_t *budget = json_object_get(data, "token_budget");
            if (!snag_json_exact_keys(data, budget ? "actor goal_id prompt token_budget" :
                                                   "actor goal_id prompt") ||
                (!model && (!actor || strcmp(actor, "user"))) ||
                (model && (budget || status != SNAG_GOAL_ACTIVE || session->goal_locked)) ||
                !snag_text_valid(prompt, 1u, SNAG_MAX_GOAL_PROMPT) || snag_text_blank(prompt))
                goto invalid;
            if (!strcmp(prompt, session->goal_prompt)) {
                const json_t *account = snag_goal_account(session, goal_id);
                if (!budget || json_equal(budget, json_object_get(account, "token_budget")))
                    goto invalid;
            } else {
                if (replace_text(session, &session->goal_prompt, "goal_prompt", prompt,
                        SNAG_MAX_GOAL_PROMPT) < 0) return -1;
                ++session->goal_revision;
                if (!model && replace_text(session, &session->last_user, "last_user", prompt,
                                  SNAG_MAX_GOAL_PROMPT) < 0) return -1;
            }
        } else if (strcmp(action, "lock_changed") == 0) {
            json_t *locked = json_object_get(data, "locked");
            if (!snag_json_exact_keys(data, "goal_id locked") || !json_is_boolean(locked) ||
                json_is_true(locked) == session->goal_locked)
                goto invalid;
            session->goal_locked = json_is_true(locked);
        } else if (strcmp(action, "paused") == 0) {
            static const char reasons[] =
                "input_closed provider_policy refusal session_resumed turn_stopped user";
            if (!snag_json_exact_keys(data, "goal_id reason") ||
                (status != SNAG_GOAL_ACTIVE && status != SNAG_GOAL_BLOCKED) ||
                !snag_string_in(reason, reasons))
                goto invalid;
            status = SNAG_GOAL_PAUSED;
        } else if (strcmp(action, "blocked") == 0) {
            const char *wait_for = snag_json_string(data, "wait_for");
            bool has_wait = json_object_get(data, "wait_for") != NULL;
            bool policy_wait = wait_for && !strcmp(wait_for, SNAG_GOAL_POLICY_WAIT);
            bool host_hold = actor && !strcmp(actor, "host") && policy_wait &&
                session->active_turn && !session->response_open && session->policy_stopped &&
                !strcmp(goal_id, session->active_goal_id);
            if (!snag_json_exact_keys(
                    data, has_wait ? "actor goal_id reason wait_for" : "actor goal_id reason") ||
                status != SNAG_GOAL_ACTIVE || (!model && !host_hold) ||
                (live && model && policy_wait) ||
                (has_wait && !snag_goal_wait_valid(wait_for)) ||
                !snag_text_valid(reason, 1u, SNAG_MAX_GOAL_BLOCKER) || snag_text_blank(reason) ||
                replace_text(session, &session->goal_blocker, "goal_blocker", reason,
                    SNAG_MAX_GOAL_BLOCKER) < 0)
                goto invalid;
            if (has_wait) {
                if (snag_json_set_new(session->strings, "goal_wait_for", json_string(wait_for)) < 0)
                    return -1;
            } else {
                json_object_del(session->strings, "goal_wait_for");
            }
            status = SNAG_GOAL_BLOCKED;
        } else if (strcmp(action, "completed") == 0) {
            if (!snag_json_exact_keys(data, "actor goal_id") ||
                (!model && (!actor || strcmp(actor, "user"))) ||
                (model && (status != SNAG_GOAL_ACTIVE || session->process_count)))
                goto invalid;
            status = SNAG_GOAL_COMPLETED;
        } else if (snag_string_in(action, "resumed cancelled")) {
            bool resume = strcmp(action, "resumed") == 0;
            if (!snag_json_exact_keys(data, "goal_id") || (resume && (status == SNAG_GOAL_ACTIVE ||
                    snag_goal_limit(snag_goal_account(session, goal_id)))))
                goto invalid;
            status = resume ? SNAG_GOAL_ACTIVE : SNAG_GOAL_CANCELLED;
        } else {
            goto invalid;
        }
        if (status != session->goal_status &&
            (status == SNAG_GOAL_ACTIVE || !snag_goal_unfinished(status))) {
            json_object_del(session->strings, "goal_blocker");
            session->goal_blocker = NULL;
            json_object_del(session->strings, "goal_wait_for");
        }
        session->goal_status = status;
        if (!strcmp(action, "resumed") && session->pending_queue_count) session->queue_armed = true;
    } else if (strcmp(type, "banner_updated") == 0) {
        const char *text = snag_json_string(data, "text");
        if (!snag_json_exact_keys(data, "text") || !text) goto invalid;
        if (!*text) {
            json_object_del(session->strings, "banner_text");
            session->banner_text = NULL;
        } else if (!snag_text_valid(text, 1u, SNAG_BANNER_MAX) ||
                   replace_text(
                       session, &session->banner_text, "banner_text", text, SNAG_BANNER_MAX) < 0) {
            goto invalid;
        }
    } else if (strcmp(type, "steering_updated") == 0) {
        const char *mode = snag_json_string(data, "mode");
        if (!snag_json_exact_keys(data, "mode") || !mode) goto invalid;
        if (!*mode) {
            json_object_del(session->strings, "steering_override");
            session->steering_override = NULL;
        } else if ((strcmp(mode, "mentions") != 0 && strcmp(mode, "all") != 0) ||
                   replace_text(session, &session->steering_override, "steering_override", mode,
                       sizeof("mentions")) < 0) {
            goto invalid;
        }
    } else if (strcmp(type, "compaction_started") == 0) {
        static const char methods[] = "exact media_upper_bound unknown anchored_upper_bound "
                                      "statistical_upper_estimate qualified_upper_bound";
        static const char reasons[] =
            "manual proactive hard_budget provider_rejection model_switch image_boundary reduce";
        const char *compact_id = snag_json_string(data, "compact_id");
        const char *predecessor = snag_json_string(data, "predecessor_compact_id");
        const char *reason = snag_json_string(data, "reason");
        const char *method = snag_json_string(data, "count_method");
        const char *source_hash = snag_json_string(data, "source_sha256");
        const char *request_hash = snag_json_string(data, "request_sha256");
        const char *count_hash = snag_json_string(data, "count_request_sha256");
        const char *model = snag_json_string(data, "model");
        const char *profile = snag_json_string(data, "profile_id");
        const char *capability = snag_json_string(data, "capability_version");
        const char *scope = snag_json_string(data, "continuation_scope");
        uint64_t source_seq;
        uint64_t tokens;
        bool active_prefix;
        const char *expected_model;

        active_prefix = session->active_turn && !session->response_open;
        expected_model = active_prefix ? session->active_turn_model : session->default_model;
        if (!snag_json_arg_keys(data,
                "capability_version compact_id count_method count_request_sha256 "
                "input_tokens_bound model "
                "predecessor_compact_id profile_id reason request_sha256 source_seq source_sha256",
                "continuation_scope compaction_model", error, error_size) ||
            (json_object_get(data, "compaction_model") &&
                (!snag_json_string(data, "compaction_model") ||
                    !snag_json_string(data, "compaction_model")[0])) ||
            (json_object_get(data, "continuation_scope") &&
                (!scope || !snag_hex_is_lower(scope, SNAG_SHA256_HEX_LEN))) ||
            (session->active_turn && !active_prefix) || session->response_open ||
            session->pending_call_count || (!active_prefix && session->process_count) ||
            session->active_compact_id[0] != '\0' || !compact_id ||
            !snag_hex_is_lower(compact_id, SNAG_ID_HEX_LEN) ||
            strcmp(compact_id, session->id) == 0 || !snag_string_in(method, methods) ||
            !snag_string_in(reason, reasons) || !source_hash ||
            !snag_hex_is_lower(source_hash, SNAG_SHA256_HEX_LEN) || !request_hash ||
            !snag_hex_is_lower(request_hash, SNAG_SHA256_HEX_LEN) || !count_hash ||
            !snag_hex_is_lower(count_hash, SNAG_SHA256_HEX_LEN) || !model ||
            strcmp(model, expected_model) != 0 || !profile ||
            strcmp(profile, SNAJPAGENT_PROFILE_ID) != 0 || !capability ||
            strcmp(capability, SNAJPAGENT_CAPABILITY_VERSION) != 0 ||
            snag_json_integer_u64(data, "source_seq", &source_seq) < 0 || source_seq == 0u ||
            source_seq >= seq ||
            /* A reduce keeps the covered boundary and only shrinks the merged
             * summary, so the replay guard does not apply to it. */
            (source_seq <= session->compact_seq && strcmp(reason, "reduce") != 0 &&
                (!scope || !session->compact_scope[0] || !strcmp(scope, session->compact_scope))) ||
            snag_json_integer_u64(data, "input_tokens_bound", &tokens) < 0 ||
            (strcmp(method, "unknown") == 0 ? tokens != 0u : tokens == 0u))
            goto invalid;
        if (session->compact_id[0] == '\0') {
            if (!json_is_null(json_object_get(data, "predecessor_compact_id"))) goto invalid;
        } else if (!predecessor || strcmp(predecessor, session->compact_id) != 0) {
            goto invalid;
        }
        memcpy(session->active_compact_id, compact_id, sizeof(session->active_compact_id));
        memcpy(session->active_compact_source_sha256, source_hash,
            sizeof(session->active_compact_source_sha256));
        session->active_compact_source_seq = source_seq;
        session->active_compact_scope[0] = '\0';
        if (scope)
            memcpy(session->active_compact_scope, scope, sizeof(session->active_compact_scope));
    } else if (strcmp(type, "compaction_interrupted") == 0) {
        static const char reasons[] = "steering user endpoint_unavailable context_rejected error";
        const char *compact_id = snag_json_string(data, "compact_id");
        const char *reason = snag_json_string(data, "reason");

        if (!snag_json_exact_keys(data, "compact_id reason") ||
            session->active_compact_id[0] == '\0' || !compact_id ||
            strcmp(compact_id, session->active_compact_id) != 0 || !snag_string_in(reason, reasons))
            goto invalid;
        clear_compaction_state(session);
    } else if (strcmp(type, "compaction_completed") == 0) {
        static const char methods[] =
            "exact media_upper_bound unknown statistical_upper_estimate qualified_upper_bound";
        const char *compact_id = snag_json_string(data, "compact_id");
        const char *method = snag_json_string(data, "count_method");
        const char *output_method = snag_json_string(data, "output_count_method");
        const char *output_count_hash = snag_json_string(data, "output_count_request_sha256");
        const char *source_hash = snag_json_string(data, "source_sha256");
        const char *output_hash = snag_json_string(data, "output_sha256");
        json_t *output = json_object_get(data, "output");
        char computed[SNAG_SHA256_HEX_LEN + 1u];
        size_t bytes = 0u;
        uint64_t in_tokens;
        uint64_t out_tokens;

        const char *scope = snag_json_string(data, "continuation_scope");
        if (json_object_get(data, "continuation_scope") &&
            (!scope || !snag_hex_is_lower(scope, SNAG_SHA256_HEX_LEN)))
            goto invalid;
        if (session->active_compact_scope[0] &&
            (!scope || strcmp(scope, session->active_compact_scope)))
            goto invalid;
        if (!snag_json_arg_keys(data,
                "compact_id count_method input_tokens_bound output output_count_method "
                "output_count_request_sha256 output_sha256 output_tokens_bound source_sha256",
                "continuation_scope", error, error_size))
            goto invalid;
        if (session->active_compact_id[0] == '\0' || !compact_id ||
            strcmp(compact_id, session->active_compact_id) != 0 ||
            !snag_string_in(method, methods) || !snag_string_in(output_method, methods) ||
            !output_count_hash || !snag_hex_is_lower(output_count_hash, SNAG_SHA256_HEX_LEN) ||
            !source_hash || strcmp(source_hash, session->active_compact_source_sha256) != 0 ||
            !output_hash || !snag_hex_is_lower(output_hash, SNAG_SHA256_HEX_LEN) ||
            snag_json_integer_u64(data, "input_tokens_bound", &in_tokens) < 0 ||
            snag_json_integer_u64(data, "output_tokens_bound", &out_tokens) < 0 ||
            (strcmp(method, "unknown") == 0 ? in_tokens != 0u : in_tokens == 0u) ||
            (strcmp(output_method, "unknown") == 0 ? out_tokens != 0u : out_tokens == 0u) ||
            compact_output_digest(output, computed, &bytes) < 0 || bytes == 0u ||
            strcmp(output_hash, computed) != 0)
            goto invalid;
        json_decref(session->compact_output);
        session->compact_output = json_deep_copy(output);
        if (!session->compact_output) return -1;
        memcpy(session->compact_id, compact_id, sizeof(session->compact_id));
        session->compact_seq = session->active_compact_source_seq;
        session->compact_scope[0] = '\0';
        if (scope) memcpy(session->compact_scope, scope, sizeof(session->compact_scope));
        clear_compaction_state(session);
    } else if (snag_string_in(type, "control_requested control_started control_finished")) {
        uint64_t control;
        bool requested = !strcmp(type, "control_requested");
        json_t *origin_value = requested ? json_object_get(data, "origin") : NULL;
        json_t *source_value = requested ? json_object_get(data, "source_seq") : NULL;
        const char *origin = requested ? snag_json_string(data, "origin") : NULL;
        uint64_t source_seq = 0u;
        if (!(requested
                    ? snag_json_arg_keys(data, "control", "origin source_seq", error, error_size)
                    : snag_json_exact_keys(data, "control")) ||
            snag_json_integer_u64(data, "control", &control) < 0 || !control ||
            control > SNAG_CONTROL_RELOAD || (control & (control - 1u)) ||
            (live && requested && control == SNAG_CONTROL_LEGACY_ARCHIVE))
            goto invalid;
        if ((origin_value && !origin) ||
            (origin &&
                (control != SNAG_CONTROL_COMPACT || strcmp(origin, "image_boundary") ||
                    !source_value || snag_json_integer_u64(data, "source_seq", &source_seq) < 0 ||
                    !source_seq || source_seq >= seq)) ||
            (!origin && source_value))
            goto invalid;
        unsigned int index = 0u;
        while ((UINT64_C(1) << index) != control) ++index;
        if (requested) {
            if (!(session->pending_controls & control)) session->control_seq[index] = seq;
            session->pending_controls |= (unsigned int)control;
            if (control == SNAG_CONTROL_COMPACT && origin) {
                session->compact_control_image_boundary = true;
                session->compact_control_source_seq = source_seq;
            }
        } else {
            if (!(session->pending_controls & control)) goto invalid;
            if (!strcmp(type, "control_started")) {
                if (session->started_controls & control) goto invalid;
                session->started_controls |= (unsigned int)control;
            } else {
                session->pending_controls &= ~(unsigned int)control;
                session->started_controls &= ~(unsigned int)control;
                session->control_seq[index] = 0u;
                if (control == SNAG_CONTROL_COMPACT) {
                    session->compact_control_image_boundary = false;
                    session->compact_control_source_seq = 0u;
                }
            }
        }
    } else if (strcmp(type, "model_selection_changed") == 0) {
        const char *old_provider = snag_json_string(data, "old_provider");
        const char *new_provider = snag_json_string(data, "new_provider");
        const char *old_model = snag_json_string(data, "old_model");
        const char *new_model = snag_json_string(data, "new_model");
        const char *old_effort = snag_json_string(data, "old_effort");
        const char *new_effort = snag_json_string(data, "new_effort");
        if (!snag_json_exact_keys(
                data, "new_effort new_model new_provider old_effort old_model old_provider") ||
            !old_provider || !snag_text_valid(new_provider, 1u, SNAG_CONFIG_PROVIDER_NAME_MAX) ||
            strcmp(old_provider, session->default_provider) != 0 || !old_model ||
            strcmp(old_model, session->default_model) != 0 ||
            !snag_text_valid(new_model, 1u, sizeof(session->default_model) - 1u) || !old_effort ||
            strcmp(old_effort, session->default_effort) != 0 ||
            !snag_text_valid(new_effort, 1u, sizeof(session->default_effort) - 1u) ||
            (strcmp(old_provider, new_provider) == 0 && strcmp(old_model, new_model) == 0 &&
                strcmp(old_effort, new_effort) == 0) ||
            !snag_strcpy(
                session->default_provider, sizeof(session->default_provider), new_provider) ||
            !snag_strcpy(session->default_model, sizeof(session->default_model), new_model) ||
            !snag_strcpy(session->default_effort, sizeof(session->default_effort), new_effort))
            goto invalid;
    } else if (strcmp(type, "fallback_changed") == 0) {
        const char *value = snag_json_string(data, "value");
        if (!snag_json_exact_keys(data, "value") ||
            !snag_text_valid(value, 1u, sizeof(session->fallback_model) - 1u) ||
            !snag_strcpy(session->fallback_model, sizeof(session->fallback_model), value))
            goto invalid;
    } else if (strcmp(type, "turn_fallback_started") == 0) {
        const char *turn = snag_json_string(data, "turn_id");
        const char *provider = snag_json_string(data, "provider");
        const char *model = snag_json_string(data, "model");
        const char *effort = snag_json_string(data, "effort");
        enum snag_context_mode mode;
        uint64_t tokens;
        if (!session->active_turn || session->response_open || session->turn_fallback_active ||
            session->response_terminal != SNAG_RESPONSE_TERMINAL_FAILED ||
            !turn || strcmp(turn, session->active_turn_id) ||
            !snag_json_exact_keys(
                data, "turn_id provider model effort context_mode context_tokens") ||
            !snag_text_valid(provider, 1u, sizeof(session->active_turn_provider) - 1u) ||
            !snag_text_valid(model, 1u, sizeof(session->active_turn_model) - 1u) ||
            !snag_text_valid(effort, 1u, sizeof(session->active_turn_effort) - 1u) ||
            snag_json_integer_u64(data, "context_tokens", &tokens) < 0 ||
            snag_context_mode_parse(snag_json_string(data, "context_mode"), &mode) < 0 ||
            !snag_context_choice_valid(mode, tokens))
            goto invalid;
        (void)snag_strcpy(session->active_turn_provider,
            sizeof(session->active_turn_provider), provider);
        (void)snag_strcpy(session->active_turn_model, sizeof(session->active_turn_model), model);
        (void)snag_strcpy(session->active_turn_effort, sizeof(session->active_turn_effort), effort);
        clear_response_state(session);
        session->turn_fallback_context = (struct snag_context_choice){mode, tokens};
        session->turn_fallback_used = true;
        session->turn_fallback_active = true;
    } else if (strcmp(type, "turn_model_changed") == 0) {
        const char *old_provider = snag_json_string(data, "old_provider");
        const char *old_model = snag_json_string(data, "old_model");
        const char *old_effort = snag_json_string(data, "old_effort");
        const char *turn_id = snag_json_string(data, "turn_id");
        const char *new_effort = snag_json_string(data, "new_effort");
        const char *effective_effort =
            strcmp(session->default_effort, "default") == 0 ? "medium" : session->default_effort;

        if (!session->active_turn || session->response_open ||
            !snag_json_exact_keys(data, "new_effort old_effort old_model old_provider turn_id") ||
            !turn_id || strcmp(turn_id, session->active_turn_id) != 0 || !new_effort ||
            strcmp(new_effort, effective_effort) != 0 || !old_provider ||
            strcmp(old_provider, session->active_turn_provider) != 0 || !old_model ||
            strcmp(old_model, session->active_turn_model) != 0 || !old_effort ||
            strcmp(old_effort, session->active_turn_effort) != 0 ||
            (!session->turn_fallback_active &&
                strcmp(old_provider, session->default_provider) == 0 &&
                strcmp(old_model, session->default_model) == 0 &&
                strcmp(old_effort, new_effort) == 0) ||
            !snag_strcpy(session->active_turn_provider, sizeof(session->active_turn_provider),
                session->default_provider) ||
            !snag_strcpy(session->active_turn_model, sizeof(session->active_turn_model),
                session->default_model) ||
            !snag_strcpy(
                session->active_turn_effort, sizeof(session->active_turn_effort), new_effort))
            goto invalid;
        session->turn_fallback_active = false;
    } else if (strcmp(type, "effort_changed") == 0) {
        const char *old_effort = snag_json_string(data, "old_effort");
        const char *new_effort = snag_json_string(data, "new_effort");
        if (!snag_json_exact_keys(data, "new_effort old_effort") ||
            !snag_text_valid(old_effort, 1u, sizeof(session->default_effort) - 1u) ||
            !snag_text_valid(new_effort, 1u, sizeof(session->default_effort) - 1u) ||
            strcmp(old_effort, session->default_effort) != 0 ||
            strcmp(old_effort, new_effort) == 0 ||
            !snag_strcpy(session->default_effort, sizeof(session->default_effort), new_effort))
            goto invalid;
    } else if (strcmp(type, "retry_auto_changed") == 0) {
        const char *value = snag_json_string(data, "value");
        if (!snag_json_exact_keys(data, "value") || !snag_string_in(value, "on off")) goto invalid;
        if (replace_text(session, &session->retry_auto, "retry_auto", value, 3u) < 0) return -1;
    } else if (strcmp(type, "service_tier_changed") == 0) {
        const char *value = snag_json_string(data, "value");
        if (!snag_json_exact_keys(data, "value") ||
            !snag_string_in(value, "priority default ultrafast"))
            goto invalid;
        if (replace_text(session, &session->service_tier, "service_tier", value,
                sizeof("ultrafast") - 1u) < 0)
            return -1;
    } else if (strcmp(type, "context_selection_changed") == 0) {
        const char *old_mode = snag_json_string(data, "old_mode");
        const char *new_mode = snag_json_string(data, "new_mode");
        enum snag_context_mode parsed;
        uint64_t old_tokens = 0u, new_tokens = 0u;

        if (!snag_json_exact_keys(data, "new_mode new_tokens old_mode old_tokens") ||
            snag_json_integer_u64(data, "old_tokens", &old_tokens) < 0 ||
            snag_json_integer_u64(data, "new_tokens", &new_tokens) < 0 || !old_mode || !new_mode ||
            snag_context_mode_parse(old_mode, &parsed) < 0 || parsed != session->context_mode ||
            old_tokens != session->context_tokens ||
            snag_context_mode_parse(new_mode, &parsed) < 0 ||
            !snag_context_choice_valid(parsed, new_tokens) ||
            (parsed == session->context_mode && new_tokens == session->context_tokens))
            goto invalid;
        session->context_mode = parsed;
        session->context_tokens = new_tokens;
    } else if (strcmp(type, "command_shell_changed") == 0) {
        const char *shell = snag_json_string(data, "shell");
        if (!snag_json_exact_keys(data, "shell") ||
            !snag_text_valid(shell, 1u, SNAG_CONFIG_PATH_MAX) || !snag_path_root_len(shell) ||
            !snag_strcpy(session->command_shell, sizeof(session->command_shell), shell))
            goto invalid;
    } else if (snag_string_in(type, "steering_added irc_reply_reminder")) {
        const char *steering_id = snag_json_string(data, "steering_id");
        const char *text = snag_json_string(data, "text");
        size_t len;
        bool reminder = strcmp(type, "irc_reply_reminder") == 0;

        if (!input_fields_valid(data, json_object_get(data, "received_at_ms")
                                          ? "steering_id text turn_id received_at_ms"
                                          : "steering_id text turn_id") ||
            !current_turn || session->response_terminal == SNAG_RESPONSE_TERMINAL_FAILED ||
            session->response_terminal == SNAG_RESPONSE_TERMINAL_INTERRUPTED || !steering_id ||
            !snag_hex_is_lower(steering_id, SNAG_ID_HEX_LEN) ||
            pending_user_id_exists(session, steering_id) || !text || !*text ||
            (len = strlen(text)) > SNAG_MAX_STEERING_TEXT ||
            session->pending_steering_bytes > SNAG_MAX_PENDING_STEERING_BYTES - len ||
            (reminder && (!session->response_complete ||
                             (session->response_outcome != SNAG_GRAPH_NONPRODUCTIVE &&
                                 session->response_outcome != SNAG_GRAPH_FINAL &&
                                 session->response_outcome != SNAG_GRAPH_REFUSAL) ||
                             session->irc_reply_reminded || session->pending_steering_count != 0u ||
                             strcmp(text, SNAG_IRC_REPLY_REMINDER_TEXT) != 0)))
            goto invalid;
        if (add_pending_steering(session, steering_id, text, len, seq) < 0) return -1;
        if (!reminder) session->policy_stopped = SNAG_POLICY_STOP_NONE;
        session->pending_steering[session->pending_steering_count - 1u].content =
            json_incref(json_object_get(data, "content"));
        if (json_object_get(data, "received_at_ms") &&
            snag_json_integer_u64(data, "received_at_ms",
                &session->pending_steering[session->pending_steering_count - 1u].received_ms) < 0)
            goto invalid;
        if (reminder) session->irc_reply_reminded = true;
    } else if (strcmp(type, "steering_deferred") == 0) {
        if (!snag_json_exact_keys(data, "turn_id") || !current_turn || session->response_open ||
            !session->response_complete)
            goto invalid;
        session->steering_deferred = true;
    } else if (strcmp(type, "future_queue_state") == 0) {
        json_t *armed = json_object_get(data, "armed");
        if (!snag_json_exact_keys(data, "armed") || !json_is_boolean(armed) ||
            (json_is_true(armed) && !session->pending_queue_count))
            goto invalid;
        session->queue_armed = json_is_true(armed);
    } else if (snag_string_in(type, "future_turn_queued future_turn_edited")) {
        bool adding = strcmp(type, "future_turn_queued") == 0;
        bool read_only = json_is_true(json_object_get(data, "read_only"));
        const char *queue_id = snag_json_string(data, "queue_id");
        const char *text = snag_json_string(data, "text");
        struct snag_queued_turn *queued = NULL;
        size_t old_len = 0u, len;

        bool has_arm = json_object_get(data, "armed") != NULL;
        const char *keys =
            adding
                ? (has_arm ? (json_object_get(data, "received_at_ms")
                                     ? "armed queue_id read_only text while_turn_id received_at_ms"
                                     : "armed queue_id read_only text while_turn_id")
                           : (json_object_get(data, "received_at_ms")
                                     ? "queue_id read_only text while_turn_id received_at_ms"
                                     : "queue_id read_only text while_turn_id"))
                : (has_arm ? (json_object_get(data, "received_at_ms")
                                     ? "armed queue_id read_only text received_at_ms"
                                     : "armed queue_id read_only text")
                           : (json_object_get(data, "received_at_ms")
                                     ? "queue_id read_only text received_at_ms"
                                     : "queue_id read_only text"));
        const json_t *voice = json_object_get(data, "voice");
        char voice_id[SNAG_ID_HEX_LEN + 1u], voice_keys[256];
        if (voice) {
            if (!adding || read_only || json_object_get(data, "content") ||
                !voice_source_valid(voice) || voice_queue_id(voice, voice_id) < 0 || !queue_id ||
                strcmp(voice_id, queue_id))
                goto invalid;
            snprintf(voice_keys, sizeof(voice_keys), "%s voice", keys);
            keys = voice_keys;
        }
        if (!input_fields_valid(data, keys) ||
            (has_arm && !json_is_boolean(json_object_get(data, "armed"))) ||
            !json_is_boolean(json_object_get(data, "read_only")) || !queue_id ||
            !snag_hex_is_lower(queue_id, SNAG_ID_HEX_LEN) || !text || !*text ||
            (len = strlen(text)) > SNAG_MAX_QUEUED_TEXT)
            goto invalid;
        if (adding) {
            const char *turn_id = snag_json_string(data, "while_turn_id");
            if ((voice ? (session->active_turn
                                 ? (!turn_id || strcmp(turn_id, session->active_turn_id))
                                 : !json_is_null(json_object_get(data, "while_turn_id")))
                       : (!turn_id || strcmp(turn_id,
                                          session->active_turn ? session->active_turn_id : ""))) ||
                pending_user_id_exists(session, queue_id))
                goto invalid;
            if (session->pending_queue_count == session->pending_queue_capacity) {
                size_t capacity =
                    session->pending_queue_capacity ? session->pending_queue_capacity * 2u : 16u;
                struct snag_queued_turn *grown;
                if (capacity < session->pending_queue_capacity) goto invalid;
                grown = realloc(session->pending_queue, capacity * sizeof(*grown));
                if (!grown) return -1;
                session->pending_queue = grown;
                session->pending_queue_capacity = capacity;
            }
            queued = &session->pending_queue[session->pending_queue_count];
        } else {
            for (size_t i = 0; i < session->pending_queue_count && !queued; ++i)
                if (strcmp(session->pending_queue[i].queue_id, queue_id) == 0)
                    queued = &session->pending_queue[i];
            if (!queued ||
                (!has_arm && !strcmp(queued->text, text) && queued->read_only == read_only))
                goto invalid;
            old_len = strlen(queued->text);
        }
        if (len > old_len &&
            session->pending_queue_bytes > SNAG_MAX_PENDING_QUEUE_TEXT - (len - old_len))
            goto invalid;
        if (adding) memset(queued, 0, sizeof(*queued));
        if (replace_text(session, &queued->text, queue_id, text, SNAG_MAX_QUEUED_TEXT) < 0)
            return -1;
        queued->received_ms = session->last_time_ms;
        if (json_object_get(data, "received_at_ms") &&
            snag_json_integer_u64(data, "received_at_ms", &queued->received_ms) < 0)
            goto invalid;
        if (adding) {
            ++session->pending_queue_count;
            memcpy(queued->queue_id, queue_id, sizeof(queued->queue_id));
            queued->content = json_incref(json_object_get(data, "content"));
            queued->seq = seq;
        }
        if (has_arm) session->queue_armed = json_is_true(json_object_get(data, "armed"));
        queued->read_only = read_only;
        session->pending_queue_bytes = session->pending_queue_bytes - old_len + len;
    } else if (strcmp(type, "future_turn_cancelled") == 0) {
        const char *reason = snag_json_string(data, "reason");
        json_t *ids = json_object_get(data, "queue_ids");
        size_t count, removed = 0u, out = 0u;

        if (!snag_json_exact_keys(data, "queue_ids reason") || !reason ||
            strcmp(reason, "user") != 0 || !json_is_array(ids) || !(count = json_array_size(ids)))
            goto invalid;
        /* IDs must follow queue order. Mutations remain in the event stage. */
        for (size_t i = 0u; i < session->pending_queue_count; ++i) {
            struct snag_queued_turn *queued = &session->pending_queue[i];
            const char *id =
                removed < count ? json_string_value(json_array_get(ids, removed)) : NULL;

            if (removed < count && (!id || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN))) goto invalid;
            if (id && !strcmp(queued->queue_id, id)) {
                session->pending_queue_bytes -= strlen(queued->text);
                json_object_del(session->strings, queued->queue_id);
                json_decref(queued->content);
                ++removed;
            } else {
                if (out != i) session->pending_queue[out] = *queued;
                ++out;
            }
        }
        if (removed != count) goto invalid;
        memset(&session->pending_queue[out], 0,
            (session->pending_queue_count - out) * sizeof(session->pending_queue[0]));
        session->pending_queue_count = out;
    } else if (strcmp(type, "input_received") == 0) {
        if (session->active_turn || session->pending_input ||
            !input_fields_valid(data,
                json_object_get(data, "origin")
                    ? (json_object_get(data, "timer_id") ?
                       "effort instructions model next_due_ms origin provider read_only "
                       "received_at_ms text timer_id" :
                       "effort instructions model origin provider read_only received_at_ms text")
                    : "effort instructions model provider read_only received_at_ms text") ||
            (json_object_get(data, "origin") &&
                !snag_string_in(snag_json_string(data, "origin"), "timer")) ||
            !snag_text_valid(snag_json_string(data, "text"), 1u, SNAG_MAX_DIRECT_PROMPT) ||
            !snag_text_valid(snag_json_string(data, "model"), 1u, SNAG_MODEL_MAX_BYTES - 1u) ||
            !snag_text_valid(snag_json_string(data, "effort"), 1u, SNAG_EFFORT_MAX_BYTES - 1u) ||
            !snag_text_valid(
                snag_json_string(data, "provider"), 1u, SNAG_CONFIG_PROVIDER_NAME_MAX) ||
            !json_is_boolean(json_object_get(data, "read_only")) ||
            snag_json_integer_u64(data, "received_at_ms", &n) < 0 ||
            snag_instructions_metadata_valid(
                json_object_get(data, "instructions"), error, error_size) < 0)
            goto invalid;
        session->pending_input = json_deep_copy(data);
        if (!session->pending_input) return -1;
    } else if (strcmp(type, "input_cancelled") == 0) {
        if (!session->pending_input || session->active_turn || !snag_json_exact_keys(data, ""))
            goto invalid;
        json_decref(session->pending_input);
        session->pending_input = NULL;
    } else if (strcmp(type, "turn_started") == 0) {
        const char *turn_id;
        const char *text;
        const char *cwd;
        const char *kind;
        const char *model;
        const char *provider;
        const char *effort;
        json_t *config = json_object_get(data, "config");
        bool queued;
        bool goal;
        bool timer;
        uint64_t queue_seq = 0;
        uint64_t max_parallel = 4u;
        uint64_t default_yield = 10000u, max_wait = 60000u;
        uint64_t default_timeout = 0u, max_timeout = 86400000u;
        uint64_t tool_output = SNAG_DEFAULT_TOOL_OUTPUT_BYTES, output_cache = 1024u * 1024u;
        char fields[192];
        const char *cwd_key;
        int fields_len;
        json_t *instructions = json_object_get(data, "instructions");
        bool read_only_ok;
        bool legacy_instruction_metadata;

        /* Format 2 stored a turn's working directory as `workspace`. The
         * workspace feature is gone, so it maps onto the current cwd. */
        cwd_key = json_object_get(data, "cwd") ? "cwd" : "workspace";
        fields_len = snprintf(fields, sizeof(fields),
            "config input_kind instructions queue_id queue_seq%s text turn_id "
            "turn_number %s%s%s",
            json_object_get(data, "read_only") ? " read_only" : "", cwd_key,
            json_object_get(data, "received_at_ms") ? " received_at_ms" : "",
            json_object_get(data, "goal_id") ? " goal_id" : "");
        if (fields_len < 0 || (size_t)fields_len >= sizeof(fields)) goto invalid;
        /* Workspace-era turns predate the per-turn execution settings; their
         * absence uses the current defaults instead of refusing the record. */
        if (session->legacy_journal && json_is_object(config)) {
            if (json_object_get(config, "max_parallel_commands") &&
                (snag_json_integer_u64(config, "max_parallel_commands", &max_parallel) < 0 ||
                    max_parallel < 1u))
                goto invalid;
            if (json_object_get(config, "parallel_tool_calls") &&
                !json_is_boolean(json_object_get(config, "parallel_tool_calls")))
                goto invalid;
        }
        legacy_instruction_metadata = session->legacy_journal && json_is_array(instructions) &&
                                      json_array_size(instructions) > 0u &&
                                      json_is_object(json_array_get(instructions, 0u)) &&
                                      json_object_get(json_array_get(instructions, 0u), "bytes");
        read_only_ok = json_object_get(data, "read_only")
                           ? json_is_boolean(json_object_get(data, "read_only"))
                           : session->legacy_journal;
        /* Steering submitted after the previous turn's final request is
         * durable but has no model context yet. Carry exactly that state into
         * the next explicit/queued/goal turn; admitted steering may never
         * cross a turn boundary. */
        if (session->active_turn || session->process_count != 0u ||
            !snag_session_pending_steering_unadmitted(session) ||
            !input_fields_valid(data, fields) || !read_only_ok ||
            !(turn_id = snag_json_string(data, "turn_id")) ||
            !snag_hex_is_lower(turn_id, SNAG_ID_HEX_LEN) ||
            snag_json_integer_u64(data, "turn_number", &n) < 0 || n != session->turn_count + 1u ||
            !(kind = snag_json_string(data, "input_kind")) || !json_is_object(config) ||
            (!session->legacy_journal &&
                (snag_json_integer_u64(config, "max_parallel_commands", &max_parallel) < 0 ||
                    max_parallel < 1u ||
                    !json_is_boolean(json_object_get(config, "parallel_tool_calls")))) ||
            !(model = snag_json_string(config, "model")) || !*model ||
            !(provider = snag_json_string(config, "provider")) || !*provider ||
            strlen(provider) > SNAG_CONFIG_PROVIDER_NAME_MAX ||
            !(effort = snag_json_string(config, "effort")) || !*effort ||
            strlen(effort) >= sizeof(session->active_turn_effort) ||
            strlen(model) >= sizeof(session->active_turn_model) ||
            !snag_utf8_valid((const unsigned char *)model, strlen(model), true) ||
            (legacy_instruction_metadata
                    ? legacy_instructions_metadata_valid(instructions, error, error_size) < 0
                    : snag_instructions_metadata_valid(instructions, error, error_size) < 0) ||
            !(cwd = snag_json_string(data, cwd_key)) || strcmp(cwd, session->cwd) != 0 ||
            !(text = snag_json_string(data, "text")) || !*text)
            goto invalid;
#define OPTIONAL_EXEC_U32(key, value)                                                              \
    do {                                                                                           \
        if (json_object_get(config, (key)) &&                                                      \
            (snag_json_integer_u64(config, (key), &(value)) < 0 || (value) > UINT32_MAX))          \
            goto invalid;                                                                          \
    } while (0)
        OPTIONAL_EXEC_U32("default_yield_ms", default_yield);
        OPTIONAL_EXEC_U32("max_wait_ms", max_wait);
        OPTIONAL_EXEC_U32("default_timeout_ms", default_timeout);
        OPTIONAL_EXEC_U32("max_timeout_ms", max_timeout);
        OPTIONAL_EXEC_U32("tool_output_bytes", tool_output);
        OPTIONAL_EXEC_U32("output_cache_bytes", output_cache);
#undef OPTIONAL_EXEC_U32
        if (!max_wait || !max_timeout || !tool_output || default_yield > max_wait ||
            default_timeout > max_timeout || output_cache > SNAG_CONFIG_OUTPUT_CACHE_MAX)
            goto invalid;
        queued = strcmp(kind, "queued") == 0;
        goal = strcmp(kind, "goal") == 0;
        timer = strcmp(kind, "timer") == 0;
        if (!queued && !goal && !timer && strcmp(kind, "direct") != 0) goto invalid;
        if (timer && !session->pending_input) goto invalid;
        if (session->pending_input) {
            const json_t *pending = session->pending_input;
            if (queued || goal || strcmp(text, snag_json_string(pending, "text")) ||
                timer != (json_object_get(pending, "origin") != NULL) ||
                strcmp(model, snag_json_string(pending, "model")) ||
                strcmp(provider, snag_json_string(pending, "provider")) ||
                strcmp(effort, snag_json_string(pending, "effort")) ||
                (json_object_get(data, "content") != json_object_get(pending, "content") &&
                    !json_equal(
                        json_object_get(data, "content"), json_object_get(pending, "content"))) ||
                json_is_true(json_object_get(data, "read_only")) !=
                    json_is_true(json_object_get(pending, "read_only")))
                goto invalid;
        }
        const char *goal_id = snag_json_string(data, "goal_id");
        if (json_object_get(data, "goal_id")) {
            if (!goal || !goal_id || !snag_hex_is_lower(goal_id, SNAG_ID_HEX_LEN) ||
                json_integer_value(json_object_get(snag_goal_find(session, goal_id), "status")) !=
                    SNAG_GOAL_ACTIVE)
                goto invalid;
        }
        if (goal) {
            if (json_object_get(data, "content")) goto invalid;
            if (snag_goals_status(session) != SNAG_GOAL_ACTIVE ||
                json_is_true(json_object_get(data, "read_only")) ||
                !json_is_null(json_object_get(data, "queue_id")) ||
                !json_is_null(json_object_get(data, "queue_seq")) ||
                strcmp(text, SNAG_GOAL_CONTINUATION_TEXT) != 0)
                goto invalid;
        } else if (!queued) {
            if (!json_is_null(json_object_get(data, "queue_id")) ||
                !json_is_null(json_object_get(data, "queue_seq")) ||
                strlen(text) > SNAG_MAX_DIRECT_PROMPT)
                goto invalid;
        } else {
            const char *queue_id = snag_json_string(data, "queue_id");
            if (session->pending_queue_count == 0u || !session->pending_queue[0].text ||
                !queue_id || snag_json_integer_u64(data, "queue_seq", &queue_seq) < 0 ||
                strcmp(queue_id, session->pending_queue[0].queue_id) != 0 ||
                queue_seq != session->pending_queue[0].seq ||
                strcmp(text, session->pending_queue[0].text) != 0 ||
                (json_object_get(data, "content") != session->pending_queue[0].content &&
                    !json_equal(
                        json_object_get(data, "content"), session->pending_queue[0].content)) ||
                session->pending_queue[0].read_only !=
                    json_is_true(json_object_get(data, "read_only")) ||
                strlen(text) > SNAG_MAX_QUEUED_TEXT)
                goto invalid;
        }
        memcpy(session->active_turn_id, turn_id, sizeof(session->active_turn_id));
        if (!snag_strcpy(session->active_turn_model, sizeof(session->active_turn_model), model) ||
            !snag_strcpy(
                session->active_turn_provider, sizeof(session->active_turn_provider), provider) ||
            !snag_strcpy(session->active_turn_effort, sizeof(session->active_turn_effort), effort))
            goto invalid;
        session->input_received_ms = session->last_time_ms;
        session->input_first_context_ms = 0u;
        if (json_object_get(data, "received_at_ms") &&
            snag_json_integer_u64(data, "received_at_ms", &session->input_received_ms) < 0)
            goto invalid;
        uint64_t retry_limit = 5u;
        if (json_object_get(config, "max_turn_retries") &&
            (snag_json_integer_u64(config, "max_turn_retries", &retry_limit) < 0 ||
                retry_limit > UINT32_MAX))
            goto invalid;
        session->turn_retry_limit = (uint32_t)retry_limit;
        session->turn_retry_attempts = 0u;
        session->active_turn = true;
        session->last_turn_failed = false;
        session->policy_stopped = SNAG_POLICY_STOP_NONE;
        session->goal_policy_handoff = false;
        session->max_parallel_commands = (uint32_t)max_parallel;
        session->default_yield_ms = (uint32_t)default_yield;
        session->max_wait_ms = (uint32_t)max_wait;
        session->default_timeout_ms = (uint32_t)default_timeout;
        session->max_timeout_ms = (uint32_t)max_timeout;
        session->tool_output_bytes = (uint32_t)tool_output;
        session->output_cache_bytes = (uint32_t)output_cache;
        session->parallel_tool_calls =
            json_object_get(config, "parallel_tool_calls")
                ? json_is_true(json_object_get(config, "parallel_tool_calls"))
                : true;
        session->active_read_only = json_is_true(json_object_get(data, "read_only"));
        session->active_queued = queued;
        session->active_goal = goal;
        if (goal_id) memcpy(session->active_goal_id, goal_id, sizeof(session->active_goal_id));
        session->steering_deferred = false;
        if (replace_text(session, &session->active_prompt, "active_prompt", text,
                SNAG_MAX_DIRECT_PROMPT) < 0)
            return -1;
        session->turn_count = n;
        if (goal) ++session->goal_turn_count;
        session->active_cycle = 0;
        session->irc_reply_reminded = false;
        session->output_correction_used = false;
        clear_response_state(session);
        if (!goal &&
            ((!session->first_user && replace_text(session, &session->first_user, "first_user",
                                          text, SNAG_MAX_DIRECT_PROMPT) < 0) ||
                replace_text(
                    session, &session->last_user, "last_user", text, SNAG_MAX_DIRECT_PROMPT) < 0))
            return -1;
        if (queued && consume_oldest_queue(session) < 0) goto invalid;
        json_decref(session->pending_input);
        session->pending_input = NULL;
        session->active_instructions = json_deep_copy(json_object_get(data, "instructions"));
        if (!session->active_instructions) return -1;
    } else if (strcmp(type, "input_admitted") == 0) {
        json_t *ids = json_object_get(data, "steering_ids");
        uint64_t when;
        if (!snag_json_exact_keys(data, "steering_ids time_ms turn_id") || !current_turn ||
            !json_is_array(ids) || json_array_size(ids) > session->pending_steering_count ||
            snag_json_integer_u64(data, "time_ms", &when) < 0 || !when ||
            (session->input_first_context_ms && !json_array_size(ids)))
            goto invalid;
        if (!session->input_first_context_ms) session->input_first_context_ms = when;
        for (size_t i = 0; i < json_array_size(ids); ++i) {
            const char *id = json_string_value(json_array_get(ids, i));
            bool found = false;
            for (size_t j = 0; id && j < session->pending_steering_count; ++j) {
                struct snag_pending_steering *p = &session->pending_steering[j];
                if (!strcmp(p->steering_id, id) && !p->first_context_ms) {
                    p->first_context_ms = when;
                    found = true;
                    break;
                }
            }
            if (!found) goto invalid;
        }
    } else if (strcmp(type, "turn_yield_requested") == 0) {
        if (!current_turn || (!session->pending_call_count && !session->process_count) ||
            !snag_json_exact_keys(data, "turn_id"))
            goto invalid;
    } else if (strcmp(type, "turn_cancel_requested") == 0) {
        if (!current_turn || !snag_json_exact_keys(data, "turn_id")) goto invalid;
        session->cancel_requested = true;
    } else if (strcmp(type, "turn_recovery") == 0) {
        const char *message = snag_json_string(data, "message");
        bool retry = json_object_get(data, "retry_attempts") != NULL;
        if (!snag_json_exact_keys(
                data, retry ? "class message turn_id retry_attempts" : "class message turn_id") ||
            !current_turn ||
            (retry &&
                (snag_json_integer_u64(data, "retry_attempts", &session->turn_retry_attempts) < 0 ||
                    session->turn_retry_attempts > (uint64_t)UINT32_MAX + 1u)) ||
            !snag_json_string(data, "class") || !message || strlen(message) > 8192u ||
            session->response_open || !all_pending_finished(session))
            goto invalid;
        clear_response_state(session);
        /* Older writers cleared failed compaction only in memory. A recorded
         * failed attempt closes it on replay before the next compaction. */
        clear_compaction_state(session);
        if (session->recovery_count < UINT64_MAX) ++session->recovery_count;
    } else if (strcmp(type, "context_rebased") == 0) {
        const char *reason = snag_json_string(data, "reason");
        if (!snag_json_exact_keys(data, "reason turn_id") || !current_turn ||
            session->response_open || !all_pending_finished(session) ||
            !snag_string_in(reason, "goal_recovery turn_recovery"))
            goto invalid;
        session->context_rebase_seq = seq;
        memcpy(session->context_rebase_turn_id, session->active_turn_id,
            sizeof(session->context_rebase_turn_id));
        session->context_rebase_has_new_results = false;
        /* A recovery rebase replaces the measured request's history while
         * retaining its compact_id. The old usage/meter and anchor must not
         * describe (or bound) the new request until it is measured again. */
        session->context_meter.valid = false;
        session->usage_anchor.valid = false;
    } else if (strcmp(type, "response_started") == 0) {
        static const char keys[] =
            "irc_seq baseline_sha256 capability_version compact_id capacity_source count_method "
            "count_request_sha256 cycle effort hard_input_tokens input_tokens_bound model "
            "model_input_bytes model_input_sha256 profile_id provider provider_source_sha256 "
            "request_input_bytes request_input_count request_input_sha256 request_sha256 "
            "requested_output_tokens response_id source_bound steering_ids turn_id";
        static const char legacy_keys[] =
            "baseline_sha256 capability_version compact_id count_method count_request_sha256 "
            "cycle input_tokens_bound model model_input_sha256 profile_id request_sha256 "
            "response_id steering_ids turn_id";
        const char *response_id;
        const char *method;
        const char *compact_id;
        const char *capability;
        const char *capacity_source;
        const char *profile;
        const char *count_hash;
        const json_t *host_context;
        json_t *steering_ids;
        struct snag_input_observation value = {.valid = true};
        uint64_t cycle;
        bool state_allows_start;
        json_t *filled = NULL;
        bool has_full_accounting = true;

        /* The pre-accounting response record carried identity only; fill the
         * current fields with the values that schema implied and replay the
         * same validation for both shapes. */
        if (session->legacy_journal && snag_json_arg_keys(data, legacy_keys, "irc_seq", NULL, 0u)) {
            json_t *copy = json_deep_copy(data);
            if (!copy) return -1;
            if (json_object_set_new(copy, "capacity_source", json_string("unknown")) < 0 ||
                json_object_set_new(copy, "source_bound", json_false()) < 0 ||
                json_object_set_new(copy, "hard_input_tokens", json_null()) < 0 ||
                json_object_set_new(copy, "requested_output_tokens", json_null()) < 0 ||
                json_object_set_new(copy, "model_input_bytes", json_integer(0)) < 0 ||
                json_object_set_new(copy, "request_input_bytes", json_integer(0)) < 0 ||
                json_object_set_new(copy, "request_input_count", json_integer(0)) < 0 ||
                json_object_set_new(copy, "request_input_sha256", json_string("")) < 0 ||
                json_object_set_new(copy, "provider_source_sha256", json_string("")) < 0 ||
                json_object_set_new(copy, "provider", json_string(session->active_turn_provider)) <
                    0 ||
                json_object_set_new(copy, "effort", json_string(session->active_turn_effort)) < 0) {
                json_decref(copy);
                return -1;
            }
            filled = copy;
            data = filled;
            has_full_accounting = false;
        }
        response_id = snag_json_string(data, "response_id");
        method = snag_json_string(data, "count_method");
        compact_id = snag_json_string(data, "compact_id");
        capability = snag_json_string(data, "capability_version");
        capacity_source = snag_json_string(data, "capacity_source");
        profile = snag_json_string(data, "profile_id");
        count_hash = snag_json_string(data, "count_request_sha256");
        host_context = json_object_get(data, "host_context");
        steering_ids = json_object_get(data, "steering_ids");
        state_allows_start =
            !session->response_open &&
            session->response_terminal != SNAG_RESPONSE_TERMINAL_FAILED &&
            session->response_terminal != SNAG_RESPONSE_TERMINAL_INTERRUPTED &&
            (session->response_terminal != SNAG_RESPONSE_TERMINAL_STEERED ||
                session->pending_steering_count != 0u) &&
            (!session->response_complete ||
                ((session->pending_steering_count != 0u ||
                     (session->process_count && session->response_outcome == SNAG_GRAPH_FINAL)) &&
                    all_pending_finished(session) &&
                    session->response_outcome != SNAG_GRAPH_CONFLICT));
        bool has_irc_seq = json_object_get(data, "irc_seq") != NULL;
        /* Pre-watermark journals contain the same request facts without irc_seq. */
        session->response_irc_seq = 0u;
        /* Workspace-era journals admitted steering at the response boundary and
         * wrote no input_admitted record for it. */
        if (session->legacy_journal && json_is_array(steering_ids)) {
            for (size_t i = 0; i < json_array_size(steering_ids); ++i) {
                const char *id = json_string_value(json_array_get(steering_ids, i));
                for (size_t j = 0; id && j < session->pending_steering_count; ++j) {
                    struct snag_pending_steering *pending = &session->pending_steering[j];
                    if (!strcmp(pending->steering_id, id) && !pending->first_context_ms) {
                        pending->first_context_ms = session->last_time_ms;
                        break;
                    }
                }
            }
        }
        if (!snag_json_arg_keys(data, keys + (has_irc_seq ? 0u : sizeof("irc_seq ") - 1u),
                "host_context", NULL, 0u) ||
            (host_context && !host_context_valid(host_context)) ||
            (has_irc_seq &&
                snag_json_integer_u64(data, "irc_seq", &session->response_irc_seq) < 0) ||
            session->response_irc_seq > session->irc_received_seq || !current_turn ||
            !state_allows_start || !response_id ||
            !snag_hex_is_lower(response_id, SNAG_ID_HEX_LEN) || !method ||
            (!snag_string_in(method, "exact media_upper_bound unknown anchored_upper_bound "
                                     "statistical_upper_estimate qualified_upper_bound")) ||
            !capability || strcmp(capability, SNAJPAGENT_CAPABILITY_VERSION) != 0 ||
            !snag_strcpy(value.model, sizeof(value.model), snag_json_string(data, "model")) ||
            strcmp(value.model, session->active_turn_model) != 0 ||
            !snag_strcpy(
                value.provider, sizeof(value.provider), snag_json_string(data, "provider")) ||
            strcmp(value.provider, session->active_turn_provider) != 0 ||
            !snag_strcpy(value.provider_source_sha256, sizeof(value.provider_source_sha256),
                snag_json_string(data, "provider_source_sha256")) ||
            (has_full_accounting &&
                !snag_hex_is_lower(value.provider_source_sha256, SNAG_SHA256_HEX_LEN)) ||
            !snag_strcpy(value.effort, sizeof(value.effort), snag_json_string(data, "effort")) ||
            strcmp(value.effort, session->active_turn_effort) != 0 ||
            (!capacity_source ||
                (!snag_string_in(capacity_source,
                    "unknown advertised configured observed stale-catalog-ignored"))) ||
            (!json_is_true(json_object_get(data, "source_bound")) &&
                !json_is_false(json_object_get(data, "source_bound"))) ||
            (!json_is_null(json_object_get(data, "hard_input_tokens")) &&
                snag_json_integer_u64(data, "hard_input_tokens", &n) < 0) ||
            !snag_json_nullable_limit(data, "requested_output_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX,
                &value.requested_output_tokens) ||
            !profile || strcmp(profile, SNAJPAGENT_PROFILE_ID) != 0 ||
            (strcmp(method, "anchored_upper_bound") == 0
                    ? (!snag_input_observation_matches(&session->usage_anchor, value.provider,
                           value.model, value.effort, value.provider_source_sha256,
                           session->compact_id) ||
                          !snag_json_string(data, "baseline_sha256") ||
                          !snag_hex_is_lower(
                              snag_json_string(data, "baseline_sha256"), SNAG_SHA256_HEX_LEN) ||
                          strcmp(snag_json_string(data, "baseline_sha256"),
                              session->usage_anchor.model_input_sha256) != 0)
                    : !json_is_null(json_object_get(data, "baseline_sha256"))) ||
            (session->compact_id[0] == '\0'
                    ? !json_is_null(json_object_get(data, "compact_id"))
                    : (!compact_id || strcmp(compact_id, session->compact_id) != 0)) ||
            !json_is_array(steering_ids) ||
            json_array_size(steering_ids) != admitted_steering_count(session) ||
            !snag_strcpy(value.model_input_sha256, sizeof(value.model_input_sha256),
                snag_json_string(data, "model_input_sha256")) ||
            !snag_hex_is_lower(value.model_input_sha256, SNAG_SHA256_HEX_LEN) ||
            !snag_strcpy(value.request_input_sha256, sizeof(value.request_input_sha256),
                snag_json_string(data, "request_input_sha256")) ||
            (has_full_accounting &&
                !snag_hex_is_lower(value.request_input_sha256, SNAG_SHA256_HEX_LEN)) ||
            !snag_strcpy(value.request_sha256, sizeof(value.request_sha256),
                snag_json_string(data, "request_sha256")) ||
            !snag_hex_is_lower(value.request_sha256, SNAG_SHA256_HEX_LEN) || !count_hash ||
            !snag_hex_is_lower(count_hash, SNAG_SHA256_HEX_LEN) ||
            snag_json_integer_u64(data, "input_tokens_bound", &value.input_tokens) < 0 ||
            (strcmp(method, "unknown") == 0 && value.input_tokens != 0u) ||
            (strcmp(method, "anchored_upper_bound") == 0 &&
                value.input_tokens < session->usage_anchor.input_tokens) ||
            snag_json_integer_u64(data, "model_input_bytes", &value.model_input_bytes) < 0 ||
            (has_full_accounting && value.model_input_bytes == 0u) ||
            snag_json_integer_u64(data, "request_input_bytes", &value.request_input_bytes) < 0 ||
            (has_full_accounting && value.request_input_bytes == 0u) ||
            snag_json_integer_u64(data, "request_input_count", &value.request_input_count) < 0 ||
            (strcmp(method, "anchored_upper_bound") == 0 &&
                (value.request_input_bytes < session->usage_anchor.request_input_bytes ||
                    value.request_input_count < session->usage_anchor.request_input_count)) ||
            snag_json_integer_u64(data, "cycle", &cycle) < 0 ||
            cycle != (uint64_t)session->active_cycle + 1u || cycle > UINT_MAX)
            goto invalid;
        for (size_t i = 0u, admitted = 0u; i < session->pending_steering_count; ++i) {
            if (!session->pending_steering[i].first_context_ms) continue;
            json_t *entry = json_array_get(steering_ids, admitted++);
            const char *id = json_is_string(entry) ? json_string_value(entry) : NULL;
            if (!id || strcmp(id, session->pending_steering[i].steering_id) != 0) goto invalid;
        }
        clear_response_state(session);
        consume_admitted_steering(session);
        memcpy(session->active_response_id, response_id, sizeof(session->active_response_id));
        memcpy(value.compact_id, session->compact_id, sizeof(value.compact_id));
        session->active_accounting = value;
        if (strcmp(method, "exact") == 0) context_meter_set(session, value.input_tokens);
        session->active_cycle = (unsigned int)cycle;
        session->response_open = true;
        json_decref(filled);
    } else if (strcmp(type, "response_capacity_rejected") == 0) {
        const char *code = snag_json_string(data, "code");
        const char *message = snag_json_string(data, "message");
        const char *provider_source_sha256 = snag_json_string(data, "provider_source_sha256");
        const char *request_hash = snag_json_string(data, "request_sha256");
        json_t *observed_ceiling = json_object_get(data, "observed_hard_input_tokens");
        uint64_t context_limit_tokens = 0u;
        uint64_t requested_input_tokens = 0u;
        uint64_t expected_ceiling = 0u;
        uint64_t recorded_ceiling = 0u;
        bool expected_ceiling_known;
        bool same_binding;

        if (!snag_json_exact_keys(data,
                "code context_limit_tokens cycle message observed_hard_input_tokens "
                "provider_source_sha256 request_sha256 requested_input_tokens response_id "
                "turn_id") ||
            !current_response(session, data) || !code ||
            strcmp(code, "context_length_exceeded") != 0 || !message || strlen(message) > 255u ||
            !provider_source_sha256 ||
            !snag_hex_is_lower(provider_source_sha256, SNAG_SHA256_HEX_LEN) || !request_hash ||
            !snag_hex_is_lower(request_hash, SNAG_SHA256_HEX_LEN) ||
            strcmp(request_hash, session->active_accounting.request_sha256) != 0 ||
            !snag_json_nullable_limit(
                data, "context_limit_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX, &context_limit_tokens) ||
            !snag_json_nullable_limit(data, "requested_input_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX,
                &requested_input_tokens) ||
            !snag_json_nullable_limit(
                data, "observed_hard_input_tokens", SNAG_CONFIG_TOKEN_LIMIT_MAX, &recorded_ceiling))
            goto invalid;
        expected_ceiling = snag_capacity_safety_ceiling(context_limit_tokens,
            requested_input_tokens, session->active_accounting.requested_output_tokens);
        expected_ceiling_known = expected_ceiling != 0u;
        if (expected_ceiling_known != !json_is_null(observed_ceiling) ||
            (expected_ceiling_known && expected_ceiling != recorded_ceiling))
            goto invalid;
        same_binding =
            session->capacity_ceiling_valid &&
            strcmp(session->capacity_ceiling_provider, session->active_turn_provider) == 0 &&
            strcmp(session->capacity_ceiling_model, session->active_turn_model) == 0 &&
            strcmp(session->capacity_ceiling_source_sha256, provider_source_sha256) == 0;
        if (expected_ceiling_known &&
            (!same_binding || expected_ceiling < session->capacity_ceiling_input_tokens)) {
            if (!snag_strcpy(session->capacity_ceiling_provider,
                    sizeof(session->capacity_ceiling_provider), session->active_turn_provider) ||
                !snag_strcpy(session->capacity_ceiling_model,
                    sizeof(session->capacity_ceiling_model), session->active_turn_model) ||
                !snag_strcpy(session->capacity_ceiling_source_sha256,
                    sizeof(session->capacity_ceiling_source_sha256), provider_source_sha256))
                goto invalid;
            session->capacity_ceiling_input_tokens = expected_ceiling;
            session->capacity_ceiling_valid = true;
        }
        session->capacity_rejection = session->active_accounting;
        clear_response_state(session);
    } else if (strcmp(type, "response_output_correction") == 0) {
        const char *correction_id = snag_json_string(data, "correction_id");
        const char *text = snag_json_string(data, "text");
        json_t *partial = json_object_get(data, "partial_public");
        size_t len;
        bool cyber = text && strcmp(text, SNAG_CYBER_CLARIFICATION) == 0;

        if (!snag_json_exact_keys(data, "correction_id cycle partial_public response_id text "
                                        "turn_id") ||
            !current_response(session, data) || (!cyber && session->output_correction_used) ||
            !correction_id || !snag_hex_is_lower(correction_id, SNAG_ID_HEX_LEN) ||
            pending_user_id_exists(session, correction_id) || !text ||
            (!cyber && strcmp(text, SNAG_EMPTY_OUTPUT_CORRECTION) != 0 &&
                strcmp(text, SNAG_OVERSIZED_OUTPUT_CORRECTION) != 0) ||
            snag_partial_public_validate(partial, error, error_size) < 0 ||
            session->pending_steering_bytes >
                SNAG_MAX_PENDING_STEERING_BYTES - (len = strlen(text)))
            goto invalid;
        if (cyber)
            for (size_t i = 0; i < json_array_size(partial); ++i)
                if (strcmp(snag_json_string(json_array_get(partial, i), "kind"), "assistant"))
                    goto invalid;
        if (add_pending_steering(session, correction_id, text, len, seq) < 0) return -1;
        clear_response_state(session);
        if (!cyber) session->output_correction_used = true;
    } else if (strcmp(type, "response_output") == 0) {
        uint64_t index, offset;
        json_t *item = json_object_get(data, "item");
        const char *text = snag_json_string(item, "text");
        size_t len = text ? strlen(text) : 0u;
        if (!snag_json_exact_keys(data, "cycle index item offset response_id turn_id") ||
            !current_response(session, data) || snag_json_integer_u64(data, "index", &index) < 0 ||
            snag_json_integer_u64(data, "offset", &offset) < 0 || !len ||
            len > SNAG_MAX_PUBLIC_ITEM ||
            session->response_public_bytes > SNAG_MAX_RESPONSE_GRAPH - len)
            goto invalid;
        json_t *one = json_pack("[O]", item);
        int valid = one ? snag_partial_public_validate(one, error, error_size) : -1;
        json_decref(one);
        if (valid < 0) goto invalid;
        size_t count = json_array_size(session->response_public);
        if (index > count || (index < count && index + 1u != count)) goto invalid;
        json_t *copy =
            session->response_public ? json_copy(session->response_public) : json_array();
        if (!copy) return -1;
        if (index == count) {
            json_t *owned = json_deep_copy(item);
            if (offset || !owned || json_array_append_new(copy, owned) < 0) {
                if (offset) json_decref(owned);
                json_decref(copy);
                goto invalid;
            }
        } else {
            json_t *old = json_array_get(copy, (size_t)index);
            const char *prior = snag_json_string(old, "text");
            static const char *const keys[] = {
                "kind", "phase", "local_item_id", "provider_item_id"};
            for (size_t i = 0u; i < sizeof(keys) / sizeof(keys[0]); ++i) {
                if (strcmp(snag_json_string(old, keys[i]), snag_json_string(item, keys[i]))) {
                    json_decref(copy);
                    goto invalid;
                }
            }
            struct snag_buf joined = {.max = SNAG_MAX_PUBLIC_ITEM};
            json_t *replacement = json_copy(old);
            int rc = offset == strlen(prior) && replacement &&
                             snag_buf_append(&joined, prior, (size_t)offset) == 0 &&
                             snag_buf_append(&joined, text, len) == 0
                         ? snag_json_set_new(replacement, "text",
                               json_stringn((const char *)joined.data, joined.len))
                         : -1;
            if (rc == 0) rc = json_array_set_new(copy, (size_t)index, json_incref(replacement));
            snag_buf_free(&joined);
            json_decref(replacement);
            if (rc < 0) {
                json_decref(copy);
                goto invalid;
            }
        }
        if (snag_partial_public_validate(copy, error, error_size) < 0) {
            json_decref(copy);
            goto invalid;
        }
        json_decref(session->response_public);
        session->response_public = copy;
        session->response_public_bytes += len;
    } else if (strcmp(type, "response_interrupted") == 0) {
        static const char origins[] = "user steering recovery output";
        static const char reasons[] = "cancelled steered control process_lost output_lost";
        const char *origin = snag_json_string(data, "origin");
        const char *reason = snag_json_string(data, "reason");
        json_t *partial = json_object_get(data, "partial_public");
        if (!snag_json_exact_keys(data, "cycle origin partial_public reason response_id turn_id") ||
            !current_response(session, data) || !snag_string_in(origin, origins) ||
            !snag_string_in(reason, reasons) ||
            ((strcmp(origin, "steering") == 0) != (strcmp(reason, "steered") == 0)) ||
            (strcmp(origin, "steering") == 0 && session->pending_steering_count == 0u) ||
            snag_partial_public_validate(partial, error, error_size) < 0)
            goto invalid;
        session->response_open = false;
        session->response_complete = false;
        session->response_terminal =
            strcmp(origin, "steering") == 0  ? SNAG_RESPONSE_TERMINAL_STEERED
            : strcmp(reason, "control") == 0 ? SNAG_RESPONSE_TERMINAL_NONE
                                             : SNAG_RESPONSE_TERMINAL_INTERRUPTED;
    } else if (strcmp(type, "response_failed") == 0) {
        static const char classes[] = "context provider protocol resource output internal";
        const char *class_name = snag_json_string(data, "class");
        const char *message = snag_json_string(data, "message");
        json_t *partial = json_object_get(data, "partial_public");
        uint64_t retry_count;
        bool has_policy = json_object_get(data, "policy_stopped") != NULL;
        bool has_retry = json_object_get(data, "turn_retry_attempts") != NULL;
        bool has_handoff = json_object_get(data, "new_input") != NULL;
        const json_t *policy = json_object_get(data, "policy");
        if (policy &&
            (!snag_json_exact_keys(policy, "code type clarification_skipped") ||
                !snag_text_valid(snag_json_string(policy, "code"), 0u, 63u) ||
                !snag_text_valid(snag_json_string(policy, "type"), 0u, 63u) ||
                !snag_text_valid(snag_json_string(policy, "clarification_skipped"), 1u, 127u)))
            goto invalid;
        if (!snag_json_exact_keys(
                data, policy ? "class cycle message partial_public response_id retry_count turn_id "
                               "policy_stopped turn_retry_attempts new_input policy"
                      : has_handoff ? "class cycle message partial_public response_id retry_count "
                                      "turn_id policy_stopped turn_retry_attempts new_input"
                      : has_retry   ? "class cycle message partial_public response_id retry_count "
                                      "turn_id policy_stopped turn_retry_attempts"
                      : has_policy
                          ? "class cycle message partial_public response_id retry_count turn_id "
                            "policy_stopped"
                          : "class cycle message partial_public response_id retry_count turn_id") ||
            (has_policy && !json_is_boolean(json_object_get(data, "policy_stopped"))) ||
            (has_handoff && !json_is_boolean(json_object_get(data, "new_input"))) ||
            !current_response(session, data) || !snag_string_in(class_name, classes) || !message ||
            strlen(message) > 8192u ||
            snag_partial_public_validate(partial, error, error_size) < 0 ||
            snag_json_integer_u64(data, "retry_count", &retry_count) < 0 || retry_count > 2u)
            goto invalid;
        session->response_open = false;
        session->response_complete = false;
        session->response_terminal = SNAG_RESPONSE_TERMINAL_FAILED;
        session->response_handoff = json_is_true(json_object_get(data, "new_input"));
        if (!strcmp(class_name, "context") && !json_array_size(partial))
            session->capacity_rejection = session->active_accounting;
        if (has_retry && (snag_json_integer_u64(
                              data, "turn_retry_attempts", &session->turn_retry_attempts) < 0 ||
                             session->turn_retry_attempts > (uint64_t)UINT32_MAX + 1u))
            goto invalid;
        if (has_policy)
            session->policy_stopped = json_is_true(json_object_get(data, "policy_stopped"))
                                          ? SNAG_POLICY_STOP_PROVIDER
                                          : SNAG_POLICY_STOP_NONE;
    } else if (strcmp(type, "response_completed") == 0) {
        if (session->response_irc_seq > session->irc_consumed_seq)
            session->irc_consumed_seq = session->response_irc_seq;
        json_t *items = json_object_get(data, "items");
        const char *provider_response_id = snag_json_string(data, "provider_response_id");
        const char *response_id = snag_json_string(data, "response_id");
        const char *status = snag_json_string(data, "status");
        struct snag_graph_decision decision;
        /* The event owns these values until admission finishes. Retained session
         * fields copy their text; classification does not mutate this view. */
        struct snag_response_graph graph = {.provider_response_id = (char *)provider_response_id,
            .items = items,
            .count = json_array_size(items)};
        const json_t *continuation = json_object_get(data, "continuation");
        const char *scope = snag_json_string(data, "continuation_scope");
        if (json_object_get(data, "continuation_scope") &&
            (!scope || !snag_hex_is_lower(scope, SNAG_SHA256_HEX_LEN))) {
            clause = "continuation-scope";
            goto invalid;
        }
        if (continuation && !json_is_null(continuation) &&
            (!scope || !snag_response_continuation_valid(continuation, graph.count))) {
            clause = "continuation";
            goto invalid;
        }
        if (!snag_json_exact_keys(data,
                "cycle items provider_response_id response_id status turn_id "
                "usage") &&
            !snag_json_exact_keys(data,
                "cycle items provider_response_id response_id status turn_id "
                "usage continuation continuation_scope")) {
            clause = "keys";
            goto invalid;
        }
        if (!current_response(session, data)) {
            clause = "current";
            goto invalid;
        }
        if (!status || strcmp(status, "completed") != 0) {
            clause = "status";
            goto invalid;
        }
        if (!json_is_array(items)) {
            clause = "items";
            goto invalid;
        }
        if (snag_response_usage_from_json(json_object_get(data, "usage"), &graph.usage) < 0) {
            clause = "usage";
            goto invalid;
        }
        if (snag_response_graph_classify(&graph, &decision, error, error_size) < 0) {
            clause = "graph";
            goto invalid;
        }
        if (session->context_rebase_seq &&
            !strcmp(session->context_rebase_turn_id, session->active_turn_id))
            session->context_rebase_has_new_results = true;
        if (snag_input_observation_matches(&session->capacity_rejection,
                session->active_accounting.provider, session->active_accounting.model,
                session->active_accounting.effort,
                session->active_accounting.provider_source_sha256,
                session->capacity_rejection.compact_id))
            session->capacity_rejection.valid = false;
        if (graph.usage.cached_known || graph.usage.input_known || graph.usage.output_known ||
            graph.usage.reasoning_known || graph.usage.total_known) {
            struct snag_usage_totals *totals = &session->usage_totals;
            if (totals->responses != UINT64_MAX) ++totals->responses;
            if (graph.usage.input_known &&
                totals->input_tokens <= UINT64_MAX - graph.usage.input_tokens)
                totals->input_tokens += graph.usage.input_tokens;
            if (graph.usage.cached_known &&
                (!graph.usage.input_known ||
                    graph.usage.cached_input_tokens <= graph.usage.input_tokens)) {
                /* The reported cache figure is believed only while it stays a subset of the
                 * input. */
                totals->cached_seen = true;
                if (totals->cached_input_tokens <= UINT64_MAX - graph.usage.cached_input_tokens)
                    totals->cached_input_tokens += graph.usage.cached_input_tokens;
                if (graph.usage.input_known) {
                    uint64_t uncached = graph.usage.input_tokens - graph.usage.cached_input_tokens;
                    if (totals->uncached_input_tokens <= UINT64_MAX - uncached)
                        totals->uncached_input_tokens += uncached;
                }
            } else if (graph.usage.input_known &&
                       totals->uncached_input_tokens <= UINT64_MAX - graph.usage.input_tokens) {
                /* No cache figure, or an impossible one: the whole input counts as uncached. */
                totals->uncached_input_tokens += graph.usage.input_tokens;
            }
            if (graph.usage.output_known &&
                totals->output_tokens <= UINT64_MAX - graph.usage.output_tokens)
                totals->output_tokens += graph.usage.output_tokens;
            if (graph.usage.reasoning_known &&
                totals->reasoning_tokens <= UINT64_MAX - graph.usage.reasoning_tokens)
                totals->reasoning_tokens += graph.usage.reasoning_tokens;
            if (graph.usage.total_known &&
                totals->total_tokens <= UINT64_MAX - graph.usage.total_tokens)
                totals->total_tokens += graph.usage.total_tokens;
        }
        if (graph.usage.input_known) {
            session->usage_anchor = session->active_accounting;
            /* An already-started compaction may finish during the response.
             * The durable anchor follows completion-time lineage, not the meter. */
            memcpy(session->usage_anchor.compact_id, session->compact_id,
                sizeof(session->usage_anchor.compact_id));
            session->usage_anchor.input_tokens = graph.usage.input_tokens;
            context_meter_set(session, graph.usage.input_tokens);
        }
        session->response_open = false;
        session->response_complete = true;
        session->response_terminal = SNAG_RESPONSE_TERMINAL_NONE;
        session->response_outcome = decision.outcome;
        if (decision.outcome == SNAG_GRAPH_CALLS || decision.outcome == SNAG_GRAPH_FINAL)
            session->turn_retry_attempts = 0u;
        else if (decision.outcome != SNAG_GRAPH_REFUSAL &&
                 session->turn_retry_attempts <= UINT32_MAX)
            ++session->turn_retry_attempts;
        if (decision.outcome == SNAG_GRAPH_REFUSAL)
            session->policy_stopped = SNAG_POLICY_STOP_REFUSAL;
        session->pending_call_count = 0;
        session->final_item_id[0] = '\0';
        session->final_response_id[0] = '\0';
        for (size_t i = 0; i < graph.count; ++i) {
            struct snag_response_item view = snag_response_graph_item(&graph, i);
            const struct snag_response_item *item = &view;
            if (item->kind == SNAG_ITEM_TOOL_CALL) {
                struct snag_pending_call *pending;
                if (session->pending_call_count == session->pending_call_capacity) {
                    size_t capacity =
                        session->pending_call_capacity ? session->pending_call_capacity * 2u : 16u;
                    struct snag_pending_call *grown;
                    if (capacity < session->pending_call_capacity) return -1;
                    grown = realloc(session->pending_calls, capacity * sizeof(*grown));
                    if (!grown) return -1;
                    session->pending_calls = grown;
                    session->pending_call_capacity = capacity;
                }
                pending = &session->pending_calls[session->pending_call_count++];
                if (strlen(item->name) >= sizeof(pending->tool_name)) {
                    clause = "tool-name";
                    diag_call = item->call_id;
                    goto invalid;
                }
                if (snag_pending_call_from_item(item, session->cwd, pending) < 0) {
                    return -1;
                }
            }
        }
        if (decision.outcome == SNAG_GRAPH_FINAL || decision.outcome == SNAG_GRAPH_REFUSAL) {
            struct snag_response_item view = snag_response_graph_item(&graph, decision.final_index);
            const struct snag_response_item *item = &view;
            memcpy(session->final_item_id, item->local_item_id, sizeof(session->final_item_id));
            memcpy(session->final_response_id, response_id, sizeof(session->final_response_id));
        }
    } else if (strcmp(type, "tool_started") == 0) {
        const char *action = snag_json_string(data, "action_sha256");
        const char *call_id = snag_json_string(data, "call_id");
        const char *cwd = snag_json_string(data, "resolved_workdir");
        struct snag_pending_call *call;
        if (!snag_json_exact_keys(data, "action_sha256 call_id resolved_workdir turn_id") ||
            !current_turn || !session->response_complete ||
            session->response_outcome != SNAG_GRAPH_CALLS || !action ||
            !snag_hex_is_lower(action, SNAG_SHA256_HEX_LEN) || !cwd ||
            strcmp(cwd, session->cwd) != 0 || !call_id ||
            !(call = find_pending_call(session, call_id)) ||
            strcmp(action, call->action_sha256) != 0 || call->started || call->finished)
            goto invalid;
        if (session->active_read_only && !snag_read_only_tool(call->tool_name)) goto invalid;
        if (!strcmp(call->tool_name, "exec_command")) {
            struct snag_process_state *process;
            if (session->process_count >= session->max_parallel_commands ||
                snag_session_process(session, call->process_handle))
                goto invalid;
            if (session->process_count == session->process_capacity) {
                size_t capacity = session->process_capacity ? session->process_capacity * 2u : 8u;
                struct snag_process_state *grown;

                if (capacity < session->process_capacity) return snag_errno(EOVERFLOW);
                grown = realloc(session->processes, capacity * sizeof(*grown));
                if (!grown) return snag_errno(ENOMEM);
                memset(grown + session->process_capacity, 0,
                    (capacity - session->process_capacity) * sizeof(*grown));
                session->processes = grown;
                session->process_capacity = capacity;
            }
            process = &session->processes[session->process_count++];
            memset(process, 0, sizeof(*process));
            memcpy(process->handle, call->process_handle, sizeof(process->handle));
            memcpy(process->command, call->command, sizeof(process->command));
            memcpy(process->workdir, call->workdir, sizeof(process->workdir));
        } else if (!strcmp(call->tool_name, "write_stdin")) {
            if (!snag_session_process(session, call->process_handle) &&
                (!session->legacy_journal || replay_process_add(session, call->process_handle,
                                                 call->command, call->workdir) < 0))
                goto invalid;
            for (size_t i = 0u; i < session->pending_call_count; ++i)
                if (session->pending_calls[i].started &&
                    !strcmp(session->pending_calls[i].process_handle, call->process_handle))
                    goto invalid;
        }
        call->started = true;
    } else if (strcmp(type, "tool_finished") == 0) {
        const char *call_id = snag_json_string(data, "call_id");
        json_t *result = json_object_get(data, "result");
        const char *status = snag_json_string(result, "status");
        const char *handle = snag_json_string(result, "handle");
        struct snag_pending_call *call;
        diag_call = call_id;
        diag_status = status;
        if (!snag_json_exact_keys(data, "call_id result turn_id")) {
            clause = "keys";
            goto invalid;
        }
        if (!current_turn) {
            clause = "turn";
            goto invalid;
        }
        if (!session->response_complete) {
            clause = "complete";
            goto invalid;
        }
        if (!call_id) {
            clause = "call";
            goto invalid;
        }
        if (!(call = find_pending_call(session, call_id))) {
            clause = "found";
            goto invalid;
        }
        if (call->finished) {
            clause = "fin";
            goto invalid;
        }
        if (snag_tool_result_valid(result) < 0) {
            clause = "valid";
            goto invalid;
        }
        if (!status) {
            clause = "status";
            goto invalid;
        }
        if (call->started) {
            /* A tool may refuse its own arguments after dispatch: edit_file reads
             * the target and reports not_run when the old text does not occur
             * exactly once. That refusal stays truthful only for a call that
             * spawned no process, because snag_tool_result_valid already forces a
             * null handle for not_run/denied; a process-owning call keeps the
             * strict rule. */
            if (snag_string_in(status, "not_run denied") && call->process_handle[0]) {
                clause = "not-run-with-process";
                goto invalid;
            }
        } else if (!snag_string_in(status, "not_run denied")) {
            clause = "unstarted-status";
            goto invalid;
        }
        struct snag_process_state *process = snag_session_process(session, call->process_handle);
        if (call->started && call->process_handle[0]) {
            /* Workspace-era journals recorded a still-running process inline in
             * the result and wrote no process_started event; there is no state
             * to keep, so the call is taken as finished. */
            if (!process) {
                if (!session->legacy_journal) {
                    clause = "process";
                    goto invalid;
                }
            } else {
                json_t *ref = json_object_get(result, "output_ref");
                if (ref) {
                    const char *ref_handle = snag_json_string(ref, "handle");
                    const char *const begin[] = {"stdout_start", "stderr_start"};
                    const char *const end[] = {"stdout_end", "stderr_end"};
                    if (!ref_handle || strcmp(ref_handle, process->handle)) {
                        clause = "output-ref-handle";
                        goto invalid;
                    }
                    for (unsigned int s = 0u; s < 2u; ++s) {
                        uint64_t from, to;
                        if (snag_json_integer_u64(ref, begin[s], &from) < 0 ||
                            snag_json_integer_u64(ref, end[s], &to) < 0 ||
                            from != process->collected_bytes[s] || to != process->output_bytes[s]) {
                            clause = "output-ref-bounds";
                            goto invalid;
                        }
                        process->collected_bytes[s] = to;
                    }
                } else if ((process->output_bytes[0] || process->output_bytes[1]) &&
                           strcmp(status, "outcome_unknown")) {
                    clause = "output-unref";
                    goto invalid;
                }
                if (!strcmp(status, "running")) {
                    if (!handle || strcmp(handle, process->handle)) {
                        /* Workspace-era journals minted the result's process id
                     * apart from the replayed call state; the call still ends. */
                        if (!session->legacy_journal) {
                            clause = "running-handle";
                            goto invalid;
                        }
                    }
                } else if (strcmp(status, "outcome_unknown")) {
                    remove_process(session, process);
                }
            }
        } else if (!strcmp(status, "running")) {
            if (!session->legacy_journal) goto invalid;
        }
        call->finished = true;
        if (all_pending_finished(session) && session->response_outcome == SNAG_GRAPH_CALLS) {
            clear_response_state(session);
        }
    } else if (snag_string_in(type, "hosted_search_started hosted_search_finished")) {
        /* Provider-executed search evidence: display-only and never a local
         * call, so it carries no pending-call or result contract. */
        bool started = strcmp(type, "hosted_search_started") == 0;
        const char *item_id = snag_json_string(data, "item_id");
        const char *status = snag_json_string(data, "status");
        json_t *action = json_object_get(data, "action");
        json_t *sources = json_object_get(data, "sources");

        if (!current_turn) {
            clause = "turn";
            goto invalid;
        }
        if (!session->response_open) {
            clause = "open";
            goto invalid;
        }
        if (!snag_provider_id_valid(item_id)) {
            clause = "item";
            goto invalid;
        }
        if (started) {
            if (!snag_json_exact_keys(data, "item_id turn_id") &&
                !snag_json_exact_keys(data, "action item_id turn_id")) {
                clause = "keys";
                goto invalid;
            }
            if (action &&
                (!json_is_object(action) ||
                    snag_json_digest_bounded(action, SNAG_MAX_HOSTED_ACTION, NULL, NULL) < 0)) {
                clause = "action";
                goto invalid;
            }
        } else {
            if (!snag_text_valid(status, 1u, 64u)) {
                clause = "status";
                goto invalid;
            }
            if (!snag_json_exact_keys(data, "item_id status turn_id") &&
                !snag_json_exact_keys(data, "item_id sources status turn_id")) {
                clause = "keys";
                goto invalid;
            }
            if (sources) {
                if (!json_is_array(sources)) {
                    clause = "sources";
                    goto invalid;
                }
                for (size_t i = 0; i < json_array_size(sources); ++i)
                    if (!snag_text_valid(json_string_value(json_array_get(sources, i)), 1u,
                            SNAG_MAX_HOSTED_SOURCE_URL)) {
                        clause = "source";
                        goto invalid;
                    }
            }
        }
    } else if (strcmp(type, "process_output") == 0) {
        const char *handle = snag_json_string(data, "handle");
        struct snag_process_state *process = snag_session_process(session, handle);
        uint64_t stream, offset;
        int rc;
        if (!current_turn || !process || snag_json_integer_u64(data, "stream", &stream) < 0 ||
            stream > 1u || snag_json_integer_u64(data, "offset", &offset) < 0 ||
            offset != process->output_bytes[stream])
            goto invalid;
        struct snag_buf bytes = {.max = 16384u};
        rc = snag_process_output_decode(data, &bytes);
        if (rc == 0 && bytes.len && offset <= (uint64_t)INT64_MAX - bytes.len)
            process->output_bytes[stream] += bytes.len;
        else
            rc = -1;
        snag_buf_free(&bytes);
        if (rc < 0) goto invalid;
    } else if (strcmp(type, "process_closed") == 0) {
        static const char causes[] =
            "user_interrupt provider_failure protocol_failure tool_failure output_failure "
            "internal_failure";
        const char *cause = snag_json_string(data, "cause");
        const char *handle = snag_json_string(data, "handle");
        json_t *result = json_object_get(data, "result");
        const char *status = snag_json_string(result, "status");
        struct snag_process_state *process = snag_session_process(session, handle);
        if (!snag_json_exact_keys(data, "cause handle result turn_id") || !current_turn ||
            session->response_open ||
            (session->response_complete && !all_pending_finished(session)) || !handle ||
            !snag_hex_is_lower(handle, SNAG_ID_HEX_LEN) || !process ||
            !snag_string_in(cause, causes) || snag_tool_result_valid(result) < 0 ||
            !snag_string_in(
                status, "succeeded failed signaled timed_out cancelled outcome_unknown io_failed"))
            goto invalid;
        remove_process(session, process);
    } else if (snag_string_in(
                   type, "turn_completed turn_completed_silent turn_interrupted turn_failed")) {
        const char *reason = snag_json_string(data, "reason");
        bool completed = !strcmp(type, "turn_completed") || !strcmp(type, "turn_completed_silent");

        if (!current_turn || session->process_count) goto invalid;
        if (completed) {
            /* A steer that arrived after this turn's last request is pending
             * input for the next turn, not unfinished work in this one. */
            if (!session->response_complete || session->pending_call_count ||
                !snag_session_pending_steering_unadmitted(session))
                goto invalid;
            if (!strcmp(type, "turn_completed")) {
                const char *item_id = snag_json_string(data, "final_item_id");
                const char *response_id = snag_json_string(data, "final_response_id");
                if (!snag_json_exact_keys(data, "final_item_id final_response_id turn_id") ||
                    (session->response_outcome != SNAG_GRAPH_FINAL &&
                        session->response_outcome != SNAG_GRAPH_REFUSAL) ||
                    !item_id || strcmp(item_id, session->final_item_id) || !response_id ||
                    strcmp(response_id, session->final_response_id))
                    goto invalid;
            } else {
                const char *response_id = snag_json_string(data, "response_id");
                if (!snag_json_exact_keys(data, "reason response_id turn_id") ||
                    session->response_outcome != SNAG_GRAPH_NONPRODUCTIVE || !response_id ||
                    strcmp(response_id, session->active_response_id) ||
                    !snag_string_in(reason, "room_update_quiet reply_reminder_exhausted") ||
                    (!strcmp(reason, "reply_reminder_exhausted") && !session->irc_reply_reminded))
                    goto invalid;
            }
        } else {
            if (session->response_open ||
                (session->response_complete && !all_pending_finished(session)))
                goto invalid;
            bool user_cancel = !strcmp(type, "turn_interrupted") &&
                snag_string_in(snag_json_string(data, "origin"), "user") &&
                snag_string_in(reason, "cancelled");
            if (!user_cancel &&
                (!session->response_handoff || !strcmp(type, "turn_interrupted")))
                session->queue_armed = false;
            if (!strcmp(type, "turn_interrupted")) {
                if (!snag_json_exact_keys(data, "origin reason turn_id") ||
                    !snag_string_in(snag_json_string(data, "origin"), "user recovery output") ||
                    !snag_string_in(reason, "cancelled process_lost output_lost session_recovered"))
                    goto invalid;
            } else {
                const char *message = snag_json_string(data, "message");
                if (!snag_json_exact_keys(data, "class message turn_id") ||
                    !snag_string_in(snag_json_string(data, "class"),
                        "context provider protocol tool persistence resource output internal") ||
                    !message || strlen(message) > 8192u)
                    goto invalid;
                session->last_turn_failed = true;
                session->retry_read_only = session->active_read_only;
                if (session->active_goal_id[0] && session->policy_stopped &&
                    snag_goal_policy_held(snag_goal_find(session, session->active_goal_id))) {
                    session->goal_policy_fence_seq = seq;
                    session->goal_policy_handoff = true;
                    session->context_rebase_seq = seq;
                    memcpy(session->context_rebase_turn_id, session->active_turn_id,
                        sizeof(session->context_rebase_turn_id));
                    session->context_rebase_has_new_results = false;
                    session->context_meter.valid = false;
                    session->usage_anchor.valid = false;
                }
            }
            clear_pending_steering(session);
        }
        /* Keep the terminal fact until a fresh turn starts. The same field
         * already travels through both checkpoint formats. */
        enum snag_policy_stop stop = session->policy_stopped;
        clear_turn_state(session);
        session->policy_stopped = stop;
    } else if (strcmp(type, "rule_log") == 0) {
        /* Observational only: a matched filter rule recorded a line. It never
         * changes session state, but replay must accept it or a session that
         * used a log rule could not be resumed. */
        if (!snag_json_exact_keys(data, "chain message rule")) goto invalid;
    } else if (strcmp(type, "rule_transform") == 0) {
        /* A rule replaced the mutable payload before dispatch. The original
         * proposal stays in response_completed; this typed projection links the
         * original action digest to the effective one so replay recomputes the
         * same pending-call digest that tool_started will validate. */
        const char *call_id = snag_json_string(data, "call_id");
        const char *original = snag_json_string(data, "original_sha256");
        const char *effective = snag_json_string(data, "effective_sha256");
        struct snag_pending_call *call;
        if (!snag_json_exact_keys(data, "call_id effective_sha256 original_sha256 rule") ||
            !call_id || !snag_json_string(data, "rule") || !original || !effective ||
            !snag_hex_is_lower(original, SNAG_SHA256_HEX_LEN) ||
            !snag_hex_is_lower(effective, SNAG_SHA256_HEX_LEN) ||
            !(call = find_pending_call(session, call_id)) || call->started || call->finished ||
            strcmp(call->action_sha256, original) != 0)
            goto invalid;
        memcpy(call->action_sha256, effective, SNAG_SHA256_HEX_LEN + 1u);
    } else if (strcmp(type, "session_checkpoint") == 0) {
        const json_t *state = json_object_get(data, "state");
        const json_t *context = json_object_get(data, "context");
        uint64_t revision;
        if (!snag_json_exact_keys(data, "context format snapshot_v state") ||
            !json_is_object(state) || !context ||
            (!json_is_object(context) && !json_is_null(context)) ||
            snag_json_integer_u64(data, "snapshot_v", &revision) < 0 ||
            (revision < 1u || revision > 3u) ||
            (revision >= 2u && !json_is_object(json_object_get(state, "voice_history"))) ||
            (session->irc_conversations && revision != 3u) ||
            ((revision == 3u) != (json_object_get(state, "irc_conversations") != NULL)) ||
            (revision == 3u &&
                !snag_irc_conversations_valid(json_object_get(state, "irc_conversations"), seq)) ||
            (json_object_get(state, "irc_activity") &&
                !snag_irc_activity_valid(json_object_get(state, "irc_activity"),
                    json_object_get(state, "irc_conversations"), seq)) ||
            snag_json_integer_u64(data, "format", &n) < 0 || n != 4u ||
            strcmp(snag_json_string(state, "id") ? snag_json_string(state, "id") : "", session->id))
            goto invalid;
        if (!live) {
            json_decref(session->checkpoint_state);
            json_decref(session->checkpoint_context);
            session->checkpoint_state = json_incref((json_t *)state);
            session->checkpoint_context =
                json_is_null(context) ? NULL : json_incref((json_t *)context);
        }
        session->checkpoint_has_context = !json_is_null(context);
    } else {
        return snag_fail(error, error_size, ENOTSUP,
            "event type %s is not implemented by this checkpoint", type);
    }
    if (!session->pending_queue_count) session->queue_armed = false;
    return 0;
invalid: {
    char detail[512];
    if (clause)
        (void)snprintf(detail, sizeof(detail),
            "invalid %s transition at sequence %llu (clause=%s call=%s status=%s)", type,
            (unsigned long long)seq, clause, diag_call ? diag_call : "-",
            diag_status ? diag_status : "-");
    else
        (void)snprintf(detail, sizeof(detail), "invalid %s transition at sequence %llu", type,
            (unsigned long long)seq);
    if (!importing) record_refusal(session, detail);
    if (!live && !importing && session->legacy_journal) {
        /* A format-2 journal predates the current record contract. Its
             * records stay in the durable history, but a record whose shape is
             * no longer reconstructible contributes no state instead of making
             * the session unloadable; new journals and live appends keep the
             * strict error. */
        return 0;
    }
    return snag_fail(error, error_size, EINVAL, "%s", detail);
}
}

static int report_response_work(struct snag_work_totals *, const json_t *);

static json_t *
empty_goal_account(void)
{
    return json_pack("{s:i,s:i,s:i,s:i,s:i,s:i,s:i,s:n}", "turns", 0, "starts", 0,
        "completions", 0, "known", 0, "tokens", 0, "active_ms", 0, "time_gaps", 0,
        "token_budget");
}

static bool
goal_account_valid(const json_t *account)
{
    static const char *const fields[] = {"turns", "starts", "completions", "known", "tokens",
        "active_ms", "time_gaps"};
    uint64_t counts[sizeof(fields) / sizeof(fields[0])];
    const json_t *budget = json_object_get(account, "token_budget");
    if (!snag_json_exact_keys(account,
            "turns starts completions known tokens active_ms time_gaps token_budget") ||
        (!json_is_null(budget) && (!json_is_integer(budget) || json_integer_value(budget) <= 0)))
        return false;
    for (size_t i = 0u; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (snag_json_integer_u64(account, fields[i], &counts[i]) < 0) return false;
    }
    return counts[1] >= counts[2] && counts[2] >= counts[3] && (counts[3] || !counts[4]);
}

bool
snag_goal_work_valid(const struct snag_session *s, const json_t *work)
{
    const json_t *goals = json_object_get(work, "goals");
    const json_t *members = json_object_get(work, "members");
    const char *id;
    const json_t *row;
    if (!snag_json_exact_keys(work, "session goals members") || !json_is_object(goals) ||
        !json_is_object(members) || !goal_account_valid(json_object_get(work, "session")) ||
        json_object_size(goals) != json_object_size(s->goals) ||
        (json_object_size(members) != 0u) != (s->active_turn && s->active_goal)) return false;
    json_object_foreach((json_t *)goals, id, row) {
        if (!snag_goal_find(s, id) || !goal_account_valid(row)) return false;
    }
    json_object_foreach((json_t *)members, id, row) {
        if (!json_is_true(row) || !json_object_get(goals, id) ||
            json_object_get(snag_goal_find(s, id), "replaced_by")) return false;
    }
    return true;
}

const json_t *
snag_goal_account(const struct snag_session *s, const char *id)
{
    return json_object_get(json_object_get(s->goal_work, "goals"), id);
}

const char *
snag_goal_limit(const json_t *account)
{
    const json_t *budget = json_object_get(account, "token_budget");
    if (!json_is_integer(budget)) return NULL;
    if (json_integer_value(json_object_get(account, "tokens")) >= json_integer_value(budget))
        return "budget_limited";
    if (!json_equal(json_object_get(account, "starts"), json_object_get(account, "known")))
        return "usage_limited";
    return NULL;
}

bool
snag_goal_turn_budgeted(const struct snag_session *s)
{
    const json_t *members = json_object_get(s->goal_work, "members");
    const char *id;
    const json_t *member;
    json_object_foreach((json_t *)members, id, member) {
        (void)member;
        if (json_is_integer(json_object_get(snag_goal_account(s, id), "token_budget"))) return true;
    }
    return false;
}

const char *
snag_goal_turn_limit(const struct snag_session *s)
{
    if (s->response_open) return NULL;
    const json_t *members = json_object_get(s->goal_work, "members");
    const char *id;
    const json_t *member;
    const char *limit = NULL;
    json_object_foreach((json_t *)members, id, member) {
        (void)member;
        const char *reason = snag_goal_limit(snag_goal_account(s, id));
        if (reason && !strcmp(reason, "usage_limited")) return reason;
        if (reason) limit = reason;
    }
    return limit;
}

static int
add_account_value(json_t *account, const char *field, uint64_t value)
{
    uint64_t current;
    if (snag_json_integer_u64(account, field, &current) < 0 ||
        value > (uint64_t)INT64_MAX - current) return snag_errno(EOVERFLOW);
    return json_object_set_new(account, field, json_integer((json_int_t)(current + value)));
}

static int
account_goal_event(json_t *table, const char *id, const struct snag_work_totals *delta,
    const uint64_t *active_ms, bool time_boundary)
{
    json_t *account = json_copy(json_object_get(table, id));
    const struct snag_work_measure *tokens = &delta->tokens[SNAG_WORK_UNCACHED_PLUS_OUTPUT];
    int rc = -1;
    if (account && add_account_value(account, "turns", delta->turns) == 0 &&
        add_account_value(account, "starts", delta->response_starts) == 0 &&
        add_account_value(account, "completions", delta->response_completions) == 0 &&
        add_account_value(account, "known", tokens->known) == 0 &&
        add_account_value(account, "tokens", tokens->sum) == 0 &&
        (!time_boundary || (active_ms ? add_account_value(account, "active_ms", *active_ms) :
                                       add_account_value(account, "time_gaps", 1u)) == 0)) {
        rc = json_object_set(table, id, account);
    }
    json_decref(account);
    return rc;
}

static int
limit_goal_members(struct snag_session *s, const json_t *accounts, json_t *members)
{
    json_t *goals = NULL;
    const char *id;
    const json_t *member;
    json_object_foreach(members, id, member) {
        (void)member;
        const json_t *goal = snag_goal_find(s, id);
        if (!snag_goal_limit(json_object_get(accounts, id)) ||
            json_integer_value(json_object_get(goal, "status")) != SNAG_GOAL_ACTIVE) continue;
        /* Keep the accounted usage gap and let the policy finisher record the blocker. */
        if (s->active_turn && !s->response_open && s->policy_stopped &&
            !strcmp(id, s->active_goal_id)) {
            continue;
        }
        if (!goals) goals = json_copy(s->goals);
        json_t *paused = json_copy((json_t *)goal);
        if (!goals || !paused || json_object_set_new(paused, "status",
                json_integer(SNAG_GOAL_PAUSED)) < 0 || json_object_set(goals, id, paused) < 0) {
            json_decref(paused);
            json_decref(goals);
            return -1;
        }
        json_decref(paused);
        if (!strcmp(id, s->goal_id)) s->goal_status = SNAG_GOAL_PAUSED;
    }
    if (goals) {
        json_decref(s->goals);
        s->goals = goals;
    }
    return 0;
}

static bool
goal_turn_participant(const struct snag_session *s, const char *id, const json_t *goal)
{
    return (!s->active_goal_id[0] || !strcmp(id, s->active_goal_id)) &&
        json_integer_value(json_object_get(goal, "status")) == SNAG_GOAL_ACTIVE;
}

static int
reduce_goal_work(struct snag_session *s, const char *type, const json_t *data,
    const uint64_t *active_ms)
{
    const json_t *budget = json_object_get(data, "token_budget");
    if (!s->goal_work_enabled) return (active_ms || budget) ? snag_errno(EINVAL) : 0;
    if (budget && !json_is_null(budget) &&
        (!json_is_integer(budget) || json_integer_value(budget) <= 0)) return snag_errno(EINVAL);
    if (!strcmp(type, "session_created")) {
        if (s->goal_work) return snag_errno(EINVAL);
        s->goal_work = json_pack("{s:o,s:{},s:{}}", "session", empty_goal_account(),
            "goals", "members");
        return s->goal_work ? 0 : -1;
    }
    if (!strcmp(type, "session_forked") && json_object_get(data, "goals")) {
        if (!s->goal_work || json_object_size(json_object_get(s->goal_work, "goals")))
            return snag_errno(EINVAL);
        json_t *accounts = json_object();
        json_t *copy = json_copy(s->goal_work);
        if (!accounts || !copy || json_object_set(copy, "goals", accounts) < 0) {
            json_decref(accounts);
            json_decref(copy);
            return -1;
        }
        size_t i;
        const json_t *row;
        int rc = 0;
        json_array_foreach(json_object_get(data, "goals"), i, row) {
            json_t *account = empty_goal_account();
            rc = !account || json_object_set(account, "token_budget",
                json_object_get(row, "token_budget")) < 0 ? -1 :
                json_object_set(accounts, snag_json_string(row, "child_id"), account);
            json_decref(account);
            if (rc < 0) break;
        }
        json_decref(accounts);
        if (rc < 0) {
            json_decref(copy);
            return -1;
        }
        json_decref(s->goal_work);
        s->goal_work = copy;
        return 0;
    }

    bool turn = !strcmp(type, "turn_started");
    bool started = !strcmp(type, "response_started");
    bool completed = !strcmp(type, "response_completed");
    bool closed = snag_string_in(type,
        "turn_completed turn_completed_silent turn_interrupted turn_failed");
    bool goal = !strcmp(type, "goal_started");
    bool replaced = !strcmp(type, "goal_replaced");
    bool interrupted = snag_string_in(type, "response_interrupted response_failed");
    bool time_boundary = completed || closed;
    if ((budget && !goal && strcmp(type, "goal_reworded")) || (active_ms && !time_boundary))
        return snag_errno(EINVAL);
    if (!(turn || started || completed || closed || goal || replaced || budget || interrupted))
        return 0;

    json_t *work = json_copy(s->goal_work);
    json_t *accounts = json_copy(json_object_get(work, "goals"));
    json_t *members = turn ? json_object() : json_copy(json_object_get(work, "members"));
    int rc = -1;
    if (!work || !accounts || !members) goto done;
    if (goal || replaced || budget) {
        const char *id = snag_json_string(data, "goal_id");
        const char *new_id = replaced ? snag_json_string(data, "new_goal_id") : id;
        json_t *account = goal ? empty_goal_account() : json_copy(json_object_get(accounts, id));
        bool saved = account && (!budget || json_object_set(account, "token_budget",
            (json_t *)budget) == 0) && json_object_set(accounts, new_id, account) == 0;
        json_decref(account);
        if (!saved) goto done;
        if (replaced && json_object_get(members, id) &&
            (json_object_del(members, id) < 0 ||
                json_object_set_new(members, new_id, json_true()) < 0)) goto done;
    }
    if (turn && s->active_goal) {
        const char *id;
        const json_t *row;
        json_object_foreach(s->goals, id, row) {
            if (goal_turn_participant(s, id, row) &&
                json_object_set_new(members, id, json_true()) < 0) goto done;
        }
        if (!json_object_size(members)) goto done;
    }
    if (turn || started || time_boundary) {
        struct snag_work_totals delta = {.turns = turn, .response_starts = started};
        if ((completed && report_response_work(&delta, data) < 0) ||
            account_goal_event(work, "session", &delta, active_ms, time_boundary) < 0) goto done;
        const char *id;
        const json_t *active;
        json_object_foreach(members, id, active) {
            (void)active;
            if (account_goal_event(accounts, id, &delta, active_ms, time_boundary) < 0) goto done;
        }
    }
    if ((completed || interrupted || closed) && limit_goal_members(s, accounts, members) < 0)
        goto done;
    if (closed) json_object_clear(members);
    if (json_object_set(work, "goals", accounts) < 0 ||
        json_object_set(work, "members", members) < 0) goto done;
    json_decref(s->goal_work);
    s->goal_work = work;
    work = NULL;
    rc = 0;
done:
    json_decref(members);
    json_decref(accounts);
    json_decref(work);
    return rc;
}

static int
apply_timed_event(struct snag_session *s, const char *type, const json_t *data, uint64_t seq,
    bool live, bool importing, const uint64_t *active_ms, char *error, size_t error_size)
{
    if (!strncmp(type, "timer_", 6u)) {
        if (!snag_string_in(type, "timer_scheduled timer_fired timer_cancelled") ||
            reduce_timer(s, type, data, seq) < 0)
            return snag_fail(error, error_size, EINVAL, "invalid timer transition");
        return 0;
    }
    if (strncmp(type, "goal_", 5u)) {
        int rc = apply_event_one(s, type, data, seq, live, importing, error, error_size);
        if (!rc && !strcmp(type, "input_received") && json_object_get(data, "timer_id") &&
            reduce_timer(s, type, data, seq) < 0)
            return snag_fail(error, error_size, EINVAL, "invalid timer wakeup receipt");
        if (!rc && !strcmp(type, "turn_started") && s->active_goal && s->goals) {
            json_t *goals = json_copy(s->goals);
            if (!goals) return -1;
            const char *id;
            const json_t *goal;
            json_object_foreach(s->goals, id, goal) {
                if (!goal_turn_participant(s, id, goal)) continue;
                json_t *updated = json_copy((json_t *)goal);
                json_int_t turns = json_integer_value(json_object_get(goal, "turns"));
                if (!updated || turns == INT64_MAX ||
                    json_object_set_new(updated, "turns", json_integer(turns + 1)) < 0 ||
                    json_object_set(goals, id, updated) < 0) {
                    json_decref(updated);
                    json_decref(goals);
                    return -1;
                }
                json_decref(updated);
            }
            json_decref(s->goals);
            s->goals = goals;
            s->goal_turn_count = (uint64_t)json_integer_value(
                json_object_get(snag_goal_find(s, s->goal_id), "turns"));
        }
        return rc ? rc : reduce_goal_work(s, type, data, active_ms);
    }
    if (snag_goals_restore(s, 0u, 0u, 0u) < 0) return -1;
    const char *id = snag_json_string(data, "goal_id");
    const json_t *previous = snag_goal_find(s, id);
    bool starting = !strcmp(type, "goal_started");
    const json_t *budget = json_object_get(data, "token_budget");
    if (budget && !s->goal_work_enabled)
        return snag_fail(error, error_size, ENOTSUP, "goal budget requires managed accounting");
    const char *replacement = snag_json_string(data, "new_goal_id");
    if ((starting && previous) || (!starting && !previous) ||
        (replacement && snag_goal_find(s, replacement)))
        return snag_fail(error, error_size, EINVAL,
            "%s: unknown or reused goal identity", type);
    json_t *goals = s->goals ? json_copy(s->goals) : json_object();
    if (!goals || load_goal(s, starting ? NULL : previous) < 0) {
        json_decref(goals);
        return -1;
    }
    uint64_t prompt_seq = (uint64_t)json_integer_value(json_object_get(previous, "prompt_seq"));
    uint64_t prompt_offset = (uint64_t)json_integer_value(
        json_object_get(previous, "prompt_offset"));
    uint64_t blocker_seq = (uint64_t)json_integer_value(json_object_get(previous, "blocker_seq"));
    uint64_t revision = s->goal_revision;
    if (apply_event_one(s, type, data, seq, live, importing, error, error_size) < 0) {
        json_decref(goals);
        return -1;
    }
    if (starting || replacement ||
        (!strcmp(type, "goal_reworded") && s->goal_revision != revision)) {
        prompt_seq = seq;
        prompt_offset = starting ? 20u : replacement ? 37u : 21u;
    }
    if (!strcmp(type, "goal_blocked")) blocker_seq = seq;
    json_t *goal = goal_snapshot(s, prompt_seq, prompt_offset, blocker_seq);
    if (replacement) {
        json_t *old = json_copy((json_t *)previous);
        if (!old || json_object_set_new(old, "replaced_by", json_string(replacement)) < 0 ||
            json_object_set_new(old, "status", json_integer(SNAG_GOAL_CANCELLED)) < 0 ||
            json_object_set_new(old, "wait_for", json_string("")) < 0 ||
            json_object_set(goals, id, old) < 0) {
            json_decref(old);
            json_decref(goal);
            json_decref(goals);
            return -1;
        }
        json_decref(old);
    }
    if (!goal || json_object_set_new(goals, s->goal_id, goal) < 0) {
        json_decref(goals);
        return -1;
    }
    json_decref(s->goals);
    s->goals = goals;
    return reduce_goal_work(s, type, data, active_ms);
}

static int
apply_event(struct snag_session *s, const char *type, const json_t *data, uint64_t seq,
    bool live, bool importing, char *error, size_t error_size)
{
    return apply_timed_event(s, type, data, seq, live, importing, NULL, error, error_size);
}

int
snag_store_reduce_timed_event(struct snag_session *s, const char *type, const json_t *data,
    uint64_t sequence, const uint64_t *active_ms, char *error, size_t error_size)
{
    if (!s || !type || !json_is_object(data) || !sequence)
        return snag_fail(error, error_size, EINVAL, "invalid verified state transition");
    if (active_ms && (!s->goal_work_enabled || !snag_string_in(type,
            "response_completed turn_completed turn_completed_silent "
            "turn_interrupted turn_failed")))
        return snag_fail(error, error_size, EINVAL, "invalid native activity record");
    return apply_timed_event(s, type, data, sequence, false, true, active_ms, error, error_size);
}

int
snag_store_reduce_event(struct snag_session *state, const char *type, const json_t *data,
    uint64_t sequence, char *error, size_t error_size)
{
    return snag_store_reduce_timed_event(state, type, data, sequence, NULL, error, error_size);
}

static ssize_t
session_read_at(struct snag_session *session, void *buffer, size_t size, int64_t offset)
{
    if (session->history_cancel && session->history_cancel(session->history_cancel_opaque)) {
        return snag_errno(ECANCELED);
    }
    if (!session->pending_log) return snag_pread(session->log_fd, buffer, size, offset);
    if (offset < 0 || (uint64_t)offset > session->pending_log->len) return snag_errno(EIO);
    size_t available = session->pending_log->len - (size_t)offset;
    if (size > available) size = available;
    if (size) memcpy(buffer, session->pending_log->data + (size_t)offset, size);
    return (ssize_t)size;
}

static int
read_event_log(struct snag_session *source, struct snag_session *verifier, int64_t boundary,
    enum snag_tail_policy tail_policy, snag_session_event_fn fn, void *opaque,
    const struct snag_process_state *cursor, bool apply_suffix,
    struct snag_legacy_recovery *recovery, int64_t *complete_end_out, uint64_t *next_seq_out,
    char *error, size_t error_size)
{
    unsigned char chunk[8192];
    int64_t complete_end = cursor ? (int64_t)cursor->log_offset : 0;
    int64_t read_off = complete_end;
    uint64_t seq = cursor ? cursor->log_seq : 1u;
    int rc = -1;

    struct snag_buf line = {.max = SNAG_CHECKPOINT_EVENT_MAX};
    for (;;) {
        size_t want = sizeof(chunk);
        ssize_t got;

        if (boundary >= 0) {
            if (read_off == boundary) break;
            if (read_off > boundary) {
                errno = EIO;
                goto boundary_error;
            }
            if ((int64_t)want > boundary - read_off) want = (size_t)(boundary - read_off);
        }
        got = session_read_at(source, chunk, want, read_off);
        if (got < 0) {
            if (errno == EINTR) continue;
            snag_errorf(error, error_size, "cannot read event log: %s", strerror(errno));
            goto out;
        }
        if (got == 0) {
            if (boundary >= 0 && read_off != boundary) goto boundary_error;
            break;
        }
        read_off += got;
        for (ssize_t i = 0; i < got;) {
            json_t *event;
            const char *type;
            json_t *data;
            char jerr[192];

            /* Parse whole records from the read chunk; only records crossing
             * chunk boundaries need an owned buffer. */
            const unsigned char *newline = memchr(chunk + i, '\n', (size_t)(got - i));
            size_t span = newline ? (size_t)(newline - (chunk + i)) : (size_t)(got - i);
            if (recovery && newline)
                recovery->problem_end = read_off - (int64_t)(got - i) + (int64_t)span + 1;
            if (span && (!newline || line.len) && snag_buf_append(&line, chunk + i, span) < 0) {
                snag_errorf(error, error_size, "event line exceeds checkpoint limit");
                goto out;
            }
            if (!newline) break;
            const unsigned char *record = line.len ? line.data : chunk + i;
            size_t record_len = line.len ? line.len : span;
            i += (ssize_t)span;
            if (!record_len) {
                (void)snag_fail(error, error_size, EINVAL, "blank event line at sequence %llu",
                    (unsigned long long)seq);
                goto out;
            }
            event = snag_json_load_canonical_bounded(record, record_len,
                record_len > SNAG_MAX_EVENT_LINE ? SNAG_CHECKPOINT_EVENT_MAX : SNAG_MAX_EVENT_LINE,
                jerr, sizeof(jerr));
            if (!event) {
                snag_errorf(
                    error, error_size, "corrupt event %llu: %s", (unsigned long long)seq, jerr);
                goto out;
            }
            const char *event_type = snag_json_string(event, "type");
            uint64_t pointer = 0u;
            bool indexed = json_integer_value(json_object_get(event, "v")) == 2;
            bool pointer_valid =
                !indexed || (snag_json_integer_u64(event, "checkpoint_offset", &pointer) == 0 &&
                                pointer <= (uint64_t)complete_end &&
                                (event_type && !strcmp(event_type, "session_checkpoint")
                                        ? pointer == (uint64_t)complete_end
                                        : ((cursor && !apply_suffix) ||
                                              pointer == (uint64_t)verifier->checkpoint_offset)));
            if ((record_len > SNAG_MAX_EVENT_LINE &&
                    (!event_type || strcmp(event_type, "session_checkpoint"))) ||
                (!recovery && !pointer_valid) ||
                (!indexed && (verifier->checkpoint_seq || verifier->format_version == 4u))) {
                json_decref(event);
                (void)snag_fail(error, error_size, EINVAL,
                    "invalid checkpoint pointer at event %llu", (unsigned long long)seq);
                goto out;
            }
            if (!common_event_valid(event, verifier, seq, &type, &data, error, error_size)) {
                json_decref(event);
                goto out;
            }
            if (recovery && seq == 1u && strcmp(type, "session_created")) {
                json_decref(event);
                (void)snag_fail(error, error_size, EINVAL, "legacy source has no creation record");
                goto out;
            }
            bool derived = recovery && !strcmp(type, "session_checkpoint");
            if ((!cursor || apply_suffix) && !derived &&
                apply_event(verifier, type, data, seq, false, recovery != NULL, error, error_size) <
                    0) {
                json_decref(event);
                goto out;
            }
            if (recovery && indexed)
                pointer = derived ? (uint64_t)complete_end : (uint64_t)verifier->checkpoint_offset;
            if (indexed && (!cursor || apply_suffix)) {
                verifier->checkpoint_offset = (int64_t)pointer;
                if (!strcmp(type, "session_checkpoint")) verifier->checkpoint_seq = seq;
            }
            complete_end = read_off - (int64_t)(got - i - 1);
            if (fn) {
                verifier->log_end = complete_end;
                verifier->next_seq = seq + 1u;
                if (fn(opaque, cursor && !apply_suffix ? NULL : verifier, seq, type, data, error,
                        error_size) < 0) {
                    json_decref(event);
                    goto out;
                }
            }
            json_decref(event);
            if (recovery) {
                recovery->verified_records = seq;
                recovery->verified_end = complete_end;
                if (derived) ++recovery->discarded_checkpoints;
                if (!pointer_valid) ++recovery->repaired_pointers;
                recovery->problem_seq = seq + 1u;
                recovery->problem_start = complete_end;
                recovery->problem_end = boundary;
            }
            ++seq;
            snag_buf_reset(&line);
            ++i;
        }
    }
    if (line.len && ((!recovery && boundary >= 0) || tail_policy == SNAG_TAIL_REJECT)) {
        (void)snag_fail(error, error_size, EINVAL, "event log has an incomplete final suffix");
        goto out;
    }
    if (line.len && tail_policy == SNAG_TAIL_TRUNCATE &&
        (snag_truncate(source->log_fd, complete_end) < 0 || snag_sync_file(source->log_fd) < 0)) {
        snag_errorf(error, error_size, "cannot truncate incomplete log tail: %s", strerror(errno));
        goto out;
    }
    if (complete_end_out) *complete_end_out = complete_end;
    if (next_seq_out) *next_seq_out = seq;
    rc = 0;
    goto out;

boundary_error:
    (void)snag_fail(error, error_size, EIO, "event log ended before recorded boundary");
out:
    snag_buf_free(&line);
    return rc;
}

int
snag_store_reconcile_legacy(struct snag_session *source, struct snag_session *restored,
    snag_session_event_fn fn, void *opaque, struct snag_legacy_recovery *recovery, char *error,
    size_t error_size)
{
    snag_file_info before, after;
    struct snag_session verifier;
    int64_t complete_end = 0;
    uint64_t next_seq = 1u;
    if (!source || !restored || source == restored || !recovery || source->log_fd < 0 ||
        source->lock_fd < 0 || source->pending_log || restored->dir_fd >= 0 ||
        restored->log_fd >= 0 || restored->lock_fd >= 0 || restored->pending_log ||
        !snag_hex_is_lower(source->id, SNAG_ID_HEX_LEN))
        return snag_fail(
            error, error_size, EINVAL, "invalid locked legacy import source/destination");
    if (snag_fstat(source->log_fd, &before) < 0 || !S_ISREG(before.st_mode) || before.st_size < 0)
        return snag_fail(error, error_size, EINVAL, "cannot inspect legacy source");
    *recovery = (struct snag_legacy_recovery){.problem_seq = 1u, .problem_end = before.st_size};
    snag_session_init(&verifier);
    memcpy(verifier.id, source->id, sizeof(verifier.id));
    int rc = read_event_log(source, &verifier, before.st_size, SNAG_TAIL_IGNORE, fn, opaque, NULL,
        false, recovery, &complete_end, &next_seq, error, error_size);
    if (rc == 0 &&
        (snag_fstat(source->log_fd, &after) < 0 || !snag_file_unchanged(&before, &after))) {
        recovery->problem_seq = 1u;
        recovery->problem_start = 0;
        recovery->problem_end = before.st_size;
        rc = snag_fail(error, error_size, EAGAIN, "legacy source changed during import");
    }
    if (rc == 0 && next_seq == 1u)
        rc = snag_fail(error, error_size, EINVAL, "legacy source has no complete events");
    if (rc == 0) {
        verifier.log_end = complete_end;
        verifier.next_seq = next_seq;
        recovery->incomplete_tail_bytes = (uint64_t)(before.st_size - complete_end);
        recovery->problem_seq = 0u;
        recovery->problem_start = recovery->problem_end = 0;
        snag_session_close(restored);
        *restored = verifier;
        return 0;
    }
    snag_session_close(&verifier);
    return rc;
}

/* Seek backwards through a private append-only journal; at most the final
 * event is parsed before jumping to its checkpoint byte offset. */
static int64_t
previous_newline(struct snag_session *session, int64_t before)
{
    unsigned char chunk[8192];
    int64_t floor = before > (int64_t)SNAG_CHECKPOINT_EVENT_MAX + 1
                        ? before - (int64_t)SNAG_CHECKPOINT_EVENT_MAX - 1
                        : 0;
    while (before > floor) {
        int64_t available = before - floor;
        size_t size = available < (int64_t)sizeof(chunk) ? (size_t)available : sizeof(chunk);
        int64_t start = before - (int64_t)size;
        ssize_t n = session_read_at(session, chunk, size, start);
        if (n < 0 && errno == EINTR) continue;
        if (n != (ssize_t)size) return -2;
        for (size_t i = size; i > 0; --i)
            if (chunk[i - 1u] == '\n') return start + (int64_t)i - 1;
        before = start;
    }
    if (floor) {
        errno = EOVERFLOW;
        return -2;
    }
    return -1;
}

static json_t *
read_record_at(struct snag_session *session, int64_t offset, int64_t *end_out)
{
    struct snag_buf bytes = {.max = SNAG_CHECKPOINT_EVENT_MAX};
    json_t *record = NULL;
    int64_t pos = offset;
    char error[192];
    for (;;) {
        unsigned char chunk[8192];
        ssize_t n = session_read_at(session, chunk, sizeof(chunk), pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        const unsigned char *newline = memchr(chunk, '\n', (size_t)n);
        size_t length = newline ? (size_t)(newline - chunk) : (size_t)n;
        if (snag_buf_append(&bytes, chunk, length) < 0) break;
        pos += (int64_t)length;
        if (!newline) continue;
        if (end_out) *end_out = pos + 1;
        record = snag_json_load_canonical_bounded(bytes.data, bytes.len,
            bytes.len > SNAG_MAX_EVENT_LINE ? SNAG_CHECKPOINT_EVENT_MAX : SNAG_MAX_EVENT_LINE,
            error, sizeof(error));
        break;
    }
    snag_buf_free(&bytes);
    return record;
}

static ssize_t
history_read(void *opaque, void *buffer, size_t length, int64_t offset)
{
    return session_read_at(opaque, buffer, length, offset);
}

static int64_t
history_record_end(struct snag_session *session, int64_t start)
{
    int64_t position = start;
    while (position < session->log_end) {
        unsigned char bytes[8192];
        int64_t left = session->log_end - position;
        size_t want = left < (int64_t)sizeof(bytes) ? (size_t)left : sizeof(bytes);
        ssize_t got = session_read_at(session, bytes, want, position);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || (size_t)got > want) return -1;
        unsigned char *newline = memchr(bytes, '\n', (size_t)got);
        if (newline) return position + (int64_t)(newline - bytes) + 1;
        position += got;
        if ((uint64_t)(position - start) > SNAG_CHECKPOINT_EVENT_MAX + 1u) return -1;
    }
    return -1;
}

static json_t *
history_record_read(struct snag_session *session, int64_t start, int64_t *end,
    char digest[SNAG_SHA256_HEX_LEN + 1u])
{
    digest[0] = '\0';
    if (start < 0 || start >= session->log_end) return NULL;
    if (*end <= start) *end = history_record_end(session, start);
    if (*end <= start || *end > session->log_end ||
        (uint64_t)(*end - start - 1) > SNAG_CHECKPOINT_EVENT_MAX)
        return NULL;
    static const char tail[] = ",\"type\":\"session_checkpoint\",\"v\":1}\n";
    unsigned char suffix[sizeof(tail) - 1u];
    if (*end - start >= (int64_t)sizeof(suffix)) {
        ssize_t got;
        do {
            got = session_read_at(session, suffix, sizeof(suffix), *end - sizeof(suffix));
        } while (got < 0 && errno == EINTR);
        if (got != (ssize_t)sizeof(suffix)) return NULL;
        if (suffix[sizeof(suffix) - 3u] == '2') suffix[sizeof(suffix) - 3u] = '1';
        if (!memcmp(suffix, tail, sizeof(suffix))) {
            return snag_store_checkpoint_metadata(history_read, session, start, *end, digest);
        }
    }
    if ((uint64_t)(*end - start - 1) > SNAG_MAX_EVENT_LINE) return NULL;
    int64_t observed = -1;
    json_t *record = read_record_at(session, start, &observed);
    if (observed != *end) {
        json_decref(record);
        return NULL;
    }
    return record;
}

static int
history_record_valid(struct snag_session *session, json_t *record, int64_t start, int64_t end,
    uint64_t seq, const char *digest, char *error, size_t error_size)
{
    struct snag_session verifier;
    snag_session_init(&verifier);
    memcpy(verifier.id, session->id, sizeof(verifier.id));
    const char *prev = snag_json_string(record, "prev_sha256"), *type;
    json_t *data;
    if (!prev || !snag_hex_is_lower(prev, SNAG_SHA256_HEX_LEN)) goto invalid;
    if (seq != 1u) memcpy(verifier.prev_sha256, prev, sizeof(verifier.prev_sha256));
    if (!common_event_valid_digest(
            record, &verifier, seq, &type, &data, digest[0] ? digest : NULL, error, error_size))
        return -1;
    if (start < 0 || end <= start || end > session->log_end || (start == 0) != (seq == 1u) ||
        ((uint64_t)(end - start - 1) > SNAG_MAX_EVENT_LINE && strcmp(type, "session_checkpoint")))
        goto invalid;
    if (json_integer_value(json_object_get(record, "v")) == 2) {
        uint64_t pointer;
        if (snag_json_integer_u64(record, "checkpoint_offset", &pointer) < 0 ||
            pointer > (uint64_t)start ||
            (!strcmp(type, "session_checkpoint") ? pointer != (uint64_t)start
                                                 : (start > 0 && pointer == (uint64_t)start)))
            goto invalid;
    }
    return 0;
invalid:
    return snag_fail(error, error_size, EINVAL, "invalid history record boundary");
}

int
snag_store_legacy_cursor_at(struct snag_session *session, int64_t offset,
    struct snag_journal_cursor *out, char *error, size_t error_size)
{
    if (!session || !out || (!session->pending_log && session->log_fd < 0) || offset < 0 ||
        offset > session->log_end || !session->next_seq)
        return snag_fail(error, error_size, EINVAL, "invalid legacy cursor boundary");
    struct snag_journal_cursor cursor = {.offset = offset};
    if (offset == session->log_end) {
        cursor.next_seq = session->next_seq;
        memcpy(cursor.prev_sha256, session->prev_sha256, sizeof(cursor.prev_sha256));
    } else {
        unsigned char delimiter;
        ssize_t got;
        if (offset) {
            do {
                got = session_read_at(session, &delimiter, 1u, offset - 1);
            } while (got < 0 && errno == EINTR);
            if (got < 0) return -1;
            if (got != 1 || delimiter != '\n')
                return snag_fail(error, error_size, EINVAL, "legacy cursor is not a line boundary");
        }
        int64_t end = 0;
        errno = 0;
        json_t *record = read_record_at(session, offset, &end);
        if (!record)
            return snag_fail(
                error, error_size, errno ? errno : EINVAL, "cannot read legacy cursor record");
        /* The caller already verified this envelope and chain. Its derived
         * checkpoint pointer may have been discarded; it is not cursor authority. */
        const char *prev = snag_json_string(record, "prev_sha256");
        int rc = snag_json_integer_u64(record, "seq", &cursor.next_seq);
        if (!rc &&
            (!cursor.next_seq || cursor.next_seq >= session->next_seq ||
                (offset == 0) != (cursor.next_seq == 1u) || end <= offset ||
                end > session->log_end || !prev || !snag_hex_is_lower(prev, SNAG_SHA256_HEX_LEN)))
            rc = snag_errno(EINVAL);
        if (!rc) memcpy(cursor.prev_sha256, prev, sizeof(cursor.prev_sha256));
        json_decref(record);
        if (rc < 0) return -1;
    }
    *out = cursor;
    return 0;
}

static int
history_error(struct snag_session *session, char *error, size_t error_size, const char *detail)
{
    if (session && session->history_cancel &&
        session->history_cancel(session->history_cancel_opaque)) {
        return snag_fail(error, error_size, ECANCELED, "history read canceled");
    }
    return snag_fail(error, error_size, EINVAL, "%s", detail);
}

/* Explicit history readers authenticate their requested prefix, separately from
 * bounded checkpoint admission. Native observation extends only that prefix. */
static int native_history_stage(
    struct snag_session *, uint64_t, const struct snag_journal_cursor *, bool *, char *, size_t);
static int native_history_cursor(
    struct snag_session *, uint64_t, bool, struct snag_journal_cursor *, char *, size_t);

static bool
history_tail_valid(const struct snag_journal_cursor *tail)
{
    return tail && tail->offset >= 0 && tail->next_seq &&
           snag_hex_is_lower(tail->prev_sha256, SNAG_SHA256_HEX_LEN) &&
           (tail->offset ||
               (tail->next_seq == 1u && strspn(tail->prev_sha256, "0") == SNAG_SHA256_HEX_LEN));
}

static int
history_source_open(struct snag_store *store, struct snag_session *session, const char *id,
    int64_t *size, bool *native, char *error, size_t error_size)
{
    if (!store || !session || session->id[0] || session->pending_log || session->log_fd >= 0 ||
        session->lock_fd >= 0 || session->dir_fd >= 0 || !id ||
        !snag_hex_is_lower(id, SNAG_ID_HEX_LEN)) {
        return snag_fail(error, error_size, EINVAL, "invalid source history reader");
    }
    if (snag_store_open_session_directory(store, session, id, error, error_size) < 0) return -1;
    *native = true;
    session->log_fd = snag_open_read_security_at(session->dir_fd, "journal.bin", false);
    if (session->log_fd < 0 && errno == ENOENT) {
        *native = false;
        session->log_fd = snag_open_read_security_at(session->dir_fd, "events.jsonl", false);
    }
    if (session->log_fd < 0) {
        return snag_errorf(error, error_size, "cannot open source history: %s", strerror(errno));
    }
    if (snag_store_verify_private_fd(session->log_fd, false, "source history", error, error_size) <
        0)
        return -1;
    snag_file_info info;
    if (snag_fstat(session->log_fd, &info) < 0 || info.st_size < 0) {
        return snag_errorf(error, error_size, "cannot inspect source history: %s", strerror(errno));
    }
    *size = info.st_size;
    return 0;
}

static int
history_boundary_valid(struct snag_session *session, char *error, size_t error_size)
{
    if (!session->log_end) return 0;
    int64_t split = previous_newline(session, session->log_end - 1), end = session->log_end;
    if (split < -1) {
        return history_error(session, error, error_size, "cannot locate source history boundary");
    }
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    json_t *record = history_record_read(session, split + 1, &end, digest);
    int rc = end == session->log_end ? history_record_valid(session, record, split + 1, end,
                                           session->next_seq - 1u, digest, error, error_size)
                                     : -1;
    if (!rc && strcmp(session->prev_sha256, snag_json_string(record, "event_sha256"))) rc = -1;
    json_decref(record);
    if (rc < 0) return history_error(session, error, error_size, "invalid source history boundary");
    return 0;
}

int
snag_session_history_open(struct snag_store *store, struct snag_session *session, const char *id,
    const struct snag_journal_cursor *tail, char *error, size_t error_size)
{
    if (!history_tail_valid(tail)) {
        return snag_fail(error, error_size, EINVAL, "invalid committed history prefix");
    }
    int64_t size = 0;
    bool native = false;
    if (history_source_open(store, session, id, &size, &native, error, error_size) < 0) return -1;
    if (size < tail->offset) {
        return snag_fail(error, error_size, EINVAL, "source history ends before committed prefix");
    }
    if (native)
        return native_history_stage(session, (uint64_t)tail->offset, tail, NULL, error, error_size);
    session->log_end = tail->offset;
    session->next_seq = tail->next_seq;
    memcpy(session->prev_sha256, tail->prev_sha256, sizeof(session->prev_sha256));
    return history_boundary_valid(session, error, error_size);
}

static int
history_identity_valid(
    struct snag_session *session, int64_t end, bool native, char *error, size_t error_size)
{
    snag_file_info directory, path, journal;
    if (snag_fstat(session->dir_fd, &directory) < 0 || snag_lstat(session->dir_path, &path) < 0 ||
        !S_ISDIR(path.st_mode) || directory.st_dev != path.st_dev ||
        directory.st_ino != path.st_ino || snag_fstat(session->log_fd, &journal) < 0 ||
        journal.st_size < end ||
        snag_lstat_at(session->dir_fd, native ? "journal.bin" : "events.jsonl", &path) < 0 ||
        !S_ISREG(path.st_mode) || journal.st_dev != path.st_dev || journal.st_ino != path.st_ino) {
        return snag_fail(error, error_size, ESTALE, "history was replaced or truncated");
    }
    return snag_store_verify_private_fd(
        session->log_fd, false, "source history", error, error_size);
}

static int
history_snapshot_tail(struct snag_session *session, int64_t size, struct snag_journal_cursor *tail,
    bool *incomplete, char *error, size_t error_size)
{
    *tail = (struct snag_journal_cursor){.offset = session->log_end, .next_seq = session->next_seq};
    memcpy(tail->prev_sha256, session->prev_sha256, sizeof(tail->prev_sha256));
    *incomplete = false;
    if (size == session->log_end) return 0;
    if (size < session->log_end)
        return snag_fail(error, error_size, ESTALE, "history was truncated");
    unsigned char last;
    ssize_t got;
    do {
        got = session_read_at(session, &last, 1u, size - 1);
    } while (got < 0 && errno == EINTR);
    if (got != 1) goto invalid;
    if (last != '\n') {
        int64_t newline = previous_newline(session, size);
        if (newline < -1) goto invalid;
        size = newline + 1;
        *incomplete = true;
    }
    if (size == session->log_end) return 0;
    if (size < session->log_end) goto invalid;
    int64_t split = previous_newline(session, size - 1), end = size;
    if (split < -1) goto invalid;
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    int64_t previous_end = session->log_end;
    session->log_end = size;
    json_t *record = history_record_read(session, split + 1, &end, digest);
    uint64_t seq;
    int rc =
        end == size && snag_json_integer_u64(record, "seq", &seq) == 0 && seq < UINT64_MAX
            ? history_record_valid(session, record, split + 1, end, seq, digest, error, error_size)
            : -1;
    session->log_end = previous_end;
    if (!rc) {
        tail->offset = size;
        tail->next_seq = seq + 1u;
        memcpy(
            tail->prev_sha256, snag_json_string(record, "event_sha256"), sizeof(tail->prev_sha256));
    }
    json_decref(record);
    if (!rc) return 0;
invalid:
    return history_error(session, error, error_size, "invalid complete history snapshot");
}

int
snag_session_history_snapshot(struct snag_store *store, struct snag_session *session,
    const char *id, bool *incomplete, char *error, size_t error_size)
{
    int64_t size = 0;
    if (!incomplete) return snag_fail(error, error_size, EINVAL, "missing history suffix result");
    *incomplete = false;
    bool native = false;
    if (history_source_open(store, session, id, &size, &native, error, error_size) < 0) return -1;
    if (native)
        return native_history_stage(session, (uint64_t)size, NULL, incomplete, error, error_size);
    struct snag_journal_cursor tail;
    if (history_snapshot_tail(session, size, &tail, incomplete, error, error_size) < 0) return -1;
    if (history_identity_valid(session, tail.offset, false, error, error_size) < 0) return -1;
    session->log_end = tail.offset;
    session->next_seq = tail.next_seq;
    memcpy(session->prev_sha256, tail.prev_sha256, sizeof(session->prev_sha256));
    return 0;
}

static int
history_verify_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    (void)opaque;
    (void)state;
    (void)seq;
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    return 0;
}

int
snag_session_history_refresh(struct snag_session *session, const struct snag_journal_cursor *tail,
    char *error, size_t error_size)
{
    if (!session || session->log_fd < 0 || session->dir_fd < 0 || !session->dir_path ||
        session->lock_fd >= 0 || session->pending_log || !history_tail_valid(tail)) {
        return snag_fail(error, error_size, EINVAL, "invalid history refresh");
    }
    if (tail->offset < session->log_end || tail->next_seq < session->next_seq ||
        ((tail->offset == session->log_end) != (tail->next_seq == session->next_seq)) ||
        (tail->offset == session->log_end && strcmp(tail->prev_sha256, session->prev_sha256))) {
        return snag_fail(error, error_size, ESTALE, "history prefix changed");
    }
    if (history_identity_valid(session, tail->offset, session->binary != NULL, error, error_size) <
        0)
        return -1;
    if (tail->offset == session->log_end) return 0;
    if (session->binary)
        return native_history_stage(session, (uint64_t)tail->offset, tail, NULL, error, error_size);
    if (history_boundary_valid(session, error, error_size) < 0) return -1;
    struct snag_journal_cursor previous = {
        .offset = session->log_end, .next_seq = session->next_seq};
    memcpy(previous.prev_sha256, session->prev_sha256, sizeof(previous.prev_sha256));
    struct snag_journal_cursor cursor = previous;
    session->log_end = tail->offset;
    session->next_seq = tail->next_seq;
    memcpy(session->prev_sha256, tail->prev_sha256, sizeof(session->prev_sha256));
    int rc = 0;
    while (!rc && cursor.offset < tail->offset) {
        rc = snag_session_each_event_forward(
            session, &cursor, SIZE_MAX, history_verify_event, NULL, error, error_size);
    }
    if (!rc)
        rc = history_identity_valid(
            session, tail->offset, session->binary != NULL, error, error_size);
    if (rc < 0) {
        session->log_end = previous.offset;
        session->next_seq = previous.next_seq;
        memcpy(session->prev_sha256, previous.prev_sha256, sizeof(session->prev_sha256));
    }
    return rc;
}

int
snag_session_history_observe(
    struct snag_session *session, bool *incomplete, char *error, size_t error_size)
{
    if (!session || !incomplete || session->log_fd < 0 || session->dir_fd < 0 ||
        session->lock_fd >= 0 || session->pending_log || !session->dir_path)
        return snag_fail(error, error_size, EINVAL, "invalid history observation");
    if (history_identity_valid(
            session, session->log_end, session->binary != NULL, error, error_size) < 0)
        return -1;
    snag_file_info info;
    if (snag_fstat(session->log_fd, &info) < 0)
        return snag_errorf(error, error_size, "cannot inspect source history: %s", strerror(errno));
    if (session->binary)
        return native_history_stage(
            session, (uint64_t)info.st_size, NULL, incomplete, error, error_size);
    struct snag_journal_cursor tail;
    bool partial;
    if (history_snapshot_tail(session, info.st_size, &tail, &partial, error, error_size) < 0 ||
        snag_session_history_refresh(session, &tail, error, error_size) < 0)
        return -1;
    *incomplete = partial;
    return 0;
}

static int
history_checkpoint_hint(struct snag_session *session, int64_t start, int64_t end, uint64_t *seq)
{
    /* The canonical checkpoint footer fits here in both journal versions.
     * It directs a byte search only; the selected boundary is still verified. */
    char bytes[512];
    size_t length =
        end - start < (int64_t)sizeof(bytes) ? (size_t)(end - start) : sizeof(bytes) - 1u;
    ssize_t got;
    do {
        got = session_read_at(session, bytes, length, end - (int64_t)length);
    } while (got < 0 && errno == EINTR);
    if (got != (ssize_t)length || !length || bytes[length - 1u] != '\n') return -1;
    bytes[length - 1u] = '\0';
    static const char tail[] = ",\"type\":\"session_checkpoint\",\"v\":1}";
    if (length < sizeof(tail)) return 0;
    char *suffix = bytes + length - sizeof(tail);
    if (suffix[sizeof(tail) - 3u] == '2') suffix[sizeof(tail) - 3u] = '1';
    if (strcmp(suffix, tail)) return 0;
    char *marker = NULL;
    for (char *p = bytes; (p = strstr(p, ",\"seq\":")); ++p) marker = p;
    if (!marker) return -1;
    *marker = '{';
    char error[128];
    json_t *footer = snag_json_load_canonical_bounded(
        (unsigned char *)marker, strlen(marker), sizeof(bytes), error, sizeof(error));
    const char *id = snag_json_string(footer, "session_id");
    int rc = snag_json_exact_keys(footer, "seq session_id time_ms type v") && id &&
                     !strcmp(id, session->id) && snag_json_integer_u64(footer, "seq", seq) == 0 &&
                     *seq
                 ? 1
                 : -1;
    json_decref(footer);
    return rc;
}

static int
history_cursor_before(struct snag_session *session, uint64_t before,
    struct snag_journal_cursor *cursor, char *error, size_t error_size)
{
    if (!before || before >= session->next_seq) {
        cursor->offset = session->log_end;
        cursor->next_seq = session->next_seq;
        memcpy(cursor->prev_sha256, session->prev_sha256, sizeof(cursor->prev_sha256));
        return 0;
    }
    if (session->history_cursor.next_seq == before) {
        *cursor = session->history_cursor;
        return 0;
    }
    if (before == 1u) {
        *cursor = (struct snag_journal_cursor){.next_seq = 1u};
        memset(cursor->prev_sha256, '0', SNAG_SHA256_HEX_LEN);
        return 0;
    }
    /* Sequence numbers are monotonic in the one append-only JSONL file. Seek
     * arbitrary older bounds without parsing the prefix into reducer state. */
    int64_t low = 0, high = session->log_end;
    while (low < high) {
        int64_t split = previous_newline(session, low + (high - low) / 2);
        if (split < -1) goto invalid;
        int64_t start = split + 1;
        int64_t end = history_record_end(session, start);
        if (start < low || end <= start || end > high ||
            (uint64_t)(end - start - 1) > SNAG_CHECKPOINT_EVENT_MAX)
            goto invalid;
        uint64_t seq;
        int hint = history_checkpoint_hint(session, start, end, &seq);
        if (hint < 0) goto invalid;
        if (hint && seq != before) {
            if (seq < before)
                low = end;
            else
                high = start;
            continue;
        }
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        json_t *record = history_record_read(session, start, &end, digest);
        if (start < low || end > high || snag_json_integer_u64(record, "seq", &seq) < 0 ||
            history_record_valid(session, record, start, end, seq, digest, error, error_size) < 0) {
            json_decref(record);
            goto invalid;
        }
        if (seq == before) {
            cursor->offset = start;
            cursor->next_seq = before;
            memcpy(cursor->prev_sha256, snag_json_string(record, "prev_sha256"),
                sizeof(cursor->prev_sha256));
            json_decref(record);
            return 0;
        }
        json_decref(record);
        if (seq < before)
            low = end;
        else
            high = start;
    }
invalid:
    return history_error(session, error, error_size, "cannot locate verified history boundary");
}

int
snag_session_history_cursor_before(struct snag_session *session, uint64_t before,
    struct snag_journal_cursor *cursor, char *error, size_t size)
{
    if (!session || !cursor || before > session->next_seq)
        return snag_fail(error, size, EINVAL, "invalid history sequence");
    if (session->binary) return native_history_cursor(session, before, false, cursor, error, size);
    struct snag_journal_cursor found;
    if (history_cursor_before(session, before, &found, error, size) < 0) return -1;
    *cursor = found;
    return 0;
}

int
snag_session_history_cursor_at(struct snag_session *session, int64_t offset,
    struct snag_journal_cursor *cursor, char *error, size_t error_size)
{
    if (!session || !cursor || offset < 0 || offset > session->log_end)
        return snag_fail(error, error_size, EINVAL, "invalid history offset");
    if (session->binary)
        return native_history_cursor(session, (uint64_t)offset, true, cursor, error, error_size);
    if (offset == session->log_end) {
        *cursor = (struct snag_journal_cursor){.offset = offset, .next_seq = session->next_seq};
        memcpy(cursor->prev_sha256, session->prev_sha256, sizeof(cursor->prev_sha256));
        return 0;
    }
    int64_t end = -1;
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    json_t *record = history_record_read(session, offset, &end, digest);
    uint64_t seq;
    int rc =
        snag_json_integer_u64(record, "seq", &seq) == 0 && seq < session->next_seq
            ? history_record_valid(session, record, offset, end, seq, digest, error, error_size)
            : -1;
    if (!rc) {
        *cursor = (struct snag_journal_cursor){.offset = offset, .next_seq = seq};
        memcpy(cursor->prev_sha256, snag_json_string(record, "prev_sha256"),
            sizeof(cursor->prev_sha256));
    }
    json_decref(record);
    return rc < 0
               ? history_error(session, error, error_size, "cannot locate verified history offset")
               : 0;
}

static int native_history_reverse(struct snag_session *, uint64_t, size_t, snag_session_event_fn,
    void *, uint64_t *, char *, size_t);

int
snag_session_each_event_reverse(struct snag_session *session, uint64_t before, size_t scan_bytes,
    snag_session_event_fn fn, void *opaque, uint64_t *next_before, char *error, size_t error_size)
{
    struct snag_journal_cursor cursor;
    if (!session || !scan_bytes || !fn || !next_before)
        return snag_fail(error, error_size, EINVAL, "invalid reverse history scan");
    *next_before = 0u;
    if (session->binary) {
        return native_history_reverse(
            session, before, scan_bytes, fn, opaque, next_before, error, error_size);
    }
    if (history_cursor_before(session, before, &cursor, error, error_size) < 0) return -1;
    while (cursor.offset > 0 && scan_bytes) {
        int64_t split = previous_newline(session, cursor.offset - 1);
        if (split < -1 || cursor.next_seq <= 1u)
            return history_error(session, error, error_size, "invalid reverse history position");
        int64_t start = split + 1, end = cursor.offset;
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        json_t *record = history_record_read(session, start, &end, digest);
        uint64_t seq = cursor.next_seq - 1u;
        if (end != cursor.offset ||
            history_record_valid(session, record, start, end, seq, digest, error, error_size) < 0) {
            json_decref(record);
            return history_error(session, error, error_size, "invalid reverse history record");
        }
        if (strcmp(cursor.prev_sha256, snag_json_string(record, "event_sha256"))) {
            json_decref(record);
            return snag_fail(error, error_size, EINVAL, "history hash chain mismatch");
        }
        int rc = fn(opaque, NULL, seq, snag_json_string(record, "type"),
            json_object_get(record, "data"), error, error_size);
        if (rc && rc != SNAG_JOURNAL_STOP_AFTER) {
            json_decref(record);
            if (rc < 0) return -1;
            break;
        }
        uint64_t visited = (uint64_t)(cursor.offset - start);
        scan_bytes = visited >= scan_bytes ? 0u : scan_bytes - (size_t)visited;
        cursor.offset = start;
        cursor.next_seq = seq;
        memcpy(cursor.prev_sha256, snag_json_string(record, "prev_sha256"),
            sizeof(cursor.prev_sha256));
        json_decref(record);
        if (rc == SNAG_JOURNAL_STOP_AFTER) break;
    }
    session->history_cursor = cursor;
    *next_before = cursor.offset ? cursor.next_seq : 0u;
    return 0;
}

static int native_history_forward(struct snag_session *, struct snag_journal_cursor *, uint64_t,
    size_t, snag_session_event_fn, void *, char *, size_t);

int
snag_session_each_event_forward(struct snag_session *session, struct snag_journal_cursor *cursor,
    size_t scan_bytes, snag_session_event_fn fn, void *opaque, char *error, size_t error_size)
{
    if (!session || !cursor || !scan_bytes || !fn || session->log_end < 0)
        return snag_fail(error, error_size, EINVAL, "invalid forward history scan");
    if (session->binary) {
        return native_history_forward(
            session, cursor, 0u, scan_bytes, fn, opaque, error, error_size);
    }
    if (!cursor->next_seq) {
        if (cursor->offset || cursor->prev_sha256[0])
            return snag_fail(error, error_size, EINVAL, "incomplete forward history cursor");
        cursor->next_seq = 1u;
        memset(cursor->prev_sha256, '0', SNAG_SHA256_HEX_LEN);
        cursor->prev_sha256[SNAG_SHA256_HEX_LEN] = '\0';
    }
    if (cursor->offset < 0 || cursor->offset > session->log_end ||
        cursor->next_seq > session->next_seq ||
        !snag_hex_is_lower(cursor->prev_sha256, SNAG_SHA256_HEX_LEN)) {
        return snag_fail(error, error_size, EINVAL, "invalid forward history cursor");
    }
    struct snag_journal_cursor tail = {.offset = session->log_end, .next_seq = session->next_seq};
    memcpy(tail.prev_sha256, session->prev_sha256, sizeof(tail.prev_sha256));
    while (cursor->offset < tail.offset && scan_bytes) {
        int64_t end = -1;
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        json_t *record = history_record_read(session, cursor->offset, &end, digest);
        uint64_t seq = cursor->next_seq;
        if (seq >= tail.next_seq || end > tail.offset ||
            history_record_valid(
                session, record, cursor->offset, end, seq, digest, error, error_size) < 0) {
            json_decref(record);
            return history_error(session, error, error_size, "invalid forward history record");
        }
        if (strcmp(cursor->prev_sha256, snag_json_string(record, "prev_sha256"))) {
            json_decref(record);
            return snag_fail(error, error_size, EINVAL, "history hash chain mismatch");
        }
        int rc = fn(opaque, NULL, seq, snag_json_string(record, "type"),
            json_object_get(record, "data"), error, error_size);
        if (rc && rc != SNAG_JOURNAL_STOP_AFTER) {
            json_decref(record);
            return rc < 0 ? -1 : 0;
        }
        uint64_t visited = (uint64_t)(end - cursor->offset);
        scan_bytes = visited >= scan_bytes ? 0u : scan_bytes - (size_t)visited;
        cursor->offset = end;
        cursor->next_seq = seq + 1u;
        memcpy(cursor->prev_sha256, snag_json_string(record, "event_sha256"),
            sizeof(cursor->prev_sha256));
        json_decref(record);
        if (rc == SNAG_JOURNAL_STOP_AFTER) break;
    }
    if (cursor->offset == tail.offset &&
        (cursor->next_seq != tail.next_seq || strcmp(cursor->prev_sha256, tail.prev_sha256))) {
        return snag_fail(error, error_size, EINVAL, "history end does not match committed state");
    }
    return 0;
}

/* 1 = indexed record; 0 = an older or uncheckpointed journal; -1 = corrupt.
 * A malformed index is never interpreted as permission to scan the prefix. */
static int
latest_checkpoint_pointer(struct snag_session *session, enum snag_tail_policy tail_policy,
    int64_t *offset_out, int64_t *complete_out, char *error, size_t error_size)
{
    int64_t end = snag_seek(session->log_fd, 0, SEEK_END);
    if (end <= 0) return 0;
    unsigned char last;
    if (snag_pread(session->log_fd, &last, 1u, end - 1) != 1) goto invalid;
    if (last != '\n') {
        int64_t newline = previous_newline(session, end);
        if (newline < 0 || tail_policy == SNAG_TAIL_REJECT) goto invalid;
        end = newline + 1;
        if (tail_policy == SNAG_TAIL_TRUNCATE &&
            (snag_truncate(session->log_fd, end) < 0 || snag_sync_file(session->log_fd) < 0))
            goto invalid;
    }
    int64_t delimiter = previous_newline(session, end - 1);
    if (delimiter < -1) goto invalid;
    int64_t start = delimiter + 1;
    if (start >= end - 1 || end - start > SNAG_CHECKPOINT_EVENT_MAX) goto invalid;
    int64_t read_end = -1;
    json_t *record = read_record_at(session, start, &read_end);
    if (!record || read_end != end) {
        json_decref(record);
        goto invalid;
    }
    uint64_t version = 0u, offset = 0u;
    if (snag_json_integer_u64(record, "v", &version) < 0 ||
        strcmp(snag_json_string(record, "session_id") ? snag_json_string(record, "session_id") : "",
            session->id)) {
        json_decref(record);
        goto invalid;
    }
    if (version == 1u) {
        json_decref(record);
        *complete_out = end;
        return 0;
    }
    if (version != 2u || snag_json_integer_u64(record, "checkpoint_offset", &offset) < 0 ||
        offset > (uint64_t)start || offset > INT64_MAX) {
        json_decref(record);
        goto invalid;
    }
    json_decref(record);
    *offset_out = (int64_t)offset;
    *complete_out = end;
    return 1;
invalid:
    return snag_fail(error, error_size, EINVAL, "invalid final event or checkpoint pointer");
}

static int
read_checkpoint_at(struct snag_session *session, int64_t checkpoint_offset, int64_t boundary,
    struct snag_session *restored, char *error, size_t error_size)
{
    snag_session_init(restored);
    int64_t record_end = -1;
    json_t *record = read_record_at(session, checkpoint_offset, &record_end);
    if (!record || record_end > boundary ||
        strcmp(snag_json_string(record, "type") ? snag_json_string(record, "type") : "",
            "session_checkpoint"))
        goto invalid;
    json_t *data = json_object_get(record, "data");
    if (snag_checkpoint_state_decode(json_object_get(data, "state"), restored) < 0) goto invalid;
    uint64_t seq = 0u, pointer = 0u;
    if (snag_json_integer_u64(record, "seq", &seq) < 0 ||
        snag_json_integer_u64(record, "checkpoint_offset", &pointer) < 0 ||
        pointer != (uint64_t)checkpoint_offset || strcmp(restored->id, session->id) ||
        restored->log_end != checkpoint_offset || restored->next_seq != seq ||
        strcmp(restored->prev_sha256,
            snag_json_string(record, "prev_sha256") ? snag_json_string(record, "prev_sha256") : ""))
        goto invalid;
    const char *type;
    json_t *event_data;
    if (!common_event_valid(record, restored, seq, &type, &event_data, error, error_size) ||
        apply_event(restored, type, event_data, seq, false, false, error, error_size) < 0)
        goto invalid;
    restored->checkpoint_offset = checkpoint_offset;
    restored->checkpoint_seq = seq;
    restored->log_end = record_end;
    restored->next_seq = seq + 1u;
    if (session->snapshot_read_only) {
        restored->history_cursor = (struct snag_journal_cursor){
            .offset = record_end, .next_seq = seq + 1u};
        memcpy(restored->history_cursor.prev_sha256, snag_json_string(record, "event_sha256"),
            sizeof(restored->history_cursor.prev_sha256));
    }
    json_decref(record);
    return 0;
invalid:
    json_decref(record);
    snag_session_close(restored);
    return snag_fail(error, error_size, EINVAL, "invalid session checkpoint record");
}

int
snag_session_checkpoint_read(
    struct snag_session *session, json_t **state, json_t **context, char *error, size_t error_size)
{
    *state = NULL;
    *context = NULL;
    if (!session->checkpoint_seq) return 0;
    struct snag_session restored;
    if (read_checkpoint_at(session, session->checkpoint_offset, session->log_end, &restored, error,
            error_size) < 0)
        return -1;
    if (restored.checkpoint_seq != session->checkpoint_seq ||
        restored.checkpoint_has_context != session->checkpoint_has_context) {
        snag_session_close(&restored);
        return snag_fail(error, error_size, EINVAL, "session checkpoint boundary changed");
    }
    *state = json_incref(restored.checkpoint_state);
    *context = json_incref(restored.checkpoint_context);
    snag_session_close(&restored);
    return 0;
}

static int
scan_checkpoint_suffix(struct snag_session *session, int64_t checkpoint_offset, int64_t boundary,
    int64_t *complete_end_out, uint64_t *next_seq_out, char *error, size_t error_size)
{
    struct snag_session restored;
    if (read_checkpoint_at(session, checkpoint_offset, boundary, &restored, error, error_size) < 0)
        return -1;
    int dir_fd = session->dir_fd, log_fd = session->log_fd, lock_fd = session->lock_fd;
    char *dir_path = session->dir_path;
    bool (*cancel)(void *) = session->history_cancel;
    void *cancel_opaque = session->history_cancel_opaque;
    *session = restored;
    session->dir_fd = dir_fd;
    session->log_fd = log_fd;
    session->lock_fd = lock_fd;
    session->dir_path = dir_path;
    session->history_cancel = cancel;
    session->history_cancel_opaque = cancel_opaque;
    struct snag_process_state anchor = {0};
    anchor.log_offset = (uint64_t)session->log_end;
    anchor.log_seq = session->next_seq;
    memcpy(anchor.log_hash, session->prev_sha256, sizeof(anchor.log_hash));
    return read_event_log(session, session, boundary, SNAG_TAIL_REJECT, NULL, NULL, &anchor, true,
        NULL, complete_end_out, next_seq_out, error, error_size);
}

/* Exclusive legacy resume uses the same verified-prefix rule as native journals.
 * Reconcile independently: a failed checkpoint load may have changed the reducer. */
static int
repair_legacy_tail(struct snag_session *session, char *error, size_t error_size)
{
    snag_file_info before, after;
    if (snag_fstat(session->log_fd, &before) < 0) return -1;
    struct snag_session *restored = malloc(sizeof(*restored));
    if (!restored) return snag_errno(ENOMEM);
    snag_session_init(restored);
    struct snag_legacy_recovery recovery = {0};
    int rc = snag_store_reconcile_legacy(session, restored, NULL, NULL, &recovery,
        error, error_size);
    int cause = errno;
    if (rc < 0 && (cause != EINVAL && cause != EPROTO)) goto done;
    if (!recovery.verified_records || (rc < 0 && recovery.verified_end >= before.st_size)) {
        rc = -1;
        cause = EINVAL;
        goto done;
    }
    if (snag_fstat(session->log_fd, &after) < 0 || !snag_file_unchanged(&before, &after)) {
        rc = -1;
        cause = EAGAIN;
        goto done;
    }
    if (recovery.verified_end < before.st_size &&
        (snag_truncate(session->log_fd, recovery.verified_end) < 0 ||
            snag_store_reconcile_legacy(session, restored, NULL, NULL, &recovery,
                error, error_size) < 0)) {
        rc = -1;
        cause = errno;
        goto done;
    }
    int dir_fd = session->dir_fd, log_fd = session->log_fd, lock_fd = session->lock_fd;
    char *dir_path = session->dir_path;
    bool (*cancel)(void *) = session->history_cancel;
    void *cancel_opaque = session->history_cancel_opaque;
    session->dir_fd = session->log_fd = session->lock_fd = -1;
    session->dir_path = NULL;
    snag_session_close(session);
    *session = *restored;
    snag_session_init(restored);
    session->dir_fd = dir_fd;
    session->log_fd = log_fd;
    session->lock_fd = lock_fd;
    session->dir_path = dir_path;
    session->history_cancel = cancel;
    session->history_cancel_opaque = cancel_opaque;
    if (error_size) error[0] = '\0';
    rc = 0;
 done:
    snag_session_close(restored);
    free(restored);
    errno = cause;
    return rc;
}

int
snag_store_scan_log(
    struct snag_session *session, enum snag_tail_policy tail_policy, char *error, size_t error_size)
{
    int64_t complete_end = -1, checkpoint_offset = 0, boundary = -1;
    uint64_t next_seq = 0u;
    int indexed = session->pending_log ? 0
                                       : latest_checkpoint_pointer(session, tail_policy,
                                             &checkpoint_offset, &boundary, error, error_size);
    if (indexed < 0) goto invalid;
    if (indexed && checkpoint_offset) {
        if (scan_checkpoint_suffix(session, checkpoint_offset, boundary, &complete_end, &next_seq,
                error, error_size) < 0)
            goto invalid;
    } else if (read_event_log(session, session, boundary, tail_policy, NULL, NULL, NULL, false,
                   NULL, &complete_end, &next_seq, error, error_size) < 0)
        goto invalid;
    session->log_end = complete_end;
    session->next_seq = next_seq;
    if (next_seq == 1) return snag_fail(error, error_size, EINVAL, "session event log is empty");
    if (tail_policy == SNAG_TAIL_TRUNCATE && session->lock_fd >= 0 && !session->delete_requested &&
        !session->checkpoint_seq && next_seq > 128u &&
        snag_session_checkpoint(session, error, error_size) < 0)
        return -1;
    return 0;
 invalid:
    if (tail_policy != SNAG_TAIL_TRUNCATE || session->lock_fd < 0 ||
        (errno != EINVAL && errno != EPROTO)) return -1;
    return repair_legacy_tail(session, error, error_size);
}

static int native_history_each(
    struct snag_session *, snag_session_event_fn, void *, char *, size_t);
static int native_history_since(struct snag_session *, const struct snag_process_state *,
    snag_session_event_fn, void *, char *, size_t);

int
snag_session_each_event(struct snag_session *session, snag_session_event_fn fn, void *opaque,
    char *error, size_t error_size)
{
    struct snag_session verifier;

    if (!session || !fn || (!session->pending_log && session->log_fd < 0) || session->log_end < 0 ||
        !snag_hex_is_lower(session->id, SNAG_ID_HEX_LEN)) {
        return snag_fail(error, error_size, EINVAL, "invalid session event iterator");
    }
    if (session->binary) return native_history_each(session, fn, opaque, error, error_size);
    snag_session_init(&verifier);
    /* Only in-memory preparation already knows its future required header. */
    verifier.goal_work_enabled = session->pending_log && session->goal_work_enabled;
    memcpy(verifier.id, session->id, sizeof(verifier.id));
    int rc = read_event_log(session, &verifier, session->log_end, SNAG_TAIL_REJECT, fn, opaque,
        NULL, false, NULL, NULL, NULL, error, error_size);
    snag_session_close(&verifier);
    return rc;
}

int
snag_session_each_event_since(struct snag_session *session, const struct snag_process_state *cursor,
    snag_session_event_fn fn, void *opaque, char *error, size_t error_size)
{
    struct snag_session verifier;
    if (!session || !fn)
        return snag_fail(error, error_size, EINVAL, "invalid process output iterator");
    if (!cursor || !cursor->log_seq)
        return snag_session_each_event(session, fn, opaque, error, error_size);
    if (session->log_end < 0 || cursor->log_offset > (uint64_t)session->log_end ||
        !snag_hex_is_lower(cursor->log_hash, SNAG_SHA256_HEX_LEN))
        return snag_fail(error, error_size, EINVAL, "invalid process output cursor");
    if (session->binary)
        return native_history_since(session, cursor, fn, opaque, error, error_size);
    snag_session_init(&verifier);
    memcpy(verifier.id, session->id, sizeof(verifier.id));
    memcpy(verifier.prev_sha256, cursor->log_hash, sizeof(verifier.prev_sha256));
    return read_event_log(session, &verifier, session->log_end, SNAG_TAIL_REJECT, fn, opaque,
        cursor, false, NULL, NULL, NULL, error, error_size);
}

int
snag_session_each_event_from_checkpoint(struct snag_session *session, const json_t *state,
    snag_session_event_fn fn, void *opaque, char *error, size_t error_size)
{
    struct snag_session verifier;
    struct snag_process_state anchor = {0};
    if (snag_checkpoint_state_decode(state, &verifier) < 0) {
        snag_session_close(&verifier);
        return snag_fail(error, error_size, EINVAL, "invalid embedded checkpoint state");
    }
    if (strcmp(verifier.id, session->id) || verifier.log_end < 0 ||
        verifier.log_end > session->log_end || verifier.next_seq > session->next_seq) {
        snag_session_close(&verifier);
        return snag_fail(error, error_size, EINVAL, "checkpoint does not belong to session");
    }
    anchor.log_offset = (uint64_t)verifier.log_end;
    anchor.log_seq = verifier.next_seq;
    memcpy(anchor.log_hash, verifier.prev_sha256, sizeof(anchor.log_hash));
    int rc = read_event_log(session, &verifier, session->log_end, SNAG_TAIL_REJECT, fn, opaque,
        &anchor, true, NULL, NULL, NULL, error, error_size);
    snag_session_close(&verifier);
    return rc;
}

static int
clone_session_state(const struct snag_session *source, struct snag_session *staged)
{
    *staged = *source;
    staged->pending_calls = NULL;
    staged->processes = NULL;
    staged->process_count = 0u;
    staged->process_capacity = 0u;
    staged->pending_call_capacity = 0u;
    staged->pending_steering = NULL;
    staged->pending_steering_count = 0u;
    staged->pending_steering_capacity = 0u;
    staged->pending_queue = NULL;
    staged->pending_queue_count = 0u;
    staged->pending_queue_capacity = 0u;
    staged->strings = source->strings ? json_copy(source->strings) : NULL;
    staged->compact_output = json_incref(source->compact_output);
    staged->pending_input = json_incref(source->pending_input);
    staged->active_instructions = json_incref(source->active_instructions);
    staged->response_public = json_incref(source->response_public);
    staged->fork = json_incref(source->fork);
    staged->checkpoint_context = json_incref(source->checkpoint_context);
    staged->checkpoint_state = json_incref(source->checkpoint_state);
    staged->skills_catalog = json_incref(source->skills_catalog);
    staged->pinned_commands = json_incref(source->pinned_commands);
    staged->pinned_status = json_incref(source->pinned_status);
    staged->work_context = json_incref(source->work_context);
    staged->cwd_recovery = json_incref(source->cwd_recovery);
    staged->goals = json_incref(source->goals);
    staged->goal_work = json_incref(source->goal_work);
    staged->timers = json_incref(source->timers);
    staged->active_skills = json_deep_copy(source->active_skills);
    staged->download_queue = json_deep_copy(source->download_queue);
    staged->irc_conversations = json_incref(source->irc_conversations);
    staged->irc_activity = json_incref(source->irc_activity);
    if (source->pending_call_count) {
        staged->pending_calls =
            malloc(source->pending_call_capacity * sizeof(*staged->pending_calls));
        if (!staged->pending_calls) return -1;
        memcpy(staged->pending_calls, source->pending_calls,
            source->pending_call_capacity * sizeof(*staged->pending_calls));
        staged->pending_call_capacity = source->pending_call_capacity;
    }
    if (source->pending_steering_count) {
        staged->pending_steering =
            malloc(source->pending_steering_capacity * sizeof(*staged->pending_steering));
        if (!staged->pending_steering) return -1;
        memcpy(staged->pending_steering, source->pending_steering,
            source->pending_steering_capacity * sizeof(*staged->pending_steering));
        staged->pending_steering_capacity = source->pending_steering_capacity;
        staged->pending_steering_count = source->pending_steering_count;
        for (size_t i = 0; i < staged->pending_steering_count; ++i)
            staged->pending_steering[i].content = json_incref(source->pending_steering[i].content);
    }
    if (source->pending_queue_count) {
        staged->pending_queue =
            malloc(source->pending_queue_capacity * sizeof(*staged->pending_queue));
        if (!staged->pending_queue) return -1;
        memcpy(staged->pending_queue, source->pending_queue,
            source->pending_queue_capacity * sizeof(*staged->pending_queue));
        staged->pending_queue_capacity = source->pending_queue_capacity;
        staged->pending_queue_count = source->pending_queue_count;
        for (size_t i = 0; i < staged->pending_queue_count; ++i)
            staged->pending_queue[i].content = json_incref(source->pending_queue[i].content);
    }
    if (source->process_capacity) {
        staged->processes = malloc(source->process_capacity * sizeof(*staged->processes));
        if (!staged->processes) return -1;
        memcpy(staged->processes, source->processes,
            source->process_capacity * sizeof(*staged->processes));
        staged->process_capacity = source->process_capacity;
        staged->process_count = source->process_count;
    }
    return (source->strings && !staged->strings) ||
                   (source->active_skills && !staged->active_skills) ||
                   (source->download_queue && !staged->download_queue)
               ? -1
               : 0;
}

/* Ephemeral proof for the existing single app voice-import operation. Partial
 * archive bytes outlive this proof and remain inert after abandonment/recovery. */
struct binary_voice_import {
    char id[SNAG_ID_HEX_LEN + 1u], source[SNAG_ID_HEX_LEN + 1u];
    struct snag_journal_cursor begin;
    uint64_t source_as_of, count, copied;
};

/* One engine-owned native transaction. The worker owns immutable write bytes;
 * this object owns mutable frontier/provenance and the provisional reducer. */
struct snag_binary_session {
    struct snag_binary_identity identity;
    struct snag_binary_anchor boundary, proposed_boundary;
    struct snag_binary_index_tree tree, proposed_tree;
    struct snag_binary_producer producer, proposed;
    struct snag_binary_checkpoint_sources sources, proposed_sources;
    struct binary_voice_import voice_import, proposed_voice_import;
    struct snag_binary_io *io;
    struct snag_buf access;
    struct snag_binary_checkpoint_index available;
    struct snag_buf checkpoint_access;
    struct snag_binary_checkpoint_index checkpoint_available;
    struct snag_binary_index_tree checkpoint_tree;
    struct snag_binary_publication_result checkpoint_result;
    uint64_t checkpoint_timestamp;
    struct snag_session *candidate;
    char *type;
    json_t *data;
    bool io_pending, retryable, retried, faulted, checkpoint_configured;
    bool checkpoint_pending, checkpoint_failed, checkpoint_published, receipt_candidate;
    bool index_configured, index_owned;
    int index_error, index_fd;
};

int
snag_session_queue_source(const struct snag_session *session, size_t index,
    struct snag_binary_checkpoint_queue_source *out)
{
    const struct snag_binary_session *binary = session->binary;
    if (!binary || session->snapshot_read_only || session->append_rollback_pending ||
        binary->faulted || binary->candidate || binary->io_pending ||
        binary->sources.queue_count != session->pending_queue_count ||
        index >= session->pending_queue_count)
        return snag_errno(ESTALE);
    const struct snag_binary_checkpoint_queue_source *source = &binary->sources.queue[index];
    if (!source->creation || source->creation != session->pending_queue[index].seq ||
        source->text < source->creation || source->text >= session->next_seq)
        return snag_errno(ESTALE);
    *out = *source;
    return 0;
}

static void
binary_hex(char *out, const unsigned char *bytes, size_t size)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0u; i < size; ++i) {
        out[i * 2u] = digits[bytes[i] >> 4u];
        out[i * 2u + 1u] = digits[bytes[i] & 15u];
    }
    out[size * 2u] = '\0';
}

int
snag_session_voice_import_cursor(struct snag_session *session, const char *transfer_id,
    const char *source_id, uint64_t source_as_of, uint64_t count, struct snag_journal_cursor *out,
    char *error, size_t error_size)
{
    if (!session || !out || !snag_hex_is_lower(transfer_id, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(source_id, SNAG_ID_HEX_LEN) || !strcmp(source_id, session->id) ||
        !count || count > source_as_of || session->log_end <= 0 || session->next_seq < 2u ||
        !snag_hex_is_lower(session->prev_sha256, SNAG_SHA256_HEX_LEN))
        return snag_fail(error, error_size, EINVAL, "invalid voice import capture");
    struct snag_journal_cursor cursor = {.offset = session->log_end, .next_seq = session->next_seq};
    strcpy(cursor.prev_sha256, session->prev_sha256);
    struct snag_binary_session *binary = session->binary;
    if (binary) {
        if (binary->candidate || binary->faulted || binary->voice_import.id[0])
            return snag_fail(error, error_size, EBUSY, "native voice import capture is busy");
        cursor.offset = (int64_t)binary->boundary.end;
        cursor.next_seq = binary->boundary.next_seq;
        binary_hex(cursor.prev_sha256, binary->boundary.digest, sizeof(binary->boundary.digest));
        struct binary_voice_import proof = {
            .begin = cursor, .source_as_of = source_as_of, .count = count};
        strcpy(proof.id, transfer_id);
        strcpy(proof.source, source_id);
        binary->voice_import = proof;
    }
    *out = cursor;
    return 0;
}

void
snag_session_voice_import_abandon(struct snag_session *session, const char *transfer_id)
{
    if (!session || !session->binary || !transfer_id) return;
    struct snag_binary_session *binary = session->binary;
    if (!strcmp(binary->voice_import.id, transfer_id))
        binary->voice_import = (struct binary_voice_import){0};
    /* A retained immutable archive batch is still canonical work, but its ACK
     * cannot resurrect an abandoned ephemeral import proof. */
    if (!strcmp(binary->proposed_voice_import.id, transfer_id))
        binary->proposed_voice_import = (struct binary_voice_import){0};
}

static bool
binary_anchor_equal(const struct snag_binary_anchor *a, const struct snag_binary_anchor *b)
{
    return a->end == b->end && a->next_seq == b->next_seq && a->turns == b->turns &&
           a->previous == b->previous && !memcmp(a->digest, b->digest, sizeof(a->digest));
}

static void
binary_discard_candidate(struct snag_binary_session *binary)
{
    if (binary->candidate) {
        free_session_state(binary->candidate);
        free(binary->candidate);
        binary->candidate = NULL;
    }
    snag_binary_producer_free(&binary->proposed);
    snag_binary_checkpoint_sources_free(&binary->proposed_sources);
    free(binary->type);
    binary->type = NULL;
    json_decref(binary->data);
    binary->data = NULL;
    binary->receipt_candidate = false;
}

static int
binary_take(struct snag_binary_session *binary, struct snag_binary_io_result *result,
    struct snag_buf *batch)
{
    for (;;) {
        int rc = snag_binary_io_take_batch(binary->io, result, batch);
        if (rc != 1) {
            binary->io_pending = false;
            binary->index_error = result->index_error;
            return rc;
        }
        if (snag_wakeup_wait(snag_binary_io_wake(binary->io), -1) < 0 && errno != EINTR) {
            return -1;
        }
    }
}

static int
binary_take_checkpoint(struct snag_binary_session *binary)
{
    for (;;) {
        int rc = snag_binary_io_checkpoint_take_access(
            binary->io, &binary->checkpoint_result, &binary->checkpoint_access);
        if (rc != 1) {
            binary->checkpoint_pending = false;
            return rc;
        }
        if (snag_wakeup_wait(snag_binary_io_wake(binary->io), -1) < 0 && errno != EINTR) return -1;
    }
}

static void
close_binary_session(struct snag_session *session)
{
    struct snag_binary_session *binary = session->binary;
    if (!binary) return;
    /* Drain before descriptor/lock teardown. Closing never releases effects for
     * an otherwise unacknowledged transaction; recovery observes its real bytes. */
    if (binary->io_pending) {
        struct snag_binary_io_result result = {0};
        struct snag_buf batch = {0};
        while (binary->io_pending) {
            if (binary_take(binary, &result, &batch) < 0 && binary->io_pending) {
                (void)snag_sleep_ms(1u);
            }
        }
        snag_buf_free(&batch);
    }
    while (binary->checkpoint_pending) {
        if (binary_take_checkpoint(binary) < 0 && binary->checkpoint_pending)
            (void)snag_sleep_ms(1u);
    }
    (void)snag_binary_io_close(binary->io);
    if (binary->index_owned) (void)close(binary->index_fd);
    binary_discard_candidate(binary);
    snag_binary_producer_free(&binary->producer);
    snag_binary_checkpoint_sources_free(&binary->sources);
    snag_buf_free(&binary->access);
    snag_buf_free(&binary->checkpoint_access);
    free(binary);
    session->binary = NULL;
}

static int
native_history_seed(struct snag_session *session, struct snag_binary_session *next)
{
    next->index_fd = -1;
    next->access.max = SIZE_MAX;
    if (session->binary) {
        next->identity = session->binary->identity;
        next->boundary = session->binary->boundary;
        next->tree = session->binary->tree;
        return 0;
    }
    unsigned char bytes[SNAG_BINARY_HEADER_SIZE];
    char id[SNAG_ID_HEX_LEN + 1u];
    if (snag_pread(session->log_fd, bytes, sizeof(bytes), 0) != (ssize_t)sizeof(bytes) ||
        snag_binary_header_decode(bytes, sizeof(bytes), &next->identity, &next->boundary) < 0)
        return snag_errno(EBADMSG);
    binary_hex(id, next->identity.id, sizeof(next->identity.id));
    return strcmp(id, session->id) ? snag_errno(EBADMSG) : 0;
}

static int
history_index_compare(int fd, int64_t offset, const unsigned char *expected, size_t size)
{
    unsigned char bytes[4096];
    while (size) {
        size_t count = size < sizeof(bytes) ? size : sizeof(bytes);
        ssize_t got = snag_pread(fd, bytes, count, offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || memcmp(bytes, expected, (size_t)got)) return -1;
        size -= (size_t)got;
        expected += got;
        offset += got;
    }
    return 0;
}

struct history_index_comparison {
    int fd;
    bool matched;
};

struct history_scan_yield {
    bool (*ready)(void *);
    void *opaque;
};

static int
native_history_stage_batches(struct snag_session *session, struct snag_binary_session *next,
    uint64_t end, bool allow_partial, bool *partial, size_t *remaining,
    struct history_index_comparison *comparison, const struct history_scan_yield *yield)
{
    if (next->boundary.end > end) return snag_errno(ESTALE);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf index = {.max = SNAG_BINARY_INDEX_TREE_BATCH_MAX};
    uint64_t first = next->boundary.next_seq;
    int rc = 0;
    while (next->boundary.end < end) {
        if (session->history_cancel && session->history_cancel(session->history_cancel_opaque)) {
            rc = snag_errno(ECANCELED);
            break;
        }
        if (yield && yield->ready && next->boundary.next_seq != first &&
            yield->ready(yield->opaque)) {
            rc = 2;
            break;
        }
        int64_t start;
        bool compare = comparison && comparison->matched;
        if (compare && snag_binary_index_end(next->tree.count, &start) < 0)
            comparison->matched = compare = false;
        snag_buf_reset(&index);
        rc = snag_binary_index_tree_read_batch(compare ? &index : NULL,
            &next->tree, &next->identity, session->log_fd, end, &next->boundary,
            &scratch, remaining);
        if (rc) {
            if (rc == 1) {
                *partial = true;
                rc = allow_partial ? 0 : snag_errno(EBADMSG);
            }
            break;
        }
        if (compare) {
            int64_t finish;
            comparison->matched = snag_binary_index_end(next->tree.count, &finish) == 0 &&
                (uint64_t)(finish - start) == index.len &&
                history_index_compare(comparison->fd, start, index.data, index.len) == 0;
        }
    }
    snag_buf_free(&scratch);
    snag_buf_free(&index);
    return rc;
}

static int
native_history_install(struct snag_session *session, struct snag_binary_session *next,
    const struct snag_journal_cursor *tail, bool empty, char *error, size_t error_size)
{
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    binary_hex(digest, next->boundary.digest, sizeof(next->boundary.digest));
    if (tail && !empty &&
        (next->boundary.end != (uint64_t)tail->offset ||
            next->boundary.next_seq != tail->next_seq || strcmp(digest, tail->prev_sha256))) {
        return snag_errno(EBADMSG);
    }
    unsigned char root[32];
    if (next->boundary.end > INT64_MAX || snag_binary_index_tree_root(&next->tree, root) < 0 ||
        snag_binary_checkpoint_index_encode(
            &next->access, &next->identity, &next->boundary, &next->tree, NULL, 0u) < 0 ||
        snag_binary_checkpoint_index_decode(next->access.data, next->access.len, &next->identity,
            &next->boundary, root, &next->available) < 0 ||
        history_identity_valid(session, (int64_t)next->boundary.end, true, error, error_size) < 0)
        return -1;

    next->checkpoint_configured = true; /* Read-only source custody, no publisher. */
    close_binary_session(session);
    session->binary = next;
    session->snapshot_read_only = true;
    session->log_end = (int64_t)next->boundary.end;
    session->next_seq = next->boundary.next_seq;
    session->turn_count = next->boundary.turns;
    memcpy(session->prev_sha256, digest, sizeof(session->prev_sha256));
    return 0;
}

static void
native_history_stage_free(struct snag_binary_session *next)
{
    if (!next) return;
    if (next->index_owned) (void)close(next->index_fd);
    snag_buf_free(&next->access);
    free(next);
}

static int
native_history_stage(struct snag_session *session, uint64_t end,
    const struct snag_journal_cursor *tail, bool *incomplete, char *error, size_t error_size)
{
    bool empty = tail && !tail->offset && tail->next_seq == 1u;
    if (empty) end = SNAG_BINARY_HEADER_SIZE;
    struct snag_binary_session *next = calloc(1u, sizeof(*next));
    if (!next) return -1;
    bool partial = false;
    int rc = native_history_seed(session, next);
    if (!rc) {
        rc = native_history_stage_batches(session, next, end, !tail, &partial, NULL, NULL, NULL);
    }
    if (!rc) {
        next->index_fd = snag_open_read_security_at(session->dir_fd, "history.idx", false);
        if (next->index_fd < 0 && errno != ENOENT) rc = -1;
        if (next->index_fd >= 0) {
            next->index_owned = true;
            rc = snag_store_verify_private_fd(
                next->index_fd, false, "history index", error, error_size);
            next->index_configured = rc == 0;
        }
    }
    if (!rc) rc = native_history_install(session, next, tail, empty, error, error_size);
    if (rc < 0) {
        int saved = errno;
        native_history_stage_free(next);
        return snag_errorf(
            error, error_size, "cannot snapshot native history: %s", strerror(saved));
    }
    if (incomplete) *incomplete = partial;
    return 0;
}

struct snag_history_scan {
    struct snag_session *view;
    struct snag_binary_session *pending;
    struct snag_journal_cursor target, frozen;
    struct snag_binary_cursor first, cursor;
    int index_fd;
    struct history_index_comparison comparison;
    struct history_scan_yield yield;
    snag_file_info journal_stamp, index_stamp;
    bool sequential, stamped;
};

void
snag_history_scan_close(struct snag_history_scan *scan)
{
    if (!scan) return;
    native_history_stage_free(scan->pending);
    if (scan->index_fd >= 0) (void)close(scan->index_fd);
    free(scan);
}

int
snag_history_scan_check(struct snag_history_scan *scan, int64_t end)
{
    struct snag_session *view = scan->view;
    snag_file_info index, named;
    int64_t index_end;
    if (history_identity_valid(view, end, true, NULL, 0u) < 0 ||
        snag_fstat(scan->index_fd, &index) < 0 ||
        snag_lstat_at(view->dir_fd, "history.idx", &named) < 0 || !S_ISREG(named.st_mode) ||
        index.st_dev != named.st_dev || index.st_ino != named.st_ino) {
        return snag_errno(ESTALE);
    }
    if (scan->sequential &&
        (snag_binary_index_end(view->next_seq - 1u, &index_end) < 0 ||
            index.st_size < index_end)) {
        return snag_errno(ESTALE);
    }
    return snag_store_verify_private_fd(scan->index_fd, false, "history index", NULL, 0u);
}

struct snag_history_scan *
snag_history_scan_open(struct snag_store *store, struct snag_session *view, const char *id,
    struct snag_binary_identity *identity)
{
    int64_t size;
    bool native;
    if (history_source_open(store, view, id, &size, &native, NULL, 0u) < 0) return NULL;
    if (!native) {
        errno = ENOTSUP;
        return NULL;
    }
    struct snag_history_scan *scan = calloc(1u, sizeof(*scan));
    if (!scan) return NULL;
    scan->view = view;
    scan->index_fd = snag_open_read_security_at(view->dir_fd, "history.idx", false);
    scan->pending = calloc(1u, sizeof(*scan->pending));
    if (scan->index_fd < 0 || !scan->pending ||
        snag_history_scan_check(scan, SNAG_BINARY_HEADER_SIZE) < 0 ||
        native_history_seed(view, scan->pending) < 0) {
        int saved = errno;
        snag_history_scan_close(scan);
        errno = saved;
        return NULL;
    }
    scan->first = (struct snag_binary_cursor){.before = scan->pending->boundary,
        .next_seq = 1u, .record_offset = SNAG_BINARY_BATCH_HEADER_SIZE};
    scan->cursor = scan->first;
    *identity = scan->pending->identity;
    return scan;
}

void
snag_history_scan_compare_index(struct snag_history_scan *scan)
{
    if (scan->target.next_seq || !scan->pending) return;
    scan->comparison.fd = scan->index_fd;
    scan->comparison.matched =
        snag_binary_index_header_read(scan->index_fd, &scan->pending->identity) == 0;
}

void
snag_history_scan_set_yield(struct snag_history_scan *scan, bool (*ready)(void *), void *opaque)
{
    scan->yield = (struct history_scan_yield){.ready = ready, .opaque = opaque};
}

bool
snag_history_scan_index_verified(const struct snag_history_scan *scan)
{
    return scan->sequential && !scan->pending;
}

static bool
history_tail_equal(const struct snag_journal_cursor *a, const struct snag_journal_cursor *b)
{
    return a->next_seq == b->next_seq && a->offset == b->offset &&
        !strcmp(a->prev_sha256, b->prev_sha256);
}

static bool
history_tail_extends(const struct snag_journal_cursor *tail, const struct snag_journal_cursor *old)
{
    return tail->offset > old->offset && tail->next_seq > old->next_seq;
}

static bool
history_scan_append(const snag_file_info *old, const snag_file_info *current)
{
    return current->st_size > old->st_size ||
        (current->st_size == old->st_size && snag_file_unchanged(old, current));
}

int
snag_history_scan_recheck(struct snag_history_scan *scan, const struct snag_journal_cursor *tail)
{
    snag_file_info journal, index;
    if (!history_tail_valid(tail) || tail->offset < SNAG_BINARY_HEADER_SIZE ||
        snag_history_scan_check(scan, tail->offset) < 0 ||
        snag_fstat(scan->view->log_fd, &journal) < 0 || snag_fstat(scan->index_fd, &index) < 0 ||
        (scan->stamped && (!history_tail_equal(tail, &scan->frozen) ||
            !history_scan_append(&scan->journal_stamp, &journal) ||
            !history_scan_append(&scan->index_stamp, &index))))
        return snag_errno(ESTALE);

    const struct snag_binary_session *staged = scan->pending ? scan->pending : scan->view->binary;
    if (!scan->stamped || journal.st_size > scan->journal_stamp.st_size) {
        struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
        struct snag_binary_identity identity;
        struct snag_binary_anchor bound, before;
        struct snag_binary_batch batch;
        uint64_t incomplete;
        char digest[SNAG_SHA256_HEX_LEN + 1u];
        bool verified = snag_binary_journal_tail(scan->view->log_fd, (uint64_t)tail->offset,
            &scratch, &identity, &bound, &incomplete) == 0 && !incomplete &&
            bound.next_seq == tail->next_seq && bound.end == (uint64_t)tail->offset;
        if (verified) {
            binary_hex(digest, bound.digest, sizeof(bound.digest));
            verified = !strcmp(digest, tail->prev_sha256) &&
                (bound.end == staged->boundary.end || snag_binary_batch_previous(
                    scan->view->log_fd, &staged->boundary, &scratch, &batch, &before) >= 0);
        }
        snag_buf_free(&scratch);
        if (!verified) return snag_errno(ESTALE);
    }
    if (scan->stamped && index.st_size > scan->index_stamp.st_size && scan->comparison.matched &&
        staged->tree.count) {
        struct snag_binary_index_entry entry;
        unsigned char root[32];
        if (snag_binary_index_tree_root(&staged->tree, root) < 0 ||
            snag_binary_index_read_verified(scan->index_fd, &staged->identity, staged->tree.count,
                root, staged->tree.count, &entry) != 0)
            return snag_errno(ESTALE);
    }
    if (!scan->stamped) scan->frozen = *tail;
    scan->journal_stamp = journal;
    scan->index_stamp = index;
    scan->stamped = true;
    return 0;
}

int
snag_history_scan_stage(struct snag_history_scan *scan, const struct snag_journal_cursor *tail,
    size_t budget, uint64_t *staged)
{
    struct snag_session *view = scan->view;
    if (!history_tail_valid(tail) || tail->offset < SNAG_BINARY_HEADER_SIZE ||
        snag_history_scan_check(scan, tail->offset) < 0)
        return snag_errno(ESTALE);
    if (scan->target.next_seq && !history_tail_equal(tail, &scan->target) &&
        !history_tail_extends(tail, &scan->target))
        return snag_errno(ESTALE);
    size_t remaining = budget;
    do {
        if (!scan->pending) {
            if (history_tail_equal(tail, &scan->target)) {
                *staged = view->next_seq - 1u;
                return 0;
            }
            scan->pending = calloc(1u, sizeof(*scan->pending));
            if (!scan->pending || native_history_seed(view, scan->pending) < 0) return -1;
            scan->sequential = false;
        }
        if (!scan->target.next_seq || scan->target.next_seq == view->next_seq)
            scan->target = *tail;
        bool partial = false;
        int rc = native_history_stage_batches(view, scan->pending, (uint64_t)scan->target.offset,
            false, &partial, &remaining, &scan->comparison, &scan->yield);
        if (rc < 0) return -1;
        if (rc == 2) {
            if (remaining == budget) return snag_errno(E2BIG);
            *staged = scan->pending->boundary.next_seq - 1u;
            return 1;
        }
        scan->pending->index_fd = scan->index_fd;
        scan->pending->index_configured = true;
        if (native_history_install(view, scan->pending, &scan->target, false, NULL, 0u) < 0)
            return -1;
        scan->pending = NULL;
        scan->sequential = scan->comparison.matched;
    } while (!history_tail_equal(tail, &scan->target));
    *staged = view->next_seq - 1u;
    return 0;
}

void
snag_session_unbind_binary(struct snag_session *session)
{
    if (session) close_binary_session(session);
}

int
snag_session_bind_binary(struct snag_session *session, const struct snag_binary_identity *identity,
    const struct snag_binary_anchor *boundary, const struct snag_binary_index_tree *tree,
    const struct snag_binary_producer *producer,
    const struct snag_binary_checkpoint_sources *sources, const struct snag_binary_io_ops *ops,
    char *error, size_t error_size)
{
    if (!session || !identity || !boundary || !tree || !producer || !sources || session->binary ||
        session->pending_log || session->log_fd < 0 ||
        (session->lock_fd < 0 && !session->snapshot_read_only) || session->log_end < 0 ||
        boundary->end != (uint64_t)session->log_end || boundary->next_seq != session->next_seq ||
        boundary->turns != session->turn_count || !boundary->next_seq ||
        tree->count != boundary->next_seq - 1u ||
        producer->queue_count != session->pending_queue_count ||
        sources->queue_count != session->pending_queue_count ||
        sources->process_count != session->process_count ||
        sources->download_count != json_array_size(session->download_queue) ||
        (!!sources->input != !!session->pending_input) ||
        (!!sources->texts.through != (boundary->next_seq != 1u)) ||
        sources->texts.through >= boundary->next_seq ||
        (!!producer->input.creation != !!session->pending_input)) {
        return snag_fail(error, error_size, EINVAL, "invalid native session binding");
    }
    unsigned char bytes[SNAG_BINARY_HEADER_SIZE];
    struct snag_binary_identity found;
    struct snag_binary_anchor initial;
    snag_file_info info;
    char id[SNAG_ID_HEX_LEN + 1u], digest[SNAG_SHA256_HEX_LEN + 1u];
    binary_hex(id, identity->id, sizeof(identity->id));
    binary_hex(digest, boundary->digest, sizeof(boundary->digest));
    if (strcmp(id, session->id) || strcmp(digest, session->prev_sha256) ||
        snag_fstat(session->log_fd, &info) < 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        (uint64_t)info.st_size < boundary->end ||
        (!session->snapshot_read_only && (uint64_t)info.st_size != boundary->end) ||
        snag_pread(session->log_fd, bytes, sizeof(bytes), 0) != (ssize_t)sizeof(bytes) ||
        snag_binary_header_decode(bytes, sizeof(bytes), &found, &initial) < 0 ||
        found.created_ms != identity->created_ms ||
        memcmp(found.id, identity->id, sizeof(found.id))) {
        return snag_fail(
            error, error_size, EINVAL, "native session boundary does not match journal");
    }
    if (boundary->next_seq == 1u && !binary_anchor_equal(boundary, &initial)) {
        return snag_fail(
            error, error_size, EINVAL, "native initial boundary does not match header");
    }
    struct snag_binary_session *binary = calloc(1u, sizeof(*binary));
    if (!binary) return snag_fail(error, error_size, ENOMEM, "cannot stage native session owner");
    binary->identity = *identity;
    binary->boundary = *boundary;
    binary->tree = *tree;
    if (snag_binary_producer_clone(&binary->producer, producer) < 0 ||
        snag_binary_checkpoint_sources_clone(&binary->sources, sources) < 0 ||
        (!session->snapshot_read_only &&
            !(binary->io = snag_binary_io_start(session->log_fd, boundary, ops)))) {
        int code = errno;
        snag_binary_producer_free(&binary->producer);
        snag_binary_checkpoint_sources_free(&binary->sources);
        free(binary);
        return snag_fail(error, error_size, code, "cannot start native session owner");
    }
    session->binary = binary;
    return 0;
}

int
snag_session_binary_index_setup(
    struct snag_session *session, int fd, char *error, size_t error_size)
{
    if (!session || fd < 0)
        return snag_fail(error, error_size, EINVAL, "invalid native index attachment");
    if (session->snapshot_read_only)
        return snag_fail(error, error_size, EROFS, "snapshot has no native index writer");
    struct snag_binary_session *binary = session->binary;
    if (!binary) return snag_fail(error, error_size, ENOTSUP, "session has no native owner");
    if (binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native session needs fresh recovery");
    if (binary->candidate) return snag_fail(error, error_size, EBUSY, "native commit is pending");
    if (snag_binary_io_index_setup(binary->io, fd, &binary->identity, &binary->tree) < 0)
        return snag_errorf(error, error_size, "cannot attach native index: %s", strerror(errno));
    binary->index_configured = true;
    binary->index_fd = fd;
    return 0;
}

int
snag_session_binary_index_adopt(
    struct snag_session *session, int fd, char *error, size_t error_size)
{
    int rc = snag_session_binary_index_setup(session, fd, error, error_size);
    if (!rc) session->binary->index_owned = true;
    return rc;
}

int
snag_session_binary_index_status(const struct snag_session *session, char *error, size_t error_size)
{
    if (!session) return snag_fail(error, error_size, EINVAL, "invalid native index status");
    const struct snag_binary_session *binary = session->binary;
    if (!binary || !binary->index_configured)
        return snag_fail(error, error_size, ENOTSUP, "native index is not attached");
    if (binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native session needs fresh recovery");
    if (binary->index_error)
        return snag_fail(error, error_size, binary->index_error, "native index unavailable: %s",
            strerror(binary->index_error));
    return 0;
}

int
snag_session_binary_projection_read(const struct snag_session *session, uint64_t sequence,
    const char **type, json_t **out, char *error, size_t error_size)
{
    if (!session || !type || !out)
        return snag_fail(error, error_size, EINVAL, "invalid native source lookup");
    const struct snag_binary_session *binary = session->binary;
    if (!binary) return snag_fail(error, error_size, ENOTSUP, "session is not native");
    if (binary->faulted) return snag_fail(error, error_size, ESTALE, "native writer is faulted");
    if (!binary->checkpoint_configured)
        return snag_fail(error, error_size, ENOTSUP, "native source custody is not installed");
    int rc = snag_binary_checkpoint_projection_read(
        session->log_fd, &binary->boundary, &binary->available, sequence, type, out);
    if (rc < 0 && errno == ENOENT && binary->index_configured) {
        struct snag_buf bytes = {.max = SIZE_MAX};
        rc = snag_binary_checkpoint_query_read(session->log_fd, binary->index_fd, &binary->boundary,
            &binary->available, &binary->tree, &sequence, 1u, NULL, NULL, &bytes);
        if (!rc) {
            unsigned char root[32];
            struct snag_binary_checkpoint_index query;
            rc = snag_binary_index_tree_root(&binary->tree, root);
            if (!rc)
                rc = snag_binary_checkpoint_index_decode(
                    bytes.data, bytes.len, &binary->identity, &binary->boundary, root, &query);
            if (!rc)
                rc = snag_binary_checkpoint_projection_read(
                    session->log_fd, &binary->boundary, &query, sequence, type, out);
        }
        int saved = errno;
        snag_buf_free(&bytes);
        errno = saved;
    }
    if (rc < 0)
        return snag_errorf(error, error_size, "cannot read native source: %s", strerror(errno));
    return 0;
}

struct native_history {
    int fd, index_fd;
    struct snag_binary_anchor through;
    struct snag_binary_index_tree frontier;
    struct snag_binary_checkpoint_index available, query;
    struct snag_buf access, query_bytes;
    unsigned char root[32];
    bool has_query, callback_failed, stopped;
    struct snag_journal_cursor *cursor;
    size_t remaining;
    snag_session_event_fn visit;
    void *opaque;
    bool (*cancelled)(void *);
    void *cancel_opaque;
    char *error;
    size_t error_size;
};

static bool
native_history_cancelled(void *opaque)
{
    struct native_history *history = opaque;
    return history->cancelled && history->cancelled(history->cancel_opaque);
}

static int
native_history_query(struct native_history *history, uint64_t sequence)
{
    history->has_query = false;
    history->query_bytes.len = 0u;
    if (history->index_fd < 0) return snag_errno(ENOENT);
    if (snag_binary_checkpoint_query_read(history->fd, history->index_fd, &history->through,
            &history->available, &history->frontier, &sequence, 1u, native_history_cancelled,
            history, &history->query_bytes) < 0) {
        return -1;
    }
    if (snag_binary_checkpoint_index_decode(history->query_bytes.data, history->query_bytes.len,
            &history->available.identity, &history->through, history->root, &history->query) < 0) {
        return -1;
    }
    history->has_query = true;
    return 0;
}

static int
native_history_capture(
    struct native_history *history, uint64_t first, struct snag_binary_cursor *out)
{
    const struct snag_journal_cursor *public = history->cursor;
    static const char zero[] = "0000000000000000000000000000000000000000000000000000000000000000";
    /* A sequence-based source query supplies no serialized physical cut.
     * Resolve its predecessor canonically, including admitted semantic roots. */
    bool begin = first || (!public->next_seq && !public->offset && !public->prev_sha256[0]) ||
                 (public->next_seq == 1u && !public->offset &&
                     !memcmp(public->prev_sha256, zero, sizeof(zero)));
    uint64_t sequence = first ? first : begin ? 1u : public->next_seq;
    if (!sequence || sequence > history->through.next_seq ||
        (!begin && (public->offset < 0 || (uint64_t)public->offset > history->through.end ||
                       public->prev_sha256[SNAG_SHA256_HEX_LEN] ||
                       !snag_hex_is_lower(public->prev_sha256, SNAG_SHA256_HEX_LEN)))) {
        return snag_errno(EINVAL);
    }
    struct snag_binary_cursor captured;
    if (sequence == history->through.next_seq) {
        captured = (struct snag_binary_cursor){.before = history->through,
            .next_seq = sequence,
            .record_offset = SNAG_BINARY_BATCH_HEADER_SIZE};
    } else {
        struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
        struct snag_binary_batch batch, checked;
        struct snag_binary_anchor before, after;
        int rc = snag_binary_checkpoint_batch_find(history->fd, &history->through,
            &history->available, sequence, &scratch, &batch, &before);
        if (rc < 0 && errno == ENOENT && history->index_fd >= 0) {
            rc = native_history_query(history, sequence);
            if (!rc) {
                rc = snag_binary_checkpoint_batch_find(history->fd, &history->through,
                    &history->query, sequence, &scratch, &batch, &before);
            }
        }
        if (!rc) {
            rc = snag_binary_batch_decode(batch.data, batch.size, &before, &checked, &after);
        }
        if (!rc) {
            rc = snag_binary_cursor_capture(&before, &after, &checked, sequence, &captured);
        }
        int saved = errno;
        snag_buf_free(&scratch);
        errno = saved;
        if (rc < 0) return -1;
    }
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    binary_hex(digest, captured.before.digest, sizeof(captured.before.digest));
    if (!begin &&
        ((uint64_t)public->offset != captured.before.end || strcmp(public->prev_sha256, digest))) {
        return snag_errno(EINVAL);
    }
    *out = captured;
    return 0;
}

static int
native_history_project(struct native_history *history, const struct snag_binary_record *record,
    uint64_t sequence, struct snag_binary_host_source **host, const char **type, json_t **data)
{
    int rc = snag_binary_checkpoint_record_project(
        history->fd, &history->through, &history->available, record, sequence, host, type, data);
    if (rc < 0 && errno == ENOENT && history->index_fd >= 0) {
        if (history->has_query) {
            rc = snag_binary_checkpoint_record_project(
                history->fd, &history->through, &history->query, record, sequence,
                host, type, data);
        }
        if (rc < 0 && errno == ENOENT) {
            rc = native_history_query(history, sequence);
            if (!rc) {
                rc = snag_binary_checkpoint_record_project(history->fd, &history->through,
                    &history->query, record, sequence, host, type, data);
            }
        }
    }
    return rc;
}

static int
native_history_visit(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *after)
{
    struct native_history *history = opaque;
    const char *type = NULL;
    json_t *data = NULL;
    int rc = native_history_project(history, record, sequence, NULL, &type, &data);
    if (rc < 0) return -1;
    size_t visited = record->size + SNAG_BINARY_RECORD_HEADER_SIZE +
        (record->active_time ? 8u : 0u);
    if (!rc && history->remaining != SIZE_MAX) {
        /* Single-copy references can expand far beyond their wire descriptor.
         * Charge the existing page budget for the projected view too, keeping
         * one complete oversized event and its exact continuation cursor. */
        struct snag_buf projected = {.max = history->remaining};
        int measured = snag_json_diagnostic(data, &projected);
        int saved = errno;
        size_t bytes = measured < 0 ? history->remaining : projected.len;
        snag_buf_free(&projected);
        if (measured < 0 && saved != EOVERFLOW) {
            json_decref(data);
            return snag_errno(saved);
        }
        if (bytes > visited) visited = bytes;
    }
    int result = 0;
    if (!rc) {
        result = history->visit(
            history->opaque, NULL, sequence, type, data, history->error, history->error_size);
    }
    json_decref(data);
    if (result < 0) {
        history->callback_failed = true;
        return -1;
    }
    history->stopped = result > 0;
    if (result && result != SNAG_JOURNAL_STOP_AFTER) return 1;
    /* The public reader preserves accepted-prefix progress even on a later
     * error. The low-level cursor remains a separate provisional traversal. */
    history->cursor->offset = (int64_t)after->before.end;
    history->cursor->next_seq = after->next_seq;
    binary_hex(history->cursor->prev_sha256, after->before.digest, sizeof(after->before.digest));
    history->remaining = visited >= history->remaining ? 0u : history->remaining - visited;
    return result == SNAG_JOURNAL_STOP_AFTER || !history->remaining ? 1 : 0;
}

static int
native_history_pin(struct snag_session *session, struct native_history *history)
{
    history->cancelled = session->history_cancel;
    history->cancel_opaque = session->history_cancel_opaque;
    if (native_history_cancelled(history)) return snag_errno(ECANCELED);
    const struct snag_binary_session *binary = session->binary;
    if (binary->faulted) {
        return snag_fail(history->error, history->error_size, ESTALE, "native writer is faulted");
    }
    if (!binary->checkpoint_configured) {
        return snag_fail(
            history->error, history->error_size, ENOTSUP, "native source custody is not installed");
    }
    if (binary->boundary.end > INT64_MAX) return snag_errno(EOVERFLOW);
    history->fd = session->log_fd;
    history->index_fd = binary->index_configured ? binary->index_fd : -1;
    history->through = binary->boundary;
    history->frontier = binary->tree;
    history->access.max = SIZE_MAX;
    history->query_bytes.max = SIZE_MAX;
    unsigned char installed_root[32];
    int rc = snag_binary_index_tree_root(&history->frontier, history->root);
    if (!rc) {
        rc = snag_binary_index_tree_root(&binary->available.tree, installed_root);
    }
    if (!rc) {
        rc = snag_binary_checkpoint_index_copy(&history->access, &binary->available);
    }
    if (!rc) {
        rc = snag_binary_checkpoint_index_decode(history->access.data, history->access.len,
            &binary->identity, &binary->available.boundary, installed_root, &history->available);
    }
    return rc;
}

static int
native_history_done(struct native_history *history, int rc)
{
    int saved = errno;
    snag_buf_free(&history->query_bytes);
    snag_buf_free(&history->access);
    errno = saved;
    if (rc < 0 && !history->callback_failed) {
        return snag_errorf(
            history->error, history->error_size, "cannot read native history: %s", strerror(errno));
    }
    return rc < 0 ? -1 : 0;
}

struct native_history_cut {
    struct native_history history;
    struct snag_binary_cursor accepted;
    snag_history_record_fn visit;
    void *opaque;
    size_t budget;
    struct snag_binary_host_source **host;
    const struct history_scan_yield *yield;
    uint64_t first;
    bool raw;
};

static bool
native_history_cut_cancelled(void *opaque)
{
    struct native_history_cut *cut = opaque;
    return native_history_cancelled(&cut->history);
}

static int
native_history_cut_visit(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *after)
{
    struct native_history_cut *cut = opaque;
    struct native_history *history = &cut->history;
    if (cut->yield && cut->yield->ready && cut->accepted.next_seq != cut->first &&
        cut->yield->ready(cut->yield->opaque)) {
        return 1;
    }
    size_t bytes = record->size + SNAG_BINARY_RECORD_HEADER_SIZE +
        (record->active_time ? 8u : 0u);
    if (bytes > cut->budget) return snag_errno(E2BIG);
    if (bytes > history->remaining) return 1;
    const char *type = NULL;
    json_t *data = NULL;
    /* The projection receipt stays at its physical position.
     * Checkpoint markers and required records use the same projector. */
    int projected = cut->raw || record->kind == SNAG_BINARY_PUBLIC_PROJECTION ? 1 :
        native_history_project(history, record, sequence, cut->host, &type, &data);
    if (projected < 0) return -1;
    if (!projected) {
        struct snag_buf expanded = {.max = cut->budget};
        int rc = snag_json_diagnostic(data, &expanded);
        if (expanded.len > bytes) bytes = expanded.len;
        int saved = errno;
        snag_buf_free(&expanded);
        if (rc < 0 || bytes > history->remaining) {
            json_decref(data);
            if (rc < 0) return snag_errno(saved == EOVERFLOW ? E2BIG : saved);
            return 1;
        }
    }
    int rc = cut->visit(cut->opaque, record, sequence, &cut->accepted, after, type, data);
    json_decref(data);
    if (rc < 0) return -1;
    cut->accepted = *after;
    history->remaining -= bytes;
    return rc == SNAG_JOURNAL_STOP_AFTER || !history->remaining ? 1 : 0;
}

static int
history_scan_cut(struct snag_history_scan *scan, struct snag_binary_cursor *cursor,
    uint64_t end, size_t limit, size_t *remaining, bool raw, snag_history_record_fn visit,
    void *opaque)
{
    if (!*remaining && limit) return cursor->next_seq == end ? 0 : 1;
    /* Reuse exact host source tuples within this verified forward scan step. */
    struct snag_binary_host_source *host = NULL;
    struct native_history_cut cut = {.history.remaining = *remaining, .accepted = *cursor,
        .visit = visit, .opaque = opaque, .budget = limit, .raw = raw,
        .host = scan->sequential ? &host : NULL, .yield = &scan->yield,
        .first = cursor->next_seq};
    int rc = native_history_pin(scan->view, &cut.history);
    if (!rc) {
        struct snag_binary_cursor work = *cursor;
        if (scan->sequential) {
            rc = snag_binary_cursor_read(cut.history.fd, &cut.history.through, end, &work,
                native_history_cut_visit, native_history_cut_cancelled, &cut);
        } else {
            rc = snag_binary_checkpoint_query_cursor_read(cut.history.fd, cut.history.index_fd,
                &cut.history.through, &cut.history.available, &cut.history.frontier, end, &work,
                native_history_cut_visit, native_history_cut_cancelled, &cut);
        }
        if (rc > 0 && cut.accepted.next_seq == cursor->next_seq && *remaining == limit)
            rc = snag_errno(E2BIG);
    }
    int saved = errno;
    snag_binary_host_source_release(host);
    errno = saved;
    if (native_history_done(&cut.history, rc) < 0) return -1;
    /* A low-level stop consumes its record. Adopt only the accepted cut. */
    *cursor = cut.accepted;
    *remaining = cut.history.remaining;
    return cursor->next_seq == end ? 0 : 1;
}

int
snag_history_scan_records_budgeted(struct snag_history_scan *scan, size_t limit, size_t *remaining,
    snag_history_record_fn visit, void *opaque, uint64_t *checked)
{
    int rc = history_scan_cut(
        scan, &scan->cursor, scan->view->next_seq, limit, remaining, false, visit, opaque);
    if (rc >= 0) *checked = scan->cursor.next_seq - 1u;
    return rc;
}

int
snag_history_scan_records(struct snag_history_scan *scan, size_t budget,
    snag_history_record_fn visit, void *opaque, uint64_t *checked)
{
    return snag_history_scan_records_budgeted(scan, budget, &budget, visit, opaque, checked);
}

int
snag_history_scan_prefix(struct snag_history_scan *scan, struct snag_binary_cursor *cursor,
    uint64_t end, size_t limit, size_t *remaining, snag_history_record_fn visit, void *opaque)
{
    if (!end || end >= scan->cursor.next_seq) return snag_errno(EINVAL);
    if (!cursor->next_seq) *cursor = scan->first;
    return history_scan_cut(scan, cursor, end, limit, remaining, true, visit, opaque);
}

static int
history_scan_batch(struct snag_history_scan *scan, uint64_t sequence, struct snag_buf *scratch,
    struct snag_binary_index_entry *entry, struct snag_binary_batch *batch,
    struct snag_binary_anchor *before, struct snag_binary_anchor *after)
{
    struct snag_session *view = scan->view;
    const struct snag_binary_session *binary = view->binary;
    if (view->history_cancel && view->history_cancel(view->history_cancel_opaque))
        return snag_errno(ECANCELED);
    unsigned char root[32];
    if (snag_binary_index_tree_root(&binary->tree, root) < 0) return -1;
    int rc = snag_binary_index_read_verified(scan->index_fd, &binary->identity,
        binary->tree.count, root, sequence, entry);
    if (rc) return rc < 0 ? -1 : snag_errno(ENOENT);
    if (snag_binary_batch_at(view->log_fd, binary->boundary.end, entry->batch_offset,
            entry->batch_digest, scratch, batch, before, after) < 0 ||
        after->next_seq > binary->boundary.next_seq || after->turns > binary->boundary.turns ||
        ((after->end == binary->boundary.end || after->next_seq == binary->boundary.next_seq) &&
            !binary_anchor_equal(after, &binary->boundary)))
        return snag_errno(EBADMSG);
    return 0;
}

int
snag_history_scan_record(struct snag_history_scan *scan, uint64_t sequence,
    struct snag_buf *scratch, struct snag_binary_record *record,
    struct snag_binary_anchor *before, struct snag_binary_anchor *after)
{
    struct snag_binary_index_entry entry;
    struct snag_binary_batch batch;
    if (history_scan_batch(scan, sequence, scratch, &entry, &batch, before, after) < 0)
        return -1;
    return snag_binary_index_resolve(&entry, before, after, batch.data, batch.size, record);
}

int
snag_history_scan_range(struct snag_history_scan *scan, uint64_t first, uint64_t end,
    size_t *budget, snag_history_record_fn visit, void *opaque)
{
    if (!first || first >= end || end > scan->cursor.next_seq || !*budget)
        return snag_errno(EINVAL);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_anchor before, after;
    struct snag_binary_index_entry entry;
    struct snag_binary_batch batch;
    struct snag_binary_record record;
    struct native_history_cut cut = {.history.remaining = *budget,
        .visit = visit, .opaque = opaque, .budget = *budget};
    int rc = history_scan_batch(scan, first, &scratch, &entry, &batch, &before, &after);
    if (!rc) {
        rc = snag_binary_index_resolve(&entry, &before, &after, batch.data, batch.size, &record);
    }
    if (!rc) rc = snag_binary_cursor_capture(&before, &after, &batch, first, &cut.accepted);
    snag_buf_free(&scratch);
    if (!rc) rc = native_history_pin(scan->view, &cut.history);
    if (!rc) {
        struct snag_binary_cursor work = cut.accepted;
        rc = snag_binary_checkpoint_query_cursor_read(cut.history.fd, cut.history.index_fd,
            &cut.history.through, &cut.history.available, &cut.history.frontier, end, &work,
            native_history_cut_visit, native_history_cut_cancelled, &cut);
    }
    *budget = cut.history.remaining;
    if (native_history_done(&cut.history, rc) < 0) return -1;
    return cut.accepted.next_seq == end ? 0 : snag_errno(E2BIG);
}

static int
native_history_cursor(struct snag_session *session, uint64_t position, bool by_offset,
    struct snag_journal_cursor *out, char *error, size_t error_size)
{
    struct native_history history = {.error = error, .error_size = error_size};
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    int rc = native_history_pin(session, &history);
    struct snag_binary_anchor before = history.through, after;
    struct snag_binary_batch batch, checked;
    uint64_t sequence = position;
    if (!rc && ((by_offset && position == history.through.end) ||
                   (!by_offset && (!position || position == history.through.next_seq)))) {
        sequence = history.through.next_seq;
    } else if (!rc && by_offset) {
        if (!position) position = SNAG_BINARY_HEADER_SIZE;
        while (before.end > position && !rc) {
            if (native_history_cancelled(&history)) {
                rc = snag_errno(ECANCELED);
                break;
            }
            after = before;
            rc = snag_binary_batch_previous(history.fd, &after, &scratch, &batch, &before);
            if (rc == 1) rc = snag_errno(EINVAL);
        }
        if (!rc && before.end != position) rc = snag_errno(EINVAL);
        sequence = before.next_seq;
    } else if (!rc) {
        rc = snag_binary_checkpoint_batch_find(
            history.fd, &history.through, &history.available, sequence, &scratch, &batch, &before);
        if (rc < 0 && errno == ENOENT && history.index_fd >= 0) {
            rc = native_history_query(&history, sequence);
            if (!rc)
                rc = snag_binary_checkpoint_batch_find(history.fd, &history.through, &history.query,
                    sequence, &scratch, &batch, &before);
        }
        if (!rc) rc = snag_binary_batch_decode(batch.data, batch.size, &before, &checked, &after);
    }
    if (!rc) {
        struct snag_journal_cursor found = {.offset = (int64_t)before.end, .next_seq = sequence};
        binary_hex(found.prev_sha256, before.digest, sizeof(before.digest));
        if (sequence == 1u) found.offset = 0;
        *out = found;
    }
    snag_buf_free(&scratch);
    return native_history_done(&history, rc);
}

static int
native_history_output(void *opaque, const struct snag_binary_record *record, uint64_t sequence,
    const struct snag_binary_cursor *after)
{
    struct native_history *history = opaque;
    struct snag_binary_tool_output_ref *ref = history->opaque;
    struct snag_binary_event event;
    (void)sequence;
    (void)after;
    if (record->flags || record->kind != SNAG_BINARY_TOOL_FINISHED ||
        snag_binary_event_decode(record, &event) < 0 ||
        !event.data.tool_finished.result.has_output_ref ||
        !event.data.tool_finished.result.output_ref.native)
        return snag_errno(EINVAL);
    *ref = event.data.tool_finished.result.output_ref;
    return 0;
}

int
snag_session_history_output_range(struct snag_session *session, uint64_t sequence,
    const json_t *reference, struct snag_journal_cursor *begin, struct snag_journal_cursor *end,
    char *error, size_t error_size)
{
    uint64_t first, last;
    if (!sequence || sequence >= session->next_seq ||
        snag_json_integer_u64(reference, "log_start", &first) < 0 ||
        snag_json_integer_u64(reference, "log_end", &last) < 0 || first > last || last > INT64_MAX)
        return snag_errno(EINVAL);
    struct snag_journal_cursor from, to;
    if (session->binary) {
        struct snag_binary_tool_output_ref ref = {0};
        struct native_history history = {.opaque = &ref, .error = error, .error_size = error_size};
        struct snag_binary_cursor cursor;
        int rc = native_history_pin(session, &history);
        if (!rc) rc = native_history_capture(&history, sequence, &cursor);
        if (!rc) {
            rc = snag_binary_checkpoint_query_cursor_read(history.fd, history.index_fd,
                &history.through, &history.available, &history.frontier, sequence + 1u, &cursor,
                native_history_output, native_history_cancelled, &history);
        }
        if (native_history_done(&history, rc) < 0) return -1;
        if (!ref.first_sequence || ref.first_sequence > ref.end_sequence ||
            ref.end_sequence > sequence || ref.log_start != first || ref.log_end != last)
            return snag_errno(EINVAL);
        if (snag_session_history_cursor_before(
                session, ref.first_sequence, &from, error, error_size) < 0 ||
            snag_session_history_cursor_before(session, ref.end_sequence, &to, error, error_size) <
                0)
            return -1;
    } else {
        if (snag_session_history_cursor_at(session, (int64_t)first, &from, error, error_size) < 0 ||
            snag_session_history_cursor_at(session, (int64_t)last, &to, error, error_size) < 0)
            return -1;
    }
    if (to.next_seq > sequence) return snag_errno(EINVAL);
    *begin = from;
    *end = to;
    return 0;
}

static int
native_history_forward(struct snag_session *session, struct snag_journal_cursor *cursor,
    uint64_t first, size_t scan_bytes, snag_session_event_fn visit, void *opaque, char *error,
    size_t error_size)
{
    struct native_history history = {.cursor = cursor,
        .remaining = scan_bytes,
        .visit = visit,
        .opaque = opaque,
        .error = error,
        .error_size = error_size};
    int rc = native_history_pin(session, &history);
    struct snag_binary_cursor work;
    if (!rc) rc = native_history_capture(&history, first, &work);
    if (!rc) {
        rc = snag_binary_checkpoint_query_cursor_read(history.fd, history.index_fd,
            &history.through, &history.available, &history.frontier, history.through.next_seq,
            &work, native_history_visit, native_history_cancelled, &history);
    }
    return native_history_done(&history, rc);
}

struct native_suffix_callback {
    snag_session_event_fn visit;
    void *opaque;
};

static int
native_suffix_visit(void *opaque, const struct snag_session *state, uint64_t sequence,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    struct native_suffix_callback *callback = opaque;
    /* This full suffix API ignores positive results, unlike paged history. */
    return callback->visit(callback->opaque, state, sequence, type, data, error, error_size) < 0
               ? -1
               : 0;
}

static int
native_history_since(struct snag_session *session, const struct snag_process_state *process,
    snag_session_event_fn visit, void *opaque, char *error, size_t error_size)
{
    struct snag_journal_cursor cursor = {
        .offset = (int64_t)process->log_offset, .next_seq = process->log_seq};
    memcpy(cursor.prev_sha256, process->log_hash, sizeof(cursor.prev_sha256));
    struct native_suffix_callback callback = {.visit = visit, .opaque = opaque};
    return native_history_forward(
        session, &cursor, 0u, SIZE_MAX, native_suffix_visit, &callback, error, error_size);
}

static int
native_history_each(struct snag_session *session, snag_session_event_fn visit, void *opaque,
    char *error, size_t error_size)
{
    if (session->binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native writer is faulted");
    /* Exhaustive semantic history explicitly reconstructs from creation. It is
     * not checkpoint admission or a fallback for missing point/range custody. */
    struct snag_binary_anchor through = session->binary->boundary;
    struct snag_binary_recovery recovery;
    struct snag_session verifier;
    snag_session_init(&verifier);
    int rc = snag_store_reconcile_binary_prefix(
        session, &verifier, &through, visit, opaque, &recovery, NULL, error, error_size);
    int saved = errno;
    snag_session_close(&verifier);
    errno = saved;
    return rc;
}

static int
native_history_reverse(struct snag_session *session, uint64_t before, size_t scan_bytes,
    snag_session_event_fn visit, void *opaque, uint64_t *next_before, char *error,
    size_t error_size)
{
    struct native_history history = {.remaining = scan_bytes,
        .visit = visit,
        .opaque = opaque,
        .error = error,
        .error_size = error_size};
    int rc = native_history_pin(session, &history);
    if (!before || before > history.through.next_seq) before = history.through.next_seq;
    struct snag_journal_cursor published = session->history_cursor;
    if (!rc && before == history.through.next_seq) {
        published.offset = (int64_t)history.through.end;
        published.next_seq = before;
        binary_hex(published.prev_sha256, history.through.digest, sizeof(history.through.digest));
    }
    struct snag_buf bytes = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf rows = {.max = SIZE_MAX};
    struct reverse_row {
        uint32_t offset;
        uint64_t turn;
    };
    while (!rc && before > 1u && history.remaining && !history.stopped) {
        struct snag_journal_cursor cursor = {0};
        struct snag_binary_cursor work = {0};
        history.cursor = &cursor;
        rc = native_history_capture(&history, before - 1u, &work);
        if (rc < 0) break;
        struct snag_binary_batch batch;
        struct snag_binary_anchor after;
        rc = snag_binary_batch_read(
            history.fd, history.through.end, &work.before, &bytes, &batch, &after);
        if (rc != 0 || after.end > history.through.end ||
            after.next_seq > history.through.next_seq || after.turns > history.through.turns ||
            ((after.end == history.through.end || after.next_seq == history.through.next_seq) &&
                !binary_anchor_equal(&after, &history.through))) {
            rc = snag_errno(EINVAL);
            break;
        }
        /* One authenticated batch supplies every reverse row. Preserve each
         * row's individual membership proof and exact logical continuation. */
        rows.len = 0u;
        size_t offset = SNAG_BINARY_BATCH_HEADER_SIZE;
        uint64_t turn = work.before.turns, sequence;
        struct snag_binary_record record;
        int next;
        for (;;) {
            struct reverse_row row = {.offset = (uint32_t)offset};
            next = snag_binary_record_next(&batch, &offset, &record, &sequence);
            if (next != 0) break;
            if (native_history_cancelled(&history)) {
                next = snag_errno(ECANCELED);
                break;
            }
            if (record.kind == SNAG_BINARY_TURN_STARTED) {
                struct snag_binary_event event;
                if (turn == UINT64_MAX || snag_binary_event_decode(&record, &event) < 0 ||
                    event.data.started.number != ++turn) {
                    next = snag_errno(EINVAL);
                    break;
                }
            }
            row.turn = turn;
            if (snag_buf_append(&rows, &row, sizeof(row)) < 0) {
                next = -1;
                break;
            }
        }
        if (next < 0 || turn != after.turns) {
            rc = next < 0 ? -1 : snag_errno(EINVAL);
            break;
        }
        while (before > work.before.next_seq && history.remaining && !history.stopped) {
            if (native_history_cancelled(&history)) {
                rc = snag_errno(ECANCELED);
                break;
            }
            uint64_t wanted = before - 1u;
            struct reverse_row row;
            size_t index = (size_t)(wanted - work.before.next_seq);
            if (index >= rows.len / sizeof(row)) {
                rc = snag_errno(EINVAL);
                break;
            }
            memcpy(&row, rows.data + index * sizeof(row), sizeof(row));
            offset = row.offset;
            if (snag_binary_record_next(&batch, &offset, &record, &sequence) != 0 ||
                sequence != wanted) {
                rc = snag_errno(EINVAL);
                break;
            }
            if (sequence < history.available.boundary.next_seq) {
                struct snag_binary_index_entry entry;
                rc = snag_binary_checkpoint_index_find(&history.available, sequence, &entry);
                if (rc > 0 && history.index_fd >= 0)
                    rc = snag_binary_index_read_verified(history.index_fd,
                        &history.available.identity, history.through.next_seq - 1u, history.root,
                        sequence, &entry);
                if (rc != 0) {
                    if (rc > 0) rc = snag_errno(ENOENT);
                    break;
                }
                if (entry.batch_offset != work.before.end || entry.record_offset != row.offset ||
                    entry.kind != record.kind || entry.turn != row.turn ||
                    memcmp(entry.batch_digest, after.digest, sizeof(after.digest))) {
                    rc = snag_errno(EINVAL);
                    break;
                }
            }
            struct snag_binary_cursor cut = {.before = work.before,
                .next_seq = sequence + 1u,
                .record_offset = (uint32_t)offset};
            if (cut.next_seq == after.next_seq)
                cut = (struct snag_binary_cursor){.before = after,
                    .next_seq = after.next_seq,
                    .record_offset = SNAG_BINARY_BATCH_HEADER_SIZE};
            cursor.next_seq = 0u;
            rc = native_history_visit(&history, &record, sequence, &cut);
            if (rc < 0 || cursor.next_seq != before) break;
            before = sequence;
            published.offset = (int64_t)work.before.end;
            published.next_seq = sequence;
            binary_hex(published.prev_sha256, work.before.digest, sizeof(work.before.digest));
            rc = 0;
        }
    }
    snag_buf_free(&rows);
    snag_buf_free(&bytes);
    if (rc >= 0) {
        session->history_cursor = published;
        *next_before = before > 1u ? before : 0u;
    }
    return native_history_done(&history, rc);
}

int
snag_session_binary_checkpoint_capture(const struct snag_session *session,
    struct snag_binary_anchor *boundary, struct snag_binary_index_tree *tree,
    struct snag_binary_checkpoint_sources *sources, char *error, size_t error_size)
{
    if (!session || !boundary)
        return snag_fail(error, error_size, EINVAL, "invalid native checkpoint capture");
    const struct snag_binary_session *binary = session->binary;
    if (!binary) return snag_fail(error, error_size, ENOTSUP, "session is not native");
    if (binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native session requires fresh recovery");
    if (sources && snag_binary_checkpoint_sources_clone(sources, &binary->sources) < 0)
        return snag_fail(error, error_size, errno, "cannot capture native checkpoint origins");
    *boundary = binary->boundary;
    if (tree) *tree = binary->tree;
    return 0;
}

static bool
binary_access_within(
    const struct snag_binary_session *binary, const struct snag_binary_checkpoint_index *available)
{
    return available->identity.created_ms == binary->identity.created_ms &&
           !memcmp(available->identity.id, binary->identity.id, sizeof(binary->identity.id)) &&
           available->boundary.next_seq <= binary->boundary.next_seq &&
           available->boundary.end <= binary->boundary.end &&
           (available->boundary.next_seq != binary->boundary.next_seq ||
               (binary_anchor_equal(&available->boundary, &binary->boundary) &&
                   !memcmp(&available->tree, &binary->tree, sizeof(binary->tree))));
}

int
snag_session_binary_checkpoint_setup(struct snag_session *session, int directory,
    const uint64_t generations[2], const uint64_t sequences[2],
    const struct snag_binary_checkpoint_index *available, char *error, size_t error_size)
{
    if (!session || directory < 0 || !generations || !sequences || !available)
        return snag_fail(error, error_size, EINVAL, "invalid native checkpoint setup");
    struct snag_binary_session *binary = session->binary;
    if (!binary) return snag_fail(error, error_size, ENOTSUP, "session is not native");
    if (binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native session requires fresh recovery");
    if (binary->checkpoint_configured || binary->candidate)
        return snag_fail(error, error_size, EBUSY, "native checkpoint setup is not idle");
    if (!binary_access_within(binary, available))
        return snag_fail(
            error, error_size, EINVAL, "native access does not match captured history");
    struct snag_buf staged = {.max = SIZE_MAX};
    struct snag_binary_checkpoint_index pinned;
    unsigned char root[32];
    int rc = snag_binary_checkpoint_index_copy(&staged, available);
    if (!rc) rc = snag_binary_index_tree_root(&available->tree, root);
    if (!rc)
        rc = snag_binary_checkpoint_index_decode(
            staged.data, staged.len, &binary->identity, &available->boundary, root, &pinned);
    if (!rc && !session->snapshot_read_only)
        rc = snag_binary_io_checkpoint_setup(binary->io, directory, generations, sequences);
    if (rc < 0) {
        int code = errno;
        snag_buf_free(&staged);
        return snag_fail(error, error_size, code, "cannot install native checkpoint custody");
    }
    binary->access = staged;
    binary->available = pinned;
    binary->checkpoint_configured = true;
    return 0;
}

int
snag_session_binary_snapshot_capture(const struct snag_session *session,
    const struct snag_binary_checkpoint_index *available, struct snag_binary_io_snapshot *snapshot,
    struct snag_binary_index_tree *tree, struct snag_binary_checkpoint_sources *sources,
    char *error, size_t error_size)
{
    if (!session || !snapshot || !tree || !sources)
        return snag_fail(error, error_size, EINVAL, "invalid native snapshot capture");
    const struct snag_binary_session *binary = session->binary;
    if (!binary) return snag_fail(error, error_size, ENOTSUP, "session is not native");
    if (binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native session requires fresh recovery");
    if (!session->on_checkpoint)
        return snag_fail(error, error_size, ENOTSUP, "native provider cache is not captured");
    if (!available) {
        if (!binary->checkpoint_configured)
            return snag_fail(
                error, error_size, ENOTSUP, "native checkpoint custody is not installed");
        available = &binary->available;
    }
    if (!binary_access_within(binary, available)) {
        return snag_fail(
            error, error_size, EINVAL, "native access does not match captured history");
    }
    json_t *context = session->on_checkpoint(session->on_commit_opaque, session);
    if (!context)
        return snag_fail(error, error_size, ENOMEM, "cannot capture native provider cache");
    const json_t *recent = json_object_get(context, "recent");
    const json_t *history = json_object_get(context, "history_sources");
    struct snag_binary_io_snapshot staged = {.identity = binary->identity,
        .boundary = binary->boundary,
        .core = {.max = SIZE_MAX},
        .provider = {.max = SIZE_MAX},
        .access = {.max = SIZE_MAX},
        .core_version = session->goal_work_enabled ? SNAG_BINARY_CORE_GOAL_WORK_VERSION :
            session->fork ? SNAG_BINARY_CORE_VERSION : SNAG_BINARY_CORE_BASE_VERSION,
        .provider_version = 1u};
    struct snag_binary_checkpoint_sources origins = {0};
    int rc = -1;
    if (!json_is_array(recent) || !json_is_array(history) ||
        session->next_seq != binary->boundary.next_seq) {
        snag_fail(
            error, error_size, EINVAL, "native provider seam is not available at the frontier");
        goto done;
    }
    if (snag_binary_checkpoint_sources_clone(&origins, &binary->sources) < 0 ||
        snag_binary_checkpoint_core_encode_version(
            &staged.core, &origins, session, staged.core_version) < 0 ||
        snag_binary_checkpoint_provider_encode(&staged.provider, session, recent, history) < 0) {
        snag_fail(error, error_size, errno, "cannot freeze native checkpoint sections");
        goto done;
    }
    staged.selection = calloc(1u, sizeof(*staged.selection));
    if (!staged.selection) {
        snag_fail(error, error_size, errno, "cannot allocate native checkpoint selection");
        goto done;
    }
    staged.selection->available.max = SIZE_MAX;
    staged.selection->available_boundary = available->boundary;
    staged.selection->frontier = binary->tree;
    if (snag_binary_checkpoint_index_copy(&staged.selection->available, available) < 0 ||
        snag_binary_index_tree_root(&available->tree, staged.selection->available_root) < 0 ||
        snag_binary_checkpoint_access_plan_build(&staged.selection->plan, &binary->boundary,
            &origins, session, staged.provider.data, staged.provider.len, NULL, NULL) < 0) {
        snag_fail(error, error_size, errno, "cannot freeze native checkpoint selection");
        goto done;
    }
    snag_binary_io_snapshot_free(snapshot);
    *snapshot = staged;
    staged = (struct snag_binary_io_snapshot){0};
    snag_binary_checkpoint_sources_free(sources);
    *sources = origins;
    origins = (struct snag_binary_checkpoint_sources){0};
    *tree = binary->tree;
    rc = 0;
done:
    json_decref(context);
    snag_binary_io_snapshot_free(&staged);
    snag_binary_checkpoint_sources_free(&origins);
    return rc;
}

static int
binary_voice_reference(struct snag_binary_session *binary, struct snag_binary_record *record)
{
    if (record->kind != SNAG_BINARY_VOICE_TRANSFER_RECORD &&
        record->kind != SNAG_BINARY_VOICE_TRANSFER_ADOPTED)
        return 0;
    struct snag_binary_event event;
    if (snag_binary_event_decode(record, &event) < 0) return -1;
    struct binary_voice_import *proof = &binary->proposed_voice_import;
    char id[SNAG_ID_HEX_LEN + 1u], target[SNAG_ID_HEX_LEN + 1u];
    char session_id[SNAG_ID_HEX_LEN + 1u];
    binary_hex(session_id, binary->identity.id, sizeof(binary->identity.id));
    if (event.kind == SNAG_BINARY_VOICE_TRANSFER_RECORD) {
        const struct snag_binary_voice_archive *archive = &event.data.voice_transfer_record;
        binary_hex(id, archive->id, sizeof(archive->id));
        binary_hex(target, archive->target, sizeof(archive->target));
        if (proof->id[0] && !strcmp(id, proof->id) && !strcmp(target, session_id)) {
            if (proof->copied >= proof->count) return snag_errno(EINVAL);
            ++proof->copied;
        }
        /* Other archive copies are still inert source data, with no import
         * authority and no effect on this operation's accepted record count. */
        return 0;
    }
    struct snag_binary_voice_adopted *value = &event.data.voice_transfer_adopted;
    char source[SNAG_ID_HEX_LEN + 1u], hash[SNAG_SHA256_HEX_LEN + 1u];
    binary_hex(id, value->transfer.id, sizeof(value->transfer.id));
    binary_hex(target, value->transfer.target, sizeof(value->transfer.target));
    binary_hex(source, value->transfer.source, sizeof(value->transfer.source));
    binary_hex(hash, value->begin_sha256, sizeof(value->begin_sha256));
    if (value->native || !proof->id[0] || strcmp(id, proof->id) || strcmp(target, session_id) ||
        strcmp(source, proof->source) || value->transfer.source_as_of != proof->source_as_of ||
        value->transfer.count != proof->count || proof->copied != proof->count ||
        value->begin_seq != proof->begin.next_seq ||
        value->begin_offset != (uint64_t)proof->begin.offset ||
        strcmp(hash, proof->begin.prev_sha256))
        return snag_errno(EINVAL);
    value->native = true;
    value->begin_offset = 0u;
    memset(value->begin_sha256, 0, sizeof(value->begin_sha256));
    struct snag_buf field = {.max = SNAG_MAX_EVENT_LINE};
    if (snag_binary_event_encode(&field, &event) < 0) {
        snag_buf_free(&field);
        return -1;
    }
    snag_buf_free(&binary->proposed.field);
    binary->proposed.field = field;
    record->payload = field.data;
    record->size = field.len;
    *proof = (struct binary_voice_import){0};
    return 0;
}

static int
binary_prepare_candidate(
    struct snag_session *session, const char *type, json_t *data, const uint64_t *active_ms,
    char *error, size_t error_size)
{
    struct snag_binary_session *binary = session->binary;
    struct snag_buf decoded = {.max = SNAG_BINARY_BATCH_MAX};
    const char *stage = "clone";
    binary->candidate = calloc(1u, sizeof(*binary->candidate));
    binary->type = strdup(type);
    binary->data = json_deep_copy(data);
    binary->proposed_voice_import = binary->voice_import;
    if (!binary->candidate || !binary->type || !binary->data ||
        clone_session_state(session, binary->candidate) < 0 ||
        snag_binary_producer_clone(&binary->proposed, &binary->producer) < 0 ||
        snag_binary_checkpoint_sources_clone(&binary->proposed_sources, &binary->sources) < 0)
        goto fail;
    data = binary->data;
    struct snag_session *candidate = binary->candidate;
    candidate->last_time_ms =
        session->next_seq == 1u ? binary->identity.created_ms : snag_time_ms();
    stage = "reducer";
    if (apply_timed_event(candidate, type, data, session->next_seq, true, false, active_ms,
            error, error_size) < 0) goto fail;
    enum snag_binary_kind kind;
    stage = "literal fields";
    if (snag_binary_legacy_encode(&binary->proposed.field, type, data, &kind) < 0) goto fail;
    struct snag_binary_record record = {.kind = (uint16_t)kind,
        .version = snag_binary_event_version(kind),
        .timestamp_ms = candidate->last_time_ms,
        .active_time = active_ms != NULL, .active_ms = active_ms ? *active_ms : 0u,
        .payload = binary->proposed.field.data,
        .size = binary->proposed.field.len};
    stage = "voice import boundary";
    if (binary_voice_reference(binary, &record) < 0) goto fail;
    stage = "result range";
    if (snag_binary_producer_live_result(&binary->proposed, session, &record) < 0) goto fail;
    stage = "working references";
    if (snag_binary_producer_reference(
            &binary->proposed, candidate, session->next_seq, &record, data) < 0)
        goto fail;
    stage = "checkpoint origins";
    if (snag_binary_checkpoint_sources_step(
            &binary->proposed_sources, candidate, &record, session->next_seq, data) < 0)
        goto fail;
    stage = "batch";
    if (snag_binary_batch_encode(&decoded, &binary->boundary, &record, 1u, candidate->turn_count,
            &binary->proposed_boundary) < 0)
        goto fail;
    binary->proposed_tree = binary->tree;
    stage = "frontier";
    if (snag_binary_index_tree_append_batch(NULL, &binary->proposed_tree, &binary->identity,
            &binary->boundary, &binary->proposed_boundary, decoded.data, decoded.len) < 0)
        goto fail;
    stage = "I/O admission";
    if (snag_binary_io_submit(binary->io, &record, 1u, candidate->turn_count) < 0) goto fail;
    binary->io_pending = true;
    snag_buf_free(&decoded);
    return 0;
fail: {
    int code = errno;
    snag_buf_free(&decoded);
    binary_discard_candidate(binary);
    return snag_fail(error, error_size, code, "cannot stage native %s event (%s)", type, stage);
}
}

static int
binary_ack_candidate(
    struct snag_session *session, uint64_t *written_seq, char *error, size_t error_size)
{
    struct snag_binary_session *binary = session->binary;
    bool receipt = binary->receipt_candidate;
    struct snag_binary_io_result result = {0};
    struct snag_buf batch = {0};
    if (binary_take(binary, &result, &batch) < 0) {
        int code = errno;
        binary->retryable = result.retryable;
        ++session->write_failures;
        if (!binary->io_pending && !binary->retryable && !binary->retried) {
            /* The owner's pre-I/O encoding failure consumed no canonical work
             * and returned to idle. Keep that corrected-admission contract. */
            binary_discard_candidate(binary);
        }
        return snag_fail(error, error_size, code, "native write not durably acknowledged");
    }
    struct snag_binary_index_tree next = binary->tree;
    if (result.checkpoint_receipt != receipt ||
        !binary_anchor_equal(&result.durable, &binary->proposed_boundary) ||
        snag_binary_index_tree_append_batch(NULL, &next, &binary->identity, &binary->boundary,
            &result.durable, batch.data, batch.len) < 0) {
        binary->faulted = true;
        snag_buf_free(&batch);
        return snag_fail(
            error, error_size, ESTALE, "native durability ACK violates staged boundary");
    }
    snag_buf_free(&batch);
    uint64_t sequence = session->next_seq;
    struct snag_session *candidate = binary->candidate;
    candidate->committed_start = (int64_t)binary->boundary.end;
    candidate->committed_end = (int64_t)result.durable.end;
    candidate->log_end = (int64_t)result.durable.end;
    candidate->next_seq = result.durable.next_seq;
    binary_hex(candidate->prev_sha256, result.durable.digest, sizeof(result.durable.digest));
    candidate->write_failures = session->write_failures;
    binary->boundary = result.durable;
    binary->tree = next;
    snag_binary_producer_free(&binary->producer);
    binary->producer = binary->proposed;
    snag_binary_checkpoint_sources_free(&binary->sources);
    binary->sources = binary->proposed_sources;
    binary->proposed_sources = (struct snag_binary_checkpoint_sources){0};
    binary->voice_import = binary->proposed_voice_import;
    binary->proposed = (struct snag_binary_producer){0};
    free_session_state(session);
    *session = *candidate;
    free(candidate);
    binary->candidate = NULL;
    binary->receipt_candidate = false;
    binary->retryable = binary->retried = false;
    if (written_seq) *written_seq = sequence;
    char *committed_type = binary->type;
    json_t *committed_data = binary->data;
    binary->type = NULL;
    binary->data = NULL;
    if (!receipt && session->on_commit)
        session->on_commit(
            session->on_commit_opaque, session, sequence, committed_type, committed_data);
    free(committed_type);
    json_decref(committed_data);
    return 0;
}

static int
append_public_projection(struct snag_session *session, uint64_t close_seq,
    unsigned int version, const json_t *projection)
{
    struct snag_binary_session *binary = session->binary;
    if (!binary || session->snapshot_read_only || session->lock_fd < 0 ||
        binary->faulted || binary->candidate || binary->io_pending ||
        session->committed_end != session->log_end || !close_seq ||
        close_seq != session->next_seq - 1u)
        return 1;

    struct snag_buf payload = {.max = SNAG_BINARY_PUBLIC_PROJECTION_BYTES};
    struct snag_buf batch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_anchor after;
    struct snag_binary_index_tree tree = binary->tree;
    int rc = 1;
    if (!projection || snag_json_canonical(projection, &payload) < 0)
        goto done;

    struct snag_binary_record record = {.kind = SNAG_BINARY_PUBLIC_PROJECTION,
        .version = version,
        .flags = SNAG_BINARY_RECORD_OPTIONAL,
        .timestamp_ms = session->last_time_ms, .payload = payload.data, .size = payload.len};
    if (snag_binary_batch_encode(&batch, &binary->boundary, &record, 1u,
            session->turn_count, &after) < 0 ||
        snag_binary_index_tree_append_batch(NULL, &tree, &binary->identity, &binary->boundary,
            &after, batch.data, batch.len) < 0 ||
        snag_binary_io_submit(binary->io, &record, 1u, session->turn_count) < 0)
        goto done;

    binary->io_pending = true;
    struct snag_binary_io_result result = {0};
    rc = binary_take(binary, &result, &batch);
    if (rc < 0 && result.error && !result.retryable) {
        /* Encoding failed before the I/O owner took up the optional write. */
        rc = 1;
        goto done;
    }
    if (rc < 0 && result.retryable && snag_binary_io_retry(binary->io) == 0) {
        /* Reconcile the original bytes at the same slot. A complete matching
         * write is synced in place, and an exact partial write resumes there. */
        binary->io_pending = true;
        rc = binary_take(binary, &result, &batch);
    }
    if (rc < 0 || result.checkpoint_receipt || !binary_anchor_equal(&result.durable, &after)) {
        binary->faulted = true;
        ++session->write_failures;
        rc = -1;
        goto done;
    }
    /* A projection changes the canonical frontier, never the reducer's state
     * or the last semantic event's coordinates used by the terminal. */
    binary->boundary = after;
    binary->tree = tree;
    session->next_seq = after.next_seq;
    session->log_end = (int64_t)after.end;
    binary_hex(session->prev_sha256, after.digest, sizeof(after.digest));
done:
    snag_buf_free(&payload);
    snag_buf_free(&batch);
    return rc;
}

int
snag_session_append_public_projection(struct snag_session *session, uint64_t terminal_seq,
    const char *instance, const char *response, const json_t *rows,
    const char *turn, const json_t *input, bool second)
{
    struct snag_binary_session *binary = session->binary;
    if (!binary) return 1;
    json_t *projection = json_pack("{s:s,s:I,s:s,s:s,s:i,s:{s:I,s:I,s:s},s:O}",
        "session", session->id, "created_ms", (json_int_t)binary->identity.created_ms,
        "instance", instance, "response", response, "policy", 1,
        "terminal", "seq", (json_int_t)terminal_seq, "end", (json_int_t)session->log_end,
        "sha256", session->prev_sha256, "rows", rows);
    if (!projection || (input &&
            (json_object_set_new(projection, "turn", json_string(turn)) < 0 ||
                json_object_set(projection, "input", (json_t *)input) < 0))) {
        json_decref(projection);
        return 1;
    }
    unsigned int version = second ? SNAG_BINARY_DIRECT_PROJECTION_VERSION :
        input ? SNAG_BINARY_INITIAL_PROJECTION_VERSION : SNAG_BINARY_PUBLIC_PROJECTION_VERSION;
    int rc = append_public_projection(session, terminal_seq, version, projection);
    json_decref(projection);
    return rc;
}

int
snag_session_append_public_turn(struct snag_session *session, uint64_t close_seq,
    const char *instance, json_t *turn)
{
    struct snag_binary_session *binary = session->binary;
    if (!binary) return 1;

    json_t *close = json_pack("{s:I,s:I,s:s}", "seq", (json_int_t)close_seq,
        "end", (json_int_t)session->log_end, "sha256", session->prev_sha256);
    int rc = 1;
    if (close && json_object_set(turn, "close", close) == 0 &&
        json_object_set_new(turn, "session", json_string(session->id)) == 0 &&
        json_object_set_new(turn, "created_ms",
            json_integer((json_int_t)binary->identity.created_ms)) == 0 &&
        json_object_set_new(turn, "instance", json_string(instance)) == 0 &&
        json_object_set_new(turn, "policy", json_integer(1)) == 0)
        rc = append_public_projection(
            session, close_seq, SNAG_BINARY_TURN_PROJECTION_VERSION, turn);
    json_decref(close);
    return rc;
}

static int
commit_binary_session(struct snag_session *session, const char *type, json_t *data,
    const uint64_t *active_ms, uint64_t *written_seq, char *error, size_t error_size)
{
    struct snag_binary_session *binary = session->binary;
    if (binary->receipt_candidate)
        return snag_fail(error, error_size, EBUSY, "native receipt still awaits durability");
    if (!type || !data || !strcmp(type, "session_checkpoint")) {
        return snag_fail(
            error, error_size, ENOTSUP, "native event requires its canonical producer");
    }
    if (binary->faulted) {
        return snag_fail(error, error_size, ESTALE, "native session requires fresh recovery");
    }
    if (binary->candidate) {
        if (strcmp(type, binary->type) || !json_equal(data, binary->data)) {
            return snag_fail(
                error, error_size, EBUSY, "native transaction still awaits durability");
        }
        if (!binary->io_pending) {
            if (!binary->retryable || snag_binary_io_retry(binary->io) < 0) {
                return snag_fail(error, error_size, EIO, "native write requires fresh recovery");
            }
            binary->io_pending = true;
            binary->retried = true;
        }
    } else if (binary_prepare_candidate(session, type, data, active_ms, error, error_size) < 0) {
        return -1;
    }
    return binary_ack_candidate(session, written_seq, error, error_size);
}

static int
binary_prepare_checkpoint_receipt(struct snag_session *session, char *error, size_t error_size)
{
    struct snag_binary_session *binary = session->binary;
    const struct snag_binary_publication_result *published = &binary->checkpoint_result;
    struct snag_binary_checkpoint_receipt receipt = {.generation = published->generation,
        .image_size = published->image_size,
        .boundary = published->boundary};
    memcpy(receipt.image_digest, published->image_digest, sizeof(receipt.image_digest));
    struct snag_buf payload = {.max = SIZE_MAX}, decoded = {.max = SIZE_MAX};
    binary->candidate = calloc(1u, sizeof(*binary->candidate));
    if (!binary->candidate || clone_session_state(session, binary->candidate) < 0 ||
        snag_binary_producer_clone(&binary->proposed, &binary->producer) < 0 ||
        snag_binary_checkpoint_sources_clone(&binary->proposed_sources, &binary->sources) < 0 ||
        snag_binary_index_tree_root(&binary->checkpoint_tree, receipt.index_root) < 0 ||
        snag_binary_checkpoint_receipt_encode(&payload, &receipt) < 0)
        goto fail;
    /* The new closure may prune old literals. Seed fresh sources after its ACK. */
    snag_binary_host_source_release(binary->proposed.host);
    binary->proposed.host = NULL;
    struct snag_binary_record record = {.kind = SNAG_BINARY_CHECKPOINT_RECEIPT,
        .version = SNAG_BINARY_CHECKPOINT_RECEIPT_VERSION,
        .flags = SNAG_BINARY_RECORD_OPTIONAL,
        .timestamp_ms = binary->checkpoint_timestamp,
        .payload = payload.data,
        .size = payload.len};
    if (snag_binary_batch_encode(&decoded, &binary->boundary, &record, 1u, session->turn_count,
            &binary->proposed_boundary) < 0)
        goto fail;
    binary->proposed_tree = binary->tree;
    if (snag_binary_index_tree_append_batch(NULL, &binary->proposed_tree, &binary->identity,
            &binary->boundary, &binary->proposed_boundary, decoded.data, decoded.len) < 0)
        goto fail;
    binary->candidate->last_time_ms = record.timestamp_ms;
    binary->candidate->checkpoint_seq = session->next_seq;
    binary->candidate->checkpoint_offset = (int64_t)binary->boundary.end;
    binary->proposed_sources.texts.through = binary->proposed_boundary.next_seq - 1u;
    binary->proposed_voice_import = binary->voice_import;
    if (snag_binary_io_checkpoint_receipt_submit(
            binary->io, receipt.index_root, record.timestamp_ms) < 0)
        goto fail;
    binary->receipt_candidate = true;
    binary->io_pending = true;
    snag_buf_free(&payload);
    snag_buf_free(&decoded);
    return 0;
fail: {
    int code = errno;
    snag_buf_free(&payload);
    snag_buf_free(&decoded);
    binary_discard_candidate(binary);
    return snag_fail(error, error_size, code, "cannot stage native checkpoint receipt");
}
}

static int
checkpoint_binary_session(struct snag_session *session, char *error, size_t error_size)
{
    struct snag_binary_session *binary = session->binary;
    if (binary->faulted)
        return snag_fail(error, error_size, ESTALE, "native session requires fresh recovery");
    if (!binary->checkpoint_configured)
        return snag_fail(error, error_size, ENOTSUP, "native checkpoint custody is not installed");
    if (binary->candidate && !binary->receipt_candidate)
        return snag_fail(error, error_size, EBUSY, "native transaction still awaits durability");
    if (!binary->checkpoint_published) {
        if (binary->checkpoint_failed) {
            if (snag_binary_io_checkpoint_retry(binary->io) < 0)
                return snag_fail(error, error_size, errno, "native publication retry unavailable");
            binary->checkpoint_pending = true;
        } else if (!binary->checkpoint_pending) {
            struct snag_binary_io_snapshot snapshot = {0};
            struct snag_binary_index_tree tree;
            struct snag_binary_checkpoint_sources sources = {0};
            int rc = snag_session_binary_snapshot_capture(
                session, NULL, &snapshot, &tree, &sources, error, error_size);
            if (!rc) {
                rc = snag_binary_io_checkpoint_submit(binary->io, &snapshot);
                if (rc < 0) snag_fail(error, error_size, errno, "cannot submit native checkpoint");
            }
            snag_binary_io_snapshot_free(&snapshot);
            snag_binary_checkpoint_sources_free(&sources);
            if (rc < 0) return -1;
            binary->checkpoint_tree = tree;
            binary->checkpoint_pending = true;
        }
        if (binary_take_checkpoint(binary) < 0) {
            binary->checkpoint_failed = !binary->checkpoint_pending;
            return snag_fail(error, error_size, errno,
                "native checkpoint not published: %s", strerror(errno));
        }
        binary->checkpoint_failed = false;
        binary->checkpoint_published = true;
        binary->checkpoint_timestamp = snag_time_ms();
        unsigned char root[32];
        if (snag_binary_index_tree_root(&binary->checkpoint_tree, root) < 0 ||
            snag_binary_checkpoint_index_decode(binary->checkpoint_access.data,
                binary->checkpoint_access.len, &binary->identity,
                &binary->checkpoint_result.boundary, root, &binary->checkpoint_available) < 0) {
            binary->faulted = true;
            return snag_fail(error, error_size, ESTALE, "native prepared access violates snapshot");
        }
    }
    if (!binary->candidate) {
        if (binary_prepare_checkpoint_receipt(session, error, error_size) < 0) return -1;
    } else if (!binary->io_pending) {
        if (!binary->retryable || snag_binary_io_retry(binary->io) < 0)
            return snag_fail(error, error_size, EIO, "native receipt requires fresh recovery");
        binary->io_pending = true;
        binary->retried = true;
    }
    if (binary_ack_candidate(session, NULL, error, error_size) < 0) return -1;
    /* Prepared bytes and decoded pointers are already owned and checked. This
     * custody move follows the receipt ACK and cannot allocate or perform I/O. */
    snag_buf_free(&binary->access);
    binary->access = binary->checkpoint_access;
    binary->checkpoint_access = (struct snag_buf){0};
    binary->available = binary->checkpoint_available;
    binary->checkpoint_available = (struct snag_binary_checkpoint_index){0};
    binary->checkpoint_published = false;
    return 0;
}

int
snag_session_checkpoint(struct snag_session *session, char *error, size_t error_size)
{
    if (session && session->snapshot_read_only)
        return snag_fail(error, error_size, EROFS, "cannot checkpoint a read-only snapshot");
    if (session && session->binary) return checkpoint_binary_session(session, error, error_size);
    if (!session || session->pending_log || session->log_fd < 0 || session->lock_fd < 0)
        return snag_fail(error, error_size, EINVAL, "session has no durable checkpoint boundary");
    json_t *state = snag_checkpoint_state_encode(session);
    json_t *context = session->on_checkpoint
                          ? session->on_checkpoint(session->on_commit_opaque, session)
                          : json_null();
    if (!state || !context) {
        json_decref(state);
        json_decref(context);
        return snag_fail(error, error_size, ENOMEM, "cannot materialize session checkpoint");
    }
    json_t *data = json_pack("{s:o,s:o,s:i,s:i}", "state", state, "context", context, "snapshot_v",
        session->irc_conversations           ? 3
        : session->voice_history.adopted_seq ? 2
                                             : 1,
        "format", 4);
    if (!data) return snag_fail(error, error_size, ENOMEM, "cannot encode session checkpoint");
    return snag_session_commit(session, "session_checkpoint", data, NULL, error, error_size);
}

static bool
checkpoint_due(const struct snag_session *session)
{
    return !session->context_recovery_seq &&
        session->next_seq - 1u - session->checkpoint_seq >= 128u;
}

bool
snag_session_has_adjacent_checkpoint(const struct snag_session *session)
{
    const struct snag_binary_session *binary = session->binary;
    if (!binary || session->snapshot_read_only || session->pending_log ||
        session->append_rollback_pending || binary->faulted || binary->candidate ||
        binary->io_pending || binary->receipt_candidate || binary->checkpoint_pending ||
        binary->checkpoint_failed || binary->checkpoint_published ||
        session->committed_end <= 0 || session->committed_end != session->checkpoint_offset ||
        session->committed_end >= session->log_end || !session->checkpoint_seq ||
        session->next_seq <= 1u || session->checkpoint_seq != session->next_seq - 1u)
        return false;
    /* Checkpoint metadata moves out of the candidate only on a durable receipt
     * ACK. Check both sides of that receipt against the live writer frontier. */
    const struct snag_binary_anchor *before = &binary->checkpoint_result.boundary;
    const struct snag_binary_anchor *after = &binary->boundary;
    if (before->end != (uint64_t)session->committed_end ||
        before->next_seq != session->checkpoint_seq || after->previous != before->end ||
        after->end != (uint64_t)session->log_end || after->next_seq != session->next_seq)
        return false;
    char digest[65];
    binary_hex(digest, after->digest, sizeof(after->digest));
    return !strcmp(digest, session->prev_sha256);
}

static bool
checkpoint_after_commit(struct snag_session *session)
{
    int64_t start = session->committed_start;
    int64_t end = session->committed_end;
    char ignored[128];
    int rc = snag_session_checkpoint(session, ignored, sizeof(ignored));
    session->committed_start = start;
    session->committed_end = end;
    return rc == 0;
}

bool
snag_session_checkpoint_after_turn(struct snag_session *session)
{
    const struct snag_binary_session *binary = session->binary;
    if (!binary || !binary->checkpoint_configured || !checkpoint_due(session) ||
        session->snapshot_read_only || session->pending_log || session->lock_fd < 0 ||
        session->active_turn || session->response_open || session->pending_input ||
        session->append_rollback_pending || binary->faulted || binary->candidate ||
        binary->io_pending || binary->checkpoint_pending || binary->checkpoint_failed ||
        binary->checkpoint_published)
        return false;
    return checkpoint_after_commit(session);
}

static bool
commit_cursor_changed(const struct snag_session *session,
    const struct snag_journal_cursor *expected)
{
    return expected && (session->log_end != expected->offset ||
        session->next_seq != expected->next_seq ||
        strcmp(session->prev_sha256, expected->prev_sha256));
}

static int
session_commit(struct snag_session *session, const char *type, json_t *data,
    const struct snag_journal_cursor *expected, const uint64_t *active_ms,
    uint64_t *written_seq, char *error, size_t error_size)
{
    if (session->snapshot_read_only) {
        json_decref(data);
        return snag_fail(error, error_size, EROFS, "cannot commit to a read-only snapshot");
    }
    if (session->binary) {
        struct snag_binary_session *binary = session->binary;
        bool maintenance = type && data && binary->checkpoint_configured &&
                           strcmp(type, "session_checkpoint") && !session_closure_event(type);
        if (maintenance && (!binary->candidate || binary->receipt_candidate) &&
            checkpoint_due(session) &&
            snag_session_checkpoint(session, error, error_size) < 0) {
            json_decref(data);
            return -1;
        }
        if (expected && binary->candidate) {
            json_decref(data);
            return snag_fail(error, error_size, EBUSY, "native transaction awaits durability");
        }
        if (commit_cursor_changed(session, expected)) {
            json_decref(data);
            return 1;
        }
        int rc = commit_binary_session(session, type, data, active_ms, written_seq, error,
            error_size);
        if (!rc && maintenance && checkpoint_due(session)) (void)checkpoint_after_commit(session);
        json_decref(data);
        return rc;
    }
    struct snag_session staged = {0};
    int rc = -1;
    bool append_attempted = false;

    if (session->append_rollback_pending) {
        int64_t end = snag_seek(session->log_fd, 0, SEEK_END);
        if (end < session->log_end || end != session->append_rollback_end ||
            snag_truncate(session->log_fd, session->log_end) < 0) {
            snag_errorf(error, error_size, "failed journal append still requires rollback");
            json_decref(data);
            ++session->write_failures;
            return -1;
        }
        session->append_rollback_end = session->log_end;
        if (snag_sync_file(session->log_fd) < 0) {
            snag_errorf(error, error_size, "journal rollback could not be persisted");
            json_decref(data);
            ++session->write_failures;
            return -1;
        }
        session->append_rollback_pending = false;
    }
    if (strcmp(type, "session_checkpoint") && !session_closure_event(type) &&
        !session->pending_log && session->lock_fd >= 0 &&
        checkpoint_due(session) &&
        snag_session_checkpoint(session, error, error_size) < 0) {
        json_decref(data);
        return -1;
    }
    if (commit_cursor_changed(session, expected)) {
        json_decref(data);
        return 1;
    }
    int64_t start = session->log_end;
    if (!data || clone_session_state(session, &staged) < 0) {
        (void)snag_fail(error, error_size, ENOMEM, "cannot stage %s event", type);
    } else if ((staged.last_time_ms = snag_time_ms(),
                   apply_event(&staged, type, data, session->next_seq, true, false, error,
                       error_size)) == 0) {
        /* Append updates the staged metadata too. No live state is adopted
         * until durable append succeeds; descriptors and dir_path are borrowed. */
        append_attempted = true;
        rc = snag_session_append(&staged, type, data, written_seq, error, error_size);
    }
    if (rc < 0) {
        if (append_attempted) ++session->write_failures;
        if (staged.append_rollback_pending) {
            session->append_rollback_pending = true;
            session->append_rollback_end = staged.append_rollback_end;
        }
        free_session_state(&staged);
    } else {
        free_session_state(session);
        *session = staged;
        int64_t end = session->log_end;
        if (session->on_commit)
            session->on_commit(
                session->on_commit_opaque, session, session->next_seq - 1u, type, data);
        /* No retroactive failure after a synced ordinary event. A failed
         * checkpoint prevents the next admission from growing its tail. */
        if (strcmp(type, "session_checkpoint") && !session_closure_event(type) &&
            !session->pending_log && session->lock_fd >= 0 &&
            checkpoint_due(session)) {
            char ignored[128];
            (void)snag_session_checkpoint(session, ignored, sizeof(ignored));
        }
        session->committed_start = start;
        session->committed_end = end;
    }
    json_decref(data);
    return rc;
}

int
snag_session_commit(struct snag_session *session, const char *type, json_t *data,
    uint64_t *written_seq, char *error, size_t error_size)
{
    return session_commit(session, type, data, NULL, NULL, written_seq, error, error_size);
}

int
snag_session_commit_timed(struct snag_session *session, const char *type, json_t *data,
    uint64_t active_ms, uint64_t *written_seq, char *error, size_t error_size)
{
    if (!session->binary || !session->goal_work_enabled || active_ms > INT64_MAX ||
        !snag_string_in(type,
            "response_completed turn_completed turn_completed_silent "
            "turn_interrupted turn_failed")) {
        json_decref(data);
        return snag_fail(error, error_size, EINVAL, "invalid native activity event");
    }
    return session_commit(session, type, data, NULL, &active_ms, written_seq, error, error_size);
}

int
snag_session_commit_input_at(struct snag_session *session, json_t *data,
    const struct snag_journal_cursor *expected, uint64_t *written_seq, char *error,
    size_t error_size)
{
    return session_commit(session, "input_received", data, expected, NULL, written_seq, error,
        error_size);
}

int
snag_session_commit_goal_resume_at(struct snag_session *session, json_t *data,
    const struct snag_journal_cursor *expected, uint64_t *written_seq, char *error,
    size_t error_size)
{
    return session_commit(session, "goal_resumed", data, expected, NULL, written_seq, error,
        error_size);
}

struct goal_work_replay {
    struct snag_goal_work result;
    struct snag_work_totals turn;
    size_t capacity;
    bool goal_turn;
};

static int
add_reported_count(uint64_t *total, uint64_t value)
{
    if (value > UINT64_MAX - *total) return snag_errno(EOVERFLOW);
    *total += value;
    return 0;
}

static int
add_reported_work(struct snag_work_totals *total, const struct snag_work_totals *value)
{
    if (add_reported_count(&total->turns, value->turns) < 0 ||
        add_reported_count(&total->response_starts, value->response_starts) < 0 ||
        add_reported_count(&total->response_completions, value->response_completions) < 0 ||
        add_reported_count(&total->impossible_cache, value->impossible_cache) < 0) {
        return -1;
    }
    for (size_t i = 0u; i < SNAG_WORK_FIELDS; ++i) {
        if (add_reported_count(&total->tokens[i].sum, value->tokens[i].sum) < 0 ||
            add_reported_count(&total->tokens[i].known, value->tokens[i].known) < 0) {
            return -1;
        }
    }
    return 0;
}

static int
report_response_work(struct snag_work_totals *turn, const json_t *data)
{
    struct snag_response_usage usage;
    if (snag_response_usage_from_json(json_object_get(data, "usage"), &usage) < 0) return -1;

    bool impossible = usage.cached_known && usage.input_known &&
        usage.cached_input_tokens > usage.input_tokens;
    struct snag_work_totals report = {.response_completions = 1u, .impossible_cache = impossible,
        .tokens = {
            [SNAG_WORK_INPUT] = {usage.input_tokens, usage.input_known},
            [SNAG_WORK_CACHE] = {impossible ? 0u : usage.cached_input_tokens,
                usage.cached_known && !impossible},
            [SNAG_WORK_OUTPUT] = {usage.output_tokens, usage.output_known},
            [SNAG_WORK_REASONING] = {usage.reasoning_tokens, usage.reasoning_known},
            [SNAG_WORK_TOTAL] = {usage.total_tokens, usage.total_known},
        }};
    if (usage.input_known && usage.cached_known && !impossible) {
        uint64_t uncached = usage.input_tokens - usage.cached_input_tokens;
        report.tokens[SNAG_WORK_UNCACHED_INPUT] = (struct snag_work_measure){uncached, 1u};
        if (usage.output_known) {
            if (add_reported_count(&uncached, usage.output_tokens) < 0) return -1;
            report.tokens[SNAG_WORK_UNCACHED_PLUS_OUTPUT] =
                (struct snag_work_measure){uncached, 1u};
        }
    }
    return add_reported_work(turn, &report);
}

static int
report_goal_started(struct goal_work_replay *replay, const char *id)
{
    struct snag_goal_work *result = &replay->result;
    if (result->goal_count == replay->capacity) {
        size_t capacity = replay->capacity ? replay->capacity * 2u : 8u;
        if (capacity < replay->capacity || capacity > SIZE_MAX / sizeof(*result->goals)) {
            return snag_errno(EOVERFLOW);
        }
        struct snag_goal_work_row *goals = realloc(result->goals, capacity * sizeof(*goals));
        if (!goals) return snag_errno(ENOMEM);
        result->goals = goals;
        replay->capacity = capacity;
    }
    struct snag_goal_work_row *row = &result->goals[result->goal_count++];
    *row = (struct snag_goal_work_row){0};
    strcpy(row->original_id, id);
    strcpy(row->latest_id, id);
    return 0;
}

static int
report_goal_replaced(struct snag_goal_work *work, const char *id, const char *replacement)
{
    for (size_t i = 0u; i < work->goal_count; ++i) {
        if (strcmp(work->goals[i].latest_id, id)) continue;
        strcpy(work->goals[i].latest_id, replacement);
        return 0;
    }
    return snag_errno(ENOTSUP);
}

static int
report_turn_started(struct goal_work_replay *replay, const struct snag_session *state)
{
    replay->turn.turns = 1u;
    replay->goal_turn = state->active_goal;
    if (!replay->goal_turn) return 0;

    /* Post-start status is the set the reducer just counted. Keep membership
     * on the accounting row so moves of its native ID cannot change it. */
    size_t active = 0u, matched = 0u;
    const char *id;
    const json_t *goal;
    json_object_foreach(state->goals, id, goal) {
        if (goal_turn_participant(state, id, goal)) ++active;
    }
    for (size_t i = 0u; i < replay->result.goal_count; ++i) {
        struct snag_goal_work_row *row = &replay->result.goals[i];
        goal = snag_goal_find(state, row->latest_id);
        row->work.open_turn = goal_turn_participant(state, row->latest_id, goal);
        if (row->work.open_turn) ++matched;
    }
    return active && active == matched ? 0 : snag_errno(ENOTSUP);
}

static int
report_turn_work(struct goal_work_replay *replay, bool open)
{
    if (!replay->turn.turns) return 0;
    if (add_reported_work(&replay->result.session, &replay->turn) < 0) return -1;
    replay->result.session.open_turn = open;
    if (replay->goal_turn) {
        for (size_t i = 0u; i < replay->result.goal_count; ++i) {
            struct snag_work_totals *work = &replay->result.goals[i].work;
            if (!work->open_turn) continue;
            if (add_reported_work(work, &replay->turn) < 0) return -1;
            work->open_turn = open;
        }
    }
    replay->turn = (struct snag_work_totals){0};
    return 0;
}

static int
report_work_event(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    struct goal_work_replay *replay = opaque;
    int rc = 0;
    if (!strcmp(type, "goal_started"))
        rc = report_goal_started(replay, snag_json_string(data, "goal_id"));
    else if (!strcmp(type, "goal_replaced"))
        rc = report_goal_replaced(&replay->result, snag_json_string(data, "goal_id"),
            snag_json_string(data, "new_goal_id"));
    else if (!strcmp(type, "session_forked") && json_object_get(data, "goals")) {
        const char *id;
        const json_t *row;
        json_object_foreach(state->goals, id, row) {
            const char *parent = snag_json_string(row, "parent");
            rc = parent && *parent ? report_goal_replaced(&replay->result, parent, id) :
                report_goal_started(replay, id);
            if (rc < 0) break;
        }
    } else if (!strcmp(type, "turn_started"))
        rc = report_turn_started(replay, state);
    else if (!strcmp(type, "response_started"))
        rc = add_reported_count(&replay->turn.response_starts, 1u);
    else if (!strcmp(type, "response_completed"))
        rc = report_response_work(&replay->turn, data);
    else if (replay->turn.turns && !state->active_turn)
        rc = report_turn_work(replay, false);
    if (rc < 0) {
        return snag_fail(error, error_size, errno, "cannot reconstruct reported work at event %llu",
            (unsigned long long)seq);
    }
    return 0;
}

static int
reported_work_cut(const struct snag_session *session, const char *id,
    const struct snag_journal_cursor *cut, snag_file_info *info, char *error, size_t size)
{
    const struct snag_binary_session *binary = session->binary;
    if (session->pending_log)
        return snag_fail(error, size, EBUSY, "session creation is not durable");
    if (!binary || session->snapshot_read_only || session->lock_fd < 0 || session->log_fd < 0) {
        return snag_fail(error, size, ENOTSUP, "reported work requires the native writer");
    }
    if (binary->faulted)
        return snag_fail(error, size, ESTALE, "native writer requires fresh recovery");
    if (binary->candidate || binary->io_pending || binary->checkpoint_pending ||
        binary->checkpoint_failed || binary->checkpoint_published) {
        return snag_fail(error, size, EBUSY, "native write is not acknowledged");
    }
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    binary_hex(digest, binary->boundary.digest, sizeof(binary->boundary.digest));
    if (strcmp(id, session->id) || commit_cursor_changed(session, cut) ||
        binary->boundary.end != (uint64_t)cut->offset ||
        binary->boundary.next_seq != cut->next_seq || strcmp(digest, cut->prev_sha256)) {
        return snag_fail(error, size, ESTALE, "reported work boundary changed");
    }
    if (snag_fstat(session->log_fd, info) < 0 || !S_ISREG(info->st_mode) ||
        info->st_size != cut->offset) {
        return snag_fail(error, size, ESTALE, "reported work requires the acknowledged end");
    }
    return 0;
}

void
snag_goal_work_free(struct snag_goal_work *work)
{
    free(work->goals);
    *work = (struct snag_goal_work){0};
}

int
snag_session_goal_work(struct snag_session *session, const char *session_id,
    const struct snag_journal_cursor *expected, struct snag_goal_work *out,
    char *error, size_t error_size)
{
    if (!session || !session_id || !expected || !out || expected->offset <= 0 ||
        expected->next_seq < 2u || !snag_hex_is_lower(session_id, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(expected->prev_sha256, SNAG_SHA256_HEX_LEN)) {
        return snag_fail(error, error_size, EINVAL, "invalid reported work request");
    }
    char id[SNAG_ID_HEX_LEN + 1u];
    strcpy(id, session_id);
    struct snag_journal_cursor cut = *expected;
    snag_file_info before, after;
    if (reported_work_cut(session, id, &cut, &before, error, error_size) < 0) return -1;

    struct goal_work_replay replay = {0};
    int rc = snag_session_each_event(session, report_work_event, &replay, error, error_size);
    if (rc == 0 && report_turn_work(&replay, true) < 0) {
        rc = snag_fail(error, error_size, errno, "cannot publish reported work for the open turn");
    }
    if (rc == 0) rc = reported_work_cut(session, id, &cut, &after, error, error_size);
    if (rc == 0 && (!snag_file_unchanged(&before, &after) ||
            replay.result.session.turns != session->turn_count ||
            replay.result.session.open_turn != session->active_turn)) {
        rc = snag_fail(error, error_size, ESTALE, "reported work source changed during replay");
    }
    if (rc < 0) {
        int saved = errno;
        snag_goal_work_free(&replay.result);
        return snag_errno(saved);
    }
    *out = replay.result;
    return 0;
}

struct voice_queue_lookup {
    const json_t *source;
    const char *queue_id;
    bool found;
};

static int
voice_queue_find(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    (void)state;
    (void)seq;
    struct voice_queue_lookup *lookup = opaque;
    if (strcmp(type, "future_turn_queued")) return 0;
    const char *id = snag_json_string(data, "queue_id");
    if (!id || strcmp(id, lookup->queue_id)) return 0;
    const json_t *source = json_object_get(data, "voice");
    if (!voice_source_valid(source) ||
        strcmp(snag_json_string(source, "connection_id"),
            snag_json_string(lookup->source, "connection_id")) ||
        strcmp(
            snag_json_string(source, "input_id"), snag_json_string(lookup->source, "input_id"))) {
        snag_errorf(error, size, "Voice input identity conflicts with an existing queued input");
        return -1;
    }
    lookup->found = true;
    return 0;
}

int
snag_session_voice_prompt(const json_t *source, struct snag_buf *prompt, char *error, size_t size)
{
    if (!voice_source_valid(source) || !prompt) {
        return snag_errorf(error, size, "Invalid voice input provenance");
    }
    int rc = snag_buf_printf(prompt,
        "Spoken-source text (ASR or explicitly labelled provider delegation input):\n%s\n\n"
        "Voice-model paraphrase (derived context, not an additional user instruction "
        "or approval):\n%s",
        snag_json_string(source, "transcript"), snag_json_string(source, "request"));
    if (!rc) rc = snag_buf_terminate(prompt);
    if (rc) snag_errorf(error, size, "Voice input exceeds the existing input size");
    return rc;
}

int
snag_session_voice_queue(struct snag_session *session, const json_t *source,
    char id[SNAG_ID_HEX_LEN + 1u], bool *duplicate, char *error, size_t size)
{
    if (!session || !source || !id || !duplicate || !voice_source_valid(source) ||
        voice_queue_id(source, id) < 0) {
        snag_errorf(error, size, "Invalid voice handoff provenance");
        return -1;
    }
    *duplicate = false;
    struct voice_queue_lookup lookup = {source, id, false};
    if (snag_session_each_event(session, voice_queue_find, &lookup, error, size) < 0) return -1;
    if (lookup.found) {
        *duplicate = true;
        return 0;
    }
    struct snag_buf prompt;
    snag_buf_init(&prompt, SNAG_MAX_QUEUED_TEXT);
    int rc = snag_session_voice_prompt(source, &prompt, error, size);
    if (!rc) {
        json_t *event = json_pack("{s:s,s:b,s:s,s:o,s:O}", "queue_id", id, "read_only", 0, "text",
            (char *)prompt.data, "while_turn_id",
            session->active_turn ? json_string(session->active_turn_id) : json_null(), "voice",
            (json_t *)source);
        rc = event ? snag_session_commit(session, "future_turn_queued", event, NULL, error, size)
                   : -1;
    }
    snag_buf_free(&prompt);
    return rc;
}

struct voice_status_lookup {
    const char *request, *status;
    char turn[SNAG_ID_HEX_LEN + 1u];
    char *text;
    bool steering, applied;
};

static int
voice_status_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    (void)state;
    (void)seq;
    (void)error;
    (void)size;
    struct voice_status_lookup *s = opaque;
    const char *queue = snag_json_string(data, "queue_id"),
               *turn = snag_json_string(data, "turn_id");
    if (!strcmp(type, "future_turn_queued") && queue && !strcmp(queue, s->request) &&
        json_object_get(data, "voice"))
        s->status = "queued";
    const char *steering = snag_json_string(data, "steering_id");
    if (!strcmp(type, "steering_added") && steering && !strcmp(steering, s->request)) {
        if (!snag_strcpy(s->turn, sizeof(s->turn), turn)) return -1;
        s->status = "steering_saved";
        s->steering = true;
    }
    if (!s->status) return 0;
    if (s->steering && !strcmp(type, "response_started")) {
        const json_t *ids = json_object_get(data, "steering_ids");
        for (size_t i = 0u; i < json_array_size(ids); ++i) {
            const char *id = json_string_value(json_array_get(ids, i));
            if (id && !strcmp(id, s->request)) {
                if (!snag_strcpy(s->turn, sizeof(s->turn), turn)) return -1;
                s->applied = true;
                s->status = "running";
            }
        }
    }
    if (s->steering && !s->applied) {
        if (snag_string_in(type, "turn_failed turn_interrupted"))
            s->status = "steering_not_delivered";
        return 0;
    }
    if (!strcmp(type, "future_turn_cancelled")) {
        const json_t *ids = json_object_get(data, "queue_ids");
        if (!json_is_array(ids))
            return snag_errorf(error, size, "Invalid voice queue cancellation");
        for (size_t i = 0u; i < json_array_size(ids); ++i) {
            const char *id = json_string_value(json_array_get(ids, i));
            if (!id || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN))
                return snag_errorf(error, size, "Invalid voice queue cancellation identity");
            if (!strcmp(id, s->request)) s->status = "cancelled";
        }
    } else if (!strcmp(type, "turn_started") && queue && !strcmp(queue, s->request)) {
        if (!snag_strcpy(s->turn, sizeof(s->turn), turn)) return -1;
        s->status = "running";
    } else if (turn && s->turn[0] && !strcmp(turn, s->turn)) {
        if (!strcmp(type, "response_completed")) {
            const json_t *items = json_object_get(data, "items");
            for (size_t i = 0; i < json_array_size(items); ++i) {
                const json_t *item = json_array_get(items, i);
                const char *kind = snag_json_string(item, "kind"),
                           *text = snag_json_string(item, "text");
                if (!kind || (strcmp(kind, "assistant") && strcmp(kind, "refusal")) || !text)
                    continue;
                if (s->steering && !strcmp(kind, "assistant") &&
                    !snag_string_in(snag_json_string(item, "phase"), "final_answer")) continue;
                if (strlen(text) >= SNAG_MAX_QUEUED_TEXT)
                    text = "Coding result exceeds the voice message limit; inspect the coding "
                           "session.";
                char *copy = snag_strdup_checked(text, SNAG_MAX_QUEUED_TEXT);
                if (!copy) return -1;
                free(s->text);
                s->text = copy;
            }
        } else if (!strcmp(type, "turn_completed"))
            s->status = "completed";
        else if (!strcmp(type, "turn_completed_silent"))
            s->status = "completed_silent";
        else if (!strcmp(type, "turn_interrupted"))
            s->status = "interrupted";
        else if (!strcmp(type, "turn_failed"))
            s->status = "failed";
    }
    return 0;
}

static json_t *
voice_status_result(const struct voice_status_lookup *s)
{
    const char *text = "Coding request is queued.";
    if (!strcmp(s->status, "steering_saved"))
        text = "Steering is saved and waiting for the working model.";
    else if (!strcmp(s->status, "steering_not_delivered"))
        text = "The working turn ended before this steering entered a model request.";
    else if (!strcmp(s->status, "running"))
        text = "Coding turn is running under the existing session owner.";
    else if (!strcmp(s->status, "cancelled"))
        text = "Coding request cancelled before execution.";
    else if (!strcmp(s->status, "interrupted"))
        text = "Coding turn interrupted by the existing session controls.";
    else if (!strcmp(s->status, "failed"))
        text = "Coding turn failed. Inspect the coding session for the error.";
    else if (!strcmp(s->status, "completed_silent"))
        text = "Coding turn completed without a spoken result.";
    else if (!strcmp(s->status, "completed"))
        text = s->text ? s->text : "Coding turn completed.";
    return json_pack("{s:s,s:s,s:s}", "status", s->status, "turn_id", s->turn, "text", text);
}

int
snag_session_voice_status(
    struct snag_session *session, const char *request, json_t **result, char *error, size_t size)
{
    if (!session || !request || !result || !snag_hex_is_lower(request, SNAG_ID_HEX_LEN)) return -1;
    *result = NULL;
    struct voice_status_lookup s = {.request = request};
    int rc = snag_session_each_event(session, voice_status_event, &s, error, size);
    if (!rc && !s.status)
        rc = snag_errorf(error, size, "Voice handoff is not in the session journal");
    if (!rc && !(*result = voice_status_result(&s))) rc = -1;
    free(s.text);
    return rc;
}

struct snag_voice_projection {
    struct snag_journal_cursor cursor;
    struct snag_voice_history_root root;
    char session_id[SNAG_ID_HEX_LEN + 1u];
    char *transcript[2];
    uint64_t transcript_seq[2];
    char transcript_origin[2][SNAG_ID_HEX_LEN + 1u];
    uint64_t transcript_origin_seq[2];
    char queue[SNAG_ID_HEX_LEN + 1u];
    struct voice_status_lookup handoff;
};

static void
voice_projection_free(struct snag_voice_projection *s)
{
    if (!s) return;
    free(s->transcript[0]);
    free(s->transcript[1]);
    free(s->handoff.text);
    free(s);
}

/* Three 8 KiB excerpts leave room for escaped JSON inside a realtime text
 * message and live history within 256 KiB. This bounds a snapshot, not storage. */
static char *
voice_excerpt(const char *text)
{
    if (!text) return NULL;
    const size_t limit = SNAG_MAX_QUEUED_TEXT / 32u;
    size_t len = strlen(text);
    if (len < limit) return snag_strdup_checked(text, limit);
    size_t end = limit - 32u;
    while (end && ((unsigned char)text[end] & 0xc0u) == 0x80u) --end;
    char *out = malloc(end + 32u);
    if (!out) return NULL;
    memcpy(out, text, end);
    strcpy(out + end, SNAG_VOICE_EXCERPT_SUFFIX);
    return out;
}

static int
voice_context_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    struct snag_voice_projection *s = opaque;
    const char *origin = s->session_id;
    uint64_t origin_seq = seq;
    if (s->root.adopted_seq && seq < s->root.adopted_seq) {
        const char *id = snag_json_string(data, "transfer_id");
        const char *source_type = snag_json_string(data, "source_type");
        if (strcmp(type, "voice_transfer_record") || !id || !source_type ||
            strcmp(id, s->root.transfer_id) || strcmp(source_type, "voice_event"))
            return 0;
        origin = snag_json_string(data, "source_session_id");
        if (snag_json_integer_u64(data, "source_seq", &origin_seq) < 0) return -1;
        data = json_object_get(data, "data");
        const char *kind = snag_json_string(json_object_get(data, "event"), "type");
        if (!kind || strcmp(kind, "voice_transcript")) return 0;
        type = "voice_event";
    }
    if (!strcmp(type, "future_turn_queued") && json_object_get(data, "voice")) {
        const char *queue = snag_json_string(data, "queue_id");
        if (!queue || !snag_hex_is_lower(queue, SNAG_ID_HEX_LEN) ||
            !snag_strcpy(s->queue, sizeof(s->queue), queue))
            return snag_errorf(error, size, "Invalid voice queue identity");
        free(s->handoff.text);
        memset(&s->handoff, 0, sizeof(s->handoff));
        s->handoff.request = s->queue;
    } else if (!strcmp(type, "voice_event")) {
        const json_t *event = json_object_get(data, "event");
        const char *kind = snag_json_string(event, "type");
        const char *speaker = snag_json_string(event, "speaker");
        const char *text = snag_json_string(event, "text");
        if (kind && !strcmp(kind, "voice_transcript") &&
            snag_string_in(speaker, "user assistant") && text) {
            unsigned int who = !strcmp(speaker, "assistant");
            char *copy = voice_excerpt(text);
            if (!copy) return -1;
            free(s->transcript[who]);
            s->transcript[who] = copy;
            s->transcript_seq[who] = seq;
            if (!snag_strcpy(s->transcript_origin[who], sizeof(s->transcript_origin[who]), origin))
                return -1;
            s->transcript_origin_seq[who] = origin_seq;
        }
    }
    return s->queue[0] ? voice_status_event(&s->handoff, state, seq, type, data, error, size) : 0;
}

static int
native_voice_context(struct snag_session *session, struct snag_voice_projection *projection,
    char *error, size_t size)
{
    uint64_t first = 0u;
    if (!projection->cursor.next_seq) {
        first = projection->root.adopted_seq ? projection->root.begin.next_seq : 1u;
        if (!first) return snag_fail(error, size, EINVAL, "invalid native voice history root");
    }
    return native_history_forward(session, &projection->cursor, first, SNAG_JOURNAL_PAGE_BYTES,
        voice_context_event, projection, error, size);
}

int
snag_session_voice_context(struct snag_session *session, json_t **result, char *error, size_t size)
{
    if (!session || !result) return -1;
    *result = NULL;
    if (session->voice_projection &&
        session->voice_projection->root.adopted_seq != session->voice_history.adopted_seq) {
        voice_projection_free(session->voice_projection);
        session->voice_projection = NULL;
    }
    if (!session->voice_projection &&
        !(session->voice_projection = calloc(1u, sizeof(*session->voice_projection))))
        return -1;
    struct snag_voice_projection *s = session->voice_projection;
    memcpy(s->session_id, session->id, sizeof(s->session_id));
    s->root = session->voice_history;
    int rc;
    if (session->binary)
        rc = native_voice_context(session, s, error, size);
    else {
        if (s->cursor.next_seq < s->root.begin.next_seq) s->cursor = s->root.begin;
        rc = snag_session_each_event_forward(
            session, &s->cursor, SNAG_JOURNAL_PAGE_BYTES, voice_context_event, s, error, size);
    }
    if (rc < 0) {
        /* A failed callback may have partially updated the current record's view.
         * Rebuild on retry; never publish it or alter the authoritative session. */
        voice_projection_free(s);
        session->voice_projection = NULL;
        return -1;
    }
    json_t *handoff = s->handoff.status ? voice_status_result(&s->handoff) : NULL;
    if (s->handoff.status && !handoff) return -1;
    if (handoff) {
        char *text = voice_excerpt(snag_json_string(handoff, "text"));
        if (!text || json_object_set_new(handoff, "text", json_string(text)) < 0 ||
            json_object_set_new(handoff, "queue_id", json_string(s->queue)) < 0)
            rc = -1;
        free(text);
    }
    if (!rc) {
        uint64_t next = s->cursor.next_seq;
        *result = json_pack("{s:s,s:s,s:s,s:i,s:s,s:s,s:O,s:I,s:I,s:b,s:I,s:I,s:s,s:I,s:s,s:I}",
            "kind", "session_context", "session_id", session->id, "active_turn_id",
            session->active_turn ? session->active_turn_id : "", "queued_inputs",
            (int)session->pending_queue_count, "recent_asr",
            s->transcript[0] ? s->transcript[0] : "", "recent_generated_reply",
            s->transcript[1] ? s->transcript[1] : "", "latest_voice_handoff",
            handoff ? handoff : json_null(), "state_as_of_seq",
            (json_int_t)(session->next_seq - 1u), "history_as_of_seq", (json_int_t)(next - 1u),
            "history_complete", next == session->next_seq, "recent_asr_seq",
            (json_int_t)s->transcript_seq[0], "recent_generated_reply_seq",
            (json_int_t)s->transcript_seq[1], "recent_asr_origin_session_id",
            s->transcript_origin[0], "recent_asr_origin_seq",
            (json_int_t)s->transcript_origin_seq[0], "recent_generated_reply_origin_session_id",
            s->transcript_origin[1], "recent_generated_reply_origin_seq",
            (json_int_t)s->transcript_origin_seq[1]);
        if (!*result) rc = -1;
    }
    if (!rc) {
        char *task = voice_excerpt(
            session->active_turn && session->active_prompt ? session->active_prompt : "");
        json_t *operations = json_array();
        if (!task || !operations) rc = -1;
        for (size_t i = 0; !rc && i < session->pending_call_count; ++i) {
            const struct snag_pending_call *call = &session->pending_calls[i];
            if (call->finished) continue;
            if (json_array_append_new(
                    operations, json_pack("{s:s,s:s,s:b}", "tool", call->tool_name, "command",
                                    call->command, "started", call->started)) < 0)
                rc = -1;
        }
        if (!rc && (json_object_set_new(*result, "active_task", json_string(task)) < 0 ||
                       json_object_set(*result, "operations", operations) < 0 ||
                       json_object_set_new(*result, "pending_steering",
                           json_integer((json_int_t)session->pending_steering_count)) < 0 ||
                       json_object_set_new(*result, "steering_deferred",
                           json_boolean(session->steering_deferred)) < 0 ||
                       json_object_set_new(*result, "cancellation_requested",
                           json_boolean(session->cancel_requested)) < 0 ||
                       json_object_set_new(*result, "provider_responding",
                           json_boolean(session->response_open)) < 0))
            rc = -1;
        free(task);
        json_decref(operations);
    }
    json_decref(handoff);
    if (rc < 0) {
        json_decref(*result);
        *result = NULL;
    }
    return rc;
}

char *
snag_cwd_resolve(const char *cwd, const char *label, char *error, size_t error_size)
{
    char *resolved = snag_realpath(cwd);
    snag_file_info st;

    if (!resolved) {
        if (label)
            snag_errorf(
                error, error_size, "cannot resolve %s cwd %s: %s", label, cwd, strerror(errno));
        else
            snag_errorf(error, error_size, "cannot resolve cwd %s: %s", cwd, strerror(errno));
        return NULL;
    }
    if (!snag_text_valid(resolved, 0u, SNAG_PATH_MAX_BYTES) || snag_stat(resolved, &st) < 0 ||
        !S_ISDIR(st.st_mode)) {
        if (label)
            snag_errorf(error, error_size, "%s cwd must be an existing UTF-8 directory", label);
        else
            snag_errorf(error, error_size, "cwd must be an existing UTF-8 directory");
        free(resolved);
        errno = EINVAL;
        return NULL;
    }
    return resolved;
}

static int
session_prepare_id(struct snag_session *session, const char *id, const char *cwd,
    const char *provider, const char *model, const char *effort, const json_t *fork,
    char *error, size_t error_size)
{
    char *resolved = snag_cwd_resolve(cwd, NULL, error, error_size);
    int rc = -1;

    if (!resolved) return -1;
    if (!snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
        (fork && !snag_session_fork_valid(fork, id))) goto invalid;
    memcpy(session->id, id, SNAG_ID_HEX_LEN + 1u);
    session->pending_log = calloc(1u, sizeof(*session->pending_log));
    if (!session->pending_log) goto out;
    snag_buf_init(session->pending_log, SNAG_PENDING_LOG_MAX);
    rc = snag_session_commit(session, "session_created",
        json_pack("{s:s,s:s,s:s,s:i,s:s,s:s}", "default_effort", effort, "default_model", model,
            "default_provider", provider, "format", 4, "protocol", "responses", "cwd", resolved),
        NULL, error, error_size);
    if (!rc && fork)
        rc = snag_session_commit(session, "session_forked", json_deep_copy((json_t *)fork),
            NULL, error, error_size);
    goto out;
invalid:
    (void)snag_fail(error, error_size, EINVAL, "invalid prepared fork session");
out:
    free(resolved);
    return rc;
}

int
snag_session_prepare(struct snag_session *session, const char *cwd, const char *provider,
    const char *model, const char *effort, char *error, size_t error_size)
{
    char id[SNAG_ID_HEX_LEN + 1u];
    if (snag_random_id(id) < 0)
        return snag_errorf(error, error_size, "cryptographic session id generation failed");
    return session_prepare_id(session, id, cwd, provider, model, effort, NULL,
        error, error_size);
}

int
snag_session_prepare_fork(struct snag_session *session, const char *id, const char *cwd,
    const char *provider, const char *model, const char *effort, const json_t *fork,
    char *error, size_t error_size)
{
    return session_prepare_id(session, id, cwd, provider, model, effort, fork,
        error, error_size);
}

int
snag_session_persist(
    struct snag_store *store, struct snag_session *session, char *error, size_t error_size)
{
    if (!session->pending_log) return 0;
    return snag_store_persist_binary_session(store, session, error, error_size);
}

int
snag_session_create(struct snag_store *store, struct snag_session *session, const char *cwd,
    const char *provider, const char *model, const char *effort, char *error, size_t error_size)
{
    if (snag_session_prepare(session, cwd, provider, model, effort, error, error_size) < 0)
        return -1;
    return snag_session_persist(store, session, error, error_size);
}

struct media_lookup {
    const char *id;
    json_t *found;
    int (*pump)(void *, unsigned int);
    void *opaque;
};

static int
find_asset_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct media_lookup *lookup = opaque;
    (void)state;
    (void)seq;
    if (lookup->pump && lookup->pump(lookup->opaque, 0u)) {
        snag_errorf(error, error_size, "Asset lookup interrupted");
        return -1;
    }
    if (lookup->found) return 0;
    /* Only accepted input/result content is authority for a retained reference.
     * Never treat model tool arguments or arbitrary JSON in a log as assets. */
    const json_t *content = NULL;
    if (!strcmp(type, "tool_finished"))
        content = json_object_get(json_object_get(data, "result"), "content");
    else if (!strcmp(type, "input_received") || !strcmp(type, "turn_started") ||
             !strcmp(type, "steering_added") || !strcmp(type, "future_turn_queued"))
        content = json_object_get(data, "content");
    for (size_t i = 0; i < json_array_size(content); ++i) {
        json_t *part = json_array_get(content, i);
        const char *keys[] = {"asset", "source"};
        for (size_t j = 0; j < 2u; ++j) {
            json_t *asset = json_object_get(part, keys[j]);
            if (snag_media_valid(asset) && !strcmp(snag_json_string(asset, "id"), lookup->id)) {
                lookup->found = json_incref(asset);
                return 0;
            }
        }
    }
    return 0;
}

int
snag_session_media(struct snag_session *session, const char *path, const char *mime,
    int (*pump)(void *, unsigned int), void *opaque, json_t **asset, char **retained_path,
    char *error, size_t error_size)
{
    *asset = NULL;
    *retained_path = NULL;
    if (!path || !*path) return -1;
    if (!strncmp(path, "asset:", 6u)) {
        struct media_lookup lookup = {.id = path + 6u, .pump = pump, .opaque = opaque};
        if (!snag_hex_is_lower(lookup.id, SNAG_ID_HEX_LEN) ||
            snag_session_each_event(session, find_asset_event, &lookup, error, error_size) < 0) {
            json_decref(lookup.found);
            return -1;
        }
        if (!lookup.found) {
            snag_errorf(error, error_size, "No accepted asset with that ID in this session");
            return -1;
        }
        *asset = lookup.found;
    } else if (snag_media_snapshot(session->dir_fd, session->cwd, path, mime, SNAG_MEDIA_FILE_MAX,
                   pump, opaque, asset, error, error_size) < 0)
        return -1;
    if (snag_media_verify(session->dir_fd, *asset, pump, opaque, error, error_size) < 0) {
        if (strncmp(path, "asset:", 6u)) (void)snag_media_discard(session->dir_fd, *asset);
        json_decref(*asset);
        *asset = NULL;
        return -1;
    }
    char *dir = snag_path_join(session->dir_path, "media");
    if (dir) *retained_path = snag_path_join(dir, snag_json_string(*asset, "id"));
    free(dir);
    if (!*retained_path) {
        if (strncmp(path, "asset:", 6u)) (void)snag_media_discard(session->dir_fd, *asset);
        json_decref(*asset);
        *asset = NULL;
        return -1;
    }
    return 0;
}
