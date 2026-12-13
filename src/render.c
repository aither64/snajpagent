/* SPDX-License-Identifier: GPL-2.0-only */
#include "render.h"
#include "base.h"
#include "fs.h"
#include "wake.h"
#include "snajpagent.h"
#include "store_binary_checkpoint.h"
#include "store_binary_legacy.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define COLOR_RESET "\033[0m"
#define COLOR_HEADING "\033[1m"
#define COLOR_META "\033[2m"
#define COLOR_AGENT "\033[1;36m"
#define COLOR_OPERATOR "\033[1;35m"
#define COLOR_CHAT_AGENT "\033[1;34m"
#define COLOR_CHAT_OPERATOR "\033[1;36m"
#define COLOR_ACTIVITY "\033[33m"
#define COLOR_SUCCESS "\033[32m"
#define COLOR_WARNING "\033[1;33m"
#define COLOR_ERROR "\033[1;31m"
#define COLOR_LIFECYCLE "\033[1;32m"
#define COLOR_DURABLE "\033[2;36m"
#define COLOR_PROTOCOL "\033[35m"
#define COLOR_TRANSPORT "\033[2;34m"
#define COLOR_HOST "\033[34m"
#define COLOR_UPDATE "\033[1;30;46m"
#define MARKDOWN_TABLE_COLUMNS 16u
#define SNAG_RENDER_SWITCH_BATCH 8u

enum { BOUNDARY_NONE, BOUNDARY_CONTENT, BOUNDARY_PROMPT, BOUNDARY_BULLET, BOUNDARY_UPDATE };

enum markdown_table_alignment { TABLE_LEFT, TABLE_CENTER, TABLE_RIGHT };

struct markdown_table_cell {
    const unsigned char *text;
    size_t len;
};

struct markdown_table_output {
    struct snag_buf text, styles, origins;
    size_t width, offset;
};

enum snag_render_record_kind {
    SNAG_RENDER_RECORD_BLOCK,
    SNAG_RENDER_RECORD_IRC,
    SNAG_RENDER_RECORD_TOOL,
    SNAG_RENDER_RECORD_HOSTED,
    SNAG_RENDER_RECORD_VOICE,
    SNAG_RENDER_RECORD_PUBLIC
};

struct snag_render_record {
    struct snag_render_record *next;
    enum snag_render_record_kind kind;
    enum snag_presentation presentation;
    unsigned int boundary;
    struct snag_buf text, origins;
    const char *color;
    char *label;
    struct snag_irc_event *irc;
    size_t colored_len;
    size_t displayed;
    size_t source_item;
    int fd;
    unsigned char utf8_pending[4];
    size_t utf8_pending_len;
    struct snag_cite_state cite;
    bool terminal_safe;
    bool persistent;
    bool complete;
    bool aborted;
    bool physical_open;
    bool label_displayed;
    struct snag_render_source source, response;
    struct snag_buf source_data, response_data;
    unsigned char source_state, response_state;
    int source_error, response_error;
    uint32_t timeout_ms, max_output_bytes;
    bool tool_start;
    bool hosted_start;
    bool omitted;
};

enum { BACKFILL_EMPTY, BACKFILL_QUEUED, BACKFILL_READY, BACKFILL_FAILED };
#define SNAG_RENDER_BACKFILL_MAX 64u

struct render_backfill_job {
    struct render_backfill_job *next;
    struct snag_render_record *record;
    struct snag_render_source source;
    struct snag_buf data;
    int error;
    bool response;
};

struct render_backfill {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    struct render_backfill_job *pending_head, *pending_tail;
    struct render_backfill_job *done_head, *done_tail;
    struct snag_render *render;
    snag_wake_fd notify;
    size_t count;
    bool stopping, started;
};

struct render_room_queue {
    struct render_room_queue *next;
    struct snag_render_record *head, *tail;
    char endpoint[SNAG_CONFIG_IRC_ENDPOINT_MAX + 1u];
    char room[SNAG_CONFIG_IRC_ROOM_MAX + 2u];
    char conversation[SNAG_ID_HEX_LEN + 1u];
};

static int render_irc_event_now(
    struct snag_render *, const struct snag_irc_event *, const json_t *);
static int flush_view(struct snag_render *render, enum snag_render_view view, size_t records);
static int close_public_output(struct snag_render *render);
static int markdown_gap(struct snag_render *render);
static int flush_wrap_pending(struct snag_render *render);
static int render_tool_record(struct snag_render *render, const struct snag_render_record *record);
static int render_hosted_record(
    struct snag_render *render, const struct snag_render_record *record);
static int render_voice_record(struct snag_render *render, struct snag_render_record *record);
static json_t *source_event(struct snag_render *render, struct snag_render_source source);
static json_t *record_event(
    struct snag_render *render, struct snag_render_record *record, bool response);

const char *
snag_verbosity_name(unsigned int level)
{
    static const char *const names[] = {
        "conversation", "tools", "previews", "full tools", "debug", "protocol", "wire"};
    return level <= SNAG_VERBOSITY_MAX ? names[level] : NULL;
}

bool
snag_verbosity_apply(const char *text, unsigned int *level, enum snag_render_view view,
    char *feedback, size_t size)
{
    const char *value = text + 8u;
    while (isspace((unsigned char)*value)) ++value;
    if (*value) {
        const char *end = value + 1u;
        while (isspace((unsigned char)*end)) ++end;
        if (*value < '0' || *value > '6' || *end) {
            (void)snprintf(feedback, size, "/verbose expects one integer from 0 through 6");
            return false;
        }
        *level = (unsigned int)(*value - '0');
    }
    (void)snprintf(feedback, size, "verbosity: %u (%s)%s", *level, snag_verbosity_name(*level),
        view == SNAG_RENDER_CHAT ? " · work detail is in /rollout" : "");
    return true;
}

bool
snag_presentation_enabled(
    enum snag_presentation kind, unsigned int level, enum snag_render_view view)
{
    static const unsigned char minimum[] = {0, 1, 2, 2, 3, 4, 5, 6, 0, 0};
    if ((unsigned int)kind >= sizeof(minimum) || level < minimum[kind]) return false;
    if (kind == SNAG_PRESENT_FEEDBACK) return true;
    return view == (kind == SNAG_PRESENT_CHAT ? SNAG_RENDER_CHAT : SNAG_RENDER_ROLLOUT);
}

size_t
snag_presentation_limit(enum snag_presentation kind, unsigned int level)
{
    if (!snag_presentation_enabled(kind, level, SNAG_RENDER_ROLLOUT)) return 0u;
    if (level == 2u && kind == SNAG_PRESENT_ARGUMENTS) return 1024u;
    if (level == 2u && kind == SNAG_PRESENT_OUTPUT) return 512u;
    return SIZE_MAX;
}

bool
snag_render_enabled(const struct snag_render *render, enum snag_presentation kind)
{
    if (render->suppress_optional && kind >= SNAG_PRESENT_TOOL && kind <= SNAG_PRESENT_WIRE)
        return false;
    return snag_presentation_enabled(kind, render->verbosity, render->view);
}

static int
render_checkpoint(struct snag_render *render)
{
    if (!render->checkpoint) return 0;
    if (!render->markdown_measuring && close_public_output(render) < 0) return -1;
    return render->checkpoint(render->checkpoint_opaque);
}

static size_t
text_slice(const char *text, size_t len)
{
    size_t amount = len < 1024u ? len : 1024u;
    while (amount < len && amount && ((unsigned char)text[amount] & 0xc0u) == 0x80u) --amount;
    return amount ? amount : len < 4u ? len : 4u;
}

static unsigned int
render_columns(const struct snag_render *render)
{
    return render->sink.columns ? render->sink.columns : snag_term_columns(render->term);
}

/* Copied parser buffers retain their input offsets. Generated decoration has
 * no input byte; consumers anchor it to the nearest actual source span. */
static uint64_t
render_origin(const struct snag_render *render, const void *text)
{
    const struct snag_markdown_state *md = &render->markdown_state;
    struct snag_render_origin regions[] = {render->origin,
        {(const unsigned char *)md->prefix, sizeof(md->prefix), md->prefix_source, NULL},
        {md->table.data, md->table.len, md->table_source, NULL}, render->sink.source};
    uintptr_t at = (uintptr_t)text;
    for (size_t i = 0u; i < sizeof(regions) / sizeof(regions[0]); ++i) {
        const struct snag_render_origin *r = &regions[i];
        uintptr_t begin = (uintptr_t)r->text;
        if (!r->text || at < begin || at - begin >= r->len) continue;
        size_t offset = (size_t)(at - begin);
        return r->map ? r->map[offset] : r->byte == UINT64_MAX ? UINT64_MAX : r->byte + offset;
    }
    return UINT64_MAX;
}

static int
render_origins_append(struct snag_render *render, const unsigned char *text, size_t length)
{
    if (!render->sink.text) return 0;
    for (size_t i = 0u; i < length; ++i) {
        uint64_t source = render_origin(render, text + i);
        if (snag_buf_append(&render->wrap_origins, &source, sizeof(source)) < 0) return -1;
    }
    return 0;
}

static int
render_sink_write(struct snag_render *render, int fd, const char *text, size_t len)
{
    for (size_t at = 0u; at < len;) {
        uint64_t source = render_origin(render, text + at);
        size_t n = 1u;
        while (at + n < len) {
            uint64_t next = render_origin(render, text + at + n);
            if (next != (source == UINT64_MAX ? UINT64_MAX : source + n)) break;
            ++n;
        }
        if (render->sink.text(render->sink.opaque, text + at, n,
                render->sink.style[fd == STDERR_FILENO], source, n) < 0)
            return -1;
        at += n;
    }
    return 0;
}

static int
render_write(struct snag_render *render, int fd, const char *text, size_t len, bool safe)
{
    if (!render->sink.text)
        return safe ? snag_term_write_safe(fd, text, len) : snag_term_write(fd, text, len);
    if (!safe) return render_sink_write(render, fd, text, len);
    struct snag_buf clean = {.max = SNAG_MEMORY_LIMIT / 2u};
    int rc = snag_term_append_safe(&clean, text, len);
    if (!rc && clean.len == len && !memcmp(clean.data, text, len)) {
        rc = render_sink_write(render, fd, text, len);
    } else if (!rc) {
        size_t column = 0u;
        for (size_t at = 0u; !rc && at < len;) {
            size_t n = snag_utf8_size((unsigned char)text[at]);
            if (!n || n > len - at) n = 1u;
            snag_buf_reset(&clean);
            rc = snag_term_append_safe_column(&clean, text + at, n, column);
            if (!rc)
                rc = render->sink.text(render->sink.opaque, (const char *)clean.data, clean.len,
                    render->sink.style[fd == STDERR_FILENO], render_origin(render, text + at), n);
            if (text[at] == '\n')
                column = 0u;
            else
                column += snag_term_text_width((const char *)clean.data, clean.len);
            at += n;
        }
    }
    snag_buf_free(&clean);
    return rc;
}

static int
write_literal(struct snag_render *render, int fd, const char *s)
{
    if (!render->sink.text || strncmp(s, "\033[", 2u))
        return render_write(render, fd, s, strlen(s), false);
    /* Only renderer-owned style sequences enter here. Model text always goes
     * through render_write's inert-text path; the sink receives no escapes. */
    unsigned int *style = &render->sink.style[fd == STDERR_FILENO];
    const char *at = s + 2u;
    do {
        unsigned int value = 0u;
        while (*at >= '0' && *at <= '9') value = value * 10u + (unsigned int)(*at++ - '0');
        if (!value)
            *style = 0u;
        else if (value == 1u)
            *style |= SNAG_RENDER_BOLD;
        else if (value == 2u)
            *style |= SNAG_RENDER_DIM;
        else if (value == 3u)
            *style |= SNAG_RENDER_ITALIC;
        else if (value == 4u)
            *style |= SNAG_RENDER_UNDERLINE;
        else if (value == 7u)
            *style |= SNAG_RENDER_REVERSE;
        else if (value >= 30u && value <= 37u)
            *style = (*style & ~240u) | ((value - 29u) << 4u);
        else if (value >= 40u && value <= 47u)
            *style = (*style & ~7680u) | ((value - 39u) << 9u);
        else
            return snag_errno(EINVAL);
    } while (*at == ';' && *++at);
    return *at == 'm' && !at[1] ? 0 : snag_errno(EINVAL);
}

static int
output_begin(struct snag_render *render)
{
    return render->term && !render->suspended ? snag_term_output_begin(render->term) : 0;
}

static int
output_end(struct snag_render *render)
{
    return render->term && !render->suspended ? snag_term_output_end(render->term) : 0;
}

static bool
color_enabled(const struct snag_render *render, int fd)
{
    return fd == STDOUT_FILENO ? render->color_stdout : render->color_stderr;
}

/* Physical terminal boundaries, shared by prose and intervening output. */
static unsigned int
trailing_newlines(unsigned int prior, const char *text, size_t len)
{
    size_t n = 0u;
    while (n < len && n < 2u && text[len - n - 1u] == '\n') ++n;
    unsigned int total = (unsigned int)n + (n == len ? prior : 0u);
    return total < 2u ? total : 2u;
}

/* Classes share a single physical separator. Blank-only writes can satisfy a
   request without changing the preceding visible class. */
static int
boundary_before(struct snag_render *render, int fd, unsigned int kind, const char *text, size_t len)
{
    if (!(fd == STDOUT_FILENO ? render->stdout_terminal : render->stderr_terminal) ||
        render->markdown_measuring)
        return 0;
    size_t i = 0u;
    while (i < len && text[i] == '\n') ++i;
    if (i == len) return 0;
    bool gap = (render->boundary && render->boundary != kind) ||
               (!render->boundary && kind == BOUNDARY_BULLET);
    if (gap && render->trailing_newlines + i < 2u) {
        size_t count = 2u - render->trailing_newlines - i;
        if (render_write(render, fd, "\n\n", count, false) < 0 ||
            (render->term && snag_term_note_output(render->term, "\n\n", count, "") < 0))
            return -1;
        render->trailing_newlines += (unsigned int)count;
        if (render->public_item_open) render->public_column = 0u;
    }
    render->boundary = kind;
    return 0;
}

static int
write_role_chunk(struct snag_render *render, unsigned int boundary, int fd, const char *color,
    const char *text, size_t len, size_t colored_len, bool terminal_safe, bool persistent)
{
    bool colored = color_enabled(render, fd) && colored_len != 0u;
    int rc = -1;
    int saved_errno = 0;

    if (colored_len > len) return snag_errno(EINVAL);
    if (!len) return 0;
    if (output_begin(render) < 0) return -1;
    if (boundary_before(render, fd, boundary, text, len) < 0) goto out;
    if (colored && write_literal(render, fd, color) < 0) goto out;
    if (colored_len && render_write(render, fd, text, colored_len, terminal_safe) < 0) goto out;
    if (colored && write_literal(render, fd, COLOR_RESET) < 0) goto out;
    if (len > colored_len &&
        render_write(render, fd, text + colored_len, len - colored_len, terminal_safe) < 0)
        goto out;
    if (render->term &&
        ((fd == STDOUT_FILENO && render->stdout_terminal) ||
            (fd == STDERR_FILENO && render->stderr_terminal)) &&
        snag_term_note_output(render->term, text, len, colored && colored_len == len ? color : "") <
            0)
        goto out;
    if ((fd == STDOUT_FILENO && render->stdout_terminal) ||
        (fd == STDERR_FILENO && render->stderr_terminal))
        render->trailing_newlines = trailing_newlines(render->trailing_newlines, text, len);
    rc = 0;
out:
    if (rc < 0) saved_errno = errno;
    if (colored && rc < 0) (void)write_literal(render, fd, COLOR_RESET);
    if (output_end(render) < 0 && rc == 0) rc = -1;
    if (rc == 0 && persistent) render->previous_public_item = false;
    if (saved_errno) errno = saved_errno;
    return rc;
}

static int view_block(struct snag_render *, unsigned int, enum snag_render_view, int, const char *,
    const char *, size_t, size_t, bool, bool);

static int
write_role_block(struct snag_render *render, unsigned int boundary, int fd, const char *color,
    const char *text, size_t len, size_t colored_len, bool terminal_safe, bool persistent)
{
    if (render->suspended)
        return view_block(render, boundary, render->view, fd, color, text, len, colored_len,
            terminal_safe, persistent);
    bool deferred = render->term && render->term->defer_redraw;
    bool prose = len && boundary == BOUNDARY_CONTENT && render->public_item_open &&
                 render->markdown_rendering && render->markdown_prose_bullets &&
                 render->markdown_state.prose;
    int rc = 0;

    if (len && render->public_item_open && render->wrap_pending.len &&
        (flush_wrap_pending(render) < 0 || close_public_output(render) < 0))
        return -1;
    if (prose) {
        if (markdown_gap(render) < 0 || close_public_output(render) < 0) return -1;
    }

    if (!len)
        return write_role_chunk(
            render, boundary, fd, color, text, len, colored_len, terminal_safe, persistent);
    while (len) {
        size_t amount = text_slice(text, len);
        size_t colored = colored_len < amount ? colored_len : amount;
        if (render->term) render->term->defer_redraw = deferred || len > amount;
        if (write_role_chunk(render, boundary, fd, color, text, amount, colored, terminal_safe,
                persistent) < 0) {
            rc = -1;
            break;
        }
        text += amount;
        len -= amount;
        colored_len -= colored;
        if (len && render_checkpoint(render) < 0) {
            rc = -1;
            break;
        }
    }
    if (prose && rc == 0 && (markdown_gap(render) < 0 || close_public_output(render) < 0)) rc = -1;
    if (render->term) render->term->defer_redraw = deferred;
    return rc;
}

static void
free_record(struct snag_render_record *record)
{
    if (!record) return;
    snag_buf_free(&record->text);
    snag_buf_free(&record->origins);
    snag_buf_free(&record->source_data);
    snag_buf_free(&record->response_data);
    snag_buf_free(&record->cite.pending);
    free(record->irc);
    free(record->label);
    free(record);
}

/* One dim marker for display content cut or omitted by the current level. */
static int
write_omitted(struct snag_render *render)
{
    static const char marker[] = "[…]\n";
    return write_role_block(render, BOUNDARY_CONTENT, STDERR_FILENO, COLOR_META, marker,
        sizeof(marker) - 1u, sizeof(marker) - 1u, render->stderr_terminal, true);
}

static int
write_optional_block(struct snag_render *render, enum snag_presentation kind, const char *color,
    const char *text, size_t len, size_t colored_len)
{
    bool ended_lf = true;
    bool wrote = false;
    int rc = -1;

    if (render->suspended)
        return snag_render_enabled(render, kind)
                   ? view_block(render, BOUNDARY_CONTENT, render->view, STDERR_FILENO, color, text,
                         len, colored_len, render->stderr_terminal, true)
                   : 0;
    /* A block parks and repaints the composer once, not once per slice. */
    if (output_begin(render) < 0) return -1;
    while (len) {
        if (render_checkpoint(render) < 0) goto out;
        if (!snag_render_enabled(render, kind)) {
            if (!ended_lf && write_literal(render, STDERR_FILENO, "\n") < 0) goto out;
            /* Mark a mid-block downgrade only when something was shown. */
            rc = wrote ? write_omitted(render) : 0;
            goto out;
        }
        size_t amount = text_slice(text, len);
        size_t colored = colored_len < amount ? colored_len : amount;
        if (write_role_chunk(render, BOUNDARY_CONTENT, STDERR_FILENO, color, text, amount, colored,
                render->stderr_terminal, true) < 0)
            goto out;
        wrote = true;
        ended_lf = text[amount - 1u] == '\n';
        text += amount;
        len -= amount;
        colored_len -= colored;
    }
    rc = 0;
out:
    if (output_end(render) < 0) rc = -1;
    return rc;
}

static void
queue_record(
    struct snag_render *render, enum snag_render_view view, struct snag_render_record *record)
{
    if (render->view_tail[view])
        render->view_tail[view]->next = record;
    else
        render->view_head[view] = record;
    render->view_tail[view] = record;
}

static struct render_room_queue *
room_queue(struct snag_render *render, const char *endpoint, const char *room,
    const char *conversation, bool create)
{
    struct render_room_queue *queue = render->chat_rooms;

    endpoint = endpoint ? endpoint : "";
    room = room ? room : "";
    conversation = conversation ? conversation : "";
    for (; queue; queue = queue->next)
        if (!strcmp(queue->endpoint, endpoint) && !strcmp(queue->room, room) &&
            !strcmp(queue->conversation, conversation))
            return queue;
    if (!create) return NULL;
    queue = calloc(1u, sizeof(*queue));
    if (!queue || !snag_strcpy(queue->endpoint, sizeof(queue->endpoint), endpoint) ||
        !snag_strcpy(queue->room, sizeof(queue->room), room) ||
        !snag_strcpy(queue->conversation, sizeof(queue->conversation), conversation)) {
        free(queue);
        return NULL;
    }
    queue->next = render->chat_rooms;
    render->chat_rooms = queue;
    return queue;
}

static void
append_room_record(struct render_room_queue *queue, struct snag_render_record *record)
{
    if (queue->tail)
        queue->tail->next = record;
    else
        queue->head = record;
    queue->tail = record;
}

static int
select_room_queue(
    struct snag_render *render, const char *endpoint, const char *room, const char *conversation)
{
    struct render_room_queue *previous = room_queue(
        render, render->chat_endpoint, render->chat_room, render->chat_conversation, true);
    struct render_room_queue *next;

    if (!previous) return -1;
    if (previous->tail)
        previous->tail->next = render->view_head[SNAG_RENDER_CHAT];
    else
        previous->head = render->view_head[SNAG_RENDER_CHAT];
    if (render->view_tail[SNAG_RENDER_CHAT]) previous->tail = render->view_tail[SNAG_RENDER_CHAT];
    render->view_head[SNAG_RENDER_CHAT] = render->view_tail[SNAG_RENDER_CHAT] = NULL;

