/* SPDX-License-Identifier: GPL-2.0-only */
#define _DEFAULT_SOURCE 1
#include "checked_json.h"
#include "store.h"
#include "store_binary_legacy.h"
#include "store_binary_replay.h"
#include "store_internal.h"
#include "fixture_store_history.h"
#include "fixture_store_legacy.h"

#include "media.h"
#include "fs.h"
#include "instructions.h"
#include "irc.h"
#include "snajpagent.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#if defined(__linux__) && defined(__x86_64__)
#include <sys/syscall.h>
static size_t private_fstat_count;
static bool catalog_read_watch;
static dev_t catalog_read_device;
static ino_t catalog_read_inode;
static off_t catalog_read_marker;
static size_t catalog_marker_reads;
static bool storage_read_watch;
static uint64_t storage_read_calls, storage_read_bytes;
static void (*catalog_after_stat)(int, const struct stat *);
static struct stat recovery_index_target;
static int recovery_index_failure;

void
fixture_recovery_index_failure(int fd, int failure)
{
    if (failure) assert(syscall(SYS_fstat, fd, &recovery_index_target) == 0);
    recovery_index_failure = failure;
}

static bool
recovery_index_matches(int fd)
{
    struct stat status;
    return recovery_index_failure && syscall(SYS_fstat, fd, &status) == 0 &&
        status.st_dev == recovery_index_target.st_dev &&
        status.st_ino == recovery_index_target.st_ino;
}

ssize_t
write(int fd, const void *bytes, size_t count)
{
    if (recovery_index_matches(fd) && recovery_index_failure <= 2) {
        if (recovery_index_failure == 1 && count > 1u) {
            recovery_index_failure = 2;
            return syscall(SYS_write, fd, bytes, 1u);
        }
        return snag_errno(EIO);
    }
    return syscall(SYS_write, fd, bytes, count);
}

int
fsync(int fd)
{
    if (recovery_index_matches(fd) && recovery_index_failure == 3) return snag_errno(EIO);
    return (int)syscall(SYS_fsync, fd);
}

/* Count actual metadata transfers, including the privacy helper's libc call. */
int
fstat(int fd, struct stat *info)
{
    ++private_fstat_count;
    int rc = (int)syscall(SYS_fstat, fd, info);
    if (!rc && catalog_after_stat) catalog_after_stat(fd, info);
    return rc;
}

ssize_t
pread(int fd, void *buffer, size_t size, off_t offset)
{
    ssize_t count = syscall(SYS_pread64, fd, buffer, size, offset);
    if (storage_read_watch) {
        ++storage_read_calls;
        if (count > 0) storage_read_bytes += (uint64_t)count;
    }
    if (catalog_read_watch && count > 0 && offset >= 0 && offset <= catalog_read_marker &&
        catalog_read_marker - offset < count) {
        struct stat info;
        assert(syscall(SYS_fstat, fd, &info) == 0);
        if (info.st_dev == catalog_read_device && info.st_ino == catalog_read_inode)
            ++catalog_marker_reads;
    }
    return count;
}
#endif

#ifndef _WIN32
static void
test_private_fd_observation(struct snag_store *store)
{
    char error[256];
    int fd = snag_create_private_at(store->root_fd, "private-check", true);
    assert(fd >= 0);
    for (unsigned int refused = 0u; refused < 2u; ++refused) {
        assert(fchmod(fd, refused ? 0644 : 0600) == 0);
#if defined(__linux__) && defined(__x86_64__)
        private_fstat_count = 0u;
#endif
        int rc = snag_store_verify_private_fd(fd, false, "test file", error, sizeof(error));
        assert(refused ? rc < 0 && errno == EACCES : rc == 0);
#if defined(__linux__) && defined(__x86_64__)
        assert(private_fstat_count == 1u);
#endif
    }
    assert(close(fd) == 0);
    assert(snag_unlink_at(store->root_fd, "private-check", false) == 0);
}
#endif

void test_resume_preferences(struct snag_store *store, const char *cwd);

static void append_import_fixture(struct snag_session *, const char *, json_t *, bool);
static bool cancel_history_read(void *);

static void
assert_session_lock_retained(const struct snag_session *session, const char *stage)
{
#ifndef _WIN32
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) _exit(snag_lock_file(session->lock_fd, false) < 0 && errno == EAGAIN ? 0 : 1);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        fprintf(stderr, "session lock lost %s\n", stage);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
#else
    (void)session;
    (void)stage;
#endif
}

static void
commit_event(struct snag_session *session, const char *type, json_t *data)
{
    char error[256] = {0};
    int rc = snag_session_commit(session, type, data, NULL, error, sizeof(error));
    if (rc != 0) fprintf(stderr, "%s: %s\n", type, error);
    assert(rc == 0);
}

void fixture_history_response(struct snag_session *session);

static int
seed_history_helper(const char *dotdir, const char *cwd, bool append)
{
    struct snag_store store;
    struct snag_session session;
    struct snag_instruction_set instructions = {0};
    char error[256] = "";
    snag_store_init(&store);
    snag_session_init(&session);
    assert(!snag_store_open(&store, dotdir, error, sizeof(error)));
    if (append) {
        assert(!snag_session_open(&store, &session, cwd, error, sizeof(error)));
        commit_event(&session, "retry_auto_changed",
            checked_json(json_pack("{s:s}", "value", "off")));
        goto out;
    }
    assert(!snag_session_create(&store, &session, cwd, "default", "fixture", "default",
        error, sizeof(error)));
    char text[20001];
    for (unsigned int i = 0u; i < 16u; ++i) {
        int head = snprintf(text, sizeof(text), "fixture %u credential-marker ", i);
        assert(head > 0 && (size_t)head < sizeof(text));
        memset(text + head, '<', sizeof(text) - (size_t)head - 1u);
        text[sizeof(text) - 1u] = '\0';
        commit_event(&session, "input_received",
            checked_json(json_pack("{s:s,s:s,s:s,s:s,s:b,s:I,s:o}",
                "text", text, "provider", "default", "model", "fixture", "effort", "default",
                "read_only", 0, "received_at_ms", (json_int_t)1700000000000,
                "instructions", snag_instructions_metadata_json(&instructions))));
        commit_event(&session, "input_cancelled", checked_json(json_object()));
    }
    fixture_history_response(&session);
    for (unsigned int i = 0u; i < 100u; ++i) {
        commit_event(&session, "retry_auto_changed",
            checked_json(json_pack("{s:s}", "value", "on")));
    }
out:
    assert(puts(session.id) >= 0);
    snag_session_close(&session);
    snag_store_close(&store);
    return 0;
}

struct listed_session {
    const char *prefix;
    struct snag_buf *text;
    size_t rows;
    bool found;
    bool header;
};

static int
find_listed_session(void *opaque, const char *text, size_t len)
{
    struct listed_session *seen = opaque;
    size_t prefix = strlen(seen->prefix);
    ++seen->rows;
    for (size_t i = 0u; i + 8u <= len; ++i) {
        if (!memcmp(text + i, "\tSTATUS\t", 8u)) seen->header = true;
    }
    if (len > prefix && text[prefix] == '\t' && !memcmp(text, seen->prefix, prefix))
        seen->found = true;
    return seen->text ? snag_buf_append(seen->text, text, len) : 0;
}

static int
matches_to_buf(void *opaque, const char *text, size_t len)
{
    return snag_buf_append(opaque, text, len);
}

static int
matches_fail(void *opaque, const char *text, size_t len)
{
    (void)opaque;
    (void)text;
    (void)len;
    errno = EPIPE;
    return -1;
}

static void
test_session_location(struct snag_store *store, const struct snag_session *owned)
{
    static const char ids[][SNAG_ID_HEX_LEN + 1u] = {"abcdefab111111111111111111111111",
        "abcdefab222222222222222222222222", "abcdefab333333333333333333333333"};
    static const char trash[] = "abcdefab444444444444444444444444.11111111111111111111111111111111";
    struct snag_buf matches = {.max = 1024u};
    struct snag_session target;
    char error[256];

    /* Locating our own session must not open/close another lock descriptor. */
    snag_session_init(&target);
    assert_session_lock_retained(owned, "before target lookup");
    assert(snag_session_locate(
               store, &target, owned->id, matches_to_buf, &matches, error, sizeof(error)) == 0);
    assert(!strcmp(target.id, owned->id) && !strcmp(target.dir_path, owned->dir_path));
    assert(target.dir_fd >= 0 && target.lock_fd == -1 && target.log_fd == -1);
    assert(matches.len == 0u);
    assert(snag_session_locate(store, &target, owned->id, NULL, NULL, error, sizeof(error)) < 0 &&
           errno == EINVAL);
    snag_session_close(&target);
    assert_session_lock_retained(owned, "after target lookup");

    /* No event/lock files are needed for location; it is not proof of liveness. */
    for (size_t i = 0u; i < (sizeof(ids) / sizeof(ids[0])); ++i) {
        assert(mkdirat(store->sessions_fd, ids[i], 0700) == 0);
    }
    assert(mkdirat(store->trash_fd, trash, 0700) == 0);
    snag_session_init(&target);
    assert(snag_session_locate(
               store, &target, "abcdefab", matches_to_buf, &matches, error, sizeof(error)) < 0 &&
           errno == EEXIST);
    assert(matches.len == (sizeof(ids) / sizeof(ids[0])) * (SNAG_ID_HEX_LEN + 1u));
    for (size_t i = 0u; i < (sizeof(ids) / sizeof(ids[0])); ++i) {
        assert(strstr((char *)matches.data, ids[i]));
    }
    assert(target.dir_fd == -1 && target.dir_path == NULL);
    assert(snag_session_locate(
               store, &target, "abcdefab", matches_fail, NULL, error, sizeof(error)) < 0 &&
           errno == EPIPE);
    assert(snag_session_locate(store, &target, "abcdefab4", NULL, NULL, error, sizeof(error)) < 0 &&
           errno == ENOENT);
    assert(snag_session_locate(store, &target, "abcdefa", NULL, NULL, error, sizeof(error)) < 0 &&
           errno == EEXIST);
    static const char *invalid[] = {
        NULL, "", "ABCDEFAB", "../abcdefab", "abcdefab1111111111111111111111111"};
    for (size_t i = 0u; i < (sizeof(invalid) / sizeof(invalid[0])); ++i) {
        assert(
            snag_session_locate(store, &target, invalid[i], NULL, NULL, error, sizeof(error)) < 0 &&
            errno == EINVAL);
    }
    assert(snag_session_locate(store, &target, "abcdefab1", NULL, NULL, error, sizeof(error)) == 0);
    assert(!strcmp(target.id, ids[0]));
    int dir_fd = dup(target.dir_fd);
    assert(dir_fd >= 0);
    snag_session_close(&target);

    /* A damaged tail and staging residue stay byte-for-byte intact. */
    int fd = openat(dir_fd, "events.jsonl", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && snag_write_full(fd, "unfinished", 10u) == 0);
    assert(mkdirat(dir_fd, "uploads", 0700) == 0);
    snag_session_init(&target);
    assert(snag_session_locate(store, &target, ids[0], NULL, NULL, error, sizeof(error)) == 0);
    assert(target.log_fd == -1 && target.lock_fd == -1);
    snag_session_close(&target);
    char tail[16] = {0};
    assert(lseek(fd, 0, SEEK_SET) == 0 && read(fd, tail, sizeof(tail)) == 10);
    assert(!strcmp(tail, "unfinished"));
    struct stat st;
    assert(fstatat(dir_fd, "lock", &st, 0) < 0 && errno == ENOENT);
    assert(fstatat(dir_fd, "uploads", &st, 0) == 0 && S_ISDIR(st.st_mode));
    assert(fstatat(store->trash_fd, trash, &st, 0) == 0 && S_ISDIR(st.st_mode));
    assert(close(fd) == 0);
    assert(unlinkat(dir_fd, "events.jsonl", 0) == 0);
    assert(unlinkat(dir_fd, "uploads", AT_REMOVEDIR) == 0);

#ifndef _WIN32
    assert(fchmod(dir_fd, 0755) == 0);
    snag_session_init(&target);
    assert(snag_session_locate(store, &target, ids[0], NULL, NULL, error, sizeof(error)) < 0);
    snag_session_close(&target);
    assert(fchmod(dir_fd, 0700) == 0);
#endif
    assert(close(dir_fd) == 0);
    for (size_t i = 0u; i < (sizeof(ids) / sizeof(ids[0])); ++i) {
        assert(unlinkat(store->sessions_fd, ids[i], AT_REMOVEDIR) == 0);
    }
#ifndef _WIN32
    assert(symlinkat(owned->id, store->sessions_fd, ids[0]) == 0);
    snag_session_init(&target);
    assert(snag_session_locate(store, &target, ids[0], NULL, NULL, error, sizeof(error)) < 0);
    snag_session_close(&target);
    assert(unlinkat(store->sessions_fd, ids[0], 0) == 0);
#endif
    assert(unlinkat(store->trash_fd, trash, AT_REMOVEDIR) == 0);
    assert_session_lock_retained(owned, "after rejected target lookups");
    snag_buf_free(&matches);
}

static json_t *
change_data(const char *old_key, const char *old_value, const char *new_key, const char *new_value)
{
    return checked_json(json_pack("{s:s,s:s}", old_key, old_value, new_key, new_value));
}

static int
check_replay(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    const struct snag_session *source = opaque;
    (void)error;
    (void)error_size;
    assert(state && state != source && state->log_fd == -1);
    assert(state->next_seq == seq + 1u);
    assert(state->log_end > 0 && state->log_end <= source->log_end);
    assert(strcmp(state->id, source->id) == 0);
    if (!strcmp(type, "turn_started")) {
        assert(state->active_turn);
        assert(strcmp(state->active_turn_id, snag_json_string(data, "turn_id")) == 0);
    }
    if (seq + 1u == source->next_seq) {
        assert(state->log_end == source->log_end);
        assert(strcmp(state->prev_sha256, source->prev_sha256) == 0);
        assert(state->pending_queue_count == source->pending_queue_count);
        assert(state->pending_queue_bytes == source->pending_queue_bytes);
    }
    return 0;
}

static json_t *
queued_data(const char *turn_id, const char *queue_id, const char *text)
{
    return checked_json(json_pack("{s:s,s:b,s:s,s:s}", "queue_id", queue_id, "read_only", 0, "text",
        text, "while_turn_id", turn_id));
}

static json_t *
edited_data(const char *queue_id, const char *text)
{
    return checked_json(
        json_pack("{s:s,s:b,s:s}", "queue_id", queue_id, "read_only", 0, "text", text));
}

static json_t *
turn_started_data(const struct snag_session *session, const char *turn_id)
{
    struct snag_instruction_set instructions = {0};
    json_t *metadata = snag_instructions_metadata_json(&instructions);
    assert(metadata);
    return checked_json(json_pack("{s:{s:s,s:s,s:n,s:s,s:s,s:s,s:i,s:i,s:i,s:i,s:b},"
                                  "s:s,s:b,s:o,s:n,s:n,s:s,s:s,s:i,s:s}",
        "config", "capability_version", SNAJPAGENT_CAPABILITY_VERSION, "effort",
        session->default_effort, "max_output_tokens", "model", session->default_model, "provider",
        session->default_provider, "profile_id", SNAJPAGENT_PROFILE_ID, "prompt_schema", 1,
        "replay_schema", 1, "tool_schema", 1, "max_parallel_commands", 4, "parallel_tool_calls", 1,
        "input_kind", "direct", "read_only", 0, "instructions", metadata, "queue_id", "queue_seq",
        "text", "queue test", "turn_id", turn_id, "turn_number", (int)session->turn_count + 1,
        "cwd", session->cwd));
}

static void
test_long_session_list(struct snag_store *store, const char *cwd)
{
    char error[512], prompt[16385];
    memset(prompt, 'x', sizeof(prompt) - 1u);
    prompt[sizeof(prompt) - 1u] = '\0';
    struct snag_session session;
    snag_session_init(&session);
    assert(!snag_session_create(
        store, &session, cwd, "default", "fixture", "default", error, sizeof(error)));
    json_t *data = turn_started_data(&session, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    assert(!snag_json_set_new(data, "text", json_string(prompt)));
    commit_event(&session, "turn_started", data);
    char prefix[9];
    memcpy(prefix, session.id, 8u);
    prefix[8] = '\0';
    const uint64_t limits[] = {0u, 1u, UINT64_MAX};
    for (size_t i = 0u; i < sizeof(limits) / sizeof(limits[0]); ++i) {
        struct listed_session listed = {.prefix = prefix};
        assert(!snag_store_list(
            store, &session, limits[i], 0u, find_listed_session, &listed, error, sizeof(error)));
        assert(listed.found && listed.header);
        assert(!strcmp(session.first_user, prompt));
        assert_session_lock_retained(&session, "after listing long prompt");
    }
    assert(snag_store_list(
               store, &session, UINT64_MAX, 0u, matches_fail, NULL, error, sizeof(error)) < 0 &&
           errno == EPIPE);
    assert_session_lock_retained(&session, "after failed listing long prompt");
    snag_session_close(&session);
}

#if defined(__linux__) && defined(__x86_64__)
enum catalog_change {
    CATALOG_APPEND,
    CATALOG_CORRUPT_APPEND,
    CATALOG_TRUNCATE,
    CATALOG_MODE_CHANGE,
    CATALOG_LEGACY_APPEND
};

static struct {
    struct snag_session *owner;
    struct stat before;
    unsigned int reads;
    enum catalog_change action;
} catalog_race;

static void
change_catalog_source(int fd, const struct stat *info)
{
    if (info->st_dev != catalog_race.before.st_dev ||
        info->st_ino != catalog_race.before.st_ino ||
        (fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDONLY) return;
    /* Open/type and privacy inspections precede the catalog's source stamp.
     * Change the writer after that stamp has been copied, before native replay. */
    if (++catalog_race.reads != 3u) return;
    catalog_after_stat = NULL;
    struct snag_session *owner = catalog_race.owner;
    if (catalog_race.action == CATALOG_APPEND || catalog_race.action == CATALOG_CORRUPT_APPEND ||
        catalog_race.action == CATALOG_LEGACY_APPEND) {
        commit_event(owner, "session_named",
            checked_json(json_pack("{s:s}", "name", "append-race")));
        if (catalog_race.action == CATALOG_CORRUPT_APPEND)
            assert(pwrite(owner->log_fd, "!", 1u, 0) == 1);
    } else if (catalog_race.action == CATALOG_TRUNCATE) {
        assert(ftruncate(owner->log_fd, 1) == 0);
    } else {
        assert(fchmod(owner->log_fd, 0400) == 0);
    }
}

static void
test_catalog_concurrent_append(const char *cwd)
{
    struct snag_store storage, *store = &storage;
    char error[256];
    char *root = snag_path_join(cwd, "catalog-race");
    assert(root && !mkdir(root, 0700));
    snag_store_init(store);
    assert(!snag_store_open(store, root, error, sizeof(error)));
    for (enum catalog_change action = CATALOG_APPEND; action <= CATALOG_LEGACY_APPEND; ++action) {
        struct snag_session owner;
        char prefix[9];
        snag_session_init(&owner);
        if (action == CATALOG_LEGACY_APPEND) {
            assert(!legacy_fixture_create(store, &owner, cwd, "default", "fixture", "default",
                error, sizeof(error)));
        } else {
            assert(!snag_session_create(store, &owner, cwd, "default", "fixture", "default",
                error, sizeof(error)));
        }
        assert((owner.binary != NULL) == (action != CATALOG_LEGACY_APPEND));
        memcpy(prefix, owner.id, 8u);
        prefix[8] = '\0';
        catalog_race.owner = &owner;
        catalog_race.action = action;
        catalog_race.reads = 0u;
        assert(!fstat(owner.log_fd, &catalog_race.before));
        catalog_after_stat = change_catalog_source;
        struct listed_session listed = {.prefix = prefix};
        assert(!snag_store_list(store, &owner, UINT64_MAX, 0u,
            find_listed_session, &listed, error, sizeof(error)));
        assert(!catalog_after_stat && catalog_race.reads == 3u);
        assert(listed.found == (action == CATALOG_APPEND));
        assert_session_lock_retained(&owner, "after concurrent catalog source change");
        /* An appended snapshot is usable, but cannot publish a cache under
         * the old stamp. A later stable read sees and caches the new name. */
        if (action == CATALOG_APPEND) {
            assert(snag_open_read_at(owner.dir_fd, "catalog.json", false) < 0 && errno == ENOENT);
            struct snag_buf text = {.max = SIZE_MAX};
            listed = (struct listed_session){.prefix = prefix, .text = &text};
            assert(!snag_store_list(store, &owner, UINT64_MAX, 0u,
                find_listed_session, &listed, error, sizeof(error)));
            assert(listed.found && listed.header && !snag_buf_terminate(&text));
            assert(strstr((const char *)text.data, "\tappend-race\t"));
            snag_buf_free(&text);
        }
        snag_session_close(&owner);
    }
    snag_store_close(store);
    free(root);
}
#endif

static json_t *
goal_started_data(const char *goal_id, const char *prompt)
{
    return checked_json(json_pack("{s:s,s:s}", "goal_id", goal_id, "prompt", prompt));
}

static json_t *
goal_actor_data(const char *goal_id, const char *actor)
{
    return checked_json(json_pack("{s:s,s:s}", "actor", actor, "goal_id", goal_id));
}

static json_t *
goal_reworded_data(const char *goal_id, const char *actor, const char *prompt)
{
    json_t *data = goal_actor_data(goal_id, actor);
    assert(snag_json_set_new(data, "prompt", json_string(prompt)) == 0);
    return data;
}

static json_t *
goal_replaced_data(
    const char *goal_id, const char *new_goal_id, const char *actor, const char *prompt)
{
    return checked_json(json_pack("{s:s,s:s,s:s,s:s}", "actor", actor, "goal_id", goal_id,
        "new_goal_id", new_goal_id, "prompt", prompt));
}

static json_t *
goal_lock_data(const char *goal_id, bool locked)
{
    return checked_json(json_pack("{s:s,s:b}", "goal_id", goal_id, "locked", locked));
}

static json_t *
goal_reason_data(const char *goal_id, const char *actor, const char *key, const char *reason)
{
    json_t *data = actor ? goal_actor_data(goal_id, actor) : json_object();
    assert(data);
    if (!actor) assert(snag_json_set_new(data, "goal_id", json_string(goal_id)) == 0);
    assert(snag_json_set_new(data, key, json_string(reason)) == 0);
    return data;
}

static json_t *
compaction_interrupted_data(const char *compact_id, const char *reason)
{
    return checked_json(json_pack("{s:s,s:s}", "compact_id", compact_id, "reason", reason));
}

static int
count_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    size_t *count = opaque;
    assert(state->next_seq == seq + 1u);
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    /* Native field/receipt records occupy logical sequences without semantic
     * callbacks. Contiguous metadata fixtures still satisfy this lower bound. */
    assert(seq >= ++*count);
    return 0;
}

static int
count_cursor_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    (void)state;
    (void)seq;
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    ++*(size_t *)opaque;
    return 0;
}

static void
legacy_event(int fd, const char *session_id, uint64_t seq, char hash[SNAG_SHA256_HEX_LEN + 1u],
    const char *type, json_t *data)
{
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    struct snag_buf line;
    json_t *event;

    snag_buf_init(&line, SNAG_MAX_EVENT_LINE);
    event = checked_json(json_pack("{s:O,s:s,s:I,s:s,s:I,s:s,s:i}", "data", data, "prev_sha256",
        hash, "seq", (json_int_t)seq, "session_id", session_id, "time_ms",
        (json_int_t)(1700000000000 + (json_int_t)seq), "type", type, "v", 1));
    assert(snag_json_digest(event, digest) == 0);
    assert(snag_json_set_new(event, "event_sha256", json_string(digest)) == 0);
    assert(snag_json_canonical(event, &line) == 0);
    assert(snag_buf_putc(&line, '\n') == 0);
    assert(write(fd, line.data, line.len) == (ssize_t)line.len);
    snag_buf_free(&line);
    json_decref(event);
    json_decref(data);
    memcpy(hash, digest, sizeof(digest));
}

struct reverse_scan {
    uint64_t next;
    size_t count, limit;
    bool cancel;
};

static int
reverse_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct reverse_scan *scan = opaque;
    (void)type;
    (void)data;
    assert(!state && seq == scan->next - 1u);
    if (scan->cancel) return snag_fail(error, error_size, ECANCELED, "test history cancellation");
    if (scan->count == scan->limit) return 1;
    scan->next = seq;
    ++scan->count;
    return 0;
}

struct forward_scan {
    uint64_t next;
    int action;
};

static int
forward_event(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct forward_scan *scan = opaque;
    assert(!state && seq == scan->next && type && json_is_object(data));
    if (!strcmp(type, "session_checkpoint")) {
        /* Native receipts project as an empty marker; legacy scans summarize
         * their JSON checkpoint without exposing state/provider bodies. */
        assert(!json_object_size(data) || json_object_size(data) == 3u);
        if (json_object_size(data)) assert(json_is_boolean(json_object_get(data, "provider_view")));
        assert(!json_object_get(data, "state") && !json_object_get(data, "context"));
    }
    if (scan->action < 0)
        return snag_fail(error, error_size, ECANCELED, "test forward cancellation");
    if (scan->action != 1) ++scan->next;
    return scan->action;
}

static void
test_forward_history(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    commit_event(
        &session, "effort_changed", change_data("old_effort", "high", "new_effort", "low"));
    for (unsigned int phase = 0u; phase < 3u; ++phase) {
        struct snag_journal_cursor cursor = {0};
        struct forward_scan scan = {.next = 1u};
        uint64_t original_seq = session.next_seq;
        int64_t original_end = session.log_end;
        assert(snag_session_each_event_forward(
                   &session, &cursor, 1u, forward_event, &scan, error, sizeof(error)) == 0);
        assert(cursor.next_seq == 2u && scan.next == 2u && cursor.offset > 0);
        struct snag_journal_cursor saved = cursor;
        scan.action = 1;
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0);
        assert(cursor.next_seq == saved.next_seq && cursor.offset == saved.offset);
        scan.action = -1;
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) < 0 &&
               errno == ECANCELED);
        assert(cursor.next_seq == saved.next_seq && cursor.offset == saved.offset);
        scan.action = SNAG_JOURNAL_STOP_AFTER;
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0);
        assert(cursor.next_seq == saved.next_seq + 1u && scan.next == cursor.next_seq);
        scan.action = 0;
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0);
        assert(cursor.next_seq == original_seq && cursor.offset == original_end);
        assert(!strcmp(cursor.prev_sha256, session.prev_sha256));
        assert(session.next_seq == original_seq && session.log_end == original_end);
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
               scan.next == original_seq);
        commit_event(&session, "effort_changed",
            change_data("old_effort", session.default_effort, "new_effort",
                !strcmp(session.default_effort, "high") ? "low" : "high"));
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
               scan.next == original_seq + 1u);
        cursor = saved;
        cursor.prev_sha256[0] = cursor.prev_sha256[0] == '0' ? '1' : '0';
        scan.next = saved.next_seq;
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) < 0 &&
               scan.next == saved.next_seq);
        cursor = saved;
        ++cursor.offset;
        assert(snag_session_each_event_forward(
                   &session, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) < 0 &&
               scan.next == saved.next_seq);
        if (!phase) {
            assert(snag_session_persist(store, &session, error, sizeof(error)) == 0);
        } else if (phase == 1u) {
            assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
            snag_session_close(&session);
            assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
        }
    }
    snag_session_close(&session);
}

