/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_STORE_H
#define SNAJPAGENT_STORE_H

#include "config.h"
#include "json.h"
#include "turn.h"

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#define SNAG_MODEL_MAX_BYTES 256u
#define SNAG_EFFORT_MAX_BYTES 64u
#define SNAG_MAX_STEERING_TEXT (256u * 1024u)
#define SNAG_MAX_PENDING_STEERING_BYTES (8u * 1024u * 1024u)
#define SNAG_MAX_QUEUED_TEXT (256u * 1024u)
#define SNAG_MAX_PENDING_QUEUE_TEXT (16u * 1024u * 1024u)
#define SNAG_MAX_IRC_SNAPSHOT (8u * 1024u * 1024u)
#define SNAG_MAX_TIMER_TEXT (256u * 1024u)
#define SNAG_IRC_REPLY_REMINDER_TEXT                                                               \
    "Use irc_send to reply to the originating conversation before ending this turn. "              \
    "For a private query select query:CONVERSATION_ID; keep private replies in that query."
#define SNAG_MAX_GOAL_PROMPT (1024u * 1024u)
#define SNAG_FORK_SEED_BYTES (512u * 1024u)
#define SNAG_BANNER_MAX (4u * 1024u)
#define SNAG_MAX_GOAL_BLOCKER (64u * 1024u)
#define SNAG_GOAL_POLICY_WAIT "external: provider policy stop"
#define SNAG_GOAL_CONTINUATION_TEXT "Continue the active goal from its durable state."
#define SNAG_HOST_CONTINUATION_PREFIX "[snajpagent host continuation — not a new user message]\n"
#define SNAG_HOST_CONTEXT_BEGIN                                                                    \
    SNAG_HOST_CONTINUATION_PREFIX                                                                  \
    "Host state snapshot: the following facts replace earlier snapshots."
#define SNAG_HOST_CONTEXT_END SNAG_HOST_CONTINUATION_PREFIX "End host state snapshot."

enum snag_policy_stop {
    SNAG_POLICY_STOP_NONE,
    SNAG_POLICY_STOP_PROVIDER,
    SNAG_POLICY_STOP_REFUSAL
};

enum snag_goal_status {
    SNAG_GOAL_NONE,
    SNAG_GOAL_ACTIVE,
    SNAG_GOAL_PAUSED,
    SNAG_GOAL_BLOCKED,
    SNAG_GOAL_COMPLETED,
    SNAG_GOAL_CANCELLED
};

enum snag_response_terminal {
    SNAG_RESPONSE_TERMINAL_NONE,
    SNAG_RESPONSE_TERMINAL_STEERED,
    SNAG_RESPONSE_TERMINAL_INTERRUPTED,
    SNAG_RESPONSE_TERMINAL_FAILED
};

enum snag_session_control {
    SNAG_CONTROL_CONFIG = 1u,
    SNAG_CONTROL_CACHE = 2u,
    SNAG_CONTROL_COMPACT = 4u,
    /* Retained only to finish controls recorded by older builds. */
    SNAG_CONTROL_LEGACY_ARCHIVE = 8u,
    SNAG_CONTROL_DELETE = 16u,
    SNAG_CONTROL_RETRY = 32u,
    SNAG_CONTROL_RELOAD = 64u
};

struct snag_pending_call {
    char call_id[SNAG_ID_HEX_LEN + 1u];
    char action_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char tool_name[64];
    char process_handle[SNAG_ID_HEX_LEN + 1u];
    char command[257], workdir[257];
    bool started;
    bool finished;
};

struct snag_pending_steering {
    char steering_id[SNAG_ID_HEX_LEN + 1u];
    uint64_t seq;
    uint64_t received_ms, first_context_ms;
    const char *text;
    json_t *content;
};

struct snag_queued_turn {
    char queue_id[SNAG_ID_HEX_LEN + 1u];
    uint64_t seq;
    uint64_t received_ms, first_context_ms;
    const char *text;
    json_t *content;
    bool read_only;
};

struct snag_store {
    char *root_path;
    int root_fd;
    int sessions_fd;
    int trash_fd;
};

/* Independent request-time and completed-usage observations share a value
 * representation, not a lifetime. A valid observation may contain zero tokens. */