    next = room_queue(render, endpoint, room, conversation, true);
    if (!next) return -1;
    render->view_head[SNAG_RENDER_CHAT] = next->head;
    render->view_tail[SNAG_RENDER_CHAT] = next->tail;
    next->head = next->tail = NULL;
    if (!snag_strcpy(
            render->chat_endpoint, sizeof(render->chat_endpoint), endpoint ? endpoint : "") ||
        !snag_strcpy(render->chat_room, sizeof(render->chat_room), room ? room : "") ||
        !snag_strcpy(render->chat_conversation, sizeof(render->chat_conversation),
            conversation ? conversation : ""))
        return -1;
    return 0;
}

static int
queue_chat_record(struct snag_render *render, struct snag_render_record *record,
    const char *endpoint, const char *room, const char *conversation)
{
    bool unscoped = !room[0] && !conversation[0];
    if (!strcmp(render->chat_conversation, conversation) &&
        ((unscoped && !render->chat_endpoint[0] && !render->chat_room[0]) ||
            (!strcmp(render->chat_endpoint, endpoint) && !strcmp(render->chat_room, room)))) {
        queue_record(render, SNAG_RENDER_CHAT, record);
        return 0;
    }
    struct render_room_queue *queue = room_queue(render, endpoint, room, conversation, true);
    if (!queue) return -1;
    append_room_record(queue, record);
    return 0;
}

static void
pop_record(struct snag_render *render, enum snag_render_view view)
{
    struct snag_render_record *record = render->view_head[view];

    if (!record) return;
    render->view_head[view] = record->next;
    if (!render->view_head[view]) render->view_tail[view] = NULL;
    if (render->rollout_open == record) render->rollout_open = NULL;
    free_record(record);
}

static int
view_block(struct snag_render *render, unsigned int boundary, enum snag_render_view view, int fd,
    const char *color, const char *text, size_t len, size_t colored_len, bool terminal_safe,
    bool persistent)
{
    struct snag_render_record *record;

    if (!render->suspended && render->view == view && !render->view_head[view])
        return write_role_block(
            render, boundary, fd, color, text, len, colored_len, terminal_safe, persistent);
    record = calloc(1u, sizeof(*record));
    if (!record) return -1;
    record->kind = SNAG_RENDER_RECORD_BLOCK;
    record->fd = fd;
    record->boundary = boundary;
    record->color = color;
    record->colored_len = colored_len;
    record->terminal_safe = terminal_safe;
    record->persistent = persistent;
    snag_buf_init(&record->text, len);
    if (snag_buf_append(&record->text, text, len) < 0) {
        free_record(record);
        return -1;
    }
    queue_record(render, view, record);
    return 0;
}

int
snag_render_notice(struct snag_render *render, const char *label, const char *notice)
{
    struct snag_buf line;
    snag_buf_init(&line, strlen(label) + strlen(notice) + sizeof("• \n"));
    int rc = *label ? snag_buf_printf(&line, "• %s%s\n", label, notice) :
        snag_buf_printf(&line, "• %s\n", notice);
    if (rc == 0)
        rc = view_block(render, BOUNDARY_BULLET, SNAG_RENDER_ROLLOUT, STDERR_FILENO,
            COLOR_LIFECYCLE, (char *)line.data, line.len, line.len, render->stderr_terminal, true);
    snag_buf_free(&line);
    return rc;
}

static int
render_bullet(struct snag_render *render, const char *notice)
{
    return snag_render_notice(render, "", notice);
}

static size_t
first_line_len(const char *text, size_t len)
{
    const char *newline = memchr(text, '\n', len);

    return newline ? (size_t)(newline - text) + 1u : len;
}

static int
write_block(struct snag_render *render, int fd, const char *text, size_t len, bool terminal_safe,
    bool persistent)
{
    return write_role_block(
        render, BOUNDARY_CONTENT, fd, "", text, len, 0u, terminal_safe, persistent);
}

static json_t *
native_source_event(int fd, struct snag_render_source source)
{
    const char *type = NULL;
    json_t *data = NULL;
    if (!source.native_sequence || source.native_sequence >= source.native_boundary.next_seq) {
        errno = EINVAL;
        return NULL;
    }
    if (snag_binary_checkpoint_projection_read(
            fd, &source.native_boundary, NULL, source.native_sequence, &type, &data) < 0)
        return NULL;
    json_t *event = json_pack("{s:s,s:O}", "type", type, "data", data);
    json_decref(data);
    return event;
}

