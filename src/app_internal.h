/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_APP_INTERNAL_H
#define SNAJPAGENT_APP_INTERNAL_H

#include "app.h"
#include "base.h"
#include "cli.h"
#include "config.h"
#include "context.h"
#include "credential.h"
#include "auth.h"
#include "instructions.h"
#include "irc.h"
#include "model_cache.h"
#include "metrics.h"
#include "mcp.h"
#include "protected_turn.h"
#include "provider.h"
#include "render.h"
#include "responses.h"
#include "secret.h"
#include "store.h"
#include "term.h"
#include "ui.h"
#include "turn.h"
#if SNAJPAGENT_VM
#include "vm_public.h"
#endif

#include "snag_jansson.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct app_state;

const char *snag_app_resolve_effort(const char *preference);

static inline bool
snag_app_provider_failure_has_facts(const struct snag_provider_failure *failure)
{
    return failure->code[0] || failure->type[0] || failure->message[0] ||
        failure->private_decision_key_present;
}

#if SNAJPAGENT_VM
bool snag_app_managed_subscription_budget_charge(
    uint64_t *used_ms, uint64_t started_ms, uint64_t now_ms);
void managed_subscription_protection_lost(struct app_state *);
#endif

struct partial_public_item {
    size_t graph_index;
    enum snag_item_kind kind;
    enum snag_item_phase phase;
    char local_item_id[SNAG_ID_HEX_LEN + 1u];
    char provider_item_id[SNAG_MAX_PROVIDER_ID + 1u];
    struct snag_buf text;
    size_t committed;
};

struct app_audio;
struct app_voice;
struct app_voice_import;
struct app_voice_switch;
struct app_irc_job;
struct app_view_terminal;
struct app_transfer;
struct snag_wire_secrets;
struct snag_output_cache {
    char handle[SNAG_ID_HEX_LEN + 1u];
    unsigned int stream;
    uint64_t offset, total;
    struct snag_buf data;
    bool valid;
};
/* Every nonzero state defers retries, timers and goal continuation.
 * Only conditional input can pass a cancellation proved closed by this live engine. */
enum snag_app_interrupt {
    SNAG_INTERRUPT_NONE,
    SNAG_INTERRUPT_REQUESTED,
    SNAG_INTERRUPT_CANCEL_PENDING,
    SNAG_INTERRUPT_CANCEL_CLOSED
};

#if SNAJPAGENT_VM
struct snag_app_direct_tail {
    struct snag_journal_cursor preceding, bound;
    uint64_t input_seq, end_seq;
    char request[SNAG_ID_HEX_LEN + 1u], turn[SNAG_ID_HEX_LEN + 1u];
    char response[SNAG_ID_HEX_LEN + 1u];
    const char *phase;
    json_t *user;
};
#endif