struct snag_input_observation {
    char provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
    char model[SNAG_MODEL_MAX_BYTES];
    char effort[SNAG_EFFORT_MAX_BYTES];
    char compact_id[SNAG_ID_HEX_LEN + 1u];
    char provider_source_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char model_input_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char request_input_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char request_sha256[SNAG_SHA256_HEX_LEN + 1u];
    uint64_t model_input_bytes;
    uint64_t request_input_bytes;
    uint64_t request_input_count;
    uint64_t input_tokens;
    uint64_t requested_output_tokens;
    bool valid;
};

bool snag_input_observation_matches(const struct snag_input_observation *, const char *provider,
    const char *model, const char *effort, const char *source_sha256, const char *compact_id);

/* Per-session usage totals, accumulated where a completed response is applied, so a
 * resumed session derives them from its journal rather than from memory. */
struct snag_usage_totals {
    uint64_t responses;
    uint64_t input_tokens;
    uint64_t cached_input_tokens;
    uint64_t uncached_input_tokens;
    uint64_t output_tokens;
    uint64_t reasoning_tokens;
    uint64_t total_tokens;
    bool cached_seen;
};

struct snag_journal_cursor {
    /* JSONL: byte cut and preceding event hash. Native: containing-batch
     * predecessor offset/digest and exact next record sequence; never a
     * fabricated JSONL position or per-record native hash. Zero begins history. */
    int64_t offset;
    uint64_t next_seq;
    char prev_sha256[SNAG_SHA256_HEX_LEN + 1u];
};

/* Private supervised-resume custody. The caller supplies identities captured
 * while the stopped session is exclusively held. */
struct snag_managed_resume_cut {
    uint64_t directory_dev, directory_ino;
    uint64_t lock_dev, lock_ino;
    uint64_t journal_dev, journal_ino;
    uint64_t seq, end;
    char sha256[SNAG_SHA256_HEX_LEN + 1u];
};

struct snag_voice_history_root {
    char transfer_id[SNAG_ID_HEX_LEN + 1u];
    struct snag_journal_cursor begin;
    uint64_t adopted_seq;
};

