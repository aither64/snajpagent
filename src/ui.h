/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_UI_H
#define SNAJPAGENT_UI_H
#include "wake.h"

#include "render.h"
#include "session_host.h"

enum snag_goal_policy_phase {
    SNAG_GOAL_POLICY_ABSENT, SNAG_GOAL_POLICY_HELD, SNAG_GOAL_POLICY_INSTALLED,
    SNAG_GOAL_POLICY_ACTIVE
};

struct snag_view_goal_policy {
    uint64_t generation;
    enum snag_goal_policy_phase phase;
    bool selectable, enabled;
};

struct snag_view_response_route {
    uint64_t seq;
    char turn[SNAG_ID_HEX_LEN + 1u], response[SNAG_ID_HEX_LEN + 1u];
    char provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u], model[SNAG_MODEL_MAX_BYTES];
    char effort[SNAG_EFFORT_MAX_BYTES];
    bool fallback;
};

/* Engine-owned preferences and last acknowledged input state, not a renderer. */
struct snag_ui {
    struct snag_ui_runtime *runtime;
    struct snag_history history;
    enum snag_render_view view;
    bool opened;
    bool native, native_continuing, direct, frontend;
    struct snag_terminal_profile profile;
    bool prompt_wanted;
    bool active, input_active, input_echoed, input_view_applied;
    bool input_error, input_local;
    bool input_interface, input_terminal_command, input_captured;
    int input_verbosity;
    /* Owned frontend event or semantic goal pause request from poll. */
    json_t *frontend_message;
    /* Engine-local capture for the duration of semantic command dispatch. */
    struct snag_buf *command_report;
    bool command_error, command_report_passthrough;
    bool view_listening, view_goal_directory, submit_direct, managed_new_off;
    bool managed_new_select, goal_access, direct_tail_access, snapshot_ready_access,
        protected_direct, queue_access, update_drain_access, update_goal_pause_access,
        room_reconnect_access;
    json_t *managed_peer_startup;
    /* Fixed for this managed owner; a zero inode leaves the evidence absent. */
    uint64_t managed_auth_dev, managed_auth_ino;
    char view_request[SNAG_ID_HEX_LEN + 1u];
    char input_turn_id[SNAG_ID_HEX_LEN + 1u];
    uint64_t input_attachment, input_terminal_attachment;
    uint64_t view_state_seq, goal_set_revision, settings_generation;
    char view_instance[SNAG_ID_HEX_LEN + 1u];
    struct {
        const char *status, *program; /* Static Daybreak observation spellings. */
        char turn[SNAG_ID_HEX_LEN + 1u], response[SNAG_ID_HEX_LEN + 1u];
    } fallback_daybreak;
    struct snag_view_response_route last_completed_response;
    struct snag_view_goal_policy goal_policy;
    struct {
        const char *operation;
        struct snag_journal_cursor cut;
        bool joining, released;
    } update_resume;
    json_t *context_recovery;
    bool context_recovery_joining, context_recovery_released;
    uint64_t context_recovery_retired_through;
    /* Engine-only semantic output acknowledgement. Borrowed text, no terminal frames. */
    void (*observe)(void *, const char *, const char *, const char *);
    void *observe_opaque;
#if defined(__linux__) && SNAJPAGENT_VM
    /* Engine-owned managed control. Presentation never reads the descriptor. */
    int irc_control_fd;
    int (*irc_control_service)(void *, bool idle);
    bool irc_contact;
    json_t *(*irc_history_read)(void *, const json_t *);
    void *irc_control_opaque;
#endif
    uint64_t turn_generation;
    uint64_t input_received_ms, input_turn_generation;
    char label[SNAG_TERM_LABEL_BYTES];
    char submitted_label[SNAG_TERM_LABEL_BYTES];
    enum snag_render_view input_view;
    struct snag_irc_route input_route;
    struct snag_irc_conversation_target input_conversation, input_address_conversation;
    struct snag_irc_scopes input_scopes;
    uint32_t input_destination;
    struct snag_irc_target selection;
};

