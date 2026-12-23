/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_TERM_H
#define SNAJPAGENT_TERM_H
#include "wake.h"
#include "edit_history.h"

#include "base.h"
#include "history.h"
#include "irc.h"
#include "term_host.h"

#include <stdbool.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define SNAG_TERM_SPINNER_COUNT 3u
#define SNAG_TERM_SPINNER_SLOTS 2u
#define SNAG_TERM_SPINNER_MARKER_BASE 0xfdu
#define SNAG_TERM_SPINNER_BYTES 80u

struct snag_term_prompt {
    const char *source;
    const char *values[SNAG_PROMPT_FIELD_COUNT];
    char frames[SNAG_TERM_SPINNER_COUNT][SNAG_TERM_SPINNER_BYTES];
    bool active;
    uint32_t rate;
    unsigned int states, mode;
};

enum snag_term_spinner_id {
    SNAG_TERM_SPINNER_GOAL,
    SNAG_TERM_SPINNER_PROVIDER,
    SNAG_TERM_SPINNER_TOOL
};

struct snag_prompt_clock {
    bool captured;
    bool valid;
    int hour;
    int minute;
    int second;
};

struct snag_term_spinner {
    char value[SNAG_TERM_SPINNER_BYTES];
    unsigned char frame_offset[SNAG_TERM_SPINNER_BYTES];
    unsigned char frame_len[SNAG_TERM_SPINNER_BYTES];
    unsigned char inactive_len;
    unsigned char frame_count;
};

/* Prompt animation belongs to the session surface, independent of its output. */
struct snag_term_animation {
    char source[SNAG_TERM_LABEL_BYTES];
    struct snag_term_spinner frames[SNAG_TERM_SPINNER_COUNT];
    uint64_t epoch, tool_until;
    uint32_t rate, tool_delay_ms;
    unsigned int states;
};

enum snag_term_action {
    SNAG_TERM_NONE,
    SNAG_TERM_SUBMIT,
    SNAG_TERM_QUEUE,
    SNAG_TERM_VIEW,
    SNAG_TERM_CANCEL,
    SNAG_TERM_INTERRUPT,
    SNAG_TERM_EXIT,
    SNAG_TERM_DICTATE_DONE,
    SNAG_TERM_DICTATE_CANCEL,
    SNAG_TERM_UPLOAD,
    SNAG_TERM_REMOTE_READY,
    SNAG_TERM_CHECKPOINT,
    SNAG_TERM_EDITORS,
    SNAG_TERM_FEEDBACK,
    /* Owner actions admitted through the bound semantic controller. */
    SNAG_TERM_STEER_TURN,
    SNAG_TERM_CANCEL_TURN,
    SNAG_TERM_PAUSE_ACTIVE_GOALS, SNAG_TERM_SELECT_PRIMARY, SNAG_TERM_SUBMIT_DIRECT,
    SNAG_TERM_GOAL_REPLACE, SNAG_TERM_PREPARE_SHUTDOWN, SNAG_TERM_SNAPSHOT_READY,
    SNAG_TERM_GOAL_FIELD, SNAG_TERM_GOAL_POLICY, SNAG_TERM_GOAL_MUTATE, SNAG_TERM_RELEASE_UPDATE,
    SNAG_TERM_RELEASE_CONTEXT_RECOVERY,
    SNAG_TERM_QUEUE_READ, SNAG_TERM_QUEUE_MUTATE, SNAG_TERM_UPDATE_INTERRUPT
};

struct snag_term_command {
    const char *syntax;
    const char *description;
};

enum snag_term_feedback {
    SNAG_TERM_CHOICES, SNAG_TERM_CANCELLED, SNAG_TERM_ECHO, SNAG_TERM_LOCAL_FEEDBACK
};