static int
backfill_load(struct render_backfill *backfill, struct render_backfill_job *job)
{
    struct snag_render *render = backfill->render;

    if (job->source.native_sequence) {
        json_t *event = native_source_event(render->history_fd, job->source);
        if (!event) return -1;
        snag_buf_init(&job->data, SIZE_MAX);
        int rc = snag_json_diagnostic(event, &job->data);
        json_decref(event);
        return rc;
    }
    if (render->history_fd < 0 || job->source.offset < 0 || !job->source.len ||
        job->source.len > SNAG_MAX_EVENT_LINE)
        return snag_errno(EINVAL);
    snag_buf_init(&job->data, job->source.len);
    if (snag_buf_reserve(&job->data, job->source.len) < 0) return -1;
    while (job->data.len < job->source.len) {
        size_t want = job->source.len - job->data.len;
        if (want > 8192u) want = 8192u;
        ssize_t n = snag_pread(render->history_fd, job->data.data + job->data.len, want,
            job->source.offset + (int64_t)job->data.len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? -1 : snag_errno(EPROTO);
        job->data.len += (size_t)n;
    }
    return 0;
}

static void *
backfill_main(void *opaque)
{
    struct render_backfill *backfill = opaque;

    for (;;) {
        struct render_backfill_job *job;
        pthread_mutex_lock(&backfill->mutex);
        while (!backfill->pending_head && !backfill->stopping)
            pthread_cond_wait(&backfill->changed, &backfill->mutex);
        if (backfill->stopping) {
            pthread_mutex_unlock(&backfill->mutex);
            break;
        }
        job = backfill->pending_head;
        backfill->pending_head = job->next;
        if (!backfill->pending_head) backfill->pending_tail = NULL;
        job->next = NULL;
        pthread_mutex_unlock(&backfill->mutex);

        if (backfill_load(backfill, job) < 0) job->error = errno ? errno : EIO;

        pthread_mutex_lock(&backfill->mutex);
        if (backfill->done_tail)
            backfill->done_tail->next = job;
        else
            backfill->done_head = job;
        backfill->done_tail = job;
        pthread_mutex_unlock(&backfill->mutex);
        snag_wakeup_send(backfill->notify);
    }
    return NULL;
}

int
snag_render_backfill_start(struct snag_render *render, snag_wake_fd notify)
{
    struct render_backfill *backfill;
    int rc;

    if (!render || render->backfill) return snag_errno(EINVAL);
    backfill = calloc(1u, sizeof(*backfill));
    if (!backfill) return -1;
    backfill->render = render;
    backfill->notify = notify;
    rc = pthread_mutex_init(&backfill->mutex, NULL);
    if (rc) {
        free(backfill);
        return snag_errno(rc);
    }
    rc = pthread_cond_init(&backfill->changed, NULL);
    if (rc) {
        pthread_mutex_destroy(&backfill->mutex);
        free(backfill);
        return snag_errno(rc);
    }
    rc = pthread_create(&backfill->thread, NULL, backfill_main, backfill);
    if (rc) {
        pthread_cond_destroy(&backfill->changed);
        pthread_mutex_destroy(&backfill->mutex);
        free(backfill);
        return snag_errno(rc);
    }
    backfill->started = true;
    render->backfill = backfill;
    return 0;
}

static void
backfill_stop(struct snag_render *render)
{
    struct render_backfill *backfill = render ? render->backfill : NULL;
    struct render_backfill_job *job;

    if (!backfill) return;
    pthread_mutex_lock(&backfill->mutex);
    backfill->stopping = true;
    pthread_cond_broadcast(&backfill->changed);
    pthread_mutex_unlock(&backfill->mutex);
    if (backfill->started) (void)pthread_join(backfill->thread, NULL);
    while ((job = backfill->pending_head)) {
        backfill->pending_head = job->next;
        snag_buf_free(&job->data);
        free(job);
    }
    while ((job = backfill->done_head)) {
        backfill->done_head = job->next;
        snag_buf_free(&job->data);
        free(job);
    }
    pthread_cond_destroy(&backfill->changed);
    pthread_mutex_destroy(&backfill->mutex);
    free(backfill);
    render->backfill = NULL;
}

int
snag_render_backfill_collect(struct snag_render *render)
{
    struct render_backfill *backfill = render ? render->backfill : NULL;
    struct render_backfill_job *jobs;

    if (!backfill) return 0;
    pthread_mutex_lock(&backfill->mutex);
    jobs = backfill->done_head;
    backfill->done_head = backfill->done_tail = NULL;
    pthread_mutex_unlock(&backfill->mutex);
    while (jobs) {
        struct render_backfill_job *job = jobs;
        struct snag_buf *data =
            job->response ? &job->record->response_data : &job->record->source_data;
        unsigned char *state =
            job->response ? &job->record->response_state : &job->record->source_state;
        int *error = job->response ? &job->record->response_error : &job->record->source_error;
        jobs = job->next;
        if (job->error) {
            *state = BACKFILL_FAILED;
            *error = job->error;
            snag_buf_free(&job->data);
        } else {
            snag_buf_free(data);
            *data = job->data;
            memset(&job->data, 0, sizeof(job->data));
            *state = BACKFILL_READY;
        }
        pthread_mutex_lock(&backfill->mutex);
        --backfill->count;
        pthread_mutex_unlock(&backfill->mutex);
        free(job);
    }
    return 0;
}

static int
backfill_queue(struct snag_render *render, struct snag_render_record *record, bool response)
{
    struct render_backfill *backfill = render->backfill;
    struct render_backfill_job *job;
    struct snag_render_source source = response ? record->response : record->source;
    unsigned char *state = response ? &record->response_state : &record->source_state;

    if (!backfill) return 0;
    job = calloc(1u, sizeof(*job));
    if (!job) return -1;
    job->record = record;
    job->source = source;
    job->response = response;
    pthread_mutex_lock(&backfill->mutex);
    if (backfill->stopping || backfill->count == SNAG_RENDER_BACKFILL_MAX) {
        pthread_mutex_unlock(&backfill->mutex);
        free(job);
        return snag_errno(EAGAIN);
    }
    if (backfill->pending_tail)
        backfill->pending_tail->next = job;
    else
        backfill->pending_head = job;
    backfill->pending_tail = job;
    ++backfill->count;
    *state = BACKFILL_QUEUED;
    pthread_cond_signal(&backfill->changed);
    pthread_mutex_unlock(&backfill->mutex);
    return 1;
}

void
snag_render_init(struct snag_render *render, unsigned int verbosity)
{
    memset(render, 0, sizeof(*render));
    render->verbosity = verbosity;
    render->history_fd = -1;
    render->markdown = true;
    render->markdown_prose_bullets = true;
    render->view = SNAG_RENDER_ROLLOUT;
    render->public_fd = -1;
    render->trailing_newlines = 1u;
    render->stdout_terminal = snag_isatty(STDOUT_FILENO) == 1;
    render->stderr_terminal = snag_isatty(STDERR_FILENO) == 1;
}

void
snag_render_free(struct snag_render *render)
{
    if (!render) return;
    backfill_stop(render);
    if (render->public_item_open) (void)snag_render_public_abort(render);
    for (unsigned int view = 0u; view < SNAG_RENDER_VIEW_COUNT; ++view)
        while (render->view_head[view]) pop_record(render, (enum snag_render_view)view);
    while (render->chat_rooms) {
        struct render_room_queue *queue = render->chat_rooms;
        render->chat_rooms = queue->next;
        while (queue->head) {
            struct snag_render_record *record = queue->head;
            queue->head = record->next;
            free_record(record);
        }
        free(queue);
    }
    render->rollout_open = NULL;
    snag_buf_free(&render->cite.pending);
    if (render->history_fd >= 0) (void)close(render->history_fd);
    render->history_fd = -1;
}

void
snag_render_set_markdown(struct snag_render *render, bool enabled)
{
    render->markdown = enabled;
}

void
snag_render_set_color(struct snag_render *render, enum snag_color_mode mode)
{
    const char *term = getenv("TERM");
    bool disabled = mode == SNAG_COLOR_NEVER ||
                    (mode == SNAG_COLOR_AUTO &&
                        (getenv("NO_COLOR") != NULL || !term || strcmp(term, "dumb") == 0));

    render->color_stdout = !disabled && (mode == SNAG_COLOR_ALWAYS || render->stdout_terminal);
    render->color_stderr = !disabled && (mode == SNAG_COLOR_ALWAYS || render->stderr_terminal);
    if (render->term) snag_term_set_color(render->term, render->color_stderr);
}

void
snag_render_attach_term(struct snag_render *render, struct snag_term *term)
{
    render->term = term;
    snag_term_set_color(term, render->color_stderr);
}

/* Banner input is bounded by its existing owner. Wrap only terminal output;
 * redirected diagnostics retain their exact bytes. No model-stream state is used. */
static int
write_banner(struct snag_render *render, unsigned int boundary, const char *color, const char *text,
    size_t len, size_t colored_len)
{
    if (!render->stderr_terminal)
        return write_role_block(
            render, boundary, STDERR_FILENO, color, text, len, colored_len, false, true);
    struct snag_buf out = {.max = len <= (SIZE_MAX - 64u) / 16u ? len * 16u + 64u : SIZE_MAX};
    unsigned int columns = render_columns(render);
    int rc = snag_term_append_wrapped(&out, text, colored_len, columns);
    size_t colored = out.len;
    if (rc == 0)
        rc = snag_term_append_wrapped(&out, text + colored_len, len - colored_len, columns);
    if (rc == 0)
        rc = write_role_block(render, boundary, STDERR_FILENO, color, (char *)out.data, out.len,
            colored, false, true);
    snag_buf_free(&out);
    return rc;
}

int
snag_render_orientation(struct snag_render *render, const char *cwd, const char *id, uint64_t turns,
    size_t queued, bool resumed, bool queue_armed)
{
    int rc;

    struct snag_buf line = {.max = 32768u};
    if (resumed) {
        rc = snag_buf_printf(&line,
            SNAJPAGENT_IDENTITY " · resumed · %s · session id %.8s "
                                "· %llu turns · %zu queued%s\n",
            cwd, id, (unsigned long long)turns, queued,
            queued ? (queue_armed ? " armed" : " paused") : "");
    } else {
        rc = snag_buf_printf(&line, SNAJPAGENT_IDENTITY " · %s · session id %.8s\n", cwd, id);
    }
    if (rc == 0)
        rc = write_banner(
            render, BOUNDARY_CONTENT, COLOR_AGENT, (char *)line.data, line.len, line.len);
    snag_buf_free(&line);
    return rc;
}

static int
render_banner(struct snag_render *render, const char *text)
{
    return write_banner(render, BOUNDARY_CONTENT, COLOR_HOST, text, strlen(text), strlen(text));
}

static int
pause_rollout(struct snag_render *render)
{
    struct snag_render_record *open = render->rollout_open;
    if (open && open->physical_open) {
        if (snag_render_public_end(render) < 0) return -1;
        open->physical_open = false;
    }
    return 0;
}

int
snag_render_suspend(struct snag_render *render, bool suspended)
{
    if (suspended && !render->suspended && pause_rollout(render) < 0) return -1;
    render->suspended = suspended;
    return 0;
}

int
snag_render_rebind(struct snag_render *render)
{
    if (pause_rollout(render) < 0) return -1;
    if (render->public_item_open && snag_render_public_end(render) < 0) return -1;
    render->trailing_newlines = 1u;
    render->boundary = BOUNDARY_NONE;
    render->previous_public_item = false;
    render->previous_public_markdown = false;
    render->stdout_item_seen = false;
    render->stdout_item_ended_lf = true;
    if (render->term) snag_term_rebind(render->term);
    return 0;
}

static int
render_history_turn(struct snag_render *render, const struct snag_history_turn *turn)
{
    const char *user = turn->user, *assistant = turn->assistant;
    int rc = 0;

    struct snag_buf line = {.max = 4u * 1024u * 1024u};
    const char *label = turn->timer ? "timer: " : "user: ";
    if (turn->partial &&
        render_banner(render, "── earlier input outside restored history window ──\n") < 0)
        return -1;
    if (user &&
        (snag_buf_append(&line, label, strlen(label)) < 0 ||
            snag_buf_append(&line, user, strlen(user)) < 0 || snag_buf_putc(&line, '\n') < 0))
        rc = -1;
    else if (line.len)
        rc = write_block(
            render, STDERR_FILENO, (char *)line.data, line.len, render->stderr_terminal, true);
    if (rc == 0 && assistant) {
        if (snag_render_public_begin(render, STDERR_FILENO, "assistant: ") < 0) {
            rc = -1;
        } else if (snag_render_public(render, assistant, strlen(assistant), NULL) < 0) {
            int saved_errno = errno;
            (void)snag_render_public_abort(render);
            errno = saved_errno;
            rc = -1;
        } else {
            rc = snag_render_public_end(render);
        }
    }
    snag_buf_free(&line);
    return rc;
}

int
snag_render_history(struct snag_render *render, const struct snag_history_turn *turn,
    uint64_t shown, uint64_t completed, uint64_t total)
{
    if (pause_rollout(render) < 0) return -1;
    if (turn) {
        if (turn->inherited &&
            render_banner(render, "── inherited exchange ──\n") < 0)
            return -1;
        if (!turn->inherited && shown == 1u && !turn->continuation) {
            char header[128];
            (void)snprintf(header, sizeof(header), "── history: %llu total turns ──\n",
                (unsigned long long)total);
            if (render_banner(render, header) < 0) return -1;
        }
        if (turn->status && strcmp(turn->status, "completed")) {
            char state[96];
            (void)snprintf(state, sizeof(state), "── %s turn ──\n", turn->status);
            if (render_banner(render, state) < 0) return -1;
        }
        return render_history_turn(render, turn);
    }
    char footer[160];
    (void)snprintf(footer, sizeof(footer),
        "── history: %llu shown · %llu completed among shown · %llu total ──\n",
        (unsigned long long)shown, (unsigned long long)completed, (unsigned long long)total);
    return render_banner(render, footer);
}

int
snag_render_submitted(struct snag_render *render, const char *label, const char *text)
{
    bool terminal = render->stderr_terminal;
    size_t len = strlen(text);
    int rc = 0;

    if (render->term && snag_term_consume_echoed_submission(render->term, label)) {
        render->trailing_newlines = 1u;
    } else {
        struct snag_buf line = {.max = SNAG_MAX_DIRECT_PROMPT * 8u + 64u};
        if (terminal)
            while (len && text[len - 1u] == '\n') --len;
        if (rc == 0) rc = snag_buf_append(&line, label, strlen(label));
        if (rc == 0) rc = snag_buf_append(&line, text, len);
        if (rc == 0) rc = snag_buf_putc(&line, '\n');
        if (rc == 0 && output_begin(render) < 0)
            rc = -1;
        else if (rc == 0) {
            struct snag_render_origin previous = render->origin;
            render->origin = (struct snag_render_origin){
                line.data + strlen(label), len, render_origin(render, text), NULL};
            rc = write_role_block(render, BOUNDARY_PROMPT, STDERR_FILENO, COLOR_AGENT,
                (char *)line.data, line.len, line.len - len - 1u, terminal, true);
            render->origin = previous;
            if (terminal && render->term) render->term->output_gap = 1u;
            if (output_end(render) < 0) rc = -1;
        }
        snag_buf_free(&line);
    }
    if (rc == 0 && terminal) {
        render->boundary = BOUNDARY_PROMPT;
        render->previous_public_item = false;
        if (render->term) render->term->output_gap = 1u;
        if (render->public_item_open) {
            render->public_item_ended_lf = true;
            render->public_column = 0u;
        }
    }
    return rc;
}

int
snag_render_input_submitted(struct snag_render *render, const char *label, const char *text)
{
    return snag_render_submitted(render, label, text);
}

int
snag_render_before_prompt(struct snag_render *render)
{
    static const char newlines[] = "\n\n";
    size_t count;

    if (!render->previous_public_item) return 0;
    if (!render->stderr_terminal) {
        render->previous_public_item = false;
        return 0;
    }
    count = render->trailing_newlines < 2u ? 2u - render->trailing_newlines : 0u;
    if (count && write_block(render, STDERR_FILENO, newlines, count, false, true) < 0) return -1;
    render->previous_public_item = false;
    return 0;
}

static int public_write(
    struct snag_render *render, const char *text, size_t len, unsigned char style);
static int markdown_finish(struct snag_render *render);
static int markdown_abort(struct snag_render *render);
static int markdown_write(struct snag_render *render, const unsigned char *text, size_t len);
static int markdown_table_finish(struct snag_render *render);
static bool public_terminal(const struct snag_render *render);

enum markdown_style {
    MD_HEADING = 1u,
    MD_QUOTE = 2u,
    MD_STRONG = 4u,
    MD_EMPHASIS = 8u,
    MD_STRIKE = 16u,
    MD_CODE = 32u,
    MD_LINK = 64u
};

static unsigned char
markdown_style(const struct snag_render *render)
{
    const struct snag_markdown_state *md = &render->markdown_state;
    if (!render->markdown_rendering || !color_enabled(render, render->public_fd)) return 0u;
    return (md->heading ? MD_HEADING : 0u) | (md->quote ? MD_QUOTE : 0u) |
           ((md->strong || md->table_header) ? MD_STRONG : 0u) | (md->emphasis ? MD_EMPHASIS : 0u) |
           (md->strike ? MD_STRIKE : 0u) | ((md->inline_code || md->fence) ? MD_CODE : 0u) |
           (md->link_url ? MD_LINK : 0u);
}

static int
markdown_clear_style(struct snag_render *render)
{
    if (!render->public_style[0]) return 0;
    render->public_style[0] = '\0';
    return write_literal(render, render->public_fd, COLOR_RESET);
}

static int
markdown_paint_style(struct snag_render *render, unsigned char style)
{
    char sequence[64];
    size_t len = 3u;

    if (!style) return markdown_clear_style(render);
    memcpy(sequence, "\033[0", 3u);
#define ADD_STYLE(value)                                                                           \
    do {                                                                                           \
        size_t amount = strlen(value);                                                             \
        if (len > sizeof(sequence) - amount - 1u) {                                                \
            errno = EOVERFLOW;                                                                     \
            return -1;                                                                             \
        }                                                                                          \
        memcpy(sequence + len, value, amount);                                                     \
        len += amount;                                                                             \
    } while (0)
    if (style & MD_HEADING) ADD_STYLE(";1;36");
    if (style & MD_QUOTE) ADD_STYLE(";34");
    if ((style & MD_STRONG) && !(style & MD_HEADING)) ADD_STYLE(";1");
    if (style & MD_EMPHASIS) ADD_STYLE(";3");
    if (style & MD_STRIKE) ADD_STYLE(";2");
    if (style & MD_CODE) ADD_STYLE(";33");
    if (style & MD_LINK) ADD_STYLE(";4;34");
#undef ADD_STYLE
    sequence[len++] = 'm';
    sequence[len] = '\0';
    if (strcmp(render->public_style, sequence) == 0) return 0;
    memcpy(render->public_style, sequence, len + 1u);
    return write_literal(render, render->public_fd, sequence);
}

int
snag_render_public_begin(struct snag_render *render, int fd, const char *label)
{
    size_t label_len = label ? strlen(label) : 0u;
    bool terminal;

    if (render->public_item_open || render->utf8_pending_len || render->wrap_pending.data)
        return snag_errno(EBUSY);
    if (fd != STDOUT_FILENO && fd != STDERR_FILENO) return snag_errno(EINVAL);
    terminal = fd == STDOUT_FILENO ? render->stdout_terminal : render->stderr_terminal;
    if (render->markdown && terminal && render->previous_public_item &&
        render->previous_public_markdown && render->previous_public_fd == fd &&
        render->trailing_newlines < 2u) {
        static const char newlines[] = "\n\n";
        size_t count = 2u - render->trailing_newlines;

        if (write_block(render, fd, newlines, count, false, true) < 0) return -1;
    }
    render->previous_public_item = false;
    if (fd == STDOUT_FILENO && render->stdout_item_seen && !render->stdout_item_ended_lf &&
        !render->stdout_terminal && write_literal(render, STDOUT_FILENO, "\n") < 0)
        return -1;
    snag_buf_init(&render->wrap_pending, SNAG_MAX_PUBLIC_ITEM);
    snag_buf_init(&render->wrap_styles, SNAG_MAX_PUBLIC_ITEM);
    snag_buf_init(&render->wrap_origins, SNAG_MAX_PUBLIC_ITEM * sizeof(uint64_t));
    render->public_fd = fd;
    render->public_item_open = true;
    render->public_item_bytes = label_len != 0u;
    render->public_item_ended_lf = label_len && label[label_len - 1u] == '\n';
    render->public_column = label_len ? snag_term_text_width(label, label_len) : 0u;
    render->wrap_has_word = false;
    render->wrap_continuation = false;
    render->wrap_width = 0u;
    memset(&render->markdown_state, 0, sizeof(render->markdown_state));
    snag_buf_init(&render->markdown_state.table, SNAG_MAX_PUBLIC_ITEM);
    if (render->public_column == SIZE_MAX) goto fail;
    if (label_len) {
        bool colored = color_enabled(render, fd);
        const char *color = COLOR_AGENT;
        if (colored) {
            if (output_begin(render) < 0) goto fail;
            render->public_output_open = true;
            if (write_literal(render, fd, color) < 0) goto fail;
        }
        if (public_write(render, label, label_len, 0u) < 0) goto fail;
        if (colored && write_literal(render, fd, COLOR_RESET) < 0) goto fail;
        if (close_public_output(render) < 0) goto fail;
    }
    render->markdown_rendering = render->markdown && public_terminal(render);
    render->markdown_state.line_start = true;
    return 0;
fail: {
    int saved_errno = errno;
    if (color_enabled(render, fd)) (void)write_literal(render, fd, COLOR_RESET);
    if (render->public_output_open) (void)output_end(render);
    render->public_output_open = false;
    render->public_item_open = false;
    render->public_item_bytes = false;
    render->public_item_ended_lf = false;
    render->markdown_rendering = false;
    render->public_fd = -1;
    snag_buf_free(&render->markdown_state.table);
    snag_buf_free(&render->wrap_pending);
    snag_buf_free(&render->wrap_styles);
    snag_buf_free(&render->wrap_origins);
    errno = saved_errno;
    return -1;
}
}

static bool
public_terminal(const struct snag_render *render)
{
    return render->public_fd == STDOUT_FILENO ? render->stdout_terminal : render->stderr_terminal;
}

static int
public_write(struct snag_render *render, const char *text, size_t len, unsigned char style)
{
    bool terminal = public_terminal(render);

    if (!len) return 0;
    if (render->markdown_measuring) return 0;
    if (!color_enabled(render, render->public_fd)) style = 0u;
    if (!render->public_output_open) {
        if (output_begin(render) < 0) return -1;
        render->public_output_open = true;
    }
    if (markdown_paint_style(render, style) < 0) return -1;
    if (boundary_before(render, render->public_fd, BOUNDARY_CONTENT, text, len) < 0) return -1;
    if (render_write(render, render->public_fd, text, len, terminal) < 0) return -1;
    if (terminal && render->term &&
        snag_term_note_output(render->term, text, len, render->public_style) < 0)
        return -1;
    render->public_item_bytes = true;
    render->public_item_ended_lf = text[len - 1u] == '\n';
    if (terminal)
        render->trailing_newlines = trailing_newlines(render->trailing_newlines, text, len);
    return 0;
}

static int
close_public_output(struct snag_render *render)
{
    int rc = 0;
    int saved_errno = 0;

    if (!render->public_output_open) return 0;
    if (markdown_clear_style(render) < 0) {
        rc = -1;
        saved_errno = errno;
    }
    render->public_output_open = false;
    if (output_end(render) < 0 && rc == 0) rc = -1;
    if (saved_errno) errno = saved_errno;
    return rc;
}

/* Styles follow bytes, so Markdown delimiters are not wrap boundaries. */
static int
write_styled_span(
    struct snag_render *render, const char *text, const unsigned char *styles, size_t len)
{
    while (len) {
        unsigned char style = *styles;
        size_t n = 1u;
        /* Terminal-safe writes expand a tab from their span's start column. */
        if (*text != '\t')
            while (n < len && styles[n] == style && text[n] != '\t') ++n;
        if (public_write(render, text, n, style) < 0) return -1;
        text += n;
        styles += n;
        len -= n;
    }
    return 0;
}

static int
write_wrap_span(struct snag_render *render, const char *text, size_t len)
{
    size_t offset = (size_t)(text - (const char *)render->wrap_pending.data);
    struct snag_render_origin previous = render->origin;
    render->origin = (struct snag_render_origin){render->wrap_pending.data,
        render->wrap_pending.len, 0u, (const uint64_t *)render->wrap_origins.data};
    int rc = write_styled_span(render, text, render->wrap_styles.data + offset, len);
    render->origin = previous;
    return rc;
}

static int
flush_wrap_pending(struct snag_render *render)
{
    const char *text = (const char *)render->wrap_pending.data;
    size_t len = render->wrap_pending.len;
    size_t leading = 0u;
    size_t width;
    unsigned int columns;
    size_t indent =
        render->markdown_rendering && render->markdown_state.prose && render->markdown_prose_bullets
            ? 2u
            : 0u;

    if (!len) return 0;
    while (leading < len && (text[leading] == ' ' || text[leading] == '\t')) ++leading;
    width = snag_term_text_width(text, len);
    columns = render->markdown_measuring || render->sink.logical || render->markdown_state.fence
                  ? UINT_MAX
                  : render_columns(render);
    if (width == SIZE_MAX) return -1;
    if (columns >= 20u && render->public_column == columns && leading == len) {
        snag_buf_reset(&render->wrap_pending);
        snag_buf_reset(&render->wrap_styles);
        snag_buf_reset(&render->wrap_origins);
        render->wrap_width = 0u;
        render->wrap_has_word = false;
        render->wrap_continuation = false;
        return 0;
    }
    if (render->wrap_has_word && !render->wrap_continuation && columns >= 20u &&
        render->public_column > indent &&
        (width >= columns || render->public_column > columns - width)) {
        if (public_write(render, "\n", 1u, 0u) < 0) return -1;
        render->public_column = 0u;
        text += leading;
        len -= leading;
        if (render->markdown_rendering && render->markdown_state.prose &&
            render->markdown_prose_bullets) {
            if (public_write(render, "  ", 2u, 0u) < 0) return -1;
            render->public_column = 2u;
        }
        width = snag_term_text_width(text, len);
        if (width == SIZE_MAX) return -1;
    }
    /* Overlong words stream in bounded pieces. Include combining marks with
     * their base and materialize margin wraps with the same prose indentation. */
    if (columns >= 20u &&
        (render->public_column >= columns || width > columns - render->public_column)) {
        while (len) {
            size_t used = 0u, cells = 0u;
            size_t room = render->public_column < columns ? columns - render->public_column : 0u;
            while (used < len) {
                size_t n = snag_utf8_size((unsigned char)text[used]);
                size_t w = snag_term_text_width(text + used, n);
                if (w > room - cells) break;
                used += n;
                cells += w;
            }
            if (used && write_wrap_span(render, text, used) < 0) return -1;
            render->public_column += cells;
            text += used;
            len -= used;
            if (len) {
                if (public_write(render, "\n  ", 1u + indent, 0u) < 0) return -1;
                render->public_column = indent;
            }
        }
        width = 0u;
    } else if (write_wrap_span(render, text, len) < 0) {
        return -1;
    }
    if (render->public_column > SIZE_MAX - width) return snag_errno(EOVERFLOW);
    if (columns >= 20u) {
        size_t total = render->public_column + width;

        render->public_column = total > columns ? total % columns : total;
        if (total > columns && render->public_column == 0u) render->public_column = columns;
    } else {
        render->public_column += width;
    }
    snag_buf_reset(&render->wrap_pending);
    snag_buf_reset(&render->wrap_styles);
    snag_buf_reset(&render->wrap_origins);
    render->wrap_width = 0u;
    render->wrap_has_word = false;
    render->wrap_continuation = false;
    return 0;
}

static int
write_wrapped(struct snag_render *render, const unsigned char *text, size_t len)
{
    unsigned int columns = render->sink.logical || render->markdown_state.fence
                               ? UINT_MAX
                               : render_columns(render);
    size_t indent =
        render->markdown_rendering && render->markdown_state.prose && render->markdown_prose_bullets
            ? 2u
            : 0u;
    size_t limit = columns >= 20u ? columns - indent : 1024u;
    unsigned char style = markdown_style(render);

    if (render->markdown_measuring) {
        size_t width = snag_term_text_width((const char *)text, len);
        if (width == SIZE_MAX || render_origins_append(render, text, len) < 0 ||
            snag_buf_append(&render->wrap_pending, text, len) < 0 ||
            snag_buf_reserve(&render->wrap_styles, len) < 0 ||
            !snag_size_add(render->public_column, width, &render->public_column))
            return -1;
        if (len) memset(render->wrap_styles.data + render->wrap_styles.len, style, len);
        render->wrap_styles.len += len;
        return 0;
    }
    for (size_t i = 0u; i < len;) {
        size_t n = snag_utf8_size(text[i]);
        bool space = text[i] == ' ' || text[i] == '\t';

        if (!n || n > len - i) return snag_errno(EILSEQ);
        if (text[i] == '\n') {
            if (flush_wrap_pending(render) < 0 ||
                public_write(render, (const char *)text + i, 1u, 0u) < 0)
                return -1;
            render->public_column = 0u;
            render->wrap_continuation = false;
        } else {
            if (space) {
                if (flush_wrap_pending(render) < 0) return -1;
                render->wrap_continuation = false;
            }
            if (snag_buf_reserve(&render->wrap_pending, n) < 0 ||
                snag_buf_reserve(&render->wrap_styles, n) < 0)
                return -1;
            if (render_origins_append(render, text + i, n) < 0) return -1;
            memcpy(render->wrap_pending.data + render->wrap_pending.len, text + i, n);
            memset(render->wrap_styles.data + render->wrap_styles.len, style, n);
            render->wrap_pending.len += n;
            render->wrap_styles.len += n;
            render->wrap_has_word |= !space;
            size_t width = snag_term_text_width((const char *)text + i, n);
            if (width == SIZE_MAX ||
                (!space && !snag_size_add(render->wrap_width, width, &render->wrap_width)))
                return -1;
            /* A whole fitting word waits for its boundary, even across SSE and
             * style changes. Bound long words/combining sequences independently
             * of provider chunk size; never retain a paragraph. */
            if (render->wrap_width > limit || render->wrap_pending.len >= 4096u) {
                if (flush_wrap_pending(render) < 0) return -1;
                render->wrap_continuation = !space;
            }
        }
        i += n;
    }
    return 0;
}

static bool
markdown_word(const unsigned char *text, size_t len)
{
    return len != 1u || (text[0] >= '0' && text[0] <= '9') || (text[0] >= 'A' && text[0] <= 'Z') ||
           (text[0] >= 'a' && text[0] <= 'z') || text[0] == '_';
}

static int
markdown_text(struct snag_render *render, const void *text, size_t len)
{
    const unsigned char *bytes = text;
    size_t last;

    if (!len) return 0;
    if (write_wrapped(render, bytes, len) < 0) return -1;
    last = len - 1u;
    while (last && (bytes[last] & 0xc0u) == 0x80u) --last;
    render->markdown_state.previous_word = markdown_word(bytes + last, len - last);
    return 0;
}

static int
markdown_gap(struct snag_render *render)
{
    if (flush_wrap_pending(render) < 0) return -1;
    unsigned int count = 2u - render->trailing_newlines;
    return markdown_text(render, "\n\n", count);
}

/* Only semantic prose boundaries request a gap. Source newlines and every
   other renderer share the same count, so either side can supply it. */
static int
markdown_paragraph(struct snag_render *render, bool prose)
{
    struct snag_markdown_state *md = &render->markdown_state;
    if (md->prose == prose) return 0;
    if (flush_wrap_pending(render) < 0) return -1;
    md->prose = prose;
    md->line_continuation = false;
    if (!render->markdown_prose_bullets || render->markdown_measuring) return 0;
    return markdown_gap(render);
}

static int
markdown_repeat(struct snag_render *render, char value, size_t count)
{
    char text[16];

    memset(text, value, sizeof(text));
    while (count) {
        size_t amount = count < sizeof(text) ? count : sizeof(text);
        if (markdown_text(render, text, amount) < 0) return -1;
        count -= amount;
    }
    return 0;
}

static int
markdown_flush_delimiter(struct snag_render *render, bool next_word, bool at_end)
{
    struct snag_markdown_state *md = &render->markdown_state;
    char delimiter = md->delimiter;
    size_t count = md->delimiter_len;

    if (!count) return 0;
    md->delimiter = '\0';
    md->delimiter_len = 0u;
    if (md->inline_code && delimiter != '`') return markdown_repeat(render, delimiter, count);
    if (delimiter == '`') {
        if (!md->inline_code) {
            if (at_end) return markdown_repeat(render, delimiter, count);
            md->inline_code = true;
            md->code_ticks = (unsigned int)count;
        } else if (count == md->code_ticks) {
            md->inline_code = false;
            md->code_ticks = 0u;
        } else {
            return markdown_repeat(render, delimiter, count);
        }
        return 0;
    }
    if (delimiter == '~') {
        if (at_end && (!md->strike || !((count / 2u) & 1u)))
            return markdown_repeat(render, delimiter, count);
        if (count & 1u && markdown_repeat(render, '~', 1u) < 0) return -1;
        if ((count / 2u) & 1u) md->strike = !md->strike;
        return 0;
    }
    if (delimiter == '_' && md->delimiter_previous_word && next_word)
        return markdown_repeat(render, delimiter, count);
    if (at_end && (((count / 2u) & 1u && !md->strong) || (count & 1u && !md->emphasis)))
        return markdown_repeat(render, delimiter, count);
    if ((count / 2u) & 1u) md->strong = !md->strong;
    if (count & 1u) md->emphasis = !md->emphasis;
    return 0;
}

static bool
markdown_escapable(unsigned char value)
{
    return strchr("\\`*{}[]()#+-.!_>~|", (int)value) != NULL;
}

static int
markdown_inline(struct snag_render *render, const unsigned char *text, size_t len)
{
    struct snag_markdown_state *md = &render->markdown_state;
    size_t i = 0u;

    size_t checkpoint_at = 0u;
    while (i < len) {
        if (i >= checkpoint_at) {
            checkpoint_at = i + 1024u;
            if (render_checkpoint(render) < 0) return -1;
        }
        size_t n = snag_utf8_size(text[i]);
        bool word;

        if (!n || n > len - i) return snag_errno(EILSEQ);
        word = markdown_word(text + i, n);
        if (md->escape) {
            md->escape = false;
            if (!(n == 1u && markdown_escapable(text[i])) && markdown_text(render, "\\", 1u) < 0)
                return -1;
            if (markdown_text(render, text + i, n) < 0) return -1;
            i += n;
            continue;
        }
        if (md->link_after_label) {
            md->link_after_label = false;
            if (n == 1u && text[i] == '(') {
                if (markdown_text(render, " <", 2u) < 0) return -1;
                md->link_url = true;
                i += n;
                continue;
            }
        }
        if (md->link_url) {
            if (n == 1u && text[i] == ')') {
                md->link_url = false;
                if (markdown_text(render, ">", 1u) < 0) return -1;
            } else if (markdown_text(render, text + i, n) < 0) {
                return -1;
            }
            i += n;
            continue;
        }
        if (md->delimiter_len && !(n == 1u && text[i] == (unsigned char)md->delimiter) &&
            markdown_flush_delimiter(render, word, false) < 0)
            return -1;
        if (n == 1u && text[i] == '\\' && !md->inline_code) {
            md->escape = true;
            i += n;
            continue;
        }
        if (n == 1u && (text[i] == '`' || (!md->inline_code && (text[i] == '*' || text[i] == '_' ||
                                                                   text[i] == '~')))) {
            if (!md->delimiter_len) {
                md->delimiter = (char)text[i];
                md->delimiter_previous_word = md->previous_word;
            }
            ++md->delimiter_len;
            i += n;
            continue;
        }
        if (!md->inline_code && n == 1u && text[i] == ']') {
            if (markdown_text(render, text + i, n) < 0) return -1;
            md->link_after_label = true;
            i += n;
            continue;
        }
        {
            size_t start = i;
            do {
                i += n;
                if (i >= len || i - start >= 1024u) break;
                n = snag_utf8_size(text[i]);
                if (!n || n > len - i) break;
            } while (!(n == 1u && (text[i] == '\\' || text[i] == '`' || text[i] == ']' ||
                                      (!md->inline_code &&
                                          (text[i] == '*' || text[i] == '_' || text[i] == '~')))));
            if (markdown_text(render, text + start, i - start) < 0) return -1;
        }
    }
    return 0;
}

static void
markdown_table_trim(struct markdown_table_cell *cell)
{
    while (cell->len && (cell->text[0] == ' ' || cell->text[0] == '\t')) {
        ++cell->text;
        --cell->len;
    }
    while (cell->len && (cell->text[cell->len - 1u] == ' ' || cell->text[cell->len - 1u] == '\t'))
        --cell->len;
}

static bool
markdown_table_cells(const unsigned char *text, size_t len,
    struct markdown_table_cell cells[MARKDOWN_TABLE_COLUMNS], size_t *cell_count)
{
    size_t first = 0u;
    size_t start;
    size_t end = len;
    size_t count = 0u;
    unsigned int code_ticks = 0u;
    bool escape = false;

    while (first < len && first < 3u && text[first] == ' ') ++first;
    if (first >= len || text[first] != '|') return false;
    while (end > first && (text[end - 1u] == ' ' || text[end - 1u] == '\t')) --end;
    start = first + 1u;
    for (size_t i = start; i < end;) {
        if (escape) {
            escape = false;
            ++i;
            continue;
        }
        if (!code_ticks && text[i] == '\\') {
            escape = true;
            ++i;
            continue;
        }
        if (text[i] == '`') {
            size_t ticks = 1u;

            while (i + ticks < len && text[i + ticks] == '`') ++ticks;
            if (!code_ticks)
                code_ticks = ticks > UINT_MAX ? UINT_MAX : (unsigned int)ticks;
            else if (ticks == code_ticks)
                code_ticks = 0u;
            i += ticks;
            continue;
        }
        if (!code_ticks && text[i] == '|') {
            if (count == MARKDOWN_TABLE_COLUMNS) return false;
            cells[count].text = text + start;
            cells[count].len = i - start;
            markdown_table_trim(&cells[count]);
            ++count;
            start = i + 1u;
        }
        ++i;
    }
    if (end == first + 1u || text[end - 1u] != '|') {
        if (count == MARKDOWN_TABLE_COLUMNS) return false;
        cells[count].text = text + start;
        cells[count].len = end - start;
        markdown_table_trim(&cells[count]);
        ++count;
    }
    if (!count) return false;
    *cell_count = count;
    return true;
}

static bool
markdown_table_delimiter(
    const struct markdown_table_cell *cells, size_t count, enum markdown_table_alignment *alignment)
{
    for (size_t i = 0u; i < count; ++i) {
        const unsigned char *text = cells[i].text;
        size_t begin = 0u;
        size_t end = cells[i].len;
        bool left;
        bool right;

        left = begin < end && text[begin] == ':';
        if (left) ++begin;
        right = begin < end && text[end - 1u] == ':';
        if (right) --end;
        if (end - begin < 3u) return false;
        for (size_t j = begin; j < end; ++j)
            if (text[j] != '-') return false;
        alignment[i] = left && right ? TABLE_CENTER : right ? TABLE_RIGHT : TABLE_LEFT;
    }
    return true;
}

static int
markdown_inline_tail(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;

    if (markdown_flush_delimiter(render, false, true) < 0) return -1;
    if (md->escape && markdown_text(render, "\\", 1u) < 0) return -1;
    md->escape = false;
    md->link_after_label = false;
    if (md->link_url) {
        md->link_url = false;
        if (markdown_text(render, ">", 1u) < 0) return -1;
    }
    return 0;
}

static int
markdown_inline_finish(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;

    if (markdown_inline_tail(render) < 0) return -1;
    md->strong = false;
    md->emphasis = false;
    md->strike = false;
    md->inline_code = false;
    md->code_ticks = 0u;
    md->previous_word = false;
    return 0;
}

static int markdown_table_cell(struct snag_render *, const struct markdown_table_cell *, bool);

static void
markdown_table_output_free(struct markdown_table_output *cell)
{
    snag_buf_free(&cell->text);
    snag_buf_free(&cell->styles);
    snag_buf_free(&cell->origins);
}

static int
markdown_table_prepare(struct snag_render *render, const struct markdown_table_cell *cell,
    bool strong, const struct markdown_table_cell *label, struct markdown_table_output *out)
{
    struct snag_render probe;
    if (render_checkpoint(render) < 0) return -1;
    memset(&probe, 0, sizeof(probe));
    probe.public_fd = render->public_fd;
    probe.sink = render->sink;
    probe.origin = (struct snag_render_origin){render->markdown_state.table.data,
        render->markdown_state.table.len, render->markdown_state.table_source, NULL};
    /* Capture semantic styles; the real output applies the current color mode. */
    probe.color_stdout = probe.color_stderr = true;
    probe.markdown_rendering = probe.markdown_measuring = true;
    probe.checkpoint = render->checkpoint;
    probe.checkpoint_opaque = render->checkpoint_opaque;
    /* Visible link delimiters can expand the bounded source. */
    snag_buf_init(&probe.wrap_pending, 2u * SNAG_MAX_PUBLIC_ITEM);
    snag_buf_init(&probe.wrap_styles, 2u * SNAG_MAX_PUBLIC_ITEM);
    snag_buf_init(&probe.wrap_origins, 2u * SNAG_MAX_PUBLIC_ITEM * sizeof(uint64_t));
    int rc = 0;
    if (label &&
        (markdown_table_cell(&probe, label, true) < 0 || markdown_text(&probe, ": ", 2u) < 0))
        rc = -1;
    if (!rc) rc = markdown_table_cell(&probe, cell, strong);
    if (rc < 0) {
        snag_buf_free(&probe.wrap_pending);
        snag_buf_free(&probe.wrap_styles);
        snag_buf_free(&probe.wrap_origins);
        return -1;
    }
    out->text = probe.wrap_pending;
    out->styles = probe.wrap_styles;
    out->origins = probe.wrap_origins;
    out->width = probe.public_column;
    out->offset = 0u;
    return 0;
}

static int
markdown_table_cell_width(struct snag_render *render, const struct markdown_table_cell *cell,
    size_t *width, size_t *minimum)
{
    struct markdown_table_output out = {0};
    if (markdown_table_prepare(render, cell, false, NULL, &out) < 0) return -1;
    *width = out.width;
    size_t word = 0u;
    int rc = 0;
    for (size_t pos = 0u, checkpoint_at = 0u; pos < out.text.len;) {
        if (pos >= checkpoint_at) {
            checkpoint_at = pos + 1024u;
            if (render_checkpoint(render) < 0) {
                rc = -1;
                break;
            }
        }
        size_t n = snag_utf8_size(out.text.data[pos]);
        if (out.text.data[pos] == ' ' || out.text.data[pos] == '\t')
            word = 0u;
        else
            word += snag_term_text_width((const char *)out.text.data + pos, n);
        if (word > *minimum) *minimum = word;
        pos += n;
    }
    markdown_table_output_free(&out);
    return rc;
}

static int
markdown_table_rule(struct snag_render *render, const char *left, const char *middle,
    const char *right, const size_t *widths, size_t count, bool newline)
{
    if (markdown_text(render, left, strlen(left)) < 0) return -1;
    for (size_t i = 0u; i < count; ++i) {
        for (size_t j = 0u; j < widths[i] + 2u; ++j)
            if (markdown_text(render, "─", strlen("─")) < 0) return -1;
        if (i + 1u < count && markdown_text(render, middle, strlen(middle)) < 0) return -1;
    }
    if (markdown_text(render, right, strlen(right)) < 0 ||
        (newline && markdown_text(render, "\n", 1u) < 0))
        return -1;
    return 0;
}

static int
markdown_table_cell(struct snag_render *render, const struct markdown_table_cell *cell, bool strong)
{
    render->markdown_state.previous_word = false;
    render->markdown_state.table_header = strong;
    if (markdown_inline(render, cell->text, cell->len) < 0) return -1;
    if (markdown_inline_finish(render) < 0) return -1;
    render->markdown_state.table_header = false;
    return 0;
}

/* Select a physical line after inline parsing, retaining styles and UTF-8. */
static void
markdown_table_line(struct markdown_table_output *cell, size_t columns, size_t *start,
    size_t *length, size_t *width)
{
    size_t pos = cell->offset, used = 0u, split = SIZE_MAX, split_width = 0u;
    bool previous_space = false;
    *start = pos;
    while (pos < cell->text.len) {
        size_t n = snag_utf8_size(cell->text.data[pos]);
        size_t w = snag_term_text_width((const char *)cell->text.data + pos, n);
        bool space = cell->text.data[pos] == ' ' || cell->text.data[pos] == '\t';
        if (space && !previous_space && pos > *start) {
            split = pos;
            split_width = used;
        }
        if (w && used + w > columns && pos > *start) break;
        used += w;
        pos += n;
        previous_space = space;
    }
    if (pos < cell->text.len && split != SIZE_MAX) {
        pos = split;
        used = split_width;
    }
    *length = pos - *start;
    *width = used;
    while (pos < cell->text.len && (cell->text.data[pos] == ' ' || cell->text.data[pos] == '\t'))
        ++pos;
    cell->offset = pos;
}

static int
markdown_table_emit(struct snag_render *render, const struct markdown_table_output *cell,
    size_t start, size_t length, size_t width)
{
    if (flush_wrap_pending(render) < 0) return -1;
    struct snag_render_origin previous = render->origin;
    render->origin = (struct snag_render_origin){
        cell->text.data, cell->text.len, 0u, (const uint64_t *)cell->origins.data};
    int rc = length ? write_styled_span(render, (const char *)cell->text.data + start,
                          cell->styles.data + start, length)
                    : 0;
    render->origin = previous;
    if (rc < 0) return -1;
    render->public_column += width;
    return 0;
}

static int
markdown_table_grid_row(struct snag_render *render, const struct markdown_table_cell *cells,
    size_t cell_count, const size_t *widths, const enum markdown_table_alignment *alignment,
    size_t columns, bool header)
{
    struct markdown_table_output out[MARKDOWN_TABLE_COLUMNS] = {0};
    int rc = -1;
    for (size_t i = 0u; i < columns; ++i) {
        struct markdown_table_cell empty = {0};
        if (markdown_table_prepare(
                render, i < cell_count ? &cells[i] : &empty, header, NULL, &out[i]) < 0)
            goto done;
    }
    bool more;
    do {
        more = false;
        if (render_checkpoint(render) < 0 || markdown_text(render, "│ ", strlen("│ ")) < 0)
            goto done;
        for (size_t i = 0u; i < columns; ++i) {
            size_t start, length, width;
            markdown_table_line(&out[i], widths[i], &start, &length, &width);
            if (width > widths[i]) goto done;
            size_t before = alignment[i] == TABLE_RIGHT    ? widths[i] - width
                            : alignment[i] == TABLE_CENTER ? (widths[i] - width) / 2u
                                                           : 0u;
            if (markdown_repeat(render, ' ', before) < 0 ||
                markdown_table_emit(render, &out[i], start, length, width) < 0 ||
                markdown_repeat(render, ' ', widths[i] - width - before) < 0 ||
                markdown_text(render, i + 1u < columns ? " │ " : " │\n",
                    i + 1u < columns ? strlen(" │ ") : strlen(" │\n")) < 0)
                goto done;
            more |= out[i].offset < out[i].text.len;
        }
    } while (more);
    rc = 0;
done:
    for (size_t i = 0u; i < columns; ++i) markdown_table_output_free(&out[i]);
    return rc;
}

static int
markdown_table_vertical_cell(struct snag_render *render, const struct markdown_table_cell *cell,
    const struct markdown_table_cell *label, unsigned int columns)
{
    struct markdown_table_output out = {0};
    if (markdown_table_prepare(render, cell, label == NULL, label, &out) < 0) return -1;
    int rc = -1;
    do {
        size_t start, length, width;
        markdown_table_line(&out, columns > 3u ? columns - 3u : 1u, &start, &length, &width);
        if (render_checkpoint(render) < 0 || markdown_text(render, "│ ", strlen("│ ")) < 0 ||
            markdown_table_emit(render, &out, start, length, width) < 0 ||
            markdown_text(render, "\n", 1u) < 0)
            goto done;
    } while (out.offset < out.text.len);
    rc = 0;
done:
    markdown_table_output_free(&out);
    return rc;
}

/* Water-fill long columns; preserve short columns and whole-word minima. */
static void
markdown_table_fit(size_t *widths, const size_t *minimum, size_t count, size_t available)
{
    size_t low = 0u, high = 0u;
    for (size_t i = 0u; i < count; ++i)
        if (widths[i] > high) high = widths[i];
    while (low < high) {
        size_t cap = low + (high - low + 1u) / 2u, sum = 0u;
        for (size_t i = 0u; i < count; ++i)
            sum += widths[i] < cap ? widths[i] : minimum[i] > cap ? minimum[i] : cap;
        if (sum <= available)
            low = cap;
        else
            high = cap - 1u;
    }
    size_t natural[MARKDOWN_TABLE_COLUMNS];
    for (size_t i = 0u; i < count; ++i) {
        natural[i] = widths[i];
        widths[i] = widths[i] < low ? widths[i] : minimum[i] > low ? minimum[i] : low;
        available -= widths[i];
    }
    for (size_t i = 0u; i < count && available; ++i)
        if (widths[i] < natural[i]) {
            ++widths[i];
            --available;
        }
}

static bool
markdown_table_next_line(const unsigned char *text, size_t len, size_t *offset,
    const unsigned char **line, size_t *line_len)
{
    size_t start;
    size_t end;

    if (*offset >= len) return false;
    start = *offset;
    end = start;
    while (end < len && text[end] != '\n') ++end;
    *line = text + start;
    *line_len = end - start;
    *offset = end < len ? end + 1u : end;
    return true;
}

static int
markdown_table_render(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;
    const unsigned char *text = md->table.data;
    struct markdown_table_cell header[MARKDOWN_TABLE_COLUMNS];
    struct markdown_table_cell delimiter[MARKDOWN_TABLE_COLUMNS];
    enum markdown_table_alignment alignment[MARKDOWN_TABLE_COLUMNS];
    size_t widths[MARKDOWN_TABLE_COLUMNS] = {0};
    size_t minimum[MARKDOWN_TABLE_COLUMNS] = {0};
    const unsigned char *line;
    size_t line_len;
    size_t header_count;
    size_t delimiter_count;
    size_t offset = 0u;
    size_t body_offset;
    size_t total;
    unsigned int terminal_columns = render_columns(render);
    bool ended_lf = md->table.len && text[md->table.len - 1u] == '\n';
    bool grid, wrapped;

    if (!markdown_table_next_line(text, md->table.len, &offset, &line, &line_len) ||
        !markdown_table_cells(line, line_len, header, &header_count) ||
        !markdown_table_next_line(text, md->table.len, &offset, &line, &line_len) ||
        !markdown_table_cells(line, line_len, delimiter, &delimiter_count) ||
        delimiter_count != header_count ||
        !markdown_table_delimiter(delimiter, delimiter_count, alignment))
        return snag_errno(EINVAL);
    for (size_t i = 0u; i < header_count; ++i) {
        if (markdown_table_cell_width(render, &header[i], &widths[i], &minimum[i]) < 0) return -1;
        if (!widths[i]) widths[i] = 1u;
        if (!minimum[i]) minimum[i] = 1u;
    }
    body_offset = offset;
    while (markdown_table_next_line(text, md->table.len, &offset, &line, &line_len)) {
        if (render_checkpoint(render) < 0) return -1;
        struct markdown_table_cell cells[MARKDOWN_TABLE_COLUMNS];
        size_t count;

        if (!markdown_table_cells(line, line_len, cells, &count)) return snag_errno(EINVAL);
        for (size_t i = 0u; i < count && i < header_count; ++i) {
            size_t width;

            if (markdown_table_cell_width(render, &cells[i], &width, &minimum[i]) < 0) return -1;
            if (width > widths[i]) widths[i] = width;
        }
    }
    total = 1u;
    for (size_t i = 0u; i < header_count; ++i) {
        if (widths[i] > SIZE_MAX - total - 3u) return snag_errno(EOVERFLOW);
        total += widths[i] + 3u;
    }
    terminal_columns = render_columns(render);
    size_t minimum_total = 1u + 3u * header_count;
    for (size_t i = 0u; i < header_count; ++i) minimum_total += minimum[i];
    grid = terminal_columns >= 10u && minimum_total < terminal_columns;
    wrapped = grid && total >= terminal_columns;
    if (wrapped)
        markdown_table_fit(
            widths, minimum, header_count, terminal_columns - 2u - 3u * header_count);
    if (markdown_inline_finish(render) < 0) return -1;
    if (render->public_column) {
        if (markdown_text(render, "\n", 1u) < 0) return -1;
        render->public_column = 0u;
    }
    if (markdown_paragraph(render, false) < 0) return -1;
    size_t row = 0u;
    if (grid) {
        if (markdown_table_rule(render, "┌", "┬", "┐", widths, header_count, true) < 0 ||
            markdown_table_grid_row(
                render, header, header_count, widths, alignment, header_count, true) < 0 ||
            markdown_table_rule(render, "├", "┼", "┤", widths, header_count, true) < 0)
            return -1;
    } else if (markdown_text(render, "┌─ table\n", strlen("┌─ table\n")) < 0) {
        return -1;
    }
    offset = body_offset;
    while (markdown_table_next_line(text, md->table.len, &offset, &line, &line_len)) {
        struct markdown_table_cell cells[MARKDOWN_TABLE_COLUMNS];
        size_t count;

        if (render_checkpoint(render) < 0 || !markdown_table_cells(line, line_len, cells, &count))
            return -1;
        if (grid) {
            if (row && wrapped &&
                markdown_table_rule(render, "├", "┼", "┤", widths, header_count, true) < 0)
                return -1;
            if (markdown_table_grid_row(
                    render, cells, count, widths, alignment, header_count, false) < 0)
                return -1;
        } else {
            if (markdown_text(render, "├─ row\n", strlen("├─ row\n")) < 0) return -1;
            for (size_t i = 0u; i < header_count; ++i) {
                struct markdown_table_cell empty = {0};
                const struct markdown_table_cell *cell = i < count ? &cells[i] : &empty;

                if (markdown_table_vertical_cell(render, cell, &header[i], terminal_columns) < 0)
                    return -1;
            }
        }
        ++row;
    }
    if (grid) {
        if (markdown_table_rule(render, "└", "┴", "┘", widths, header_count, ended_lf) < 0)
            return -1;
    } else {
        if (!row) {
            for (size_t i = 0u; i < header_count; ++i)
                if (markdown_table_vertical_cell(render, &header[i], NULL, terminal_columns) < 0)
                    return -1;
        }
        if (markdown_text(
                render, ended_lf ? "└─\n" : "└─", ended_lf ? strlen("└─\n") : strlen("└─")) < 0)
            return -1;
    }
    md->line_start = ended_lf;
    md->previous_word = false;
    return 0;
}

static void
markdown_table_reset(struct snag_markdown_state *md)
{
    snag_buf_reset(&md->table);
    md->table_header_len = 0u;
    md->table_line_start = 0u;
    md->table_line = false;
    md->table_pending = false;
    md->table_active = false;
}

static int
markdown_table_replay(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;
    struct snag_buf saved = md->table;
    int rc;

    snag_buf_init(&md->table, SNAG_MAX_PUBLIC_ITEM);
    md->table_header_len = 0u;
    md->table_line_start = 0u;
    md->table_line = false;
    md->table_pending = false;
    md->table_active = false;
    md->line_start = true;
    md->table_disabled = true;
    struct snag_render_origin previous = render->origin;
    render->origin = (struct snag_render_origin){saved.data, saved.len, md->table_source, NULL};
    rc = markdown_write(render, saved.data, saved.len);
    render->origin = previous;
    md->table_disabled = false;
    snag_buf_free(&saved);
    return rc;
}

static int
markdown_table_admit(
    struct snag_render *render, const struct markdown_table_cell *cells, size_t count)
{
    struct snag_markdown_state *md = &render->markdown_state;

    if (!md->table_header_len) {
        md->table_header_len = md->table.len;
        md->table_pending = true;
    } else if (md->table_pending) {
        struct markdown_table_cell header[MARKDOWN_TABLE_COLUMNS];
        enum markdown_table_alignment alignment[MARKDOWN_TABLE_COLUMNS];
        size_t header_len = md->table_header_len;
        size_t header_count;

        if (header_len && md->table.data[header_len - 1u] == '\n') --header_len;
        if (!markdown_table_cells(md->table.data, header_len, header, &header_count) ||
            header_count != count || !markdown_table_delimiter(cells, count, alignment))
            return markdown_table_replay(render);
        md->table_pending = false;
        md->table_active = true;
    }
    return 0;
}

static int
markdown_table_finish(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;
    int rc;

    if (md->table_line) {
        struct markdown_table_cell cells[MARKDOWN_TABLE_COLUMNS];
        size_t count;

        md->table_line = false;
        if (!markdown_table_cells(md->table.data + md->table_line_start,
                md->table.len - md->table_line_start, cells, &count)) {
            if (md->table_active) {
                struct snag_buf row = {.max = SNAG_MAX_PUBLIC_ITEM};
                if (snag_buf_append(&row, md->table.data + md->table_line_start,
                        md->table.len - md->table_line_start) < 0) {
                    snag_buf_free(&row);
                    return -1;
                }
                md->table.len = md->table_line_start;
                rc = markdown_table_render(render);
                markdown_table_reset(md);
                if (rc == 0) {
                    md->table_disabled = true;
                    rc = markdown_write(render, row.data, row.len);
                    md->table_disabled = false;
                }
                snag_buf_free(&row);
                return rc;
            }
            return markdown_table_replay(render);
        }
        if (markdown_table_admit(render, cells, count) < 0) return -1;
    }
    if (md->table_active) {
        rc = markdown_table_render(render);
        markdown_table_reset(md);
        return rc;
    }
    if (md->table.len) return markdown_table_replay(render);
    return 0;
}

static int
markdown_table_line_end(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;
    struct markdown_table_cell cells[MARKDOWN_TABLE_COLUMNS];
    size_t line_len = md->table.len - md->table_line_start;
    size_t count;

    if (line_len && md->table.data[md->table.len - 1u] == '\n') --line_len;
    md->table_line = false;
    md->line_start = true;
    if (!markdown_table_cells(md->table.data + md->table_line_start, line_len, cells, &count)) {
        md->table_line = true;
        return markdown_table_finish(render);
    }
    return markdown_table_admit(render, cells, count);
}

static int
markdown_table_start_line(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;

    if (!md->table.len) md->table_source = md->prefix_source;
    md->table_line_start = md->table.len;
    if (snag_buf_append(&md->table, md->prefix, md->prefix_len) < 0) return -1;
    md->prefix_len = 0u;
    md->table_line = true;
    md->line_start = false;
    return 0;
}

static size_t
markdown_prefix_spaces(const struct snag_markdown_state *md)
{
    size_t spaces = 0u;

    while (spaces < md->prefix_len && spaces < 3u && md->prefix[spaces] == ' ') ++spaces;
    return spaces;
}

static int
markdown_prefix_literal(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;
    size_t len = md->prefix_len;
    size_t spaces = markdown_prefix_spaces(md);
    bool prose = len != 0u && spaces != len;

    md->prefix_len = 0u;
    md->line_start = false;
    if (prose && !md->prose) {
        if (markdown_paragraph(render, true) < 0) return -1;
        if (render->markdown_prose_bullets && markdown_text(render, "• ", strlen("• ")) < 0)
            return -1;
    }
    if (md->line_continuation && md->prose && render->markdown_prose_bullets &&
        markdown_text(render, "  ", 2u) < 0)
        return -1;
    md->line_continuation = false;
    return markdown_inline(render, (const unsigned char *)md->prefix, len);
}

static int
markdown_code_prefix_literal(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;
    size_t len = md->prefix_len;

    md->prefix_len = 0u;
    md->line_start = false;
    if (markdown_paragraph(render, false) < 0) return -1;
    return markdown_text(render, md->prefix, len);
}

static bool
markdown_fence_close(const struct snag_markdown_state *md)
{
    size_t spaces = markdown_prefix_spaces(md);
    size_t count = 0u;
    size_t i = spaces;

    while (i < md->prefix_len && md->prefix[i] == md->fence) {
        ++count;
        ++i;
    }
    while (i < md->prefix_len && md->prefix[i] == ' ') ++i;
    return count >= md->fence_len && i == md->prefix_len;
}

static int
markdown_line_prefix(struct snag_render *render, const unsigned char *text, size_t len)
{
    struct snag_markdown_state *md = &render->markdown_state;
    size_t spaces;
    const char *body;
    size_t body_len;

    if (len != 1u || md->prefix_len == sizeof(md->prefix)) {
        if (md->fence)
            return markdown_code_prefix_literal(render) < 0 ? -1 : markdown_text(render, text, len);
        return markdown_prefix_literal(render) < 0 ? -1 : markdown_inline(render, text, len);
    }
    if (!md->prefix_len) md->prefix_source = render_origin(render, text);
    md->prefix[md->prefix_len++] = (char)text[0];
    spaces = markdown_prefix_spaces(md);
    body = md->prefix + spaces;
    body_len = md->prefix_len - spaces;
    if ((md->table_pending || md->table_active) && !(body_len && body[0] == '|')) {
        size_t pending = md->prefix_len;
        char prefix[sizeof(md->prefix)];

        if (spaces == md->prefix_len && spaces <= 3u) return 0;
        memcpy(prefix, md->prefix, pending);
        md->prefix_len = 0u;
        if (markdown_table_finish(render) < 0) return -1;
        md->line_start = true;
        for (size_t i = 0u; i < pending; ++i)
            if (markdown_line_prefix(render, (const unsigned char *)prefix + i, 1u) < 0) return -1;
        return 0;
    }
    if (spaces == md->prefix_len)
        return spaces <= 3u ? 0
                            : (md->fence ? markdown_code_prefix_literal(render)
                                         : markdown_prefix_literal(render));
    if (md->fence) {
        size_t marks = 0u;
        while (marks < body_len && body[marks] == md->fence) ++marks;
        if (marks == body_len || (marks >= md->fence_len && body[marks] == ' ')) return 0;
        return markdown_code_prefix_literal(render);
    }
    if (!md->table_disabled && body[0] == '|') return markdown_table_start_line(render);
    if (body[0] == '#' && body_len >= 2u && body_len <= 7u && body[body_len - 1u] == ' ') {
        for (size_t i = 0u; i + 1u < body_len; ++i)
            if (body[i] != '#') goto ordinary;
        md->prefix_len = 0u;
        md->line_start = false;
        if (markdown_paragraph(render, false) < 0) return -1;
        md->heading = true;
        return 0;
    }
    if (body[0] == '#' && body_len <= 6u) {
        for (size_t i = 0u; i < body_len; ++i)
            if (body[i] != '#') goto ordinary;
        return 0;
    }
    if ((body[0] == '`' || body[0] == '~')) {
        size_t marks = 0u;
        while (marks < body_len && body[marks] == body[0]) ++marks;
        if (marks == body_len && marks < 3u) return 0;
        if (marks >= 3u) {
            md->fence = body[0];
            md->fence_len = (unsigned int)marks;
            md->fence_header = true;
            md->fence_info = false;
            md->prefix_len = 0u;
            md->line_start = false;
            if (markdown_paragraph(render, false) < 0) return -1;
            return 0;
        }
    }
    if ((body[0] == '>' || body[0] == '-' || body[0] == '*' || body[0] == '+') && body_len == 1u)
        return 0;
    if (body_len == 2u && body[1] == ' ' &&
        (body[0] == '>' || body[0] == '-' || body[0] == '*' || body[0] == '+')) {
        const char *marker = body[0] == '>' ? "│ " : "• ";
        if (body[0] == '>') md->quote = true;
        md->prefix_len = 0u;
        md->line_start = false;
        if (markdown_paragraph(render, false) < 0) return -1;
        if (markdown_text(render, md->prefix, spaces) < 0) return -1;
        return markdown_text(render, marker, strlen(marker));
    }
    if (body[0] >= '0' && body[0] <= '9') {
        size_t digits = 0u;
        while (digits < body_len && body[digits] >= '0' && body[digits] <= '9') ++digits;
        if (digits == body_len && digits <= 9u) return 0;
        if (digits && digits <= 9u && digits + 1u == body_len &&
            (body[digits] == '.' || body[digits] == ')'))
            return 0;
        if (digits && digits <= 9u && digits + 2u == body_len &&
            (body[digits] == '.' || body[digits] == ')') && body[digits + 1u] == ' ') {
            size_t amount = md->prefix_len;
            md->prefix_len = 0u;
            md->line_start = false;
            if (markdown_paragraph(render, false) < 0) return -1;
            return markdown_text(render, md->prefix, amount);
        }
    }
ordinary:
    return markdown_prefix_literal(render);
}

static int
markdown_newline(struct snag_render *render, const char *newline)
{
    struct snag_markdown_state *md = &render->markdown_state;
    bool blank = md->line_start && !md->fence && markdown_prefix_spaces(md) == md->prefix_len;

    if (!md->fence && (md->table_pending || md->table_active)) {
        if (markdown_table_finish(render) < 0) return -1;
        md->line_start = true;
        md->prefix_len = 0u;
        return markdown_text(render, newline, 1u);
    }
    if (blank && render->markdown_prose_bullets) {
        if (markdown_paragraph(render, false) < 0) return -1;
        md->prefix_len = 0u;
        return render->trailing_newlines < 2u ? markdown_text(render, newline, 1u) : 0;
    }
    if (blank) md->prose = false;

    if (md->fence_header) {
        md->fence_header = false;
        md->line_start = true;
        return 0;
    }
    if (md->line_start) {
        if (md->fence && markdown_fence_close(md)) {
            md->prefix_len = 0u;
            md->fence = '\0';
            md->fence_len = 0u;
            return 0;
        }
        if ((md->fence ? markdown_code_prefix_literal(render) : markdown_prefix_literal(render)) <
            0)
            return -1;
    }
    if (markdown_inline_tail(render) < 0) return -1;
    if (markdown_text(render, newline, 1u) < 0) return -1;
    md->line_continuation =
        render->markdown_prose_bullets && md->prose && !md->fence && !md->heading && !md->quote;
    md->heading = false;
    md->quote = false;
    md->line_start = true;
    md->prefix_len = 0u;
    return 0;
}

static int
markdown_write(struct snag_render *render, const unsigned char *text, size_t len)
{
    struct snag_markdown_state *md = &render->markdown_state;
    size_t i = 0u;

    size_t checkpoint_at = 0u;
    while (i < len) {
        if (i >= checkpoint_at) {
            checkpoint_at = i + 1024u;
            if (render_checkpoint(render) < 0) return -1;
        }
        size_t n = snag_utf8_size(text[i]);

        if (!n || n > len - i) return snag_errno(EILSEQ);
        if (text[i] == '\n') {
            if (md->table_line) {
                if (snag_buf_putc(&md->table, '\n') < 0 || markdown_table_line_end(render) < 0)
                    return -1;
            } else if (markdown_newline(render, (const char *)text + i) < 0) {
                return -1;
            }
        } else if (md->table_line) {
            if (snag_buf_append(&md->table, text + i, n) < 0) return -1;
        } else if (md->fence_header) {
            if (n == 1u && text[i] == (unsigned char)md->fence && !md->fence_info) {
                if (md->fence_len == UINT_MAX) return snag_errno(EOVERFLOW);
                ++md->fence_len;
                i += n;
                continue;
            }
            md->fence_info = true;
        } else if (md->line_start) {
            if (markdown_line_prefix(render, text + i, n) < 0) return -1;
        } else {
            size_t start = i;

            while (i + n < len && n < 1024u && text[i + n] != '\n') {
                size_t next = snag_utf8_size(text[i + n]);
                if (!next || next > len - i - n) break;
                n += next;
            }
            if (md->fence ? markdown_text(render, text + start, n) < 0
                          : markdown_inline(render, text + start, n) < 0)
                return -1;
            i += n;
            continue;
        }
        i += n;
    }
    return 0;
}

static int
markdown_finish(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;

    if (!render->markdown_rendering) return 0;
    if ((md->table_line || md->table_pending || md->table_active) &&
        markdown_table_finish(render) < 0)
        return -1;
    if (md->fence_header) {
        md->fence_header = false;
    } else if (md->line_start && md->prefix_len) {
        if (md->fence && markdown_fence_close(md)) {
            md->prefix_len = 0u;
            md->fence = '\0';
            md->fence_len = 0u;
        } else if ((md->fence ? markdown_code_prefix_literal(render)
                              : markdown_prefix_literal(render)) < 0) {
            return -1;
        }
    }
    if (markdown_inline_tail(render) < 0) return -1;
    if (md->fence && !render->markdown_preserve_fence) {
        if (flush_wrap_pending(render) < 0) return -1;
        md->fence = '\0';
        md->fence_len = 0u;
    }
    md->heading = false;
    md->quote = false;
    md->strong = false;
    md->emphasis = false;
    md->strike = false;
    md->inline_code = false;
    md->link_after_label = false;
    md->code_ticks = 0u;
    if (flush_wrap_pending(render) < 0) return -1;
    return markdown_clear_style(render);
}

static int
markdown_abort(struct snag_render *render)
{
    struct snag_markdown_state *md = &render->markdown_state;

    if ((md->table_line || md->table_pending || md->table_active) &&
        markdown_table_finish(render) < 0)
        return -1;
    return markdown_clear_style(render);
}

/* Provider citation blocks: U+E200 opens, U+E201 closes, U+E202 separates.
 * A recognized block becomes one compact reference; anything unknown,
 * malformed or oversized passes through byte for byte. */
#define SNAG_CITE_OPEN "\xee\x88\x80"
#define SNAG_CITE_CLOSE "\xee\x88\x81"
#define SNAG_CITE_SEP "\xee\x88\x82"
#define SNAG_CITE_MAX_TURNS 32u

static void
cite_prepare(struct snag_cite_state *state)
{
    if (!state->pending.max) snag_buf_init(&state->pending, SNAG_CITE_BLOCK_MAX + 8u);
}

/* Read the separator-delimited turn references; 0 when the shape is unknown. */
static size_t
cite_turns(const char *body, size_t len, unsigned long *turns)
{
    size_t count = 0u, pos = 0u;

    while (pos < len) {
        size_t digits = 0u;
        unsigned long value = 0ul;

        if (len - pos < 3u || memcmp(body + pos, SNAG_CITE_SEP, 3u) ||
            count == SNAG_CITE_MAX_TURNS || len - pos - 3u < 4u ||
            memcmp(body + pos + 3u, "turn", 4u))
            return 0u;
        pos += 7u;
        while (pos + digits < len && digits < 9u && body[pos + digits] >= '0' &&
               body[pos + digits] <= '9') {
            value = value * 10ul + (unsigned long)(body[pos + digits] - '0');
            ++digits;
        }
        if (!digits) return 0u;
        pos += digits;
        if (len - pos >= 4u && !memcmp(body + pos, "view", 4u))
            pos += 4u;
        else if (len - pos >= 6u && !memcmp(body + pos, "search", 6u))
            pos += 6u;
        else
            return 0u;
        digits = 0u;
        while (pos + digits < len && digits < 9u && body[pos + digits] >= '0' &&
               body[pos + digits] <= '9')
            ++digits;
        if (!digits) return 0u;
        pos += digits;
        turns[count++] = value;
    }
    return count;
}

/* 1 rewrote the block, 0 kept it verbatim, -1 failed. */
static int
cite_rewrite(const char *block, size_t len, struct snag_buf *out)
{
    unsigned long turns[SNAG_CITE_MAX_TURNS], unique[SNAG_CITE_MAX_TURNS];
    size_t count, total = 0u;

    if (len < 23u || memcmp(block, SNAG_CITE_OPEN, 3u) ||
        memcmp(block + len - 3u, SNAG_CITE_CLOSE, 3u) || memcmp(block + 3u, "cite", 4u))
        return 0;
    count = cite_turns(block + 7u, len - 10u, turns);
    if (!count) return 0;
    for (size_t i = 0u; i < count; ++i) {
        size_t slot = 0u;

        while (slot < total && unique[slot] != turns[i]) ++slot;
        if (slot < total) continue;
        if (total == SNAG_CITE_MAX_TURNS) return 0;
        slot = total;
        while (slot > 0u && unique[slot - 1u] > turns[i]) {
            unique[slot] = unique[slot - 1u];
            --slot;
        }
        unique[slot] = turns[i];
        ++total;
    }
    if (snag_buf_append(out, "[cite: turn ", sizeof("[cite: turn ") - 1u) < 0) return -1;
    for (size_t i = 0u; i < total;) {
        char part[48];
        int written;
        size_t run = i;

        while (run + 1u < total && unique[run + 1u] == unique[run] + 1ul) ++run;
        written = run > i ? snprintf(part, sizeof(part), "%lu-%lu", unique[i], unique[run])
                          : snprintf(part, sizeof(part), "%lu", unique[i]);
        if (written < 0 || (size_t)written >= sizeof(part)) return 0;
        if (i && snag_buf_append(out, ", ", 2u) < 0) return -1;
        if (snag_buf_append(out, part, (size_t)written) < 0) return -1;
        i = run + 1u;
    }
    return snag_buf_append(out, "]", 1u) < 0 ? -1 : 1;
}

static int
cite_append(struct snag_buf *out, struct snag_buf *map, const void *text, size_t len,
    uint64_t source, bool literal)
{
    if (snag_buf_append(out, text, len) < 0) return -1;
    for (size_t i = 0u; map && i < len; ++i) {
        uint64_t byte = source == UINT64_MAX || !literal ? source : source + i;
        if (snag_buf_append(map, &byte, sizeof(byte)) < 0) return -1;
    }
    return 0;
}

/* Rewrite complete blocks and hold a trailing partial one for the next feed. */
static int
cite_feed(struct snag_cite_state *state, const char *text, size_t len, struct snag_buf *out,
    struct snag_buf *map, uint64_t source)
{
    size_t pos = 0u;

    while (pos < len) {
        size_t scan, block_len;

        if (!state->active) {
            scan = pos;
            while (scan + 3u <= len && memcmp(text + scan, SNAG_CITE_OPEN, 3u)) ++scan;
            if (scan + 3u > len) {
                if (cite_append(out, map, text + pos, len - pos,
                        source == UINT64_MAX ? source : source + pos, true) < 0)
                    return -1;
                return 0;
            }
            if (scan > pos && cite_append(out, map, text + pos, scan - pos,
                                  source == UINT64_MAX ? source : source + pos, true) < 0)
                return -1;
            snag_buf_reset(&state->pending);
            state->source = source == UINT64_MAX ? source : source + scan;
            state->active = true;
            pos = scan;
        }
        scan = pos;
        while (scan + 3u <= len && memcmp(text + scan, SNAG_CITE_CLOSE, 3u)) ++scan;
        if (scan + 3u > len) {
            if (state->pending.len + (len - pos) <= SNAG_CITE_BLOCK_MAX) {
                if (snag_buf_append(&state->pending, text + pos, len - pos) < 0) return -1;
            } else {
                if (cite_append(out, map, state->pending.data, state->pending.len, state->source,
                        true) < 0 ||
                    cite_append(out, map, text + pos, len - pos,
                        source == UINT64_MAX ? source : source + pos, true) < 0)
                    return -1;
                snag_buf_reset(&state->pending);
                state->active = false;
            }
            return 0;
        }
        block_len = scan + 3u - pos;
        if (state->pending.len + block_len > SNAG_CITE_BLOCK_MAX) {
            if (cite_append(
                    out, map, state->pending.data, state->pending.len, state->source, true) < 0 ||
                cite_append(out, map, text + pos, block_len,
                    source == UINT64_MAX ? source : source + pos, true) < 0)
                return -1;
            snag_buf_reset(&state->pending);
            state->active = false;
        } else {
            const unsigned char *block = NULL;
            size_t block_size;
            int rc;

            if (snag_buf_append(&state->pending, text + pos, block_len) < 0) return -1;
            block = state->pending.data;
            block_size = state->pending.len;
            size_t begin = out->len;
            rc = cite_rewrite((const char *)block, block_size, out);
            if (rc == 0 && cite_append(out, map, block, block_size, state->source, true) < 0)
                rc = -1;
            else if (rc > 0 && map) {
                for (size_t i = begin; i < out->len; ++i)
                    if (snag_buf_append(map, &state->source, sizeof(state->source)) < 0) {
                        rc = -1;
                        break;
                    }
            }
            snag_buf_reset(&state->pending);
            state->active = false;
            if (rc < 0) return -1;
        }
        pos = scan + 3u;
    }
    return 0;
}

/* Emit a held partial block verbatim and stop holding it. */
static int
cite_flush(struct snag_cite_state *state, struct snag_buf *out)
{
    int rc = 0;

    if (state->active) rc = snag_buf_append(out, state->pending.data, state->pending.len);
    snag_buf_reset(&state->pending);
    state->active = false;
    return rc;
}

/* Retain an incomplete code point; admit only complete, valid UTF-8. */
static int
complete_utf8(unsigned char pending[4], size_t *pending_len, const char *text, size_t len,
    struct snag_buf *complete)
{
    for (size_t i = 0u; i < len; ++i) {
        if (*pending_len >= 4u) goto invalid;
        pending[(*pending_len)++] = (unsigned char)text[i];
        size_t expected = snag_utf8_size(pending[0]);
        if (!expected || *pending_len > expected) goto invalid;
        if (*pending_len < expected) continue;
        if (!snag_utf8_valid(pending, expected, true)) goto invalid;
        if (snag_buf_append(complete, pending, expected) < 0) return -1;
        *pending_len = 0u;
    }
    return 0;
invalid:
    *pending_len = 0u;
    return snag_errno(EILSEQ);
}

static int
public_emit(
    struct snag_render *render, const unsigned char *data, size_t len, struct snag_buf *delivered)
{
    if (!len) return 0;
    if (public_terminal(render) && render->boundary == BOUNDARY_PROMPT &&
        !render->wrap_pending.len && markdown_gap(render) < 0)
        return -1;
    if (delivered && snag_buf_reserve(delivered, len) < 0) return -1;
    if (public_terminal(render)
            ? (render->markdown_rendering ? markdown_write(render, data, len) < 0
                                          : write_wrapped(render, data, len) < 0)
            : public_write(render, (const char *)data, len, 0u) < 0)
        return -1;
    if (delivered && snag_buf_append(delivered, data, len) < 0) return -1;
    return 0;
}

static int
render_public_chunk(
    struct snag_render *render, const char *text, size_t len, struct snag_buf *delivered)
{
    size_t complete_max;
    size_t filtered_max;
    int rc = -1;
    int saved_errno = 0;

    if (!render->public_item_open ||
        !snag_size_add(len, sizeof(render->utf8_pending), &complete_max) ||
        !snag_size_add(complete_max, render->cite.pending.len, &filtered_max)) {
        return snag_errno(EOVERFLOW);
    }
    struct snag_buf complete = {.max = complete_max};
    struct snag_buf origins = {.max = filtered_max * sizeof(uint64_t)};
    uint64_t source = render_origin(render, text);
    if (source != UINT64_MAX && source >= render->utf8_pending_len)
        source -= render->utf8_pending_len;
    /* A terminator can release a citation retained by earlier chunks. */
    struct snag_buf filtered = {.max = filtered_max};
    if (complete_utf8(render->utf8_pending, &render->utf8_pending_len, text, len, &complete) < 0)
        goto out;
    cite_prepare(&render->cite);
    if (complete.len) {
        if (cite_feed(&render->cite, (const char *)complete.data, complete.len, &filtered,
                render->sink.text ? &origins : NULL, source) < 0)
            goto out;
        struct snag_render_origin previous = render->origin;
        render->origin = (struct snag_render_origin){
            filtered.data, filtered.len, 0u, (const uint64_t *)origins.data};
        int emitted = public_emit(render, filtered.data, filtered.len, delivered);
        render->origin = previous;
        if (emitted < 0) goto out;
    }
    rc = 0;
out:
    if (rc < 0) saved_errno = errno;
    if (close_public_output(render) < 0 && rc == 0) rc = -1;
    snag_buf_free(&filtered);
    snag_buf_free(&complete);
    snag_buf_free(&origins);
    if (saved_errno) errno = saved_errno;
    return rc;
}

int
snag_render_public(
    struct snag_render *render, const char *text, size_t len, struct snag_buf *delivered)
{
    if (!len) return render_public_chunk(render, text, len, delivered);
    while (len) {
        size_t amount = text_slice(text, len);
        if (render_public_chunk(render, text, amount, delivered) < 0) return -1;
        text += amount;
        len -= amount;
        if (len && render_checkpoint(render) < 0) return -1;
    }
    return 0;
}

static int
close_public_item(struct snag_render *render, bool discard_incomplete)
{
    int fd;
    bool ended_lf;
    bool had_bytes;
    bool markdown_item;
    bool terminal;
    bool invalid = false;
    int rc = 0;
    int saved_errno = 0;

    if (render->utf8_pending_len) {
        render->utf8_pending_len = 0;
        invalid = !discard_incomplete;
    }
    if (!render->public_item_open) {
        if (invalid) return snag_errno(EILSEQ);
        return 0;
    }
    if (render->cite.active) {
        struct snag_buf tail = {.max = SNAG_CITE_BLOCK_MAX + 8u};
        struct snag_render_origin previous = render->origin;
        int flushed = cite_flush(&render->cite, &tail);
        render->origin =
            (struct snag_render_origin){tail.data, tail.len, render->cite.source, NULL};
        if (flushed < 0 ||
            (!discard_incomplete && public_emit(render, tail.data, tail.len, NULL) < 0)) {
            rc = -1;
            saved_errno = errno;
        }
        render->origin = previous;
        snag_buf_free(&tail);
    }
    if (render->markdown_rendering &&
        (discard_incomplete ? markdown_abort(render) : markdown_finish(render)) < 0) {
        rc = -1;
        saved_errno = errno;
    }
    if (flush_wrap_pending(render) < 0 && rc == 0) {
        rc = -1;
        saved_errno = errno;
    }
    if (render->markdown_rendering && markdown_paragraph(render, false) < 0 && rc == 0) {
        rc = -1;
        saved_errno = errno;
    }
    if (close_public_output(render) < 0 && rc == 0) {
        rc = -1;
        saved_errno = errno;
    }
    fd = render->public_fd;
    ended_lf = render->public_item_ended_lf;
    had_bytes = render->public_item_bytes;
    markdown_item = render->markdown_rendering;
    terminal = public_terminal(render);
    render->public_item_open = false;
    render->public_output_open = false;
    render->public_item_bytes = false;
    render->public_item_ended_lf = false;
    render->markdown_rendering = false;
    render->markdown_preserve_fence = false;
    render->public_fd = -1;
    render->wrap_has_word = false;
    render->wrap_continuation = false;
    render->wrap_width = 0u;
    snag_buf_free(&render->markdown_state.table);
    snag_buf_free(&render->wrap_pending);
    snag_buf_free(&render->wrap_styles);
    snag_buf_free(&render->wrap_origins);
    if (fd == STDOUT_FILENO && had_bytes) {
        render->stdout_item_seen = true;
        render->stdout_item_ended_lf = ended_lf;
    }
    if (had_bytes && !ended_lf && (fd == STDERR_FILENO || render->stderr_terminal) &&
        write_block(render, STDERR_FILENO, "\n", 1u, false, true) < 0)
        rc = -1;
    if (had_bytes && terminal) {
        render->previous_public_item = true;
        render->previous_public_markdown = markdown_item;
        render->previous_public_fd = fd;
    }
    if (rc < 0 && !saved_errno) saved_errno = errno;
    if (saved_errno) errno = saved_errno;
    if (invalid && rc == 0) {
        errno = EILSEQ;
        rc = -1;
    }
    return rc;
}

int
snag_render_public_end(struct snag_render *render)
{
    return close_public_item(render, false);
}

int
snag_render_public_abort(struct snag_render *render)
{
    return close_public_item(render, true);
}

static int
rollout_physical_begin(struct snag_render *render, struct snag_render_record *record)
{
    const char *label;

    if (record->physical_open) return 0;
    label = record->label_displayed ? NULL : record->label;
    if (snag_render_public_begin(render, record->fd, label) < 0) return -1;
    record->physical_open = true;
    record->label_displayed = true;
    return 0;
}

static int
rollout_physical_append(
    struct snag_render *render, struct snag_render_record *record, const char *text, size_t len)
{
    struct snag_render_origin previous = render->origin;
    if (record->origins.len) {
        render->origin = (struct snag_render_origin){
            record->text.data, record->text.len, 0u, (const uint64_t *)record->origins.data};
    }
    int rc = -1;
    while (len) {
        size_t amount = text_slice(text, len);
        if (!snag_render_enabled(render, record->presentation)) {
            record->omitted = true;
            if (record->physical_open) {
                if (snag_render_public_abort(render) < 0 || write_omitted(render) < 0) goto out;
                record->physical_open = false;
            }
        }
        /* Rollout bytes have already passed UTF-8 and citation processing.
         * Paint the retained bytes with their original positions intact. */
        if (!record->omitted &&
            (rollout_physical_begin(render, record) < 0 ||
                public_emit(render, (const unsigned char *)text, amount, NULL) < 0 ||
                close_public_output(render) < 0))
            goto out;
        record->displayed += amount;
        text += amount;
        len -= amount;
        if (len && render_checkpoint(render) < 0) goto out;
    }
    rc = 0;
out:
    render->origin = previous;
    return rc;
}

int
snag_render_rollout_begin(
    struct snag_render *render, int fd, const char *label, enum snag_presentation kind)
{
    struct snag_render_record *record;

    if (render->rollout_open || render->public_item_open ||
        (fd != STDOUT_FILENO && fd != STDERR_FILENO)) {
        errno = render->rollout_open || render->public_item_open ? EBUSY : EINVAL;
        return -1;
    }
    record = calloc(1u, sizeof(*record));
    if (!record) return -1;
    record->kind = SNAG_RENDER_RECORD_PUBLIC;
    record->presentation = kind;
    record->fd = fd;
    snag_buf_init(&record->text, SNAG_MAX_PUBLIC_ITEM);
    snag_buf_init(&record->origins, SNAG_MAX_PUBLIC_ITEM * sizeof(uint64_t));
    if (label) {
        record->label = snag_strdup_checked(label, 1024u);
        if (!record->label) {
            free_record(record);
            return -1;
        }
    }
    queue_record(render, SNAG_RENDER_ROLLOUT, record);
    render->rollout_open = record;
    return 0;
}

int
snag_render_rollout(
    struct snag_render *render, const char *text, size_t len, struct snag_buf *delivered)
{
    struct snag_render_record *record = render->rollout_open;
    struct snag_buf complete;
    struct snag_buf filtered;
    size_t complete_max;
    size_t filtered_max;
    int rc = -1;

    if (!record || record->complete ||
        !snag_size_add(len, sizeof(record->utf8_pending), &complete_max) ||
        !snag_size_add(complete_max, record->cite.pending.len, &filtered_max)) {
        errno = record ? EOVERFLOW : EINVAL;
        return -1;
    }
    snag_buf_init(&complete, complete_max);
    snag_buf_init(&filtered, filtered_max);
    uint64_t source = render_origin(render, text);
    if (source != UINT64_MAX && source >= record->utf8_pending_len)
        source -= record->utf8_pending_len;
    if (complete_utf8(record->utf8_pending, &record->utf8_pending_len, text, len, &complete) < 0)
        goto out;
    cite_prepare(&record->cite);
    if (complete.len && cite_feed(&record->cite, (const char *)complete.data, complete.len,
                            &filtered, render->sink.text ? &record->origins : NULL, source) < 0)
        goto out;
    if (filtered.len) {
        size_t offset = record->text.len;
        if (snag_buf_reserve(&record->text, filtered.len) < 0 ||
            (delivered && snag_buf_reserve(delivered, filtered.len) < 0) ||
            snag_buf_append(&record->text, filtered.data, filtered.len) < 0)
            goto out;
        if (!render->suspended && render->view == SNAG_RENDER_ROLLOUT &&
            render->view_head[SNAG_RENDER_ROLLOUT] == record &&
            rollout_physical_append(
                render, record, (const char *)record->text.data + offset, filtered.len) < 0)
            goto out;
        if (delivered && snag_buf_append(delivered, filtered.data, filtered.len) < 0) goto out;
    }
    rc = 0;
out:
    snag_buf_free(&filtered);
    snag_buf_free(&complete);
    return rc;
}

static int
close_rollout_record(struct snag_render *render, bool abort)
{
    struct snag_render_record *record = render->rollout_open;
    bool was_head;
    int rc = 0;

    if (!record) return 0;
    if (record->utf8_pending_len) {
        record->utf8_pending_len = 0u;
        if (!abort) {
            errno = EILSEQ;
            rc = -1;
        }
    }
    if (record->cite.active) {
        struct snag_buf tail = {.max = SNAG_CITE_BLOCK_MAX + 8u};
        if (cite_flush(&record->cite, &tail) < 0) {
            rc = -1;
        } else if (!abort && tail.len) {
            size_t offset = record->text.len;
            if (render->sink.text) {
                for (size_t i = 0u; i < tail.len; ++i) {
                    uint64_t source =
                        record->cite.source == UINT64_MAX ? UINT64_MAX : record->cite.source + i;
                    if (snag_buf_append(&record->origins, &source, sizeof(source)) < 0) {
                        snag_buf_free(&tail);
                        return -1;
                    }
                }
            }
            if (snag_buf_reserve(&record->text, tail.len) < 0 ||
                snag_buf_append(&record->text, tail.data, tail.len) < 0) {
                rc = -1;
            } else if (!render->suspended && render->view == SNAG_RENDER_ROLLOUT &&
                       render->view_head[SNAG_RENDER_ROLLOUT] == record &&
                       rollout_physical_append(render, record,
                           (const char *)record->text.data + offset, tail.len) < 0) {
                rc = -1;
            }
        }
        snag_buf_free(&tail);
    }
    record->complete = true;
    record->aborted = abort;
    was_head = record == render->view_head[SNAG_RENDER_ROLLOUT];
    if (record->physical_open) {
        if ((abort ? snag_render_public_abort(render) : snag_render_public_end(render)) < 0 &&
            rc == 0)
            rc = -1;
        record->physical_open = false;
    }
    render->rollout_open = NULL;
    if (was_head && record->displayed == record->text.len) pop_record(render, SNAG_RENDER_ROLLOUT);
    return rc;
}

int
snag_render_rollout_end(struct snag_render *render)
{
    return close_rollout_record(render, false);
}

int
snag_render_rollout_abort(struct snag_render *render)
{
    return close_rollout_record(render, true);
}

static int
render_message(struct snag_render *render, const char *message, const char *color)
{
    int rc;

    struct snag_buf line = {.max = 16384u};
    rc = snag_buf_printf(&line, SNAJPAGENT_NAME ": %s\n", message);
    if (rc == 0) {
        struct snag_render_origin previous = render->origin;
        render->origin = (struct snag_render_origin){
            line.data + sizeof(SNAJPAGENT_NAME ": ") - 1u, strlen(message),
            render_origin(render, message), NULL};
        rc = write_role_block(render, BOUNDARY_UPDATE, STDERR_FILENO, color, (char *)line.data,
            line.len, line.len, render->stderr_terminal, true);
        render->origin = previous;
    }
    snag_buf_free(&line);
    return rc;
}

int
snag_render_error_ctx(struct snag_render *render, const char *message)
{
    return render_message(render, message, COLOR_ERROR);
}

int
snag_render_warning_ctx(struct snag_render *render, const char *message)
{
    return render_message(render, message, COLOR_WARNING);
}

int
snag_render_update(struct snag_render *render, const char *text)
{
    size_t len = strlen(text);
    if (close_public_output(render) < 0) return -1;
    int rc =
        write_banner(render, BOUNDARY_UPDATE, COLOR_UPDATE, text, len, first_line_len(text, len));
    if (render->stderr_terminal && render->public_item_open) render->public_column = 0u;
    return rc;
}

int
snag_render_choices(struct snag_render *render, const char *text)
{
    if (output_begin(render) < 0) return -1;
    int rc = 0;
    if (render->term && render->term->output_seen && !render->term->output_ended_lf) {
        rc = write_role_block(render, render->boundary, STDERR_FILENO, "", "\n", 1u,
            0u, false, true);
    }
    if (!rc) {
        rc = write_role_block(render, render->boundary, STDERR_FILENO, "", text,
            strlen(text), 0u, true, true);
    }
    if (output_end(render) < 0) rc = -1;
    return rc;
}

int
snag_render_help(struct snag_render *render, const char *text)
{
    size_t len = strlen(text);
    if (!render->stderr_terminal || !render->color_stderr)
        return write_banner(render, BOUNDARY_CONTENT, COLOR_RESET, text, len, 0u);

    bool section = false;
    int rc = 0;
    if (output_begin(render) < 0) return -1;
    while (len) {
        const char *newline = memchr(text, '\n', len);
        size_t amount = newline ? (size_t)(newline - text) + 1u : len;
        bool blank = amount == 1u && text[0] == '\n';
        rc = write_banner(
            render, BOUNDARY_CONTENT, COLOR_HEADING, text, amount, section && !blank ? amount : 0u);
        if (rc < 0) break;
        section = blank;
        text += amount;
        len -= amount;
    }
    int saved = errno;
    if (output_end(render) < 0 && rc == 0) return -1;
    errno = saved;
    return rc;
}

int
snag_render_host(struct snag_render *render, const char *text)
{
    size_t len = strlen(text);
    int rc;

    struct snag_buf line = {.max = 4u * 1024u * 1024u};
    rc = snag_buf_append(&line, text, len);
    if (rc == 0 && (len == 0u || text[len - 1u] != '\n')) rc = snag_buf_putc(&line, '\n');
    if (rc == 0) {
        struct snag_render_origin previous = render->origin;
        render->origin = (struct snag_render_origin){line.data, len, render_origin(render, text),
            NULL};
        rc = write_role_block(render, BOUNDARY_CONTENT, STDERR_FILENO, COLOR_HOST,
            (char *)line.data, line.len, first_line_len((char *)line.data, line.len),
            render->stderr_terminal, true);
        render->origin = previous;
    }
    snag_buf_free(&line);
    return rc;
}

int
snag_render_runtime(struct snag_render *render, const char *text)
{
    size_t len;
    int rc;

    if (!snag_render_enabled(render, SNAG_PRESENT_DEBUG)) return 0;
    len = strlen(text);
    struct snag_buf line = {.max = 4u * 1024u * 1024u};
    rc = snag_buf_append(&line, text, len);
    if (rc == 0 && (!len || text[len - 1u] != '\n')) rc = snag_buf_putc(&line, '\n');
    if (rc == 0) {
        struct snag_render_origin previous = render->origin;
        render->origin = (struct snag_render_origin){line.data, len, render_origin(render, text),
            NULL};
        rc = write_optional_block(render, SNAG_PRESENT_DEBUG, COLOR_META, (char *)line.data,
            line.len, first_line_len((char *)line.data, line.len));
        render->origin = previous;
    }
    snag_buf_free(&line);
    return rc;
}

static const char *
irc_event_word(enum snag_irc_event_kind kind)
{
    switch (kind) {
    case SNAG_IRC_CONNECTED:
        return "connected";
    case SNAG_IRC_DISCONNECTED:
        return "disconnected";
    case SNAG_IRC_JOIN:
        return "joined";
    case SNAG_IRC_PART:
        return "left";
    case SNAG_IRC_QUIT:
        return "quit";
    case SNAG_IRC_NICK:
        return "is now known as";
    case SNAG_IRC_TOPIC:
        return "set topic";
    case SNAG_IRC_MODE:
        return "set mode";
    case SNAG_IRC_HISTORY_READY:
    case SNAG_IRC_MESSAGE:
    case SNAG_IRC_NOTICE:
        break;
    }
    return "event";
}

static int
irc_piece(struct snag_render *render, const char *text, bool safe)
{
    size_t len = strlen(text);

    if ((!safe && len && text[0] == '\033'
                ? write_literal(render, STDERR_FILENO, text)
                : render_write(render, STDERR_FILENO, text, len, safe)) < 0)
        return -1;
    if (len && text[0] == '\033')
        (void)snag_strcpy(render->public_style, sizeof(render->public_style), text);
    else if (render->term)
        return snag_term_note_output(render->term, text, len, render->public_style);
    return 0;
}

static struct snag_irc_markdown_state *
irc_markdown_state(struct snag_render *render, const struct snag_irc_event *event, bool allocate)
{
    struct snag_irc_markdown_state *empty = NULL;

    for (size_t i = 0u; i < SNAG_RENDER_IRC_MARKDOWN_STATES; ++i) {
        struct snag_irc_markdown_state *state = &render->irc_markdown[i];
        if (!state->fence) {
            if (!empty) empty = state;
            continue;
        }
        if (strcmp(state->endpoint, event->endpoint) == 0 &&
            strcmp(state->nick, event->nick) == 0 &&
            !strcmp(state->conversation, event->routed ? event->route.conversation : ""))
            return state;
    }
    return allocate ? empty : NULL;
}

static void
irc_markdown_lifecycle(struct snag_render *render, const struct snag_irc_event *event)
{
    bool endpoint_reset = event->kind == SNAG_IRC_CONNECTED || event->kind == SNAG_IRC_DISCONNECTED;
    bool nick_reset = event->kind == SNAG_IRC_PART || event->kind == SNAG_IRC_QUIT ||
                      event->kind == SNAG_IRC_NICK;

    if (!endpoint_reset && !nick_reset) return;
    for (size_t i = 0u; i < SNAG_RENDER_IRC_MARKDOWN_STATES; ++i) {
        struct snag_irc_markdown_state *state = &render->irc_markdown[i];
        if (state->fence && strcmp(state->endpoint, event->endpoint) == 0 &&
            (!event->routed || (!strcmp(state->connection, event->route.connection) &&
                                   state->identity == event->route.identity)) &&
            (endpoint_reset || strcmp(state->nick, event->nick) == 0))
            memset(state, 0, sizeof(*state));
    }
}

static int
render_irc_markdown(
    struct snag_render *render, const struct snag_irc_event *event, const char *text, size_t column)
{
    struct snag_irc_markdown_state *saved = irc_markdown_state(render, event, false);
    struct snag_render body;
    int rc = -1;

    snag_render_init(&body, render->verbosity);
    body.sink = render->sink;
    body.stderr_terminal = render->stderr_terminal;
    body.color_stderr = render->color_stderr;
    body.markdown = true;
    body.markdown_prose_bullets = false;
    body.term = render->term;
    body.checkpoint = render->checkpoint;
    body.checkpoint_opaque = render->checkpoint_opaque;
    if (snag_render_public_begin(&body, STDERR_FILENO, NULL) < 0) return -1;
    body.public_column = column;
    body.markdown_preserve_fence = true;
    if (saved) {
        body.markdown_state.fence = saved->fence;
        body.markdown_state.fence_len = saved->fence_len;
    }
    if (snag_render_public(&body, text, strlen(text), NULL) < 0 || markdown_finish(&body) < 0)
        goto out;
    if (body.markdown_state.fence) {
        if (!saved) saved = irc_markdown_state(render, event, true);
        if (saved) {
            (void)snprintf(saved->endpoint, sizeof(saved->endpoint), "%s", event->endpoint);
            (void)snprintf(saved->nick, sizeof(saved->nick), "%s", event->nick);
            (void)snag_strcpy(saved->connection, sizeof(saved->connection),
                event->routed ? event->route.connection : "");
            (void)snag_strcpy(saved->conversation, sizeof(saved->conversation),
                event->routed ? event->route.conversation : "");
            saved->identity = event->routed ? event->route.identity : SNAG_IRC_OPERATOR;
            saved->fence = body.markdown_state.fence;
            saved->fence_len = body.markdown_state.fence_len;
        }
    } else if (saved) {
        memset(saved, 0, sizeof(*saved));
    }
    body.markdown_rendering = false;
    if (!body.public_item_bytes && public_write(&body, "\n", 1u, 0u) < 0) goto out;
    rc = snag_render_public_end(&body);
    return rc;
out:
    body.markdown_rendering = false;
    (void)snag_render_public_abort(&body);
    return -1;
}

static int
render_irc_event_now(
    struct snag_render *render, const struct snag_irc_event *event, const json_t *display)
{
    if (!render || !event) return snag_errno(EINVAL);
    bool outgoing = event->routed && event->route.direction == SNAG_IRC_OUTGOING;
    /* Native channels emit a canonical room event after durable admission.
     * Its pending send is delivery metadata, not another chat message. */
    if (event->echo_expected && event->route.delivery == SNAG_IRC_PENDING) return 0;
    bool quiet_receipt = !render->verbosity && outgoing &&
        (event->route.delivery == SNAG_IRC_WRITTEN ||
            event->route.delivery == SNAG_IRC_ACKNOWLEDGED);
    if (quiet_receipt && !event->route.revised) return 0;
    char when[16u];
    const char *endpoint = display ? snag_json_string(display, "endpoint") : event->endpoint;
    const char *room = display ? snag_json_string(display, "room") : event->room;
    const char *nick = display ? snag_json_string(display, "nick") : event->nick;
    const char *text = display ? snag_json_string(display, "text") : event->text;
    const char *peer = display && event->routed
                           ? snag_json_string(json_object_get(display, "routing"), "peer")
                           : event->route.peer;
    if (!endpoint || !room || !nick || !text || !peer) return snag_errno(EINVAL);
    size_t prefix_size = strlen(nick) + 128u;
    size_t source_size = strlen(endpoint) + strlen(room) + strlen(peer) + 128u;
    char *prefix = NULL, *source = NULL, *visible = NULL;
    time_t seconds;
    struct tm tm;
    const char *nick_color;
    bool highlight = false;
    bool colored;
    bool markdown_body;
    int n;
    int rc = -1;

    if (event->kind == SNAG_IRC_HISTORY_READY)
        return !text[0]
                   ? 0
                   : render_banner(render, !strncmp(text, "history gap", 11u)
                                               ? "── IRC history gap; use /history ──\n"
                                               : "── history replayed ──\n");
    prefix = malloc(prefix_size);
    source = calloc(source_size, 1u);
    if (!prefix || !source) goto cleanup;
    irc_markdown_lifecycle(render, event);
    const struct snag_irc_destinations *destinations =
        render->term ? render->term->destinations : NULL;
    const struct snag_irc_destination *origin = NULL;
    for (size_t i = 0u; destinations && i < destinations->count; ++i) {
        const struct snag_irc_destination *item = &destinations->items[i];
        if (strcmp(item->endpoint, event->endpoint)) continue;
        if (event->routed ? strcmp(item->connection, event->route.connection)
                          : room[0] && strcmp(item->room, room))
            continue;
        origin = item;
        break;
    }
    highlight = origin && (event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE) &&
                ((!snag_irc_nick_mentioned(nick, origin->operator) &&
                     snag_irc_nick_mentioned(text, origin->operator)) ||
                    (!snag_irc_nick_mentioned(nick, origin->model) &&
                        snag_irc_nick_mentioned(text, origin->model)));
    if (event->routed) {
        const char *conversation = event->route.kind == SNAG_IRC_CHANNEL ? ""
                                   : event->route.kind == SNAG_IRC_QUERY ? event->route.conversation
                                                                         : event->route.connection;
        bool selected =
            render->view == SNAG_RENDER_CHAT &&
            (!render->chat_endpoint[0] || !strcmp(render->chat_endpoint, event->endpoint)) &&
            !strcmp(render->chat_room, event->room) &&
            !strcmp(render->chat_conversation, conversation);
        if (!selected) {
            snag_term_conversation_label(render->term ? render->term->destinations : NULL, endpoint,
                event->route.kind == SNAG_IRC_QUERY ? peer : room,
                event->route.kind == SNAG_IRC_QUERY && event->route.identity == SNAG_IRC_AGENT,
                source, source_size);
        }
        if (render->verbosity && outgoing && event->route.delivery == SNAG_IRC_PENDING) {
            size_t used = strlen(source);
            (void)snprintf(
                source + used, source_size - used, "[send %.8s pending] ", event->route.send);
        }
    } else if (destinations) {
        if (origin && destinations->count > 1u)
            (void)snprintf(source, source_size, "[%u] ", origin->target.id);
        else if (!origin && strcmp(endpoint, "local") != 0)
            (void)snprintf(source, source_size, "[%s %s] ", endpoint, room);
    }
    seconds = (time_t)(event->timestamp_ms / 1000u);
    if (!snag_localtime(&seconds, &tm) || strftime(when, sizeof(when), "%H:%M:%S", &tm) == 0)
        memcpy(when, "--:--:--", 9u);
    colored = render->color_stderr;
    nick_color = highlight ? COLOR_OPERATOR : event->op ? COLOR_CHAT_OPERATOR : COLOR_CHAT_AGENT;
    if (output_begin(render) < 0) goto cleanup;
    if (boundary_before(render, STDERR_FILENO, BOUNDARY_CONTENT, nick, strlen(nick)) < 0) goto out;
    if (source[0] && ((colored && irc_piece(render, COLOR_META, false) < 0) ||
                         irc_piece(render, source, true) < 0))
        goto out;
    if (colored && irc_piece(render, highlight ? COLOR_OPERATOR : COLOR_META, false) < 0) goto out;
    n = snprintf(prefix, prefix_size, "%s ", when);
    if (n < 0 || (size_t)n >= prefix_size || irc_piece(render, prefix, true) < 0) goto out;
    if (colored &&
        (irc_piece(render, COLOR_RESET, false) < 0 || irc_piece(render, nick_color, false) < 0))
        goto out;
    if (outgoing && event->route.delivery >= SNAG_IRC_WRITTEN &&
        event->route.delivery <= SNAG_IRC_UNCERTAIN) {
        static const char *const outcomes[] = {"written", "acknowledged", "failed", "uncertain"};
        n = quiet_receipt ? snprintf(prefix, prefix_size, "· server text") :
            snprintf(prefix, prefix_size, "· send %.8s %s", event->route.send,
                outcomes[event->route.delivery - SNAG_IRC_WRITTEN]);
        if (n < 0 || (size_t)n >= prefix_size || irc_piece(render, prefix, true) < 0) goto out;
        if (event->route.revised &&
            (irc_piece(render, quiet_receipt ? ": " : " · server text: ", true) < 0 ||
                (event->route.action && irc_piece(render, "* ", true) < 0) ||
                irc_piece(render, text, true) < 0))
            goto out;
    } else if (event->kind == SNAG_IRC_MESSAGE || event->kind == SNAG_IRC_NOTICE) {
        n = snprintf(prefix, prefix_size, "%s%s%s ", event->kind == SNAG_IRC_NOTICE ? "-" : "",
            event->op ? "@" : "", nick[0] ? nick : "server");
        if (n < 0 || (size_t)n >= prefix_size || irc_piece(render, prefix, true) < 0) goto out;
        if (colored && !highlight && irc_piece(render, COLOR_RESET, false) < 0) goto out;
        if (irc_piece(render, event->kind == SNAG_IRC_NOTICE ? "- " : "› ", true) < 0) goto out;
        if (colored && irc_piece(render, COLOR_RESET, false) < 0) goto out;
        markdown_body = event->kind == SNAG_IRC_MESSAGE && render->markdown &&
                        render->stderr_terminal && !event->op;
        if (markdown_body) {
            size_t visible_size = source_size + prefix_size + 32u;
            visible = malloc(visible_size);
            if (!visible) goto out;
            size_t column;

            n = snprintf(visible, visible_size, "%s%s %s%s%s %s ", source, when,
                event->kind == SNAG_IRC_NOTICE ? "-" : "", event->op ? "@" : "", nick,
                event->kind == SNAG_IRC_NOTICE ? "-" : "›");
            if (n < 0 || (size_t)n >= visible_size) goto out;
            column = snag_term_text_width(visible, (size_t)n);
            if (column == SIZE_MAX) goto out;
            if (render_irc_markdown(render, event, text, column % render_columns(render)) < 0)
                goto out;
            rc = 0;
            goto out;
        }
        if (irc_piece(render, text, true) < 0) goto out;
    } else {
        const char *word =
            event->kind == SNAG_IRC_TOPIC && !nick[0] ? "topic" : irc_event_word(event->kind);

        n = snprintf(prefix, prefix_size, "· %s%s%s%s", event->op ? "@" : "", nick,
            nick[0] ? " " : "", word);
        if (n < 0 || (size_t)n >= prefix_size || irc_piece(render, prefix, true) < 0) goto out;
        if (colored && irc_piece(render, COLOR_RESET, false) < 0) goto out;
        if (text[0] && (irc_piece(render, " · ", true) < 0 || irc_piece(render, text, true) < 0))
            goto out;
    }
    if (colored && irc_piece(render, COLOR_RESET, false) < 0) goto out;
    if (irc_piece(render, "\n", false) < 0) goto out;
    render->trailing_newlines = 1u;
    render->boundary = BOUNDARY_CONTENT;
    rc = 0;
out:
    if (colored) (void)irc_piece(render, COLOR_RESET, false);
    if (output_end(render) < 0 && rc == 0) rc = -1;
cleanup:
    free(visible);
    free(source);
    free(prefix);
    return rc;
}

int
snag_render_irc_snapshot(struct snag_render *render, const json_t *data, const json_t *display)
{
    struct snag_irc_event event;
    if (snag_irc_event_payload_read(data, &event) < 0) return -1;
    return render_irc_event_now(render, &event, display);
}

int
snag_render_irc_event(struct snag_render *render, const struct snag_irc_event *event)
{
    struct snag_render_record *record;

    if (!render || !event) return snag_errno(EINVAL);
    struct snag_render_source source = render->irc_source;
    render->irc_source = (struct snag_render_source){0};
    const char *conversation = !event->routed || event->route.kind == SNAG_IRC_CHANNEL ? ""
                               : event->route.kind == SNAG_IRC_QUERY ? event->route.conversation
                                                                     : event->route.connection;
    bool unscoped = !event->room[0] && !conversation[0];
    bool selected = !strcmp(render->chat_conversation, conversation) &&
                    ((unscoped && !render->chat_endpoint[0] && !render->chat_room[0]) ||
                        (!strcmp(render->chat_endpoint, event->endpoint) &&
                            !strcmp(render->chat_room, event->room)));
    if (!render->suspended && selected && render->view == SNAG_RENDER_CHAT &&
        !render->view_head[SNAG_RENDER_CHAT])
        return render_irc_event_now(render, event, NULL);
    record = calloc(1u, sizeof(*record));
    if (!record) return -1;
    record->kind = SNAG_RENDER_RECORD_IRC;
    record->source = source;
    if (!source.len) {
        record->irc = malloc(sizeof(*record->irc));
        if (!record->irc) {
            free_record(record);
            return -1;
        }
        *record->irc = *event;
    }
    if (queue_chat_record(render, record, event->endpoint, event->room, conversation) < 0) {
        free_record(record);
        return -1;
    }
    return 0;
}

static int
render_irc_record(struct snag_render *render, const struct snag_render_record *record)
{
    if (record->irc) return render_irc_event_now(render, record->irc, NULL);
    json_t *event = source_event(render, record->source);
    json_t *data = json_object_get(event, "data");
    struct snag_irc_event irc;
    int rc = -1;
    if (!event || snag_irc_event_record_read(snag_json_string(event, "type"), data, &irc) < 0)
        goto out;
    rc = render_irc_event_now(render, &irc, NULL);
out:
    json_decref(event);
    return rc;
}

static int
flush_view(struct snag_render *render, enum snag_render_view view, size_t records)
{
    size_t completed = 0u;

    while (!render->suspended && render->view == view && render->view_head[view] &&
           completed < records) {
        struct snag_render_record *record = render->view_head[view];
        int rc;

        if (record->kind == SNAG_RENDER_RECORD_BLOCK) {
            rc = write_role_block(render, record->boundary, record->fd, record->color,
                (const char *)record->text.data, record->text.len, record->colored_len,
                record->terminal_safe, record->persistent);
        } else if (record->kind == SNAG_RENDER_RECORD_IRC) {
            rc = render_irc_record(render, record);
        } else if (record->kind == SNAG_RENDER_RECORD_TOOL) {
            rc = render_tool_record(render, record);
        } else if (record->kind == SNAG_RENDER_RECORD_HOSTED) {
            rc = render_hosted_record(render, record);
        } else if (record->kind == SNAG_RENDER_RECORD_VOICE) {
            rc = render_voice_record(render, record);
        } else {
            rc = 0;
            if (record->source.len && !record->text.data) {
                json_t *event = record_event(render, record, false);
                if (!event) return errno == EAGAIN ? 0 : -1;
                json_t *data = json_object_get(event, "data");
                json_t *items = json_object_get(data, "items");
                if (!items) items = json_object_get(data, "partial_public");
                json_t *text = json_object_get(json_array_get(items, record->source_item), "text");
                if (!json_is_string(text)) {
                    json_decref(event);
                    return snag_errno(EPROTO);
                }
                snag_buf_init(&record->text, SNAG_MAX_PUBLIC_ITEM);
                rc = snag_buf_append(
                    &record->text, json_string_value(text), json_string_length(text));
                json_decref(event);
            }
            if (rc == 0 && record->displayed < record->text.len)
                rc = rollout_physical_append(render, record,
                    (const char *)record->text.data + record->displayed,
                    record->text.len - record->displayed);
            if (rc == 0 && record->complete && record->physical_open) {
                rc = record->aborted ? snag_render_public_abort(render)
                                     : snag_render_public_end(render);
                record->physical_open = false;
            }
            if (rc < 0) return errno == EAGAIN ? 0 : -1;
            if (!record->complete) return 0;
        }
        if (rc < 0) return errno == EAGAIN ? 0 : -1;
        pop_record(render, view);
        ++completed;
        if (render->view == view && render->view_head[view] && render_checkpoint(render) < 0)
            return -1;
    }
    return 0;
}

enum snag_render_view
snag_render_view(const struct snag_render *render)
{
    return render ? render->view : SNAG_RENDER_ROLLOUT;
}

static int
render_view_banner(struct snag_render *render, enum snag_render_view view)
{
    struct snag_buf banner = {.max = SNAG_CONFIG_IRC_ENDPOINT_MAX + SNAG_CONFIG_IRC_ROOM_MAX + 64u};
    int rc;

    if (view == SNAG_RENDER_ROLLOUT) return render_banner(render, "── rollout ──\n");
    if (render->chat_conversation[0]) {
        rc = snag_buf_printf(&banner, "── %s %s%s%s%s ──\n",
            render->chat_peer[0] ? "query" : "connection", render->chat_endpoint,
            render->chat_peer[0] ? "/" : "", render->chat_peer,
            render->chat_identity == SNAG_IRC_OPERATOR ? "" : "; viewing model's chat");
    } else if (!render->chat_endpoint[0] && !render->chat_room[0]) {
        return render_banner(render, "── chat ──\n");
    } else
        rc = snag_buf_printf(&banner, "── chat %s%s%s ──\n", render->chat_endpoint,
            render->chat_endpoint[0] && render->chat_room[0] ? " " : "", render->chat_room);
    if (rc == 0) rc = snag_buf_terminate(&banner);
    if (rc == 0) rc = render_banner(render, (const char *)banner.data);
    snag_buf_free(&banner);
    return rc;
}

int
snag_render_set_chat_room(
    struct snag_render *render, const char *endpoint, const char *room, bool announce)
{
    if (!render || !endpoint || !room) return snag_errno(EINVAL);
    if (!render->chat_conversation[0] && !strcmp(render->chat_endpoint, endpoint) &&
        !strcmp(render->chat_room, room))
        return 0;
    if (render->view == SNAG_RENDER_CHAT && pause_rollout(render) < 0) return -1;
    if (select_room_queue(render, endpoint, room, "") < 0) return -1;
    if (render->view != SNAG_RENDER_CHAT || !announce) return 0;
    if (render_view_banner(render, SNAG_RENDER_CHAT) < 0) return -1;
    return flush_view(render, SNAG_RENDER_CHAT, SNAG_RENDER_SWITCH_BATCH);
}

int
snag_render_set_chat_conversation(struct snag_render *render, const char *endpoint,
    const struct snag_irc_conversation_target *query, bool announce)
{
    if (!render || !endpoint || !query || !query->conversation[0]) return snag_errno(EINVAL);
    if (query->kind == SNAG_IRC_CHANNEL)
        return snag_render_set_chat_room(render, endpoint, query->room, announce);
    const char *id = query->kind == SNAG_IRC_QUERY ? query->conversation : query->connection;
    bool changed = strcmp(render->chat_conversation, id) != 0;
    if (changed && render->view == SNAG_RENDER_CHAT && pause_rollout(render) < 0) return -1;
    if (changed && select_room_queue(render, endpoint, "", id) < 0) return -1;
    if (!snag_strcpy(render->chat_peer, sizeof(render->chat_peer), query->peer)) return -1;
    render->chat_identity = query->identity;
    if (!changed || render->view != SNAG_RENDER_CHAT || !announce) return 0;
    if (render_view_banner(render, SNAG_RENDER_CHAT) < 0) return -1;
    return flush_view(render, SNAG_RENDER_CHAT, SNAG_RENDER_SWITCH_BATCH);
}

int
snag_render_set_view(struct snag_render *render, enum snag_render_view view)
{
    if (!render || (view != SNAG_RENDER_CHAT && view != SNAG_RENDER_ROLLOUT))
        return snag_errno(EINVAL);
    if (render->view == view) return 0;
    if (pause_rollout(render) < 0) return -1;
    render->view = view;
    if (render_view_banner(render, view) < 0) return -1;
    return flush_view(render, view, SNAG_RENDER_SWITCH_BATCH);
}

bool
snag_render_view_pending(const struct snag_render *render)
{
    const struct snag_render_record *record;

    if (!render || render->view >= SNAG_RENDER_VIEW_COUNT ||
        !(record = render->view_head[render->view]))
        return false;
    /* An open streamed record remains the ordering head, but once all bytes
     * currently materialized in it have been painted there is no repaint work
     * to wait for.  Future fragments append live, and records queued behind it
     * remain retained until the stream closes.  Treating the mere open record
     * as pending kept the composer deferred—and delayed submitted input—until
     * the provider completed. */
    return record->kind != SNAG_RENDER_RECORD_PUBLIC || record->complete ||
           record->displayed < record->text.len;
}

bool
snag_render_view_runnable(const struct snag_render *render)
{
    const struct snag_render_record *record;

    if (render->suspended || !snag_render_view_pending(render) ||
        !(record = render->view_head[render->view]))
        return false;
    return record->source_state != BACKFILL_QUEUED && record->response_state != BACKFILL_QUEUED;
}

int
snag_render_flush_pending(struct snag_render *render, size_t records)
{
    if (!render || !records) return snag_errno(EINVAL);
    return flush_view(render, render->view, records);
}

static int
tool_body(struct snag_render *render, const struct snag_render_block *block)
{
    const char *label = block->body_kind == SNAG_PRESENT_ARGUMENTS ? "arguments" : "output";
    size_t offset = 0u, count = 0u;
    bool truncated = block->truncated;

    if (!block->body.len || !snag_render_enabled(render, block->body_kind)) return 0;
    char header[32];
    (void)snprintf(header, sizeof(header), "  %s:\n", label);
    if (write_block(render, STDERR_FILENO, header, strlen(header), true, true) < 0) return -1;
    while (offset < block->body.len) {
        size_t limit = snag_render_enabled(render, block->body_kind)
                           ? snag_presentation_limit(block->body_kind, render->verbosity)
                           : 0u;
        size_t end = offset, characters = 0u;
        while (end < block->body.len && end - offset < 1024u && count + characters < limit) {
            size_t n = snag_utf8_size(block->body.data[end]);
            if (!n || n > block->body.len - end) return snag_errno(EILSEQ);
            end += n;
            ++characters;
        }
        if (end == offset) {
            truncated = true;
            break;
        }
        if (write_block(render, STDERR_FILENO, (const char *)block->body.data + offset,
                end - offset, true, true) < 0)
            return -1;
        offset = end;
        count += characters;
        if (render_checkpoint(render) < 0) return -1;
    }
    if (offset && block->body.data[offset - 1u] != '\n' &&
        write_block(render, STDERR_FILENO, "\n", 1u, true, true) < 0)
        return -1;
    return truncated ? write_omitted(render) : 0;
}

int
snag_render_tool_block(struct snag_render *render, const struct snag_render_block *block)
{
    static const char *const colors[] = {COLOR_ACTIVITY, COLOR_SUCCESS, COLOR_WARNING, COLOR_ERROR};
    int rc = -1;

    if (!snag_render_enabled(render, SNAG_PRESENT_TOOL)) return 0;
    /* One tool row, context and body parks and repaints the composer once. */
    if (output_begin(render) < 0) return -1;
    if (write_role_block(render, BOUNDARY_CONTENT, STDERR_FILENO, colors[block->role],
            (const char *)block->text.data, block->text.len, block->colored_len,
            render->stderr_terminal, true) < 0 ||
        render_checkpoint(render) < 0)
        goto out;
    if (block->context.len && snag_render_enabled(render, SNAG_PRESENT_CONTEXT) &&
        write_optional_block(render, SNAG_PRESENT_CONTEXT, "", (const char *)block->context.data,
            block->context.len, 0u) < 0)
        goto out;
    rc = tool_body(render, block);
out:
    if (output_end(render) < 0) rc = -1;
    return rc;
}

static json_t *
source_event(struct snag_render *render, struct snag_render_source source)
{
    json_t *event = NULL;
    char error[128];

    if (source.native_sequence) {
        event = native_source_event(render->history_fd, source);
        if (event && render->filter_event) {
            json_t *filtered = render->filter_event(render->filter_opaque, event);
            json_decref(event);
            event = filtered;
        }
        return event;
    }
    if (source.offset < 0 || !source.len || source.len > SNAG_MAX_EVENT_LINE) {
        errno = EINVAL;
        return NULL;
    }
    struct snag_buf text = {.max = source.len};
    if (snag_buf_reserve(&text, source.len) < 0) goto out;
    while (text.len < source.len) {
        size_t want = source.len - text.len;
        if (want > 8192u) want = 8192u;
        ssize_t n = snag_pread(
            render->history_fd, text.data + text.len, want, source.offset + (int64_t)text.len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) goto out;
        text.len += (size_t)n;
        /* Check input between durable read chunks, not after the complete
         * record is already materialized. Otherwise an orderly exit can turn
         * a committed one-line control event into a presentation failure
         * before its required notice is rendered. */
        if (text.len < source.len && render_checkpoint(render) < 0) goto out;
    }
    event = snag_json_load_strict(text.data, text.len, text.max, error, sizeof(error));
    if (event && render->filter_event) {
        json_t *filtered = render->filter_event(render->filter_opaque, event);
        json_decref(event);
        event = filtered;
    }
out:
    snag_buf_free(&text);
    return event;
}

static json_t *
record_event(struct snag_render *render, struct snag_render_record *record, bool response)
{
    struct snag_render_source source = response ? record->response : record->source;
    struct snag_buf *data = response ? &record->response_data : &record->source_data;
    unsigned char state = response ? record->response_state : record->source_state;
    int error = response ? record->response_error : record->source_error;
    char message[128];

    if (state == BACKFILL_FAILED) {
        errno = error ? error : EIO;
        return NULL;
    }
    if (state == BACKFILL_READY)
        return snag_json_load_strict(data->data, data->len, data->max, message, sizeof(message));
    if (state == BACKFILL_QUEUED) {
        errno = EAGAIN;
        return NULL;
    }
    int queued = backfill_queue(render, record, response);
    if (queued > 0) {
        errno = EAGAIN;
        return NULL;
    }
    if (queued < 0) return NULL;
    return source_event(render, source);
}

struct render_process_chunks {
    struct snag_render *render;
    const char *handle;
    uint64_t from[2], to[2];
    uint32_t limit;
    size_t displayed, characters;
    bool truncated;
};

static int
render_process_chunk(struct render_process_chunks *chunks, const json_t *data)
{
    const char *id = snag_json_string(data, "handle");
    const char *text = snag_json_string(data, "data");
    const char *encoding = snag_json_string(data, "encoding");
    uint64_t stream, offset;

    if (chunks->truncated || !snag_render_enabled(chunks->render, SNAG_PRESENT_OUTPUT) || !id ||
        strcmp(id, chunks->handle) || !text || !encoding ||
        snag_json_integer_u64(data, "stream", &stream) < 0 || stream > 1u ||
        snag_json_integer_u64(data, "offset", &offset) < 0 || offset < chunks->from[stream] ||
        offset >= chunks->to[stream])
        return 0;
    json_t *filtered = NULL;
    if (chunks->render->filter_event) {
        json_t *event = json_pack("{s:s,s:O}", "type", "process_output", "data", data);
        if (!event) return -1;
        filtered = chunks->render->filter_event(chunks->render->filter_opaque, event);
        json_decref(event);
        if (!filtered) return -1;
        text = snag_json_string(json_object_get(filtered, "data"), "data");
        encoding = snag_json_string(json_object_get(filtered, "data"), "encoding");
        if (!text || !encoding) {
            json_decref(filtered);
            return snag_errno(EINVAL);
        }
    }
    size_t len = strlen(text), shown = 0u, count = 0u;
    size_t limit = snag_presentation_limit(SNAG_PRESENT_OUTPUT, chunks->render->verbosity);
    while (shown < len && chunks->characters + count < limit &&
           (!chunks->limit || chunks->displayed + shown < chunks->limit)) {
        size_t width = snag_utf8_size((unsigned char)text[shown]);
        if (!width || width > len - shown ||
            (chunks->limit && width > chunks->limit - chunks->displayed - shown))
            break;
        shown += width;
        ++count;
    }
    struct snag_render_block block = {.body_kind = SNAG_PRESENT_OUTPUT};
    snag_buf_init(&block.body, shown + 128u);
    int rc = snag_buf_printf(&block.body, "[%.8s %s%s]\n", chunks->handle,
        stream ? "stderr" : "stdout", !strcmp(encoding, "base64") ? " base64" : "");
    if (!rc) rc = snag_buf_append(&block.body, text, shown);
    if (!rc && shown) rc = tool_body(chunks->render, &block);
    snag_buf_free(&block.body);
    chunks->displayed += shown;
    chunks->characters += count;
    chunks->truncated = shown < len;
    json_decref(filtered);
    return rc;
}

static int
native_output_reference(void *opaque, const struct snag_binary_record *record, uint64_t sequence)
{
    struct snag_binary_tool_output_ref *ref = opaque;
    struct snag_binary_event event;
    (void)sequence;
    if (record->flags || record->kind != SNAG_BINARY_TOOL_FINISHED ||
        snag_binary_event_decode(record, &event) < 0 ||
        !event.data.tool_finished.result.has_output_ref ||
        !event.data.tool_finished.result.output_ref.native)
        return snag_errno(EINVAL);
    *ref = event.data.tool_finished.result.output_ref;
    return 0;
}

static int
native_process_chunk(void *opaque, const struct snag_binary_record *record, uint64_t sequence)
{
    struct render_process_chunks *chunks = opaque;
    (void)sequence;
    if (record->kind != SNAG_BINARY_PROCESS_OUTPUT || chunks->truncated) return 0;
    const char *type;
    json_t *data = NULL;
    if (record->flags) return snag_errno(EINVAL);
    if (snag_binary_legacy_decode(record, &type, &data) < 0) return -1;
    int rc = render_process_chunk(chunks, data);
    json_decref(data);
    return rc;
}

static bool
native_process_cancelled(void *opaque)
{
    struct render_process_chunks *chunks = opaque;
    return render_checkpoint(chunks->render) < 0;
}

static int
render_process_chunks(struct snag_render *render, const json_t *ref, uint32_t max_output_bytes,
    struct snag_render_source source)
{
    struct render_process_chunks chunks = {
        .render = render, .handle = snag_json_string(ref, "handle"), .limit = max_output_bytes};
    uint64_t start, end;
    int rc = -1;
    if (!chunks.handle || source.offset < 0 ||
        snag_json_integer_u64(ref, "log_start", &start) < 0 ||
        snag_json_integer_u64(ref, "log_end", &end) < 0 || start > end ||
        end > (uint64_t)source.offset ||
        snag_json_integer_u64(ref, "stdout_start", &chunks.from[0]) < 0 ||
        snag_json_integer_u64(ref, "stdout_end", &chunks.to[0]) < 0 ||
        snag_json_integer_u64(ref, "stderr_start", &chunks.from[1]) < 0 ||
        snag_json_integer_u64(ref, "stderr_end", &chunks.to[1]) < 0)
        return -1;
    struct snag_buf line = {.max = SNAG_MAX_EVENT_LINE};
    /* One streamed-output burst parks and repaints the composer once. */
    if (output_begin(render) < 0) return -1;
    if (source.native_sequence) {
        struct snag_binary_tool_output_ref native = {0};
        rc = snag_binary_checkpoint_records_read(render->history_fd, &source.native_boundary, NULL,
            source.native_sequence, source.native_sequence + 1u, native_output_reference, NULL,
            &native);
        if (rc < 0) goto out;
        if (!native.log_end) goto out;
        if (!native.first_sequence || native.first_sequence > native.end_sequence ||
            native.end_sequence > source.native_sequence || native.log_start != start ||
            native.log_end != end) {
            rc = snag_errno(EINVAL);
            goto out;
        }
        rc = snag_binary_checkpoint_records_read(render->history_fd, &source.native_boundary, NULL,
            native.first_sequence, native.end_sequence, native_process_chunk,
            native_process_cancelled, &chunks);
        if (!rc && chunks.truncated) rc = write_omitted(render);
        goto out;
    }
    while (start < end && snag_render_enabled(render, SNAG_PRESENT_OUTPUT)) {
        unsigned char input[8192];
        size_t want = end - start > sizeof(input) ? sizeof(input) : (size_t)(end - start);
        ssize_t n = snag_pread(render->history_fd, input, want, (int64_t)start);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || render_checkpoint(render) < 0) goto out;
        start += (uint64_t)n;
        for (ssize_t i = 0; i < n; ++i) {
            if (input[i] != '\n') {
                if (snag_buf_putc(&line, input[i]) < 0) goto out;
                continue;
            }
            char error[128];
            json_t *event =
                snag_json_load_strict(line.data, line.len, line.max, error, sizeof(error));
            if (!event) goto out;
            const char *type = snag_json_string(event, "type");
            int painted = 0;
            if (type && !strcmp(type, "process_output"))
                painted = render_process_chunk(&chunks, json_object_get(event, "data"));
            json_decref(event);
            snag_buf_reset(&line);
            if (painted < 0) goto out;
            if (chunks.truncated) {
                rc = write_omitted(render);
                goto out;
            }
        }
    }
    rc = 0;
out:
    snag_buf_free(&line);
    if (output_end(render) < 0) rc = -1;
    return rc;
}