struct snag_session {
    char id[SNAG_ID_HEX_LEN + 1u];
    char prev_sha256[SNAG_SHA256_HEX_LEN + 1u];
    struct snag_voice_history_root voice_history;
    char active_turn_id[SNAG_ID_HEX_LEN + 1u];
    /* Empty on legacy automatic turns and on ordinary input. */
    char active_goal_id[SNAG_ID_HEX_LEN + 1u];
    /* The latest closed attributed refusal is an automatic-context boundary. */
    uint64_t goal_policy_fence_seq;
    bool goal_policy_handoff;
    char active_response_id[SNAG_ID_HEX_LEN + 1u];
    char final_item_id[SNAG_ID_HEX_LEN + 1u];
    char final_response_id[SNAG_ID_HEX_LEN + 1u];
    struct snag_input_observation active_accounting, usage_anchor, context_meter,
        capacity_rejection;
    struct snag_usage_totals usage_totals;
    struct snag_process_state *processes;
    size_t process_count, process_capacity;
    uint64_t irc_received_seq, irc_consumed_seq, response_irc_seq;
    uint64_t irc_message_count, irc_sleep_until_ms, irc_sleep_start_count, irc_sleep_messages;
    uint64_t irc_compact_updates, irc_admitted_count, irc_compact_count;
    uint64_t irc_compact_seq, irc_summary_seq;
    uint32_t max_parallel_commands;
    uint32_t default_yield_ms, max_wait_ms;
    uint32_t default_timeout_ms, max_timeout_ms;
    uint32_t tool_output_bytes, output_cache_bytes;
    bool parallel_tool_calls;
    char compact_id[SNAG_ID_HEX_LEN + 1u];
    char active_compact_id[SNAG_ID_HEX_LEN + 1u];
    char active_compact_source_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char active_compact_scope[SNAG_SHA256_HEX_LEN + 1u];
    char default_provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
    char goal_id[SNAG_ID_HEX_LEN + 1u];
    char goal_parent_id[SNAG_ID_HEX_LEN + 1u];
    char timer_id[SNAG_ID_HEX_LEN + 1u];
    char default_model[SNAG_MODEL_MAX_BYTES];
    char active_turn_model[SNAG_MODEL_MAX_BYTES];
    char active_turn_provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
    char active_turn_effort[SNAG_EFFORT_MAX_BYTES];
    char capacity_ceiling_provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
    char capacity_ceiling_model[SNAG_MODEL_MAX_BYTES];
    char capacity_ceiling_source_sha256[SNAG_SHA256_HEX_LEN + 1u];
    char default_effort[SNAG_EFFORT_MAX_BYTES];
    /* Empty inherits configuration; "off" is an explicit session override. */
    char fallback_model[SNAG_CONFIG_SELECTOR_MAX];
    bool turn_fallback_used, turn_fallback_active;
    struct snag_context_choice turn_fallback_context;
    /* Context-window selection for the selected model; durable through
     * context_selection_changed and restored on resume. */
    enum snag_context_mode context_mode;
    uint64_t context_tokens;
    /* Empty means the process configuration's validated shell. A model-selected
     * absolute shell path is replayed from command_shell_changed. */
    char command_shell[SNAG_CONFIG_PATH_MAX + 1u];
    const char *cwd;
    const char *service_tier; /* NULL preserves the provider's default. */
    const char *retry_auto;   /* NULL inherits the owner's configuration. */
    char trash_name[SNAG_ID_HEX_LEN + 1u + SNAG_ID_HEX_LEN + 1u];
    char *dir_path;
    const char *name;
    const char *first_user;
    const char *last_user;
    const char *active_prompt;
    const char *goal_prompt;
    const char *goal_blocker;
    const char *timer_text;
    const char *banner_text;
    const char *steering_override;
    /* Private immutable string owners; text fields above and in pending inputs borrow. */
    json_t *strings;
    json_t *compact_output;
    char compact_scope[SNAG_SHA256_HEX_LEN + 1u];
    json_t *pending_input;       /* Accepted direct input awaiting turn preparation. */
    json_t *active_instructions; /* Original path metadata for same-turn recovery. */
    json_t *response_public;     /* Reconstructed public prefix of the current response. */
    /* Inert inherited conversation. It is the exact session_forked
     * event projection and never represents child execution or a receipt. */
    json_t *fork;
    /* The one-file journal checkpoint's persisted provider view is consumed
     * once on resume. Live checkpoint encoding is supplied by context.c. */
    json_t *checkpoint_context, *checkpoint_state;
    json_t *pinned_commands; /* Durable definitions; live children belong to the owner. */
    json_t *pinned_status; /* Derived request snapshot, never checkpointed. */
    json_t *skills_catalog; /* Derived owner catalog; not checkpointed. */
    json_t *work_context; /* Current temporary visit, or NULL; journal-owned and immutable. */
    json_t *cwd_recovery; /* Automatic switch receipt, retained until explicit navigation. */
    /* Scalar goal fields retain the legacy last-event view. */
    json_t *goals; /* Immutable ID-keyed goal states. */
    json_t *goal_work; /* Immutable response coverage and frozen turn membership. */
    bool goal_work_enabled;
    json_t *timers; /* Immutable ID-keyed armed timers. */
    json_t *active_skills; /* Exact journal-owned snapshots, including task/goal bindings. */
    json_t *download_queue;    /* Pending workstation downloads, durable in the journal. */
    json_t *irc_conversations; /* Immutable connection/conversation directory, snapshot v3. */
    json_t *irc_activity;      /* Optional derived counters; older checkpoints leave a known gap. */
    size_t response_public_bytes;
    int dir_fd;
    int log_fd;
    int lock_fd;
    /* Filesystem snapshots read native custody without writer ownership.
     * Source rechecks detect races; commits and checkpoint writes fail EROFS. */
    bool snapshot_read_only;
    bool append_rollback_pending, checkpoint_has_context;
    struct snag_buf *pending_log; /* New sessions stay in memory until input. */
    int64_t log_end;
    /* Exact range of the last successful commit call, excluding automatic
     * checkpoints before/after it. Derived owner state, never serialized. */
    int64_t committed_start, committed_end;
    uint64_t next_seq;
    int64_t checkpoint_offset;
    uint64_t checkpoint_seq;
    /* Derived paging position only; never encoded into a checkpoint. */
    struct snag_journal_cursor history_cursor;
    /* Read-only history worker hook, borrowed and never serialized. Cancellation
     * stays true until that operation returns; change it only between reads. */
    bool (*history_cancel)(void *);
    void *history_cancel_opaque;
    /* Owner-local derived view; borrowed by staged commits, freed only on close.
     * Its verified cursor and bounded excerpts never enter durable state. */
    struct snag_voice_projection *voice_projection;
    /* Native engine owner; borrowed by staged reducer states, closed only by
     * the live session. Existing JSONL sessions leave this null. */
    struct snag_binary_session *binary;
    unsigned int format_version;
    /* An optional in-process consumer of newly committed events. The durable
     * state remains authoritative; a failed consumer must invalidate itself,
     * not turn a successfully synced commit into a failed write. */
    void (*on_commit)(void *, const struct snag_session *, uint64_t, const char *, const json_t *);
    void (*on_commit_free)(void *);
    void *on_commit_opaque;
    json_t *(*on_checkpoint)(void *, const struct snag_session *);
    uint64_t turn_count;
    uint64_t last_time_ms;
    uint64_t compact_seq;
    /* Events at or below this durable recovery boundary are available through
     * read_session_history but never re-enter automatic provider context. */
    uint64_t context_rebase_seq;
    /* Set only by strict native reduction of a negotiated idle boundary. */
    uint64_t context_recovery_seq;
    char context_rebase_turn_id[SNAG_ID_HEX_LEN + 1u];
    bool context_rebase_has_new_results;
    /* Set while replaying a format-2 journal (the workspace-era schema): such
     * records use the small compatibility rules in the store and carry no
     * workspace semantics. New journals never set it. */
    bool legacy_journal;
    uint64_t active_compact_source_seq;
    uint64_t capacity_ceiling_input_tokens;
    uint64_t input_received_ms, input_first_context_ms;
    uint64_t recovery_count;
    uint64_t goal_revision;
    uint64_t goal_turn_count;
    uint64_t timer_due_ms;
    size_t pending_steering_bytes;
    size_t pending_queue_bytes;
    unsigned int active_cycle;
    uint64_t turn_retry_attempts;
    uint32_t turn_retry_limit;
    enum snag_graph_outcome response_outcome;
    struct snag_pending_call *pending_calls;
    struct snag_pending_steering *pending_steering;
    struct snag_queued_turn *pending_queue;
    size_t pending_call_count, pending_call_capacity;
    size_t pending_steering_count, pending_steering_capacity;
    size_t pending_queue_count, pending_queue_capacity;
    uint64_t write_failures; /* Process-local, includes every event writer. */
    int64_t append_rollback_end;
    unsigned int pending_controls, started_controls;
    bool compact_control_image_boundary;
    uint64_t compact_control_source_seq;
    uint64_t control_seq[7];
    bool queue_armed;
    bool active_turn;
    bool last_turn_failed;
    bool retry_read_only;
    bool active_read_only;
    bool active_queued;
    bool active_goal;
    bool cancel_requested;
    enum snag_policy_stop policy_stopped;
    bool response_handoff;
    bool delete_requested;
    bool response_open;
    bool response_complete;
    bool irc_reply_reminded;
    bool output_correction_used;
    /* A model-requested per-turn input boundary. Pending steers remain
     * journaled but do not acquire first_context_ms until a later turn. */
    bool steering_deferred;
    enum snag_response_terminal response_terminal;
    enum snag_goal_status goal_status;
    bool goal_locked;
    bool capacity_ceiling_valid;
};