struct app_state {
    const char *program;
    struct snag_provider_transport provider_transport;
    struct snag_mcp *mcp;
    bool retry_skill_binding;
    bool managed_owner;
    const char *managed_config_sha256, *managed_initial_sha256;
    bool managed_primary_selection, managed_fixed_primary_selection;
    bool managed_resume, member_resume_held;
    bool managed_startup_held, managed_startup_dispatch;
    bool managed_scoped_goal_arm, managed_scoped_goal_work;
#if SNAJPAGENT_VM
    bool managed_subscription_primary, managed_subscription_protection_failed;
    bool managed_team_fallback, managed_direct;
    char managed_direct_start_revision[SNAG_AUTH_REVISION_MAX + 1u];
    char managed_direct_dispatch_revision[SNAG_AUTH_REVISION_MAX + 1u];
    bool managed_subscription_transition, managed_subscription_gateway_covered;
    uint64_t managed_resume_hold_seq;
    snag_file_info update_resume_journal, update_resume_config;
    struct snag_binary_anchor update_resume_start, update_resume_head;
    char update_room_endpoint[SNAG_CONFIG_IRC_ENDPOINT_MAX + 1u];
    char update_room_connection[SNAG_ID_HEX_LEN + 1u];
    uint64_t update_room_generation;
    bool update_membership_commit;
    uint64_t managed_private_after;
    uint64_t managed_goal_intent_used;
    char managed_subscription_account[SNAG_ACCOUNT_ID_MAX + 1u];
    char managed_subscription_auth_revision[SNAG_AUTH_REVISION_MAX + 1u];
    struct snag_secret_set managed_subscription_secrets;
    uint64_t managed_subscription_local_ms;
#endif
    uint64_t managed_goal_command, managed_goal_generation;
    /* The admitted response item stays live through the synchronous goal append. */
    const struct snag_response_item *managed_goal_call;
    uint64_t managed_goal_turn_generation, managed_goal_work_generation;
    json_t *pinned_errors;
    /* Informational output from one command is shown in one pager invocation. */
    struct snag_buf *command_report;
    struct app_view_terminal *view_terminal;
#if SNAJPAGENT_VM
    struct {
        uint64_t sequence;
        char request[SNAG_ID_HEX_LEN + 1u], session[SNAG_ID_HEX_LEN + 1u];
        char turn[SNAG_ID_HEX_LEN + 1u];
    } initial_input;
    uint64_t managed_original_input_sequence;
    char managed_original_input_request[SNAG_ID_HEX_LEN + 1u];
    struct {
        uint64_t terminal_attachment, controller_attachment, sequence;
        uint64_t covered_turns;
        unsigned char covered_pairs[32];
        char request[SNAG_ID_HEX_LEN + 1u], turn[SNAG_ID_HEX_LEN + 1u];
        bool ineligible, armed, terminal_input;
    } direct_history;
    struct snag_app_direct_tail direct_tail;
    bool peer_direct_tail;
    struct {
        struct snag_protected_turn turn;
        struct snag_secret_set secrets;
        json_t *input;
        uint64_t covered_turns, checked_dispatches;
        size_t caption_bytes;
        bool enabled, rich, clean_projection, annotated;
    } protected_turn;
    struct {
        struct snag_vm_preview projection;
        const struct snag_responses_stream *stream;
        const struct snag_secret_set *secrets;
        char id[SNAG_ID_HEX_LEN + sizeof("/0")];
        char turn[SNAG_ID_HEX_LEN + 1u], local_item[SNAG_ID_HEX_LEN + 1u];
        uint64_t input_seq, cycle, projection_ms, frame_cut, stopped_at;
        size_t raw_end;
        bool in_frame;
    } assistant_preview;
    /* A provider frame can reenter the engine and append or refresh state
     * before the preview observer settles that frame. Keep publication state
     * independently of the projection, because disqualification clears the
     * projection itself. */
    bool direct_tail_frame_open, direct_tail_publish_pending, direct_tail_view_dirty;
    struct snag_buf view_control_reports[7];
    unsigned int view_controls, view_control_errors;
    struct app_view_command *view_command;
#endif
    struct snag_pager *pager;
    char *pager_report;
    /* A user-requested view switch is "in flight" while its target view has not become current;
     * further switch requests are ignored until then, with a deadline so the block cannot stick
     * if the view never lands. SNAG_RENDER_VIEW_COUNT in switch_target means "none in flight". */
    enum snag_render_view switch_target;
    uint64_t switch_deadline_ms;
    struct app_audio *audio;
    struct app_voice *voice;
    struct app_voice_import *voice_import;
    struct app_voice_switch *voice_switch;
    struct snag_store store;
    struct snag_auth_directory auth_directory;
    json_t *draft_content;
    bool attaching;
    struct app_transfer *transfer;
    struct snag_session session;
    struct snag_output_cache output_cache;