enum snag_ui_operation {
    SNAG_UI_HOST, SNAG_UI_HELP, SNAG_UI_RUNTIME, SNAG_UI_ERROR, SNAG_UI_WARNING,
    SNAG_UI_ROLLOUT_END, SNAG_UI_ROLLOUT_ABORT, SNAG_UI_CLOSE,
    SNAG_UI_LEVEL, SNAG_UI_COLOR, SNAG_UI_MARKDOWN, SNAG_UI_DESTINATIONS, SNAG_UI_IRC_NAMES,
    SNAG_UI_SELECT, SNAG_UI_ROUTE, SNAG_UI_CONVERSATION, SNAG_UI_CONVERSATION_SELECT,
    SNAG_UI_COMMANDS, SNAG_UI_PAUSE,
    SNAG_UI_OPEN, SNAG_UI_EXTERNAL, SNAG_UI_PROMPT, SNAG_UI_HOLD, SNAG_UI_SPINNERS,
    SNAG_UI_DRAFT, SNAG_UI_INPUT_DRAFT, SNAG_UI_INSERT, SNAG_UI_AUDIO, SNAG_UI_CAPTION,
    SNAG_UI_VIEW, SNAG_UI_SUBMITTED, SNAG_UI_CHOICES, SNAG_UI_BEFORE_PROMPT,
    SNAG_UI_PUBLIC_BEGIN, SNAG_UI_PUBLIC, SNAG_UI_VALIDATE,
    SNAG_UI_ORIENTATION, SNAG_UI_HISTORY, SNAG_UI_IRC, SNAG_UI_DURABLE, SNAG_UI_EVENT,
    SNAG_UI_RESUME, SNAG_UI_PROTOCOL, SNAG_UI_TRANSPORT, SNAG_UI_RAW, SNAG_UI_HISTORY_SNAPSHOT,
    SNAG_UI_UPDATE, SNAG_UI_SESSION_START, SNAG_UI_SESSION_DIRECT,
    SNAG_UI_SESSION_LISTEN, SNAG_UI_SESSION_CONTROL,
    SNAG_UI_SESSION_REBIND, SNAG_UI_SESSION_OFFER, SNAG_UI_SESSION_PROGRESS,
    SNAG_UI_SESSION_REFUSE, SNAG_UI_SESSION_RELEASED, SNAG_UI_SESSION_BOUND,
    SNAG_UI_SESSION_READY,
    SNAG_UI_INPUT, SNAG_UI_VOICE_EVENT, SNAG_UI_VIEW_STATE, SNAG_UI_VIEW_RESULT,
    SNAG_UI_VIEW_CONTROL_RESULT, SNAG_UI_DIRECT_TAIL_REVOKE,
    SNAG_UI_COMMAND_RESULT, SNAG_UI_COMMAND_REPORT, SNAG_UI_PREPARE_SHUTDOWN,
    SNAG_UI_VIEW_READ,
    SNAG_UI_IRC_READ_RESULT,
    SNAG_UI_STOP, SNAG_UI_NOTICE,
    SNAG_UI_PRESENTATION_REPLAY, SNAG_UI_EDITORS, SNAG_UI_FRONTEND, SNAG_UI_FRONTEND_VISIBLE
};

/* Borrowed command bytes remain valid until the synchronous call returns.
 * Prompt/history payloads transfer their retained ownership to the UI. */
struct snag_ui_command {
    enum snag_ui_operation kind;
    const char *text;
    const char *label;
    size_t len;
    bool retain_only;
    bool transient;
    /* Selected conversation for local presentation; NULL names the rollout. */
    const json_t *route;
    /* Exact locally painted event identity, retained for replay acknowledgement. */
    const json_t *origin;
    /* Engine-private projections accompanying SNAG_UI_VIEW_STATE. */
    const json_t *goals, *goal_work, *direct_tail;
    union {
        unsigned int value;
        struct { enum snag_render_view view; uint32_t destination;
            const char *conversation; } draft;
        struct snag_session_process *session_process;
        struct snag_view_channel *view_channel;
        struct { uint64_t generation; unsigned char *bytes; bool *present;
            unsigned int mode; } session_voice;
        struct {
            const struct snag_session *session;
            char *instance;
            bool submit_direct, goal_directory, goal_access, direct_tail_access,
                prepare_shutdown, snapshot_ready, irc_read, goal_policy, queue_access, irc_contact,
                update_resume, update_drain, update_goal_pause, update_goal_resume,
                room_reconnect, context_recovery;
        } listen;
        struct { uint64_t serial; const json_t *result; } irc_read;
        struct {
            uint64_t generation;
            bool *accepted;
            const json_t *result;
        } prepare_shutdown;
        struct snag_term_prompt prompt;
        struct { uint32_t typing_pause_ms, tool_spinner_off_delay_ms; } timing;
        struct { int fd; enum snag_presentation kind; } public;
        struct { uint64_t turns; size_t queued; bool resumed, queue_armed; } orientation;
        struct { const struct snag_history_turn *turn; uint64_t shown, completed, total; } replay;
        const struct snag_irc_event *irc;
        const struct snag_irc_conversation_target *conversation;
        const json_t *voice;
        const json_t *editors;
        struct { int fd; struct snag_render_source source;
                 uint32_t timeout_ms, max_output_bytes; } durable;
        uint64_t seq;
        /* The immutable command catalog must outlive the UI. */
        struct { const struct snag_term_command *items; size_t count; } commands;
        struct { const json_t *record; int journal; } presentation;
        struct { struct snag_history_snapshot entries; bool refresh; } history;
        const struct snag_irc_destinations *destinations;
        struct snag_irc_route *route;
    } data;
};

