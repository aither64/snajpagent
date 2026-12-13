/* SPDX-License-Identifier: GPL-2.0-only */
#include "term.h"
#include "fs.h"
#include "json.h"
#include "screen_wire.h"
#include "tmux.h"
#include "unicode.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static atomic_uint sigint_pending;
#ifndef _WIN32
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "terminal signal state must be lock-free");
static atomic_int sigint_wake = SNAG_WAKE_INVALID;
#endif
static volatile sig_atomic_t sigwinch_pending;
static int redraw(struct snag_term *term);
static size_t previous_cp(const unsigned char *s, size_t pos);
static int compose_frame(struct snag_term *term, const char *label, struct snag_buf *out,
    size_t *label_bytes, size_t *cursor_row, size_t *cursor_col, size_t *end_row, size_t *end_col,
    size_t *source_offset);
static bool word_space(unsigned char c);
static int insert_bytes(struct snag_term *, const unsigned char *, size_t);
static void frame_position(
    const struct snag_buf *frame, size_t offset, unsigned int columns, size_t *row, size_t *col);

static void
mark_sigint(int signal_number)
{
    (void)signal_number;
    (void)atomic_fetch_add_explicit(&sigint_pending, 1u, memory_order_relaxed);
#ifndef _WIN32
    snag_wake_fd wake = atomic_load(&sigint_wake);
    if (wake != SNAG_WAKE_INVALID) snag_wakeup_send(wake);
#endif
}

bool
snag_term_take_sigint(void)
{
    /* Only the presentation owner consumes the pending signals. */
    if (!atomic_load(&sigint_pending)) return false;
    (void)atomic_fetch_sub_explicit(&sigint_pending, 1u, memory_order_relaxed);
    return true;
}

#ifndef _WIN32
bool
snag_term_take_sigints(void)
{
    return atomic_exchange(&sigint_pending, 0u) != 0u;
}
#endif

static void
mark_sigwinch(int signal_number)
{
    (void)signal_number;
    sigwinch_pending = 1;
}

static bool
format_unsafe(uint32_t cp)
{
    return cp == 0x00adu || cp == 0x061cu || cp == 0x200bu || cp == 0x200eu || cp == 0x200fu ||
           (cp >= 0x202au && cp <= 0x202eu) || cp == 0x2060u || (cp >= 0x2066u && cp <= 0x206fu) ||
           cp == 0xfeffu || (cp >= 0xfff9u && cp <= 0xfffbu);
}

struct safe_glyph {
    size_t bytes;
    uint32_t cp;
    int width;
    char escape[16];
};

static struct safe_glyph
safe_glyph(const unsigned char *text, size_t len)
{
    struct safe_glyph glyph = {0};
    if (len && text[0] >= 0x20u && text[0] < 0x7fu &&
        (len == 1u || text[1] < 0x80u))
        return (struct safe_glyph){.bytes = 1u, .cp = text[0], .width = 1};
    glyph.bytes = snag_utf8_decode(text, len, &glyph.cp);
    if (!glyph.bytes) glyph.cp = *text;
    glyph.width = snag_char_width(glyph.cp);
    if (!glyph.bytes || glyph.cp < 0x20u || glyph.cp == 0x7fu ||
        (glyph.cp >= 0x80u && glyph.cp <= 0x9fu) || format_unsafe(glyph.cp) || glyph.width < 0)
        glyph.width = snprintf(glyph.escape, sizeof(glyph.escape),
            glyph.cp <= 0xffu ? "\\x%02X" : "\\u{%X}", (unsigned int)glyph.cp);
    if (glyph.bytes && !glyph.escape[0]) {
        glyph.bytes = snag_grapheme_next(text, len);
        glyph.width = snag_grapheme_width(text, glyph.bytes, false);
    }
    if (!glyph.bytes) glyph.bytes = 1u;
    return glyph;
}

static int
append_safe(struct snag_buf *out, const unsigned char *text, size_t len, bool prompt, size_t indent,
    unsigned int columns, size_t stop, size_t *cursor_byte, bool reverse)
{
    size_t col = indent;
    size_t i = 0u;

    if (columns >= 20u) col %= columns;
    if (cursor_byte) *cursor_byte = reverse ? 0u : out->len;
    while (i < len) {
        struct safe_glyph glyph = safe_glyph(text + i, len - i);
        uint32_t cp = glyph.cp;
        size_t n = glyph.bytes;
        int width = 0;

        if (glyph.width < 0) return -1;
        /* Composer and banner wrapping share sanitized display-cell geometry. */
        if (columns >= 20u && !word_space(text[i]) && (i == 0u || word_space(text[i - 1u]))) {
            size_t end = i;
            while (end < len && !word_space(text[end])) ++end;
            size_t word = snag_term_text_width((const char *)text + i, end - i);
            if (word <= columns && col && word > columns - col) {
                if (snag_buf_append(out, prompt ? "\r\n" : "\n", prompt ? 2u : 1u) < 0) return -1;
                col = 0u;
            }
        }
        if (cursor_byte && (reverse ? out->len <= stop : i == stop))
            *cursor_byte = reverse ? i : out->len;
        size_t before = out->len;
        if (cp == '\n') {
            if (prompt) {
                if (snag_buf_append(out, "\r\n", 2u) < 0) return -1;
                if (snag_buf_reserve(out, indent) < 0) return -1;
                memset(out->data + out->len, ' ', indent);
                out->len += indent;
                col = indent;
                if (columns >= 20u) col %= columns;
            } else {
                if (snag_buf_putc(out, '\n') < 0) return -1;
                col = 0u;
            }
        } else if (cp == '\t') {
            size_t spaces = 4u - (col % 4u);
            for (size_t j = 0u; j < spaces; ++j)
                if (snag_buf_putc(out, ' ') < 0) return -1;
            width = (int)spaces;
        } else {
            width = glyph.width;
            if (snag_buf_append(out, glyph.escape[0] ? (const void *)glyph.escape : text + i,
                    glyph.escape[0] ? (size_t)width : n) < 0)
                return -1;
        }
        if (cp != '\n' || !prompt) {
            if (columns >= 20u && width > 0) {
                size_t w = (size_t)width;
                if (w == 2u && out->len - before == n && col + w > columns) col = 0u;
                if (col > SIZE_MAX - w) return -1;
                col += w;
                col %= columns;
            } else if (width > 0) {
                col += (size_t)width;
            }
        }
        i += n;
        if (cursor_byte && (reverse ? out->len <= stop : i == stop))
            *cursor_byte = reverse ? i : out->len;
    }
    return 0;
}

size_t
snag_term_text_width(const char *value, size_t len)
{
    const unsigned char *text = (const unsigned char *)value;
    size_t width = 0u;

    for (size_t i = 0u; i < len;) {
        struct safe_glyph glyph = safe_glyph(text + i, len - i);
        if (glyph.width < 0) return SIZE_MAX;
        size_t amount = glyph.cp == '\t' ? 4u - (width % 4u) : (size_t)glyph.width;
        if (!snag_size_add(width, amount, &width)) {
            errno = EOVERFLOW;
            return SIZE_MAX;
        }
        i += glyph.bytes;
    }
    return width;
}

static int
output_checkpoint(void *opaque)
{
    struct snag_term *term = opaque;
    term->input_only = true;
    int rc = term->input_checkpoint(term->input_opaque);
    term->input_only = false;
    return rc;
}

int
snag_term_write(int fd, const void *text, size_t len)
{
    struct snag_term *term = snag_term_output_owner();
    int target = term && fd >= STDOUT_FILENO && fd <= STDERR_FILENO
                     ? term->output_fd[fd - STDOUT_FILENO]
                     : -1;

    /* Input-only checkpoints capture intent, never recursively paint output. */
    if (term && term->input_only) return 0;

    if (fd < 0) return snag_errno(EBADF);
    if (term && term->capture) return snag_buf_append(term->capture, text, len);
    return snag_term_output_write(term ? &term->host : NULL, target >= 0 ? target : fd, text, len,
        term && term->raw, term && term->input_checkpoint ? output_checkpoint : NULL, term);
}

int
snag_term_write_safe(int fd, const char *text, size_t len)
{
    size_t max;
    int rc;

    if (len > (SIZE_MAX - 32u) / 8u) return snag_errno(EOVERFLOW);
    max = len * 8u + 32u;
    struct snag_buf out = {.max = max};
    rc = append_safe(&out, (const unsigned char *)text, len, false, 0u, 0u, len + 1u, NULL, false);
    if (rc == 0) rc = snag_term_write(fd, out.data, out.len);
    snag_buf_free(&out);
    return rc;
}

int
snag_term_append_safe(struct snag_buf *out, const char *text, size_t len)
{
    return append_safe(out, (const unsigned char *)text, len, false, 0u, 0u, len + 1u, NULL, false);
}

int
snag_term_append_safe_column(struct snag_buf *out, const char *text, size_t len, size_t column)
{
    return append_safe(
        out, (const unsigned char *)text, len, false, column, 0u, len + 1u, NULL, false);
}

int
snag_term_append_wrapped(struct snag_buf *out, const char *text, size_t len, unsigned int columns)
{
    return append_safe(
        out, (const unsigned char *)text, len, false, 0u, columns, len + 1u, NULL, false);
}

void
snag_term_init(struct snag_term *term)
{
    memset(term, 0, sizeof(*term));
    const char *sty = getenv("STY");
    term->screen = sty && *sty;
    (void)snag_terminal_profile_capture(&term->backend);
    term->output_fd[0] = term->output_fd[1] = -1;
    snag_buf_init(&term->draft, SNAG_MAX_DIRECT_PROMPT + 1u);
    snag_buf_init(&term->search_label, SNAG_MAX_DIRECT_PROMPT + 64u);
    snag_buf_init(&term->search_query, SNAG_MAX_DIRECT_PROMPT + 1u);
    snag_buf_init(&term->output_cell, SIZE_MAX);
    snag_buf_init(&term->output_line, SIZE_MAX);
    snag_buf_init(&term->painted_prompt, SIZE_MAX);
    snag_buf_init(&term->completion_output, SNAG_MAX_DIRECT_PROMPT);
    snag_buf_init(&term->paste_text, SNAG_MAX_DIRECT_PROMPT + 4u);
    term->columns = 80u;
    term->rows = 24u;
    term->history_pos = SIZE_MAX;
    term->history_reader.fd[0] = term->history_reader.fd[1] = -1;
    term->preferred_column = SIZE_MAX;
    term->search_found = false;
}

void
snag_term_set_typing_pause(struct snag_term *term, uint32_t pause_ms)
{
    if (term) term->typing_pause_ms = pause_ms;
}

int
snag_term_set_destinations(struct snag_term *term, const struct snag_irc_destinations *destinations)
{
    if (!destinations || destinations->count > SNAG_IRC_DESTINATIONS_MAX) return snag_errno(EINVAL);
    if (!term->destinations) {
        term->destinations = malloc(sizeof(*destinations));
        if (!term->destinations) return -1;
    }
    if (term->destinations != destinations) *term->destinations = *destinations;
    if (term->destination.id) {
        /* A number names the same endpoint across topology changes; adopt its
         * fresh revision so ordinary chat keeps targeting the selection. */
        for (size_t i = 0u; i < destinations->count; ++i)
            if (destinations->items[i].target.id == term->destination.id) {
                term->destination = destinations->items[i].target;
                break;
            }
    } else if (!term->draft.len && destinations->count) {
        term->destination = destinations->items[0].target;
    }
    return redraw(term);
}

int
snag_term_select_destination(struct snag_term *term, uint32_t id)
{
    for (size_t i = 0u; term->destinations && i < term->destinations->count; ++i)
        if (term->destinations->items[i].target.id == id) {
            term->destination = term->destinations->items[i].target;
            return redraw(term);
        }
    return snag_errno(ENOENT);
}

void
snag_term_conversation_label(const struct snag_irc_destinations *destinations, const char *endpoint,
    const char *target, bool model_chat, char *out, size_t size)
{
    bool include_endpoint = *endpoint && (!destinations || !destinations->count);
    for (size_t i = 0u; destinations && i < destinations->count; ++i)
        if (*endpoint && strcmp(destinations->items[i].endpoint, endpoint)) include_endpoint = true;
    (void)snprintf(out, size, "[%s%s%s%s] ", include_endpoint ? endpoint : "",
        include_endpoint && *target ? "/" : "", target, model_chat ? "; viewing model's chat" : "");
}

void
snag_term_destination_prefix(const struct snag_term *term, char *out, size_t size)
{
    const struct snag_irc_destination *selected = NULL;

    if (!size) return;
    out[0] = '\0';
    if (!term->chat) return;
    for (size_t i = 0u; term->destinations && i < term->destinations->count; ++i) {
        if (term->destinations->items[i].target.id == term->destination.id &&
            term->destinations->items[i].target.revision == term->destination.revision) {
            selected = &term->destinations->items[i];
        }
    }
    if (term->conversation.conversation[0]) {
        if (term->conversation.kind == SNAG_IRC_CHANNEL &&
            term->conversation.identity == SNAG_IRC_OPERATOR && !term->conversation_labels &&
            selected && selected->joined)
            return;
        snag_term_conversation_label(
            term->conversation.kind == SNAG_IRC_CONNECTION_EVENTS ? NULL : term->destinations,
            selected ? selected->endpoint : term->conversation.endpoint,
            term->conversation.kind == SNAG_IRC_CHANNEL ? term->conversation.room
            : term->conversation.kind == SNAG_IRC_QUERY ? term->conversation.peer
                                                        : "",
            term->conversation.identity == SNAG_IRC_AGENT, out, size);
        return;
    }
    if (!term->destinations) return;
    if (!selected && term->destination.id)
        (void)snprintf(out, size, "[%u unavailable] ", term->destination.id);
    else if (!selected && term->destinations->count)
        (void)snprintf(out, size, "[choose destination] ");
    else if (selected && (!selected->joined || term->destinations->count > 1u))
        (void)snprintf(out, size, "[%u %s] ", selected->target.id,
            selected->joined ? selected->room
            : selected->connecting ? "connecting"
                                   : "disconnected; retrying");
}

void
snag_term_destination_route(
    const struct snag_term *term, const char *text, struct snag_irc_route *route)
{
    uint32_t id;
    size_t body;
    enum snag_irc_target_command command =
        snag_irc_target_parse(text, text ? strlen(text) : 0u, &id, &body);

    memset(route, 0, sizeof(*route));
    if (command == SNAG_IRC_TARGET_INVALID) return;
    if (command == SNAG_IRC_TARGET_NONE) {
        if (term->destination.id) route->targets[route->count++] = term->destination;
        return;
    }
    for (size_t i = 0u; term->destinations && i < term->destinations->count; ++i) {
        const struct snag_irc_target *target = &term->destinations->items[i].target;
        if (command == SNAG_IRC_TARGET_ALL || target->id == id)
            route->targets[route->count++] = *target;
    }
}

void
snag_term_set_color(struct snag_term *term, bool enabled)
{
    if (!term) return;
    term->color = enabled;
}

uint32_t
snag_term_typing_pause_remaining(const struct snag_term *term, uint64_t now_ms)
{
    uint64_t elapsed;

    if (!term || !term->active || !term->typing_active || term->typing_pause_ms == 0u) return 0u;
    elapsed = now_ms >= term->last_input_ms ? now_ms - term->last_input_ms : 0u;
    return elapsed >= term->typing_pause_ms ? 0u : term->typing_pause_ms - (uint32_t)elapsed;
}

static void
output_column_add(struct snag_term *term, size_t width)
{
    if (width && term->output_columns + width > term->columns) term->output_columns = 0u;
    term->output_columns += width;
}

/* True when append_safe(..., prompt=false, columns=0, indent=0) would be byte-identical to its
 * input: printable ASCII and newlines only. Tabs, carriage returns and other controls, DEL, C1,
 * invalid UTF-8, every non-ASCII codepoint and format-unsafe text keep the escaping path. */
static bool
plain_ascii(const char *text, size_t len)
{
    const unsigned char *bytes = (const unsigned char *)text;

    for (size_t i = 0u; i < len; ++i)
        if (bytes[i] != '\n' && (bytes[i] < 0x20u || bytes[i] > 0x7eu)) return false;
    return true;
}