    /* Program-scope usage: this process only, so after a resume it differs from session scope. */
    struct snag_usage_totals program_usage;
    /* Throughput: the running turn, and the last response with its own duration. */
    uint64_t turn_started_ms;
    uint64_t turn_output_tokens;
    uint64_t response_started_ms;
    uint64_t last_response_ms;
    uint64_t last_response_output_tokens;
    uint64_t metrics_started_ms;
    uint64_t metrics_last_write_ms;
    bool metrics_attached;
    struct snag_ui ui;
    bool attachment_history_pending;
    char remote_nonce[10];
    uint64_t remote_probe_at;
    uint64_t remote_reply_at;
    uint64_t remote_attachment;
    bool remote_available;
    bool remote_verified;
    struct snag_irc *irc;
#if defined(__linux__) && SNAJPAGENT_VM
    struct snag_irc_custody *irc_custody;
    struct snag_host_tool *host_tool;
#endif
    bool irc_supervised, managed_irc_v2;
    bool irc_history_sources_changed;
    struct snag_irc_destinations irc_destinations;
    struct snag_irc_destinations irc_request_destinations;
    struct snag_irc_route irc_request_route;
    struct snag_irc_route irc_urgent_replies;
    size_t irc_urgent_reply_offsets[SNAG_IRC_DESTINATIONS_MAX];
    struct snag_irc_route irc_turn_replies;
    json_t *irc_urgent_conversations, *irc_turn_conversations, *irc_request_conversations;
    json_t *irc_tool_sends; /* Borrowed, current tool's receipt batch; engine-owned. */
    json_t *irc_tool_unsettled; /* Send IDs awaiting terminal receipts after tool return. */
    bool irc_tool_delivery_unknown;
    char irc_tool_queued_turn[SNAG_ID_HEX_LEN + 1u];
    bool irc_destinations_ready;
    uint64_t irc_destinations_generation;
    struct snag_buf irc_urgent;
    struct snag_buf irc_urgent_refs, irc_background_refs;
    struct snag_buf irc_background;
    struct app_irc_job *irc_summary;
    struct app_irc_job *irc_private;
    struct snag_buf irc_private_pending;
    uint64_t irc_summary_attempt_count;
    bool irc_sleep_released;
    struct snag_instruction_set turn_instructions;
    struct snag_model_cache model_cache;
    bool settings_catalog_current, settings_write_uncertain;
    struct snag_model_capacity turn_capacity;
    /* Display estimates never enter durable input accounting or budget guards. */
    struct snag_input_observation prompt_context;
    struct snag_input_observation calibration_binding;
    struct snag_token_calibration context_calibration;
    size_t request_calibration_bytes;
    size_t prompt_context_output_bytes;
    uint64_t prompt_context_output_tokens;
    uint64_t request_context_estimate;
    bool prompt_context_estimated, prompt_context_output_known;
    char prompt_context_value[32u];
    struct {
        char requested[SNAG_SERVICE_TIER_MAX + 1u];
        char reported[SNAG_SERVICE_TIER_MAX + 1u];
        bool seen;
    } last_response_tier;
    const struct snag_cli *cli;
    struct snag_config *config;
    struct snag_irc_config irc_file_config;
    const char *config_path;
    bool config_allow_create;
    bool resume_options_ready;
    char turn_model_value[SNAG_MODEL_MAX_BYTES];
    char turn_effort_value[SNAG_EFFORT_MAX_BYTES];
    const char *turn_model;
    const char *turn_effort;
    const struct snag_provider_config *turn_provider;
    struct partial_public_item *partial;
    size_t partial_count, partial_capacity;
    size_t partial_bytes;
    uint64_t public_flush_ms;
    bool public_flushing;
    size_t stream_item_index;
    enum snag_item_kind stream_kind;
    enum snag_item_phase stream_phase;
    bool stream_item_active;
    bool stream_item_seen;
    bool stream_item_hidden;
    bool stream_failed;
    int stream_errno;
    char stream_error[256];
    bool steering_requested;
    bool model_switch_requested;
    bool control_requested, applying_controls;
    bool tool_waiting, transfer_waiting, yield_requested;
    uint64_t input_generation;
    enum snag_app_interrupt interrupt_requested;
#if SNAJPAGENT_VM
    uint64_t update_interrupt_generation;
    bool update_goal_natural_close;
    struct snag_journal_cursor update_interrupt_verified;
    snag_file_info update_interrupt_journal;
#endif
    bool goal_armed;
    /* Process-local delivery latch. Compaction/resume/capacity recovery only
     * adds orientation to the next real provider request; it never starts one. */
    enum snag_history_orientation history_orientation;
    bool history_recovery_rebase;
    bool recovery_wait;
    bool automatic_work_held;
    bool provider_active;
    bool provider_request_ready;
    bool turn_prompt_seen; /* This turn has displayed an active composer. */
    enum snag_policy_stop turn_policy_stopped;
    uint64_t input_received_ms;
    uint64_t goal_work_clock;
    bool goal_budget_wrapup;
    unsigned int recovery_delay_ms;
    /* Consecutive failed compaction attempts; bounded so a provider that keeps
     * aborting the summary request cannot hold the session. Reset by a
     * completed compaction, new operator input or a manual /compact. */
    unsigned int compaction_failures;
    bool compaction_bounded;
    uint64_t recovery_notice_ms;
    char recovery_error[256];
    bool queue_edit_was_armed;
    bool input_closed;
    bool shutdown_prepared;
    bool execute;
    bool networked;
    bool request_networked; /* Capabilities frozen when constructing a request. */
    bool tool_active;
    int shutdown_signal;
    uint64_t irc_background_since_ms;
    char queue_edit_id[SNAG_ID_HEX_LEN + 1u];
    size_t queue_edit_number;
    char capacity_cache_error[256];
};

#if SNAJPAGENT_VM
static inline bool
snag_app_typed_subscription(const struct app_state *app)
{
    return app->managed_team_fallback || app->managed_direct;
}
#endif

static inline bool
snag_app_irc_compaction_disabled(const struct app_state *app)
{
#if SNAJPAGENT_VM
    return app->managed_direct;
#else
    (void)app;
    return false;
#endif
}

int snag_app_audio_command(struct app_state *, const char *, bool *);
int snag_app_audio_service(struct app_state *);
int snag_app_audio_action(struct app_state *, enum snag_term_action);
void snag_app_audio_close(struct app_state *);
int snag_app_voice_command(struct app_state *, const char *, bool *);
int snag_app_voice_service(struct app_state *);
void snag_app_voice_close(struct app_state *);
/* Source-side transfer preparation, called only by the session owner.
 * pause: 1 quiet/off, 0 helper work still active, -1 invalid/failed preparation.
 * resume requests reconnection only for the same target and attachment;
 * explicit off wins, and normal history/device activation gates still apply. */