static json_t *
fork_fixture(const char *child)
{
    return checked_json(json_pack(
        "{s:i,s:s,s:s,s:{s:i,s:i,s:s},s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}",
        "version", 1, "child", child, "source", "11111111111111111111111111111111",
        "watermark", "seq", 10, "end", (int)SNAG_BINARY_HEADER_SIZE, "sha256",
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "operation", "22222222222222222222222222222222", "user", "inherited question",
        "assistant", "inherited answer", "snapshot_sha256",
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
        "request_id", "33333333333333333333333333333333", "turn_id",
        "44444444444444444444444444444444", "response_id",
        "55555555555555555555555555555555", "item_id",
        "66666666666666666666666666666666"));
}

static int
test_fork_goal_checkpoint(void)
{
    const char *root = getenv("TMPDIR");
    char *dir = snag_path_join(root ? root : "/tmp", "snajpagent-fork-goals-XXXXXX");
    const char *child = "77777777777777777777777777777777";
    const char *first = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const char *second = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const char *first_child = "cccccccccccccccccccccccccccccccc";
    const char *second_child = "dddddddddddddddddddddddddddddddd";
    char error[256] = {0};
    struct snag_store store;
    struct snag_session session;
    assert(dir && mkdtemp(dir));
    snag_store_init(&store);
    snag_session_init(&session);
    assert(!snag_store_open(&store, dir, error, sizeof(error)));

    json_t *fork = fork_fixture(child);
    assert(!json_object_set_new(fork, "version", json_integer(2)));
    assert(!json_object_set_new(fork, "goal_set_revision", json_integer(10)));
    assert(!json_object_set_new(fork, "seed_sha256",
        json_string("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff")));
    json_t *rows = json_pack("[{s:s,s:s,s:s,s:s,s:n,s:s,s:b,s:i,s:n},"
                             "{s:s,s:s,s:s,s:s,s:s,s:n,s:b,s:i,s:i}]",
        "id", first, "child_id", first_child, "status", "replaced", "objective", "Original",
        "parent", "replaced_by", second, "locked", 0, "revision", 2, "token_budget",
        "id", second, "child_id", second_child, "status", "blocked", "objective", "Replacement",
        "parent", first, "replaced_by", "locked", 1, "revision", 3, "token_budget", 90);
    assert(rows && !json_object_set_new(fork, "goals", rows));
    session.goal_work_enabled = true;
    assert(!snag_session_prepare_fork(&session, child, dir, "default", "model", "high", fork,
        error, sizeof(error)));
    int persisted = snag_session_persist(&store, &session, error, sizeof(error));
    if (persisted < 0) fprintf(stderr, "goal-bearing Fork persistence: %s\n", error);
    assert(!persisted);
    assert(!session.turn_count && !session.pending_input &&
        snag_goals_status(&session) == SNAG_GOAL_PAUSED);
    commit_event(&session, "goal_resumed", json_pack("{s:s}", "goal_id", second_child));
    assert(!snag_session_checkpoint(&session, error, sizeof(error)));
    snag_session_close(&session);
    int opened = snag_session_open(&store, &session, child, error, sizeof(error));
    if (opened < 0) fprintf(stderr, "goal-bearing Fork checkpoint: %s\n", error);
    assert(!opened);
    assert(!session.turn_count && session.goal_work_enabled && json_equal(session.fork, fork));
    assert(!strcmp(session.goal_prompt, "Replacement") && !strcmp(session.goal_id, second_child));
    const json_t *copied = snag_goal_find(&session, second_child);
    assert(!strcmp(snag_json_string(copied, "parent"), first_child));
    assert(json_is_true(json_object_get(copied, "locked")));
    assert(json_integer_value(json_object_get(copied, "turns")) == 0);
    assert(json_integer_value(json_object_get(snag_goal_account(&session, second_child),
        "token_budget")) == 90);
    assert(snag_goal_work_valid(&session, session.goal_work));
    snag_session_close(&session);
    snag_store_close(&store);
    json_decref(fork);
    free(dir);
    puts("goal-bearing Fork checkpoint: ok");
    return 0;
}

static void
test_fork_session(struct snag_store *store, const char *cwd)
{
    static const char child[] = "77777777777777777777777777777777";
    char error[256] = {0};
    struct snag_session session, restored, collision;
    json_t *fork = fork_fixture(child);
    snag_session_init(&session);
    snag_session_init(&restored);
    snag_session_init(&collision);
    assert(snag_json_exact_keys(fork,
        "version child source watermark operation user assistant snapshot_sha256 "
        "request_id turn_id response_id item_id"));
    assert(json_integer_value(json_object_get(fork, "version")) == 1);
    const char *id_names[] = {
        "child", "source", "operation", "request_id", "turn_id", "response_id", "item_id"};
    for (size_t i = 0u; i < sizeof(id_names) / sizeof(*id_names); ++i) {
        const char *id = snag_json_string(fork, id_names[i]);
        assert(id && snag_hex_is_lower(id, SNAG_ID_HEX_LEN));
        for (size_t j = 0u; j < i; ++j)
            assert(strcmp(id, snag_json_string(fork, id_names[j])));
    }
    const json_t *watermark = json_object_get(fork, "watermark");
    uint64_t seq = 0u, end = 0u;
    assert(!strcmp(snag_json_string(fork, "child"), child) &&
        snag_json_exact_keys(watermark, "seq end sha256") &&
        snag_json_integer_u64(watermark, "seq", &seq) == 0 && seq >= 2u &&
        snag_json_integer_u64(watermark, "end", &end) == 0 &&
        end >= SNAG_BINARY_HEADER_SIZE && end <= INT64_MAX &&
        snag_hex_is_lower(snag_json_string(watermark, "sha256"), SNAG_SHA256_HEX_LEN) &&
        snag_hex_is_lower(
            snag_json_string(fork, "snapshot_sha256"), SNAG_SHA256_HEX_LEN) &&
        snag_text_valid(snag_json_string(fork, "user"), 1u, 16u * 1024u) &&
        snag_text_valid(snag_json_string(fork, "assistant"), 1u, 16u * 1024u));
    assert(snag_session_fork_valid(fork, child));
    json_t *embedded = json_deep_copy(fork);
    assert(embedded && json_object_set_new(
        embedded, "user", checked_json(json_stringn("a\0b", 3u))) == 0);
    assert(!snag_session_fork_valid(embedded, child));
    json_decref(embedded);
    assert(snag_session_prepare_fork(&session, child, cwd, "default", "model", "high", fork,
               error, sizeof(error)) == 0);
    assert(!strcmp(session.id, child) && session.next_seq == 3u && session.turn_count == 0u &&
        !session.pending_input && json_equal(session.fork, fork));
    assert(snag_session_persist(store, &session, error, sizeof(error)) == 0);
    unsigned char header[SNAG_BINARY_HEADER_SIZE];
    struct snag_binary_identity identity;
    struct snag_binary_anchor root;
    assert(pread(session.log_fd, header, sizeof(header), 0) == (ssize_t)sizeof(header));
    assert(snag_binary_header_decode(header, sizeof(header), &identity, &root) == 0);
    assert(identity.required_read == SNAG_BINARY_FEATURE_FORK &&
        identity.required_write == SNAG_BINARY_FEATURE_FORK);
    json_t *state = snag_checkpoint_state_encode(&session);
    assert(state && snag_checkpoint_state_decode(state, &restored) == 0 &&
        json_equal(restored.fork, fork) && !restored.turn_count && !restored.pending_input);
    json_decref(state);
    snag_session_close(&restored);
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);

    assert(snag_session_prepare_fork(&collision, child, cwd, "default", "model", "high", fork,
               error, sizeof(error)) == 0);
    assert(snag_session_persist(store, &collision, error, sizeof(error)) < 0);
    snag_session_close(&collision);
    snag_session_close(&session);

    snag_session_init(&session);
    assert(snag_session_open(store, &session, child, error, sizeof(error)) == 0);
    /* Persistence and the explicit checkpoint each add one optional physical
     * receipt after the two semantic Fork events. */
    assert(session.next_seq == 5u);
    assert(session.checkpoint_seq == 4u);
    assert(session.turn_count == 0u);
    assert(!session.pending_input);
    assert(json_equal(session.fork, fork));
    snag_session_close(&session);

    json_t *invalid = json_deep_copy(fork);
    assert(invalid && json_object_set(invalid, "item_id", json_object_get(invalid, "request_id")) ==
            0 &&
        !snag_session_fork_valid(invalid, child));
    json_decref(invalid);
    assert(!snag_session_fork_valid(fork, "88888888888888888888888888888888"));
    json_decref(fork);
}

static void
test_history_prefix(struct snag_store *store, const char *cwd)
{
    struct snag_session source, view, other;
    char error[256];
    snag_session_init(&source);
    snag_session_init(&view);
    snag_session_init(&other);
    assert(snag_session_create(
               store, &source, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    commit_event(&source, "effort_changed", change_data("old_effort", "high", "new_effort", "low"));
    struct snag_journal_cursor tail = {.offset = source.log_end, .next_seq = source.next_seq};
    memcpy(tail.prev_sha256, source.prev_sha256, sizeof(tail.prev_sha256));
    assert(snag_session_history_open(store, &source, source.id, &tail, error, sizeof(error)) < 0);
    assert_session_lock_retained(&source, "after refusing an owned history view");
    assert(snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) == 0);
    assert(view.lock_fd < 0 && !view.strings && !view.pending_log && !view.pending_queue);
    assert(snag_seek(view.log_fd, 0, SEEK_SET) == 0 && write(view.log_fd, "!", 1u) < 0);
    /* A live writer can append; neither scan direction adopts its later suffix. */
    commit_event(&source, "effort_changed", change_data("old_effort", "low", "new_effort", "high"));
    struct snag_journal_cursor cursor = {0};
    struct forward_scan scan = {.next = 1u};
    while (scan.next < tail.next_seq) {
        struct snag_journal_cursor located;
        /* A native batch can contain several logical records at the same
         * physical predecessor; its exact cursor is selected by sequence. */
        if (view.binary)
            assert(snag_session_history_cursor_before(
                       &view, scan.next, &located, error, sizeof(error)) == 0);
        else
            assert(snag_session_history_cursor_at(
                       &view, cursor.offset, &located, error, sizeof(error)) == 0);
        assert(located.offset == cursor.offset && located.next_seq == scan.next);
        struct snag_journal_cursor by_sequence;
        assert(snag_session_history_cursor_before(
                   &view, scan.next, &by_sequence, error, sizeof(error)) == 0);
        assert(by_sequence.offset == located.offset && by_sequence.next_seq == located.next_seq &&
               !strcmp(by_sequence.prev_sha256, located.prev_sha256));
        if (cursor.next_seq) assert(!strcmp(located.prev_sha256, cursor.prev_sha256));
        assert(snag_session_each_event_forward(
                   &view, &cursor, 1u, forward_event, &scan, error, sizeof(error)) == 0);
    }
    assert(cursor.offset == tail.offset && !strcmp(cursor.prev_sha256, tail.prev_sha256));
    struct snag_journal_cursor located;
    assert(
        snag_session_history_cursor_at(&view, tail.offset, &located, error, sizeof(error)) == 0 &&
        located.next_seq == tail.next_seq && !strcmp(located.prev_sha256, tail.prev_sha256));
    assert(snag_session_history_cursor_before(&view, 0u, &located, error, sizeof(error)) == 0 &&
           located.offset == tail.offset && located.next_seq == tail.next_seq);
    assert(snag_session_history_cursor_before(
               &view, tail.next_seq + 1u, &located, error, sizeof(error)) < 0 &&
           located.offset == tail.offset && located.next_seq == tail.next_seq);
    const int64_t invalid_offsets[] = {-1, 1, tail.offset + 1};
    for (size_t i = 0u; i < sizeof(invalid_offsets) / sizeof(invalid_offsets[0]); ++i) {
        assert(snag_session_history_cursor_at(
                   &view, invalid_offsets[i], &located, error, sizeof(error)) < 0);
        assert(located.offset == tail.offset && located.next_seq == tail.next_seq &&
               !strcmp(located.prev_sha256, tail.prev_sha256));
    }
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == tail.next_seq);
    struct reverse_scan reverse = {.next = tail.next_seq, .limit = SIZE_MAX};
    uint64_t before = 0u;
    assert(snag_session_each_event_reverse(
               &view, 0u, SIZE_MAX, reverse_event, &reverse, &before, error, sizeof(error)) == 0);
    assert(!before && reverse.count == tail.next_seq - 1u);
    reverse = (struct reverse_scan){.next = tail.next_seq, .limit = SIZE_MAX};
    assert(!snag_session_each_event_reverse(
               &view, 0u, 1u, reverse_event, &reverse, &before, error, sizeof(error)) &&
           reverse.count == 1u && before);
    assert(!snag_session_history_cursor_before(&view, before, &located, error, sizeof(error)));
    assert(view.history_cursor.offset == located.offset &&
           view.history_cursor.next_seq == located.next_seq &&
           !strcmp(view.history_cursor.prev_sha256, located.prev_sha256));
    snag_session_close(&view);
    assert_session_lock_retained(&source, "after closing source history view");
    /* Empty prefixes have the genesis hash and expose no events. */
    struct snag_journal_cursor empty = {.next_seq = 1u};
    memset(empty.prev_sha256, '0', SNAG_SHA256_HEX_LEN);
    assert(snag_session_history_open(store, &view, source.id, &empty, error, sizeof(error)) == 0);
    cursor = (struct snag_journal_cursor){0};
    scan = (struct forward_scan){.next = 1u};
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == 1u);
    snag_session_close(&view);
    for (unsigned int trial = 0u; trial < 8u; ++trial) {
        struct snag_journal_cursor bad = tail;
        switch (trial) {
        case 0:
            --bad.offset;
            break;
        case 1:
            ++bad.offset;
            break;
        case 2:
            ++bad.next_seq;
            break;
        case 3:
            bad.next_seq = 1u;
            break;
        case 4:
            bad.prev_sha256[0] = bad.prev_sha256[0] == '0' ? '1' : '0';
            break;
        case 5:
            bad.prev_sha256[0] = 'Z';
            break;
        case 6:
            bad.offset = source.log_end + 1;
            break;
        default:
            bad = empty;
            bad.prev_sha256[0] = '1';
            break;
        }
        assert(snag_session_history_open(store, &view, source.id, &bad, error, sizeof(error)) < 0);
        snag_session_close(&view);
    }
    assert(snag_session_history_open(store, &view, "12345678", &tail, error, sizeof(error)) < 0 &&
           view.dir_fd < 0);
    assert(snag_session_create(
               store, &other, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    commit_event(&other, "effort_changed", change_data("old_effort", "high", "new_effort", "low"));
    assert(snag_session_history_open(store, &view, other.id, &tail, error, sizeof(error)) < 0);
    snag_session_close(&view);
    snag_session_close(&other);
    /* An incomplete later write is neither adopted nor repaired by the view. */
    assert(snag_seek(source.log_fd, 0, SEEK_END) == source.log_end);
    assert(write(source.log_fd, "{torn", 5u) == 5);
    assert(snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) == 0);
    cursor = (struct snag_journal_cursor){0};
    scan = (struct forward_scan){.next = 1u};
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == tail.next_seq);
    snag_session_close(&view);
    assert(snag_seek(source.log_fd, 0, SEEK_END) == source.log_end + 5);
    assert(snag_truncate(source.log_fd, source.log_end) == 0);
    /* Opening validates the tail; the bounded scanner rejects damaged interior
     * records before exposing them to the projection callback. */
    const char *journal = source.binary ? "journal.bin" : "events.jsonl";
    unsigned char original;
    assert(snag_pread(source.log_fd, &original, 1u, 0) == 1);
    int corrupt = snag_create_private_at(source.dir_fd, journal, false);
    assert(corrupt >= 0 && write(corrupt, "[", 1u) == 1);
    if (source.binary) {
        assert(snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) < 0);
    } else {
        assert(
            snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) == 0);
        cursor = (struct snag_journal_cursor){0};
        scan = (struct forward_scan){.next = 1u};
        assert(snag_session_each_event_forward(
                   &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) < 0 &&
               scan.next == 1u);
    }
    snag_session_close(&view);
    assert(snag_seek(corrupt, 0, SEEK_SET) == 0 && write(corrupt, &original, 1u) == 1);
    assert(close(corrupt) == 0);
#ifndef _WIN32
    assert(fchmod(source.log_fd, 0644) == 0);
    assert(snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) < 0);
    snag_session_close(&view);
    assert(fchmod(source.log_fd, 0600) == 0);
    assert(renameat(source.dir_fd, journal, source.dir_fd, "history-original") == 0);
    assert(symlinkat("history-original", source.dir_fd, journal) == 0);
    assert(snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) < 0);
    snag_session_close(&view);
    assert(unlinkat(source.dir_fd, journal, 0) == 0);
    assert(renameat(source.dir_fd, "history-original", source.dir_fd, journal) == 0);
#endif
    assert_session_lock_retained(&source, "after history prefix failures");
    assert(snag_session_checkpoint(&source, error, sizeof(error)) == 0);
    tail.offset = source.log_end;
    tail.next_seq = source.next_seq;
    memcpy(tail.prev_sha256, source.prev_sha256, sizeof(tail.prev_sha256));
    assert(snag_session_history_open(store, &view, source.id, &tail, error, sizeof(error)) == 0);
    cursor = (struct snag_journal_cursor){0};
    scan = (struct forward_scan){.next = 1u};
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == tail.next_seq);
    snag_session_close(&view);
    snag_session_close(&source);
}

struct growing_history {
    struct snag_session *writer;
    uint64_t next_seq;
    size_t events;
};

static int
append_during_history(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    struct growing_history *history = opaque;
    (void)state;
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    assert(seq < history->next_seq);
    if (!history->events) {
        commit_event(history->writer, "retry_auto_changed", json_pack("{s:s}", "value", "on"));
    }
    ++history->events;
    return 0;
}

static void
test_native_history_observe(struct snag_store *store, const char *cwd)
{
    struct snag_session source, view;
    snag_session_init(&source);
    snag_session_init(&view);
    char error[256];
    bool incomplete = true;
    assert(!snag_session_create(
               store, &source, cwd, "default", "history", "high", error, sizeof(error)) &&
           source.binary);
    struct snag_binary_anchor boundary_only, captured;
    struct snag_binary_index_tree captured_tree;
    struct snag_binary_checkpoint_sources captured_origins = {0};
    assert(!snag_session_binary_checkpoint_capture(
        &source, &captured, &captured_tree, &captured_origins, error, sizeof(error)));
    assert(!snag_session_binary_checkpoint_capture(
               &source, &boundary_only, NULL, NULL, error, sizeof(error)) &&
           !memcmp(&boundary_only, &captured, sizeof(captured)));
    snag_binary_checkpoint_sources_free(&captured_origins);
    assert(!snag_session_history_snapshot(
               store, &view, source.id, &incomplete, error, sizeof(error)) &&
           !incomplete && view.binary && view.snapshot_read_only);
    assert(view.log_end == source.log_end && view.next_seq == source.next_seq);
    struct snag_session unchanged = view;
    int64_t position = snag_seek(view.log_fd, 0, SEEK_CUR);
    size_t events = 0u;
    assert(!snag_session_each_event(&view, count_event, &events, error, sizeof(error)));
    assert(events && !memcmp(&view, &unchanged, sizeof(view)) &&
           snag_seek(view.log_fd, 0, SEEK_CUR) == position);
    struct growing_history growing = {.writer = &source, .next_seq = view.next_seq};
    assert(!snag_session_each_event(&view, append_during_history, &growing, error, sizeof(error)));
    assert(growing.events == events && source.log_end > view.log_end &&
           source.next_seq > view.next_seq && !memcmp(&view, &unchanged, sizeof(view)) &&
           snag_seek(view.log_fd, 0, SEEK_CUR) == position);
    struct snag_session replay;
    snag_session_init(&replay);
    struct snag_binary_recovery recovery = {0};
    assert(snag_store_reconcile_binary(
               &view, &replay, NULL, NULL, &recovery, NULL, error, sizeof(error)) < 0 &&
           errno == EINVAL);
    assert(!memcmp(&view, &unchanged, sizeof(view)) && replay.log_fd < 0);
    struct snag_session untouched = replay;
    struct snag_binary_anchor locked;
    struct snag_binary_index_tree tree;
    struct snag_binary_checkpoint_sources origins = {0};
    assert(!snag_session_binary_checkpoint_capture(
        &source, &locked, &tree, &origins, error, sizeof(error)));
    growing = (struct growing_history){.writer = &source, .next_seq = source.next_seq};
    assert(snag_store_reconcile_binary_prefix(&source, &replay, &locked, append_during_history,
               &growing, &recovery, NULL, error, sizeof(error)) < 0 &&
           errno == EAGAIN && growing.events && source.next_seq > locked.next_seq);
    assert(!memcmp(&replay, &untouched, sizeof(replay)));
    snag_binary_checkpoint_sources_free(&origins);
    snag_session_close(&replay);
    size_t remaining = 0u;
    view.history_cancel = cancel_history_read;
    view.history_cancel_opaque = &remaining;
    struct snag_journal_cursor cursor = {.offset = 123, .next_seq = 456u};
    struct snag_journal_cursor saved = cursor;
    assert(snag_session_history_cursor_at(&view, 0, &cursor, error, sizeof(error)) < 0 &&
           errno == ECANCELED && !memcmp(&cursor, &saved, sizeof(cursor)));
    view.history_cancel = NULL;
    view.history_cancel_opaque = NULL;

    int64_t old_end = view.log_end;
    commit_event(&source, "effort_changed", change_data("old_effort", "high", "new_effort", "low"));
    assert(view.log_end == old_end);
    unsigned char original;
    int writer = openat(source.dir_fd, "journal.bin", O_WRONLY | O_CLOEXEC);
    assert(writer >= 0 && snag_pread(source.log_fd, &original, 1u, old_end) == 1);
    unsigned char corrupt = original ^ 1u;
    assert(pwrite(writer, &corrupt, 1u, old_end) == 1);
    struct snag_session intact = view;
    assert(snag_session_history_observe(&view, &incomplete, error, sizeof(error)) < 0);
    assert(!memcmp(&view, &intact, sizeof(view)));
    assert(pwrite(writer, &original, 1u, old_end) == 1 && !close(writer));
    view.history_cancel = cancel_history_read;
    view.history_cancel_opaque = &remaining;
    intact = view;
    assert(snag_session_history_observe(&view, &incomplete, error, sizeof(error)) < 0 &&
           errno == ECANCELED && !memcmp(&view, &intact, sizeof(view)));
    view.history_cancel = NULL;
    view.history_cancel_opaque = NULL;
    assert(!snag_session_history_observe(&view, &incomplete, error, sizeof(error)) && !incomplete);
    assert(view.log_end == source.log_end && view.next_seq == source.next_seq);
    struct snag_session before = view;
    struct snag_journal_cursor bad = {.offset = source.log_end, .next_seq = source.next_seq};
    strcpy(bad.prev_sha256, source.prev_sha256);
    bad.prev_sha256[0] = bad.prev_sha256[0] == '0' ? '1' : '0';
    assert(snag_session_history_refresh(&view, &bad, error, sizeof(error)) < 0);
    assert(!memcmp(&view, &before, sizeof(view)));
    assert(snag_seek(source.log_fd, 0, SEEK_END) == source.log_end);
    assert(write(source.log_fd, "partial", 7u) == 7);
    assert(!snag_session_history_observe(&view, &incomplete, error, sizeof(error)) && incomplete);
    assert(view.log_end == source.log_end && view.next_seq == source.next_seq);
    assert(snag_seek(source.log_fd, 0, SEEK_END) == source.log_end + 7);
    assert(!snag_truncate(source.log_fd, source.log_end));
    assert(snag_session_commit(&view, "retry_auto_changed", json_pack("{s:s}", "value", "on"), NULL,
               error, sizeof(error)) < 0 &&
           errno == EROFS);
    snag_session_close(&view);
    assert(!snag_rename_at(source.dir_fd, "history.idx", source.dir_fd, "history.saved"));
    snag_session_init(&view);
    assert(!snag_session_history_snapshot(
               store, &view, source.id, &incomplete, error, sizeof(error)) &&
           !incomplete);
    cursor = saved;
    assert(snag_session_history_cursor_before(
               &view, source.next_seq - 1u, &cursor, error, sizeof(error)) < 0 &&
           errno == ENOENT);
    assert(!memcmp(&cursor, &saved, sizeof(cursor)));
    snag_file_info absent;
    assert(snag_lstat_at(source.dir_fd, "history.idx", &absent) < 0 && errno == ENOENT);
    snag_session_close(&view);
    assert(!snag_rename_at(source.dir_fd, "history.saved", source.dir_fd, "history.idx"));
    snag_session_close(&source);
}

struct scan_record_count {
    uint64_t next;
    bool cancel, stop;
};

static bool
yield_history_scan(void *opaque)
{
    (void)opaque;
    return true;
}

static int
count_scan_record(void *opaque, const struct snag_binary_record *record, uint64_t seq,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    struct scan_record_count *count = opaque;
    (void)type;
    (void)data;
    assert(record && seq == count->next && before->next_seq == seq &&
        after->next_seq == seq + 1u);
    if (count->cancel) return snag_errno(ECANCELED);
    ++count->next;
    return count->stop ? SNAG_JOURNAL_STOP_AFTER : 0;
}

static int
count_raw_scan_record(void *opaque, const struct snag_binary_record *record, uint64_t seq,
    const struct snag_binary_cursor *before, const struct snag_binary_cursor *after,
    const char *type, json_t *data)
{
    assert(!type && !data);
    return count_scan_record(opaque, record, seq, before, after, type, data);
}