int
snag_term_note_output(struct snag_term *term, const char *text, size_t len, const char *style)
{
    int rc = -1;

    if (!term || !len) return 0;
    term->output_seen = true;
    term->output_gap = 2u;
    term->output_ended_lf = text[len - 1u] == '\n';
    size_t trailing = 0u;
    while (trailing < len && trailing < 2u && text[len - trailing - 1u] == '\n') ++trailing;
    term->output_newlines =
        trailing == len ? (unsigned int)trailing + term->output_newlines : (unsigned int)trailing;
    if (term->output_newlines > 2u) term->output_newlines = 2u;
    if (!term->opened || !term->capable) return 0;
    /* One scan picks the inner loop: a plain chunk takes the run loop below (one bulk append
     * per line, one closed-form column update); anything else keeps the glyph-by-glyph escaping
     * path and its scratch buffer. */
    const unsigned char *bytes = (const unsigned char *)text;
    size_t bytes_len = len;
    struct snag_buf safe = {0};
    if (plain_ascii(text, len)) {
        size_t i = 0u;
        while (i < bytes_len) {
            size_t end = i;
            while (end < bytes_len && bytes[end] != '\n') ++end;
            size_t run = end - i;
            if (run) {
                /* output_column_add's wrap rule, run-wise: ((column + run - 1) % columns) + 1,
                 * or 1 when columns is 0. */
                if (term->columns == 0u) {
                    term->output_columns = 1u;
                } else {
                    size_t column = term->output_columns;
                    if (column >= term->columns) column = 0u;
                    term->output_columns = (column + run - 1u) % term->columns + 1u;
                }
                term->output_cell_width = 1u;
                snag_buf_reset(&term->output_cell);
                (void)snag_strcpy(term->output_cell_style, sizeof(term->output_cell_style), style);
                if (snag_buf_append(&term->output_cell, bytes + end - 1u, 1u) < 0 ||
                    snag_buf_append(&term->output_line, bytes + i, run) < 0)
                    goto out;
            }
            if (end == bytes_len) break;
            term->output_columns = 0u;
            snag_buf_reset(&term->output_cell);
            snag_buf_reset(&term->output_line);
            i = end + 1u;
        }
        rc = 0;
        goto out;
    }
    safe.max = len * 8u + 32u;
    if (snag_term_append_safe(&safe, text, len) < 0) goto out;
    bytes = safe.data;
    bytes_len = safe.len;
    for (size_t i = 0u; i < bytes_len;) {
        uint32_t cp;
        size_t n = snag_utf8_decode(bytes + i, bytes_len - i, &cp);
        int width = cp == '\n' ? 0 : snag_char_width(cp);

        if (cp == '\n') {
            term->output_columns = 0u;
            snag_buf_reset(&term->output_cell);
            snag_buf_reset(&term->output_line);
        } else {
            if (width > 0) {
                output_column_add(term, (size_t)width);
                term->output_cell_width = (size_t)width;
                snag_buf_reset(&term->output_cell);
                (void)snag_strcpy(term->output_cell_style, sizeof(term->output_cell_style), style);
            }
            if (snag_buf_append(&term->output_cell, bytes + i, n) < 0 ||
                snag_buf_append(&term->output_line, bytes + i, n) < 0)
                goto out;
        }
        i += n;
    }
    rc = 0;
out:
    snag_buf_free(&safe);
    return rc;
}

unsigned int
snag_term_columns(const struct snag_term *term)
{
    return term ? term->columns : 80u;
}

void
snag_term_set_commands(
    struct snag_term *term, const struct snag_term_command *commands, size_t count)
{
    if (!term) return;
    term->commands = commands;
    term->command_count = commands ? count : 0u;
}

static bool
term_control_capable(void)
{
    return snag_term_host_capable();
}

static void
update_size(struct snag_term *term)
{
    unsigned int rows = snag_term_host_rows();
    term->rows = rows ? rows : 24u;
    if (!term_control_capable()) {
        term->columns = 80u;
        term->capable = false;
        return;
    }
    unsigned int columns = snag_term_host_columns();
    if (columns != 0u) {
        if (columns >= SNAG_TERM_MIN_COLUMNS) {
            term->columns = columns;
            if (term->raw) term->capable = true;
        } else {
            term->columns = columns;
            term->capable = false;
        }
    } else {
        term->columns = 80u;
    }
}

static int
set_raw(struct snag_term *term)
{
    if (snag_term_input_raw(&term->host, true) < 0) return -1;
    term->raw = true;
    return 0;
}

/* Mirror input ownership in retained title state: Mosh discards private CSI
 * modes. Screen needs a passthrough envelope; ordinary paste stays visible. */
static int
input_modes(const struct snag_term *term, bool enabled)
{
    const char *paste = enabled ? "\033[?2004h" : "\033[?2004l";
    if (snag_term_write(STDERR_FILENO, paste, 8u) < 0) return -1;
#ifndef _WIN32
    bool screen = term->screen && !term->backend.tmux[0];
    char mode[96];
    int n = snprintf(mode, sizeof(mode), "%s\033[?9002%c\033]2;"
        SNAG_SCREEN_PREFIX "INPUT:%c\a%s", screen ? "\033P" : "",
        enabled ? 'h' : 'l', enabled ? 'h' : 'l', screen ? "\033\\" : "");
    if (n < 0 || (size_t)n >= sizeof(mode)) return -1;
    if (term->backend.tmux[0]) {
        int fd = snag_tmux_output_open(&term->backend, NULL);
        if (fd >= 0) {
            ssize_t ignored = write(fd, mode, (size_t)n);
            (void)ignored;
            (void)close(fd);
        }
        return 0;
    }
    return snag_term_write(STDERR_FILENO, mode, (size_t)n);
#else
    (void)term;
    return 0;
#endif
}

int
snag_term_output_prepare(struct snag_term *term)
{
    for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; ++fd) {
        if (term->output_fd[fd - STDOUT_FILENO] >= 0 || !snag_isatty(fd)) continue;
        int copy = snag_term_output_open(&term->host, fd);
        if (copy < 0) return -1;
        term->output_fd[fd - STDOUT_FILENO] = copy;
    }
    snag_term_output_bind(term);
    return 0;
}

int
snag_term_open(struct snag_term *term, snag_wake_fd wake, char *error, size_t error_size)
{
#ifdef _WIN32
    (void)wake;
#endif
    if (term->opened) {
        errno = EALREADY;
        return snag_errorf(error, error_size, "terminal already open: %s", strerror(errno));
    }
    if (snag_term_input_capture(&term->host) < 0)
        return snag_errorf(
            error, error_size, "cannot read terminal attributes: %s", strerror(errno));
    term->capable = term_control_capable();
    update_size(term);
    if ((term->capable || term->suspend) && set_raw(term) < 0)
        return snag_errorf(
            error, error_size, "cannot enter terminal input mode: %s", strerror(errno));
    if (snag_term_controls_install(&term->host, mark_sigint, mark_sigwinch) < 0) {
        int saved_errno = errno;
        if (term->raw) (void)snag_term_input_restore(&term->host, true);
        term->raw = false;
        errno = saved_errno;
        return snag_errorf(
            error, error_size, "cannot install terminal control handlers: %s", strerror(errno));
    }
    term->controls_installed = true;
    sigint_pending = 0;
    sigwinch_pending = 0;
#ifndef _WIN32
    if (!term->raw && wake != SNAG_WAKE_INVALID) {
        atomic_store(&sigint_wake, wake);
        term->sigint_wake_bound = true;
    }
#endif
    term->opened = true;
    if (snag_term_output_prepare(term) < 0) {
        int saved_errno = errno;
        snag_term_close(term);
        errno = saved_errno;
        return snag_errorf(
            error, error_size, "cannot open private terminal output: %s", strerror(errno));
    }
    if (term->capable && input_modes(term, true) < 0) {
        int saved_errno = errno;
        snag_term_close(term);
        errno = saved_errno;
        return snag_errorf(error, error_size, "cannot enable bracketed paste: %s", strerror(errno));
    }
    term->bracketed_paste = term->capable;
    return 0;
}

int
snag_term_external_begin(struct snag_term *term, char *error, size_t error_size)
{
    if (!term || !term->opened) {
        errno = EINVAL;
        return snag_errorf(error, error_size, "terminal is not open: %s", strerror(errno));
    }
    if (snag_term_hide(term) < 0) goto fail;
    if (term->bracketed_paste && input_modes(term, false) < 0) goto fail;
    term->bracketed_paste = false;
    if (term->raw && snag_term_input_restore(&term->host, true) < 0) goto fail;
    term->raw = false;
    if (snag_term_output_mode(&term->host, false) < 0) goto fail;
    term->external = true;
    return 0;
fail:
    return snag_errorf(
        error, error_size, "cannot release terminal for editor: %s", strerror(errno));
}

int
snag_term_external_end(struct snag_term *term, char *error, size_t error_size)
{
    if (!term || !term->opened) {
        errno = EINVAL;
        return snag_errorf(error, error_size, "terminal is not open: %s", strerror(errno));
    }
    sigint_pending = 0;
    sigwinch_pending = 0;
    if (snag_term_output_mode(&term->host, true) < 0) goto fail;
    update_size(term);
    if ((term->capable || term->suspend) && set_raw(term) < 0) goto fail;
    if (term->capable && input_modes(term, true) < 0) goto fail;
    term->bracketed_paste = term->capable;
    term->external = false;
    return 0;
fail:
    return snag_errorf(
        error, error_size, "cannot restore terminal after editor: %s", strerror(errno));
}

static void
clear_prompt_frame(struct snag_term *term)
{
    snag_term_trace(term, "clear-frame", "pre-zero");
    term->prompt_visible = false;
    term->rendered_rows = 0u;
    term->rendered_cursor_row = 0u;
    term->rendered_cursor_col = 0u;
    term->rendered_end_at_margin = false;
    term->rendered_cursor_pending_wrap = false;
}

static void
clear_output_baseline(struct snag_term *term)
{
    term->output_seen = false;
    term->output_ended_lf = true;
    term->output_detour = 0u;
    term->output_gap = 0u;
    term->output_newlines = 1u;
    term->output_columns = 0u;
    snag_buf_reset(&term->output_line);
}

int
snag_term_attachment_modes(struct snag_term *term, bool enabled)
{
    if (term->capable && input_modes(term, enabled) < 0) return -1;
    term->bracketed_paste = enabled && term->capable;
    return 0;
}

void
snag_term_rebind(struct snag_term *term)
{
    clear_prompt_frame(term);
    clear_output_baseline(term);
    snag_buf_reset(&term->painted_prompt);
    snag_buf_reset(&term->output_cell);
    term->output_cell_width = 0u;
    term->output_cell_style[0] = '\0';
    term->painted_columns = 0u;
    term->painted_label_len = term->painted_cursor_byte = 0u;
    term->viewport_row = 0u;
    update_size(term);
}

int
snag_term_hide(struct snag_term *term)
{
    size_t max;
    int rc = -1;

    if (term->input_only || !term->opened || (!term->prompt_visible && !term->output_detour)) {
        snag_term_trace(term, "hide-noop",
            term->input_only ? "input_only"
            : !term->opened  ? "closed"
                             : "no-frame");
        return 0;
    }
    snag_buf_reset(&term->painted_prompt);
    snag_term_trace(term, "hide-erase", "painted_prompt");
    if (!term->capable) {
        term->prompt_visible = false;
        return snag_term_write(STDERR_FILENO, "\n", 1u);
    }
    if (term->rendered_rows > (SIZE_MAX - 256u) / 16u ||
        !snag_size_add(term->rendered_rows * 16u + 256u, term->output_cell.len, &max))
        return snag_errno(EOVERFLOW);
    struct snag_buf out = {.max = max};
    if ((term->rendered_cursor_pending_wrap && snag_buf_append(&out, " \b", 2u) < 0) ||
        (term->rendered_cursor_row + 1u < term->rendered_rows &&
            snag_buf_printf(
                &out, "\033[%zuB", term->rendered_rows - term->rendered_cursor_row - 1u) < 0))
        goto out;
    for (size_t row = term->rendered_rows; row != 0u; --row)
        if (snag_buf_append(&out, "\r\033[2K", 5u) < 0 ||
            (row > 1u && snag_buf_append(&out, "\033[1A", 4u) < 0))
            goto out;
    if (snag_buf_putc(&out, '\r') < 0) goto out;
    if (term->output_detour) {
        size_t column = term->output_columns < term->columns
                            ? term->output_columns
                            : term->columns - term->output_cell_width;
        if (snag_buf_printf(&out, "\033[%uA", term->output_detour) < 0 ||
            (column && snag_buf_printf(&out, "\033[%zuC", column) < 0))
            goto out;
        /* Restore VT pending-wrap by repainting the final output cell. */
        if (term->output_columns >= term->columns &&
            (snag_buf_append(&out, term->output_cell_style, strlen(term->output_cell_style)) < 0 ||
                snag_buf_append(&out, term->output_cell.data, term->output_cell.len) < 0 ||
                snag_buf_append(&out, "\033[0m", 4u) < 0))
            goto out;
    }
    if (snag_term_write(STDERR_FILENO, out.data, out.len) < 0) goto out;
    clear_prompt_frame(term);
    term->output_detour = 0u;
    rc = 0;
out:
    snag_buf_free(&out);
    return rc;
}

static void
mark_input_activity(struct snag_term *term)
{
    term->preferred_column = SIZE_MAX;
    if (!term->active) return;
    term->typing_active = true;
    term->last_input_ms = snag_monotonic_ms();
}

static int
prompt_render_max(const unsigned char *text, size_t len, size_t indent, size_t extra, size_t *max)
{
    size_t newlines = 0u;
    size_t total;

    for (size_t i = 0u; i < len; ++i)
        if (text[i] == '\n') ++newlines;
    if (len > (SIZE_MAX - extra) / 4u) return snag_errno(EOVERFLOW);
    total = len * 4u + extra;
    if (newlines && indent > (SIZE_MAX - total) / newlines) return snag_errno(EOVERFLOW);
    *max = total + newlines * indent;
    return 0;
}

static const char *
prompt_label(struct snag_term *term, size_t *len)
{
    if (term->searching) {
        *len = term->search_label.len;
        return (const char *)term->search_label.data;
    }
    if (term->input_label) {
        *len = strlen(term->input_label);
        return term->input_label;
    }
    snag_term_destination_prefix(term, term->destination_label, 128u);
    size_t prefix = strlen(term->destination_label);
    (void)snprintf(term->destination_label + prefix, sizeof(term->destination_label) - prefix,
        "%s%s", term->audio_label, term->label);
    *len = strlen(term->destination_label);
    return term->destination_label;
}

void
snag_term_capture_prompt_clock(struct snag_term *term, time_t seconds)
{
    struct tm local;
    struct snag_prompt_clock *clock = &term->prompt_clock;

    if (clock->captured) return;
    clock->captured = true;
    clock->valid = seconds != (time_t)-1 && snag_localtime(&seconds, &local) &&
                   local.tm_hour >= 0 && local.tm_hour <= 23 && local.tm_min >= 0 &&
                   local.tm_min <= 59 && local.tm_sec >= 0 && local.tm_sec <= 60;
    if (clock->valid) {
        clock->hour = local.tm_hour;
        clock->minute = local.tm_min;
        clock->second = local.tm_sec;
    }
}

static int
prepare_spinner(struct snag_term_spinner *spinner, const char *value)
{
    size_t pos = value[0] == '\\' && value[1] == '0' ? 2u : snag_utf8_size((unsigned char)value[0]);

    memset(spinner, 0, sizeof(*spinner));
    if (!snag_strcpy(spinner->value, sizeof(spinner->value), value)) return -1;
    spinner->inactive_len = value[0] == '\\' && value[1] == '0' ? 0u : (unsigned char)pos;
    while (value[pos]) {
        size_t n = snag_utf8_size((unsigned char)value[pos]);

        if (!n || spinner->frame_count >= sizeof(spinner->frame_offset)) return -1;
        spinner->frame_offset[spinner->frame_count] = (unsigned char)pos;
        spinner->frame_len[spinner->frame_count++] = (unsigned char)n;
        pos += n;
    }
    return 0;
}