int snag_app_voice_transfer_pause(struct app_state *, const char *, uint64_t, char *, size_t);
int snag_app_voice_transfer_resume(struct app_state *, const char *, uint64_t, char *, size_t);
struct snag_voice_transfer_cursor {
    struct snag_journal_cursor source, position;
};
struct snag_voice_archive {
    char source_id[SNAG_ID_HEX_LEN + 1u];
    char target_id[SNAG_ID_HEX_LEN + 1u];
    char transfer_id[SNAG_ID_HEX_LEN + 1u];
    struct snag_journal_cursor begin, tail;
    uint64_t source_seq, records;
};
/* Initialize to zero. Export structured public records from the prepared
 * source prefix, not a helper's private continuation or a clipped tool view.
 * A failed page leaves cursor/result unadopted; complete is a scan result,
 * never destination acceptance. Off, successful resume or a new preparation
 * invalidates it. */
int snag_app_voice_transfer_history(struct app_state *, const char *, uint64_t,
    struct snag_voice_transfer_cursor *, json_t **, char *, size_t);
/* One source quantum per call; 1 sealed, 0 preparing, -1 failed. The sealed
 * reference is published only after all source records have been verified. */
int snag_app_voice_transfer_archive(
    struct app_state *, const char *, uint64_t, struct snag_voice_archive *, char *, size_t);
int snag_app_voice_import_begin(
    struct app_state *, const struct snag_voice_archive *, char *, size_t);
int snag_app_voice_import_service(struct app_state *, char *, size_t);
int snag_app_voice_import_adopt(struct app_state *, char *, size_t);
void snag_app_voice_import_close(struct app_state *);
int snag_app_voice_switch_request(struct app_state *, const char *, char *, size_t);
int snag_app_voice_attachment_service(struct app_state *);
int snag_app_voice_attachment_prepare(struct app_state *, uint64_t);
void snag_app_voice_attachment_close(struct app_state *);
void snag_app_voice_event(struct app_state *, const char *, const json_t *);
json_t *snag_app_voice_tools(void);
int snag_app_voice_read(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);
int snag_app_voice_ui_input(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);
int snag_app_voice_submit(struct app_state *, const json_t *, const char *target,
    char id[SNAG_ID_HEX_LEN + 1u], json_t **, char *, size_t);
int snag_app_voice_interrupt(struct app_state *, const char *turn, json_t **, char *, size_t);
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
#if SNAJPAGENT_VM
bool snag_app_compaction_fixture_preserves_nonmixed(void);
#endif
int snag_app_fixture_interactive_loop(struct app_state *);
int snag_app_audio_fixture(struct app_state *, bool playing);
int snag_app_audio_fixture_checkpoint(struct app_state *);
int snag_app_voice_fixture(struct app_state *, const json_t *notices, bool done);
int snag_app_voice_fixture_notice(struct app_state *, const json_t *);
json_t *snag_app_voice_fixture_captions(const json_t *events);
json_t *snag_app_voice_fixture_result(struct app_state *);
json_t *snag_app_voice_fixture_exchange(struct app_state *, const json_t *);
json_t *snag_app_voice_fixture_observation(struct app_state *);
bool snag_app_voice_fixture_capture_ready(struct app_state *);
bool snag_app_voice_fixture_credential_ready(struct app_state *);
int snag_app_voice_fixture_failure(
    struct app_state *, const json_t *, const struct snag_provider_failure *);
json_t *snag_app_voice_fixture_state(struct app_state *);
int snag_app_voice_fixture_restart(struct app_state *, const struct snag_credential *);
json_t *snag_app_voice_fixture_context(struct app_state *);
json_t *snag_app_voice_fixture_background(struct app_state *, bool);
json_t *snag_app_voice_fixture_initial(struct app_state *);
int snag_app_voice_fixture_mute(struct app_state *);
int snag_app_voice_fixture_play(struct app_state *, const int16_t *, uint32_t);
int snag_app_voice_fixture_resident_source(void);
int snag_app_voice_fixture_resident_completion(void);
int snag_app_voice_fixture_resident_publication(unsigned int mode);
struct snag_audio_device;
struct snag_voice_rtc;
int snag_app_voice_fixture_capture(
    struct app_state *, struct snag_audio_device *, struct snag_voice_rtc *);
int snag_app_voice_fixture_checkpoint(struct app_state *);
struct snag_voice_socket;
int snag_app_voice_fixture_terminal(struct app_state *, struct snag_voice_socket *,
    struct snag_audio_device *, struct snag_voice_rtc *);
int snag_app_voice_fixture_stop_connection(struct app_state *, struct snag_voice_socket *, bool);
int snag_app_voice_fixture_frames(struct app_state *, struct snag_voice_socket *, const json_t *,
    snag_provider_pump_fn, void *);
#endif
bool snag_app_shutdown(struct app_state *);
int snag_app_request_ready(void *opaque);
int snag_app_queue_arm(struct app_state *, bool);

int snag_app_media_command(struct app_state *app, const char *line, bool *handled);
int snag_app_prepare_attachment(struct app_state *, const char *path, const char *name,
    int (*pump)(void *, unsigned int), json_t **part, char *error, size_t error_size);