struct snag_term {
    /* A thread-local rendering target for generated reports. */
    struct snag_buf *capture;
    int (*input_checkpoint)(void *);
    void *input_opaque;
    int (*feedback)(void *, enum snag_term_feedback, const char *label, const char *text);
    void *feedback_opaque;
    bool feedback_yield; /* Finish this input slice after an ordered feedback event. */
    int (*suspend)(void *);
    void *suspend_opaque;
    int output_fd[2];
    bool input_only, redraw_pending, cancel_pending, interrupt_pending, dictating;
    char audio_label[64];
    char caption[2][384]; /* Display-only recent text, never composer input. */
    struct snag_term_host host;
    struct snag_terminal_profile backend;
    struct snag_buf draft;
    struct snag_edit_history edits;
    struct snag_buf search_label;
    struct snag_buf search_query;
    struct snag_buf output_cell;
    struct snag_buf output_line;
    struct snag_buf painted_prompt;
    struct snag_buf completion_output;
    struct snag_buf paste_text;
    bool completion_armed;
    size_t painted_label_len;
    size_t painted_cursor_byte;
    size_t preferred_column;
    size_t viewport_row;
    unsigned int painted_columns;
    bool painted_color;
    size_t output_columns;
    size_t output_cell_width;
    char output_cell_style[64u];
    struct snag_history_snapshot history, history_next;
    struct snag_history_reader history_reader;
    struct snag_history_cursor history_start, history_end, history_scan;
    unsigned int history_pending; /* 1: Up, 2: Down, 3: search. */
    bool history_next_ready;
    char *history_draft;
    char *search_original;
    struct snag_irc_destinations *destinations;
    json_t *irc_names;
    json_t *skills_catalog;
    struct snag_irc_target destination;
    struct snag_irc_conversation_target conversation;
    bool conversation_tabs, conversation_labels, view_reverse;
    const struct snag_term_command *commands;
    size_t cursor;
    size_t command_count;
    size_t history_pos;
    size_t search_original_cursor;
    bool search_found;
    size_t rendered_rows;
    size_t rendered_cursor_row;
    size_t rendered_cursor_col;
    unsigned int columns;
    unsigned int rows;
    unsigned int output_depth;
    unsigned int output_newlines;
    unsigned int output_gap;
    unsigned int output_detour;
    bool defer_redraw;
    bool external;
    /* An insert was dropped because the draft is at SNAG_MAX_DIRECT_PROMPT. */
    bool draft_clamped;
    uint32_t typing_pause_ms;
    uint64_t last_input_ms;
    uint64_t input_revision;
    uint64_t ctrl_c_since_ms;
    unsigned int ctrl_c_count;
    unsigned char utf8_pending[4];
    size_t utf8_pending_len;
    unsigned char escape[32];
    size_t escape_len;
    unsigned char input[256];
    size_t input_pos;
    size_t input_len;
    size_t paste_end_match;
    /* The workspace lends its fully composed prompt for one input step. */
    const char *input_label;
    char label[SNAG_TERM_LABEL_BYTES];
    char destination_label[SNAG_TERM_LABEL_BYTES + 192u];
    struct snag_prompt_clock prompt_clock;
    struct snag_term_animation animation;
    bool opened;
    bool raw;
    bool paste;
    bool paste_overflow;
    bool bracketed_paste;
    bool prompt_wanted;
    /* A submitted action keeps the next prompt hidden until the engine
     * explicitly acknowledges that another action can be accepted. */
    bool submit_awaiting_activity;
    bool prompt_visible;
    bool active;
    bool capable, screen;
    bool controls_installed;
#ifndef _WIN32
    bool sigint_wake_bound;
#endif
    bool line_submission_echoed;
    bool typing_active;
    bool output_seen;
    bool output_ended_lf;
    bool color;
    bool chat;
    bool rendered_end_at_margin;
    bool rendered_cursor_pending_wrap;
    bool searching;
    bool search_failed;
    bool history_refresh_requested;
    bool input_backlog;
    bool local_backlog;
    bool blank_local; /* Normal composer; modal prompts own blank answers. */
};

void snag_term_init(struct snag_term *term);
/* Apply one input byte with the same editor used by terminal polling. The caller
 * initializes action/text and owns returned text. input_only suppresses painting. */
int snag_term_feed_byte(struct snag_term *, unsigned char, enum snag_term_action *, char **);
int snag_term_history_step(struct snag_term *);
/* A bracketed paste is one literal edit; CR becomes LF. Ctrl-C uses feed_byte. */
void snag_term_paste_begin(struct snag_term *);
int snag_term_paste_append(struct snag_term *, const void *, size_t);
int snag_term_paste_end(struct snag_term *);
/* Bind private nonblocking output before interactive input is opened. */
int snag_term_output_prepare(struct snag_term *term);
/* Forget physical coordinates at a native attachment barrier. No terminal
 * writes or input flush: draft, route and already admitted input are retained. */
void snag_term_rebind(struct snag_term *term);
int snag_term_attachment_modes(struct snag_term *term, bool enabled);
int snag_term_set_destinations(
    struct snag_term *term, const struct snag_irc_destinations *destinations);
int snag_term_select_destination(struct snag_term *term, uint32_t id);
void snag_term_destination_prefix(const struct snag_term *term, char *out, size_t size);
void snag_term_conversation_label(const struct snag_irc_destinations *, const char *endpoint,
    const char *target, bool model_chat, char *out, size_t size);
void snag_term_destination_route(
    const struct snag_term *term, const char *text, struct snag_irc_route *route);
void snag_term_capture_prompt_clock(struct snag_term *term, time_t seconds);
void snag_term_set_commands(
    struct snag_term *term, const struct snag_term_command *commands, size_t count);