static void
test_sequential_history_scan(struct snag_store *store, const char *cwd)
{
    struct snag_session writer;
    struct snag_session view;
    char error[256];
    snag_session_init(&writer);
    snag_session_init(&view);
    assert(!snag_session_create(store, &writer, cwd, "default", "history", "high",
        error, sizeof(error)));
    for (unsigned int i = 0u; i < 240u; ++i) {
        commit_event(&writer, "retry_auto_changed", json_pack("{s:s}", "value", "on"));
    }

    struct snag_journal_cursor bound = {.offset = writer.log_end, .next_seq = writer.next_seq};
    memcpy(bound.prev_sha256, writer.prev_sha256, sizeof(bound.prev_sha256));
    struct snag_binary_identity identity;
    struct snag_history_scan *scan = snag_history_scan_open(store, &view, writer.id, &identity);
    assert(scan);
    snag_history_scan_compare_index(scan);
    struct snag_journal_cursor wrong = bound;
    wrong.prev_sha256[0] = wrong.prev_sha256[0] == '0' ? '1' : '0';
    assert(snag_history_scan_recheck(scan, &wrong) < 0 && errno == ESTALE);
    assert(!snag_history_scan_recheck(scan, &bound));
    assert(snag_history_scan_recheck(scan, &wrong) < 0 && errno == ESTALE);
    uint64_t staged;
    snag_history_scan_set_yield(scan, yield_history_scan, NULL);
    int rc = snag_history_scan_stage(scan, &bound, 4096u, &staged);
    uint64_t first = staged;
    assert(rc == 1 && first > 0u && first < bound.next_seq - 1u);
    commit_event(&writer, "retry_auto_changed", json_pack("{s:s}", "value", "off"));
    assert(writer.next_seq > bound.next_seq && !snag_history_scan_recheck(scan, &bound));
    rc = snag_history_scan_stage(scan, &bound, 4096u, &staged);
    assert(rc == 1 && staged > first);
    snag_history_scan_set_yield(scan, NULL, NULL);
    while (rc > 0) rc = snag_history_scan_stage(scan, &bound, 4096u, &staged);
    assert(!rc && staged == bound.next_seq - 1u);

    struct scan_record_count count = {.next = 1u, .cancel = true};
    uint64_t checked = 0u;
    snag_history_scan_set_yield(scan, yield_history_scan, NULL);
    assert(snag_history_scan_records(scan, 4096u, count_scan_record, &count, &checked) < 0);
    assert(errno == ECANCELED && checked == 0u && count.next == 1u);
    count.cancel = false;
    assert(snag_history_scan_records(scan, 4096u, count_scan_record, &count, &checked) == 1);
    assert(checked == 1u && count.next == 2u);
    commit_event(&writer, "retry_auto_changed", json_pack("{s:s}", "value", "on"));
    assert(!snag_history_scan_recheck(scan, &bound));
    snag_history_scan_set_yield(scan, NULL, NULL);
    rc = snag_history_scan_records(scan, 4096u, count_scan_record, &count, &checked);
    assert(rc == 1 && checked > 0u && checked < staged);
    struct snag_binary_cursor probe = {0};
    struct scan_record_count raw = {.next = 1u};
    size_t remaining = 1u;
    assert(checked > 5u);
    assert(snag_history_scan_prefix(scan, &probe, checked + 1u, 4096u, &remaining,
        count_raw_scan_record, &raw) < 0 && errno == EINVAL);
    assert(snag_history_scan_prefix(scan, &probe, 5u, 4096u, &remaining,
        count_raw_scan_record, &raw) == 1 && probe.next_seq == 1u && raw.next == 1u);

    remaining = 4096u;
    raw.stop = true;
    assert(snag_history_scan_prefix(scan, &probe, 5u, 4096u, &remaining,
        count_raw_scan_record, &raw) == 1 && probe.next_seq == 2u && raw.next == 2u);
    size_t reserved = remaining;
    assert(reserved < 4096u);
    raw.stop = false;
    raw.cancel = true;
    assert(snag_history_scan_prefix(scan, &probe, 5u, 4096u, &remaining,
        count_raw_scan_record, &raw) < 0 && errno == ECANCELED);
    assert(probe.next_seq == 2u && remaining == reserved);
    raw.cancel = false;
    assert(!snag_history_scan_prefix(scan, &probe, 5u, 4096u, &remaining,
        count_raw_scan_record, &raw));
    assert(probe.next_seq == 5u && raw.next == 5u && remaining < reserved);

    while (rc > 0) {
        rc = snag_history_scan_records(scan, 4096u, count_scan_record, &count, &checked);
    }
    assert(!rc && checked == staged && count.next == bound.next_seq);
    assert(!snag_history_scan_recheck(scan, &bound));
    assert(!snag_rename_at(writer.dir_fd, "history.idx", writer.dir_fd, "history.saved"));
    assert(snag_history_scan_recheck(scan, &bound) < 0 && errno == ESTALE);
    assert(!snag_rename_at(writer.dir_fd, "history.saved", writer.dir_fd, "history.idx"));
    snag_history_scan_close(scan);
    snag_session_close(&view);
    snag_session_close(&writer);
}

static void
test_stale_native_history_index(struct snag_store *store, const char *cwd)
{
    for (unsigned int damage = 0u; damage < 3u; ++damage) {
        struct snag_session source;
        snag_session_init(&source);
        char error[256], id[SNAG_ID_HEX_LEN + 1u];
        assert(!snag_session_create(store, &source, cwd, "default", "history", "high",
            error, sizeof(error)));
        for (unsigned int i = 0u; i < 8u; ++i)
            commit_event(&source, "retry_auto_changed", json_pack("{s:s}", "value", "on"));
        assert(!snag_session_checkpoint(&source, error, sizeof(error)));
        memcpy(id, source.id, sizeof(id));
        uint64_t sequence = source.next_seq;
        size_t expected_count = 0u;
        uint64_t expected_before = 0u;
        assert(!snag_session_each_event_reverse(&source, 0u, SIZE_MAX, count_cursor_event,
            &expected_count, &expected_before, error, sizeof(error)) && !expected_before);
        int64_t journal_end = source.log_end, index_end;
        assert(!snag_binary_index_end(sequence - (damage ? 1u : 3u), &index_end));
        int directory = dup(source.dir_fd);
        snag_session_close(&source);
        int index = snag_open_private_append_at(directory, "history.idx", false);
        assert(index >= 0);
        if (damage == 1u) --index_end;
        if (damage == 2u) ++index_end;
        assert(!snag_truncate(index, index_end) && !close(index) && !close(directory));
        snag_session_init(&source);
        assert(!snag_session_open(store, &source, id, error, sizeof(error)));
        assert(source.next_seq == sequence && source.log_end == journal_end);
        uint64_t before = 0u;
        size_t count = 0u;
        assert(!snag_session_each_event_reverse(&source, 0u, SIZE_MAX, count_cursor_event, &count,
            &before, error, sizeof(error)));
        assert(before == 0u && count == expected_count);
        commit_event(&source, "retry_auto_changed", json_pack("{s:s}", "value", "off"));
        assert(!snag_session_binary_index_status(&source, error, sizeof(error)));
        snag_session_close(&source);
    }
}

static void
test_history_snapshot_refresh(struct snag_store *store, const char *cwd)
{
    struct snag_session source, view;
    char error[256];
    bool incomplete = true;
    snag_session_init(&source);
    snag_session_init(&view);
    assert(legacy_fixture_create(
               store, &source, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    assert(snag_session_history_snapshot(
               store, &source, source.id, &incomplete, error, sizeof(error)) < 0);
    assert_session_lock_retained(&source, "after refusing owned snapshot");
    assert(snag_session_history_snapshot(
               store, &view, source.id, &incomplete, error, sizeof(error)) == 0 &&
           !incomplete);
    assert(view.log_end == source.log_end && view.next_seq == source.next_seq);
    assert(view.lock_fd < 0 && !view.strings && !view.pending_log);
    struct snag_journal_cursor original = {.offset = view.log_end, .next_seq = view.next_seq};
    memcpy(original.prev_sha256, view.prev_sha256, sizeof(original.prev_sha256));
    commit_event(&source, "effort_changed", change_data("old_effort", "high", "new_effort", "low"));
    struct snag_journal_cursor tail = {.offset = source.log_end, .next_seq = source.next_seq};
    memcpy(tail.prev_sha256, source.prev_sha256, sizeof(tail.prev_sha256));
    assert(snag_session_history_refresh(&source, &tail, error, sizeof(error)) < 0);
    assert_session_lock_retained(&source, "after refusing owned refresh");
    struct snag_journal_cursor bad = tail;
    bad.prev_sha256[0] = bad.prev_sha256[0] == '0' ? '1' : '0';
    assert(snag_session_history_refresh(&view, &bad, error, sizeof(error)) < 0);
    assert(view.log_end == original.offset && view.next_seq == original.next_seq &&
           !strcmp(view.prev_sha256, original.prev_sha256));
    assert(snag_session_history_observe(&source, &incomplete, error, sizeof(error)) < 0);
    assert(
        snag_session_history_observe(&view, &incomplete, error, sizeof(error)) == 0 && !incomplete);
    assert(view.log_end == tail.offset && view.next_seq == tail.next_seq &&
           !strcmp(view.prev_sha256, tail.prev_sha256));
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) == 0);
    assert(snag_session_history_refresh(&view, &original, error, sizeof(error)) < 0 &&
           errno == ESTALE);
    struct snag_journal_cursor cursor = original;
    struct forward_scan scan = {.next = original.next_seq};
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == tail.next_seq);
    snag_session_close(&view);
    assert(write(source.log_fd, "{unfinished", 11u) == 11);
    assert(snag_session_history_snapshot(
               store, &view, source.id, &incomplete, error, sizeof(error)) == 0 &&
           incomplete);
    assert(view.log_end == tail.offset && view.next_seq == tail.next_seq);
    assert(snag_seek(source.log_fd, 0, SEEK_END) == tail.offset + 11);
    assert(
        snag_session_history_observe(&view, &incomplete, error, sizeof(error)) == 0 && incomplete);
    assert(snag_seek(source.log_fd, 0, SEEK_END) == tail.offset + 11);
    assert(snag_truncate(source.log_fd, tail.offset) == 0);
    assert(
        snag_session_history_observe(&view, &incomplete, error, sizeof(error)) == 0 && !incomplete);
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) == 0);
    /* Replacement with even an identical prefix invalidates cached page identity. */
    assert(renameat(source.dir_fd, "events.jsonl", source.dir_fd, "original-events") == 0);
    int replacement = openat(source.dir_fd, "events.jsonl", O_WRONLY | O_CREAT | O_EXCL, 0600);
    char *bytes = malloc((size_t)tail.offset);
    assert(replacement >= 0 && bytes);
    assert(pread(source.log_fd, bytes, (size_t)tail.offset, 0) == tail.offset);
    assert(write(replacement, bytes, (size_t)tail.offset) == tail.offset);
    assert(close(replacement) == 0);
    free(bytes);
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) < 0 && errno == ESTALE);
    assert(snag_session_history_observe(&view, &incomplete, error, sizeof(error)) < 0 &&
           errno == ESTALE);
    assert(unlinkat(source.dir_fd, "events.jsonl", 0) == 0);
    assert(renameat(source.dir_fd, "original-events", source.dir_fd, "events.jsonl") == 0);
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) == 0);
    /* Snapshot mode leaves an incomplete first record byte-for-byte intact. */
    assert(snag_truncate(source.log_fd, 0) == 0);
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) < 0 && errno == ESTALE);
    snag_session_close(&view);
    assert(write(source.log_fd, "{unfinished", 11u) == 11);
    assert(snag_session_history_snapshot(
               store, &view, source.id, &incomplete, error, sizeof(error)) == 0 &&
           incomplete && !view.log_end && view.next_seq == 1u);
    assert(snag_seek(source.log_fd, 0, SEEK_END) == 11);
    snag_session_close(&view);
    assert_session_lock_retained(&source, "after snapshot and refresh");
    snag_session_close(&source);
}