const char *snag_goal_status_name(enum snag_goal_status status);
bool snag_goal_unfinished(enum snag_goal_status status);
bool snag_goal_work_valid(const struct snag_session *, const json_t *);
bool snag_fork_goals_valid(const json_t *rows, bool mapped);
const json_t *snag_goal_account(const struct snag_session *, const char *);
const char *snag_goal_limit(const json_t *account);
bool snag_goal_turn_budgeted(const struct snag_session *);
const char *snag_goal_turn_limit(const struct snag_session *);
bool snag_goal_in_context_interval(const struct snag_session *, const json_t *);
enum snag_goal_status snag_goals_status(const struct snag_session *);
const json_t *snag_goal_find(const struct snag_session *, const char *);
const json_t *snag_goal_select(const struct snag_session *, const char *);
int snag_goals_restore(struct snag_session *, uint64_t, uint64_t, uint64_t);
int snag_timers_restore(struct snag_session *, uint64_t, uint64_t);
int snag_timers_refresh(struct snag_session *);
bool snag_goal_wait_valid(const char *wait_for);
bool snag_goal_policy_held(const json_t *goal);
bool snag_goal_scope_active(const struct snag_session *);
const char *snag_goal_wait_for(const struct snag_session *session);

void snag_store_init(struct snag_store *store);
void snag_store_close(struct snag_store *store);
int snag_store_open(struct snag_store *store, const char *dotdir, char *error, size_t error_size);
/* Open every existing private root needed by an owner without creating state. */
int snag_store_open_existing(
    struct snag_store *, const char *dotdir, char *error, size_t error_size);
/* Open an existing private root and sessions directory for passive history. */
int snag_store_open_history(struct snag_store *, const char *dotdir, char *, size_t);