int snag_term_open(struct snag_term *term, snag_wake_fd wake, char *error, size_t error_size);
bool snag_term_take_sigint(void);
#ifndef _WIN32
/* Finish a held-command boundary without leaving signals for the next editor. */
bool snag_term_take_sigints(void);
#endif
void snag_term_close(struct snag_term *term);
/* Emergency close: restore input immediately and skip terminal output that may
 * be blocked behind a full writer. */
void snag_term_abort(struct snag_term *term);
int snag_term_external_begin(struct snag_term *term, char *error, size_t error_size);
int snag_term_external_end(struct snag_term *term, char *error, size_t error_size);
/* Notify the presentation owner even when a native resize kept the same dimensions. */
void snag_term_notify_resize(void);
/* Optional content-free composer trace; empty unless SNAJPAGENT_TERM_TRACE names a path. */
void snag_term_trace(const struct snag_term *term, const char *event, const char *source);

int snag_term_set_prompt_template(struct snag_term *term, bool active, const char *label,
    const char *const spinners[SNAG_TERM_SPINNER_COUNT], uint32_t per_second, unsigned int states);
void snag_term_prompt_values(const struct snag_term_prompt *, const struct snag_term *,
    const struct snag_term *, const char *values[SNAG_PROMPT_FIELD_COUNT], char clock[3][12]);
int snag_term_configure_prompt(
    struct snag_term *, const struct snag_term_prompt *, const struct snag_term *context);
struct snag_term_prompt_row {
    size_t start, end, next, width;
    bool soft;
};

struct snag_term_composer_layout {
    size_t label, cursor_row, cursor_column, end_row, end_column;
};

/* Sanitized prompt/draft frame and hit mapping share standalone wrapping. */
int snag_term_composer_frame(const char *, const char *, size_t length, size_t cursor,
    unsigned int columns, struct snag_buf *, struct snag_term_composer_layout *);
int snag_term_composer_hit(const char *, const char *, size_t length, unsigned int columns,
    size_t frame_byte, size_t *source_byte);
/* Shared visible draft range; terminal_rows includes the session surface only. */
void snag_term_composer_viewport(
    size_t terminal_rows, size_t cursor_row, size_t end_row, size_t *top, size_t *rows);
struct snag_term_prompt_row snag_term_prompt_row(
    const struct snag_buf *, size_t, unsigned int columns);

/* Format a prompt without terminal I/O; shared by terminal and workspace views. */
int snag_term_animation_configure(struct snag_term_animation *, const char *,
    const char *const[SNAG_TERM_SPINNER_COUNT], uint32_t rate, unsigned int states);
int snag_term_animation_render(
    struct snag_term_animation *, uint64_t now, char label[SNAG_TERM_LABEL_BYTES]);
/* Zero means static; otherwise an absolute monotonic time for the next paint. */
uint64_t snag_term_animation_due(const struct snag_term_animation *, uint64_t now);
int snag_term_set_spinner_states(struct snag_term *term, unsigned int states);
int snag_term_hide(struct snag_term *term);
int snag_term_output_begin(struct snag_term *term);
int snag_term_output_end(struct snag_term *term);
int snag_term_poll(struct snag_term *term, int timeout_ms, snag_wake_fd wake_fd,
    enum snag_term_action *action, char **text);
int snag_term_history_set(
    struct snag_term *term, struct snag_history_snapshot *snapshot, bool refresh);
int snag_term_restore_draft(struct snag_term *term, const char *text);
int snag_term_swap_draft(struct snag_term *, struct snag_buf *, size_t *,
    struct snag_edit_history *);
int snag_term_insert_draft(struct snag_term *, const char *);
int snag_term_audio(struct snag_term *, const char *, bool);
int snag_term_caption(struct snag_term *, unsigned int speaker, const char *);
void snag_term_set_typing_pause(struct snag_term *term, uint32_t pause_ms);
void snag_term_set_color(struct snag_term *term, bool enabled);
uint32_t snag_term_typing_pause_remaining(const struct snag_term *term, uint64_t now_ms);
int snag_term_note_output(struct snag_term *term, const char *text, size_t len, const char *style);
unsigned int snag_term_prompt_separation(const struct snag_term *);
unsigned int snag_term_columns(const struct snag_term *term);
size_t snag_term_text_width(const char *text, size_t len);
bool snag_term_consume_echoed_submission(struct snag_term *term, const char *label);
int snag_term_write_safe(int fd, const char *text, size_t len);
int snag_term_append_safe_column(struct snag_buf *, const char *, size_t, size_t);
int snag_term_append_safe(struct snag_buf *out, const char *text, size_t len);
int snag_term_append_wrapped(struct snag_buf *, const char *, size_t, unsigned int);
int snag_term_write(int fd, const void *text, size_t len);

#endif