void snag_app_discard_part(struct app_state *, const json_t *part);
int snag_app_transfer_service(struct app_state *);
void snag_app_transfer_close(struct app_state *);
int snag_app_upload_command(struct app_state *app, bool directory);
int snag_app_download(
    struct app_state *app, const char *path, json_t **result, char *error, size_t error_size);
int snag_app_remote_probe(struct app_state *app);
void snag_app_remote_reply(struct app_state *app, const char *nonce);
int snag_app_download_pending(struct app_state *app, const json_t *item, bool *unavailable,
    json_t **result, char *error, size_t error_size);
int snag_app_download_queue(
    struct app_state *app, const char *path, json_t **result, char *error, size_t error_size);

int snag_app_tool_output(
    void *, const char *, unsigned int, uint64_t, const void *, size_t, char *, size_t);
int snag_app_tool_read(void *, const char *, unsigned int, uint64_t, uint64_t, struct snag_buf *);
int snag_app_recovered_output(struct app_state *, const char *, json_t *);
int snag_app_output_page(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);
/* Filter structured records before quoting or excerpting their public data. */
int snag_app_history_page(struct app_state *, const struct snag_response_item *,
    const struct snag_wire_secrets *, json_t **, char *, size_t);
int snag_app_goal_list(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);
int snag_app_select_model_tool(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);
int snag_app_voice_output(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);

enum {
    /* Provider pump results already use 1 and 2. */
    SNAG_APP_COUNT_SKIPPED = 3,
    /* Failed request yielded to new input; do not pause armed future turns. */
    SNAG_APP_INPUT_READY = 7,
    SNAG_APP_COMPACT_DEFERRED = 8,
    SNAG_APP_COMPACT_REBASE = 9
};

void snag_app_hold_work(struct app_state *);
int snag_app_input_command(struct app_state *, const char *, bool, bool *, bool *);
/* Fresh local consent for a rule-requested action. 0 confirmed, 1 not
 * confirmed (or not presentable), -1 on error. */
int snag_app_consent(struct app_state *app, const char *reason, char *error, size_t error_size);
int snag_app_sync_destinations(struct app_state *app);
int snag_app_running_command(struct app_state *, const char *, bool *);
int snag_app_running_snapshot(struct app_state *);
int snag_app_running_resume(struct app_state *);
int snag_app_running_tool(struct app_state *, const struct snag_response_item *,
    const struct snag_credential *, json_t **, char *, size_t);
int snag_app_skills_command(struct app_state *, const char *, bool *);
int snag_app_skills_refresh(struct app_state *, char *, size_t);
json_t *snag_app_skills_catalog(struct app_state *, const char *, const json_t *, char *, size_t);
/* The engine is the sole publisher of joined semantic state and direct tail. */
int snag_app_publish_view_state(struct app_state *);
int snag_app_work_context_tool(struct app_state *, const struct snag_response_item *, json_t **,
    char *, size_t);
int snag_app_recover_cwd(struct app_state *, char *, size_t);
int snag_app_skills_begin(struct app_state *, const char *, bool, bool, char *, size_t);
int snag_app_skills_tool(struct app_state *, const struct snag_response_item *, json_t **,
    char *, size_t);
#if SNAJPAGENT_VM
void snag_app_preview_clear(struct app_state *);
void snag_app_preview_boundary(struct app_state *);
void snag_app_direct_tail_frame_done(struct app_state *);
void snag_app_preview_observe(void *, enum snag_provider_preview_event,
    const struct snag_responses_stream *, const struct snag_secret_set *);
#endif
int snag_app_commit_event(
    struct app_state *app, const char *type, json_t *data, char *error, size_t error_size);
int snag_app_commit_private_irc(struct app_state *, const struct snag_irc_event *, uint64_t *);
bool snag_app_measured_input(struct app_state *app, uint64_t *tokens);
const char *snag_app_service_tier(const struct app_state *app,
    const struct snag_provider_config *provider, const char *model);
int snag_app_capacity_resolve(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, struct snag_model_capacity *capacity, char *error, size_t error_size);
/* Tool-free summary request shared by working and interface context maintenance. */
json_t *snag_app_summary_request(const json_t *request, const char *model, const char *effort,
    const struct snag_model_capacity *capacity);
/* Resolve one candidate context selection without recording it; /context uses
 * this before the choice enters the session log. */
int snag_app_context_preview(struct app_state *app, const struct snag_provider_config *provider,
    const char *model, const struct snag_context_choice *choice,
    struct snag_model_capacity *capacity, char *error, size_t error_size);
void snag_app_record_model_accounting(
    struct app_state *app, enum snag_count_capability capability, uint64_t hard_input_tokens);