static int
render_tool_record(struct snag_render *render, const struct snag_render_record *record)
{
    json_t *event = NULL, *response = NULL, *data, *items;
    struct snag_render_block block;
    int rc = -1;

    if (!snag_render_enabled(render, SNAG_PRESENT_TOOL)) return 0;
    event = record_event(render, (struct snag_render_record *)record, false);
    response = record_event(render, (struct snag_render_record *)record, true);
    if (!event || !response) goto out;
    data = json_object_get(event, "data");
    items = json_object_get(json_object_get(response, "data"), "items");
    const char *id = snag_json_string(data, "call_id");
    for (size_t i = 0u; id && i < json_array_size(items); ++i) {
        json_t *item = json_array_get(items, i);
        const char *call_id = snag_json_string(item, "call_id");
        const char *name = snag_json_string(item, "name");
        if (!call_id || !name || strcmp(call_id, id) != 0) continue;
        unsigned int columns = render->term ? render->term->columns : 0u;
        if (record->tool_start) {
            struct snag_response_item call = {.name = (char *)name,
                .arguments = json_object_get(item, "arguments"),
                .call_id = call_id};
            const char *workdir = snag_json_string(data, "resolved_workdir");
            rc = snag_render_prepare_tool_start(&block, &call, workdir ? workdir : "?",
                record->timeout_ms, render->verbosity, columns);
        } else {
            rc = snag_render_prepare_tool_finish(&block, name, call_id,
                json_object_get(data, "result"), record->max_output_bytes, render->verbosity,
                columns);
        }
        if (rc == 0) {
            rc = snag_render_tool_block(render, &block);
            snag_render_block_free(&block);
            json_t *ref = json_object_get(json_object_get(data, "result"), "output_ref");
            if (rc == 0 && ref && !record->tool_start)
                rc = render_process_chunks(render, ref, record->max_output_bytes, record->source);
        }
        goto out;
    }
    errno = EPROTO;
out:
    json_decref(event);
    json_decref(response);
    return rc;
}