void snag_session_init(struct snag_session *session);
void snag_session_close(struct snag_session *session);
/* Resolve a cwd path and require an existing UTF-8 directory. label
 * names the cwd in diagnostics; NULL uses the bare "cwd" wording. */
char *snag_cwd_resolve(const char *cwd, const char *label, char *error, size_t error_size);
int snag_session_prepare(struct snag_session *session, const char *cwd, const char *provider,
    const char *model, const char *effort, char *error, size_t error_size);
int snag_session_prepare_fork(struct snag_session *, const char *id, const char *cwd,
    const char *provider, const char *model, const char *effort, const json_t *, char *, size_t);
void snag_session_fork_pair_hash(
    const char *user, const char *assistant, char[SNAG_SHA256_HEX_LEN + 1u]);
void snag_session_fork_rows_hash(const json_t *, char[SNAG_SHA256_HEX_LEN + 1u]);
bool snag_session_fork_seed_valid(const json_t *, const char *address);
bool snag_session_fork_valid(const json_t *, const char *child);
size_t snag_session_fork_goals_offset(const json_t *);
int snag_session_persist(
    struct snag_store *store, struct snag_session *session, char *error, size_t error_size);
int snag_session_create(struct snag_store *store, struct snag_session *session, const char *cwd,
    const char *provider, const char *model, const char *effort, char *error, size_t error_size);
int snag_session_open(struct snag_store *store, struct snag_session *session, const char *prefix,
    char *error, size_t error_size);
int snag_session_open_managed_resume(struct snag_store *, struct snag_session *, const char *,
    const struct snag_managed_resume_cut *, char *, size_t);
/* Decoded state only. The caller still owns custody, physical EOF and the
 * protected source and receipt checks for its operation. */
bool snag_session_update_cut_eligible(const struct snag_session *);
int snag_session_open_last(
    struct snag_store *store, struct snag_session *session, char *error, size_t error_size);
int snag_store_find_last(
    struct snag_store *, char id[SNAG_ID_HEX_LEN + 1u], char *error, size_t error_size);
bool snag_session_is_live(const struct snag_store *, const struct snag_session *);
typedef int (*snag_store_emit_fn)(void *, const char *, size_t);
bool snag_session_name_valid(const char *name);
/* Stored launch-option grammar shared by the JSON and native readers. */
int snag_session_option_arity(const char *name);
bool snag_session_options_valid(const json_t *args);
int snag_store_find_name(struct snag_store *, const char *name, char id[SNAG_ID_HEX_LEN + 1u],
    snag_store_emit_fn matches_emit, void *, char *error, size_t error_size);
/* Resolve a saved session's private directory without opening its lock/journal
 * or cleaning up trash. The caller supplies an initialized, unopened session
 * and closes it on every outcome. This does not establish live-owner status.
 * On EEXIST, matches_emit (if non-NULL) receives each full matching ID + newline. */
int snag_session_locate(struct snag_store *, struct snag_session *, const char *prefix,
    snag_store_emit_fn matches_emit, void *, char *error, size_t error_size);
/* Supply the caller's owned session so probing never opens/closes its lock.
 * All running sessions precede up to stored_limit saved sessions, newest first
 * within each attachment state. UINT64_MAX includes all stored sessions. */
int snag_store_list(struct snag_store *store, const struct snag_session *owned,
    uint64_t stored_limit, unsigned int columns, snag_store_emit_fn emit, void *opaque, char *error,
    size_t error_size);
/* Same selection/comparator as the CLI. Owned rows contain the full id,
 * activity_ms, status_rank and seven display cells. Empty stores return []. */
json_t *snag_store_catalog(struct snag_store *, const char *owned_id,
    uint64_t stored_limit, bool (*cancel)(void *), void *cancel_opaque, char *, size_t);
/* Display-only cached rows; incomplete requests background source verification. */
json_t *snag_store_catalog_preview(struct snag_store *, const char *,
    uint64_t, bool (*)(void *), void *, bool *, char *, size_t);
/* Metrics-first monitor snapshot. With pending, never replay journals: identify
 * the boundary needing backfill, allowing last metadata across same-file appends.
 * Without pending, verify uncached historical rows for redirected output. */
json_t *snag_store_catalog_monitor(struct snag_store *,
    char pending[SNAG_SHA256_HEX_LEN + 1u], char *, size_t);
int snag_store_catalog_refresh(struct snag_store *);
int snag_session_delete(struct snag_store *store, struct snag_session *session,
    const char *confirmed_prefix, uint64_t *written_seq, char *error, size_t error_size);
