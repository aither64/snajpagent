/* SPDX-License-Identifier: GPL-2.0-only */
#include "app_internal.h"

#include "render.h"
#include "secret.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
stream_fail(struct app_state *app, int error_number, const char *message)
{
    app->stream_failed = true;
#if SNAJPAGENT_VM
    snag_app_preview_clear(app);
#endif
    app->stream_errno = error_number ? error_number : EIO;
    (void)snprintf(app->stream_error, sizeof(app->stream_error), "%s", message);
    errno = app->stream_errno;
    return -1;
}

#if SNAJPAGENT_VM
void
snag_app_preview_clear(struct app_state *app)
{
    snag_vm_preview_close(&app->assistant_preview.projection);
    memset(&app->assistant_preview, 0, sizeof(app->assistant_preview));
}

void
snag_app_preview_boundary(struct app_state *app)
{
    if (!app->assistant_preview.input_seq) return;
    uint64_t input_seq = app->session.turn_count == 1u ? app->initial_input.sequence
                                                      : app->direct_history.sequence;
    if (input_seq != app->assistant_preview.input_seq ||
        strcmp(app->assistant_preview.turn, app->session.active_turn_id) ||
        memcmp(app->assistant_preview.id, app->session.active_response_id, SNAG_ID_HEX_LEN) ||
        app->assistant_preview.cycle != app->session.active_cycle ||
        app->direct_history.ineligible || !app->session.response_open || app->stream_failed ||
        app->steering_requested || app->interrupt_requested || app->control_requested ||
        app->model_switch_requested ||
        (app->assistant_preview.stopped_at &&
            app->session.next_seq != app->assistant_preview.stopped_at))
        snag_app_preview_clear(app);
}

static void
join_assistant_preview(struct app_state *app)
{
    const struct snag_responses_stream *stream = app->assistant_preview.stream;
    if (!stream || app->assistant_preview.in_frame || !stream->preview_end ||
        stream->preview_stage != SNAG_PREVIEW_DELTAS)
        return;

    const struct snag_wire_item *source = &stream->items[0];
    const struct snag_wire_part *part = source->parts;
    struct partial_public_item *item = app->partial;
    enum snag_item_kind kind = part->kind == SNAG_WIRE_PART_REFUSAL ? SNAG_ITEM_REFUSAL
                                                                  : SNAG_ITEM_ASSISTANT;
    size_t before = app->assistant_preview.raw_end;
    const char *phase = source->phase ? source->phase
                        : kind == SNAG_ITEM_REFUSAL ? "final_answer" : "commentary";
    if (app->partial_count != 1u || item->graph_index != 0u || item->kind != kind ||
        strcmp(snag_item_phase_name(item->phase), phase) ||
        strcmp(item->provider_item_id, source->id) || item->text.len != stream->preview_end ||
        (app->assistant_preview.local_item[0] &&
            strcmp(app->assistant_preview.local_item, item->local_item_id)) ||
        item->committed < before || item->committed > stream->preview_end) {
        snag_app_preview_clear(app);
        return;
    }
    memcpy(app->assistant_preview.local_item, item->local_item_id, sizeof(item->local_item_id));
    size_t bytes = item->committed - before;
    if (!bytes) return;

    struct snag_vm_preview *projection = &app->assistant_preview.projection;
    const struct snag_wire_secrets *literals = &app->assistant_preview.secrets->wire;
    const uint64_t limit_ms = 5000u;
    uint64_t start = snag_monotonic_ms();
    uint64_t deadline = start + limit_ms - app->assistant_preview.projection_ms;
    size_t old_length = projection->text.len;
    /* Reserve before writing so failed rescans can erase the whole candidate. */
    projection->text.max = SNAG_VM_PREVIEW_BYTES;
    if (!start || start >= deadline || memcmp(item->text.data + before, part->text.data + before,
            bytes) ||
        (!projection->text.data && snag_buf_reserve(&projection->text, projection->text.max) < 0) ||
        snag_vm_preview_append(projection, (const char *)item->text.data + before, bytes,
            literals, deadline) < 0 ||
        (projection->text.len != old_length &&
            snag_vm_preview_rescan(&projection->text, literals, deadline) < 0)) {
        snag_app_preview_clear(app);
        return;
    }
    uint64_t end = snag_monotonic_ms();
    if (end < start || end >= deadline) {
        snag_app_preview_clear(app);
        return;
    }
    /* Round up each projection to the owner clock's millisecond resolution. */
    app->assistant_preview.projection_ms += end - start + 1u;
    app->assistant_preview.raw_end = item->committed;
}

