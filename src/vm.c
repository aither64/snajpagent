/* SPDX-License-Identifier: GPL-2.0-only */
#include "vm.h"
#include "app.h"
#include "clipboard_transfer.h"
#include "config.h"
#include "irc.h"
#include "irc_address.h"
#include "json.h"
#include "render.h"
#include "secret.h"
#include "session_client.h"
#include "snajpagent.h"
#include "term_host.h"
#include "tmux.h"
#include "ui.h"
#include "unicode.h"
#include "vm_connection.h"
#include "vm_editor.h"
#include "vm_grid.h"
#include "vm_input.h"
#include "vm_layout.h"
#include "vm_reader.h"
#include "vm_report.h"
#include "vm_source.h"
#include "vm_text.h"
#include "vm_terminal.h"
#include "vm_workspace.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#endif

#if SNAJPAGENT_VM
enum view_kind { VIEW_SESSIONS, VIEW_WORKSPACES, VIEW_HELP, VIEW_TRANSCRIPT,
    VIEW_REPORT, VIEW_REPORTS, VIEW_BUFFERS };
enum history_load { LOAD_NONE, LOAD_FIRST, LOAD_LAST, LOAD_PREVIOUS, LOAD_NEXT,
    LOAD_KEEP, LOAD_ANCHOR, LOAD_REFRESH, LOAD_POLL, LOAD_KEEP_NEXT, LOAD_KEEP_PREVIOUS };
static const char *const view_names[] = {"sessions", "workspaces", "help", "transcript",
    "report", "reports", "buffers"};
static const char *const help_rows[] = {
    "j/k or arrows: select    gg/G: first/last    Ctrl-D/U: half page",
    "/: filter picker or search text    ?: backward search    n/N: repeat/reverse",
    ":set ignorecase/noignorecase    Ctrl-C: cancel search    R: refresh",
    ":sessions    :workspaces    :help    o: open selected history",
    ":history SESSION_ID    :verbosity 0..6    R: refresh current history",
    "History: h/l w/b/e 0/^/$, j/k logical lines, gj/gk wrapped rows; counted gg/G: line",
    "v/V/Ctrl-V: character/line/block selection    y: yank    p/P: paste into composer",
    "yy or y + motion: copy    Esc: cancel selection    Ctrl-C: cancel copy",
    "Mouse: click an attached pane to INSERT; drag text to select; wheel hovered window",
    "Drag separators to resize. Read-only history/report clicks place the source cursor.",
    ":set mouse/nomouse: enable/disable terminal mouse reporting",
    ":split [BUFFER] or :sp    :vsplit [BUFFER] or :vsp    :close    :q    :qa",
    ":buffers: conversations    :buffer ADDRESS/ID    :bn/:bp: cycle",
    "/query NICK opens your chat; model conversations are available for viewing",
    "Ctrl-W s/v: split    Ctrl-W w/h/j/k/l: focus    Ctrl-W =: equalize",
    "Ctrl-W +/-: height    Ctrl-W >/<: width    Ctrl-W q: close",
    ":workspace    :workspace name NAME    :workspace save",
    "Workspace names accept quoted text. :q / :q! / :close close the focused window.",
    "Enter/:session [ID]: resume owner    :new [NAME]: create owner",
    ":qa / :x / :wq / :workspace detach: save and detach workspace; sessions continue",
    ":w: save workspace    :qa!: stop workspace sessions and exit",
    ":session quit[!]: stop session    :sessions quit[!]: stop all controlled sessions",
    ":session detach (or :detach): detach the focused session; workspace stays open",
    "NORMAL: navigate/edit    INSERT: type into pane    COMMAND-LINE (Ex): : commands",
    "COMMAND-LINE: Tab/Shift-Tab complete commands and options; Enter executes",
    ":attach [ID]: control a running owner    o/:history SESSION: read-only",
    ":classic [SESSION]: use its full terminal; /s d returns to this workspace",
    "i/a/I/A: edit prompt    Esc: NORMAL    Enter: submit    Ctrl-J: newline",
    "INSERT Tab: complete /commands or @nicknames; queue an active draft",
    "INSERT Ctrl-P/Ctrl-N: prompt history    Ctrl-R: reverse search",
    "Composer: h/j/k/l w/b/e 0/^/$ gg/G; counts multiply (2d3w deletes six words).",
    "gj/gk: wrapped rows    H/M/L: visible rows    zz: center    Ctrl-U/D/B/F: pages",
    "i/a/I/A/o/O: INSERT    d/c/y + motion, dd/cc/yy, x, p/P    u/Ctrl-R: undo/redo",
    ":detach: preserve owner    :session quit: stop owner    :recover: recover submission",
    "Draft conflict: :draft local keeps this copy; :draft owner uses the owner's copy.",
    ":reports: command output list    :report [ID]: reopen output    :history: return to session",
    "Reports: gg/G, j/k, pages and splits. :close closes the report window.",
    "Workspace selection restores its layout. Bracketed paste never runs commands."
};

struct vm_window {
    uint64_t id, launch;
    enum view_kind kind;
    size_t selected, top, composer_top, history_rows, composer_row, composer_rows;
    bool center_composer;
    struct snag_buf prompt;
    struct snag_prompt_clock prompt_clock;
    struct snag_term_animation animation;
    struct snag_vm_selection visual;
    struct snag_vm_cursor visual_tail;
    struct snag_vm_editor navigation;
    size_t visual_column, visual_width;
    bool yank_motion, yank_after_load;
    char selected_id[SNAG_ID_HEX_LEN + 1u];
    char *filter;
    struct snag_vm_rectangle rectangle;
    struct snag_vm_document *document;
    json_t *report, *route;
    bool report_catalog, report_open_pending;
    char report_selector[SNAG_ID_HEX_LEN + 1u];
    char session_id[SNAG_ID_HEX_LEN + 1u], anchor_key[160];
    uint64_t anchor_seq;
    size_t anchor_byte;
    bool anchor_heading, anchor_source, incomplete, best_effort, follow, source_failed;
    uint64_t follow_at;
    unsigned int verbosity;
    bool verbosity_set;
    enum history_load load;
    bool native;
    size_t native_offset, native_anchor, native_cursor, native_width;
    bool native_select;
    struct snag_vm_cursor begin, end, tail;
};

struct vm_launch {
    struct vm_launch *next;
    struct snag_session_packet packet;
    int fd;
    uint64_t child, token;
    char session[SNAG_ID_HEX_LEN + 1u];
    struct snag_app_direct *direct;
    struct snag_view_channel channel;
    bool ready;
};

struct vm_native {
    struct vm_native *next;
    struct snag_vm_terminal *terminal;
    struct snag_buf pending_input;
    json_t *selection, *pending_actions;
    bool recover_input, pending_paste, authoritative, ready, unrouted;
    uint64_t window, serial, acknowledged, revision, state_revision, feedback_sequence;
    uint64_t audio_sent, audio_ready, audio_forwarded, audio_generation;
    char frontend_id[SNAG_ID_HEX_LEN + 1u], audio_instance[SNAG_ID_HEX_LEN + 1u];
    struct snag_view_channel channel;
    char session[SNAG_ID_HEX_LEN + 1u];
    enum { NATIVE_TERMINAL, NATIVE_RECONCILE, NATIVE_READY } phase;
};

struct vm_pending_input {
    struct vm_pending_input *next;
    struct snag_vm_input_event event;
    size_t charge;
    unsigned char text[];
};

struct vm_motion_origin {
    struct snag_vm_document *document;
    struct snag_vm_anchor anchor;
    uint64_t window;
    size_t selected, top;
    struct snag_vm_cursor begin, end, tail;
    bool follow, incomplete, best_effort;
};

struct vm_clipboard {
    struct snag_clipboard *source;
    struct snag_clipboard_send *send;
    struct snag_clipboard_osc osc;
    struct snag_terminal_profile profile;
    char client[SNAG_TERMINAL_NAME_BYTES];
    int output, pending_fd;
    struct snag_buf pending_text;
    uint64_t pending_length, shown_bytes;
    unsigned char packet[SNAG_SCREEN_TITLE_MAX + 4u * ((SNAG_SCREEN_TITLE_MAX + 127u) / 128u)];
    size_t packet_at, packet_length;
    bool pending, local, canceling, settling;
};

struct vm_read {
    struct snag_vm_reader *reader;
    uint64_t generation, window;
    enum history_load load;
};

struct vm {
    struct snag_store store;
    struct snag_config config;
    struct snag_secret_set secrets;
    struct snag_vm_workspace *workspace, *switch_workspace;
    struct vm_read page, scan;
    struct snag_vm_connection *connections;
    struct vm_launch *launches;
    struct vm_native *native;
    char *program;
    const char *start_session;
    uint64_t next_launch;
    struct snag_vm_layout *layout;
    struct vm_window *windows;
    size_t count, focus;
    uint64_t next_window, stored_limit, save_at, prompt_due;
    json_t *sessions, *workspaces, *buffers;
    struct snag_term_host terminal;
    struct snag_vm_grid grid;
    struct snag_vm_input input;
#ifndef _WIN32
    struct pollfd *pollfds;
    size_t pollfd_capacity;
#endif
    struct snag_buf command, paste;
    struct snag_vm_register reg;
    struct vm_clipboard clipboard;
    struct snag_session_typeahead classic;
    size_t command_cursor;
    char *completion_prefix;
    size_t completion_index;
    char mode, prefix;
    char *search_query;
    const char *search_finish;
    bool searching, copying, navigating, motion_loading, input_drained, reading_input;
    bool search_reverse, search_command, ignorecase;
    struct vm_motion_origin motion_origin;
    struct vm_pending_input *pending_input, *pending_input_tail;
    size_t pending_input_bytes;
    char message[512];
    int output;
    bool dirty, save_dirty, buffers_dirty, meaningful, quit, suspend, entering, paste_failed;
    bool composer, insert, quit_all, detach_exit, detach_suspend, command_failed;
    bool classic_pending, classic_ready, classic_uncertain;
    bool mouse, mouse_reported, mouse_down, mouse_select, mouse_follow, unfocused;
    uint64_t mouse_window;
    struct snag_vm_separator mouse_separator;
    uint64_t quit_window;
    size_t cursor_row, cursor_column;
};

static volatile sig_atomic_t stopped, resized;

static json_t *selected_row(struct vm *, const struct vm_window *);
static int buffer_catalog(struct vm *);
static bool matches(const struct vm_window *, const json_t *);
static int clipboard_step(struct vm *);
static int emit(void *, const void *, size_t);
static void clipboard_settle(struct vm *);
static int native_broker_step(struct vm *, struct vm_native *);
static void native_reconcile_step(struct vm *);
static bool attach(struct vm *, const char *);
static int draw(struct vm *);

static struct snag_vm_terminal *
native_for(struct vm *vm, const struct vm_window *window)
{
    if (!window->native) return NULL;
    for (struct vm_native *native = vm->native; native; native = native->next)
        if (native->window == window->id && !strcmp(native->session, window->session_id))
            return native->terminal;
    return NULL;
}

static void
native_free(struct vm_native *native)
{
    json_decref(native->selection);
    json_decref(native->pending_actions);
    snag_view_channel_close(&native->channel);
    snag_vm_terminal_free(native->terminal);
    snag_buf_free(&native->pending_input);
    free(native);
}

static void
native_unused(struct vm *vm)
{
    struct vm_native **link = &vm->native;
    while (*link) {
        struct vm_native *native = *link;
        bool used = false;
        for (size_t i = 0u; i < vm->count; ++i)
            if (vm->windows[i].native && vm->windows[i].id == native->window &&
                !strcmp(vm->windows[i].session_id, native->session))
                used = true;
        if (used || native->pending_input.len || json_array_size(native->pending_actions)) {
            link = &native->next;
            continue;
        }
        *link = native->next;
        native_free(native);
    }
}

static void
stop_signal(int number)
{
    stopped = number;
}

static void
resize_signal(int number)
{
    (void)number;
    resized = 1;
}

static void
notice(struct vm *vm, const char *text)
{
    (void)snprintf(vm->message, sizeof(vm->message), "%s", text);
    vm->dirty = true;
}

static void
command_error(struct vm *vm, const char *text)
{
    vm->command_failed = true;
    notice(vm, text);
}

static void
changed(struct vm *vm)
{
    vm->dirty = vm->save_dirty = vm->meaningful = true;
    if (!vm->save_at) vm->save_at = snag_monotonic_ms() + 1000u;
}

static struct snag_vm_connection *
connection_for(struct vm *vm, const char *session, bool create)
{
    if (!*session) return NULL;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if (!strcmp(c->session, session)) {
            c->dotdir = vm->store.root_path;
            return c;
        }
    }
    if (!create) return NULL;
    struct snag_vm_connection *c = snag_vm_connection_new(session);
    if (c) {
        c->dotdir = vm->store.root_path;
        c->next = vm->connections;
        vm->connections = c;
    }
    return c;
}

static struct snag_vm_connection *
focused_connection(struct vm *vm)
{
    return connection_for(vm, vm->windows[vm->focus].session_id, false);
}

static struct snag_vm_buffer *
window_buffer(struct vm *vm, const struct vm_window *window)
{
    return snag_vm_buffer_get(connection_for(vm, window->session_id, false), window->route, false);
}

static struct snag_vm_buffer *
focused_buffer(struct vm *vm)
{
    return window_buffer(vm, &vm->windows[vm->focus]);
}

static struct snag_vm_buffer *
submission_source(struct vm *vm, struct snag_vm_buffer *buffer)
{
    if (!buffer->origin) return buffer;
    struct snag_vm_connection *c = connection_for(vm,
        snag_json_string(buffer->origin, "session"), false);
    return snag_vm_buffer_get(c, json_object_get(buffer->origin, "route"), false);
}

static struct snag_vm_buffer *
submission_from(struct vm *vm, struct snag_vm_buffer *source)
{
    if (!source) return NULL;
    if (source->pending) return source;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        for (struct snag_vm_buffer *b = c->buffers; b; b = b->next)
            if (b->pending && b->origin && submission_source(vm, b) == source) return b;
    return NULL;
}

static bool
connection_visible(const struct vm *vm, const struct snag_vm_connection *c)
{
    for (size_t i = 0u; i < vm->count; ++i)
        if (vm->windows[i].kind == VIEW_BUFFERS ||
            !strcmp(vm->windows[i].session_id, c->session)) return true;
    return false;
}

static void
detach_unused(struct vm *vm)
{
    native_unused(vm);
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if (c->direct || connection_visible(vm, c)) continue;
        c->control = false;
        if (!c->detaching) snag_vm_connection_detach(c);
    }
}

static struct vm_launch *
direct_session(struct vm *vm)
{
    for (struct vm_launch *job = vm->launches; job; job = job->next)
        if (job->direct) return job;
    return NULL;
}

static void
windows_free(struct vm_window *windows, size_t count)
{
    for (size_t i = 0u; i < count; ++i) {
        snag_buf_free(&windows[i].prompt);
        free(windows[i].filter);
        json_decref(windows[i].report);
        json_decref(windows[i].route);
        snag_vm_document_free(windows[i].document);
    }
    free(windows);
}

static bool
document_view(const struct vm_window *window)
{
    return window->kind == VIEW_TRANSCRIPT || window->kind == VIEW_REPORT;
}

static void
remember_anchor(struct vm_window *window)
{
    struct snag_vm_document_row row;
    if (snag_vm_document_row(window->document, window->selected, &row) < 0) return;
    const json_t *block = snag_vm_document_block(window->document, row.block);
    (void)snprintf(window->anchor_key, sizeof(window->anchor_key), "%s",
        snag_json_string(block, "key"));
    window->anchor_seq = (uint64_t)json_integer_value(json_object_get(block, "seq"));
    window->anchor_byte = snag_vm_document_source(window->document, &row, row.begin);
    window->anchor_heading = row.heading;
    window->anchor_source = true;
}

static size_t
locate_anchor(struct vm_window *window)
{
    if (!window->anchor_source && !window->anchor_heading) {
        for (size_t i = 0u;; ++i) {
            const json_t *block = snag_vm_document_block(window->document, i);
            if (!block) break;
            if (strcmp(snag_json_string(block, "key"), window->anchor_key)) continue;
            window->anchor_byte = snag_vm_source_unformatted(block, window->anchor_byte);
            window->anchor_source = true;
            break;
        }
    }
    return (window->anchor_source ? snag_vm_document_locate_source :
        snag_vm_document_locate)(window->document, window->anchor_key,
            window->anchor_seq, window->anchor_byte, window->anchor_heading);
}

static bool
keeps_anchor(enum history_load load)
{
    return load == LOAD_KEEP || load == LOAD_ANCHOR || load == LOAD_REFRESH ||
        load == LOAD_KEEP_NEXT || load == LOAD_KEEP_PREVIOUS;
}

static void
clear_pending_input(struct vm *vm)
{
    while (vm->pending_input) {
        struct vm_pending_input *next = vm->pending_input->next;
        free(vm->pending_input);
        vm->pending_input = next;
    }
    vm->pending_input_tail = NULL;
    vm->pending_input_bytes = 0u;
}

static void
restore_motion(struct vm *vm, bool restore)
{
    struct vm_motion_origin *origin = &vm->motion_origin;
    for (size_t i = 0u; restore && origin->document && i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[i];
        if (window->id != origin->window) continue;
        snag_vm_document_free(window->document);
        window->document = origin->document;
        origin->document = NULL;
        memcpy(window->anchor_key, origin->anchor.key, sizeof(window->anchor_key));
        window->anchor_seq = origin->anchor.seq;
        window->anchor_byte = origin->anchor.byte;
        window->anchor_heading = origin->anchor.heading;
        window->anchor_source = true;
        window->selected = origin->selected;
        window->top = origin->top;
        window->begin = origin->begin;
        window->end = origin->end;
        window->tail = origin->tail;
        window->follow = origin->follow;
        window->incomplete = origin->incomplete;
        window->best_effort = origin->best_effort;
        window->load = LOAD_NONE;
        window->yank_motion = window->yank_after_load = false;
    }
    snag_vm_document_free(origin->document);
    memset(origin, 0, sizeof(*origin));
    vm->motion_loading = false;
    vm->search_finish = NULL;
}

static void
cancel_read(struct vm_read *read)
{
    snag_vm_reader_cancel(read->reader);
    read->generation = read->window = 0u;
    read->load = LOAD_NONE;
}

static void
cancel_search(struct vm *vm)
{
    if (!vm->searching && !vm->copying && !vm->navigating && !vm->motion_loading) return;
    cancel_read(&vm->scan);
    if (vm->motion_loading && vm->page.window == vm->motion_origin.window)
        cancel_read(&vm->page);
    notice(vm, vm->copying ? "Copy canceled; register preserved" :
        vm->navigating || vm->motion_loading ? "Navigation canceled" : "Search canceled");
    restore_motion(vm, true);
    clear_pending_input(vm);
    vm->searching = vm->copying = vm->navigating = false;
}

static void
queue_history(struct vm *vm, struct vm_window *window, enum history_load load)
{
    if (window->native) return;
    if (load == LOAD_KEEP && (window->load || window->source_failed)) return;
    if (load != LOAD_POLL && load != LOAD_KEEP &&
        !(vm->motion_loading && vm->motion_origin.window == window->id))
        cancel_search(vm);
    if (load == LOAD_FIRST || load == LOAD_LAST || load == LOAD_REFRESH) {
        if (window->source_failed) notice(vm, "Loading retained history");
        window->source_failed = false;
    }
    if ((load == LOAD_KEEP || load == LOAD_REFRESH) && !window->anchor_key[0]) {
        remember_anchor(window);
    }
    window->load = load;
    vm->dirty = true;
}

/* Captured actions not yet sent to an owner become reviewable unsent text on
 * restart. Reusing private-input recovery prevents automatic command replay. */
static int
native_pending_text(const struct vm_native *native, struct snag_buf *text)
{
    for (size_t i = 0u; i < json_array_size(native->pending_actions); ++i) {
        const json_t *message = json_array_get(native->pending_actions, i);
        const json_t *value = json_object_get(message, "text");
        const char *bytes = json_string_value(value);
        if (!bytes || snag_buf_append(text, bytes, json_string_length(value)) < 0) return -1;
        uint64_t action;
        if (snag_json_integer_u64(message, "action", &action) < 0) return -1;
        if ((action == SNAG_TERM_SUBMIT || action == SNAG_TERM_QUEUE) &&
            snag_buf_putc(text, '\r') < 0) return -1;
    }
    return snag_buf_append(text, native->pending_input.data, native->pending_input.len);
}

static json_t *
state_snapshot(const struct vm *vm)
{
    json_t *windows = json_array();
    if (!windows) return NULL;
    for (size_t i = 0u; i < vm->count; ++i) {
        const struct vm_window *window = &vm->windows[i];
        json_t *row = json_pack("{s:I,s:s,s:s,s:I,s:I,s:s}", "id", (json_int_t)window->id,
            "kind", view_names[window->kind], "selected", window->selected_id,
            "top", (json_int_t)window->top, "row", (json_int_t)window->selected,
            "filter", window->filter ? window->filter : "");
        if (row && json_object_set_new(row, "native", json_boolean(window->native)) < 0) {
            json_decref(row);
            row = NULL;
        }
        if (row && window->kind == VIEW_TRANSCRIPT) {
            json_t *history = json_pack("{s:s,s:s,s:I,s:I,s:b,s:i,s:b,s:b,s:O}",
                "session", window->session_id, "key", window->anchor_key,
                "seq", (json_int_t)window->anchor_seq, "byte", (json_int_t)window->anchor_byte,
                "heading", window->anchor_heading, "verbosity", (int)window->verbosity,
                "follow", window->follow, "source", window->anchor_source,
                "route", window->route ? window->route : json_null());
            if (!history || json_object_set_new(row, "history", history) < 0) {
                json_decref(row);
                row = NULL;
            }
        }
        if (row && (window->kind == VIEW_REPORT || window->kind == VIEW_REPORTS)) {
            if (json_object_set_new(row, "session", json_string(window->session_id)) < 0 ||
                (window->kind == VIEW_REPORT &&
                 (json_object_set(row, "report", window->report) < 0 ||
                  json_object_set_new(row, "byte", json_integer(
                    (json_int_t)window->anchor_byte)) < 0 ||
                  json_object_set_new(row, "source", json_boolean(window->anchor_source)) < 0))) {
                json_decref(row);
                row = NULL;
            }
        }
        if (!row || json_array_append_new(windows, row) < 0) {
            json_decref(windows);
            return NULL;
        }
    }
    json_t *layout = snag_vm_layout_json(vm->layout);
    if (!layout) {
        json_decref(windows);
        return NULL;
    }
    json_t *buffers = snag_vm_connections_json(vm->connections);
    if (!buffers) {
        json_decref(layout);
        json_decref(windows);
        return NULL;
    }
    json_t *result = json_pack("{s:i,s:I,s:o,s:o,s:o}", "v", 16,
        "focus", (json_int_t)vm->windows[vm->focus].id, "layout", layout,
        "windows", windows, "buffers", buffers);
    json_t *classic = json_null();
    if (result && vm->classic.bytes.len) {
        struct snag_buf encoded = {.max = SNAG_MAX_DIRECT_PROMPT * 2u};
        classic = snag_base64_append(&encoded, vm->classic.bytes.data, vm->classic.bytes.len) < 0 ?
            NULL : json_pack("{s:s,s:o}", "session", vm->classic.session,
                "input", json_stringn((const char *)encoded.data, encoded.len));
        snag_buf_free(&encoded);
    }
    if (!classic || json_object_set_new(result, "classic", classic) < 0) {
        json_decref(result);
        return NULL;
    }
    json_t *input = json_array();
    if (!input) { json_decref(result); return NULL; }
    for (const struct vm_native *native = vm->native; native; native = native->next) {
        if (!native->pending_input.len && !json_array_size(native->pending_actions)) continue;
        struct snag_buf encoded = {.max = SIZE_MAX};
        struct snag_buf held = {.max = SIZE_MAX};
        const struct snag_buf *bytes = &native->pending_input;
        int rc = 0;
        if (json_array_size(native->pending_actions)) {
            rc = native_pending_text(native, &held);
            bytes = &held;
        }
        if (!rc && !bytes->len) {
            snag_buf_free(&held);
            continue;
        }
        json_t *row = rc < 0 || snag_base64_append(&encoded, bytes->data,
            bytes->len) < 0 ? NULL : json_pack("{s:s,s:I,s:o}",
                "session", native->session, "window", (json_int_t)native->window, "input",
                json_stringn((const char *)encoded.data, encoded.len));
        snag_buf_free(&held);
        snag_buf_free(&encoded);
        if (!row || json_array_append_new(input, row) < 0) {
            json_decref(input);
            json_decref(result);
            return NULL;
        }
    }
    if (json_array_size(input)) {
        if (json_object_set_new(result, "native_input", input) < 0) {
            json_decref(result);
            return NULL;
        }
    } else json_decref(input);
    return result;
}

static int
state_restore(struct vm *vm, const json_t *state, char *error, size_t size)
{
    struct snag_vm_layout *layout = NULL;
    struct vm_window *windows = NULL;
    struct snag_vm_connection *connections = NULL;
    struct vm_native *native_input = NULL;
    struct snag_session_typeahead classic = {.bytes.max = SNAG_MAX_DIRECT_PROMPT};
    uint64_t focus_id = 0u, next = 0u;
    json_int_t version = json_integer_value(json_object_get(state, "v"));
    size_t count = json_array_size(json_object_get(state, "windows")), focus = SIZE_MAX;
    const json_t *saved_input = json_object_get(state, "native_input");
    if (!snag_json_exact_keys(state, saved_input && version >= 15 ?
        "v focus layout windows buffers classic native_input" :
        version >= 5 ? "v focus layout windows buffers classic" :
        version >= 3 ? "v focus layout windows buffers" :
        "v focus layout windows") || (version < 1 || version > 16) || !count ||
        (version >= 3 &&
         snag_vm_connections_load(json_object_get(state, "buffers"), &connections) < 0) ||
        snag_json_integer_u64(state, "focus", &focus_id) < 0 ||
        !(layout = snag_vm_layout_load(json_object_get(state, "layout"), error, size)) ||
        snag_vm_layout_count(layout) != count || count > SIZE_MAX / sizeof(*windows) ||
        !(windows = calloc(count, sizeof(*windows)))) goto invalid;
    const json_t *saved_classic = json_object_get(state, "classic");
    if (version >= 5 && !json_is_null(saved_classic)) {
        const char *session = snag_json_bounded_string(json_object_get(saved_classic, "session"),
            SNAG_ID_HEX_LEN);
        const char *input = snag_json_bounded_string(json_object_get(saved_classic, "input"),
            SNAG_MAX_DIRECT_PROMPT * 2u);
        if (!snag_json_exact_keys(saved_classic, "session input") ||
            !session || !snag_hex_is_lower(session, SNAG_ID_HEX_LEN) || !input ||
            snag_base64_decode(&classic.bytes, input) < 0 || !classic.bytes.len) goto invalid;
        memcpy(classic.session, session, sizeof(classic.session));
    }
    for (size_t i = 0u; i < count; ++i) {
        json_t *row = json_array_get(json_object_get(state, "windows"), i);
        const char *kind = snag_json_string(row, "kind");
        const char *selected = snag_json_string(row, "selected");
        const char *filter = snag_json_string(row, "filter");
        uint64_t top, selected_row;
        struct vm_window *window = &windows[i];
        bool history = kind && !strcmp(kind, "transcript") && version >= 2;
        bool report = kind && !strcmp(kind, "report") && version >= 6;
        bool reports = kind && !strcmp(kind, "reports") && version >= 6;
        const char *fields = report && version >= 7 ?
            "id kind selected top row filter session report byte source" : report ?
            "id kind selected top row filter session report byte" :
            reports ? "id kind selected top row filter session" :
            history ? "id kind selected top row filter history" :
            "id kind selected top row filter";
        char keys[128];
        (void)snprintf(keys, sizeof(keys), "%s%s", fields, version >= 15 ? " native" : "");
        if (!snag_json_exact_keys(row, keys) ||
            (version >= 15 && (!json_is_boolean(json_object_get(row, "native")) ||
                (json_is_true(json_object_get(row, "native")) && !history))) ||
            snag_json_integer_u64(row, "id", &window->id) < 0 ||
            !snag_vm_layout_contains(layout, window->id) || !kind || !selected || !filter ||
            strlen(filter) != json_string_length(json_object_get(row, "filter")) ||
            strlen(selected) != json_string_length(json_object_get(row, "selected")) ||
            (*selected && (strlen(selected) != SNAG_ID_HEX_LEN ||
                          !snag_hex_is_lower(selected, SNAG_ID_HEX_LEN))) ||
            snag_json_integer_u64(row, "top", &top) < 0 || top > SIZE_MAX ||
            snag_json_integer_u64(row, "row", &selected_row) < 0 || selected_row > SIZE_MAX)
            goto invalid;
        for (size_t j = 0u; j < i; ++j) if (windows[j].id == window->id) goto invalid;
        size_t k = 0u;
        while (k < sizeof(view_names) / sizeof(view_names[0]) && strcmp(kind, view_names[k])) ++k;
        if (k == sizeof(view_names) / sizeof(view_names[0]) ||
            (k == VIEW_TRANSCRIPT && !history) || (k == VIEW_REPORT && !report) ||
            (k == VIEW_REPORTS && !reports)) goto invalid;
        window->kind = (enum view_kind)k;
        window->top = (size_t)top;
        window->selected = (size_t)selected_row;
        memcpy(window->selected_id, selected, strlen(selected) + 1u);
        window->filter = snag_strdup_checked(filter, SNAG_MAX_DIRECT_PROMPT);
        if (!window->filter) goto invalid;
        if (history) {
            const json_t *saved = json_object_get(row, "history");
            const char *sid = snag_json_string(saved, "session");
            const char *key = snag_json_string(saved, "key");
            uint64_t byte, level;
            bool following = json_object_get(saved, "follow") != NULL;
            if (!snag_json_exact_keys(saved, version >= 8 ?
                "session key seq byte heading verbosity follow source route" : version >= 7 ?
                "session key seq byte heading verbosity follow source" : following ?
                "session key seq byte heading verbosity follow" :
                "session key seq byte heading verbosity") ||
                (following && !json_is_boolean(json_object_get(saved, "follow"))) ||
                (version >= 7 && !json_is_boolean(json_object_get(saved, "source"))) ||
                !sid || strlen(sid) != SNAG_ID_HEX_LEN ||
                json_string_length(json_object_get(saved, "session")) != SNAG_ID_HEX_LEN ||
                !snag_hex_is_lower(sid, SNAG_ID_HEX_LEN) ||
                !key || strlen(key) >= sizeof(window->anchor_key) ||
                strlen(key) != json_string_length(json_object_get(saved, "key")) ||
                snag_json_integer_u64(saved, "seq", &window->anchor_seq) < 0 ||
                window->anchor_seq >= INT64_MAX ||
                snag_json_integer_u64(saved, "byte", &byte) < 0 || byte > SIZE_MAX ||
                snag_json_integer_u64(saved, "verbosity", &level) < 0 ||
                level > SNAG_VERBOSITY_MAX ||
                !json_is_boolean(json_object_get(saved, "heading"))) goto invalid;
            memcpy(window->session_id, sid, sizeof(window->session_id));
            memcpy(window->anchor_key, key, strlen(key) + 1u);
            window->anchor_byte = (size_t)byte;
            window->anchor_heading = json_is_true(json_object_get(saved, "heading"));
            window->anchor_source = json_is_true(json_object_get(saved, "source"));
            window->verbosity = (unsigned int)level;
            window->verbosity_set = true;
            window->follow = json_is_true(json_object_get(saved, "follow"));
            window->native = json_is_true(json_object_get(row, "native"));
            json_t *route = json_object_get(saved, "route");
            if (version >= 8 && !json_is_null(route)) {
                struct snag_irc_conversation_target target;
                if (snag_irc_conversation_read(route, &target) < 0) goto invalid;
                window->route = json_incref(route);
            }
            window->load = !window->follow && window->anchor_seq ? LOAD_ANCHOR : LOAD_LAST;
        }
        if (report || reports) {
            const char *sid = snag_json_bounded_string(json_object_get(row, "session"),
                SNAG_ID_HEX_LEN);
            if (!sid || strlen(sid) != SNAG_ID_HEX_LEN ||
                !snag_hex_is_lower(sid, SNAG_ID_HEX_LEN)) goto invalid;
            memcpy(window->session_id, sid, sizeof(window->session_id));
            window->report_catalog = reports;
            if (report) {
                uint64_t byte;
                json_t *value = json_object_get(row, "report");
                if (!snag_vm_report_valid(value) ||
                    snag_json_integer_u64(row, "byte", &byte) < 0 || byte > SIZE_MAX ||
                    (version >= 7 && !json_is_boolean(json_object_get(row, "source")))) {
                    goto invalid;
                }
                window->report = json_incref(value);
                window->anchor_byte = (size_t)byte;
                window->anchor_source = json_is_true(json_object_get(row, "source"));
                memcpy(window->anchor_key, snag_json_string(value, "id"), SNAG_ID_HEX_LEN + 1u);
                window->load = LOAD_KEEP;
            }
        }
        if (window->id == focus_id) focus = i;
        if (window->id > next) next = window->id;
    }
    if (focus == SIZE_MAX || next == INT64_MAX) goto invalid;
    for (size_t i = 0u; i < count; ++i) {
        if (!windows[i].route) continue;
        struct snag_vm_connection *c;
        for (c = connections; c; c = c->next)
            if (!strcmp(c->session, windows[i].session_id)) break;
        if (!c || !snag_vm_buffer_get(c, windows[i].route, true)) goto invalid;
    }
    if (saved_input) {
        if (!json_is_array(saved_input)) goto invalid;
        for (size_t i = 0u; i < json_array_size(saved_input); ++i) {
            const json_t *row = json_array_get(saved_input, i);
            const char *session = snag_json_bounded_string(
                json_object_get(row, "session"), SNAG_ID_HEX_LEN);
            const char *encoded = snag_json_bounded_string(
                json_object_get(row, "input"), SNAG_MAX_EVENT_LINE);
            uint64_t window = 0u;
            if (!snag_json_exact_keys(row, version >= 16 ? "session window input" :
                    "session input") || !session || strlen(session) != SNAG_ID_HEX_LEN ||
                !snag_hex_is_lower(session, SNAG_ID_HEX_LEN) || !encoded) goto invalid;
            if (version >= 16) {
                if (snag_json_integer_u64(row, "window", &window) < 0 || !window ||
                    window >= INT64_MAX) goto invalid;
                for (size_t j = 0u; j < count; ++j)
                    if (windows[j].id == window && strcmp(windows[j].session_id, session))
                        goto invalid;
            } else {
                for (size_t j = 0u; j < count; ++j)
                    if (!strcmp(windows[j].session_id, session)) { window = windows[j].id; break; }
                if (!window) {
                    if (next >= INT64_MAX - 1u) goto invalid;
                    window = ++next;
                }
            }
            for (struct vm_native *n = native_input; n; n = n->next)
                if (n->window == window || (version < 16 && !strcmp(session, n->session)))
                    goto invalid;
            if (window > next) next = window;
            struct snag_vm_connection *connection = connections;
            while (connection && strcmp(connection->session, session))
                connection = connection->next;
            if (!connection) goto invalid;
            struct vm_native *native = calloc(1u, sizeof(*native));
            if (!native) goto invalid;
            snag_view_channel_init(&native->channel, -1);
            native->next = native_input;
            native_input = native;
            native->pending_input.max = SNAG_MAX_EVENT_LINE;
            if (snag_base64_decode(&native->pending_input, encoded) < 0 ||
                !native->pending_input.len) goto invalid;
            native->pending_input.max = SIZE_MAX;
            memcpy(native->session, session, sizeof(native->session));
            native->recover_input = true;
            native->window = window;
            for (size_t j = 0u; j < count; ++j)
                if (windows[j].id == window) windows[j].native = false;
        }
    }
    while (vm->native) {
        struct vm_native *native = vm->native;
        vm->native = native->next;
        native_free(native);
    }
    vm->native = native_input;
    snag_vm_connections_free(vm->connections);
    vm->connections = connections;
    snag_buf_free(&vm->classic.bytes);
    vm->classic = classic;
    vm->classic_uncertain = classic.bytes.len != 0u;
    vm->classic_pending = vm->classic_ready = false;
    windows_free(vm->windows, vm->count);
    snag_vm_layout_free(vm->layout);
    vm->windows = windows;
    vm->layout = layout;
    vm->count = count;
    vm->focus = focus;
    vm->next_window = next + 1u;
    for (size_t i = 0u; i < vm->count; ++i) {
        struct snag_vm_buffer *buffer = window_buffer(vm, &vm->windows[i]);
        if (buffer && vm->windows[i].kind == VIEW_TRANSCRIPT) buffer->opened = true;
    }
    (void)buffer_catalog(vm);
    vm->composer = vm->insert = false;
    vm->quit_all = false;
    vm->quit_window = 0u;
    vm->dirty = true;
    return 0;
invalid:
    while (native_input) {
        struct vm_native *native = native_input;
        native_input = native->next;
        native_free(native);
    }
    snag_buf_free(&classic.bytes);
    snag_vm_connections_free(connections);
    windows_free(windows, windows ? count : 0u);
    snag_vm_layout_free(layout);
    return snag_fail(error, size, EINVAL, "unsupported or invalid workspace views");
}

static int
native_step(struct vm *vm, struct vm_native *native)
{
    /* A forwarded terminal sequence can wait for outer-terminal output. Its
     * progress callback must not decode a close command and free this parser. */
    bool reading = vm->reading_input;
    vm->reading_input = true;
    size_t before = snag_vm_terminal_history_rows(native->terminal);
    int progress = snag_vm_terminal_step(native->terminal);
    size_t after = snag_vm_terminal_history_rows(native->terminal);
    vm->reading_input = reading;
    if (before == after) return progress;
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[i];
        if (window->follow || native_for(vm, window) != native->terminal) continue;
        size_t offset = window->native_offset < before ? window->native_offset : before;
        window->native_offset = after >= before ? offset + (after - before) :
            offset < after ? offset : after;
    }
    return progress;
}