int snag_session_complete_delete(
    struct snag_store *store, struct snag_session *session, char *error, size_t error_size);

/* Called by the sole session owner after finalized voice input. Acceptance is
 * one queued-input event; repeated connection/input IDs never enqueue twice,
 * including after queue consumption, deletion, or session replay. */
int snag_session_voice_queue(struct snag_session *, const json_t *, char id[SNAG_ID_HEX_LEN + 1u],
    bool *duplicate, char *, size_t);
#define SNAG_VOICE_EXCERPT_SUFFIX "\n[excerpt truncated]"
int snag_session_voice_prompt(const json_t *, struct snag_buf *, char *, size_t);
/* Read a voice queue or steering ID's state, including after disconnect or replay.
 * Caller owns *result: status, turn_id (empty while queued), and text. */
int snag_session_voice_status(
    struct snag_session *, const char *queue_id, json_t **result, char *, size_t);
/* Bounded textual seed for an explicitly opened connection; never actions or
 * orphaned function outputs. Includes recent captions and latest handoff state. */
int snag_session_voice_context(struct snag_session *, json_t **result, char *, size_t);

/* Full replay supplies validated post-event state; cursor scans supply NULL. */
typedef int (*snag_session_event_fn)(void *opaque, const struct snag_session *state, uint64_t seq,
    const char *type, const json_t *data, char *error, size_t error_size);
int snag_session_each_event(struct snag_session *session, snag_session_event_fn fn, void *opaque,
    char *error, size_t error_size);

enum snag_work_field {
    SNAG_WORK_INPUT,
    SNAG_WORK_CACHE,
    SNAG_WORK_OUTPUT,
    SNAG_WORK_REASONING,
    SNAG_WORK_TOTAL,
    SNAG_WORK_UNCACHED_INPUT,
    SNAG_WORK_UNCACHED_PLUS_OUTPUT,
    SNAG_WORK_FIELDS
};

struct snag_work_measure {
    uint64_t sum, known; /* Number of completions contributing to the sum. */
};

struct snag_work_totals {
    uint64_t turns, response_starts, response_completions, impossible_cache;
    struct snag_work_measure tokens[SNAG_WORK_FIELDS];
    bool open_turn;
};

struct snag_goal_work_row {
    char original_id[SNAG_ID_HEX_LEN + 1u], latest_id[SNAG_ID_HEX_LEN + 1u];
    struct snag_work_totals work;
};

struct snag_goal_work {
    struct snag_work_totals session;
    struct snag_goal_work_row *goals;
    size_t goal_count;
};

/* Private query under the caller's serialized native owner. The cursor is the
 * exact acknowledged end. Success assigns a new owned result, failure leaves
 * out untouched. Release a successful result before passing it again. */
int snag_session_goal_work(struct snag_session *, const char *session_id,
    const struct snag_journal_cursor *, struct snag_goal_work *, char *, size_t);
void snag_goal_work_free(struct snag_goal_work *);

struct snag_process_state *snag_session_process(struct snag_session *, const char *handle);
bool snag_session_pending_steering_unadmitted(const struct snag_session *);
int snag_process_output_decode(const json_t *data, struct snag_buf *bytes);
int snag_session_each_event_since(struct snag_session *, const struct snag_process_state *,
    snag_session_event_fn, void *, char *, size_t);
/* Replay only the suffix after an embedded checkpoint's pre-event state. */
int snag_session_each_event_from_checkpoint(
    struct snag_session *, const json_t *, snag_session_event_fn, void *, char *, size_t);

/* Consumes data on success and failure. */
int snag_session_commit(struct snag_session *session, const char *type, json_t *data,
    uint64_t *written_seq, char *error, size_t error_size);
/* Commit input_received only at the given journal end after normal upkeep.
 * The caller owns admission exclusion. Returns 1 for a stale cursor before
 * input staging, 0 for a committed input, or -1 on failure. Consumes data. */
int snag_session_commit_timed(struct snag_session *, const char *, json_t *,
    uint64_t active_ms, uint64_t *written_seq, char *, size_t);
int snag_session_commit_input_at(struct snag_session *session, json_t *data,
    const struct snag_journal_cursor *expected, uint64_t *written_seq, char *error,
    size_t error_size);
/* The same exact-cursor admission for an Update goal resume. Consumes data. */
int snag_session_commit_goal_resume_at(struct snag_session *, json_t *,
    const struct snag_journal_cursor *, uint64_t *, char *, size_t);