int snag_app_help(struct app_state *app, const char *command);
int snag_app_report(struct app_state *, enum snag_ui_operation, const char *);
int snag_app_help_text(struct snag_buf *text, const char *command);
int snag_app_goal_resume_input(struct app_state *, bool, char *, size_t);
int snag_app_goal_command(struct app_state *app, const char *line, bool active);
int snag_app_goal_tool(struct app_state *app, const struct snag_response_item *call,
    json_t **result, char *error, size_t error_size);
int snag_app_timer_tool(struct app_state *app, const struct snag_response_item *call,
    json_t **result, char *error, size_t error_size);
int snag_app_goal_pause(struct app_state *app, const char *reason, char *error, size_t error_size);
json_t *snag_app_goal_replacement_event(const char *, const char *, const char *, char *,
    char *, size_t);
struct snag_app_admission {
    bool attempted, committed;
    uint64_t sequence;
};
int snag_app_commit_goal_pause(struct app_state *, json_t *, uint64_t generation,
    struct snag_app_admission *, char *error, size_t error_size);
int snag_app_view_goal_pause(struct app_state *);

enum queue_command_kind {
    QUEUE_COMMAND_LIST,
    QUEUE_COMMAND_ADD,
    QUEUE_COMMAND_DELETE,
    QUEUE_COMMAND_EDIT,
    QUEUE_COMMAND_CLEAR,
    QUEUE_COMMAND_POP
};

json_t *snag_app_steering_snapshot(const struct snag_session *session);
int snag_app_context_progress(void *opaque, size_t output_bytes);
int snag_app_context_refresh(struct app_state *app);
struct snag_execution_config snag_app_execution_config(const struct app_state *);
void snag_app_context_sample_prepare(struct app_state *app,
    const struct snag_context_projection *projection);
uint64_t snag_app_context_estimate(const struct app_state *,
    const struct snag_provider_config *, const char *model, const char *effort,
    const struct snag_context_projection *);
int snag_app_request_build(struct app_state *app, const json_t *steering, unsigned int cycle,
    bool fallback_history_only, const struct snag_credential *credential,
    struct snag_context_projection *projection, const char **count_method, char *error,
    size_t error_size);
int snag_app_request_diagnostics(struct app_state *app, const struct snag_credential *credential,
    const struct snag_json_document *request, struct snag_buf *request_body, char *error,
    size_t error_size);
int snag_app_prepare_daybreak(struct app_state *app, const struct snag_credential *credential,
    struct snag_json_document *request, struct snag_secret_set *protection,
    const char **program, char *error, size_t error_size);
#if SNAJPAGENT_VM
int snag_app_managed_direct_qualify(struct app_state *, const struct snag_provider_config *,
    const char *, const char *, struct snag_credential *, char *, const char **,
    snag_provider_pump_fn, char *, size_t);
#endif
json_t *snag_app_response_started_data(const struct app_state *app, const char *turn_id,
    const char *response_id, unsigned int cycle, const struct snag_context_projection *projection,
    const char *count_method, const char *provider_source_sha256, const json_t *steering);
json_t *snag_app_response_capacity_rejected_data(const char *turn_id, const char *response_id,
    unsigned int cycle, const char *request_hash, const struct snag_provider_failure *failure,
    const struct snag_model_capacity *capacity, const char *provider_source_sha256);
json_t *snag_app_turn_completed_data(
    const char *turn_id, const char *response_id, const char *item_id);
json_t *snag_app_steering_added_data(
    const char *turn_id, const char *steering_id, const char *text);
json_t *snag_app_response_interrupted_data(const char *turn_id, const char *response_id,
    unsigned int cycle, const char *origin, const char *reason, json_t *partial_public);
json_t *snag_app_turn_failed_data(const char *turn_id, const char *class_name, const char *message);
int snag_app_compact_requested(struct app_state *app, char *error, size_t error_size);
int snag_app_compact_image_boundary(struct app_state *app, char *error, size_t error_size);
int snag_app_compact_after_turn(struct app_state *app, char *error, size_t error_size);
int snag_app_compact_before_response(struct app_state *app,
    const struct snag_credential *credential, uint64_t input_tokens_bound, const char *count_method,
    bool *compacted, char *error, size_t error_size);
int snag_app_compact_for_capacity(struct app_state *app, const char *reason,
    const struct snag_credential *credential, bool *compacted, char *error, size_t error_size);
void snag_app_response_cycle_release(struct app_state *app, struct snag_response_graph *graph,
    json_t **steering, struct snag_context_projection *projection, struct snag_buf *request_body);
int snag_app_close_active_processes(
    struct app_state *, const char *, const char *, bool, char *, size_t);
int snag_app_lifecycle_command(
    struct app_state *app, const char *line, bool *handled, bool *exit_now);
int snag_app_parse_queue_argument(
    const char *argument, enum queue_command_kind *kind, size_t *number);

json_t *snag_app_input_received_data(struct app_state *, const char *, bool, bool);