void
snag_app_preview_observe(void *opaque, enum snag_provider_preview_event event,
    const struct snag_responses_stream *stream, const struct snag_secret_set *secrets)
{
    struct app_state *app = opaque;
    bool tracked_frame = app->assistant_preview.input_seq &&
        app->assistant_preview.stream == stream;
    if (event == SNAG_PROVIDER_PREVIEW_FRAME_BEGIN && tracked_frame)
        app->direct_tail_frame_open = true;
    snag_app_preview_boundary(app);
    if (!app->assistant_preview.input_seq) {
        if ((event == SNAG_PROVIDER_PREVIEW_FRAME_END ||
                event == SNAG_PROVIDER_PREVIEW_UNBIND) && app->direct_tail_frame_open) {
            app->direct_tail_frame_open = false;
            snag_app_direct_tail_frame_done(app);
        }
        return;
    }
    if (event == SNAG_PROVIDER_PREVIEW_BIND) {
        app->assistant_preview.stream = stream;
        app->assistant_preview.secrets = secrets;
        return;
    }
    if (app->assistant_preview.stream != stream) return;
    if (event == SNAG_PROVIDER_PREVIEW_FRAME_BEGIN) {
        app->assistant_preview.in_frame = true;
        app->assistant_preview.frame_cut = app->session.next_seq;
        return;
    }
    app->assistant_preview.in_frame = false;
    if (event == SNAG_PROVIDER_PREVIEW_FRAME_END &&
        stream->preview_stage != SNAG_PREVIEW_STOPPED) {
        join_assistant_preview(app);
    } else {
        uint64_t cut = event == SNAG_PROVIDER_PREVIEW_FRAME_END
            ? app->assistant_preview.frame_cut : app->session.next_seq;
        if (app->session.next_seq != cut || !app->assistant_preview.projection.text.len) {
            snag_app_preview_clear(app);
        } else {
            /* Keep only settled text until the next acknowledged boundary. */
            struct snag_buf *carry = &app->assistant_preview.projection.carry;
            snag_secret_clear(carry->data, carry->len);
            snag_buf_free(carry);
            app->assistant_preview.stream = NULL;
            app->assistant_preview.secrets = NULL;
            app->assistant_preview.stopped_at = cut;
        }
    }
    if ((event == SNAG_PROVIDER_PREVIEW_FRAME_END ||
            event == SNAG_PROVIDER_PREVIEW_UNBIND) && app->direct_tail_frame_open) {
        app->direct_tail_frame_open = false;
        snag_app_direct_tail_frame_done(app);
    }
}
#endif

void
snag_app_clear_partial_public(struct app_state *app)
{
#if SNAJPAGENT_VM
    snag_app_preview_clear(app);
#endif
    for (size_t i = 0; i < app->partial_count; ++i) snag_buf_free(&app->partial[i].text);
    app->partial_count = 0;
    app->partial_bytes = 0;
}

static struct partial_public_item *
partial_public_target(struct app_state *app, size_t graph_index, enum snag_item_kind kind,
    enum snag_item_phase phase, const char *provider_item_id, bool *created)
{
    struct partial_public_item *item;
    size_t id_len;

    *created = false;
    if (!provider_item_id || kind == SNAG_ITEM_TOOL_CALL || phase == SNAG_PHASE_NONE) {
        errno = EPROTO;
        return NULL;
    }
    id_len = strlen(provider_item_id);
    if (!id_len || id_len > SNAG_MAX_PROVIDER_ID ||
        !snag_utf8_valid((const unsigned char *)provider_item_id, id_len, true)) {
        errno = EPROTO;
        return NULL;
    }
    if (app->partial_count == 0u ||
        app->partial[app->partial_count - 1u].graph_index != graph_index) {
        if (app->partial_count == app->partial_capacity) {
            size_t capacity = app->partial_capacity ? app->partial_capacity * 2u : 16u;
            struct partial_public_item *grown;
            if (capacity < app->partial_capacity || capacity > SIZE_MAX / sizeof(*grown)) {
                errno = EOVERFLOW;
                return NULL;
            }
            grown = realloc(app->partial, capacity * sizeof(*grown));
            if (!grown) {
                errno = ENOMEM;
                return NULL;
            }
            app->partial = grown;
            app->partial_capacity = capacity;
        }
        struct partial_public_item fresh = {
            .graph_index = graph_index, .kind = kind, .phase = phase};
        if (snag_random_id(fresh.local_item_id) < 0) return NULL;
        memcpy(fresh.provider_item_id, provider_item_id, id_len + 1u);
        snag_buf_init(&fresh.text, SNAG_MAX_PUBLIC_ITEM);
        item = &app->partial[app->partial_count];
        *item = fresh;
        ++app->partial_count;
        *created = true;
    } else {
        item = &app->partial[app->partial_count - 1u];
        if (item->kind != kind || item->phase != phase ||
            strcmp(item->provider_item_id, provider_item_id) != 0) {
            errno = EPROTO;
            return NULL;
        }
    }
    return item;
}