/* Adjacent metadata only. The caller owns the exact completed terminal and its
 * private projection. Returns 1 when that slot is unavailable or over budget. */
int snag_session_append_public_projection(struct snag_session *, uint64_t terminal_seq,
    const char *instance, const char *response, const json_t *rows,
    const char *turn, const json_t *input, bool second);
/* Append the protected turn adjacent to its acknowledged semantic close. */
int snag_session_append_public_turn(struct snag_session *, uint64_t close_seq,
    const char *instance, json_t *turn);
/* Receipt-pinned native image, or one indexed checkpoint record in the legacy log. */
int snag_session_checkpoint(struct snag_session *, char *error, size_t error_size);
/* Return true only after a due checkpoint is acknowledged on the settled writer. */
bool snag_session_checkpoint_after_turn(struct snag_session *);
/* The settled native frontier extends the semantic commit by one checkpoint receipt. */
bool snag_session_has_adjacent_checkpoint(const struct snag_session *);
/* Capture the existing voice import operation's current durable destination
 * cursor. Native admission retains its identity/count proof until adoption or
 * explicit abandonment; copied source-data records remain inert. */
int snag_session_voice_import_cursor(struct snag_session *session, const char *transfer_id,
    const char *source_id, uint64_t source_as_of, uint64_t count, struct snag_journal_cursor *out,
    char *error, size_t error_size);
void snag_session_voice_import_abandon(struct snag_session *session, const char *transfer_id);
/* Read owned snapshot documents without replacing current live state.
 * No established checkpoint returns NULL documents; a damaged one fails. */
int snag_session_checkpoint_read(
    struct snag_session *, json_t **state, json_t **context, char *error, size_t error_size);
/* Backward, envelope/hash-verified records without reducer replay. The callback
 * gets NULL state; positive pauses before consuming that record, negative fails.
 * SNAG_JOURNAL_STOP_AFTER consumes that record and stops without reading another.
 * A byte quantum may include one larger complete record. Zero next_before is EOF.
 * Cursor scans project checkpoints to format/snapshot_v/provider_view metadata. */
#define SNAG_JOURNAL_PAGE_BYTES (4u * 1024u * 1024u)
#define SNAG_JOURNAL_STOP_AFTER 2
/* Verify a record boundary already referenced by this pinned journal. Failure
 * preserves the caller's cursor; the committed end is a valid empty boundary. */
int snag_session_history_cursor_at(
    struct snag_session *, int64_t offset, struct snag_journal_cursor *, char *, size_t);
/* Seek by sequence in the pinned prefix; zero selects its committed end.
 * Checkpoint footer hints guide the search; the selected boundary is verified. */
int snag_session_history_cursor_before(
    struct snag_session *, uint64_t before_seq, struct snag_journal_cursor *, char *, size_t);
/* Resolve a tool completion's collected output inside the pinned history.
 * Converted native records retain legacy display offsets; their canonical
 * sequence ranges select the actual source. Outputs change only on success. */
int snag_session_history_output_range(struct snag_session *, uint64_t sequence,
    const json_t *reference, struct snag_journal_cursor *begin, struct snag_journal_cursor *end,
    char *, size_t);
int snag_session_each_event_reverse(struct snag_session *, uint64_t before_seq, size_t scan_bytes,
    snag_session_event_fn, void *opaque, uint64_t *next_before, char *error, size_t error_size);
/* Forward envelope/hash-verified records; zero cursor starts at the beginning.
 * Uses the same callback pause rules as reverse scans. Advances only through
 * consumed records and supplies NULL state. End-of-log is reusable after append. */
int snag_session_each_event_forward(struct snag_session *, struct snag_journal_cursor *,
    size_t scan_bytes, snag_session_event_fn, void *opaque, char *error, size_t error_size);
/* Open an exact session's committed prefix for cursor scans only. The source
 * owner supplies the tail; opening verifies its last record, and scans verify
 * the visited chain. No writer lock, reducer replay, repair or suffix adoption.
 * Supply an initialized unopened session and close it on every outcome.
 * Checkpoint data contains format/snapshot_v/provider_view display metadata;
 * use checkpoint_read for full state/context. Other records are raw; callers
 * still apply their public projection/secret filter. */
int snag_session_history_open(struct snag_store *, struct snag_session *, const char *id,
    const struct snag_journal_cursor *tail, char *error, size_t error_size);