static int
native_drafts(struct vm *vm, struct vm_native *native,
    struct snag_vm_connection *c, const json_t *snapshot)
{
    json_t *drafts = json_object_get(snapshot, "drafts");
    if (!json_is_true(json_object_get(snapshot, "frontend")) || !json_is_array(drafts) ||
        !json_is_boolean(json_object_get(snapshot, "unrouted"))) return snag_errno(EINVAL);
    uint64_t verbosity = 0u;
    bool level = json_object_get(snapshot, "verbosity") != NULL;
    if (level && (snag_json_integer_u64(snapshot, "verbosity", &verbosity) < 0 ||
        verbosity > SNAG_VERBOSITY_MAX)) return snag_errno(EINVAL);
    for (size_t i = 0u; i < json_array_size(drafts); ++i) {
        json_t *row = json_array_get(drafts, i);
        const json_t *route = json_object_get(row, "route");
        const json_t *value = json_object_get(row, "text");
        const char *text = json_string_value(value);
        size_t length = json_string_length(value);
        if (!text || length > SNAG_MAX_DIRECT_PROMPT || strlen(text) != length ||
            !snag_utf8_valid((const unsigned char *)text, length, true)) return snag_errno(EINVAL);
        uint64_t cursor;
        if (snag_json_integer_u64(row, "cursor", &cursor) < 0 ||
            cursor > length) return snag_errno(EINVAL);
        struct snag_vm_buffer *buffer = snag_vm_buffer_get(c, route, true);
        if (!buffer || buffer->draft_conflict) return snag_errno(EINVAL);
        bool equal = buffer->draft.len == length &&
            (!length || !memcmp(buffer->draft.data, text, length));
        if (!equal && snag_vm_draft_replace(buffer, 0u, buffer->draft.len, text, length) < 0)
            return snag_errno(EINVAL);
        snag_vm_draft_cursor(buffer, (size_t)cursor);
        json_t *history = json_object_get(row, "history");
        if (history) {
            if (!json_is_object(history)) return snag_errno(EINVAL);
            json_decref(buffer->native_history);
            buffer->native_history = json_incref(history);
        }
    }
    const json_t *route = json_object_get(snapshot, "route");
    if (route) {
        if (!json_is_null(route) && (!json_is_object(route) ||
            !snag_vm_buffer_get(c, route, true))) return snag_errno(EINVAL);
        for (size_t i = 0u; i < vm->count; ++i) {
            struct vm_window *window = &vm->windows[i];
            if (!window->native || window->id != native->window ||
                strcmp(window->session_id, native->session)) continue;
            json_decref(window->route);
            window->route = json_is_null(route) ? NULL : json_incref((json_t *)route);
            if (level) {
                window->verbosity = (unsigned int)verbosity;
                window->verbosity_set = true;
            }
        }
    }
    native->unrouted = json_is_true(json_object_get(snapshot, "unrouted"));
    return native->unrouted ? 1 : 0;
}

static int
native_checkpoint(struct vm *vm, struct vm_native *native, bool wait)
{
#ifndef _WIN32
    struct snag_vm_connection *c = connection_for(vm, native->session, true);
    if (!c) return -1;
    if (!snag_view_channel_opened(&c->channel) &&
        snag_vm_connection_open(c, &vm->store, false) < 0) return -1;
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    /* Escape may arrive with the first keystrokes, before the outer loop has
     * created this frontend. Preserve the editor before a view can replace it. */
    while (!native->terminal) {
        if (!wait) return snag_errno(EAGAIN);
        if ((stopped && !vm->quit) || snag_monotonic_ms() >= deadline)
            return snag_errno(stopped ? EINTR : ETIMEDOUT);
        snag_vm_connection_step(c);
        native_reconcile_step(vm);
        if (native->phase == NATIVE_READY) attach(vm, "");
        if (native->terminal) break;
        if (native->phase != NATIVE_RECONCILE) return snag_errno(EPIPE);
        struct pollfd fd = {.fd = c->channel.fd, .events = POLLIN |
            (c->channel.output ? POLLOUT : 0)};
        if (poll(&fd, 1u, 10) < 0 && errno != EINTR) return -1;
    }
    while (!c->hello && snag_view_channel_opened(&c->channel) && (!stopped || vm->quit) &&
        snag_monotonic_ms() < deadline) {
        if (!wait) return snag_errno(EAGAIN);
        snag_vm_connection_step(c);
        if (native_step(vm, native) < 0) return -1;
        struct pollfd fd = {.fd = c->channel.fd, .events = POLLIN |
            (c->channel.output ? POLLOUT : 0)};
        if (poll(&fd, 1u, 10) < 0 && errno != EINTR) return -1;
    }
    /* Finish an in-flight frame and its retained input before ordering the
     * checkpoint. Unknown private input must not reach an older editor. */
    while (!native->ready || native->pending_input.len) {
        if (!wait) return snag_errno(EAGAIN);
        if ((stopped && !vm->quit) || snag_monotonic_ms() >= deadline)
            return snag_errno(stopped ? EINTR : ETIMEDOUT);
        if (!c->bound || !snag_view_channel_opened(&native->channel))
            return snag_errno(EPIPE);
        snag_vm_connection_step(c);
        if (native_broker_step(vm, native) < 0 || native_step(vm, native) < 0) return -1;
        /* Retained input waits for an actual first paint, including its audio
         * acknowledgement. Keep that paint progressing during this checkpoint. */
        if (native->ready && native->pending_input.len && c->frontend_audio &&
            !native->audio_forwarded && draw(vm) < 0) return -1;
        struct pollfd fd[] = {{c->channel.fd, POLLIN |
            (c->channel.output ? POLLOUT : 0), 0}, {native->channel.fd, POLLIN |
            (native->channel.output ? POLLOUT : 0), 0},
            {snag_vm_terminal_fd(native->terminal), POLLIN |
            (snag_vm_terminal_writing(native->terminal) ? POLLOUT : 0), 0}};
        if (poll(fd, 3u, 10) < 0 && errno != EINTR) return -1;
    }
    if (snag_vm_terminal_checkpoint(native->terminal, wait) < 0) return -1;
    json_t *snapshot = NULL;
    while ((!stopped || vm->quit) && snag_monotonic_ms() < deadline) {
        snag_vm_connection_step(c);
        if (native_broker_step(vm, native) < 0) return -1;
        int progress = native_step(vm, native);
        if (progress < 0) return -1;
        snapshot = snag_vm_terminal_checkpoint_snapshot(native->terminal);
        if (snapshot) break;
        if (!wait) return snag_errno(EAGAIN);
        if (progress) continue;
        struct pollfd fd[] = {{c->channel.fd, POLLIN |
            (c->channel.output ? POLLOUT : 0), 0}, {native->channel.fd, POLLIN |
            (native->channel.output ? POLLOUT : 0), 0},
            {snag_vm_terminal_fd(native->terminal), POLLIN |
            (snag_vm_terminal_writing(native->terminal) ? POLLOUT : 0), 0}};
        if (fd[2].fd < 0) return snag_errno(EPIPE);
        if (poll(fd, 3u, 20) < 0 && errno != EINTR) return -1;
    }
    if (!snapshot) return snag_errno(stopped ? EINTR : ETIMEDOUT);
    int rc = native_drafts(vm, native, c, snapshot);
    const json_t *feedback = json_object_get(snapshot, "feedback");
    const char *id = snag_json_string(feedback, "frontend");
    uint64_t event = 0u;
    if (rc >= 0 && (!id || strlen(id) != SNAG_ID_HEX_LEN ||
        !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
        snag_json_integer_u64(feedback, "event", &event) < 0)) rc = -1;
    /* Navigation needs the frontend's captured feedback, not the owner's
     * receipt. The connection keeps its ordered feedback through detach. */
    while (rc >= 0 && native->feedback_sequence < event) {
        if (!c->bound || !snag_view_channel_opened(&native->channel)) { rc = -1; break; }
        if (!wait) { rc = snag_errno(EAGAIN); break; }
        if ((stopped && !vm->quit) || snag_monotonic_ms() >= deadline) {
            rc = snag_errno(stopped ? EINTR : ETIMEDOUT); break;
        }
        snag_vm_connection_step(c);
        if (native_step(vm, native) < 0 || native_broker_step(vm, native) < 0) {
            rc = -1; break;
        }
        struct pollfd fd[] = {{c->channel.fd, POLLIN |
            (c->channel.output ? POLLOUT : 0), 0}, {native->channel.fd, POLLIN |
            (native->channel.output ? POLLOUT : 0), 0}};
        if (poll(fd, 2u, 10) < 0 && errno != EINTR) { rc = -1; break; }
    }
    if (rc >= 0 && event && strcmp(id, native->frontend_id)) rc = snag_errno(ESTALE);
    json_decref(snapshot);
    return rc > 0 ? snag_errno(ENOTSUP) : rc;
#else
    (void)vm; (void)native; (void)wait;
    return snag_errno(ENOTSUP);
#endif
}

static int
save_snapshot(struct vm *vm, const char *name)
{
    json_t *state = state_snapshot(vm);
    char error[256] = "cannot save workspace";
    int rc = -1;
    if (state) {
        if (vm->workspace->dir_fd < 0) {
            rc = snag_vm_workspace_create(vm->workspace, &vm->store, name ? name : "",
                state, snag_time_ms(), error, sizeof(error));
        } else {
            if (!name) name = snag_json_string(vm->workspace->snapshot, "name");
            rc = snag_vm_workspace_save(vm->workspace, name, state,
                snag_time_ms(), error, sizeof(error));
        }
    }
    json_decref(state);
    if (rc < 0) command_error(vm, error);
    else vm->save_dirty = false;
    /* Failed storage stays visible; retry on another edit or explicit save. */
    vm->save_at = 0u;
    return rc;
}

static int
save_checkpoint(struct vm *vm, const char *name, bool wait)
{
    if (!vm->meaningful && !name) return 0;
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (native->pending_input.len || !native->terminal || !native->authoritative) continue;
        struct snag_vm_connection *connection = connection_for(vm, native->session, false);
        /* Shutdown already checkpointed every editor before stopping any owner.
         * Its final snapshot cannot reopen the endpoint of an exited owner. */
        if (connection && connection->exited) continue;
        if (native_checkpoint(vm, native, wait) < 0) {
            if (errno == EAGAIN && !wait) {
                vm->save_at = snag_monotonic_ms() + 20u;
                return -1;
            }
            char message[256];
            if (errno == ENOTSUP)
                (void)snag_strcpy(message, sizeof(message),
                    "Unsent draft without an exact chat route; workspace was not saved");
            else
                (void)snprintf(message, sizeof(message),
                    "Frontend draft checkpoint unavailable (%s); workspace was not saved",
                    strerror(errno));
            command_error(vm, message);
            vm->save_at = 0u;
            return -1;
        }
    }
    return save_snapshot(vm, name);
}

static int
save(struct vm *vm, const char *name)
{
    return save_checkpoint(vm, name, true);
}

static uint64_t
reader_request(struct vm *vm, struct vm_read *read, struct snag_vm_read_request *request)
{
    if (read == &vm->scan) {
        if (vm->page.window == vm->windows[vm->focus].id) cancel_read(&vm->page);
        cancel_read(read);
        vm->searching = vm->copying = vm->navigating = false;
    } else if (read->generation && read->window) {
        /* Replacing the shared page worker must not abandon another pane's
         * initial load. A pane without a document cannot poll itself yet. */
        for (size_t i = 0u; i < vm->count; ++i) {
            struct vm_window *window = &vm->windows[i];
            if (window->id != read->window) continue;
            if (read->load == LOAD_NONE) window->report_catalog = true;
            else if (!window->load) window->load = read->load;
            break;
        }
    }
    json_t *sources = json_array();
    if (!sources) return 0u;
    for (size_t i = 0u; i < vm->count; ++i) {
        if (vm->windows[i].session_id[0] &&
            json_array_append_new(sources, json_string(vm->windows[i].session_id)) < 0) {
            json_decref(sources);
            return 0u;
        }
    }
    request->plain = !vm->config.markdown;
    request->no_color = !vm->grid.color;
    request->retained_sessions = sources;
    struct snag_vm_buffer *buffer = snag_vm_buffer_get(
        connection_for(vm, request->session_id, false), request->route, false);
    request->inline_reports = buffer ? buffer->inline_reports : NULL;
    uint64_t generation = snag_vm_reader_request(read->reader, request);
    json_decref(sources);
    request->retained_sessions = NULL;
    return generation;
}

static void
search_notice(struct vm *vm, const char *status)
{
    const char *query = vm->search_query ? vm->search_query : "";
    size_t shown = strcspn(query, "\r\n");
    if (shown > 160u) shown = 160u;
    while (shown && ((unsigned char)query[shown] & 0xc0u) == 0x80u) --shown;
    (void)snprintf(vm->message, sizeof(vm->message), "%s%.*s%s  %s",
        vm->search_command ? "command › /search " : "Search: ",
        (int)shown, query, query[shown] ? "…" : "", status);
    vm->dirty = true;
}

static bool
history_tail(const struct snag_vm_connection *connection, struct snag_vm_cursor *tail)
{
    struct snag_journal_cursor canonical;
    if (!snag_vm_connection_tail(connection, &canonical)) return false;
    *tail = snag_vm_cursor_journal(canonical);
    const json_t *output = json_object_get(connection->state, "presentation");
    if (json_is_object(output) && snag_vm_cursor_output(tail, output) < 0) return false;
    return true;
}

static bool
canonical_history(const struct vm_window *window)
{
    /* A restored key predating presentation records has journal coordinates.
     * A canonical prefix in an already loaded mixed page keeps its output tail. */
    return window->kind == VIEW_TRANSCRIPT && !window->follow && !window->tail.origin &&
        window->anchor_key[0] && strncmp(window->anchor_key, "presentation:", 13u);
}

static void
search(struct vm *vm, const char *query, bool reverse, bool command_input)
{
    struct vm_window *window = &vm->windows[vm->focus];
    if (!document_view(window)) { notice(vm, "Search needs a transcript or report"); return; }
    if (window->native) {
        for (struct vm_native *native = vm->native; native; native = native->next) {
            if (native->window != window->id ||
                strcmp(native->session, window->session_id)) continue;
            if (native_checkpoint(vm, native, true) < 0) {
                notice(vm, "Cannot inspect editor before searching retained history");
                return;
            }
            break;
        }
        /* Search navigates the retained document, not the live terminal grid.
         * Keep the owner and selected route; INSERT reopens its actual frontend. */
        window->native = false;
        window->follow = false;
        vm->composer = vm->insert = false;
        native_unused(vm);
    }
    if (query && *query) {
        char *copy = snag_strdup_checked(query, SNAG_MAX_DIRECT_PROMPT);
        if (!copy) { notice(vm, "Cannot retain search text"); return; }
        free(vm->search_query);
        vm->search_query = copy;
    }
    if (query) vm->search_reverse = reverse;
    if (!vm->search_query) { notice(vm, "No previous search"); return; }
    struct snag_vm_read_request request = {
        .kind = window->kind == VIEW_REPORT ? SNAG_VM_READ_REPORT : SNAG_VM_READ_HISTORY,
        .report = window->report, .route = window->route, .query = vm->search_query,
        .canonical = canonical_history(window),
        .search_reverse = reverse,
        .ignorecase = vm->ignorecase, .verbosity = window->verbosity,
        .columns = window->rectangle.columns, .refresh = true};
    if (!window->anchor_key[0]) remember_anchor(window);
    memcpy(request.session_id, window->session_id, sizeof(request.session_id));
    request.trusted_tail = history_tail(focused_connection(vm), &request.tail);
    if (window->visual.kind && window->visual_tail.next_seq) {
        request.tail = window->visual_tail;
        request.trusted_tail = request.pin_tail = true;
        request.refresh = false;
    }
    (void)snprintf(request.search_start.key, sizeof(request.search_start.key), "%s",
        window->anchor_key);
    request.search_start.seq = window->anchor_seq;
    request.search_start.byte = window->anchor_byte;
    request.search_start.heading = window->anchor_heading;
    struct snag_vm_document_row row;
    if (snag_vm_document_row(window->document, window->selected, &row) == 0)
        request.search_start.order = snag_vm_search_order(
            snag_vm_document_block(window->document, row.block));
    vm->scan.generation = reader_request(vm, &vm->scan, &request);
    if (!vm->scan.generation) { notice(vm, "Cannot start search"); return; }
    vm->searching = true;
    vm->search_command = command_input;
    vm->scan.window = window->id;
    vm->scan.load = LOAD_NONE;
    window->load = LOAD_NONE;
    window->follow = false;
    vm->composer = vm->insert = false;
    search_notice(vm, "Searching… Ctrl-C cancels");
    changed(vm);
}

static void
refresh(struct vm *vm)
{
    char error[256] = "cannot read workspace list";
    json_t *rows = snag_vm_workspace_list(&vm->store, vm->stored_limit, error, sizeof(error));
    if (rows) {
        json_decref(vm->workspaces);
        vm->workspaces = rows;
    } else notice(vm, error);
    bool sessions = false;
    for (size_t i = 0u; i < vm->count; ++i)
        if (vm->windows[i].kind == VIEW_SESSIONS) sessions = true;
    if (!sessions) { vm->dirty = true; return; }
    struct snag_vm_read_request request = {.kind = SNAG_VM_READ_SESSIONS,
        .stored_limit = vm->stored_limit, .catalog_preview = true};
    vm->page.generation = reader_request(vm, &vm->page, &request);
    vm->page.window = 0u;
    if (!vm->page.generation) notice(vm, "Cannot start session list loading");
    vm->dirty = true;
}

static int
install_workspace(struct vm *vm, struct snag_vm_workspace *next)
{
    cancel_search(vm);
    char error[256];
    int rc = save(vm, NULL);
    if (!rc) {
        cancel_read(&vm->page);
        rc = state_restore(vm, json_object_get(next->snapshot, "state"), error, sizeof(error));
        if (rc < 0) notice(vm, error);
    }
    if (rc < 0) {
        snag_vm_workspace_close(next);
        free(next);
        return -1;
    }
    snag_vm_workspace_close(vm->workspace);
    free(vm->workspace);
    vm->workspace = next;
    vm->meaningful = true;
    vm->save_dirty = false;
    notice(vm, vm->native ? "Retained frontend input; :recover restores unsent text" :
        vm->classic_uncertain ?
        "Saved classic input has an uncertain outcome; inspect history, then :recover" :
        "Workspace restored");
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        if (connection_visible(vm, c)) (void)snag_vm_connection_open(c, &vm->store, c->control);
    refresh(vm);
    return 0;
}

static int
restore_workspace(struct vm *vm, const char *selector)
{
    if (direct_session(vm)) {
        notice(vm, "Quit the live session before switching workspaces");
        return -1;
    }
    struct snag_vm_workspace *next = calloc(1u, sizeof(*next));
    if (!next) return -1;
    snag_vm_workspace_init(next);
    char error[256];
    struct vm checked = {0};
    int rc = snag_vm_workspace_open(next, &vm->store, selector, error, sizeof(error));
    if (!rc) rc = state_restore(&checked, json_object_get(next->snapshot, "state"),
        error, sizeof(error));
    while (checked.native) {
        struct vm_native *native = checked.native;
        checked.native = native->next;
        native_free(native);
    }
    snag_vm_connections_free(checked.connections);
    snag_buf_free(&checked.classic.bytes);
    windows_free(checked.windows, checked.count);
    snag_vm_layout_free(checked.layout);
    if (rc < 0) {
        snag_vm_workspace_close(next);
        free(next);
        notice(vm, error);
        return -1;
    }
    bool connected = false;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if (!snag_view_channel_opened(&c->channel)) continue;
        connected = true;
        snag_vm_connection_detach(c);
    }
    if (!connected) return install_workspace(vm, next);
    vm->switch_workspace = next;
    notice(vm, "Saving owner drafts before workspace switch");
    return 0;
}

static void
split(struct vm *vm, enum snag_vm_split axis)
{
    cancel_search(vm);
    for (struct vm_native *n = vm->native; n; n = n->next) {
        if (n->window == vm->windows[vm->focus].id && n->authoritative &&
            native_checkpoint(vm, n, true) < 0) {
            command_error(vm, "Cannot split before preserving the frontend editor");
            return;
        }
    }
    if (vm->count == SIZE_MAX / sizeof(*vm->windows) || vm->next_window > INT64_MAX) {
        command_error(vm, "Cannot add another window");
        return;
    }
    struct vm_window copy = vm->windows[vm->focus];
    copy.prompt = (struct snag_buf){0};
    copy.filter = snag_strdup_checked(copy.filter ? copy.filter : "", SNAG_MAX_DIRECT_PROMPT);
    if (!copy.filter) { command_error(vm, "Cannot retain window filter"); return; }
    struct vm_window *grown = realloc(vm->windows, (vm->count + 1u) * sizeof(*grown));
    if (!grown) {
        free(copy.filter);
        command_error(vm, "Cannot allocate window");
        return;
    }
    vm->windows = grown;
    if (snag_vm_layout_split(vm->layout, copy.id, vm->next_window, axis) < 0) {
        free(copy.filter);
        command_error(vm, "Cannot split this window further");
        return;
    }
    copy.document = snag_vm_document_ref(copy.document);
    copy.report = json_incref(copy.report);
    copy.route = json_incref(copy.route);
    if (copy.report_open_pending || copy.kind == VIEW_REPORTS) copy.report_catalog = true;
    if (document_view(&copy) && !copy.document)
        copy.load = copy.kind == VIEW_REPORT ? LOAD_KEEP :
            copy.anchor_seq ? LOAD_ANCHOR : LOAD_LAST;
    copy.id = vm->next_window++;
    copy.launch = 0u;
    vm->windows[vm->count] = copy;
    vm->focus = vm->count++;
    changed(vm);
}

static void view(struct vm *vm, enum view_kind kind);

static bool
native_receiving(const struct snag_vm_connection *connection)
{
    if (!connection || !connection->bound || !connection->state ||
        json_array_size(connection->feedback) || connection->feedback_deadline) return false;
    for (const struct snag_vm_buffer *buffer = connection->buffers; buffer; buffer = buffer->next)
        if (buffer->pending) return false;
    return true;
}

static void
detach_workspace(struct vm *vm)
{
    if (direct_session(vm)) {
        command_error(vm,
            "This host runs the session inside the workspace; keep it open to preserve it");
        return;
    }
    cancel_search(vm);
    if (save(vm, NULL) < 0) return;
#ifndef _WIN32
    /* Feedback can display a local command before its owner admission. Drain
     * captured actions before releasing that controller; retain any remainder
     * if the owner is unavailable, just as on a failed connection. */
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (!native->terminal || !snag_view_channel_opened(&native->channel)) continue;
        struct snag_vm_connection *c = connection_for(vm, native->session, false);
        while (c && c->bound && snag_view_channel_opened(&c->channel) &&
            snag_monotonic_ms() < deadline) {
            bool admitting = json_array_size(native->pending_actions) || c->inflight;
            for (const struct snag_vm_buffer *b = c->buffers; b; b = b->next)
                admitting |= b->send_pending;
            /* An unresolved retained receipt is not an active admission. */
            if (!admitting) break;
            snag_vm_connection_step(c);
            if (native_step(vm, native) < 0 || native_broker_step(vm, native) < 0) break;
            struct pollfd fd[] = {{c->channel.fd, POLLIN |
                (c->channel.output ? POLLOUT : 0), 0}, {native->channel.fd, POLLIN |
                (native->channel.output ? POLLOUT : 0), 0}};
            if (poll(fd, 2u, 10) < 0 && errno != EINTR) break;
        }
    }
#endif
    /* The checkpoint is ordered after final editor input. Stop the frontend
     * before closing observers so the exit save cannot request another reply. */
    for (struct vm_native *native = vm->native; native; native = native->next) {
        snag_vm_terminal_free(native->terminal);
        native->terminal = NULL;
        snag_view_channel_close(&native->channel);
    }
    /* Keep undelivered input through the final save. */
    vm->detach_exit = true;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        snag_vm_connection_detach(c);
    notice(vm, "Saving drafts and detaching workspace; owners continue");
}

static void
close_window(struct vm *vm)
{
    for (struct vm_native *n = vm->native; n; n = n->next) {
        if (n->window != vm->windows[vm->focus].id || !n->authoritative || !n->terminal)
            continue;
        if (native_checkpoint(vm, n, true) < 0) {
            command_error(vm, "Cannot close before preserving the frontend editor");
            return;
        }
    }
    cancel_search(vm);
    if (vm->count == 1u) {
        if (direct_session(vm)) {
            view(vm, VIEW_SESSIONS);
            notice(vm, "Live session hidden; :buffers reopens it, "
                ":sessions quit stops it and exits");
            return;
        }
        detach_workspace(vm);
        return;
    }
    if (snag_vm_layout_close(vm->layout, vm->windows[vm->focus].id) < 0) {
        command_error(vm, "Cannot close this window");
        return;
    }
    free(vm->windows[vm->focus].filter);
    snag_buf_free(&vm->windows[vm->focus].prompt);
    snag_vm_document_free(vm->windows[vm->focus].document);
    json_decref(vm->windows[vm->focus].report);
    json_decref(vm->windows[vm->focus].route);
    memmove(vm->windows + vm->focus, vm->windows + vm->focus + 1u,
        (vm->count - vm->focus - 1u) * sizeof(*vm->windows));
    if (vm->focus >= --vm->count) vm->focus = vm->count - 1u;
    vm->composer = vm->insert = false;
    detach_unused(vm);
    changed(vm);
}

static void
view(struct vm *vm, enum view_kind kind)
{
    cancel_search(vm);
    struct vm_window *window = &vm->windows[vm->focus];
    if (vm->page.window == window->id) cancel_read(&vm->page);
    snag_vm_document_free(window->document);
    window->document = NULL;
    json_decref(window->report);
    window->report = NULL;
    json_decref(window->route);
    window->route = NULL;
    window->report_catalog = window->report_open_pending = false;
    window->report_selector[0] = '\0';
    window->load = LOAD_NONE;
    window->native = false;
    window->visual.kind = SNAG_VM_SELECT_NONE;
    window->yank_motion = window->yank_after_load = false;
    window->follow = window->source_failed = false;
    window->follow_at = 0u;
    window->session_id[0] = window->anchor_key[0] = 0;
    window->launch = 0u;
    window->anchor_seq = window->anchor_byte = 0u;
    memset(&window->begin, 0, sizeof(window->begin));
    memset(&window->end, 0, sizeof(window->end));
    memset(&window->tail, 0, sizeof(window->tail));
    window->anchor_heading = window->anchor_source = false;
    window->kind = kind;
    window->selected = window->top = 0u;
    window->selected_id[0] = 0;
    free(window->filter);
    window->filter = NULL;
    vm->composer = vm->insert = false;
    changed(vm);
}

static bool
open_history(struct vm *vm, const char *selector)
{
    char error[256];
    struct snag_session location;
    snag_session_init(&location);
    bool opened = snag_session_locate(&vm->store, &location, selector, NULL, NULL,
        error, sizeof(error)) == 0;
    if (!opened) command_error(vm, error);
    else {
        view(vm, VIEW_TRANSCRIPT);
        struct vm_window *window = &vm->windows[vm->focus];
        memcpy(window->session_id, location.id, sizeof(window->session_id));
        window->verbosity = 0u;
        window->verbosity_set = false;
        window->follow = true;
        window->best_effort = true;
        struct snag_vm_connection *c = connection_for(vm, location.id, true);
        if (c && !snag_view_channel_opened(&c->channel) && snag_session_host_supported())
            (void)snag_vm_connection_open(c, &vm->store, false);
        queue_history(vm, window, LOAD_LAST);
        notice(vm, c && c->bound ? c->message :
            "Read-only retained history  gg/G: oldest/newest  :verbosity 0..6");
    }
    snag_session_close(&location);
    detach_unused(vm);
    return opened;
}

static void
open_conversation(struct vm *vm, struct snag_vm_buffer *buffer)
{
    json_t *route = json_incref(buffer->route);
    buffer->opened = true;
    view(vm, VIEW_TRANSCRIPT);
    struct vm_window *window = &vm->windows[vm->focus];
    memcpy(window->session_id, buffer->connection->session, sizeof(window->session_id));
    window->route = route;
    window->verbosity = 0u;
    window->verbosity_set = false;
    window->follow = true;
    window->best_effort = true;
    queue_history(vm, window, LOAD_LAST);
    notice(vm, snag_vm_buffer_writable(buffer) ?
        "Conversation  i: compose  :history: rollout" :
        "Viewing model's chat; /query NICK opens your own chat  :history: rollout");
}

static char *
buffer_address(const struct snag_vm_buffer *buffer)
{
    struct snag_irc_address address = {.kind = json_is_object(buffer->route) ?
        SNAG_IRC_CONVERSATION : SNAG_IRC_TRANSCRIPT};
    if (address.kind == SNAG_IRC_CONVERSATION &&
        !json_object_get(buffer->route, "room") && !json_object_get(buffer->route, "peer"))
        address.kind = SNAG_IRC_CONNECTION;
    (void)snag_strcpy(address.session, sizeof(address.session), buffer->connection->session);
    if (address.kind != SNAG_IRC_TRANSCRIPT) {
        (void)snag_strcpy(address.endpoint, sizeof(address.endpoint), buffer->endpoint[0] ?
            buffer->endpoint : snag_json_string(buffer->route, "connection"));
        if (address.kind == SNAG_IRC_CONVERSATION)
            (void)snag_strcpy(address.target, sizeof(address.target),
                snag_irc_conversation_name(buffer->route));
    }
    return snag_irc_address_format(&address);
}

static int
buffer_rank(const json_t *route)
{
    return !json_is_object(route) ? -1 : json_object_get(route, "room") ? 1 :
        json_object_get(route, "peer") ? 2 : 0;
}

static int
compare_buffers(const void *left, const void *right)
{
    const json_t *a = *(json_t *const *)left;
    const json_t *b = *(json_t *const *)right;
    const char *fields[] = {"session_name", "session", "endpoint"};
    for (size_t i = 0u; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        int order = strcmp(snag_json_string(a, fields[i]), snag_json_string(b, fields[i]));
        if (order) return order;
    }
    const json_t *ar = json_object_get(a, "route");
    const json_t *br = json_object_get(b, "route");
    const char *ac = snag_json_string(ar, "connection");
    const char *bc = snag_json_string(br, "connection");
    int order = strcmp(ac ? ac : "", bc ? bc : "");
    if (order) return order;
    order = buffer_rank(ar) - buffer_rank(br);
    if (order) return order;
    order = strcmp(snag_json_string(a, "label"), snag_json_string(b, "label"));
    if (order) return order;
    const char *ai = snag_json_string(ar, "identity");
    const char *bi = snag_json_string(br, "identity");
    order = (ai && !strcmp(ai, "agent")) - (bi && !strcmp(bi, "agent"));
    return order ? order : strcmp(snag_json_string(a, "id"), snag_json_string(b, "id"));
}

static bool
buffer_stale(const struct snag_vm_buffer *buffer, const json_t *state)
{
    if (!state) return false;
    const json_t *route = json_object_get(state, "route");
    const char *fields[] = {"generation", "peer", "room", "membership"};
    for (size_t i = 0u; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        const json_t *a = json_object_get(buffer->route, fields[i]);
        const json_t *b = json_object_get(route, fields[i]);
        if ((a || b) && !json_equal(a, b)) return true;
    }
    return false;
}

static bool
buffer_visible(struct vm *vm, const struct snag_vm_buffer *buffer)
{
    for (size_t i = 0u; i < vm->count; ++i) {
        const struct vm_window *window = &vm->windows[i];
        if (window_buffer(vm, window) == buffer) return true;
        const json_t *row = window->kind == VIEW_BUFFERS ? selected_row(vm, window) : NULL;
        const char *session = snag_json_string(row, "session");
        if (session && !strcmp(session, buffer->connection->session) &&
            json_equal(json_object_get(row, "route"), buffer->route)) return true;
    }
    return false;
}

static int
buffer_catalog(struct vm *vm)
{
    json_t *rows = json_array();
    json_t **ordered = NULL;
    if (!rows) return -1;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        for (struct snag_vm_buffer *b = c->buffers; b; b = b->next) {
            const json_t *state = snag_vm_buffer_state(b);
            bool stale = buffer_stale(b, state);
            if (stale && !b->draft.len && !b->pending && !b->draft_conflict &&
                !buffer_visible(vm, b)) continue;
            char *address = buffer_address(b);
            char *route = json_dumps(b->route, JSON_COMPACT | JSON_SORT_KEYS | JSON_ENCODE_ANY);
            char digest[SNAG_SHA256_HEX_LEN + 1u];
            if (!address || !route) { free(address); free(route); goto failed; }
            snag_sha256_hex(route, strlen(route), digest);
            free(route);
            digest[SNAG_ID_HEX_LEN] = 0;
            if (json_is_string(b->route)) memcpy(digest, c->session, sizeof(c->session));
            const char *name = snag_json_string(c->state, "name");
            const char *label = buffer_rank(b->route) < 0 ? name && *name ? name : "session" :
                snag_irc_conversation_name(b->route);
            struct snag_vm_activity activity;
            snag_vm_buffer_activity(b, &activity);
            json_t *row = json_pack("{s:s,s:s,s:s,s:O,s:b,s:b,s:s,s:s,s:s,s:b,s:O,s:O,"
                "s:b,s:b,s:I,s:I,s:s}",
                "id", digest, "name", address, "session", c->session, "route", b->route,
                "draft", b->draft.len != 0u, "pending", b->pending != NULL,
                "session_name", name ? name : "", "endpoint", b->endpoint, "label", label,
                "stale", stale, "connected", state && json_object_get(state, "connected") ?
                    json_object_get(state, "connected") : json_null(),
                "joined", state && json_object_get(state, "joined") ?
                    json_object_get(state, "joined") : json_null(),
                "activity_known", activity.known, "activity_exact", activity.exact,
                "unread", (json_int_t)activity.unread, "time", (json_int_t)activity.time,
                "owner", c->bound ? "attached" : c->hello ? "observing" : "stored");
            free(address);
            if (!row || json_array_append_new(rows, row) < 0) goto failed;
        }
    }
    size_t count = json_array_size(rows);
    ordered = calloc(count ? count : 1u, sizeof(*ordered));
    if (!ordered) goto failed;
    for (size_t i = 0u; i < count; ++i) ordered[i] = json_array_get(rows, i);
    if (count > 1u) qsort(ordered, count, sizeof(*ordered), compare_buffers);
    json_t *sorted = json_array();
    if (!sorted) goto failed;
    for (size_t i = 0u; i < count; ++i) {
        if (json_array_append(sorted, ordered[i]) < 0) {
            json_decref(sorted);
            goto failed;
        }
    }
    free(ordered);
    ordered = NULL;
    json_decref(rows);
    rows = sorted;
    vm->buffers_dirty = false;
    if (json_equal(vm->buffers, rows)) { json_decref(rows); return 0; }
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[i];
        if (window->kind != VIEW_BUFFERS) continue;
        const char *id = snag_json_string(selected_row(vm, window), "id");
        if (id) (void)snag_strcpy(window->selected_id, sizeof(window->selected_id), id);
        size_t visible = 0u;
        for (size_t j = 0u; j < count; ++j) {
            const json_t *row = json_array_get(rows, j);
            if (!matches(window, row)) continue;
            if (!strcmp(window->selected_id, snag_json_string(row, "id")))
                window->selected = visible;
            ++visible;
        }
    }
    json_decref(vm->buffers);
    vm->buffers = rows;
    return 0;
failed:
    free(ordered);
    json_decref(rows);
    command_error(vm, "Cannot build the buffer catalogue");
    return -1;
}

static void
open_buffer_row(struct vm *vm, const json_t *row)
{
    if (!row) return;
    struct snag_vm_connection *c = connection_for(vm, snag_json_string(row, "session"), false);
    struct snag_vm_buffer *b = snag_vm_buffer_get(c, json_object_get(row, "route"), false);
    if (!b) { command_error(vm, "Buffer is no longer available"); return; }
    if (json_is_object(b->route)) {
        open_conversation(vm, b);
        if (!snag_view_channel_opened(&c->channel) && snag_session_host_supported())
            (void)snag_vm_connection_open(c, &vm->store, c->control);
    } else (void)open_history(vm, c->session);
}

static int
locate_buffer_session(struct vm *vm, struct snag_session *location, const char *selector,
    char *error, size_t size)
{
    int rc = snag_session_locate(&vm->store, location, selector, NULL, NULL, error, size);
    if (rc == 0 || (errno != EINVAL && errno != ENOENT)) return rc;
    char id[SNAG_ID_HEX_LEN + 1u];
    if (snag_store_find_name(&vm->store, selector, id, NULL, NULL, error, size) < 0) return -1;
    return snag_session_locate(&vm->store, location, id, NULL, NULL, error, size);
}

static void
buffer_select(struct vm *vm, const char *text)
{
    char *selector = NULL, error[256];
    const char *rest;
    if (snag_irc_address_operand(text, &selector, &rest, error, sizeof(error)) < 0) {
        command_error(vm, error);
        return;
    }
    if (*rest) command_error(vm, "Use :buffer ADDRESS or :buffer ID from :buffers");
    else if (buffer_catalog(vm) == 0) {
        const json_t *match = NULL;
        size_t matches = 0u;
        for (size_t i = 0u; i < json_array_size(vm->buffers); ++i) {
            const json_t *row = json_array_get(vm->buffers, i);
            const char *id = snag_json_string(row, "id");
            if (!strcmp(selector, snag_json_string(row, "name")) ||
                (*selector && strlen(selector) <= SNAG_ID_HEX_LEN &&
                 !strncmp(selector, id, strlen(selector)))) {
                match = row;
                ++matches;
            }
        }
        if (!matches) {
            struct snag_irc_address address;
            struct snag_session location;
            snag_session_init(&location);
            if (snag_irc_address_parse(&address, selector, SNAG_IRC_BUFFER_ADDRESS,
                error, sizeof(error)) == 0 &&
                locate_buffer_session(vm, &location, address.session, error, sizeof(error)) == 0) {
                for (size_t i = 0u; i < json_array_size(vm->buffers); ++i) {
                    const json_t *row = json_array_get(vm->buffers, i);
                    const json_t *route = json_object_get(row, "route");
                    struct snag_vm_connection *c = connection_for(vm, location.id, false);
                    struct snag_vm_buffer *b = snag_vm_buffer_get(c, route, false);
                    if (!b || strcmp(location.id, snag_json_string(row, "session"))) continue;
                    bool same = address.kind == SNAG_IRC_TRANSCRIPT && json_is_string(route);
                    if (address.kind == SNAG_IRC_CONNECTION && json_is_object(route))
                        same = !json_object_get(route, "peer") && !json_object_get(route, "room") &&
                            snag_vm_buffer_writable(b) && !strcmp(address.endpoint, b->endpoint);
                    if (address.kind == SNAG_IRC_CONVERSATION && json_is_object(route))
                        same = snag_vm_buffer_writable(b) &&
                            !strcmp(address.endpoint, b->endpoint) &&
                            (json_object_get(route, "room") ? snag_irc_name_equal(
                                (enum snag_irc_casemapping)json_integer_value(
                                    json_object_get(route, "casemapping")),
                                address.target, snag_irc_conversation_name(route)) :
                                !strcmp(address.target, snag_irc_conversation_name(route)));
                    if (same) { match = row; ++matches; }
                }
            }
            snag_session_close(&location);
        }
        if (matches == 1u) open_buffer_row(vm, match);
        else command_error(vm, matches ? "Ambiguous buffer; choose its exact ID in :buffers" :
            "Unknown buffer; use :buffers, /query NICK or /chat #CHANNEL");
    }
    free(selector);
}