json_t *
snag_app_partial_public_json(const struct app_state *app)
{
    return app->session.response_public ? json_copy(app->session.response_public) : json_array();
}

/* Persist complete UTF-8 before exposing it. Show the first complete fragment
 * immediately; batch subsequent fragments at input-pump boundaries. */
int
snag_app_flush_public(struct app_state *app, bool force)
{
#if SNAJPAGENT_VM
    snag_app_preview_boundary(app);
#endif
    if (app->public_flushing || !app->session.response_open || !app->partial_count) return 0;
    struct partial_public_item *item = &app->partial[app->partial_count - 1u];
    size_t end = item->committed;
    uint64_t now = snag_monotonic_ms();
    if (!force && item->committed && item->text.len - end < 16384u &&
        now - app->public_flush_ms < 100u)
        return 0;
    while (end < item->text.len) {
        size_t width = snag_utf8_size(item->text.data[end]);
        if (!width) return stream_fail(app, EILSEQ, "invalid public UTF-8");
        if (width > item->text.len - end) break;
        if (!snag_utf8_valid(item->text.data + end, width, true))
            return stream_fail(app, EILSEQ, "invalid public UTF-8");
        end += width;
    }
    if (end == item->committed) return 0;
    size_t index = 0u;
    for (size_t i = 0u; i + 1u < app->partial_count; ++i) index += app->partial[i].committed != 0u;
    json_t *part = json_pack("{s:s,s:s,s:s,s:s,s:s%}", "kind", snag_item_kind_name(item->kind),
        "phase", snag_item_phase_name(item->phase), "local_item_id", item->local_item_id,
        "provider_item_id", item->provider_item_id, "text",
        (char *)item->text.data + item->committed, end - item->committed);
    json_t *data = json_pack("{s:s,s:s,s:I,s:I,s:I,s:o}", "turn_id", app->session.active_turn_id,
        "response_id", app->session.active_response_id, "cycle",
        (json_int_t)app->session.active_cycle, "index", (json_int_t)index, "offset",
        (json_int_t)item->committed, "item", part);
    char error[256] = {0};
    app->public_flushing = true;
    int rc = snag_app_commit_event(app, "response_output", data, error, sizeof(error));
    if (rc == 0) {
        size_t begin = item->committed;
        item->committed = end;
#if SNAJPAGENT_VM
        int saved = errno;
        join_assistant_preview(app);
        errno = saved;
#endif
        app->public_flush_ms = now;
        if (!app->stream_item_hidden)
            rc = snag_ui_public(&app->ui, (char *)item->text.data + begin, end - begin, NULL);
    }
    app->public_flushing = false;
    return rc < 0 ? stream_fail(app, errno, error[0] ? error : "public output delivery failed") : 0;
}

int
snag_app_close_stream_item(struct app_state *app, bool abort)
{
    if (snag_app_flush_public(app, true) < 0) return -1;
    if (!app->stream_item_active) return 0;
    app->stream_item_active = false;
    if (snag_ui_text(&app->ui, abort ? SNAG_UI_ROLLOUT_ABORT : SNAG_UI_ROLLOUT_END, NULL) < 0) {
        return stream_fail(app, errno,
            abort ? "steered public output item could not be closed"
                  : "public output item could not be finished");
    }
    return 0;
}