static int
render_hosted_record(struct snag_render *render, const struct snag_render_record *record)
{
    json_t *event = NULL;
    struct snag_render_block block;
    const char *item_id;
    unsigned int columns;
    int rc = -1;

    if (!snag_render_enabled(render, SNAG_PRESENT_TOOL)) return 0;
    event = record_event(render, (struct snag_render_record *)record, false);
    if (!event) goto out;
    json_t *data = json_object_get(event, "data");
    item_id = snag_json_string(data, "item_id");
    columns = render->term ? render->term->columns : 0u;
    if (record->hosted_start) {
        rc = snag_render_prepare_hosted_start(
            &block, item_id, json_object_get(data, "action"), render->verbosity, columns);
    } else {
        rc = snag_render_prepare_hosted_finish(&block, item_id, snag_json_string(data, "status"),
            json_object_get(data, "sources"), render->verbosity, columns);
    }
    if (rc == 0) {
        rc = snag_render_tool_block(render, &block);
        snag_render_block_free(&block);
    }
out:
    json_decref(event);
    return rc;
}

int
snag_render_voice_event(
    struct snag_render *render, const json_t *event, uint32_t timeout_ms, uint32_t max_output_bytes)
{
    if (snag_string_in(snag_json_string(event, "type"), "voice_transcript")) {
        const char *speaker = snag_json_string(event, "speaker");
        const char *text = snag_json_string(event, "text");
        if (!text || !snag_string_in(speaker, "user assistant")) return snag_errno(EINVAL);
        struct snag_buf line = {.max = SNAG_MAX_EVENT_LINE};
        int rc = snag_buf_printf(&line, "%s: %s",
            !strcmp(speaker, "user") ? "You [voice, ASR]" : "Voice model [generated]", text);
        if (!rc) rc = snag_buf_terminate(&line);
        if (!rc) rc = pause_rollout(render);
        if (!rc) rc = snag_render_host(render, (char *)line.data);
        snag_buf_free(&line);
        return rc;
    }
    if (!snag_render_enabled(render, SNAG_PRESENT_TOOL)) return 0;
    const char *operation = snag_json_string(event, "operation");
    if (!operation || !snag_string_in(operation, "interface_tool_started interface_tool")) {
        return 0;
    }
    const char *tool = snag_json_string(event, "tool");
    const char *call_id = snag_json_string(event, "tool_call_id");
    if (!tool || !call_id) return snag_errno(EPROTO);
    struct snag_buf name = {.max = SNAG_MAX_TOOL_ARGUMENTS};
    int rc = snag_buf_printf(&name, "voice: %s", tool);
    if (!rc) rc = snag_buf_terminate(&name);
    if (!rc) {
        struct snag_render_block block;
        unsigned int columns = render->term ? render->term->columns : 0u;
        if (!strcmp(operation, "interface_tool_started")) {
            struct snag_response_item call = {.name = (char *)name.data,
                .call_id = call_id,
                .arguments = json_object_get(event, "arguments")};
            rc = snag_render_prepare_tool_start(
                &block, &call, "?", timeout_ms, render->verbosity, columns);
        } else {
            rc = snag_render_prepare_tool_finish(&block, (const char *)name.data, call_id,
                json_object_get(event, "result"), max_output_bytes, render->verbosity, columns);
        }
        if (!rc) {
            rc = snag_render_tool_block(render, &block);
            snag_render_block_free(&block);
        }
    }
    snag_buf_free(&name);
    return rc;
}