static struct snag_vm_buffer *
ordered_tab(struct snag_vm_buffer *current, const json_t *tabs, bool previous)
{
    struct snag_vm_connection *connection = current->connection;
    size_t count = json_array_size(tabs), at = 0u;
    if (!count) return current;
    struct snag_vm_buffer **buffers = calloc(count, sizeof(*buffers));
    json_t *indices = json_object();
    if (!buffers || !indices) goto fail;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *key = json_array_get(json_array_get(tabs, i), 0u);
        const char *id = json_string_value(key);
        if (id && json_object_set_new(indices, id, json_integer((json_int_t)i)) < 0) goto fail;
    }
    /* Resolve the directory once: Tab stays linear in the number of chats. */
    for (struct snag_vm_buffer *b = connection->buffers; b; b = b->next) {
        const char *id = b == connection->rollout ? "rollout" :
            snag_json_string(b->route, "conversation");
        const json_t *index = id ? json_object_get(indices, id) : NULL;
        if (!index) continue;
        size_t slot = (size_t)json_integer_value(index);
        if (!json_is_true(json_array_get(json_array_get(tabs, slot), 1u)) &&
            !b->opened && !b->draft.len && !b->pending) continue;
        struct snag_vm_buffer *best = buffers[slot];
        /* A frozen draft keeps its original route through a membership change. */
        if (!best || (!(best->draft.len || best->pending) &&
            (b->draft.len || b->pending || !buffer_stale(b, snag_vm_buffer_state(b)))))
            buffers[slot] = b;
    }
    const char *id = current == connection->rollout ? "rollout" :
        snag_json_string(current->route, "conversation");
    const json_t *index = id ? json_object_get(indices, id) : NULL;
    if (index) {
        at = (size_t)json_integer_value(index);
    } else {
        /* Shared-room model views occupy their operator room's cycle slot. */
        const char *room = snag_json_string(current->route, "room");
        for (size_t i = 0u; room && i < count; ++i) {
            const struct snag_vm_buffer *b = buffers[i];
            const char *candidate = b ? snag_json_string(b->route, "room") : NULL;
            if (candidate && json_equal(json_object_get(b->route, "connection"),
                json_object_get(current->route, "connection")) &&
                snag_irc_name_equal((enum snag_irc_casemapping)json_integer_value(
                    json_object_get(current->route, "casemapping")), room, candidate)) at = i;
        }
    }
    struct snag_vm_buffer *next = current;
    for (size_t i = 0u; i < count; ++i) {
        at = previous ? (at ? at - 1u : count - 1u) : (at + 1u) % count;
        if (buffers[at]) { next = buffers[at]; break; }
    }
    free(buffers);
    json_decref(indices);
    return next;
fail:
    free(buffers);
    json_decref(indices);
    return NULL;
}

static void
buffer_cycle(struct vm *vm, bool previous)
{
    struct snag_vm_buffer *b = focused_buffer(vm);
    if (!b) return;
    struct snag_vm_connection *c = b->connection;
    const json_t *tabs = json_object_get(c->state, "tabs");
    struct snag_vm_buffer *next;
    if (json_is_array(tabs)) {
        next = ordered_tab(b, tabs, previous);
    } else {
        /* Older owners retain their existing catalogue traversal. */
        next = b->next ? b->next : c->buffers;
        if (previous) {
            for (struct snag_vm_buffer *candidate = c->buffers; candidate;
                candidate = candidate->next)
                if (candidate->next == b || (!candidate->next && b == c->buffers)) next = candidate;
        }
    }
    if (!next) { command_error(vm, "Cannot select conversation"); return; }
    if (next == b) return;
    if (json_is_object(next->route)) open_conversation(vm, next);
    else (void)open_history(vm, c->session);
}

static void
open_report(struct vm *vm, struct snag_vm_connection *connection, json_t *report)
{
    if (!connection || !snag_vm_report_valid(report)) {
        notice(vm, "No retained command report; use :reports");
        return;
    }
    report = json_incref(report);
    view(vm, VIEW_REPORT);
    struct vm_window *window = &vm->windows[vm->focus];
    memcpy(window->session_id, connection->session, sizeof(window->session_id));
    window->report = report;
    memcpy(window->anchor_key, snag_json_string(report, "id"), SNAG_ID_HEX_LEN + 1u);
    window->anchor_byte = 0u;
    window->load = LOAD_FIRST;
    notice(vm, "Command report  gg/G: first/last  :reports: earlier output  :history: session");
}

static bool
attach(struct vm *vm, const char *selector)
{
    if (*selector && !open_history(vm, selector)) return false;
    struct vm_window *window = &vm->windows[vm->focus];
    if (window->kind != VIEW_TRANSCRIPT) {
        command_error(vm, "Use :attach SESSION or Enter in the session picker");
        return false;
    }
    if (snag_session_host_supported()) {
        window->native = true;
        struct vm_native *native = vm->native;
        while (native && (native->window != window->id ||
            strcmp(native->session, window->session_id))) native = native->next;
        if (!native) {
            native = calloc(1u, sizeof(*native));
            if (!native) {
                window->native = false;
                command_error(vm, "Cannot allocate pane");
                return false;
            }
            snag_view_channel_init(&native->channel, -1);
            native->window = window->id;
            native->pending_input.max = SIZE_MAX;
            memcpy(native->session, window->session_id, sizeof(native->session));
            native->next = vm->native;
            vm->native = native;
        }
        if (native->recover_input) {
            window->native = false;
            command_error(vm,
                "Retained frontend input; :recover restores unsent text before :attach");
            return false;
        }
        if (window->launch) {
            native->phase = NATIVE_RECONCILE;
            vm->composer = vm->insert = true;
            notice(vm, "Starting owner; frontend input is retained until it is ready");
            changed(vm);
            return true;
        }
        struct snag_vm_connection *c = connection_for(vm, window->session_id, true);
        if (!c) { command_error(vm, "Cannot retain session controller"); return false; }
        if ((!c->control || !snag_view_channel_opened(&c->channel) ||
                (c->hello && !c->bound && !c->deadline)) &&
            snag_vm_connection_open(c, &vm->store, true) < 0) {
            window->native = false;
            command_error(vm, c->message);
            return false;
        }
        if (native->terminal && (snag_vm_terminal_fd(native->terminal) < 0 ||
            !snag_view_channel_opened(&native->channel))) {
            snag_view_channel_close(&native->channel);
            snag_vm_terminal_free(native->terminal);
            native->terminal = NULL;
            native->ready = native->authoritative = false;
            native->serial = native->acknowledged = 0u;
            native->revision = native->feedback_sequence = 0u;
            native->frontend_id[0] = 0;
            native->phase = NATIVE_READY;
        }
        if (!native->terminal && native->phase != NATIVE_READY) {
            native->phase = NATIVE_RECONCILE;
            vm->composer = vm->insert = true;
            notice(vm, "Reconciling saved drafts before opening the frontend");
            changed(vm);
            return true;
        }
        if (!native->terminal) {
#ifndef _WIN32
            int pair[2];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) {
                command_error(vm, "Cannot open frontend channel");
                return false;
            }
            if (snag_fd_cloexec(pair[0]) < 0 || snag_fd_cloexec(pair[1]) < 0 ||
                fcntl(pair[0], F_SETFL, O_NONBLOCK) < 0) {
                (void)close(pair[0]); (void)close(pair[1]);
                command_error(vm, "Cannot configure frontend channel");
                return false;
            }
            unsigned int rows = window->rectangle.rows ? window->rectangle.rows : 24u;
            unsigned int columns = window->rectangle.columns ? window->rectangle.columns : 80u;
            native->terminal = snag_vm_terminal_frontend(vm->program, pair[1], rows,
                columns, emit, vm);
            (void)close(pair[1]);
            if (!native->terminal) {
                (void)close(pair[0]);
                window->native = false;
                command_error(vm, "Cannot start standalone frontend");
                return false;
            }
            snag_view_channel_init(&native->channel, pair[0]);
            native->phase = NATIVE_TERMINAL;
#else
            command_error(vm, "Private frontend unavailable on this platform");
            return false;
#endif
        }
        window->load = LOAD_NONE;
        vm->composer = vm->insert = true;
        notice(vm, "INSERT  Esc: window navigation; :close detaches this frontend");
        changed(vm);
        return true;
    }
    struct snag_vm_connection *c = connection_for(vm, window->session_id, true);
    if (!c) { command_error(vm, "Cannot retain session connection"); return false; }
    if (!snag_session_host_supported() && !c->direct) {
        command_error(vm, "Use :session to start a stored session; "
            "attaching another process is unavailable");
        return false;
    }
    if (!c->bound && !c->direct && snag_vm_connection_open(c, &vm->store, true) < 0) {
        command_error(vm, c->message);
        return false;
    }
    notice(vm, c->message);
    changed(vm);
    return true;
}

static void
launch_owner(struct vm *vm, const char *id, const char *name)
{
    if (direct_session(vm)) {
        command_error(vm,
            "One live session per workspace on this host; quit it before starting another");
        return;
    }
    for (struct vm_launch *job = vm->launches; id && job; job = job->next) {
        if (job->fd >= 0 && !strcmp(job->session, id)) {
            vm->windows[vm->focus].launch = job->token;
            notice(vm, "This owner is already starting");
            return;
        }
    }
    struct vm_launch *job = calloc(1u, sizeof(*job));
    if (!job) { command_error(vm, "Cannot allocate session launch"); return; }
    job->fd = -1;
    snag_view_channel_init(&job->channel, -1);
    if (snag_session_host_supported())
        job->fd = snag_session_launch(vm->program, &vm->terminal, vm->store.root_path,
            id, name, &job->child);
    else job->direct = snag_app_direct_start(vm->program, vm->store.root_path,
        id, name, &job->channel);
    if (job->fd < 0 && !job->direct) {
        char error[256];
        (void)snprintf(error, sizeof(error), "Cannot launch owner: %s", strerror(errno));
        command_error(vm, error);
        free(job);
        return;
    }
    if (id) memcpy(job->session, id, sizeof(job->session));
    else view(vm, VIEW_SESSIONS);
    job->token = ++vm->next_launch;
    vm->windows[vm->focus].launch = job->token;
    job->next = vm->launches;
    vm->launches = job;
    detach_unused(vm);
    notice(vm, job->direct ? "Starting live session; this workspace owns its lifetime" :
        "Starting owner; workspace remains available. Closing it leaves the owner running.");
}

static void
session_request(struct vm *vm, const char *selector)
{
    const struct vm_window *window = &vm->windows[vm->focus];
    if (!*selector) selector = window->session_id[0] ? window->session_id :
        window->kind == VIEW_SESSIONS ? snag_json_string(selected_row(vm, window), "id") : NULL;
    if (!selector || !*selector) {
        command_error(vm, "Use :session SESSION_ID or select a session");
        return;
    }
    struct snag_session location;
    snag_session_init(&location);
    char error[256], id[SNAG_ID_HEX_LEN + 1u];
    bool live = false;
    int rc = snag_session_locate(&vm->store, &location, selector, NULL, NULL, error, sizeof(error));
    if (!rc) {
        memcpy(id, location.id, sizeof(id));
        live = snag_session_is_live(&vm->store, &location);
    }
    snag_session_close(&location);
    if (rc < 0) command_error(vm, error);
    else if (live) attach(vm, id);
    else if (open_history(vm, id)) launch_owner(vm, id, NULL);
}

static void
launch_result(struct vm *vm, struct vm_launch *job, const char *id, const char *message)
{
    refresh(vm);
    for (size_t i = 0u; i < vm->count; ++i) {
        if (vm->windows[i].launch != job->token) continue;
        vm->windows[i].launch = 0u;
        if (!id) continue;
        size_t focus = vm->focus;
        bool composer = vm->composer, insert = vm->insert;
        bool editing = vm->windows[i].native;
        vm->focus = i;
        if (job->direct) (void)open_history(vm, id);
        else attach(vm, id);
        vm->focus = focus;
        if (focus != i || editing) {
            vm->composer = composer;
            vm->insert = insert;
        }
    }
    notice(vm, message);
}

static bool
direct_step(struct vm *vm, struct vm_launch *job)
{
    char id[SNAG_ID_HEX_LEN + 1u], error[256];
    int status;
    enum snag_app_direct_state state = snag_app_direct_state(job->direct,
        id, error, sizeof(error), &status);
    if (!job->ready && state == SNAG_APP_DIRECT_READY) {
        memcpy(job->session, id, sizeof(job->session));
        struct snag_vm_connection *c = connection_for(vm, id, true);
        if (!c || snag_vm_connection_direct(c, &job->channel) < 0) {
            snag_app_direct_stop(job->direct);
            notice(vm, "Cannot connect the live session; waiting for shutdown");
        } else launch_result(vm, job, id,
            "Live session ready; :close hides it, :session quit stops it");
        job->ready = true;
    }
    if (state != SNAG_APP_DIRECT_FINISHED) return false;
    struct snag_vm_connection *c = connection_for(vm, job->session, false);
    /* Keep the endpoint until the client consumes the final queued EXIT. */
    if (c && snag_view_channel_opened(&c->channel)) return false;
    if (!job->ready) launch_result(vm, job, NULL, *error ? error : "Session startup stopped");
    else if (c && !c->exited) {
        c->exited = true;
        c->control = false;
        ++c->revision;
        notice(vm, *error ? error : status ? "Live session failed" : "Live session stopped");
    }
    snag_view_channel_close(&job->channel);
    snag_app_direct_free(job->direct);
    return true;
}

static void
launches_step(struct vm *vm)
{
    struct vm_launch **link = &vm->launches;
    while (*link) {
        struct vm_launch *job = *link;
        if (job->direct) {
            if (direct_step(vm, job)) {
                *link = job->next;
                free(job);
            } else link = &job->next;
            continue;
        }
        snag_session_launch_reap(&job->child);
        int rc = job->fd < 0 ? 0 : snag_session_packet_read(job->fd, &job->packet);
        if (rc) {
            (void)close(job->fd);
            job->fd = -1;
            const char *data = (const char *)job->packet.bytes + SNAG_SESSION_HEADER;
            size_t length = rc > 0 ? snag_session_packet_length(&job->packet) : 0u;
            bool ready = rc > 0 && snag_session_packet_type(&job->packet) == SNAG_SESSION_READY &&
                length == SNAG_ID_HEX_LEN;
            char id[SNAG_ID_HEX_LEN + 1u] = "";
            if (ready) {
                memcpy(id, data, length);
                ready = snag_hex_is_lower(id, SNAG_ID_HEX_LEN);
            }
            char message[512];
            if (ready) (void)snprintf(message, sizeof(message), "Session ready: %s", id);
            else if (rc > 0 && snag_session_packet_type(&job->packet) == SNAG_SESSION_ERROR)
                (void)snprintf(message, sizeof(message), "%.*s", (int)length, data);
            else (void)snprintf(message, sizeof(message),
                "Owner startup report lost; inspect :sessions before trying again");
            launch_result(vm, job, ready ? id : NULL, message);
        }
        if (job->fd < 0 && !job->child) {
            *link = job->next;
            free(job);
        } else link = &job->next;
    }
}

static int
classic_connect(void *opaque, const char *selector, char *selected, char *error, size_t size)
{
    struct vm *vm = opaque;
    struct snag_session location;
    snag_session_init(&location);
    int peer = -1;
    if (snag_session_locate(&vm->store, &location, selector, NULL, NULL, error, size) == 0) {
        peer = snag_session_endpoint_connect(location.dir_fd, location.dir_path);
        if (peer >= 0 && selected) memcpy(selected, location.id, sizeof(location.id));
        if (peer < 0) (void)snag_errorf(error, size,
            "No reachable native owner for %.8s: %s", location.id, strerror(errno));
    }
    snag_session_close(&location);
    return peer;
}

static void
classic_request(struct vm *vm, const char *selector)
{
    char id[SNAG_ID_HEX_LEN + 1u], error[256];
    if (!snag_session_host_supported()) {
        command_error(vm, "Classic attachment is unavailable on this host");
        return;
    }
    for (struct vm_native *native = vm->native; native; native = native->next)
        if (native->pending_input.len || json_array_size(native->pending_actions)) {
            command_error(vm, "Retained frontend input; :recover before classic attachment");
            return;
        }
    if (vm->classic_uncertain && vm->classic.bytes.len) {
        command_error(vm,
            "Saved classic input has an uncertain outcome; inspect history, then :recover");
        return;
    }
    const struct vm_window *window = &vm->windows[vm->focus];
    if (!*selector) selector = vm->classic.bytes.len ? vm->classic.session :
        window->session_id[0] ? window->session_id :
        window->kind == VIEW_SESSIONS ? snag_json_string(selected_row(vm, window), "id") : "";
    if (!selector || !*selector) {
        command_error(vm, "Use :classic SESSION_ID or select a session");
        return;
    }
    struct snag_session location;
    snag_session_init(&location);
    int found = snag_session_locate(&vm->store, &location, selector, NULL, NULL,
        error, sizeof(error));
    if (!found) memcpy(id, location.id, sizeof(id));
    snag_session_close(&location);
    if (found < 0) {
        command_error(vm, error);
        return;
    }
    if (vm->classic.bytes.len && strcmp(id, vm->classic.session)) {
        command_error(vm, "Queued classic input belongs to another session; :recover it first");
        return;
    }
    for (struct vm_native *native = vm->native; native; native = native->next)
        if (native->terminal && native->authoritative &&
            native_checkpoint(vm, native, true) < 0) {
            command_error(vm, "Cannot checkpoint frontend before classic attachment");
            return;
        }
    memset(vm->classic.command, 0, sizeof(vm->classic.command));
    struct snag_vm_connection *source = connection_for(vm, id, false);
    if (source && source->terminal_commands && source->rollout->terminal_result &&
        source->rollout->pending) {
        memcpy(vm->classic.command, source->instance, SNAG_ID_HEX_LEN);
        memcpy(vm->classic.command + SNAG_ID_HEX_LEN,
            snag_json_string(source->rollout->pending, "id"), SNAG_ID_HEX_LEN);
        source->rollout->terminal_auto = false;
    }
    memcpy(vm->classic.session, id, sizeof(id));
    vm->classic_pending = true;
    vm->classic_ready = false;
    /* Frontends hold no controller lease. Keep their screen and presentation
     * cursor while the ordinary attachment temporarily owns the terminal. */
    for (struct vm_native *native = vm->native; native; native = native->next)
        native->authoritative = false;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        snag_vm_connection_detach(c);
    notice(vm, "Saving owner drafts before classic attachment; /s d returns here");
    changed(vm);
}

static bool
native_recover(struct vm *vm)
{
    const struct vm_window *window = &vm->windows[vm->focus];
    struct vm_native *native = NULL;
    for (struct vm_native *n = vm->native; n; n = n->next) {
        if ((!n->pending_input.len && !json_array_size(n->pending_actions)) ||
            strcmp(n->session, window->session_id)) continue;
        if (n->window == window->id) { native = n; break; }
        bool present = false;
        for (size_t i = 0u; i < vm->count; ++i)
            present |= vm->windows[i].id == n->window;
        if (present) continue;
        if (native) {
            command_error(vm, "Multiple closed-pane inputs remain; inspect their workspace");
            return true;
        }
        native = n;
    }
    if (!native) return false;
    if (json_array_size(native->pending_actions) &&
        snag_view_channel_opened(&native->channel)) {
        command_error(vm, "Frontend commands still await owner receipts");
        return true;
    }
    struct snag_buf held = {.max = SIZE_MAX};
    const struct snag_buf *input = &native->pending_input;
    if (json_array_size(native->pending_actions)) {
        if (native_pending_text(native, &held) < 0) {
            snag_buf_free(&held);
            command_error(vm, "Cannot recover queued input; original input remains saved");
            return true;
        }
        input = &held;
    }
    struct snag_buf text = {.max = SNAG_MAX_DIRECT_PROMPT};
    for (size_t i = 0u; i < input->len;) {
        const unsigned char *bytes = input->data + i;
        uint32_t cp;
        size_t count = snag_utf8_decode(bytes, input->len - i, &cp);
        int rc;
        if (*bytes == '\r') { count = 1u; rc = snag_buf_putc(&text, '\n'); }
        else if (!count || (*bytes < 32u && *bytes != '\n' && *bytes != '\t') || *bytes == 127u) {
            count = 1u;
            rc = snag_buf_printf(&text, "\\x%02x", *bytes);
        } else rc = snag_buf_append(&text, bytes, count);
        if (rc < 0) {
            command_error(vm, "Cannot recover queued input; original bytes remain saved");
            snag_buf_free(&held);
            snag_buf_free(&text);
            return true;
        }
        i += count;
    }
    snag_buf_free(&held);
    struct snag_vm_connection *connection = connection_for(vm, native->session, true);
    struct snag_vm_buffer *buffer = connection ? connection->rollout : NULL;
    if (!buffer || snag_vm_draft_replace(buffer, buffer->draft.len, buffer->draft.len,
        (const char *)text.data, text.len) < 0) {
        command_error(vm, "Cannot recover queued input; original bytes remain saved");
    } else {
        snag_buf_reset(&native->pending_input);
        json_decref(native->pending_actions);
        native->pending_actions = NULL;
        native->recover_input = false;
        vm->composer = vm->insert = true;
        changed(vm);
        if (save(vm, NULL) == 0)
            notice(vm, "Frontend input recovered as unsent text; review before :attach");
    }
    snag_buf_free(&text);
    return true;
}

static bool
classic_recover(struct vm *vm)
{
    if (!vm->classic.bytes.len) return false;
    struct snag_buf text = {.max = SNAG_MAX_DIRECT_PROMPT};
    for (size_t i = 0u; i < vm->classic.bytes.len;) {
        const unsigned char *bytes = vm->classic.bytes.data + i;
        uint32_t cp;
        size_t count = snag_utf8_decode(bytes, vm->classic.bytes.len - i, &cp);
        int rc;
        if (*bytes == '\r') {
            count = 1u;
            rc = snag_buf_putc(&text, '\n');
        } else if (!count || (*bytes < 32u && *bytes != '\n' && *bytes != '\t') || *bytes == 127u) {
            count = 1u;
            rc = snag_buf_printf(&text, "\\x%02x", *bytes);
        } else rc = snag_buf_append(&text, bytes, count);
        if (rc < 0) {
            command_error(vm,
                "Recovered input exceeds the draft limit; classic input remains saved");
            snag_buf_free(&text);
            return true;
        }
        i += count;
    }
    if (open_history(vm, vm->classic.session)) {
        struct snag_vm_buffer *c = focused_buffer(vm);
        if (c && snag_vm_editor_end(c) == 0 && snag_vm_editor_replace(c,
            c->draft.len, c->draft.len, text.data, text.len) == 0) {
            (void)snag_vm_editor_end(c);
            snag_buf_reset(&vm->classic.bytes);
            vm->classic.session[0] = 0;
            vm->classic_uncertain = false;
            vm->composer = vm->insert = true;
            changed(vm);
            notice(vm, "Classic input recovered as unsent draft; review it before submitting");
            (void)save(vm, NULL);
        } else command_error(vm, "Cannot recover into this draft; classic input remains saved");
    }
    snag_buf_free(&text);
    return true;
}

static void
quit_sessions(struct vm *vm, bool all, bool force)
{
    struct snag_vm_connection *focused = focused_connection(vm);
    struct vm_launch *direct = direct_session(vm);
    bool any = false;
    for (struct vm_native *native = vm->native; native; native = native->next)
        if ((native->pending_input.len || json_array_size(native->pending_actions)) &&
            (all || (focused && !strcmp(native->session, focused->session)))) {
            command_error(vm, "Retained frontend input; :recover before stopping its owner");
            return;
        }
    /* Frontends own editors; this process retains the single controller lease. */
    if (!force || all) {
        for (struct vm_native *native = vm->native; native; native = native->next) {
            if (!native->terminal || !native->authoritative ||
                (!all && (!focused || strcmp(native->session, focused->session)))) continue;
            if (native_checkpoint(vm, native, true) < 0) {
                command_error(vm, errno == ENOTSUP ?
                    "Unsent draft without an exact chat route; :session quit! discards it" :
                    "Cannot inspect frontend draft or exact chat route; "
                    ":close preserves it, :session quit! discards it");
                return;
            }
        }
    }
    if (all) {
        for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
            if ((!c->bound || c->detaching) && !c->exited && !c->direct &&
                (c->instance[0] || c->control || snag_view_channel_opened(&c->channel))) {
                (void)snprintf(vm->message, sizeof(vm->message),
                    "Session %.8s is not controlled; :attach %s before quitting all sessions",
                    c->session, c->session);
                vm->dirty = true;
                vm->command_failed = true;
                return;
            }
        }
    }
    if (vm->classic.bytes.len && (all || vm->count == 1u || (focused &&
        !strcmp(focused->session, vm->classic.session)))) {
        if (!force) {
            command_error(vm, "Unsent classic input; :recover it, :close preserves it, "
                "or :session quit! discards it");
            return;
        }
        if (!all) {
            snag_buf_reset(&vm->classic.bytes);
            vm->classic_uncertain = false;
        }
    }
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if ((!c->bound && !(all && direct && !strcmp(c->session, direct->session))) ||
            (!all && c != focused)) continue;
        if (c->detaching) {
            command_error(vm, "Session is detaching; :attach it before requesting shutdown");
            return;
        }
        if (!force && (!c->terminal_drafts || c->terminal_unrouted)) {
            command_error(vm, !c->terminal_drafts ?
                "Owner cannot inspect terminal drafts; :classic to inspect, "
                ":close preserves them, :session quit! discards" :
                "Unsent owner draft without an exact chat route; :classic to inspect it");
            return;
        }
        if (!force && snag_vm_connection_unsaved(c)) {
            command_error(vm, "Unsent draft or unresolved submission; "
                ":close preserves it, :session quit! discards");
            return;
        }
        bool synchronizing = c->draft_wait != NULL;
        for (struct snag_vm_buffer *b = c->buffers; b; b = b->next) {
            if (!snag_vm_buffer_writable(b) ||
                !snag_vm_buffer_supported(b)) continue;
            synchronizing |= b->draft_get || !b->draft_ready || b->draft_dirty;
        }
        if (!force && c->drafts && synchronizing) {
            command_error(vm, "Waiting for the owner draft; retry quit after synchronization");
            return;
        }
    }
    if (all && save(vm, NULL) < 0) return;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if (!c->bound || (!all && c != focused)) continue;
        if (force && !all) snag_vm_connection_discard(c);
        if (snag_vm_connection_control(c, "quit") < 0) {
            command_error(vm, "Cannot request session shutdown");
            return;
        }
        any = true;
    }
    if (all && direct && !any) {
        snag_app_direct_stop(direct->direct);
        any = true;
    }
    if (any) {
        vm->quit_all = all;
        vm->quit_window = all ? 0u : vm->windows[vm->focus].id;
        notice(vm, direct ? "Waiting for live session shutdown" :
            "Waiting for session shutdown; :detach stops waiting");
        changed(vm);
    } else if (all) {
        if (save(vm, NULL) == 0) vm->quit = true;
    } else close_window(vm);
}

static void
load_history(struct vm *vm)
{
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[(vm->focus + i) % vm->count];
        /* The standalone frontend owns live presentation. Only an explicit
         * report request needs a catalogue read before leaving that frontend. */
        if (window->native && !window->report_catalog) continue;
        if (vm->scan.window == window->id) continue;
        if (window->report_catalog && window->rectangle.visible) {
            if (vm->page.generation && (i || !vm->page.window)) return;
            struct snag_vm_connection *c = connection_for(vm, window->session_id, false);
            struct snag_vm_read_request request = {.kind = SNAG_VM_READ_REPORTS,
                .known_reports = c ? c->reports : NULL};
            memcpy(request.session_id, window->session_id, sizeof(request.session_id));
            vm->page.generation = reader_request(vm, &vm->page, &request);
            if (!vm->page.generation) notice(vm, "Cannot start report catalogue read");
            vm->page.window = vm->page.generation ? window->id : 0u;
            vm->page.load = LOAD_NONE;
            window->report_catalog = false;
            window->load = LOAD_NONE;
            return;
        }
        if (!document_view(window) || !window->load || !window->rectangle.visible)
            continue;
        if (vm->page.generation && (i || !vm->page.window || window->load == LOAD_POLL)) return;
        struct snag_vm_read_request request = {
            .kind = window->kind == VIEW_REPORT ? SNAG_VM_READ_REPORT : SNAG_VM_READ_HISTORY,
            .report = window->report, .route = window->route, .project = true,
            .canonical = canonical_history(window),
            .verbosity = window->verbosity, .columns = window->rectangle.columns};
        memcpy(request.session_id, window->session_id, sizeof(request.session_id));
        request.previous = window->tail;
        request.trusted_tail = history_tail(
            connection_for(vm, window->session_id, false), &request.tail);
        if (window->visual.kind && window->visual_tail.next_seq) {
            request.tail = window->visual_tail;
            request.trusted_tail = request.pin_tail = true;
        }
        if (vm->motion_loading && !window->follow && vm->motion_origin.window == window->id &&
            vm->motion_origin.tail.next_seq) {
            request.tail = vm->motion_origin.tail;
            request.trusted_tail = request.pin_tail = true;
        }
        enum history_load load = window->load;
        if (load == LOAD_FIRST || load == LOAD_LAST || load == LOAD_REFRESH || load == LOAD_POLL)
            request.refresh = true;
        if (load == LOAD_POLL && window->visual.kind) {
            window->load = LOAD_NONE;
            continue;
        }
        if (load == LOAD_POLL) {
            request.if_changed = true;
            request.tail_only = !window->follow;
        }
        /* A lower verbosity may have skipped the anchor's entire page. Reload
         * from that source event when detail returns or the view is reflowed. */
        if ((load == LOAD_KEEP || load == LOAD_REFRESH) && window->anchor_seq &&
            (window->anchor_seq < window->begin.next_seq ||
             (window->end.next_seq && window->anchor_seq >= window->end.next_seq))) {
            load = LOAD_ANCHOR;
        }
        if (load == LOAD_LAST || load == LOAD_PREVIOUS ||
            load == LOAD_POLL || load == LOAD_KEEP_PREVIOUS) {
            request.reverse = true;
            if (load == LOAD_PREVIOUS || load == LOAD_KEEP_PREVIOUS)
                request.before_seq = window->begin.next_seq;
            if (load == LOAD_PREVIOUS || load == LOAD_KEEP_PREVIOUS)
                request.cursor = window->begin;
        } else if (load == LOAD_ANCHOR) request.start_seq = window->anchor_seq;
        else if (load == LOAD_NEXT || load == LOAD_KEEP_NEXT) request.cursor = window->end;
        else if (load == LOAD_KEEP || load == LOAD_REFRESH) request.cursor = window->begin;
        request.rows = window->document ? window->rectangle.rows : 0u;
        vm->page.generation = reader_request(vm, &vm->page, &request);
        if (!vm->page.generation) {
            if (vm->motion_loading && vm->motion_origin.window == window->id) cancel_search(vm);
            notice(vm, "Cannot start history read");
        }
        vm->page.window = vm->page.generation ? window->id : 0u;
        vm->page.load = load;
        window->load = LOAD_NONE;
        window->follow_at = snag_monotonic_ms() + 1000u;
        return;
    }
}

static void
detach_session(struct vm *vm)
{
    struct snag_vm_connection *connection = focused_connection(vm);
    if (!connection) {
        command_error(vm,
            "Select a session pane to detach; :workspace detach leaves the workspace");
        return;
    }
    if (connection->direct) {
        command_error(vm, "This session runs inside the workspace; "
            ":close hides it, :session quit stops it");
        return;
    }
    for (struct vm_native *native = vm->native; native; native = native->next)
        if (native->terminal && native->authoritative &&
            !strcmp(native->session, connection->session) &&
            native_checkpoint(vm, native, true) < 0) {
            command_error(vm, "Cannot preserve frontend draft before detach");
            return;
        }
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[i];
        if (!window->native || strcmp(window->session_id, connection->session)) continue;
        window->native = false;
        queue_history(vm, window, LOAD_LAST);
    }
    native_unused(vm);
    connection->control = false;
    snag_vm_connection_detach(connection);
    vm->composer = vm->insert = false;
    vm->quit_window = 0u;
    notice(vm, connection->quitting ? "Detached from pending session shutdown" :
        connection->detaching ? connection->message : "Session detached; owner continues running");
    changed(vm);
}

static void
window_verbosity(struct vm *vm, struct vm_window *window, unsigned int level)
{
    cancel_search(vm);
    if (window->visual.kind) notice(vm, "Visual selection ended; register preserved");
    window->visual.kind = SNAG_VM_SELECT_NONE;
    window->yank_motion = window->yank_after_load = false;
    window->verbosity = level;
    window->verbosity_set = true;
    queue_history(vm, window, LOAD_KEEP);
    changed(vm);
}

static void
command_single(struct vm *vm, const char *text)
{
    char *word = NULL, error[256];
    const char *rest;
    if (snag_irc_address_operand(text, &word, &rest, error, sizeof(error)) < 0) {
        command_error(vm, error);
        return;
    }
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (native->window != vm->windows[vm->focus].id || !native->unrouted) continue;
        /* An unrouted draft can only stay in its original frontend. Leave it
         * alive until its editor clears it or the user discards the session. */
        if (!strcmp(word, "session") && snag_string_in(rest, "quit quit!")) break;
        command_error(vm, "Unsent draft without an exact chat route; "
            "i to edit it, :session quit! discards it");
        free(word);
        return;
    }
    if (!strcmp(word, "workspace")) {
        if (!*rest) {
            (void)snprintf(vm->message, sizeof(vm->message), "%s  %s%s",
                vm->workspace->id[0] ? vm->workspace->id : "Unsaved workspace",
                vm->workspace->snapshot ? snag_json_string(vm->workspace->snapshot, "name") : "",
                vm->save_dirty ? "  [modified]" : "");
        } else if (!strcmp(rest, "detach") || !strcmp(rest, "d")) {
            detach_workspace(vm);
        } else if (!strcmp(rest, "save")) {
            vm->meaningful = true;
            if (save(vm, NULL) == 0) notice(vm, "Workspace saved");
        } else if (!strncmp(rest, "name ", 5u)) {
            char *name = NULL;
            const char *tail;
            if (snag_irc_address_operand(rest + 5u, &name, &tail, error, sizeof(error)) < 0)
                command_error(vm, error);
            else if (*tail) command_error(vm, "Quote a workspace name containing spaces");
            else if (save(vm, name) == 0) {
                vm->meaningful = true;
                notice(vm, "Workspace named and saved");
            }
            free(name);
        } else command_error(vm,
            "Use :workspace, :workspace save, :workspace name NAME, or :workspace detach");
    } else if (!strcmp(word, "draft")) {
        struct snag_vm_buffer *c = focused_buffer(vm);
        if (strcmp(rest, "local") && strcmp(rest, "owner"))
            command_error(vm, "Use :draft local or :draft owner to resolve a draft conflict");
        else if (!c || snag_vm_draft_choose(c, !strcmp(rest, "local")) < 0)
            command_error(vm, "No ready draft conflict; recover any retained submission first");
        else {
            notice(vm, c->message);
            changed(vm);
        }
    } else if (!strcmp(word, "sessions") &&
        (!strcmp(rest, "quit") || !strcmp(rest, "quit!"))) {
        quit_sessions(vm, true, rest[4] == '!');
    } else if (!strcmp(word, "reports")) {
        struct snag_vm_connection *c = focused_connection(vm);
        if (*rest || !c) command_error(vm, "Use :reports in a session window");
        else {
            view(vm, VIEW_REPORTS);
            memcpy(vm->windows[vm->focus].session_id, c->session, sizeof(c->session));
            vm->windows[vm->focus].report_catalog = true;
            notice(vm, "Command reports  Enter: open  :history: return to session");
        }
    } else if (!strcmp(word, "report")) {
        struct snag_vm_connection *c = focused_connection(vm);
        if (!c || strlen(rest) > SNAG_ID_HEX_LEN) {
            command_error(vm, "No retained command report; use :reports");
        } else {
            struct vm_window *window = &vm->windows[vm->focus];
            memcpy(window->report_selector, rest, strlen(rest) + 1u);
            window->report_catalog = window->report_open_pending = true;
            vm->composer = vm->insert = false;
            notice(vm, "Reading retained report catalogue");
        }
    } else if (!strcmp(word, "history")) {
        char id[SNAG_ID_HEX_LEN + 1u];
        memcpy(id, vm->windows[vm->focus].session_id, sizeof(id));
        if (*rest || *id) open_history(vm, *rest ? rest : id);
        else command_error(vm, "Use :history SESSION_ID");
    }
    else if (!strcmp(word, "attach")) attach(vm, rest);
    else if (!strcmp(word, "session")) {
        if (!strcmp(rest, "d") || !strcmp(rest, "detach")) detach_session(vm);
        else if (!strcmp(rest, "quit") || !strcmp(rest, "quit!"))
            quit_sessions(vm, false, rest[4] == '!');
        else session_request(vm, rest);
    }
    else if (!strcmp(word, "new")) {
        char *name = NULL;
        const char *tail = "";
        if (*rest && snag_irc_address_operand(rest, &name, &tail, error, sizeof(error)) < 0)
            command_error(vm, error);
        else if (*tail || (name && !snag_session_name_valid(name)))
            command_error(vm, "Use :new [NAME]; quote a name containing spaces");
        else launch_owner(vm, NULL, name);
        free(name);
    } else if (!strcmp(word, "verbosity")) {
        struct vm_window *window = &vm->windows[vm->focus];
        uint64_t level;
        if (window->kind != VIEW_TRANSCRIPT || snag_parse_count(rest, &level) < 0 ||
            level > SNAG_VERBOSITY_MAX) command_error(vm, "Use :verbosity 0..6 in a transcript");
        else {
            window_verbosity(vm, window, (unsigned int)level);
        }
    } else if (!strcmp(word, "set")) {
        if (!strcmp(rest, "ignorecase") || !strcmp(rest, "noignorecase")) {
            cancel_search(vm);
            vm->ignorecase = !strcmp(rest, "ignorecase");
            notice(vm, vm->ignorecase ? "ignorecase: Unicode case folding" : "noignorecase");
        } else if (!strcmp(rest, "mouse") || !strcmp(rest, "nomouse")) {
            vm->mouse = !strcmp(rest, "mouse");
            vm->mouse_down = false;
            notice(vm, vm->mouse ? "mouse: click, drag, scroll and resize" :
                "nomouse: terminal selection enabled");
        } else command_error(vm, "Use :set ignorecase/noignorecase or :set mouse/nomouse");
    } else if (!strcmp(word, "classic")) classic_request(vm, rest);
    else if (!strcmp(word, "buffer") || !strcmp(word, "b")) buffer_select(vm, rest);
    else if (!strcmp(word, "split") || !strcmp(word, "sp") ||
        !strcmp(word, "vsplit") || !strcmp(word, "vsp")) {
        size_t count = vm->count;
        split(vm, word[0] == 'v' ? SNAG_VM_VERTICAL : SNAG_VM_HORIZONTAL);
        if (vm->count > count && *rest) buffer_select(vm, rest);
    }
    else if (*rest) command_error(vm, "Unexpected command argument");
    else if (snag_string_in(word, "close q q!")) close_window(vm);
    else if (!strcmp(word, "qa!")) {
        quit_sessions(vm, true, true);
    }
    else if (snag_string_in(word, "qa x wq")) detach_workspace(vm);
    else if (!strcmp(word, "w")) {
        vm->meaningful = true;
        if (save(vm, NULL) == 0) notice(vm, "Workspace saved");
    }
    else if (!strcmp(word, "detach")) {
        detach_session(vm);
    } else if (!strcmp(word, "recover") && native_recover(vm)) {
        /* Saved terminal controls become unsent text, never input replay. */
    } else if (!strcmp(word, "recover") && classic_recover(vm)) {
        /* The original destination owns recovered input. */
    } else if (!strcmp(word, "recover")) {
        struct snag_vm_buffer *c = focused_buffer(vm);
        struct snag_vm_buffer *pending = submission_from(vm, c);
        if (!pending && c && !c->draft.len) {
            for (struct snag_vm_connection *owner = vm->connections; owner; owner = owner->next) {
                for (struct snag_vm_buffer *b = owner->buffers; b; b = b->next) {
                    struct snag_vm_buffer *source = submission_source(vm, b);
                    if (!b->pending || b->request_window != vm->windows[vm->focus].id ||
                        !source || source->connection != c->connection) continue;
                    if (pending) {
                        command_error(vm, "Multiple submissions belong to this window; "
                            "select the original conversation to recover");
                        free(word);
                        return;
                    }
                    pending = b;
                }
            }
            if (pending) c = submission_source(vm, pending);
        }
        if (!pending || snag_vm_buffer_recover(pending, c) < 0)
            command_error(vm,
                "Recovery needs an empty draft and a resolved or disconnected submission");
        else {
            struct vm_window *window = &vm->windows[vm->focus];
            json_decref(window->route);
            window->route = json_is_string(c->route) ? NULL : json_incref(c->route);
            for (struct vm_native *native = vm->native; native; native = native->next) {
                if (native->window != window->id) continue;
                native->authoritative = native->ready = false;
                native->revision = UINT64_MAX;
            }
            vm->composer = !window->native;
            notice(vm, c->message);
            changed(vm);
        }
    } else if (!strcmp(word, "buffers")) {
        if (buffer_catalog(vm) == 0) view(vm, VIEW_BUFFERS);
    } else if (!strcmp(word, "bnext") || !strcmp(word, "bn")) buffer_cycle(vm, false);
    else if (!strcmp(word, "bprevious") || !strcmp(word, "bp")) buffer_cycle(vm, true);
    else if (!strcmp(word, "sessions")) {
        view(vm, VIEW_SESSIONS);
        refresh(vm);
    }
    else if (!strcmp(word, "workspaces")) {
        refresh(vm);
        view(vm, VIEW_WORKSPACES);
    } else if (!strcmp(word, "help")) view(vm, VIEW_HELP);
    else command_error(vm, "Unknown workspace command; use :help");
    detach_unused(vm);
    free(word);
    vm->dirty = true;
}