static int
compose_prompt(const char *prompt, const struct snag_term_spinner *spinners, unsigned int states,
    uint64_t step, char *label)
{
    size_t used = 0u;
    unsigned int seen = 0u;

    for (const unsigned char *p = (const unsigned char *)prompt; *p; ++p) {
        if (*p >= SNAG_TERM_SPINNER_MARKER_BASE) {
            unsigned int id = *p - SNAG_TERM_SPINNER_MARKER_BASE;
            const struct snag_term_spinner *cell;
            size_t offset = 0u, len;

            if (id >= SNAG_TERM_SPINNER_SLOTS) return -1;
            if (id == SNAG_TERM_SPINNER_PROVIDER && (states & (1u << SNAG_TERM_SPINNER_TOOL)))
                id = SNAG_TERM_SPINNER_TOOL;
            cell = &spinners[id];
            len = cell->inactive_len;

            if (seen & (1u << id)) return -1;
            seen |= 1u << id;
            if ((states & (1u << id)) && cell->frame_count) {
                unsigned int frame = (unsigned int)(step % cell->frame_count);
                offset = cell->frame_offset[frame];
                len = cell->frame_len[frame];
            }
            if (used > SNAG_TERM_LABEL_BYTES - 1u - len) return -1;
            memcpy(label + used, cell->value + offset, len);
            used += len;
        } else {
            if (used == SNAG_TERM_LABEL_BYTES - 1u) return -1;
            label[used++] = (char)*p;
        }
    }
    label[used] = '\0';
    return used ? 0 : -1;
}

static int
prompt_fits(const char *prompt, const struct snag_term_spinner spinners[SNAG_TERM_SPINNER_COUNT])
{
    size_t used = 0u;
    unsigned int seen = 0u;

    for (const unsigned char *p = (const unsigned char *)prompt; *p; ++p) {
        size_t len = 1u;

        if (*p >= SNAG_TERM_SPINNER_MARKER_BASE) {
            unsigned int id = *p - SNAG_TERM_SPINNER_MARKER_BASE;

            if (id >= SNAG_TERM_SPINNER_SLOTS || (seen & (1u << id))) return -1;
            seen |= 1u << id;
            len = 0u;
            for (unsigned int source = id;
                source <= (id == SNAG_TERM_SPINNER_PROVIDER ? SNAG_TERM_SPINNER_TOOL : id);
                ++source) {
                const struct snag_term_spinner *cell = &spinners[source];

                if (cell->inactive_len > len) len = cell->inactive_len;
                for (size_t i = 0u; i < cell->frame_count; ++i)
                    if (cell->frame_len[i] > len) len = cell->frame_len[i];
            }
        }
        if (used > SNAG_TERM_LABEL_BYTES - 1u - len) return -1;
        used += len;
    }
    return used ? 0 : -1;
}

static unsigned int
visible_spinner_states(const struct snag_term_animation *animation, uint64_t now)
{
    return animation->states | (now < animation->tool_until ? 1u << SNAG_TERM_SPINNER_TOOL : 0u);
}

static void
set_spinner_states(struct snag_term_animation *animation, unsigned int states)
{
    if ((animation->states & (1u << SNAG_TERM_SPINNER_TOOL)) &&
        !(states & (1u << SNAG_TERM_SPINNER_TOOL)))
        animation->tool_until = snag_monotonic_ms() + animation->tool_delay_ms;
    if ((states & (1u << SNAG_TERM_SPINNER_TOOL)) || !animation->tool_delay_ms)
        animation->tool_until = 0u;
    animation->states = states;
}

int
snag_term_animation_configure(struct snag_term_animation *animation, const char *source,
    const char *const frames[SNAG_TERM_SPINNER_COUNT], uint32_t rate, unsigned int states)
{
    if (!source || !*source || strlen(source) >= sizeof(animation->source) || !frames ||
        rate < 1u || rate > 60u || states >= (1u << SNAG_TERM_SPINNER_COUNT))
        return snag_errno(EINVAL);
    bool unchanged = !strcmp(animation->source, source) && animation->states == states &&
                     animation->rate == rate;
    struct snag_term_spinner configured[SNAG_TERM_SPINNER_COUNT];
    for (size_t i = 0u; i < SNAG_TERM_SPINNER_COUNT; ++i) {
        if (!frames[i]) return snag_errno(EINVAL);
        unchanged = unchanged && !strcmp(animation->frames[i].value, frames[i]);
    }
    if (unchanged) return 0;
    for (size_t i = 0u; i < SNAG_TERM_SPINNER_COUNT; ++i)
        if (prepare_spinner(&configured[i], frames[i]) < 0) return snag_errno(EINVAL);
    if (prompt_fits(source, configured) < 0) return snag_errno(EINVAL);
    set_spinner_states(animation, states);
    memcpy(animation->source, source, strlen(source) + 1u);
    memcpy(animation->frames, configured, sizeof(configured));
    animation->rate = rate;
    animation->epoch = snag_monotonic_ms();
    return 0;
}

static uint64_t
spinner_step(const struct snag_term_animation *animation, uint64_t now)
{
    uint64_t elapsed = now >= animation->epoch ? now - animation->epoch : 0u;
    return elapsed / 1000u * animation->rate + elapsed % 1000u * animation->rate / 1000u;
}

int
snag_term_animation_render(
    struct snag_term_animation *animation, uint64_t now, char label[SNAG_TERM_LABEL_BYTES])
{
    if (now >= animation->tool_until) animation->tool_until = 0u;
    return compose_prompt(animation->source, animation->frames,
        visible_spinner_states(animation, now), spinner_step(animation, now), label);
}

uint64_t
snag_term_animation_due(const struct snag_term_animation *animation, uint64_t now)
{
    /* Expiry still needs one render to remove the held frame from an idle prompt. */
    uint64_t due = animation->tool_until;
    unsigned int states = visible_spinner_states(animation, now);
    for (unsigned int slot = 0u; slot < SNAG_TERM_SPINNER_SLOTS; ++slot) {
        unsigned int id =
            slot == SNAG_TERM_SPINNER_PROVIDER && (states & (1u << SNAG_TERM_SPINNER_TOOL))
                ? SNAG_TERM_SPINNER_TOOL
                : slot;
        if (!strchr(animation->source, SNAG_TERM_SPINNER_MARKER_BASE + slot) ||
            animation->frames[id].frame_count <= 1u || !(states & (1u << id)))
            continue;
        uint64_t elapsed = now >= animation->epoch ? now - animation->epoch : 0u;
        uint64_t boundary =
            ((elapsed % 1000u * animation->rate / 1000u + 1u) * 1000u + animation->rate - 1u) /
            animation->rate;
        uint64_t next = now + boundary - elapsed % 1000u;
        if (!due || next < due) due = next;
    }
    return due;
}

static int
update_spinners(struct snag_term *term)
{
    char label[SNAG_TERM_LABEL_BYTES];
    if (term->input_only) return 0;
    if (snag_term_animation_render(&term->animation, snag_monotonic_ms(), label) < 0) return -1;
    bool changed = strcmp(label, term->label) != 0;
    memcpy(term->label, label, strlen(label) + 1u);
    return changed && term->prompt_visible && term->capable && !term->searching &&
                   !term->output_depth
               ? redraw(term)
               : 0;
}

static int
spinner_timeout(struct snag_term *term, int timeout_ms)
{
    if (!term->prompt_visible || !term->capable || term->searching || term->output_depth)
        return timeout_ms;
    uint64_t now = snag_monotonic_ms();
    uint64_t due = snag_term_animation_due(&term->animation, now);
    if (!due) return timeout_ms;
    uint64_t wait = due > now ? due - now : 1u;
    return timeout_ms < 0 || wait < (uint64_t)timeout_ms ? (int)wait : timeout_ms;
}

static int
sync_prompt_layout_after_resize(struct snag_term *term)
{
    size_t cursor_row, cursor_col, end_row, end_col;

    /* Reflow the bytes actually painted, not newly word-wrapped draft text. */
    frame_position(
        &term->painted_prompt, term->painted_cursor_byte, term->columns, &cursor_row, &cursor_col);
    frame_position(
        &term->painted_prompt, term->painted_prompt.len, term->columns, &end_row, &end_col);
    /*
     * tmux and VT terminals represent an exact-margin cursor as the pending
     * wrap position on the preceding row after reflow.  The renderer tracks
     * that position as column zero on the next row.  Materialize the pending
     * wrap before erase/movement commands use the recomputed row counts.
     */
    if (cursor_row != 0u && cursor_col == 0u && snag_term_write(STDERR_FILENO, " \b", 2u) < 0)
        return -1;
    term->rendered_rows = end_row + 1u;
    term->rendered_cursor_row = cursor_row;
    term->rendered_cursor_col = cursor_col;
    term->rendered_end_at_margin = end_row != 0u && end_col == 0u;
    term->rendered_cursor_pending_wrap = false;
    return 0;
}

/* Views into sanitized prompt bytes, not a terminal-sized cell grid. */
struct snag_term_prompt_row
snag_term_prompt_row(const struct snag_buf *frame, size_t start, unsigned int columns)
{
    struct snag_term_prompt_row row = {.start = start, .end = start};

    while (row.end < frame->len) {
        uint32_t cp;
        (void)snag_utf8_decode(frame->data + row.end, frame->len - row.end, &cp);

        if (cp == '\r') {
            row.next = row.end + 2u; /* append_safe emits CRLF. */
            return row;
        }
        /* Prompt indentation is often most of a multiline frame. An ASCII
         * cell followed by ASCII cannot join a combining or keycap sequence. */
        size_t n = 1u;
        int width = 1;
        if (cp < 0x20u || cp >= 0x7fu || (row.end + 1u < frame->len &&
            frame->data[row.end + 1u] >= 0x80u)) {
            n = snag_grapheme_next(frame->data + row.end, frame->len - row.end);
            width = snag_grapheme_width(frame->data + row.end, n, false);
        }
        if (width > 0 && row.width + (size_t)width > columns) {
            if (row.end == row.start) {
                row.end += n;
                row.width = columns;
            }
            row.next = row.end;
            row.soft = true;
            return row;
        }
        row.end += n;
        if (width > 0) row.width += (size_t)width;
    }
    row.soft = row.width == columns;
    row.next = row.end + (row.soft ? 0u : 1u);
    return row;
}

static void
frame_position(
    const struct snag_buf *frame, size_t offset, unsigned int columns, size_t *row, size_t *col)
{
    size_t start = 0u;
    *row = 0u;
    for (;;) {
        struct snag_term_prompt_row line = snag_term_prompt_row(frame, start, columns);
        if (offset <= line.end) {
            *col = snag_term_text_width((char *)frame->data + start, offset - start);
            if (*col >= columns) {
                ++*row;
                *col = 0u;
            }
            return;
        }
        start = line.next;
        ++*row;
    }
}

static int
caption_line(struct snag_buf *out, const char *label, const char *text, unsigned int columns)
{
    if (!*text) return 0;
    char line[448];
    int n = snprintf(line, sizeof(line), "%s%s", label, text);
    if (n < 0 || (size_t)n >= sizeof(line)) return -1;
    for (char *p = line; *p; ++p)
        if (*p == '\n' || *p == '\r') *p = ' ';
    struct snag_buf safe;
    snag_buf_init(&safe, 4u * sizeof(line));
    int rc = snag_term_append_safe(&safe, line, strlen(line));
    size_t width = 0u;
    for (size_t pos = 0u; !rc && pos < safe.len;) {
        uint32_t cp;
        size_t bytes = snag_utf8_decode(safe.data + pos, safe.len - pos, &cp);
        int w = snag_char_width(cp);
        if (!bytes || w < 0) { rc = -1; break; }
        width += (size_t)w;
        pos += bytes;
    }
    size_t start = 0u;
    size_t budget = columns ? columns - 1u : 0u;
    if (!rc && width > budget) {
        /* The transport preview can be wider than the terminal. Follow its
         * newest words immediately, reserving the final cell against wrap. */
        size_t label_len = strlen(label);
        size_t prefix = budget > label_len + 1u ? label_len : 0u;
        start = label_len;
        width -= label_len;
        if (prefix) rc = snag_buf_append(out, safe.data, prefix);
        if (!rc && budget) rc = snag_buf_append(out, "…", 3u);
        budget = budget ? budget - prefix - 1u : 0u;
        while (start < safe.len) {
            uint32_t cp;
            size_t bytes = snag_utf8_decode(safe.data + start, safe.len - start, &cp);
            int w = snag_char_width(cp);
            if (width <= budget && (start == label_len || w > 0)) break;
            width -= (size_t)w;
            start += bytes;
        }
    }
    if (!rc) rc = snag_buf_append(out, safe.data + start, safe.len - start);
    if (!rc) rc = snag_buf_append(out, "\r\n", 2u);
    snag_buf_free(&safe);
    return rc;
}

static int
compose_frame(struct snag_term *term, const char *label, struct snag_buf *out, size_t *label_bytes,
    size_t *cursor_row, size_t *cursor_col, size_t *end_row, size_t *end_col, size_t *source_offset)
{
    size_t label_len, cursor_byte = 0u, max;
    if (label) label_len = strlen(label);
    else label = prompt_label(term, &label_len);
    size_t indent;

    snag_buf_init(out, 0u);
    if (label_len > (SIZE_MAX - 32u) / 4u) return snag_errno(EOVERFLOW);
    out->max = label_len * 4u + 32u + sizeof(term->caption) * 4u + 256u;
    if (caption_line(out, "You [voice, partial]: ", term->caption[0], term->columns) < 0 ||
        caption_line(out, "Voice model [generated]: ", term->caption[1], term->columns) < 0) {
        return -1;
    }
    size_t caption_rows = (term->caption[0][0] != 0) + (term->caption[1][0] != 0);
    /* Search labels can contain a multiline draft; keep labels on their
     * logical line instead of letting a bare LF desynchronize row layout. */
    for (size_t start = 0u, pos = 0u; pos <= label_len; ++pos) {
        if (pos != label_len && label[pos] != '\n') continue;
        if (snag_term_append_safe(out, label + start, pos - start) < 0 ||
            (pos < label_len && snag_buf_append(out, "\\n", 2u) < 0))
            return -1;
        start = pos + 1u;
    }
    *label_bytes = out->len;
    frame_position(out, out->len, term->columns, end_row, end_col);
    indent = (*end_row - caption_rows) * term->columns + *end_col;
    if (prompt_render_max(term->draft.data, term->draft.len, indent, out->len + 64u, &max) < 0)
        return -1;
    out->max = max;
    if (append_safe(out, term->draft.data, term->draft.len, true, indent, term->columns,
            source_offset ? *source_offset : term->cursor, &cursor_byte, source_offset != NULL) < 0)
        return -1;
    if (source_offset)
        *source_offset = cursor_byte;
    else
        term->painted_cursor_byte = cursor_byte;
    frame_position(out, source_offset ? 0u : cursor_byte, term->columns, cursor_row, cursor_col);
    frame_position(out, out->len, term->columns, end_row, end_col);
    return 0;
}

int
snag_term_composer_frame(const char *label, const char *text, size_t length, size_t cursor,
    unsigned int columns, struct snag_buf *frame, struct snag_term_composer_layout *layout)
{
    struct snag_term term = {.columns = columns,
        .cursor = cursor,
        .draft = {.data = (unsigned char *)text, .len = length}};
    if (!columns || !label || cursor > length)
        return snag_errno(EINVAL);
    return compose_frame(&term, label, frame, &layout->label, &layout->cursor_row,
        &layout->cursor_column, &layout->end_row, &layout->end_column, NULL);
}

int
snag_term_composer_hit(const char *label, const char *text, size_t length, unsigned int columns,
    size_t frame_byte, size_t *source_byte)
{
    struct snag_term term = {
        .columns = columns, .draft = {.data = (unsigned char *)text, .len = length}};
    if (!columns || !label) return snag_errno(EINVAL);
    struct snag_buf frame = {0};
    struct snag_term_composer_layout layout;
    size_t source = frame_byte;
    int rc = compose_frame(&term, label, &frame, &layout.label, &layout.cursor_row,
        &layout.cursor_column, &layout.end_row, &layout.end_column, &source);
    snag_buf_free(&frame);
    if (!rc) *source_byte = frame_byte < layout.label ? 0u : source;
    return rc;
}

/* Leave a row for pending margin wrap and one for the output boundary. */
void
snag_term_composer_viewport(
    size_t terminal_rows, size_t cursor_row, size_t end_row, size_t *top, size_t *rows)
{
    *rows = terminal_rows > 2u ? terminal_rows - 2u : 1u;
    if (end_row < *rows) {
        *top = 0u;
        *rows = end_row + 1u;
    } else if (cursor_row < *top)
        *top = cursor_row;
    else if (cursor_row - *top >= *rows)
        *top = cursor_row - *rows + 1u;
}