static int
render_voice_record(struct snag_render *render, struct snag_render_record *record)
{
    if (!snag_render_enabled(render, SNAG_PRESENT_TOOL)) return 0;
    json_t *entry = record_event(render, record, false);
    if (!entry) return -1;
    const json_t *event = json_object_get(json_object_get(entry, "data"), "event");
    /* Final transcripts are emitted immediately, including while the working
     * model has an open stream. Durable rows here are interface actions. */
    const char *operation = snag_json_string(event, "operation");
    int rc =
        snag_string_in(operation, "interface_tool_started interface_tool")
            ? snag_render_voice_event(render, event, record->timeout_ms, record->max_output_bytes)
            : 0;
    json_decref(entry);
    return rc;
}

int
snag_render_durable(struct snag_render *render, int fd, struct snag_render_source source,
    const char *type, uint32_t timeout_ms, uint32_t max_output_bytes)
{
    if (render->history_fd < 0) {
        render->history_fd = snag_dup_read(fd);
        if (render->history_fd < 0) return -1;
    }
    if (snag_string_in(type, "goal_lock_changed goal_paused goal_blocked")) {
        json_t *event = source_event(render, source);
        if (!event) return -1;
        json_t *data = json_object_get(event, "data");
        if (!strcmp(type, "goal_blocked")) {
            const char *wait_for = snag_json_string(data, "wait_for");
            struct snag_buf line = {.max = SNAG_MAX_GOAL_BLOCKER + 80u};
            int rc = snag_buf_printf(&line, "Goal blocked by model; waiting for %s",
                wait_for ? wait_for : "unspecified (older goal record)");
            if (rc == 0) rc = snag_buf_terminate(&line);
            if (rc == 0) rc = render_bullet(render, (const char *)line.data);
            snag_buf_free(&line);
            json_decref(event);
            return rc;
        }
        const char *notice;
        if (strcmp(type, "goal_paused") == 0) {
            const char *reason = json_string_value(json_object_get(data, "reason"));
            notice = reason && strcmp(reason, "refusal") == 0 ? "Goal paused after model refusal"
                     : reason && strcmp(reason, "provider_policy") == 0
                         ? "Goal paused after provider policy rejection"
                     : reason && strcmp(reason, "turn_stopped") == 0
                         ? "Goal paused after the turn stopped"
                         : "Goal paused at the current turn boundary";
        } else {
            notice = json_is_true(json_object_get(data, "locked"))
                         ? "Goal wording locked against model changes"
                         : "Goal wording unlocked for model changes";
        }
        int rc = render_bullet(render, notice);
        json_decref(event);
        return rc;
    }
    if (strcmp(type, "response_completed") == 0) render->response_source = source;
    if (!strcmp(type, "voice_event")) {
        struct snag_render_record *voice = calloc(1u, sizeof(*voice));
        if (!voice) return -1;
        voice->kind = SNAG_RENDER_RECORD_VOICE;
        voice->source = source;
        voice->timeout_ms = timeout_ms;
        voice->max_output_bytes = max_output_bytes;
        queue_record(render, SNAG_RENDER_ROLLOUT, voice);
        return 0;
    }
    if (snag_string_in(type, "irc_event irc_event_v2")) {
        render->irc_source = source;
        return 0;
    }
    if (snag_string_in(type, "response_completed response_interrupted response_failed")) {
        json_t *event = NULL;
        int rc = 0;
        for (struct snag_render_record *record = render->view_head[SNAG_RENDER_ROLLOUT]; record;
            record = record->next) {
            if (record->kind != SNAG_RENDER_RECORD_PUBLIC || record->source.len ||
                !record->complete)
                continue;
            if (!event && !(event = source_event(render, source))) {
                rc = -1;
                break;
            }
            json_t *data = json_object_get(event, "data");
            json_t *items = json_object_get(data, "items");
            if (!items) items = json_object_get(data, "partial_public");
            for (size_t i = 0u; i < json_array_size(items); ++i) {
                json_t *text = json_object_get(json_array_get(items, i), "text");
                if (!json_is_string(text) || json_string_length(text) != record->text.len ||
                    memcmp(json_string_value(text), record->text.data, record->text.len) != 0)
                    continue;
                record->source = source;
                record->source_item = i;
                snag_buf_free(&record->text);
                break;
            }
        }
        json_decref(event);
        return rc;
    }
    /* Hosted rows carry their own evidence and precede the response that owns
     * them, so they do not depend on a completed response source. */
    if (snag_string_in(type, "hosted_search_started hosted_search_finished")) {
        struct snag_render_record *hosted = calloc(1u, sizeof(*hosted));
        if (!hosted) return -1;
        hosted->kind = SNAG_RENDER_RECORD_HOSTED;
        hosted->source = source;
        hosted->hosted_start = strcmp(type, "hosted_search_started") == 0;
        queue_record(render, SNAG_RENDER_ROLLOUT, hosted);
        return 0;
    }
    bool start = strcmp(type, "tool_started") == 0;
    if ((!start && strcmp(type, "tool_finished") != 0) || !render->response_source.len) return 0;
    struct snag_render_record *record = calloc(1u, sizeof(*record));
    if (!record) return -1;
    record->kind = SNAG_RENDER_RECORD_TOOL;
    record->source = source;
    record->response = render->response_source;
    record->tool_start = start;
    record->timeout_ms = timeout_ms;
    record->max_output_bytes = max_output_bytes;
    queue_record(render, SNAG_RENDER_ROLLOUT, record);
    return 0;
}