static void
test_reverse_history(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    for (size_t i = 0u; i < 140u; ++i)
        commit_event(&session, "effort_changed",
            change_data(
                "old_effort", i % 2u ? "low" : "high", "new_effort", i % 2u ? "high" : "low"));
    for (size_t phase = 0u; phase < 3u; ++phase) {
        uint64_t next, original_seq = session.next_seq;
        int64_t original_end = session.log_end;
        struct reverse_scan scan = {.next = original_seq, .limit = SIZE_MAX};
        assert(snag_session_each_event_reverse(
                   &session, 0u, SIZE_MAX, reverse_event, &scan, &next, error, sizeof(error)) == 0);
        assert(!next && scan.count == original_seq - 1u && scan.next == 1u);
        /* Exercise every binary-search boundary without the derived cursor. */
        for (uint64_t before = 2u; before < original_seq; ++before) {
            session.history_cursor = (struct snag_journal_cursor){0};
            scan = (struct reverse_scan){.next = before, .limit = SIZE_MAX};
            assert(snag_session_each_event_reverse(&session, before, 1u, reverse_event, &scan,
                       &next, error, sizeof(error)) == 0);
            assert(scan.count == 1u && scan.next == before - 1u);
            assert(next == (before == 2u ? 0u : before - 1u));
        }
        /* A callback pause leaves the unreturned record eligible. */
        scan = (struct reverse_scan){.next = original_seq, .limit = 2u};
        assert(snag_session_each_event_reverse(
                   &session, 0u, SIZE_MAX, reverse_event, &scan, &next, error, sizeof(error)) == 0);
        assert(next == original_seq - 2u && scan.count == 2u);
        struct snag_journal_cursor saved = session.history_cursor;
        scan = (struct reverse_scan){.next = next, .limit = SIZE_MAX, .cancel = true};
        uint64_t resume = next;
        assert(snag_session_each_event_reverse(
                   &session, resume, 1u, reverse_event, &scan, &next, error, sizeof(error)) < 0 &&
               errno == ECANCELED);
        assert(saved.offset == session.history_cursor.offset &&
               saved.next_seq == session.history_cursor.next_seq &&
               !strcmp(saved.prev_sha256, session.history_cursor.prev_sha256));
        scan.cancel = false;
        assert(snag_session_each_event_reverse(
                   &session, resume, 1u, reverse_event, &scan, &next, error, sizeof(error)) == 0);
        assert(next == resume - 1u && scan.count == 1u);
        assert(session.next_seq == original_seq && session.log_end == original_end);
        if (!phase) {
            assert(legacy_fixture_persist(store, &session, error, sizeof(error)) == 0);
            assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
        } else if (phase == 1u) {
            snag_session_close(&session);
            assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
        }
    }
    /* Damage a requested record, not an unrelated prefix: never return it. */
    int writer = openat(session.dir_fd, "events.jsonl", O_WRONLY | O_CLOEXEC);
    assert(writer >= 0);
    unsigned char original;
    assert(pread(session.log_fd, &original, 1u, session.checkpoint_offset) == 1);
    assert(pwrite(writer, "X", 1u, session.checkpoint_offset) == 1);
    struct reverse_scan scan = {.next = session.next_seq, .limit = SIZE_MAX};
    uint64_t next;
    assert(snag_session_each_event_reverse(
               &session, 0u, 1u, reverse_event, &scan, &next, error, sizeof(error)) < 0 &&
           !scan.count);
    assert(pwrite(writer, &original, 1u, session.checkpoint_offset) == 1);
    assert(close(writer) == 0);
    assert(snag_session_each_event_reverse(
               &session, 0u, 1u, reverse_event, &scan, &next, error, sizeof(error)) == 0 &&
           scan.count == 1u);
    snag_session_close(&session);

    /* A self-consistent suffix is not the beginning of a complete journal. */
    assert(legacy_fixture_create(
               store, &session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    writer = openat(session.dir_fd, "events.jsonl", O_WRONLY | O_TRUNC | O_CLOEXEC);
    assert(writer >= 0);
    char hash[SNAG_SHA256_HEX_LEN + 1u];
    memset(hash, '0', SNAG_SHA256_HEX_LEN);
    hash[SNAG_SHA256_HEX_LEN] = '\0';
    legacy_event(writer, session.id, 2u, hash, "effort_changed",
        change_data("old_effort", "high", "new_effort", "low"));
    legacy_event(writer, session.id, 3u, hash, "effort_changed",
        change_data("old_effort", "low", "new_effort", "high"));
    assert(close(writer) == 0);
    session.log_end = lseek(session.log_fd, 0, SEEK_END);
    session.next_seq = 4u;
    memcpy(session.prev_sha256, hash, sizeof(hash));
    scan = (struct reverse_scan){.next = session.next_seq, .limit = SIZE_MAX};
    assert(snag_session_each_event_reverse(
               &session, 0u, SIZE_MAX, reverse_event, &scan, &next, error, sizeof(error)) < 0 &&
           scan.count == 1u);
    snag_session_close(&session);
}

static void
test_legacy_journal(struct snag_store *store, const char *cwd)
{
    char error[256], id[SNAG_ID_HEX_LEN + 1u], hash[SNAG_SHA256_HEX_LEN + 1u];
    char agent_path[4096], sha[SNAG_SHA256_HEX_LEN + 1u];
    const char *turn_id = "0123456789abcdef0123456789abcdef";
    struct snag_session session;
    int dir, fd;

    memset(sha, 'a', SNAG_SHA256_HEX_LEN);
    sha[SNAG_SHA256_HEX_LEN] = '\0';
    /* Instruction metadata is paths and digests only: no file has to exist. */
    assert(snprintf(agent_path, sizeof(agent_path), "%s/AGENTS.md", cwd) > 0);

    snag_session_init(&session);
    assert(legacy_fixture_create(
               store, &session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    snag_session_close(&session);

    dir = openat(store->sessions_fd, id, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    fd = openat(dir, "events.jsonl", O_WRONLY | O_TRUNC | O_CLOEXEC);
    assert(fd >= 0);
    memset(hash, '0', SNAG_SHA256_HEX_LEN);
    hash[SNAG_SHA256_HEX_LEN] = '\0';
    /* Format 2: the removed workspace field is the session's directory. */
    legacy_event(fd, id, 1u, hash, "session_created",
        checked_json(json_pack("{s:s,s:s,s:s,s:i,s:s,s:s}", "default_effort", "high",
            "default_model", "model", "default_provider", "default", "format", 2, "protocol",
            "responses", "workspace", cwd)));
    /* Workspace-era turn: no read_only, no per-turn execution limits and
       object-shaped instruction metadata. */
    legacy_event(fd, id, 2u, hash, "turn_started",
        checked_json(json_pack(
            "{s:{s:s,s:s,s:s,s:s,s:s,s:i,s:i,s:i},s:s,s:[{s:i,s:s,s:s}],s:n,s:n,s:s,s:s,s:i,s:s}",
            "config", "capability_version", SNAJPAGENT_CAPABILITY_VERSION, "effort", "high",
            "model", "model", "provider", "default", "profile_id", SNAJPAGENT_PROFILE_ID,
            "prompt_schema", 1, "replay_schema", 1, "tool_schema", 1, "input_kind", "direct",
            "instructions", "bytes", 16298, "path", agent_path, "sha256", sha, "queue_id",
            "queue_seq", "text", "legacy", "turn_id", turn_id, "turn_number", 1, "workspace",
            cwd)));
    /* A record whose historical shape is no longer reconstructible contributes
       no state instead of making the session unloadable. */
    legacy_event(fd, id, 3u, hash, "tool_finished",
        checked_json(
            json_pack("{s:s,s:{s:s,s:s},s:s}", "call_id", "fedcba9876543210fedcba9876543210",
                "result", "status", "running", "handle", turn_id, "turn_id", turn_id)));
    assert(close(fd) == 0);
    assert(close(dir) == 0);

    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.legacy_journal);
    assert(strcmp(session.cwd, cwd) == 0);
    assert(strcmp(session.default_model, "model") == 0);
    assert(strcmp(session.default_effort, "high") == 0);
    assert(session.active_turn && session.turn_count == 1u);
    assert(session.max_parallel_commands == 4u && session.parallel_tool_calls);
    assert(!session.active_read_only);
    struct reverse_scan scan = {.next = session.next_seq, .limit = SIZE_MAX};
    uint64_t next;
    assert(snag_session_each_event_reverse(
               &session, 0u, SIZE_MAX, reverse_event, &scan, &next, error, sizeof(error)) == 0);
    assert(!next && scan.count == session.next_seq - 1u);
    snag_session_close(&session);
}

static void
test_pending_session(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char id[SNAG_ID_HEX_LEN + 1u], error[256];
    struct stat st;
    size_t count = 0u;
    int64_t end;

    snag_session_init(&session);
    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    assert(session.pending_log && session.log_fd == -1 && session.dir_fd == -1);
    assert(fstatat(store->sessions_fd, id, &st, 0) < 0 && errno == ENOENT);
    snag_session_close(&session);
    assert(fstatat(store->sessions_fd, id, &st, 0) < 0 && errno == ENOENT);

    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    assert(snag_session_commit(&session, "model_selection_changed",
               json_pack("{s:s,s:s,s:s,s:s,s:s,s:s}", "old_provider", "default", "new_provider",
                   "default", "old_model", "model", "new_model", "selected", "old_effort", "high",
                   "new_effort", "low"),
               NULL, error, sizeof(error)) == 0);
    assert(snag_session_each_event(&session, count_event, &count, error, sizeof(error)) == 0 &&
           count == 2u);
    memcpy(id, session.id, sizeof(id));
    end = session.log_end;
    /* Failed publication must leave the complete in-memory session retryable. */
    assert(mkdirat(store->sessions_fd, id, 0700) == 0);
    assert(snag_session_persist(store, &session, error, sizeof(error)) < 0);
    assert(session.pending_log && session.log_end == end && session.next_seq == 3u);
    assert(unlinkat(store->sessions_fd, id, AT_REMOVEDIR) == 0);
    assert(snag_session_persist(store, &session, error, sizeof(error)) == 0);
    assert(session.binary && !session.pending_log && session.log_fd >= 0);
    assert(fstat(session.log_fd, &st) == 0 && st.st_size == session.log_end);
    end = session.log_end;
    uint64_t published_next = session.next_seq;
    assert(session.checkpoint_seq && published_next == session.checkpoint_seq + 1u);
    assert(snag_session_persist(store, &session, error, sizeof(error)) == 0);
    assert(session.log_end == end && session.next_seq == published_next);
    snag_session_close(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.binary && session.next_seq == published_next && session.log_end == end);
    assert(strcmp(session.default_model, "selected") == 0);
    assert(strcmp(session.default_effort, "low") == 0);
    count = 0u;
    assert(snag_session_each_event(&session, count_event, &count, error, sizeof(error)) == 0 &&
           count == 2u);
    int history = openat(session.dir_fd, "prompt_history", O_CREAT | O_WRONLY, 0600);
    assert(history >= 0 && write(history, "session-only\n", 13u) == 13);
    assert(close(history) == 0);
    id[8] = '\0';
    assert(snag_session_delete(store, &session, id, NULL, error, sizeof(error)) == 0);
    snag_session_close(&session);
}

static void
test_upload_staging_lifecycle(struct snag_store *store, const char *cwd)
{
    static const char stage[] = "upload-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    static const char leaf[] = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    struct snag_session session;
    json_t *asset = NULL;
    char id[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
    int stage_fd, file_fd;
    struct stat st;

    snag_session_init(&session);
    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    assert(snag_session_persist(store, &session, error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    assert(snag_media_save(session.dir_fd, "retained", 8u, "application/octet-stream", &asset,
               error, sizeof(error)) == 0);
    assert(mkdirat(session.dir_fd, stage, 0700) == 0);
    stage_fd = openat(session.dir_fd, stage, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(stage_fd >= 0);
    file_fd = openat(stage_fd, leaf, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(file_fd >= 0 && write(file_fd, "partial", 7u) == 7);
    assert(close(file_fd) == 0 && close(stage_fd) == 0);
    snag_session_close(&session);

    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(fstatat(session.dir_fd, stage, &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
    assert(snag_media_verify(session.dir_fd, asset, NULL, NULL, error, sizeof(error)) == 0);

    /* Unknown content in a stage is not operation-owned: fail closed. */
    assert(mkdirat(session.dir_fd, stage, 0700) == 0);
    stage_fd = openat(session.dir_fd, stage, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(stage_fd >= 0);
    assert(symlinkat("../meta.json", stage_fd, leaf) == 0);
    snag_session_close(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) < 0);
    assert(fstatat(session.dir_fd, stage, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode));
    assert(fstatat(stage_fd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode));
    snag_session_close(&session);
    assert(unlinkat(stage_fd, leaf, 0) == 0 && close(stage_fd) == 0);
    stage_fd = openat(store->sessions_fd, id, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(stage_fd >= 0);
    assert(unlinkat(stage_fd, stage, AT_REMOVEDIR) == 0 && close(stage_fd) == 0);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(snag_media_verify(session.dir_fd, asset, NULL, NULL, error, sizeof(error)) == 0);

    /* A second crash leaves staging behind just before the delete path. */
    assert(mkdirat(session.dir_fd, stage, 0700) == 0);
    stage_fd = openat(session.dir_fd, stage, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(stage_fd >= 0);
    file_fd = openat(stage_fd, leaf, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(file_fd >= 0 && close(file_fd) == 0 && close(stage_fd) == 0);
    id[8] = '\0';
    assert(snag_session_delete(store, &session, id, NULL, error, sizeof(error)) == 0);
    snag_session_close(&session);
    json_decref(asset);
}

static void
test_goal_wait_channel(struct snag_store *store, const char *cwd)
{
    struct snag_session session, restored;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    const char *goal = "12121212121212121212121212121212";
    snag_session_init(&session);
    assert(!snag_session_create(
        store, &session, cwd, "default", "model", "high", error, sizeof(error)));
    memcpy(id, session.id, sizeof(id));
    commit_event(&session, "goal_started", goal_started_data(goal, "wait for the reply"));
    int64_t end = session.log_end;
    assert(snag_session_commit(&session, "goal_blocked",
               json_pack("{s:s,s:s,s:s,s:s}", "goal_id", goal, "actor", "model", "reason",
                   "reply missing", "wait_for", "irc: missing-peer"),
               NULL, error, sizeof(error)) < 0);
    assert(session.log_end == end && session.goal_status == SNAG_GOAL_ACTIVE);
    commit_event(&session, "goal_blocked",
        json_pack("{s:s,s:s,s:s,s:s}", "goal_id", goal, "actor", "model", "reason", "reply missing",
            "wait_for", "irc: team/secretary"));
    assert(!strcmp(snag_goal_wait_for(&session), "irc: team/secretary"));
    json_t *state = snag_checkpoint_state_encode(&session);
    assert(state && !snag_checkpoint_state_decode(state, &restored));
    assert(!strcmp(snag_goal_wait_for(&restored), "irc: team/secretary"));
    snag_session_close(&restored);
    json_decref(state);
    assert(!snag_session_checkpoint(&session, error, sizeof(error)));
    snag_session_close(&session);
    assert(!snag_session_open(store, &session, id, error, sizeof(error)));
    assert(session.checkpoint_seq && !strcmp(snag_goal_wait_for(&session), "irc: team/secretary"));
    commit_event(&session, "goal_resumed", json_pack("{s:s}", "goal_id", goal));
    assert(!json_object_get(session.strings, "goal_wait_for"));
    commit_event(
        &session, "goal_blocked", goal_reason_data(goal, "model", "reason", "old blocker"));
    assert(strstr(snag_goal_wait_for(&session), "unspecified"));
    state = snag_checkpoint_state_encode(&session);
    assert(state && !snag_checkpoint_state_decode(state, &restored));
    assert(strstr(snag_goal_wait_for(&restored), "unspecified"));
    snag_session_close(&restored);
    json_t *strings = json_object_get(state, "strings");
    assert(!json_object_set_new(strings, "goal_wait_for", json_string("bogus")));
    assert(snag_checkpoint_state_decode(state, &restored) < 0);
    snag_session_close(&restored);
    json_decref(state);
    snag_session_close(&session);
}

static void
test_update_goal_resume_checkpoint(struct snag_store *store, const char *cwd)
{
    const char *goal = "12121212121212121212121212121212";
    for (unsigned int due = 0u; due < 2u; ++due) {
        struct snag_session session;
        char error[256];
        snag_session_init(&session);
        assert(!snag_session_create(
            store, &session, cwd, "default", "model", "high", error, sizeof(error)));
        assert(session.binary && session.checkpoint_seq);
        commit_event(&session, "goal_started", goal_started_data(goal, "checkpoint goal"));

        /* A pause can end immediately before or at the maintenance threshold.
         * Closure events do not advance the checkpoint themselves. */
        const uint64_t pause = session.checkpoint_seq + 127u + due;
        while (session.next_seq < pause)
            commit_event(&session, "goal_lock_changed", goal_lock_data(goal, !session.goal_locked));
        commit_event(&session, "goal_paused",
            goal_reason_data(goal, NULL, "reason", "turn_stopped"));

        struct snag_journal_cursor verified = {
            .next_seq = session.next_seq,
            .offset = session.log_end,
        };
        memcpy(verified.prev_sha256, session.prev_sha256, sizeof(verified.prev_sha256));
        uint64_t seq = 0u;
        assert(snag_session_commit_goal_resume_at(&session, json_pack("{s:s}", "goal_id", goal),
                   &verified, &seq, error, sizeof(error)) == (int)due);
        assert(session.log_end > verified.offset);
        if (due) {
            assert(!seq && session.goal_status == SNAG_GOAL_PAUSED);
            assert(session.checkpoint_seq == verified.next_seq &&
                session.next_seq == verified.next_seq + 1u);
        } else {
            assert(seq == verified.next_seq && session.goal_status == SNAG_GOAL_ACTIVE);
            assert(session.checkpoint_seq == seq + 1u && session.next_seq == seq + 2u);
        }
        snag_session_close(&session);
    }
}

static void
test_inactive_goal_replacement(struct snag_store *store, const char *cwd)
{
    const char *goal = "13131313131313131313131313131313";
    const char *replacement = "14141414141414141414141414141414";

    for (unsigned blocked = 0u; blocked < 2u; ++blocked) {
        struct snag_session session;
        char error[256];
        char id[SNAG_ID_HEX_LEN + 1u];
        enum snag_goal_status status = blocked ? SNAG_GOAL_BLOCKED : SNAG_GOAL_PAUSED;
        snag_session_init(&session);
        assert(!snag_session_create(
            store, &session, cwd, "default", "model", "high", error, sizeof(error)));
        memcpy(id, session.id, sizeof(id));
        commit_event(&session, "goal_started", goal_started_data(goal, "original objective"));
        if (blocked) {
            commit_event(&session, "goal_blocked",
                json_pack("{s:s,s:s,s:s,s:s}", "goal_id", goal, "actor", "model", "reason",
                    "reply missing", "wait_for", "irc: team/secretary"));
        } else {
            commit_event(&session, "goal_paused",
                goal_reason_data(goal, NULL, "reason", "user"));
        }

        /* A replacement cannot bypass the operator's wording lock. */
        commit_event(&session, "goal_lock_changed", goal_lock_data(goal, true));
        int64_t end = session.log_end;
        assert(snag_session_commit(&session, "goal_replaced",
                   goal_replaced_data(goal, replacement, "model", "expanded objective"), NULL,
                   error, sizeof(error)) < 0);
        assert(session.log_end == end && session.goal_status == status && session.goal_locked);
        assert(!strcmp(session.goal_id, goal));
        assert(!strcmp(session.goal_prompt, "original objective"));
        commit_event(&session, "goal_lock_changed", goal_lock_data(goal, false));

        /* Editing an unfinished objective preserves its pause/block and lineage. */
        commit_event(&session, "goal_replaced",
            goal_replaced_data(goal, replacement, "model", "expanded objective"));
        assert(session.goal_status == status && !session.goal_locked);
        assert(!strcmp(session.goal_id, replacement));
        assert(!strcmp(session.goal_parent_id, goal));
        assert(!strcmp(session.goal_prompt, "expanded objective"));
        assert(session.goal_revision == 1u && session.goal_turn_count == 0u);
        if (blocked) {
            assert(!strcmp(session.goal_blocker, "reply missing"));
            assert(!strcmp(snag_goal_wait_for(&session), "irc: team/secretary"));
        } else {
            assert(!session.goal_blocker);
        }

        /* Both journal replay and checkpoint restoration retain the stopped state. */
        snag_session_close(&session);
        assert(!snag_session_open(store, &session, id, error, sizeof(error)));
        assert(session.goal_status == status && !strcmp(session.goal_id, replacement));
        assert(!strcmp(session.goal_parent_id, goal));
        assert(!snag_session_checkpoint(&session, error, sizeof(error)));
        snag_session_close(&session);
        assert(!snag_session_open(store, &session, id, error, sizeof(error)));
        assert(session.checkpoint_seq && session.goal_status == status);
        assert(!strcmp(session.goal_prompt, "expanded objective"));
        if (blocked) {
            assert(!strcmp(session.goal_blocker, "reply missing"));
            assert(!strcmp(snag_goal_wait_for(&session), "irc: team/secretary"));
        }
        snag_session_close(&session);
    }
}

static void
test_retry_and_service_tier(struct snag_store *store, const char *cwd)
{
    struct snag_session session, restored;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(snag_session_create(
               store, &session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    json_t *state = snag_checkpoint_state_encode(&session);
    assert(state && snag_checkpoint_state_decode(state, &restored) == 0);
    assert(!restored.service_tier && !restored.retry_auto);
    snag_session_close(&restored);
    json_decref(state);
    commit_event(&session, "retry_auto_changed", json_pack("{s:s}", "value", "off"));
    commit_event(&session, "service_tier_changed", json_pack("{s:s}", "value", "priority"));
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.checkpoint_seq && !strcmp(session.service_tier, "priority"));
    assert(!strcmp(session.retry_auto, "off"));
    int64_t end = session.log_end;
    assert(snag_session_commit(&session, "retry_auto_changed",
               json_pack("{s:s}", "value", "unknown"), NULL, error, sizeof(error)) < 0);
    assert(session.log_end == end && !strcmp(session.retry_auto, "off"));
    assert(snag_session_commit(&session, "service_tier_changed",
               json_pack("{s:s}", "value", "unknown"), NULL, error, sizeof(error)) < 0);
    assert(session.log_end == end && !strcmp(session.service_tier, "priority"));
    commit_event(&session, "service_tier_changed", json_pack("{s:s}", "value", "ultrafast"));
    state = snag_checkpoint_state_encode(&session);
    assert(state && snag_checkpoint_state_decode(state, &restored) == 0);
    assert(!strcmp(restored.service_tier, "ultrafast"));
    snag_session_close(&restored);
    assert(state && json_object_set_new(
                        state, "strings", json_copy(json_object_get(state, "strings"))) == 0);
    assert(
        json_object_set_new(json_object_get(state, "strings"), "service_tier", json_true()) == 0);
    assert(snag_checkpoint_state_decode(state, &restored) < 0);
    snag_session_close(&restored);
    assert(json_object_set_new(
               json_object_get(state, "strings"), "service_tier", json_string("ultrafast")) == 0);
    assert(json_object_set_new(json_object_get(state, "strings"), "retry_auto", json_true()) == 0);
    assert(snag_checkpoint_state_decode(state, &restored) < 0);
    snag_session_close(&restored);
    json_decref(state);
    commit_event(&session, "retry_auto_changed", json_pack("{s:s}", "value", "on"));
    commit_event(&session, "service_tier_changed", json_pack("{s:s}", "value", "default"));
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(!strcmp(session.service_tier, "default"));
    assert(!strcmp(session.retry_auto, "on"));
    id[8] = '\0';
    assert(snag_session_delete(store, &session, id, NULL, error, sizeof(error)) == 0);
    snag_session_close(&session);
}

static int
irc_checkpoint_revision(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    (void)opaque;
    (void)state;
    (void)seq;
    (void)error;
    (void)error_size;
    if (!strcmp(type, "session_checkpoint"))
        assert(json_integer_value(json_object_get(data, "snapshot_v")) == 3);
    return 0;
}

static void
test_irc_conversation_checkpoint(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    struct snag_irc_event event = {.routed = true,
        .kind = SNAG_IRC_MESSAGE,
        .timestamp_ms = 1u,
        .endpoint = "localhost:6667",
        .nick = "peer",
        .text = "operator private message",
        .route = {.connection = "11111111111111111111111111111111",
            .conversation = "22222222222222222222222222222222",
            .generation = 1u,
            .identity = SNAG_IRC_OPERATOR,
            .kind = SNAG_IRC_QUERY,
            .peer = "peer",
            .target = "operator"}};

    snag_session_init(&session);
    assert(snag_session_create(
               store, &session, cwd, "default", "model", "default", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    assert(!session.irc_received_seq && !session.irc_message_count);
    const char *conversation = event.route.conversation;
    uint64_t first = session.next_seq - 1u;
    event.kind = SNAG_IRC_NICK;
    strcpy(event.route.peer, "renamed");
    strcpy(event.text, "renamed");
    commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    const json_t *activity =
        json_object_get(json_object_get(session.irc_activity, "items"), conversation);
    assert(json_integer_value(json_object_get(activity, "received")) == 1);
    assert(json_integer_value(json_object_get(activity, "incoming")) == (json_int_t)first);
    assert(json_integer_value(json_object_get(activity, "seq")) == (json_int_t)first);
    event.kind = SNAG_IRC_MESSAGE;
    strcpy(event.nick, "renamed");
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
    json_t *before = snag_checkpoint_state_encode(&session);
    assert(before && json_is_object(json_object_get(before, "irc_conversations")));
    assert(json_equal(session.irc_activity, json_object_get(before, "irc_activity")));
    struct snag_session legacy;
    snag_session_init(&legacy);
    json_t *old_state = json_deep_copy(before);
    assert(old_state && json_object_del(old_state, "irc_activity") == 0);
    assert(snag_checkpoint_state_decode(old_state, &legacy) == 0);
    assert(!legacy.irc_activity && legacy.irc_conversations);
    json_t *gap = snag_irc_activity_update(NULL, &event, legacy.next_seq, legacy.next_seq - 1u);
    assert(gap &&
           json_integer_value(json_object_get(gap, "after")) == (json_int_t)(legacy.next_seq - 1u));
    json_decref(gap);
    json_decref(old_state);
    snag_session_close(&legacy);
    assert(snag_session_each_event(&session, irc_checkpoint_revision, NULL, error, sizeof(error)) ==
           0);
    assert(snag_session_commit(&session, "session_checkpoint",
               json_pack(
                   "{s:O,s:n,s:i,s:i}", "state", before, "context", "snapshot_v", 1, "format", 4),
               NULL, error, sizeof(error)) < 0);
    json_t *damaged = json_deep_copy(before);
    assert(damaged && json_object_del(damaged, "irc_conversations") == 0);
    assert(snag_session_commit(&session, "session_checkpoint",
               json_pack(
                   "{s:o,s:n,s:i,s:i}", "state", damaged, "context", "snapshot_v", 3, "format", 4),
               NULL, error, sizeof(error)) < 0);

    /* The staged directory must roll back with a failed durable append. */
    struct rlimit saved, limited;
    int64_t end = session.log_end;
    assert(getrlimit(RLIMIT_FSIZE, &saved) == 0);
    limited = saved;
    limited.rlim_cur = (rlim_t)end + 16u;
    void (*old)(int) = signal(SIGXFSZ, SIG_IGN);
    assert(old != SIG_ERR && setrlimit(RLIMIT_FSIZE, &limited) == 0);
    strcpy(event.text, "failed append");
    int failed = snag_session_commit(
        &session, "irc_event_v2", snag_irc_event_data(&event), NULL, error, sizeof(error));
    assert(setrlimit(RLIMIT_FSIZE, &saved) == 0 && signal(SIGXFSZ, old) != SIG_ERR);
    assert(failed < 0 && session.log_end == end &&
           json_equal(session.irc_conversations, json_object_get(before, "irc_conversations")));
    assert(json_equal(session.irc_activity, json_object_get(before, "irc_activity")));
    /* The native worker retains its exact unacknowledged transaction. Retry
     * that event after the test-owned file limit is lifted before new work. */
    if (session.binary) commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    strcpy(event.text, "after checkpoint");
    commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    json_t *after = snag_checkpoint_state_encode(&session);
    assert(after && !json_equal(json_object_get(before, "irc_conversations"),
                        json_object_get(after, "irc_conversations")));
    activity = json_object_get(json_object_get(session.irc_activity, "items"), conversation);
    assert(json_integer_value(json_object_get(activity, "received")) == (session.binary ? 3 : 2));
    assert(json_integer_value(json_object_get(activity, "incoming")) ==
           (json_int_t)(session.next_seq - 1u));
    json_t *bad_state = json_deep_copy(after);
    json_t *bad_activity = json_object_get(
        json_object_get(json_object_get(bad_state, "irc_activity"), "items"), conversation);
    assert(json_object_set_new(bad_activity, "received", json_integer(INT64_MAX)) == 0);
    snag_session_init(&legacy);
    assert(snag_checkpoint_state_decode(bad_state, &legacy) < 0);
    snag_session_close(&legacy);
    json_decref(bad_state);

    /* Outgoing receipts and replayed history must not inflate unread counts. */
    event.local = true;
    event.route.direction = SNAG_IRC_OUTGOING;
    event.route.delivery = SNAG_IRC_WRITTEN;
    strcpy(event.route.send, "33333333333333333333333333333333");
    commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    event.local = false;
    event.route.delivery = SNAG_IRC_ACKNOWLEDGED;
    commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    event.route.direction = SNAG_IRC_INCOMING;
    event.route.delivery = SNAG_IRC_DELIVERY_NONE;
    event.route.send[0] = 0;
    event.historical = true;
    commit_event(&session, "irc_event_v2", snag_irc_event_data(&event));
    event.historical = false;
    activity = json_object_get(json_object_get(session.irc_activity, "items"), conversation);
    assert(json_integer_value(json_object_get(activity, "received")) == (session.binary ? 3 : 2));
    assert(json_integer_value(json_object_get(activity, "seq")) ==
           (json_int_t)(session.next_seq - 2u));
    json_decref(after);
    after = snag_checkpoint_state_encode(&session);
    assert(after);

    /* A conversation cannot silently acquire another local identity. */
    event.route.identity = SNAG_IRC_AGENT;
    uint64_t next = session.next_seq;
    assert(snag_session_commit(&session, "irc_event_v2", snag_irc_event_data(&event), NULL, error,
               sizeof(error)) < 0 &&
           session.next_seq == next);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    json_t *restored = snag_checkpoint_state_encode(&session);
    assert(restored && json_equal(json_object_get(after, "irc_conversations"),
                           json_object_get(restored, "irc_conversations")));
    assert(json_equal(
        json_object_get(after, "irc_activity"), json_object_get(restored, "irc_activity")));
    if (session.binary)
        assert(!session.checkpoint_state && session.checkpoint_seq);
    else
        assert(json_equal(json_object_get(before, "irc_conversations"),
            json_object_get(session.checkpoint_state, "irc_conversations")));
    json_decref(restored);
    json_decref(after);
    json_decref(before);
    snag_session_close(&session);
}

static void
test_checkpoint_optional_download_queue(const char *cwd)
{
    struct snag_session session, restored;
    struct snag_store storage, *store = &storage;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    json_t *state;

    /* The last-session assertion needs its own catalogue: prior fixtures can
     * have equal or later monotonic event times within the same millisecond. */
    char *root = snag_path_join(cwd, "legacy-checkpoint");
    assert(root && mkdir(root, 0700) == 0);
    snag_store_init(store);
    assert(snag_store_open(store, root, error, sizeof(error)) == 0);
    snag_session_init(&session);
    assert(legacy_fixture_create(
               store, &session, cwd, "default", "model", "default", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    state = snag_checkpoint_state_encode(&session);
    assert(state && json_object_del(state, "download_queue") == 0);
    /* Old checkpoints have six control slots, before explicit reload existed. */
    assert(json_array_remove(json_object_get(state, "control_seq"), 6u) == 0);
    assert(json_object_set_new(state, "archived", json_true()) == 0);
    /* Retired archive flags in old checkpoints have no selection effect. */
    /* Earlier snapshot-v1 writers predate the download outbox. Their verified
     * checkpoints still carry every required field of the original format. */
    commit_event(&session, "session_checkpoint",
        checked_json(json_pack(
            "{s:o,s:n,s:i,s:i}", "state", state, "context", "snapshot_v", 1, "format", 4)));
    commit_event(&session, "effort_changed",
        checked_json(json_pack("{s:s,s:s}", "old_effort", "default", "new_effort", "high")));
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(!session.download_queue && !strcmp(session.default_effort, "high"));
    assert(!session.name);
    char last[SNAG_ID_HEX_LEN + 1u];
    assert(snag_store_find_last(store, last, error, sizeof(error)) == 0);
    assert(strcmp(last, id) == 0);
    assert(snag_session_commit(&session, "session_archived",
               checked_json(json_pack("{s:s}", "origin", "user")), NULL, error, sizeof(error)) < 0);
    assert(snag_session_commit(&session, "control_requested",
               checked_json(json_pack("{s:i}", "control", 8)), NULL, error, sizeof(error)) < 0);
    commit_event(&session, "session_named", checked_json(json_pack("{s:s}", "name", "lead")));
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.name && !strcmp(session.name, "lead"));

    state = snag_checkpoint_state_encode(&session);
    assert(state);
    assert(json_object_set_new(state, "download_queue", json_object()) == 0);
    assert(snag_checkpoint_state_decode(state, &restored) < 0);
    snag_session_close(&restored);
    assert(json_object_set_new(state, "download_queue", json_null()) == 0);
    assert(snag_checkpoint_state_decode(state, &restored) == 0);
    assert(restored.name && !strcmp(restored.name, "lead"));
    snag_session_close(&restored);
    assert(json_object_set_new(state, "download_queue", json_array()) == 0);
    assert(snag_checkpoint_state_decode(state, &restored) == 0);
    assert(json_array_append_new(restored.download_queue, json_object()) == 0);
    assert(json_array_size(json_object_get(state, "download_queue")) == 0u);
    snag_session_close(&restored);
    assert(json_object_del(state, "pending_input") == 0);
    assert(snag_checkpoint_state_decode(state, &restored) < 0);
    snag_session_close(&restored);
    json_decref(state);
    snag_session_close(&session);
    snag_store_close(store);
    free(root);
}

static void
test_one_file_checkpoint(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(snag_session_prepare(
               &session, cwd, "default", "model", "default", error, sizeof(error)) == 0);
    assert(legacy_fixture_persist(store, &session, error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    for (unsigned int i = 0u; i < 130u; ++i) {
        const char *old = i % 2u ? "high" : "default";
        const char *next = i % 2u ? "default" : "high";
        commit_event(&session, "effort_changed",
            checked_json(json_pack("{s:s,s:s}", "old_effort", old, "new_effort", next)));
    }
    assert(session.checkpoint_seq && session.checkpoint_offset > 0);
    /* A managed-process cursor starts after the checkpoint and verifies its
     * own hash chain without replaying or assuming a zero checkpoint pointer. */
    struct snag_process_state cursor = {0};
    cursor.log_offset = (uint64_t)session.log_end;
    cursor.log_seq = session.next_seq;
    memcpy(cursor.log_hash, session.prev_sha256, sizeof(cursor.log_hash));
    commit_event(&session, "effort_changed",
        checked_json(json_pack("{s:s,s:s}", "old_effort", "default", "new_effort", "high")));
    size_t tail_count = 0u;
    assert(snag_session_each_event_since(
               &session, &cursor, count_cursor_event, &tail_count, error, sizeof(error)) == 0 &&
           tail_count == 1u);
    commit_event(&session, "effort_changed",
        checked_json(json_pack("{s:s,s:s}", "old_effort", "high", "new_effort", "default")));
    assert(faccessat(session.dir_fd, "checkpoint.json", F_OK, 0) < 0 && errno == ENOENT);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.checkpoint_seq && strcmp(session.default_effort, "default") == 0);
    /* The recovered state and context come from one checkpoint record, not a
     * whole-file verification pass; old prefix corruption is found only by an
     * explicit full-history request. Restore this fixture's byte afterwards. */
    unsigned char original;
    assert(pread(session.log_fd, &original, 1u, 0) == 1);
    unsigned char changed = original == 'X' ? 'Y' : 'X';
    int writer = openat(session.dir_fd, "events.jsonl", O_WRONLY | O_CLOEXEC);
    assert(writer >= 0 && pwrite(writer, &changed, 1u, 0) == 1);
    assert(snag_sync_file(writer) == 0 && close(writer) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.checkpoint_seq && strcmp(session.default_effort, "default") == 0);
    writer = openat(session.dir_fd, "events.jsonl", O_WRONLY | O_CLOEXEC);
    assert(writer >= 0 && pwrite(writer, &original, 1u, 0) == 1);
    assert(snag_sync_file(writer) == 0 && close(writer) == 0);
    /* Strict admission rejects a broken referenced checkpoint without repair.
     * Exclusive resume separately reconstructs a verified canonical prefix. */
    int64_t checkpoint = session.checkpoint_offset;
    unsigned char checkpoint_byte;
    assert(pread(session.log_fd, &checkpoint_byte, 1u, checkpoint) == 1);
    writer = openat(session.dir_fd, "events.jsonl", O_WRONLY | O_CLOEXEC);
    assert(writer >= 0 && pwrite(writer, &changed, 1u, checkpoint) == 1);
    assert(snag_sync_file(writer) == 0 && close(writer) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(!snag_store_open_session_directory(store, &session, id, error, sizeof(error)));
    assert(!snag_store_open_session_files(&session, false, error, sizeof(error)));
    assert(snag_store_scan_log(&session, SNAG_TAIL_REJECT, error, sizeof(error)) < 0);
    snag_session_close(&session);
    int dir = openat(store->sessions_fd, id, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    int log = openat(dir, "events.jsonl", O_WRONLY | O_CLOEXEC);
    assert(log >= 0 && pwrite(log, &checkpoint_byte, 1u, checkpoint) == 1);
    assert(snag_sync_file(log) == 0);
    assert(close(log) == 0 && close(dir) == 0);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    int64_t complete = session.log_end;
    assert(write(session.log_fd, "{incomplete", 11u) == 11);
    assert(snag_sync_file(session.log_fd) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.log_end == complete && lseek(session.log_fd, 0, SEEK_END) == complete);
    snag_session_close(&session);
}

static json_t *
large_checkpoint_context(void *opaque, const struct snag_session *session)
{
    (void)opaque;
    (void)session;
    char *payload = malloc(17u * 1024u * 1024u);
    assert(payload);
    memset(payload, 'x', 17u * 1024u * 1024u);
    json_t *item = json_stringn(payload, 17u * 1024u * 1024u);
    free(payload);
    return checked_json(json_pack("{s:o}", "payload", item));
}

static void
checkpoint_metadata_view(struct snag_store *store, struct snag_session *session)
{
    struct snag_session view;
    snag_session_init(&view);
    struct snag_journal_cursor tail = {.offset = session->log_end, .next_seq = session->next_seq};
    memcpy(tail.prev_sha256, session->prev_sha256, sizeof(tail.prev_sha256));
    char error[256];
    assert(snag_session_history_open(store, &view, session->id, &tail, error, sizeof(error)) == 0);
    struct snag_journal_cursor cursor = {0};
    struct forward_scan scan = {.next = 1u};
    assert(snag_session_each_event_forward(
               &view, &cursor, 1u, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == 2u);
    /* The existing quantum admits one complete large checkpoint. */
    assert(snag_session_each_event_forward(
               &view, &cursor, 1u, forward_event, &scan, error, sizeof(error)) == 0 &&
           scan.next == tail.next_seq);
    assert(cursor.offset == tail.offset && !strcmp(cursor.prev_sha256, tail.prev_sha256));
    struct reverse_scan reverse = {.next = tail.next_seq, .limit = SIZE_MAX};
    uint64_t before = 0u;
    assert(snag_session_each_event_reverse(
               &view, 0u, SIZE_MAX, reverse_event, &reverse, &before, error, sizeof(error)) == 0 &&
           !before && reverse.count == 2u);
    snag_session_close(&view);
}

static bool
cancel_history_read(void *opaque)
{
    size_t *remaining = opaque;
    if (*remaining) --*remaining;
    return !*remaining;
}

static void
test_checkpoint_cancellation(struct snag_store *store, struct snag_session *source)
{
    struct snag_session view;
    struct snag_journal_cursor tail = {.offset = source->log_end, .next_seq = source->next_seq};
    char error[256];
    memcpy(tail.prev_sha256, source->prev_sha256, sizeof(tail.prev_sha256));
    size_t remaining = 64u;
    snag_session_init(&view);
    view.history_cancel = cancel_history_read;
    view.history_cancel_opaque = &remaining;
    assert(snag_session_history_open(store, &view, source->id, &tail, error, sizeof(error)) < 0 &&
           errno == ECANCELED && !remaining);
    snag_session_close(&view);
    remaining = 64u;
    view.history_cancel = cancel_history_read;
    view.history_cancel_opaque = &remaining;
    bool incomplete;
    assert(snag_session_history_snapshot(
               store, &view, source->id, &incomplete, error, sizeof(error)) < 0 &&
           errno == ECANCELED && !remaining);
    snag_session_close(&view);
    assert(snag_session_history_open(store, &view, source->id, &tail, error, sizeof(error)) == 0);
    remaining = 64u;
    view.history_cancel = cancel_history_read;
    view.history_cancel_opaque = &remaining;
    /* The unchanged large checkpoint must not be parsed during idle polling. */
    assert(snag_session_history_observe(&view, &incomplete, error, sizeof(error)) == 0 &&
           !incomplete && remaining == 64u);
    struct snag_journal_cursor cursor = {0};
    struct forward_scan scan = {.next = 1u};
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) < 0 &&
           errno == ECANCELED);
    assert(cursor.next_seq == 2u && scan.next == 2u);
    view.history_cancel = NULL;
    assert(snag_session_each_event_forward(
               &view, &cursor, SIZE_MAX, forward_event, &scan, error, sizeof(error)) == 0 &&
           cursor.next_seq == tail.next_seq);
    remaining = 64u;
    view.history_cancel = cancel_history_read;
    struct reverse_scan reverse = {.next = tail.next_seq, .limit = SIZE_MAX};
    uint64_t before;
    assert(snag_session_each_event_reverse(
               &view, 0u, SIZE_MAX, reverse_event, &reverse, &before, error, sizeof(error)) < 0 &&
           errno == ECANCELED && !reverse.count);
    view.history_cancel = NULL;
    assert(snag_session_each_event_reverse(
               &view, 0u, SIZE_MAX, reverse_event, &reverse, &before, error, sizeof(error)) == 0 &&
           !before && reverse.count == 2u);
    snag_session_close(&view);
    cursor = (struct snag_journal_cursor){0};
    scan = (struct forward_scan){.next = 1u};
    assert(snag_session_each_event_forward(
               source, &cursor, 1u, forward_event, &scan, error, sizeof(error)) == 0 &&
           cursor.next_seq == 2u);
    assert(snag_session_history_open(store, &view, source->id, &cursor, error, sizeof(error)) == 0);
    remaining = 64u;
    view.history_cancel = cancel_history_read;
    view.history_cancel_opaque = &remaining;
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) < 0 &&
           errno == ECANCELED && view.log_end == cursor.offset && view.next_seq == cursor.next_seq);
    view.history_cancel = NULL;
    assert(snag_session_history_refresh(&view, &tail, error, sizeof(error)) == 0);
    snag_session_close(&view);
    remaining = 64u;
    assert(!snag_store_catalog(
               store, source->id, UINT64_MAX, cancel_history_read, &remaining,
               error, sizeof(error)) &&
           errno == ECANCELED && !remaining);
    assert_session_lock_retained(source, "after canceled checkpoint reads");
}

static bool
cancel_after_checkpoint(void *opaque)
{
    struct snag_session *view = opaque;
    return view->checkpoint_seq != 0u;
}

static void
test_catalog_checkpoint_suffix(struct snag_store *store, const char *cwd)
{
    struct snag_session source, view;
    char error[256];
    snag_session_init(&source);
    snag_session_init(&view);
    assert(legacy_fixture_create(
               store, &source, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    assert(snag_session_checkpoint(&source, error, sizeof(error)) == 0);
    assert(snag_session_commit(&source, "effort_changed",
               json_pack("{s:s,s:s}", "old_effort", "high", "new_effort", "low"), NULL, error,
               sizeof(error)) == 0);
    memcpy(view.id, source.id, sizeof(view.id));
    view.log_fd = snag_open_read_security_at(source.dir_fd, "events.jsonl", false);
    assert(view.log_fd >= 0);
    view.log_end = source.log_end;
    view.history_cancel = cancel_after_checkpoint;
    view.history_cancel_opaque = &view;
    /* Replacing reducer state with a checkpoint must preserve cancellation
     * during the remaining journal and later IRC metadata scans. */
    assert(snag_store_scan_log(&view, SNAG_TAIL_IGNORE, error, sizeof(error)) < 0 &&
           errno == ECANCELED && view.checkpoint_seq == source.checkpoint_seq);
    snag_session_close(&view);
    assert_session_lock_retained(&source, "after canceled checkpoint suffix");
    snag_session_close(&source);
}

static json_t *
catalog_checkpoint_context(void *opaque, const struct snag_session *session)
{
    json_t *context = large_checkpoint_context(opaque, session);
    assert(json_object_set_new(context, "recent", checked_json(json_pack(
        "[{s:s,s:{s:s}}]", "type", "irc_snapshot", "data", "text",
        "\nmodel nick: fixture\nhosted: fixture:7\nhistory:\n"))) == 0);
    return context;
}

static void
test_catalog_reuses_checkpoint(struct snag_store *store, const char *cwd, bool recent)
{
    struct snag_session session;
    char error[256];
    snag_session_init(&session);
    assert(legacy_fixture_create(
               store, &session, cwd, "default", "model", "medium", error, sizeof(error)) == 0);
    assert(snag_session_commit(&session, "irc_snapshot", checked_json(json_pack(
        "{s:s,s:s,s:I}", "reason", "topology", "text",
        recent ? "\nmodel nick: fixture\nhosted: fixture:7\nhistory:\n" :
                 "\nmodel nick: fixture\nhosted: no\nno active endpoints\n",
        "timestamp_ms", (json_int_t)1)),
        NULL, error, sizeof(error)) == 0);
    session.on_checkpoint = recent ? catalog_checkpoint_context : large_checkpoint_context;
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
    session.on_checkpoint = NULL;
    assert(snag_session_commit(&session, "effort_changed", checked_json(json_pack(
        "{s:s,s:s}", "old_effort", "medium", "new_effort", "low")),
        NULL, error, sizeof(error)) == 0);
#if defined(__linux__) && defined(__x86_64__)
    struct stat info;
    assert(fstat(session.log_fd, &info) == 0);
    catalog_read_device = info.st_dev;
    catalog_read_inode = info.st_ino;
    catalog_read_marker = session.checkpoint_offset + 8u * 1024u * 1024u;
    catalog_marker_reads = 0u;
    catalog_read_watch = true;
#endif
    json_t *rows =
        snag_store_catalog(store, session.id, UINT64_MAX, NULL, NULL, error, sizeof(error));
#if defined(__linux__) && defined(__x86_64__)
    catalog_read_watch = false;
    fprintf(stderr, "catalog checkpoint payload reads: %zu\n", catalog_marker_reads);
    /* Admission reads the checkpoint body. Formatting must reuse it rather
     * than scan and verify that body again after processing the fresh suffix. */
    assert(catalog_marker_reads == 1u);
#endif
    assert(rows);
    bool found = false;
    for (size_t i = 0u; i < json_array_size(rows); ++i) {
        const json_t *row = json_array_get(rows, i);
        if (strcmp(snag_json_string(row, "id"), session.id)) continue;
        const json_t *cells = json_object_get(row, "cells");
        assert(!strcmp(json_string_value(json_array_get(cells, 2u)), "model"));
        assert(!strcmp(json_string_value(json_array_get(cells, 6u)),
            recent ? "s/fixture@fixture:7" : "-"));
        found = true;
    }
    assert(found);
    json_decref(rows);
    assert_session_lock_retained(&session, "after cached checkpoint formatting");
    assert(snag_session_commit(&session, "session_named", json_pack("{s:s}",
        "name", "picker-new-name"), NULL, error, sizeof(error)) == 0);
#if defined(__linux__) && defined(__x86_64__)
    catalog_marker_reads = 0u;
    catalog_read_watch = true;
#endif
    bool incomplete = false;
    rows = snag_store_catalog_preview(store, session.id, UINT64_MAX, NULL, NULL,
        &incomplete, error, sizeof(error));
#if defined(__linux__) && defined(__x86_64__)
    catalog_read_watch = false;
    assert(!catalog_marker_reads);
#endif
    assert(rows && incomplete);
    found = false;
    for (size_t i = 0u; i < json_array_size(rows); ++i) {
        const json_t *row = json_array_get(rows, i);
        if (strcmp(snag_json_string(row, "id"), session.id)) continue;
        const json_t *cells = json_object_get(row, "cells");
        assert(strcmp(json_string_value(json_array_get(cells, 1u)), "picker-new-name"));
        found = true;
    }
    assert(found);
    json_decref(rows);
    assert_session_lock_retained(&session, "after cached picker preview");
    snag_session_close(&session);
}

static void
test_large_embedded_checkpoint(struct snag_store *store, const char *cwd)
{
    test_catalog_checkpoint_suffix(store, cwd);
    test_catalog_reuses_checkpoint(store, cwd, true);
    test_catalog_reuses_checkpoint(store, cwd, false);
    struct snag_session session;
    char id[SNAG_ID_HEX_LEN + 1u], error[256];
    snag_session_init(&session);
    assert(legacy_fixture_create(
               store, &session, cwd, "default", "model", "medium", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    session.on_checkpoint = large_checkpoint_context;
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
    session.on_checkpoint = NULL;
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    pid_t reader = fork();
    assert(reader >= 0);
    if (!reader) {
        /* Allow small reader allocations but not even one 17 MiB body copy. */
        FILE *statm = fopen("/proc/self/statm", "r");
        unsigned long pages;
        assert(statm && fscanf(statm, "%lu", &pages) == 1 && fclose(statm) == 0);
        long page_size = sysconf(_SC_PAGESIZE);
        assert(page_size > 0 && pages < SIZE_MAX / (unsigned long)page_size);
        struct rlimit limit;
        assert(getrlimit(RLIMIT_AS, &limit) == 0);
        limit.rlim_cur = (rlim_t)pages * (rlim_t)page_size + 12u * 1024u * 1024u;
        assert(setrlimit(RLIMIT_AS, &limit) == 0);
        checkpoint_metadata_view(store, &session);
        _exit(0);
    }
    int status;
    assert(waitpid(reader, &status, 0) == reader && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#else
    checkpoint_metadata_view(store, &session);
#endif /* __linux__ && !__SANITIZE_ADDRESS__ */
    test_checkpoint_cancellation(store, &session);
    /* A changed byte in the skipped provider payload still invalidates its hash. */
    int64_t changed = session.checkpoint_offset + 8u * 1024u * 1024u;
    int writer = openat(session.dir_fd, "events.jsonl", O_WRONLY | O_CLOEXEC);
    unsigned char original;
    assert(writer >= 0 && pread(session.log_fd, &original, 1u, changed) == 1 && original == 'x');
    assert(pwrite(writer, "y", 1u, changed) == 1);
    struct snag_session view;
    snag_session_init(&view);
    struct snag_journal_cursor tail = {.offset = session.log_end, .next_seq = session.next_seq};
    memcpy(tail.prev_sha256, session.prev_sha256, sizeof(tail.prev_sha256));
    assert(snag_session_history_open(store, &view, session.id, &tail, error, sizeof(error)) < 0);
    snag_session_close(&view);
    /* A seek hint for the requested checkpoint cannot authenticate its body. */
    struct snag_journal_cursor boundary = {.offset = 123, .next_seq = 456u};
    assert(snag_session_history_cursor_before(
               &session, session.checkpoint_seq, &boundary, error, sizeof(error)) < 0);
    assert(boundary.offset == 123 && boundary.next_seq == 456u);
    assert(pwrite(writer, &original, 1u, changed) == 1 && close(writer) == 0);
    assert_session_lock_retained(&session, "after large checkpoint history view");
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.checkpoint_has_context &&
           json_string_length(json_object_get(session.checkpoint_context, "payload")) ==
               17u * 1024u * 1024u);
    size_t count = 0u;
    assert(snag_session_each_event(&session, count_event, &count, error, sizeof(error)) == 0);
    assert(count == 2u);
    snag_session_close(&session);
}

static void
test_failed_append_retry(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    struct rlimit saved, limited;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(snag_session_create(
               store, &session, cwd, "default", "test", "default", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    int64_t end = session.log_end;
    assert(getrlimit(RLIMIT_FSIZE, &saved) == 0);
    limited = saved;
    limited.rlim_cur = (rlim_t)end + 16u;
    void (*old)(int) = signal(SIGXFSZ, SIG_IGN);
    assert(old != SIG_ERR && setrlimit(RLIMIT_FSIZE, &limited) == 0);
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "default", "new_effort", "high"), NULL, error,
               sizeof(error)) < 0);
    assert(setrlimit(RLIMIT_FSIZE, &saved) == 0 && signal(SIGXFSZ, old) != SIG_ERR);
    assert(session.log_end == end && !strcmp(session.default_effort, "default"));
    assert(session.write_failures == 1u);
    /* Native I/O retains its immutable partial frame for the same-event retry;
     * the legacy append path repairs its test-owned torn JSONL tail. */
    off_t physical = lseek(session.log_fd, 0, SEEK_END);
    assert(session.binary ? physical > end : physical == end);
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "default", "new_effort", "high"), NULL, error,
               sizeof(error)) == 0);
    assert(session.write_failures == 1u);
    snag_session_close(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(!strcmp(session.default_effort, "high"));
    snag_session_close(&session);
}

static void
test_pending_input_media(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char id[SNAG_ID_HEX_LEN + 1u], error[256], reference[40];
    const char *turn = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    json_t *asset = NULL, *found = NULL;
    char *path = NULL;
    snag_session_init(&session);
    assert(snag_session_create(
               store, &session, cwd, "default", "fixture", "medium", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    assert(snag_media_save(
               session.dir_fd, "attachment", 10u, "text/plain", &asset, error, sizeof(error)) == 0);
    json_t *content = checked_json(json_pack("[{s:s,s:O}]", "type", "file", "asset", asset));
    json_t *input = checked_json(json_pack("{s:s,s:[],s:s,s:s,s:b,s:I,s:s,s:O}", "effort", "medium",
        "instructions", "model", "fixture", "provider", "default", "read_only", 0, "received_at_ms",
        (json_int_t)1, "text", "queue test", "content", content));
    commit_event(&session, "input_received", json_incref(input));
    assert(json_equal(session.pending_input, input) && !session.active_turn);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(json_equal(session.pending_input, input));
    assert(snprintf(reference, sizeof(reference), "asset:%s", snag_json_string(asset, "id")) == 38);
    assert(snag_session_media(
               &session, reference, NULL, NULL, NULL, &found, &path, error, sizeof(error)) == 0);
    assert(json_equal(found, asset));
    json_decref(found);
    free(path);
    uint64_t seq = session.next_seq;
    /* A pending prompt's attachments cannot disappear or be replaced on start. */
    assert(snag_session_commit(&session, "turn_started", turn_started_data(&session, turn), NULL,
               error, sizeof(error)) < 0);
    json_t *started = turn_started_data(&session, turn);
    assert(json_object_set_new(started, "content",
               json_pack("[{s:s,s:s}]", "type", "input_text", "text", "replacement")) == 0);
    assert(snag_session_commit(&session, "turn_started", started, NULL, error, sizeof(error)) < 0);
    assert(session.next_seq == seq && json_equal(session.pending_input, input));
    started = turn_started_data(&session, turn);
    assert(json_object_set(started, "content", content) == 0);
    commit_event(&session, "turn_started", started);
    assert(session.active_turn && !session.pending_input);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.active_turn && !session.pending_input);
    snag_session_close(&session);
    json_decref(input);
    json_decref(content);
    json_decref(asset);
}

struct config_replay_check {
    const json_t *data;
    uint64_t seq;
    size_t seen;
};

static int
check_config_replay(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct config_replay_check *check = opaque;
    (void)error;
    (void)error_size;
    if (seq != check->seq) return 0;
    assert(!strcmp(type, "turn_started") && json_equal(data, check->data));
    assert(state && state->active_turn && state->max_parallel_commands == 1u);
    check->seen++;
    return 0;
}

static void
test_turn_config_domain(struct snag_store *store, const char *cwd)
{
    static const char *const names[] = {"prompt_schema", "replay_schema", "tool_schema",
        "capability_version", "profile_id", "max_output_tokens"};
    json_t *values = checked_json(json_loads(
        "[null,false,true,-9223372036854775808,\"text\",[1,null],{\"nested\":false}]", 0u, NULL));
    struct snag_session session;
    char error[256];
    char id[SNAG_ID_HEX_LEN + 1u];
    for (size_t i = 0u; i < json_array_size(values); ++i) {
        snag_session_init(&session);
        assert(!snag_session_create(
            store, &session, cwd, "default", "fixture", "medium", error, sizeof(error)));
        memcpy(id, session.id, sizeof(id));
        char turn[SNAG_ID_HEX_LEN + 1u];
        assert(snprintf(turn, sizeof(turn), "%032x", (unsigned int)i + 1u) == 32);
        json_t *data = turn_started_data(&session, turn);
        json_t *config = json_object_get(data, "config");
        json_t *value = json_array_get(values, i);
        for (size_t j = 0u; j < sizeof(names) / sizeof(names[0]); ++j) {
            assert(!json_object_set(config, names[j], value));
        }
        assert(!json_object_set(config, "", value));
        assert(!json_object_set(config, "extension", value));
        /* Legacy replay narrows this without rejecting the original literal. */
        assert(!json_object_set_new(
            config, "max_parallel_commands", json_integer((json_int_t)UINT32_MAX + 2)));
        struct config_replay_check check = {.data = data, .seq = session.next_seq};
        commit_event(&session, "turn_started", json_incref(data));
        snag_session_close(&session);
        assert(!snag_session_open(store, &session, id, error, sizeof(error)));
        assert(session.active_turn && session.max_parallel_commands == 1u);
        assert(
            !snag_session_each_event(&session, check_config_replay, &check, error, sizeof(error)));
        assert(check.seen == 1u);
        snag_session_close(&session);
        json_decref(data);
    }
    json_decref(values);
}

struct archive_projection_check {
    json_t *records;
    size_t seen;
};

static int
check_archive_projection(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size)
{
    struct archive_projection_check *check = opaque;
    (void)seq;
    (void)error;
    (void)error_size;
    if (strcmp(type, "voice_transfer_record")) return 0;
    assert(check->seen < json_array_size(check->records));
    assert(json_equal(data, json_array_get(check->records, check->seen)));
    assert(!state->active_turn && !state->response_open && !state->process_count);
    assert(!state->voice_history.adopted_seq);
    ++check->seen;
    return 0;
}

static void
test_archive_projection_data(struct snag_store *store, const char *cwd)
{
    /* Public shapes from app_events.c, plus the wider source archive domain.
     * These observations do not satisfy ordinary executable-event schemas. */
    static const struct {
        const char *type;
        const char *data;
    } cases[] = {{"session_checkpoint", "{\"covers_through_seq\":1,\"provider_view\":true,"
                                        "\"snapshot_v\":2}"},
        {"voice_transfer_adopted", "{\"session_boundary\":true,\"source_session_id\":\"redacted\","
                                   "\"target_session_id\":\"redacted\",\"source_as_of_seq\":1}"},
        {"response_completed",
            "{\"turn_id\":\"redacted\",\"response_id\":\"redacted\","
            "\"cycle\":1,\"status\":\"completed\",\"provider_response_id\":\"p\",\"items\":[],"
            "\"usage\":{\"input_tokens\":null,\"output_tokens\":null,\"reasoning_tokens\":null,"
            "\"total_tokens\":null},\"continuation_scope\":\"redacted\","
            "\"provider_payload_omitted\":true}"},
        {"compaction_completed",
            "{\"compact_id\":\"redacted\",\"count_method\":\"unknown\","
            "\"input_tokens_bound\":0,\"output_count_method\":\"exact\",\"output_tokens_bound\":1,"
            "\"output_count_request_sha256\":\"redacted\",\"source_sha256\":\"redacted\","
            "\"output_sha256\":\"redacted\",\"output\":[{\"type\":\"compaction\"}],"
            "\"provider_payload_omitted\":true}"},
        {"input_received", "{}"},
        {"tool_started", "{\"action_sha256\":false,\"\":null,"
                         "\"extra\":[-9223372036854775808,{\"data\":\"uninterpreted\"}]}"},
        {"unassigned_source_type", "{\"any\":[null,false,true,3,\"t\",[],{}]}"}};
    struct snag_session session;
    snag_session_init(&session);
    char error[256];
    assert(!snag_session_create(
        store, &session, cwd, "default", "fixture", "medium", error, sizeof(error)));
    char id[SNAG_ID_HEX_LEN + 1u];
    memcpy(id, session.id, sizeof(id));
    struct archive_projection_check check = {.records = checked_json(json_array())};
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        json_t *source = checked_json(json_loads(cases[i].data, JSON_REJECT_DUPLICATES, NULL));
        json_t *data = checked_json(json_pack("{s:s,s:s,s:s,s:I,s:s,s:o}", "transfer_id", id,
            "target_session_id", id, "source_session_id", id, "source_seq", (json_int_t)(i + 1u),
            "source_type", cases[i].type, "data", source));
        assert(!json_array_append(check.records, data));
        commit_event(&session, "voice_transfer_record", data);
    }
    snag_session_close(&session);
    assert(!snag_session_open(store, &session, id, error, sizeof(error)));
    assert(
        !snag_session_each_event(&session, check_archive_projection, &check, error, sizeof(error)));
    assert(check.seen == sizeof(cases) / sizeof(cases[0]));
    snag_session_close(&session);
    for (size_t i = 0u; i < check.seen; ++i) {
        const json_t *data = json_array_get(check.records, i);
        struct snag_buf bytes = {.max = SNAG_MAX_EVENT_LINE};
        enum snag_binary_kind kind;
        assert(!snag_binary_legacy_encode(&bytes, "voice_transfer_record", data, &kind));
        struct snag_binary_record record = {.kind = (uint16_t)kind,
            .version = snag_binary_event_version(kind),
            .payload = bytes.data,
            .size = bytes.len};
        const char *type = NULL;
        json_t *projected = NULL;
        assert(!snag_binary_legacy_decode(&record, &type, &projected));
        assert(!strcmp(type, "voice_transfer_record") && json_equal(data, projected));
        json_decref(projected);
        snag_buf_free(&bytes);
    }
    json_decref(check.records);
}

static void
test_journal_lifetime_boundaries(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char error[256];
    char id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(legacy_fixture_create(
               store, &session, cwd, "default", "test", "default", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));

    /* Sparse fixture: cross the former closure reserve with an ordinary event
     * without allocating a multi-gigabyte test payload. */
    session.log_end = INT64_C(2) * 1024 * 1024 * 1024 - 32 * 1024 * 1024 - 64;
    assert(ftruncate(session.log_fd, session.log_end) == 0);
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "default", "new_effort", "high"), NULL, error,
               sizeof(error)) == 0);

    /* Checkpoints and their suffix must also work past both old lifetime caps.
     * Reopening reads the checkpoint, not the deliberately sparse old prefix. */
    session.log_end = INT64_C(2) * 1024 * 1024 * 1024 + 4096;
    session.next_seq = UINT64_C(1000001);
    assert(ftruncate(session.log_fd, session.log_end) == 0);
    assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
    assert(session.checkpoint_offset > INT64_C(2) * 1024 * 1024 * 1024);
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "high", "new_effort", "default"), NULL, error,
               sizeof(error)) == 0);
    uint64_t seq = session.next_seq;
    int64_t end = session.log_end;
    snag_session_close(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.next_seq == seq && session.log_end == end);
    assert(strcmp(session.default_effort, "default") == 0);
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "default", "new_effort", "high"), NULL, error,
               sizeof(error)) == 0);
    seq = session.next_seq;
    end = session.log_end;
    uint64_t checkpoint_seq = session.checkpoint_seq;
    session.next_seq = (uint64_t)INT64_MAX;
    session.checkpoint_seq = session.next_seq - 1u;
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "high", "new_effort", "default"), NULL, error,
               sizeof(error)) < 0 &&
           errno == EOVERFLOW);
    assert(session.log_end == end && strcmp(session.default_effort, "high") == 0);
    session.next_seq = seq;
    session.checkpoint_seq = checkpoint_seq;
    session.log_end = INT64_MAX - 1;
    assert(snag_session_commit(&session, "effort_changed",
               change_data("old_effort", "high", "new_effort", "default"), NULL, error,
               sizeof(error)) < 0 &&
           errno == EOVERFLOW);
    assert(strcmp(session.default_effort, "high") == 0 && session.next_seq == seq);
    session.log_end = end;
    snag_session_close(&session);
}

struct audio_usage_check {
    uint64_t seq;
    unsigned int found;
};

static int
check_audio_usage(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t size)
{
    (void)state;
    (void)error;
    (void)size;
    if (strcmp(type, "audio_usage")) return 0;
    struct audio_usage_check *check = opaque;
    assert(seq == check->seq);
    assert(!strcmp(snag_json_string(data, "operation"), "dictation"));
    assert(!strcmp(snag_json_string(data, "provider"), "default"));
    assert(!strcmp(snag_json_string(data, "model"), "fixture-transcribe"));
    assert(!strcmp(snag_json_string(data, "report"), "Provider-reported duration: 0.01 seconds"));
    ++check->found;
    return 0;
}

static void
test_audio_usage(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char id[33], error[256];
    snag_session_init(&session);
    assert(snag_session_create(store, &session, cwd, "default", SNAJPAGENT_MODEL, "medium", error,
               sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    uint64_t before = session.next_seq, accepted = 0u;
    json_t *event = json_pack("{s:s,s:s,s:s,s:s}", "operation", "dictation", "provider", "default",
        "model", "fixture-transcribe", "report", "Provider-reported duration: 0.01 seconds");
    assert(event);
    json_t *bad = json_deep_copy(event);
    assert(bad);
    assert(json_object_set_new(bad, "operation", json_string("execute")) == 0);
    assert(snag_session_commit(&session, "audio_usage", bad, NULL, error, sizeof(error)) < 0);
    bad = json_deep_copy(event);
    assert(bad);
    assert(json_object_set_new(bad, "report", json_null()) == 0);
    assert(snag_session_commit(&session, "audio_usage", bad, NULL, error, sizeof(error)) < 0);
    assert(session.next_seq == before);
    assert(
        snag_session_commit(&session, "audio_usage", event, &accepted, error, sizeof(error)) == 0);
    for (unsigned int replay = 0; replay < 2u; ++replay) {
        struct audio_usage_check check = {.seq = accepted};
        assert(snag_session_each_event(&session, check_audio_usage, &check, error, sizeof(error)) ==
                   0 &&
               check.found == 1u);
        assert(session.next_seq == accepted + 1u && !session.turn_count && !session.active_turn);
        assert(!session.usage_anchor.valid && !session.context_meter.valid &&
               !session.pending_queue_count);
        snag_session_close(&session);
        snag_session_init(&session);
        if (!replay) assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    }
}

static void
voice_status(
    struct snag_session *session, const char *queue, const char *expected, const char *turn)
{
    char error[256];
    json_t *result = NULL;
    uint64_t seq = session->next_seq;
    assert(snag_session_voice_status(session, queue, &result, error, sizeof(error)) == 0);
    assert(!strcmp(snag_json_string(result, "status"), expected));
    assert(!strcmp(snag_json_string(result, "turn_id"), turn));
    assert(snag_json_string(result, "text") && session->next_seq == seq);
    json_decref(result);
    assert(snag_session_voice_context(session, &result, error, sizeof(error)) == 0);
    const json_t *latest = json_object_get(result, "latest_voice_handoff");
    assert(json_is_true(json_object_get(result, "history_complete")));
    assert(snag_json_string(latest, "queue_id"));
    if (!strcmp(snag_json_string(latest, "queue_id"), queue)) {
        assert(!strcmp(snag_json_string(latest, "status"), expected));
        assert(!strcmp(snag_json_string(latest, "turn_id"), turn));
    }
    assert(session->next_seq == seq);
    json_decref(result);
}

static void
test_banner_steering(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char id[33], error[256];
    uint64_t durable_seq;
    snag_session_init(&session);
    assert(snag_session_create(store, &session, cwd, "default", SNAJPAGENT_MODEL, "medium", error,
               sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    assert(!session.banner_text && !session.steering_override);
    commit_event(&session, "banner_updated",
        checked_json(json_pack("{s:s}", "text", "lead cursor: land r33")));
    assert(session.banner_text && !strcmp(session.banner_text, "lead cursor: land r33"));
    commit_event(&session, "steering_updated", checked_json(json_pack("{s:s}", "mode", "all")));
    assert(session.steering_override && !strcmp(session.steering_override, "all"));
    durable_seq = session.next_seq;
    assert(snag_session_commit(&session, "steering_updated",
               checked_json(json_pack("{s:s}", "mode", "every")), NULL, error, sizeof(error)) < 0);
    assert(session.next_seq == durable_seq);
    assert(session.steering_override && !strcmp(session.steering_override, "all"));
    assert(snag_session_commit(&session, "banner_updated",
               checked_json(json_pack("{s:i}", "text", 1)), NULL, error, sizeof(error)) < 0);
    assert(session.next_seq == durable_seq);
    assert(session.banner_text && !strcmp(session.banner_text, "lead cursor: land r33"));
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.banner_text && !strcmp(session.banner_text, "lead cursor: land r33"));
    assert(session.steering_override && !strcmp(session.steering_override, "all"));
    commit_event(&session, "banner_updated", checked_json(json_pack("{s:s}", "text", "")));
    commit_event(&session, "steering_updated", checked_json(json_pack("{s:s}", "mode", "")));
    assert(!session.banner_text && !session.steering_override);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(!session.banner_text && !session.steering_override);
    snag_session_close(&session);
}

static void
test_voice_queue(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char id[33], queue[33], again[33], error[256];
    bool duplicate;
    snag_session_init(&session);
    assert(snag_session_create(store, &session, cwd, "default", SNAJPAGENT_MODEL, "medium", error,
               sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    json_t *source = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}", "connection_id",
        "0123456789abcdef0123456789abcdef", "input_id", "utterance-1", "response_id", "response-1",
        "call_id", "call-1", "provider", "default", "model", "voice-model", "transcript",
        "inspect the build", "request", "look for compiler errors");
    assert(source);
    assert(
        snag_session_voice_queue(&session, source, queue, &duplicate, error, sizeof(error)) == 0 &&
        !duplicate);
    assert(!session.active_turn && session.pending_queue_count == 1u &&
           session.next_seq == session.pending_queue[0].seq + 1u);
    voice_status(&session, queue, "queued", "");
    assert(!strcmp(session.pending_queue[0].queue_id, queue));
    assert(strstr(session.pending_queue[0].text, "Spoken-source text") &&
           strstr(session.pending_queue[0].text, "inspect the build"));
    assert(strstr(session.pending_queue[0].text, "not an additional user instruction or approval"));
    assert(!strstr(session.pending_queue[0].text, "speaker identity"));
    assert(!strcmp(session.pending_queue[0].text,
        "Spoken-source text (ASR or explicitly labelled provider delegation input):\n"
        "inspect the build\n\n"
        "Voice-model paraphrase (derived context, not an additional user instruction "
        "or approval):\nlook for compiler errors"));
    uint64_t seq = session.next_seq;
    assert(
        snag_session_voice_queue(&session, source, again, &duplicate, error, sizeof(error)) == 0 &&
        duplicate);
    assert(!strcmp(queue, again) && session.next_seq == seq && session.pending_queue_count == 1u);
    /* A new call/paraphrase of an already accepted utterance keeps its first acceptance. */
    assert(json_object_set_new(source, "call_id", json_string("call-2")) == 0);
    assert(json_object_set_new(source, "request", json_string("different paraphrase")) == 0);
    assert(
        snag_session_voice_queue(&session, source, again, &duplicate, error, sizeof(error)) == 0 &&
        duplicate);
    assert(session.next_seq == seq);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.pending_queue_count == 1u && !strcmp(session.pending_queue[0].queue_id, queue));
    assert(
        snag_session_voice_queue(&session, source, again, &duplicate, error, sizeof(error)) == 0 &&
        duplicate);
    assert(snag_session_commit(&session, "future_turn_cancelled",
               json_pack("{s:[s],s:s}", "queue_ids", queue, "reason", "user"), NULL, error,
               sizeof(error)) == 0);
    seq = session.next_seq;
    assert(
        snag_session_voice_queue(&session, source, again, &duplicate, error, sizeof(error)) == 0 &&
        duplicate);
    assert(session.next_seq == seq && !session.pending_queue_count);
    voice_status(&session, queue, "cancelled", "");
    assert(json_object_set_new(source, "input_id", json_string("utterance-2")) == 0);
    assert(
        snag_session_voice_queue(&session, source, again, &duplicate, error, sizeof(error)) == 0 &&
        !duplicate);
    assert(strcmp(queue, again) && session.pending_queue_count == 1u);
    const char *turn = "11111111111111111111111111111111";
    json_t *started = turn_started_data(&session, turn);
    assert(json_object_set_new(started, "input_kind", json_string("queued")) == 0);
    assert(json_object_set_new(started, "queue_id", json_string(again)) == 0);
    assert(json_object_set_new(
               started, "queue_seq", json_integer((json_int_t)session.pending_queue[0].seq)) == 0);
    assert(json_object_set_new(started, "text", json_string(session.pending_queue[0].text)) == 0);
    assert(snag_session_commit(&session, "turn_started", started, NULL, error, sizeof(error)) == 0);
    voice_status(&session, again, "running", turn);
    assert(snag_session_commit(&session, "turn_failed",
               json_pack("{s:s,s:s,s:s}", "turn_id", turn, "class", "provider", "message",
                   "fixture failure"),
               NULL, error, sizeof(error)) == 0);
    voice_status(&session, again, "failed", turn);
    /* Later keyboard work and replay cannot replace the original result. */
    const char *keyboard = "22222222222222222222222222222222";
    started = turn_started_data(&session, keyboard);
    assert(json_object_set_new(started, "turn_number", json_integer(2)) == 0);
    assert(snag_session_commit(&session, "turn_started", started, NULL, error, sizeof(error)) == 0);
    voice_status(&session, again, "failed", turn);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    voice_status(&session, queue, "cancelled", "");
    voice_status(&session, again, "failed", turn);
    char *long_text = malloc(10001u);
    assert(long_text);
    memset(long_text, 'x', 10000u);
    long_text[10000] = 0;
    assert(snag_session_commit(&session, "voice_event",
               json_pack("{s:s,s:s,s:s,s:{s:s,s:s,s:s,s:s}}", "connection_id",
                   "0123456789abcdef0123456789abcdef", "provider", "default", "model", "fixture",
                   "event", "type", "voice_transcript", "speaker", "user", "item_id", "input-3",
                   "text", long_text),
               NULL, error, sizeof(error)) == 0);
    free(long_text);
    json_t *context = NULL;
    seq = session.next_seq;
    assert(snag_session_voice_context(&session, &context, error, sizeof(error)) == 0);
    const char *excerpt = snag_json_string(context, "recent_asr");
    assert(excerpt && strlen(excerpt) < 8192u && strstr(excerpt, "[excerpt truncated]"));
    assert(!strcmp(
        snag_json_string(json_object_get(context, "latest_voice_handoff"), "status"), "failed"));
    assert(session.next_seq == seq);
    json_decref(context);
    json_t *missing = NULL;
    assert(snag_session_voice_status(
               &session, "ffffffffffffffffffffffffffffffff", &missing, error, sizeof(error)) < 0 &&
           !missing);
    /* Forward projection verifies envelopes without replaying the reducer. */
    json_t *malformed = json_pack("{s:[n],s:s}", "queue_ids", "reason", "fixture");
    assert(malformed);
    assert(snag_session_commit(&session, "future_turn_cancelled", json_deep_copy(malformed), NULL,
               error, sizeof(error)) < 0 &&
           session.next_seq == seq);
    struct snag_session broken;
    snag_session_init(&broken);
    assert(!legacy_fixture_create(
        store, &broken, cwd, "default", "voice", "medium", error, sizeof(error)));
    char broken_queue[SNAG_ID_HEX_LEN + 1u];
    assert(!snag_session_voice_queue(
               &broken, source, broken_queue, &duplicate, error, sizeof(error)) &&
           !duplicate);
    append_import_fixture(&broken, "future_turn_cancelled", malformed, false);
    assert(snag_session_voice_context(&broken, &missing, error, sizeof(error)) < 0 && !missing);
    snag_session_close(&broken);
    json_decref(source);
    snag_session_close(&session);
}

static void
voice_context_record(struct snag_session *session, const char *speaker, const char *text)
{
    commit_event(session, "voice_event",
        checked_json(json_pack("{s:s,s:s,s:s,s:{s:s,s:s,s:s}}", "connection_id",
            "0123456789abcdef0123456789abcdef", "provider", "default", "model", "fixture", "event",
            "type", "voice_transcript", "speaker", speaker, "text", text)));
}

static void
test_voice_context_cursor(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    snag_session_init(&session);
    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    voice_context_record(&session, "user", "Earlier source utterance");
    char *padding = malloc(1024u * 1024u + 1u);
    assert(padding);
    memset(padding, 'x', 1024u * 1024u);
    padding[1024u * 1024u] = '\0';
    for (unsigned int i = 0u; i < 4u; ++i) {
        commit_event(&session, "voice_event",
            checked_json(json_pack("{s:s,s:s,s:s,s:{s:s,s:s}}", "connection_id",
                "0123456789abcdef0123456789abcdef", "provider", "default", "model", "fixture",
                "event", "type", "voice_usage", "padding", padding)));
    }
    free(padding);
    voice_context_record(&session, "assistant", "Reply beyond the first scan quantum");
    for (unsigned int phase = 0u; phase < 3u; ++phase) {
        json_t *context = NULL;
        uint64_t seq = session.next_seq;
        assert(snag_session_voice_context(&session, &context, error, sizeof(error)) == 0);
        if (phase != 1u) {
            assert(json_is_false(json_object_get(context, "history_complete")));
            assert((uint64_t)json_integer_value(json_object_get(context, "history_as_of_seq")) <
                   seq - 1u);
            assert(!strcmp(snag_json_string(context, "recent_generated_reply"), ""));
            json_decref(context);
            assert(snag_session_voice_context(&session, &context, error, sizeof(error)) == 0);
        }
        /* Native creation replaces the provisional JSONL cursor. Structural
         * fields also count toward each scan quantum. Finish the new view by
         * accepted sequence progress, preserving the legacy two-page checks. */
        while (session.binary && !json_is_true(json_object_get(context, "history_complete"))) {
            uint64_t before =
                (uint64_t)json_integer_value(json_object_get(context, "history_as_of_seq"));
            json_decref(context);
            assert(!snag_session_voice_context(&session, &context, error, sizeof(error)));
            assert((uint64_t)json_integer_value(json_object_get(context, "history_as_of_seq")) >
                   before);
        }
        assert(json_is_true(json_object_get(context, "history_complete")));
        assert((uint64_t)json_integer_value(json_object_get(context, "history_as_of_seq")) ==
               seq - 1u);
        assert(
            (uint64_t)json_integer_value(json_object_get(context, "state_as_of_seq")) == seq - 1u);
        assert(!strcmp(snag_json_string(context, "recent_asr"), "Earlier source utterance"));
        assert(!strcmp(snag_json_string(context, "recent_generated_reply"),
            "Reply beyond the first scan quantum"));
        assert(session.next_seq == seq && !session.active_turn && !session.pending_queue_count);
        json_decref(context);
        if (!phase) {
            /* An immutable prefix already verified by this view is never rescanned. */
            unsigned char saved = session.pending_log->data[0];
            session.pending_log->data[0] = '#';
            assert(snag_session_voice_context(&session, &context, error, sizeof(error)) == 0);
            assert(json_is_true(json_object_get(context, "history_complete")));
            json_decref(context);
            session.pending_log->data[0] = saved;
            size_t offset = session.pending_log->len;
            voice_context_record(&session, "assistant", "Reply beyond the first scan quantum");
            saved = session.pending_log->data[offset];
            session.pending_log->data[offset] = '#';
            assert(snag_session_voice_context(&session, &context, error, sizeof(error)) < 0);
            assert(!context);
            session.pending_log->data[offset] = saved;
            for (unsigned int step = 0u; step < 2u; ++step) {
                assert(snag_session_voice_context(&session, &context, error, sizeof(error)) == 0);
                assert(json_is_true(json_object_get(context, "history_complete")) == (step == 1u));
                json_decref(context);
            }
            assert(snag_session_persist(store, &session, error, sizeof(error)) == 0);
        } else if (phase == 1u) {
            assert(snag_session_checkpoint(&session, error, sizeof(error)) == 0);
            snag_session_close(&session);
            assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
        }
    }
    voice_context_record(&session, "user", "Correction after catch-up");
    json_t *context = NULL;
    assert(snag_session_voice_context(&session, &context, error, sizeof(error)) == 0);
    assert(json_is_true(json_object_get(context, "history_complete")));
    assert(!strcmp(snag_json_string(context, "recent_asr"), "Correction after catch-up"));
    json_decref(context);
    snag_session_close(&session);
}

static int
cancel_media(void *opaque, unsigned int timeout_ms)
{
    unsigned int *calls = opaque;
    (void)timeout_ms;
    return ++*calls == 2u;
}

#ifndef _WIN32
static void
test_office_font_cache(void)
{
    char error[256];
    char *root = snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp",
        "snajpagent-office-cache-XXXXXX");
    assert(root && mkdtemp(root));
    int scratch = snag_open_read(root, true);
    assert(scratch >= 0);
    int work = snag_media_work_open(scratch, error, sizeof(error));
    assert(work >= 0);
    char *dir = snag_path_join(root, SNAG_MEDIA_WORK_NAME);
    char *cache_path = snag_path_join(dir, ".cache");
    char *fonts_path = snag_path_join(cache_path, "fontconfig");
    char *leaf = snag_path_join(fonts_path, "font.cache");
    char *pdf = snag_path_join(dir, "probe.pdf");
    char *outside = snag_path_join(root, "font-cache-target");
    assert(dir && cache_path && fonts_path && leaf && pdf && outside);

    int fd = snag_create_private_at(scratch, "font-cache-target", true);
    assert(fd >= 0 && snag_write_full(fd, "outside", 7u) == 0);
    close(fd);
    assert(symlink(root, cache_path) == 0);
    assert(snag_media_work_check_command(work) < 0 && errno == EINVAL);
    assert(snag_unlink_at(work, ".cache", false) == 0);
    assert(snag_mkdir_private_at(work, ".cache") == 0);
    int cache = snag_open_read_at(work, ".cache", true);
    assert(cache >= 0 && symlink(root, fonts_path) == 0);
    assert(snag_media_work_check_command(work) < 0 && errno == EINVAL);
    assert(snag_unlink_at(cache, "fontconfig", false) == 0);
    assert(snag_mkdir_private_at(cache, "fontconfig") == 0);
    int fonts = snag_open_read_at(cache, "fontconfig", true);
    assert(fonts >= 0 && symlink(outside, leaf) == 0);

    assert(snag_media_work_check(work) < 0 && errno == EINVAL);
    assert(snag_media_work_check_command(work) == 0);
    snag_file_info info;
    assert(snag_lstat_at(fonts, "font.cache", &info) < 0 && errno == ENOENT);
    fd = snag_open_read_at(scratch, "font-cache-target", false);
    char contents[7];
    assert(fd >= 0 && read(fd, contents, sizeof(contents)) == (ssize_t)sizeof(contents));
    assert(memcmp(contents, "outside", sizeof(contents)) == 0);
    close(fd);

    assert(symlink(outside, pdf) == 0);
    assert(snag_media_work_check_command(work) < 0 && errno == EINVAL);
    assert(snag_unlink_at(work, "probe.pdf", false) == 0);
    assert(snag_mkdir_private_at(fonts, "nested") == 0);
    char *nested = snag_path_join(fonts_path, "nested/font.cache");
    assert(nested && symlink(outside, nested) == 0);
    assert(snag_media_work_check_command(work) < 0 && errno == EINVAL);
    assert(unlink(nested) == 0 && snag_unlink_at(fonts, "nested", true) == 0);
    free(nested);

    assert(symlink(outside, leaf) == 0);
    assert(snag_lstat_at(fonts, "font.cache", &info) == 0 && info.st_size > 0);
    uint64_t link_bytes = (uint64_t)info.st_size;
    fd = snag_create_private_at(work, "probe.pdf", true);
    assert(fd >= 0 && snag_truncate(fd, SNAG_MEDIA_WORK_MAX - link_bytes) == 0);
    assert(snag_media_work_check_command(work) == 0);
    assert(symlink(outside, leaf) == 0);
    assert(snag_truncate(fd, SNAG_MEDIA_WORK_MAX - link_bytes + 1u) == 0);
    assert(snag_media_work_check_command(work) < 0 && errno == EFBIG);
    assert(snag_unlink_at(fonts, "font.cache", false) == 0 || errno == ENOENT);
    assert(snag_truncate(fd, 0) == 0);
    close(fd);

    /* Two directories, the PDF, and 4092 cache files leave one entry. */
    for (unsigned int i = 0; i < 4092u; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "%u.cache", i);
        fd = snag_create_private_at(fonts, name, true);
        assert(fd >= 0);
        close(fd);
    }
    assert(symlink(outside, leaf) == 0);
    assert(snag_media_work_check_command(work) == 0);
    assert(symlink(outside, leaf) == 0);
    char *extra = snag_path_join(fonts_path, "extra.cache");
    assert(extra && symlink(outside, extra) == 0);
    assert(snag_media_work_check_command(work) < 0 && errno == EFBIG);
    free(extra);

    close(fonts);
    close(cache);
    close(work);
    assert(snag_media_work_remove(scratch, error, sizeof(error)) == 0);
    assert(snag_unlink_at(scratch, "font-cache-target", false) == 0);
    free(outside);
    free(pdf);
    free(leaf);
    free(fonts_path);
    free(cache_path);
    free(dir);
    close(scratch);
    assert(rmdir(root) == 0);
    free(root);
}
#endif /* !_WIN32 */

static void
test_media(const struct snag_session *session)
{
    const unsigned char data[] = {0, 1, 2, 0xff, 0x80, 7};
    char error[256];
    char *source = snag_path_join(session->cwd, "input.png");
    char *link = snag_path_join(session->cwd, "alias.png");
    json_t *asset = NULL, *bad = NULL;
    struct snag_buf bytes;
    snag_file_info info;
    unsigned int calls = 0;
    int fd, media_fd;
    assert(source && link);
    fd = open(source, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && snag_write_full(fd, data, sizeof(data)) == 0);
    close(fd);
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "input.png", "image/png",
               sizeof(data), NULL, NULL, &asset, error, sizeof(error)) == 0);
    assert(asset && snag_media_valid(asset));
    media_fd = snag_open_read_at(session->dir_fd, "media", true);
    assert(media_fd >= 0);
    assert(snag_lstat_at(media_fd, snag_json_string(asset, "id"), &info) == 0);
    assert(info.st_size == (int64_t)sizeof(data) && info.st_nlink == 1u);
    assert((info.st_mode & 077u) == 0);
    /* A caller changing/removing the original cannot affect accepted bytes. */
    fd = open(source, O_WRONLY | O_TRUNC);
    assert(fd >= 0 && snag_write_full(fd, "other", 5u) == 0);
    close(fd);
    assert(unlink(source) == 0);
    snag_buf_init(&bytes, 32u);
    assert(snag_buf_append(&bytes, "prefix", 6u) == 0);
    assert(snag_media_read(session->dir_fd, asset, &bytes, error, sizeof(error)) == 0);
    assert(bytes.len == 6u + sizeof(data));
    assert(!memcmp(bytes.data + 6u, data, sizeof(data)));
    /* Validation cannot permit a retained-reference path to escape media/. */
    bad = json_deep_copy(asset);
    assert(bad && snag_json_set_new(bad, "id", json_string("../events.jsonl")) == 0);
    assert(!snag_media_valid(bad));
    assert(snag_media_read(session->dir_fd, bad, &bytes, error, sizeof(error)) < 0);
    assert(bytes.len == 6u + sizeof(data));
    json_decref(bad);
    bad = json_deep_copy(asset);
    assert(
        snag_json_set_new(bad, "sha256",
            json_string("0000000000000000000000000000000000000000000000000000000000000000")) == 0);
    assert(snag_media_read(session->dir_fd, bad, &bytes, error, sizeof(error)) < 0);
    assert(bytes.len == 6u + sizeof(data));
    json_decref(bad);
    bad = NULL;
    /* Path traversal rejects symlinks and binary input isn't mistaken for text. */
    fd = open(source, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && snag_write_full(fd, data, sizeof(data)) == 0);
    close(fd);
    assert(symlink(source, link) == 0);
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "alias.png", "image/png", 32u, NULL,
               NULL, &bad, error, sizeof(error)) < 0 &&
           !bad);
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "input.png", "image/png", 2u, NULL,
               NULL, &bad, error, sizeof(error)) < 0 &&
           !bad);
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "input.png", "image/png", 32u,
               cancel_media, &calls, &bad, error, sizeof(error)) < 0 &&
           !bad);
    assert(errno == ECANCELED && calls == 2u);
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "input.png", "text/plain\ninvalid",
               32u, NULL, NULL, &bad, error, sizeof(error)) < 0 &&
           !bad);
    /* Reopened session directory reads retained assets, not the live source. */
    fd = snag_open_read(session->dir_path, true);
    assert(fd >= 0);
    snag_buf_reset(&bytes);
    assert(snag_media_read(fd, asset, &bytes, error, sizeof(error)) == 0);
    close(fd);
    /* Corruption and missing files fail without exposing a partial append. */
    fd = snag_create_private_at(media_fd, snag_json_string(asset, "id"), false);
    assert(fd >= 0 && snag_write_full(fd, "X", 1u) == 0);
    close(fd);
    assert(snag_media_read(session->dir_fd, asset, &bytes, error, sizeof(error)) < 0);
    assert(bytes.len == sizeof(data));
    assert(snag_unlink_at(media_fd, snag_json_string(asset, "id"), false) == 0);
    assert(snag_media_read(session->dir_fd, asset, &bytes, error, sizeof(error)) < 0);
    assert(bytes.len == sizeof(data));
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "input.png", "image/png", 32u, NULL,
               NULL, &bad, error, sizeof(error)) == 0);
    assert(unlink(source) == 0 && unlink(link) == 0);
    close(media_fd);
    assert(snag_media_remove(session->dir_fd, error, sizeof(error)) == 0);
    assert(snag_media_read(session->dir_fd, bad, &bytes, error, sizeof(error)) < 0);
    assert(snag_media_remove(session->dir_fd, error, sizeof(error)) == 0);
    /* Scratch cleanup and live-worker ownership also work in lean builds. */
    int work = snag_media_work_open(session->dir_fd, error, sizeof(error));
    assert(work >= 0);
    assert(snag_mkdir_private_at(work, "profile") == 0);
    int profile = snag_open_read_at(work, "profile", true);
    assert(profile >= 0);
    int residue = snag_create_private_at(profile, "residue", true);
    assert(residue >= 0 && snag_write_full(residue, "private", 7u) == 0);
    close(residue);
    assert(snag_media_work_check(work) == 0);
    /* Cleanup removes an unexpected link itself, preserving its destination. */
    char *work_path = snag_path_join(session->dir_path, SNAG_MEDIA_WORK_NAME);
    char *link_path = snag_path_join(work_path, "outside");
    assert(link_path && symlink(session->dir_path, link_path) == 0);
    assert(snag_media_work_check(work) < 0);
    assert(snag_unlink_at(work, "outside", false) == 0);
    free(link_path);
    free(work_path);
    residue = snag_create_private_at(profile, "too-large", true);
    assert(residue >= 0 && snag_truncate(residue, SNAG_MEDIA_WORK_MAX + 1ull) == 0);
    close(residue);
    assert(snag_media_work_check(work) < 0);
    assert(snag_unlink_at(profile, "too-large", false) == 0);
    close(profile);
    struct snag_directory_lock lock = {.fd = -1};
    assert(snag_directory_lock_acquire(work, &lock) == 0);
    assert(snag_media_work_remove(session->dir_fd, error, sizeof(error)) == 1);
    assert(snag_media_work_open(session->dir_fd, error, sizeof(error)) < 0);
    /* Retained inventory can exceed the removed 1 GiB / 4096-file caps.
     * Sparse fixtures avoid allocating that logical size in the test. */
    assert(snag_mkdir_private_at(session->dir_fd, "media") == 0);
    media_fd = snag_open_read_at(session->dir_fd, "media", true);
    assert(media_fd >= 0);
    for (unsigned int i = 0; i < 4097u; ++i) {
        char retained_id[33];
        snprintf(retained_id, sizeof(retained_id), "%032x", i);
        residue = snag_create_private_at(media_fd, retained_id, true);
        assert(residue >= 0);
        if (!i) assert(snag_truncate(residue, (1ull << 30) + 1u) == 0);
        close(residue);
    }
    json_t *accepted = NULL;
    assert(snag_media_save(session->dir_fd, data, sizeof(data), "image/png", &accepted, error,
               sizeof(error)) == 0);
    json_decref(accepted);
    accepted = NULL;
    fd = open(source, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && snag_write_full(fd, data, sizeof(data)) == 0);
    close(fd);
    assert(snag_media_snapshot(session->dir_fd, session->cwd, "input.png", "image/png",
               sizeof(data), NULL, NULL, &accepted, error, sizeof(error)) == 0);
    json_decref(accepted);
    assert(unlink(source) == 0);
    close(media_fd);
    assert(snag_media_remove(session->dir_fd, error, sizeof(error)) == 0);
    assert(snag_directory_lock_release(&lock) == 0);
    close(work);
    assert(snag_media_work_remove(session->dir_fd, error, sizeof(error)) == 0);
    assert(snag_media_work_remove(session->dir_fd, error, sizeof(error)) == 0);
    assert(snag_lstat_at(session->dir_fd, SNAG_MEDIA_WORK_NAME, &info) < 0 && errno == ENOENT);
    json_decref(bad);
    json_decref(asset);
    snag_buf_free(&bytes);
    free(source);
    free(link);
}