/* Terminal cursor movement cannot reach draft rows already in scrollback. */
static void
clip_prompt(struct snag_term *term, struct snag_buf *frame, size_t *label, size_t *cursor_row,
    size_t *cursor_col, size_t *end_row, size_t *end_col)
{
    size_t rows;
    size_t top = term->viewport_row, start = 0u, end = frame->len;
    snag_term_composer_viewport(term->rows, *cursor_row, *end_row, &top, &rows);
    term->viewport_row = top;
    for (size_t y = 0u, next = 0u; y <= *end_row; ++y) {
        struct snag_term_prompt_row line = snag_term_prompt_row(frame, next, term->columns);
        if (y == top) start = next;
        if (y == top + rows - 1u) {
            end = line.end;
            break;
        }
        next = line.next;
    }
    *label = *label > start ? *label - start : 0u;
    term->painted_cursor_byte -= start;
    memmove(frame->data, frame->data + start, end - start);
    frame->len = end - start;
    frame_position(frame, term->painted_cursor_byte, term->columns, cursor_row, cursor_col);
    frame_position(frame, frame->len, term->columns, end_row, end_col);
}

/* Paint whole graphemes, including joined emoji and variation selectors. */
static size_t
prompt_cell_end(const unsigned char *data, size_t start, size_t end)
{
    return start + snag_grapheme_next(data + start, end - start);
}

static size_t
prompt_cell_start(const unsigned char *data, size_t start, size_t end)
{
    return start + snag_grapheme_floor(data + start, end - start, end - start - 1u);
}

static size_t
colored_prefix(size_t label, size_t start, size_t end)
{
    return label <= start ? 0u : label < end ? label - start : end - start;
}

static bool
same_prompt_cell(const struct snag_term *term, const struct snag_buf *next, size_t label, size_t a,
    size_t ae, size_t b, size_t be)
{
    size_t old_color = colored_prefix(term->painted_label_len, a, ae);
    size_t new_color = colored_prefix(label, b, be);

    if (!term->painted_color) old_color = 0u;
    if (!term->color) new_color = 0u;
    return ae - a == be - b && old_color == new_color &&
           memcmp(term->painted_prompt.data + a, next->data + b, be - b) == 0;
}

static int
prompt_move(struct snag_buf *out, size_t *row, size_t *col, size_t target_row, size_t target_col)
{
    if (target_row != *row && snag_buf_printf(out, "\033[%zu%c",
                                  target_row > *row ? target_row - *row : *row - target_row,
                                  target_row > *row ? 'B' : 'A') < 0)
        return -1;
    if (target_col != *col &&
        (snag_buf_putc(out, '\r') < 0 ||
            (target_col && snag_buf_printf(out, "\033[%zuC", target_col) < 0)))
        return -1;
    *row = target_row;
    *col = target_col;
    return 0;
}

static int
prompt_span(struct snag_buf *out, const struct snag_term *term, const struct snag_buf *frame,
    size_t label, size_t start, size_t end)
{
    size_t colored = term->color ? colored_prefix(label, start, end) : 0u;

    if (colored && (snag_buf_append(out, "\033[1;36m", 7u) < 0 ||
                       snag_buf_append(out, frame->data + start, colored) < 0 ||
                       snag_buf_append(out, "\033[0m", 4u) < 0))
        return -1;
    return snag_buf_append(out, frame->data + start + colored, end - start - colored);
}

static bool
same_prompt_layout(const struct snag_term *term, const struct snag_buf *next)
{
    size_t a = 0u, b = 0u;

    if (!term->prompt_visible || !term->painted_prompt.len ||
        term->painted_columns != term->columns)
        return false;
    while (a <= term->painted_prompt.len && b <= next->len) {
        struct snag_term_prompt_row old =
            snag_term_prompt_row(&term->painted_prompt, a, term->columns);
        struct snag_term_prompt_row row = snag_term_prompt_row(next, b, term->columns);
        if (old.soft != row.soft ||
            (old.next <= term->painted_prompt.len) != (row.next <= next->len) ||
            (old.soft && old.width != row.width))
            return false;
        a = old.next;
        b = row.next;
    }
    return a > term->painted_prompt.len && b > next->len;
}

static int
paint_prompt(struct snag_term *term, struct snag_buf *frame, size_t label, size_t cursor_row,
    size_t cursor_col, size_t end_row, size_t end_col)
{
    size_t row = term->prompt_visible ? term->rendered_cursor_row : 0u;
    size_t col = term->prompt_visible ? term->rendered_cursor_col : 0u;
    size_t old_rows = term->prompt_visible ? term->rendered_rows : 0u;
    bool stable = same_prompt_layout(term, frame);
    bool repair_wrap = false;
    size_t max;
    int rc = -1;

    if (frame->max > (SIZE_MAX - 256u) / 16u || old_rows > SIZE_MAX / 32u ||
        !snag_size_add(frame->max * 16u + 256u, old_rows * 32u, &max))
        return snag_errno(EOVERFLOW);
    struct snag_buf out = {.max = max};
    if (term->rendered_cursor_pending_wrap && snag_buf_append(&out, " \b", 2u) < 0) goto out;
    if (stable) {
        size_t a = 0u, b = 0u, y = 0u;
        while (b <= frame->len) {
            struct snag_term_prompt_row old =
                snag_term_prompt_row(&term->painted_prompt, a, term->columns);
            struct snag_term_prompt_row next = snag_term_prompt_row(frame, b, term->columns);
            size_t ae = old.end, be = next.end, prefix = 0u;
            a = old.start;
            b = next.start;
            while (a < ae && b < be) {
                size_t ac = prompt_cell_end(term->painted_prompt.data, a, ae);
                size_t bc = prompt_cell_end(frame->data, b, be);
                if (!same_prompt_cell(term, frame, label, a, ac, b, bc)) break;
                prefix += snag_term_text_width((char *)frame->data + b, bc - b);
                a = ac;
                b = bc;
            }
            /* Scan boundaries once; repeated backward floors rescan long rows. */
            if (old.width == next.width) {
                size_t ac = a, bc = b, keep_a = ae, keep_b = be;
                while (ac < ae && bc < be) {
                    size_t an = prompt_cell_end(term->painted_prompt.data, ac, ae);
                    size_t bn = prompt_cell_end(frame->data, bc, be);
                    size_t ar = ae - ac, br = be - bc;
                    if (ar == br && same_prompt_cell(term, frame, label, ac, an, bc, bn)) {
                        if (keep_a == ae) { keep_a = ac; keep_b = bc; }
                    } else { keep_a = ae; keep_b = be; }
                    if (ar >= br) ac = an;
                    if (br >= ar) bc = bn;
                }
                if (ac == ae && bc == be) { ae = keep_a; be = keep_b; }
            }
            if (a != ae || b != be) {
                if (prompt_move(&out, &row, &col, y, prefix) < 0 ||
                    prompt_span(&out, term, frame, label, b, be) < 0)
                    goto out;
                col += snag_term_text_width((char *)frame->data + b, be - b);
                /* Materialize soft wrap with the next row's actual first cell.
                 * CR here would discard the terminal's reflow/join marker. */
                if (col == term->columns) {
                    col = 0u;
                    if (next.soft) {
                        struct snag_term_prompt_row following =
                            snag_term_prompt_row(frame, next.next, term->columns);
                        ++row;
                        if (following.start < following.end) {
                            size_t first =
                                prompt_cell_end(frame->data, following.start, following.end);
                            if (prompt_span(&out, term, frame, label, following.start, first) < 0)
                                goto out;
                            col = snag_term_text_width(
                                (char *)frame->data + following.start, first - following.start);
                        } else if (snag_buf_append(&out, " \b", 2u) < 0) {
                            goto out;
                        }
                    } else if (snag_buf_putc(&out, '\r') < 0) {
                        goto out;
                    }
                }
                if (next.width < old.width && snag_buf_append(&out, "\033[K", 3u) < 0) goto out;
                if (next.width < old.width && end_row && !end_col && row == end_row)
                    repair_wrap = true;
            }
            a = old.next;
            b = next.next;
            ++y;
        }
    } else {
        size_t start = 0u, prefix_row = 0u, prefix_col = 0u;
        if (term->prompt_visible && term->painted_columns == term->columns) {
            while (start < frame->len && start < term->painted_prompt.len) {
                size_t a = term->painted_prompt.data[start] == '\r'
                               ? start + 2u
                               : prompt_cell_end(
                                     term->painted_prompt.data, start, term->painted_prompt.len);
                size_t b = frame->data[start] == '\r'
                               ? start + 2u
                               : prompt_cell_end(frame->data, start, frame->len);
                if (!same_prompt_cell(term, frame, label, start, a, start, b)) break;
                start = b;
            }
            frame_position(&term->painted_prompt, start, term->columns, &prefix_row, &prefix_col);
        }
        if (prompt_move(&out, &row, &col, prefix_row, prefix_col) < 0) goto out;
        /* Overwrite in natural wrap order; clear only obsolete row suffixes. */
        for (size_t i = start; i + 1u < frame->len; ++i) {
            if (frame->data[i] != '\r' || frame->data[i + 1u] != '\n') continue;
            if (prompt_span(&out, term, frame, label, start, i) < 0 ||
                snag_buf_append(&out, "\033[K\r\n", 5u) < 0)
                goto out;
            start = i + 2u;
            ++i;
        }
        if (prompt_span(&out, term, frame, label, start, frame->len) < 0 ||
            (end_row && !end_col && snag_buf_append(&out, " \b", 2u) < 0) ||
            ((end_col || old_rows > end_row) && snag_buf_append(&out, "\033[K", 3u) < 0))
            goto out;
        row = end_row;
        col = end_col;
        repair_wrap = end_row && !end_col && old_rows > end_row;
        for (size_t y = end_row + 1u; y < old_rows; ++y)
            if (prompt_move(&out, &row, &col, y, 0u) < 0 || snag_buf_append(&out, "\033[K", 3u) < 0)
                goto out;
    }
    /* EL on an empty continuation row can clear the preceding soft-wrap
     * marker (not just its cells). Restore it after shrinking to a margin. */
    if (repair_wrap) {
        size_t last = prompt_cell_start(frame->data, 0u, frame->len);
        size_t last_row, last_col;
        frame_position(frame, last, term->columns, &last_row, &last_col);
        if (prompt_move(&out, &row, &col, last_row, last_col) < 0 ||
            prompt_span(&out, term, frame, label, last, frame->len) < 0 ||
            snag_buf_append(&out, " \b", 2u) < 0)
            goto out;
        row = end_row;
        col = 0u;
    }
    if (prompt_move(&out, &row, &col, cursor_row, cursor_col) < 0 ||
        snag_term_write(STDERR_FILENO, out.data, out.len) < 0)
        goto out;
    snag_buf_free(&term->painted_prompt);
    term->painted_prompt = *frame;
    memset(frame, 0, sizeof(*frame));
    term->painted_label_len = label;
    term->painted_columns = term->columns;
    term->painted_color = term->color;
    term->rendered_rows = end_row + 1u;
    term->rendered_cursor_row = cursor_row;
    term->rendered_cursor_col = cursor_col;
    term->rendered_end_at_margin = end_row != 0u && end_col == 0u;
    term->rendered_cursor_pending_wrap = false;
    term->prompt_visible = true;
    rc = 0;
out:
    if (rc < 0) snag_buf_reset(&term->painted_prompt);
    snag_buf_free(&out);
    return rc;
}

/* Composer trace. Off unless SNAJPAGENT_TERM_TRACE names a path; records flags, counters, row
 * geometry and branch names only - never prompt or response text - so a trace can be shared. The
 * path is re-read per call, so a test can enable it without restarting. */
static int g_trace_fd = -1;

#define SNAG_TRACE_CAP (1024u * 1024u)

static size_t g_trace_bytes;
static bool g_trace_truncated;

void
snag_term_trace(const struct snag_term *term, const char *event, const char *source)
{
    char line[320];
    int n;
    size_t off = 0u;

    if (!term) return;
    if (g_trace_fd < 0) {
        const char *path = getenv("SNAJPAGENT_TERM_TRACE");
        if (path && *path) g_trace_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    }
    if (g_trace_fd < 0) return;
    if (g_trace_bytes >= SNAG_TRACE_CAP) {
        if (g_trace_truncated) return;
        g_trace_truncated = true; /* one line, then silent: the first episode survives */
        event = "truncated";
        source = "cap";
    }
    n = snprintf(line, sizeof(line),
        "t=%llu ev=%s src=%s want=%u vis=%u depth=%u nl=%u gap=%u detour=%u defer=%u rows=%u "
        "cur=%u,%u margin=%u pw=%u\n",
        (unsigned long long)snag_monotonic_ms(), event, source ? source : "-",
        term->prompt_wanted ? 1u : 0u, term->prompt_visible ? 1u : 0u, (unsigned)term->output_depth,
        (unsigned)term->output_newlines, (unsigned)term->output_gap, (unsigned)term->output_detour,
        term->defer_redraw ? 1u : 0u, (unsigned)term->rendered_rows,
        (unsigned)term->rendered_cursor_row, (unsigned)term->rendered_cursor_col,
        term->rendered_end_at_margin ? 1u : 0u, term->rendered_cursor_pending_wrap ? 1u : 0u);
    if (n <= 0) return;
    if ((size_t)n > sizeof(line) - 1u) n = (int)sizeof(line) - 1u;
    /* One write per event: these fire per frame, never per byte, and the line is ~160 bytes, so
     * this cannot mask the timing the trace exists to capture. */
    while (off < (size_t)n) {
        ssize_t w = write(g_trace_fd, line + off, (size_t)n - off);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (errno == EINTR) continue;
        break;
    }
    g_trace_bytes += (size_t)n;
}

unsigned int
snag_term_prompt_separation(const struct snag_term *term)
{
    if (!term->output_seen || term->output_detour) return 0u;
    return term->output_gap > term->output_newlines ? term->output_gap - term->output_newlines
                                                    : !term->output_ended_lf;
}

static int
redraw(struct snag_term *term)
{
    struct snag_buf out;
    char current[SNAG_TERM_LABEL_BYTES];
    size_t cursor_row = 0u, cursor_col = 0u;
    size_t end_row = 0u, end_col = 0u;
    size_t label_len;
    const char *label;
    int rc = -1;

    if (term->defer_redraw) {
        term->redraw_pending = true;
        return 0;
    }
    if (term->input_only) term->redraw_pending = true;
    /* Native input yields to geometry between bytes. Paint the completed
     * buffered edit once, so old-width frames do not pile up in the relay. */
    if (term->suspend && term->input_pos < term->input_len) {
        term->redraw_pending = true;
        return 0;
    }
    if (term->submit_awaiting_activity) return 0;
    if (term->external || term->input_only || !term->opened || !term->prompt_wanted ||
        term->output_depth) {
        snag_term_trace(term, "skip",
            term->input_only       ? "input_only"
            : !term->opened        ? "closed"
            : !term->prompt_wanted ? "not-wanted"
                                   : "output_depth");
        return 0;
    }
    /* Clear before painting: output backpressure can admit a newer edit. */
    term->redraw_pending = false;
    if (term->animation.source[0] &&
        snag_term_animation_render(&term->animation, snag_monotonic_ms(), current) < 0)
        return -1;
    if (term->animation.source[0]) memcpy(term->label, current, strlen(current) + 1u);
    label = prompt_label(term, &label_len);
    if (!term->prompt_visible && term->output_seen && !term->output_detour) {
        unsigned int rows = snag_term_prompt_separation(term);
        if (rows && snag_term_write(STDERR_FILENO, term->capable ? "\r\n\r\n" : "\n\n",
                        rows * (term->capable ? 2u : 1u)) < 0)
            return -1;
        term->output_detour = term->capable ? rows : 0u;
        if (!term->output_detour) term->output_seen = false;
    }
    if (!term->capable) {
        if (term->prompt_visible) return 0;
        if ((term->color && snag_term_write(STDERR_FILENO, "\033[1;36m", 7u) < 0) ||
            snag_term_write_safe(STDERR_FILENO, label, label_len) < 0 ||
            (term->color && snag_term_write(STDERR_FILENO, "\033[0m", 4u) < 0) ||
            (term->draft.len &&
                snag_term_write_safe(STDERR_FILENO, (char *)term->draft.data, term->draft.len) < 0))
            return -1;
        term->prompt_visible = true;
        return 0;
    }
    snag_term_trace(term, "paint", "compose_frame");
    if (compose_frame(term, label, &out, &label_len, &cursor_row, &cursor_col, &end_row, &end_col,
        NULL) < 0)
        goto out;
    clip_prompt(term, &out, &label_len, &cursor_row, &cursor_col, &end_row, &end_col);
    rc = paint_prompt(term, &out, label_len, cursor_row, cursor_col, end_row, end_col);
out:
    snag_buf_free(&out);
    return rc;
}