/* Capture the last complete record without a writer lock or suffix repair.
 * A live old owner cannot certify this boundary; label it as a best-effort view.
 * incomplete reports an ignored unfinished final record. Scans verify the chain. */
int snag_session_history_snapshot(struct snag_store *, struct snag_session *, const char *id,
    bool *incomplete, char *error, size_t error_size);
/* Verify identity and the new chain before extending a read-only view. Failure
 * retains its previous bound; replacement/truncation requires cache invalidation. */
int snag_session_history_refresh(
    struct snag_session *, const struct snag_journal_cursor *tail, char *error, size_t error_size);

/* Discover and verify newly complete records on an existing snapshot. An
 * unchanged complete tail performs identity checks only, including when its
 * final checkpoint is large. No suffix repair or writer ownership. */
int snag_session_history_observe(struct snag_session *, bool *incomplete, char *, size_t);

/* Private native helper scan over one opened source and authenticated index.
 * A stage cut is provisional until the exact caller bound is installed. */
struct snag_history_scan;
struct snag_binary_identity;
struct snag_binary_record;
struct snag_binary_cursor;
struct snag_binary_anchor;
/* Borrows the initialized view. Close it separately on every outcome. */
struct snag_history_scan *snag_history_scan_open(
    struct snag_store *, struct snag_session *, const char *id, struct snag_binary_identity *);
void snag_history_scan_close(struct snag_history_scan *);
int snag_history_scan_check(struct snag_history_scan *, int64_t end);
/* For a stepped frozen scan, check named custody and reprove the anchors on append. */
int snag_history_scan_recheck(struct snag_history_scan *, const struct snag_journal_cursor *);
/* Opt in before staging. An incomplete index proof keeps the verified cursor. */
void snag_history_scan_compare_index(struct snag_history_scan *);
/* Check a cooperative yield only after accepting the first unit in a step.
 * The session's separate hard cancellation still fails the whole step. */
void snag_history_scan_set_yield(struct snag_history_scan *, bool (*ready)(void *), void *);
/* True only after staging completed with an exact canonical index comparison. */
bool snag_history_scan_index_verified(const struct snag_history_scan *);
/* 0 installed, 1 made a whole-batch cut, -1 failed. Drop the scan on failure. */
int snag_history_scan_stage(struct snag_history_scan *, const struct snag_journal_cursor *,
    size_t budget, uint64_t *staged);
/* Supplies optional records before they disappear from semantic replay. A NULL
 * type/data denotes an optional record. The two cuts bracket the actual record.
 * A visitor may return SNAG_JOURNAL_STOP_AFTER to accept that record and yield.
 * 0 complete, 1 partial, -1 failed. Only successful calls commit a private cut. */
typedef int (*snag_history_record_fn)(void *, const struct snag_binary_record *, uint64_t,
    const struct snag_binary_cursor *, const struct snag_binary_cursor *, const char *, json_t *);
int snag_history_scan_records(
    struct snag_history_scan *, size_t budget, snag_history_record_fn, void *, uint64_t *checked);
int snag_history_scan_records_budgeted(struct snag_history_scan *, size_t limit, size_t *remaining,
    snag_history_record_fn, void *, uint64_t *checked);
/* Walk raw records from the start to exclusive end without changing the main cut.
 * Start with an empty independent cursor. Charge bytes to the supplied quantum. */
int snag_history_scan_prefix(struct snag_history_scan *, struct snag_binary_cursor *, uint64_t end,
    size_t limit, size_t *remaining, snag_history_record_fn, void *);
/* Read an already checked range without moving the incremental scan cursor. */
int snag_history_scan_range(struct snag_history_scan *, uint64_t first, uint64_t end,
    size_t *budget, snag_history_record_fn, void *);
/* Load only the named record and its real batch bounds via the installed root. */
int snag_history_scan_record(struct snag_history_scan *, uint64_t sequence, struct snag_buf *,
    struct snag_binary_record *, struct snag_binary_anchor *, struct snag_binary_anchor *);

int snag_session_media(struct snag_session *session, const char *path, const char *mime,
    int (*pump)(void *, unsigned int), void *opaque, json_t **asset, char **retained_path,
    char *error, size_t error_size);

/* Context-selection mode names are durable session-log values; the session
 * store owns their parsing so replay and the application agree. */
const char *snag_context_mode_name(enum snag_context_mode mode);
/* 0 for a known mode name, -1 otherwise. */
int snag_context_mode_parse(const char *name, enum snag_context_mode *mode);
bool snag_context_choice_valid(enum snag_context_mode mode, uint64_t tokens);

#endif