int
snag_app_stream_public(void *opaque, size_t item_index, enum snag_item_kind kind,
    enum snag_item_phase phase, const char *provider_item_id, const char *text, size_t len)
{
    struct app_state *app = opaque;
    struct partial_public_item *partial;
    size_t remaining;
    bool partial_created;
    int fd = STDOUT_FILENO, rc = -1;
    const char *label = NULL;

    if (!text) {
        if (app->steering_requested || app->interrupt_requested || !app->stream_item_active ||
            item_index != app->stream_item_index)
            return 0;
        return snag_app_close_stream_item(app, false);
    }
    if (snag_app_active_input_pump(app, 0u) < 0)
        return stream_fail(app, errno, "active input failed before public output");
    while (len && !app->steering_requested && !app->interrupt_requested) {
        uint32_t remaining = snag_ui_pause_remaining(&app->ui);
        int input_rc;

        if (!remaining) break;
        input_rc = snag_app_active_input_pump(app, remaining > 20u ? 20u : remaining);
        if (input_rc < 0) {
            return stream_fail(app, errno, "active input failed during public output");
        }
        if (input_rc == 1 || input_rc == 2) break;
    }
    if (app->steering_requested || app->interrupt_requested) return 0;
    if (!app->stream_item_seen || item_index != app->stream_item_index) {
        if (app->stream_item_seen && item_index <= app->stream_item_index)
            return stream_fail(app, EPROTO, "public output indexes did not increase");
        if (snag_app_close_stream_item(app, false) < 0) return -1;
        app->stream_item_seen = true;
        app->stream_item_index = item_index;
        app->stream_kind = kind;
        app->stream_phase = phase;
        app->stream_item_hidden = false;

        if (kind == SNAG_ITEM_ASSISTANT || kind == SNAG_ITEM_REFUSAL) {
            if (app->execute && phase == SNAG_PHASE_FINAL_ANSWER)
                app->stream_item_hidden = true;
            else if (app->execute)
                fd = STDERR_FILENO;
        } else {
            app->stream_item_hidden = true;
        }
        if (!app->stream_item_hidden) {
            if (snag_ui_send(&app->ui, (struct snag_ui_command){.kind = SNAG_UI_PUBLIC_BEGIN,
                                           .label = label,
                                           .data.public = {fd, SNAG_PRESENT_CONVERSATION}}) < 0) {
                return stream_fail(app, errno, "public output item could not be started");
            }
            app->stream_item_active = true;
        }
    } else if (kind != app->stream_kind || phase != app->stream_phase) {
        return stream_fail(app, EPROTO, "public output item kind or phase changed");
    }
    if (app->partial_bytes > SNAG_MAX_RESPONSE_GRAPH)
        return stream_fail(app, EOVERFLOW, "partial public output exceeds its bound");
    partial =
        partial_public_target(app, item_index, kind, phase, provider_item_id, &partial_created);
    if (!partial) {
        return stream_fail(app, errno,
            errno == EPROTO ? "public output item identity changed"
                            : "partial public output could not be retained");
    }
    remaining = SNAG_MAX_RESPONSE_GRAPH - app->partial_bytes;
    if (len > remaining || snag_buf_append(&partial->text, text, len) < 0)
        return stream_fail(app, EOVERFLOW, "public output exceeds its limit");
    app->partial_bytes += len;
#ifdef SNAJPAGENT_TEST_FIXTURE
    if (snag_app_context_progress(app, app->partial_bytes) < 0) return -1;
#endif
    if (partial_created) app->public_flush_ms = snag_monotonic_ms();
    rc = snag_app_flush_public(app, false);
    return rc;
}

void
snag_app_response_cycle_release(struct app_state *app, struct snag_response_graph *graph,
    json_t **steering, struct snag_context_projection *projection, struct snag_buf *request_body)
{
    json_decref(*steering);
    *steering = NULL;
    snag_context_projection_free(projection);
    snag_buf_free(request_body);
    snag_response_graph_free(graph);
    snag_app_clear_partial_public(app);
}

void
snag_app_reset_stream(struct app_state *app)
{
    snag_app_clear_partial_public(app);
    app->stream_item_index = 0;
    app->stream_phase = SNAG_PHASE_NONE;
    app->stream_item_active = false;
    app->stream_item_seen = false;
    app->stream_item_hidden = false;
    app->stream_failed = false;
    app->stream_errno = 0;
    app->stream_error[0] = '\0';
    app->steering_requested = false;
    app->interrupt_requested = false;
}