bool snag_app_context_cancelled(void *opaque);
bool snag_app_model_enabled(const struct app_state *app);
int snag_app_active_input_pump(void *opaque, unsigned int timeout_ms);
int snag_app_provider_input_pump(void *opaque, unsigned int timeout_ms);
bool snag_app_retry_allowed(const void *opaque);
struct turn_retry {
    uint64_t attempts;
    uint32_t limit;
    uint32_t overloaded;
    uint32_t overlimit;
    enum snag_goal_status goal_status;
    bool pending, new_input;
    bool stop_retries;
    bool settings_invalid;
    bool attributed_policy_stop;
    bool repeated_gateway_call;
    char last_failure_code[64];
    char last_failure_type[64];
    char last_failure_message[256];
    unsigned char last_failure_key[32];
    bool last_failure_key_present;
};

enum snag_call_action {
    SNAG_CALL_ERROR,
    SNAG_CALL_FINISHED,
    SNAG_CALL_INTERRUPT,
    SNAG_CALL_REFIT,
    SNAG_CALL_FALLBACK,
    SNAG_CALL_REPEAT
};

int snag_app_textf(struct app_state *, enum snag_ui_operation, const char *, ...);
int snag_app_resolve_fallback(struct app_state *, const char *, struct snag_model_selection *,
    char *, size_t);
int snag_app_finish_policy_stop(struct app_state *, const char *, char *, size_t);
int snag_app_turn_recovery_wait(struct app_state *, struct turn_retry *);
const char *snag_app_fallback_model(const struct app_state *);
int snag_app_failure_notice(struct app_state *, const char *, bool);
int snag_app_fail_turn(struct app_state *, struct turn_retry *, const char *, const char *,
    const char *, const char *, char *, size_t);
int snag_app_finish_turn_failure(struct app_state *, struct turn_retry *, const char *,
    const char *, const char *, const char *, char *, size_t);
int snag_app_fail_response(struct app_state *, struct turn_retry *, const char *, const char *,
    unsigned int, const char *, const char *, json_t *, unsigned int, const char *,
    const struct snag_provider_failure *, char *, size_t);
unsigned int snag_app_recovery_delay(struct app_state *, bool);
void snag_app_retry_progress(struct app_state *, struct turn_retry *);
enum snag_call_action snag_app_recover_call(struct app_state *, struct turn_retry *,
    const char *, const char *, unsigned int, unsigned int, struct snag_provider_failure *,
    const struct snag_response_graph *, bool, bool, const struct snag_model_selection *,
    bool *, bool *, int *, char *, size_t);
enum snag_call_action snag_app_recover_preflight(struct app_state *, struct turn_retry *,
    const char *, int, char *, size_t);
bool snag_app_provider_retry_allowed(const void *opaque);
bool snag_app_managed_gateway_primary(const struct app_state *);
bool snag_app_managed_gateway_retry_allowed(const void *opaque);
bool snag_app_managed_gateway_retry_current(const void *opaque);
bool snag_app_goal_policy_pending(const struct app_state *);
bool snag_app_scoped_goal_armed(const struct app_state *);
bool snag_app_managed_model_goal(const struct app_state *);
const char *snag_app_managed_goal_request(
    const struct app_state *, const struct snag_response_item *, const char *goal_id);
bool snag_app_managed_goal_intent(const struct app_state *, const struct snag_response_item *,
    const char *goal_id, const char *text);
bool snag_app_managed_goal_room_ready(const struct app_state *);
bool snag_app_goal_wording_valid(const struct app_state *, const char *);
bool snag_app_hold_lost_goal_lease(struct app_state *app);
int snag_app_provider_activity(struct app_state *app, bool active);
int snag_app_irc_event(void *opaque, const struct snag_irc_event *event);
bool snag_app_update_resume_held(const struct app_state *);
#if defined(__linux__) && SNAJPAGENT_VM
int snag_app_update_membership(struct app_state *, const struct snag_irc_event *);
#endif
bool snag_app_irc_admitting(const struct app_state *);
bool snag_app_irc_key_only(const struct app_state *);
#if SNAJPAGENT_VM
/* Copy the original live writer's bounded masks and check its current sources.
 * The optional revision buffer has room for SNAG_AUTH_REVISION_MAX + 1 bytes.
 * Exact original revision is required at covered shutdown and restore. */
const struct snag_wire_secrets *snag_app_managed_chat_secrets(
    struct app_state *, uint64_t deadline);
bool snag_app_managed_chat_masks(struct app_state *, struct snag_secret_set *, uint64_t deadline,
    char *revision);
/* Verify present sources and copy existing masks without capturing another literal. */
bool snag_app_managed_chat_snapshot(const struct app_state *, struct snag_secret_set *,
    uint64_t deadline, char *revision);
#endif
void snag_app_irc_fence(struct app_state *);
#if defined(__linux__) && SNAJPAGENT_VM
json_t *snag_app_irc_history_read(void *, const json_t *);
int snag_app_irc_saved_history(struct app_state *, const struct snag_irc_conversation_target *,
    uint64_t);