int
snag_render_event(struct snag_render *render, uint64_t seq, const char *type)
{
    const char *notice = NULL;
    int rc = 0;

    if (strcmp(type, "compaction_completed") == 0)
        notice = "Compacted";
    else if (strcmp(type, "goal_started") == 0)
        notice = "Goal set";
    else if (snag_string_in(type, "goal_reworded goal_replaced"))
        notice = "Goal updated";
    else if (strcmp(type, "goal_resumed") == 0)
        notice = "Goal resumed";
    else if (snag_string_in(type, "goal_completed goal_cancelled"))
        notice = "Goal cleared";
    bool debug = snag_render_enabled(render, SNAG_PRESENT_DEBUG);
    if (!notice && !debug) return 0;
    struct snag_buf line = {.max = 1024u};
    if (notice) rc = render_bullet(render, notice);
    snag_buf_reset(&line);
    if (rc == 0 && debug) {
        rc = snag_buf_printf(&line, "event › %llu %s synced\n", (unsigned long long)seq, type);
        if (rc == 0)
            rc = write_optional_block(
                render, SNAG_PRESENT_DEBUG, COLOR_DURABLE, (char *)line.data, line.len, line.len);
    }
    snag_buf_free(&line);
    return rc;
}

int
snag_render_resume_hint(struct snag_render *render, const char *command, size_t command_len)
{
    static const char header[] = "• You can resume this session with the following command";
    const char *note = snag_command_shell_note();
    size_t max = command_len;
    bool colored;
    int rc = -1;

    if (!render || !command || !command_len) return snag_errno(EINVAL);
    if (!snag_size_add(max, sizeof(header) + 2u, &max) || !snag_size_add(max, strlen(note), &max))
        return snag_errno(EOVERFLOW);
    colored = render->color_stderr && !render->sink.text;
    if (colored && (!snag_size_add(max, sizeof(COLOR_LIFECYCLE) - 1u, &max) ||
                       !snag_size_add(max, sizeof(COLOR_RESET) - 1u, &max)))
        return snag_errno(EOVERFLOW);
    struct snag_buf block = {.max = max};
    if (colored && snag_buf_append(&block, COLOR_LIFECYCLE, sizeof(COLOR_LIFECYCLE) - 1u) < 0)
        goto out;
    if (snag_buf_append(&block, header, sizeof(header) - 1u) < 0 ||
        snag_buf_append(&block, note, strlen(note)) < 0 || snag_buf_putc(&block, ':') < 0)
        goto out;
    if (colored && snag_buf_append(&block, COLOR_RESET, sizeof(COLOR_RESET) - 1u) < 0) goto out;
    if (snag_buf_putc(&block, '\n') < 0 || snag_buf_append(&block, command, command_len) < 0 ||
        snag_buf_putc(&block, '\n') < 0)
        goto out;
    if (render->sink.text) {
        size_t heading = sizeof(header) - 1u + strlen(note) + 1u;
        if (render->color_stderr && write_literal(render, STDERR_FILENO, COLOR_LIFECYCLE) < 0)
            goto out;
        rc = render_write(render, STDERR_FILENO, (const char *)block.data, heading, true);
        if (render->color_stderr && write_literal(render, STDERR_FILENO, COLOR_RESET) < 0) rc = -1;
        if (!rc)
            rc = render_write(render, STDERR_FILENO, (const char *)block.data + heading,
                block.len - heading, true);
    } else {
        /* A retained resume hint can be replayed into a live editor. Keep its
         * painted prompt synchronized just as for ordinary host output. */
        if (output_begin(render) < 0) goto out;
        rc = snag_term_write(STDERR_FILENO, block.data, block.len);
        if (output_end(render) < 0) rc = -1;
    }
out:
    snag_buf_free(&block);
    return rc;
}