int snag_ui_send(struct snag_ui *ui, struct snag_ui_command command);
/* Restore rejected input to its captured tab without changing current focus. */
int snag_ui_restore_input(struct snag_ui *ui, const char *text);

int snag_ui_init(struct snag_ui *ui);
/* Private same-executable frontend. Its workspace broker retains the lease. */
int snag_ui_frontend_main(const char *descriptor);
json_t *snag_ui_frontend_state(const json_t *state);
snag_wake_fd snag_ui_input_wake(const struct snag_ui *);
/* Owned immutable context of the action most recently returned by poll. */
json_t *snag_ui_input_capture(const struct snag_ui *);
json_t *snag_ui_input_capture_forward(json_t *, const json_t *, const char *);
int snag_ui_prompt_frame(struct snag_ui *, const json_t *);
/* Transfer owner descriptors to the presentation thread before opening input. */
int snag_ui_session_start(struct snag_ui *, struct snag_session_process *);
#if SNAJPAGENT_VM
int snag_ui_session_direct(struct snag_ui *, struct snag_view_channel *);
#endif
int snag_ui_session_listen(struct snag_ui *, const struct snag_session *);
#if defined(__linux__) && SNAJPAGENT_VM
struct snag_wire_secrets;
json_t *snag_ui_irc_history_row(const struct snag_irc_event *, const json_t *, uint64_t,
    const struct snag_wire_secrets *, uint64_t deadline);
json_t *snag_ui_irc_history_read(struct snag_session *,
    const struct snag_irc_conversation_target *, const json_t *,
    const struct snag_wire_secrets *, uint64_t exclusive, uint64_t deadline);
#endif
int snag_ui_view_state(struct snag_ui *, const struct snag_session *);
int snag_ui_view_state_tail(struct snag_ui *, const struct snag_session *, const json_t *);
/* Close the one-way passive-read fence without waiting on presentation. */
void snag_ui_direct_tail_close(struct snag_ui *);
void snag_ui_direct_tail_revoke(struct snag_ui *);
void snag_ui_settings_revision(const struct snag_ui *, const struct snag_session *,
    char out[SNAG_SHA256_HEX_LEN + 1u]);
int snag_ui_settings_adopted(struct snag_ui *, const struct snag_session *);
int snag_ui_view_control_result(struct snag_ui *, const json_t *);
/* Recheck and permanently seal the current presentation attachment. Returns
 * one when sealed, zero on a preserved refusal and -1 on presentation failure. */
int snag_ui_prepare_shutdown(struct snag_ui *, uint64_t generation, const json_t *result);
json_t *snag_ui_goal_policy_state(const struct snag_view_goal_policy *);
int snag_ui_view_read_result(struct snag_ui *, const json_t *result);
size_t snag_ui_active_goal_count(const struct snag_session *);
int snag_ui_goal_pause_result(struct snag_ui *, const json_t *);
/* Serialize the exact-turn journal commit with semantic controller release.
 * Between acquire and release, the engine must not call the presentation thread. */
void snag_ui_managed_initial_pending(struct snag_ui *, bool pending);
int snag_ui_view_admission_acquire(struct snag_ui *, uint64_t generation);
void snag_ui_view_admission_release(struct snag_ui *);
bool snag_ui_update_draining(const struct snag_ui *);
uint64_t snag_ui_update_drain_generation(const struct snag_ui *);
bool snag_ui_update_admit(struct snag_ui *);
void snag_ui_update_admitted(struct snag_ui *);
bool snag_ui_update_drain_released(struct snag_ui *);
int snag_ui_fallback_daybreak(struct snag_ui *, const struct snag_session *,
    const char *turn, const char *response, const char *status, const char *program);
int snag_ui_view_result(struct snag_ui *, const char *id, const char *status,
                        uint64_t seq, const char *event);
int snag_ui_command_result(struct snag_ui *, const json_t *);
int snag_ui_command_report(struct snag_ui *, const json_t *, const char *error);
int snag_ui_session_control(struct snag_ui *, enum snag_session_message, const void *, size_t);
uint64_t snag_ui_session_pending(const struct snag_ui *);
/* Current frontend-bound native attachment identity; zero until source drain
 * and binding finish, while absent/suspended, or using a direct terminal.
 * Changes also identify exclusive-transfer lease loss. */