void
snag_term_prompt_values(const struct snag_term_prompt *prompt, const struct snag_term *term,
    const struct snag_term *context, const char *values[SNAG_PROMPT_FIELD_COUNT], char clock[3][12])
{
    for (size_t i = 0u; i < SNAG_PROMPT_FIELD_COUNT; ++i) values[i] = prompt->values[i];
    const struct snag_irc_destinations *destinations = context->destinations;
    for (size_t i = 0u; destinations && i < destinations->count; ++i) {
        const struct snag_irc_destination *destination = &destinations->items[i];
        if (prompt->mode == 0u ? destination->target.id != context->destination.id : i != 0u)
            continue;
        if (destination->operator[0]) values[SNAG_PROMPT_OPERATOR] = destination->operator;
        if (destination->model[0]) values[SNAG_PROMPT_MODEL_NICK] = destination->model;
    }
    int parts[] = {term->prompt_clock.hour, term->prompt_clock.minute, term->prompt_clock.second};
    for (size_t i = 0u; i < 3u; ++i) {
        (void)snprintf(clock[i], 12u, term->prompt_clock.valid ? "%d" : "--", parts[i]);
        if (!values[SNAG_PROMPT_HOUR + i]) values[SNAG_PROMPT_HOUR + i] = clock[i];
    }
    values[SNAG_PROMPT_MODE] = prompt->mode == 0u   ? "chat"
                               : prompt->mode == 1u ? "rollout-idle"
                                                    : "rollout-active";
    for (size_t i = 0u; i < SNAG_PROMPT_FIELD_COUNT; ++i)
        if (!values[i]) values[i] = "?";
}

int
snag_term_configure_prompt(
    struct snag_term *term, const struct snag_term_prompt *prompt, const struct snag_term *context)
{
    const char *frames[SNAG_TERM_SPINNER_COUNT];
    const char *values[SNAG_PROMPT_FIELD_COUNT];
    char clock[3][12], label[SNAG_TERM_LABEL_BYTES];
    const char *text = prompt->source;
    snag_term_capture_prompt_clock(term, time(NULL));
    if (prompt->values[0]) {
        snag_term_prompt_values(prompt, term, context, values, clock);
        if (snag_config_prompt_expand(text, prompt->mode, values, SNAG_TERM_SPINNER_MARKER_BASE,
                label, sizeof(label)) < 0)
            return -1;
        text = label;
    }
    for (size_t i = 0u; i < SNAG_TERM_SPINNER_COUNT; ++i) frames[i] = prompt->frames[i];
    if (term->interrupt_pending) text = "Cancellation requested; waiting... ";
    return snag_term_set_prompt_template(
        term, prompt->active, text, frames, prompt->rate, prompt->states);
}

int
snag_term_set_prompt_template(struct snag_term *term, bool active, const char *label,
    const char *const spinners[SNAG_TERM_SPINNER_COUNT], uint32_t per_second, unsigned int states)
{
    char expanded[SNAG_TERM_LABEL_BYTES];
    if (snag_term_animation_configure(&term->animation, label, spinners, per_second, states) < 0 ||
        snag_term_animation_render(&term->animation, snag_monotonic_ms(), expanded) < 0)
        return -1;
    if (!term->capable && (term->active != active || strcmp(term->label, expanded) != 0) &&
        snag_term_hide(term) < 0)
        return -1;
    memcpy(term->label, expanded, strlen(expanded) + 1u);
    term->active = active;
    if (!active) term->typing_active = false;
    term->prompt_wanted = true;
    snag_term_trace(term, "want-true", "set_prompt_template");
    term->line_submission_echoed = false;
    return term->defer_redraw ? 0 : redraw(term);
}

int
snag_term_set_spinner_states(struct snag_term *term, unsigned int states)
{
    if (!term || states >= (1u << SNAG_TERM_SPINNER_COUNT)) return snag_errno(EINVAL);
    if (!term->animation.source[0] || term->animation.states == states) return 0;
    set_spinner_states(&term->animation, states);
    term->animation.epoch = snag_monotonic_ms();
    return update_spinners(term);
}

int
snag_term_output_begin(struct snag_term *term)
{
    if (!term || !term->opened) return 0;
    if (term->output_depth == UINT_MAX) return snag_errno(EOVERFLOW);
    if (term->output_depth++ == 0u) {
        int rc;

        rc = snag_term_hide(term);
        term->typing_active = false;
        if (rc < 0) {
            --term->output_depth;
            return -1;
        }
    }
    return 0;
}

int
snag_term_output_end(struct snag_term *term)
{
    if (!term || !term->opened) return 0;
    if (!term->output_depth) return snag_errno(EINVAL);
    --term->output_depth;
    if (term->output_depth) return 0;
    /* A non-addressable terminal cannot erase a temporary streaming prompt. */
    return term->defer_redraw || (!term->capable && term->active) ? 0 : redraw(term);
}

static void
history_reset_navigation(struct snag_term *term)
{
    free(term->history_draft);
    term->history_draft = NULL;
    term->history_pos = SIZE_MAX;
    term->history_pending = 0u;
    snag_history_reader_close(&term->history_reader);
    if (term->history_next_ready) {
        snag_history_snapshot_free(&term->history);
        term->history = term->history_next;
        memset(&term->history_next, 0, sizeof(term->history_next));
        term->history_next_ready = false;
    }
}

static int
replace_draft(struct snag_term *term, const char *text)
{
    size_t len = strlen(text);

    if (len > SNAG_MAX_DIRECT_PROMPT) return snag_errno(EOVERFLOW);
    if (len > term->draft.len && snag_buf_reserve(&term->draft, len - term->draft.len) < 0)
        return -1;
    snag_edit_history_free(&term->edits);
    snag_buf_reset(&term->draft);
    if (snag_buf_append(&term->draft, text, len) < 0) return -1;
    term->cursor = len;
    term->utf8_pending_len = 0u;
    return redraw(term);
}

int
snag_term_restore_draft(struct snag_term *term, const char *text)
{
    term->completion_armed = false;
    term->prompt_wanted = true;
    snag_term_trace(term, "want-true", "restore_draft");
    mark_input_activity(term);
    return replace_draft(term, text);
}

int
snag_term_swap_draft(struct snag_term *term, struct snag_buf *draft, size_t *cursor,
    struct snag_edit_history *history)
{
    history_reset_navigation(term);
    free(term->search_original);
    term->search_original = NULL;
    term->searching = false;
    term->completion_armed = false;
    term->utf8_pending_len = 0u;
    term->preferred_column = SIZE_MAX;
    if (snag_edit_end(&term->edits, &term->draft, term->cursor) < 0) return -1;
    struct snag_edit_history previous_edits = term->edits;
    term->edits = *history;
    *history = previous_edits;
    struct snag_buf previous = term->draft;
    term->viewport_row = 0u;
    size_t previous_cursor = term->cursor;
    term->draft = *draft;
    term->cursor = *cursor;
    *draft = previous;
    *cursor = previous_cursor;
    return redraw(term);
}

bool
snag_term_consume_echoed_submission(struct snag_term *term, const char *label)
{
    bool match;

    if (!term || !term->line_submission_echoed) return false;
    match = strcmp(label, term->label) == 0;
    term->line_submission_echoed = false;
    return match;
}

static int
history_up(struct snag_term *term)
{
    if (term->history_pos == SIZE_MAX) {
        term->history_refresh_requested = true;
        if (snag_buf_terminate(&term->draft) < 0) return -1;
        term->history_draft = snag_strdup_checked((char *)term->draft.data, SNAG_MAX_DIRECT_PROMPT);
        if (!term->history_draft) return -1;
        snag_history_reader_open(&term->history_reader, &term->history);
        term->history_start = snag_history_end(&term->history);
        term->history_pos = 0u;
    }
    const char *text;
    term->history_pending = 1u;
    term->history_reader.budget = 65536u;
    int rc = snag_history_read(&term->history_reader, &term->history, false, term->history_start,
        &term->history_start, &term->history_end, &text);
    if (rc == 2) return 0;
    term->history_pending = 0u;
    if (rc < 0) term->history_reader.warning = true;
    if (rc <= 0) return 0;
    ++term->history_pos;
    return replace_draft(term, text);
}

static int
history_down(struct snag_term *term)
{
    if (term->history_pos == SIZE_MAX) return 0;
    const char *text;
    term->history_pending = 2u;
    term->history_reader.budget = 65536u;
    int rc = term->history_pos
                 ? snag_history_read(&term->history_reader, &term->history, true, term->history_end,
                       &term->history_start, &term->history_end, &text)
                 : 0;
    if (rc == 2) return 0;
    term->history_pending = 0u;
    if (rc < 0) {
        term->history_reader.warning = true;
        return 0;
    }
    if (rc > 0) {
        if (term->history_pos) --term->history_pos;
        return replace_draft(term, text);
    }
    char *draft = term->history_draft;
    term->history_draft = NULL;
    history_reset_navigation(term);
    rc = replace_draft(term, draft ? draft : "");
    free(draft);
    return rc;
}

static int
search_label_update(struct snag_term *term)
{
    const char *prefix = term->search_failed ? "(failed reverse-i-search)`" : "(reverse-i-search)`";

    snag_buf_reset(&term->search_label);
    if (snag_buf_append(&term->search_label, prefix, strlen(prefix)) < 0 ||
        snag_buf_append(&term->search_label, term->search_query.data, term->search_query.len) < 0 ||
        snag_buf_append(&term->search_label, "': ", 3u) < 0 ||
        snag_buf_terminate(&term->search_label) < 0)
        return -1;
    return 0;
}

static int
search_find(struct snag_term *term, struct snag_history_cursor before)
{
    if (snag_buf_terminate(&term->search_query) < 0) return -1;
    struct snag_history_cursor start, end;
    const char *text;
    int rc;
    term->history_pending = 3u;
    term->history_reader.budget = 65536u;
    while ((rc = snag_history_read(
                &term->history_reader, &term->history, false, before, &start, &end, &text)) == 1) {
        before = start;
        if (strstr(text, (char *)term->search_query.data)) {
            term->history_start = start;
            term->history_end = end;
            term->search_found = true;
            term->search_failed = false;
            term->history_pending = 0u;
            if (search_label_update(term) < 0) return -1;
            return replace_draft(term, text);
        }
    }
    if (rc == 2) {
        term->history_scan = before;
        return 0;
    }
    term->history_pending = 0u;
    if (rc < 0) term->history_reader.warning = true;
    term->search_failed = true;
    return search_label_update(term) < 0 ? -1 : redraw(term);
}

static int
search_begin(struct snag_term *term)
{
    if (term->history_pending) return 0;
    if (term->searching)
        return search_find(
            term, term->search_found ? term->history_start : snag_history_end(&term->history));
    term->history_refresh_requested = true;
    if (snag_buf_terminate(&term->draft) < 0) return -1;
    term->search_original = snag_strdup_checked((char *)term->draft.data, SNAG_MAX_DIRECT_PROMPT);
    if (!term->search_original) return -1;
    term->search_original_cursor = term->cursor;
    history_reset_navigation(term);
    snag_history_reader_open(&term->history_reader, &term->history);
    snag_buf_reset(&term->search_query);
    if (snag_buf_append(&term->search_query, term->draft.data, term->draft.len) < 0) {
        free(term->search_original);
        term->search_original = NULL;
        return -1;
    }
    term->searching = true;
    term->search_failed = term->search_found = false;
    return search_find(term, snag_history_end(&term->history));
}

int
snag_term_history_step(struct snag_term *term)
{
    if (term->history_pending == 1u) return history_up(term);
    if (term->history_pending == 2u) return history_down(term);
    if (term->history_pending == 3u) return search_find(term, term->history_scan);
    return 0;
}

int
snag_term_history_set(struct snag_term *term, struct snag_history_snapshot *snapshot, bool refresh)
{
    bool active = term->searching || term->history_pos != SIZE_MAX;
    if (!refresh && active) {
        snag_history_snapshot_free(&term->history_next);
        term->history_next = *snapshot;
        memset(snapshot, 0, sizeof(*snapshot));
        term->history_next_ready = true;
        return 0;
    }
    snag_history_snapshot_free(&term->history_next);
    term->history_next_ready = false;
    snag_history_snapshot_free(&term->history);
    term->history = *snapshot;
    memset(snapshot, 0, sizeof(*snapshot));
    if (refresh && active) {
        snag_history_reader_open(&term->history_reader, &term->history);
        if (term->searching) {
            if (term->search_found && term->history_start.source != 0u) {
                if (term->history_pending == 3u) return search_find(term, term->history_end);
                return 0;
            }
            return search_find(term, snag_history_end(&term->history));
        }
        size_t distance = term->history_pos;
        size_t cursor = term->cursor;
        struct snag_buf previous = {.max = term->draft.max};
        int rc = snag_buf_append(&previous, term->draft.data, term->draft.len);
        if (rc < 0) {
            snag_buf_free(&previous);
            return -1;
        }
        term->history_pos = 0u;
        term->history_start = snag_history_end(&term->history);
        while (distance-- && !rc) rc = history_up(term);
        /* A delayed refresh of the same entry must retain intervening cursor keys. */
        if (!rc && previous.len == term->draft.len &&
            (!previous.len || !memcmp(previous.data, term->draft.data, previous.len))) {
            term->cursor = cursor;
            rc = redraw(term);
        }
        snag_buf_free(&previous);
        return rc;
    }
    return 0;
}

static int
search_accept(struct snag_term *term, bool abort)
{
    char *original = term->search_original;
    size_t cursor = term->search_original_cursor;
    int rc;

    if (!term->searching) return 0;
    term->searching = false;
    term->search_original = NULL;
    term->search_failed = false;
    term->search_found = false;
    snag_buf_reset(&term->search_query);
    snag_buf_reset(&term->search_label);
    history_reset_navigation(term);
    if (abort) {
        rc = replace_draft(term, original ? original : "");
        if (rc == 0) {
            term->cursor = cursor;
            rc = redraw(term);
        }
    } else {
        rc = redraw(term);
    }
    free(original);
    return rc;
}

static int
search_insert(struct snag_term *term, const unsigned char *data, size_t len)
{
    struct snag_history_cursor before =
        term->search_found ? term->history_end : snag_history_end(&term->history);

    if (len > SNAG_MAX_DIRECT_PROMPT - term->search_query.len) return snag_errno(EOVERFLOW);
    if (snag_buf_append(&term->search_query, data, len) < 0) return -1;
    mark_input_activity(term);
    term->history_reader.scanning = false;
    term->search_failed = false;
    if (search_label_update(term) < 0 || redraw(term) < 0) return -1;
    return search_find(term, before);
}

static int
search_backspace(struct snag_term *term)
{
    if (term->search_query.len) {
        term->search_query.len = snag_grapheme_floor(
            term->search_query.data, term->search_query.len, term->search_query.len - 1u);
    }
    mark_input_activity(term);
    term->history_reader.scanning = false;
    term->search_failed = false;
    if (search_label_update(term) < 0 || redraw(term) < 0) return -1;
    return search_find(term, snag_history_end(&term->history));
}

static size_t
previous_cp(const unsigned char *s, size_t pos)
{
    if (!pos) return 0u;
    --pos;
    while (pos && (s[pos] & 0xc0u) == 0x80u) --pos;
    return pos;
}

static size_t
next_character(const unsigned char *s, size_t len, size_t pos)
{
    size_t n;

    if (pos >= len) return len;
    n = snag_grapheme_next(s + pos, len - pos);
    return n && n <= len - pos ? pos + n : pos + 1u;
}

static int
replace_range(struct snag_term *term, size_t start, size_t end, const void *data, size_t len)
{
    if (start > end || end > term->draft.len) return snag_errno(EINVAL);
    size_t next_len = term->draft.len - (end - start);
    /* A full draft stops accepting characters instead of failing: an error here used to latch
     * the runtime's fatal slot, and the poll then returned that same error on every pass without
     * reading input - no keystroke, not even Ctrl-C, could be consumed, so the session could
     * only be stopped by signal. Dropping the excess is the contract a shell applies at its line
     * limit, and the draft stays editable, submittable and cancellable. */
    if (len > SNAG_MAX_DIRECT_PROMPT - next_len) {
        len = SNAG_MAX_DIRECT_PROMPT - next_len;
        while (len && (((const unsigned char *)data)[len] & 0xc0u) == 0x80u) --len;
        term->draft_clamped = true;
    }
    next_len += len;
    if (next_len > term->draft.len &&
        snag_buf_reserve(&term->draft, next_len - term->draft.len) < 0)
        return -1;
    if (snag_edit_begin(&term->edits, &term->draft, term->cursor) < 0) return -1;
    if (end < term->draft.len)
        memmove(term->draft.data + start + len, term->draft.data + end, term->draft.len - end);
    if (len) memcpy(term->draft.data + start, data, len);
    term->draft.len = next_len;
    term->cursor = start + len;
    if (term->cursor < next_len) {
        size_t boundary = snag_grapheme_floor(term->draft.data, next_len, term->cursor);
        if (boundary != term->cursor)
            term->cursor = next_character(term->draft.data, next_len, boundary);
    }
    history_reset_navigation(term);
    mark_input_activity(term);
    return redraw(term);
}