#endif
int snag_app_irc_trace(void *opaque, unsigned int level, char direction, const char *endpoint,
    const char *text, size_t len);
int snag_app_irc_command(struct app_state *, const char *, bool *);
int snag_app_irc_select_conversation(
    struct app_state *, const struct snag_irc_conversation_target *);
int snag_app_irc_conversation_send(struct app_state *, const struct snag_irc_conversation_target *,
    enum snag_irc_event_kind, const char *, bool, struct snag_buf *, char *, size_t);
bool snag_app_irc_conversation_available(
    const struct snag_irc_scopes *, const json_t *, const struct snag_irc_event *);
int snag_app_irc_query_target(struct app_state *, const struct snag_irc_scopes *, const json_t *,
    enum snag_irc_identity, uint32_t, const char *, const struct snag_irc_query_target *,
    struct snag_irc_query_target *, char *, size_t);
int snag_app_irc_channel_target(struct app_state *, const struct snag_irc_scopes *, const json_t *,
    enum snag_irc_identity, uint32_t, const char *, struct snag_irc_channel_target *, char *,
    size_t);
int snag_app_irc_restore(struct app_state *app, char *error, size_t error_size);
int snag_app_save_resume_options(struct app_state *, char *, size_t);
int snag_app_resume_options_clean(struct app_state *, bool *, char *, size_t);
int snag_app_restore_resume_options(
    struct snag_cli *, struct snag_cli *, const struct snag_session *, json_t **, char *, size_t);
int snag_app_irc_flush_urgent(struct app_state *app, char *error, size_t error_size);
char *snag_app_irc_take_pending(struct app_state *app, bool *local_operator, bool force_background);
int snag_app_irc_snapshot(
    struct app_state *app, const char *reason, char *error, size_t error_size);
bool snag_app_irc_replies_pending(const struct app_state *);
int snag_app_irc_sleeping(struct app_state *, char *, size_t);
int snag_app_irc_attention_tool(
    struct app_state *, const struct snag_response_item *, json_t **, char *, size_t);
void snag_app_irc_summary_start(
    struct app_state *, const struct snag_context_projection *, const struct snag_credential *);
int snag_app_irc_summary_take(struct app_state *, char *, size_t);
void snag_app_irc_summary_retry_policy(struct app_state *);
void snag_app_irc_summary_close(struct app_state *);
void snag_app_irc_private_enqueue(struct app_state *, const struct snag_irc_event *, uint64_t);
void snag_app_irc_private_fence(struct app_state *);
void snag_app_irc_private_close(struct app_state *);
bool snag_app_irc_private_busy(const struct app_state *);
void snag_app_irc_private_service(struct app_state *, const struct snag_provider_config *);
bool snag_app_exact_count_enabled(
    enum snag_token_count_mode mode, enum snag_count_capability capability);
int snag_app_provider_count(struct app_state *app, const json_t *count_request,
    const struct snag_credential *credential, uint64_t *input_tokens, const char **count_method,
    char *error, size_t error_size);
int snag_app_provider_models(struct app_state *app, const struct snag_provider_config *provider,
    json_t **models, char *error, size_t error_size);
int snag_app_provider_compact(struct app_state *app, const json_t *compact_request,
    const struct snag_credential *credential, struct snag_json_document *output,
    struct snag_secret_set *protection, char *error, size_t error_size);
#if SNAJPAGENT_VM
bool snag_app_protected_compact_prepare(struct app_state *,
    const struct snag_context_projection *, bool exact_count);
void snag_app_protected_compact_event(struct app_state *, int committed, uint64_t sequence,
    const char *type, const json_t *);
bool snag_app_protected_compact_dispatch(struct app_state *,
    const struct snag_context_projection *);
void snag_app_protected_compact_capture(struct app_state *,
    const struct snag_context_projection *, const struct snag_secret_set *);
#endif
struct snag_secret_set;
int snag_app_provider_run(struct app_state *app, const char *prompt, const json_t *steering,
    unsigned int cycle, const json_t *create_request, const struct snag_credential *credential,
    struct snag_response_graph *graph, struct snag_provider_failure *failure,
    struct snag_secret_set *protection, bool repeat_gateway_rejection, char *error,
    size_t error_size, unsigned int *retry_count);
int snag_app_tool_run(struct app_state *app, const struct snag_response_item *call,
    const struct snag_credential *credential, json_t **result, char *error, size_t error_size);

void snag_app_clear_partial_public(struct app_state *app);
json_t *snag_app_partial_public_json(const struct app_state *app);
int snag_app_close_stream_item(struct app_state *app, bool abort);
int snag_app_flush_public(struct app_state *app, bool force);
int snag_app_stream_public(void *opaque, size_t item_index, enum snag_item_kind kind,
    enum snag_item_phase phase, const char *provider_item_id, const char *text, size_t len);
void snag_app_reset_stream(struct app_state *app);

#endif