static void
command(struct vm *vm, const char *text)
{
    struct snag_command_line commands;
    if (snag_command_line_parse(text, strlen(text), ':', &commands) < 0) {
        command_error(vm, commands.error ? commands.error : "Cannot retain command chain");
        snag_buf_free(&commands.parts);
        return;
    }
    size_t offset = 0u;
    for (size_t i = 0u; i < commands.count; ++i) {
        const char *part = (const char *)commands.parts.data + offset;
        offset += strlen(part) + 1u;
        vm->command_failed = false;
        command_single(vm, part);
        if (vm->command_failed || vm->quit || vm->quit_all || vm->detach_exit ||
            vm->quit_window || vm->classic_pending || vm->switch_workspace || stopped ||
            !strcmp(part, "session d") || !strcmp(part, "session detach") ||
            !strcmp(part, "detach")) break;
    }
    snag_buf_free(&commands.parts);
}

static json_t *
view_rows(struct vm *vm, const struct vm_window *window)
{
    struct snag_vm_connection *c = connection_for(vm, window->session_id, false);
    if (window->kind == VIEW_REPORTS) return c ? c->reports : NULL;
    if (window->kind == VIEW_BUFFERS) return vm->buffers;
    return window->kind == VIEW_SESSIONS ? vm->sessions : vm->workspaces;
}

static bool
matches(const struct vm_window *window, const json_t *row)
{
    const char *filter = window->filter;
    if (!filter || !*filter) return true;
    const char *id = snag_json_string(row, "id"), *name = snag_json_string(row, "name");
    const char *command = snag_json_string(row, "command");
    const char *session = snag_json_string(row, "session_name");
    const char *identity = snag_json_string(json_object_get(row, "route"), "identity");
    if ((id && strstr(id, filter)) || (name && strstr(name, filter)) ||
        (command && strstr(command, filter)) || (identity && strstr(identity, filter)) ||
        (session && strstr(session, filter))) return true;
    json_t *cells = json_object_get(row, "cells");
    for (size_t i = 0u; i < json_array_size(cells); ++i) {
        const char *cell = json_string_value(json_array_get(cells, i));
        if (cell && strstr(cell, filter)) return true;
    }
    return false;
}

static size_t
row_count(struct vm *vm, const struct vm_window *window)
{
    if (document_view(window)) return snag_vm_document_rows(window->document);
    if (window->kind == VIEW_HELP) return sizeof(help_rows) / sizeof(help_rows[0]);
    size_t count = window->kind == VIEW_SESSIONS ? 1u : 0u;
    json_t *rows = view_rows(vm, window);
    for (size_t i = 0u; i < json_array_size(rows); ++i)
        if (matches(window, json_array_get(rows, i))) ++count;
    return count;
}

static json_t *
selected_row(struct vm *vm, const struct vm_window *window)
{
    if (window->kind == VIEW_SESSIONS && !window->selected) return NULL;
    json_t *rows = view_rows(vm, window);
    size_t visible = window->kind == VIEW_SESSIONS ? 1u : 0u;
    for (size_t i = 0u; i < json_array_size(rows); ++i) {
        json_t *row = json_array_get(rows, i);
        if (matches(window, row) && visible++ == window->selected) return row;
    }
    return NULL;
}

static void
selection(struct vm *vm, size_t at)
{
    cancel_search(vm);
    struct vm_window *window = &vm->windows[vm->focus];
    size_t count = row_count(vm, window);
    window->selected = !count ? 0u : at < count ? at : count - 1u;
    if (document_view(window)) {
        if (window->selected + 1u < count || window->end.next_seq < window->tail.next_seq)
            window->follow = false;
        remember_anchor(window);
        changed(vm);
        return;
    }
    const char *id = window->kind == VIEW_HELP ? NULL :
        snag_json_string(selected_row(vm, window), "id");
    (void)snprintf(window->selected_id, sizeof(window->selected_id), "%s", id ? id : "");
    vm->dirty = true;
    if (count) changed(vm);
}

static void
move(struct vm *vm, bool down, size_t amount)
{
    struct vm_window *window = &vm->windows[vm->focus];
    size_t at = window->selected, count = row_count(vm, window);
    if (window->kind == VIEW_TRANSCRIPT) {
        if (!down && !at && window->begin.next_seq > 1u) {
            window->follow = false;
            queue_history(vm, window, LOAD_PREVIOUS);
            return;
        }
        if (down && (!count || at + 1u >= count) && window->end.next_seq < window->tail.next_seq) {
            queue_history(vm, window, LOAD_NEXT);
            return;
        }
    }
    selection(vm, down ? amount > SIZE_MAX - at ? SIZE_MAX : at + amount :
        at > amount ? at - amount : 0u);
}

static void
focus_direction(struct vm *vm, unsigned int key)
{
    const struct snag_vm_rectangle *from = &vm->windows[vm->focus].rectangle;
    size_t best = vm->focus;
    uint64_t distance = UINT64_MAX;
    for (size_t i = 0u; i < vm->count; ++i) {
        const struct snag_vm_rectangle *to = &vm->windows[i].rectangle;
        bool horizontal = key == 'h' || key == 'l';
        unsigned int from_start = horizontal ? from->column : from->row;
        unsigned int from_size = horizontal ? from->columns : from->rows;
        unsigned int to_start = horizontal ? to->column : to->row;
        unsigned int to_size = horizontal ? to->columns : to->rows;
        unsigned int from_cross = horizontal ? from->row : from->column;
        unsigned int from_extent = horizontal ? from->rows : from->columns;
        unsigned int to_cross = horizontal ? to->row : to->column;
        unsigned int to_extent = horizontal ? to->rows : to->columns;
        bool backward = key == 'h' || key == 'k';
        if (!to->visible || (backward ? to_start + to_size > from_start :
            to_start < from_start + from_size) ||
            to_cross >= from_cross + from_extent || from_cross >= to_cross + to_extent)
            continue;
        uint64_t gap = backward ? from_start - to_start - to_size :
            to_start - from_start - from_size;
        size_t cursor = horizontal ? vm->cursor_row : vm->cursor_column;
        if (cursor < from_cross || cursor >= from_cross + from_extent)
            cursor = from_cross + from_extent / 2u;
        uint64_t cross = cursor < to_cross ? to_cross - cursor :
            cursor >= to_cross + to_extent ? cursor - to_cross - to_extent + 1u : 0u;
        uint64_t score = gap * (vm->grid.rows + vm->grid.columns + 1u) + cross;
        if (score < distance) {
            distance = score;
            best = i;
        }
    }
    if (best != vm->focus) {
        cancel_search(vm);
        vm->focus = best;
        changed(vm);
    }
}

static int
insert_command(struct vm *vm, const void *text, size_t size)
{
    free(vm->completion_prefix);
    vm->completion_prefix = NULL;
    if (snag_buf_reserve(&vm->command, size) < 0) {
        notice(vm, "Command is too long");
        return 0;
    }
    memmove(vm->command.data + vm->command_cursor + size,
        vm->command.data + vm->command_cursor, vm->command.len - vm->command_cursor);
    memcpy(vm->command.data + vm->command_cursor, text, size);
    vm->command.len += size;
    vm->command_cursor += size;
    vm->dirty = true;
    return 0;
}

static int
complete_command(struct vm *vm, bool previous)
{
    static const char *const choices[] = {
        "attach", "b", "bn", "bnext", "bp", "bprevious", "buffer", "buffers",
        "classic", "close", "detach", "draft", "help", "history", "new",
        "q", "q!", "qa", "qa!", "w", "x", "wq", "recover", "report", "reports", "session",
        "sessions", "set", "sp", "split", "verbosity", "vsp", "vsplit",
        "workspace", "workspaces", "draft local", "draft owner", "session detach",
        "session quit", "session quit!", "sessions quit", "sessions quit!",
        "set ignorecase", "set mouse", "set noignorecase", "set nomouse",
        "verbosity 0", "verbosity 1", "verbosity 2", "verbosity 3", "verbosity 4",
        "verbosity 5", "verbosity 6", "workspace detach", "workspace name", "workspace save"
    };
    size_t count = sizeof(choices) / sizeof(*choices);
    bool first = !vm->completion_prefix;
    if (first) {
        vm->completion_prefix = malloc(vm->command_cursor + 1u);
        if (!vm->completion_prefix) return -1;
        if (vm->command_cursor)
            memcpy(vm->completion_prefix, vm->command.data, vm->command_cursor);
        vm->completion_prefix[vm->command_cursor] = '\0';
    }
    size_t start = snag_command_start(vm->completion_prefix, strlen(vm->completion_prefix));
    if (vm->completion_prefix[start] == ':') ++start;
    const char *prefix = vm->completion_prefix + start;
    size_t length = strlen(prefix);
    bool argument = strchr(prefix, ' ') != NULL;
    size_t index = first ? (previous ? 0u : count - 1u) : vm->completion_index;
    for (size_t i = 0u; i < count; ++i) {
        index = previous ? (index ? index - 1u : count - 1u) : (index + 1u) % count;
        const char *choice = choices[index];
        if (argument != (strchr(choice, ' ') != NULL) ||
            strncmp(choice, prefix, length)) continue;
        size_t size = strlen(choice), at = vm->command_cursor - start;
        if (size > at && snag_buf_reserve(&vm->command, size - at) < 0) return -1;
        memmove(vm->command.data + start + size, vm->command.data + start + at,
            vm->command.len - start - at);
        memcpy(vm->command.data + start, choice, size);
        vm->command.len = vm->command.len - at + size;
        vm->command_cursor = start + size;
        vm->completion_index = index;
        vm->dirty = true;
        return 0;
    }
    notice(vm, "No command completion matches");
    return 0;
}

static struct snag_vm_buffer *
single_command_buffer(struct vm *vm, struct snag_vm_buffer *source, const char *text)
{
    size_t verb = strcspn(text, " \t\r\n");
    const char *commands[] = {"/query", "/msg", "/notice", "/chat", "/join", "/part",
        "/connections"};
    bool addressed = false;
    for (size_t i = 0u; i < sizeof(commands) / sizeof(*commands); ++i)
        if (strlen(commands[i]) == verb && !strncmp(text, commands[i], verb)) addressed = true;
    if (!addressed) return source;
    char *operand = NULL;
    const char *rest;
    char error[256];
    if (snag_irc_address_operand(text + verb, &operand, &rest, error, sizeof(error)) < 0)
        return source;
    bool connection = verb == 12u;
    struct snag_irc_address address;
    int parsed = snag_irc_address_parse(&address, operand,
        connection ? SNAG_IRC_BUFFER_ADDRESS : SNAG_IRC_MESSAGE_ADDRESS, error, sizeof(error));
    bool numbered = connection && !strchr(operand, '/') &&
        strspn(operand, "0123456789") == strlen(operand);
    free(operand);
    if (parsed < 0 || !address.session[0] || numbered) return source;
    struct snag_session location;
    snag_session_init(&location);
    struct snag_vm_buffer *result = NULL;
    if (locate_buffer_session(vm, &location, address.session, error, sizeof(error)) < 0) {
        if (connection && address.kind == SNAG_IRC_TRANSCRIPT) result = source;
        else notice(vm, error);
    } else if (!strcmp(location.id, source->connection->session)) {
        result = source;
    } else {
        struct snag_vm_connection *target = connection_for(vm, location.id, false);
        if (!target || !target->bound || target->detaching || target->quitting) {
            (void)snprintf(error, sizeof(error),
                "Addressed session is read-only; :attach %s in another split before sending",
                location.id);
            notice(vm, error);
        } else if (!target->commands) {
            notice(vm, "Addressed owner needs :classic for slash commands");
        } else result = target->rollout;
    }
    snag_session_close(&location);
    return result;
}

static struct snag_vm_buffer *
command_buffer(struct vm *vm, struct snag_vm_buffer *source, const char *text)
{
    struct snag_command_line commands;
    if (snag_command_line_parse(text, strlen(text), '/', &commands) < 0) {
        snag_buf_free(&commands.parts);
        return source;
    }
    struct snag_vm_buffer *target = source;
    size_t offset = 0u;
    for (size_t i = 0u; i < commands.count; ++i) {
        const char *part = (const char *)commands.parts.data + offset;
        offset += strlen(part) + 1u;
        if (commands.chained && !strncmp(part, "/search", 7u) &&
            (!part[7] || isspace((unsigned char)part[7]))) {
            notice(vm, "Use the pane's /search command separately from owner commands");
            target = NULL;
            break;
        }
        struct snag_vm_buffer *next = single_command_buffer(vm, target, part);
        if (!next) { target = NULL; break; }
        if (i && next != target) {
            notice(vm, "A command chain belongs to one session; select its pane before submitting");
            target = NULL;
            break;
        }
        target = next;
    }
    snag_buf_free(&commands.parts);
    return target;
}

static void
submit_draft(struct vm *vm, bool queued)
{
    struct snag_vm_buffer *c = focused_buffer(vm);
    if (!c) return;
    if (submission_from(vm, c)) {
        notice(vm, "Previous submission still retained; inspect its receipt");
        return;
    }
    const char *text = c->draft.len ? (const char *)c->draft.data : "";
    if (*text && json_is_object(c->route) && !json_object_get(c->route, "peer") &&
        !json_object_get(c->route, "room") && !snag_prompt_command(text)) {
        notice(vm, "Connection text needs an explicit target; use /query, /chat or /msg");
        return;
    }
    const char *query = snag_workspace_search(text, strlen(text));
    if (query) {
        if (c->pending || c->draft_conflict) {
            notice(vm, "Resolve the retained submission or draft conflict first");
            return;
        }
        bool entry = !*query;
        if (!entry) search(vm, query, false, true);
        if (!entry && !vm->searching) return;
        if (snag_vm_editor_replace(c, 0u, c->draft.len, NULL, 0u) < 0) {
            notice(vm, "Cannot clear search command draft");
            return;
        }
        vm->composer = vm->insert = false;
        if (entry) {
            vm->mode = '/';
            vm->search_command = true;
            snag_buf_reset(&vm->command);
            vm->command_cursor = 0u;
            notice(vm, "command › /search");
        }
        changed(vm);
        return;
    }
    struct snag_vm_buffer *target = command_buffer(vm, c, text);
    if (!target) return;
    if (target != c && submission_from(vm, target)) {
        notice(vm, "Addressed composer has a retained submission; inspect its receipt");
        return;
    }
    if (snag_vm_buffer_prepare(target, c, vm->windows[vm->focus].id, queued,
        vm->windows[vm->focus].verbosity, false, false) < 0) {
        notice(vm, errno == ENOTSUP ? !snag_vm_buffer_supported(target) ?
            "This owner does not support this conversation input" :
            snag_command_chained(text, strlen(text)) && !target->connection->command_chains ?
            "Chained commands need an updated owner; exit and resume the session" :
            "This owner needs :classic for slash commands" :
            target->pending ? "Addressed composer has a retained submission; inspect its receipt" :
            c->draft_conflict ? "Resolve the draft conflict with :draft local or :draft owner" :
            !target->connection->bound ? "Read-only session; :attach to submit" : "Draft is empty");
        return;
    }
    changed(vm);
    if (save(vm, NULL) < 0) return;
    if (snag_vm_buffer_send(target) < 0) notice(vm, "Submission was not sent; :recover its text");
    else {
        struct vm_window *window = &vm->windows[vm->focus];
        window->follow = true;
        queue_history(vm, window, LOAD_LAST);
        notice(vm, target->message);
    }
}

static int
native_broker_step(struct vm *vm, struct vm_native *native)
{
    struct snag_vm_connection *c = connection_for(vm, native->session, false);
    if (!c || !c->bound || !c->state) return 0;
    struct snag_view_channel *channel = &native->channel;
    uint64_t now = snag_monotonic_ms();
    if ((channel->read_deadline && now >= channel->read_deadline) ||
        (channel->write_deadline && now >= channel->write_deadline))
        return snag_errno(ETIMEDOUT);
    if (channel->output && snag_view_channel_write(channel) < 0) return -1;
    json_t *message = NULL;
    int rc = 0;
    if (json_array_size(native->pending_actions) && native_receiving(c) && !c->channel.output) {
        message = json_incref(json_array_get(native->pending_actions, 0u));
        if (json_array_remove(native->pending_actions, 0u) < 0) {
            json_decref(message);
            return -1;
        }
        if (!json_array_size(native->pending_actions)) {
            json_decref(native->pending_actions);
            native->pending_actions = NULL;
        }
        rc = 1;
    } else rc = snag_view_channel_read(channel, &message);
    /* Capture frontend feedback and checkpoints without an owner receipt.
     * Queue submissions until their predecessor's draft is reconciled, while
     * continuing to drain later feedback on this same duplex channel. */
    const char *type = snag_json_string(message, "type");
    if (rc > 0 && type && !strcmp(type, "input") &&
        (!native_receiving(c) || c->channel.output)) {
        if (!native->pending_actions) native->pending_actions = json_array();
        if (!native->pending_actions) {
            json_decref(message);
            return -1;
        }
        if (json_array_append_new(native->pending_actions, message) < 0) return -1;
        message = NULL;
        rc = 0;
        changed(vm);
    }
    if (rc < 0) return -1;
    if (rc > 0) {
        uint64_t serial;
        if (type && !strcmp(type, "frame") &&
            snag_json_integer_u64(message, "serial", &serial) == 0 &&
            serial == native->serial) {
            native->acknowledged = serial;
            native->ready = true;
            uint64_t audio;
            if (snag_json_integer_u64(message, "audio", &audio) == 0 &&
                audio == native->audio_sent) {
                native->audio_ready = audio;
            }
            vm->dirty = true;
        } else if (type && !strcmp(type, "feedback")) {
            const char *kind = snag_json_string(message, "kind");
            const char *label = snag_json_string(message, "label");
            const char *text = snag_json_string(message, "text");
            json_t *origin = json_object_get(message, "origin");
            const char *id = snag_json_string(origin, "frontend");
            uint64_t event;
            json_t *route = json_object_get(message, "route");
            if (json_is_null(route)) route = NULL;
            struct snag_vm_buffer *source = snag_vm_buffer_get(c, route, true);
            if (!source || !c->feedback_origin_supported || !label || !text || !kind ||
                !snag_string_in(kind, "choices cancelled echo local") || !id ||
                strlen(id) != SNAG_ID_HEX_LEN || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
                snag_json_integer_u64(origin, "event", &event) < 0 ||
                event != native->feedback_sequence + 1u || event > INT64_MAX ||
                (native->frontend_id[0] && strcmp(id, native->frontend_id))) rc = -1;
            else {
                rc = snag_vm_buffer_feedback(source, !strcmp(kind, "choices") ?
                    SNAG_TERM_CHOICES : !strcmp(kind, "echo") ? SNAG_TERM_ECHO :
                    !strcmp(kind, "local") ? SNAG_TERM_LOCAL_FEEDBACK :
                    SNAG_TERM_CANCELLED, label, text);
                if (!rc) {
                    json_t *feedback = json_array_get(c->feedback,
                        json_array_size(c->feedback) - 1u);
                    if (json_object_set(feedback, "origin", origin) < 0) rc = -1;
                    else {
                        memcpy(native->frontend_id, id, sizeof(native->frontend_id));
                        native->feedback_sequence = event;
                    }
                }
            }
        } else if (type && !strcmp(type, "editors")) {
            if (native->authoritative) {
                rc = native_drafts(vm, native, c, json_object_get(message, "snapshot"));
                if (rc >= 0) { changed(vm); rc = 0; }
            }
        } else if (type && !strcmp(type, "input")) {
            uint64_t action, verbosity;
            const json_t *value = json_object_get(message, "text");
            const char *text = json_string_value(value);
            size_t length = json_string_length(value);
            json_t *route = json_object_get(message, "route");
            if (json_is_null(route)) route = NULL;
            struct snag_vm_buffer *source = snag_vm_buffer_get(c, route, true);
            if (!text || length > SNAG_MAX_DIRECT_PROMPT || strlen(text) != length ||
                !snag_utf8_valid((const unsigned char *)text, length, true) || !source ||
                snag_json_integer_u64(message, "action", &action) < 0 ||
                snag_json_integer_u64(message, "verbosity", &verbosity) < 0 ||
                verbosity > SNAG_VERBOSITY_MAX ||
                !json_is_boolean(json_object_get(message, "echoed")) ||
                !json_is_boolean(json_object_get(message, "local"))) rc = -1;
            else if (action == SNAG_TERM_SUBMIT && snag_workspace_search(text, length)) {
                /* Navigation belongs to the submitting pane, not the owner or
                 * whichever pane received focus while this action was in flight. */
                /* Earlier editor snapshots are ordered before this action.
                 * Its frontend now waits for readiness, so another terminal
                 * checkpoint here would wait on the command being handled. */
                if (snag_vm_draft_replace(source, 0u, source->draft.len,
                        text, length) < 0) rc = -1;
                else {
                    for (size_t i = 0u; i < vm->count; ++i) {
                        struct vm_window *window = &vm->windows[i];
                        if (window->id != native->window) continue;
                        size_t focus = vm->focus;
                        bool insert = vm->insert, composer = vm->composer;
                        char mode = vm->mode;
                        vm->focus = i;
                        window->native = false;
                        native->authoritative = false;
                        submit_draft(vm, false);
                        vm->focus = focus;
                        if (focus != i) {
                            vm->insert = insert;
                            vm->composer = composer;
                            vm->mode = mode;
                        }
                        break;
                    }
                }
            } else if ((action == SNAG_TERM_SUBMIT || action == SNAG_TERM_QUEUE) &&
                *text && json_is_object(source->route) &&
                !json_object_get(source->route, "peer") &&
                !json_object_get(source->route, "room") && !snag_prompt_command(text)) {
                rc = snag_vm_draft_replace(source, 0u, source->draft.len, text, length);
                if (!rc) {
                    native->authoritative = native->ready = false;
                    native->revision = UINT64_MAX;
                    notice(vm, "Connection text needs an explicit target; "
                        "use /query, /chat or /msg");
                    changed(vm);
                }
            } else if (action == SNAG_TERM_SUBMIT || action == SNAG_TERM_QUEUE) {
                for (size_t i = 0u; i < vm->count; ++i) {
                    struct vm_window *window = &vm->windows[i];
                    if (window->id != native->window) continue;
                    window->follow = true;
                    window->native_offset = 0u;
                    window->native_select = false;
                }
                if (snag_vm_draft_replace(source, 0u, source->draft.len, text, strlen(text)) < 0)
                    rc = -1;
                else {
                    struct snag_vm_buffer *target = command_buffer(vm, source, text);
                    if (!target) {
                        /* The ordinary editor consumed Enter. Restore its retained
                         * draft through the same frame used for a focus handoff. */
                        native->authoritative = native->ready = false;
                        native->revision = UINT64_MAX;
                        changed(vm);
                        rc = 0;
                    } else if (snag_vm_buffer_prepare(target, source, native->window,
                            action == SNAG_TERM_QUEUE, (unsigned int)verbosity,
                            json_is_true(json_object_get(message, "echoed")),
                            json_is_true(json_object_get(message, "local"))) < 0) rc = -1;
                    else {
                        json_t *capture = json_object_get(message, "capture");
                        json_t *forwarded = target->connection != c ?
                            snag_ui_input_capture_forward(capture, target->connection->state,
                                text) :
                            json_incref(capture);
                        int captured = target->connection->input_capture && forwarded ?
                            json_object_set(target->pending, "capture", forwarded) : -1;
                        json_decref(forwarded);
                        if (captured < 0) {
                            json_decref(message);
                            return snag_errno(ENOTSUP);
                        }
                        changed(vm);
                        /* This exact input is already captured. Do not wait for another
                         * editor checkpoint while servicing its bounded duplex channel. */
                        if (save_snapshot(vm, NULL) < 0 || snag_vm_buffer_send(target) < 0)
                            rc = -1;
                    }
                }
            } else if (action == SNAG_TERM_UPLOAD) {
                struct snag_vm_buffer *buffer = c->rollout;
                rc = snag_vm_buffer_upload(buffer, native->window, !strcmp(text, "trz -d"));
                if (!rc) {
                    changed(vm);
                    /* The editor checkpoint precedes this action on the same channel. */
                    if (save_snapshot(vm, NULL) < 0 || snag_vm_buffer_send(buffer) < 0) rc = -1;
                }
            } else if (action == SNAG_TERM_CANCEL) {
                /* The ordinary editor cleared its draft. Only an empty active
                 * editor emits INTERRUPT and cancels the owner's request. */
                rc = 0;
            } else if (action == SNAG_TERM_DICTATE_DONE || action == SNAG_TERM_DICTATE_CANCEL) {
                rc = snag_vm_connection_input_control(c, (enum snag_term_action)action,
                    json_object_get(message, "capture"));
            } else if (action == SNAG_TERM_INTERRUPT)
                rc = snag_vm_connection_control(c, "cancel");
            else if (action == SNAG_TERM_EXIT) snag_vm_connection_detach(c);
            else rc = snag_errno(ENOTSUP);
        } else rc = snag_errno(EPROTO);
        json_decref(message);
        if (rc < 0) return -1;
    }
    bool selection_ready = false;
    if (native->selection) {
        /* The command receipt may precede the state advertising its new tab. */
        const char *catalogs[] = {"channels", "queries", "connections"};
        const char *conversation = snag_json_string(native->selection, "conversation");
        for (size_t i = 0u; i < sizeof(catalogs) / sizeof(catalogs[0]); ++i) {
            json_t *rows = json_object_get(c->state, catalogs[i]);
            for (size_t j = 0u; j < json_array_size(rows); ++j) {
                json_t *route = json_object_get(json_array_get(rows, j), "route");
                if (!strcmp(conversation, snag_json_string(route, "conversation")))
                    selection_ready = true;
            }
        }
    }
    /* The active editor owns its draft. Mirrors still need draft refreshes. */
    if (!channel->output && native->acknowledged == native->serial &&
        (!native->serial || selection_ready || native->revision == UINT64_MAX ||
            native->state_revision != c->state_revision ||
            (!native->authoritative && native->revision != c->revision))) {
        bool binding_changed = strcmp(native->audio_instance, c->instance) ||
            native->audio_generation != c->generation;
        bool state_changed = !native->serial || selection_ready || binding_changed ||
            native->revision == UINT64_MAX || native->state_revision != c->state_revision ||
            (native->audio_sent && native->audio_forwarded != native->audio_sent);
        json_t *frame;
        if (state_changed) {
            json_t *state = snag_ui_frontend_state(c->state);
            frame = state ? json_pack("{s:s,s:I,s:o,s:s,s:s,s:I}", "type", "frame",
                "serial", (json_int_t)(native->serial + 1u), "state", state,
                "dotdir", vm->store.root_path, "session", c->session,
                "turns", (json_int_t)vm->config.resume_history_turns) : NULL;
        } else {
            /* Draft-only mirrors already hold this acknowledged owner state. */
            frame = json_pack("{s:s,s:I}", "type", "frame", "serial",
                (json_int_t)(native->serial + 1u));
        }
        if (frame && !native->serial) {
            for (size_t i = 0u; i < vm->count; ++i) {
                const struct vm_window *window = &vm->windows[i];
                if (window->id != native->window) continue;
                if (json_object_set(frame, "route", window->route ?
                        window->route : json_null()) < 0 ||
                    (window->verbosity_set && json_object_set_new(frame, "verbosity",
                        json_integer(window->verbosity)) < 0)) {
                    json_decref(frame);
                    return -1;
                }
                break;
            }
        }
        if (frame && selection_ready &&
            json_object_set(frame, "selection", native->selection) < 0) {
            json_decref(frame);
            return -1;
        }
        json_t *drafts = !native->authoritative ? json_array() : NULL;
        for (struct snag_vm_buffer *b = c->buffers; drafts && b; b = b->next) {
            json_t *row = json_pack("{s:O,s:s,s:I}", "route", b->route, "text",
                b->draft.len ? (const char *)b->draft.data : "", "cursor", (json_int_t)b->cursor);
            if (row && native->pending_input.len && b->native_history &&
                json_object_set(row, "history", b->native_history) < 0) {
                json_decref(row);
                row = NULL;
            }
            if (!row || json_array_append_new(drafts, row) < 0) {
                json_decref(drafts); json_decref(frame); return -1;
            }
        }
        if (drafts && (!frame || json_object_set_new(frame, "drafts", drafts) < 0)) {
            json_decref(frame); return -1;
        }
        rc = frame ? snag_view_channel_send(channel, frame) : -1;
        json_decref(frame);
        if (rc < 0) return -1;
        if (selection_ready) {
            json_decref(native->selection);
            native->selection = NULL;
        }
        ++native->serial;
        if (state_changed) {
            native->audio_sent = 0u;
            if (binding_changed) {
                memcpy(native->audio_instance, c->instance, sizeof(native->audio_instance));
                native->audio_generation = c->generation;
                native->audio_forwarded = 0u;
            }
            (void)snag_json_integer_u64(json_object_get(c->state, "audio"), "epoch",
                &native->audio_sent);
            native->audio_ready = 0u;
        }
        native->revision = c->revision;
        native->state_revision = c->state_revision;
        /* A copied editor is not ready until this frame has applied it. */
        if (!native->authoritative || native->pending_input.len) native->ready = false;
    } else if (!channel->output && native->acknowledged == native->serial &&
        native->revision != c->revision) {
        /* A receipt releases the frontend's submitted-input barrier even when
         * owner state is unchanged. Reuse its prompt without republishing state. */
        json_t *ready = json_pack("{s:s}", "type", "ready");
        rc = ready ? snag_view_channel_send(channel, ready) : -1;
        json_decref(ready);
        if (rc < 0) return -1;
        native->revision = c->revision;
    }
    if (native->ready && native->pending_input.len &&
        (!c->frontend_audio || native->audio_forwarded)) {
        /* A new split can retain input before its frontend exists. Transfer
         * editor ownership here too, before that first input changes a draft. */
        bool transfer = false;
        for (struct vm_native *other = vm->native; other; other = other->next) {
            if (other == native || !other->authoritative ||
                strcmp(other->session, native->session)) continue;
            if (native_checkpoint(vm, other, true) < 0) return -1;
            other->authoritative = false;
            transfer = true;
        }
        if (transfer) {
            native->ready = false;
            native->revision = UINT64_MAX;
            return 0;
        }
        struct snag_vm_input_event event = {
            .kind = native->pending_paste ? SNAG_VM_PASTE_BEGIN : SNAG_VM_RAW,
            .wire = native->pending_input.data, .wire_length = native->pending_input.len};
        if (snag_vm_terminal_input(native->terminal, &event) < 0) return -1;
        native->authoritative = true;
        snag_buf_reset(&native->pending_input);
    }
    return 0;
}

static void
clipboard_pending_clear(struct vm_clipboard *copy)
{
    if (copy->pending_fd >= 0) (void)close(copy->pending_fd);
    copy->pending_fd = -1;
    snag_buf_free(&copy->pending_text);
    copy->pending = false;
}

static bool
clipboard_cancel(struct vm *vm)
{
    struct vm_clipboard *copy = &vm->clipboard;
    bool active = copy->source || copy->pending;
    clipboard_pending_clear(copy);
    if (!copy->source) return active;
    if (copy->send) {
        if (!copy->canceling) snag_clipboard_send_cancel(copy->send, snag_monotonic_ms());
    } else if (!copy->osc.source) (void)snag_clipboard_cancel(copy->source);
    copy->canceling = true;
    return active;
}

static void
clipboard_yank(struct vm *vm)
{
    struct vm_clipboard *copy = &vm->clipboard;
    if (!vm->reg.length || vm->config.terminal_clipboard == SNAG_CLIP_OFF) return;
    (void)clipboard_cancel(vm);
    if (vm->reg.file) {
        if (fflush(vm->reg.file) != 0) goto failed;
        copy->pending_fd = dup(fileno(vm->reg.file));
        if (copy->pending_fd < 0 || snag_fd_cloexec(copy->pending_fd) < 0) goto failed;
    } else {
        copy->pending_text.max = SIZE_MAX;
        if (snag_buf_append(&copy->pending_text, vm->reg.text.data, vm->reg.text.len) < 0)
            goto failed;
    }
    copy->pending_length = vm->reg.length;
    copy->pending = true;
    return;
failed:
    clipboard_pending_clear(copy);
    notice(vm, "Yank retained; cannot prepare clipboard copy");
}

static void
upload(struct vm *vm, bool directory)
{
    struct snag_vm_buffer *focused = focused_buffer(vm);
    if (!focused) return;
    struct snag_vm_buffer *buffer = focused->connection->rollout;
    if (snag_vm_buffer_upload(buffer, vm->windows[vm->focus].id, directory) < 0) {
        notice(vm, "Cannot start upload; attach the session and finish its pending command");
        return;
    }
    changed(vm);
    if (save(vm, NULL) < 0) return;
    if (snag_vm_buffer_send(buffer) < 0)
        notice(vm, "Upload was not started; its request is retained");
}

static bool
composer_key(struct vm *vm, const struct snag_vm_input_event *event)
{
    struct snag_vm_buffer *c = focused_buffer(vm);
    if (!vm->composer || !snag_vm_buffer_writable(c)) return false;
    const struct snag_vm_rectangle *r = &vm->windows[vm->focus].rectangle;
    enum snag_vm_edit_result result = snag_vm_editor_key(c, &vm->reg, event,
        vm->insert, r->columns, vm->windows[vm->focus].composer_rows,
        vm->windows[vm->focus].composer_top,
        (const char *)vm->windows[vm->focus].prompt.data);
    if (result == SNAG_VM_EDIT_UNUSED) return false;
    if (event->kind == SNAG_VM_KEY && (event->modifiers & SNAG_VM_CTRL) && event->key == 'l')
        resized = 1;
    if (result == SNAG_VM_EDIT_YANK) clipboard_yank(vm);
    else if (result == SNAG_VM_EDIT_ERROR) {
        notice(vm, errno == ENOTSUP ? "Unsupported composer command" :
            "Cannot edit draft: invalid text, count or input limit reached");
    } else if (result == SNAG_VM_EDIT_INSERT) {
        vm->insert = true;
        notice(vm, "INSERT  Enter: submit  Ctrl-J: newline  Esc: NORMAL");
    } else if (result == SNAG_VM_EDIT_NORMAL) {
        vm->insert = false;
        notice(vm, "NORMAL composer  Tab: transcript  i: insert");
    } else if (result == SNAG_VM_EDIT_SUBMIT) submit_draft(vm, false);
    else if (result == SNAG_VM_EDIT_QUEUE) {
        if (c->connection->queue) submit_draft(vm, true);
        else notice(vm, "This owner requires /queue TEXT to queue a turn; draft retained");
    }
    else if (result == SNAG_VM_EDIT_CANCEL) notice(vm, "");
    else if (result == SNAG_VM_EDIT_INTERRUPT) {
        if (snag_vm_connection_control(c->connection, "cancel") == 0)
            notice(vm, "Cancellation requested; waiting...");
    } else if (result == SNAG_VM_EDIT_VIEW) {
        buffer_cycle(vm, c->editor.input->view_reverse);
        vm->composer = vm->insert = true;
    } else if (result == SNAG_VM_EDIT_UPLOAD) upload(vm, c->editor.upload_directory);
    else if (result == SNAG_VM_EDIT_EXIT) quit_sessions(vm, false, true);
    else if (result == SNAG_VM_EDIT_CENTER) vm->windows[vm->focus].center_composer = true;
    changed(vm);
    return true;
}