static void
test_refusal_diagnostic(const char *cwd)
{
    struct snag_session session;
    char error[256] = {0};

    /* A refused transition must name the clause that failed and the call it
     * concerned, so a crash report is diagnostic without a debug build. */
    snag_session_init(&session);
    assert(
        snag_session_prepare(&session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    assert(snag_session_commit(&session, "tool_finished",
               json_pack("{s:s}", "call_id", "0123456789abcdef"), NULL, error, sizeof(error)) < 0);
    assert(strstr(error, "clause=keys") != NULL);
    assert(strstr(error, "call=0123456789abcdef") != NULL);
    /* The same refusal is persisted beside the session, so a later occurrence is captured without
     * anyone keeping a terminal scrollback. Read the live session's own directory rather than
     * assuming the layout, and scan the whole append-only file. */
    {
        char path[PATH_MAX];
        char content[4096];
        size_t got;
        FILE *log;
        (void)snprintf(path, sizeof(path), "%s/refusals.log", session.cwd);
        log = fopen(path, "r");
        assert(log != NULL);
        got = fread(content, 1u, sizeof(content) - 1u, log);
        content[got] = '\0';
        (void)fclose(log);
        assert(strstr(content, "clause=keys") != NULL);
        assert(strstr(content, "call=0123456789abcdef") != NULL);
    }
    snag_session_close(&session);
}

static void
test_many_queued_turns(struct snag_store *store, const char *cwd)
{
    static const char turn_id[] = "55555555555555555555555555555555";
    struct snag_session session;
    char error[256] = {0};

    snag_session_init(&session);
    assert(snag_session_create(store, &session, cwd, "default", "gpt-5.5-2026-04-23", "default",
               error, sizeof(error)) == 0);
    commit_event(&session, "turn_started", turn_started_data(&session, turn_id));
    for (unsigned int i = 0; i < 130u; ++i) {
        char queue_id[SNAG_ID_HEX_LEN + 1u], text[32];
        (void)snprintf(queue_id, sizeof(queue_id), "%032x", 0x400000u + i);
        (void)snprintf(text, sizeof(text), "queued %u", i);
        commit_event(&session, "future_turn_queued", queued_data(turn_id, queue_id, text));
    }
    assert(session.pending_queue_count == 130u);
    assert(session.pending_queue_bytes > 0u);
    assert(strcmp(session.pending_queue[129].text, "queued 129") == 0);
    snag_session_close(&session);
}

static void
test_image_compaction_control(struct snag_store *store, const char *cwd)
{
    struct snag_session session;
    char id[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
    uint64_t source_seq;

    snag_session_init(&session);
    assert(snag_session_create(
               store, &session, cwd, "default", "model", "high", error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    source_seq = session.next_seq - 1u;
    commit_event(&session, "control_requested",
        checked_json(json_pack("{s:i,s:s,s:I}", "control", (int)SNAG_CONTROL_COMPACT, "origin",
            "image_boundary", "source_seq", (json_int_t)source_seq)));
    assert(session.pending_controls & SNAG_CONTROL_COMPACT);
    assert(session.compact_control_image_boundary);
    assert(session.compact_control_source_seq == source_seq);
    snag_session_close(&session);

    snag_session_init(&session);
    assert(snag_session_open(store, &session, id, error, sizeof(error)) == 0);
    assert(session.pending_controls & SNAG_CONTROL_COMPACT);
    assert(session.compact_control_image_boundary);
    assert(session.compact_control_source_seq == source_seq);
    commit_event(&session, "control_started",
        checked_json(json_pack("{s:i}", "control", (int)SNAG_CONTROL_COMPACT)));
    commit_event(&session, "control_finished",
        checked_json(json_pack("{s:i}", "control", (int)SNAG_CONTROL_COMPACT)));
    assert(!(session.pending_controls & SNAG_CONTROL_COMPACT));
    assert(!session.compact_control_image_boundary);
    assert(session.compact_control_source_seq == 0u);
    snag_session_close(&session);
}

/* Write intentionally obsolete/malformed records only into an owned fixture.
 * The normal commit path must continue refusing these records. */
static void
append_import_fixture(struct snag_session *source, const char *type, json_t *data, bool bad_pointer)
{
    assert(!source->binary);
    bool checkpoint = !strcmp(type, "session_checkpoint");
    struct snag_buf bytes = {.max = SNAG_MAX_EVENT_LINE};
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    json_t *event = json_pack("{s:O,s:s,s:I,s:s,s:I,s:s,s:i}", "data", data, "prev_sha256",
        source->prev_sha256, "seq", (json_int_t)source->next_seq, "session_id", source->id,
        "time_ms", (json_int_t)source->last_time_ms, "type", type, "v",
        source->format_version == 4u ? 2 : 1);
    json_decref(data);
    assert(event);
    if (source->format_version == 4u)
        assert(!json_object_set_new(event, "checkpoint_offset",
            json_integer(bad_pointer  ? 0
                         : checkpoint ? source->log_end
                                      : source->checkpoint_offset)));
    assert(!snag_json_digest(event, digest));
    assert(!json_object_set_new(event, "event_sha256", json_string(digest)));
    assert(!snag_json_canonical(event, &bytes) && !snag_buf_putc(&bytes, '\n'));
    assert(!snag_write_full(source->log_fd, bytes.data, bytes.len));
    assert(!snag_sync_file(source->log_fd));
    if (checkpoint) {
        source->checkpoint_seq = source->next_seq;
        source->checkpoint_offset = source->log_end;
    }
    source->log_end += (int64_t)bytes.len;
    ++source->next_seq;
    memcpy(source->prev_sha256, digest, sizeof(digest));
    snag_buf_free(&bytes);
    json_decref(event);
}

static int
reconcile_count(void *opaque, const struct snag_session *session, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    uint64_t *count = opaque;
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    assert(session && session->next_seq == seq + 1u && seq == *count + 1u);
    ++*count;
    return 0;
}

static int
reconcile_append(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    struct snag_session *source = opaque;
    (void)state;
    (void)type;
    (void)data;
    (void)error;
    (void)error_size;
    if (seq == 1u) assert(!snag_write_full(source->log_fd, "{new", 4u));
    return 0;
}

static int
reconcile_cancel(void *opaque, const struct snag_session *state, uint64_t seq, const char *type,
    const json_t *data, char *error, size_t error_size)
{
    (void)opaque;
    (void)state;
    (void)type;
    (void)data;
    return seq == 2u ? snag_fail(error, error_size, ECANCELED, "import interrupted") : 0;
}

static void
test_legacy_reconciliation(struct snag_store *store, const char *cwd)
{
    char error[256];
    struct snag_session source, restored;
    struct snag_legacy_recovery recovery;
    char *work = snag_path_join(cwd, "import-work");
    char *refusals = snag_path_join(work, "refusals.log");
    assert(work && refusals && !mkdir(work, 0700));
    snag_session_init(&source);
    snag_session_init(&restored);
    assert(!legacy_fixture_create(
        store, &source, work, "default", "model", "default", error, sizeof(error)));
    commit_event(&source, "goal_started",
        goal_started_data("11111111111111111111111111111111", "retain this objective"));
    commit_event(&source, "timer_scheduled",
        json_pack("{s:s,s:I,s:s}", "timer_id", "22222222222222222222222222222222", "due_ms",
            (json_int_t)1234, "text", "remind me"));
    assert(!snag_session_checkpoint(&source, error, sizeof(error)));
    commit_event(&source, "effort_changed",
        json_pack("{s:s,s:s}", "old_effort", "default", "new_effort", "high"));
    append_import_fixture(&source, "session_checkpoint",
        json_pack("{s:i,s:s}", "snapshot_v", 999, "state", "obsolete derived body"), true);
    int64_t bad_checkpoint = source.checkpoint_offset, checkpoint_end = source.log_end;
    commit_event(&source, "banner_updated", json_pack("{s:s}", "text", "after bad checkpoint"));
    uint64_t seen = 0;
    int64_t size = source.log_end;
    assert(snag_seek(source.log_fd, 7, SEEK_SET) == 7);
    assert(!snag_store_reconcile_legacy(
        &source, &restored, reconcile_count, &seen, &recovery, error, sizeof(error)));
    assert(seen == source.next_seq - 1u && recovery.verified_records == seen);
    assert(recovery.discarded_checkpoints == 2u && recovery.repaired_pointers == 1u);
    assert(
        recovery.verified_end == size && !recovery.incomplete_tail_bytes && !recovery.problem_seq);
    assert(restored.goal_status == SNAG_GOAL_ACTIVE && restored.timer_due_ms == 1234u);
    assert(!strcmp(restored.goal_prompt, "retain this objective"));
    assert(!strcmp(restored.banner_text, "after bad checkpoint"));
    assert(!restored.checkpoint_state && !restored.checkpoint_context);
    assert(restored.dir_fd < 0 && restored.log_fd < 0 && restored.lock_fd < 0);
    assert(snag_seek(source.log_fd, 0, SEEK_CUR) == 7 && source.log_end == size);
    {
        struct snag_session view = restored; /* Verified prefix, borrowed descriptor. */
        view.log_fd = source.log_fd;
        struct snag_journal_cursor cursor = {0};
        assert(!snag_store_legacy_cursor_at(&view, 0, &cursor, error, sizeof(error)));
        assert(cursor.next_seq == 1u && cursor.offset == 0 &&
               strspn(cursor.prev_sha256, "0") == SNAG_SHA256_HEX_LEN);
        assert(!snag_store_legacy_cursor_at(&view, bad_checkpoint, &cursor, error, sizeof(error)));
        assert(cursor.next_seq == source.next_seq - 2u && cursor.offset == bad_checkpoint);
        assert(!snag_store_legacy_cursor_at(&view, checkpoint_end, &cursor, error, sizeof(error)));
        assert(cursor.next_seq == source.next_seq - 1u && cursor.offset == checkpoint_end);
        assert(!snag_store_legacy_cursor_at(&view, size, &cursor, error, sizeof(error)));
        assert(cursor.next_seq == source.next_seq && cursor.offset == size &&
               !strcmp(cursor.prev_sha256, source.prev_sha256));
        struct snag_journal_cursor saved;
        memcpy(&saved, &cursor, sizeof(saved));
        const int64_t invalid[] = {-1, size + 1, bad_checkpoint + 1, checkpoint_end - 1};
        for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
            assert(
                snag_store_legacy_cursor_at(&view, invalid[i], &cursor, error, sizeof(error)) < 0);
            assert(errno == EINVAL && !memcmp(&saved, &cursor, sizeof(saved)));
        }
        assert(snag_seek(source.log_fd, 0, SEEK_CUR) == 7);
    }
    json_t *expected = snag_checkpoint_state_encode(&source);
    json_t *actual = snag_checkpoint_state_encode(&restored);
    assert(expected && actual && json_equal(expected, actual));
    json_decref(expected);
    json_decref(actual);
    assert_session_lock_retained(&source, "after legacy import");

    /* A torn append is counted, never truncated or interpreted as an event. */
    assert(!snag_write_full(source.log_fd, "{torn", 5u));
    assert(snag_seek(source.log_fd, 7, SEEK_SET) == 7);
    assert(!snag_store_reconcile_legacy(
        &source, &restored, NULL, NULL, &recovery, error, sizeof(error)));
    assert(recovery.incomplete_tail_bytes == 5u && recovery.verified_end == size);
    assert(snag_seek(source.log_fd, 0, SEEK_CUR) == 7);
    struct stat st;
    assert(!fstat(source.log_fd, &st) && st.st_size == size + 5);
    assert(!snag_truncate(source.log_fd, size)); /* Fixture cleanup, not importer behavior. */

    const char *saved_prompt = restored.goal_prompt;
    uint64_t saved_seq = restored.next_seq;
    assert(snag_store_reconcile_legacy(
               &source, &restored, reconcile_cancel, NULL, &recovery, error, sizeof(error)) < 0 &&
           errno == ECANCELED);
    assert(recovery.verified_records == 1u && recovery.problem_seq == 2u);
    assert(recovery.problem_start == recovery.verified_end &&
           recovery.problem_end > recovery.problem_start);
    assert(restored.goal_prompt == saved_prompt && restored.next_seq == saved_seq);
    assert(snag_store_reconcile_legacy(&source, &restored, reconcile_append, &source, &recovery,
               error, sizeof(error)) < 0 &&
           errno == EAGAIN);
    assert(strstr(error, "changed during import") && recovery.problem_seq == 1u);
    assert(recovery.problem_start == 0 && recovery.problem_end == size);
    assert(restored.goal_prompt == saved_prompt && restored.next_seq == saved_seq);
    assert(!snag_truncate(source.log_fd, size));

    /* Discarding a snapshot body must never bypass canonical hash verification. */
    char record[512];
    ssize_t n = pread(source.log_fd, record, sizeof(record) - 1u, bad_checkpoint);
    assert(n > 0);
    record[n] = '\0';
    char *value = strstr(record, "obsolete derived body");
    assert(value);
    int writer = openat(source.dir_fd, "events.jsonl", O_WRONLY | O_CLOEXEC);
    int64_t changed_offset = bad_checkpoint + (int64_t)(value - record);
    assert(writer >= 0 && pwrite(writer, "O", 1u, changed_offset) == 1);
    assert(snag_store_reconcile_legacy(
               &source, &restored, NULL, NULL, &recovery, error, sizeof(error)) < 0);
    assert(strstr(error, "digest mismatch") && recovery.problem_seq == 6u);
    assert(recovery.verified_records == 5u && recovery.verified_end == bad_checkpoint);
    assert(recovery.problem_start == bad_checkpoint && recovery.problem_end == checkpoint_end);
    assert(restored.goal_prompt == saved_prompt && restored.next_seq == saved_seq);
    assert(pwrite(writer, "o", 1u, changed_offset) == 1 && !close(writer));

    /* A committed invalid semantic event is not a replaceable checkpoint. */
    append_import_fixture(&source, "goal_completed",
        goal_actor_data("33333333333333333333333333333333", "model"), false);
    assert(snag_store_reconcile_legacy(
               &source, &restored, NULL, NULL, &recovery, error, sizeof(error)) < 0);
    assert(strstr(error, "goal_completed") && recovery.problem_seq == saved_seq);
    assert(recovery.verified_end == size && recovery.problem_start == size);
    assert(recovery.problem_end == source.log_end && restored.next_seq == saved_seq);
    assert(restored.goal_prompt == saved_prompt && restored.goal_status == SNAG_GOAL_ACTIVE);
    assert(access(refusals, F_OK) < 0 && errno == ENOENT);
    assert(!snag_truncate(source.log_fd, size));
    source.log_end = size;
    source.next_seq = saved_seq;
    memcpy(source.prev_sha256, restored.prev_sha256, sizeof(source.prev_sha256));
    append_import_fixture(&source, "future_required_event", json_object(), false);
    assert(snag_store_reconcile_legacy(
               &source, &restored, NULL, NULL, &recovery, error, sizeof(error)) < 0 &&
           errno == ENOTSUP);
    assert(recovery.problem_seq == saved_seq && recovery.problem_start == size &&
           recovery.problem_end == source.log_end && restored.next_seq == saved_seq);
    int lock = source.lock_fd;
    source.lock_fd = -1;
    assert(snag_store_reconcile_legacy(
               &source, &restored, NULL, NULL, &recovery, error, sizeof(error)) < 0 &&
           errno == EINVAL);
    source.lock_fd = lock;
    assert(restored.goal_prompt == saved_prompt);
    snag_session_close(&source);
    snag_session_close(&restored);

    /* Format2's permissive ordinary replay must not hide lost state in import. */
    assert(!legacy_fixture_create(
        store, &source, work, "default", "model", "high", error, sizeof(error)));
    assert(!snag_truncate(source.log_fd, 0));
    source.log_end = 0;
    source.next_seq = 1u;
    source.format_version = 2u;
    memset(source.prev_sha256, '0', SNAG_SHA256_HEX_LEN);
    append_import_fixture(&source, "session_created",
        json_pack("{s:s,s:s,s:s,s:i,s:s,s:s}", "default_effort", "high", "default_model", "model",
            "default_provider", "default", "format", 2, "protocol", "responses", "workspace", work),
        false);
    size = source.log_end;
    append_import_fixture(&source, "effort_changed",
        json_pack("{s:s,s:s}", "old_effort", "not-the-old-value", "new_effort", "low"), false);
    assert(snag_store_reconcile_legacy(
               &source, &restored, NULL, NULL, &recovery, error, sizeof(error)) < 0);
    assert(strstr(error, "effort_changed") && recovery.verified_records == 1u);
    assert(recovery.problem_seq == 2u && recovery.problem_start == size);
    assert(recovery.problem_end == source.log_end && restored.log_fd < 0 && !restored.cwd);
    assert(access(refusals, F_OK) < 0 && errno == ENOENT);
    assert(!snag_truncate(source.log_fd, 0));
    assert(snag_store_reconcile_legacy(
               &source, &restored, NULL, NULL, &recovery, error, sizeof(error)) < 0);
    assert(strstr(error, "no complete events") && !recovery.verified_records &&
           recovery.problem_seq == 1u && !recovery.problem_start && !recovery.problem_end);
    snag_session_close(&source);
    snag_session_close(&restored);
    free(refusals);
    free(work);
}

static void
test_checkpoint_text_width(void)
{
    struct snag_session session = {0};
    json_t *state = snag_checkpoint_state_encode(&session);
    assert(state && json_string_length(json_object_get(state, "id")) == 0u);
    json_decref(state);

    memset(session.id, 'x', sizeof(session.id));
    assert(!snag_checkpoint_state_encode(&session));
    session.id[sizeof(session.id) - 1u] = '\0';
    state = snag_checkpoint_state_encode(&session);
    assert(state && json_string_length(json_object_get(state, "id")) == sizeof(session.id) - 1u);
    json_decref(state);
}

void test_store_binary(void);
void test_store_optimize(void);
int fixture_storage_command(const char *operation, const char *path);
int fixture_pager_append(const char *journal_path, const char *index_path);
void test_store_binary_receipt(void);
void test_store_binary_receipts_find(void);
void test_store_binary_image(void);
void test_store_binary_wire(void);
void test_store_binary_tail(void);
void test_store_binary_index(void);
void test_store_binary_checkpoint_index(void);
void test_store_binary_index_tree(void);
void test_store_binary_io(void);
void test_store_binary_publish(void);
void test_store_binary_checkpoint(void);
void test_store_binary_controls(void);
void test_store_binary_texts(void);
void test_store_binary_calls(void);
void test_store_binary_processes(void);
void test_store_binary_inputs(void);
void test_store_binary_payloads(void);
void test_store_binary_event(void);
void test_store_binary_legacy(void);
void test_store_binary_replay(struct snag_store *store, const char *cwd);
void test_store_recovery_boundary(struct snag_store *store, const char *cwd);
void test_store_binary_recovery_codec(void);

/* Test binary only. The caller supplies disposable, already sealed fixtures. */
static int
fixture_recovery_boundary(const char *dotdir, const char *path)
{
    char error[256] = {0};
    json_t *input = json_load_file(path, JSON_REJECT_DUPLICATES, NULL);
    assert(input);
    const json_t *event = json_object_get(input, "event");
    const json_t *cut = json_object_get(event, "cut");
    const json_t *files = json_object_get(input, "files");
    struct snag_managed_resume_cut pins;
    assert(!snag_json_integer_u64(files, "directory_dev", &pins.directory_dev));
    assert(!snag_json_integer_u64(files, "directory_ino", &pins.directory_ino));
    assert(!snag_json_integer_u64(files, "lock_dev", &pins.lock_dev));
    assert(!snag_json_integer_u64(files, "lock_ino", &pins.lock_ino));
    assert(!snag_json_integer_u64(files, "journal_dev", &pins.journal_dev));
    assert(!snag_json_integer_u64(files, "journal_ino", &pins.journal_ino));
    assert(!snag_json_integer_u64(cut, "seq", &pins.seq));
    assert(!snag_json_integer_u64(cut, "end", &pins.end));
    assert(snag_strcpy(pins.sha256, sizeof(pins.sha256), snag_json_string(cut, "sha256")));
    struct snag_store store;
    snag_store_init(&store);
    assert(!snag_store_open(&store, dotdir, error, sizeof(error)));
    struct snag_journal_cursor boundary;
    int rc = snag_store_write_recovery_boundary(&store, &pins, event,
        json_object_get(input, "origin"), &boundary, error, sizeof(error));
    if (rc < 0) {
        fprintf(stderr, "%s\n", error);
    } else {
        printf("{\"seq\":%llu,\"end\":%llu,\"sha256\":\"%s\"}\n",
            (unsigned long long)(boundary.next_seq - 1u),
            (unsigned long long)boundary.offset, boundary.prev_sha256);
    }
    snag_store_close(&store);
    json_decref(input);
    return rc < 0;
}

int
main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--check-context-recovery")) {
        struct snag_store store;
        char error[256];
        snag_store_init(&store);
        assert(!snag_store_open(&store, argv[2], error, sizeof(error)));
        test_store_binary_recovery_codec();
        test_store_recovery_boundary(&store, argv[2]);
        snag_store_close(&store);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--fixture-recovery-boundary"))
        return fixture_recovery_boundary(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--check-update-goal-resume")) {
        struct snag_store store;
        char error[256];
        snag_store_init(&store);
        assert(!snag_store_open(&store, argv[2], error, sizeof(error)));
        test_update_goal_resume_checkpoint(&store, argv[3]);
        snag_store_close(&store);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--rebase-context")) {
        struct snag_store store;
        struct snag_session session;
        snag_store_init(&store);
        snag_session_init(&session);
        char error[256] = {0};
        assert(!snag_store_open(&store, argv[2], error, sizeof(error)));
        assert(!snag_session_open(&store, &session, argv[3], error, sizeof(error)));
        const char *turn = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        commit_event(&session, "turn_started", turn_started_data(&session, turn));
        commit_event(&session, "context_rebased", checked_json(json_pack("{s:s,s:s}",
            "reason", "turn_recovery", "turn_id", turn)));
        assert(!snag_session_checkpoint(&session, error, sizeof(error)));
        snag_session_close(&session);
        snag_store_close(&store);
        return 0;
    }
#if defined(__linux__) && defined(__x86_64__)
    if (argc == 4 && !strcmp(argv[1], "--resume-reads")) {
        struct snag_store store;
        struct snag_session *session = malloc(sizeof(*session));
        assert(session);
        snag_store_init(&store);
        snag_session_init(session);
        char error[256] = {0};
        storage_read_watch = true;
        assert(!snag_store_open(&store, argv[2], error, sizeof(error)));
        if (snag_session_open(&store, session, argv[3], error, sizeof(error)) < 0) {
            fprintf(stderr, "resume: %s\n", error);
            return 1;
        }
        snag_session_close(session);
        snag_store_close(&store);
        storage_read_watch = false;
        printf("%llu %llu\n", (unsigned long long)storage_read_calls,
            (unsigned long long)storage_read_bytes);
        free(session);
        return 0;
    }
#endif
    if (argc == 2 && !strcmp(argv[1], "--fork-goal-checkpoint"))
        return test_fork_goal_checkpoint();
    if (argc == 3 && !strcmp(argv[1], "--sequential-history-scan")) {
        struct snag_store store;
        char error[256];
        snag_store_init(&store);
        assert(!snag_store_open(&store, argv[2], error, sizeof(error)));
        test_sequential_history_scan(&store, argv[2]);
        snag_store_close(&store);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--append-pager-fixture"))
        return fixture_pager_append(argv[2], argv[3]);
    if (argc == 3 && (!strcmp(argv[1], "--storage-records") ||
        !strcmp(argv[1], "--archive-bytes") || !strcmp(argv[1], "--append-optional")))
        return fixture_storage_command(argv[1], argv[2]);
    if (argc == 4 && (!strcmp(argv[1], "--read-history") || !strcmp(argv[1], "--read-boundary"))) {
        return fixture_history_read(argv[2], argv[3], !strcmp(argv[1], "--read-boundary"));
    }
    if (argc == 7 && !strcmp(argv[1], "--create-legacy")) {
        return legacy_fixture_command(argv[2], argv[3], argv[4], argv[5], argv[6]);
    }
    if (argc == 4 && snag_string_in(argv[1], "--seed-history-helper --append-history-helper"))
        return seed_history_helper(argv[2], argv[3], !strcmp(argv[1], "--append-history-helper"));
    assert(argc == 1);
#ifndef _WIN32
    test_office_font_cache();
#endif
    test_store_binary();
    test_store_optimize();
    test_store_binary_receipt();
    test_store_binary_receipts_find();
    test_store_binary_image();
    test_store_binary_wire();
    test_store_binary_tail();
    test_store_binary_index();
    test_store_binary_checkpoint_index();
    test_store_binary_index_tree();
    test_store_binary_io();
    test_store_binary_publish();
    test_store_binary_checkpoint();
    test_store_binary_controls();
    test_store_binary_texts();
    test_store_binary_calls();
    test_store_binary_processes();
    test_store_binary_inputs();
    test_store_binary_payloads();
    test_store_binary_event();
    test_store_binary_legacy();
    test_checkpoint_text_width();
    char *temp =
        snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", "snajpagent-store-XXXXXX");
    char state[4096];
    char cwd[4096];
    char cwd2[4096];
    char id[SNAG_ID_HEX_LEN + 1u];
    char id_prefix[9];
    char trash_name[SNAG_ID_HEX_LEN + 1u + SNAG_ID_HEX_LEN + 1u];
    char error[256];
    struct snag_store store;
    struct snag_session session;
    off_t durable_end;
    uint64_t durable_seq;
    json_t *bad;

    assert(temp && mkdtemp(temp));
    assert(snprintf(state, sizeof(state), "%s/state", temp) > 0);
    assert(snprintf(cwd, sizeof(cwd), "%s/work", temp) > 0);
    assert(mkdir(state, 0700) == 0);
    assert(mkdir(cwd, 0700) == 0);
    assert(snprintf(cwd2, sizeof(cwd2), "%s/work2", temp) > 0);
    assert(mkdir(cwd2, 0700) == 0);
    snag_store_init(&store);
    snag_session_init(&session);
    assert(snag_store_open(&store, state, error, sizeof(error)) == 0);
#ifndef _WIN32
    test_private_fd_observation(&store);
#endif
    test_pending_session(&store, cwd);
    test_long_session_list(&store, cwd);
#if defined(__linux__) && defined(__x86_64__)
    test_catalog_concurrent_append(cwd);
#endif
    test_reverse_history(&store, cwd);
    test_forward_history(&store, cwd);
    test_fork_session(&store, cwd);
    assert(!test_fork_goal_checkpoint());
    test_history_prefix(&store, cwd);
    test_history_snapshot_refresh(&store, cwd);
    test_native_history_observe(&store, cwd);
    test_sequential_history_scan(&store, cwd);
    test_stale_native_history_index(&store, cwd);
    test_upload_staging_lifecycle(&store, cwd);
    test_retry_and_service_tier(&store, cwd);
    test_goal_wait_channel(&store, cwd);
    test_update_goal_resume_checkpoint(&store, cwd);
    test_inactive_goal_replacement(&store, cwd);
    test_irc_conversation_checkpoint(&store, cwd);
    test_checkpoint_optional_download_queue(cwd);
    test_one_file_checkpoint(&store, cwd);
    test_legacy_reconciliation(&store, cwd);
    test_large_embedded_checkpoint(&store, cwd);
    test_failed_append_retry(&store, cwd);
    test_pending_input_media(&store, cwd);
    test_turn_config_domain(&store, cwd);
    test_archive_projection_data(&store, cwd);
    test_store_binary_replay(&store, cwd);
    test_journal_lifetime_boundaries(&store, cwd);
    /* Released-format lifecycle and raw descriptor/JSONL byte faults. Native
     * default creation and history are exercised by the focused tests above. */
    assert(legacy_fixture_create(&store, &session, cwd, "default", "gpt-5.5-2026-04-23", "default",
               error, sizeof(error)) == 0);
    test_media(&session);
    test_session_location(&store, &session);
    memcpy(id, session.id, sizeof(id));
    memcpy(id_prefix, session.id, 8u);
    id_prefix[8] = '\0';
    commit_event(&session, "model_selection_changed",
        json_pack("{s:s,s:s,s:s,s:s,s:s,s:s}", "old_model", "gpt-5.5-2026-04-23", "new_model",
            "gpt-5.5-2026-04-23-alt", "old_provider", "default", "new_provider", "default",
            "old_effort", "default", "new_effort", "default"));
    commit_event(
        &session, "effort_changed", change_data("old_effort", "default", "new_effort", "high"));
    assert(strcmp(session.default_model, "gpt-5.5-2026-04-23-alt") == 0);
    assert(strcmp(session.default_effort, "high") == 0);
    commit_event(&session, "cwd_changed", change_data("old_cwd", cwd, "new_cwd", cwd2));
    assert(strcmp(session.cwd, cwd2) == 0);
    {
        int writable = session.log_fd;
        uint64_t written = UINT64_MAX;
        json_t *change = change_data("old_cwd", cwd2, "new_cwd", cwd);

        session.log_fd = openat(session.dir_fd, "events.jsonl", O_RDONLY);
        assert(session.log_fd >= 0);
        struct snag_session before = session;
        assert(snag_session_commit(&session, "cwd_changed", json_incref(change), &written, error,
                   sizeof(error)) < 0);
        ++before.write_failures; /* Only the process-local error diagnostic advances. */
        assert(memcmp(&session, &before, sizeof(session)) == 0);
        assert(written == UINT64_MAX);
        assert(strcmp(session.cwd, cwd2) == 0);
        assert(strcmp(snag_json_string(change, "new_cwd"), cwd) == 0);
        json_decref(change);
        assert(close(session.log_fd) == 0);
        session.log_fd = writable;
    }
    durable_end = session.log_end;
    durable_seq = session.next_seq;
    bad = json_object();
    assert(bad);
    assert(snag_json_set_new(
               bad, "final_item_id", json_string("00000000000000000000000000000000")) == 0);
    assert(snag_json_set_new(
               bad, "final_response_id", json_string("00000000000000000000000000000000")) == 0);
    assert(snag_json_set_new(bad, "turn_id", json_string("00000000000000000000000000000000")) == 0);
    assert(snag_session_commit(&session, "turn_completed", bad, NULL, error, sizeof(error)) < 0);
    assert(session.log_end == durable_end);
    assert(session.next_seq == durable_seq);
    assert(snag_write_full(session.log_fd, "incomplete", 10u) == 0);
    assert(snag_sync_file(session.log_fd) == 0);
    int crashed_work = snag_media_work_open(session.dir_fd, error, sizeof(error));
    assert(crashed_work >= 0);
    int crashed_file = snag_create_private_at(crashed_work, "residue", true);
    assert(crashed_file >= 0 && snag_write_full(crashed_file, "residue", 7u) == 0);
    close(crashed_file);
    close(crashed_work);
    snag_session_close(&session);

    snag_session_init(&session);
    assert(snag_session_open(&store, &session, id, error, sizeof(error)) == 0);
    snag_file_info scratch_info;
    assert(
        snag_lstat_at(session.dir_fd, SNAG_MEDIA_WORK_NAME, &scratch_info) < 0 && errno == ENOENT);
    assert(session.log_end == durable_end);
    assert(session.next_seq == 5u);
    assert(session.turn_count == 0u);
    assert(strcmp(session.cwd, cwd2) == 0);
    assert(strcmp(session.default_model, "gpt-5.5-2026-04-23-alt") == 0);
    assert(strcmp(session.default_effort, "high") == 0);

    {
        char text[SNAG_IRC_TEXT_MAX + 2u];
        json_t *event;
        json_t *oversized;

        memset(text, 'x', sizeof(text) - 1u);
        text[sizeof(text) - 1u] = '\0';
        event = checked_json(json_pack("{s:s,s:b,s:s,s:b,s:s,s:b,s:s,s:s,s:i,s:s,s:i,s:b}",
            "endpoint", "local", "historical", 0, "kind", "message", "local", 1, "nick", "agent",
            "op", 0, "room", "#lab", "text", text, "timestamp_ms", 1000, "stream", "", "sequence",
            0, "input", 0));
        oversized = json_deep_copy(event);
        assert(oversized);
        durable_seq = session.next_seq;
        durable_end = session.log_end;
        assert(
            snag_session_commit(&session, "irc_event", oversized, NULL, error, sizeof(error)) < 0);
        assert(session.next_seq == durable_seq && session.log_end == durable_end);
        text[SNAG_IRC_TEXT_MAX] = '\0';
        assert(snag_json_set_new(event, "text", json_string(text)) == 0);
        struct snag_irc_event decoded;
        static const char *const kinds[] = {"connected", "disconnected", "join", "part", "quit",
            "nick", "message", "notice", "topic", "mode", "history_ready"};
        for (size_t i = 0u; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
            assert(snag_json_set_new(event, "kind", json_string(kinds[i])) == 0);
            assert(snag_irc_event_record_read("irc_event", event, &decoded) == 0);
            assert(decoded.kind == (enum snag_irc_event_kind)i);
            assert(decoded.timestamp_ms == 1000u && decoded.local && !decoded.op &&
                   !decoded.historical);
            assert(!strcmp(decoded.endpoint, "local") && !strcmp(decoded.room, "#lab") &&
                   !strcmp(decoded.nick, "agent") && !strcmp(decoded.text, text));
            json_t *encoded = snag_irc_event_data(&decoded);
            assert(encoded && json_equal(event, encoded));
            json_decref(encoded);
        }
        static const char *const invalid[] = {"{\"kind\":\"unknown\"}", "{\"endpoint\":\"\"}",
            "{\"room\":\"bad\\nroom\"}", "{\"nick\":null}", "{\"historical\":1}",
            "{\"local\":null}", "{\"op\":\"true\"}", "{\"timestamp_ms\":0}",
            "{\"timestamp_ms\":-1}", "{\"extra\":true}"};
        for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
            json_t *bad = json_deep_copy(event);
            json_t *change = json_loadb(invalid[i], strlen(invalid[i]), 0u, NULL);
            assert(bad && change);
            void *field = json_object_iter(change);
            assert(json_object_set(
                       bad, json_object_iter_key(field), json_object_iter_value(field)) == 0);
            assert(snag_irc_event_record_read("irc_event", bad, &decoded) < 0);
            json_decref(change);
            json_decref(bad);
        }
        assert(snag_json_set_new(event, "kind", json_string("message")) == 0);
        commit_event(&session, "irc_event", event);
        snag_session_close(&session);
        snag_session_init(&session);
        assert(snag_session_open(&store, &session, id, error, sizeof(error)) == 0);
        assert(session.next_seq == durable_seq + 1u);
    }

    {
        const char *goal1 = "11111111111111111111111111111111";
        const char *goal2 = "22222222222222222222222222222222";
        const char *goal3 = "33333333333333333333333333333333";
        const char *goal4 = "44444444444444444444444444444444";

        commit_event(&session, "goal_started", goal_started_data(goal1, "finish the release"));
        assert(session.goal_status == SNAG_GOAL_ACTIVE);
        assert(strcmp(session.goal_prompt, "finish the release") == 0);
        assert(session.goal_revision == 1u);
        assert(!session.goal_locked);
        commit_event(&session, "goal_lock_changed", goal_lock_data(goal1, true));
        durable_end = session.log_end;
        durable_seq = session.next_seq;
        assert(snag_session_commit(&session, "goal_reworded",
                   goal_reworded_data(goal1, "model", "model rewrite"), NULL, error,
                   sizeof(error)) < 0);
        assert(session.log_end == durable_end);
        assert(session.next_seq == durable_seq);
        assert(strcmp(session.goal_prompt, "finish the release") == 0);
        /* Locked also means the model may not block it, which it could do before this
         * rule existed. Finishing it stays allowed, so the goal can still complete. */
        assert(snag_session_commit(&session, "goal_blocked",
                   goal_reason_data(goal1, "model", "reason", "dependency unavailable"), NULL,
                   error, sizeof(error)) < 0);
        assert(session.goal_status == SNAG_GOAL_ACTIVE && session.goal_blocker == NULL);
        commit_event(&session, "goal_reworded",
            goal_reworded_data(goal1, "user", "finish and publish the release"));
        assert(session.goal_revision == 2u);
        commit_event(&session, "goal_lock_changed", goal_lock_data(goal1, false));
        assert(!session.goal_locked);
        /* Unlocked again, so the model's own block and completion below are allowed. */
        commit_event(&session, "goal_paused", goal_reason_data(goal1, NULL, "reason", "user"));
        assert(session.goal_status == SNAG_GOAL_PAUSED);
        assert(snag_session_commit(&session, "goal_completed", goal_actor_data(goal1, "model"),
                   NULL, error, sizeof(error)) < 0);
        assert(snag_session_commit(&session, "goal_resumed",
                   goal_reason_data(goal1, NULL, "unused", "bad"), NULL, error, sizeof(error)) < 0);
        commit_event(&session, "goal_resumed", checked_json(json_pack("{s:s}", "goal_id", goal1)));
        commit_event(&session, "goal_blocked",
            goal_reason_data(goal1, "model", "reason", "dependency unavailable"));
        assert(session.goal_status == SNAG_GOAL_BLOCKED);
        assert(strcmp(session.goal_blocker, "dependency unavailable") == 0);
        commit_event(&session, "goal_resumed", checked_json(json_pack("{s:s}", "goal_id", goal1)));
        assert(session.goal_blocker == NULL);
        commit_event(&session, "goal_completed", goal_actor_data(goal1, "model"));
        assert(session.goal_status == SNAG_GOAL_COMPLETED);
        assert(snag_session_commit(&session, "goal_started",
                   goal_started_data(goal1, "duplicate id"), NULL, error, sizeof(error)) < 0);
        commit_event(&session, "goal_started", goal_started_data(goal2, "next goal"));
        commit_event(
            &session, "goal_cancelled", checked_json(json_pack("{s:s}", "goal_id", goal2)));
        commit_event(&session, "goal_started", goal_started_data(goal3, "copy-on-write goal"));
        session.goal_turn_count = 9u; /* replacement must establish a fresh identity counter */
        commit_event(&session, "goal_replaced",
            goal_replaced_data(goal3, goal4, "user", "replacement goal"));
        assert(strcmp(session.goal_parent_id, goal3) == 0);
        assert(strcmp(session.goal_id, goal4) == 0);
        assert(strcmp(session.goal_prompt, "replacement goal") == 0);
        assert(session.goal_status == SNAG_GOAL_ACTIVE);
        assert(session.goal_revision == 1u);
        assert(session.goal_turn_count == 0u);
        commit_event(&session, "goal_completed", goal_actor_data(goal4, "user"));
        snag_session_close(&session);
        snag_session_init(&session);
        assert(snag_session_open(&store, &session, id, error, sizeof(error)) == 0);
        assert(session.goal_status == SNAG_GOAL_COMPLETED);
        assert(strcmp(session.goal_id, goal4) == 0);
        assert(strcmp(session.goal_parent_id, goal3) == 0);
        assert(strcmp(session.goal_prompt, "replacement goal") == 0);
        assert(session.goal_turn_count == 0u);
    }

    {
        /* The lock governs what this build accepts, not what an older build already wrote: a model
         * block recorded before the lock rule existed must still replay, while the same event
         * committed now stays refused. Self-contained, in its own store, so the rest of the suite
         * sees no extra session. */
        const char *locked_goal = "33333333333333333333333333333333";
        char legacy_state[4096], legacy_work[4096], legacy_id[SNAG_ID_HEX_LEN + 1u],
            legacy_error[256];
        struct snag_store legacy_store;
        struct snag_session legacy_session;
        struct snag_buf legacy_line = {.max = 1024u * 1024u};
        char digest[SNAG_SHA256_HEX_LEN + 1u], journal[4096];
        json_t *legacy_data, *legacy_event;
        FILE *file;

        assert(snprintf(legacy_state, sizeof(legacy_state), "%s/legacy-state", temp) > 0);
        assert(mkdir(legacy_state, 0700) == 0);
        assert(snprintf(legacy_work, sizeof(legacy_work), "%s/legacy-work", temp) > 0);
        assert(mkdir(legacy_work, 0700) == 0);
        snag_store_init(&legacy_store);
        snag_session_init(&legacy_session);
        assert(
            snag_store_open(&legacy_store, legacy_state, legacy_error, sizeof(legacy_error)) == 0);
        assert(legacy_fixture_create(&legacy_store, &legacy_session, legacy_work, "default",
                   "model", "high", legacy_error, sizeof(legacy_error)) == 0);
        assert(snag_strcpy(legacy_id, sizeof(legacy_id), legacy_session.id));
        commit_event(
            &legacy_session, "goal_started", goal_started_data(locked_goal, "legacy replay"));
        commit_event(&legacy_session, "goal_lock_changed", goal_lock_data(locked_goal, true));
        assert(snag_session_commit(&legacy_session, "goal_blocked",
                   goal_reason_data(locked_goal, "model", "reason", "refused while live"), NULL,
                   legacy_error, sizeof(legacy_error)) < 0);

        /* Write the block the way a build without the rule would have written it. */
        legacy_data = goal_reason_data(locked_goal, "model", "reason", "written before the rule");
        legacy_event = json_pack("{s:O,s:s,s:I,s:s,s:I,s:s,s:i,s:I}", "data", legacy_data,
            "prev_sha256", legacy_session.prev_sha256, "seq", (json_int_t)legacy_session.next_seq,
            "session_id", legacy_session.id, "time_ms", (json_int_t)legacy_session.last_time_ms,
            "type", "goal_blocked", "v", 2, "checkpoint_offset",
            (json_int_t)legacy_session.checkpoint_offset);
        json_decref(legacy_data);
        assert(legacy_event && snag_json_digest(legacy_event, digest) == 0);
        assert(json_object_set_new(legacy_event, "event_sha256", json_string(digest)) == 0);
        assert(snag_json_canonical(legacy_event, &legacy_line) == 0);
        assert(snag_buf_putc(&legacy_line, '\n') == 0);
        assert(snprintf(journal, sizeof(journal), "%s/sessions/%s/events.jsonl", legacy_state,
                   legacy_id) > 0);
        file = fopen(journal, "ab");
        assert(file && fwrite(legacy_line.data, 1u, legacy_line.len, file) == legacy_line.len);
        assert(fclose(file) == 0);
        json_decref(legacy_event);
        snag_buf_free(&legacy_line);

        /* Reopening is the replay that used to fail. */
        snag_session_close(&legacy_session);
        snag_session_init(&legacy_session);
        assert(snag_session_open(&legacy_store, &legacy_session, legacy_id, legacy_error,
                   sizeof(legacy_error)) == 0);
        assert(legacy_session.goal_locked && legacy_session.goal_status == SNAG_GOAL_BLOCKED);
        assert(legacy_session.goal_blocker &&
               strcmp(legacy_session.goal_blocker, "written before the rule") == 0);
        snag_session_close(&legacy_session);
        snag_store_close(&legacy_store);
    }

    assert_session_lock_retained(&session, "before listing");
    char collision[SNAG_ID_HEX_LEN + 1u], unique_prefix[10];
    memcpy(collision, session.id, sizeof(collision));
    collision[8] = collision[8] == '0' ? '1' : '0';
    assert(mkdirat(store.sessions_fd, collision, 0700) == 0);
    memcpy(unique_prefix, session.id, 9u);
    unique_prefix[9] = '\0';
    struct snag_buf list_text = {.max = 1024u * 1024u};
    struct listed_session listed = {.prefix = unique_prefix, .text = &list_text};
    assert(!snag_store_list(
        &store, &session, UINT64_MAX, 0u, find_listed_session, &listed, error, sizeof(error)));
    assert(listed.rows && listed.found && listed.header);
    assert_session_lock_retained(&session, "after listing");
    json_t *catalog =
        snag_store_catalog(&store, session.id, UINT64_MAX, NULL, NULL, error, sizeof(error));
    assert(catalog && json_array_size(catalog));
    bool catalog_found = false;
    struct snag_buf catalog_text = {.max = list_text.max};
    for (size_t i = 0u; i < json_array_size(catalog); ++i) {
        const json_t *row = json_array_get(catalog, i);
        const char *full_id = snag_json_string(row, "id");
        assert(full_id && strlen(full_id) == SNAG_ID_HEX_LEN);
        if (!strcmp(full_id, session.id)) catalog_found = true;
        const json_t *cells = json_object_get(row, "cells");
        assert(json_array_size(cells) == 7u);
        for (size_t cell = 0u; cell < 7u; ++cell) {
            const char *value = json_string_value(json_array_get(cells, cell));
            assert(value);
            assert(snag_buf_printf(&catalog_text, "%s%s", cell ? "\t" : "", value) == 0);
        }
        assert(snag_buf_putc(&catalog_text, '\n') == 0);
    }
    assert(snag_buf_terminate(&catalog_text) == 0 && catalog_found);
    assert(snag_buf_terminate(&list_text) == 0);
    const char *rows = strchr((const char *)list_text.data, '\n');
    assert(rows && !strcmp(rows + 1, (const char *)catalog_text.data));
    snag_buf_free(&list_text);
    snag_buf_free(&catalog_text);
    json_decref(catalog);
    assert_session_lock_retained(&session, "after structured catalog");
    assert(unlinkat(store.sessions_fd, collision, AT_REMOVEDIR) == 0);
    /* Presentation files survive ordinary resume, but explicit session
     * deletion must remove them even in a build with WITH_VM=0. */
    int report_fd = snag_create_private_at(
        session.dir_fd, ".view-report-0123456789abcdef0123456789abcdef", true);
    assert(report_fd >= 0 && snag_write_full(report_fd, "/status\nretained report\n", 24u) == 0);
    assert(close(report_fd) == 0);
    report_fd = snag_create_private_at(session.dir_fd, ".view-reports.jsonl", true);
    assert(report_fd >= 0 && snag_write_full(report_fd, "{}\n", 3u) == 0);
    assert(close(report_fd) == 0);
    assert(snag_session_delete(&store, &session, id_prefix, NULL, error, sizeof(error)) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(&store, &session, id, error, sizeof(error)) < 0);
    snag_session_close(&session);

    {
        static const char compact_id[] = "55555555555555555555555555555555";

        snag_session_init(&session);
        assert(legacy_fixture_create(&store, &session, cwd, "default", "gpt-5.5-2026-04-23",
                   "default", error, sizeof(error)) == 0);
        memcpy(id, session.id, sizeof(id));
        static const char hash[] =
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        commit_event(&session, "compaction_started",
            checked_json(json_pack("{s:s,s:s,s:s,s:s,s:I,s:s,s:n,s:s,s:s,s:s,s:I,s:s}",
                "capability_version", SNAJPAGENT_CAPABILITY_VERSION, "compact_id", compact_id,
                "count_method", "qualified_upper_bound", "count_request_sha256", hash,
                "input_tokens_bound", (json_int_t)(1), "model", session.default_model,
                "predecessor_compact_id", "profile_id", SNAJPAGENT_PROFILE_ID, "reason", "manual",
                "request_sha256", hash, "source_seq", (json_int_t)(1), "source_sha256", hash)));
        assert(strcmp(session.active_compact_id, compact_id) == 0);
        durable_end = session.log_end;
        durable_seq = session.next_seq;
        assert(snag_session_commit(&session, "compaction_interrupted",
                   compaction_interrupted_data(compact_id, "invalid"), NULL, error,
                   sizeof(error)) < 0);
        assert(session.log_end == durable_end);
        assert(session.next_seq == durable_seq);
        assert(strcmp(session.active_compact_id, compact_id) == 0);
        commit_event(&session, "compaction_interrupted",
            compaction_interrupted_data(compact_id, "steering"));
        assert(session.active_compact_id[0] == '\0');
        assert(session.active_compact_source_sha256[0] == '\0');
        assert(session.active_compact_source_seq == 0u);
        snag_session_close(&session);

        snag_session_init(&session);
        assert(snag_session_open(&store, &session, id, error, sizeof(error)) == 0);
        assert(session.active_compact_id[0] == '\0');
        assert(session.active_compact_source_sha256[0] == '\0');
        assert(session.active_compact_source_seq == 0u);
        snag_session_close(&session);
    }

    for (unsigned int cut = 0u; cut < 4u; ++cut) {
        snag_session_init(&session);
        assert(legacy_fixture_create(&store, &session, cwd, "default", "gpt-5.5-2026-04-23",
                   "default", error, sizeof(error)) == 0);
        memcpy(id, session.id, sizeof(id));
        memcpy(id_prefix, session.id, 8u);
        id_prefix[8] = '\0';
        assert(snprintf(trash_name, sizeof(trash_name), "%s.%032x", session.id, 1u) ==
               (int)(sizeof(trash_name) - 1u));
        commit_event(&session, "session_delete_requested",
            checked_json(json_pack(
                "{s:s,s:s}", "confirmed_id_prefix", id_prefix, "trash_name", trash_name)));
        assert(renameat(store.sessions_fd, id, store.trash_fd, trash_name) == 0);
        if (cut) assert(unlinkat(session.dir_fd, "events.jsonl", 0) == 0);
        if (cut > 1u) assert(unlinkat(session.dir_fd, "lock", 0) == 0);
        if (cut == 3u) {
            int extra = openat(session.dir_fd, "unexpected", O_CREAT | O_WRONLY, 0600);
            assert(extra >= 0 && close(extra) == 0);
            struct snag_session probe;
            snag_session_init(&probe);
            assert(snag_session_open(&store, &probe, id_prefix, error, sizeof(error)) < 0);
            snag_session_close(&probe);
            assert(unlinkat(session.dir_fd, "unexpected", 0) == 0);
        }
        snag_session_close(&session);
        snag_session_init(&session);
        assert(snag_session_open(&store, &session, id_prefix, error, sizeof(error)) == 1);
        assert(openat(store.trash_fd, trash_name, O_RDONLY | O_DIRECTORY) < 0);
        assert(errno == ENOENT);
        snag_session_close(&session);
    }
    snag_session_init(&session);
    assert(legacy_fixture_create(&store, &session, cwd, "default", "gpt-5.5-2026-04-23", "default",
               error, sizeof(error)) == 0);
    memcpy(id, session.id, sizeof(id));
    memcpy(id_prefix, session.id, 8u);
    id_prefix[8] = '\0';
    assert(snprintf(trash_name, sizeof(trash_name), "%s.%032x", session.id, 1u) ==
           (int)(sizeof(trash_name) - 1u));
    commit_event(&session, "session_delete_requested",
        checked_json(
            json_pack("{s:s,s:s}", "confirmed_id_prefix", id_prefix, "trash_name", trash_name)));
    crashed_work = snag_media_work_open(session.dir_fd, error, sizeof(error));
    assert(crashed_work >= 0);
    crashed_file = snag_create_private_at(crashed_work, "delete-residue", true);
    assert(crashed_file >= 0 && snag_write_full(crashed_file, "private", 7u) == 0);
    close(crashed_file);
    close(crashed_work);
    assert(renameat(store.sessions_fd, id, store.trash_fd, trash_name) == 0);
    snag_session_close(&session);
    snag_session_init(&session);
    assert(snag_session_open(&store, &session, id_prefix, error, sizeof(error)) == 1);
    assert(openat(store.trash_fd, trash_name, O_RDONLY | O_DIRECTORY) < 0);
    assert(errno == ENOENT);
    snag_session_close(&session);

    {
        static const char turn_id[] = "11111111111111111111111111111111";
        static const char first_id[] = "22222222222222222222222222222222";
        static const char second_id[] = "33333333333333333333333333333333";
        static const char missing_id[] = "44444444444444444444444444444444";
        uint64_t first_seq;
        uint64_t second_seq;

        snag_session_init(&session);
        assert(legacy_fixture_create(&store, &session, cwd, "default", "gpt-5.5-2026-04-23",
                   "default", error, sizeof(error)) == 0);
        memcpy(id, session.id, sizeof(id));
        commit_event(&session, "turn_started", turn_started_data(&session, turn_id));
        json_t *enqueued = queued_data(turn_id, first_id, "first");
        commit_event(&session, "future_turn_queued", json_incref(enqueued));
        const char *first_text = session.pending_queue[0].text;
        assert(json_string_set(json_object_get(enqueued, "text"), "caller mutation") == 0);
        assert(!strcmp(first_text, "first"));
        json_decref(enqueued);
        commit_event(&session, "future_turn_queued", queued_data(turn_id, second_id, "second"));
        assert(session.pending_queue[0].text == first_text);
        first_seq = session.pending_queue[0].seq;
        second_seq = session.pending_queue[1].seq;
        durable_end = session.log_end;
        durable_seq = session.next_seq;
        assert(snag_session_commit(&session, "future_turn_edited",
                   edited_data(missing_id, "missing"), NULL, error, sizeof(error)) < 0);
        assert(session.log_end == durable_end);
        assert(session.next_seq == durable_seq);
        assert(snag_session_commit(&session, "future_turn_edited", edited_data(first_id, "first"),
                   NULL, error, sizeof(error)) < 0);
        assert(session.log_end == durable_end);
        assert(session.next_seq == durable_seq);
        commit_event(&session, "future_turn_edited", edited_data(second_id, "second edited"));
        int writable = session.log_fd;
        session.log_fd = openat(session.dir_fd, "events.jsonl", O_RDONLY);
        assert(session.log_fd >= 0);
        struct snag_session failed = session;
        assert(snag_session_commit(&session, "future_turn_edited",
                   edited_data(first_id, "not adopted"), NULL, error, sizeof(error)) < 0);
        ++failed.write_failures;
        assert(memcmp(&session, &failed, sizeof(session)) == 0);
        assert(!strcmp(first_text, "first"));
        assert(close(session.log_fd) == 0);
        session.log_fd = writable;
        assert(session.pending_queue_count == 2u);
        assert(strcmp(session.pending_queue[0].text, "first") == 0);
        assert(strcmp(session.pending_queue[1].text, "second edited") == 0);
        assert(session.pending_queue[0].seq == first_seq);
        assert(session.pending_queue[1].seq == second_seq);
        assert(session.pending_queue_bytes == strlen("first") + strlen("second edited"));
        struct snag_session before = session;
        assert(
            snag_session_each_event(&session, check_replay, &session, error, sizeof(error)) == 0);
        assert(memcmp(&session, &before, sizeof(session)) == 0);
        ++session.log_end;
        ++session.next_seq;
        before = session;
        assert(snag_session_each_event(&session, check_replay, &session, error, sizeof(error)) < 0);
        assert(memcmp(&session, &before, sizeof(session)) == 0);
        --session.log_end;
        --session.next_seq;
        snag_session_close(&session);

        snag_session_init(&session);
        assert(snag_session_open(&store, &session, id, error, sizeof(error)) == 0);
        assert(session.pending_queue_count == 2u);
        assert(strcmp(session.pending_queue[0].queue_id, first_id) == 0);
        assert(strcmp(session.pending_queue[0].text, "first") == 0);
        assert(strcmp(session.pending_queue[1].queue_id, second_id) == 0);
        assert(strcmp(session.pending_queue[1].text, "second edited") == 0);
        assert(session.pending_queue[0].seq == first_seq);
        assert(session.pending_queue[1].seq == second_seq);
        assert(session.pending_queue_bytes == strlen("first") + strlen("second edited"));
        const char *invalid_cancellations[][2] = {{first_id, first_id}, {second_id, first_id},
            {first_id, missing_id}, {first_id, "bad"}, {first_id, NULL}};
        for (size_t i = 0u; i < sizeof(invalid_cancellations) / sizeof(invalid_cancellations[0]);
            ++i) {
            struct snag_session before_cancel = session;
            assert(snag_session_commit(&session, "future_turn_cancelled",
                       checked_json(
                           json_pack("{s:[s,s?],s:s}", "queue_ids", invalid_cancellations[i][0],
                               invalid_cancellations[i][1], "reason", "user")),
                       NULL, error, sizeof(error)) < 0);
            assert(memcmp(&session, &before_cancel, sizeof(session)) == 0);
            assert(!strcmp(session.pending_queue[0].text, "first"));
            assert(!strcmp(session.pending_queue[1].text, "second edited"));
        }
        commit_event(&session, "future_turn_cancelled",
            checked_json(json_pack("{s:[s],s:s}", "queue_ids", first_id, "reason", "user")));
        assert(session.pending_queue_count == 1u &&
               session.pending_queue_bytes == strlen("second edited"));
        assert(!strcmp(session.pending_queue[0].queue_id, second_id));
        assert(session.pending_queue[0].seq == second_seq && !session.pending_queue[1].text);
        assert(!json_object_get(session.strings, first_id));
        snag_session_close(&session);
        snag_session_init(&session);
        assert(snag_session_open(&store, &session, id, error, sizeof(error)) == 0);
        assert(session.pending_queue_count == 1u &&
               session.pending_queue_bytes == strlen("second edited"));
        assert(!strcmp(session.pending_queue[0].text, "second edited"));
        snag_session_close(&session);
    }
    test_refusal_diagnostic(cwd);
    test_audio_usage(&store, cwd);
    test_voice_queue(&store, cwd);
    test_voice_context_cursor(&store, cwd);
    test_banner_steering(&store, cwd);
    test_image_compaction_control(&store, cwd);
    test_legacy_journal(&store, cwd);

    test_many_queued_turns(&store, cwd);
    {
        /* Replay a canonical line across several 8 KiB read boundaries,
         * then reject a blank line just after its final newline. */
        struct snag_session long_line;
        char text[3u * 8192u + 67u];
        size_t count = 0u;

        memset(text, 'y', sizeof(text) - 1u);
        text[sizeof(text) - 1u] = '\0';
        snag_session_init(&long_line);
        assert(legacy_fixture_create(&store, &long_line, cwd, "default", "gpt-5.5-2026-04-23",
                   "default", error, sizeof(error)) == 0);
        json_t *started = turn_started_data(&long_line, "55555555555555555555555555555555");
        assert(snag_json_set_new(started, "text", json_string(text)) == 0);
        commit_event(&long_line, "turn_started", started);
        assert(long_line.log_end > (int64_t)(3u * 8192u));
        assert(snag_session_each_event(&long_line, count_event, &count, error, sizeof(error)) == 0);
        assert(count == 2u);
        assert(lseek(long_line.log_fd, 0, SEEK_END) == long_line.log_end);
        assert(write(long_line.log_fd, "\n", 1u) == 1);
        ++long_line.log_end;
        count = 0u;
        assert(snag_session_each_event(&long_line, count_event, &count, error, sizeof(error)) < 0);
        assert(count == 2u);
        assert(strstr(error, "blank event line") != NULL);
        snag_session_close(&long_line);
    }
    test_resume_preferences(&store, cwd);
    snag_store_close(&store);
    free(temp);
    puts("test_store: ok");
    return 0;
}