int
snag_term_insert_draft(struct snag_term *term, const char *text)
{
    size_t len = strlen(text);
    if (!snag_utf8_valid((const unsigned char *)text, len, true)) {
        errno = EILSEQ;
        return -1;
    }
    return insert_bytes(term, (const unsigned char *)text, len);
}

int
snag_term_audio(struct snag_term *term, const char *label, bool dictating)
{
    if (dictating &&
        (!term->opened || !term->raw || !term->capable || term->input_only || term->output_depth)) {
        errno = ENOTTY;
        return -1;
    }
    if (!snag_strcpy(term->audio_label, sizeof(term->audio_label), label)) return -1;
    if (!*label) memset(term->caption, 0, sizeof(term->caption));
    term->dictating = dictating;
    if (*label) {
        term->prompt_wanted = true;
        snag_term_trace(term, "want-true", "audio");
    }
    if (dictating && term->searching && search_accept(term, false) < 0) return -1;
    return redraw(term);
}

int
snag_term_caption(struct snag_term *term, unsigned int speaker, const char *text)
{
    if (speaker > 1u || !text || !snag_utf8_valid((const unsigned char *)text, strlen(text), true))
        return -1;
    if (!snag_strcpy(term->caption[speaker], sizeof(term->caption[speaker]), text)) return -1;
    return redraw(term);
}

static int
insert_bytes(struct snag_term *term, const unsigned char *data, size_t len)
{
    return replace_range(term, term->cursor, term->cursor, data, len);
}

static int
delete_range(struct snag_term *term, size_t start, size_t end)
{
    return replace_range(term, start, end, NULL, 0u);
}

static bool
word_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static size_t
command_name_length(const struct snag_term_command *command)
{
    size_t len = 0u;

    while (command->syntax[len] && !word_space((unsigned char)command->syntax[len])) ++len;
    return len;
}

/* One matching/replacement/listing policy for commands, destinations and nicks. */
struct completion {
    struct snag_buf names;
    size_t count, common;
    bool fold;
    enum snag_irc_casemapping mapping;
};

static bool
completion_byte_equal(unsigned char a, unsigned char b, const struct completion *matches)
{
    return matches->fold
               ? snag_irc_name_fold(matches->mapping, a) == snag_irc_name_fold(matches->mapping, b)
               : a == b;
}

static int
completion_add(struct completion *matches, const char *name, size_t len,
    const unsigned char *prefix, size_t prefix_len)
{
    size_t i = 0u;

    while (i < prefix_len && i < len &&
           completion_byte_equal((unsigned char)name[i], prefix[i], matches))
        ++i;
    if (i != prefix_len || !len) return 0;
    for (size_t pos = 0u; pos < matches->names.len;) {
        const char *previous = (const char *)matches->names.data + pos;
        size_t previous_len = strlen(previous), same = 0u;
        while (same < len && same < previous_len &&
               completion_byte_equal(
                   (unsigned char)name[same], (unsigned char)previous[same], matches))
            ++same;
        if (same == len && same == previous_len) return 0;
        pos += previous_len + 1u;
    }
    if (!matches->count)
        matches->common = len;
    else {
        while (i < matches->common && i < len &&
               completion_byte_equal((unsigned char)name[i], matches->names.data[i], matches))
            ++i;
        matches->common = i;
    }
    ++matches->count;
    return snag_buf_append(&matches->names, name, len) < 0 ? -1
                                                           : snag_buf_putc(&matches->names, '\0');
}

static int
flush_completions(struct snag_term *term)
{
    if (!term->completion_output.len || term->output_depth ||
        (term->input_only && !term->feedback)) return 0;
    /* Output may read more input under backpressure. Detach this snapshot so
     * another double Tab cannot invalidate the bytes being written. */
    struct snag_buf output = term->completion_output;
    snag_buf_init(&term->completion_output, SNAG_MAX_DIRECT_PROMPT);
    int rc = -1;
    if (term->feedback) {
        if (snag_buf_terminate(&output) < 0) goto out;
        rc = term->feedback(term->feedback_opaque, SNAG_TERM_CHOICES, "",
            (const char *)output.data);
        goto out;
    }
    if (snag_term_output_begin(term) < 0) goto out;
    if ((!term->output_seen || term->output_ended_lf ||
            snag_term_write(STDERR_FILENO, "\n", 1u) == 0) &&
        snag_term_write(STDERR_FILENO, output.data, output.len) == 0)
        rc = snag_term_note_output(term, (const char *)output.data, output.len, "");
    if (snag_term_output_end(term) < 0) rc = -1;
out:
    snag_buf_free(&output);
    return rc;
}

static int
finish_completion(struct snag_term *term, struct completion *matches, size_t start, size_t end)
{
    bool list = term->completion_armed && matches->count > 1u;
    term->completion_armed = matches->count > 1u;
    if (!matches->count) return 0;
    while (matches->common && !snag_utf8_valid(matches->names.data, matches->common, true))
        --matches->common;
    if (matches->count == 1u || matches->common > term->cursor - start) {
        size_t len = matches->common;
        if (matches->count == 1u) {
            /* Reuse the sole candidate's terminator for its trailing space. */
            matches->names.data[len++] = ' ';
            if (end < term->draft.len && term->draft.data[end] == ' ') ++end;
        }
        if (replace_range(term, start, end, matches->names.data, len) < 0) return -1;
    }
    if (!list) return 0;
    snag_buf_reset(&term->completion_output);
    size_t column = 0u, width = 0u;
    for (size_t pos = 0u; pos < matches->names.len;) {
        const char *name = (const char *)matches->names.data + pos;
        size_t len = strlen(name), cells = snag_term_text_width(name, len) + matches->fold;
        if (cells > width) width = cells;
        pos += len + 1u;
    }
    for (size_t pos = 0u; pos < matches->names.len;) {
        const char *name = (const char *)matches->names.data + pos;
        size_t len = strlen(name), cells = snag_term_text_width(name, len) + matches->fold;
        if ((matches->fold && snag_buf_putc(&term->completion_output, '@') < 0) ||
            snag_term_append_safe(&term->completion_output, name, len) < 0)
            return -1;
        pos += len + 1u;
        column += width + 2u;
        if (pos == matches->names.len || column + width > snag_term_columns(term)) {
            if (snag_buf_putc(&term->completion_output, '\n') < 0) return -1;
            column = 0u;
        } else {
            for (size_t pad = cells; pad < width + 2u; ++pad)
                if (snag_buf_putc(&term->completion_output, ' ') < 0) return -1;
        }
    }
    return flush_completions(term);
}

static int
complete_command_name(struct snag_term *term, bool *handled)
{
    struct completion matches = {0};
    int rc = -1;

    *handled = false;
    size_t first = 0u;
    while (first < term->draft.len && word_space(term->draft.data[first])) ++first;
    if (first == term->draft.len || term->draft.data[first] != '/' ||
        (first + 1u < term->draft.len && term->draft.data[first + 1u] == '/')) return 0;
    size_t start = snag_command_start((const char *)term->draft.data, term->cursor);
    size_t token_end = start;
    while (token_end < term->draft.len && !word_space(term->draft.data[token_end]) &&
        term->draft.data[token_end] != ';') ++token_end;
    if (term->cursor < start || term->cursor > token_end) return 0;
    size_t prefix_len = term->cursor - start;
    bool slash = start < term->draft.len && term->draft.data[start] == '/';
    *handled = true;
    snag_buf_init(&matches.names, SNAG_MAX_DIRECT_PROMPT);
    size_t destinations = term->destinations ? term->destinations->count : 0u;
    for (size_t i = 0u; i < term->command_count + destinations; ++i) {
        char numeric[16u];
        struct snag_term_command command;

        if (i < term->command_count)
            command = term->commands[i];
        else {
            (void)snprintf(numeric, sizeof(numeric), "/%u",
                term->destinations->items[i - term->command_count].target.id);
            command = (struct snag_term_command){numeric, NULL};
        }
        if (command.syntax && completion_add(&matches, command.syntax + !slash,
            command_name_length(&command) - !slash, term->draft.data + start, prefix_len) < 0)
            goto out;
    }
    rc = finish_completion(term, &matches, start, token_end);
out:
    snag_buf_free(&matches.names);
    return rc;
}

static bool
skill_byte(unsigned char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '@';
}

static int
complete_skill(struct snag_term *term, bool *handled)
{
    *handled = false;
    if (term->chat || !term->skills_catalog) return 0;
    size_t start = term->cursor;
    size_t end = start;
    while (start && skill_byte(term->draft.data[start - 1u])) --start;
    bool reference = start && term->draft.data[start - 1u] == '$';
    bool command = term->draft.len >= 8u && !memcmp(term->draft.data, "/skills ", 8u) &&
        start > 8u;
    if (!reference && !command) return 0;
    while (end < term->draft.len && skill_byte(term->draft.data[end])) ++end;
    *handled = true;
    struct completion matches = {0};
    snag_buf_init(&matches.names, SNAG_MAX_DIRECT_PROMPT);
    json_t *entries = json_object_get(term->skills_catalog, "entries");
    int rc = -1;
    for (size_t i = 0; i < json_array_size(entries); ++i) {
        const json_t *entry = json_array_get(entries, i);
        const char *id = snag_json_string(entry, "id");
        if (id && completion_add(&matches, id, strlen(id), term->draft.data + start,
            term->cursor - start) < 0) goto done;
        const char *name = snag_json_string(entry, "name");
        if (name && json_is_true(json_object_get(entry, "selected")) &&
            completion_add(&matches, name, strlen(name), term->draft.data + start,
                term->cursor - start) < 0) goto done;
    }
    rc = finish_completion(term, &matches, start, end);
done:
    snag_buf_free(&matches.names);
    return rc;
}

static bool
nick_byte(unsigned char c)
{
    return c >= 0x80u || snag_irc_nick_char(c);
}

static int
complete_mention(struct snag_term *term, bool *handled)
{
    size_t start = term->cursor, end = term->cursor;
    struct completion matches = {.fold = true};
    int rc = -1;
    uint32_t id;
    size_t body;
    enum snag_irc_target_command command =
        snag_irc_target_parse((const char *)term->draft.data, term->draft.len, &id, &body);

    *handled = false;
    if (!term->chat && command != SNAG_IRC_TARGET_SEND && command != SNAG_IRC_TARGET_ALL) return 0;
    while (start && nick_byte(term->draft.data[start - 1u])) --start;
    if (!start || term->draft.data[start - 1u] != '@' ||
        (start > 1u && nick_byte(term->draft.data[start - 2u])))
        return 0;
    *handled = true;
    while (end < term->draft.len && nick_byte(term->draft.data[end])) ++end;
    size_t prefix = term->cursor - start;
    snag_buf_init(&matches.names, SNAG_MAX_DIRECT_PROMPT);
    if (command == SNAG_IRC_TARGET_NONE && term->conversation.conversation[0] && term->irc_names) {
        json_t *names =
            snag_irc_completion_names(term->irc_names, &term->conversation, &matches.mapping);
        if (!names) goto out;
        for (size_t i = 0u; i < json_array_size(names); ++i) {
            const char *name =
                snag_json_bounded_string(json_array_get(names, i), SNAG_CONFIG_IRC_NICK_MAX);
            if (name && completion_add(
                            &matches, name, strlen(name), term->draft.data + start, prefix) < 0) {
                json_decref(names);
                goto out;
            }
        }
        json_decref(names);
        *handled = matches.count != 0u;
        rc = finish_completion(term, &matches, start, end);
        goto out;
    }
    size_t destinations = term->destinations ? term->destinations->count : 0u;
    for (size_t destination = 0u; destination < destinations; ++destination) {
        const struct snag_irc_destination *item = &term->destinations->items[destination];
        if (command == SNAG_IRC_TARGET_INVALID ||
            (command != SNAG_IRC_TARGET_ALL &&
                item->target.id != (command == SNAG_IRC_TARGET_SEND ? id : term->destination.id)))
            continue;
        matches.mapping = item->casemapping[SNAG_IRC_OPERATOR];
        for (const char *nick = item->nicks; nick && *nick;) {
            const char *line = strchr(nick, '\n');
            size_t len = line ? (size_t)(line - nick) : strlen(nick);

            if (completion_add(&matches, nick, len, term->draft.data + start, prefix) < 0) goto out;
            nick = line ? line + 1u : NULL;
        }
    }
    *handled = matches.count != 0u;
    rc = finish_completion(term, &matches, start, end);
out:
    snag_buf_free(&matches.names);
    return rc;
}

static int
suspend_terminal(struct snag_term *term)
{
    if (term->suspend) return term->suspend(term->suspend_opaque);
    if (!snag_term_can_suspend()) return snag_term_write(STDERR_FILENO, "\a", 1u);
    if (snag_term_hide(term) < 0) return -1;
    if (term->bracketed_paste && input_modes(term, false) < 0) return -1;
    term->bracketed_paste = false;
    if (snag_term_input_flush(&term->host) < 0 || snag_term_input_restore(&term->host, false) < 0)
        return -1;
    term->raw = false;
    if (snag_term_suspend() < 0) return -1;
    if (set_raw(term) < 0) return -1;
    if (term->capable && input_modes(term, true) < 0) return -1;
    term->bracketed_paste = term->capable;
    update_size(term);
    return redraw(term);
}

static int
complete_action(
    struct snag_term *term, enum snag_term_action action, enum snag_term_action *out, char **text)
{
    if (term->dictating) return 0; /* Never queue/submit a draft during capture or transcription. */
    char *copy;
    uint32_t target;
    size_t body;
    enum snag_irc_target_command destination =
        snag_irc_target_parse((const char *)term->draft.data, term->draft.len, &target, &body);
    bool verbosity = snag_verbosity_command((const char *)term->draft.data, term->draft.len);

    if (term->utf8_pending_len || (!term->draft.len && action != SNAG_TERM_SUBMIT)) return 0;
    if (snag_buf_terminate(&term->draft) < 0) return -1;
    /* The workstation's stock drag wrapper injects precisely these launch
     * lines. Admit them as local terminal work, never as provider/IRC text. */
    if (action == SNAG_TERM_SUBMIT && (!strcmp((const char *)term->draft.data, "trz") ||
                                          !strcmp((const char *)term->draft.data, "trz -d")))
        action = SNAG_TERM_UPLOAD;
    if (action == SNAG_TERM_QUEUE && verbosity) action = SNAG_TERM_SUBMIT;
    bool verbosity_local = false;
    if (verbosity) {
        size_t value = 8u;
        while (value < term->draft.len && word_space(term->draft.data[value])) ++value;
        verbosity_local = term->active || value < term->draft.len;
    }
    bool local = action == SNAG_TERM_SUBMIT &&
                 (destination == SNAG_IRC_TARGET_SELECT || verbosity_local ||
                     (term->blank_local && snag_text_blank((char *)term->draft.data)));
    if (local ? term->local_backlog : term->input_backlog)
        return snag_term_write(STDERR_FILENO, "\a", 1u);
    if (action == SNAG_TERM_SUBMIT && !local && term->draft.len) {
        term->submit_awaiting_activity = true;
    }
    if (term->capable) {
        if (snag_term_hide(term) < 0) return -1;
    } else {
        term->prompt_visible = false;
        term->line_submission_echoed = true;
    }
    if (!snag_utf8_valid(term->draft.data, term->draft.len, true)) return snag_errno(EILSEQ);
    copy = snag_strdup_checked((char *)term->draft.data, SNAG_MAX_DIRECT_PROMPT);
    if (!copy) return -1;
    /* A completion separator is not an argument to a bare slash command.
     * Preserve argument/body whitespace and all ordinary or escaped text. */
    if (copy[0] == '/' && copy[1] != '/' && !strchr(copy, '\n') && !strchr(copy, '\r')) {
        size_t token = strcspn(copy, " \t");
        if (copy[token] && strspn(copy + token, " \t") == strlen(copy + token)) copy[token] = '\0';
    }
    snag_edit_history_free(&term->edits);
    snag_buf_reset(&term->draft);
    term->cursor = 0u;
    term->prompt_wanted = false;
    snag_term_trace(term, "want-false", "complete_action");
    term->typing_active = false;
    term->prompt_clock.captured = false;
    history_reset_navigation(term);
    *text = copy;
    *out = action;
    return 1;
}