static struct snag_vm_anchor
history_anchor(const struct vm_window *window)
{
    struct snag_vm_anchor anchor = {.seq = window->anchor_seq, .byte = window->anchor_byte,
        .heading = window->anchor_heading};
    memcpy(anchor.key, window->anchor_key, sizeof(anchor.key));
    struct snag_vm_document_row row;
    if (snag_vm_document_row(window->document, window->selected, &row) == 0)
        anchor.order = snag_vm_search_order(snag_vm_document_block(window->document, row.block));
    return anchor;
}

static const char *
history_field(const struct vm_window *window, struct snag_vm_document_row *row,
    size_t *length, size_t *at)
{
    if (snag_vm_document_row(window->document, window->selected, row) < 0) return NULL;
    const json_t *block = snag_vm_document_block(window->document, row->block);
    const char *text = snag_vm_document_text(window->document, row);
    *length = strlen(text);
    if (row->heading && *length && text[*length - 1u] == '\n') --*length;
    uint64_t byte = row->heading || !window->anchor_source ? window->anchor_byte :
        snag_vm_source_position(block, window->anchor_byte, false);
    *at = byte <= *length ? (size_t)byte : row->begin;
    return text;
}

static void
history_cursor(struct vm *vm, const struct snag_vm_document_row *row, size_t at)
{
    struct vm_window *window = &vm->windows[vm->focus];
    const json_t *block = snag_vm_document_block(window->document, row->block);
    (void)snprintf(window->anchor_key, sizeof(window->anchor_key), "%s",
        snag_json_string(block, "key"));
    window->anchor_seq = (uint64_t)json_integer_value(json_object_get(block, "seq"));
    window->anchor_heading = row->heading;
    window->anchor_source = true;
    window->anchor_byte = snag_vm_document_source(window->document, row, at);
    window->selected = locate_anchor(window);
    window->follow = false;
    changed(vm);
}

static size_t
history_column(const struct vm_window *window, size_t *width)
{
    struct snag_vm_document_row row;
    size_t length, at;
    const char *text = history_field(window, &row, &length, &at);
    if (!text) { *width = 1u; return 0u; }
    size_t column = row.column;
    for (size_t byte = row.begin; byte < at;) {
        struct snag_vm_glyph unit = snag_vm_glyph(text + byte, length - byte, column, false);
        if (unit.bytes > at - byte) break;
        column += unit.columns;
        byte += unit.bytes;
    }
    struct snag_vm_glyph glyph = snag_vm_glyph(text + at, length - at, column, false);
    *width = glyph.columns ? glyph.columns : 1u;
    if (window->visual.kind == SNAG_VM_SELECT_BLOCK && window->navigation.column_valid &&
        !window->navigation.column_display && window->navigation.column != SIZE_MAX &&
        window->navigation.column > column) {
        column = window->navigation.column;
        *width = 1u;
    }
    return column;
}

static void
visual_begin(struct vm *vm, enum snag_vm_selection_kind kind)
{
    cancel_search(vm);
    struct vm_window *window = &vm->windows[vm->focus];
    if (vm->page.window == window->id) cancel_read(&vm->page);
    window->load = LOAD_NONE;
    window->follow = false;
    window->visual_tail = window->tail;
    window->visual.exclusive = false;
    window->visual.first = history_anchor(window);
    window->visual.kind = kind;
    size_t width;
    window->visual_column = history_column(window, &width);
    window->visual_width = width;
    notice(vm, kind == SNAG_VM_SELECT_LINE ? "VISUAL LINE" :
        kind == SNAG_VM_SELECT_BLOCK ? "VISUAL BLOCK" : "VISUAL");
    changed(vm);
}

static void
motion_origin(struct vm *vm, struct vm_window *window)
{
    restore_motion(vm, false);
    vm->motion_origin = (struct vm_motion_origin){
        .document = snag_vm_document_ref(window->document), .anchor = history_anchor(window),
        .window = window->id, .selected = window->selected, .top = window->top,
        .begin = window->begin, .end = window->end, .tail = window->tail,
        .follow = window->follow, .incomplete = window->incomplete,
        .best_effort = window->best_effort};
    window->follow = false;
}

static void
history_navigate(struct vm *vm, enum snag_vm_navigation_kind kind, size_t count)
{
    cancel_search(vm);
    struct vm_window *window = &vm->windows[vm->focus];
    motion_origin(vm, window);
    struct snag_vm_read_request request = {
        .kind = window->kind == VIEW_REPORT ? SNAG_VM_READ_REPORT : SNAG_VM_READ_HISTORY,
        .report = window->report, .route = window->route, .verbosity = window->verbosity,
        .canonical = canonical_history(window),
        .columns = window->rectangle.columns,
        .tail = window->visual.kind ? window->visual_tail : window->tail,
        .navigation = {.kind = kind, .start = history_anchor(window), .count = count,
            .column = window->navigation.column, .operate = window->yank_motion}};
    request.trusted_tail = request.pin_tail = request.tail.next_seq != 0u;
    if (kind != SNAG_VM_NAV_LINE && kind != SNAG_VM_NAV_LAST)
        request.cursor = window->begin;
    memcpy(request.session_id, window->session_id, sizeof(request.session_id));
    vm->scan.generation = reader_request(vm, &vm->scan, &request);
    if (!vm->scan.generation) {
        restore_motion(vm, true);
        notice(vm, "Cannot start navigation; cursor preserved");
        return;
    }
    vm->navigating = true;
    vm->scan.window = window->id;
    vm->scan.load = LOAD_NONE;
    window->load = LOAD_NONE;
    window->yank_after_load = window->yank_motion;
    notice(vm, "Moving through retained history; Ctrl-C cancels");
}

static enum snag_vm_navigation_kind
navigation_kind(unsigned int key)
{
    switch (key) {
    case 'h': case SNAG_VM_KEY_LEFT: return SNAG_VM_NAV_LEFT;
    case 'l': case SNAG_VM_KEY_RIGHT: return SNAG_VM_NAV_RIGHT;
    case 'j': case SNAG_VM_KEY_DOWN: return SNAG_VM_NAV_DOWN;
    case 'k': case SNAG_VM_KEY_UP: return SNAG_VM_NAV_UP;
    case 'w': return SNAG_VM_NAV_WORD_NEXT;
    case 'b': return SNAG_VM_NAV_WORD_PREVIOUS;
    case 'e': return SNAG_VM_NAV_WORD_END;
    case '0': case SNAG_VM_KEY_HOME: return SNAG_VM_NAV_LINE_START;
    case '^': return SNAG_VM_NAV_LINE_FIRST;
    case '$': case SNAG_VM_KEY_END: return SNAG_VM_NAV_LINE_END;
    default: return SNAG_VM_NAV_NONE;
    }
}

static bool
local_motion(const struct vm_window *window, const struct snag_vm_document_row *row,
    const char *text, size_t length, size_t at, size_t target,
    enum snag_vm_navigation_kind kind, size_t count)
{
    const json_t *block = snag_vm_document_block(window->document, row->block);
    bool prefix = !row->heading && json_integer_value(json_object_get(block, "source_begin"));
    /* Logical motions use the unwrapped projection on the scan worker. */
    if (!row->heading && json_object_get(block, "format_map") &&
        (kind == SNAG_VM_NAV_DOWN || kind == SNAG_VM_NAV_UP ||
         kind == SNAG_VM_NAV_LINE_END || kind == SNAG_VM_NAV_LINE_START ||
         kind == SNAG_VM_NAV_LINE_FIRST)) return false;
    if (!row->heading && json_array_size(json_object_get(block, "source_map")) &&
        kind >= SNAG_VM_NAV_LEFT && kind <= SNAG_VM_NAV_WORD_END) return false;
    if (kind == SNAG_VM_NAV_DOWN || kind == SNAG_VM_NAV_UP || kind == SNAG_VM_NAV_LINE_END) {
        if (kind == SNAG_VM_NAV_LINE_END) --count;
        size_t line = snag_vm_text_line_start(text, length, at);
        while (count) {
            if (kind == SNAG_VM_NAV_UP) {
                if (!line) return false;
                line = snag_vm_text_line_start(text, length, line - 1u);
            } else {
                line = snag_vm_text_line_end(text, length, line);
                if (line >= length || line + 1u >= length) return false;
                ++line;
            }
            --count;
        }
        return (!prefix || line) && snag_vm_text_line_end(text, length, line) < length;
    }
    if (kind == SNAG_VM_NAV_LINE_START || kind == SNAG_VM_NAV_LINE_FIRST ||
        kind == SNAG_VM_NAV_LEFT) return target || !prefix;
    if (kind == SNAG_VM_NAV_RIGHT)
        return snag_vm_text_line_end(text, length, target) < length ||
            snag_vm_text_next(text, length, target) < length;
    if (kind == SNAG_VM_NAV_WORD_PREVIOUS) return target > 0u;
    return target < length && snag_vm_text_next(text, length, target) < length;
}

static void
yank(struct vm *vm)
{
    struct vm_window *window = &vm->windows[vm->focus];
    window->visual.last = history_anchor(window);
    size_t width, column = history_column(window, &width);
    window->visual.left = column < window->visual_column ? column : window->visual_column;
    window->visual.right = column > window->visual_column ? column + width :
        window->visual_column + window->visual_width;
    struct snag_vm_read_request request = {
        .kind = window->kind == VIEW_REPORT ? SNAG_VM_READ_REPORT : SNAG_VM_READ_HISTORY,
        .report = window->report, .route = window->route, .selection = window->visual,
        .canonical = canonical_history(window),
        .columns = window->rectangle.columns, .verbosity = window->verbosity,
        .tail = window->visual_tail,
        .trusted_tail = window->visual_tail.next_seq != 0u,
        .pin_tail = window->visual_tail.next_seq != 0u};
    memcpy(request.session_id, window->session_id, sizeof(request.session_id));
    vm->scan.generation = reader_request(vm, &vm->scan, &request);
    if (!vm->scan.generation) { notice(vm, "Cannot start copy; register preserved"); return; }
    vm->copying = true;
    vm->scan.window = window->id;
    vm->scan.load = LOAD_NONE;
    window->load = LOAD_NONE;
    window->yank_motion = window->yank_after_load = false;
    window->navigation.count = window->navigation.operator_count = 0u;
    notice(vm, "Copying selection; Ctrl-C cancels");
}

static bool
history_rows(struct vm *vm, bool down, size_t count)
{
    struct vm_window *window = &vm->windows[vm->focus];
    struct snag_vm_document_row row;
    if (snag_vm_document_row(window->document, window->selected, &row) < 0) return false;
    if (!window->navigation.column_valid || !window->navigation.column_display) {
        size_t width;
        window->navigation.column = history_column(window, &width) - row.column;
    }
    window->navigation.column_valid = window->navigation.column_display = true;
    size_t rows = snag_vm_document_rows(window->document);
    if (count > (down ? rows - window->selected - 1u : window->selected)) {
        history_navigate(vm, down ? SNAG_VM_NAV_ROW_DOWN : SNAG_VM_NAV_ROW_UP, count);
        return true;
    }
    size_t target = down ? window->selected + count : window->selected - count;
    if (snag_vm_document_row(window->document, target, &row) < 0) return false;
    const char *text = snag_vm_document_text(window->document, &row);
    size_t column = window->navigation.column > SIZE_MAX - row.column ? SIZE_MAX :
        row.column + window->navigation.column;
    size_t byte = snag_vm_text_at_column(text, strlen(text), row.begin, column, false);
    if (byte >= row.end) byte = row.end > row.begin ?
        snag_vm_text_previous(text, strlen(text), row.end) : row.begin;
    history_cursor(vm, &row, byte);
    return true;
}

static bool
history_key(struct vm *vm, const struct snag_vm_input_event *event,
    unsigned int key, bool control)
{
    struct vm_window *window = &vm->windows[vm->focus];
    if (!document_view(window) || !window->document || vm->composer || vm->prefix == 'w')
        return false;
    if (key == SNAG_VM_KEY_ESCAPE || (control && key == '[') ||
        (control && key == 'c' && window->visual.kind)) {
        cancel_search(vm);
        window->visual.kind = SNAG_VM_SELECT_NONE;
        window->yank_motion = window->yank_after_load = false;
        window->navigation.count = 0u;
        vm->prefix = 0;
        notice(vm, "NORMAL");
        return true;
    }
    if ((!control && (key == 'v' || key == 'V')) || (control && key == 'v')) {
        enum snag_vm_selection_kind kind = control ? SNAG_VM_SELECT_BLOCK :
            key == 'V' ? SNAG_VM_SELECT_LINE : SNAG_VM_SELECT_CHAR;
        if (window->visual.kind == kind) {
            window->visual.kind = SNAG_VM_SELECT_NONE;
            notice(vm, "NORMAL");
        } else if (window->visual.kind) {
            window->visual.kind = kind;
            notice(vm, kind == SNAG_VM_SELECT_LINE ? "VISUAL LINE" :
                kind == SNAG_VM_SELECT_BLOCK ? "VISUAL BLOCK" : "VISUAL");
        } else visual_begin(vm, kind);
        return true;
    }
    if (!control && (key == 'p' || key == 'P')) {
        if (!vm->reg.length) { notice(vm, "Register is empty"); return true; }
        struct snag_vm_connection *connection = connection_for(vm, window->session_id, true);
        struct snag_vm_buffer *c = snag_vm_buffer_get(connection, window->route, true);
        if (!snag_vm_buffer_writable(c)) {
            notice(vm, "Viewing model's chat; use /query NICK in your session to reply");
            return true;
        }
        c->editor.count = window->navigation.count;
        window->navigation.count = 0u;
        if (window->kind == VIEW_REPORT) {
            char id[SNAG_ID_HEX_LEN + 1u];
            memcpy(id, window->session_id, sizeof(id));
            (void)open_history(vm, id);
        }
        vm->composer = true;
        window->visual.kind = SNAG_VM_SELECT_NONE;
        (void)composer_key(vm, event);
        return true;
    }
    if (!control && key >= '0' && key <= '9' && (key != '0' || window->navigation.count)) {
        size_t digit = key - '0';
        if (window->navigation.count > (SIZE_MAX - digit) / 10u)
            notice(vm, "Motion count is too large");
        else window->navigation.count = window->navigation.count * 10u + digit;
        return true;
    }
    size_t count = window->navigation.count ? window->navigation.count : 1u;
    bool counted = window->navigation.count != 0u;
    if (window->yank_motion && window->navigation.operator_count) {
        if (count > SIZE_MAX / window->navigation.operator_count) {
            notice(vm, "Motion count is too large");
            return true;
        }
        count *= window->navigation.operator_count;
    }
    if (!control && key == 'y') {
        if (window->visual.kind) {
            if (window->yank_motion) {
                window->visual.kind = SNAG_VM_SELECT_LINE;
                if (count > 1u) {
                    window->navigation.count = window->navigation.operator_count = 0u;
                    history_navigate(vm, SNAG_VM_NAV_DOWN, count - 1u);
                    return true;
                }
            }
            yank(vm);
        } else {
            visual_begin(vm, SNAG_VM_SELECT_CHAR);
            window->yank_motion = true;
            window->navigation.operator_count = count;
            window->navigation.count = 0u;
            notice(vm, "y: choose a motion or y for the current line");
        }
        return true;
    }
    if (key == 'g' && vm->prefix != 'g') return false;
    if (!control && key == 'z') {
        if (vm->prefix == 'z') {
            size_t half = window->rectangle.rows / 2u;
            window->top = window->selected > half ? window->selected - half : 0u;
            vm->prefix = 0;
            changed(vm);
        } else vm->prefix = 'z';
        return true;
    }
    if ((control && (key == 'u' || key == 'd' || key == 'b' || key == 'f')) ||
        key == SNAG_VM_KEY_PAGE_UP || key == SNAG_VM_KEY_PAGE_DOWN) {
        size_t rows = key == 'u' || key == 'd' ? window->rectangle.rows / 2u :
            window->rectangle.rows;
        (void)history_rows(vm, key == 'd' || key == 'f' || key == SNAG_VM_KEY_PAGE_DOWN,
            count <= SIZE_MAX / (rows ? rows : 1u) ?
            count * rows : SIZE_MAX);
        window->navigation.count = 0u;
        if (window->yank_motion && !vm->navigating) yank(vm);
        return true;
    }
    if (!control && (key == 'G' || (key == 'g' && vm->prefix == 'g'))) {
        window->navigation.count = 0u;
        window->navigation.column_valid = false;
        vm->prefix = 0;
        if (window->yank_motion) window->visual.kind = SNAG_VM_SELECT_LINE;
        if (counted || key == 'g') history_navigate(vm, SNAG_VM_NAV_LINE, count);
        else {
            cancel_search(vm);
            motion_origin(vm, window);
            vm->motion_loading = true;
            window->yank_after_load = window->yank_motion;
            window->follow = window->kind == VIEW_TRANSCRIPT && !window->visual.kind;
            queue_history(vm, window, LOAD_LAST);
        }
        return true;
    }
    if (control) return false;
    if (key == 'H' || key == 'M' || key == 'L') {
        size_t rows = window->history_rows ? window->history_rows : 1u;
        size_t offset = count > rows ? rows - 1u : count - 1u;
        selection(vm, window->top + (key == 'H' ? offset :
            key == 'M' ? rows / 2u : rows - offset - 1u));
        window->navigation.count = 0u;
        if (window->yank_motion) {
            window->visual.kind = SNAG_VM_SELECT_LINE;
            yank(vm);
        }
        return true;
    }
    struct snag_vm_document_row row;
    size_t length, at;
    const char *text = history_field(window, &row, &length, &at);
    if (!text) return false;
    bool wrapped = vm->prefix == 'g';
    if (wrapped && (key == 'j' || key == 'k')) {
        (void)history_rows(vm, key == 'j', count);
        vm->prefix = 0;
        window->navigation.count = 0u;
        if (window->yank_motion && !vm->navigating) yank(vm);
        return true;
    }
    enum snag_vm_navigation_kind kind = navigation_kind(key);
    if (kind == SNAG_VM_NAV_NONE) {
        if (key == 'd' || key == 'c' || key == 'x' || key == SNAG_VM_KEY_DELETE) {
            notice(vm, "Transcript is read-only; use the composer to edit a prompt");
            window->navigation.count = 0u;
            return true;
        }
        return false;
    }
    window->navigation.operator = window->yank_motion ? 'y' : 0u;
    struct snag_vm_motion motion = snag_vm_editor_motion(&window->navigation, text,
        length, at, key, count, counted, false, false, window->rectangle.columns,
        window->rectangle.rows, window->top, NULL);
    window->navigation.operator = 0u;
    cancel_search(vm);
    if (window->yank_motion) {
        if (motion.lines) window->visual.kind = SNAG_VM_SELECT_LINE;
        else window->visual.exclusive = !motion.inclusive;
    }
    window->navigation.count = 0u;
    vm->prefix = 0;
    if (!local_motion(window, &row, text, length, at, motion.at, kind, count)) {
        history_navigate(vm, kind, count);
        return true;
    }
    if (!window->yank_motion && (kind == SNAG_VM_NAV_DOWN || kind == SNAG_VM_NAV_UP) &&
        motion.at && (motion.at == length || text[motion.at] == '\n') &&
        text[motion.at - 1u] != '\n')
        motion.at = snag_vm_text_previous(text, length, motion.at);
    history_cursor(vm, &row, motion.at);
    if (window->yank_motion) yank(vm);
    return true;
}

static bool
document_input_pending(const struct vm *vm)
{
    const struct vm_window *window = &vm->windows[vm->focus];
    return window->report_open_pending || (document_view(window) && !window->document &&
        (window->load || vm->page.window == window->id));
}

static int
queue_input(struct vm *vm, const struct snag_vm_input_event *event)
{
    size_t charge = event->length ? event->length : 1u;
    if (charge > SNAG_MAX_DIRECT_PROMPT - vm->pending_input_bytes) {
        cancel_search(vm);
        clear_pending_input(vm);
        notice(vm, "Pending input exceeds the input limit; operation canceled");
        return 0;
    }
    struct vm_pending_input *pending = malloc(sizeof(*pending) + event->length);
    if (!pending) return -1;
    *pending = (struct vm_pending_input){.event = *event, .charge = charge};
    pending->event.wire = NULL;
    pending->event.wire_length = 0u;
    if (event->length) {
        memcpy(pending->text, event->text, event->length);
        pending->event.text = pending->text;
    }
    if (vm->pending_input_tail) vm->pending_input_tail->next = pending;
    else vm->pending_input = pending;
    vm->pending_input_tail = pending;
    vm->pending_input_bytes += charge;
    return 0;
}

static size_t
mouse_byte(const char *text, size_t begin, size_t end, size_t logical, size_t column,
    bool insert)
{
    size_t at = begin, cells = 0u, previous = begin;
    while (at < end) {
        struct snag_vm_glyph glyph = snag_vm_glyph(text + at, end - at, logical + cells, false);
        if (glyph.newline || cells >= column || glyph.columns > column - cells) break;
        previous = at;
        at += glyph.bytes;
        cells += glyph.columns;
    }
    return at == end && !insert ? previous : at;
}

static void
mouse_composer(struct vm *vm, struct vm_window *window, unsigned int row, unsigned int column)
{
    struct snag_vm_buffer *buffer = focused_buffer(vm);
    if (!buffer) return;
    const char *text = buffer->draft.len ? (const char *)buffer->draft.data : "";
    struct snag_buf frame = {0};
    struct snag_term_composer_layout layout;
    unsigned int columns = window->rectangle.columns;
    if (snag_term_composer_frame((const char *)window->prompt.data, text, buffer->draft.len,
        buffer->cursor, columns, &frame, &layout) < 0) goto done;
    size_t target = window->composer_top + row - window->composer_row;
    size_t at = 0u;
    struct snag_term_prompt_row line = {0};
    for (size_t i = 0u; i <= target && at <= frame.len; ++i) {
        line = snag_term_prompt_row(&frame, at, columns);
        if (i < target) at = line.next;
    }
    size_t hit = mouse_byte((const char *)frame.data, line.start, line.end, 0u,
        column - window->rectangle.column, true);
    size_t source;
    if (snag_term_composer_hit((const char *)window->prompt.data, text, buffer->draft.len, columns,
        hit, &source) < 0) goto done;
    source = snag_vm_text_floor(text, buffer->draft.len, source);
    if (!vm->insert && source == buffer->draft.len && source)
        source = snag_vm_text_previous(text, buffer->draft.len, source);
    snag_vm_draft_cursor(buffer, source);
    buffer->editor.column_valid = false;
    if (!vm->insert) snag_vm_editor_normal(buffer, false);
    notice(vm, vm->insert ? "INSERT  Enter: submit  Ctrl-J: newline  Esc: NORMAL" :
        "NORMAL composer  Tab: transcript  i: insert");
done:
    snag_buf_free(&frame);
}

static void
mouse_cancel_operator(struct vm_window *window)
{
    if (window->yank_motion) window->visual.kind = SNAG_VM_SELECT_NONE;
    window->yank_motion = window->yank_after_load = false;
    window->navigation.count = window->navigation.operator_count = 0u;
    window->navigation.operator = window->navigation.prefix = 0u;
    window->navigation.column_valid = false;
}

static int
mouse_input(struct vm *vm, const struct snag_vm_input_event *event)
{
    unsigned int button = event->button & ~28u;
    bool motion = button == 32u;
    bool wheel = button == 64u || button == 65u;
    bool dragging = vm->mouse_down && (motion || event->release);
    if (!vm->mouse || (!dragging &&
        (event->release || (button != 0u && !wheel)))) {
        if (event->release) vm->mouse_down = false;
        return 0;
    }
    if (document_input_pending(vm)) clear_pending_input(vm);
    cancel_search(vm);
    if (dragging && vm->mouse_separator.first) {
        int rc = snag_vm_layout_drag(vm->layout, vm->windows[vm->focus].id,
            vm->grid.rows > 1u ? (unsigned int)vm->grid.rows - 1u : 1u,
            (unsigned int)vm->grid.columns, &vm->mouse_separator, event->row, event->column);
        if (event->release || rc < 0) vm->mouse_down = false;
        if (rc > 0) changed(vm);
        return 0;
    }
    if (!dragging) {
        vm->mouse_down = vm->mouse_select = false;
        if (!wheel) mouse_cancel_operator(&vm->windows[vm->focus]);
        if (!wheel && snag_vm_layout_separator(vm->layout, vm->windows[vm->focus].id,
            vm->grid.rows > 1u ? (unsigned int)vm->grid.rows - 1u : 1u,
            (unsigned int)vm->grid.columns, event->row, event->column,
            &vm->mouse_separator) == 1) {
            vm->mouse_down = true;
            return 0;
        }
    }
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[i];
        const struct snag_vm_rectangle *r = &window->rectangle;
        if (!r->visible) continue;
        if (dragging) {
            if (window->id != vm->mouse_window) continue;
        } else if (event->row < r->row || event->row - r->row >= r->rows ||
            event->column < r->column || event->column - r->column >= r->columns) continue;
        struct snag_vm_terminal *terminal = native_for(vm, window);
        if (terminal) {
            if (wheel && !snag_vm_terminal_mouse(terminal)) {
                size_t count = snag_vm_terminal_history_rows(terminal);
                if (window->native_offset > count) window->native_offset = count;
                if (button == 64u) window->native_offset +=
                    count - window->native_offset < 3u ? count - window->native_offset : 3u;
                else window->native_offset -= window->native_offset < 3u ?
                    window->native_offset : 3u;
                window->follow = window->native_offset == 0u;
                changed(vm);
                return 0;
            }
            struct snag_vm_input_event local = *event;
            local.row = event->row < r->row ? 0u : event->row - r->row;
            local.column = event->column < r->column ? 0u : event->column - r->column;
            if (local.row >= r->rows) local.row = r->rows - 1u;
            if (local.column >= r->columns) local.column = r->columns - 1u;
            if (!wheel && snag_vm_terminal_mouse(terminal)) {
                vm->focus = i;
                vm->mode = vm->prefix = 0;
                vm->insert = vm->composer = true;
                vm->mouse_window = window->id;
                vm->mouse_down = !event->release;
                changed(vm);
            }
            if (!wheel && !snag_vm_terminal_mouse(terminal)) {
                size_t at = (size_t)local.row * r->columns + local.column;
                if (!dragging) {
                    vm->focus = i;
                    vm->mode = vm->prefix = 0;
                    vm->insert = vm->composer = true;
                    window->native_anchor = window->native_cursor = at;
                    window->native_width = r->columns;
                    window->native_select = false;
                    vm->mouse_window = window->id;
                    vm->mouse_down = !event->release;
                } else if (window->native_select || at != window->native_anchor) {
                    window->native_cursor = at;
                    window->native_select = true;
                    window->follow = false;
                    vm->insert = vm->composer = false;
                    if (event->release) vm->mouse_down = false;
                    changed(vm);
                    return 0;
                } else if (event->release) vm->mouse_down = false;
                changed(vm);
            }
            if (snag_vm_terminal_input(terminal, &local) < 0)
                notice(vm, "Standalone frontend ended; :attach reconnects");
            return 0;
        }
        if (wheel) {
            size_t focus = vm->focus;
            vm->focus = i;
            size_t count = row_count(vm, window), height = window->history_rows;
            size_t top = window->top;
            if (button == 65u) {
                size_t last = count > height ? count - height : 0u;
                top = top >= last || last - top < 3u ? last : top + 3u;
            } else top = top > 3u ? top - 3u : 0u;
            if (height && top != window->top) {
                size_t at = window->selected < top ? top : window->selected;
                if (at - top >= height) at = top + height - 1u;
                selection(vm, at);
                window->top = top;
            } else if (height) move(vm, button == 65u, 3u);
            window->follow = false;
            vm->focus = focus;
            changed(vm);
            return 0;
        }
        if (dragging && !vm->mouse_select && event->release) {
            vm->mouse_down = false;
            if (vm->mouse_follow) {
                window->follow = true;
                changed(vm);
            }
            return 0;
        }
        if (!dragging) {
            struct snag_vm_buffer *old = focused_buffer(vm);
            if (old) {
                snag_vm_editor_normal(old, vm->insert);
                if (snag_vm_editor_end(old) < 0) return -1;
            }
            vm->focus = i;
            window->report_open_pending = false;
            vm->composer = vm->insert = false;
            vm->mode = 0;
            vm->prefix = 0;
            changed(vm);
            window->visual.kind = SNAG_VM_SELECT_NONE;
            mouse_cancel_operator(window);
            struct snag_vm_buffer *buffer = focused_buffer(vm);
            struct snag_vm_connection *connection = focused_connection(vm);
            if (window->kind == VIEW_TRANSCRIPT && snag_vm_buffer_writable(buffer) &&
                connection && connection->bound) {
                vm->composer = vm->insert = true;
                notice(vm, "INSERT  Enter: submit  Ctrl-J: newline  Esc: NORMAL");
            }
            if (window->composer_rows && event->row >= window->composer_row &&
                event->row - window->composer_row < window->composer_rows &&
                snag_vm_buffer_writable(buffer)) {
                vm->composer = vm->insert = true;
                mouse_composer(vm, window, event->row, event->column);
                changed(vm);
                return 0;
            }
            if (event->row - r->row >= window->history_rows) {
                changed(vm);
                return 0;
            }
            vm->mouse_window = window->id;
            vm->mouse_follow = vm->insert && window->follow;
            vm->mouse_down = true;
        }
        if (!window->history_rows) return 0;
        size_t line = event->row > r->row ? event->row - r->row : 0u;
        if (line >= window->history_rows) line = window->history_rows - 1u;
        size_t index = window->top + line;
        if (document_view(window)) {
            struct snag_vm_document_row row;
            size_t count = row_count(vm, window);
            if (index >= count) index = count ? count - 1u : 0u;
            if (snag_vm_document_row(window->document, index, &row) < 0) return 0;
            if (dragging && !vm->mouse_select) {
                vm->composer = vm->insert = false;
                visual_begin(vm, SNAG_VM_SELECT_CHAR);
                vm->mouse_select = true;
            }
            const char *text = snag_vm_document_text(window->document, &row);
            size_t column = event->column > r->column ? event->column - r->column : 0u;
            if (column >= r->columns) column = r->columns - 1u;
            size_t at = mouse_byte(text, row.begin, row.end, row.column, column, false);
            history_cursor(vm, &row, at);
        } else selection(vm, index);
        if (event->release) vm->mouse_down = false;
        changed(vm);
        return 0;
    }
    if (event->release) vm->mouse_down = false;
    return 0;
}

static int
native_yank(struct vm *vm, struct snag_vm_terminal *terminal)
{
    struct vm_window *window = &vm->windows[vm->focus];
    const struct snag_vm_rectangle *r = &window->rectangle;
    struct snag_vm_register next = {0};
    size_t first = window->native_anchor < window->native_cursor ?
        window->native_anchor : window->native_cursor;
    size_t last = window->native_anchor > window->native_cursor ?
        window->native_anchor : window->native_cursor;
    for (size_t row = first / r->columns; row <= last / r->columns; ++row) {
        size_t start = row == first / r->columns ? first % r->columns : 0u;
        size_t end = row == last / r->columns ? last % r->columns + 1u : r->columns;
        struct snag_vm_cell *cells = vm->grid.front.cells +
            (r->row + row) * vm->grid.columns + r->column;
        while (start && cells[start].continuation) --start;
        bool continued = row < last / r->columns &&
            snag_vm_terminal_continued(terminal, window->native_offset, row + 1u);
        if (!continued) {
            while (end > start && !cells[end - 1u].continuation &&
                (!cells[end - 1u].length || (cells[end - 1u].length == 1u &&
                vm->grid.front.text.data[cells[end - 1u].offset] == ' '))) --end;
        }
        for (size_t column = start; column < end; ++column) {
            const struct snag_vm_cell *cell = &cells[column];
            if (cell->continuation) continue;
            const void *text = cell->length ? vm->grid.front.text.data + cell->offset :
                (const unsigned char *)" ";
            if (snag_vm_register_append(&next, vm->store.root_fd, text,
                cell->length ? cell->length : 1u) < 0) goto failed;
        }
        if (row < last / r->columns && !continued &&
            snag_vm_register_append(&next, vm->store.root_fd, "\n", 1u) < 0) goto failed;
    }
    snag_vm_register_free(&vm->reg);
    vm->reg = next;
    window->native_select = false;
    clipboard_yank(vm);
    notice(vm, "Yanked terminal selection");
    changed(vm);
    return 0;
failed:
    snag_vm_register_free(&next);
    return -1;
}