uint64_t snag_ui_session_attachment(const struct snag_ui *);
uint64_t snag_ui_session_releasing(const struct snag_ui *);
uint64_t snag_ui_session_failures(const struct snag_ui *);
int snag_ui_session_rebind(struct snag_ui *, uint64_t generation);
int snag_ui_session_ready(struct snag_ui *, uint64_t generation);
int snag_ui_update(struct snag_ui *ui, const char *program, const char *url);
int snag_ui_set_verbosity(struct snag_ui *ui, unsigned int level);
unsigned int snag_ui_verbosity(const struct snag_ui *ui);
enum snag_render_view snag_ui_view(const struct snag_ui *ui);
bool snag_ui_enabled(const struct snag_ui *ui, enum snag_presentation kind);
void snag_ui_free(struct snag_ui *ui);
int snag_ui_text(struct snag_ui *ui, enum snag_ui_operation op, const char *text);
int snag_ui_irc_private_text(struct snag_ui *, enum snag_ui_operation, const char *,
    const struct snag_irc_conversation_target *);
int snag_ui_capture_route(struct snag_ui *ui, const char *text);
uint32_t snag_ui_pause_remaining(struct snag_ui *ui);
int snag_ui_open(struct snag_ui *ui, char *error, size_t error_size);
int snag_ui_external(struct snag_ui *ui, bool begin, char *error, size_t error_size);
/* Resume the terminal input worker after external ownership; enqueue bytes
 * already received after the transfer's final EXIT before restarting it. */
int snag_ui_external_replay(struct snag_ui *ui, const unsigned char *tail, size_t length,
                            char *error, size_t error_size);
int snag_ui_hold(struct snag_ui *ui, bool active);
int snag_ui_prompt(struct snag_ui *ui, bool active, const char *label,
                    const char *const spinners[SNAG_TERM_SPINNER_COUNT],
                    uint32_t per_second, unsigned int states);
/* Non-NULL submitted renders a fresh immutable label without replacing the editor. */
int snag_ui_composer(struct snag_ui *ui, bool active, const char *format,
                    const char *const values[SNAG_PROMPT_HOUR], unsigned int mode,
                    const char *const spinners[SNAG_TERM_SPINNER_COUNT],
                    uint32_t per_second, unsigned int states, const char *submitted);
int snag_ui_validate_prompt(struct snag_ui *ui, const char *label,
                    const char *const spinners[SNAG_TERM_SPINNER_COUNT], uint32_t per_second);
int snag_ui_simple_prompt(struct snag_ui *ui);
bool snag_ui_leaving(const struct snag_ui *ui);
/* May be called by the workspace while it retains the UI's lifetime. */
void snag_ui_request_exit(struct snag_ui *);
bool snag_ui_interrupt_pending(const struct snag_ui *ui);
bool snag_ui_yield_pending(const struct snag_ui *ui);
int snag_ui_insert_draft(struct snag_ui *, const char *);
int snag_ui_audio(struct snag_ui *, const char *, bool);
/* Acknowledged live-capture label, with normal keyboard submission enabled. */
int snag_ui_voice(struct snag_ui *, const char *);
int snag_ui_caption(struct snag_ui *, unsigned int speaker, const char *);
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
/* Fixture injection into the keyboard action queue without replacing the draft.
 * A matching attachment is required; success acknowledges admission only. */
int snag_ui_input(struct snag_ui *, const char *, uint64_t attachment);
#endif
int snag_ui_poll(struct snag_ui *ui, int timeout_ms,
                 enum snag_term_action *action, char **text);
int snag_ui_poll_owner(struct snag_ui *, int timeout_ms, enum snag_term_action *, char **text);
int snag_ui_submitted(struct snag_ui *ui, const char *label, const char *text,
                       bool input);
int snag_ui_public(struct snag_ui *ui, const char *text, size_t len,
                   struct snag_buf *delivered);
int snag_ui_public_continue(struct snag_ui *ui, int fd);
int snag_ui_orientation(struct snag_ui *ui, const struct snag_session *session,
                         bool resumed);
int snag_ui_history(struct snag_ui *ui, struct snag_session *session, uint64_t count);
int snag_ui_attachment_history(struct snag_ui *, struct snag_session *, uint64_t turns);
int snag_ui_history_report(struct snag_ui *, struct snag_session *, uint64_t, struct snag_buf *,
    const struct snag_irc_conversation_target *);
/* Navigation of the owner's persisted prompts without opening a history writer. */
int snag_ui_history_read(struct snag_ui *, const char *dotdir, const char *session);
int snag_ui_history_open(struct snag_ui *ui, const char *dotdir, const char *session_dir);
int snag_ui_history_add(struct snag_ui *ui, const char *text);
bool snag_ui_history_warning(struct snag_ui *ui);
snag_wake_fd snag_ui_wake_fd(const struct snag_ui *ui);
/* Resume engine service without submitting input or requesting exit. */
void snag_ui_wake(const struct snag_ui *ui);
void snag_ui_signal(struct snag_ui *ui);

#endif