static int
feed_text_byte(struct snag_term *term, unsigned char byte)
{
    size_t expected;

    if (!term->utf8_pending_len && byte < 0x80u) {
        if (byte == 0u) return snag_errno(EILSEQ);
        return term->searching ? search_insert(term, &byte, 1u) : insert_bytes(term, &byte, 1u);
    }
    if (term->utf8_pending_len >= sizeof(term->utf8_pending)) {
        term->utf8_pending_len = 0u;
        return snag_errno(EILSEQ);
    }
    term->utf8_pending[term->utf8_pending_len++] = byte;
    expected = snag_utf8_size(term->utf8_pending[0]);
    if (!expected || term->utf8_pending_len > expected) {
        term->utf8_pending_len = 0u;
        return snag_errno(EILSEQ);
    }
    if (term->utf8_pending_len < expected) return 0;
    if (!snag_utf8_valid(term->utf8_pending, expected, true)) {
        term->utf8_pending_len = 0u;
        return snag_errno(EILSEQ);
    }
    /* Insertion can paint through an input checkpoint. The completed scalar
     * must be consumed before reentrant input sees this decoder again. */
    term->utf8_pending_len = 0u;
    if ((term->searching ? search_insert(term, term->utf8_pending, expected)
                         : insert_bytes(term, term->utf8_pending, expected)) < 0)
        return -1;
    return 0;
}

static size_t
word_left(const struct snag_term *term)
{
    size_t pos = term->cursor;
    while (pos && word_space(term->draft.data[previous_cp(term->draft.data, pos)]))
        pos = previous_cp(term->draft.data, pos);
    while (pos && !word_space(term->draft.data[previous_cp(term->draft.data, pos)]))
        pos = previous_cp(term->draft.data, pos);
    return snag_grapheme_floor(term->draft.data, term->draft.len, pos);
}

static int
move_vertical(struct snag_term *term, bool down, size_t preferred)
{
    struct snag_buf frame;
    size_t label, row, col, end_row, end_col, source;
    int rc;

    if ((!down && !term->cursor) || (down && term->cursor == term->draft.len))
        return down ? history_down(term) : history_up(term);
    /* Input checkpoints may have edited the draft without painting it yet. */
    rc = compose_frame(term, NULL, &frame, &label, &row, &col, &end_row, &end_col, NULL);
    if (rc < 0) {
        snag_buf_free(&frame);
        return -1;
    }
    size_t target = row;
    if (preferred == SIZE_MAX) preferred = col;
    if ((!down && !target) || (down && target == end_row)) {
        term->cursor = down ? term->draft.len : 0u;
        snag_buf_free(&frame);
        term->preferred_column = preferred;
        return redraw(term);
    }
    target = down ? target + 1u : target - 1u;
    source = 0u;
    struct snag_term_prompt_row line = snag_term_prompt_row(&frame, source, term->columns);
    for (size_t y = 0u; y < target; ++y) {
        source = line.next;
        line = snag_term_prompt_row(&frame, source, term->columns);
    }
    size_t width = 0u;
    while (source < line.end) {
        size_t next = prompt_cell_end(frame.data, source, line.end);
        size_t cells = snag_term_text_width((char *)frame.data + source, next - source);
        if (width + cells > preferred) break;
        width += cells;
        source = next;
    }
    snag_buf_free(&frame);
    rc = compose_frame(term, NULL, &frame, &label, &row, &col, &end_row, &end_col, &source);
    snag_buf_free(&frame);
    if (rc < 0) return -1;
    term->cursor = snag_grapheme_floor(term->draft.data, term->draft.len, source);
    rc = compose_frame(term, NULL, &frame, &label, &row, &col, &end_row, &end_col, NULL);
    snag_buf_free(&frame);
    if (rc < 0) return -1;
    /* A soft-wrap boundary maps to the next row's first byte. Stay on the
     * requested row, including when its final space starts a display wrap. */
    while (row > target && term->cursor) {
        term->cursor = snag_grapheme_floor(term->draft.data, term->draft.len, term->cursor - 1u);
        rc = compose_frame(term, NULL, &frame, &label, &row, &col, &end_row, &end_col, NULL);
        snag_buf_free(&frame);
        if (rc < 0) return -1;
    }
    term->preferred_column = preferred;
    return redraw(term);
}

struct escape_key {
    const char *bytes;
    size_t len;
    int key;
};

enum {
    KEY_UP = 1,
    KEY_DOWN,
    KEY_RIGHT,
    KEY_LEFT,
    KEY_HOME,
    KEY_END,
    KEY_DELETE,
    KEY_PASTE_BEGIN,
    KEY_WORD_LEFT,
    KEY_WORD_RIGHT,
    KEY_UPLOAD
};

static const struct escape_key keys[] = {{"\033[1;5D", 6u, KEY_WORD_LEFT},
    {"\033[1;5C", 6u, KEY_WORD_RIGHT}, {"\033[1;3D", 6u, KEY_WORD_LEFT},
    {"\033[1;3C", 6u, KEY_WORD_RIGHT}, {"\033b", 2u, KEY_WORD_LEFT}, {"\033f", 2u, KEY_WORD_RIGHT},
    {"\033\033[D", 4u, KEY_WORD_LEFT}, {"\033\033[C", 4u, KEY_WORD_RIGHT},
    {"\033\033OD", 4u, KEY_WORD_LEFT}, {"\033\033OC", 4u, KEY_WORD_RIGHT}, {"\033[A", 3u, KEY_UP},
    {"\033[B", 3u, KEY_DOWN}, {"\033[C", 3u, KEY_RIGHT}, {"\033[D", 3u, KEY_LEFT},
    {"\033OA", 3u, KEY_UP}, {"\033OB", 3u, KEY_DOWN}, {"\033OC", 3u, KEY_RIGHT},
    {"\033OD", 3u, KEY_LEFT}, {"\033OH", 3u, KEY_HOME}, {"\033OF", 3u, KEY_END},
    {"\033[H", 3u, KEY_HOME}, {"\033[F", 3u, KEY_END}, {"\033[1~", 4u, KEY_HOME},
    {"\033[4~", 4u, KEY_END}, {"\033[3~", 4u, KEY_DELETE}, {"\033[200~", 6u, KEY_PASTE_BEGIN},
    {"\033[9002~", 7u, KEY_UPLOAD}};

static int
apply_key(struct snag_term *term, int key)
{
    if (term->searching && search_accept(term, false) < 0) return -1;
    term->history_pending = 0u;
    term->history_reader.scanning = false;
    size_t preferred = term->preferred_column;
    if (((key >= KEY_UP && key <= KEY_END) || key == KEY_WORD_LEFT || key == KEY_WORD_RIGHT) &&
        snag_edit_end(&term->edits, &term->draft, term->cursor) < 0) return -1;
    mark_input_activity(term);
    switch (key) {
    case KEY_UP:
        return move_vertical(term, false, preferred);
    case KEY_DOWN:
        return move_vertical(term, true, preferred);
    case KEY_WORD_LEFT:
        term->cursor = word_left(term);
        return redraw(term);
    case KEY_WORD_RIGHT:
        while (term->cursor < term->draft.len && word_space(term->draft.data[term->cursor]))
            term->cursor = next_character(term->draft.data, term->draft.len, term->cursor);
        while (term->cursor < term->draft.len && !word_space(term->draft.data[term->cursor]))
            term->cursor = next_character(term->draft.data, term->draft.len, term->cursor);
        return redraw(term);
    case KEY_RIGHT:
        term->cursor = next_character(term->draft.data, term->draft.len, term->cursor);
        return redraw(term);
    case KEY_LEFT:
        if (term->cursor) {
            term->cursor =
                snag_grapheme_floor(term->draft.data, term->draft.len, term->cursor - 1u);
        }
        return redraw(term);
    case KEY_HOME:
        term->cursor = 0u;
        return redraw(term);
    case KEY_END:
        term->cursor = term->draft.len;
        return redraw(term);
    case KEY_DELETE:
        return term->cursor < term->draft.len
                   ? delete_range(term, term->cursor,
                         next_character(term->draft.data, term->draft.len, term->cursor))
                   : 0;
    case KEY_PASTE_BEGIN:
        snag_term_paste_begin(term);
        return 0;
    default:
        return 0;
    }
}

static int
pointer_cursor(struct snag_term *term, long delta, unsigned long column)
{
    if (!term->prompt_visible || !term->capable || term->searching || term->dictating ||
        column >= term->columns) return 0;
    long target = (long)term->rendered_cursor_row + delta;
    if (target < 0 || (size_t)target >= term->rendered_rows) return 0;
    if (snag_edit_end(&term->edits, &term->draft, term->cursor) < 0) return -1;
    struct snag_buf frame = {0};
    size_t label, row, col, end_row, end_col;
    int rc = compose_frame(term, NULL, &frame, &label, &row, &col, &end_row, &end_col, NULL);
    size_t at = 0u;
    target += (long)term->viewport_row;
    struct snag_term_prompt_row line = {0};
    for (long i = 0; rc >= 0 && i <= target; ++i) {
        line = snag_term_prompt_row(&frame, at, term->columns);
        if (i < target) at = line.next;
    }
    size_t hit = line.start, width = 0u;
    while (rc >= 0 && hit < line.end) {
        size_t next = prompt_cell_end(frame.data, hit, line.end);
        size_t cells = snag_term_text_width((char *)frame.data + hit, next - hit);
        if (width + cells > column) break;
        width += cells;
        hit = next;
    }
    snag_buf_free(&frame);
    if (rc >= 0) {
        size_t source = hit;
        rc = compose_frame(term, NULL, &frame, &label, &row, &col, &end_row, &end_col, &source);
        if (rc >= 0) term->cursor = hit < label ? 0u : source;
    }
    snag_buf_free(&frame);
    return rc < 0 ? -1 : redraw(term);
}

static int
feed_escape(struct snag_term *term, unsigned char byte, enum snag_term_action *action, char **text)
{
    bool prefix = false;

    if (term->escape_len >= sizeof(term->escape)) {
        term->escape_len = 0u;
        return 0;
    }
    term->escape[term->escape_len++] = byte;
    if (term->escape_len == 3u && !memcmp(term->escape, "\033[Z", 3u)) {
        term->escape_len = 0u;
        if (term->input_backlog || !term->blank_local)
            return snag_term_write(STDERR_FILENO, "\a", 1u);
        term->view_reverse = true;
        *action = SNAG_TERM_VIEW;
        return 1;
    }
    if (term->escape_len <= 7u &&
        !memcmp(term->escape, "\033[9007;", term->escape_len)) return 0;
    if (term->escape_len >= 7u && !memcmp(term->escape, "\033[9007;", 7u)) {
        if (term->escape_len == 8u && byte >= '0' && byte <= '2') return 0;
        bool valid = term->escape_len == 9u && byte == '~';
        unsigned char operation = term->escape[7];
        term->escape_len = 0u;
        if (!valid) return 0;
        int rc = operation == '0' ? snag_edit_end(&term->edits, &term->draft, term->cursor) :
            snag_edit_undo(&term->edits, &term->draft, &term->cursor, operation == '2', 1u);
        return rc < 0 ? rc : redraw(term);
    }
    /* Apply window-manager entry motions to the editor in input order, rather
     * than calculating them from an asynchronously observed draft. */
    if (term->escape_len < 7u &&
        !memcmp(term->escape, "\033[9006;", term->escape_len)) return 0;
    if (term->escape_len >= 7u && !memcmp(term->escape, "\033[9006;", 7u)) {
        if (byte != '~') {
            if (byte == '-' || byte == ';' || (byte >= '0' && byte <= '9')) return 0;
            term->escape_len = 0u;
            return 0;
        }
        term->escape[term->escape_len - 1u] = '\0';
        term->escape_len = 0u;
        char *end;
        errno = 0;
        char *start = (char *)term->escape + 7u;
        long delta = strtol(start, &end, 10);
        if (errno || start == end || *end != ';' ||
            delta < -USHRT_MAX || delta > USHRT_MAX) return 0;
        start = end + 1u;
        unsigned long column = strtoul(start, &end, 10);
        if (errno || start == end || *end || column > USHRT_MAX) return 0;
        return pointer_cursor(term, delta, column);
    }
    if (term->escape_len < 7u &&
        !memcmp(term->escape, "\033[9005;", term->escape_len)) return 0;
    if (term->escape_len >= 7u && !memcmp(term->escape, "\033[9005;", 7u)) {
        if (term->escape_len == 7u ||
            (term->escape_len == 8u && byte >= '1' && byte <= '3')) return 0;
        size_t length = term->escape_len;
        term->escape_len = 0u;
        if (length != 9u || byte != '~') return 0;
        if (snag_edit_end(&term->edits, &term->draft, term->cursor) < 0) return -1;
        size_t at = term->cursor;
        switch (term->escape[7]) {
        case '1':
            while (at && term->draft.data[at - 1u] != '\n') --at;
            while (at < term->draft.len &&
                (term->draft.data[at] == ' ' || term->draft.data[at] == '\t')) ++at;
            break;
        case '2':
            while (at < term->draft.len && term->draft.data[at] != '\n') ++at;
            break;
        case '3':
            if (at < term->draft.len && term->draft.data[at] != '\n')
                at = next_character(term->draft.data, term->draft.len, at);
            break;
        default:
            return 0;
        }
        term->cursor = at;
        return redraw(term);
    }
    if (term->escape_len >= 7u && !memcmp(term->escape, "\033[9004;", 7u)) {
        if (byte == '~' && term->escape_len > 8u) {
            term->escape[term->escape_len - 1u] = '\0';
            *text = strdup((char *)term->escape + 7u);
            term->escape_len = 0u;
            if (!*text) return -1;
            *action = SNAG_TERM_CHECKPOINT;
            return 1;
        }
        if (term->escape_len == 7u || (byte >= '0' && byte <= '9')) return 0;
        term->escape_len = 0u;
        return 0;
    }
    if (term->escape_len < 7u &&
        !memcmp(term->escape, "\033[9004;", term->escape_len)) return 0;
    /* A private live-client reply is input metadata, never draft text. */
    if (term->escape_len >= 3u && !memcmp(term->escape, "\033[>", 3u)) {
        size_t length = term->escape_len;
        if (byte == 'S' && length > 3u) {
            term->escape[length - 1u] = '\0';
            *text = strdup((char *)term->escape + 3u);
            term->escape_len = 0u;
            if (!*text) return -1;
            *action = SNAG_TERM_REMOTE_READY;
            return 1;
        }
        if (length <= 12u && (length == 3u || (byte >= '0' && byte <= '9'))) return 0;
        term->escape_len = 0u;
        return 0;
    }
    for (size_t i = 0u; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        if (term->escape_len <= keys[i].len &&
            memcmp(term->escape, keys[i].bytes, term->escape_len) == 0) {
            prefix = true;
            if (term->escape_len == keys[i].len) {
                int key = keys[i].key;
                term->escape_len = 0u;
                if (key == KEY_UPLOAD) {
                    /* A drop adds attachments without submitting or clearing
                     * the draft, history search, queue or active request. */
                    if (term->dictating) return 0;
                    *action = SNAG_TERM_UPLOAD;
                    return 1;
                }
                return apply_key(term, key);
            }
        }
    }
    if (!prefix) term->escape_len = 0u;
    return 0;
}

static int
insert_paste(struct snag_term *term, const void *data, size_t len)
{
    if (!snag_utf8_valid(data, len, true)) return snag_errno(EILSEQ);
    struct snag_buf text = {.max = SNAG_MAX_DIRECT_PROMPT + 4u};
    if (snag_buf_append(&text, data, len) < 0) return -1;
    for (size_t i = 0u; i < text.len; ++i)
        if (text.data[i] == '\r') text.data[i] = '\n';
    int rc = term->searching ? search_insert(term, text.data, text.len)
                             : insert_bytes(term, text.data, text.len);
    snag_buf_free(&text);
    return rc;
}

void
snag_term_paste_begin(struct snag_term *term)
{
    term->ctrl_c_count = 0u;
    term->paste = true;
    term->paste_end_match = 0u;
    term->paste_overflow = false;
    snag_buf_reset(&term->paste_text);
}