static int
input_event(void *opaque, const struct snag_vm_input_event *event)
{
    struct vm *vm = opaque;
    struct snag_vm_terminal *terminal = native_for(vm, &vm->windows[vm->focus]);
    for (struct vm_native *n = vm->native; n; n = n->next)
        if (n->terminal == terminal && !n->ready) terminal = NULL;
    if (event->kind == SNAG_VM_TERMINAL_REPLY) {
        bool consumed = snag_clipboard_send_input(vm->clipboard.send, event->text,
            event->length, snag_monotonic_ms());
        for (struct vm_native *native = vm->native; !consumed && native; native = native->next) {
            if (!native->terminal) continue;
            int rc = snag_vm_terminal_reply(native->terminal, event);
            if (rc < 0) notice(vm, "Cannot deliver terminal reply to its frontend");
            consumed = rc != 0;
        }
        return 0;
    }
    if (vm->clipboard.settling || vm->quit || vm->detach_exit || vm->detach_suspend ||
        vm->switch_workspace || vm->classic_pending) return 0;
    if (event->kind == SNAG_VM_FOCUS) {
        vm->unfocused = !event->focused;
        if (vm->unfocused) vm->mouse_down = false;
        vm->dirty = true;
        if (terminal) (void)snag_vm_terminal_input(terminal, event);
        return 0;
    }
    /* Vim uses an Escape prefix to leave the current mode before the next key.
     * Transport batching must preserve that order for text and control keys. */
    if ((event->modifiers & SNAG_VM_ALT) && (event->kind == SNAG_VM_TEXT ||
        (event->kind == SNAG_VM_KEY && (event->modifiers & SNAG_VM_CTRL)))) {
        struct snag_vm_input_event escape = {.kind = SNAG_VM_KEY,
            .key = SNAG_VM_KEY_ESCAPE};
        struct snag_vm_input_event next = *event;
        next.modifiers &= ~SNAG_VM_ALT;
        int rc = input_event(vm, &escape);
        return rc ? rc : input_event(vm, &next);
    }
    /* Pending report navigation belongs to that report, not its old live pane. */
    if (event->kind != SNAG_VM_MOUSE && event->kind != SNAG_VM_RAW &&
        !vm->mode && !vm->composer && vm->prefix != 'w' && document_input_pending(vm)) {
        bool control = (event->modifiers & SNAG_VM_CTRL) != 0u;
        bool boundary = !vm->pending_input && event->kind == SNAG_VM_TEXT && event->length == 1u &&
            (event->text[0] == ':' || (vm->windows[vm->focus].kind == VIEW_TRANSCRIPT &&
             strchr("iIaA", event->text[0])));
        boundary |= event->kind == SNAG_VM_KEY &&
            (event->key == SNAG_VM_KEY_ESCAPE ||
             (event->key == SNAG_VM_KEY_TAB && !vm->pending_input) ||
             (control && (event->key == 'c' || event->key == 'w' ||
                          event->key == 'z' || event->key == '[')));
        if (event->kind == SNAG_VM_KEY && control && event->key == 'l') {
            resized = 1;
            vm->dirty = true;
            return 0;
        }
        if (boundary) {
            clear_pending_input(vm);
            if (!(control && event->key == 'w'))
                vm->windows[vm->focus].report_open_pending = false;
            if (control && event->key == 'c') {
                notice(vm, "Pending navigation canceled");
                return 0;
            }
        } else return queue_input(vm, event);
    }
    if (terminal && !vm->mode && !vm->prefix && !vm->insert &&
        event->kind == SNAG_VM_TEXT && event->length == 1u &&
        (event->text[0] == 'p' || event->text[0] == 'P')) {
        if (!vm->reg.length) { notice(vm, "Register is empty"); return 0; }
        struct snag_vm_input_event paste = {.kind = SNAG_VM_PASTE_BEGIN,
            .wire = (const unsigned char *)"\033[200~", .wire_length = 6u};
        vm->insert = vm->composer = true;
        vm->windows[vm->focus].native_select = false;
        vm->windows[vm->focus].native_offset = 0u;
        vm->windows[vm->focus].follow = true;
        if (input_event(vm, &paste) < 0) return -1;
        unsigned char bytes[4096];
        for (uint64_t offset = 0u; offset < vm->reg.length;) {
            size_t count = vm->reg.length - offset > sizeof(bytes) ?
                sizeof(bytes) : (size_t)(vm->reg.length - offset);
            if (snag_vm_register_read(&vm->reg, offset, bytes, count) < 0) return -1;
            paste = (struct snag_vm_input_event){.kind = SNAG_VM_RAW,
                .wire = bytes, .wire_length = count};
            if (input_event(vm, &paste) < 0) return -1;
            offset += count;
        }
        paste = (struct snag_vm_input_event){.kind = SNAG_VM_PASTE_END,
            .wire = (const unsigned char *)"\033[201~", .wire_length = 6u};
        int rc = input_event(vm, &paste);
        vm->insert = vm->composer = false;
        return rc;
    }
    if (terminal && !vm->mode && !vm->prefix && !vm->insert &&
        event->kind == SNAG_VM_TEXT && event->length == 1u && event->text[0] == 'y') {
        if (vm->windows[vm->focus].native_select) return native_yank(vm, terminal);
        notice(vm, "Select terminal text before copying; register retained");
        return 0;
    }
    if (vm->windows[vm->focus].native && !vm->mode && !vm->prefix && !vm->insert &&
        ((event->kind == SNAG_VM_TEXT && event->length == 1u && event->text[0] == 'u') ||
        (event->kind == SNAG_VM_KEY && event->key == 'r' &&
            (event->modifiers & SNAG_VM_CTRL)))) {
        unsigned char request[] = "\033[9007;1~";
        if (event->modifiers & SNAG_VM_CTRL) request[7] = '2';
        struct snag_vm_input_event undo = {.kind = SNAG_VM_RAW,
            .wire = request, .wire_length = sizeof(request) - 1u};
        vm->insert = true;
        int rc = input_event(vm, &undo);
        vm->insert = false;
        if (rc < 0) return rc;
        struct vm_native *selected = vm->native;
        while (selected && (selected->window != vm->windows[vm->focus].id ||
            strcmp(selected->session, vm->windows[vm->focus].session_id)))
            selected = selected->next;
        /* A following Ex command can save immediately. Complete the local
         * frontend operation before that command snapshots the shared draft. */
        if (!selected || native_checkpoint(vm, selected, true) < 0) {
            notice(vm, "Cannot confirm frontend undo; inspect the draft before continuing");
            return 0;
        }
        changed(vm);
        return 0;
    }
    if (vm->windows[vm->focus].native && !vm->mode && !vm->prefix && !vm->insert &&
        event->kind == SNAG_VM_TEXT && event->length == 1u &&
        strchr("iIaA", event->text[0])) {
        vm->insert = vm->composer = true;
        vm->windows[vm->focus].native_offset = 0u;
        vm->windows[vm->focus].follow = true;
        vm->windows[vm->focus].native_select = false;
        vm->dirty = true;
        if (event->text[0] != 'i') {
            unsigned char request[] = "\033[9005;1~";
            request[7] = event->text[0] == 'I' ? '1' : event->text[0] == 'A' ? '2' : '3';
            struct snag_vm_input_event move = {.kind = SNAG_VM_RAW,
                .wire = request, .wire_length = sizeof(request) - 1u};
            return input_event(vm, &move);
        }
        return 0;
    }
    if (!terminal && vm->windows[vm->focus].native && !vm->mode && !vm->prefix) {
        bool control = (event->modifiers & SNAG_VM_CTRL) != 0u;
        bool escape = event->kind == SNAG_VM_KEY &&
            (event->key == SNAG_VM_KEY_ESCAPE || (control && event->key == '['));
        bool window_key = event->kind == SNAG_VM_KEY && control &&
            (event->key == 'w' || event->key == 'z');
        if (escape) {
            for (struct vm_native *native = vm->native; native; native = native->next) {
                if (native->window != vm->windows[vm->focus].id ||
                    vm->windows[vm->focus].launch || !native->pending_input.len) continue;
                if (native_checkpoint(vm, native, true) < 0) {
                    if (!native->pending_input.len) {
                        notice(vm, "Cannot leave editor before preserving its draft");
                        return 0;
                    }
                    /* Unsent bytes remain workspace-owned when the owner is
                     * unavailable. Allow commands to save them for :recover. */
                    notice(vm, "Retained frontend input; use :recover after reconnecting");
                }
                break;
            }
            vm->insert = vm->composer = false;
            vm->windows[vm->focus].native_select = false;
            vm->dirty = true;
            return 0;
        }
        if (vm->insert && !window_key && event->kind != SNAG_VM_MOUSE) {
            struct vm_native *native = vm->native;
            while (native && native->window != vm->windows[vm->focus].id)
                native = native->next;
            /* A split and its first input can share one terminal read. Create
             * the new pane before retaining bytes, rather than waiting for the
             * next outer-loop lifecycle pass. */
            if (!native) {
                attach(vm, "");
                native = vm->native;
                while (native && native->window != vm->windows[vm->focus].id)
                    native = native->next;
            }
            if (!native || snag_buf_append(&native->pending_input,
                event->wire, event->wire_length) < 0) {
                command_error(vm, "Cannot retain frontend input");
                return -1;
            }
            if (event->kind == SNAG_VM_PASTE_BEGIN) native->pending_paste = true;
            if (event->kind == SNAG_VM_PASTE_END || (event->kind == SNAG_VM_KEY &&
                event->key == 'c' && control)) native->pending_paste = false;
            changed(vm);
            notice(vm, "INSERT  Input retained until the standalone frontend is ready");
            return 0;
        }
    }
    if (terminal && !vm->mode && !vm->prefix) {
        bool control = (event->modifiers & SNAG_VM_CTRL) != 0u;
        bool escape = event->kind == SNAG_VM_KEY &&
            (event->key == SNAG_VM_KEY_ESCAPE || (control && event->key == '['));
        bool window_key = event->kind == SNAG_VM_KEY && control &&
            (event->key == 'w' || event->key == 'z');
        if (escape) {
            struct snag_vm_connection *connection =
                connection_for(vm, vm->windows[vm->focus].session_id, false);
            const json_t *audio = connection && connection->state ?
                json_object_get(connection->state, "audio") : NULL;
            if (json_is_true(json_object_get(audio, "dictating")))
                return snag_vm_terminal_input(terminal, event);
            if (vm->insert) {
                for (struct vm_native *native = vm->native; native; native = native->next) {
                    if (native->terminal != terminal) continue;
                    if (native_checkpoint(vm, native, true) < 0 && errno != ENOTSUP) {
                        notice(vm, "Cannot leave editor before preserving its draft");
                        return 0;
                    }
                    changed(vm);
                    break;
                }
            }
            /* This Esc belongs to the window manager. Sending it to the owner
             * would leave an incomplete escape sequence across detach. */
            vm->insert = vm->composer = false;
            vm->windows[vm->focus].native_select = false;
            vm->dirty = true;
            return 0;
        }
        if (vm->insert && !window_key && event->kind != SNAG_VM_MOUSE) {
            struct vm_native *selected = vm->native;
            while (selected && selected->terminal != terminal) selected = selected->next;
            struct snag_vm_buffer *buffer = focused_buffer(vm);
            bool retained_undo = buffer && buffer->native_history &&
                (json_array_size(json_object_get(buffer->native_history, "undo")) ||
                json_array_size(json_object_get(buffer->native_history, "redo")));
            bool transfer = !selected->authoritative && retained_undo;
            for (struct vm_native *n = vm->native; n; n = n->next) {
                if (n == selected || !n->authoritative ||
                    strcmp(n->session, selected->session)) continue;
                if (native_checkpoint(vm, n, true) < 0) {
                    notice(vm, "Cannot transfer frontend editor; draft retained");
                    return 0;
                }
                n->authoritative = false;
                transfer = true;
            }
            struct snag_vm_connection *connection = connection_for(vm, selected->session, false);
            bool initial_paint = connection && connection->frontend_audio &&
                !selected->audio_forwarded;
            if (transfer || initial_paint) {
                selected->ready = false;
                selected->revision = UINT64_MAX;
                if (snag_buf_append(&selected->pending_input, event->wire,
                    event->wire_length) < 0) return -1;
                changed(vm);
                return 0;
            }
            selected->authoritative = true;
            int rc = snag_vm_terminal_input(terminal, event);
            if (rc < 0) notice(vm, "Standalone frontend ended; :attach reconnects");
            else {
                changed(vm);
            }
            return 0;
        }
        if (window_key && event->key == 'w') vm->insert = vm->composer = false;
    }
    if (event->kind == SNAG_VM_RAW) return 0;
    if (event->kind == SNAG_VM_KEY && event->key == 'c' &&
        (event->modifiers & SNAG_VM_CTRL) && clipboard_cancel(vm)) {
        notice(vm, "Canceling clipboard copy; register retained");
        return 0;
    }
    if (event->kind == SNAG_VM_MOUSE) return mouse_input(vm, event);
    vm->mouse_down = false;
    if (vm->copying || vm->navigating || vm->motion_loading) {
        bool control = (event->modifiers & SNAG_VM_CTRL) != 0u;
        bool cancel = event->kind == SNAG_VM_KEY &&
            (event->key == SNAG_VM_KEY_ESCAPE ||
             (control && (event->key == 'c' || event->key == '[' || event->key == 'z' ||
                event->key == 'w')));
        bool compose = !vm->pending_input &&
            (vm->motion_loading || vm->navigating || vm->copying) &&
            event->kind == SNAG_VM_TEXT && event->length == 1u &&
            (event->text[0] == 'i' || event->text[0] == 'a' ||
             event->text[0] == 'I' || event->text[0] == 'A') &&
            snag_vm_buffer_writable(focused_buffer(vm));
        if (cancel || compose) cancel_search(vm);
        else if (event->kind == SNAG_VM_KEY && control && event->key == 'l') {
            resized = 1;
            vm->dirty = true;
            return 0;
        } else return queue_input(vm, event);
        if (control && event->key == 'c' && !vm->windows[vm->focus].visual.kind) return 0;
    }
    struct vm_window *window = &vm->windows[vm->focus];
    if (event->kind == SNAG_VM_KEY && event->key == SNAG_VM_KEY_UPLOAD) {
        upload(vm, false);
        return 0;
    }
    if ((event->kind == SNAG_VM_PASTE_BEGIN || event->kind == SNAG_VM_PASTE_TEXT ||
        event->kind == SNAG_VM_PASTE_END) && !vm->mode && vm->composer && vm->insert &&
        snag_vm_buffer_writable(focused_buffer(vm))) {
        struct snag_vm_buffer *buffer = focused_buffer(vm);
        if (event->kind == SNAG_VM_PASTE_BEGIN && snag_vm_editor_end(buffer) < 0) return -1;
        (void)composer_key(vm, event);
        return event->kind == SNAG_VM_PASTE_END ? snag_vm_editor_end(buffer) : 0;
    }
    if (event->kind == SNAG_VM_PASTE_BEGIN) {
        snag_buf_reset(&vm->paste);
        vm->paste_failed = false;
        return 0;
    }
    if (event->kind == SNAG_VM_PASTE_TEXT) {
        if (!vm->paste_failed && snag_buf_append(&vm->paste, event->text, event->length) < 0)
            vm->paste_failed = true;
        return 0;
    }
    if (event->kind == SNAG_VM_PASTE_END) {
        if (vm->paste_failed) {
            notice(vm, "Paste exceeds the input limit");
            return 0;
        }
        if (vm->mode && snag_utf8_valid(vm->paste.data, vm->paste.len, true))
            return insert_command(vm, vm->paste.data, vm->paste.len);
        notice(vm, "Enter INSERT, command or filter input before pasting text");
        return 0;
    }
    unsigned int key = event->kind == SNAG_VM_TEXT && event->length == 1u ?
        event->text[0] : event->kind == SNAG_VM_KEY ? event->key : 0u;
    bool control = (event->modifiers & SNAG_VM_CTRL) != 0u;
    if (vm->mode) {
        if (control && key == 'l') {
            resized = 1;
            vm->dirty = true;
            return 0;
        }
        if (vm->mode == ':' && key == SNAG_VM_KEY_TAB)
            return complete_command(vm, (event->modifiers & SNAG_VM_SHIFT) != 0u);
        free(vm->completion_prefix);
        vm->completion_prefix = NULL;
        const char *bytes = (const char *)vm->command.data;
        size_t at = vm->command_cursor, end = at;
        if (event->kind == SNAG_VM_TEXT) return insert_command(vm, event->text, event->length);
        if (key == SNAG_VM_KEY_ESCAPE || (control && (key == 'c' || key == '['))) vm->mode = 0;
        else if (key == SNAG_VM_KEY_ENTER) {
            if (snag_buf_putc(&vm->command, 0u) < 0) return -1;
            --vm->command.len;
            char mode = vm->mode;
            vm->mode = 0;
            if (mode == ':') command(vm, (const char *)vm->command.data);
            else if (document_view(window)) {
                search(vm, (const char *)vm->command.data, mode == '?', vm->search_command);
            } else {
                char *filter = snag_strdup_checked((const char *)vm->command.data,
                    SNAG_MAX_DIRECT_PROMPT);
                if (!filter) return -1;
                free(window->filter);
                window->filter = filter;
                window->selected = window->top = 0u;
                window->selected_id[0] = 0;
                changed(vm);
            }
        } else if (key == SNAG_VM_KEY_LEFT) at = snag_vm_text_previous(bytes, vm->command.len, at);
        else if (key == SNAG_VM_KEY_RIGHT) at = snag_vm_text_next(bytes, vm->command.len, at);
        else if (key == SNAG_VM_KEY_HOME) at = 0u;
        else if (control && key == 'u') {
            memmove(vm->command.data, vm->command.data + at, vm->command.len - at);
            vm->command.len -= at;
            at = 0u;
        }
        else if (key == SNAG_VM_KEY_END) at = vm->command.len;
        else if (key == SNAG_VM_KEY_BACKSPACE) {
            at = snag_vm_text_previous(bytes, vm->command.len, at);
            memmove(vm->command.data + at, vm->command.data + end, vm->command.len - end);
            vm->command.len -= end - at;
        } else if (key == SNAG_VM_KEY_DELETE) {
            end = snag_vm_text_next(bytes, vm->command.len, at);
            memmove(vm->command.data + at, vm->command.data + end, vm->command.len - end);
            vm->command.len -= end - at;
        }
        if (key != SNAG_VM_KEY_ENTER) vm->command_cursor = at;
        vm->dirty = true;
        return 0;
    }
    if (control && key == 'c' && (vm->searching || vm->copying)) {
        cancel_search(vm);
        return 0;
    }
    if (!vm->insert && control && key == 'w' && vm->prefix != 'w') {
        cancel_search(vm);
        vm->prefix = 'w';
        return 0;
    }
    if (terminal && !vm->insert && vm->prefix != 'w') {
        if (window->native_select && !control) {
            size_t width = window->rectangle.columns;
            size_t cells = width * window->rectangle.rows;
            size_t at = window->native_cursor;
            bool handled = true;
            if (key == 'h' || key == SNAG_VM_KEY_LEFT) {
                if (at % width) --at;
            } else if (key == 'l' || key == SNAG_VM_KEY_RIGHT) {
                if ((at + 1u) % width) ++at;
            } else if (key == 'k' || key == SNAG_VM_KEY_UP) {
                if (at >= width) at -= width;
            } else if (key == 'j' || key == SNAG_VM_KEY_DOWN) {
                if (at + width < cells) at += width;
            } else if (key == '0' || key == SNAG_VM_KEY_HOME) at -= at % width;
            else if (key == '$' || key == SNAG_VM_KEY_END) at += width - at % width - 1u;
            else handled = false;
            if (handled) {
                size_t row = (window->rectangle.row + at / width) * vm->grid.columns +
                    window->rectangle.column;
                bool right = key == 'l' || key == SNAG_VM_KEY_RIGHT;
                while (at % width && vm->grid.front.cells[row + at % width].continuation) {
                    if (right && (at + 1u) % width) ++at;
                    else --at;
                }
                window->native_cursor = at;
                changed(vm);
                return 0;
            }
        }
        size_t count = snag_vm_terminal_history_rows(terminal);
        size_t step = 1u;
        if (window->native_offset > count) window->native_offset = count;
        if (key == SNAG_VM_KEY_PAGE_UP || key == SNAG_VM_KEY_PAGE_DOWN ||
            (control && (key == 'b' || key == 'f'))) step = window->rectangle.rows;
        else if (control && (key == 'u' || key == 'd')) step = window->rectangle.rows / 2u;
        bool up = key == 'k' || key == SNAG_VM_KEY_UP || key == SNAG_VM_KEY_PAGE_UP ||
            (control && (key == 'b' || key == 'u'));
        bool down = key == 'j' || key == SNAG_VM_KEY_DOWN || key == SNAG_VM_KEY_PAGE_DOWN ||
            (control && (key == 'f' || key == 'd'));
        bool handled = true;
        if (key == 'g') {
            if (vm->prefix == 'g') window->native_offset = count;
            vm->prefix = vm->prefix == 'g' ? 0 : 'g';
        } else if (key == 'G' || key == SNAG_VM_KEY_END) window->native_offset = 0u;
        else if (key == SNAG_VM_KEY_HOME) window->native_offset = count;
        else if (up) window->native_offset += step < count - window->native_offset ?
            step : count - window->native_offset;
        else if (down) window->native_offset -= step < window->native_offset ?
            step : window->native_offset;
        else handled = false;
        if (handled) {
            if (key != 'g' || !vm->prefix)
                window->follow = key == 'G' || key == SNAG_VM_KEY_END ||
                    (down && window->native_offset == 0u);
            if (key != 'g') vm->prefix = 0;
            window->native_select = false;
            changed(vm);
            return 0;
        }
    }
    if (vm->prefix != 'w' && composer_key(vm, event)) return 0;
    if (history_key(vm, event, key, control)) return 0;
    if (key == SNAG_VM_KEY_ESCAPE) vm->prefix = 0;
    else if (vm->prefix == 'w') {
        if (key == SNAG_VM_KEY_LEFT || key == SNAG_VM_KEY_BACKSPACE) key = 'h';
        else if (key == SNAG_VM_KEY_DOWN) key = 'j';
        else if (key == SNAG_VM_KEY_UP) key = 'k';
        else if (key == SNAG_VM_KEY_RIGHT) key = 'l';
        vm->prefix = 0;
        if (key == 's' || key == 'v') split(vm, key == 'v' ? SNAG_VM_VERTICAL : SNAG_VM_HORIZONTAL);
        else if (key == 'q' || key == 'c') close_window(vm);
        else if (key == 'w') {
            cancel_search(vm);
            vm->focus = (vm->focus + 1u) % vm->count;
            vm->composer = vm->insert = false;
            changed(vm);
        }
        else if (key == 'h' || key == 'j' || key == 'k' || key == 'l') focus_direction(vm, key);
        else if (key == '=') {
            snag_vm_layout_equalize(vm->layout);
            changed(vm);
        }
        else if (key == '+' || key == '-' || key == '>' || key == '<') {
            (void)snag_vm_layout_resize(vm->layout, window->id,
                key == '>' || key == '<' ? SNAG_VM_VERTICAL : SNAG_VM_HORIZONTAL,
                key == '+' || key == '>' ? 5 : -5);
            changed(vm);
        }
    }
    else if (control && key == 'z') {
        if (!snag_term_can_suspend()) {
            notice(vm, "Suspension is unavailable on this host");
            return 0;
        }
        cancel_search(vm);
        vm->detach_suspend = true;
        for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
            snag_vm_connection_detach(c);
        vm->dirty = true;
    }
    else if (control && key == 'l') {
        resized = 1;
        vm->dirty = true;
    }
    else if (control && key == 'w') vm->prefix = 'w';
    else if (control && key == 'c') {
        if (vm->searching) cancel_search(vm);
        else {
            struct snag_vm_connection *c = focused_connection(vm);
            if (c && snag_vm_connection_control(c, "cancel") == 0)
                notice(vm, "Interrupt requested");
        }
    }
    else if (key == ':' || key == '/' || (key == '?' && document_view(window))) {
        cancel_search(vm);
        vm->mode = (char)key;
        free(vm->completion_prefix);
        vm->completion_prefix = NULL;
        vm->search_command = false;
        vm->prefix = 0;
        snag_buf_reset(&vm->command);
        vm->command_cursor = 0u;
        vm->dirty = true;
    } else if (key == 'g') {
        if (vm->prefix == 'g') {
            if (window->kind == VIEW_TRANSCRIPT ||
                (window->kind == VIEW_REPORT && !window->document)) {
                window->follow = false;
                queue_history(vm, window, LOAD_FIRST);
            } else selection(vm, 0u);
            vm->prefix = 0;
        }
        else vm->prefix = 'g';
    } else {
        vm->prefix = 0;
        if (key == SNAG_VM_KEY_TAB && window->kind == VIEW_TRANSCRIPT) {
            vm->composer = !vm->composer;
            (void)connection_for(vm, window->session_id, true);
            vm->insert = false;
            changed(vm);
        } else if ((key == 'i' || key == 'a' || key == 'I' || key == 'A') &&
            window->kind == VIEW_TRANSCRIPT) {
            if (snag_session_host_supported()) {
                bool attached = attach(vm, "");
                if (window->native) {
                    if (attached) {
                        /* The new editor must paint its live prompt before draining typeahead. */
                        window->follow = true;
                        window->native_offset = 0u;
                        window->native_select = false;
                    }
                    return 0;
                }
            }
            struct snag_vm_connection *c = connection_for(vm, window->session_id, true);
            if (c) {
                vm->composer = true;
                (void)composer_key(vm, event);
            }
        } else if ((key == 'n' || key == 'N') && document_view(window)) {
            search(vm, NULL, key == 'n' ? vm->search_reverse : !vm->search_reverse, false);
        } else if (key == 'G') {
            if (window->kind == VIEW_TRANSCRIPT ||
                (window->kind == VIEW_REPORT && !window->document)) {
                window->follow = window->kind == VIEW_TRANSCRIPT && !window->visual.kind;
                queue_history(vm, window, LOAD_LAST);
            } else selection(vm, SIZE_MAX);
        }
        else if (key == 'j' || key == SNAG_VM_KEY_DOWN) move(vm, true, 1u);
        else if (key == 'k' || key == SNAG_VM_KEY_UP) move(vm, false, 1u);
        else if (key == SNAG_VM_KEY_PAGE_DOWN || (control && key == 'd'))
            move(vm, true, window->rectangle.rows / 2u + 1u);
        else if (key == SNAG_VM_KEY_PAGE_UP || (control && key == 'u'))
            move(vm, false, window->rectangle.rows / 2u + 1u);
        else if (key == 'R') {
            if (document_view(window)) queue_history(vm, window, LOAD_REFRESH);
            else if (window->kind == VIEW_REPORTS) window->report_catalog = true;
            else refresh(vm);
        }
        else if (key == 'o' && window->kind == VIEW_SESSIONS) {
            const char *id = snag_json_string(selected_row(vm, window), "id");
            if (id) open_history(vm, id);
        }
        else if (key == SNAG_VM_KEY_ENTER) {
            json_t *row = selected_row(vm, window);
            const char *id = snag_json_string(row, "id");
            if (window->kind == VIEW_BUFFERS) open_buffer_row(vm, row);
            else if (window->kind == VIEW_REPORTS)
                open_report(vm, focused_connection(vm), row);
            else if (id && window->kind == VIEW_WORKSPACES) (void)restore_workspace(vm, id);
            else if (window->kind == VIEW_SESSIONS) {
                if (!window->selected) launch_owner(vm, NULL, NULL);
                else if (id) session_request(vm, id);
            }
        }
    }
    return 0;
}

static void
drain_input(struct vm *vm)
{
    while (vm->pending_input && !vm->copying && !vm->navigating && !vm->motion_loading &&
        !document_input_pending(vm)) {
        vm->input_drained = true;
        struct vm_pending_input *pending = vm->pending_input;
        vm->pending_input = pending->next;
        if (!vm->pending_input) vm->pending_input_tail = NULL;
        vm->pending_input_bytes -= pending->charge;
        int rc = input_event(vm, &pending->event);
        free(pending);
        if (rc < 0) {
            notice(vm, "Cannot process pending input");
            vm->quit = true;
            clear_pending_input(vm);
        }
    }
}

static int
input_ready(struct vm *vm, int timeout)
{
    /* A draft checkpoint can paint while decoding Escape. Output progress must
     * not recursively feed later terminal bytes into that in-flight decoder. */
    if (vm->reading_input) return 0;
    uint64_t now = snag_monotonic_ms();
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        timeout = snag_vm_connection_wait(c, now, timeout);
    if (direct_session(vm) && (timeout < 0 || timeout > 16)) timeout = 16;
    bool buffered = vm->clipboard.packet_at < vm->clipboard.packet_length;
    int copy_wait = buffered ? -1 :
        snag_clipboard_send_wait(vm->clipboard.send, snag_monotonic_ms());
    if (copy_wait >= 0 && (timeout < 0 || timeout > copy_wait)) timeout = copy_wait;
    if (!buffered && ((vm->clipboard.pending && !vm->clipboard.source) ||
        vm->clipboard.osc.source)) timeout = 0;
#ifdef _WIN32
    /* The console wait accepts one worker fd; poll only while the other worker
     * has a scan in flight. Idle workspaces keep their normal blocking wait. */
    if ((vm->clipboard.source || vm->scan.generation) && (timeout < 0 || timeout > 20))
        timeout = 20;
    int ready = snag_term_input_wait(&vm->terminal, snag_vm_reader_fd(vm->page.reader), timeout);
#else
    size_t count = 5u;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if (c->channel.fd >= 0) ++count;
    }
    for (struct vm_launch *job = vm->launches; job; job = job->next) {
        if (job->fd >= 0) ++count;
        else if (job->child && (timeout < 0 || timeout > 100)) timeout = 100;
    }
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (snag_vm_terminal_fd(native->terminal) >= 0) ++count;
        if (native->channel.fd >= 0) ++count;
        if (timeout < 0 || timeout > 100) timeout = 100;
    }
    if (count > vm->pollfd_capacity) {
        if (count > SIZE_MAX / sizeof(*vm->pollfds)) return snag_errno(EOVERFLOW);
        struct pollfd *grown = realloc(vm->pollfds, count * sizeof(*grown));
        if (!grown) return -1;
        vm->pollfds = grown;
        vm->pollfd_capacity = count;
    }
    struct pollfd *fds = vm->pollfds;
    fds[0] = (struct pollfd){.fd = STDIN_FILENO,
        .events = vm->classic_pending ? 0 : POLLIN};
    fds[1] = (struct pollfd){.fd = snag_vm_reader_fd(vm->page.reader), .events = POLLIN};
    fds[2] = (struct pollfd){.fd = snag_clipboard_fd(vm->clipboard.source), .events = POLLIN};
    fds[3] = (struct pollfd){.fd = buffered ? vm->clipboard.output : -1, .events = POLLOUT};
    fds[4] = (struct pollfd){.fd = snag_vm_reader_fd(vm->scan.reader), .events = POLLIN};
    size_t at = 5u;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        if (c->channel.fd < 0) continue;
        fds[at++] = (struct pollfd){.fd = c->channel.fd,
            .events = POLLIN | (c->channel.output ? POLLOUT : 0)};
    }
    for (struct vm_launch *job = vm->launches; job; job = job->next)
        if (job->fd >= 0) fds[at++] = (struct pollfd){.fd = job->fd, .events = POLLIN};
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (native->channel.fd >= 0) {
            bool reading = native_receiving(connection_for(vm, native->session, false));
            fds[at++] = (struct pollfd){
                .fd = reading || native->channel.output ? native->channel.fd : -1,
                .events = (reading ? POLLIN : 0) | (native->channel.output ? POLLOUT : 0)};
        }
        int fd = snag_vm_terminal_fd(native->terminal);
        if (fd >= 0) fds[at++] = (struct pollfd){.fd = fd, .events = POLLIN |
            (snag_vm_terminal_writing(native->terminal) ? POLLOUT : 0)};
    }
    int ready = poll(fds, (nfds_t)count, timeout);
    if (ready >= 0) ready = (fds[0].revents & POLLIN ? SNAG_TERM_WAIT_INPUT : 0) |
        (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL) ? SNAG_TERM_WAIT_END : 0);
#endif /* _WIN32 */
    if (ready < 0) return errno == EINTR ? 0 : -1;
    if (ready & SNAG_TERM_WAIT_END) {
        vm->quit = true;
        return 0;
    }
    if (ready > 0 && (ready & SNAG_TERM_WAIT_INPUT)) {
        unsigned char bytes[8192];
        ssize_t count = snag_term_input_read(&vm->terminal, bytes, sizeof(bytes));
        if (count < 0 && errno != EAGAIN && errno != EINTR) return -1;
        uint64_t now = snag_monotonic_ms();
        vm->reading_input = true;
        for (ssize_t i = 0; i < count; ++i) {
            if (snag_vm_input_feed(&vm->input, bytes + i, 1u, now, input_event, vm) < 0) {
                vm->reading_input = false;
                return -1;
            }
            if (vm->classic_pending) {
                /* The decoder has consumed the command's Enter. The remainder
                 * belongs to the terminal owner, including escape/paste bytes. */
                if (snag_buf_append(&vm->classic.bytes, bytes + i + 1,
                    (size_t)(count - i - 1)) < 0) return -1;
                changed(vm);
                break;
            }
        }
        vm->reading_input = false;
    }
    if (vm->classic_pending) return 0;
    vm->reading_input = true;
    int expired = snag_vm_input_expire(&vm->input, snag_monotonic_ms(), input_event, vm);
    vm->reading_input = false;
    return expired;
}

static void
inline_report(struct vm *vm, struct snag_vm_buffer *source,
    struct snag_vm_connection *owner, json_t *report, uint64_t seq)
{
    for (size_t i = 0u; i < json_array_size(source->inline_reports); ++i) {
        const json_t *item = json_array_get(source->inline_reports, i);
        if (!strcmp(snag_json_string(json_object_get(item, "report"), "id"),
            snag_json_string(report, "id"))) return;
    }
    json_t *last = json_array_get(source->inline_reports,
        json_array_size(source->inline_reports) - 1u);
    uint64_t previous = (uint64_t)json_integer_value(json_object_get(last, "seq"));
    if (seq < previous) seq = previous;
    json_t *item = json_pack("{s:s,s:I,s:O}", "session", owner->session,
        "seq", (json_int_t)seq, "report", report);
    if (!item || json_array_append_new(source->inline_reports, item) < 0) {
        notice(vm, "Cannot retain command output in transcript; :reports opens it");
        return;
    }
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *w = &vm->windows[i];
        if (w->kind == VIEW_TRANSCRIPT && window_buffer(vm, w) == source)
            queue_history(vm, w, w->follow ? LOAD_LAST : LOAD_KEEP);
    }
    changed(vm);
}

/* Deferred control results use the owner's retained completion report. Reconcile
 * only when that catalogue changes or a command receipt establishes its origin. */
static void
inline_completions(struct vm *vm, struct snag_vm_connection *owner)
{
    static const char suffix[] = " (completion)";
    owner->reports_changed = false;
    for (size_t i = 0u; i < json_array_size(owner->reports); ++i) {
        json_t *report = json_array_get(owner->reports, i);
        const char *command = snag_json_string(report, "command");
        size_t length = strlen(command), suffix_length = sizeof(suffix) - 1u;
        if (length <= suffix_length || strcmp(command + length - suffix_length, suffix)) continue;
        size_t prefix = length - suffix_length;
        /* Each control kind coalesces requests until its completion report.
         * Catalogue order identifies that group, even across reconnect. Match
         * retained request report IDs, so old chats do not receive later work. */
        for (size_t j = i; j > 0u; --j) {
            const json_t *request = json_array_get(owner->reports, j - 1u);
            const char *original = snag_json_string(request, "command");
            if (!strcmp(original, command)) break;
            if (strlen(original) != prefix || strncmp(original, command, prefix)) continue;
            for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
                for (struct snag_vm_buffer *b = c->buffers; b; b = b->next) {
                    for (size_t n = json_array_size(b->inline_reports); n > 0u; --n) {
                        const json_t *item = json_array_get(b->inline_reports, n - 1u);
                        if (strcmp(snag_json_string(item, "session"), owner->session) ||
                            strcmp(snag_json_string(json_object_get(item, "report"), "id"),
                                snag_json_string(request, "id"))) continue;
                        struct snag_journal_cursor tail;
                        uint64_t seq = (uint64_t)json_integer_value(json_object_get(item, "seq"));
                        if (snag_vm_connection_tail(c, &tail)) seq = tail.next_seq - 1u;
                        inline_report(vm, b, owner, report, seq);
                        break;
                    }
                }
            }
        }
    }
}

static void
connection_step(struct vm *vm, struct snag_vm_connection *c)
{
    struct snag_vm_buffer *focused = focused_buffer(vm);
    struct snag_vm_buffer *feedback = submission_from(vm, focused);
    if (!feedback && focused && focused->connection == c) {
        for (struct snag_vm_buffer *b = c->buffers; b; b = b->next) {
            if (!b->pending || b->request_window != vm->windows[vm->focus].id) continue;
            if (feedback) { feedback = NULL; break; }
            feedback = b;
        }
    }
    if (!feedback) feedback = focused;
    char buffer_previous[256] = "";
    if (feedback && feedback->connection == c)
        memcpy(buffer_previous, feedback->message, sizeof(buffer_previous));
    uint64_t revision = c->revision;
    char previous[sizeof(c->message)];
    memcpy(previous, c->message, sizeof(previous));
    struct snag_vm_cursor before, after;
    bool had_tail = history_tail(c, &before);
    snag_vm_connection_step(c);
    if (revision != c->revision) {
        vm->buffers_dirty = true;
        if (history_tail(c, &after) && (!had_tail || before.origin != after.origin ||
            before.offset != after.offset || before.next_seq != after.next_seq)) {
            for (size_t i = 0u; i < vm->count; ++i) {
                struct vm_window *window = &vm->windows[i];
                if (window->kind == VIEW_TRANSCRIPT && !window->source_failed &&
                    !strcmp(window->session_id, c->session)) window->follow_at = 0u;
            }
        }
        if (focused_connection(vm) == c && strcmp(previous, c->message) &&
            (!vm->windows[vm->focus].native || c->control ||
             !snag_view_channel_opened(&c->channel)))
            notice(vm, c->message);
        if (feedback && feedback->connection == c &&
            strcmp(buffer_previous, feedback->message)) notice(vm, feedback->message);
        changed(vm);
    }
}

static void
native_reconcile_step(struct vm *vm)
{
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (native->phase != NATIVE_RECONCILE) continue;
        bool launching = false;
        for (size_t i = 0u; i < vm->count; ++i)
            if (vm->windows[i].id == native->window && vm->windows[i].launch)
                launching = true;
        if (launching) continue;
        struct snag_vm_connection *c = connection_for(vm, native->session, false);
        const char *error = NULL;
        if (!c || !snag_view_channel_opened(&c->channel) ||
            (c->hello && !c->bound && !c->deadline)) {
            error = c ? c->message : "Draft controller unavailable";
        } else if (!c->bound) {
            continue;
        } else if (!c->state) {
            continue;
        } else if (!json_is_object(json_object_get(c->state, "frontend")) ||
            !json_is_object(json_object_get(c->state, "prompt")) ||
            !json_is_object(json_object_get(c->state, "presentation"))) {
            error = "Owner cannot supply the standalone frontend state; use :classic";
        } else {
            bool waiting = c->draft_wait != NULL || c->channel.output != NULL;
            for (struct snag_vm_buffer *b = c->buffers; b; b = b->next) {
                if (b->pending || b->reconcile_pending) {
                    error = "Retained submission; inspect its receipt or :recover before :attach";
                    break;
                }
                if (b->draft_conflict) {
                    error = "Draft conflict; use :draft local or :draft owner, then :attach";
                    break;
                }
                if (!snag_vm_buffer_writable(b) || !snag_vm_buffer_supported(b)) {
                    if (b->draft.len) error = "Saved draft route unavailable; draft retained";
                    continue;
                }
                waiting |= b->draft_get || !b->draft_ready || b->draft_dirty;
            }
            if (!error && waiting) continue;
            if (!error) {
                native->phase = NATIVE_READY;
                continue;
            }
        }
        for (size_t i = 0u; i < vm->count; ++i) {
            if (strcmp(vm->windows[i].session_id, native->session)) continue;
            vm->windows[i].native = false;
            if (i == vm->focus) vm->composer = vm->insert = false;
        }
        native->phase = NATIVE_TERMINAL;
        command_error(vm, error);
        changed(vm);
    }
}

static void
connections_step(struct vm *vm)
{
    native_reconcile_step(vm);
    bool waiting = false, connected = false;
    bool catalog = false;
    for (size_t i = 0u; i < vm->count; ++i)
        if (vm->windows[i].kind == VIEW_BUFFERS) catalog = true;
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next) {
        connection_step(vm, c);
        for (struct snag_vm_buffer *b = c->buffers; b; b = b->next) {
            int edited = snag_vm_editor_poll(b);
            if (edited < 0) notice(vm, "Cannot continue input history search");
            if (edited) changed(vm);
            struct vm_window *window = &vm->windows[vm->focus];
            struct snag_vm_buffer *source = submission_source(vm, b);
            bool origin = source && focused_buffer(vm) == source &&
                (!b->request_window || b->request_window == window->id) &&
                window->kind == VIEW_TRANSCRIPT && !window->visual.kind &&
                !vm->copying && !vm->navigating && !vm->mode &&
                !vm->classic_pending && !vm->detach_exit && !vm->switch_workspace &&
                !vm->detach_suspend && !vm->quit_all && !vm->quit_window;
            if (b->level_ready) {
                for (size_t j = 0u; j < vm->count; ++j) {
                    struct vm_window *target = &vm->windows[j];
                    if (!source || target->kind != VIEW_TRANSCRIPT ||
                        target->id != b->request_window || window_buffer(vm, target) != source)
                        continue;
                    if (target->verbosity != b->result_level)
                        window_verbosity(vm, target, b->result_level);
                }
                b->level_ready = false;
            }
            if (b->report_open && source) {
                struct snag_journal_cursor tail;
                uint64_t seq = b->report_seq;
                if (source != b && snag_vm_connection_tail(source->connection, &tail))
                    seq = tail.next_seq - 1u;
                inline_report(vm, source, c, b->report_open, seq);
                c->reports_changed = true;
            }
            if (b->selection) {
                struct snag_vm_buffer *selected = snag_vm_buffer_get(c, b->selection, true);
                bool checkpointed = true;
                if (selected && origin && window->native) {
                    /* A receipt can beat the editor's newer typeahead on its
                     * separate channel. Never replace that pane from a stale draft. */
                    checkpointed = false;
                    for (struct vm_native *native = vm->native; native; native = native->next) {
                        if (native->window != window->id ||
                            strcmp(native->session, window->session_id)) continue;
                        checkpointed = native_checkpoint(vm, native, true) == 0;
                        break;
                    }
                    if (!checkpointed)
                        notice(vm, "Conversation unchanged; editor checkpoint unavailable");
                }
                if (selected && origin && checkpointed && !source->draft.len) {
                    bool composer = vm->composer, insert = vm->insert;
                    bool native_window = window->native;
                    if (native_window && c == source->connection) {
                        for (struct vm_native *native = vm->native; native; native = native->next) {
                            if (native->window != window->id ||
                                strcmp(native->session, window->session_id)) continue;
                            json_decref(native->selection);
                            native->selection = json_incref(b->selection);
                            break;
                        }
                    } else {
                        open_conversation(vm, selected);
                    }
                    if (native_window && c != source->connection &&
                        snag_vm_buffer_writable(selected)) {
                        attach(vm, "");
                    } else if (snag_vm_buffer_writable(selected)) {
                        vm->composer = composer;
                        vm->insert = insert;
                        if (insert) notice(vm, "");
                    }
                }
            }
            json_decref(b->selection);
            b->selection = NULL;
            json_decref(b->report_open);
            b->report_open = NULL;
            if (!b->pending) {
                json_decref(b->origin);
                b->origin = NULL;
            }
            if (b == c->rollout && b->terminal_result && b->terminal_auto && origin) {
                classic_request(vm, c->session);
            }
        }
        if (c->reports_changed) inline_completions(vm, c);
        if (c->quitting && !c->exited && c->control) waiting = true;
        if (snag_view_channel_opened(&c->channel)) connected = true;
    }
    if (catalog && vm->buffers_dirty && buffer_catalog(vm) < 0)
        notice(vm, "Cannot update buffer list");
    if (vm->detach_exit && !connected) {
        vm->detach_exit = false;
        if (save(vm, NULL) == 0) vm->quit = true;
    }
    if (vm->switch_workspace && !connected) {
        struct snag_vm_workspace *next = vm->switch_workspace;
        vm->switch_workspace = NULL;
        (void)install_workspace(vm, next);
    }
    if (vm->detach_suspend && !connected) {
        vm->detach_suspend = false;
        vm->suspend = true;
    }
    if (vm->classic_pending && !connected) vm->classic_ready = true;
    if (waiting || (direct_session(vm) && (vm->quit_all || vm->quit_window))) return;
    if (vm->quit_all) {
        vm->quit_all = false;
        if (save(vm, NULL) == 0) vm->quit = true;
    } else if (vm->quit_window) {
        uint64_t id = vm->quit_window;
        vm->quit_window = 0u;
        for (size_t i = 0u; i < vm->count; ++i) {
            if (vm->windows[i].id != id) continue;
            vm->focus = i;
            close_window(vm);
            break;
        }
    }
}