static bool
diagnostic_text_valid(const char *text, size_t len, bool multiline)
{
    if (!text || !snag_utf8_valid((const unsigned char *)text, len, true)) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n' && multiline) continue;
        if (c == '\t') continue;
        if (c < 0x20u || c == 0x7fu) return false;
    }
    return true;
}

static int
protocol_warning(struct snag_render *render)
{
    static const char warning[] = SNAJPAGENT_NAME
        ": verbosity 5 exposes prompts, source code, tool output, and model content\n";

    if (render->protocol_warning_shown) return 0;
    if (write_role_block(render, BOUNDARY_CONTENT, STDERR_FILENO, COLOR_WARNING, warning,
            sizeof(warning) - 1u, sizeof(warning) - 1u, render->stderr_terminal, true) < 0)
        return -1;
    render->protocol_warning_shown = true;
    return 0;
}

int
snag_render_protocol(struct snag_render *render, const char *label, const char *text, size_t len)
{
    int rc = -1;

    if (!snag_render_enabled(render, SNAG_PRESENT_PROTOCOL)) return 0;
    if (!label || !diagnostic_text_valid(label, strlen(label), false) ||
        !diagnostic_text_valid(text, len, true) || len > 2u * 1024u * 1024u)
        return snag_errno(EINVAL);
    if (protocol_warning(render) < 0) return -1;
    struct snag_buf block = {.max = 2u * 1024u * 1024u + 4096u};
    if (snag_buf_printf(&block, "protocol › %s\n", label) < 0 ||
        snag_buf_append(&block, text, len) < 0 ||
        (len && text[len - 1u] != '\n' && snag_buf_putc(&block, '\n') < 0))
        goto out;
    rc = write_optional_block(render, SNAG_PRESENT_PROTOCOL, COLOR_PROTOCOL,
        (const char *)block.data, block.len, first_line_len((const char *)block.data, block.len));
out:
    snag_buf_free(&block);
    return rc;
}

int
snag_render_transport(struct snag_render *render, char direction, const char *text, size_t len)
{
    int rc = -1;

    if (!snag_render_enabled(render, SNAG_PRESENT_WIRE)) return 0;
    if ((direction != '>' && direction != '<') || !diagnostic_text_valid(text, len, false) ||
        len > 64u * 1024u)
        return snag_errno(EINVAL);
    if (protocol_warning(render) < 0) return -1;
    struct snag_buf line = {.max = 64u * 1024u + 4u};
    if (snag_buf_putc(&line, (unsigned char)direction) < 0 || snag_buf_putc(&line, ' ') < 0 ||
        snag_buf_append(&line, text, len) < 0 || snag_buf_putc(&line, '\n') < 0)
        goto out;
    rc = write_optional_block(render, SNAG_PRESENT_WIRE, COLOR_TRANSPORT, (const char *)line.data,
        line.len, line.len > 2u ? 2u : line.len);
out:
    snag_buf_free(&line);
    return rc;
}