int
snag_term_paste_append(struct snag_term *term, const void *data, size_t len)
{
    size_t available = term->paste_text.max - term->paste_text.len;
    if (len > available) {
        len = available;
        term->paste_overflow = term->draft_clamped = true;
    }
    return snag_buf_append(&term->paste_text, data, len);
}

int
snag_term_paste_end(struct snag_term *term)
{
    term->paste = false;
    term->paste_end_match = 0u;
    size_t len = term->paste_text.len;
    if (term->paste_overflow) {
        len = SNAG_MAX_DIRECT_PROMPT;
        while (len && (term->paste_text.data[len] & 0xc0u) == 0x80u) --len;
    }
    if (snag_edit_end(&term->edits, &term->draft, term->cursor) < 0) return -1;
    int rc = insert_paste(term, term->paste_text.data, len);
    snag_buf_reset(&term->paste_text);
    return rc < 0 ? rc : snag_edit_end(&term->edits, &term->draft, term->cursor);
}

static int
feed_paste(struct snag_term *term, unsigned char byte)
{
    static const unsigned char end[] = "\033[201~";

    if (byte == end[term->paste_end_match]) {
        ++term->paste_end_match;
        if (term->paste_end_match == sizeof(end) - 1u) return snag_term_paste_end(term);
        return 0;
    }
    if (term->paste_end_match) {
        size_t matched = term->paste_end_match;
        term->paste_end_match = 0u;
        if (snag_term_paste_append(term, end, matched) < 0) return -1;
        if (byte == end[0]) {
            term->paste_end_match = 1u;
            return 0;
        }
    }
    return snag_term_paste_append(term, &byte, 1u);
}

static int
complete_exit(struct snag_term *term, enum snag_term_action *action)
{
    if (snag_term_hide(term) < 0) return -1;
    term->prompt_wanted = false;
    snag_term_trace(term, "want-false", "complete_exit");
    *action = SNAG_TERM_EXIT;
    return 1;
}

static int
cancel_line(struct snag_term *term, enum snag_term_action *action)
{
    bool paste = term->paste;
    if (paste) {
        size_t length = 0u;
        while (length < term->paste_text.len) {
            uint32_t cp;
            size_t size = snag_utf8_decode(term->paste_text.data + length,
                term->paste_text.len - length, &cp);
            if (!size || !cp) break;
            length += size;
        }
        /* Cancellation keeps the received text, even before the closing marker. */
        if (insert_paste(term, term->paste_text.data, length) < 0) return -1;
    }
    bool interrupt = term->active && !term->searching && !term->draft.len && !paste;
    if (interrupt && term->interrupt_pending) return 0;

    if (!term->input_only && !term->prompt_visible && redraw(term) < 0) return -1;
    if (!term->input_only && term->capable && term->prompt_visible) {
        term->cursor = term->draft.len;
        if (redraw(term) < 0) return -1;
    }
    if (term->feedback) {
        struct snag_buf echo = {.max = SNAG_MAX_DIRECT_PROMPT + 3u};
        int rc = snag_buf_append(&echo, term->draft.data, term->draft.len);
        if (!rc) rc = snag_buf_append(&echo, "^C", 2u);
        if (!rc) rc = snag_buf_terminate(&echo);
        size_t label_length;
        const char *label = term->input_only && term->input_label ?
            term->input_label : prompt_label(term, &label_length);
        if (!rc) rc = term->feedback(term->feedback_opaque, SNAG_TERM_CANCELLED, label,
            (const char *)echo.data);
        snag_buf_free(&echo);
        if (rc < 0) return -1;
    }
    if (!term->input_only && snag_term_write(STDERR_FILENO, "^C\n", 3u) < 0) return -1;
    free(term->search_original);
    term->search_original = NULL;
    term->searching = false;
    term->search_failed = false;
    term->search_found = false;
    snag_buf_reset(&term->search_query);
    snag_buf_reset(&term->search_label);
    snag_edit_history_free(&term->edits);
    snag_buf_reset(&term->draft);
    term->cursor = 0u;
    term->utf8_pending_len = 0u;
    term->escape_len = 0u;
    term->paste = false;
    term->paste_end_match = 0u;
    snag_buf_reset(&term->paste_text);
    term->typing_active = false;
    if (term->input_only) {
        term->cancel_pending = true;
        goto logical;
    }
    clear_prompt_frame(term);
    clear_output_baseline(term);
logical:
    history_reset_navigation(term);
    term->prompt_clock.captured = false;
    term->prompt_wanted = false;
    snag_term_trace(term, "want-false", "cancel_line");
    *action = interrupt ? SNAG_TERM_INTERRUPT : SNAG_TERM_CANCEL;
    return 1;
}

int
snag_term_feed_byte(
    struct snag_term *term, unsigned char byte, enum snag_term_action *action, char **text)
{
    ++term->input_revision;
    if (term->dictating &&
        (byte == 0x03u || (!term->paste && !term->escape_len &&
                              (byte == '\r' || (!term->capable && byte == '\n'))))) {
        if (byte == 0x03u) {
            term->escape_len = term->paste_end_match = 0u;
            term->paste = false;
        }
        *action = byte == 0x03u ? SNAG_TERM_DICTATE_CANCEL : SNAG_TERM_DICTATE_DONE;
        return 1;
    }
    if (byte != '\t') term->completion_armed = false;
    if (byte == 0x03u) {
        uint64_t now = snag_monotonic_ms();
        if (!term->ctrl_c_count || now - term->ctrl_c_since_ms > 2000u) {
            term->ctrl_c_since_ms = now;
            term->ctrl_c_count = 0u;
        }
        if (++term->ctrl_c_count == 5u) return complete_exit(term, action);
        return cancel_line(term, action);
    }
    term->ctrl_c_count = 0u;
    if (term->paste) return feed_paste(term, byte);
    if (term->escape_len) return feed_escape(term, byte, action, text);
    if (byte == 0x1bu) {
        term->escape[0] = byte;
        term->escape_len = 1u;
        return 0;
    }
    if (term->searching && byte < 0x20u && byte != 0x03u && byte != 0x07u && byte != 0x08u &&
        byte != 0x12u && search_accept(term, false) < 0)
        return -1;
    switch (byte) {
    case 0x1fu:
        if (snag_edit_undo(&term->edits, &term->draft, &term->cursor, false, 1u) < 0)
            return -1;
        return redraw(term);
    case 0x01u:
        return apply_key(term, KEY_HOME);
    case 0x05u:
        return apply_key(term, KEY_END);
    case '\r':
        return complete_action(term, SNAG_TERM_SUBMIT, action, text);
    case '\n': {
        if (!term->capable) return complete_action(term, SNAG_TERM_SUBMIT, action, text);
        unsigned char lf = '\n';
        return insert_bytes(term, &lf, 1u);
    }
    case '\t':
        if (!term->draft.len) {
            if (term->input_backlog) return snag_term_write(STDERR_FILENO, "\a", 1u);
            term->view_reverse = false;
            *action = SNAG_TERM_VIEW;
            return 1;
        }
        {
            bool handled;
            int rc = complete_command_name(term, &handled);

            if (rc < 0 || handled) return rc;
            rc = complete_skill(term, &handled);
            if (rc < 0 || handled) return rc;
            rc = complete_mention(term, &handled);
            if (rc < 0 || handled) return rc;
        }
        if (term->chat && term->conversation_tabs && term->blank_local) {
            if (term->input_backlog) return snag_term_write(STDERR_FILENO, "\a", 1u);
            term->view_reverse = false;
            *action = SNAG_TERM_VIEW;
            return 1;
        }
        if (term->active)
            return complete_action(term, SNAG_TERM_QUEUE, action, text);
        else {
            unsigned char spaces[4] = {' ', ' ', ' ', ' '};
            size_t count = 4u - (term->cursor % 4u);
            return insert_bytes(term, spaces, count);
        }
    case 0x04u:
        if (!term->draft.len) return complete_exit(term, action);
        return term->cursor < term->draft.len
                   ? delete_range(term, term->cursor,
                         next_character(term->draft.data, term->draft.len, term->cursor))
                   : 0;
    case 0x0cu:
        if (snag_term_hide(term) < 0) return -1;
        return redraw(term);
    case 0x15u:
        return delete_range(term, 0u, term->draft.len);
    case 0x17u:
        return delete_range(term, word_left(term), term->cursor);
    case 0x10u:
        if (term->history_pending == 1u) return 0;
        term->history_reader.scanning = false;
        return history_up(term);
    case 0x0eu:
        if (term->history_pending == 2u) return 0;
        term->history_reader.scanning = false;
        return history_down(term);
    case 0x1au:
        return suspend_terminal(term);
    case 0x08u:
    case 0x7fu:
        if (term->searching) return search_backspace(term);
        return term->cursor
                   ? delete_range(term,
                         snag_grapheme_floor(term->draft.data, term->draft.len, term->cursor - 1u),
                         term->cursor)
                   : 0;
    case 0x07u:
        return term->searching ? search_accept(term, true) : 0;
    case 0x12u:
        return term->dictating ? 0 : search_begin(term);
    default:
        return feed_text_byte(term, byte);
    }
}

void
snag_term_notify_resize(void)
{
    sigwinch_pending = 1;
}

static int
consume_resize(struct snag_term *term)
{
    bool was_capable;
    bool now_capable;

    if (term->input_only || !sigwinch_pending) return 0;
    sigwinch_pending = 0;
    term->preferred_column = SIZE_MAX;
    if (!term->opened) return 0;
    was_capable = term->capable;
    update_size(term);
    now_capable = term->capable;
    term->output_columns = 0u;
    for (size_t i = 0u; i < term->output_line.len;) {
        uint32_t cp;
        size_t n = snag_utf8_decode(term->output_line.data + i, term->output_line.len - i, &cp);
        int width = snag_char_width(cp);

        if (width > 0) output_column_add(term, (size_t)width);
        i += n;
    }
    if ((term->prompt_visible || term->output_detour) && was_capable) {
        if (term->prompt_visible && now_capable && sync_prompt_layout_after_resize(term) < 0)
            return -1;
        if (!now_capable) term->capable = true;
        if (snag_term_hide(term) < 0) {
            term->capable = now_capable;
            return -1;
        }
        term->capable = now_capable;
    }
    if (!term->prompt_wanted || term->output_depth) {
        snag_term_trace(term, "resize-skip", !term->prompt_wanted ? "not-wanted" : "output_depth");
        return 0;
    }
    return redraw(term);
}

int
snag_term_poll(struct snag_term *term, int timeout_ms, snag_wake_fd wake_fd,
    enum snag_term_action *action, char **text)
{
    ssize_t count;
    int rc;

    *action = SNAG_TERM_NONE;
    *text = NULL;
    if (!term->input_only && term->cancel_pending) {
        term->cancel_pending = false;
        if (snag_term_hide(term) < 0 || snag_term_write(STDERR_FILENO, "\n^C\n", 4u) < 0) return -1;
        clear_output_baseline(term);
    }
    if (consume_resize(term) < 0 || flush_completions(term) < 0) return -1;
    if (term->feedback_yield) { term->feedback_yield = false; return 0; }
    if (!term->input_only && term->redraw_pending && redraw(term) < 0) return -1;
    if (term->prompt_visible && term->capable && !term->searching && !term->output_depth &&
        snag_term_animation_due(&term->animation, snag_monotonic_ms()) && update_spinners(term) < 0)
        return -1;
    if (snag_term_take_sigint()) {
        return snag_term_feed_byte(term, 0x03u, action, text);
    }
    if (term->input_pos == term->input_len) {
        term->input_pos = 0u;
        term->input_len = 0u;
        if ((term->searching || term->dictating) && term->escape_len == 1u &&
            (timeout_ms < 0 || timeout_ms > 30))
            timeout_ms = 30;
        timeout_ms = term->history_pending ? 0 : spinner_timeout(term, timeout_ms);
        rc = snag_term_input_wait(&term->host, wake_fd, timeout_ms);
        if (snag_term_take_sigint()) {
            return snag_term_feed_byte(term, 0x03u, action, text);
        }
        if (sigwinch_pending) {
            if (consume_resize(term) < 0) return -1;
            if (rc < 0 && errno == EINTR) return 0;
        }
        if (rc == 0 && term->dictating && term->escape_len == 1u) {
            term->escape_len = 0u;
            *action = SNAG_TERM_DICTATE_CANCEL;
            return 1;
        }
        if (rc == 0 && term->searching && term->escape_len == 1u) {
            term->escape_len = 0u;
            return search_accept(term, false);
        }
        if (rc == 0 && snag_term_animation_due(&term->animation, snag_monotonic_ms()) &&
            update_spinners(term) < 0)
            return -1;
        if (rc == 0 && term->history_pending && !term->input_only) {
            return snag_term_history_step(term);
        }
        if (rc <= 0) return rc;
        if (!(rc & SNAG_TERM_WAIT_INPUT)) {
            if (rc & SNAG_TERM_WAIT_END) {
                *action = SNAG_TERM_EXIT;
                return 1;
            }
            return 0;
        }
        count = snag_term_input_read(&term->host, term->input, sizeof(term->input));
        if (snag_term_input_resized(&term->host)) sigwinch_pending = 1;
        if (snag_term_take_sigint()) {
            return snag_term_feed_byte(term, 0x03u, action, text);
        }
        /* Resize painting can admit input through an output checkpoint. */
        if (count > 0) term->input_len = (size_t)count;
        if (sigwinch_pending) {
            if (consume_resize(term) < 0) return -1;
            if (count < 0 && errno == EINTR) return 0;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (count < 0) return -1;
        if (count == 0) {
            *action = SNAG_TERM_EXIT;
            return 1;
        }
    }
    while (term->input_pos < term->input_len) {
        /* Output checkpoints can receive native resize controls while a
         * buffered typing burst is still being painted. */
        if (consume_resize(term) < 0) return -1;
        if (term->input_pos == term->input_len) break;
        rc = snag_term_feed_byte(term, term->input[term->input_pos++], action, text);
        if (rc < 0) return -1;
        if (term->feedback_yield) {
            term->feedback_yield = false;
            return rc > 0 ? 1 : 0;
        }
        if (rc > 0) return 1;
        /* Let the native UI service output acknowledgements and geometry
         * before painting more buffered input at the previous width. */
        if (term->suspend && !term->input_only) return 0;
    }
    term->input_pos = 0u;
    term->input_len = 0u;
    return consume_resize(term);
}

void
snag_term_abort(struct snag_term *term)
{
    if (!term) return;
    /* Five-Ctrl-C is the last-resort path for a blocked presentation owner.
     * Do not emit hide/bracketed-paste control bytes or use TCSAFLUSH here:
     * either can wait behind the full output queue. */
    if (term->opened && term->raw) (void)snag_term_input_restore(&term->host, false);
    term->opened = false;
    term->raw = false;
    snag_term_close(term);
}

void
snag_term_close(struct snag_term *term)
{
    if (!term) return;
    if (term->opened) {
        (void)snag_term_hide(term);
        if (term->bracketed_paste) (void)input_modes(term, false);
        if (term->raw) (void)snag_term_input_restore(&term->host, true);
    }
    if (term->controls_installed) {
#ifndef _WIN32
        /* The presenter handles SIGINT and retires its own wake binding. */
        if (term->sigint_wake_bound) atomic_store(&sigint_wake, SNAG_WAKE_INVALID);
#endif
        snag_term_controls_restore(&term->host);
    }
    snag_term_host_close(&term->host);
    history_reset_navigation(term);
    snag_history_snapshot_free(&term->history);
    free(term->search_original);
    free(term->destinations);
    json_decref(term->irc_names);
    json_decref(term->skills_catalog);
    snag_buf_free(&term->search_label);
    snag_buf_free(&term->search_query);
    snag_edit_history_free(&term->edits);
    snag_buf_free(&term->draft);
    snag_buf_free(&term->output_cell);
    snag_buf_free(&term->output_line);
    snag_buf_free(&term->painted_prompt);
    snag_buf_free(&term->completion_output);
    snag_buf_free(&term->paste_text);
    if (snag_term_output_owner() == term) snag_term_output_bind(NULL);
    for (size_t i = 0u; i < 2u; ++i)
        if (term->output_fd[i] >= 0) close(term->output_fd[i]);
    memset(term, 0, sizeof(*term));
    term->output_fd[0] = term->output_fd[1] = -1;
    term->history_reader.fd[0] = term->history_reader.fd[1] = -1;
}