static int
output_checkpoint(void *opaque)
{
    struct vm *vm = opaque;
    if (stopped || vm->quit) return snag_errno(ECANCELED);
    if (vm->entering) return 0;
    int rc = input_ready(vm, 0);
    if (rc < 0) return rc;
    /* Owner traffic must progress while the terminal cannot accept a frame. */
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        connection_step(vm, c);
    return 0;
}

static int
emit(void *opaque, const void *text, size_t length)
{
    struct vm *vm = opaque;
    return snag_term_output_write(&vm->terminal, vm->output, text, length, true,
        output_checkpoint, vm);
}

static int
mouse_reporting(struct vm *vm)
{
    if (vm->mouse_reported == vm->mouse) return 0;
    vm->mouse_reported = vm->mouse;
    const char *modes = vm->mouse ? "\033[?1000l\033[?1002h\033[?1006h" :
        "\033[?1002l\033[?1000l\033[?1006l";
    return emit(vm, modes, strlen(modes));
}

static int
window_prompt(struct vm *vm, struct vm_window *window, struct snag_vm_connection *connection)
{
    const json_t *state = connection ? connection->state : NULL;
    struct snag_vm_buffer *buffer = window_buffer(vm, window);
    snag_buf_reset(&window->prompt);
    window->prompt.max = SIZE_MAX;
    if (buffer && buffer->editor.input && buffer->editor.input->searching) {
        const struct snag_buf *label = &buffer->editor.input->search_label;
        return snag_buf_append(&window->prompt, label->data, label->len) < 0 ? -1 :
            snag_buf_terminate(&window->prompt);
    }
    const json_t *description = json_object_get(state, "prompt");
    const json_t *values = json_object_get(description, "values");
    const json_t *frames = json_object_get(description, "frames");
    struct snag_term_prompt prompt = {.source = snag_json_string(description, "template")};
    bool described = prompt.source && json_array_size(values) == SNAG_PROMPT_FIELD_COUNT &&
        json_array_size(frames) == SNAG_TERM_SPINNER_COUNT;
    prompt.active = json_is_true(json_object_get(described ? description : state, "active"));
    prompt.mode = window->route ? 0u : prompt.active ? 2u : 1u;
    prompt.rate = vm->config.prompt_spinner_per_second;
    prompt.states = prompt.active ? 1u << SNAG_TERM_SPINNER_PROVIDER : 0u;
    const char *fallback_frames[] = {vm->config.prompt_spinner_goal,
        vm->config.prompt_spinner_provider, vm->config.prompt_spinner_tool};
    char hostname[256];
    if (described) {
        for (size_t i = 0u; i < SNAG_PROMPT_FIELD_COUNT; ++i) {
            prompt.values[i] = json_string_value(json_array_get(values, i));
            if (!prompt.values[i]) return snag_errno(EPROTO);
        }
        json_int_t rate = json_integer_value(json_object_get(description, "rate"));
        json_int_t states = json_integer_value(json_object_get(description, "states"));
        if (rate < 1 || rate > 60 || states < 0 || states >= (1 << SNAG_TERM_SPINNER_COUNT))
            return snag_errno(EPROTO);
        prompt.rate = (unsigned int)rate;
        prompt.states = (unsigned int)states;
    } else {
        prompt.source = vm->config.prompt;
        prompt.values[SNAG_PROMPT_PROVIDER] = snag_json_string(state, "provider");
        prompt.values[SNAG_PROMPT_MODEL] = snag_json_string(state, "model");
        prompt.values[SNAG_PROMPT_EFFORT] = snag_json_string(state, "effort");
        if (!prompt.values[SNAG_PROMPT_PROVIDER]) prompt.values[SNAG_PROMPT_PROVIDER] = "?";
        if (prompt.values[SNAG_PROMPT_EFFORT] &&
            !strcmp(prompt.values[SNAG_PROMPT_EFFORT], "default"))
            prompt.values[SNAG_PROMPT_EFFORT] = "medium";
        prompt.values[SNAG_PROMPT_OPERATOR] = vm->config.irc.operator_nick;
        prompt.values[SNAG_PROMPT_MODEL_NICK] = vm->config.irc.model_nick;
        prompt.values[SNAG_PROMPT_SESSION_NAME] = snag_json_string(state, "name");
        if (snag_hostname(hostname, sizeof(hostname)) < 0) memcpy(hostname, "localhost", 10u);
        prompt.values[SNAG_PROMPT_HOST] = hostname;
    }
    for (size_t i = 0u; i < SNAG_TERM_SPINNER_COUNT; ++i) {
        const char *frame = described ? json_string_value(json_array_get(frames, i)) :
            fallback_frames[i];
        if (!frame || !snag_strcpy(prompt.frames[i], sizeof(prompt.frames[i]), frame))
            return snag_errno(EPROTO);
    }
    struct snag_term term = {.capable = true, .defer_redraw = true,
        .prompt_clock = window->prompt_clock, .animation = window->animation,
        .interrupt_pending = json_is_true(json_object_get(description, "interrupted"))};
    if (snag_term_configure_prompt(&term, &prompt, &term) < 0) return -1;
    window->prompt_clock = term.prompt_clock;
    window->animation = term.animation;
    if (described) {
        (void)snag_json_integer_u64(description, "epoch", &window->animation.epoch);
        (void)snag_json_integer_u64(description, "tool_until", &window->animation.tool_until);
    }
    uint64_t now = snag_monotonic_ms();
    if (snag_term_animation_render(&window->animation, now, term.label) < 0) return -1;
    const char *name = snag_json_string(state, "name");
    char identity[SNAG_ID_HEX_LEN + 1u];
    (void)snprintf(identity, sizeof(identity), "%.8s", window->session_id);
    const char *access = connection && connection->bound ? "" :
        connection && connection->instance[0] && !connection->exited ? "view only; :attach" :
        connection && snag_view_channel_opened(&connection->channel) ? "connecting" :
            "stored; :session";
    const char *identity_role = snag_json_string(window->route, "identity");
    if (identity_role && !strcmp(identity_role, "agent")) access = "viewing model's chat";
    char destination[SNAG_TERM_LABEL_BYTES] = "";
    if (window->route) {
        const json_t *channels = json_object_get(state, "channels");
        bool labels = json_array_size(json_object_get(state, "queries")) != 0u;
        const json_t *first = NULL;
        for (size_t i = 0u; !labels && i < json_array_size(channels); ++i) {
            const json_t *route = json_object_get(json_array_get(channels, i), "route");
            if (!first) first = route;
            else if (!json_equal(json_object_get(first, "connection"),
                json_object_get(route, "connection")) ||
                !json_equal(json_object_get(first, "room"), json_object_get(route, "room")))
                labels = true;
        }
        const json_t *configured = json_object_get(description, "conversation_labels");
        if (json_is_boolean(configured)) labels = json_is_true(configured);
        if (labels || !json_object_get(window->route, "room")) {
            bool multiple = false;
            const char *endpoint = buffer ? buffer->endpoint : "";
            const json_t *connections = json_object_get(state, "connections");
            for (size_t i = 0u; i < json_array_size(connections); ++i) {
                const char *other = snag_json_string(json_array_get(connections, i), "endpoint");
                if (other && strcmp(endpoint, other)) multiple = true;
            }
            snag_term_conversation_label(NULL, multiple ? endpoint : "",
                snag_irc_conversation_name(window->route), false,
                destination, sizeof(destination));
        }
    }
    if (snag_buf_printf(&window->prompt, "[%s%s%s%s%s%s] %s%s",
        name && *name ? name : identity, *access ? "; " : "", access,
        window->follow ? "" : "; HOLD",
        !window->follow && window->end.next_seq < window->tail.next_seq ? "; newer" : "",
        window->source_failed ? "; history error, R" :
            window->load && window->load != LOAD_POLL ? "; loading" : "",
        destination, term.label) < 0) return -1;
    uint64_t due = snag_term_animation_due(&window->animation, now);
    if (due && (!vm->prompt_due || due < vm->prompt_due)) vm->prompt_due = due;
    return 0;
}

static int
draw_composer(struct vm *vm, struct vm_window *window, struct snag_vm_buffer *buffer,
    size_t *height, size_t history_rows, bool cursor_visible)
{
    const struct snag_vm_rectangle *r = &window->rectangle;
    if (window_prompt(vm, window, buffer ? buffer->connection : NULL) < 0) return -1;
    const char *text = buffer && buffer->draft.len ? (const char *)buffer->draft.data : "";
    size_t length = buffer ? buffer->draft.len : 0u;
    size_t cursor = buffer ? buffer->cursor : 0u;
    struct snag_buf frame = {0};
    struct snag_term_composer_layout layout;
    if (snag_term_composer_frame((const char *)window->prompt.data, text, length, cursor,
        r->columns, &frame, &layout) < 0) { snag_buf_free(&frame); return -1; }
    size_t rows = *height > 2u ? *height - 2u : 1u;
    size_t top = window->composer_top;
    if (window->center_composer) {
        top = layout.cursor_row > rows / 2u ? layout.cursor_row - rows / 2u : 0u;
        window->center_composer = false;
    }
    snag_term_composer_viewport(*height, layout.cursor_row, layout.end_row, &top, &rows);
    window->composer_top = top;
    *height -= rows;
    size_t gap = 0u;
    struct snag_vm_document_row last;
    if (window->follow && history_rows &&
        !snag_vm_document_row(window->document, history_rows - 1u, &last)) {
        gap = (size_t)json_integer_value(json_object_get(
            snag_vm_document_block(window->document, last.block), "prompt_gap"));
        if (gap > *height) gap = *height;
        *height -= gap;
    }
    window->composer_row = r->row +
        (window->follow && history_rows < *height ? history_rows : *height) + gap;
    window->composer_rows = rows;
    int rc = 0;
    for (size_t i = 0u, at = 0u; i < top + rows && at <= frame.len; ++i) {
        struct snag_term_prompt_row row = snag_term_prompt_row(&frame, at, r->columns);
        if (i >= top) {
            size_t y = window->composer_row + i - top;
            rc = snag_vm_grid_text(&vm->grid, y, r->column, r->columns,
                (const char *)frame.data + at, row.end - at, 0u);
            size_t label_end = row.end < layout.label ? row.end : layout.label;
            size_t colored = at < label_end ?
                snag_term_text_width((const char *)frame.data + at, label_end - at) : 0u;
            for (size_t x = 0u; vm->grid.color && x < colored && x < r->columns; ++x)
                vm->grid.back.cells[y * vm->grid.columns + r->column + x].style =
                    window->id == vm->windows[vm->focus].id ? SNAG_VM_REVERSE :
                        SNAG_VM_BOLD | SNAG_VM_REVERSE | SNAG_VM_CYAN;
            if (rc < 0) break;
        }
        at = row.next;
    }
    if (cursor_visible) {
        vm->cursor_row = window->composer_row + layout.cursor_row - top;
        vm->cursor_column = r->column + layout.cursor_column;
    }
    snag_buf_free(&frame);
    return rc;
}

static void
highlight_selection(struct vm *vm, const struct vm_window *window,
    const struct snag_vm_document_row *row, size_t screen_row)
{
    if (!window->visual.kind) return;
    struct snag_vm_anchor first = window->visual.first, last = history_anchor(window);
    if (snag_vm_anchor_compare(&first, &last) > 0) {
        struct snag_vm_anchor swap = first;
        first = last;
        last = swap;
    }
    const json_t *block = snag_vm_document_block(window->document, row->block);
    const char *text = snag_vm_document_text(window->document, row);
    size_t length = strlen(text);
    size_t current_width, current_column = history_column(window, &current_width);
    size_t left = current_column < window->visual_column ? current_column : window->visual_column;
    size_t right = current_column > window->visual_column ? current_column + current_width :
        window->visual_column + window->visual_width;
    if (window->visual.kind != SNAG_VM_SELECT_CHAR) {
        struct snag_vm_anchor *ends[] = {&first, &last};
        for (size_t i = 0u; i < 2u; ++i) {
            struct snag_vm_anchor *anchor = ends[i];
            if (anchor->heading != row->heading ||
                strcmp(anchor->key, snag_json_string(block, "key"))) continue;
            uint64_t byte = row->heading ? anchor->byte :
                snag_vm_source_position(block, anchor->byte, false);
            if (byte > length) continue;
            size_t at = i ? snag_vm_text_line_end(text, length, (size_t)byte) :
                snag_vm_text_line_start(text, length, (size_t)byte);
            anchor->byte = snag_vm_document_source(window->document, row, at);
        }
    }
    size_t column = row->column;
    for (size_t at = row->begin; at < row->end;) {
        struct snag_vm_glyph glyph = snag_vm_glyph(text + at, row->end - at, column, false);
        struct snag_vm_anchor point = {.seq =
            (uint64_t)json_integer_value(json_object_get(block, "seq")),
            .byte = snag_vm_document_source(window->document, row, at),
            .heading = row->heading, .order = snag_vm_search_order(block)};
        (void)snprintf(point.key, sizeof(point.key), "%s", snag_json_string(block, "key"));
        bool selected = snag_vm_anchor_compare(&point, &first) >= 0 &&
            snag_vm_anchor_compare(&point, &last) <= 0;
        if (window->visual.kind == SNAG_VM_SELECT_BLOCK)
            selected = selected && column < right && column + glyph.columns > left;
        if (selected) {
            size_t x = window->rectangle.column + column - row->column;
            size_t end = x + glyph.columns;
            size_t limit = window->rectangle.column + window->rectangle.columns;
            if (end > limit) end = limit;
            for (; x < end; ++x)
                vm->grid.back.cells[screen_row * vm->grid.columns + x].style |= SNAG_VM_REVERSE;
        }
        column += glyph.columns;
        at += glyph.bytes;
    }
}

static int
buffer_row(struct snag_buf *text, const json_t *row)
{
    const json_t *route = json_object_get(row, "route");
    int rank = buffer_rank(route);
    const char *identity = snag_json_string(route, "identity");
    const char *label = snag_json_string(row, "label");
    if (snag_buf_printf(text, "%.8s %s%s%s [%s]", snag_json_string(row, "id"),
        rank < 0 ? "" : rank ? "    /" : "  ", label, rank == 0 ? "/" : "",
        identity ? !strcmp(identity, "agent") ? "model's chat" : "your chat" :
            "rollout") < 0) return -1;
    if (rank >= 0) {
        if (!json_is_true(json_object_get(row, "activity_exact"))) {
            if (snag_buf_printf(text, " [? unread]") < 0) return -1;
        } else if (snag_buf_printf(text, " [%llu unread]", (unsigned long long)
            json_integer_value(json_object_get(row, "unread"))) < 0) return -1;
    } else if (snag_buf_printf(text, " [%s]", snag_json_string(row, "owner")) < 0) return -1;
    const char *flags[] = {"draft", "pending", "stale"};
    for (size_t i = 0u; i < sizeof(flags) / sizeof(flags[0]); ++i) {
        if (json_is_true(json_object_get(row, flags[i])) &&
            snag_buf_printf(text, " [%s]", i == 2u ? "old route" : flags[i]) < 0) return -1;
    }
    const json_t *connected = json_object_get(row, "connected");
    if (json_is_object(connected)) connected = json_object_get(connected, identity);
    if (rank >= 0 && snag_buf_printf(text, " [%s]", json_is_true(connected) ?
        json_is_false(json_object_get(row, "joined")) ? "left" : "connected" :
        json_is_false(connected) ? "disconnected" : "unknown") < 0) return -1;
    if (rank == 0) {
        const json_t *agent = json_object_get(json_object_get(row, "connected"), "agent");
        if (snag_buf_printf(text, " [agent %s]", json_is_true(agent) ? "connected" :
            json_is_false(agent) ? "disconnected" : "unknown") < 0) return -1;
    }
    json_int_t timestamp = json_integer_value(json_object_get(row, "time"));
    if (timestamp > 0) {
        time_t seconds = (time_t)(timestamp / 1000);
        struct tm local;
        char time[32];
        if (snag_localtime(&seconds, &local) &&
            strftime(time, sizeof(time), "%m-%d %H:%M:%S", &local) &&
            snag_buf_printf(text, "  %s", time) < 0) return -1;
    }
    return 0;
}

static unsigned int
document_style(const json_t *block, bool heading)
{
    const char *kind = snag_json_string(block, "kind");
    if (!kind) return heading ? SNAG_VM_BOLD : 0u;
    if (!strcmp(kind, "reasoning")) return SNAG_VM_DIM;
    if (!heading) return 0u;
    unsigned int color = 0u;
    if (!strcmp(kind, "assistant")) color = SNAG_VM_CYAN;
    else if (snag_string_in(kind,
        "input_received steering_added future_turn_queued future_turn_edited"))
        color = SNAG_VM_MAGENTA;
    else if (!strcmp(kind, "irc")) color = SNAG_VM_BLUE;
    else if (!strcmp(kind, "goal")) color = SNAG_VM_YELLOW;
    else if (snag_string_in(kind, "response_failed turn_failed")) color = SNAG_VM_RED;
    else if (snag_string_in(kind, "response_interrupted turn_interrupted")) color = SNAG_VM_YELLOW;
    else if (snag_string_in(kind, "tool_started tool_finished")) {
        static const unsigned int colors[] = {
            SNAG_VM_YELLOW, SNAG_VM_GREEN, SNAG_VM_YELLOW, SNAG_VM_RED};
        json_int_t role = json_integer_value(json_object_get(block, "role"));
        if (role >= SNAG_ROLE_ACTIVITY && role <= SNAG_ROLE_ERROR) color = colors[role];
    }
    return SNAG_VM_BOLD | color;
}

static void
row_styles(struct vm *vm, const struct snag_vm_rectangle *rectangle, size_t screen_row,
    const json_t *block, const struct snag_vm_document_row *row, const char *text)
{
    const json_t *styles = json_object_get(block, "styles");
    if (!styles || row->heading) return;
    size_t at = row->begin, column = 0u, span = 0u;
    while (span < json_array_size(styles) &&
        (size_t)json_integer_value(json_array_get(json_array_get(styles, span), 1u)) <= at) {
        ++span;
    }
    while (at < row->end && column < rectangle->columns) {
        while (span < json_array_size(styles) &&
            (size_t)json_integer_value(json_array_get(json_array_get(styles, span), 1u)) <= at) {
            ++span;
        }
        const json_t *run = json_array_get(styles, span);
        unsigned int style = (unsigned int)json_integer_value(json_array_get(run, 2u));
        struct snag_vm_glyph glyph = snag_vm_glyph(text + at, row->end - at,
            row->column + column, false);
        for (size_t n = 0u; n < glyph.columns && column < rectangle->columns; ++n, ++column) {
            vm->grid.back.cells[screen_row * vm->grid.columns +
                rectangle->column + column].style = style;
        }
        at += glyph.bytes;
    }
}

static const char *
input_mode(const struct vm *vm, const struct vm_window *window)
{
    return vm->mode ? "COMMAND-LINE" : vm->insert ? "INSERT" :
        window->visual.kind == SNAG_VM_SELECT_LINE ? "VISUAL LINE" :
        window->visual.kind == SNAG_VM_SELECT_BLOCK ? "VISUAL BLOCK" :
        window->visual.kind ? "VISUAL" : "NORMAL";
}

static int
draw_window(void *opaque, const struct snag_vm_rectangle *rectangle)
{
    struct vm *vm = opaque;
    size_t index = 0u;
    while (index < vm->count && vm->windows[index].id != rectangle->window) ++index;
    if (index == vm->count) return -1;
    struct vm_window *window = &vm->windows[index];
    bool taller = rectangle->rows > window->rectangle.rows;
    window->rectangle = *rectangle;
    window->history_rows = window->composer_rows = 0u;
    if (!rectangle->visible) return 0;
    if (rectangle->column) {
        for (size_t row = rectangle->row; row < rectangle->row + rectangle->rows; ++row)
            if (snag_vm_grid_text(&vm->grid, row, rectangle->column - 1u, 1u,
                "│", strlen("│"), SNAG_VM_DIM | SNAG_VM_CYAN) < 0) return -1;
    }
    if (rectangle->row) {
        for (size_t column = rectangle->column;
            column < rectangle->column + rectangle->columns; ++column)
            if (snag_vm_grid_text(&vm->grid, rectangle->row - 1u, column, 1u,
                "─", strlen("─"), SNAG_VM_DIM | SNAG_VM_CYAN) < 0) return -1;
    }
    size_t height = window->kind == VIEW_TRANSCRIPT ? rectangle->rows :
        rectangle->rows > 1u ? rectangle->rows - 1u : 0u;
    struct snag_vm_terminal *terminal = native_for(vm, window);
    if (terminal) {
        if (snag_vm_terminal_resize(terminal,
            rectangle->rows, rectangle->columns) < 0) return -1;
        if (snag_vm_terminal_draw(terminal, &vm->grid, rectangle, window->native_offset,
            index == vm->focus && !vm->mode ? &vm->cursor_row : NULL,
            index == vm->focus && !vm->mode ? &vm->cursor_column : NULL) < 0) return -1;
        size_t cells = (size_t)rectangle->rows * rectangle->columns;
        if (window->native_width != rectangle->columns || window->native_anchor >= cells ||
            window->native_cursor >= cells) window->native_select = false;
        if (window->native_select) {
            size_t first = window->native_anchor < window->native_cursor ?
                window->native_anchor : window->native_cursor;
            size_t last = window->native_anchor > window->native_cursor ?
                window->native_anchor : window->native_cursor;
            size_t base = (rectangle->row + first / rectangle->columns) * vm->grid.columns +
                rectangle->column;
            while (first % rectangle->columns &&
                vm->grid.back.cells[base + first % rectangle->columns].continuation) --first;
            while (last + 1u < cells && (last + 1u) % rectangle->columns &&
                vm->grid.back.cells[(rectangle->row + (last + 1u) / rectangle->columns) *
                    vm->grid.columns + rectangle->column +
                    (last + 1u) % rectangle->columns].continuation) ++last;
            for (size_t at = first; at <= last; ++at) {
                size_t row = rectangle->row + at / rectangle->columns;
                size_t column = rectangle->column + at % rectangle->columns;
                vm->grid.back.cells[row * vm->grid.columns + column].style ^= SNAG_VM_REVERSE;
            }
            if (index == vm->focus && !vm->mode) {
                vm->cursor_row = rectangle->row + window->native_cursor / rectangle->columns;
                vm->cursor_column = rectangle->column + window->native_cursor % rectangle->columns;
            }
        }
        return 0;
    }
    if (window->native) {
        static const char text[] = "Opening standalone frontend; saved drafts remain retained";
        return snag_vm_grid_text(&vm->grid, rectangle->row, rectangle->column,
            rectangle->columns, text, sizeof(text) - 1u, SNAG_VM_DIM);
    }
    struct snag_vm_buffer *b = window_buffer(vm, window);
    bool editing = index == vm->focus && vm->composer && snag_vm_buffer_writable(b) && !vm->mode;
    size_t count = row_count(vm, window);
    bool prompt_cursor = index == vm->focus && !vm->mode &&
        window->kind == VIEW_TRANSCRIPT && (editing || window->follow || !count);
    if (window->kind == VIEW_TRANSCRIPT && height &&
        draw_composer(vm, window, b, &height, count, prompt_cursor) < 0) return -1;
    window->history_rows = height;
    if (document_view(window) && window->follow)
        window->top = count > height ? count - height : 0u;
    if (window->selected >= count) window->selected = count ? count - 1u : 0u;
    if (window->top > window->selected) window->top = window->selected;
    if (height && window->selected - window->top >= height)
        window->top = window->selected - height + 1u;
    if (document_view(window)) {
        if (window->document && (taller ||
            snag_vm_document_columns(window->document) != rectangle->columns) &&
            !window->load && vm->page.window != window->id && vm->scan.window != window->id)
            queue_history(vm, window, window->follow ? LOAD_LAST : LOAD_KEEP);
        struct snag_vm_document_row row;
        for (size_t i = window->top; i < count && i - window->top < height; ++i) {
            int rc = i == window->top ? snag_vm_document_row(window->document, i, &row) :
                snag_vm_document_row_next(window->document, &row);
            if (rc < 0) return -1;
            const char *text = snag_vm_document_text(window->document, &row);
            unsigned int style = document_style(
                snag_vm_document_block(window->document, row.block), row.heading);
            if (snag_vm_grid_text_column(&vm->grid, rectangle->row + i - window->top,
                rectangle->column, rectangle->columns, text + row.begin, row.end - row.begin,
                style, row.column) < 0) return -1;
            row_styles(vm, rectangle, rectangle->row + i - window->top,
                snag_vm_document_block(window->document, row.block), &row, text);
            highlight_selection(vm, window, &row, rectangle->row + i - window->top);
            if (i == window->selected && index == vm->focus && !prompt_cursor) {
                const json_t *block = snag_vm_document_block(window->document, row.block);
                size_t byte = row.begin;
                if (window->anchor_heading == row.heading &&
                    !strcmp(window->anchor_key, snag_json_string(block, "key"))) {
                    uint64_t at = row.heading || !window->anchor_source ? window->anchor_byte :
                        snag_vm_source_position(block, window->anchor_byte, false);
                    if (at >= row.begin && at <= row.end) byte = (size_t)at;
                }
                size_t column = 0u;
                for (size_t at = row.begin; at < byte;) {
                    struct snag_vm_glyph glyph = snag_vm_glyph(text + at, row.end - at,
                        row.column + column, false);
                    if (glyph.bytes > byte - at) break;
                    column += glyph.columns;
                    at += glyph.bytes;
                }
                vm->cursor_row = rectangle->row + i - window->top;
                vm->cursor_column = rectangle->column +
                    (column < rectangle->columns ? column : rectangle->columns - 1u);
            }
        }
    }
    json_t *rows = view_rows(vm, window);
    size_t visible = window->kind == VIEW_SESSIONS ? 1u : 0u;
    size_t available = window->kind == VIEW_HELP ? count : json_array_size(rows);
    if (window->kind == VIEW_SESSIONS && !window->top && height &&
        snag_vm_grid_text(&vm->grid, rectangle->row, rectangle->column,
            rectangle->columns, "New session", sizeof("New session") - 1u,
            !window->selected ? SNAG_VM_REVERSE : 0u) < 0) return -1;
    if (window->kind == VIEW_SESSIONS && count == 1u && height > 1u &&
        vm->page.generation && !vm->page.window) {
        const char *message = "Preparing session list…";
        if (snag_vm_grid_text(&vm->grid, rectangle->row + 1u, rectangle->column,
                rectangle->columns, message, strlen(message), SNAG_VM_DIM) < 0) return -1;
    }
    for (size_t i = 0u; !document_view(window) && i < available; ++i) {
        json_t *row = json_array_get(rows, i);
        if (window->kind != VIEW_HELP && !matches(window, row)) continue;
        size_t position = visible++;
        if (position < window->top || position - window->top >= height) continue;
        struct snag_buf text = {.max = SNAG_MAX_DIRECT_PROMPT};
        if (window->kind == VIEW_HELP) {
            (void)snag_buf_printf(&text, "%s", help_rows[i]);
        } else if (window->kind == VIEW_REPORTS) {
            const char *command = snag_json_string(row, "command");
            if (snag_buf_printf(&text, "%.8s  ", snag_json_string(row, "id")) < 0 ||
                snag_vm_report_text((const unsigned char *)command, strlen(command),
                    &vm->secrets.wire, NULL, NULL, &text) < 0) {
                snag_buf_free(&text);
                return -1;
            }
        } else if (window->kind == VIEW_BUFFERS) {
            if (buffer_row(&text, row) < 0) { snag_buf_free(&text); return -1; }
        } else if (window->kind == VIEW_WORKSPACES) {
            const char *error = snag_json_string(row, "error");
            const char *name = snag_json_string(row, "name");
            (void)snag_buf_printf(&text, "%.8s %-6s %s%s", snag_json_string(row, "id"),
                error ? "error" : json_is_true(json_object_get(row, "open")) ? "open" : "stored",
                name ? name : "", error ? error : "");
        } else {
            json_t *cells = json_object_get(row, "cells");
            static const size_t order[] = {0u, 4u, 1u, 2u, 3u, 5u, 6u};
            for (size_t c = 0u; c < sizeof(order) / sizeof(order[0]); ++c) {
                const char *cell = json_string_value(json_array_get(cells, order[c]));
                if (cell) (void)snag_buf_printf(&text, "%s%s", c ? "  " : "", cell);
            }
        }
        int rc = snag_vm_grid_text(&vm->grid, rectangle->row + position - window->top,
            rectangle->column, rectangle->columns, (const char *)text.data, text.len,
            position == window->selected ? SNAG_VM_REVERSE : 0u);
        snag_buf_free(&text);
        if (rc < 0) return -1;
    }
    char status[512];
    (void)snprintf(status, sizeof(status), "%s  %zu/%zu%s%s", view_names[window->kind],
        count ? window->selected + 1u : 0u, count,
        window->filter && *window->filter ? " /" : "", window->filter ? window->filter : "");
    if (window->kind == VIEW_TRANSCRIPT) return 0;
    if (window->kind == VIEW_REPORT) {
        (void)snprintf(status, sizeof(status), "REPORT %.8s %.8s  %zu/%zu%s%s",
            window->session_id, snag_json_string(window->report, "id"),
            count ? window->selected + 1u : 0u, count,
            window->load || vm->page.window == window->id || vm->scan.window == window->id ?
                "  loading" : "",
            window->source_failed ? "  source error; R" : "");
    }
    size_t status_row = rectangle->row + rectangle->rows - 1u;
    unsigned int style = index == vm->focus ?
        SNAG_VM_REVERSE : SNAG_VM_BOLD | SNAG_VM_REVERSE | SNAG_VM_CYAN;
    for (size_t column = rectangle->column;
        column < rectangle->column + rectangle->columns; ++column)
        vm->grid.back.cells[status_row * vm->grid.columns + column].style = style;
    char labeled[sizeof(status) + 32u];
    const char *mode = input_mode(vm, window);
    if (index == vm->focus)
        (void)snprintf(labeled, sizeof(labeled), "%s %s", mode, status);
    else (void)snprintf(labeled, sizeof(labeled), "%s", status);
    return snag_vm_grid_text(&vm->grid, status_row, rectangle->column,
        rectangle->columns, labeled, strlen(labeled), style);
}

static int
painted_read(struct vm *vm)
{
    if (vm->dirty || resized || vm->unfocused) return 0;
    struct vm_window *window = &vm->windows[vm->focus];
    if (window->kind != VIEW_TRANSCRIPT || !window->rectangle.visible || !window->follow ||
        !window->document || window->incomplete || window->source_failed ||
        window->load || vm->page.window == window->id || vm->scan.window == window->id ||
        window->end.next_seq != window->tail.next_seq || !window->end.next_seq) return 0;
    size_t count = row_count(vm, window);
    if (!count || count - 1u < window->top ||
        count - 1u - window->top >= window->history_rows) return 0;
    struct snag_vm_buffer *buffer = window_buffer(vm, window);
    struct snag_journal_cursor shown = snag_vm_cursor_canonical(window->end);
    if (!buffer || !json_is_object(buffer->route) ||
        json_object_get(buffer->connection->state, "presentation_error") ||
        !shown.next_seq || !snag_vm_buffer_read(buffer, shown.next_seq - 1u)) return 0;
    changed(vm);
    for (size_t i = 0u; i < vm->count; ++i)
        if (vm->windows[i].kind == VIEW_BUFFERS) return buffer_catalog(vm);
    return 0;
}

static int
draw(struct vm *vm)
{
    size_t rows = snag_term_host_rows(), columns = snag_term_host_columns();
    if (!rows) rows = 1u;
    if (!columns) columns = 1u;
    if (rows != vm->grid.rows || columns != vm->grid.columns) vm->mouse_down = false;
    if (snag_vm_grid_resize(&vm->grid, rows, columns) < 0) return -1;
    vm->dirty = false;
    vm->prompt_due = 0u;
    if (mouse_reporting(vm) < 0) return -1;
    vm->cursor_row = vm->cursor_column = SIZE_MAX;
    snag_vm_grid_begin(&vm->grid);
    if (snag_vm_layout_place(vm->layout, vm->windows[vm->focus].id,
        rows > 1u ? (unsigned int)rows - 1u : 1u, (unsigned int)columns, draw_window, vm) < 0)
        return -1;
    size_t cursor = 0u;
    if (vm->mode) {
        const char *prefix = vm->search_command && vm->mode == '/' ? "command › /search " : NULL;
        size_t prefix_bytes = prefix ? strlen(prefix) : 1u;
        size_t prefix_cells = prefix ?
            snag_vm_text_column(prefix, prefix_bytes, prefix_bytes, false) : 1u;
        if (prefix_cells >= columns) prefix_cells = columns > 1u ? columns - 1u : 1u;
        size_t start = 0u;
        size_t column = snag_vm_text_column((const char *)vm->command.data,
            vm->command.len, vm->command_cursor, false);
        if (column + prefix_cells + 1u > columns)
            start = snag_vm_text_at_column((const char *)vm->command.data,
                vm->command.len, 0u, column + prefix_cells + 1u - columns, false);
        size_t start_column = snag_vm_text_column((const char *)vm->command.data,
            vm->command.len, start, false);
        if (snag_vm_grid_text(&vm->grid, rows - 1u, 0u, prefix_cells,
            prefix ? prefix : &vm->mode, prefix_bytes, SNAG_VM_BOLD) < 0 ||
            snag_vm_grid_text_column(&vm->grid, rows - 1u, prefix_cells, columns - prefix_cells,
                vm->command.data ? (const char *)vm->command.data + start : "",
                vm->command.len - start, 0u, start_column) < 0) return -1;
        cursor = column - start_column + prefix_cells;
        if (cursor >= columns) cursor = columns - 1u;
    } else {
        static const char recover[] = "  Retained frontend input; :recover  ";
        char line[sizeof(vm->message) + sizeof("COMMAND-LINE") + sizeof(recover) + 2u];
        const struct vm_window *window = &vm->windows[vm->focus];
        const char *mode = input_mode(vm, window);
        bool retained = false;
        for (const struct vm_native *native = vm->native; native; native = native->next)
            if (native->recover_input && !strcmp(native->session, window->session_id))
                retained = true;
        bool labeled = !retained && !strncmp(vm->message, mode, strlen(mode));
        (void)snprintf(line, sizeof(line), "%s%s%s%s", labeled ? "" : mode,
            retained ? recover : "",
            labeled || !vm->message[0] || retained ? "" : "  ", vm->message);
        if (snag_vm_grid_text(&vm->grid, rows - 1u, 0u, columns,
            line, strlen(line), 0u) < 0) return -1;
    }
    int rc = !vm->mode && vm->cursor_row < rows && vm->cursor_column < columns ?
        snag_vm_grid_flush(&vm->grid, vm->cursor_row, vm->cursor_column, true, emit, vm) :
        snag_vm_grid_flush(&vm->grid, rows - 1u, cursor, vm->mode != 0, emit, vm);
    if (rc < 0) return rc;
    /* Both the private receipt and the ordered PTY marker must precede this
     * completed grid flush. A control socket alone cannot prove terminal paint. */
    for (struct vm_native *native = vm->native; native; native = native->next) {
        if (!native->terminal || !native->audio_ready ||
            native->audio_forwarded == native->audio_ready ||
            native->acknowledged != native->serial ||
            snag_vm_terminal_frame(native->terminal) != native->serial) continue;
        struct vm_window *window = NULL;
        for (size_t i = 0u; i < vm->count; ++i)
            if (vm->windows[i].id == native->window) window = &vm->windows[i];
        if (!window || !window->native || window->native_offset ||
            !window->rectangle.visible) continue;
        struct snag_vm_connection *connection = connection_for(vm, native->session, false);
        if (!connection || !connection->frontend_audio || connection->channel.output) {
            vm->dirty = true;
            continue;
        }
        if (snag_vm_connection_presented(connection, native->audio_ready) < 0) return -1;
        native->audio_forwarded = native->audio_ready;
    }
    return painted_read(vm);
}

static void
collect(struct vm *vm, struct vm_read *read)
{
    struct snag_vm_read_result *result = snag_vm_reader_take(read->reader);
    if (!result) {
        uint64_t bytes, events, total;
        if (read == &vm->scan && (vm->searching || vm->copying || vm->navigating) &&
            snag_vm_reader_progress(read->reader, read->generation, &bytes, &events, &total)) {
            char progress[160];
            (void)snprintf(progress, sizeof(progress),
                "%s %llu/%llu bytes, %llu events; Ctrl-C cancels",
                vm->copying ? "Copying" : vm->navigating ? "Moving" : "Searching",
                (unsigned long long)bytes,
                (unsigned long long)total, (unsigned long long)events);
            if (vm->copying || vm->navigating) notice(vm, progress);
            else search_notice(vm, progress);
        }
        return;
    }
    uint64_t target = read->window;
    enum history_load load = read->load;
    read->generation = read->window = 0u;
    if (read == &vm->scan) vm->searching = vm->copying = vm->navigating = false;
    if (result->request.selection.kind) {
        if (result->error_number) notice(vm, result->error);
        else if (!result->copied.length) notice(vm, "Empty motion; register preserved");
        else {
            snag_vm_register_free(&vm->reg);
            vm->reg = result->copied;
            memset(&result->copied, 0, sizeof(result->copied));
            (void)snprintf(vm->message, sizeof(vm->message), "Yanked %llu bytes%s",
                (unsigned long long)vm->reg.length, vm->reg.file ? " (file-backed register)" : "");
            vm->dirty = true;
            clipboard_yank(vm);
        }
        for (size_t i = 0u; !result->error_number && i < vm->count; ++i) {
            if (vm->windows[i].id == target)
                vm->windows[i].visual.kind = SNAG_VM_SELECT_NONE;
        }
        snag_vm_read_result_free(result);
        drain_input(vm);
        return;
    }
    if (result->request.navigation.kind) {
        if (result->error_number) {
            restore_motion(vm, true);
            notice(vm, result->error);
        } else {
            vm->motion_loading = true;
            for (size_t i = 0u; i < vm->count; ++i) {
                struct vm_window *window = &vm->windows[i];
                if (window->id != target || !document_view(window)) continue;
                memcpy(window->anchor_key, result->match.key, sizeof(window->anchor_key));
                window->anchor_seq = result->match.seq;
                window->anchor_byte = result->match.byte;
                window->anchor_heading = result->match.heading;
                window->anchor_source = true;
                queue_history(vm, window, window->kind == VIEW_REPORT ? LOAD_KEEP : LOAD_ANCHOR);
            }
            notice(vm, result->incomplete ? "Position in incomplete snapshot" : "Position found");
        }
        snag_vm_read_result_free(result);
        drain_input(vm);
        return;
    }
    if (result->request.query) {
        if (result->error_number) search_notice(vm, result->error);
        else {
            const char *status = result->found ? result->incomplete ?
                "Match in incomplete snapshot" : result->wrapped ? "Match (wrapped)" : "Match" :
                result->incomplete ? "Search incomplete: unfinished journal suffix" : "No matches";
            search_notice(vm, result->found ? "Loading search result… Ctrl-C cancels" : status);
            for (size_t i = 0u; result->found && i < vm->count; ++i) {
                struct vm_window *window = &vm->windows[i];
                if (window->id != target || !document_view(window)) continue;
                /* Selection and motions must see the matched viewport even
                 * when input arrives before its asynchronous page read. */
                motion_origin(vm, window);
                vm->motion_origin.tail = result->tail;
                vm->motion_origin.best_effort = result->best_effort;
                vm->motion_origin.incomplete = result->incomplete;
                vm->motion_loading = true;
                vm->search_finish = status;
                memcpy(window->anchor_key, result->match.key, sizeof(window->anchor_key));
                window->anchor_seq = result->match.seq;
                window->anchor_byte = result->match.byte;
                window->anchor_heading = result->match.heading;
                window->anchor_source = true;
                queue_history(vm, window, window->kind == VIEW_REPORT ? LOAD_KEEP : LOAD_ANCHOR);
            }
        }
        snag_vm_read_result_free(result);
        return;
    }
    if (result->error_number) {
        if (target == vm->windows[vm->focus].id) clear_pending_input(vm);
        if (vm->motion_loading && vm->motion_origin.window == target) restore_motion(vm, true);
        notice(vm, result->error);
        for (size_t i = 0u; i < vm->count; ++i) {
            if (vm->windows[i].id != target) continue;
            vm->windows[i].source_failed = true;
            vm->windows[i].report_open_pending = false;
            vm->windows[i].follow_at = UINT64_MAX;
            vm->windows[i].load = LOAD_NONE;
        }
    } else if (target) {
        for (size_t i = 0u; i < vm->count; ++i) {
            struct vm_window *window = &vm->windows[i];
            if (window->id == target && result->request.kind == SNAG_VM_READ_REPORTS &&
                !strcmp(window->session_id, result->request.session_id)) {
                struct snag_vm_connection *c = connection_for(vm, window->session_id, false);
                bool open = window->report_open_pending;
                window->report_open_pending = false;
                if (!c || snag_vm_reports_merge(c, result->catalog,
                    result->request.known_reports) < 0) {
                    notice(vm, "Report catalogue conflicts with retained references");
                    continue;
                }
                if (result->incomplete)
                    notice(vm, "Showing reports before incomplete final catalogue entry");
                if (open) {
                    json_t *selected = NULL;
                    size_t matches = 0u;
                    const char *prefix = window->report_selector;
                    for (size_t n = 0u; n < json_array_size(c->reports); ++n) {
                        json_t *report = json_array_get(c->reports, n);
                        if (!*prefix ||
                            !strncmp(snag_json_string(report, "id"), prefix, strlen(prefix))) {
                            selected = report;
                            ++matches;
                        }
                    }
                    if (*prefix && matches > 1u) notice(vm, "Ambiguous report ID");
                    else {
                        size_t focus = vm->focus;
                        bool composer = vm->composer, insert = vm->insert;
                        vm->focus = i;
                        open_report(vm, c, selected);
                        vm->focus = focus;
                        if (focus != i) { vm->composer = composer; vm->insert = insert; }
                    }
                }
                changed(vm);
                continue;
            }
            if (window->id == target && window->kind == VIEW_REPORT &&
                !strcmp(window->session_id, result->request.session_id) &&
                json_equal(window->report, result->request.report)) {
                snag_vm_document_free(window->document);
                window->document = result->document;
                result->document = NULL;
                size_t count = snag_vm_document_rows(window->document);
                window->selected = load == LOAD_LAST ? (count ? count - 1u : 0u) :
                    load == LOAD_FIRST ? 0u : locate_anchor(window);
                window->top = window->selected;
                if (load != LOAD_KEEP || !window->anchor_source) remember_anchor(window);
                changed(vm);
                continue;
            }
            if (window->id != target || window->kind != VIEW_TRANSCRIPT ||
                strcmp(window->session_id, result->request.session_id)) continue;
            window->follow_at = snag_monotonic_ms() + 1000u;
            struct snag_vm_cursor latest;
            if (history_tail(connection_for(vm, window->session_id, false), &latest)) {
                if (result->request.canonical)
                    latest = snag_vm_cursor_journal(snag_vm_cursor_canonical(latest));
                if (latest.origin != result->tail.origin || latest.next_seq > result->tail.next_seq)
                    window->follow_at = 0u;
            }
            if (load == LOAD_POLL &&
                (result->unchanged || result->request.tail_only || !window->follow)) {
                if (!result->unchanged || window->incomplete != result->incomplete ||
                    window->best_effort != result->best_effort)
                    vm->dirty = true;
                if (!window->visual.kind) window->tail = result->tail;
                window->incomplete = result->incomplete;
                window->best_effort = result->best_effort;
                continue;
            }
            /* A page beyond the visible boundary can contain only hidden
             * metadata. Extend the known bound without erasing the viewport. */
            if ((load == LOAD_PREVIOUS || load == LOAD_NEXT) &&
                !snag_vm_document_rows(result->document) &&
                snag_vm_document_rows(window->document)) {
                if (load == LOAD_PREVIOUS) window->begin = result->cursor;
                else window->end = result->cursor;
                window->tail = result->tail;
                window->incomplete = result->incomplete;
                window->best_effort = result->best_effort;
                changed(vm);
                continue;
            }
            if (result->request.reverse) {
                window->begin = result->cursor;
                window->end = result->end;
            } else {
                window->begin = result->request.cursor;
                window->end = result->cursor;
            }
            window->tail = result->tail;
            window->incomplete = result->incomplete;
            window->best_effort = result->best_effort;
            if (vm->motion_loading && vm->motion_origin.window == window->id) {
                window->incomplete |= vm->motion_origin.incomplete;
                window->best_effort |= vm->motion_origin.best_effort;
            }
            snag_vm_document_free(window->document);
            window->document = result->document;
            result->document = NULL;
            size_t count = snag_vm_document_rows(window->document);
            if (keeps_anchor(load)) window->selected = locate_anchor(window);
            else if (load == LOAD_LAST || load == LOAD_PREVIOUS || load == LOAD_POLL)
                window->selected = count ? count - 1u : 0u;
            else window->selected = 0u;
            size_t height = window->history_rows ? window->history_rows : 1u;
            window->top = window->selected >= height ? window->selected - height + 1u : 0u;
            if (count) {
                if (!result->request.rows && window->follow && window->begin.next_seq > 1u &&
                    count < height) queue_history(vm, window, LOAD_LAST);
                if (!keeps_anchor(load) || !window->anchor_source) remember_anchor(window);
                /* Forward and reverse page boundaries differ when a large
                 * record crosses the byte budget. Finish reaching the anchor
                 * before accepting the replacement viewport. */
                if (keeps_anchor(load) && load != LOAD_ANCHOR &&
                    window->anchor_seq >= window->end.next_seq &&
                    window->end.next_seq < window->tail.next_seq)
                    queue_history(vm, window, LOAD_KEEP_NEXT);
            } else if (load != LOAD_ANCHOR) {
                if (result->request.reverse && window->begin.next_seq > 1u) {
                    queue_history(vm, window,
                        keeps_anchor(load) ? LOAD_KEEP_PREVIOUS : LOAD_PREVIOUS);
                } else if (!result->request.reverse &&
                    window->end.next_seq < window->tail.next_seq) {
                    queue_history(vm, window, keeps_anchor(load) ? LOAD_KEEP_NEXT : LOAD_NEXT);
                }
            }
            changed(vm);
        }
    } else {
        json_decref(vm->sessions);
        vm->sessions = result->catalog;
        result->catalog = NULL;
        for (size_t w = 0u; w < vm->count; ++w) {
            struct vm_window *window = &vm->windows[w];
            if (window->kind != VIEW_SESSIONS || !window->selected_id[0]) continue;
            size_t visible = 1u;
            for (size_t i = 0u; i < json_array_size(vm->sessions); ++i) {
                json_t *row = json_array_get(vm->sessions, i);
                if (!matches(window, row)) continue;
                if (!strcmp(snag_json_string(row, "id"), window->selected_id))
                    window->selected = visible;
                ++visible;
            }
        }
        vm->dirty = true;
        if (result->request.catalog_preview && result->incomplete) {
            read->generation = snag_vm_reader_verify_catalog(read->reader, result);
            result = NULL;
        }
    }
    snag_vm_read_result_free(result);
    struct vm_window *window = &vm->windows[vm->focus];
    if (vm->motion_loading && vm->motion_origin.window == target &&
        window->id == target && !window->load) {
        const char *status = vm->search_finish;
        restore_motion(vm, false);
        if (status) search_notice(vm, status);
    }
    if (window->yank_after_load && window->id == target && !window->load) {
        window->yank_after_load = false;
        yank(vm);
    }
    drain_input(vm);
}

static int
enter_screen(struct vm *vm, bool flush_input)
{
    static const char modes[] = "\033[?1049h\033[?2004h\033[?1004h\033[?25l";
    vm->entering = true;
    int rc = snag_term_input_raw(&vm->terminal, flush_input);
    if (!rc) rc = snag_term_output_mode(&vm->terminal, true);
    if (!rc) rc = emit(vm, modes, sizeof(modes) - 1u);
    if (!rc) rc = mouse_reporting(vm);
    vm->entering = false;
    vm->grid.valid = false;
    vm->dirty = true;
    return rc;
}

static void
clipboard_finish(struct vm *vm, const char *message)
{
    struct vm_clipboard *copy = &vm->clipboard;
    if (message) notice(vm, message);
    snag_clipboard_send_close(copy->send);
    copy->send = NULL;
    snag_clipboard_close(copy->source);
    copy->source = NULL;
    copy->osc = (struct snag_clipboard_osc){0};
    if (copy->output >= 0) {
        (void)close(copy->output);
        copy->output = -1;
        if (copy->client[0]) snag_tmux_refresh(&copy->profile, copy->client);
    }
    copy->client[0] = 0;
    copy->local = copy->canceling = false;
    copy->packet_at = copy->packet_length = 0u;
    copy->shown_bytes = 0u;
}

#ifdef _WIN32
static int
clipboard_checkpoint(void *opaque)
{
    struct vm *vm = opaque;
    return stopped || vm->quit ? snag_errno(ECANCELED) : input_ready(vm, 0);
}
#endif

static int
clipboard_flush(struct vm *vm)
{
    struct vm_clipboard *copy = &vm->clipboard;
    if (copy->packet_at == copy->packet_length) return 1;
#ifdef _WIN32
    if (snag_term_output_write(&vm->terminal, vm->output,
        copy->packet + copy->packet_at, copy->packet_length - copy->packet_at,
        true, clipboard_checkpoint, vm) < 0) return -1;
    copy->packet_at = copy->packet_length;
#else
    ssize_t size = write(copy->output, copy->packet + copy->packet_at,
        copy->packet_length - copy->packet_at);
    if (size > 0) copy->packet_at += (size_t)size;
    else if (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
#endif
    return copy->packet_at == copy->packet_length ? 1 : 0;
}

static int
clipboard_write(struct vm *vm, const char *bytes, size_t length)
{
    struct vm_clipboard *copy = &vm->clipboard;
    if (length > SNAG_SCREEN_TITLE_MAX) return snag_errno(EOVERFLOW);
    copy->packet_at = copy->packet_length = 0u;
    bool screen = copy->profile.sty[0] && !copy->profile.tmux[0];
    while (length) {
        size_t size = length < 128u ? length : 128u;
        unsigned char *out = copy->packet + copy->packet_length;
        if (screen) { memcpy(out, "\033P", 2u); out += 2u; }
        memcpy(out, bytes, size);
        if (screen) memcpy(out + size, "\033\\", 2u);
        copy->packet_length += size + (screen ? 4u : 0u);
        bytes += size;
        length -= size;
    }
    return clipboard_flush(vm) < 0 ? -1 : 0;
}

static int
clipboard_step(struct vm *vm)
{
    struct vm_clipboard *copy = &vm->clipboard;
    int flushed = clipboard_flush(vm);
    if (flushed <= 0) return flushed;
    if (!copy->source && copy->pending) {
        struct snag_clipboard_backend none = {0};
        bool native = vm->config.terminal_clipboard == SNAG_CLIP_NATIVE &&
            !getenv("SSH_CONNECTION") && !getenv("SSH_TTY") && !getenv("MOSH_IP");
        copy->source = snag_clipboard_open(copy->pending_fd, copy->pending_text.data,
            copy->pending_length, native ? NULL : &none);
        clipboard_pending_clear(copy);
        if (!copy->source) { notice(vm, "Yank retained; clipboard preparation failed"); return 0; }
        char message[128];
        (void)snprintf(message, sizeof(message), "Yanked %llu bytes; preparing clipboard",
            (unsigned long long)copy->pending_length);
        notice(vm, message);
    }
    if (!copy->source) return 0;
    struct snag_clipboard_result prepared;
    snag_clipboard_result(copy->source, &prepared);
    if (prepared.state >= SNAG_CLIPBOARD_WRITTEN) {
        static const char *const messages[] = {
            "Clipboard written", "Clipboard copy canceled; register retained",
            "Clipboard unavailable; register retained", "Clipboard copy failed; register retained",
            "Clipboard result uncertain; register retained"
        };
        clipboard_finish(vm, messages[prepared.state - SNAG_CLIPBOARD_WRITTEN]);
        return 0;
    }
    if (prepared.state != SNAG_CLIPBOARD_READY ||
        (copy->canceling && !copy->send && !copy->osc.source)) return 0;
    if (!copy->send && !copy->local) {
        if (snag_terminal_profile_capture(&copy->profile) < 0) goto unavailable;
#ifndef _WIN32
        copy->output = copy->profile.tmux[0] ?
            snag_tmux_output_open(&copy->profile, copy->client) :
            snag_term_reopen(STDOUT_FILENO, O_WRONLY);
        if (copy->output < 0) goto unavailable;
#endif
        copy->send = snag_clipboard_send_open(copy->source, snag_monotonic_ms());
        if (!copy->send) goto unavailable;
    }
    if (copy->send) {
        char title[SNAG_SCREEN_TITLE_MAX];
        int size = snag_clipboard_send_output(copy->send, snag_monotonic_ms(),
            title, sizeof(title));
        if (size < 0) {
            clipboard_finish(vm, "Clipboard transfer failed; register retained");
            return 0;
        }
        if (size && clipboard_write(vm, title, (size_t)size) < 0) return -1;
        struct snag_copy_result result;
        snag_clipboard_send_result(copy->send, &result);
        if (result.state < SNAG_COPY_WRITTEN) {
            if (result.bytes != copy->shown_bytes && !copy->canceling) {
                char message[128];
                (void)snprintf(message, sizeof(message),
                    "Yanked %llu bytes; workstation copy %llu/%llu",
                    (unsigned long long)result.length, (unsigned long long)result.bytes,
                    (unsigned long long)result.length);
                notice(vm, message);
                copy->shown_bytes = result.bytes;
            }
            return 0;
        }
        if (result.state == SNAG_COPY_UNAVAILABLE && !result.remote && !copy->canceling) {
            snag_clipboard_send_close(copy->send);
            copy->send = NULL;
            copy->local = true;
            if (vm->config.terminal_clipboard == SNAG_CLIP_OSC52)
                copy->osc = (struct snag_clipboard_osc){.source = copy->source};
            else if (snag_clipboard_publish(copy->source) < 0) goto unavailable;
        } else {
            static const char *const messages[] = {
                "Workstation clipboard written",
                "Clipboard sequence sent; terminal acceptance unconfirmed",
                "Clipboard copy canceled; register retained",
                "Workstation clipboard unavailable; register retained",
                "Clipboard transfer failed; register retained",
                "Clipboard result uncertain; register retained"
            };
            clipboard_finish(vm, messages[result.state - SNAG_COPY_WRITTEN]);
            return 0;
        }
    }
    if (copy->osc.source) {
        if (copy->osc.done) {
            clipboard_finish(vm, "Clipboard sequence sent; terminal acceptance unconfirmed");
            return 0;
        }
        char bytes[6144];
        int size = snag_clipboard_osc_next(&copy->osc, bytes, sizeof(bytes));
        if (size < 0 || (size && clipboard_write(vm, bytes, (size_t)size) < 0)) return -1;
    }
    return 0;
unavailable:
    clipboard_finish(vm, "Clipboard unavailable; register retained");
    return 0;
}

static int
restore_checkpoint(void *opaque)
{
    uint64_t *deadline = opaque;
    return snag_monotonic_ms() >= *deadline ? snag_errno(ETIMEDOUT) : 0;
}

static void
clipboard_settle(struct vm *vm)
{
    struct vm_clipboard *copy = &vm->clipboard;
    (void)clipboard_cancel(vm);
    copy->settling = true;
    /* Drain cancellation/result replies before another client owns stdin. */
    uint64_t deadline = snag_monotonic_ms() + 20000u;
    while (copy->source && !stopped && snag_monotonic_ms() < deadline) {
        if (clipboard_step(vm) < 0 || input_ready(vm, 50) < 0) break;
    }
    if ((copy->osc.begun && !copy->osc.done) || copy->packet_at < copy->packet_length) {
        int fd = copy->output >= 0 ? copy->output : vm->output;
        const char *cancel = copy->profile.sty[0] && !copy->profile.tmux[0] ?
            "\030\033P\030\033\\" : "\030";
        /* A full tty queue must not drop cancellation ahead of mode restore. */
        uint64_t abort_deadline = snag_monotonic_ms() + 250u;
        (void)snag_term_output_write(&vm->terminal, fd, cancel, strlen(cancel),
            false, restore_checkpoint, &abort_deadline);
    }
    clipboard_finish(vm, NULL);
    copy->settling = false;
}

static void
leave_screen(struct vm *vm, bool restore_input)
{
    clipboard_settle(vm);
    vm->mouse_reported = vm->mouse_down = false;
    uint64_t deadline = snag_monotonic_ms() + 250u;
    char modes[128];
    /* Mosh retains one screen. Put subsequent output below the grid when
     * alternate-screen restoration is unavailable. Ordinary terminals restore
     * their saved shell cursor with the final mode reset. */
    int length = snprintf(modes, sizeof(modes),
        "\033[0m\033[?25h\033[?1004l\033[?1006l\033[?1002l\033[?1000l"
        "\033[?2004l\033[%zu;1H\r\n\033[?1049l", vm->grid.rows ? vm->grid.rows : 1u);
    (void)snag_term_output_write(&vm->terminal, vm->output, modes, (size_t)length,
        false, restore_checkpoint, &deadline);
    (void)snag_term_output_mode(&vm->terminal, false);
    if (restore_input) (void)snag_term_input_restore(&vm->terminal, false);
}

static int
classic_run(struct vm *vm)
{
    char error[256] = "";
    int rc = -1;
    if (save(vm, NULL) == 0) {
        cancel_search(vm);
        cancel_read(&vm->page);
        /* Cooked input between clients can translate or discard incoming paste. */
        leave_screen(vm, false);
        vm->classic.cancelled = &stopped;
        vm->classic.suspend_terminal = &vm->terminal;
        int peer = classic_connect(vm, vm->classic.session, NULL, error, sizeof(error));
        if (peer >= 0) rc = snag_session_client_terminal(peer, false, 0u,
            classic_connect, vm, &vm->classic, error, sizeof(error));
        memset(vm->classic.command, 0, sizeof(vm->classic.command));
        if (vm->classic.signal) stopped = vm->classic.signal;
        if (rc > 0 && !stopped) (void)snprintf(error, sizeof(error),
            "Classic owner exited with status %d", rc);
        if (!stopped && enter_screen(vm, false) < 0) return -1;
        memset(&vm->input, 0, sizeof(vm->input));
        vm->prefix = vm->mode = 0;
        vm->composer = vm->insert = false;
        changed(vm);
        if (save(vm, NULL) < 0) return -1;
        if (!stopped) notice(vm, error[0] ? error : "Returned from classic attachment");
    }
    vm->classic_pending = vm->classic_ready = false;
    if (stopped) return 0;
    for (struct vm_native *native = vm->native; native; native = native->next) {
        native->ready = false;
        native->revision = UINT64_MAX;
    }
    for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
        if (connection_visible(vm, c)) (void)snag_vm_connection_open(c, &vm->store, c->control);
    for (size_t i = 0u; i < vm->count; ++i) {
        struct vm_window *window = &vm->windows[i];
        if (window->kind == VIEW_TRANSCRIPT)
            queue_history(vm, window, window->follow ? LOAD_LAST : LOAD_KEEP);
    }
    refresh(vm);
    return 0;
}

static int
interactive(struct vm *vm)
{
    if (!snag_isatty(STDIN_FILENO) || !snag_isatty(STDOUT_FILENO) || !snag_term_host_capable()) {
        (void)fprintf(stderr, "snajpagent: vm requires an interactive terminal\n");
        return 2;
    }
    struct snag_shutdown shutdown = {0};
    bool captured = false, controls = false, entered = false;
    const char *stage = "terminal setup";
    int rc = -1, error;
    stopped = resized = 0;
    vm->output = snag_term_output_open(&vm->terminal, STDOUT_FILENO);
    if (vm->output < 0 || snag_term_input_capture(&vm->terminal) < 0) goto out;
    captured = true;
    if (snag_shutdown_install(&shutdown, stop_signal, true) < 0 ||
        snag_term_controls_install(&vm->terminal, stop_signal, resize_signal) < 0) goto out;
    controls = true;
    entered = true;
    if (enter_screen(vm, true) < 0) goto out;
    refresh(vm);
    for (struct vm_native *native = vm->native; native; native = native->next)
        if (native->recover_input)
            notice(vm, "Retained frontend input; :recover restores unsent text");
    if (vm->start_session) session_request(vm, vm->start_session);
    while (!vm->quit && !stopped) {
        native_unused(vm);
        for (size_t i = 0u; i < vm->count; ++i) {
            if (vm->classic_pending || vm->detach_exit ||
                !vm->windows[i].native || native_for(vm, &vm->windows[i])) continue;
            struct vm_native *native = vm->native;
            while (native && (native->window != vm->windows[i].id ||
                strcmp(native->session, vm->windows[i].session_id))) native = native->next;
            /* An existing reconciliation owns its attachment attempt. Retrying
             * here could erase a refusal and acquire control without user input. */
            if (native && native->phase != NATIVE_READY) continue;
            size_t focus = vm->focus;
            bool insert = vm->insert, composer = vm->composer;
            char message[sizeof(vm->message)];
            memcpy(message, vm->message, sizeof(message));
            vm->focus = i;
            attach(vm, "");
            vm->focus = focus;
            vm->insert = insert;
            vm->composer = composer;
            memcpy(vm->message, message, sizeof(message));
        }
        for (struct vm_native *native = vm->native; native; native = native->next) {
            if (!native->terminal) continue;
            int progress = native_step(vm, native);
            if (progress < 0) notice(vm, "Standalone frontend transport failed");
            if (progress) vm->dirty = true;
        }
        launches_step(vm);
        connections_step(vm);
        for (struct vm_native *native = vm->native; native; native = native->next) {
            if (!native->terminal || !snag_view_channel_opened(&native->channel)) continue;
            if (native_broker_step(vm, native) < 0) {
                char error[192];
                (void)snprintf(error, sizeof(error),
                    "Standalone frontend channel failed (%s); drafts remain retained",
                    strerror(errno));
                notice(vm, error);
                native->ready = false;
                snag_view_channel_close(&native->channel);
                /* Audio belongs to the visible attachment. Losing its frontend
                 * must end that generation even while the independent owner lives. */
                struct snag_vm_connection *connection = connection_for(vm, native->session, false);
                if (connection) snag_vm_connection_close(connection);
            }
        }
        if (vm->quit || stopped) break;
        stage = "classic handoff";
        if (vm->classic_ready && classic_run(vm) < 0) goto out;
        if (stopped) break;
        collect(vm, &vm->page);
        collect(vm, &vm->scan);
        stage = "clipboard";
        if (clipboard_step(vm) < 0) goto out;
        /* Queued commands can schedule owner writes, detach or workspace
         * changes. Run those state transitions before waiting for new input. */
        if (vm->input_drained) {
            vm->input_drained = false;
            continue;
        }
        if (resized || snag_term_input_resized(&vm->terminal)) {
            resized = 0;
            vm->grid.valid = false;
            vm->dirty = true;
        }
        if (vm->suspend) {
            vm->suspend = false;
            if (snag_term_can_suspend() && save(vm, NULL) == 0) {
                for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
                    snag_vm_connection_close(c);
                while (vm->native) {
                    struct vm_native *native = vm->native;
                    vm->native = native->next;
                    native_free(native);
                }
                leave_screen(vm, true);
                (void)snag_term_suspend();
                if (enter_screen(vm, false) < 0) goto out;
                for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
                    if (connection_visible(vm, c))
                        (void)snag_vm_connection_open(c, &vm->store, c->control);
            }
        }
        if (vm->save_dirty && vm->save_at && snag_monotonic_ms() >= vm->save_at)
            (void)save_checkpoint(vm, NULL, false);
        uint64_t now = snag_monotonic_ms();
        for (size_t i = 0u; i < vm->count; ++i) {
            struct vm_window *window = &vm->windows[i];
            if (!window->native && window->kind == VIEW_TRANSCRIPT && window->document &&
                window->rectangle.visible &&
                !window->visual.kind && !window->load &&
                vm->page.window != window->id && vm->scan.window != window->id &&
                window->follow_at <= now)
                window->load = LOAD_POLL;
        }
        if (vm->prompt_due && now >= vm->prompt_due) vm->dirty = true;
        bool clipboard_output = vm->clipboard.osc.source ||
            vm->clipboard.packet_at < vm->clipboard.packet_length;
        stage = "draw";
        if (vm->dirty && !clipboard_output && draw(vm) < 0) {
            if (vm->quit || stopped) break;
            goto out;
        }
        load_history(vm);
        int timeout = snag_vm_input_wait_ms(&vm->input, snag_monotonic_ms());
        if (vm->prompt_due) {
            uint64_t now = snag_monotonic_ms();
            int remaining = vm->prompt_due > now ? (int)(vm->prompt_due - now) : 0;
            if (timeout < 0 || timeout > remaining) timeout = remaining;
        }
        if (vm->save_at) {
            uint64_t now = snag_monotonic_ms();
            int remaining = vm->save_at > now ? (int)(vm->save_at - now) : 0;
            if (timeout < 0 || timeout > remaining) timeout = remaining;
        }
        if (!vm->page.generation) {
            uint64_t now = snag_monotonic_ms();
            for (size_t i = 0u; i < vm->count; ++i) {
                struct vm_window *window = &vm->windows[i];
                if (window->native || window->kind != VIEW_TRANSCRIPT || !window->document ||
                    !window->rectangle.visible || window->source_failed ||
                    window->visual.kind || vm->scan.window == window->id) continue;
                int remaining = window->follow_at > now ? (int)(window->follow_at - now) : 0;
                if (timeout < 0 || timeout > remaining) timeout = remaining;
            }
        }
        for (struct snag_vm_connection *c = vm->connections; c; c = c->next)
            for (struct snag_vm_buffer *b = c->buffers; b; b = b->next)
                if (b->editor.input && b->editor.input->history_pending) timeout = 0;
        if ((vm->dirty && !clipboard_output) || vm->suspend) timeout = 0;
        stage = "input";
        if (input_ready(vm, timeout) < 0) goto out;
    }
    /* A graceful signal stops admission, then gives the existing editors one
     * bounded final checkpoint before their processes are joined. */
    vm->quit = true;
    rc = save(vm, NULL) < 0 ? 1 : 0;
out:
    error = errno;
    snag_shutdown_detach(&shutdown);
    if (entered) leave_screen(vm, true);
    else if (captured) (void)snag_term_input_restore(&vm->terminal, false);
    if (controls) snag_term_controls_restore(&vm->terminal);
    snag_shutdown_finish(&shutdown);
    if (vm->output >= 0) (void)close(vm->output);
    vm->output = -1;
    snag_term_host_close(&vm->terminal);
    if (rc < 0) {
        (void)fprintf(stderr, "snajpagent: workspace terminal failed (%s): %s\n",
            stage, strerror(error));
    } else if (rc) {
        (void)fprintf(stderr, "snajpagent: %s\n", vm->message);
    }
    return rc < 0 ? 1 : rc;
}

static int
list_workspaces(struct vm *vm, char *error, size_t size)
{
    json_t *rows = snag_vm_workspace_list(&vm->store, vm->stored_limit, error, size);
    if (!rows) return -1;
    (void)puts("ID\tNAME\tSTATUS\tACTIVITY_MS");
    for (size_t i = 0u; i < json_array_size(rows); ++i) {
        json_t *row = json_array_get(rows, i);
        const char *name = snag_json_string(row, "name"), *problem = snag_json_string(row, "error");
        (void)printf("%s\t%s\t%s\t%lld%s%s\n", snag_json_string(row, "id"), name ? name : "",
            problem ? "error" : json_is_true(json_object_get(row, "open")) ? "open" : "stored",
            (long long)json_integer_value(json_object_get(row, "activity_ms")),
            problem ? "\t" : "", problem ? problem : "");
    }
    json_decref(rows);
    return ferror(stdout) ? -1 : 0;
}

static void
usage(void)
{
    (void)puts("Usage: snajpagent vm [--dotdir DIR] [-N NAME | --resume WORKSPACE | --last]\n"
        "                         [--session SESSION_ID]\n"
        "       snajpagent vm [--dotdir DIR] -l [STORED_COUNT]\n"
        "       snajpagent vm --help | --version\n\n"
        "Open a Vim workspace with the session picker; :help lists available controls.\n"
        "-l lists saved workspaces, with all open rows and ten stored rows by default.");
}

int
snag_vm_main(int argc, char **argv, const char *program)
{
    if (!snag_text_locale_init()) return 1;
    const char *dotdir_option = NULL, *name = NULL, *resume = NULL;
    bool list = false, last = false;
    struct vm vm = {.output = -1, .stored_limit = 10u, .next_window = 2u, .mouse = true,
        .clipboard = {.output = -1, .pending_fd = -1}};
    char error[sizeof(vm.message)] = "invalid workspace arguments";
    int rc = 2;
    snag_store_init(&vm.store);
    snag_config_init(&vm.config);
    vm.workspace = calloc(1u, sizeof(*vm.workspace));
    if (!vm.workspace) return 1;
    snag_vm_workspace_init(vm.workspace);
    snag_buf_init(&vm.command, SNAG_MAX_DIRECT_PROMPT + 1u);
    snag_buf_init(&vm.paste, SNAG_MAX_DIRECT_PROMPT);
    snag_buf_init(&vm.classic.bytes, SNAG_MAX_DIRECT_PROMPT);
    for (int i = 0; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            usage();
            rc = 0;
            goto out;
        }
        if (!strcmp(arg, "--version") || !strcmp(arg, "-V")) {
            (void)puts(SNAJPAGENT_IDENTITY);
            rc = 0;
            goto out;
        }
        if (!strcmp(arg, "--dotdir") && !dotdir_option && i + 1 < argc) dotdir_option = argv[++i];
        else if (!strcmp(arg, "-N") && !name && i + 1 < argc) name = argv[++i];
        else if (!strcmp(arg, "--resume") && !resume && i + 1 < argc) resume = argv[++i];
        else if (!strcmp(arg, "--session") && !vm.start_session && i + 1 < argc)
            vm.start_session = argv[++i];
        else if (!strcmp(arg, "--last") && !last) last = true;
        else if ((!strcmp(arg, "-l") || !strcmp(arg, "--list")) && !list) {
            list = true;
            if (i + 1 < argc && argv[i + 1][0] != '-' &&
                snag_parse_count(argv[++i], &vm.stored_limit) < 0) goto invalid;
        } else goto invalid;
    }
    if ((unsigned int)(name != NULL) + (resume != NULL) + last + list > 1u ||
        (list && vm.start_session)) goto invalid;
    if (!list && (!snag_isatty(STDIN_FILENO) || !snag_isatty(STDOUT_FILENO) ||
        !snag_term_host_capable())) {
        (void)snprintf(error, sizeof(error), "vm requires an interactive terminal");
        goto failed;
    }
    char *dotdir = snag_app_dotdir(dotdir_option, error, sizeof(error));
    if (!dotdir) goto failed;
    int opened = snag_store_open(&vm.store, dotdir, error, sizeof(error));
    free(dotdir);
    if (opened < 0) goto failed;
    if (list) {
        rc = list_workspaces(&vm, error, sizeof(error));
        if (rc < 0) goto failed;
        goto out;
    }
    vm.program = snag_program_path(program);
    if (!vm.program) goto failed;
    vm.windows = calloc(1u, sizeof(*vm.windows));
    vm.layout = snag_vm_layout_new(1u);
    if (!vm.windows || !vm.layout) goto failed;
    vm.count = 1u;
    vm.windows[0].id = 1u;
    if (snag_config_load(&vm.config, NULL, vm.store.root_path, error, sizeof(error)) < 0 ||
        snag_secret_set_build(&vm.secrets, &vm.config, NULL, error, sizeof(error)) < 0) goto failed;
    vm.grid.color = vm.config.color == SNAG_COLOR_ALWAYS ||
        (vm.config.color == SNAG_COLOR_AUTO && !getenv("NO_COLOR"));
    vm.page.reader = snag_vm_reader_open(&vm.store, &vm.secrets.wire, error, sizeof(error));
    if (!vm.page.reader) goto failed;
    vm.scan.reader = snag_vm_reader_open(&vm.store, &vm.secrets.wire, error, sizeof(error));
    if (!vm.scan.reader) goto failed;
    notice(&vm, "NORMAL  :help for controls  / filter  R refresh");
    if (resume || last) {
        if (restore_workspace(&vm, resume) < 0) {
            (void)snprintf(error, sizeof(error), "%s", vm.message);
            goto failed;
        }
    } else if (name && save(&vm, name) < 0) {
        (void)snprintf(error, sizeof(error), "%s", vm.message);
        goto failed;
    }
    if (name) vm.meaningful = true;
    rc = interactive(&vm);
    /* Signal-driven shutdown must finish even when terminal output is stalled. */
    if (rc == 0 && !stopped && vm.workspace->id[0]) {
        char *command = snag_app_resume_command(vm.program, vm.store.root_path, NULL,
            vm.workspace->id, true);
        if (command) (void)fprintf(stderr,
            "• You can resume this workspace with the following command%s:\n%s\n",
            snag_command_shell_note(), command);
        free(command);
    }
    goto out;
invalid:
    usage();
failed:
    (void)fprintf(stderr, "snajpagent: %s\n", error);
    rc = 2;
out:
    while (vm.launches) {
        struct vm_launch *job = vm.launches;
        vm.launches = job->next;
        if (job->fd >= 0) (void)close(job->fd);
        snag_session_launch_reap(&job->child);
        snag_view_channel_close(&job->channel);
        snag_app_direct_free(job->direct);
        free(job);
    }
    free(vm.program);
    free(vm.search_query);
    free(vm.completion_prefix);
#ifndef _WIN32
    free(vm.pollfds);
#endif
    snag_vm_reader_close(vm.page.reader);
    snag_vm_reader_close(vm.scan.reader);
    while (vm.native) {
        struct vm_native *native = vm.native;
        vm.native = native->next;
        native_free(native);
    }
    snag_vm_connections_free(vm.connections);
    if (vm.switch_workspace) {
        snag_vm_workspace_close(vm.switch_workspace);
        free(vm.switch_workspace);
    }
    snag_vm_workspace_close(vm.workspace);
    free(vm.workspace);
    snag_vm_layout_free(vm.layout);
    windows_free(vm.windows, vm.count);
    snag_vm_grid_free(&vm.grid);
    snag_buf_free(&vm.command);
    snag_buf_free(&vm.paste);
    clear_pending_input(&vm);
    restore_motion(&vm, false);
    snag_vm_register_free(&vm.reg);
    snag_buf_free(&vm.classic.bytes);
    json_decref(vm.sessions);
    json_decref(vm.workspaces);
    json_decref(vm.buffers);
    snag_secret_set_free(&vm.secrets);
    snag_config_free(&vm.config);
    snag_store_close(&vm.store);
    return rc;
}
#else
int
snag_vm_main(int argc, char **argv, const char *program)
{
    (void)argc;
    (void)argv;
    (void)program;
    (void)fprintf(stderr, "snajpagent: Vim mode is unavailable in this build (WITH_VM=0)\n");
    return 2;
}
#endif /* SNAJPAGENT_VM */
